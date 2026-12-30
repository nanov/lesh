#include "ui/completion.h"

#include "ui/directory_cache.h"
#include "ui/function_completion.h"
#include "ui/foreign_files.h"
#include "ui/usage.h"
#include "leshper/abi.h"
#include "syntax/cursor.h"
#include "syntax/lexer.h"
#include "substrate/file_watch.h"
#include "substrate/shell_name.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <dirent.h>
#include <optional>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>

// LOOK AT THE INCLUDES, the way `ui/reactors.cpp` asks you to.
//
// `syntax/` and `substrate/` (and `ui/directory_cache.h`, which is substrate's
// file watch and POSIX) and the POSIX headers the directory walk needs - and NO
// `runtime/` header. THAT USED TO BE A LINK PROPERTY AND IS NOT ANY MORE
// (#168 Phase B): while this file was `src/leshper/complete.cpp`, the expander
// lived in `lesh_runtime` and `lesh_leshper` did not link it, so an include that
// reached for it would not have LINKED. This file is `lesh_ui`'s now, the one
// library that links both halves, and the link can no longer say no. The rule is
// unchanged - "$VAR in a completion prefix is never expanded" (spec 6.9, #11) -
// so what is left keeping it is `UiCompleteIncludeDiscipline` in the unit tests,
// which reads this file's include lines and fails on a `runtime/` among them.
// Keep the include list above short and the rule is easy to see; add to it
// carelessly and the test is the only thing that will notice.

