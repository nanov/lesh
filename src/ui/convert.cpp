#include "ui/convert.h"

#include "leshper/abi.h"
#include "leshper/keymap.h"
#include "leshtl/arena.h"
#include "leshtl/decimal.h"
#include "runtime/alias_packs.h"
#include "runtime/builtins.h"
#include "runtime/shell_state.h"
#include "runtime/zle.h"
#include "runtime/zsh_options.h"
#include "syntax/ast.h"
#include "syntax/lexer.h"
#include "syntax/parser.h"
#include "ui/consoles.h"
#include "ui/line_context.h"

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstring>
#include <fcntl.h>
#include <iterator>
#include <sys/stat.h>
#include <unistd.h>

namespace lesh::ui {

namespace {

using syntax::lex_mode;
using syntax::node;
using syntax::node_index;
using syntax::node_kind;
using syntax::token_kind;
using text = tl::small_string;

// A list of words is one string with a blank around each. A table of views would
// be a relocation for every word, among the constants a start reads.
[[nodiscard]] constexpr bool one_of(std::string_view word, std::string_view list) noexcept {
	if (word.empty() || word.find(' ') != std::string_view::npos)
		return false;
	for (std::size_t at = list.find(word); at != std::string_view::npos; at = list.find(word, at + 1))
		if (list[at - 1] == ' ' && list[at + word.size()] == ' ')
			return true;
	return false;
}

// Calls `each` with every word of a list.
template <class F>
void for_words(std::string_view list, F&& each) {
	for (std::size_t at = 1; at < list.size();) {
		const std::size_t end = list.find(' ', at);
		each(list.substr(at, end - at));
		at = end + 1;
	}
}

[[nodiscard]] bool name_byte(char c) noexcept {
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

[[nodiscard]] bool is_name(std::string_view word) noexcept {
	return !word.empty() && !(word[0] >= '0' && word[0] <= '9') &&
	       std::all_of(word.begin(), word.end(), name_byte);
}

// `word` in `where`, with no name byte on either side.
[[nodiscard]] bool has_word(std::string_view where, std::string_view word) noexcept {
	for (std::size_t at = where.find(word); at != std::string_view::npos;
	     at = where.find(word, at + 1)) {
		const std::size_t end = at + word.size();
		if ((at == 0 || !name_byte(where[at - 1]) || !name_byte(word.front())) &&
		    (end == where.size() || !name_byte(where[end]) || !name_byte(word.back())))
			return true;
	}
	return false;
}

[[nodiscard]] bool has(const tl::vector<text>& names, std::string_view name) noexcept {
	return std::any_of(names.begin(), names.end(), [&](const text& one) { return one == name; });
}

// ---------------------------------------------------------------------------
// Lua text
// ---------------------------------------------------------------------------

[[nodiscard]] std::size_t utf8_length(std::string_view bytes, std::size_t at) noexcept {
	const auto b = [&](std::size_t i) { return static_cast<unsigned char>(bytes[i]); };
	const unsigned char lead = b(at);
	const std::size_t n = lead >= 0xC2 && lead <= 0xDF   ? 2
	                      : lead >= 0xE0 && lead <= 0xEF ? 3
	                      : lead >= 0xF0 && lead <= 0xF4 ? 4
	                                                     : 0;
	if (n == 0 || at + n > bytes.size())
		return 0;
	for (std::size_t k = 1; k < n; ++k)
		if ((b(at + k) & 0xC0) != 0x80)
			return 0;
	return n;
}

// Double quotes, or single ones around a value that holds double quotes only.
void append_string(text& out, std::string_view value) {
	const char quote = value.find('"') != std::string_view::npos &&
	                           value.find('\'') == std::string_view::npos
	                       ? '\''
	                       : '"';
	out += quote;
	for (std::size_t i = 0; i < value.size(); ++i) {
		const char c = value[i];
		const auto b = static_cast<unsigned char>(c);
		if (c == quote || c == '\\') {
			out += '\\';
			out += c;
		} else if (c == '\n') {
			out += "\\n";
		} else if (c == '\r') {
			out += "\\r";
		} else if (c == '\t') {
			out += "\\t";
		} else if (const std::size_t n = b >= 0x80 ? utf8_length(value, i) : 0; n != 0) {
			out += value.substr(i, n);
			i += n - 1;
		} else if (b < 0x20 || b >= 0x7F) {
			// Three digits always: a digit may follow.
			const char escaped[4] = {'\\', static_cast<char>('0' + b / 100),
			                         static_cast<char>('0' + b / 10 % 10),
			                         static_cast<char>('0' + b % 10)};
			out.append(escaped, sizeof escaped);
		} else {
			out += c;
		}
	}
	out += quote;
}

constexpr std::string_view kLuaWords =
	" and break do else elseif end false for function goto if in local nil not or repeat return "
	"then true until while ";

[[nodiscard]] bool is_lua_name(std::string_view word) noexcept {
	return is_name(word) && !one_of(word, kLuaWords);
}

// `NAME` or `["a-b"]`, as a table's key.
[[nodiscard]] text lua_key(std::string_view name) {
	text out;
	if (is_lua_name(name))
		return text{name};
	out += '[';
	append_string(out, name);
	out += ']';
	return out;
}

// A comment's text on one line: Lua ends one at a CR too.
void append_comment(text& out, std::string_view comment) {
	comment.remove_prefix(std::min(comment.find_first_not_of('#'), comment.size()));
	while (!comment.empty() && (comment.back() == ' ' || comment.back() == '\r' ||
	                            comment.back() == '\t'))
		comment.remove_suffix(1);
	if (comment.starts_with(' '))
		comment.remove_prefix(1);
	out += "--";
	if (!comment.empty())
		out += ' ';
	for (const char c : comment)
		out += c == '\r' || c == '\0' ? ' ' : c;
}

// ---------------------------------------------------------------------------
// Values
// ---------------------------------------------------------------------------

// A value: text, and variables read where the line stood.
struct value {
	struct piece {
		bool variable = false;
		text what;
	};
	tl::vector<piece> pieces;
	bool tilde = false;  // which is not `$HOME` when that is unset

	void add(char c) {
		if (pieces.empty() || pieces.back().variable)
			pieces.push_back({});
		pieces.back().what += c;
	}
	void add(std::string_view bytes) {
		for (const char c : bytes)
			add(c);
	}
	void add_variable(std::string_view name) { pieces.push_back({true, text{name}}); }
	[[nodiscard]] bool plain() const noexcept {
		return pieces.empty() || (pieces.size() == 1 && !pieces[0].variable);
	}
	[[nodiscard]] std::string_view literal() const noexcept {
		return pieces.empty() ? std::string_view{} : pieces[0].what.view();
	}
	[[nodiscard]] bool reads(std::string_view name) const noexcept {
		return std::any_of(pieces.begin(), pieces.end(),
		                   [&](const piece& p) { return p.variable && p.what == name; });
	}
};

// Variables whose value is another one at every read, or no string.
constexpr std::string_view kNotRead =
	" RANDOM SECONDS LINENO HISTCMD EPOCHSECONDS EPOCHREALTIME ERRNO TTYIDLE OPTARG OPTIND "
	"ZSH_SUBSHELL _ path fpath cdpath manpath mailpath psvar fignore module_path watch "
	"zsh_eval_context status argv signals pipestatus ";

// Variables nothing can set: the assignment is an error, in a table too, but one
// that stops among the others.
constexpr std::string_view kFixed =
	" BASHPID EGID EUID GID GROUPS PPID TTY UID USERNAME ZSH_NAME ZSH_VERSION ";

constexpr const char* kExpansion = "the value is worked out by the shell";
constexpr const char* kPattern = "a word the shell may expand";

// Reads a word the way the expander does. Null, or why it is not one string
// known here. `bare_variables`: an assignment's right side, where `$x` needs no
// quotes to stay one word.
class word_reader {
public:
	word_reader(value& into, bool assignment) noexcept : _into(into), _assignment(assignment) {}

	[[nodiscard]] const char* read(std::string_view word) {
		if (word.find('\0') != std::string_view::npos)
			return "holds a NUL byte";
		syntax::lexer scan(word);
		scan.allow_process_subs(true, true);
		bool after_single = false;
		for (;;) {
			const syntax::token seg =
				scan.next(_assignment ? lex_mode::assignment_interior : lex_mode::word_interior);
			if (seg.kind == token_kind::end || seg.length == 0)
				return seg.kind == token_kind::end ? nullptr : kExpansion;
			if (seg.is_error())
				return kExpansion;
			const std::string_view raw = word.substr(seg.offset, seg.length);
			const std::string_view rest = word.substr(seg.end_offset());
			const bool single = seg.kind == token_kind::seg_single_quoted;
			// `'it''s'` is another text under rcquotes.
			if (single && after_single)
				return "quotes that depend on an option";
			after_single = single;
			switch (seg.kind) {
			case token_kind::seg_literal:
				if (const char* why = literal(raw))
					return why;
				break;
			case token_kind::seg_single_quoted:
				_into.add(raw.substr(1, raw.size() - 2));
				_equals = false;
				break;
			case token_kind::seg_dollar_single_quoted:
				if (raw.find('\\') != std::string_view::npos)
					return "$'...' with escapes";
				_into.add(raw.substr(2, raw.size() - 3));
				_equals = false;
				break;
			case token_kind::seg_double_quoted:
				if (const char* why = quoted(raw.substr(1, raw.size() - 2)))
					return why;
				_equals = false;
				break;
			case token_kind::seg_parameter:
				if (!_assignment)
					return "a variable outside quotes";
				if (const char* why = parameter(raw, rest))
					return why;
				_equals = false;
				break;
			case token_kind::seg_tilde:
				if (!_assignment || raw != "~" ||
				    !(rest.empty() || rest[0] == '/' || rest[0] == ':'))
					return kExpansion;
				_into.add_variable("HOME");
				_into.tilde = true;
				break;
			default:
				return kExpansion;
			}
		}
	}

private:
	// Unquoted text: only bytes that mean themselves under every option.
	[[nodiscard]] const char* literal(std::string_view raw) {
		constexpr std::string_view plain = "_./,:@%+-";
		for (std::size_t i = 0; i < raw.size(); ++i) {
			const char c = raw[i];
			if (c == '\\') {
				if (++i == raw.size())
					return kPattern;
				if (raw[i] != '\n')
					_into.add(raw[i]);
				_equals = false;
				continue;
			}
			if (c == '=') {
				// `=ls` is a path, at the start and after a `=`.
				if (_equals)
					return kPattern;
				_equals = true;
				_into.add(c);
				continue;
			}
			if (!name_byte(c) && plain.find(c) == std::string_view::npos &&
			    static_cast<unsigned char>(c) < 0x80 && c != '\r')
				return kPattern;
			_equals = false;
			_into.add(c);
		}
		return nullptr;
	}

	[[nodiscard]] const char* quoted(std::string_view inside) {
		syntax::lexer scan(inside);
		for (;;) {
			const syntax::token seg = scan.next(lex_mode::double_quote_interior);
			if (seg.kind == token_kind::end || seg.length == 0)
				return seg.kind == token_kind::end ? nullptr : kExpansion;
			if (seg.is_error())
				return kExpansion;
			const std::string_view raw = inside.substr(seg.offset, seg.length);
			if (seg.kind == token_kind::seg_parameter) {
				if (const char* why = parameter(raw, inside.substr(seg.end_offset())))
					return why;
				continue;
			}
			if (seg.kind != token_kind::seg_literal)
				return kExpansion;
			for (std::size_t i = 0; i < raw.size(); ++i) {
				if (raw[i] == '\\' && i + 1 < raw.size() &&
				    std::string_view{"$`\"\\\n"}.find(raw[i + 1]) != std::string_view::npos) {
					if (raw[++i] != '\n')
						_into.add(raw[i]);
					continue;
				}
				_into.add(raw[i]);
			}
		}
	}

	[[nodiscard]] const char* parameter(std::string_view raw, std::string_view rest) {
		std::string_view name = raw.substr(1);
		if (name.starts_with('{') && name.ends_with('}')) {
			name = name.substr(1, name.size() - 2);
		} else if (rest.starts_with('[') ||
		           (rest.size() > 1 && rest[0] == ':' && (name_byte(rest[1]) || rest[1] == '&'))) {
			return kExpansion;  // a subscript, or zsh's `$x:h`
		}
		if (!is_name(name) || one_of(name, kNotRead))
			return kExpansion;
		_into.add_variable(name);
		return nullptr;
	}

	value& _into;
	bool _assignment;
	bool _equals = true;  // at the start, or after an unquoted `=`
};

// ---------------------------------------------------------------------------
// What the shell's own words ask for
// ---------------------------------------------------------------------------

enum class asks : uint8_t { nothing = 0, own_place = 1, last_status = 2, last_word = 4 };

// Finds, in code outside single quotes and comments, what reads the shell's own
// position (`$0`, `$LINENO`, `%x`) or what the command before left (`$?`).
class place_scan {
public:
	[[nodiscard]] static uint8_t code(std::string_view source, bool in_function) {
		place_scan s{source, in_function};
		s.walk(0, false);
		return s._found;
	}
	[[nodiscard]] static uint8_t quoted(std::string_view source, bool in_function) {
		place_scan s{source, in_function};
		s.walk(0, true);
		return s._found;
	}

private:
	place_scan(std::string_view source, bool in_function) noexcept
		: _source(source), _in_function(in_function) {}

	void note(asks what) noexcept { _found |= static_cast<uint8_t>(what); }

	void dollar(std::size_t at) {
		std::string_view rest = _source.substr(at + 1);
		const bool braced = rest.starts_with('{');
		if (braced)
			rest.remove_prefix(1);
		if (braced && rest.starts_with('(')) {
			const std::size_t flags = rest.find(')');
			if (flags == std::string_view::npos)
				return;
			if (rest.substr(0, flags).find('%') != std::string_view::npos) {
				const std::string_view inside = rest.substr(flags, rest.find('}', flags) - flags);
				for (const char* const own : {"%x", "%N", "%i", "%I"})
					if (inside.find(own) != std::string_view::npos && (!_in_function || own[1] == 'x'))
						note(asks::own_place);
			}
			rest.remove_prefix(flags + 1);
		}
		if (_in_function)
			return;
		if (rest.starts_with('0'))
			note(asks::own_place);
		else if (rest.starts_with('?'))
			note(asks::last_status);
		else if (rest.starts_with('_') && !(rest.size() > 1 && name_byte(rest[1])))
			note(asks::last_word);
	}

	void word(std::size_t from, std::size_t to) {
		constexpr std::string_view own =
			" LINENO funcfiletrace funcsourcetrace functrace BASH_SOURCE BASH_LINENO ZSH_SCRIPT "
			"functions_source ";
		constexpr std::string_view left =
			" pipestatus PIPESTATUS status ";
		const std::string_view name = _source.substr(from, to - from);
		if (_in_function)
			return;
		if (one_of(name, own))
			note(asks::own_place);
		else if (one_of(name, left))
			note(asks::last_status);
	}

	// From `at` to the end, or past the `"` (`quoted`) or `)` (`nested`) that
	// closes it.
	std::size_t walk(std::size_t at, bool quoted, bool nested = false) {
		int parens = 0;
		while (at < _source.size()) {
			const char c = _source[at];
			if (c == '\\') {
				at += 2;
			} else if (c == '$' && at + 1 < _source.size()) {
				if (_source[at + 1] == '(') {
					at = walk(at + 2, false, true);
				} else if (!quoted && _source[at + 1] == '\'') {
					for (at += 2; at < _source.size() && _source[at] != '\''; ++at)
						at += _source[at] == '\\' ? 1 : 0;
					++at;
				} else {
					dollar(at);
					++at;
				}
			} else if (quoted ? nested && c == '"' : false) {
				return at + 1;
			} else if (!quoted && c == '\'') {
				at = std::min(_source.find('\'', at + 1), _source.size() - 1) + 1;
			} else if (!quoted && c == '"') {
				at = walk(at + 1, true, true);
			} else if (!quoted && c == '#' &&
			           (at == 0 || std::string_view{" \t\n;&|("}.find(_source[at - 1]) !=
			                           std::string_view::npos)) {
				at = std::min(_source.find('\n', at), _source.size());
			} else if (!quoted && c == '(') {
				++parens;
				++at;
			} else if (!quoted && c == ')') {
				++at;
				if (nested && parens-- == 0)
					return at;
			} else if (name_byte(c)) {
				const std::size_t from = at;
				while (at < _source.size() && name_byte(_source[at]))
					++at;
				if (from != 0 && (_source[from - 1] == '$' || _source[from - 1] == '{' || !quoted))
					word(from, at);
			} else {
				++at;
			}
		}
		return at;
	}

	std::string_view _source;
	bool _in_function;
	uint8_t _found = 0;
};

// ---------------------------------------------------------------------------
// Tables
// ---------------------------------------------------------------------------

// zsh options that change nothing about how a later line of a config is read or
// what an assignment does. After any other one the rest stays shell code.
constexpr std::string_view kSettled =
	" alwayslastprompt alwaystoend appendcreate appendhistory autocd autocontinue autolist "
	"automenu autonamedirs autoparamkeys autoparamslash autopushd autoremoveslash autoresume "
	"badpattern banghist bashautolist beep bgnice caseglob casematch cdablevars cdsilent "
	"chasedots chaselinks checkjobs checkrunningjobs clobber clobberempty combiningchars "
	"completealiases completeinword correct correctall cshnullglob dvorak emacs extendedglob "
	"extendedhistory flowcontrol globcomplete globdots globstarshort hashcmds hashdirs "
	"hashexecutablesonly hashlistall histallowclobber histbeep histexpiredupsfirst histfcntllock "
	"histfindnodups histignorealldups histignoredups histignorespace histlexwords histnofunctions "
	"histnostore histreduceblanks histsavebycopy histsavenodups histsubstpattern histverify hup "
	"ignoreeof incappendhistory incappendhistorytime interactivecomments listambiguous listbeep "
	"listpacked listrowsfirst listtypes longlistjobs magicequalsubst mailwarning markdirs "
	"menucomplete multios nomatch notify nullglob numericglobsort overstrike pathdirs pipefail "
	"promptbang promptcr promptpercent promptsp promptsubst pushdignoredups pushdminus "
	"pushdsilent pushdtohome recexact rmstarsilent rmstarwait sharehistory singlelinezle "
	"sunkeyboardhack transientrprompt vi ";

// The commands this file gives a meaning; a config that gives them another one
// keeps the rest of its lines.
constexpr std::string_view kOwnWords =
	" alias bindkey declare export set setopt typeset unsetopt ";

// Commands that change no parameter's type. Any other one may be a function, or
// a file with `typeset -U path` in it.
constexpr std::string_view kTame =
	" : [ alias autoload bindkey cat compdef echo export false print printf setopt test true "
	"umask unalias unset unsetopt zle zmodload zstyle ";

// Commands whose every failure is a status, and not an error that ends the file,
// when their words expand to something (`calm_word`).
constexpr std::string_view kCalm =
	" : alias autoload bashcompinit bindkey compdef compinit declare echo export hash setopt "
	"true typeset umask unalias unfunction unset unsetopt zle zmodload zstyle ";

// The arrays every zsh has; a list for one is never of the wrong type.
constexpr std::string_view kPathArrays = " cdpath fignore fpath mailpath manpath module_path path ";

// Numbers and strings of the shell's own that take no list, or no word.
constexpr std::string_view kNoList =
	" CDPATH COLUMNS CORRECT_IGNORE DIRSTACKSIZE FCEDIT FPATH HISTFILE HISTSIZE HOME IFS "
	"KEYBOARD_HACK KEYTIMEOUT LANG LINES LISTMAX LOGCHECK MAILCHECK MANPATH NULLCMD PATH POSTEDIT "
	"READNULLCMD REPORTMEMORY REPORTTIME SAVEHIST SHELL SHLVL TERM TMOUT WORDCHARS ZLE_LINE_ABORTED "
	"ZSH_EVAL_CONTEXT ";

// Names a report may print: a word that is none of these could be anything, a
// key pasted on a line of its own included.
constexpr std::string_view kShownCommands =
	" . abbr add-zsh-hook alias antibody antidote antigen autoload bashcompinit bindkey builtin cd "
	"command compdef compinit complete declare disable echo emulate enable eval exec exit export "
	"fastfetch float fpath functions hash integer limit local neofetch noglob omz print printf "
	"promptinit prompt readonly return set setopt shift source stty test trap true typeset ulimit "
	"umask unalias unfunction unset unsetopt whence zcompile zgen zgenom zi zinit zle zmodload "
	"zplug zstyle ";

// Two names of one parameter: their order counts.
constexpr std::string_view kPrompts =
	" PROMPT PROMPT2 PROMPT3 PROMPT4 PS1 PS2 PS3 PS4 RPROMPT RPROMPT2 RPS1 RPS2 prompt ";

// "Not interactive? Then stop." init.lua runs in an interactive shell only.
constexpr std::string_view kGuards[] = {
	"[[ $- != *i* ]] && return",
	"[[ $- == *i* ]] || return",
	"[[ $- = *i* ]] || return",
	"[[ -o interactive ]] || return",
	"[[ ! -o interactive ]] && return",
	"if [[ $- != *i* ]]; then return; fi",
	"if [[ $- != *i* ]] ; then return; fi",
	"if [[ $- != *i* ]]; then return fi",
	"case $- in *i*) ;; *) return;; esac",
	"case $- in *i*) ;; *) return ;; esac"};

// The plugins oh-my-zsh users name that lesh does the work of, beside those with an
// alias pack, a line each: the name, and after a colon what to know. docs/research/
// omz-native.md has the comparison.
constexpr std::string_view kBuiltIn = R"(
copyfile
copypath
extract
fast-syntax-highlighting
fzf:Ctrl-R only
history-substring-search
vi-mode:lesh.opt.vi = true
z
zsh-abbr:lesh.abbr
zsh-autosuggestions
zsh-history-substring-search
zsh-syntax-highlighting
)";

// The line of `plugin`, or nothing.
[[nodiscard]] constexpr std::string_view built_in(std::string_view plugin) noexcept {
	for (std::size_t at = 1; at < kBuiltIn.size();) {
		const std::size_t end = kBuiltIn.find('\n', at);
		const std::string_view line = kBuiltIn.substr(at, end - at);
		if (line.substr(0, line.find(':')) == plugin)
			return line;
		at = end + 1;
	}
	return {};
}

[[nodiscard]] text failure(std::string_view path, int error) {
	text out{path};
	return out.append(": ").append(std::strerror(error));
}

[[nodiscard]] bool read_file(const text& path, text& into, text& error) {
	const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
	struct stat st{};
	if (fd < 0 || ::fstat(fd, &st) != 0) {
		error = failure(path, errno);
		if (fd >= 0)
			::close(fd);
		return false;
	}
	constexpr off_t largest = off_t{64} << 20;
	if (!S_ISREG(st.st_mode) || st.st_size > largest) {
		::close(fd);
		error = path + (S_ISREG(st.st_mode) ? ": too large for a config" : ": not a file");
		return false;
	}
	char block[16384];
	for (;;) {
		const ssize_t got = ::read(fd, block, sizeof block);
		if (got < 0 && errno == EINTR)
			continue;
		if (got < 0) {
			error = failure(path, errno);
			::close(fd);
			return false;
		}
		if (got == 0)
			break;
		into.append(block, static_cast<std::size_t>(got));
	}
	::close(fd);
	return true;
}

[[nodiscard]] bool exists(const text& path) noexcept {
	struct stat st{};
	return ::lstat(path.c_str(), &st) == 0;
}

// ---------------------------------------------------------------------------
// The converter
// ---------------------------------------------------------------------------

enum class setter : uint8_t { abbreviation, alias, env, keys, option, variable };

[[nodiscard]] constexpr std::string_view setter_name(setter s) noexcept {
	switch (s) {
	case setter::abbreviation: return "lesh.abbr";
	case setter::alias: return "lesh.alias";
	case setter::env: return "lesh.env";
	case setter::keys: return "lesh.keymap";
	case setter::option: return "lesh.opt";
	case setter::variable: return "lesh.var";
	}
	return {};
}

// One thing a line sets.
struct entry {
	setter kind = setter::variable;
	text name;     // what a second one in a table would collide with
	text map;      // a key's keymap; empty is zsh's `main`, which Lua has to ask for
	text shown;    // the key's or the name's Lua spelling
	value is;
	text raw;      // the value as Lua, when it is no string
	bool anywhere = false;  // an abbreviation that is no command alone
	bool alone = false;  // may fail, so no table hides what came before it
	tl::vector<text> reads_plain;  // variables of `is` that are known to be set
};

enum class fate : uint8_t { converted, passed, dropped, comment };

struct unit {
	std::size_t begin = 0;   // the command's first byte
	std::size_t end = 0;     // past its last line, here-documents included
	std::size_t trivia = 0;  // where the comments and blank lines before it begin
	uint32_t first_line = 0;
	uint32_t last_line = 0;
	fate what = fate::passed;
	text name;               // for the report
	const char* why = nullptr;
	text note;               // of a converted one, behind its name
	tl::vector<entry> entries;
	text comment;            // at the end of its line
	bool uses_main = false;
	bool leaves_word = false;  // a command with words, for `$_`
	bool calm = false;         // no error in it can end the file
	bool plain = false;        // `lesh.cmd` runs it as a file would, but for such an error
	tl::vector<text> touches;  // of a calm one, the variables it sets or declares
	bool moves_main = true;    // zsh's `main` may be another keymap after it
	std::size_t part = 0;      // the companion that holds it; 0 is init.lua
};

class converter {
public:
	converter(std::string_view source, std::string_view shown, std::string_view base,
	          std::string_view directory, std::string_view home, std::string_view config_home,
	          conversion& into) noexcept
		: _source(source), _shown(shown), _base(base), _directory(directory), _home(home),
		  _config_home(config_home), _into(into) {}

