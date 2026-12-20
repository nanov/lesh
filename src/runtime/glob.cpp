#include "runtime/glob.h"

#include "runtime/pattern.h"

#include <algorithm>
#include <cstring>
#include <dirent.h>
#include <sys/stat.h>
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

// Expands one path component against a directory, appending full paths:
// `dir`, the entry's name, then `separators`, the run that followed this
// component in the word. `dir` is empty or ends in the word's own separator run,
// which is kept as written.
void expand_component(tl::arena_blocks& blocks, std::string_view dir,
                      std::string_view component, std::string_view separators,
                      bool is_last, bool dots, path_list& results) {
	DIR* handle = opendir(dir.empty() ? "." : dir.data());
	if (handle == nullptr)
		return;

	const prepared_pattern pattern = prepare_pattern(component);
	while (const dirent* entry = readdir(handle)) {
		const std::string_view name{entry->d_name};
		// A leading period must be matched explicitly - and even then `.` and
		// `..` are never returned: `.*` and `.?` would otherwise name the
		// directory itself and its parent, which is how `rm -rf .*` reaches up a
		// level. bash 5.2's default (globskipdots) and zsh's; dash returns both
		// (#273).
		if (name == "." || name == "..")
			continue;
		if (!pattern_match(pattern, name, /*period_is_special=*/!dots))
			continue;
		if (!is_last && entry->d_type != DT_DIR && entry->d_type != DT_LNK && entry->d_type != DT_UNKNOWN)
			continue;
		const size_t length = dir.size() + name.size() + separators.size();
		char* path = blocks.take(length + 1, 1);
		std::memcpy(path, dir.data(), dir.size());
		std::memcpy(path + dir.size(), name.data(), name.size());
		std::memcpy(path + dir.size() + name.size(), separators.data(), separators.size());
		path[length] = '\0';
		results.push({path, length});
	}
	closedir(handle);

}

// numericglobsort's order: bytewise, except that two runs of digits met at the
// same place compare by value - `ngs2` before `ngs10`. Equal values compare
// by length, so `01` and `1` keep an order.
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
				return ia - i < jb - j;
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

} // namespace

bool expand_pathnames(tl::arena_blocks& blocks, std::string_view pattern,
                      std::string_view quote_removed,
                      tl::arena_array<std::string_view>& out, bool keep_unmatched,
                      uint8_t flags) {
	// POSIX 2.13.1's bracket rule is applied HERE rather than at the expander's
	// segment gate, because it is a question about the whole word: an unterminated
	// `[` is an ordinary character, and this is the first place the assembled word
	// exists to be asked about. Returning false is the observable that says no
	// directory was opened - it is the statement before the walk.
	//
	// Asked of the PATTERN form, which is the one that still knows which
	// metacharacters arrived quoted: `a\*b` holds no live `*` and is not a pattern
	// at all, so it costs no directory scan either (#210).
	if (!is_pattern(pattern))
		return false;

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

	size_t at = run_end(0);
	// The empty literal is NUL-terminated already; a leading `/` run is copied.
	current->push(at == 0 ? std::string_view{""} : intern(blocks, pattern.substr(0, at)));

	// is_pattern found a non-`/` byte, so this runs at least once, and the last
	// iteration is the one that reaches the end of the word.
	while (at < pattern.size()) {
		const size_t slash = pattern.find('/', at);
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
		// `]`, but a bracket expression cannot span a `/`, so neither component
		// is a pattern and neither is scanned.
		const bool scanned = is_pattern(component);
		for (const std::string_view dir : *current) {
			if (scanned) {
				expand_component(blocks, dir, component, separators, is_last,
				                 (flags & glob_dots) != 0, into);
				continue;
			}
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

	// POSIX requires the matches collated over the WHOLE pathname, byte-wise: a
	// per-directory sort is not enough, because the separator takes part. `a/f`
	// sorts after `a-/f` although `a` sorts before `a-`. Sorted in place, so no
	// allocation.
	if ((flags & glob_numeric_sort) != 0) [[unlikely]]
		std::sort(out.begin() + base, out.end(), numeric_before);
	else
		std::sort(out.begin() + base, out.end());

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

} // namespace lesh::runtime
