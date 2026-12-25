// Shared history's three numbers (#248). Timings are only meaningful in release.
//
//   lesh_history_share_bench --latency <dir> [trials]   sibling append -> visible here
//   lesh_history_share_bench --drain <dir> [iterations] a wake that finds no change
//   lesh_history_share_bench --walk <dir> [iterations]  prefix-search cost, 100k entries
//   lesh_history_share_bench --up <dir> [iterations]    one Up/Down step (#253), same data
//   lesh_history_share_bench --search <dir> [iterations] one Ctrl-R keystroke (#251), same data
//   lesh_history_share_bench --make <dir>               write the 100k data set below and stop
//   lesh_history_share_bench --load <dir> [iterations]  `open` an EXISTING history, and walk it once
//   lesh_history_share_bench --append <dir> [count]     `count` commands recorded, on disk and in memory
//   lesh_history_share_bench --counts <dir> [records]   what the run counts cost (#473): file, open, first completion, vacuum
//
// `<dir>` must not exist or be empty: each mode writes a history into it.
//
// LATENCY forks a sibling with a store of its own over the same directory. Per
// trial the parent asks for one command over a pipe and blocks in `poll` on its
// own store's watch; the child stamps the clock, records the command (the real
// append: stat, open, flock, writev) and reports the stamp. The parent drains
// until its walk's first entry is that command and stamps again. The number is
// "the sibling started recording" to "this store's next walk sees it".
//
// SEARCH is Ctrl-R's (#251): the picker opened through `editor_host` (the one
// walk that builds its index), then a query typed a character at a time, each
// keystroke one `want_picker` for a ten-row window, then erased, then the
// filter cycled. A keystroke is reported per query as the distribution over
// every character typed; the first character of a query, which matches the
// most, is reported on its own as well.
//
// WALK is a prefix search's question - first match, and the autosuggester's own
// walk under it (#334) - over 100k
// blob records from three other sessions, 50 sibling log frames and this
// session's own 40 commands (30 of them already vacuumed), for an own hit, a
// hit deep in the blob, and a miss that walks everything.

#include "ui/editor_host.h"
#include "ui/history/blob.h"
#include "ui/history/store.h"
#include "ui/history_search.h"
#include "ui/usage.h"
#include "leshper/abi.h"
#include "leshper/effect.h"
#include "leshper/event.h"

#include <poll.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

using namespace lesh::ui::history;