	[[nodiscard]] bool run(text& error) {
		_globs_values = names_globsubst(_source);
		if (!read(error))
			return false;
		write();
		write_report();
		return true;
	}

private:
	// --- reading -----------------------------------------------------------------

	[[nodiscard]] uint32_t line_at(std::size_t offset) noexcept {
		if (offset < _line_offset) {
			_line = 1;
			_line_offset = 0;
		}
		for (; _line_offset < offset && _line_offset < _source.size(); ++_line_offset)
			_line += _source[_line_offset] == '\n' ? 1 : 0;
		return _line;
	}

	[[nodiscard]] bool read(text& error) {
		std::size_t at = 0;
		std::size_t trivia = 0;
		while (at < _source.size()) {
			tl::buffer_pool pool{1024 * 16};
			const std::size_t from = at;
			const syntax::tree t = syntax::parse_next_command(pool, _source, at, &_grammar);
			if (t.has_errors() || t.too_deep()) {
				const node_index bad = t.first_error();
				const std::size_t where = bad == syntax::no_node ? from : t.span_of(t[bad]).offset;
				// Read under other options than lesh would: no judge of it.
				if (_reads_differently) {
					unit& last = add(trivia, first_command_byte(trivia), _source.size());
					last.why = _rest_why;
					return true;
				}
				error = "line ";
				error += tl::decimal{line_at(std::min(where, _source.size()))};
				error += ": lesh cannot read this";
				if (const char* detail = bad == syntax::no_node ? nullptr : t.error_detail(t[bad])) {
					error += " (";
					error += detail;
					error += ')';
				}
				error += "; nothing is written";
				return false;
			}
			if (t.holds_no_command()) {
				if (at <= from)
					break;
				continue;
			}
			const node& program = t[t.root()];
			// The parser reads the comment lines behind a command with it; they
			// belong to the next one.
			const uint32_t command_end = t.span_of(t[t.child_of(program, program.children_count - 1)]).end();
			for (uint32_t i = 0; i < t.comment_count(); ++i) {
				const uint32_t offset = t.comment_at(i).offset;
				const std::size_t line = _source.find_last_of('\n', offset) + 1;
				if (offset >= command_end && line >= command_end &&
				    _source.substr(line, offset - line).find_first_not_of(" \t") == std::string_view::npos) {
					at = line;
					break;
				}
			}
			unit& one = add(trivia, t.span_of(t[t.child_of(program, 0)]).offset, at);
			trivia = at;
			if (!judge(t, program, one, error))
				return false;
		}
		_tail = trivia;
		return true;
	}

