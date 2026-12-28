#include "runtime/glob.h"

#include "leshtl/small_string.h"
#include "leshtl/vector.h"
#include "runtime/cooperation.h"
#include "runtime/expander.h"
#include "runtime/pattern.h"
#include "runtime/zpattern.h"
#include "substrate/numeric.h"
#include "substrate/shell_name.h"

#include <algorithm>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <grp.h>
#include <pwd.h>
#include <sys/stat.h>
#include <tuple>
#include <unistd.h>
#include <utility>

namespace lesh::runtime {

namespace {

// Every list of pathnames below is a run of views into the CALLER's arena, and
// every view is NUL-terminated just past its end, so a directory in it goes to
// opendir, and a candidate to lstat or stat, exactly as it stands. A pathname is
// written once, where it will be read: no std::string per entry, no second
// vector holding `dir + name`, and no third copy into the arena at the end
// (#292).
using path_list = tl::arena_array<std::string_view>;

// Copies `text` into the arena, NUL-terminated, so the view outlives this call.
//
// Into the CALLER's block owner, not the arena directly: a matched pathname is
// pushed into `out` and read long after this returns, and past the arena's
// boundary the copy is a `malloc` block somebody has to free (#226).
std::string_view intern(tl::arena_blocks& blocks, std::string_view text) {
	char* block = blocks.take(text.size() + 1, 1);
	if (!text.empty())
		std::memcpy(block, text.data(), text.size());
	block[text.size()] = '\0';
	return {block, text.size()};
}

glob_reply qualifiers_hold(const glob_qualifiers& q, const char* path, time_t now,
                           tl::vector<tl::small_string>& replies);

// QUALIFIERS THAT ASK ONLY WHAT KIND OF FILE IT IS (#334), `*(.)` and `*(/)`: the
// directory entry says it, and an `lstat` for each file is most of the glob's
// time. `test` null where they ask more.
struct kind_test {
	const glob_qualifiers* test = nullptr;

	explicit kind_test(const glob_qualifiers* q) noexcept {
		if (q == nullptr || q->count == 0 || q->has_code)
			return;
		for (uint8_t i = 0; i < q->count; ++i)
			if (std::string_view{"/.@=p%"}.find(q->tests[i].kind) == std::string_view::npos)
				return;
		test = q;
	}

	[[nodiscard]] bool holds(uint8_t type, const char* path) const {
		if (type == DT_UNKNOWN || (type == DT_LNK && follows())) {
			tl::vector<tl::small_string> none;
			return qualifiers_hold(*test, path, 0, none) == glob_reply::keep;
		}
		for (uint8_t g = 0; g < test->groups; ++g) {
			bool all = true;
			for (uint8_t i = 0; i < test->count && all; ++i)
				if (test->tests[i].group == g)
					all = is(test->tests[i].kind, type) != test->tests[i].negate;
			if (all)
				return true;
		}
		return false;
	}

private:
	[[nodiscard]] bool follows() const noexcept {
		for (uint8_t i = 0; i < test->count; ++i)
			if (test->tests[i].follow)
				return true;
		return false;
	}
	[[nodiscard]] static bool is(char kind, uint8_t type) noexcept {
		switch (kind) {
		case '/': return type == DT_DIR;
		case '.': return type == DT_REG;
		case '@': return type == DT_LNK;
		case '=': return type == DT_SOCK;
		case 'p': return type == DT_FIFO;
		default: return type == DT_CHR || type == DT_BLK;
		}
	}
};

// One path component to match names against, and where the paths go.
struct component_match {
	tl::arena_blocks& blocks;
	std::string_view separators;  // the run that followed it in the word
	bool is_last;
	bool dots;
	bool dot_dirs;
	const kind_test* kinds;  // null: nothing is asked of the file
	path_list& results;
	const prepared_pattern pattern;

	component_match(tl::arena_blocks& into, std::string_view component, std::string_view run,
	                bool last, bool dotted, path_list& out, uint8_t dialect, bool with_dot_dirs,
	                const kind_test* tests = nullptr)
		: blocks(into), separators(run), is_last(last), dots(dotted), dot_dirs(with_dot_dirs),
		  kinds(tests != nullptr && tests->test != nullptr ? tests : nullptr), results(out),
		  pattern(prepare_pattern(component, dialect)) {}

