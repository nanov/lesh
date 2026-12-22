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
	double total_ns = 0;
	std::printf("%-14s %7s %9s %6s %6s %5s %7s %5s %5s %5s %5s %6s %5s\n", "command", "bytes", "compile",
	            "lines", "mapped", "(-n)", "partial", "cond", "expn", "other", "nodes", "%mapd", "#308");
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
			(void)lesh::ui::compile_fish_completions(command, source, &before, false);
			total_before += before.mapped;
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
			const unsigned ours = coverage.lines - coverage.other;
			std::printf("%-14s %7zu %7.1fus %6u %6u %5u %7u %5u %5u %5u %5u %5.0f%% %5u%s\n", command.c_str(),
			            source.size(), ns / 1000.0, coverage.lines, coverage.mapped,
			            coverage.with_condition, coverage.partial, coverage.condition,
			            coverage.expansion, coverage.other, coverage.nodes,
			            ours == 0 ? 0.0 : 100.0 * coverage.mapped / ours, before.mapped,
			            yields ? "" : "  (nothing)");
		}
	}
	const unsigned ours = total.lines - total.other;
	std::printf("%zu files, %zu yield a spec; %u lines: %u mapped (%u through a condition), %u partial, "
	            "%u condition, %u expansion, %u other; %.0f%% of their own mapped (#308: %zu lines); mean compile %.1f us\n",
	            files, usable, total.lines, total.mapped, total.with_condition, total.partial,
	            total.condition, total.expansion, total.other,
	            ours == 0 ? 0.0 : 100.0 * total.mapped / ours, total_before,
	            files == 0 ? 0.0 : total_ns / static_cast<double>(files) / 1000.0);
	return 0;
}

} // namespace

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
	if (mode == "fish")
		return fish(argc > 2 ? argv[2] : nullptr);
	std::fprintf(stderr,
	             "usage: lesh_completion_bench [classify <name> <n> | tab <prefix> <n> | "
	             "list <dir> <prefix> <n>] uncached|cached\n");
	return 2;
}