	// `globsubst` in any of an option's spellings.
	[[nodiscard]] static bool names_globsubst(std::string_view source) noexcept {
		constexpr std::string_view option = "globsubst";
		std::size_t matched = 0;
		for (const char c : source) {
			const char lower = c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c;
			if (c == '_' && matched != 0)
				continue;
			matched = lower == option[matched] ? matched + 1 : lower == option[0] ? 1 : 0;
			if (matched == option.size())
				return true;
		}
		return false;
	}

	// The first byte after `at` that is no blank, no newline and no comment.
	[[nodiscard]] std::size_t first_command_byte(std::size_t at) const noexcept {
		while (at < _source.size()) {
			const char c = _source[at];
			if (c == '#')
				at = std::min(_source.find('\n', at), _source.size());
			else if (c == ' ' || c == '\t' || c == '\n')
				++at;
			else
				break;
		}
		return at;
	}

	unit& add(std::size_t trivia, std::size_t begin, std::size_t end) {
		// What stands before the command is comments and blank lines, or it is
		// the command's.
		begin = std::min(begin, first_command_byte(trivia));
		unit& one = _units.emplace_back();
		one.trivia = trivia;
		one.begin = begin;
		one.end = end;
		one.first_line = line_at(begin);
		const std::string_view written = _source.substr(begin, end - begin);
		const std::size_t last = written.find_last_not_of('\n');
		one.last_line = line_at(begin + (last == std::string_view::npos ? 0 : last));
		return one;
	}

	[[nodiscard]] bool judge(const syntax::tree& t, const node& program, unit& one, text& error) {
		const std::string_view written = _source.substr(one.begin, one.end - one.begin);
		name_unit(t, program, one);
		if (!_reads_differently && !_loads_omz)
			note_plugins(t, program);
		note_abbr(t, program);
		const node& last = t[t.child_of(program, program.children_count - 1)];
		one.calm = !_rest && is_calm(t, t.root());
		one.leaves_word = last.kind == node_kind::simple_command && last.children_count != 0 &&
		                  t[t.child_of(last, last.children_count - 1)].kind != node_kind::assignment;
		if (!_rest && is_guard(written) && !_prompt_seen) {
			one.what = fate::dropped;
			one.name = "return unless interactive";
			one.why = "init.lua only runs in an interactive shell";
			return true;
		}
		_prompt_seen = _prompt_seen || written.find("PS1") != std::string_view::npos;
		one.why = _rest ? _rest_why : convert(t, program, one);
		if (one.why == nullptr) {
			one.what = fate::converted;
			for (uint32_t i = 0; i < t.comment_count(); ++i)
				if (t.comment_at(i).offset >= one.begin && t.comment_at(i).offset < one.end) {
					if (!one.comment.empty())
						one.comment += " - ";
					append_comment(one.comment, t.text_at(t.comment_at(i).offset, t.comment_at(i).length));
				}
			return true;
		}
		one.what = fate::passed;
		one.entries.clear();
		_unset_seen = _unset_seen || written.find("unset") != std::string_view::npos;
		const uint8_t wants = asked_of(t, one);
		if ((wants & static_cast<uint8_t>(asks::own_place)) != 0) {
			error = "line ";
			error += tl::decimal{one.first_line};
			error += ": asks for its own file's name or line ($0, %x, LINENO), and the answer would be"
			         " another one after the conversion; nothing is written";
			return false;
		}
		// `$?` is the line's before, which stays with it. `$_` is the last command's
		// that had words.
		const bool word = (wants & static_cast<uint8_t>(asks::last_word)) != 0;
		if (word || (wants & static_cast<uint8_t>(asks::last_status)) != 0)
			for (std::size_t i = _units.size() - 1; i-- != 0;) {
				unit& before = _units[i];
				if (before.what != fate::passed) {
					if (before.what == fate::dropped)
						keep_rest("the file may end before it", false);
					before.what = fate::passed;
					before.why = "a later line reads what it leaves";
					before.entries.clear();
					before.comment.clear();
					before.plain = true;
				}
				if (!word || before.leaves_word)
					break;
			}
		if (_rest)
			return true;
		_unit_ran = _tame_broken;
		walk(t, t.root(), false);
		one.plain = !_rest && !has_function(t) && !has_word(written, "eval") &&
		            !has_word(written, "trap") && !has_word(written, "funcstack") &&
		            !has_word(written, "zsh_eval_context") && !has_word(written, "ZSH_EVAL_CONTEXT");
		one.calm = one.calm && one.plain;
		if (one.calm)
			one.touches = std::move(_unit_names);
		_unit_ran = _unit_ran && !one.calm;
		_readonly_seen = _readonly_seen || makes_readonly(written);
		_ran_code = _ran_code || _unit_ran;
		// What a passed line may change is no longer known.
		tl::vector<text> known;
		for (text& name : _known)
			if (!_unit_ran && !has_word(written, "unset") &&
			    !(one.calm ? has(one.touches, name) : has_word(written, name)))
				known.push_back(std::move(name));
		_known = std::move(known);
		one.moves_main = _unit_ran || changes_main(written, one.calm);
		if (one.moves_main)
			_main.clear();
		return true;
	}

	// --- oh-my-zsh ---------------------------------------------------------------------

	// `plugins=(...)`, `plugins+=(...)` and the line that loads oh-my-zsh, which reads
	// them as they are there. Words the shell works out are left out.
	void note_plugins(const syntax::tree& t, const node& program) {
		for (uint32_t i = 0; i < program.children_count; ++i) {
			const node& n = t[t.child_of(program, i)];
			if (n.kind != node_kind::simple_command)
				continue;
			for (uint32_t k = 0; k < n.children_count; ++k) {
				const node& list = t[t.child_of(n, k)];
				if (list.kind != node_kind::extended_assignment)
					continue;
				const std::string_view written = t.text_of(list);
				const bool adds = written.starts_with("plugins+=(");
				if (!adds && !written.starts_with("plugins=("))
					continue;
				if (!adds)
					_plugins.clear();
				for (uint32_t w = 0; w < list.children_count; ++w) {
					value is;
					if (t[t.child_of(list, w)].kind == node_kind::word &&
					    word_reader{is, false}.read(t.text_of(t[t.child_of(list, w)])) == nullptr &&
					    is.plain() && is_plain(is.literal()) && !has(_plugins, is.literal()))
						_plugins.emplace_back(is.literal());
				}
			}
		}
		for (node_index i = 0; i < t.node_count() && !_loads_omz; ++i) {
			const node& n = t[i];
			if (n.kind != node_kind::simple_command || n.children_count < 2)
				continue;
			const std::string_view command = word_text(t, n, 0);
			std::string_view file = word_text(t, n, 1);
			while (file.ends_with('"') || file.ends_with('\''))
				file.remove_suffix(1);
			if ((command == "source" || command == ".") && file.ends_with("/oh-my-zsh.sh") && !in_function(t, i)) {
				_loads_omz = true;
				_omz_unit = _units.size() - 1;
			}
		}
	}

	// `lesh.plugins{ "git", "docker" }` for the plugins there are packs for, or nothing.
	[[nodiscard]] text pack_call() const {
		text out;
		for (const text& name : _plugins)
			if (runtime::alias_packs::pack_named(name) != runtime::alias_packs::kNone) {
				out += out.empty() ? "lesh.plugins{ " : ", ";
				append_string(out, name);
			}
		return out.empty() ? out : out += " }";
	}

	// Before the run of shell lines that loads oh-my-zsh.
	void write_pack_hint(std::size_t first, std::size_t end) {
		if (!_loads_omz || _omz_unit < first || _omz_unit >= end)
			return;
		const text call = pack_call();
		if (call.empty())
			return;
		lua().append("-- Line ").append(tl::decimal{_units[_omz_unit].first_line})
			.append(" loads oh-my-zsh. Without it, lesh does the work of these itself:\n-- ")
			.append(call).append("\n");
	}

	void report_plugins() {
		if (_plugins.empty())
			return;
		text& out = _into.report;
		if (const text call = pack_call(); !call.empty()) {
			out += "lesh.plugins: none is turned on, because ";
			if (_loads_omz)
				out.append("line ").append(tl::decimal{_units[_omz_unit].first_line})
					.append(" still loads oh-my-zsh. In its place");
			else
				out += "no line here loads oh-my-zsh. For its plugins";
			out.append(", write ").append(call).append(".\n");
		}
		text have;
		text none;
		for (const text& name : _plugins) {
			if (runtime::alias_packs::pack_named(name) != runtime::alias_packs::kNone)
				continue;
			const std::string_view line = built_in(name);
			text& into = line.empty() ? none : have;
			into.append(into.empty() ? "" : ", ").append(name);
			if (const std::size_t colon = line.find(':'); colon != std::string_view::npos)
				into.append(" (").append(line.substr(colon + 1)).append(")");
		}
		if (have.empty() && none.empty())
			return;
		out += "Other plugins: ";
		if (!have.empty())
			out.append("built into lesh: ").append(have);
		if (!none.empty())
			out.append(have.empty() ? "" : "; ").append("nothing in lesh for: ").append(none);
		out += ".\n";
	}

	// --- zsh-abbr (#383) ---------------------------------------------------------------

	// The first line that loads zsh-abbr. One that does nothing else is converted into
	// what the plugin would have read from its file; where it does more, or oh-my-zsh
	// loads the plugin, that stands in a comment before it. The file is not read when no
	// line loads the plugin.
	void note_abbr(const syntax::tree& t, const node& program) {
		if (_abbr_loaded)
			return;
		for (node_index i = 0; i < t.node_count(); ++i) {
			const node& n = t[i];
			if (n.kind != node_kind::simple_command || in_function(t, i))
				continue;
			bool found = false;
			std::size_t plugins = 0;
			for (uint32_t k = 0; k < n.children_count; ++k) {
				std::string_view word = word_text(t, n, k);
				if (constexpr std::string_view file = "ABBR_USER_ABBREVIATIONS_FILE="; word.starts_with(file))
					note_abbr_file(word.substr(file.size()));
				while (word.ends_with('"') || word.ends_with('\''))
					word.remove_suffix(1);
				plugins += word.find('/') != std::string_view::npos ? 1 : 0;
				found = found || word.ends_with("/zsh-abbr") || word.ends_with("/zsh-abbr.zsh") ||
				        word.ends_with("/zsh-abbr.plugin.zsh");
			}
			if (!found || !one_of(word_text(t, n, 0), " . antidote antigen source zgen zgenom zi zinit zplug "))
				continue;
			_abbr_alone = !_rest && plugins == 1 && program.children_count == 1 && t.child_of(program, 0) == i;
			load_abbreviations(_units.size() - 1);
			return;
		}
		if (_loads_omz && _omz_unit == _units.size() - 1 && has(_plugins, "zsh-abbr"))
			load_abbreviations(_omz_unit);
	}

	// A plain word, and `~` or `$HOME` before it.
	void note_abbr_file(std::string_view word) {
		value is;
		_abbr_file.clear();
		_abbr_file_known = word_reader{is, true}.read(word) == nullptr;
		for (std::size_t i = 0; _abbr_file_known && i < is.pieces.size(); ++i) {
			_abbr_file_known = !is.pieces[i].variable || (i == 0 && is.pieces[i].what == "HOME");
			_abbr_file += is.pieces[i].variable ? _home : is.pieces[i].what.view();
		}
	}