namespace lesh::ui {
namespace {

using syntax::cursor_role;

// --- Quoting ---------------------------------------------------------------

// The bytes the shell does not read back literally.
//
// `~` and `#` are conditional and handled by the caller: a tilde is special only
// at the start of a word and a `#` only where a word begins, so escaping them
// mid-name would insert a backslash the shell would then keep.
constexpr std::string_view kAlwaysSpecial = " \t\n\v\f\r\"'\\$`&|;<>()*?[]{}!";

// `text` from `at` on. A named helper only so the expression above reads as one
// thing rather than as arithmetic on two offsets.
[[nodiscard]] std::string_view query_after(std::string_view text, std::size_t at) noexcept {
	return at >= text.size() ? std::string_view{} : text.substr(at);
}

// --- The directory walk ----------------------------------------------------

class posix_reader final : public directory_reader {
public:
	bool read(std::string_view path, tl::vector<entry>& into) const override {
		// `opendir` needs a NUL-terminated name and the caller has a view, so one
		// copy happens here. At Tab frequency, against a readdir.
		tl::small_string where{path.empty() ? std::string_view{"."} : path};
		DIR* dir = ::opendir(where.c_str());
		if (dir == nullptr)
			return false;
		if (where.back() != '/')
			where.push_back('/');
		const std::size_t prefix = where.size();
		for (;;) {
			errno = 0;
			const dirent* found = ::readdir(dir);
			if (found == nullptr)
				break;
			const std::string_view name{found->d_name};
			// `.` and `..` are never candidates: nobody Tabs for them, and a
			// completion that offered `..` on an empty prefix would bury the
			// entries someone was looking for.
			if (name == "." || name == "..")
				continue;
			entry one;
			one.name.assign(name);
			where.resize(prefix);
			where.append(name);
			classify(where, *found, one);
			into.push_back(std::move(one));
		}
		::closedir(dir);
		return true;
	}

private:
	// `d_type` WHERE IT IS TRUSTWORTHY, `stat` where it is not. Some filesystems
	// answer DT_UNKNOWN for everything, and a symlink has to be followed to know
	// whether Tab should append `/` - so a link is always stat'ed, which is what
	// `ls -F` does to decide between `@` and `/`.
	static void classify(const tl::small_string& full, const dirent& found, entry& one) {
#ifdef DT_UNKNOWN
		one.symlink = found.d_type == DT_LNK;
		if (found.d_type == DT_DIR) {
			one.directory = true;
			return;
		}
		if (found.d_type != DT_UNKNOWN && found.d_type != DT_LNK && found.d_type != DT_REG)
			return;
#else
		(void)found;
#endif
		struct ::stat info {};
		if (::stat(full.c_str(), &info) != 0)
			return;
		one.directory = S_ISDIR(info.st_mode);
		if (!one.directory && S_ISREG(info.st_mode))
			one.executable = ::access(full.c_str(), X_OK) == 0;
	}
};

// --- Candidate assembly ----------------------------------------------------

// QUOTED AT THE POINT OF CREATION, which is the one place that sees both the
// real name and the fact that it is about to become buffer bytes. `text` is
// therefore what the pager shows AND what it inserts, which is pager.h's own
// one-spelling rule honoured rather than worked around.
void add_candidate(std::string_view name, leshper::pager_kind kind, tl::vector<candidate>& into,
                   bool braceccl, std::uint8_t group = 0,
                   leshper::pager_origin origin = leshper::pager_origin::none) {
	candidate one;
	one.kind = kind;
	one.group = group;
	one.origin = static_cast<std::uint8_t>(origin);
	if (needs_quoting(name, braceccl))
		quote_into(name, one.text, braceccl);
	else
		one.text.assign(name);
	into.push_back(std::move(one));
}

// Sorted by text and de-duplicated by text.
//
// BY TEXT AND NOT BY THE WHOLE CANDIDATE: `cd` is a builtin and may also be a
// file in `$PATH`, and the two rows insert identical bytes. Which KIND survives
// is the first in sort order, which is stable only because the kind is part of
// the comparison's tie-break - so the answer does not depend on the order the
// sources were asked in.
//
// THEN THE ORDER THE SETTINGS ASK FOR (#371), stably so names stay sorted
// inside it: by group while `groups` is on, which puts directories before
// files by the groups' own order, or directories first under `dirs_first`.
//
// `ordered`: A PROVIDER HAS AN ORDER OF ITS OWN (#407), which each row carries in
// `first_span` until the spans are put there. It comes before the text and before
// `dirs_first`, and of two rows with one text the first stays.
void tidy(tl::vector<candidate>& candidates, const leshper::completion_settings& settings,
          bool ordered) {
	std::sort(candidates.begin(), candidates.end(),
	          [](const candidate& a, const candidate& b) {
		          if (a.text != b.text)
			          return a.text < b.text;
		          if (a.first_span != b.first_span)
			          return a.first_span < b.first_span;
		          return static_cast<std::uint32_t>(a.kind) < static_cast<std::uint32_t>(b.kind);
	          });
	candidates.erase(std::unique(candidates.begin(), candidates.end(),
	                             [](const candidate& a, const candidate& b) {
		                             return a.text == b.text;
	                             }),
	                 candidates.end());
	// Texts are unique by now, so a plain sort on (rank, text) is as good as a
	// stable one - and allocates nothing, where `std::stable_sort` takes a
	// buffer from `operator new` the release binary does not link.
	if (!settings.groups && !settings.dirs_first && !ordered)
		return;
	const bool groups = settings.groups;
	const bool dirs_first = settings.dirs_first;
	const auto rank = [groups, dirs_first](const candidate& one) -> std::uint32_t {
		if (groups)
			return one.group;
		if (!dirs_first)
			return 0;
		return one.kind == leshper::pager_kind::directory ? 0u : 1u;
	};
	std::sort(candidates.begin(), candidates.end(), [&](const candidate& a, const candidate& b) {
		if (a.first_span != b.first_span && (!groups || a.group == b.group))
			return a.first_span < b.first_span;
		const std::uint32_t left = rank(a);
		const std::uint32_t right = rank(b);
		return left != right ? left < right : a.text < b.text;
	});
	if (ordered)
		for (candidate& one : candidates)
			one.first_span = 0;
}

[[nodiscard]] constexpr char fold(char c) noexcept {
	return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
}

// The group a path entry is listed under, when groups are on.
[[nodiscard]] std::uint8_t path_group(leshper::pager_kind kind) noexcept {
	return kind == leshper::pager_kind::directory ? LESH_PAGER_GROUP_DIRECTORIES
	                                              : LESH_PAGER_GROUP_FILES;
}

[[nodiscard]] std::uint8_t domain_group(name_domain which) noexcept {
	switch (which) {
		case name_domain::builtin: return LESH_PAGER_GROUP_BUILTINS;
		case name_domain::function: return LESH_PAGER_GROUP_FUNCTIONS;
		case name_domain::alias: return LESH_PAGER_GROUP_ALIASES;
		case name_domain::variable: return LESH_PAGER_GROUP_VARIABLES;
		default: return LESH_PAGER_GROUP_NONE;
	}
}

// The table a name of `which` came from, whatever the settings (#381).
[[nodiscard]] leshper::pager_origin domain_origin(name_domain which) noexcept {
	switch (which) {
		case name_domain::builtin: return leshper::pager_origin::builtin;
		case name_domain::function: return leshper::pager_origin::function;
		case name_domain::alias: return leshper::pager_origin::alias;
		case name_domain::variable: return leshper::pager_origin::variable;
		default: return leshper::pager_origin::none;
	}
}

// The default settings, for a query that carries none.
constexpr leshper::completion_settings kDefaultSettings{};

// `~` and `~/...`, EXPANDED FOR THE LISTING ONLY (spec 6.9).
//
// `$HOME` IS THE SHELL'S VARIABLE (#267), and reading it is not the door `$VAR`
// was refused. The difference is what is being asked: expanding `$VAR` means
// running the expander, which is arbitrary shell evaluation on the keystroke
// path and the thing #11 made structurally impossible here; reading `$HOME` is
// one lookup that every shell does for `~`. It is the variable and not `environ`
// because the two part company: `export HOME=/x` in the session changes the
// variable and not the process environment (#218), and the prompt and `cd`
// already follow the variable. `HOME=/tmp` typed on the line and not yet run is
// still not honoured - the same answer the completer gives for every other
// unexecuted assignment on the line.
//
// The process environment is the fallback only when the knowledge has no answer:
// no shell attached, or a knowledge that reads no variables. A shell with HOME
// unset lands there too, which walks the login home rather than nothing.
//
// `~user` IS NOT EXPANDED in v1: it needs `getpwnam`, which is a database lookup
// with its own failure modes, and no candidate is offered rather than a wrong
// directory being walked.
[[nodiscard]] tl::small_string expand_tilde_for_listing(const shell_knowledge* knowledge,
                                                        std::string_view directory) {
	if (directory.empty() || directory.front() != '~')
		return tl::small_string{directory};
	if (directory.size() > 1 && directory[1] != '/')
		return tl::small_string{};  // `~user/` - unsupported, and no directory to walk
	std::string_view home;
	if (knowledge == nullptr || !knowledge->variable(std::string_view{"HOME"}, home)) {
		const char* from_environment = std::getenv("HOME");
		home = from_environment == nullptr ? std::string_view{} : std::string_view{from_environment};
	}
	if (home.empty())
		return tl::small_string{};
	tl::small_string where{home};
	if (!where.empty() && where.back() == '/')
		where.pop_back();
	where.append(directory.substr(1));
	return where;
}

} // namespace

// ---------------------------------------------------------------------------
// Quoting
// ---------------------------------------------------------------------------

namespace {

// A byte no backslash can carry: C0 controls and DEL. A backslash before a
// newline is a line continuation, so `a<NL>b` quoted that way reads back as
// `ab` (#267); the rest would reach the buffer raw and draw as nothing.
[[nodiscard]] constexpr bool is_control(char c) noexcept {
	const auto byte = static_cast<unsigned char>(c);
	return byte < 0x20 || byte == 0x7f;
}

// Whether every brace in `text` is of a pair that no shell expands (completion.h).
[[nodiscard]] bool braces_are_text(std::string_view text) noexcept {
	bool open = false;
	for (std::size_t at = 0; at < text.size(); ++at) {
		const char c = text[at];
		if (c == '{') {
			// `{}` and `{a}` as a whole word may be more to zsh than text.
			if (open || at == 0)
				return false;
			open = true;
		} else if (c == '}') {
			if (!open)
				return false;
			open = false;
		} else if (open && (c == ',' || (c == '.' && at + 1 < text.size() && text[at + 1] == '.'))) {
			return false;
		}
	}
	return !open;
}

} // namespace

bool needs_quoting(std::string_view text, bool braceccl) noexcept {
	if (text.empty())
		return false;
	if (text.front() == '~' || text.front() == '#')
		return true;
	bool braces = false;
	for (std::size_t at = 0; (at = text.find_first_of(kAlwaysSpecial, at)) != std::string_view::npos; ++at) {
		if (text[at] != '{' && text[at] != '}')
			return true;
		braces = true;
	}
	if (braces && (braceccl || !braces_are_text(text)))
		return true;
	return std::any_of(text.begin(), text.end(), is_control);
}

namespace {

// One control byte as a `$'...'` escape: the named C escapes, octal for the rest.
template <typename Into>
void escape_control(char c, Into& into) {
	into.push_back('\\');
	switch (c) {
		case '\a': into.push_back('a'); return;
		case '\b': into.push_back('b'); return;
		case '\f': into.push_back('f'); return;
		case '\n': into.push_back('n'); return;
		case '\r': into.push_back('r'); return;
		case '\t': into.push_back('t'); return;
		case '\v': into.push_back('v'); return;
		default: break;
	}
	const auto byte = static_cast<unsigned char>(c);
	into.push_back(static_cast<char>('0' + ((byte >> 6) & 7)));
	into.push_back(static_cast<char>('0' + ((byte >> 3) & 7)));
	into.push_back(static_cast<char>('0' + (byte & 7)));
}

// BACKSLASHES, AND `$'...'` AROUND A RUN OF CONTROL BYTES (#267). zsh's spelling,
// measured over a pty: a file `xa<NL>b` completes as `xa$'\n'b`, and `yc<TAB>d e`
// as `yc$'\t'd\ e` - the quote covers the control bytes and nothing else, so the
// rest of the name reads the way it always did. bash puts a raw newline inside
// single quotes instead, which inserts a line break into the edit line; fish's
// `\n` is fish syntax and means `n` to a POSIX shell.
template <typename Into>
void quote_onto(std::string_view text, Into& into, bool braceccl) {
	const bool braces = braceccl || !braces_are_text(text);
	for (std::size_t at = 0; at < text.size(); ++at) {
		const char c = text[at];
		if (is_control(c)) {
			into.push_back('$');
			into.push_back('\'');
			for (; at < text.size() && is_control(text[at]); ++at)
				escape_control(text[at], into);
			into.push_back('\'');
			--at;
			continue;
		}
		const bool special = (kAlwaysSpecial.find(c) != std::string_view::npos
		                      && (braces || (c != '{' && c != '}')))
		                     || (at == 0 && (c == '~' || c == '#'));
		if (special)
			into.push_back('\\');
		into.push_back(c);
	}
}

} // namespace

// A candidate's own text is leshper's string (#350 stage 6b).
void quote_into(std::string_view text, tl::small_string& into, bool braceccl) {
	quote_onto(text, into, braceccl);
}

void unquote_into(std::string_view text, tl::small_string& into) {
	// WHAT THE USER TYPED, READ BACK AS A NAME. Only what a half-typed word can
	// contain: backslash escapes and the two quote forms, taken as delimiters. No
	// expansion of any kind - see the file header. An UNTERMINATED quote runs to
	// the end, because that is what a word being typed looks like.
	//
	// A backslash inside double quotes escapes anything here, where POSIX 2.2.3
	// makes it special only before `$`, `` ` ``, `"`, `\\` and a newline. The
	// difference shows only on `"a\b"`, where the shell keeps the backslash and
	// this drops it - a candidate then fails to match a file literally named
	// `a\b`, which is a missing completion and never a wrong insertion.
	//
	// `$'...'` is read back too (#267): it is what `quote_into` writes for a
	// control byte, and a second Tab on `xa$'\n'` must match `xa<NL>b`.
	enum class inside : std::uint8_t { plain, single_quoted, double_quoted, dollar_single };
	inside where = inside::plain;
	for (std::size_t at = 0; at < text.size(); ++at) {
		const char c = text[at];
		if (where == inside::dollar_single) {
			if (c == '\'') {
				where = inside::plain;
			} else if (c == '\\' && at + 1 < text.size()) {
				// The lexer's own decoder: one escape table, the shell's.
				const syntax::ansi_c_step step = syntax::decode_ansi_c_escape(text, at);
				for (std::uint8_t i = 0; i < step.count; ++i)
					into.push_back(static_cast<char>(step.bytes[i]));
				at += step.consumed - 1;
			} else {
				into.push_back(c);
			}
			continue;
		}
		if (where == inside::plain && c == '$' && at + 1 < text.size() && text[at + 1] == '\'') {
			where = inside::dollar_single;
			++at;
			continue;
		}
		if (where == inside::single_quoted) {
			if (c == '\'')
				where = inside::plain;
			else
				into.push_back(c);
			continue;
		}
		if (c == '\\' && at + 1 < text.size()) {
			into.push_back(text[++at]);
			continue;
		}
		if (where == inside::double_quoted) {
			if (c == '"')
				where = inside::plain;
			else
				into.push_back(c);
			continue;
		}
		if (c == '\'') {
			where = inside::single_quoted;
			continue;
		}
		if (c == '"') {
			where = inside::double_quoted;
			continue;
		}
		into.push_back(c);
	}
}

// ---------------------------------------------------------------------------
// Matching (#371)
// ---------------------------------------------------------------------------

bool folds_case(leshper::complete_case mode, std::string_view typed) noexcept {
	switch (mode) {
		case leshper::complete_case::sensitive:
			return false;
		case leshper::complete_case::insensitive:
			return true;
		case leshper::complete_case::smart:
			break;
	}
	return std::none_of(typed.begin(), typed.end(), [](char c) { return c >= 'A' && c <= 'Z'; });
}

bool name_matcher::operator()(std::string_view name) const noexcept {
	const auto same = [this](char a, char b) { return fold_case ? fold(a) == fold(b) : a == b; };
	switch (stage) {
		case match_stage::prefix:
			if (name.size() < typed.size())
				return false;
			for (std::size_t at = 0; at < typed.size(); ++at)
				if (!same(name[at], typed[at]))
					return false;
			return true;
		case match_stage::substring:
			if (typed.empty())
				return true;
			for (std::size_t at = 0; at + typed.size() <= name.size(); ++at) {
				std::size_t k = 0;
				while (k < typed.size() && same(name[at + k], typed[k]))
					++k;
				if (k == typed.size())
					return true;
			}
			return false;
		case match_stage::subsequence: {
			std::size_t k = 0;
			for (std::size_t at = 0; at < name.size() && k < typed.size(); ++at)
				if (same(name[at], typed[k]))
					++k;
			return k == typed.size();
		}
	}
	return false;
}

bool name_matcher::positions(std::string_view name, tl::vector<leshper::panel_span>& out) const {
	const auto same = [this](char a, char b) { return fold_case ? fold(a) == fold(b) : a == b; };
	const auto put = [&out](std::size_t from, std::size_t to) {
		if (to <= from)
			return;
		out.push_back(leshper::panel_span{static_cast<std::uint32_t>(from),
		                                  static_cast<std::uint32_t>(to)});
	};
	switch (stage) {
		case match_stage::prefix:
		case match_stage::substring: {
			// The same tests `operator()` makes, keeping where the substring sat.
			if (stage == match_stage::prefix) {
				if (!(*this)(name))
					return false;
				put(0, typed.size());
				return true;
			}
			if (typed.empty())
				return true;
			for (std::size_t at = 0; at + typed.size() <= name.size(); ++at) {
				std::size_t k = 0;
				while (k < typed.size() && same(name[at + k], typed[k]))
					++k;
				if (k == typed.size()) {
					put(at, at + typed.size());
					return true;
				}
			}
			return false;
		}
		case match_stage::subsequence: {
			// Checked first, so a name that does not match leaves `out` alone.
			if (!(*this)(name))
				return false;
			// `mark` keeps a span of the candidate before from being extended
			// into this one: only a span this call wrote merges.
			const std::size_t mark = out.size();
			std::size_t k = 0;
			for (std::size_t at = 0; at < name.size() && k < typed.size(); ++at) {
				if (!same(name[at], typed[k]))
					continue;
				++k;
				if (out.size() > mark && out.back().end == at)
					out.back().end = static_cast<std::uint32_t>(at + 1);
				else
					put(at, at + 1);
			}
			return true;
		}
	}
	return false;
}

// ---------------------------------------------------------------------------
// The token under the cursor
// ---------------------------------------------------------------------------

namespace {

// Whether `word` ends inside a quote it opened.
bool ends_inside_quotes(std::string_view word) noexcept {
	char open = 0;
	for (std::size_t at = 0; at < word.size(); ++at) {
		const char c = word[at];
		if (c == '\\' && open != '\'')
			++at;
		else if (open == 0 && (c == '\'' || c == '"'))
			open = c;
		else if (c == open)
			open = 0;
	}
	return open != 0;
}

} // namespace

token_under_cursor classify_token(std::string_view buffer, std::size_t cursor,
                                  const syntax::cursor_facts& at) {
	token_under_cursor found;
	cursor = std::min(cursor, buffer.size());
	found.from = cursor;
	if (at.role == cursor_role::none)
		return found;  // inside a comment or an operator: nothing to complete

	// WHERE A COMMAND'S NAME WOULD STAND. A reserved word is one until its last
	// letter: `do` on its way to `docker`. Only `in` and `]]` never are.
	bool names_command = at.role == cursor_role::command_name;
	if (at.role == cursor_role::keyword) {
		const std::string_view word = buffer.substr(at.word.offset, at.word.length);
		names_command = word != "in" && word != "]]";
	}
	const bool redirect = at.role == cursor_role::redirect_target;
	const bool here_doc = at.role == cursor_role::here_doc;

	// Nothing covers the cursor: a fresh word is beginning here. `ls <Tab>`
	// completes paths, `<Tab>` on an empty line and `ls | <Tab>` commands.
	if (at.token == syntax::no_token && !here_doc) {
		found.source = names_command ? completion_source::command : completion_source::path;
		found.redirect_target = redirect;
		return found;
	}

	const std::string_view typed = buffer.substr(at.word.offset, cursor - at.word.offset);
	found.in_text = here_doc || ends_inside_quotes(typed);

	// `$name` and `${name`, and ONLY those two: the tail after the last `$` has
	// to be a name for this to be a variable completion, which rules out `$(`,
	// `${#`, `$?` and everything else that is not a plain parameter. A `$'` is a
	// quote and not an expansion - it is what `quote_into` writes for a control
	// byte (#267) - so it is stepped over.
	std::size_t dollar = typed.size();
	while ((dollar = typed.rfind('$', dollar == 0 ? 0 : dollar - 1)) != std::string_view::npos) {
		if (dollar + 1 >= typed.size() || typed[dollar + 1] != '\'')
			break;
		if (dollar == 0) {
			dollar = std::string_view::npos;
			break;
		}
	}
	if (dollar != std::string_view::npos) {
		std::size_t name_at = dollar + 1;
		if (name_at < typed.size() && typed[name_at] == '{')
			++name_at;
		const std::string_view name = typed.substr(name_at);
		if (shell_name::is_run(name)) {
			found.source = completion_source::variable;
			found.from = at.word.offset + name_at;
			return found;
		}
		// A `$` that is not a plain parameter. NO CANDIDATES, and that is the
		// no-expander rule showing: completing a path whose prefix contains an
		// expansion would mean knowing what it expands to.
		return found;
	}

	// THE VALUE OF AN ASSIGNMENT IS A PATH, not a command name. `FOO=ba<Tab>` is
	// completing what `FOO` will be set to, and POSIX 2.6.1 even makes a tilde
	// after the `=` eligible for expansion - so the component starts after the
	// `=` and the rest of this function treats it as any other path.
	std::size_t component = at.word.offset;
	if (at.role == cursor_role::assignment) {
		const std::size_t equals = typed.find('=');
		names_command = equals == std::string_view::npos;
		if (!names_command)
			component += equals + 1;
	}
	const std::string_view value = query_after(typed, component - at.word.offset);

	// POSIX 2.9.1.1: a command name containing a slash is a pathname and is
	// looked up in no table. So is a word that is not in command position.
	const std::size_t slash = value.rfind('/');
	if (names_command && slash == std::string_view::npos) {
		found.source = completion_source::command;
		found.from = component;
		return found;
	}

	found.source = completion_source::path;
	found.redirect_target = redirect;
	if (slash == std::string_view::npos) {
		found.from = component;
	} else {
		found.directory = value.substr(0, slash + 1);
		found.from = component + slash + 1;
	}
	return found;
}

// ---------------------------------------------------------------------------
// The reader
// ---------------------------------------------------------------------------

const directory_reader& posix_directory_reader() noexcept {
	static const posix_reader one;
	return one;
}

// ---------------------------------------------------------------------------
// The provider registry's side of the completer (#308)
// ---------------------------------------------------------------------------

namespace {

// A description as the popup can hold it: clipped to 200 bytes, never inside
// a UTF-8 sequence.
[[nodiscard]] std::string_view clip_description(std::string_view text) noexcept {
	constexpr std::size_t kMost = 200;
	if (text.size() <= kMost)
		return text;
	std::size_t end = kMost;
	while (end > 0 && (static_cast<unsigned char>(text[end]) & 0xC0u) == 0x80u)
		--end;
	return text.substr(0, end);
}

} // namespace

completion_context context_for(std::span<const std::string_view> words,
                               std::size_t current) noexcept {
	if (current >= words.size())
		return completion_context::argument;
	if (current == 0)
		return completion_context::command;
	const std::string_view word = words[current];
	if (!word.empty() && word.front() == '-')
		return completion_context::option;
	const std::string_view before = words[current - 1];
	if (before.size() > 1 && before.front() == '-' && before != "--")
		return completion_context::option_value;
	return completion_context::argument;
}

// WHAT A PROVIDER WRITES INTO: rows in the completer's staging arena, plus
// which of the generic walks it asked for. `ask` runs the registry once;
// `emit` turns the rows into candidates under one matcher stage, and runs the
// walks under the same stage - so a provider is called once per Tab however
// many stages the matcher needs.
class completer_sink final : public provider_sink {
public:
	completer_sink(const shell_completer& owner, token_under_cursor& found,
	               completion_result& into) noexcept
		: _owner(owner), _found(found), _into(into) {}

