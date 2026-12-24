// The directory cache's two consumers, uncached and cached (#249): the
// highlighter's "is this a command" over the real `$PATH`, Tab on a command
// prefix over the same, and Tab in a directory. Timings are only meaningful in
// release.
//
//   lesh_completion_bench                                   every case, ns per call
//   lesh_completion_bench classify <name> <n> uncached|cached
//   lesh_completion_bench tab <prefix> <n> uncached|cached
//   lesh_completion_bench list <dir> <prefix> <n> uncached|cached
//   lesh_completion_bench line <line> <n> uncached|cached   with the registry (#308)
//   lesh_completion_bench fish [dir]                         every fish file found, or in dir
//   lesh_completion_bench usage <lines>                      a history that long, counted (#461)
//   lesh_completion_bench git                              git's options (#464); $HOME's cache
//   lesh_completion_bench fishcache <cache> <dir> [cmd...]   first Tab with the spec cache (#407)
//
// The three single-case forms run one case `n` times and nothing else, so
// `/usr/bin/time -l` around two values of `n` gives instructions retired per
// call. `$PATH` is the process environment's - this machine's real one.

#include "ui/completion.h"
#include "ui/completion_provider.h"
#include "ui/fish_completion.h"
#include "ui/directory_cache.h"
#include "ui/editor_host.h"
#include "ui/shell_knowledge.h"
#include "ui/spec_cache.h"
#include "ui/usage.h"
#include "spec/spec_image.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <fcntl.h>
#ifdef __APPLE__
#include <malloc/malloc.h>
#endif
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

using lesh::ui::completion_query;
using lesh::ui::completion_result;
using lesh::ui::directory_cache;
using lesh::ui::name_domain;
using lesh::ui::shell_completer;
using lesh::ui::shell_knowledge;

namespace {

// The process's `$PATH`, answered both ways the completer asks: the value (the
// cached walk) and POSIX's split of it (the uncached one), as the real adapter
// answers them. No tables - every name goes to the `$PATH` half.
class environment_path final : public shell_knowledge {
public:
	[[nodiscard]] lesh::ui::command_kind classify(std::string_view) const override {
		return lesh::ui::command_kind::unknown;
	}
	[[nodiscard]] bool path(std::string_view& out) const override {
		const char* value = std::getenv("PATH");
		if (value == nullptr)
			return false;
		out = value;
		return true;
	}
	void enumerate(name_domain which, lesh::tl::vector<lesh::tl::small_string>& into) const override {
		std::string_view value;
		if (which != name_domain::path_directory || !path(value))
			return;
		for (std::size_t at = 0;;) {
			const std::size_t colon = value.find(':', at);
			const std::string_view element = colon == std::string_view::npos
				? value.substr(at)
				: value.substr(at, colon - at);
			into.emplace_back(element.empty() ? std::string_view{"."} : element);
			if (colon == std::string_view::npos)
				break;
			at = colon + 1;
		}
	}
};

std::int64_t now_ns() {
	return std::chrono::duration_cast<std::chrono::nanoseconds>(
		       std::chrono::steady_clock::now().time_since_epoch())
		.count();
}

template <typename F>
double ns_per(std::size_t n, F&& body) {
	const std::int64_t start = now_ns();
	for (std::size_t i = 0; i < n; ++i)
		body();
	return static_cast<double>(now_ns() - start) / static_cast<double>(n);
}

const environment_path g_shell;

struct runner {
	directory_cache cache;
	std::optional<shell_completer> completer;
	lesh::ui::provider_registry providers;
	completion_result result;
	std::size_t found = 0;

	explicit runner(bool cached, bool with_providers = false) {
		if (cached)
			completer.emplace(&g_shell, cache);
		else
			completer.emplace(&g_shell);
		if (with_providers)
			completer->set_providers(&providers);
	}