	void load_abbreviations(std::size_t unit_at) {
		_abbr_loaded = true;
		_abbr_unit = unit_at;
		if (!_abbr_file_known) {
			_abbr_note = "a line above names its file in a way that is not read here";
			return;
		}
		if (_abbr_file.empty()) {
			// zsh-abbr's own choice: the place it had before version 5, if there is one.
			const text config = _config_home.empty() ? text{_home} + "/.config" : text{_config_home};
			_abbr_file = config + "/zsh/abbreviations";
			if (!exists(_abbr_file))
				_abbr_file = config + "/zsh-abbr/user-abbreviations";
		}
		text shown = !_home.empty() && _abbr_file.starts_with(_home) && _abbr_file.size() > _home.size() &&
		                     _abbr_file[_home.size()] == '/'
		                 ? text{"~"} + _abbr_file.substr(_home.size())
		                 : _abbr_file;
		for (std::size_t i = 0; i < shown.size(); ++i)
			if (static_cast<unsigned char>(shown[i]) < 0x20)
				shown[i] = '?';
		text lines;
		text error;
		if (!exists(_abbr_file)) {
			_abbr_note.append("there is no ").append(shown);
			return;
		}
		if (!read_file(_abbr_file, lines, error)) {
			_abbr_note.append("cannot read ").append(shown);
			return;
		}
		text left_out;
		bool all = true;
		for (std::size_t at = 0; at < lines.size();) {
			tl::buffer_pool pool{1024 * 16};
			const std::size_t from = at;
			const syntax::tree t = syntax::parse_next_command(pool, lines, at, &_grammar);
			if (t.has_errors() || t.too_deep() || at <= from) {
				all = false;
				break;
			}
			if (t.holds_no_command())
				continue;
			const node& program = t[t.root()];
			for (uint32_t i = 0; i < program.children_count; ++i) {
				const node& n = t[t.child_of(program, i)];
				all = n.kind == node_kind::simple_command && word_text(t, n, 0) == "abbr" &&
				      convert_abbreviation(t, words_of(t, n), _abbreviations, left_out) == nullptr && all;
			}
		}
		_abbr_note.append("the abbreviations of ").append(shown);
		if (!left_out.empty())
			_abbr_note.append(", but for ").append(left_out).append(": a name is one word");
		if (!all)
			_abbr_note += ", but for lines that could not be read";
	}

	[[nodiscard]] static tl::vector<node_index> words_of(const syntax::tree& t, const node& n) {
		tl::vector<node_index> words;
		for (uint32_t i = 0; i < n.children_count; ++i)
			words.push_back(t.child_of(n, i));
		return words;
	}

	// `abbr [-g] [git] "name"="text"`, as zsh-abbr writes it. `left_out` gets a name that
	// lesh has no place for. Of `abbr git co=checkout` that is `git co`; `co` alone is
	// `git checkout`.
	[[nodiscard]] const char* convert_abbreviation(const syntax::tree& t, const tl::vector<node_index>& words,
	                                               tl::vector<entry>& into, text& left_out) {
		entry set;
		set.kind = setter::abbreviation;
		std::size_t at = 1;
		for (; at < words.size(); ++at) {
			const std::string_view word = t.text_of(t[words[at]]);
			if (word == "-g" || word == "--global")
				set.anywhere = true;
			else if (!one_of(word, " -S -U -a -f -r --add --force --quiet --quieter --regular --session --user a add "))
				break;
		}
		const bool git = at < words.size() && t.text_of(t[words[at]]) == "git";
		at += git ? 1 : 0;
		if (at + 1 != words.size())
			return "defines no single abbreviation";
		if (const char* why = word_reader{set.is, false}.read(t.text_of(t[words[at]])))
			return why;
		const std::string_view whole = set.is.literal();
		const std::size_t eq = whole.find('=');
		if (!set.is.plain() || eq == std::string_view::npos || eq == 0)
			return kExpansion;
		set.name.assign(whole.substr(0, eq));
		// A report says it only where the name is quoted by itself: `"a b=c"` could be a
		// command with a key in it.
		const std::string_view spelled = t.text_of(t[words[at]]);
		const std::string_view head = spelled.substr(0, spelled.find('='));
		const bool by_itself = head.find_first_of("\"'") == std::string_view::npos ||
		                       (head.size() > 2 && head.front() == head.back() &&
		                        head.find(head.front(), 1) == head.size() - 1);
		const auto leave_out = [&](std::string_view name) {
			left_out += left_out.empty() ? "" : ", ";
			if (by_itself)
				append_string(left_out, name);
			else
				left_out += "one more";
		};
		if (git)
			leave_out(text{"git "} + set.name);
		if (set.name.view().find_first_of(" \t\n") != std::string_view::npos) {
			leave_out(set.name);
			return nullptr;
		}
		const text becomes = text{git ? "git " : ""} + whole.substr(eq + 1);
		set.is.pieces.clear();
		set.is.add(becomes);
		set.shown = lua_key(set.name);
		into.push_back(std::move(set));
		return nullptr;
	}

	[[nodiscard]] bool abbr_replaced() const noexcept {
		return _abbr_loaded && _units[_abbr_unit].what == fate::converted;
	}

	// Before the run of shell lines that loads zsh-abbr.
	void write_abbr_hint(std::size_t first, std::size_t end) {
		if (!_abbr_loaded || _abbr_unit < first || _abbr_unit >= end || _abbreviations.empty())
			return;
		text& out = lua();
		out.append("-- Line ").append(tl::decimal{_units[_abbr_unit].first_line})
			.append(" loads zsh-abbr. Without it, lesh does the work itself:\n-- lesh.abbr{\n");
		for (const entry& one : _abbreviations) {
			out.append("--   ").append(one.shown).append(" = ");
			append_value(out, one);
			out += ",\n";
		}
		out += "-- }\n";
	}

	void report_abbr() {
		if (!_abbr_loaded || abbr_replaced())
			return;
		text& out = _into.report;
		out.append("lesh.abbr: not used, because line ").append(tl::decimal{_units[_abbr_unit].first_line})
			.append(" still loads zsh-abbr");
		out.append(_abbreviations.empty() ? "; " : ". In a comment there: ").append(_abbr_note).append(".\n");
	}

	// Whether a line above that stays shell code may have to do with the name.
	[[nodiscard]] bool mentioned(std::string_view name) const noexcept {
		return std::any_of(_units.begin(), _units.end() - 1, [&](const unit& one) {
			const std::string_view written = _source.substr(one.begin, one.end - one.begin);
			// What an alias holds runs where it is used.
			if (_alias_used && has_word(written, "alias"))
				return has_word(written, name);
			return one.what == fate::passed &&
			       (one.calm ? has(one.touches, name) : has_word(written, name));
		});
	}

	// --- what may stand in init.lua as shell text ------------------------------------------
	//
	// `lesh.cmd` tells no error from a status, and an error ends the file: a
	// pattern without a match, a variable of the wrong type or readonly, a name
	// that is none, arithmetic, `${x?}`. A line stands there only when it has none
	// of these, or when nothing comes after it.

	[[nodiscard]] static bool has_function(const syntax::tree& t) noexcept {
		for (node_index i = 0; i < t.node_count(); ++i)
			if (t[i].kind == node_kind::function_definition)
				return true;
		return false;
	}

	// `readonly x`, `typeset -r x`, `local -xr x`.
	[[nodiscard]] static bool makes_readonly(std::string_view written) noexcept {
		if (has_word(written, "readonly"))
			return true;
		bool types = false;
		for (const char* const command : {"declare", "export", "float", "integer", "local", "typeset"})
			types = types || has_word(written, command);
		for (std::size_t at = written.find('-'); types && at != std::string_view::npos;
		     at = written.find('-', at + 1))
			for (std::size_t i = at + 1; i < written.size() && name_byte(written[i]); ++i)
				if (written[i] == 'r')
					return true;
		return false;
	}

	[[nodiscard]] bool is_calm(const syntax::tree& t, node_index at) {
		const node& n = t[at];
		if (n.kind == node_kind::simple_command)
			return is_calm_command(t, n);
		if (n.kind != node_kind::program && n.kind != node_kind::and_or)
			return false;
		if (n.kind == node_kind::program)
			_unit_names.clear();
		for (uint32_t i = 0; i < n.children_count; ++i)
			if (!is_calm(t, t.child_of(n, i)))
				return false;
		return true;
	}

	[[nodiscard]] bool is_calm_command(const syntax::tree& t, const node& n) {
		std::string_view command;
		bool assigns = false;
		bool flags = true;
		for (uint32_t i = 0; i < n.children_count; ++i) {
			const node& c = t[t.child_of(n, i)];
			const std::string_view word = t.text_of(c);
			if (c.kind != node_kind::word && c.kind != node_kind::assignment &&
			    c.kind != node_kind::extended_assignment)
				return false;
			if (command.empty() && c.kind != node_kind::word) {
				assigns = true;
				if (!is_calm_assignment(t, c))
					return false;
				continue;
			}
			if (command.empty()) {
				command = word;
				if (assigns || _calm_broken || !one_of(command, kCalm) || has(_aliases, command))
					return false;
				continue;
			}
			if (command == "export" || command == "typeset" || command == "declare") {
				if (flags && word.starts_with('-')) {
					if (word.substr(1).find_first_not_of("Ugx") != std::string_view::npos)
						return false;
				} else if (flags = false; word.find('=') != std::string_view::npos
				                              ? !is_calm_assignment(t, c)
				                              : !is_name(word) || _readonly_seen) {
					return false;
				} else if (is_name(word)) {
					_unit_names.emplace_back(word);
				}
				continue;
			}
			if (command == "unset" && is_name(word))
				_unit_names.emplace_back(word);
			if (command == "unset" ? !is_name(word) || _readonly_seen || one_of(word, kFixed)
			                       : c.kind != node_kind::word || word.starts_with('+') ||
			                             !is_calm_word(word, false))
				return false;
		}
		return true;
	}

	[[nodiscard]] bool is_calm_assignment(const syntax::tree& t, const node& n) {
		const std::string_view word = t.text_of(n);
		const std::size_t eq = word.find('=');
		if (_readonly_seen || eq == std::string_view::npos)
			return false;
		std::string_view name = word.substr(0, eq);
		if (name.ends_with('+'))
			name.remove_suffix(1);
		const bool extended = n.kind == node_kind::extended_assignment;
		const bool list = extended && (n.aux & syntax::extended_list) != 0;
		if (!is_name(name) || one_of(name, kFixed) ||
		    (extended && (n.aux & syntax::extended_subscript) != 0))
			return false;
		// Of the type it has, or of none so far; code from elsewhere may have made
		// it an array.
		if (one_of(name, kPathArrays)) {
			if (!list)
				return false;
		} else if (one_of(name, kNotRead) ||
		           ((list || name == "HISTSIZE" || name == "SAVEHIST") &&
		            (one_of(name, kNoList) || one_of(name, kPrompts))) ||
		           (name != "PATH" && (_ran_code || mentioned(name))) || has(_unit_names, name)) {
			return false;
		}
		_unit_names.emplace_back(name);
		if (!list)
			return is_calm_word(word.substr(eq + 1), true);
		for (uint32_t i = 0; i < n.children_count; ++i) {
			const node& element = t[t.child_of(n, i)];
			if (element.kind != node_kind::word || !is_calm_word(t.text_of(element), false))
				return false;
		}
		return true;
	}

	// Whether a word expands without an error: text that is no pattern, quotes,
	// `$name`, `$(...)` whose errors are its own, and `~/`.
	[[nodiscard]] bool is_calm_word(std::string_view word, bool assignment) const {
		syntax::lexer scan(word);
		scan.allow_process_subs(true, true);
		for (;;) {
			const syntax::token seg =
				scan.next(assignment ? lex_mode::assignment_interior : lex_mode::word_interior);
			if (seg.kind == token_kind::end)
				return true;
			if (seg.length == 0 || seg.is_error())
				return false;
			const std::string_view raw = word.substr(seg.offset, seg.length);
			const std::string_view rest = word.substr(seg.end_offset());
			switch (seg.kind) {
			case token_kind::seg_single_quoted:
			case token_kind::seg_dollar_single_quoted: break;
			case token_kind::seg_literal:
				if (!is_calm_text(raw, word, seg.offset))
					return false;
				break;
			case token_kind::seg_double_quoted:
				if (!is_calm_quoted(raw.substr(1, raw.size() - 2)))
					return false;
				break;
			case token_kind::seg_parameter:
				if (!is_calm_parameter(raw, rest) || (!assignment && _globs_values))
					return false;
				break;
			case token_kind::seg_command_sub:
				if (!assignment && _globs_values)
					return false;
				break;
			case token_kind::seg_tilde:
				if (raw != "~" || !(rest.empty() || rest[0] == '/' || rest[0] == ':'))
					return false;
				break;
			default: return false;
			}
		}
	}

	[[nodiscard]] static bool is_calm_text(std::string_view raw, std::string_view word,
	                                       std::size_t offset) noexcept {
		for (std::size_t i = 0; i < raw.size(); ++i) {
			const char c = raw[i];
			const std::size_t at = offset + i;
			if (c == '\\') {
				++i;
			} else if (c == '=') {
				// `=ls` is a path or an error.
				if (at == 0 || word[at - 1] == '=')
					return false;
			} else if (c == '~') {
				if (at + 1 != word.size() && word[at + 1] != '/')
					return false;
			} else if (!name_byte(c) && static_cast<unsigned char>(c) < 0x80 &&
			           std::string_view{"./,:@%+-"}.find(c) == std::string_view::npos) {
				return false;
			}
		}
		return true;
	}

	[[nodiscard]] static bool is_calm_quoted(std::string_view inside) {
		syntax::lexer scan(inside);
		for (;;) {
			const syntax::token seg = scan.next(lex_mode::double_quote_interior);
			if (seg.kind == token_kind::end)
				return true;
			if (seg.length == 0 || seg.is_error())
				return false;
			if (seg.kind == token_kind::seg_literal || seg.kind == token_kind::seg_command_sub)
				continue;
			if (seg.kind != token_kind::seg_parameter ||
			    !is_calm_parameter(inside.substr(seg.offset, seg.length),
			                       inside.substr(seg.end_offset())))
				return false;
		}
	}

	[[nodiscard]] static bool is_calm_parameter(std::string_view raw, std::string_view rest) noexcept {
		std::string_view name = raw.substr(1);
		if (name.starts_with('{') && name.ends_with('}'))
			name = name.substr(1, name.size() - 2);
		else if (rest.starts_with('[') || (rest.size() > 1 && rest[0] == ':' && rest[1] != '/' &&
		                                   rest[1] != '$' && rest[1] != '~'))
			return false;
		return is_name(name);
	}