	// Whether a provider narrowed the word (#407): `found` then names the tail.
	[[nodiscard]] bool narrowed() const noexcept { return _narrowed; }
	// Whether every path the answer offers is a name in the word's directory
	// (#410): files or directories asked for, no CDPATH base, and no path the
	// provider staged itself.
	[[nodiscard]] bool paths_from_word_directory() const noexcept {
		if (!_want_files && !_want_directories)
			return false;
		if (_owner._cdpath_bounds.size() >= 2)
			return false;
		for (const shell_completer::staged_candidate& row : _owner._staged)
			if (row.kind != leshper::pager_kind::plain && row.kind != leshper::pager_kind::word)
				return false;
		return true;
	}

	bool ask(const completion_query& query, std::size_t cursor, line_context& lines,
	         const line_context::place& at) {
		const std::string_view buffer = query.buffer;
		const shell_completer& o = _owner;
		_buffer = buffer;
		_cursor = cursor;
		o._staged.clear();
		o._staged_text.clear();
		o._sections.clear();
		o._cdpath.clear();
		o._cdpath_bounds.clear();
		// A word with no command before it is a command's name - `./scr<Tab>` is a
		// path in command position - or a word of `for` or `case`, and no provider
		// owns either.
		if (at.facts.command == syntax::no_node)
			return false;
		switch (o.words_meant(lines, at,
		                      buffer.substr(at.facts.word.offset, cursor - at.facts.word.offset))) {
			case shell_completer::meant::nothing:
				return false;
			case shell_completer::meant::command:
				// The alias ended in `;` or `|`: this word is the next command.
				if (!_found.directory.empty())
					return false;
				_want_commands = true;
				_into.source = provider_source::core;
				return true;
			case shell_completer::meant::argument:
				break;
		}
		_directory.clear();
		unquote_into(_found.directory, _directory);

		provider_request request;
		request.words = std::span<const std::string_view>{o._words.data(), o._words.size()};
		request.current = o._words.size() - 1;
		request.prefix = o._words.back();
		request.context = context_for(request.words, request.current);
		request.knowledge = o._knowledge;
		request.automatic = query.automatic;
		request.open = query.open && !query.late;
		request.waits = o._waited_for_disk && query.waits == source_patience::waited
		                    ? source_patience::may_wait
		                    : query.waits;
		request.slow = o._slow;
		request.refs = &o._providers->refs();
		provider_source source = provider_source::none;
		_about = request;
		const bool said = o._providers->dispatch(request, *this, source) || _in_part;
		// THE FILES THAT SUIT THE COMMAND (#407), for a list of files whose source has
		// no word on it. A user's own provider is left as it is.
		if (source != provider_source::user && _suits.empty() && !_waiting && (_want_files || !said))
			_suits = o._providers->suitable_for(_about);
		if (!said) {
			if (_suits.empty())
				return false;
			_want_files = true;
		}
		if (source == provider_source::none)
			source = provider_source::core;
		_into.source = source;
		return true;
	}