	void classify(std::string_view name, bool cached) {
		found += lesh::ui::classify_command_name(g_shell, name, cached ? &cache : nullptr)
		                 == lesh::ui::command_kind::external
		             ? 1
		             : 0;
	}
	void complete(std::string_view line) {
		completer->complete(completion_query{line, line.size()}, result);
		found += result.candidates.size();
	}
};

void report(const char* what, bool cached, double ns, const runner& r, std::size_t n) {
	std::printf("%-34s %-8s %12.0f ns/call  (reads/call=%.2f, answers=%zu)\n", what,
	            cached ? "cached" : "uncached", ns,
	            static_cast<double>(r.cache.reads()) / static_cast<double>(n), r.found / n);
}

void lines(bool cached);

int all() {
	for (const bool cached : {false, true}) {
		for (const char* name : {"gi", "git", "ls", "zzz-not-a-command"}) {
			runner r{cached};
			r.classify(name, cached);  // warm
			r.found = 0;
			const std::size_t n = cached ? 200000 : 20000;
			const double ns = ns_per(n, [&] { r.classify(name, cached); });
			std::string label = std::string{"highlight exists-check `"} + name + "`";
			report(label.c_str(), cached, ns, r, n);
		}
	}
	{
		// The session's command boundary: the cold read once, then what every
		// later boundary costs when nothing on `$PATH` changed.
		std::string_view path;
		(void)g_shell.path(path);
		directory_cache cache;
		const double cold = ns_per(1, [&] { cache.warm_path(path); });
		const double idle = ns_per(100000, [&] {
			cache.command_boundary();
			cache.warm_path(path);
		});
		std::printf("%-34s %-8s %12.0f ns (cold)  %8.0f ns (nothing changed)\n",
		            "command-boundary warm_path", "cached", cold, idle);
	}
	for (const bool cached : {false, true}) {
		for (const char* prefix : {"gi", "l", ""}) {
			runner r{cached};
			r.complete(prefix);
			r.found = 0;
			const std::size_t n = cached ? 2000 : 50;
			const double ns = ns_per(n, [&] { r.complete(prefix); });
			std::string label = std::string{"Tab on command `"} + prefix + "`";
			report(label.c_str(), cached, ns, r, n);
		}
	}
	lines(true);
	return 0;
}

// #308: a Tab past the command name with the registry attached. `ls` is a miss
// in every tier (the cost the registry adds to the trio's answer); the others
// are the core's.
const char* const kLines[] = {"ls /usr/bin/z", "cd /usr/", "kill -", "git ch", "sudo -u root gi"};

void lines(bool cached) {
	for (const char* line : kLines) {
		for (const bool with : {false, true}) {
			runner r{cached, with};
			r.complete(line);
			r.found = 0;
			const std::size_t n = 2000;
			const double ns = ns_per(n, [&] { r.complete(line); });
			std::string label = std::string{with ? "registry `" : "trio     `"} + line + "`";
			report(label.c_str(), cached, ns, r, n);
		}
	}
}

// Every fish file on this machine's search path, or in `directory`: what
// became of its lines (#407 phase 3) and what one compile costs - the first
// Tab's share for that command.
int fish(const char* directory) {
	std::vector<std::string> directories;
	if (directory != nullptr) {
		directories.emplace_back(directory);
	} else {
		lesh::ui::fish_completions resolved;
		(void)resolved.spec("lesh-bench-nothing", &g_shell);
		for (const lesh::tl::small_string& one : resolved.directories())
			directories.emplace_back(one);
	}
	std::size_t files = 0;
	std::size_t usable = 0;
	lesh::ui::fish_coverage total;
	std::size_t total_before = 0;
	std::size_t total_phase3 = 0;
	double total_ns = 0;
	double total_phase3_ns = 0;
	std::printf("%-14s %7s %9s %9s %6s %6s %5s %7s %5s %5s %5s %5s %6s %5s %5s %5s %5s %5s %5s\n", "command",
	            "bytes", "compile", "ph3 comp", "lines", "mapped", "(-n)", "partial", "cond", "expn", "other", "nodes",
	            "%mapd", "#308", "ph3", "help", "loop", "pres", "inl");
	for (const std::string& one_directory : directories) {
		std::error_code ec;
		std::vector<std::filesystem::path> paths;
		for (const auto& one : std::filesystem::directory_iterator{one_directory, ec})
			if (one.path().extension() == ".fish")
				paths.push_back(one.path());
		std::sort(paths.begin(), paths.end());
		for (const std::filesystem::path& path : paths) {
			std::ifstream in{path};
			const std::string source{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
			const std::string command = path.stem().string();
			lesh::ui::fish_coverage coverage;
			bool yields = false;
			const std::size_t n = 100;
			const double ns = ns_per(n, [&] {
				yields = lesh::ui::compile_fish_completions(command, source, &coverage) != nullptr;
			});
			lesh::ui::fish_coverage before;
			(void)lesh::ui::compile_fish_completions(command, source, &before, 0);
			total_before += before.mapped;
			lesh::ui::fish_coverage phase3;
			const double phase3_ns = ns_per(n, [&] {
				(void)lesh::ui::compile_fish_completions(command, source, &phase3, lesh::ui::kFishPhase3);
			});
			total_phase3_ns += phase3_ns;
			total_phase3 += phase3.mapped;
			++files;
			total_ns += ns;
			usable += yields ? 1 : 0;
			total.lines += coverage.lines;
			total.mapped += coverage.mapped;
			total.with_condition += coverage.with_condition;
			total.partial += coverage.partial;
			total.condition += coverage.condition;
			total.expansion += coverage.expansion;
			total.other += coverage.other;
			total.helpers += coverage.helpers;
			total.looped += coverage.looped;
			total.presence += coverage.presence;
			total.inlined += coverage.inlined;
			const unsigned ours = coverage.lines - coverage.other;
			std::printf("%-14s %7zu %7.1fus %7.1fus %6u %6u %5u %7u %5u %5u %5u %5u %5.0f%% %5u %5u %5u %5u %5u %5u%s\n",
			            command.c_str(), source.size(), ns / 1000.0, phase3_ns / 1000.0, coverage.lines, coverage.mapped,
			            coverage.with_condition, coverage.partial, coverage.condition,
			            coverage.expansion, coverage.other, coverage.nodes,
			            ours == 0 ? 0.0 : 100.0 * coverage.mapped / ours, before.mapped, phase3.mapped,
			            coverage.helpers, coverage.looped, coverage.presence, coverage.inlined,
			            yields ? "" : "  (nothing)");
		}
	}
	const unsigned ours = total.lines - total.other;
	std::printf("%zu files, %zu yield a spec; %u lines: %u mapped (%u through a condition), %u partial, "
	            "%u condition, %u expansion, %u other; %.0f%% of their own mapped (#308: %zu lines, phase 3: %zu); "
	            "phase 5: %u through a helper, %u in a loop, %u option presence, %u inlined; mean compile %.1f us "
	            "(phase 3's features alone: %.1f us)\n",
	            files, usable, total.lines, total.mapped, total.with_condition, total.partial,
	            total.condition, total.expansion, total.other,
	            ours == 0 ? 0.0 : 100.0 * total.mapped / ours, total_before, total_phase3, total.helpers,
	            total.looped, total.presence, total.inlined,
	            files == 0 ? 0.0 : total_ns / static_cast<double>(files) / 1000.0,
	            files == 0 ? 0.0 : total_phase3_ns / static_cast<double>(files) / 1000.0);
	return 0;
}

// #407 phase 4: a command's first Tab with the spec cache - cold (no cache),
// a miss that compiles and stores, a hit - and the layout the cache could
// have had instead: every entry in one database file with an index, read by
// mmap or by pread. `cache_dir` is written and must be a throwaway directory.
double median(std::vector<double> v) {
	std::sort(v.begin(), v.end());
	return v[v.size() / 2];
}

int fish_cache(const char* cache_dir, const char* directory, int argc, char** argv) {
	namespace ui = lesh::ui;
	namespace spec = lesh::spec;
	const std::string cache{cache_dir};
	std::filesystem::create_directories(cache);
	std::vector<std::string> commands;
	for (int i = 0; i < argc; ++i)
		commands.emplace_back(argv[i]);
	if (commands.empty())
		for (const auto& one : std::filesystem::directory_iterator{directory})
			if (one.path().extension() == ".fish")
				commands.push_back(one.path().stem().string());
	std::sort(commands.begin(), commands.end());
	const auto dirs = [&] {
		lesh::tl::vector<lesh::tl::small_string> out;
		out.emplace_back(directory);
		return out;
	};
	constexpr int kRounds = 200;
	// One first Tab's spec lookup, in a fresh provider: what a new session pays.
	const auto first_tab = [&](const std::string& command, const std::string& with_cache, bool remove) {
		std::vector<double> times;
		for (int i = 0; i < kRounds; ++i) {
			if (remove)
				std::filesystem::remove(with_cache + "/" + command + ".fish");
			ui::fish_completions fish{dirs(), lesh::tl::small_string{with_cache}};
			const std::int64_t start = now_ns();
			const spec::command_spec* got = fish.spec(command, nullptr);
			times.push_back(static_cast<double>(now_ns() - start));
			if (got == nullptr)
				return -1.0;
		}
		return median(times) / 1000.0;
	};
	std::printf("%-12s %8s %9s %9s %9s | %9s %9s %9s %9s %9s\n", "command", "image", "cold", "miss+st",
	            "hit", "load", "file-mmap", "db-mmap", "db-pread", "checks");

	// The database layout, built from every command's entry: an index of
	// (name, offset, size) rows sorted by name, then the images, 8-aligned.
	std::vector<std::pair<std::string, std::string>> images;
	for (const std::string& command : commands) {
		(void)first_tab(command, cache, false);
		std::ifstream in{cache + "/" + command + ".fish", std::ios::binary};
		std::string bytes{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
		if (!bytes.empty())
			images.emplace_back(command, std::move(bytes));
	}
	struct row {
		char name[48];
		std::uint64_t offset;
		std::uint64_t size;
	};
	std::string db;
	{
		std::vector<row> index(images.size());
		std::uint64_t at = 8 + index.size() * sizeof(row);
		for (std::size_t i = 0; i < images.size(); ++i) {
			std::memset(index[i].name, 0, sizeof index[i].name);
			std::memcpy(index[i].name, images[i].first.data(), std::min<std::size_t>(47, images[i].first.size()));
			index[i].offset = at;
			index[i].size = images[i].second.size();
			at = (at + images[i].second.size() + 7) & ~std::uint64_t{7};
		}
		const std::uint64_t count = index.size();
		db.append(reinterpret_cast<const char*>(&count), 8);
		db.append(reinterpret_cast<const char*>(index.data()), index.size() * sizeof(row));
		for (std::size_t i = 0; i < images.size(); ++i) {
			db.resize(index[i].offset);
			db.append(images[i].second);
		}
		std::ofstream out{cache + "/all.db", std::ios::binary | std::ios::trunc};
		out.write(db.data(), static_cast<std::streamsize>(db.size()));
	}
	const std::string db_path = cache + "/all.db";
	// A hit in the database: open, fstat, map (or pread the record), find the
	// row, check the image.
	const auto db_hit = [&](const std::string& command, std::string_view key, bool map) {
		std::vector<double> times;
		for (int i = 0; i < kRounds; ++i) {
			const std::int64_t start = now_ns();
			const int fd = ::open(db_path.c_str(), O_RDONLY | O_CLOEXEC);
			struct stat st{};
			(void)::fstat(fd, &st);
			const auto size = static_cast<std::size_t>(st.st_size);
			lesh::tl::unique<spec::command_spec> got;
			std::span<const std::byte> extra;
			if (map) {
				void* base = ::mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
				::close(fd);
				const auto* bytes = static_cast<const char*>(base);
				std::uint64_t count = 0;
				std::memcpy(&count, bytes, 8);
				const row* index = reinterpret_cast<const row*>(bytes + 8);
				const row* found = std::lower_bound(index, index + count, command, [](const row& r, const std::string& n) {
					return std::strncmp(r.name, n.c_str(), 48) < 0;
				});
				got = spec::read_image(bytes + found->offset, found->size, key, extra, nullptr);
				::munmap(base, size);
			} else {
				std::uint64_t count = 0;
				(void)::pread(fd, &count, 8, 0);
				std::vector<row> index(count);
				(void)::pread(fd, index.data(), count * sizeof(row), 8);
				const auto found = std::lower_bound(index.begin(), index.end(), command, [](const row& r, const std::string& n) {
					return std::strncmp(r.name, n.c_str(), 48) < 0;
				});
				void* image = lesh::tl::alloc(found->size);
				(void)::pread(fd, image, found->size, static_cast<off_t>(found->offset));
				::close(fd);
				got = spec::read_image(image, found->size, key, extra, nullptr);
				lesh::tl::free(image);
			}
			times.push_back(static_cast<double>(now_ns() - start));
			if (got == nullptr)
				return -1.0;
		}
		return median(times) / 1000.0;
	};

	for (const auto& [command, image] : images) {
		const double cold = first_tab(command, {}, false);
		const double miss = first_tab(command, cache, true);
		const double hit = first_tab(command, cache, false);
		// The cache's own share of a hit, without the directory probe.
		ui::source_stamp stamp;
		const std::string source = std::string{directory} + "/" + command + ".fish";
		(void)ui::stamp_file(source.c_str(), stamp);
		ui::fish_coverage coverage;
		const std::span<std::byte> extra{reinterpret_cast<std::byte*>(&coverage), sizeof coverage};
		double load = 0;
		{
			ui::spec_cache c{lesh::tl::small_string{cache}};
			std::vector<double> times;
			for (int i = 0; i < kRounds; ++i) {
				const std::int64_t start = now_ns();
				auto got = c.load("fish", command, ui::kFishCompilerVersion, source, stamp, extra);
				times.push_back(static_cast<double>(now_ns() - start));
				if (got == nullptr)
					times.back() = -1e9;
			}
			load = median(times) / 1000.0;
		}
		// The key the image was stored under, read back from the entry itself.
		std::uint32_t key_size = 0;
		std::memcpy(&key_size, image.data() + 32, 4);
		const std::string_view key{image.data() + 72, key_size};
		// The same entry mapped instead of read: open, fstat, mmap, checks, munmap.
		double file_map = 0;
		{
			const std::string entry = cache + "/" + command + ".fish";
			std::vector<double> times;
			for (int i = 0; i < kRounds; ++i) {
				const std::int64_t start = now_ns();
				const int fd = ::open(entry.c_str(), O_RDONLY | O_CLOEXEC);
				struct stat st{};
				(void)::fstat(fd, &st);
				const auto size = static_cast<std::size_t>(st.st_size);
				void* base = ::mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
				::close(fd);
				std::span<const std::byte> stored;
				const bool ok = spec::read_image(base, size, key, stored, nullptr) != nullptr;
				::munmap(base, size);
				times.push_back(ok ? static_cast<double>(now_ns() - start) : -1e9);
			}
			file_map = median(times) / 1000.0;
		}
		// The image's checks alone, in memory.
		double in_memory = 0;
		{
			void* copy = lesh::tl::alloc(image.size());
			std::memcpy(copy, image.data(), image.size());
			std::vector<double> times;
			std::span<const std::byte> stored;
			for (int i = 0; i < kRounds; ++i) {
				const std::int64_t start = now_ns();
				const bool ok = spec::read_image(copy, image.size(), key, stored, nullptr) != nullptr;
				times.push_back(ok ? static_cast<double>(now_ns() - start) : -1e9);
			}
			lesh::tl::free(copy);
			in_memory = median(times) / 1000.0;
		}
		const double db_map = db_hit(command, key, true);
		const double db_read = db_hit(command, key, false);
		std::printf("%-12s %8zu %7.1fus %7.1fus %7.1fus | %7.1fus %7.1fus %7.1fus %7.1fus %7.1fus\n",
		            command.c_str(), image.size(), cold, miss, hit, load, file_map, db_map, db_read,
		            in_memory);
	}
	std::printf("database: %zu entries, %zu bytes\n", images.size(), db.size());
	return 0;
}

} // namespace

std::size_t heap_in_use() {
#ifdef __APPLE__
	return ::mstats().bytes_used;
#else
	return 0;
#endif
}

// A made-up history of `count` different lines over 60 directories, counted the
// way the session does it: the first slice, then the steps. Then what an opening
// and its ranking add to a Tab.
int usage(std::size_t count) {
	struct made_up final : lesh::ui::history_source {
		std::vector<std::string> lines;
		std::vector<std::string> places;
		void for_each_newest_first(lesh::tl::function_ref<bool(std::string_view)>) const override {}
		struct cursor final : lesh::ui::history_cursor {
			const made_up* over = nullptr;
			std::size_t at = 0;
			bool next(std::string_view&) override { return false; }
			bool next_item(item& entry) override {
				if (at == over->lines.size())
					return false;
				entry = {over->lines[at], over->places[at * 7 % over->places.size()], false,
				         1'700'000'000 + at * 60, 0, -1};
				++at;
				return true;
			}
		};
		lesh::tl::unique<lesh::ui::history_cursor> open_cursor() const override {
			lesh::tl::unique<cursor> made = lesh::tl::make_unique<cursor>();
			made->over = this;
			return made;
		}
	} history;
	for (int i = 0; i < 60; ++i)
		history.places.push_back("/Users/somebody/projects/thing" + std::to_string(i));
	static constexpr const char* kShapes[] = {
		"git commit -m 'the change number %zu'", "git checkout feature-%zu",
		"vim src/module/file%zu.cpp", "cd ../thing%zu && ls -la",
		"docker compose -f ops/%zu.yml up -d", "grep -rn needle%zu src | head -20 | sort -u",
		"FOO=%zu sudo systemctl restart nginx", "for f in *.%zu; do echo $(basename $f) >> out; done",
		"./tool%zu --verbose --output=x", "curl -sS https://example.com/%zu | jq .data",
	};
	for (std::size_t i = 0; i < count; ++i) {
		char line[160];
		std::snprintf(line, sizeof line, kShapes[i % std::size(kShapes)], i);
		history.lines.emplace_back(line);
	}

	lesh::ui::completion_usage usage;
	usage.attach(&history, nullptr);
	const std::size_t before = heap_in_use();
	std::int64_t start = now_ns();
	usage.begin("", false, history.places[0], nullptr);
	const std::int64_t first = now_ns() - start;
	std::int64_t total = first;
	std::vector<std::int64_t> steps;
	while (usage.working()) {
		start = now_ns();
		usage.step(nullptr);
		steps.push_back(now_ns() - start);
		total += steps.back();
	}
	std::sort(steps.begin(), steps.end());
	const auto size = usage.size();
	std::printf("%zu lines: %.1f ms in all, the first slice %.2f ms, a step %.0f us (longest %.0f)\n",
	            count, total / 1e6, first / 1e6, steps.empty() ? 0.0 : steps[steps.size() / 2] / 1e3,
	            steps.empty() ? 0.0 : steps.back() / 1e3);
	std::printf("  %zu names and first words, %zu tallies, %.1f MiB of heap\n", size.subjects,
	            size.tallies, static_cast<double>(heap_in_use() - before) / (1024.0 * 1024.0));

	// A letter in the open list, and a Backspace past what it was gathered for.
	for (const bool ranked : {false, true}) {
		runner r{true, true};
		if (ranked)
			r.completer->set_usage(&usage);
		lesh::ui::completion_refilter rows;
		completion_result answer;
		completion_query query{"g", 1};
		query.popup = query.automatic = query.follows = true;
		r.completer->complete(query, answer);
		completion_query longer = query;
		longer.buffer = "gi";
		longer.cursor = 2;
		const double letter =
			ns_per(20000, [&] { (void)r.completer->refilter(longer, answer, rows); });
		query.held = query.open = true;
		const double wider = ns_per(2000, [&] { r.completer->complete(query, answer); });
		std::printf("  a key in the open list, %s: a letter %.2f us, a Backspace %.1f us\n",
		            ranked ? "ranked" : "plain", letter / 1e3, wider / 1e3);
	}
	for (const char* line : {"g", "git c", "git "}) {
		runner r{true, true};
		r.complete(line);
		const double plain = ns_per(2000, [&] { r.complete(line); });
		r.completer->set_usage(&usage);
		// Each of these is a new opening: what a key in an open list never pays.
		const double ranked = ns_per(2000, [&] { r.complete(line); });
		std::printf("  Tab after '%s': %.1f us, ranked %.1f us (%zu candidates)\n", line, plain / 1e3,
		            ranked / 1e3, r.result.candidates.size());
	}
	return 0;
}

// #464: git's options. The first Tab builds the subcommand - with git's answer
// when `$XDG_CACHE_HOME` or `$HOME` has it cached - and the rest walk it.
int git_options() {
	for (const char* line : {"git ", "git commit --", "git commit --am", "git log --", "git diff --",
	                         "git stash push --", "git switch "}) {
		double first = 0;
		constexpr int kSessions = 50;
		for (int i = 0; i < kSessions; ++i) {
			runner fresh{true, true};
			first += ns_per(1, [&] { fresh.complete(line); });
		}
		runner r{true, true};
		r.complete(line);
		const double warm = ns_per(5000, [&] { r.complete(line); });
		lesh::ui::completion_refilter rows;
		completion_result answer;
		completion_query query{line, std::strlen(line)};
		query.popup = query.automatic = query.follows = true;
		r.completer->complete(query, answer);
		const std::string longer = std::string{line} + "s";
		completion_query next = query;
		next.buffer = longer;
		next.cursor = longer.size();
		const double letter = ns_per(20000, [&] { (void)r.completer->refilter(next, answer, rows); });
		std::printf("%-20s first %6.1f us  again %5.1f us  a letter in the open list %5.2f us  (%zu)\n",
		            line, first / kSessions / 1e3, warm / 1e3, letter / 1e3, answer.candidates.size());
	}
	return 0;
}

int main(int argc, char** argv) {
	if (argc == 1)
		return all();
	const std::string_view mode = argv[1];
	if (mode == "classify" && argc == 5) {
		const bool cached = std::strcmp(argv[4], "cached") == 0;
		runner r{cached};
		const std::size_t n = std::strtoull(argv[3], nullptr, 10);
		const double ns = ns_per(n, [&] { r.classify(argv[2], cached); });
		report("highlight exists-check", cached, ns, r, n);
		return 0;
	}
	if (mode == "tab" && argc == 5) {
		const bool cached = std::strcmp(argv[4], "cached") == 0;
		runner r{cached};
		const std::size_t n = std::strtoull(argv[3], nullptr, 10);
		const double ns = ns_per(n, [&] { r.complete(argv[2]); });
		report("Tab on command prefix", cached, ns, r, n);
		return 0;
	}
	if (mode == "list" && argc == 6) {
		const bool cached = std::strcmp(argv[5], "cached") == 0;
		runner r{cached};
		const std::string line = std::string{"ls "} + argv[2] + "/" + argv[3];
		const std::size_t n = std::strtoull(argv[4], nullptr, 10);
		const double ns = ns_per(n, [&] { r.complete(line); });
		report("Tab in a directory", cached, ns, r, n);
		return 0;
	}
	if (mode == "line" && argc == 5) {
		const bool cached = std::strcmp(argv[4], "cached") == 0;
		runner r{cached, true};
		const std::size_t n = std::strtoull(argv[3], nullptr, 10);
		const double ns = ns_per(n, [&] { r.complete(argv[2]); });
		report("Tab with the registry", cached, ns, r, n);
		return 0;
	}
	if (mode == "usage" && argc == 3)
		return usage(std::strtoull(argv[2], nullptr, 10));
	if (mode == "git")
		return git_options();
	if (mode == "fish")
		return fish(argc > 2 ? argv[2] : nullptr);
	if (mode == "fishcache" && argc >= 4)
		return fish_cache(argv[2], argv[3], argc - 4, argv + 4);
	std::fprintf(stderr,
	             "usage: lesh_completion_bench [classify <name> <n> | tab <prefix> <n> | "
	             "list <dir> <prefix> <n>] uncached|cached\n");
	return 2;
}