	// Whether the line may make another keymap `main`.
	[[nodiscard]] static bool changes_main(std::string_view written, bool calm) noexcept {
		for (const char* const word : {"set", "setopt", "unsetopt"})
			if (has_word(written, word))
				return true;
		if (!has_word(written, "bindkey") || !calm)
			return has_word(written, "bindkey");
		for (std::size_t at = written.find('-'); at != std::string_view::npos;
		     at = written.find('-', at + 1))
			if (written.substr(at + 1).find_first_of("AdeNv") == 0)
				return true;
		return false;
	}

	void keep_rest(const char* why, bool reads_differently) noexcept {
		_reads_differently = _reads_differently || reads_differently;
		if (_rest)
			return;
		_rest = true;
		_rest_why = why;
	}

	[[nodiscard]] static bool is_guard(std::string_view written) {
		text folded;
		bool blank = false;
		for (const char c : written) {
			if (c == ' ' || c == '\t' || c == '\n') {
				blank = !folded.empty();
				continue;
			}
			if (blank)
				folded += ' ';
			blank = false;
			folded += c;
		}
		return std::find(std::begin(kGuards), std::end(kGuards), folded.view()) != std::end(kGuards);
	}

	// What the code outside function bodies, and `%x` anywhere, asks for.
	[[nodiscard]] uint8_t asked_of(const syntax::tree& t, const unit& one) const {
		text code{_source.substr(one.begin, one.end - one.begin)};
		uint8_t found = 0;
		const auto blank = [&](std::size_t from, std::size_t length) {
			for (std::size_t i = 0; i < length && from + i < one.end; ++i)
				if (from + i >= one.begin && code[from + i - one.begin] != '\n')
					code[from + i - one.begin] = ' ';
		};
		for (node_index i = 0; i < t.node_count(); ++i) {
			const node& n = t[i];
			if (n.kind == node_kind::here_doc) {
				const syntax::here_doc_body& body = t.here_doc_at(n.aux);
				if (body.expand)
					found |= place_scan::quoted(t.here_doc_text(n.aux), in_function(t, i));
				blank(body.offset, body.length);
			}
		}
		for (node_index i = 0; i < t.node_count(); ++i) {
			const node& n = t[i];
			if (n.kind != node_kind::function_definition || n.children_count == 0)
				continue;
			const syntax::span body = t.span_of(t[t.child_of(n, 0)]);
			found |= place_scan::code(
				std::string_view{code}.substr(body.offset - one.begin, body.length), true);
			blank(body.offset, body.length);
		}
		return found | place_scan::code(code, false);
	}

	[[nodiscard]] static bool in_function(const syntax::tree& t, node_index at) noexcept {
		const uint32_t offset = t.span_of(t[at]).offset;
		for (node_index i = 0; i < t.node_count(); ++i)
			if (t[i].kind == node_kind::function_definition && t.span_of(t[i]).contains(offset))
				return true;
		return false;
	}

	// --- a line's name in the report ---------------------------------------------------

	[[nodiscard]] static std::string_view word_text(const syntax::tree& t, const node& command,
	                                                uint32_t nth) {
		return nth < command.children_count ? t.text_of(t[t.child_of(command, nth)])
		                                    : std::string_view{};
	}

	static void name_unit(const syntax::tree& t, const node& program, unit& one) {
		for (uint32_t i = 0; i < program.children_count && i < 4; ++i) {
			if (i != 0)
				one.name += "; ";
			name_node(t, t[t.child_of(program, i)], one.name, 0);
		}
		if (program.children_count > 4)
			one.name += "; ...";
	}

	static void name_node(const syntax::tree& t, const node& n, text& out, int depth) {
		const auto child = [&](uint32_t i) -> const node& { return t[t.child_of(n, i)]; };
		switch (n.kind) {
		case node_kind::and_or:
		case node_kind::pipeline:
			if (depth > 8 || n.children_count == 0)
				break;
			name_node(t, child(0), out, depth + 1);
			out += n.kind == node_kind::pipeline ? " | ..." : " && ...";
			return;
		case node_kind::async_list:
			if (depth > 8 || n.children_count == 0)
				break;
			name_node(t, child(0), out, depth + 1);
			out += " &";
			return;
		case node_kind::if_clause: out += "if"; return;
		case node_kind::case_clause: out += "case"; return;
		case node_kind::while_loop:
		case node_kind::until_loop:
		case node_kind::for_loop:
		case node_kind::for_arith:
		case node_kind::repeat_loop: out += "loop"; return;
		case node_kind::conditional: out += "[[ ]]"; return;
		case node_kind::arith_command: out += "(( ))"; return;
		case node_kind::subshell: out += "( )"; return;
		case node_kind::brace_group:
		case node_kind::try_always: out += "{ }"; return;
		case node_kind::function_definition: {
			out += "function";
			const std::string_view name = (n.aux & syntax::kFunctionAnonymous) != 0
				? std::string_view{}
				: t.text_of_token(t.token_at(n.aux & syntax::kFunctionNameMask));
			if (is_plain(name))
				out.append(" ").append(name);
			return;
		}
		case node_kind::simple_command: name_command(t, n, out); return;
		default: break;
		}
		out += "a command";
	}

	[[nodiscard]] static bool is_plain(std::string_view name) noexcept {
		return !name.empty() && name.size() <= 64 &&
		       std::all_of(name.begin(), name.end(), [](char c) {
			       return name_byte(c) || std::string_view{"-.:+@"}.find(c) != std::string_view::npos;
		       });
	}

	// The name before a `=`, and only that: a word with none may be a value that
	// a stray blank cut off.
	static bool append_assigned(std::string_view word, bool alias, text& out, bool first) {
		const std::size_t eq = word.find('=', 1);
		if (eq == std::string_view::npos)
			return false;
		std::string_view name = word.substr(0, eq);
		if (name.ends_with('+'))
			name.remove_suffix(1);
		if (alias ? !is_plain(name) : !is_name(name))
			return false;
		out.append(first ? " " : ", ").append(name);
		return true;
	}

	static void name_command(const syntax::tree& t, const node& n, text& out) {
		std::string_view command;
		bool first = true;
		for (uint32_t i = 0; i < n.children_count; ++i) {
			const node& c = t[t.child_of(n, i)];
			const std::string_view word = t.text_of(c);
			if (c.kind == node_kind::word && command.empty()) {
				command = word;
				if (!first)
					out += ' ';
				out += one_of(command, kShownCommands) ? command : std::string_view{"a command"};
				first = true;
				continue;
			}
			const bool assigns = c.kind == node_kind::assignment ||
			                     c.kind == node_kind::extended_assignment;
			if (assigns && command.empty() && first)
				out += "variable";
			if (assigns || one_of(command, kOwnWords) || command == "readonly" || command == "local") {
				if (append_assigned(word, command == "alias", out, first))
					first = false;
			}
			if ((command == "setopt" || command == "unsetopt") && c.kind == node_kind::word) {
				bool on = true;
				if (const int row = runtime::option_row_named(word, on); row >= 0) {
					out.append(first ? " " : ", ").append(word);
					first = false;
				}
			}
		}
		if (out.empty())
			out += "a command";
	}

	// --- what a passed line does to the ones after it -------------------------------------

	void walk(const syntax::tree& t, node_index at, bool in_function) {
		const node& n = t[at];
		if (n.kind == node_kind::subshell)
			return;
		if (n.kind == node_kind::function_definition) {
			if (n.children_count == 0)
				return;
			const syntax::span body = t.span_of(t[t.child_of(n, 0)]);
			const syntax::span whole = t.span_of(n);
			const std::string_view head = t.text_at(whole.offset, body.offset - whole.offset);
			for_words(kOwnWords, [&](std::string_view word) {
				if (has_word(head, word))
					keep_rest("a function above has the name of a command it uses", false);
			});
			for_words(kTame, [&](std::string_view word) {
				_tame_broken = _tame_broken || has_word(head, word);
			});
			for_words(kCalm, [&](std::string_view word) {
				_calm_broken = _calm_broken || has_word(head, word);
			});
			for (const std::string_view hook : {"TRAPDEBUG", "TRAPERR", "TRAPZERR"})
				if (has_word(head, hook))
					keep_rest("a trap above runs after every command", false);
			in_function = in_function || (n.aux & syntax::kFunctionAnonymous) == 0;
		}
		if (n.kind == node_kind::simple_command)
			look_at(t, n, in_function);
		for (uint32_t i = 0; i < n.children_count; ++i)
			walk(t, t.child_of(n, i), in_function);
	}

	void look_at(const syntax::tree& t, const node& n, bool in_function) {
		tl::vector<std::string_view> words;
		for (uint32_t i = 0; i < n.children_count; ++i)
			if (const node& c = t[t.child_of(n, i)]; c.kind == node_kind::word ||
			                                        (!words.empty() && c.kind != node_kind::redirect &&
			                                         c.kind != node_kind::here_doc))
				words.push_back(t.text_of(c));
		if (words.empty())
			return;
		const std::string_view command = words[0];
		const auto mentions = [&](std::string_view word) {
			return std::any_of(words.begin() + 1, words.end(),
			                   [&](std::string_view one) { return has_word(one, word); });
		};
		constexpr std::string_view precommands =
			" - builtin command eval exec noglob ";
		const bool wraps = one_of(command, precommands);
		const auto runs = [&](std::string_view word) {
			return command == word || (wraps && mentions(word));
		};
		if (runs("alias"))
			for (std::size_t i = 1; i < words.size(); ++i)
				note_alias(words[i]);
		if (in_function)
			return;
		_unit_ran = _unit_ran || !one_of(command, kTame) ||
		            ((command == "export" || command == "unset") &&
		             std::any_of(words.begin() + 1, words.end(), [](std::string_view one) {
			             return one.substr(0, one.find('=')).find_first_of("$`*?[") !=
			                    std::string_view::npos;
		             }));
		for (const std::string_view end : {"return", "exit", "logout", "bye"})
			if (runs(end))
				keep_rest("the file may end before it", false);
		if (is_unknown(command) ||
		    (wraps && command != "eval" && words.size() > 1 && is_unknown(words[1])))
			keep_rest("the file may end before it", false);
		if (runs("disable") || runs("enable") || runs("unfunction"))
			keep_rest("a line above may turn a builtin off", true);
		if (runs("emulate"))
			keep_rest("`emulate` above changes how it is read", true);
		if (runs("trap") && (mentions("DEBUG") || mentions("ERR") || mentions("ZERR")))
			keep_rest("a trap above runs after every command", false);
		if (runs("setopt") || runs("unsetopt") || runs("set"))
			note_options(words);
	}

	void note_options(const tl::vector<std::string_view>& words) {
		for (std::size_t i = 1; i < words.size(); ++i) {
			bool on = true;
			const std::string_view word = words[i];
			if (word == "setopt" || word == "unsetopt" || word == "-o" || word == "+o")
				continue;
			const int row = runtime::option_row_named(word, on);
			if (row >= 0 ? !is_settled(row) : words[0] == "set" || !is_plain(word) || word[0] == '-' ||
			                                      word[0] == '+')
				keep_rest("options set above change how it is read", true);
		}
	}

	[[nodiscard]] static bool is_settled(int row) noexcept {
		return one_of(runtime::zsh_opt::at(static_cast<std::size_t>(row)).name, kSettled);
	}

	// `$x` as a command may be `return`; with a path in it, it is not.
	[[nodiscard]] static bool is_unknown(std::string_view command) noexcept {
		return command.find_first_of("$`") != std::string_view::npos &&
		       command.find('/') == std::string_view::npos;
	}

	// Whether a command in it, or the operand of one like `builtin`, is a `$x`.
	[[nodiscard]] static bool runs_unknown(const syntax::tree& t) {
		for (node_index i = 0; i < t.node_count(); ++i) {
			const node& n = t[i];
			if (n.kind != node_kind::simple_command)
				continue;
			for (uint32_t k = 0; k < n.children_count; ++k) {
				const node& c = t[t.child_of(n, k)];
				if (c.kind != node_kind::word)
					continue;
				const std::string_view word = t.text_of(c);
				if (is_unknown(word))
					return true;
				if (!one_of(word, " - builtin command exec noglob "))
					break;
			}
		}
		return false;
	}

	// `name=value` after `alias`, as written. A name a later line uses changes
	// that line, so a line with it is not converted; one whose text ends inside a
	// quote or a compound command changes where later lines end.
	void note_alias(std::string_view word) {
		const std::size_t eq = word.find('=', 1);
		if (eq == std::string_view::npos)
			return;
		std::string_view name = word.substr(0, eq);
		if (name.size() > 2 && (name[0] == '\'' || name[0] == '"'))
			name.remove_prefix(1);
		_aliases.emplace_back(name);
		_tame_broken = _tame_broken || one_of(name, kTame);
		for (const char* const end : {"return", "exit", "logout", "bye"})
			_alias_ends = _alias_ends || has_word(word, end);
		value is;
		const bool readable = word_reader{is, false}.read(word) == nullptr && is.plain();
		bool whole = false;
		if (readable) {
			const std::string_view body = is.literal().substr(
				std::min(is.literal().find('=', 1) + 1, is.literal().size()));
			tl::buffer_pool pool{1024 * 16};
			const syntax::tree t = syntax::parse(pool, body, &_grammar);
			whole = !t.has_errors() && !t.incomplete() && body.find('\n') == std::string_view::npos;
			_alias_ends = _alias_ends || runs_unknown(t);
		}
		_alias_ends = _alias_ends || (!whole && word.find_first_of("$`") != std::string_view::npos);
		if (one_of(name, kOwnWords) || syntax::is_reserved_word(name) ||
		    (!whole && has_word(_source.substr(_units.back().end), name)))
			keep_rest("an alias above changes how it is read", true);
	}