	// Appends `dir`, the entry's name and the separators, if the name matches.
	[[gnu::always_inline]] void offer(std::string_view dir, const dirent* entry) const {
		const std::string_view name{entry->d_name};
		// A leading period must be matched explicitly - and even then `.` and
		// `..` are never returned: `.*` and `.?` would otherwise name the
		// directory itself and its parent, which is how `rm -rf .*` reaches up a
		// level. bash 5.2's default (globskipdots) and zsh's; dash returns both
		// (#273).
		const bool dot_dir = name == "." || name == "..";
		if (dot_dir && !dot_dirs)
			return;
		if (!pattern_match(pattern, name, /*period_is_special=*/!dots || dot_dir))
			return;
		if (!is_last && entry->d_type != DT_DIR && entry->d_type != DT_LNK && entry->d_type != DT_UNKNOWN)
			return;
		const size_t length = dir.size() + name.size() + separators.size();
		char* path = blocks.take(length + 1, 1);
		std::memcpy(path, dir.data(), dir.size());
		std::memcpy(path + dir.size(), name.data(), name.size());
		std::memcpy(path + dir.size() + name.size(), separators.data(), separators.size());
		path[length] = '\0';
		if (kinds != nullptr && !kinds->holds(entry->d_type, path)) [[unlikely]]
			return;
		results.push({path, length});
	}
};

// Expands one path component against a directory, appending full paths. `dir` is
// empty or ends in the word's own separator run, which is kept as written.
void expand_component(std::string_view dir, const component_match& match) {
	DIR* handle = opendir(dir.empty() ? "." : dir.data());
	if (handle == nullptr)
		return;
	const component_match mine = match;  // a local's fields stay in registers
	while (const dirent* entry = readdir(handle))
		mine.offer(dir, entry);
	closedir(handle);
}

// zsh's `**/` and `***/`: `dir` itself and every directory below it, each
// ending in `/`, appended to `into`. Breadth first over `into` itself, so the
// walk needs no stack of its own. `**` does not descend through a link and
// `***` does; a directory whose name starts with `.` is entered only under
// globdots, as zsh does.
//
// `last` is the word's last component, when that is what follows: its matches are
// taken in the same read of each directory (#334), in the order a second read of
// all of `into` would have found them.
//
// `only` is what the names of `(pattern/)#` must match, and `itself` false is
// `(pattern/)##`: not `dir`, which it needs one directory below.
void expand_recursive(tl::arena_blocks& blocks, std::string_view dir, bool dots, bool follow,
                      path_list& into, const component_match* last = nullptr,
                      const prepared_pattern* only = nullptr, bool itself = true) {
	const size_t start = into.size();
	into.push(dir);
	for (size_t i = start; i < into.size(); ++i) {
		const std::string_view parent = into[i];
		DIR* handle = opendir(parent.empty() ? "." : parent.data());
		if (handle == nullptr)
			continue;
		while (const dirent* entry = readdir(handle)) {
			if (last != nullptr && (itself || i != start))
				last->offer(parent, entry);
			const std::string_view name{entry->d_name};
			if (name == "." || name == ".." || (!dots && name[0] == '.' && only == nullptr))
				continue;
			if (only != nullptr && !pattern_match(*only, name, /*period_is_special=*/!dots))
				continue;
			const bool check = entry->d_type == DT_UNKNOWN || (follow && entry->d_type == DT_LNK);
			if (entry->d_type != DT_DIR && !check)
				continue;
			const size_t length = parent.size() + name.size() + 1;
			char* path = blocks.take(length + 1, 1);
			std::memcpy(path, parent.data(), parent.size());
			std::memcpy(path + parent.size(), name.data(), name.size());
			path[length - 1] = '\0';
			if (check) {
				struct stat st;
				if ((follow ? ::stat(path, &st) : ::lstat(path, &st)) != 0 || !S_ISDIR(st.st_mode))
					continue;
			}
			path[length - 1] = '/';
			path[length] = '\0';
			into.push({path, length});
		}
		closedir(handle);
	}
	if (!itself) {
		std::copy(into.begin() + start + 1, into.end(), into.begin() + start);
		into.truncate(into.size() - 1);
	}
}

// zsh's `(name/)#`, whose name is no pattern: `dir`, `dir` + `name/`, and so on
// as far as there are such directories, links included.
void expand_repeated_name(tl::arena_blocks& blocks, std::string_view dir, std::string_view name,
                          bool itself, path_list& into) {
	if (itself)
		into.push(dir);
	for (;;) {
		char* const path = blocks.take(dir.size() + name.size() + 2, 1);
		std::memcpy(path, dir.data(), dir.size());
		size_t length = dir.size() + remove_pattern_escapes(name, path + dir.size());
		path[length++] = '/';
		path[length] = '\0';
		struct stat st;
		if (::stat(path, &st) != 0 || !S_ISDIR(st.st_mode))
			return;
		if (name == "." || name == "..") {
			// `./` is where it was, and so is `../` at the root.
			struct stat before;
			if (::stat(dir.empty() ? "." : dir.data(), &before) != 0 ||
			    (dir.empty() ? false : before.st_ino == st.st_ino && before.st_dev == st.st_dev))
				return;
		}
		dir = {path, length};
		into.push(dir);
	}
}

// bash's globstar with `**` last: every file and directory below `dir`, as
// paths, directories without a slash - and `dir` itself where the word named
// one: `a/**` begins with `a/`, and `*/**` with `a`, a name the walk `found`.
void expand_everything(tl::arena_blocks& blocks, std::string_view dir, bool found, bool dots,
                       path_list& into) {
	if (!dir.empty()) {
		struct stat st;
		if (::stat(dir.data(), &st) != 0 || !S_ISDIR(st.st_mode))
			return;
		into.push(found ? intern(blocks, dir.substr(0, dir.find_last_not_of('/') + 1)) : dir);
	}
	path_list dirs{blocks.pool(), 0};
	const component_match all{blocks, "*", "", true, dots, into, 0, false};
	expand_recursive(blocks, dir, dots, false, dirs, &all);
}

// The top-level `~` of an extendedglob pattern, or npos: what follows it is
// matched against each whole pathname the part before it found.
size_t exclusion_at(std::string_view p) noexcept {
	int depth = 0;
	for (size_t i = 0; i < p.size(); ++i) {
		const char c = p[i];
		if (c == '\\') {
			++i;
			continue;
		}
		if (c == '[') {
			size_t past = i;
			bool well_formed = true;
			std::ignore = pattern_detail::bracket(p, past, 0, well_formed);
			if (well_formed)
				i = past - 1;
			continue;
		}
		if (c == '(')
			++depth;
		else if (c == ')' && depth > 0)
			--depth;
		else if (c == '~' && depth == 0 && i > 0)
			return i;
	}
	return std::string_view::npos;
}

// `f`'s specification against a file's mode: `644`, `=644`, `-22`, `+111` with
// `?` for any digit, or a list of chmod's symbolic clauses.
bool mode_holds(std::string_view spec, mode_t mode) noexcept {
	mode &= 07777;
	size_t i = 0;
	while (i < spec.size()) {
		const size_t end = std::min(spec.find(',', i), spec.size());
		std::string_view clause = spec.substr(i, end - i);
		i = end + 1;
		if (clause.empty())
			return false;
		mode_t who = 0;
		size_t at = 0;
		for (; at < clause.size() && std::string_view{"ugoa"}.find(clause[at]) != std::string_view::npos; ++at)
			who |= clause[at] == 'u' ? 04700 : clause[at] == 'g' ? 02070
			     : clause[at] == 'o' ? 01007 : 07777;
		if (who == 0)
			who = 07777;
		const char op = at < clause.size() && std::string_view{"+-="}.find(clause[at]) != std::string_view::npos
		                    ? clause[at++] : '=';
		mode_t bits = 0;
		mode_t mask = 0;  // what `=` compares
		if (at < clause.size() && ((clause[at] >= '0' && clause[at] <= '7') || clause[at] == '?')) {
			for (; at < clause.size(); ++at) {
				const char d = clause[at];
				if (d != '?' && (d < '0' || d > '7'))
					return false;
				bits = static_cast<mode_t>(bits << 3 | (d == '?' ? 0 : d - '0'));
				mask = static_cast<mode_t>(mask << 3 | (d == '?' ? 0 : 7));
			}
			if (clause.find('?') == std::string_view::npos)
				mask = 07777;
		} else {
			for (; at < clause.size(); ++at) {
				switch (clause[at]) {
				case 'r': bits |= 0444; break;
				case 'w': bits |= 0222; break;
				case 'x': bits |= 0111; break;
				case 's': bits |= 06000; break;
				case 't': bits |= 01000; break;
				default: return false;
				}
			}
			bits &= who;
			mask = who & 0777;
		}
		if (op == '+' ? (mode & bits) != bits : op == '-' ? (mode & bits) != 0
		                                                  : (mode & mask) != (bits & mask))
			return false;
	}
	return true;
}

// One qualifier's test of a file. `st` is lstat's answer, or stat's after `-`.
bool qualifier_holds(const glob_qualifiers::test& t, const struct stat& st, const char* path,
                     time_t now) noexcept {
	const mode_t m = st.st_mode;
	const auto compare = [&](int64_t v) {
		return t.cmp < 0 ? v < t.value : t.cmp > 0 ? v > t.value : v == t.value;
	};
	const auto age = [&](time_t when) { return compare((now - when) / t.unit); };
	switch (t.kind) {
	case '/': return S_ISDIR(m);
	case '.': return S_ISREG(m);
	case '@': return S_ISLNK(m);
	case '=': return S_ISSOCK(m);
	case 'p': return S_ISFIFO(m);
	case '%': return S_ISCHR(m) || S_ISBLK(m);
	case '*': return S_ISREG(m) && (m & 0111) != 0;
	case 'r': return (m & S_IRUSR) != 0;
	case 'w': return (m & S_IWUSR) != 0;
	case 'x': return (m & S_IXUSR) != 0;
	case 'A': return (m & S_IRGRP) != 0;
	case 'I': return (m & S_IWGRP) != 0;
	case 'E': return (m & S_IXGRP) != 0;
	case 'R': return (m & S_IROTH) != 0;
	case 'W': return (m & S_IWOTH) != 0;
	case 'X': return (m & S_IXOTH) != 0;
	case 's': return (m & S_ISUID) != 0;
	case 'S': return (m & S_ISGID) != 0;
	case 't': return (m & S_ISVTX) != 0;
	case 'U': return st.st_uid == ::geteuid();
	case 'G': return st.st_gid == ::getegid();
	case 'u': return st.st_uid == static_cast<uid_t>(t.value);
	case 'g': return st.st_gid == static_cast<gid_t>(t.value);
	case 'd': return st.st_dev == static_cast<dev_t>(t.value);
	case 'l': return compare(static_cast<int64_t>(st.st_nlink));
	case 'f': return mode_holds(t.code, m);
	case 'L': return compare((static_cast<int64_t>(st.st_size) + t.unit - 1) / t.unit);
	case 'm': return age(st.st_mtime);
	case 'a': return age(st.st_atime);
	case 'c': return age(st.st_ctime);
	case 'F': {
		if (!S_ISDIR(m))
			return false;
		DIR* handle = opendir(path);
		if (handle == nullptr)
			return false;
		bool full = false;
		while (const dirent* entry = readdir(handle)) {
			const std::string_view name{entry->d_name};
			if (name != "." && name != "..") {
				full = true;
				break;
			}
		}
		closedir(handle);
		return full;
	}
	default: return false;
	}
}

// Whether `path` passes the qualifiers' tests: every test of one `,`
// alternative, in order, so the code of an `e` sees only what the tests before
// it passed.
glob_reply qualifiers_hold(const glob_qualifiers& q, const char* path, time_t now,
                           tl::vector<tl::small_string>& replies) {
	if (q.count == 0)
		return glob_reply::keep;
	struct stat own;
	struct stat target;
	const bool have_own = ::lstat(path, &own) == 0;
	int have_target = -1;
	for (uint8_t g = 0; g < q.groups; ++g) {
		bool all = true;
		for (uint8_t i = 0; i < q.count && all; ++i) {
			const glob_qualifiers::test& t = q.tests[i];
			if (t.group != g)
				continue;
			if (t.kind == 'e') [[unlikely]] {
				const glob_reply answer =
					q.runner->run_glob_code(t.code, path, "globqual", replies);
				if (answer == glob_reply::leaving)
					return answer;
				all = (answer == glob_reply::keep) != t.negate;
				continue;
			}
			const struct stat* st = have_own ? &own : nullptr;
			if (t.follow) {
				if (have_target < 0)
					have_target = ::stat(path, &target) == 0 ? 1 : 0;
				if (have_target == 1)
					st = &target;
			}
			const bool holds = st != nullptr && qualifier_holds(t, *st, path, now);
			all = holds != t.negate;
		}
		if (all)
			return glob_reply::keep;
	}
	return glob_reply::drop;
}

bool numeric_before(std::string_view a, std::string_view b) noexcept;

struct sort_entry {
	std::string_view path;
	int64_t keys[glob_qualifiers::kMaxSorts];
	const std::string_view* texts;  // the keys of `oe`, null without one
};

// The qualifiers' tests over out[base..], and `Y`'s limit in the order the
// walk found them, as zsh's short-circuit takes the first it meets. False when
// a qualifier's code is leaving the shell. `tested`: the walk asked already.
bool filter_qualified(tl::arena_blocks& blocks, const glob_qualifiers& q,
                      tl::arena_array<std::string_view>& out, size_t base, bool tested) {
	const time_t now = ::time(nullptr);
	tl::vector<tl::small_string> replies;
	if (q.has_code) [[unlikely]] {
		// The code may leave several names for one, or another.
		tl::arena_array<std::string_view> found{blocks.pool(), out.size() - base};
		for (size_t i = base; i < out.size(); ++i) {
			replies.clear();
			const glob_reply answer = qualifiers_hold(q, out[i].data(), now, replies);
			if (answer == glob_reply::leaving) {
				q.leaving = true;
				out.truncate(base);
				return false;
			}
			if (answer == glob_reply::drop)
				continue;
			if (replies.empty())
				found.push(out[i]);
			for (const tl::small_string& reply : replies)
				found.push(intern(blocks, reply.view()));
		}
		out.truncate(base);
		for (const std::string_view name : found)
			out.push(name);
	} else if (!tested) {
		size_t kept = base;
		for (size_t i = base; i < out.size(); ++i)
			if (qualifiers_hold(q, out[i].data(), now, replies) == glob_reply::keep)
				out[kept++] = out[i];
		out.truncate(kept);
	}
	if (q.limit > 0 && out.size() - base > static_cast<size_t>(q.limit))
		out.truncate(base + static_cast<size_t>(q.limit));
	return true;
}

// The qualifiers' order and subscript, over out[base..].
void apply_qualifiers(tl::arena_blocks& blocks, const glob_qualifiers& q,
                      tl::arena_array<std::string_view>& out, size_t base) {
	const size_t n = out.size() - base;
	bool unsorted = false;
	for (uint8_t k = 0; k < q.sort_count; ++k)
		unsorted |= q.sorts[k] == 'N';
	if (q.sort_count != 0 && !unsorted && n > 1) {
		tl::arena_array<sort_entry> entries{blocks.pool(), n};
		for (size_t i = base; i < out.size(); ++i) {
			sort_entry e{out[i], {}, nullptr};
			if (q.has_code) [[unlikely]] {
				auto* const texts = reinterpret_cast<std::string_view*>(blocks.take(
					sizeof(std::string_view) * glob_qualifiers::kMaxSorts, alignof(std::string_view)));
				for (uint8_t k = 0; k < q.sort_count; ++k) {
					texts[k] = out[i];
					if (q.sorts[k] != 'e')
						continue;
					tl::vector<tl::small_string> replies;
					const glob_reply answer =
						q.runner->run_glob_code(q.sort_code[k], out[i], "globsort", replies);
					if (answer == glob_reply::leaving) {
						q.leaving = true;
						out.truncate(base);
						return;
					}
					if (!replies.empty())
						texts[k] = intern(blocks, replies[0].view());
				}
				e.texts = texts;
			}
			struct stat st;
			const bool have = ::lstat(out[i].data(), &st) == 0;
			for (uint8_t k = 0; k < q.sort_count; ++k) {
				int64_t key = 0;
				switch (q.sorts[k]) {
				case 'L': key = have ? static_cast<int64_t>(st.st_size) : 0; break;
				case 'm': key = have ? -static_cast<int64_t>(st.st_mtime) : 0; break;
				case 'a': key = have ? -static_cast<int64_t>(st.st_atime) : 0; break;
				case 'c': key = have ? -static_cast<int64_t>(st.st_ctime) : 0; break;
				case 'd': {
					int64_t depth = 0;
					for (const char c : out[i])
						depth += c == '/';
					key = -depth;
					break;
				}
				default: break;
				}
				e.keys[k] = q.descending[k] ? -key : key;
			}
			entries.push(e);
		}
		const bool numeric = q.numeric;
		std::sort(entries.begin(), entries.end(), [&](const sort_entry& a, const sort_entry& b) {
			for (uint8_t k = 0; k < q.sort_count; ++k) {
				if (q.sorts[k] == 'n' || q.sorts[k] == 'e') {
					const std::string_view x = q.sorts[k] == 'e' ? a.texts[k] : a.path;
					const std::string_view y = q.sorts[k] == 'e' ? b.texts[k] : b.path;
					const bool lt = numeric ? numeric_before(x, y) : x < y;
					const bool gt = numeric ? numeric_before(y, x) : y < x;
					if (lt != gt)
						return q.descending[k] ? gt : lt;
					continue;
				}
				if (a.keys[k] != b.keys[k])
					return a.keys[k] < b.keys[k];
			}
			return a.path < b.path;
		});
		for (size_t i = 0; i < n; ++i)
			out[base + i] = entries[i].path;
	}
	if (q.subscript) {
		const auto at = [&](int64_t v) -> int64_t {
			return v < 0 ? static_cast<int64_t>(n) + v + 1 : v;
		};
		int64_t first = at(q.first);
		int64_t last = at(q.last);
		if (first < 1)
			first = 1;
		if (last > static_cast<int64_t>(n))
			last = static_cast<int64_t>(n);
		size_t w = base;
		for (int64_t i = first; i <= last; ++i)
			out[w++] = out[base + static_cast<size_t>(i - 1)];
		out.truncate(w);
	}
}

// numericglobsort's order: bytewise, except that two runs of digits met at the
// same place compare by value - `ngs2` before `ngs10`. Equal values written
// differently compare bytewise too, as zsh's: `01` before `1`, `0` before `00`.
bool numeric_before(std::string_view a, std::string_view b) noexcept {
	const auto digit = [](char c) { return c >= '0' && c <= '9'; };
	size_t i = 0, j = 0;
	while (i < a.size() && j < b.size()) {
		if (digit(a[i]) && digit(b[j])) {
			size_t ie = i, je = j;
			while (ie < a.size() && a[ie] == '0')
				++ie;
			while (je < b.size() && b[je] == '0')
				++je;
			size_t ia = ie, jb = je;
			while (ia < a.size() && digit(a[ia]))
				++ia;
			while (jb < b.size() && digit(b[jb]))
				++jb;
			if (ia - ie != jb - je)
				return ia - ie < jb - je;
			const int c = a.substr(ie, ia - ie).compare(b.substr(je, jb - je));
			if (c != 0)
				return c < 0;
			if (ia - i != jb - j)
				return a.substr(i) < b.substr(j);
			i = ia;
			j = jb;
			continue;
		}
		if (a[i] != b[j])
			return static_cast<unsigned char>(a[i]) < static_cast<unsigned char>(b[j]);
		++i;
		++j;
	}
	return a.size() - i < b.size() - j;
}

// Where the component at `at` ends: its `/`, or npos for the last one. Under
// `whole_sets` a `/` in a `[...]` ends nothing (glob_whole_sets).
size_t component_end(std::string_view pattern, size_t at, bool whole_sets) noexcept {
	const size_t slash = pattern.find('/', at);
	if (!whole_sets || slash == std::string_view::npos) [[likely]]
		return slash;
	size_t i = pattern.find('[', at);
	if (i >= slash) [[likely]]
		return slash;
	for (i = at; i < pattern.size(); ++i) {
		if (pattern[i] == '/')
			return i;
		if (pattern[i] == '\\' && pattern.substr(i + 1, 1) != "/") {
			++i;
		} else if (pattern[i] == '[') {
			size_t past = i;
			bool well_formed = true;
			std::ignore = pattern_detail::bracket(pattern, past, 0, well_formed);
			i = well_formed ? past - 1 : i;
		}
	}
	return std::string_view::npos;
}

// zsh's `(name/)#` and `(name/)##`, where a component begins: that directory any
// number of times, one below the other, and `##` at least once. `end` is npos
// when there is none at `at`. One name, and no `~` in it: anything else with a
// `/` in a group is a bad pattern.
struct repeated_directory {
	std::string_view name;
	size_t end = std::string_view::npos;
	bool at_least_one = false;
};
repeated_directory repeated_at(std::string_view pattern, size_t at) noexcept {
	repeated_directory none;
	if (at >= pattern.size() || pattern[at] != '(') [[likely]]
		return none;
	const size_t slash = component_end(pattern, at, true);
	if (slash == std::string_view::npos || slash == at + 1 || pattern.substr(slash + 1, 2) != ")#")
		return none;
	int depth = 0;
	for (size_t i = at + 1; i < slash; ++i) {
		if (pattern[i] == '\\') {
			++i;
		} else if (pattern[i] == '[') {
			size_t past = i;
			bool well_formed = true;
			std::ignore = pattern_detail::bracket(pattern, past, 0, well_formed);
			i = well_formed ? past - 1 : i;
		} else {
			depth += pattern[i] == '(' ? 1 : pattern[i] == ')' ? -1 : 0;
			if (depth < 0)
				return none;
		}
	}
	const std::string_view name = pattern.substr(at + 1, slash - at - 1);
	if (depth != 0 || exclusion_at(name) != std::string_view::npos)
		return none;
	const bool twice = pattern.substr(slash + 3, 1) == "#";
	return {name, slash + (twice ? 4 : 3), twice};
}

// `(#i)/USR/BIN`: zsh's case flags and `(#aN)` hold for the rest of the word, and
// the walk matches one component at a time, so each later one gets them as its own
// (#486). A component of flags alone names nothing and goes.
std::string_view carry_case_flag(tl::arena_blocks& blocks, std::string_view pattern,
                                 bool whole_sets) {
	tl::small_string word;
	char flag = 0;
	std::string_view errors;
	const auto put_flags = [&] {
		if (flag != 0 && flag != 'I')
			word.append("(#").append(std::string_view{&flag, 1}).push_back(')');
		if (!errors.empty() && errors != "0")
			word.append("(#a").append(errors).push_back(')');
	};
	// What the flags of `component` leave for those after it.
	const auto read_flags = [](std::string_view component, char& after,
	                           std::string_view& errors_after, bool& only_flags) {
		int depth = 0;  // a group's flags end with it
		for (size_t i = 0; i < component.size();) {
			size_t close = std::string_view::npos;
			if (component[i] == '(' && i + 1 < component.size() && component[i + 1] == '#')
				close = component.find(')', i);
			if (close == std::string_view::npos) {
				only_flags = false;
				depth += component[i] == '(' ? 1 : component[i] == ')' ? -1 : 0;
				i += component[i] == '\\' ? 2 : 1;
				continue;
			}
			for (size_t k = i + 2; k < close && depth <= 0; ++k) {
				const char c = component[k];
				if (c == 'i' || c == 'I' || c == 'l')
					after = c;
				if (c == 'q')
					break;
				if (c == 'a') {
					const size_t digits = component.find_first_not_of("0123456789", k + 1);
					errors_after = component.substr(k + 1, digits - k - 1);
				}
			}
			i = close + 1;
		}
	};
	for (size_t at = 0; at < pattern.size();) {
		if (const repeated_directory r = repeated_at(pattern, at); r.end != std::string_view::npos) {
			word.push_back('(');
			put_flags();
			word.append(pattern.substr(at + 1, r.end - at - 1));
			// These parentheses are no group: its flags stay.
			bool ignored = false;
			read_flags(r.name, flag, errors, ignored);
			at = r.end;
			continue;
		}
		size_t end = component_end(pattern, at, whole_sets);
		end = end == std::string_view::npos ? pattern.size() : end;
		// `(#i)(name/)#`: the flags are a component of their own.
		bool cut = false;
		for (size_t i = at; !cut && pattern.substr(i, 2) == "(#";) {
			const size_t close = pattern.find(')', i);
			if (close == std::string_view::npos)
				break;
			i = close + 1;
			cut = repeated_at(pattern, i).end != std::string_view::npos;
			end = cut ? i : end;
		}
		std::string_view component = pattern.substr(at, end - at);
		bool only_flags = !component.empty();
		char after = flag;
		std::string_view errors_after = errors;
		read_flags(component, after, errors_after, only_flags);
		if (!only_flags || (at == 0 && end == pattern.size())) {
			if (!component.empty() && component != "**" && component != "***" &&
			    component != "." && component != "..") {
				put_flags();
			}
			word.append(component);
		}
		flag = after;
		errors = errors_after;
		if (cut) {
			at = end;
			continue;
		}
		if (end < pattern.size())
			word.push_back('/');
		at = end + 1;
	}
	return intern(blocks, word.view());
}

// The errors of `(#aN)` are counted over the whole pathname, where the walk allows
// them to each component. What a `**` or a `(name/)#` stands for has none.
[[gnu::cold]] bool within_errors(std::string_view pattern, std::string_view path,
                                 uint8_t dialect, bool whole_sets) noexcept {
	uint32_t errors = 0;
	const auto take = [](std::string_view& from, bool last, bool sets) {
		if (last) {
			while (from.ends_with('/'))
				from.remove_suffix(1);
			size_t start = 0;
			for (size_t slash; (slash = component_end(from, start, sets)) != std::string_view::npos;)
				start = slash + 1;
			const std::string_view one = from.substr(start);
			from.remove_suffix(one.size());
			return one;
		}
		while (from.starts_with('/'))
			from.remove_prefix(1);
		const std::string_view one = from.substr(0, component_end(from, 0, sets));
		from.remove_prefix(one.size());
		return one;
	};
	for (bool last = false;;) {
		if (!last && repeated_at(pattern, pattern.starts_with('/') ? 1 : 0).end !=
		                 std::string_view::npos)
			last = true;
		std::string_view component = take(pattern, last, whole_sets);
		const bool repeats = component.starts_with(")#");  // the end of a `(name/)#`
		if (repeats)
			component.remove_prefix(component.starts_with(")##") ? 3 : 2);
		if (component.empty())
			return true;
		if (component == "**" || component == "***") {
			if (last)
				return true;
			last = true;
			continue;
		}
		const std::string_view name = take(path, last, false);
		if (needs_extended(component, dialect))
			if (const extended_pattern* const e = extended_cached(component, dialect);
			    e != nullptr && !e->counts_errors(name, errors))
				return false;
		if (repeats)
			return true;
	}
}

// The walk. `dialect` is the matcher's, `q` zsh's qualifiers and `exclusion`
// the extended program a pathname must not match; `forced` walks a word that
// is no pattern, for a qualifier on a literal name.
bool expand_walk(tl::arena_blocks& blocks, std::string_view pattern,
                 std::string_view quote_removed, tl::arena_array<std::string_view>& out,
                 bool keep_unmatched, uint8_t flags, uint8_t dialect, const glob_qualifiers* q,
                 const extended_pattern* exclusion, bool forced) {
	// POSIX 2.13.1's bracket rule is applied HERE rather than at the expander's
	// segment gate, because it is a question about the whole word: an unterminated
	// `[` is an ordinary character, and this is the first place the assembled word
	// exists to be asked about. Returning false is the observable that says no
	// directory was opened - it is the statement before the walk.
	//
	// Asked of the PATTERN form, which is the one that still knows which
	// metacharacters arrived quoted: `a\*b` holds no live `*` and is not a pattern
	// at all, so it costs no directory scan either (#210).
	if (!forced && !is_pattern(pattern) &&
	    !(dialect != 0 &&
	      needs_extended(pattern, static_cast<uint8_t>(dialect & ~pattern_nocase))))
		return false;
	if (pattern.empty()) [[unlikely]]
		return q != nullptr;  // `(N)` alone: no file has no name
	work_begins();

	const bool whole_sets = (flags & glob_whole_sets) != 0;
	bool approximate = false;
	if ((dialect & pattern_extended) != 0) {
		const size_t flag = pattern.find("(#");
		if (flag != std::string_view::npos && pattern.find('/', flag) != std::string_view::npos)
			[[unlikely]] {
			pattern = carry_case_flag(blocks, pattern, whole_sets);
			approximate = pattern.find("(#a", flag) != std::string_view::npos;
		}
	}

	const auto names_dialect = static_cast<uint8_t>(
		(flags & glob_plain_names) != 0 ? dialect & ~pattern_nocase : dialect);

	// Every path in a list is empty or ends in the separator run that followed
	// its last component IN THE WORD: `d//*` expands to `d//e`, as in bash, dash
	// and zsh, where joining with one `/` gave `d/e` (#273).
	const auto run_end = [&](size_t from) {
		while (from < pattern.size() && pattern[from] == '/')
			++from;
		return from;
	};

	// Two lists for the components before the last, swapped per step and reused,
	// so a word of any depth costs two arrays. The LAST step writes into `out`
	// itself: the common word has one component and never touches either list.
	// Capacity zero, so a one-component word does not even reserve them.
	path_list first_list{blocks.pool(), 0};
	path_list second_list{blocks.pool(), 0};
	path_list* current = &first_list;
	path_list* next = &second_list;
	const size_t base = out.size();

	const kind_test kinds{q};
	bool tested = false;  // `kinds` was asked in the walk
	// The match for the word's last component, `text`.
	const auto last_match = [&](std::string_view text) {
		tested = kinds.test != nullptr;
		return component_match{blocks, text, {pattern.data() + pattern.size(), 0}, true,
		                       (flags & glob_dots) != 0, out, dialect,
		                       (flags & glob_dot_dirs) != 0, &kinds};
	};
	const auto is_scanned = [&](std::string_view text) {
		return is_pattern(text) || (names_dialect != 0 && needs_extended(text, names_dialect));
	};
	// Whether the rest of the word is one component that a directory is read for.
	const auto only_last = [&](size_t from) {
		return from < pattern.size() &&
		       component_end(pattern, from, whole_sets) == std::string_view::npos
		       && is_scanned(pattern.substr(from));
	};

	bool found = false;  // the walk scanned a directory for a component before this one
	size_t at = run_end(0);
	// The empty literal is NUL-terminated already; a leading `/` run is copied.
	current->push(at == 0 ? std::string_view{""} : intern(blocks, pattern.substr(0, at)));

	// is_pattern found a non-`/` byte, so this runs at least once, and the last
	// iteration is the one that reaches the end of the word.
	while (at < pattern.size()) {
		if (pattern[at] == '(' && (dialect & pattern_extended) != 0) [[unlikely]] {
			if (repeated_directory r = repeated_at(pattern, at); r.end != std::string_view::npos) {
				if (r.name.find('|') != std::string_view::npos)  // `(a|b/)#`: of either name
					r.name = intern(blocks, tl::concat(tl::concat("(", r.name), ")"));
				const bool ends = r.end == pattern.size();
				const bool dots = (flags & glob_dots) != 0;
				path_list& into = ends ? out : *next;
				if (!ends)
					next->truncate(0);
				if (!is_scanned(r.name)) {
					for (const std::string_view dir : *current)
						expand_repeated_name(blocks, dir, r.name, !r.at_least_one, into);
				} else {
					found = true;
					const prepared_pattern name = prepare_pattern(r.name, dialect);
					const bool reads_last = only_last(r.end);
					const component_match last =
						last_match(reads_last ? pattern.substr(r.end) : std::string_view{""});
					for (const std::string_view dir : *current)
						expand_recursive(blocks, dir, dots, false, into,
						                 reads_last ? &last : nullptr, &name, !r.at_least_one);
					if (reads_last)
						break;
					tested = false;
				}
				if (ends) {
					// Where the word began is no name.
					out.truncate(static_cast<size_t>(
						std::remove_if(out.begin() + base, out.end(),
						               [](std::string_view path) { return path.empty(); }) -
						out.begin()));
					break;
				}
				std::swap(current, next);
				at = r.end;
				continue;
			}
		}
		const size_t slash = component_end(pattern, at, whole_sets);
		const std::string_view component = pattern.substr(
			at, slash == std::string_view::npos ? std::string_view::npos : slash - at);
		const bool is_last = slash == std::string_view::npos;
		const size_t next_at = is_last ? pattern.size() : run_end(slash);
		// Always a view INTO the word, empty at its end for the last component:
		// a default `std::string_view{}` has a null data(), and every path below
		// copies the separators with memcpy, which glibc declares nonnull even
		// for a size of zero - UBSan on Linux stopped the gate here (#364).
		const size_t separators_at = is_last ? pattern.size() : slash;
		const std::string_view separators =
			pattern.substr(separators_at, next_at - separators_at);
		const bool final_step = next_at == pattern.size();
		path_list& into = final_step ? out : *next;
		if (!final_step)
			next->truncate(0);

		// The same question again, per component: `[a/b]` holds a `[` and a
		// `]`, but in POSIX a bracket expression cannot span a `/`, so neither
		// component is a pattern and neither is scanned.
		const bool scanned = is_scanned(component);
		// zsh's recursive step: `**/` or `***/` names every directory below.
		if ((flags & glob_recursive) != 0 && !is_last &&
		    (component == "**" || component == "***")) [[unlikely]] {
			if (only_last(next_at)) {
				const component_match last = last_match(pattern.substr(next_at));
				for (const std::string_view dir : *current)
					expand_recursive(blocks, dir, (flags & glob_dots) != 0,
					                 component.size() == 3, *next, &last);
				break;
			}
			for (const std::string_view dir : *current)
				expand_recursive(blocks, dir, (flags & glob_dots) != 0, component.size() == 3,
				                 into);
			if (!final_step)
				std::swap(current, next);
			at = next_at;
			continue;
		}
		// bash's globstar (#469). `**/**/` is one step: a second would name every
		// directory again.
		if ((flags & glob_star) != 0 && component == "**") [[unlikely]] {
			at = next_at;
			if (!is_last) {
				while (pattern.substr(at, 3) == "**/")
					at = run_end(at + 2);
				if (at < pattern.size() && pattern.substr(at) != "**") {
					if (only_last(at)) {
						const component_match last = last_match(pattern.substr(at));
						for (const std::string_view dir : *current)
							expand_recursive(blocks, dir, (flags & glob_dots) != 0, false, *next,
							                 &last);
						break;
					}
					for (const std::string_view dir : *current)
						expand_recursive(blocks, dir, (flags & glob_dots) != 0, false, *next);
					std::swap(current, next);
					found = true;
					continue;
				}
			}
			// A `**/` that ends the word keeps the directories alone, below.
			for (const std::string_view dir : *current)
				expand_everything(blocks, dir, found, (flags & glob_dots) != 0, out);
			break;
		}
		found |= scanned;
		if (scanned) {
			const component_match match =
				is_last ? last_match(component)
				        : component_match{blocks, component, separators, false,
				                          (flags & glob_dots) != 0, into, dialect,
				                          (flags & glob_dot_dirs) != 0};
			for (const std::string_view dir : *current)
				expand_component(dir, match);
			if (!final_step)
				std::swap(current, next);
			at = next_at;
			continue;
		}
		for (const std::string_view dir : *current) {
			// A literal component: extend without a directory scan - a non-last
			// one gets its existence check for free, because the NEXT component's
			// opendir() on a path that isn't there fails and drops this branch.
			// The last component has no next step to catch it, so it is confirmed
			// here with lstat (not stat: a dangling symlink still names a real
			// directory entry and must still expand).
			//
			// A failed lstat must not be read as "does not exist". ENOENT means
			// that; EACCES means an ancestor directory could not be searched, so
			// existence could not be checked AT ALL. POSIX leaves an unconfirmable
			// pattern unexpanded rather than asserting a file exists that lesh was
			// never permitted to look for, so both failures are handled the same
			// way here: this candidate is dropped, and - if nothing else survives -
			// the word falls through to the unmatched-pattern case below.
			//
			// Quote removal, on this component alone. A literal component is
			// extended by NAME, and the name is the one the matcher would have read
			// had the component been scanned for: `a\*b/*` looks inside the
			// directory called `a*b` (#210). Written in place - unescaping only
			// ever shortens, so the room taken is enough. A candidate lstat drops
			// leaves its bytes in the arena until the caller's scope ends; that is
			// the price of writing a survivor only once.
			char* path = blocks.take(dir.size() + component.size() + separators.size() + 1, 1);
			std::memcpy(path, dir.data(), dir.size());
			size_t length = dir.size() + remove_pattern_escapes(component, path + dir.size());
			path[length] = '\0';
			if (is_last) {
				struct stat st;
				if (::lstat(path, &st) != 0)
					continue;
			}
			std::memcpy(path + length, separators.data(), separators.size());
			length += separators.size();
			path[length] = '\0';
			into.push({path, length});
		}
		if (!final_step)
			std::swap(current, next);

		at = next_at;
	}

	// A trailing slash is part of the word: `*/` selects directories and keeps the
	// slash, which is how `for d in */` is written. SELECTS: the component before
	// the slash was never a non-last one with a later opendir to drop it, and
	// readdir's DT_LNK says nothing about the target, so each survivor is checked
	// here with stat - following the link, since one to a directory qualifies.
	if (pattern.back() == '/') {
		size_t kept = base;
		for (size_t i = base; i < out.size(); ++i) {
			std::string_view path = out[i];
			struct stat st;
			if (::stat(path.data(), &st) != 0 || !S_ISDIR(st.st_mode))
				continue;
			if (path.empty() || path.back() != '/') {
				char* slashed = blocks.take(path.size() + 2, 1);
				std::memcpy(slashed, path.data(), path.size());
				slashed[path.size()] = '/';
				slashed[path.size() + 1] = '\0';
				path = {slashed, path.size() + 1};
			}
			out[kept++] = path;
		}
		out.truncate(kept);
	}

	if (approximate) [[unlikely]] {
		size_t kept = base;
		for (size_t i = base; i < out.size(); ++i)
			if (within_errors(pattern, out[i], dialect, whole_sets))
				out[kept++] = out[i];
		out.truncate(kept);
	}

	if (exclusion != nullptr) [[unlikely]] {
		size_t kept = base;
		for (size_t i = base; i < out.size(); ++i)
			if (!exclusion->match(out[i]))
				out[kept++] = out[i];
		out.truncate(kept);
	}

	if (q != nullptr) [[unlikely]]
		if (!filter_qualified(blocks, *q, out, base, tested))
			return true;

	// POSIX requires the matches collated over the WHOLE pathname, byte-wise: a
	// per-directory sort is not enough, because the separator takes part. `a/f`
	// sorts after `a-/f` although `a` sorts before `a-`. Sorted in place, so no
	// allocation.
	// zsh's `Y` keeps the order the walk met them in.
	if (q != nullptr && q->limit > 0) [[unlikely]]
		;
	else if ((flags & glob_numeric_sort) != 0) [[unlikely]]
		std::sort(out.begin() + base, out.end(), numeric_before);
	else
		std::sort(out.begin() + base, out.end());
	if (q != nullptr) [[unlikely]]
		apply_qualifiers(blocks, *q, out, base);

	// markdirs: every matched directory gets a `/`, as zsh adds it: by lstat, so
	// a link to one does not, and after a slash the pattern already kept.
	if ((flags & glob_mark_dirs) != 0) [[unlikely]] {
		for (size_t i = base; i < out.size(); ++i) {
			const std::string_view path = out[i];
			struct stat st;
			if (path.empty() || ::lstat(path.data(), &st) != 0 ||
			    !S_ISDIR(st.st_mode))
				continue;
			char* slashed = blocks.take(path.size() + 2, 1);
			std::memcpy(slashed, path.data(), path.size());
			slashed[path.size()] = '/';
			slashed[path.size() + 1] = '\0';
			out[i] = {slashed, path.size() + 1};
		}
	}

	if (out.size() == base && keep_unmatched) {
		// Nothing matched: POSIX says the word expands to ITSELF, unchanged - and
		// then quote removal runs on it, which is why this is the quote-removed
		// form rather than the pattern. `echo a\*b` with no such file prints `a*b`,
		// while `x='\Q'; echo *$x` prints `*\Q`: a backslash the USER wrote is
		// removed here and one that arrived in a VALUE was never quoting at all.
		out.push(intern(blocks, quote_removed));
	}
	return true;
}

} // namespace

bool expand_pathnames(tl::arena_blocks& blocks, std::string_view pattern,
                      std::string_view quote_removed,
                      tl::arena_array<std::string_view>& out, bool keep_unmatched,
                      uint8_t flags, uint8_t dialect, const glob_qualifiers* qualifiers) {
	if (dialect == 0 && qualifiers == nullptr) [[likely]]
		return expand_walk(blocks, pattern, quote_removed, out, keep_unmatched, flags, 0,
		                   nullptr, nullptr, false);
	const extended_pattern* exclusion = nullptr;
	bool excludes = false;  // `a~*b` is a pattern where `a~b` is text
	if ((dialect & pattern_extended) != 0) {
		const size_t tilde = exclusion_at(pattern);
		if (tilde != std::string_view::npos) {
			const std::string_view whole = pattern;
			exclusion = extended_cached(pattern.substr(tilde + 1), dialect);
			for (size_t i = tilde + 1; i < whole.size() && !excludes; ++i) {
				excludes = std::string_view{"*?[(<^#"}.find(whole[i]) != std::string_view::npos;
				i += whole[i] == '\\' ? 1 : 0;
			}
			pattern = pattern.substr(0, tilde);
		}
	}
	return expand_walk(blocks, pattern, quote_removed, out, keep_unmatched, flags, dialect,
	                   qualifiers, exclusion, qualifiers != nullptr || excludes);
}

bool glob_pattern_bad(std::string_view pattern, uint8_t dialect) noexcept {
	// Row 2 of `disable -p` is `(`: its `)` is text then.
	bool groups = (zsh_opt::shell_flags == nullptr ||
	               (*zsh_opt::shell_flags & zsh_opt::flag(zsh_opt::opt::shglob)) == 0) &&
	              (zsh_opt::patterns_off >> 2 & 1u) == 0;
	int depth = 0;
	for (size_t i = 0; i < pattern.size(); ++i) {
		if (pattern[i] == '\\') {
			++i;
			continue;
		}
		if (pattern[i] == '~' && depth == 0 && (dialect & pattern_extended) != 0)
			groups = false;  // what is excluded is asked of the whole pathname
		if (groups) {
			// zsh has a `/` in a group for `(name/)#` alone, and `(/)#`.
			if (pattern[i] == '(' && depth == 0 && (dialect & pattern_extended) != 0 &&
			    (i == 0 || pattern[i - 1] == '/' || pattern[i - 1] == '#' || pattern[i - 1] == ')')) {
				if (const repeated_directory r = repeated_at(pattern, i);
				    r.end != std::string_view::npos) {
					i = r.end - 1;
					continue;
				}
			}
			if (depth == 0 && pattern.substr(i, 4) == "(/)#") {
				i += 2;
				continue;
			}
			depth += pattern[i] == '(' ? 1 : pattern[i] == ')' ? -1 : 0;
			if (depth < 0 || (depth > 0 && pattern[i] == '/'))
				return true;
		}
		if (pattern[i] != '[')
			continue;
		size_t past = i;
		bool well_formed = true;
		std::ignore = pattern_detail::bracket(pattern, past, 0, well_formed);
		if (!well_formed)
			return pattern.size() > 1;
		i = past - 1;
	}
	if (groups && depth != 0)
		return true;
	return dialect != 0 && needs_extended(pattern, dialect) &&
	       extended_cached(pattern, dialect) == nullptr;
}

bool glob_refuses(std::string_view pattern, uint8_t dialect) noexcept {
	return pattern.find_first_of("([)") != std::string_view::npos &&
	       glob_pattern_bad(pattern, dialect);
}

size_t find_glob_qualifiers(std::string_view p, bool bare, bool hash_q, bool ksh) noexcept {
	if (p.size() < 3 || p.back() != ')')
		return std::string_view::npos;
	int depth = 0;
	size_t open = std::string_view::npos;
	for (size_t i = 0; i < p.size(); ++i) {
		const char c = p[i];
		if (c == '\\') {
			++i;
			continue;
		}
		if (c == '[' && depth == 0) {
			size_t past = i;
			bool well_formed = true;
			std::ignore = pattern_detail::bracket(p, past, 0, well_formed);
			if (well_formed)
				i = past - 1;
			continue;
		}
		if (c == '(') {
			if (depth++ == 0)
				open = i;
		} else if (c == ')' && depth > 0) {
			--depth;
		}
	}
	if (depth != 0 || open == std::string_view::npos)
		return std::string_view::npos;
	const std::string_view inside = p.substr(open + 1, p.size() - open - 2);
	if (inside.size() >= 2 && inside[0] == '#' && inside[1] == 'q')
		return hash_q ? open : std::string_view::npos;
	if (!bare || inside.empty() || inside[0] == '#')
		return std::string_view::npos;
	// zsh reads `*(...)` as qualifiers even under kshglob.
	if (ksh && open > 0 && std::string_view{"@+?!"}.find(p[open - 1]) != std::string_view::npos)
		return std::string_view::npos;
	for (size_t i = 0; i < inside.size(); ++i) {
		if (inside[i] == '\\') {
			++i;
			continue;
		}
		if (inside[i] == '|' || inside[i] == '(' || inside[i] == '~')
			return std::string_view::npos;
	}
	return open;
}

const char* parse_glob_qualifiers(tl::arena_blocks& blocks, std::string_view text,
                                  glob_qualifiers& q, char& bad) {
	constexpr const char* kUnknown = "unknown file attribute: %c";
	size_t i = 0;
	if (text.size() >= 2 && text[0] == '#' && text[1] == 'q')
		i = 2;
	bool negate = false;
	bool follow = false;
	const auto number = [&](int64_t& v) {
		bool minus = false;
		if (i < text.size() && text[i] == '-') {
			minus = true;
			++i;
		}
		const lesh::digit_run digits = lesh::scan_digits(text.substr(i), 10, INT64_MAX);
		i += digits.consumed;
		v = static_cast<int64_t>(digits.value);
		if (minus)
			v = -v;
		return digits.consumed != 0;
	};
	// `e:code:`, `P:word:` and `u:name:`: the text between a character, quoted or
	// not, and the next of it. False without the second.
	const auto delimited = [&](std::string_view& word) {
		const auto next = [&](size_t& at) {
			at += text[at] == '\\' && at + 1 < text.size();
			return text[at];
		};
		if (i >= text.size())
			return false;
		char close = next(i);
		++i;
		constexpr std::string_view kOpen{"[{<("};
		if (const size_t pair = kOpen.find(close); pair != std::string_view::npos)
			close = "]}>)"[pair];
		const size_t start = i;
		while (i < text.size()) {
			const size_t at = i;
			if (next(i) == close) {
				char* const plain = blocks.take(at - start + 1, 1);
				const size_t n = remove_pattern_escapes(text.substr(start, at - start), plain);
				plain[n] = '\0';
				word = {plain, n};
				++i;
				return true;
			}
			++i;
		}
		return false;
	};
	// The code of `e` and `+`.
	const auto code = [&](char c, std::string_view& out) {
		q.has_code = true;
		if (c == 'e')
			return delimited(out);
		const size_t start = i;
		i = shell_name::end(text, i);
		out = text.substr(start, i - start);
		return !out.empty();
	};
	constexpr const char* kUnended = "missing end of string";
	while (i < text.size()) {
		const char c = text[i++];
		switch (c) {
		case '^': negate = !negate; continue;
		case '-': follow = !follow; continue;
		case ',':
			if (q.groups == 255) {
				bad = c;
				return kUnknown;
			}
			++q.groups;
			negate = false;
			follow = false;
			continue;
		case ':': q.modifiers = text.substr(i); return nullptr;
		case 'N': q.null_glob = true; continue;
		case 'D': q.dots = true; continue;
		case 'n': q.numeric = true; continue;
		case 'Y':
			// `^Y` turns the limit off and takes no number.
			if (negate) {
				int64_t ignored = 0;
				std::ignore = number(ignored);
				q.limit = 0;
				continue;
			}
			if (!number(q.limit)) {
				bad = c;
				return kUnknown;
			}
			continue;
		case 'o':
		case 'O': {
			if (i >= text.size() || std::string_view{"nLmacdNe+"}.find(text[i]) == std::string_view::npos ||
			    q.sort_count == glob_qualifiers::kMaxSorts) {
				bad = c;
				return kUnknown;
			}
			const char order = text[i++];
			if (order == 'e' || order == '+') {
				if (!code(order, q.sort_code[q.sort_count]))
					return kUnended;
				q.sorts[q.sort_count] = 'e';
			} else {
				q.sorts[q.sort_count] = order;
			}
			q.descending[q.sort_count] = c == 'O';
			++q.sort_count;
			continue;
		}
		case '[': {
			if (i < text.size() && text[i] == ']')
				return "bad math expression: empty string";
			if (!number(q.first)) {
				bad = c;
				return kUnknown;
			}
			q.last = q.first;
			if (i < text.size() && text[i] == ',') {
				++i;
				if (!number(q.last)) {
					bad = c;
					return kUnknown;
				}
			}
			if (i >= text.size() || text[i] != ']') {
				bad = c;
				return kUnknown;
			}
			++i;
			q.subscript = true;
			continue;
		}
		case 'P':
			if (q.word_count == glob_qualifiers::kMaxTests) {
				bad = c;
				return kUnknown;
			}
			if (!delimited(q.words[q.word_count]))
				return kUnended;
			q.word_after[q.word_count++] = negate;
			continue;
		default: break;
		}
		if (std::string_view{"/.@=p%*rwxAIERWXsStUGFLmacugdlfe+"}.find(c) == std::string_view::npos ||
		    q.count == glob_qualifiers::kMaxTests) {
			bad = c;
			return kUnknown;
		}
		glob_qualifiers::test t;
		t.kind = c;
		t.negate = negate;
		t.follow = follow;
		t.group = static_cast<uint8_t>(q.groups - 1);
		if (c == 'e' || c == '+') {
			t.kind = 'e';
			if (!code(c, t.code))
				return kUnended;
		} else if (c == 'f') {
			// `f644`, or a specification between delimiters.
			const size_t start = i;
			if (i < text.size() && std::string_view{"+-="}.find(text[i]) != std::string_view::npos)
				++i;
			while (i < text.size() && ((text[i] >= '0' && text[i] <= '7') || text[i] == '?'))
				++i;
			t.code = text.substr(start, i - start);
			if (t.code.empty() && !delimited(t.code))
				return kUnended;
		} else if (c == 'u' || c == 'g') {
			if (i < text.size() && text[i] >= '0' && text[i] <= '9') {
				std::ignore = number(t.value);
			} else {
				std::string_view name;
				if (!delimited(name))
					return kUnended;
				bool known = false;
				if (c == 'u') {
					const passwd* const user = ::getpwnam(name.data());
					if ((known = user != nullptr))
						t.value = user->pw_uid;
				} else {
					const group* const found = ::getgrnam(name.data());
					if ((known = found != nullptr))
						t.value = found->gr_gid;
				}
				if (!known)
					return c == 'u' ? "unknown username" : "unknown group";
			}
		} else if (c == 'd') {
			std::ignore = number(t.value);
		} else if (c == 'L' || c == 'm' || c == 'a' || c == 'c' || c == 'l') {
			t.unit = c == 'L' || c == 'l' ? 1 : 86400;
			if (i < text.size() && c != 'l') {
				const char u = text[i];
				int64_t unit = 0;
				if (c == 'L')
					unit = (u == 'k' || u == 'K') ? 1024 : (u == 'm' || u == 'M') ? 1048576
					     : (u == 'p' || u == 'P') ? 512 : 0;
				else
					unit = u == 'M' ? 2592000 : u == 'w' ? 604800 : u == 'h' ? 3600
					     : u == 'm' ? 60 : u == 's' ? 1 : 0;
				if (unit != 0) {
					t.unit = unit;
					++i;
				}
			}
			if (i < text.size() && (text[i] == '+' || text[i] == '-'))
				t.cmp = text[i++] == '+' ? 1 : -1;
			if (i >= text.size() || text[i] < '0' || text[i] > '9') {
				bad = c;
				return kUnknown;
			}
			std::ignore = number(t.value);
		}
		q.tests[q.count++] = t;
	}
	return nullptr;
}

} // namespace lesh::runtime
