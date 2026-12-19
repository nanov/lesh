// The directory store's numbers (#251). Timings are only meaningful in release.
//
//   lesh_directory_bench --visit <dir> [n]       one visit of a known directory
//   lesh_directory_bench --query <dir> [n]       `z WORDS` over 10k real directories
//   lesh_directory_bench --import <db> <dir>     `leshper import zoxide <db>`, timed
//   lesh_directory_bench --list <db> <dir> [w..] import, then `z -l w..`'s lines
//   lesh_directory_bench --zi <dir> [n]          `zi`'s list over 10k real directories
//
// `<dir>` must not exist or be empty: each mode writes a store into it (and
// `--query` 10k directories under it).
//
// VISIT is the command boundary's cost when `$PWD` moved: the lookup, the
// frame, `flock`, the two `stat`s that say the log is still the log, one
// `write`, the `pread` of the tail and the fold - with 10k directories in the
// table, so the lookup is a real one.
//
// QUERY is `z`'s question - best existing match, the current directory
// excluded - for a one-word hit, a two-word hit, and a miss (which matches
// every path against the words and stats nothing).
//
// ZI is the host's half of `zi`'s picker, through `editor_host` as the editor
// asks it: OPEN is the fresh question - the store's one query, an existence
// check per directory, the copy into the index - and a KEYSTROKE is the
// question one typed character raises, over every prefix of a two-word query.

#include "ui/editor_host.h"
#include "ui/history/directories.h"

#include "leshper/abi.h"
#include "leshper/effect.h"
#include "leshper/event.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

using namespace lesh::ui::history;