	// --- one line --------------------------------------------------------------------------

	// Null when `one.entries` say all the line does, else why not.
	[[nodiscard]] const char* convert(const syntax::tree& t, const node& program, unit& one) {
		// An alias from above may stand for any of its words.
		for (uint32_t i = 0; i < t.token_count(); ++i)
			if (has(_aliases, t.text_of_token(t.token_at(i)))) {
				_alias_used = true;
				if (_alias_ends)
					keep_rest("the file may end before it", false);
				return "uses an alias from above";
			}
		tl::vector<text> known{_known};
		text main{_main};
		const std::size_t aliases = _aliases.size();
		const char* why = nullptr;
		for (uint32_t i = 0; why == nullptr && i < program.children_count; ++i) {
			const node& n = t[t.child_of(program, i)];
			why = n.kind == node_kind::simple_command ? convert_command(t, n, one) : reason_for(n.kind);
		}
		if (why != nullptr) {
			_known = std::move(known);
			_main = std::move(main);
			_aliases.resize(aliases);
		}
		return why;
	}

	[[nodiscard]] static const char* reason_for(node_kind kind) noexcept {
		return kind == node_kind::function_definition ? "functions stay shell code"
		                                              : "conditions, loops and lists stay shell code";
	}

	[[nodiscard]] static const char* reason_for(std::string_view command) noexcept {
		constexpr std::string_view loads =
			" . source eval ";
		if (one_of(command, loads))
			return "runs other shell code";
		if (command == "compinit" || command == "compdef")
			return "defines compdef, which later lines and plugins call";
		if (command == "autoload")
			return "lesh.* cannot autoload a function";
		if (command == "zstyle")
			return "lesh.* has no zstyles; lesh.complete has lesh's own settings";
		if (command == "zle")
			return "lesh.* has no zle widgets";
		if (command == "unalias" || command == "unset" || command == "unfunction")
			return "removes what may not be there";
		return "runs a command";
	}

	[[nodiscard]] const char* convert_command(const syntax::tree& t, const node& n, unit& one) {
		tl::vector<node_index> words;
		tl::vector<node_index> assignments;
		for (uint32_t i = 0; i < n.children_count; ++i) {
			const node_index at = t.child_of(n, i);
			switch (t[at].kind) {
			case node_kind::word: words.push_back(at); break;
			case node_kind::assignment:
			case node_kind::extended_assignment:
				(words.empty() ? assignments : words).push_back(at);
				break;
			default: return "has a redirection";
			}
		}
		if (words.empty()) {
			for (const node_index at : assignments)
				if (const char* why = assign(t, t[at], setter::variable, one, false))
					return why;
			return nullptr;
		}
		if (!assignments.empty())
			return "runs a command";
		const std::string_view command = t.text_of(t[words[0]]);
		if (_abbr_alone && _abbr_unit == _units.size() - 1) {
			one.entries = _abbreviations;
			one.note.append("zsh-abbr, whose work lesh.abbr does; ").append(_abbr_note);
			append_comment(one.comment, "# In place of zsh-abbr.");
			return nullptr;
		}
		if (command == "abbr" && abbr_replaced()) {
			text left_out;
			const char* const why = convert_abbreviation(t, words, one.entries, left_out);
			return why != nullptr || left_out.empty() ? why : "a name of more than one word";
		}
		if (command == "alias")
			return convert_alias(t, words, one);
		if (command == "export" || command == "typeset" || command == "declare")
			return convert_export(t, words, one, command == "export");
		if (command == "setopt" || command == "unsetopt" || command == "set")
			return convert_options(t, words, one, command);
		if (command == "bindkey")
			return convert_bindkey(t, words, one);
		return reason_for(command);
	}

	// `NAME=value`, `NAME+=value` and `path+=(...)`.
	[[nodiscard]] const char* assign(const syntax::tree& t, const node& n, setter kind, unit& one,
	                                 bool operand) {
		const std::string_view word = t.text_of(n);
		const bool extended = n.kind == node_kind::extended_assignment;
		if (extended && (n.aux & syntax::extended_subscript) != 0)
			return "sets one element of an array";
		if (extended && (n.aux & syntax::extended_list) != 0)
			return add_to_path(t, n, one);
		const std::size_t eq = word.find('=');
		if (eq == std::string_view::npos || eq == 0)
			return "exports a variable as it is";
		std::string_view name = word.substr(0, eq);
		const bool append = name.ends_with('+');
		if (append)
			name.remove_suffix(1);
		if (!is_name(name) || one_of(name, kNotRead) || one_of(name, kFixed))
			return "a variable the shell keeps itself";
		const bool seen = mentioned(name);
		if (seen && kind == setter::env && name != "PATH")
			return "a line above may have made it an array";
		if (append && name != "PATH" && (!has(_known, name) || seen || _ran_code))
			return "adds to a variable that may be a number or an array";
		entry set;
		set.kind = kind;
		if (append)
			set.is.add_variable(name);
		if (const char* why = word_reader{set.is, true}.read(word.substr(eq + 1)))
			return why;
		if (reads_otherwise(set.is))
			return kExpansion;
		_ifs_seen = _ifs_seen || name == "IFS";
		set.alone = seen;
		// The shell expands all of `export A=1 B=$A` first, plain assignments one
		// by one.
		if (operand)
			for (const entry& before : one.entries)
				if (set.is.reads(before.name))
					return "reads a variable the same line sets";
		if (name == "HISTSIZE" || name == "SAVEHIST") {
			const std::string_view digits = set.is.literal();
			if (!set.is.plain() || digits.empty() || digits.size() > 9 ||
			    digits.find_first_not_of("0123456789") != std::string_view::npos)
				return kExpansion;
			if (digits[0] != '0' || digits.size() == 1)
				set.raw.assign(digits);
		}
		set.name.assign(name);
		set.shown = lua_key(name);
		put(std::move(set), one);
		if (!has(_known, name))
			_known.emplace_back(name);
		return nullptr;
	}

	// Lua joins an array with a blank, the shell with IFS; and a `~` is a home
	// directory when HOME is gone.
	[[nodiscard]] bool reads_otherwise(const value& is) const noexcept {
		return !is.plain() && (_ifs_seen || mentioned("IFS") || (is.tilde && _unset_seen));
	}

	void put(entry&& set, unit& one) {
		for (const value::piece& p : set.is.pieces)
			if (p.variable && (has(_known, p.what) ||
			                   (!_unset_seen && (p.what == "HOME" || p.what == "PATH"))))
				set.reads_plain.push_back(p.what);
		one.entries.push_back(std::move(set));
	}

	// `path+=(a b)` is `PATH=$PATH:a:b`, where no element can be empty or hold a
	// colon.
	[[nodiscard]] const char* add_to_path(const syntax::tree& t, const node& n, unit& one) {
		if (!t.text_of(n).starts_with("path+=") || (n.aux & syntax::extended_append) == 0 ||
		    n.children_count == 0)
			return "lesh.* has no arrays";
		// `typeset -U path` drops doubles from the array and not from the string, and
		// an array may hold what the string cannot say.
		if (_ran_code || mentioned("path") || mentioned("PATH"))
			return "a line above may have changed path in its own way";
		entry set;
		set.is.add_variable("PATH");
		for (uint32_t i = 0; i < n.children_count; ++i) {
			value element;
			const node& word = t[t.child_of(n, i)];
			if (word.kind != node_kind::word)
				return "lesh.* has no arrays";
			const std::string_view raw = t.text_of(word);
			if (raw.find(':') != std::string_view::npos)
				return "an element with a colon";
			if (const char* why = word_reader{element, true}.read(raw))
				return why;
			if (reads_otherwise(element))
				return kExpansion;
			if (element.pieces.empty())
				return "an empty element";
			set.is.add(':');
			for (const value::piece& p : element.pieces) {
				if (!p.variable) {
					set.is.add(p.what);
					continue;
				}
				if (p.what != "HOME")
					return "an element that may be empty";
				set.is.add_variable(p.what);
			}
		}
		set.name = "PATH";
		set.shown = "PATH";
		put(std::move(set), one);
		return nullptr;
	}

	[[nodiscard]] const char* convert_export(const syntax::tree& t,
	                                         const tl::vector<node_index>& words, unit& one,
	                                         bool is_export) {
		std::size_t at = 1;
		if (!is_export) {
			const std::string_view flags = at < words.size() ? t.text_of(t[words[at]])
			                                                 : std::string_view{};
			if (flags != "-x" && flags != "-gx" && flags != "-xg")
				return "gives a variable a type";
			++at;
		}
		if (at == words.size())
			return "lists variables";
		for (; at < words.size(); ++at) {
			const node& n = t[words[at]];
			if (n.kind == node_kind::extended_assignment || t.text_of(n).starts_with('-'))
				return "gives a variable a type";
			if (const char* why = assign(t, n, setter::env, one, true))
				return why;
		}
		return nullptr;
	}

	[[nodiscard]] const char* convert_alias(const syntax::tree& t,
	                                        const tl::vector<node_index>& words, unit& one) {
		std::size_t at = 1;
		if (at < words.size() && t.text_of(t[words[at]]) == "--") {
			++at;
		} else if (at < words.size()) {
			const std::string_view first = t.text_of(t[words[at]]);
			if (first == "-g")
				return "lesh.alias has no global aliases";
			if (first == "-s")
				return "lesh.alias has no suffix aliases";
			if (first.starts_with('-') || first.starts_with('+'))
				return "an option of `alias`";
		}
		if (at == words.size())
			return "lists aliases";
		for (; at < words.size(); ++at) {
			const std::string_view word = t.text_of(t[words[at]]);
			entry set;
			set.kind = setter::alias;
			if (const char* why = word_reader{set.is, false}.read(word))
				return why;
			if (reads_otherwise(set.is))
				return kExpansion;
			if (set.is.pieces.empty() || set.is.pieces[0].variable)
				return "lists an alias";
			// The name off the first piece.
			text& first = set.is.pieces[0].what;
			const std::size_t eq = first.find('=', 1);
			if (eq == std::string_view::npos)
				return "lists an alias";
			set.name.assign(text{first.substr(0, eq)});
			if (set.name.view().find_first_of(" \t\r\n\v\f'\"\\$`|&;<>()") != std::string_view::npos)
				return "a name lesh.alias does not take";
			first.erase(0, eq + 1);
			if (first.empty())
				set.is.pieces.erase(set.is.pieces.begin());
			set.shown = lua_key(set.name);
			note_alias(word);
			if (_rest) {
				// The line itself is still the same in Lua, but the files are
				// simpler with it beside what it changes.
				return "changes how later lines are read";
			}
			put(std::move(set), one);
		}
		return nullptr;
	}

	[[nodiscard]] const char* convert_options(const syntax::tree& t,
	                                          const tl::vector<node_index>& words, unit& one,
	                                          std::string_view command) {
		std::size_t at = 1;
		bool on = command == "setopt";
		if (command == "set") {
			const std::string_view sign = words.size() == 3 ? t.text_of(t[words[1]])
			                                                : std::string_view{};
			if (sign != "-o" && sign != "+o")
				return "sets the shell's arguments or options by letter";
			on = sign == "-o";
			at = 2;
		}
		if (at == words.size())
			return "lists options";
		for (; at < words.size(); ++at) {
			const std::string_view word = t.text_of(t[words[at]]);
			if (word.starts_with('-') || word.starts_with('+'))
				return "options by letter";
			bool enable = on;
			const int row = is_name(word) ? runtime::option_row_named(word, enable) : -1;
			if (row < 0)
				return "an option lesh does not know";
			if (!is_settled(row))
				return "changes how later lines are read, or cannot be set";
			const std::string_view name = runtime::zsh_opt::at(static_cast<std::size_t>(row)).name;
			entry set;
			set.kind = setter::option;
			set.name.assign(name);
			set.shown = spelled_option(word, name);
			set.raw = enable ? "true" : "false";
			if (name == "vi" || name == "emacs") {
				if (!enable)
					return "leaves no keymap chosen";
				_main = name == "vi" ? "vi_insert" : "emacs";
			}
			one.entries.push_back(std::move(set));
		}
		return nullptr;
	}

	// The option as the file spells it, `hist_ignore_dups`, without its `no`.
	[[nodiscard]] static text spelled_option(std::string_view word, std::string_view name) {
		text lower;
		for (const char c : word)
			lower += c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c;
		const auto is = [&](std::string_view spelled) {
			std::size_t at = 0;
			for (const char c : spelled) {
				if (c == '_')
					continue;
				if (at == name.size() || name[at++] != c)
					return false;
			}
			return at == name.size();
		};
		std::string_view bare{lower};
		if (is(bare))
			return lower;
		if (bare.starts_with("no_"))
			bare.remove_prefix(3);
		else if (bare.starts_with("no"))
			bare.remove_prefix(2);
		return text{is(bare) ? bare : name};
	}