	// WHAT A SHELL FUNCTION SAID (#487), in readline's terms: a match takes the
	// place of the word from the last break character on, whatever was typed of it,
	// and goes in as it is unless it names a file. `typed_on`: the word has grown
	// since, and only the matches that begin with it are left.
	void take(const completion_reply& told, std::size_t begin, std::string_view buffer,
	          std::size_t cursor, bool typed_on) {
		using kind = completion_reply::kind;
		const shell_completer& o = _owner;
		_buffer = buffer;
		_cursor = cursor;
		o._staged.clear();
		o._staged_text.clear();
		o._sections.clear();
		o._cdpath.clear();
		o._cdpath_bounds.clear();
		_from_function = _narrowed = true;
		_quotes = told.filenames && !told.verbatim;
		_quote = told.quote;
		_found.source = completion_source::path;
		_found.redirect_target = false;
		_found.directory = {};
		_found.from = begin + told.from;

		// NAMES IN THE DIRECTORY THAT WAS TYPED are listed without it, and it stays
		// in the line as it is spelled there: `~/`, `$HOME/`.
		std::string_view raw = buffer.substr(_found.from, cursor - _found.from);
		std::size_t cut = 0;
		if (const std::size_t slash = raw.rfind('/');
		    told.filenames && _quote == '\0' && slash != std::string_view::npos) {
			_directory.clear();
			unquote_into(raw.substr(0, slash + 1), _directory);
			bool all = true;
			for (std::size_t i = 0; i < told.matches.size() && all; ++i)
				all = told[i].size() > _directory.size() && told[i].starts_with(_directory);
			if (all) {
				cut = _directory.size();
				_found.directory = raw.substr(0, slash + 1);
				_found.from += slash + 1;
				raw.remove_prefix(slash + 1);
			}
		}
		tl::small_string typed;
		if (_quote != '\0')
			typed.assign(raw), --_found.from;  // the quote is written with the match
		else
			unquote_into(raw, typed);
		// One that does not begin with what was typed is offered all the same, and
		// then none can be filtered by what is typed next.
		bool begins = true;
		for (std::size_t i = 0; i < told.matches.size() && begins; ++i)
			begins = told[i].substr(cut).starts_with(typed);
		_depends_on_word = !begins;
		if (told.keep_order)
			in_order();
		for (std::size_t i = 0; i < told.matches.size(); ++i) {
			leshper::pager_kind as = told.no_space ? leshper::pager_kind::plain
			                         : told.filenames ? leshper::pager_kind::file
			                                          : leshper::pager_kind::word;
			std::string_view name = told[i].substr(cut);
			if (typed_on && !name.starts_with(typed))
				continue;
			if (told.matches[i].is == kind::directory) {
				as = leshper::pager_kind::directory;
				if (name.size() > 1 && name.ends_with('/'))
					name.remove_suffix(1);  // the kind writes it
			}
			stage(name, as, {}, leshper::pager_origin::none, !begins);
		}
	}

	// THE ANSWER `ask` GOT LAST TIME (#457), for the same word a letter longer
	// or shorter: the rows are still staged, and this puts back the rest.
	void recall(std::string_view buffer, std::size_t cursor) {
		const shell_completer::held_answer& held = _owner._held;
		_buffer = buffer;
		_cursor = cursor;
		_want_files = held.want_files;
		_want_directories = held.want_directories;
		_want_commands = held.want_commands;
		_only_programs = held.only_programs;
		_changes_at = held.changes_at;
		_files_if_nothing = held.files_if_nothing;
		_first = held.first;
		_from_function = held.from_function;
		_subcommands = held.subcommands;
		_suits = held.suits;
		narrow(held.narrowed_by);
		_into.source = held.tier;
	}
	// And what `recall` needs of this one.
	void remember(shell_completer::held_answer& held) const noexcept {
		held.depends_on_word = _depends_on_word;
		held.changes_at = _changes_at;
		held.want_files = _want_files;
		held.want_directories = _want_directories;
		held.want_commands = _want_commands;
		held.only_programs = _only_programs;
		held.files_if_nothing = _files_if_nothing;
		held.first = _first;
		held.from_function = _from_function;
		held.subcommands = _subcommands;
		held.suits.assign(_suits);
		held.narrowed_by = _narrowed_by;
		held.tier = _into.source;
	}

	[[nodiscard]] bool waiting() const noexcept { return _waiting; }
	// Nothing the provider put in matches: true when the files may be tried, which
	// the next `emit` does. Not remembered - a shorter word starts over.
	bool fall_back() noexcept {
		return _files_if_nothing && !std::exchange(_fell_back, true);
	}
	// `put_first`'s row to the front.
	void put_first_row() const {
		tl::vector<candidate>& rows = _into.candidates;
		if (_first.empty())
			return;
		for (candidate& one : rows)
			if (one.text == _first) {
				std::rotate(rows.begin(), &one, &one + 1);
				return;
			}
	}

	// What the answer is ranked by (#461). A function of the user's has an order
	// of its own, or none; either way its rows stay where they are.
	[[nodiscard]] completion_usage::by ranked_by() const noexcept {
		if (_depends_on_word)
			return completion_usage::by::nothing;
		if (_want_directories && !_want_files)
			return completion_usage::by::directories;
		return _want_commands ? completion_usage::by::commands
		       : _subcommands ? completion_usage::by::subcommands
		                      : completion_usage::by::nothing;
	}
	void subcommands_of(std::string_view command, const spec::command_spec& spec,
	                    spec::index node) override {
		if (_owner._usage == nullptr)
			return;
		_subcommands = true;
		_owner._usage->subcommands_of(command, spec, node);
	}

	void emit(const shell_completer::gather_pass& pass) {
		const shell_completer& o = _owner;
		for (const shell_completer::staged_candidate& row : o._staged) {
			const std::string_view label{o._staged_text.data() + row.label_at, row.label_length};
			if (!row.replacement && !pass.match(label))
				continue;
			candidate one;
			one.kind = row.kind;
			one.origin = row.origin;
			one.group = pass.groups ? row.group : LESH_PAGER_GROUP_NONE;
			one.first_span = row.order;
			_ordered |= row.order != 0;
			if (_from_function && (!_quotes || _quote != '\0'))
				write_match(label, row.kind, one.text);
			else if (needs_quoting(label, pass.braceccl))
				quote_into(label, one.text, pass.braceccl);
			else
				one.text.assign(label);
			std::size_t length = row.description_length;
			if (one.set_description(_into.descriptions.size(), length))
				_into.descriptions.append(
					std::string_view{o._staged_text.data() + row.description_at, length});
			_into.candidates.push_back(std::move(one));
		}
		if (pass.groups)
			_into.group_titles.assign(o._sections);
		const std::size_t files_at = _into.candidates.size();
		if (_want_files || _want_directories || _fell_back)
			o.gather_paths(_found.directory, pass, _into.candidates, !_want_files && !_fell_back);
		for (std::size_t i = 0; i + 1 < o._cdpath_bounds.size(); i += 2)
			o.gather_paths(_found.directory, pass, _into.candidates, true,
			               std::string_view{o._cdpath.data() + o._cdpath_bounds[i],
			                                o._cdpath_bounds[i + 1]});
		if (_want_commands) {
			tl::vector<tl::small_string> names;
			o.gather_commands(pass, _into.candidates, names, _only_programs);
			if (!_only_programs)
				o.gather_abbreviations(pass, _into);
		}
		if (!_ordered && _suits.empty())
			return;
		// Behind what was added in an order; and the files that suit in front of the
		// others, if there are any.
		const bool ordered = std::exchange(_ordered, true);
		std::size_t suited = 0;
		for (std::size_t i = files_at; i < _into.candidates.size(); ++i) {
			candidate& one = _into.candidates[i];
			const bool suits = !_suits.empty() && one.kind != leshper::pager_kind::directory
			                   && spec::suits_a(one.text, _suits);
			suited += suits ? 1 : 0;
			one.first_span = suits ? UINT32_MAX - 1 : UINT32_MAX;
		}
		if (!ordered && suited == 0) {
			_ordered = false;
			for (std::size_t i = files_at; i < _into.candidates.size(); ++i)
				_into.candidates[i].first_span = 0;
		}
	}
	// Whether rows carry a place of their own (`tidy`).
	[[nodiscard]] bool ordered() const noexcept { return _ordered; }

	void add(std::string_view label, leshper::pager_kind kind, std::string_view description,
	         leshper::pager_origin origin) override {
		// THE WORD'S DIRECTORY IS NOT REPLACED: the candidates replace the
		// component after the last `/` (completion.h), so a label must carry
		// that directory to be offered, and is offered without it.
		if (!_directory.empty()) {
			if (label.size() <= _directory.size()
			    || label.substr(0, _directory.size()) != std::string_view{_directory})
				return;
			label.remove_prefix(_directory.size());
		}
		stage(label, kind, description, origin, false);
	}