namespace {

std::int64_t now_ns() {
	return std::chrono::duration_cast<std::chrono::nanoseconds>(
		       std::chrono::steady_clock::now().time_since_epoch())
		.count();
}

std::uint64_t unix_now() {
	return static_cast<std::uint64_t>(std::time(nullptr));
}

void report(const char* what, std::vector<double> samples, const char* unit) {
	std::sort(samples.begin(), samples.end());
	const auto at = [&](double q) {
		return samples[std::min(samples.size() - 1,
		                        static_cast<std::size_t>(q * static_cast<double>(samples.size())))];
	};
	std::printf("%-34s median %10.2f  p90 %10.2f  p99 %10.2f  max %10.2f %s (n=%zu)\n", what,
	            at(0.5), at(0.9), at(0.99), samples.back(), unit, samples.size());
}

// 10k directories shaped like a developer's: 100 projects of 100 subdirectories,
// ranks and ages spread so the frecency multipliers all occur.
lesh::tl::vector<imported_directory> ten_thousand(const std::string& root) {
	lesh::tl::vector<imported_directory> rows;
	const std::uint64_t now = unix_now();
	for (int project = 0; project < 100; ++project)
		for (int sub = 0; sub < 100; ++sub) {
			imported_directory row;
			row.path.assign(root + "/src/project-" + std::to_string(project) + "/module-"
			           + std::to_string(sub));
			row.rank = 1.0 + static_cast<double>((project * 7 + sub * 13) % 50) / 10.0;
			row.last_accessed = now - static_cast<std::uint64_t>((project * 37 + sub) % 30) * 86'400;
			rows.push_back(std::move(row));
		}
	return rows;
}

int visit(const std::string& dir, int iterations) {
	directory_store store;
	if (!store.open(dir + "/lesh").log_writable)
		return 1;
	const lesh::tl::vector<imported_directory> rows = ten_thousand(dir);
	(void)store.import(rows);
	const std::string known{rows[4321].path.view()};
	store.visit(known, unix_now());
	std::vector<double> us;
	for (int i = 0; i < iterations; ++i) {
		const std::int64_t begin = now_ns();
		store.visit(known, unix_now());
		us.push_back(static_cast<double>(now_ns() - begin) / 1000.0);
	}
	report("visit, known directory (10k table)", us, "us");
	std::printf("compactions during the run: %zu\n", store.compactions());
	return 0;
}

int query(const std::string& dir, int iterations) {
	directory_store store;
	if (!store.open(dir + "/lesh").log_writable)
		return 1;
	const lesh::tl::vector<imported_directory> rows = ten_thousand(dir);
	for (const imported_directory& row : rows)
		std::filesystem::create_directories(row.path.view());
	(void)store.import(rows);
	const std::string here{rows[0].path.view()};

	const auto time = [&](const char* what, std::vector<std::string_view> words) {
		directory_query question;
		question.words = words;
		lesh::tl::small_string out;
		std::vector<double> us;
		jump_outcome last = jump_outcome::no_match;
		for (int i = 0; i < iterations; ++i) {
			question.now = unix_now();
			const std::int64_t begin = now_ns();
			last = store.best(question, here, out);
			us.push_back(static_cast<double>(now_ns() - begin) / 1000.0);
		}
		report(what, us, "us");
		std::printf("  -> %s\n", last == jump_outcome::found ? out.c_str() : "(no match)");
	};
	time("z module-42 (100 matches)", {"module-42"});
	time("z project-7 module-4 (11 matches)", {"project-7", "module-4"});
	time("z mod (10k matches)", {"mod"});
	time("z nothing-like-it (miss)", {"nothing-like-it"});
	return 0;
}

int zi(const std::string& dir, int iterations) {
	directory_store store;
	if (!store.open(dir + "/lesh").log_writable)
		return 1;
	const lesh::tl::vector<imported_directory> rows = ten_thousand(dir);
	for (const imported_directory& row : rows)
		std::filesystem::create_directories(row.path.view());
	(void)store.import(rows);

	lesh::ui::editor_host host;
	host.set_visited(&store);
	lesh::leshper::picker_rows answer{};
	const auto ask = [&](std::string_view query, bool fresh, std::size_t first = 0) {
		const lesh::leshper::want_picker what{.source = LESH_PICKER_DIRECTORIES,
		                                      .query = query.data(),
		                                      .query_length = query.size(),
		                                      .first = first,
		                                      .count = 10,
		                                      .fresh = fresh};
		(void)host.carry_out(what, answer);
	};

	std::vector<double> open_ms;
	for (int i = 0; i < std::max(1, iterations / 10); ++i) {
		const std::int64_t begin = now_ns();
		ask("", true);
		open_ms.push_back(static_cast<double>(now_ns() - begin) / 1e6);
	}
	report("zi open (10k existing directories)", open_ms, "ms");
	std::printf("  -> %zu rows listed\n", answer.total);
	// How much of the open is the store's own walk with its existence checks.
	std::vector<double> walk_ms;
	for (int i = 0; i < std::max(1, iterations / 10); ++i) {
		directory_query question;
		question.now = unix_now();
		const std::int64_t begin = now_ns();
		store.query(question, [](std::string_view, double) { return true; });
		walk_ms.push_back(static_cast<double>(now_ns() - begin) / 1e6);
	}
	report("  of which: the store's query", walk_ms, "ms");

	const std::string typed = "project-7 module-4";
	std::vector<double> key_us;
	for (int i = 0; i < iterations; ++i) {
		for (std::size_t length = 1; length <= typed.size(); ++length) {
			const std::int64_t begin = now_ns();
			ask(std::string_view{typed}.substr(0, length), false);
			key_us.push_back(static_cast<double>(now_ns() - begin) / 1000.0);
		}
		for (std::size_t length = typed.size(); length-- > 0;) {
			const std::int64_t begin = now_ns();
			ask(std::string_view{typed}.substr(0, length), false);
			key_us.push_back(static_cast<double>(now_ns() - begin) / 1000.0);
		}
	}
	report("zi keystroke (type and erase)", key_us, "us");
	ask(typed, false);
	std::printf("  -> %zu matches for '%s'\n", answer.total, typed.c_str());

	std::vector<double> miss_us;
	for (int i = 0; i < iterations; ++i) {
		const std::int64_t begin = now_ns();
		ask(i % 2 == 0 ? "nothing-like-it" : "nothing-like-iu", false);
		miss_us.push_back(static_cast<double>(now_ns() - begin) / 1000.0);
	}
	report("zi keystroke, a miss over 10k", miss_us, "us");

	std::vector<double> page_us;
	ask("", false);
	for (int i = 0; i < iterations; ++i) {
		const std::int64_t begin = now_ns();
		ask("", false, static_cast<std::size_t>((i * 10) % 9990));
		page_us.push_back(static_cast<double>(now_ns() - begin) / 1000.0);
	}
	report("zi page down (window move)", page_us, "us");
	return 0;
}

bool read_database(const std::string& db, lesh::tl::vector<imported_directory>& rows,
                   std::size_t& unreadable) {
	std::ifstream in{db, std::ios::binary};
	if (!in)
		return false;
	const std::string bytes{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
	if (db.ends_with(".zo"))
		return parse_zoxide_binary(std::as_bytes(std::span<const char>{bytes.data(), bytes.size()}),
		                           rows);
	parse_zoxide_text(bytes, rows, unreadable);
	return true;
}

int import(const std::string& db, const std::string& dir) {
	directory_store store;
	if (!store.open(dir + "/lesh").log_writable)
		return 1;
	const std::int64_t begin = now_ns();
	lesh::tl::vector<imported_directory> rows;
	std::size_t unreadable = 0;
	if (!read_database(db, rows, unreadable))
		return 1;
	const directory_import_report first = store.import(rows);
	const double first_ms = static_cast<double>(now_ns() - begin) / 1e6;
	const std::int64_t again_begin = now_ns();
	const directory_import_report again = store.import(rows);
	const double again_ms = static_cast<double>(now_ns() - again_begin) / 1e6;
	std::printf("first:  %zu read, %zu new, %zu raised, %zu unchanged, %zu skipped (+%zu "
	            "unreadable) in %.2f ms\n",
	            first.read, first.added, first.raised, first.unchanged, first.skipped, unreadable,
	            first_ms);
	std::printf("again:  %zu new, %zu raised, %zu unchanged in %.2f ms\n", again.added,
	            again.raised, again.unchanged, again_ms);
	std::printf("table:  %zu directories, total rank %.2f\n", store.size(), store.total_rank());
	const std::int64_t open_begin = now_ns();
	directory_store reopened;
	const directory_open_report opened = reopened.open(dir + "/lesh");
	std::printf("reopen: %zu directories from %zu frames in %.2f ms\n", opened.entries,
	            opened.frames, static_cast<double>(now_ns() - open_begin) / 1e6);
	return 0;
}

int list(const std::string& db, const std::string& dir, std::vector<std::string_view> words) {
	directory_store store;
	if (!store.open(dir + "/lesh").log_writable)
		return 1;
	lesh::tl::vector<imported_directory> rows;
	std::size_t unreadable = 0;
	if (!read_database(db, rows, unreadable))
		return 1;
	(void)store.import(rows);
	directory_query question;
	question.words = words;
	question.now = unix_now();
	store.query(question, [](std::string_view path, double score) {
		std::printf("%6.1f %.*s\n", std::clamp(score, 0.0, 9999.0), static_cast<int>(path.size()),
		            path.data());
		return true;
	});
	return 0;
}

} // namespace

int main(int argc, char** argv) {
	if (argc < 3) {
		std::fprintf(stderr,
		             "usage: %s --visit|--query|--zi <dir> [n] | --import <db> <dir> | "
		             "--list <db> <dir> [word...]\n",
		             argv[0]);
		return 2;
	}
	const std::string mode = argv[1];
	if (mode == "--visit")
		return visit(argv[2], argc > 3 ? std::atoi(argv[3]) : 20'000);
	if (mode == "--query")
		return query(argv[2], argc > 3 ? std::atoi(argv[3]) : 200);
	if (mode == "--zi")
		return zi(argv[2], argc > 3 ? std::atoi(argv[3]) : 200);
	if (mode == "--import" && argc > 3)
		return import(argv[2], argv[3]);
	if (mode == "--list" && argc > 3)
		return list(argv[2], argv[3], {argv + 4, argv + argc});
	return 2;
}
