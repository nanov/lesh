#include "runtime/glob.h"

#include "runtime/pattern.h"

#include <algorithm>
#include <cstring>
#include <dirent.h>
#include <string>
#include <sys/stat.h>
#include <vector>

namespace lesh::runtime {

namespace {

// Copies a string into the arena so the returned view outlives this call.
//
// Into the CALLER's block owner, not the arena directly: a matched pathname is
// pushed into `out` and read long after this returns, and past the arena's
// boundary the copy is a `malloc` block somebody has to free (#226).
std::string_view intern(arena_blocks& blocks, std::string_view text) {
	char* block = blocks.take(text.empty() ? 1 : text.size(), 1);
	if (!text.empty())
		std::memcpy(block, text.data(), text.size());
	return {block, text.size()};
}

// Expands one path component against a directory, appending full paths. `dir`
// is empty or ends in the word's own separator run, which is kept as written.
void expand_component(const std::string& dir, std::string_view component,
                      bool is_last, std::vector<std::string>& results) {
	DIR* handle = opendir(dir.empty() ? "." : dir.c_str());
	if (handle == nullptr)
		return;

	std::vector<std::string> matches;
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
		if (!pattern_match(pattern, name, /*period_is_special=*/true))
			continue;
		if (!is_last && entry->d_type != DT_DIR && entry->d_type != DT_LNK && entry->d_type != DT_UNKNOWN)
			continue;
		matches.emplace_back(name);
	}
	closedir(handle);

	// POSIX requires the results collated.
	std::sort(matches.begin(), matches.end());
	for (const auto& m : matches)
		results.push_back(dir + m);
}

} // namespace

bool expand_pathnames(arena_blocks& blocks, std::string_view pattern,
                      std::string_view quote_removed,
                      arena_array<std::string_view>& out) {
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

	// Every path in `current` is empty or ends in the separator run that
	// followed its last component IN THE WORD: `d//*` expands to `d//e`, as in
	// bash, dash and zsh, where joining with one `/` gave `d/e` (#273).
	const auto run_end = [&](size_t from) {
		while (from < pattern.size() && pattern[from] == '/')
			++from;
		return from;
	};
	std::vector<std::string> current;
	size_t at = run_end(0);
	current.emplace_back(pattern.substr(0, at));

	while (at < pattern.size()) {
		const size_t slash = pattern.find('/', at);
		const std::string_view component = pattern.substr(
			at, slash == std::string_view::npos ? std::string_view::npos : slash - at);
		const bool is_last = slash == std::string_view::npos;
		const size_t next_at = is_last ? pattern.size() : run_end(slash);
		const std::string_view separators =
			is_last ? std::string_view{} : pattern.substr(slash, next_at - slash);

		std::vector<std::string> next;
		for (const auto& dir : current) {
			// The same question again, per component: `[a/b]` holds a `[`
			// and a `]`, but a bracket expression cannot span a `/`, so
			// neither component is a pattern and neither is scanned.
			if (is_pattern(component)) {
				expand_component(dir, component, is_last, next);
			} else {
				// A literal component: extend without a directory scan - a
				// non-last one gets its existence check for free, because the
				// NEXT component's opendir() on a path that isn't there fails
				// and drops this branch. The last component has no next step
				// to catch it, so it is confirmed here with lstat (not stat:
				// a dangling symlink still names a real directory entry and
				// must still expand).
				//
				// A failed lstat must not be read as "does not exist". ENOENT
				// means that; EACCES means an ancestor directory could not be
				// searched, so existence could not be checked AT ALL. POSIX
				// leaves an unconfirmable pattern unexpanded rather than
				// asserting a file exists that lesh was never permitted to
				// look for, so both failures are handled the same way here:
				// this candidate is dropped, and - if nothing else in
				// `current` survives - the word falls through to the
				// unmatched-pattern case below.
				std::string full = dir;
				// Quote removal, on this component alone. A literal component is
				// extended by NAME, and the name is the one the matcher would
				// have read had the component been scanned for: `a\*b/*` looks
				// inside the directory called `a*b` (#210). Written in place -
				// unescaping only ever shortens, so the reserved room is exact.
				const size_t base = full.size();
				full.resize(base + component.size());
				full.resize(base + remove_pattern_escapes(component,
				                                          full.data() + base));
				if (is_last) {
					struct stat st;
					if (::lstat(full.c_str(), &st) != 0)
						continue;
				}
				next.push_back(std::move(full));
			}
		}
		for (auto& path : next)
			path += separators;
		current = std::move(next);

		at = next_at;
	}

	// A trailing slash is part of the word: `*/` selects directories and keeps the
	// slash, which is how `for d in */` is written. SELECTS: the component before
	// the slash was never a non-last one with a later opendir to drop it, and
	// readdir's DT_LNK says nothing about the target, so each survivor is checked
	// here with stat - following the link, since one to a directory qualifies.
	if (!pattern.empty() && pattern.back() == '/') {
		std::erase_if(current, [](const std::string& path) {
			struct stat st;
			return ::stat(path.c_str(), &st) != 0 || !S_ISDIR(st.st_mode);
		});
		for (auto& path : current)
			if (path.empty() || path.back() != '/')
				path += '/';
	}

	if (current.empty()) {
		// Nothing matched: POSIX says the word expands to ITSELF, unchanged - and
		// then quote removal runs on it, which is why this is the quote-removed
		// form rather than the pattern. `echo a\*b` with no such file prints `a*b`,
		// while `x='\Q'; echo *$x` prints `*\Q`: a backslash the USER wrote is
		// removed here and one that arrived in a VALUE was never quoting at all.
		out.push(intern(blocks, quote_removed));
		return true;
	}

	for (const auto& path : current)
		out.push(intern(blocks, path));
	return true;
}

} // namespace lesh::runtime