	void add_replacement(std::string_view label, leshper::pager_kind kind,
	                     std::string_view description) override {
		_depends_on_word = true;  // offered whatever was typed: not ours to filter
		stage(label, kind, description, leshper::pager_origin::none, true);
	}

	void narrow(std::size_t bytes) override {
		if (bytes == 0 || _narrowed)
			return;
		// The word as typed, from its start: its directory part, then the rest.
		const std::size_t start = _found.from - _found.directory.size();
		if (start + bytes > _cursor)
			return;
		const std::string_view raw = _buffer.substr(start, _cursor - start);
		if (raw.substr(0, bytes).find_first_of("'\"\\$`") != std::string_view::npos)
			return;
		const std::string_view tail = raw.substr(bytes);
		const std::size_t slash = tail.rfind('/');
		_found.directory = slash == std::string_view::npos ? std::string_view{}
		                                                   : tail.substr(0, slash + 1);
		_found.from = start + bytes + (slash == std::string_view::npos ? 0 : slash + 1);
		_directory.clear();
		unquote_into(_found.directory, _directory);
		_narrowed = true;
		_narrowed_by = bytes;
	}

	void files() override { _want_files = true; }
	void suitable(std::string_view suits) override { _suits = suits; }
	void section(std::string_view title) override {
		_section = LESH_PAGER_GROUP_NONE;
		if (title.empty())
			return;
		// The same title twice is one section.
		std::uint8_t at = LESH_PAGER_GROUP_OWN;
		for (std::string_view left{_owner._sections}; !left.empty(); ++at) {
			const std::string_view one = left.substr(0, left.find('\n'));
			if (one == title || at == 0xFF) {
				_section = at;
				return;
			}
			left.remove_prefix(one.size() + 1);
		}
		append_clean(title, _owner._sections);
		_owner._sections.push_back('\n');
		_section = at;
	}
	void wait() override { _waiting = true; }
	void files_if_nothing() override { _files_if_nothing = true; }
	void put_first(std::string_view label) override { _first = label; }
	void leave_to_key() override { _owner._left_to_key = true; }
	void answer_depends_on_word() override { _depends_on_word = true; }
	void answer_changes_at(std::string_view head) override { _changes_at = head; }
	void directories() override { _want_directories = true; }
	void commands() override { _want_commands = true; }
	void programs() override { _want_commands = _only_programs = true; }
	void in_order() override { _next = std::max(_next, 1u); }
	void answers_in_part() override { _in_part = true; }

	void directories_in(std::string_view base) override {
		if (base.empty())
			return;
		const shell_completer& o = _owner;
		o._cdpath_bounds.push_back(static_cast<std::uint32_t>(o._cdpath.size()));
		o._cdpath_bounds.push_back(static_cast<std::uint32_t>(base.size()));
		o._cdpath.append(base);
	}

	void delegate(const provider_request& request, std::size_t from) override {
		if (from >= request.words.size() || from > request.current || _depth >= 4) {
			files();
			return;
		}
		provider_request inner = request;
		inner.words = request.words.subspan(from);
		inner.current = request.current - from;
		inner.context = context_for(inner.words, inner.current);
		if (inner.current == 0) {
			commands();
			return;
		}
		_about = inner;
		++_depth;
		provider_source source = provider_source::none;
		const bool answered = _owner._providers->dispatch(inner, *this, source);
		--_depth;
		if (!answered)
			files();
	}

	[[nodiscard]] lesh_registry* editor_registry() const noexcept override {
		return _owner._providers->editor_registry();
	}

private:
	// A match of a function's as it goes into the line: behind the quote that is
	// open there, which is closed unless a directory's name goes on.
	void write_match(std::string_view label, leshper::pager_kind kind, tl::small_string& into) const {
		if (_quote == '\0') {
			into.assign(label);
			return;
		}
		into.push_back(_quote);
		for (const char c : label) {
			if (_quotes && _quote == '\'' && c == '\'')
				into += "'\\'";
			else if (_quotes && _quote == '"' && (c == '"' || c == '$' || c == '`' || c == '\\'))
				into.push_back('\\');
			into.push_back(c);
		}
		if (kind != leshper::pager_kind::directory)
			into.push_back(_quote);
	}

	void stage(std::string_view label, leshper::pager_kind kind, std::string_view description,
	           leshper::pager_origin origin, bool replacement) {
		if (label.empty())
			return;
		const shell_completer& o = _owner;
		shell_completer::staged_candidate row;
		row.label_at = static_cast<std::uint32_t>(o._staged_text.size());
		row.label_length = static_cast<std::uint32_t>(label.size());
		o._staged_text.append(label);
		row.description_at = static_cast<std::uint32_t>(o._staged_text.size());
		append_clean(clip_description(description), o._staged_text);
		row.description_length = static_cast<std::uint16_t>(o._staged_text.size() - row.description_at);
		row.kind = kind;
		row.origin = static_cast<std::uint8_t>(origin);
		row.replacement = replacement;
		row.group = _section;
		row.order = _next == 0 ? 0 : _next++;
		o._staged.push_back(row);
	}