namespace {

std::int64_t now_ns() {
	return std::chrono::duration_cast<std::chrono::nanoseconds>(
		       std::chrono::steady_clock::now().time_since_epoch())
		.count();
}

void report(const char* what, std::vector<double> samples, const char* unit) {
	std::sort(samples.begin(), samples.end());
	const auto at = [&](double q) {
		return samples[std::min(samples.size() - 1,
		                        static_cast<std::size_t>(q * static_cast<double>(samples.size())))];
	};
	std::printf("%-34s median %10.1f  p90 %10.1f  p99 %10.1f  max %10.1f %s (n=%zu)\n", what,
	            at(0.5), at(0.9), at(0.99), samples.back(), unit, samples.size());
}

void run_command(store& storage, const std::string& cmd) {
	if (storage.add(cmd, "/tmp") != add_status::rejected)
		storage.resolve_pending(0);
}

bool front_is(const store& storage, const std::string& cmd) {
	bool hit = false;
	static_cast<const lesh::ui::history_source&>(storage).for_each_newest_first(
		[&](std::string_view entry) {
			hit = entry == cmd;
			return false;
		});
	return hit;
}

int latency(const std::string& dir, int trials) {
	std::filesystem::create_directories(dir);
	int ask[2];
	int tell[2];
	if (::pipe(ask) != 0 || ::pipe(tell) != 0)
		return 1;
	const pid_t child = ::fork();
	if (child == 0) {
		::close(ask[1]);
		::close(tell[0]);
		store sibling;
		sibling.set_automatic_vacuum(false);
		(void)sibling.open(dir);
		int index = 0;
		while (::read(ask[0], &index, sizeof(index)) == sizeof(index)) {
			const std::int64_t stamp = now_ns();
			run_command(sibling, "sibling command " + std::to_string(index));
			(void)::write(tell[1], &stamp, sizeof(stamp));
		}
		::_exit(0);
	}
	::close(ask[0]);
	::close(tell[1]);

	store mine;
	mine.set_automatic_vacuum(false);
	const open_report opened = mine.open(dir);
	if (!opened.log_watched) {
		std::fprintf(stderr, "the log is not watched here\n");
		return 1;
	}
	std::vector<double> us;
	for (int index = 0; index < trials; ++index) {
		const std::string wanted = "sibling command " + std::to_string(index);
		(void)::write(ask[1], &index, sizeof(index));
		std::int64_t visible = 0;
		while (true) {
			struct ::pollfd waiting {};
			waiting.fd = mine.watch_fd();
			waiting.events = POLLIN;
			if (::poll(&waiting, 1, 2000) <= 0) {
				std::fprintf(stderr, "trial %d: no wake in 2 s\n", index);
				return 1;
			}
			mine.drain_watch();
			if (front_is(mine, wanted)) {
				visible = now_ns();
				break;
			}
		}
		std::int64_t started = 0;
		(void)::read(tell[0], &started, sizeof(started));
		us.push_back(static_cast<double>(visible - started) / 1000.0);
	}
	::close(ask[1]);
	int status = 0;
	::waitpid(child, &status, 0);
	report("sibling append -> visible here", us, "us");
	return 0;
}

int drain(const std::string& dir, int iterations) {
	std::filesystem::create_directories(dir);
	store mine;
	mine.set_automatic_vacuum(false);
	(void)mine.open(dir);
	for (int at = 0; at < 30; ++at)
		run_command(mine, "own command " + std::to_string(at));
	const std::string other = dir + "/unrelated";
	std::vector<double> ns;
	for (int at = 0; at < iterations; ++at) {
		// A NEW ENTRY each time (a directory watch hears entries, not bytes),
		// which is a sibling's vacuum temp file as far as this store can tell.
		if (at % 2 == 0) {
			std::ofstream touch{other, std::ios::trunc};
			touch << at;
		} else {
			std::filesystem::remove(other);
		}
		struct ::pollfd waiting {};
		waiting.fd = mine.watch_fd();
		waiting.events = POLLIN;
		if (::poll(&waiting, 1, 2000) <= 0)
			return 1;
		const std::int64_t start = now_ns();
		mine.drain_watch();
		ns.push_back(static_cast<double>(now_ns() - start));
	}
	report("drain, nothing changed", ns, "ns");
	return 0;
}

// The #248 data set, shared by --walk and --up: 100k blob records from three
// other sessions, 50 sibling log frames and this session's own 40 commands (30
// of them already vacuumed into the archive).
void seed(const std::string& dir, store& mine) {
	std::filesystem::create_directories(dir);
	constexpr std::size_t k_records = 100'000;
	// Three other sessions, interleaved, newest first.
	std::vector<std::string> cmds;
	cmds.reserve(k_records);
	for (std::size_t at = 0; at < k_records; ++at)
		cmds.push_back("cmd-" + std::to_string(at % 3) + "-" + std::to_string(at)
		               + " --flag value/" + std::to_string(at * 7));
	std::vector<record> records;
	records.reserve(k_records);
	for (std::size_t at = 0; at < k_records; ++at) {
		records.push_back(record{
			.cmd = {reinterpret_cast<const std::byte*>(cmds[at].data()), cmds[at].size()},
			.when = 1'700'000'000 + (k_records - at),
			.cwd = {},
			.exit_code = 0,
			.session_id = 1000 + at % 3,
		});
	}
	{
		blob_writer writer;
		const std::span<const std::byte> bytes = writer.build(records);
		std::ofstream out{dir + "/history.data", std::ios::binary | std::ios::trunc};
		out.write(reinterpret_cast<const char*>(bytes.data()),
		          static_cast<std::streamsize>(bytes.size()));
	}
	{
		store sibling;
		sibling.set_automatic_vacuum(false);
		(void)sibling.open(dir);
		for (int at = 0; at < 50; ++at)
			run_command(sibling, "sibling-" + std::to_string(at) + " make test");
	}
	mine.set_automatic_vacuum(false);
	(void)mine.open(dir);
	for (int at = 0; at < 30; ++at)
		run_command(mine, "own-" + std::to_string(at) + " git status");
	(void)mine.vacuum_now();
	for (int at = 30; at < 40; ++at)
		run_command(mine, "own-" + std::to_string(at) + " git status");
}

// UP is #253's question: the cost of one Up/Down step through `editor_host`
// over the data set above. The first Up of a walk opens a cursor on the view;
// every later step is one `next` (Up) or an index read (Down). "re-walk" is
// what a step would cost if the host kept no cursor and re-ran the merge walk to
// the Nth entry on every keypress - the design this ticket's cost rule forbids.
int up(const std::string& dir, int iterations) {
	store mine;
	seed(dir, mine);
	const auto timed = [](auto&& body) {
		const std::int64_t start = now_ns();
		body();
		return static_cast<double>(now_ns() - start) / 1000.0;
	};
	lesh::leshper::history_entry answer{};
	for (const std::size_t depth : {std::size_t{1}, std::size_t{100}, std::size_t{1000}}) {
		std::vector<double> first;
		std::vector<double> step;
		std::vector<double> back;
		std::vector<double> rewalk;
		for (int at = 0; at < iterations; ++at) {
			lesh::ui::editor_host host;
			host.set_history(&mine);
			first.push_back(timed([&] {
				(void)host.carry_out(lesh::leshper::want_history{{}, 1, true, {}}, answer);
			}));
			for (std::size_t index = 2; index < depth; ++index)
				(void)host.carry_out(lesh::leshper::want_history{{}, index, false, {}}, answer);
			step.push_back(timed([&] {
				(void)host.carry_out(lesh::leshper::want_history{{}, depth + 1, false, {}}, answer);
			}));
			back.push_back(timed([&] {
				(void)host.carry_out(lesh::leshper::want_history{{}, depth, false, {}}, answer);
			}));
			rewalk.push_back(timed([&] {
				std::size_t seen = 0;
				static_cast<const lesh::ui::history_source&>(mine).for_each_newest_first(
					[&](std::string_view) { return ++seen <= depth; });
			}));
		}
		const std::string at = " @" + std::to_string(depth);
		report(("up: first of a walk" + at).c_str(), first, "us");
		report(("up: one step older" + at).c_str(), step, "us");
		report(("down: one step newer" + at).c_str(), back, "us");
		report(("re-walk to that depth" + at).c_str(), rewalk, "us");
	}
	return 0;
}

int search(const std::string& dir, int iterations) {
	store mine;
	seed(dir, mine);
	const auto timed = [](auto&& body) {
		const std::int64_t start = now_ns();
		body();
		return static_cast<double>(now_ns() - start) / 1000.0;
	};
	lesh::leshper::picker_rows answer{};
	const auto ask = [&](lesh::ui::editor_host& host, std::string_view query, std::uint32_t filter,
	                     bool fresh) {
		(void)host.carry_out(lesh::leshper::want_picker{.source = LESH_PICKER_HISTORY,
		                                                .filter = filter,
		                                                .query = query.data(),
		                                                .query_length = query.size(),
		                                                .count = 10,
		                                                .fresh = fresh},
		                     answer);
	};

	const char* const queries[] = {
		"git status",        // this session's 40, out of 100k
		"value/69993",       // one sibling entry deep in the blob
		"flag cmd-2 777",    // three words, any order, most of the blob at first
		"zzz nothing here",  // a miss
	};
	lesh::ui::editor_host host;
	host.set_history(&mine);
	std::vector<double> open;
	std::vector<double> cycle;
	std::vector<double> erase;
	std::vector<std::vector<double>> typed(std::size(queries));
	std::vector<double> first_char;
	std::size_t totals[std::size(queries)] = {};
	for (int at = 0; at < iterations; ++at) {
		open.push_back(timed([&] { ask(host, {}, 0, true); }));
		for (std::size_t which = 0; which < std::size(queries); ++which) {
			const std::string_view query = queries[which];
			for (std::size_t length = 1; length <= query.size(); ++length) {
				const double us = timed([&] { ask(host, query.substr(0, length), 0, false); });
				typed[which].push_back(us);
				if (length == 1)
					first_char.push_back(us);
			}
			totals[which] = answer.total;
			for (std::size_t length = query.size(); length-- > 0;)
				erase.push_back(timed([&] { ask(host, query.substr(0, length), 0, false); }));
		}
		ask(host, "status", 0, false);
		for (std::uint32_t filter = 1; filter <= 3; ++filter)
			cycle.push_back(timed([&] { ask(host, "status", filter, false); }));
	}
	std::printf("entries indexed: %zu\n", host.picker().entries());
	report("search: open (index the history)", open, "us");
	for (std::size_t which = 0; which < std::size(queries); ++which) {
		const std::string label = std::string{"search: type \""} + queries[which] + "\" ("
		                          + std::to_string(totals[which]) + ")";
		report(label.c_str(), typed[which], "us");
	}
	report("search: first character", first_char, "us");
	report("search: backspace", erase, "us");
	report("search: cycle filter", cycle, "us");
	return 0;
}

int walk(const std::string& dir, int iterations) {
	store mine;
	seed(dir, mine);

	const struct {
		const char* label;
		const char* query;
	} queries[] = {
		{"prefix: own hit (archived)", "own-5 "},
		{"prefix: sibling hit, deep blob", "cmd-1-99997"},
		{"prefix: miss, walks everything", "zzz-nothing"},
	};
	for (const auto& one : queries) {
		lesh::ui::history_search searcher{{.search = lesh::ui::history_search::mode::prefix}};
		std::vector<double> us;
		std::size_t found = 0;
		for (int at = 0; at < iterations; ++at) {
			const std::int64_t start = now_ns();
			(void)searcher.run(one.query, mine, [&found](const lesh::ui::history_search::match&) {
				++found;
				return false;
			});
			us.push_back(static_cast<double>(now_ns() - start) / 1000.0);
		}
		report(one.label, us, "us");
		us.clear();
		for (int at = 0; at < iterations; ++at) {
			const std::int64_t start = now_ns();
			(void)static_cast<const lesh::ui::history_source&>(mine).for_each_with_prefix(
				one.query,
				[&found](std::string_view) {
					++found;
					return false;
				},
				[] { return false; });
			us.push_back(static_cast<double>(now_ns() - start) / 1000.0);
		}
		report("  the autosuggester's walk", us, "us");
	}
	return 0;
}


// --make: the #248 data set alone, for --load to open afterwards.
int make(const std::string& dir) {
	store mine;
	seed(dir, mine);
	return 0;
}

// LOAD is a shell's history `open` (#350 stage 5): Tier 1 mapped and verified,
// the log read, the watch armed. `<dir>` is a history that already exists - a
// COPY of a real one, or `--make`'s. Each iteration builds a fresh store, opens
// it, and walks it to the end once (what the first Ctrl-R or a miss pays); the
// store is destroyed outside the timed region. The process's peak RSS is
// printed last, for `--load <dir> 1`.
int load(const std::string& dir, int iterations) {
	std::vector<double> opened;
	std::vector<double> walked;
	std::size_t entries = 0;
	for (int at = 0; at < iterations; ++at) {
		auto storage = std::make_unique<store>();
		storage->set_automatic_vacuum(false);
		std::int64_t start = now_ns();
		(void)storage->open(dir);
		opened.push_back(static_cast<double>(now_ns() - start) / 1000.0);
		entries = 0;
		start = now_ns();
		static_cast<const lesh::ui::history_source&>(*storage).for_each_newest_first(
			[&](std::string_view) {
				++entries;
				return true;
			});
		walked.push_back(static_cast<double>(now_ns() - start) / 1000.0);
	}
	std::printf("entries: %zu\n", entries);
	report("load: open", opened, "us");
	report("load: first full walk", walked, "us");
	struct ::rusage usage {};
	::getrusage(RUSAGE_SELF, &usage);
	std::printf("peak RSS: %.1f MB\n", static_cast<double>(usage.ru_maxrss) / (1024.0 * 1024.0));
	return 0;
}

// APPEND is the recording path (#350 stage 5): `count` commands, each an `add`
// and a `resolve_pending`, all distinct, into a fresh directory with the
// periodic vacuum off (so the number is the append and not a rewrite every 25),
// and the same into a memory-only store, which is the in-memory half alone.
int append(const std::string& dir, int count) {
	std::filesystem::create_directories(dir);
	std::vector<std::string> cmds;
	cmds.reserve(static_cast<std::size_t>(count));
	for (int at = 0; at < count; ++at)
		cmds.push_back("make -C build/release target-" + std::to_string(at) + " -j8");
	std::vector<double> disk;
	std::vector<double> memory;
	for (int round = 0; round < 5; ++round) {
		const std::string here = dir + "/round-" + std::to_string(round);
		std::filesystem::create_directories(here);
		{
			store storage;
			storage.set_automatic_vacuum(false);
			(void)storage.open(here);
			const std::int64_t start = now_ns();
			for (const std::string& one : cmds)
				run_command(storage, one);
			disk.push_back(static_cast<double>(now_ns() - start) / 1e6);
		}
		{
			store storage;
			const std::int64_t start = now_ns();
			for (const std::string& one : cmds)
				run_command(storage, one);
			memory.push_back(static_cast<double>(now_ns() - start) / 1e6);
		}
	}
	report("append: on disk, total", disk, "ms");
	report("append: in memory, total", memory, "ms");
	return 0;
}

// COUNTS (#473): a history of `records` different lines, every fifth of them run
// more than once, and what reading its counts costs where a user would notice:
// the file's size, `open`, the first completion's slice and all the idle steps
// after it, and a vacuum.
int counts(const std::string& dir, std::size_t records) {
	std::filesystem::create_directories(dir);
	const std::string data = dir + "/history.data";
	if (!std::filesystem::exists(data)) {
		static constexpr const char* kShapes[] = {
			"git commit -m 'the change number %zu'", "git checkout feature-%zu",
			"vim src/module/file%zu.cpp", "cd ../thing%zu && ls -la",
			"grep -rn needle%zu src | head -20 | sort -u", "./tool%zu --verbose --output=x",
			"curl -sS https://example.com/%zu | jq .data",
		};
		std::vector<std::string> lines;
		std::vector<std::string> places;
		for (std::size_t at = 0; at < records; ++at) {
			char line[160];
			std::snprintf(line, sizeof line, kShapes[at % std::size(kShapes)], at);
			lines.emplace_back(line);
			places.push_back("/Users/somebody/projects/thing" + std::to_string(at * 7 % 60));
		}
		std::vector<record> all;
		for (std::size_t at = records; at-- > 0;) {
			record one{
				.cmd = {reinterpret_cast<const std::byte*>(lines[at].data()), lines[at].size()},
				.when = 1'700'000'000 + at * 60,
				.cwd = {reinterpret_cast<const std::byte*>(places[at].data()), places[at].size()},
				.runs = at % 5 == 0 ? static_cast<std::uint32_t>(2 + at % 50) : 1,
				.session_id = at % 97 + 1,
				.duration_ms = static_cast<std::int64_t>(at % 4000),
			};
			all.push_back(one);
		}
		blob_writer writer;
		const std::span<const std::byte> built = writer.build(all);
		std::ofstream out{data, std::ios::binary};
		out.write(reinterpret_cast<const char*>(built.data()), static_cast<std::streamsize>(built.size()));
	}
	std::printf("%zu records, history.data %.0f bytes\n", records,
	            static_cast<double>(std::filesystem::file_size(data)));
	std::vector<double> opened;
	std::vector<double> first;
	std::vector<double> whole;
	for (int round = 0; round < 15; ++round) {
		auto storage = std::make_unique<store>();
		storage->set_automatic_vacuum(false);
		std::int64_t start = now_ns();
		(void)storage->open(dir);
		opened.push_back(static_cast<double>(now_ns() - start) / 1000.0);
		lesh::ui::completion_usage usage;
		usage.attach(storage.get(), nullptr);
		start = now_ns();
		usage.begin("", false, "/tmp", nullptr);
		first.push_back(static_cast<double>(now_ns() - start) / 1000.0);
		while (usage.working())
			usage.step(nullptr);
		whole.push_back(static_cast<double>(now_ns() - start) / 1000.0);
	}
	report("counts: open", opened, "us");
	report("counts: first completion", first, "us");
	report("counts: with all the idle steps", whole, "us");
	std::vector<double> vacuumed;
	store storage;
	storage.set_automatic_vacuum(false);
	(void)storage.open(dir);
	for (int round = 0; round < 7; ++round) {
		run_command(storage, "git status");
		const std::int64_t start = now_ns();
		(void)storage.vacuum_now();
		vacuumed.push_back(static_cast<double>(now_ns() - start) / 1000.0);
	}
	report("counts: vacuum", vacuumed, "us");
	return 0;
}

} // namespace

int main(int argc, char** argv) {
	if (argc < 3) {
		std::fprintf(stderr, "usage: %s --latency|--drain|--walk|--up|--search|--make|--load|--append|--counts <dir> [n]\n", argv[0]);
		return 2;
	}
	const std::string mode = argv[1];
	const std::string dir = argv[2];
	const int n = argc > 3 ? std::atoi(argv[3]) : 0;
	if (mode == "--latency")
		return latency(dir, n > 0 ? n : 200);
	if (mode == "--drain")
		return drain(dir, n > 0 ? n : 2000);
	if (mode == "--up")
		return up(dir, n > 0 ? n : 200);
	if (mode == "--search")
		return search(dir, n > 0 ? n : 20);
	if (mode == "--walk")
		return walk(dir, n > 0 ? n : 200);
	if (mode == "--make")
		return make(dir);
	if (mode == "--load")
		return load(dir, n > 0 ? n : 20);
	if (mode == "--append")
		return append(dir, n > 0 ? n : 10000);
	if (mode == "--counts")
		return counts(dir, n > 0 ? static_cast<std::size_t>(n) : 50000);
	return 2;
}