	[[nodiscard]] const char* convert_bindkey(const syntax::tree& t,
	                                          const tl::vector<node_index>& words, unit& one) {
		tl::vector<text> read;
		for (std::size_t i = 1; i < words.size(); ++i) {
			value is;
			if (const char* why = word_reader{is, false}.read(t.text_of(t[words[i]])))
				return why;
			if (!is.plain())
				return kExpansion;
			read.emplace_back(is.literal());
		}
		bool remove = false;
		text map;
		std::size_t at = 0;
		for (; at < read.size() && read[at].size() > 1 && read[at][0] == '-'; ++at) {
			const std::string_view flag = read[at];
			if (flag == "-r") {
				remove = true;
			} else if (flag == "-s") {
				return "lesh.keymap cannot bind a key to typed text";
			} else if ((flag == "-e" || flag == "-v") && map.empty()) {
				map = flag == "-e" ? "emacs" : "vi_insert";
				entry set;
				set.kind = setter::option;
				set.name = flag == "-e" ? "emacs" : "vi";
				set.shown = set.name;
				set.raw = "true";
				one.entries.push_back(std::move(set));
				_main = map;
			} else if (flag == "-a" && map.empty()) {
				map = "vi_command";
			} else if (flag == "-M" && map.empty() && at + 1 < read.size()) {
				const std::string_view name = read[++at];
				if (name != "main") {
					map.assign(runtime::zle::lesh_keymap_name(name));
					if (map.empty())
						return "a keymap lesh does not ship";
				}
			} else {
				return "an option of `bindkey`";
			}
		}
		const std::size_t count = read.size() - at;
		if (count == 0)
			return one.entries.empty() || remove ? "lists keys" : nullptr;
		if (!remove && count % 2 != 0)
			return "lists a key";
		const bool either = map.empty() && _main.empty();
		if (map.empty())
			map = _main;
		for (; at < read.size(); at += remove ? 1 : 2) {
			entry set;
			set.kind = setter::keys;
			text encoded;
			if (!spell_key(read[at], encoded, set.shown))
				return "a key lesh.keymap cannot name";
			set.name = encoded;
			if (remove) {
				set.raw = "false";
			} else {
				const std::string_view widget = read[at + 1];
				const std::string_view in = either ? std::string_view{"emacs"} : map.view();
				const runtime::zle::family family = runtime::zle::family_of(in);
				const runtime::zle::widget_answer answer = runtime::zle::widget(widget, family);
				using kind = runtime::zle::widget_answer::kind;
				if (answer.what == kind::unknown)
					return "a widget of the user's or a plugin's";
				if (answer.what == kind::unmapped)
					return "a zsh widget lesh has no action for";
				if (answer.what == kind::unbind) {
					set.raw = "false";
				} else {
					// `zle -N` of another name for the action would take the key later.
					if (widget.starts_with('.') ||
					    (family == runtime::zle::family::line &&
					     (!widget_is_its_action(in, widget, answer.action) ||
					      (either && !widget_is_its_action("vi_insert", widget, answer.action)))))
						return "a widget that lesh's action does not stand for alone";
					append_string(set.raw, answer.action);
				}
			}
			set.map = map;
			one.uses_main = either;
			one.entries.push_back(std::move(set));
		}
		return nullptr;
	}

	// zsh's key string as `lesh.keymap` spells keys, checked by reading it back.
	[[nodiscard]] static bool spell_key(std::string_view zsh, text& encoded, text& lua) {
		text bytes;
		runtime::zle::parse_keys(zsh, bytes);
		if (bytes.empty() || !encode_key_bytes(bytes, encoded) || encoded.empty())
			return false;
		text spelled;
		for (std::size_t at = 0; at < encoded.size(); at += leshper::encoded_key_size) {
			const std::string_view record = encoded.substr(at, leshper::encoded_key_size);
			std::uint32_t code = leshper::last_key_code(record);
			if (code == 0)
				code = LESH_KEY_CTRL | U' ';
			else if (code < 0x20 && code >= 0x1C)
				code = LESH_KEY_CTRL | (code + 0x40);
			if (!spelled.empty())
				spelled += ' ';
			// A terminal without the kitty protocol has no Ctrl+Shift+letter, and
			// lesh.keymap says so at every start.
			if ((code & LESH_KEY_CTRL) != 0 && (code & LESH_KEY_SHIFT) != 0)
				if (const std::uint32_t base = code & LESH_KEY_VALUE_MASK;
				    base < LESH_KEY_NAMED_BASE)
					return false;
			if ((code & LESH_KEY_CTRL) != 0)
				spelled += "ctrl+";
			if ((code & LESH_KEY_ALT) != 0)
				spelled += "alt+";
			if ((code & LESH_KEY_SHIFT) != 0)
				spelled += "shift+";
			const std::uint32_t base = code & LESH_KEY_VALUE_MASK;
			const std::size_t name_at = spelled.size();
			char name[32];
			std::size_t length = 0;
			for (std::size_t i = 0; lesh_key_name(i, name, sizeof name, &length) == LESH_OK; ++i) {
				std::uint32_t named = 0;
				if (lesh_key_lookup(name, length, &named) == LESH_OK && named == base) {
					spelled.append(name, length);
					break;
				}
			}
			if (spelled.size() == name_at) {
				if (base <= 0x20 || base >= 0x7F)
					return false;
				spelled += static_cast<char>(base);
			}
			std::uint32_t back = 0;
			text again;
			if (lesh_key_lookup(spelled.data() + name_at, spelled.size() - name_at, &back) != LESH_OK ||
			    !leshper::encode_key_code(back | (code & ~LESH_KEY_VALUE_MASK), again) ||
			    again != record)
				return false;
		}
		append_string(lua, spelled);
		return true;
	}

	// --- writing ---------------------------------------------------------------------------

	// init.lua as it grows: Lua text, or the place of a companion.
	struct chunk {
		text lua;
		std::size_t part = 0;  // 1-based; 0 is Lua
	};
	struct row {
		text comment;  // a comment line, or
		const entry* set = nullptr;
		std::string_view trailing;
	};

	text& lua() {
		if (_chunks.empty() || _chunks.back().part != 0)
			_chunks.emplace_back();
		return _chunks.back().lua;
	}

	// The comments and blank lines before a unit, as Lua.
	void write_trivia(std::string_view trivia, bool first) {
		bool blank = false;
		while (!trivia.empty()) {
			const std::size_t end = std::min(trivia.find('\n'), trivia.size());
			std::string_view line = trivia.substr(0, end);
			trivia.remove_prefix(std::min(end + 1, trivia.size()));
			line.remove_prefix(std::min(line.find_first_not_of(" \t"), line.size()));
			if (line.empty()) {
				blank = true;
				continue;
			}
			if (blank) {
				flush();
				blank_line();
			}
			blank = false;
			if (first && line.starts_with("#!"))
				continue;
			row comment;
			append_comment(comment.comment, line);
			_rows.push_back(std::move(comment));
		}
		if (blank) {
			flush();
			blank_line();
		}
	}

	void blank_line() {
		text& out = lua();
		if (!out.empty() && !out.ends_with("\n\n"))
			out += '\n';
	}

	[[nodiscard]] static bool together(const entry& a, const entry& b) noexcept {
		return a.kind == b.kind && a.map == b.map && !a.alone && !b.alone && !one_of(a.name, kPrompts) &&
		       !one_of(b.name, kPrompts);
	}

	// A group may take `next`: the same table, and neither the order of a table's
	// fields nor a value read before the table is written can matter.
	[[nodiscard]] bool fits(const entry& next) const noexcept {
		for (const row& one : _rows) {
			if (one.set == nullptr)
				continue;
			if (!together(*one.set, next) || one.set->name == next.name ||
			    next.is.reads(one.set->name))
				return false;
			// `vi` turns `emacs` off.
			if (next.kind == setter::option && (one.set->name == "vi" || one.set->name == "emacs") &&
			    (next.name == "vi" || next.name == "emacs"))
				return false;
		}
		return true;
	}

	void append_value(text& out, const entry& set) const {
		if (set.anywhere)
			out += "{ ";
		append_plain_value(out, set);
		if (set.anywhere)
			out += ", position = \"anywhere\" }";
	}

	void append_plain_value(text& out, const entry& set) const {
		if (!set.raw.empty()) {
			out += set.raw;
			return;
		}
		if (set.is.pieces.empty())
			out += "\"\"";
		bool first = true;
		for (const value::piece& p : set.is.pieces) {
			if (!first)
				out += " .. ";
			first = false;
			if (!p.variable) {
				append_string(out, p.what);
			} else if (has(set.reads_plain, p.what)) {
				append_read(out, p.what);
			} else {
				out += '(';
				append_read(out, p.what);
				out += " or \"\")";
			}
		}
	}

	static void append_read(text& out, std::string_view name) {
		out += "lesh.var";
		append_index(out, lua_key(name));
	}
	static void append_index(text& out, std::string_view shown) {
		if (!shown.starts_with('['))
			out += '.';
		out += shown;
	}

	// The rows collected: one statement, or a table.
	void flush() {
		if (_rows.empty())
			return;
		text& out = lua();
		std::size_t at = 0;
		const auto comments = [&](std::string_view indent) {
			for (; at < _rows.size() && _rows[at].set == nullptr; ++at)
				out.append(indent).append(_rows[at].comment).append("\n");
		};
		comments("");
		std::size_t sets = 0;
		for (std::size_t i = at; i < _rows.size(); ++i)
			sets += _rows[i].set != nullptr ? 1 : 0;
		if (sets == 1) {
			const entry& set = *_rows[at].set;
			if (set.kind == setter::keys) {
				out += "lesh.keymap.set(";
				if (set.map.empty())
					out += "main";
				else
					append_string(out, set.map);
				out.append(", ").append(set.shown);
				out += ", ";
				append_value(out, set);
				out += ')';
			} else {
				out += setter_name(set.kind);
				append_index(out, set.shown);
				out += " = ";
				append_value(out, set);
			}
			end_row(out, _rows[at].trailing);
			++at;
			comments("");
		} else if (sets != 0) {
			const entry& head = *_rows[at].set;
			const bool keys = head.kind == setter::keys;
			out += setter_name(head.kind);
			out += "{\n";
			if (keys)
				out.append("  ").append(head.map.empty() ? text{"[main]"} : lua_key(head.map)).append(" = {\n");
			const std::string_view indent = keys ? "    " : "  ";
			while (at < _rows.size()) {
				comments(indent);
				if (at == _rows.size())
					break;
				const entry& set = *_rows[at].set;
				out += indent;
				if (keys)
					out.append("[").append(set.shown).append("]");
				else
					out += set.shown;
				out += " = ";
				append_value(out, set);
				out += ',';
				end_row(out, _rows[at].trailing);
				++at;
			}
			out += keys ? "  },\n}\n" : "}\n";
		}
		_rows.clear();
	}

	static void end_row(text& out, std::string_view trailing) {
		if (!trailing.empty())
			out.append("  ").append(trailing);
		out += '\n';
	}

	void write_converted(const unit& one) {
		if (!one.comment.empty() && one.entries.size() != 1) {
			row comment;
			comment.comment = one.comment;
			_rows.push_back(std::move(comment));
		}
		if (one.uses_main && !_main_written) {
			flush_before_comments();
			lua().append(_main_declared ? "" : "local ")
				.append("main = lesh.opt.vi and \"vi_insert\" or \"emacs\"\n");
			_main_written = _main_declared = true;
		}
		for (const entry& set : one.entries) {
			if (!fits(set))
				flush_before_comments();
			row next;
			next.set = &set;
			if (one.entries.size() == 1)
				next.trailing = one.comment;
			_rows.push_back(std::move(next));
			// The keymap `main` names is another one now.
			if (set.kind == setter::option && (set.name == "vi" || set.name == "emacs"))
				_main_written = false;
		}
	}

	// Writes what is collected but the comments at its end, which belong to what
	// comes next.
	void flush_before_comments() {
		std::size_t keep = _rows.size();
		while (keep != 0 && _rows[keep - 1].set == nullptr)
			--keep;
		if (keep == 0)
			return;
		tl::vector<row> next;
		for (std::size_t i = keep; i < _rows.size(); ++i)
			next.push_back(std::move(_rows[i]));
		_rows.resize(keep);
		flush();
		_rows = std::move(next);
	}

	// Past the run of passed lines at `first`.
	[[nodiscard]] std::size_t run_end(std::size_t first) const noexcept {
		while (first < _units.size() && _units[first].what == fate::passed)
			++first;
		return first;
	}

	// A few lines without a function read better in place than in a file. Lua
	// reads a CR in a long string as a newline, and editors no invalid UTF-8.
	[[nodiscard]] bool stands_inline(std::size_t first, std::size_t end) const noexcept {
		constexpr uint32_t most = 5;
		if (_units[end - 1].last_line - _units[first].first_line >= most)
			return false;
		const bool last = std::all_of(_units.begin() + end, _units.end(), [](const unit& one) {
			return one.what == fate::dropped;
		});
		for (std::size_t i = first; i < end; ++i)
			if (last ? !_units[i].plain : !_units[i].calm)
				return false;
		const std::string_view written =
			_source.substr(_units[first].begin, _units[end - 1].end - _units[first].begin);
		for (std::size_t i = 0; i < written.size(); ++i) {
			const auto b = static_cast<unsigned char>(written[i]);
			if (b == '\r' || b == '\0')
				return false;
			if (b >= 0x80) {
				const std::size_t n = utf8_length(written, i);
				if (n == 0)
					return false;
				i += n - 1;
			}
		}
		return true;
	}

	// `lesh.cmd [[unalias l]]`, or the lines between the brackets.
	void write_inline(std::size_t first, std::size_t end) {
		std::string_view written =
			_source.substr(_units[first].begin, _units[end - 1].end - _units[first].begin);
		while (written.ends_with("\n\n"))
			written.remove_suffix(1);
		const bool one_line = written.find('\n') >= written.size() - 1;
		if (one_line && written.ends_with('\n'))
			written.remove_suffix(1);
		// Brackets the text cannot close, its last byte and theirs together either.
		text close{"]]"};
		while ((text{written} + close).find(close) != written.size())
			close.insert(1, "=");
		text open{close};
		open[0] = open[open.size() - 1] = '[';
		text& out = lua();
		out.append("lesh.cmd ").append(open).append(one_line ? "" : "\n");
		out.append(written).append(close).append("\n");
		for (std::size_t i = first; i < end; ++i)
			_main_written = _main_written && !_units[i].moves_main;
	}