	const shell_completer& _owner;
	token_under_cursor& _found;
	completion_result& _into;
	tl::small_string _directory;
	std::string_view _buffer;
	std::size_t _cursor = 0;
	bool _narrowed = false;
	bool _depends_on_word = false;
	std::string_view _changes_at;
	std::size_t _narrowed_by = 0;
	bool _want_files = false;
	bool _want_directories = false;
	bool _want_commands = false;
	bool _only_programs = false;
	bool _ordered = false;
	bool _in_part = false;
	std::uint32_t _next = 0;
	bool _waiting = false;
	bool _files_if_nothing = false;
	bool _fell_back = false;
	std::string_view _first;
	bool _subcommands = false;
	std::string_view _suits;
	std::uint8_t _section = LESH_PAGER_GROUP_NONE;
	provider_request _about;  // the innermost command that was asked about
	bool _from_function = false;
	bool _quotes = false;  // its matches are names, and quoted
	char _quote = '\0';    // the quote that is open in front of them
	std::uint8_t _depth = 0;
};

// ---------------------------------------------------------------------------
// The completer
// ---------------------------------------------------------------------------

namespace {

// WHAT A PROVIDER'S ANSWER TURNS ON, WITHIN ONE WORD (#457). Every native
// provider and every spec looks at the word's first byte, at a `-` that begins
// an option, and at the bytes that split a word: `/`, `=`, `:`, `@`. Two
// spellings that differ in none of these get the same rows from it, before the
// matching. Quotes and backslashes are out as well, so that adding a byte to the
// word is adding it to the name.
//
// A SINGLE DASH IS OUT: `-C` is an option's name and `-Cs` is its value.
[[nodiscard]] bool same_answer_for(std::string_view a, std::string_view b) noexcept {
	if (a.empty() || b.empty())
		return false;
	std::size_t same = 0;
	const std::size_t shorter = std::min(a.size(), b.size());
	while (same < shorter && a[same] == b[same])
		++same;
	if (same == 0)
		return false;
	const std::string_view longer = a.size() > b.size() ? a : b;
	const auto plain = [](std::string_view tail) {
		return tail.find_first_of("/=:@") == std::string_view::npos && !needs_quoting(tail, true);
	};
	if (!plain(a.substr(same)) || !plain(b.substr(same)))
		return false;
	if (longer.front() == '-' && a != b && (same < 2 || longer[1] != '-'))
		return false;
	return longer.substr(0, same).find_first_of("'\"$`") == std::string_view::npos
	       && longer[same - 1] != '\\';
}

// Whether the word that ends `line` holds a `!` that history expansion reads.
[[gnu::noinline]] bool holds_event(const shell_knowledge& shell, std::string_view line) {
	if (line.find('!') == std::string_view::npos)
		return false;
	bool holds = false;
	for (std::size_t at = 0; at < line.size(); ++at) {
		if (line[at] == '\\') {
			++at;
		} else if (line[at] == ' ') {
			holds = false;
		} else if (line[at] == '!') {
			// With the `$` in front and what is behind: `$!)` is no event.
			const std::size_t from = at > 0 && line[at - 1] == '$' && (at < 2 || line[at - 2] != '\\') ? at - 1 : at;
			holds = holds || shell.history_word(line.substr(from, at + 3 - from));
		}
	}
	return holds;
}

} // namespace

bool shell_completer::speaks_for(const completion_query& query, token_under_cursor& found) const {
	if (!_held.live || _held.depends_on_word || !query.follows)
		return false;
	const leshper::completion_settings& settings =
		query.settings != nullptr ? *query.settings : kDefaultSettings;
	if (settings.match_case != _held.match_case || settings.fuzzy != _held.fuzzy
	    || settings.groups != _held.groups || settings.dirs_first != _held.dirs_first)
		return false;
	const std::size_t start = _held.before.size();
	if (query.cursor < _held.replace_from || query.cursor > query.buffer.size()
	    || query.buffer.substr(0, start) != std::string_view{_held.before})
		return false;
	const std::string_view word = query.buffer.substr(start, query.cursor - start);
	if (!same_answer_for(word, _held.word))
		return false;
	if (const std::string_view head = _held.changes_at;
	    !head.empty()
	    && (word.substr(0, head.size()) == head)
	           != (std::string_view{_held.word}.substr(0, head.size()) == head))
		return false;
	// NEITHER PARSED NOR LEXED: the line up to the word is the one the answer was
	// made for, and the letters that differ are plain ones, so the word is what it
	// was - the same source, the same directory. The parse of the new line is the
	// reactors' and comes after this key.
	found.source = _held.source;
	found.redirect_target = _held.redirect_target;
	found.from = start;
	if (const std::size_t slash = word.rfind('/');
	    _held.source == completion_source::path && slash != std::string_view::npos) {
		found.directory = word.substr(0, slash + 1);
		found.from += slash + 1;
	}
	return true;
}

line_context& shell_completer::lines() const {
	if (_lines != nullptr)
		return *_lines;
	if (_own_lines == nullptr)
		_own_lines = tl::make_unique<line_context>();
	return *_own_lines;
}

bool shell_completer::listings_held(const token_under_cursor& found) const {
	if (_cache == nullptr)
		return false;
	const auto path_held = [this] {
		std::string_view path;
		return _knowledge == nullptr || !_knowledge->path(path) || _cache->path_held(path);
	};
	if (found.source == completion_source::command)
		return path_held();
	if (found.source != completion_source::path)
		return true;
	if (_held.want_commands && !path_held())
		return false;
	if (_held.answered && !_held.want_files && !_held.want_directories && !_held.files_if_nothing
	    && _cdpath_bounds.empty())
		return true;
	// `narrow` moved the directory past an option's name; it is not worth
	// working out here.
	if (_held.narrowed_by != 0)
		return false;
	const auto held = [&](std::string_view base) {
		tl::small_string where;
		return !directory_to_read(found.directory, base, where) || _cache->listing_held(where);
	};
	if ((!_held.answered || _held.want_files || _held.want_directories || _held.files_if_nothing)
	    && !held({}))
		return false;
	for (std::size_t i = 0; i + 1 < _cdpath_bounds.size(); i += 2)
		if (!held(std::string_view{_cdpath.data() + _cdpath_bounds[i], _cdpath_bounds[i + 1]}))
			return false;
	return true;
}

completion_refilter::verdict shell_completer::refilter(const completion_query& query,
                                                       const completion_result& held,
                                                       completion_refilter& into) const {
	using verdict = completion_refilter::verdict;
	into.rows.clear();
	into.spans.clear();
	token_under_cursor found;
	if (!speaks_for(query, found))
		return verdict::later;
	_typed.clear();
	unquote_into(query.buffer.substr(_held.replace_from, query.cursor - _held.replace_from), _typed);

	// A LONGER WORD KEEPS SOME OF THE ROWS, AND THEY ARE THE WHOLE ANSWER: a
	// name that matches it matches what the rows were gathered for. That holds
	// in each stage - a prefix, a substring and a subsequence of the longer word
	// are ones of the shorter too - and for case, which only gets stricter as
	// letters are added. So a stage that was empty stays empty, and the rows
	// gathered under `stage` are filtered under it. The one name a longer word
	// adds is a dotfile's, when the dot is the first letter.
	const std::string_view typed{_typed};
	const std::string_view gathered{_held.typed};
	const bool covered = typed.substr(0, gathered.size()) == gathered
	                     && !(gathered.empty() && !typed.empty() && typed.front() == '.');
	if (covered) {
		name_matcher match{typed, folds_case(_held.match_case, typed), _held.stage};
		for (std::size_t at = 0; at < held.candidates.size(); ++at) {
			const candidate& one = held.candidates[at];
			// A quoted name is matched as the name it stands for.
			std::string_view name{one.text};
			if (name.find('\\') != std::string_view::npos) {
				_unquoted.clear();
				unquote_into(name, _unquoted);
				name = _unquoted;
			}
			if (!match(name))
				continue;
			leshper::refiltered_row row;
			row.row = static_cast<std::uint32_t>(at);
			row.first_span = static_cast<std::uint32_t>(into.spans.size());
			(void)match.positions(one.text, into.spans);
			if (into.spans.size() - row.first_span > LESH_COMPLETION_MOST_SPANS)
				into.spans.resize(row.first_span + LESH_COMPLETION_MOST_SPANS);
			row.span_count = static_cast<std::uint16_t>(into.spans.size() - row.first_span);
			into.rows.push_back(row);
		}
		// Nothing left, and no looser stage to fall back to.
		if (!into.rows.empty()
		    || ((!_held.fuzzy || typed.empty() || _held.stage == match_stage::subsequence)
		        && !_held.files_if_nothing))
			return verdict::rows;
	}
	if (_held.from_function)
		return verdict::later;
	// FEWER LETTERS THAN IT WAS GATHERED FOR, or the fuzzy fallback: rows that
	// were never gathered. The sources' own copies have them.
	return listings_held(found) ? verdict::at_once : verdict::later;
}

shell_completer::meant shell_completer::words_meant(line_context& lines,
                                                    const line_context::place& at,
                                                    std::string_view word) const {
	word_list* words = &_typed_words;
	line_context::words_before(at.tree, at.facts, *words);
	if (words->size() == 0)
		return meant::nothing;
	// AS IF THE ALIAS'S VALUE HAD BEEN TYPED (#456): `gc --am` asks what `git
	// commit --am` would. Not where somebody registered a provider under the
	// alias's own name, which is an answer to `gc` and to nothing else.
	if (const syntax::alias_source* aliases = _knowledge == nullptr ? nullptr : _knowledge->aliases()) {
		cursor_role role{};
		if (lines.stands_for(at, *aliases, role, _meant_words) && !_providers->has_user((*words)[0])) {
			if (role == cursor_role::command_name)
				return meant::command;
			if (role != cursor_role::argument || _meant_words.size() == 0)
				return meant::nothing;
			words = &_meant_words;
		}
	}
	// THE TREE IS NOT READ PAST THIS POINT: a provider may be Lua, and Lua may
	// ask for a completion of its own.
	words->push(word);
	_words.clear();
	for (std::size_t i = 0; i < words->size(); ++i)
		_words.push_back((*words)[i]);
	return meant::argument;
}

void shell_completer::word_begins(std::string_view line, std::size_t cursor) const {
	if (_providers == nullptr)
		return;
	const line_context::place at = lines().at(line, cursor);
	if (at.facts.role != cursor_role::argument || at.facts.command == syntax::no_node
	    || words_meant(lines(), at, {}) != meant::argument)
		return;
	provider_request request;
	request.words = std::span<const std::string_view>{_words.data(), _words.size()};
	request.current = _words.size() - 1;
	request.knowledge = _knowledge;
	request.automatic = true;
	request.slow = _slow;
	_providers->word_begins(request);
}

void shell_completer::complete(const completion_query& query, completion_result& into) const {
	into.clear();
	std::size_t cursor = query.cursor;
	if (cursor > query.buffer.size())
		cursor = query.buffer.size();

	token_under_cursor found;
	const bool recalled = query.held && speaks_for(query, found);
	std::optional<line_context::place> at;
	if (!recalled) {
		at.emplace(lines().at(query.buffer, cursor));
		found = classify_token(query.buffer, cursor, at->facts);
	}
	into.replace_from = found.from;
	into.replace_to = cursor;
	_held.live = false;
	// `!!` is Enter's to replace, and a list of names beside it says nothing.
	if (query.automatic && _knowledge != nullptr && holds_event(*_knowledge, query.buffer.substr(0, cursor)))
		return;
	const completion_reply* told = nullptr;
	if (_functions != nullptr && at) {
		switch (_functions->ask(query, *at)) {
			case function_completions::says::nothing: break;
			case function_completions::says::left_to_key: return;
			case function_completions::says::run_first:
				into.waiting = into.runs_function = true;
				return;
			case function_completions::says::answered: told = &_functions->answer(); break;
		}
	}
	std::optional<completer_sink> sink;
	bool answered = false;
	// Nothing from it: whether the other sources may answer, and with what.
	bool only_files = false;
	if (told != nullptr) {
		using otherwise = completion_reply::otherwise;
		if (!told->matches.empty()) {
			sink.emplace(*this, found, into);
			sink->take(*told, _functions->begin(), query.buffer, cursor, cursor != _functions->cursor());
			answered = true;
		} else if (told->then == otherwise::nothing ||
		           (told->then == otherwise::files && found.source != completion_source::path)) {
			return;
		} else {
			only_files = true;
		}
	}
	if (found.source == completion_source::none || (query.automatic && found.in_text))
		return;
	const token_under_cursor word = found;  // before a provider narrows it
	_left_to_key = false;
	if (_slow != nullptr)
		_slow->begin(!query.automatic, (!query.open || query.late) && !query.held, query.waits);
	// THE SAME QUESTION COMES AGAIN when the child has said, and finds the
	// directory read just now.
	const auto wait_for_disk = [&] {
		if (_slow == nullptr || !_slow->pending())
			return false;
		into.candidates.clear();
		into.waiting = _waited_for_disk = true;
		return true;
	};

	// THE SETTINGS ARE A FIELD LOAD (#371): the registry's struct, borrowed
	// through the query, or the defaults.
	const leshper::completion_settings& settings =
		query.settings != nullptr ? *query.settings : kDefaultSettings;

	// What the user typed, read back as a name. The candidates are compared
	// against THIS and the insertion is quoted back from it, which is how
	// `my\ fi<Tab>` finds `my file.txt`.
	tl::small_string typed;
	unquote_into(query.buffer.substr(found.from, cursor - found.from), typed);

	// The per-Tab scratch. A member would make `complete` non-const and shared
	// across a nested read; a local is one allocation per Tab, which is what an
	// edit-scale event is allowed (the keystroke pins in allocation_tests.cpp are
	// about idle turns and self-insert, not this).
	tl::vector<tl::small_string> names;

	gather_pass pass;
	pass.match.typed = typed;
	pass.match.fold_case = folds_case(settings.match_case, typed);
	pass.groups = settings.groups;
	pass.automatic = query.automatic;
	pass.braceccl = _knowledge != nullptr && _knowledge->braceccl();

	// THE PROVIDER REGISTRY (#308): an argument - and only an argument - asks
	// the command's providers first, ONCE, before any matching. What they put
	// into the sink is filtered below by the same stages as everything else.
	// A command name, a variable and a redirection's target never get here, and
	// pay nothing: not the sink, not the word split.
	if (_usage != nullptr) {
		std::string_view here;
		if (_knowledge != nullptr)
			(void)_knowledge->variable("PWD", here);
		_usage->begin(query.buffer.substr(0, word.from - word.directory.size()), query.open, here,
		              _knowledge != nullptr ? _knowledge->aliases() : nullptr);
	}
	if (!answered && !only_files && _providers != nullptr && found.source == completion_source::path
	    && !found.redirect_target) {
		sink.emplace(*this, found, into);
		if (recalled)
			sink->recall(query.buffer, cursor);
		answered = recalled ? _held.answered
		                    : sink->ask(query, cursor, lines(), *at);
		if (_left_to_key)
			return;
		if (wait_for_disk())
			return;
		if (sink->waiting()) {
			_waited_for_disk = false;
			into.waiting = true;
			return;
		}
	}
	// `--color=al`: what is matched and replaced is `al` (#407).
	if (answered && sink->narrowed()) {
		into.replace_from = found.from;
		typed.clear();
		unquote_into(query.buffer.substr(found.from, cursor - found.from), typed);
		pass.match.typed = typed;
		pass.match.fold_case = folds_case(settings.match_case, typed);
	}

	// PREFIX FIRST, AND THE FALLBACKS ONLY WHEN IT FOUND NOTHING (#371): fish's
	// order - names that contain what was typed, then names that contain its
	// letters in order. A Tab whose prefix matches pays for none of it.
	const match_stage stages[] = {match_stage::prefix, match_stage::substring,
	                              match_stage::subsequence};
	const std::size_t passes = settings.fuzzy && !typed.empty() ? 3 : 1;
	for (std::size_t at = 0; into.candidates.empty(); ++at) {
		if (at == passes) {
			if (!answered || !sink->fall_back())
				break;
			at = 0;
		}
		pass.match.stage = stages[at];
		if (answered) {
			sink->emit(pass);
			continue;
		}
		switch (found.source) {
			case completion_source::command:
				gather_commands(pass, into.candidates, names);
				gather_abbreviations(pass, into);
				break;
			case completion_source::variable:
				// A variable is a WORD: no `ls -F` marker exists for one, and what
				// follows `$HOME` on the line is another word.
				gather_names(name_domain::variable, leshper::pager_kind::word, pass,
				             into.candidates, names);
				break;
			case completion_source::path:
				gather_paths(found.directory, pass, into.candidates);
				break;
			case completion_source::none:
				break;
		}
	}

	if (wait_for_disk())
		return;
	_waited_for_disk = false;
	tidy(into.candidates, settings, answered && sink->ordered());
	if (_usage != nullptr)
		rank_by_use(found, answered ? &*sink : nullptr, settings.groups, into.candidates);
	if (answered)
		sink->put_first_row();

	// WHERE EACH NAME MATCHED (#381), for the popup alone: the stage that found
	// the set, run once more per candidate after the sort, so the spans index
	// the candidates as offered. Against the candidate's TEXT, which is the
	// name as inserted: a name that needed quoting may not match its own
	// escaped spelling, and is then drawn with no highlight.
	if (settings.menu != leshper::complete_menu::popup && !query.popup)
		return;
	// THE LINKS' DIRECTORY (#410), for the popup alone: absolute, so a link
	// opens the file wherever the terminal's idea of the directory is.
	if (found.source == completion_source::path
	    && (answered ? sink->paths_from_word_directory() : true))
		link_directory_of(found.directory, into.link_directory);
	into.has_spans = true;
	for (candidate& one : into.candidates) {
		one.first_span = static_cast<std::uint32_t>(into.spans.size());
		(void)pass.match.positions(one.text, into.spans);
		one.span_count = static_cast<std::uint16_t>(into.spans.size() - one.first_span);
	}
	if (query.follows)
		hold(query, word, pass.match, answered, sink ? &*sink : nullptr, into.replace_from);
}

// THE ROWS USED MOST GO TO THE TOP (#461), a few of them. One pass found them
// all, so a name that merely contains what was typed never passes one that
// starts with it.
void shell_completer::rank_by_use(const token_under_cursor& found, const completer_sink* sink,
                                  bool groups, tl::vector<candidate>& candidates) const {
	using by = completion_usage::by;
	const by what = found.source == completion_source::command ? by::commands
	                : sink != nullptr                          ? sink->ranked_by()
	                                                           : by::nothing;
	if (what == by::directories) {
		tl::small_string where;
		_usage->clear_directories();
		link_directory_of(found.directory, where);
		_usage->directories_in(where);
		for (std::size_t i = 0; i + 1 < _cdpath_bounds.size(); i += 2) {
			const std::string_view base{_cdpath.data() + _cdpath_bounds[i], _cdpath_bounds[i + 1]};
			tl::small_string from;
			if (!directory_to_read(found.directory, base, from))
				continue;
			// A relative one is the current directory's.
			link_directory_of(from, where);
			_usage->directories_in(where);
		}
	}
	_usage->rank(what, candidates, groups);
}

void shell_completer::hold(const completion_query& query, const token_under_cursor& word,
                           const name_matcher& match, bool answered, const completer_sink* sink,
                           std::size_t replace_from) const {
	// Text is asked about by a key each time.
	if (word.in_text)
		return;
	const leshper::completion_settings& settings =
		query.settings != nullptr ? *query.settings : kDefaultSettings;
	const std::size_t start = word.from - word.directory.size();
	held_answer& held = _held;
	held.before.assign(query.buffer.substr(0, start));
	held.word.assign(query.buffer.substr(start, query.cursor - start));
	held.typed.assign(match.typed);
	held.stage = match.stage;
	held.source = word.source;
	held.redirect_target = word.redirect_target;
	held.match_case = settings.match_case;
	held.fuzzy = settings.fuzzy;
	held.groups = settings.groups;
	held.dirs_first = settings.dirs_first;
	held.answered = answered;
	held.depends_on_word = false;
	held.changes_at = {};
	held.want_files = held.want_directories = held.want_commands = held.subcommands = false;
	held.only_programs = false;
	held.suits.clear();
	held.files_if_nothing = false;
	held.first = {};
	held.from_function = false;
	held.narrowed_by = 0;
	held.tier = provider_source::none;
	if (sink != nullptr)
		sink->remember(held);
	else
		_cdpath_bounds.clear();
	held.replace_from = replace_from;
	held.live = true;
	// The scratch a key fills, at the most a word is likely to need.
	constexpr std::size_t kTypicalWord = 256;
	_typed.reserve(kTypicalWord);
	_unquoted.reserve(kTypicalWord);
}

void shell_completer::gather_names(name_domain which, leshper::pager_kind kind,
                                   const gather_pass& pass, tl::vector<candidate>& out,
                                   tl::vector<tl::small_string>& scratch) const {
	if (_knowledge == nullptr)
		return;
	scratch.clear();
	// DIRECTLY, ON THIS THREAD (#151). See completion.h: the loop reads shell state
	// while nothing executes, and inside an action nothing can.
	_knowledge->enumerate(which, scratch);
	const std::uint8_t group = pass.groups ? domain_group(which) : std::uint8_t{0};
	for (const tl::small_string& name : scratch) {
		if (pass.match(name))
			add_candidate(name, kind, out, pass.braceccl, group, domain_origin(which));
	}
}

// What each stands for is its description. NOTHING GOES BEHIND ONE, as in fish: the
// blank, or the Enter, that expands it is still to be typed.
void shell_completer::gather_abbreviations(const gather_pass& pass, completion_result& into) const {
	if (_knowledge == nullptr)
		return;
	tl::vector<tl::small_string> names;
	tl::vector<tl::small_string> texts;
	_knowledge->enumerate_described(name_domain::abbreviation, names, texts);
	for (std::size_t i = 0; i < names.size(); ++i) {
		if (!pass.match(names[i]) || _knowledge->classify(names[i]) != command_kind::alias)
			continue;
		add_candidate(names[i], leshper::pager_kind::plain, into.candidates, pass.braceccl,
		              pass.groups ? domain_group(name_domain::alias) : std::uint8_t{0},
		              leshper::pager_origin::alias);
		tl::small_string clean;
		append_clean(texts[i], clean);
		std::size_t length = clean.size();
		if (into.candidates.back().set_description(into.descriptions.size(), length))
			into.descriptions.append(clean.view().substr(0, length));
	}
}

void shell_completer::gather_commands(const gather_pass& pass, tl::vector<candidate>& out,
                                      tl::vector<tl::small_string>& scratch, bool programs) const {
	// A BUILTIN, A FUNCTION AND AN ALIAS ARE ALL `word`, and that is #138's
	// vocabulary rather than an omission: `ls -F` has a marker for a file and
	// none for a shell's own tables, and #137 fixed the marker as the only v1
	// description. F-21 paints those three distinctly on the LINE, which is the
	// highlighter's job over text the user has committed to - a candidate list is
	// not that. Adding three markers would be adding a description vocabulary the
	// pager does not have. With `groups` on (#371) they are told apart by the
	// header they are listed under instead.
	if (!programs)
		for (const name_domain table : {name_domain::builtin, name_domain::function, name_domain::alias})
			gather_names(table, leshper::pager_kind::word, pass, out, scratch);

	// THE `$PATH` WALK, AND THE SHELL DOES NOT DO IT. See shell_knowledge.h: the
	// shell hands over the split value and this side does the readdir, which is
	// the same readdir path completion is already doing and the same place a memo
	// would go.
	//
	// MEMOIZED PER TAB AND NOT ACROSS TABS, on this path: the directories are
	// visited once per call, and a `$PATH` element that appears twice is walked
	// once. The cache that survives between Tabs - spec 6.9's recorded v2 - is
	// `directory_cache` (#249), taken above when the completer was built with
	// one; it cannot go stale because a file watch guards every listing it keeps,
	// and this uncached walk is what an injected `directory_reader` still gets.
	if (_knowledge == nullptr)
		return;
	if (_cache != nullptr) {
		gather_cached_commands(pass, out);
		return;
	}
	const std::uint8_t group = pass.groups ? LESH_PAGER_GROUP_COMMANDS : 0;
	scratch.clear();
	_knowledge->enumerate(name_domain::path_directory, scratch);
	tl::vector<directory_reader::entry> entries;
	tl::vector<tl::small_string> walked;
	for (const tl::small_string& where : scratch) {
		if (std::find(walked.begin(), walked.end(), where) != walked.end())
			continue;
		walked.push_back(where);
		entries.clear();
		if (!_directories->read(where, entries))
			continue;
		for (const directory_reader::entry& one : entries) {
			if (one.directory || !one.executable)
				continue;
			if (!pass.match(one.name))
				continue;
			add_candidate(one.name, leshper::pager_kind::executable, out, pass.braceccl, group,
			              leshper::pager_origin::command);
		}
	}
}

void shell_completer::link_directory_of(std::string_view directory, tl::small_string& into) const {
	tl::small_string unquoted;
	unquote_into(directory, unquoted);
	tl::small_string where = expand_tilde_for_listing(_knowledge, unquoted);
	if (where.empty() && !unquoted.empty())
		return;
	if (!where.empty() && where.front() == '/') {
		into = std::move(where);
		return;
	}
	std::string_view pwd;
	if (_knowledge == nullptr || !_knowledge->variable("PWD", pwd) || pwd.empty() || pwd.front() != '/')
		return;
	into.assign(pwd);
	if (!where.empty()) {
		if (into.back() != '/')
			into.push_back('/');
		into.append(where);
	}
}

bool shell_completer::directory_to_read(std::string_view directory, std::string_view base,
                                        tl::small_string& into) const {
	tl::small_string unquoted;
	unquote_into(directory, unquoted);
	into = expand_tilde_for_listing(_knowledge, unquoted);
	if (into.empty() && !unquoted.empty())
		return false;  // `~user/`, or a `$HOME` that is not set: nothing to walk
	// CDPATH's base (#308): a relative directory read from under it.
	if (!base.empty() && (into.empty() || into.front() != '/')) {
		tl::small_string joined{base};
		if (joined.back() != '/')
			joined.push_back('/');
		joined.append(into);
		into = std::move(joined);
	}
	return true;
}

void shell_completer::gather_paths(std::string_view directory, const gather_pass& pass,
                                   tl::vector<candidate>& out, bool dirs_only,
                                   std::string_view base) const {
	tl::small_string where;
	if (!directory_to_read(directory, base, where))
		return;
	if (_cache != nullptr) {
		gather_cached_paths(where, pass, out, dirs_only);
		return;
	}
	if (_slow != nullptr && !_slow->may_read(where, true))
		return;

	tl::vector<directory_reader::entry> entries;
	if (!_directories->read(where, entries))
		return;
	// A DOTFILE IS OFFERED ONLY WHEN ASKED FOR, which is every shell's rule and
	// the reason `ls <Tab>` in a home directory is usable at all.
	const std::string_view typed = pass.match.typed;
	const bool wants_hidden = !typed.empty() && typed.front() == '.';
	for (const directory_reader::entry& one : entries) {
		if (!wants_hidden && !one.name.empty() && one.name.front() == '.')
			continue;
		if (dirs_only && !one.directory)
			continue;
		if (!pass.match(one.name))
			continue;
		// `file` and not `word` for an ordinary file (#229): the trailer is the
		// same space either way - a completed argument is followed by another
		// word (6.9) - but the KIND now also answers the renderer's colour
		// question, and an ordinary file wears the file palette (`*.ext`, then
		// `fi`) where a variable or a builtin never does. `word` conflated type
		// with trailer, and this branch is where the two were fused.
		const leshper::pager_kind kind = one.directory ? leshper::pager_kind::directory
			: one.symlink                     ? leshper::pager_kind::symlink
			: one.executable                  ? leshper::pager_kind::executable
			                                  : leshper::pager_kind::file;
		add_candidate(one.name, kind, out, pass.braceccl, pass.groups ? path_group(kind) : std::uint8_t{0});
	}
}

// --- The cached walks (#249) ------------------------------------------------
//
// THE SAME RULES AS THE TWO ABOVE, over a sorted listing: a binary search finds
// the prefix's rows instead of a scan comparing every entry, and an entry's kind
// is `stat`ed only when its name has already matched - and then remembered.
//
// THE SEARCH UNDER THE SETTINGS (#371). A prefix is one binary search whether
// or not it folds case: a folded one searches the listing's folded index
// (`directory_listing::with_folded_prefix`). Only the fuzzy fallbacks, which
// run when the prefix found nothing, walk every row.

namespace {

// Calls `each(row)` for every row of `listing` whose name `match` takes.
template <typename Each>
void walk_matches(const directory_listing& listing, const name_matcher& match, Each&& each) {
	const directory_listing::row* first = nullptr;
	const directory_listing::row* last = nullptr;
	const auto walk = [&] {
		for (const directory_listing::row* one = first; one != last; ++one)
			if (match(listing.name(*one)))
				each(*one);
	};
	if (match.stage != match_stage::prefix) {
		first = listing.begin();
		last = listing.end();
		walk();
		return;
	}
	const std::string_view typed = match.typed;
	if (!match.fold_case || typed.empty()) {
		listing.with_prefix(typed, first, last);
		for (const directory_listing::row* one = first; one != last; ++one)
			each(*one);
		return;
	}
	// Folded: the typed text lowered, then the listing's folded index.
	char small[64];
	tl::small_string large;
	char* lowered = small;
	if (typed.size() > sizeof small) {
		large.resize(typed.size());
		lowered = large.data();
	}
	for (std::size_t at = 0; at < typed.size(); ++at)
		lowered[at] = fold(typed[at]);
	listing.with_folded_prefix(std::string_view{lowered, typed.size()}, each);
}

// The same for who asks for the kind of each. Counting them first is nothing next
// to one kind asked for alone.
template <typename Each>
void for_each_match(const directory_listing& listing, const name_matcher& match, Each&& each) {
	if (listing.wants_count()) {
		std::size_t files = 0;
		walk_matches(listing, match, [&](const directory_listing::row& one) {
			files += directory_listing::is_file(one) ? 1 : 0;
		});
		listing.expect(files);
	}
	walk_matches(listing, match, each);
}

} // namespace

void shell_completer::gather_cached_commands(const gather_pass& pass,
                                             tl::vector<candidate>& out) const {
	// The value, not the split: the cache compares it with the one its watch was
	// built for, and that compare is how an assignment to `PATH` re-targets it.
	std::string_view path;
	if (!_knowledge->path(path))
		return;
	const std::uint8_t group = pass.groups ? LESH_PAGER_GROUP_COMMANDS : 0;
	const std::size_t count = _cache->sync_path(path);
	for (std::size_t i = 0; i < count; ++i) {
		const directory_listing* listing = _cache->path_listing(i);
		if (listing == nullptr)
			continue;
		for_each_match(*listing, pass.match, [&](const directory_listing::row& one) {
			const std::uint8_t kind = listing->kind_of(one);
			if ((kind & entry_directory) != 0 || (kind & (entry_executable | entry_unsaid)) == 0)
				return;
			add_candidate(listing->name(one), leshper::pager_kind::executable, out, pass.braceccl, group,
			              leshper::pager_origin::command);
		});
	}
}

void shell_completer::gather_cached_paths(std::string_view where, const gather_pass& pass,
                                          tl::vector<candidate>& out, bool dirs_only) const {
	const std::string_view typed = pass.match.typed;
	const directory_listing* listing = _cache->listing(where, typed.empty() && !dirs_only);
	if (listing == nullptr)
		return;
	const bool wants_hidden = !typed.empty() && typed.front() == '.';
	const auto offer = [&](const directory_listing::row& one) {
		const std::string_view name = listing->name(one);
		if (!wants_hidden && name.front() == '.')
			return;
		if (dirs_only && directory_listing::is_file(one))
			return;
		const std::uint8_t kind = listing->kind_of(one);
		if (dirs_only && (kind & (entry_directory | entry_unsaid)) == 0)
			return;
		const leshper::pager_kind as = (kind & entry_unsaid) != 0 ? leshper::pager_kind::plain
			: (kind & entry_directory) != 0                         ? leshper::pager_kind::directory
			: (kind & entry_symlink) != 0                           ? leshper::pager_kind::symlink
			: (kind & entry_executable) != 0                        ? leshper::pager_kind::executable
			                                                        : leshper::pager_kind::file;
		add_candidate(name, as, out, pass.braceccl, pass.groups ? path_group(as) : std::uint8_t{0});
	};
	if (dirs_only)
		walk_matches(*listing, pass.match, offer);
	else
		for_each_match(*listing, pass.match, offer);
}

} // namespace lesh::ui
