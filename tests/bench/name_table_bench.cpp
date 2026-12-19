// name_table against ankerl::unordered_dense and std::unordered_map (#350
// stage 2). Release numbers only: build/release/lesh_name_table_bench.
//
// The shapes are the variable table's: a table of about 120 names (an
// environment plus the shell's seeds), and
//
//   hit      20 distinct names read in turn, the #322 "loop reads 20 variables"
//   miss     20 names that are not there (`local` of a fresh name, LINENO)
//   churn    insert and erase one name, `local x` in a called function
//   build    an empty table filled with 120 names and dropped, startup
//   hit10k   the hit loop over a table of 10,000 names
//
// Every table maps a name to a std::string value and is asked by string_view,
// so the three differ in their index and their storage, not in what they hold.
// ankerl keeps its values in the array it rehashes and swaps the last into an
// erased place, which is why shell_state cannot use it as it stands: see
// leshtl/name_table.h. It is here as the speed to beat.
//
// ankerl::unordered_dense is MIT and lives under tests/third_party/: a
// comparator for the bench, never a dependency of src/.

#include "leshtl/name_table.h"

#include <ankerl/unordered_dense.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace {

struct ankerl_hash {
	using is_transparent = void;
	using is_avalanching = void;
	[[nodiscard]] auto operator()(std::string_view s) const noexcept -> uint64_t {
		return ankerl::unordered_dense::hash<std::string_view>{}(s);
	}
};

struct std_hash {
	using is_transparent = void;
	[[nodiscard]] size_t operator()(std::string_view s) const noexcept {
		return std::hash<std::string_view>{}(s);
	}
};

using ankerl_map = ankerl::unordered_dense::map<std::string, std::string, ankerl_hash, std::equal_to<>>;
using std_map = std::unordered_map<std::string, std::string, std_hash, std::equal_to<>>;
using tl_table = lesh::tl::name_table<std::string>;

// An environment's worth of names, of an environment's lengths.
std::vector<std::string> environment_names(size_t count) {
	static const char* const real[] = {
		"PATH", "HOME", "USER", "SHELL", "TERM", "LANG", "PWD", "OLDPWD", "LOGNAME", "TMPDIR",
		"EDITOR", "PAGER", "LC_ALL", "LC_CTYPE", "COLORTERM", "TERM_PROGRAM",
		"TERM_PROGRAM_VERSION", "XPC_FLAGS", "XPC_SERVICE_NAME", "SSH_AUTH_SOCK",
		"__CF_USER_TEXT_ENCODING", "HOMEBREW_PREFIX", "HOMEBREW_CELLAR", "HOMEBREW_REPOSITORY",
		"MANPATH", "INFOPATH", "IFS", "PS1", "PS2", "PS4", "OPTIND", "PPID", "UID", "EUID",
		"GID", "EGID"};
	std::vector<std::string> names(std::begin(real), std::end(real));
	for (size_t i = names.size(); i < count; ++i)
		names.push_back("SOME_EXPORTED_SETTING_" + std::to_string(i));
	names.resize(count);
	return names;
}

std::vector<std::string> loop_names(const char* prefix) {
	static const char* const base[] = {"i", "x", "n", "line", "count", "total", "idx", "name",
	                                   "file", "dir", "acc", "tmp", "res", "key", "val",
	                                   "first", "last", "step", "limit", "flag"};
	std::vector<std::string> names;
	for (const char* b : base)
		names.push_back(std::string(prefix) + b);
	return names;
}

// The three tables behind one face.
template <typename Table>
struct ops;

template <>
struct ops<tl_table> {
	static void put(tl_table& t, std::string_view k, std::string_view v) { t.try_emplace(k, v); }
	static const std::string* get(const tl_table& t, std::string_view k) { return t.find(k); }
	static void drop(tl_table& t, std::string_view k) { t.erase(k); }
};

template <typename Map>
struct map_ops {
	static void put(Map& t, std::string_view k, std::string_view v) {
		t.try_emplace(std::string(k), v);
	}
	static const std::string* get(const Map& t, std::string_view k) {
		const auto it = t.find(k);
		return it == t.end() ? nullptr : &it->second;
	}
	static void drop(Map& t, std::string_view k) {
		const auto it = t.find(k);
		if (it != t.end())
			t.erase(it);
	}
};
template <>
struct ops<ankerl_map> : map_ops<ankerl_map> {};
template <>
struct ops<std_map> : map_ops<std_map> {};

volatile size_t g_sink = 0;

template <typename Work>
double best_ns_per_op(size_t ops_count, Work&& work) {
	double best = 1e30;
	for (int rep = 0; rep < 7; ++rep) {
		const auto start = std::chrono::steady_clock::now();
		work();
		const auto took = std::chrono::steady_clock::now() - start;
		best = std::min(best, std::chrono::duration<double, std::nano>(took).count() /
		                          static_cast<double>(ops_count));
	}
	return best;
}

template <typename Table>
void fill(Table& t, const std::vector<std::string>& names) {
	for (const std::string& n : names)
		ops<Table>::put(t, n, "a value of an ordinary length");
}

template <typename Table>
double hit(size_t table_size) {
	Table t;
	fill(t, environment_names(table_size));
	const auto names = loop_names("");
	fill(t, names);
	const std::vector<std::string_view> keys(names.begin(), names.end());
	constexpr size_t kRounds = 500000;
	return best_ns_per_op(kRounds * keys.size(), [&] {
		size_t sum = 0;
		for (size_t r = 0; r < kRounds; ++r)
			for (const std::string_view k : keys)
				sum += ops<Table>::get(t, k)->size();
		g_sink = sum;
	});
}

template <typename Table>
double miss() {
	Table t;
	fill(t, environment_names(120));
	const auto names = loop_names("absent_");
	const std::vector<std::string_view> keys(names.begin(), names.end());
	constexpr size_t kRounds = 500000;
	return best_ns_per_op(kRounds * keys.size(), [&] {
		size_t sum = 0;
		for (size_t r = 0; r < kRounds; ++r)
			for (const std::string_view k : keys)
				sum += ops<Table>::get(t, k) == nullptr;
		g_sink = sum;
	});
}

template <typename Table>
double churn() {
	Table t;
	fill(t, environment_names(120));
	constexpr size_t kRounds = 2000000;
	return best_ns_per_op(kRounds, [&] {
		for (size_t r = 0; r < kRounds; ++r) {
			ops<Table>::put(t, "x", "1");
			ops<Table>::drop(t, "x");
		}
		g_sink = t.size();
	});
}

template <typename Table>
double build() {
	const auto names = environment_names(120);
	constexpr size_t kRounds = 20000;
	return best_ns_per_op(kRounds, [&] {
		for (size_t r = 0; r < kRounds; ++r) {
			Table t;
			fill(t, names);
			g_sink = t.size();
		}
	});
}

template <typename Table>
void row(const char* name) {
	std::printf("%-26s %8.2f %8.2f %8.2f %10.1f %8.2f\n", name, hit<Table>(120), miss<Table>(),
	            churn<Table>(), build<Table>(), hit<Table>(10000));
}

} // namespace

int main() {
	std::printf("ns per operation, best of 7 (build: per table of 120 names)\n");
	std::printf("%-26s %8s %8s %8s %10s %8s\n", "", "hit", "miss", "churn", "build", "hit10k");
	row<tl_table>("lesh::tl::name_table");
	row<ankerl_map>("ankerl::unordered_dense");
	row<std_map>("std::unordered_map");
	return 0;
}