	void write() {
		tl::vector<text> parts;
		for (std::size_t i = 0; i < _units.size();) {
			const unit& one = _units[i];
			const std::string_view trivia = _source.substr(one.trivia, one.begin - one.trivia);
			if (one.what != fate::passed) {
				write_trivia(trivia, i == 0);
				if (one.what == fate::converted)
					write_converted(one);
				++i;
				continue;
			}
			const std::size_t end = run_end(i);
			if (stands_inline(i, end)) {
				write_trivia(trivia, i == 0);
				flush();
				write_pack_hint(i, end);
				write_abbr_hint(i, end);
				write_inline(i, end);
				i = end;
				continue;
			}
			flush();
			blank_line();
			write_pack_hint(i, end);
			write_abbr_hint(i, end);
			_main_written = false;
			const unit& last = _units[end - 1];
			const std::size_t to = end == _units.size() ? _source.size() : last.end;
			parts.emplace_back(_source.substr(one.trivia, to - one.trivia));
			chunk& place = _chunks.emplace_back();
			place.part = parts.size();
			place.lua.append("-- ").append(_shown);
			place.lua.append(one.first_line == last.last_line ? ", line " : ", lines ");
			place.lua += tl::decimal{one.first_line};
			if (one.first_line != last.last_line)
				place.lua.append("-").append(tl::decimal{last.last_line});
			for (; i < end; ++i)
				_units[i].part = parts.size();
		}
		if (_units.empty() || _units.back().part == 0)
			write_trivia(_source.substr(_tail), _units.empty());
		flush();
		assemble(parts);
	}

	[[nodiscard]] text part_name(std::size_t part, std::size_t count) const {
		text name{_base};
		if (count > 1)
			name.append(".").append(tl::decimal{part});
		return name += ".zsh";
	}

	void assemble(tl::vector<text>& parts) {
		text whole{"-- Written by `leshper convert` from "};
		whole.append(_shown).append(".\n");
		if (!parts.empty())
			whole += "-- It runs from top to bottom as that file did. The .zsh files hold the lines that\n"
			         "-- stay shell code; one that stops at an error ends this file there, as it ended\n"
			         "-- that one.\n";
		whole += '\n';
		for (std::size_t i = 0; i < _chunks.size(); ++i) {
			const chunk& one = _chunks[i];
			if (one.part == 0) {
				std::string_view lines{one.lua};
				while (lines.starts_with('\n'))
					lines.remove_prefix(1);
				if (!whole.ends_with("\n\n") && !lines.empty())
					whole += '\n';
				whole += lines;
				continue;
			}
			if (!whole.ends_with("\n\n"))
				whole += '\n';
			whole.append(one.lua).append("\n");
			const bool last = i + 1 == _chunks.size() ||
			                  (i + 2 == _chunks.size() && _chunks[i + 1].lua.empty());
			text path{_directory};
			path.append("/").append(part_name(one.part, parts.size()));
			whole += last ? "lesh.source(" : "if not lesh.source(";
			append_string(whole, path);
			whole += last ? ")\n" : ") then return end\n";
		}
		while (whole.ends_with("\n\n"))
			whole.pop_back();
		_into.files.push_back({text{_base} + ".lua", std::move(whole)});
		for (std::size_t i = 0; i < parts.size(); ++i)
			_into.files.push_back({part_name(i + 1, parts.size()), std::move(parts[i])});
	}

	void write_report() {
		text& out = _into.report;
		const std::size_t parts = _into.files.size() - 1;
		for (std::size_t i = 0; i < _units.size(); ++i) {
			const unit& one = _units[i];
			report_comments(one.trivia, one.begin);
			const bool passed = one.what == fate::passed;
			report_lines(one.first_line, one.last_line,
			             passed                       ? "passed through"
			             : one.what == fate::dropped ? "dropped"
			                                         : "converted");
			out += one.name;
			if (passed)
				out.append(" -> ")
					.append(one.part == 0 ? text{_base} + ".lua" : part_name(one.part, parts));
			if (one.why != nullptr)
				out.append(": ").append(one.why);
			else if (!one.note.empty())
				out.append(": ").append(one.note);
			else if (std::any_of(one.entries.begin(), one.entries.end(), [](const entry& e) {
				         return e.kind != setter::option && e.kind != setter::keys;
			         }))
				out += one.entries.size() > 1 ? " (values hidden)" : " (value hidden)";
			out += '\n';
			++(passed ? _into.passed : one.what == fate::dropped ? _into.dropped : _into.converted);
		}
		report_comments(_tail, _source.size());
		report_plugins();
		report_abbr();
	}

	void report_lines(uint32_t first, uint32_t last, std::string_view what) {
		text lines{tl::decimal{first}.view()};
		if (last > first)
			lines.append("-").append(tl::decimal{last});
		text& out = _into.report;
		out.append(lines.size() < 9 ? 9 - lines.size() : 0, ' ').append(lines).append("  ");
		out.append(what).append(what.size() < 16 ? 16 - what.size() : 1, ' ');
	}

	// A run of comment lines is one line of the report.
	void report_comments(std::size_t from, std::size_t to) {
		uint32_t first = 0;
		uint32_t last = 0;
		const auto done = [&] {
			if (first == 0)
				return;
			report_lines(first, last, "comment");
			while (_into.report.ends_with(' '))
				_into.report.pop_back();
			_into.report += '\n';
			first = 0;
		};
		for (std::size_t at = from; at < to;) {
			const std::size_t end = std::min(_source.find('\n', at), to);
			const std::string_view line = _source.substr(at, end - at);
			const std::size_t text_at = line.find_first_not_of(" \t");
			if (text_at != std::string_view::npos && line[text_at] == '#') {
				last = line_at(at);
				first = first == 0 ? last : first;
			} else {
				done();
			}
			at = end + 1;
		}
		done();
	}

	std::string_view _source;
	std::string_view _shown;
	std::string_view _base;
	std::string_view _directory;
	std::string_view _home;
	std::string_view _config_home;
	conversion& _into;
	typed_grammar _grammar;

	uint32_t _line = 1;
	std::size_t _line_offset = 0;
	std::size_t _tail = 0;
	tl::vector<unit> _units;

	// What the lines so far leave.
	tl::vector<text> _known;    // variables Lua set since the last passed line
	tl::vector<text> _aliases;  // every alias the file has made
	text _main;                 // zsh's `main` keymap; empty is not known
	bool _unset_seen = false;
	bool _ifs_seen = false;
	bool _alias_used = false;
	bool _alias_ends = false;    // the text of one may hold `return`
	bool _readonly_seen = false;
	bool _globs_values = false;  // globsubst is somewhere: `$x` may be a pattern
	bool _calm_broken = false;   // a word of `kCalm` is a function of the file's
	tl::vector<text> _unit_names;
	bool _unit_ran = false;     // the line judged did
	bool _tame_broken = false;  // a word of `kTame` is something else now
	bool _ran_code = false;  // a command that could do anything to a variable
	bool _prompt_seen = false;
	tl::vector<text> _plugins;  // oh-my-zsh's, as far as its line
	bool _loads_omz = false;
	std::size_t _omz_unit = 0;
	bool _abbr_loaded = false;  // by the line `_abbr_unit`
	bool _abbr_alone = false;   // which does nothing else
	std::size_t _abbr_unit = 0;
	text _abbr_file;            // zsh-abbr's, where the config names it
	bool _abbr_file_known = true;
	tl::vector<entry> _abbreviations;
	text _abbr_note;            // where they come from, or why there are none
	bool _rest = false;               // every line from here stays shell code
	bool _reads_differently = false;  // and lesh's own reading of it proves nothing
	const char* _rest_why = nullptr;

	tl::vector<chunk> _chunks;
	tl::vector<row> _rows;
	bool _main_written = false;   // and still zsh's `main`
	bool _main_declared = false;
};

// ---------------------------------------------------------------------------
// Files
// ---------------------------------------------------------------------------

[[nodiscard]] bool make_directories(const text& path, text& error) {
	for (std::size_t at = 1; at <= path.size(); ++at) {
		if (at != path.size() && path[at] != '/')
			continue;
		const text upto{path.substr(0, at)};
		if (::mkdir(upto.c_str(), 0700) != 0 && errno != EEXIST && errno != EISDIR &&
		    errno != EROFS) {
			error = failure(upto, errno);
			return false;
		}
	}
	return true;
}

// A new file only its owner can read. False with errno set.
[[nodiscard]] bool write_new(const text& path, std::string_view bytes) {
	const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
	if (fd < 0)
		return false;
	int failed = 0;
	while (!bytes.empty() && failed == 0) {
		const ssize_t wrote = ::write(fd, bytes.data(), bytes.size());
		if (wrote > 0)
			bytes.remove_prefix(static_cast<std::size_t>(wrote));
		else if (wrote == 0 || errno != EINTR)
			failed = wrote == 0 ? ENOSPC : errno;
	}
	if (::close(fd) != 0 && failed == 0)
		failed = errno;
	if (failed == 0)
		return true;
	(void)::unlink(path.c_str());
	errno = failed;
	return false;
}

// Whether a file of that family is there: `init.lua`, `init.zsh` or `init.1.zsh`.
[[nodiscard]] bool taken(std::string_view directory, std::string_view base) {
	const text stem = text{directory} + "/" + base;
	return exists(stem + ".lua") || exists(stem + ".zsh") || exists(stem + ".1.zsh");
}

} // namespace

bool convert_config(std::string_view source, std::string_view shown, std::string_view base,
                    std::string_view directory, std::string_view home, std::string_view config_home,
                    conversion& into, tl::small_string& error) {
	return converter{source, shown, base, directory, home, config_home, into}.run(error);
}

bool convert_config_file(const runtime::shell_state& shell, std::string_view file,
                         std::string_view directory, bool to_stdout, tl::small_string& out,
                         tl::small_string& report, tl::small_string& error) {
	std::string_view home;
	(void)shell.lookup("HOME", home);
	text path{file};
	if (file.empty()) {
		if (home.empty()) {
			error = "HOME is not set; name the file";
			return false;
		}
		path = home;
		path += "/.zshrc";
		report += "No file named, so this reads ~/.zshrc.\n";
	}
	// `~/x` for people and for init.lua, where the home directory may move.
	const auto short_form = [&](std::string_view full) {
		return !home.empty() && full.size() > home.size() && full.starts_with(home) &&
		               full[home.size()] == '/'
		           ? text{"~"} + full.substr(home.size())
		           : text{full};
	};
	text shown = short_form(path);
	for (std::size_t i = 0; i < shown.size(); ++i)
		if (static_cast<unsigned char>(shown[i]) < 0x20)
			shown[i] = '?';

	text where{directory};
	if (where.empty()) {
		error = "no HOME and no XDG_CONFIG_HOME; name a directory with -o";
		return false;
	}
	if (where[0] != '/') {
		char here[PATH_MAX];
		if (::getcwd(here, sizeof here) == nullptr) {
			error = failure(".", errno);
			return false;
		}
		where = text{here} + "/" + where;
	}
	while (where.size() > 1 && where.ends_with('/'))
		where.pop_back();

	text source;
	if (!read_file(path, source, error))
		return false;
	if (source.empty()) {
		report.append(shown).append(" is empty; nothing is written.\n");
		return true;
	}

	text base{"init"};
	for (int nth = 2; taken(where, base); ++nth) {
		base = "converted";
		if (nth > 2)
			base.append(".").append(tl::decimal{nth - 1});
	}
	// A config that moves HOME has moved it by the time the later files are read.
	const bool moves_home = has_word(source, "HOME=") ||
	                        (has_word(source, "unset") && has_word(source, "HOME"));
	const text named = moves_home ? where : short_form(where);
	conversion made;
	std::string_view config_home;
	(void)shell.lookup("XDG_CONFIG_HOME", config_home);
	if (!convert_config(source, shown, base, named, home, config_home, made, error)) {
		error = shown + ": " + error;
		return false;
	}
	report.append(shown).append(":\n").append(made.report);
	report.append(tl::decimal{made.converted}).append(" converted, ");
	report.append(tl::decimal{made.passed}).append(" passed through, ");
	report.append(tl::decimal{made.dropped}).append(" dropped.\n");
	if (to_stdout) {
		for (const conversion::file& one : made.files)
			out.append("==> ").append(one.name).append(" <==\n").append(one.text).append("\n");
		return true;
	}

	if (!make_directories(where, error))
		return false;
	for (std::size_t i = 0; i < made.files.size(); ++i) {
		const text target = where + "/" + made.files[i].name;
		if (write_new(target, made.files[i].text))
			continue;
		error = failure(target, errno);
		while (i-- != 0)
			(void)::unlink((where + "/" + made.files[i].name).c_str());
		return false;
	}
	const text main_file = where + "/" + made.files[0].name;
	report.append("Written to ").append(short_form(where)).append(":");
	for (const conversion::file& one : made.files)
		report.append(" ").append(one.name);
	report += ".\n";
	if (base == "init") {
		report += "A new lesh reads init.lua by itself.\n";
	} else {
		report += "Your init.lua is as it was: to use the conversion, put `dofile(";
		append_string(report, main_file);
		report += ")` in it, in place of the line that sources the old file.\n";
	}
	report += "Scripts and `lesh -c` do not read init.lua. The PATH and the exports they need go, as "
	          "shell code, into the file `env` in ~/.config/lesh.\n";
	return true;
}

} // namespace lesh::ui
