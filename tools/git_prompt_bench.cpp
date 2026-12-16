// The git prompt's per-render cost, uncached and cached, and how long a change
// takes to reach the cache (#247). Timings are only meaningful in release.
//
//   lesh_git_prompt_bench <dir> [iterations]        both costs, ns per render
//   lesh_git_prompt_bench <dir> <n> uncached|cached one of them, for `time -l`
//   lesh_git_prompt_bench --latency <repo> [trials] rename-to-readable latency
//
// The latency mode needs a repository whose HEAD it may rewrite: each trial
// forks a child that renames a prepared file over `.git/HEAD`, the way git
// writes it, and reports when it did; the parent is blocked in `poll` on the
// cache's watch and reports when it woke. It then reads through the cache once
// and checks the new branch is the answer.

#include "leshnici/prompt/git_head.h"

#include <poll.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

using lesh::leshnici::prompt::git_head;
using lesh::leshnici::prompt::git_head_cache;
using lesh::leshnici::prompt::read_git_head;

namespace {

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

int costs(const std::string& dir, std::size_t n, const char* only) {
	const bool both = only == nullptr;
	std::size_t found = 0;
	if (both || std::strcmp(only, "uncached") == 0) {
		const double ns = ns_per(n, [&] { found += read_git_head(dir).found ? 1 : 0; });
		std::printf("uncached read_git_head   %10.0f ns/render\n", ns);
	}
	if (both || std::strcmp(only, "cached") == 0) {
		git_head_cache cache;
		(void)cache.read(dir);
		const std::size_t walked = cache.resolves();
		const double ns = ns_per(n, [&] { found += cache.read(dir).found ? 1 : 0; });
		std::printf("cached   git_head_cache  %10.0f ns/render  (watching=%d, walks during=%zu)\n",
		            ns, cache.watching() ? 1 : 0, cache.resolves() - walked);
	}
	(void)found;
	return 0;
}

int latency(const std::string& repo, int trials) {
	const std::string head = repo + "/.git/HEAD";
	const std::string staged = repo + "/.git/HEAD.bench";
	git_head_cache cache;
	std::vector<double> wake_us, answer_us;
	for (int i = 0; i < trials; ++i) {
		const std::string want = (i % 2 == 0) ? "bench-a" : "bench-b";
		// Staged BEFORE the read: creating it is an entry in the gitdir, and the
		// read is what consumes that event, so the poll below waits for the
		// rename alone.
		{
			std::ofstream out{staged, std::ios::trunc};
			out << "ref: refs/heads/" << want << "\n";
		}
		(void)cache.read(repo);
		(void)cache.read(repo);
		if (!cache.watching()) {
			std::fprintf(stderr, "no watch on %s\n", repo.c_str());
			return 1;
		}
		int report[2];
		if (::pipe(report) != 0)
			return 1;
		const pid_t child = ::fork();
		if (child == 0) {
			::usleep(2000);  // let the parent block first
			const std::int64_t at = now_ns();
			if (::rename(staged.c_str(), head.c_str()) != 0)
				::_exit(1);
			(void)::write(report[1], &at, sizeof(at));
			::_exit(0);
		}
		pollfd watch{cache.watch_fd(), POLLIN, 0};
		(void)::poll(&watch, 1, 5000);
		const std::int64_t woke = now_ns();
		const git_head& answer = cache.read(repo);
		const std::int64_t answered = now_ns();
		std::int64_t renamed = 0;
		(void)::read(report[0], &renamed, sizeof(renamed));
		int status = 0;
		(void)::waitpid(child, &status, 0);
		::close(report[0]);
		::close(report[1]);
		if (answer.branch != want) {
			std::fprintf(stderr, "trial %d: answered %s, wanted %s, woke-renamed=%lld ns, hits=%zu resolves=%zu\n", i, answer.branch.c_str(),
			             want.c_str(), static_cast<long long>(woke - renamed), cache.hits(), cache.resolves());
			return 1;
		}
		wake_us.push_back(static_cast<double>(woke - renamed) / 1000.0);
		answer_us.push_back(static_cast<double>(answered - renamed) / 1000.0);
	}
	const auto median = [](std::vector<double> v) {
		std::sort(v.begin(), v.end());
		return v[v.size() / 2];
	};
	const auto worst = [](const std::vector<double>& v) {
		return *std::max_element(v.begin(), v.end());
	};
	std::printf("rename -> watch readable   median %8.1f us  max %8.1f us  (%d trials)\n",
	            median(wake_us), worst(wake_us), trials);
	std::printf("rename -> new answer read  median %8.1f us  max %8.1f us\n", median(answer_us),
	            worst(answer_us));
	return 0;
}

} // namespace

int main(int argc, char** argv) {
	if (argc >= 3 && std::strcmp(argv[1], "--latency") == 0)
		return latency(argv[2], argc >= 4 ? std::atoi(argv[3]) : 50);
	if (argc < 2) {
		std::fprintf(stderr, "usage: %s <dir> [iterations [uncached|cached]]\n", argv[0]);
		return 2;
	}
	const std::size_t n = argc >= 3 ? static_cast<std::size_t>(std::atol(argv[2])) : 20000;
	return costs(argv[1], n, argc >= 4 ? argv[3] : nullptr);
}
