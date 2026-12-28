#pragma once

#include "syntax/token.h"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace lesh::syntax {

// The lexer's context, supplied by the caller on every call.
//
// Shell lexing is not context-free and nobody has made it so: the same bytes
// tokenise differently in command position, inside a word, in a here-document
// delimiter, or in an arithmetic expression. Every shell surveyed for issue #14
// solves this the same way - dash's `checkkwd`, mksh's mode flags, zsh's mode
// globals, Oils' 24 lex modes - by letting the parser feed context back to the
// lexer. The difference here is that the channel is a parameter rather than
// mutable state, so the lexer stays a pure function of (source, position, mode).
enum class lex_mode : uint8_t {
	command,             // operators are operators, words are words
	word_interior,       // inside a word: quoting and expansion boundaries
	// Inside an ASSIGNMENT's value. Quoting reads exactly as in word_interior; the
	// one difference is that a tilde after an unquoted colon is eligible for tilde
	// expansion, which POSIX 2.6.1 confines to assignments so `PATH=~/bin:~/sbin`
	// works. A separate mode rather than a flag on the expander, because it is the
	// LEXER that decides where a tilde segment begins.
	assignment_interior,
	// Inside DOUBLE quotes. A single quote is an ordinary character there, and a
	// leading tilde is not special. Lexing the interior in word_interior mode
	// instead made `echo "it's"` print `it`, because `'s"` was taken for the start
	// of a single-quoted segment and its quotes were removed.
	double_quote_interior,
	// The BODY of an unquoted here-document. POSIX 2.7.4 makes it behave as if
	// double-quoted except that `"` is not special either, so BOTH quote
	// characters are ordinary bytes. Lexed as a word interior instead, a body
	// containing `it's` came out as `its` and `a"b` as `ab` - quote removal on text
	// that never had quotes (#42).
	here_doc_body,
	here_doc_delimiter,  // the word after << : quoting matters, expansion does not
	// Inside `[[ ... ]]` (#320, ADR-0017). Operators are operators where a token
	// BEGINS, as in `command` - `(`, `)`, `&&`, `||`, `<`, `>` are the
	// conditional's own grammar there - but a `(` met INSIDE a word opens a
	// group that runs to its matching `)`, and inside the group blanks, `|`, `<`
	// and `>` are bytes of the word: `^f(o+)$` and `a(b|c)` are one word each,
	// as zsh lexes them. No IO_NUMBER: `[[ 1<2 ]]` compares.
	conditional,
	// The same, for the operand AFTER a binary operator, where a `(` at the
	// start of the token opens a group too rather than a parenthesised
	// sub-expression: `[[ $x == (a|b) ]]`, `[[ $s =~ (a b) ]]`.
	conditional_operand,
	// The operand after `=~`: conditional_operand, and a lone `|` outside any
	// group is a byte of the word too. bash reads `[[ $x =~ a|b ]]` so; zsh
	// refuses it, so reading it changes nothing a zsh script means.
	conditional_regex,
	// Keep the conditional modes and case_pattern LAST: lex_word tests them as
	// one range.
	// A `case` pattern in zsh's grammar (groups_in_words): a word may begin
	// with `(` and carries its groups whole, blanks and `|` inside them
	// included, as conditional_operand does; outside a group `|` is always one
	// `|`, so `a||b)` is three patterns, the middle one empty.
	case_pattern,
};

// The first position at or after `at` that does not begin a line continuation.
//
// POSIX 2.2.1 removes `\<newline>` BEFORE the input is tokenised, so every
// lookahead has to look PAST one: `>\<newline>>` is the operator `>>`,
// `c\<newline>ase` is the reserved word `case`, and `$\<newline>{f}` is a
// parameter expansion. Treated as removal here rather than by rewriting the
// input, because the lexer owns no memory (#9) and a rewritten buffer would break
// every offset the line editor and `node_at` depend on. A TRAILING backslash is
// left alone: it is incomplete input, not a continuation yet.
//
// Free rather than a member because command_sub_interior below asks the same
// question of a segment the lexer has already produced, and a second copy of the
// rule is a second place for it to drift.
[[nodiscard]] constexpr uint32_t past_continuations(std::string_view source,
                                                    uint32_t at) noexcept {
	while (at + 1 < source.size() && source[at] == '\\' && source[at + 1] == '\n')
		at += 2;
	return at;
}

// A cursor over bytes it does not own and never modifies.
//
// Owning nothing is what lets the same lexer serve the parser and a highlighter
// that runs on every keystroke over a buffer the editor owns. Never modifying is
// what highlighting and completion need: a lexer that null-terminates the input
// in place as it consumes it, as the parser this one replaced did, rules both out.
//
// Restartable by construction: build one at any offset and lex from there.
class lexer;

// WHERE A SUBSCRIPT ENDS (#283): one past the `]` that matches the `[` at
// `open`, or `open` itself when `text` holds no such `]`.
//
// Brackets are COUNTED, so `f[g[1]]` closes at the last one, and a quoted run
// or a nested `$(...)`, `${...}` or backquote is stepped over whole by the same
// scan the word lexer uses - a `]` inside one closes nothing. The token stream
// does not change: the parser reads an assignment's head with this and the
// expander a parameter's subscript, both over text the lexer already delimited.
[[nodiscard]] uint32_t subscript_end(std::string_view text, uint32_t open,
                                     bool inside_double_quotes) noexcept;

class lexer {
	friend uint32_t subscript_end(std::string_view, uint32_t, bool) noexcept;

public:
	constexpr lexer(std::string_view source, uint32_t position = 0) noexcept
		: _source(source), _position(position) {}

	// Produces the next token. Never fails: a malformed construct yields a token
	// that says so and carries where.
	[[nodiscard]] token next(lex_mode mode = lex_mode::command) noexcept;

	// True when the last token ended because the input ran out mid-construct, as
	// opposed to being malformed. Deliberately separate from token::error: an
	// interactive shell answers "incomplete" with a continuation prompt and
	// "malformed" with a diagnostic, and it cannot tell them apart if they share
	// one channel. yash demonstrates the cost of conflating them - because its
	// parser pulls input and blocks, it can never report "need more".
	[[nodiscard]] constexpr bool incomplete() const noexcept { return _incomplete; }

	[[nodiscard]] constexpr uint32_t position() const noexcept { return _position; }

	// Resumes lexing at a different offset. The parser uses this to skip a
	// here-document body it has already collected: the lexer never reads input
	// itself, so somebody has to tell it where the body ended. That the lexer is
	// restartable at ANY offset (#9) is what makes this a one-liner rather than a
	// second input path.
	constexpr void seek(uint32_t position) noexcept { _position = position; }

	// zsh's parenthesised group INSIDE a command word (#347): `*(N)`,
	// `*~(.)#`, `a(b|c)`. With it on, a `(` met after a word has begun takes
	// the group to its matching `)` into the word, unless the word is an
	// assignment's head (`x=(a b)` is an array) or the group is empty (`f()`
	// is a definition). A group holding a blank, a quote or an operator is not
	// taken, so those still lex as before. Off, `(` always ends the word, as
	// POSIX and shglob have it. The parser turns it on from the shell's
	// grammar options; this lexer only delimits - nothing matches a group yet.
	constexpr void allow_word_groups(bool on) noexcept { _word_groups = on ? word_groups::on : word_groups::off; }
	// bash's extglob (#469): a `(` right after an unescaped `?`, `*`, `+`, `@`
	// or `!` of a command's word opens a group, and the word runs to its `)`,
	// blanks, quotes, expansions and nested groups included.
	constexpr void allow_ksh_groups(bool on) noexcept { _ksh_groups = on; }
	// zsh's and bash's `&>file` and `&>>file`: one operator rather than `&`
	// then `>`. Off in the sh preset, where dash reads a background job.
	// The same two shells' `|&`, a pipe of standard output and standard error.
	constexpr void allow_amp_redirects(bool on) noexcept { _amp_redirects = on; }
	// zsh's `&|` and `&!`: `&` that disowns. Off in sh and bash, where dash
	// reads `&` then `!` and bash refuses `&|`.
	constexpr void allow_zsh_operators(bool on) noexcept { _zsh_operators = on; }
	// zsh's and bash's process substitution, `<(cmd)` and `>(cmd)` (#400), and
	// zsh's `=(cmd)`: one word, taken whole, and flag_process_sub on it. Off in
	// the sh preset, where dash reads `<` then a `(` it refuses. In word
	// interior the same switch makes a seg_process_sub of one: the expander,
	// the parser and the painter turn it on for a word that carries the flag.
	constexpr void allow_process_subs(bool on, bool equals = false) noexcept {
		_process_subs = on;
		_equals_subs = on && equals;
	}
	// zsh's rule for a bare `{` inside an unquoted `${...}`: it nests, so
	// `${(%):-%F{red}x%f}` is one expansion. dash and bash close at the first
	// unquoted `}`, so there `${x#{}` trims a brace (#272 B-15); the sh and bash
	// presets turn this off.
	constexpr void nest_braces(bool on) noexcept { _flat_braces = !on; }
	// The word that begins with the `(` or `((` at the cursor, where the parser
	// knows a word belongs: `ls (a|b)*`. A zero-length token when it opens no
	// group.
	[[nodiscard]] token group_word() noexcept;
	[[nodiscard]] uint32_t group_end(uint32_t at) noexcept;
	[[nodiscard]] constexpr std::string_view source() const noexcept { return _source; }

	// The source may grow at its end (source_feed): then also a token the input
	// ran out in front of or inside is incomplete().
	constexpr void set_fed(bool on) noexcept { _fed = on; }
	// The same bytes and more after them.
	constexpr void extend(std::string_view source) noexcept {
		_source = source;
		_arith_unclosed = UINT32_MAX;
	}

	// The bytes a token spans. Borrowed from the source, never copied.
	[[nodiscard]] constexpr std::string_view text(const token& t) const noexcept {
		return _source.substr(t.offset, t.length);
	}

private:
	std::string_view _source;
	uint32_t _position = 0;
	// `leading` while group_word reads the word that begins with its group.
	enum class word_groups : uint8_t { off, on, leading };
	word_groups _word_groups = word_groups::off;
	bool _ksh_groups = false;
	bool _amp_redirects = false;
	bool _zsh_operators = false;
	bool _process_subs = false;
	bool _equals_subs = false;
	bool _flat_braces = false;
	// Process substitution's (#400), out of line, all four, so a lexer that was
	// not told pays one test. lex_word_segment's, and the `<(` it starts with.
	[[gnu::cold, gnu::noinline]] token lex_segment_with_process_subs(lex_mode mode) noexcept;
	// Where a process substitution starting at the byte lex_word stands on
	// ends, its opener in `opened_at`; zero for none.
	[[gnu::cold, gnu::noinline]] uint32_t word_process_sub_end(uint32_t start,
	                                                          uint32_t& opened_at,
	                                                          bool& closed) const noexcept;
	// The same for a segment starting at `start`; zero for none.
	[[gnu::cold, gnu::noinline]] uint32_t segment_process_sub_end(uint32_t start, lex_mode mode,
	                                                             bool& closed) const noexcept;
	// Where a literal run from `start` to `end` stops for a `<(` or `>(` in
	// it (#400): at the first, or `end` for none.
	[[gnu::cold, gnu::noinline]] uint32_t end_before_process_sub(uint32_t start,
	                                                            uint32_t end) const noexcept;
	mutable bool _incomplete = false;
	// The last scan gave up for DEPTH rather than running out of input. Set by
	// the const scan, read by whoever finishes the token, cleared by next(): the
	// token's error is then nested_too_deeply, and it is not incomplete (#272).
	mutable bool _too_deep = false;
	bool _fed = false;
	// The first `((` whose scan ran out of input (#347). Every `((` after it is
	// read as two parens without a scan: the line is unfinished either way, and
	// scanning each of 100,000 open parens to the end was quadratic.
	mutable uint32_t _arith_unclosed = UINT32_MAX;

	[[nodiscard]] constexpr bool at_end() const noexcept { return _position >= _source.size(); }
	[[nodiscard]] constexpr char peek(size_t ahead = 0) const noexcept {
		const size_t at = _position + ahead;
		return at < _source.size() ? _source[at] : '\0';
	}
	[[nodiscard]] constexpr char char_at(uint32_t at) const noexcept {
		return at < _source.size() ? _source[at] : '\0';
	}
	// This lexer's source, at `at`. See the free function above.
	[[nodiscard]] constexpr uint32_t past_continuations(uint32_t at) const noexcept {
		return syntax::past_continuations(_source, at);
	}

	// Advances past ONE quoted run or expansion beginning at `at`, returning the
	// position just after it - or `at` when nothing starts there.
	//
	// Four scans needed this and all four had the same defect: a loop looking for
	// one delimiter walked straight through a nested construct that could contain
	// it. `"outer $(echo "inner") end"` is ONE quoted string, `"`echo "x"`"` is one
	// too, and `${e=a"b"c}` ends at the brace AFTER the quotes rather than at
	// whichever `"` or `}` came first. Iterative, with an explicit stack of the
	// closers each open construct wants, because the nesting depth is the INPUT's
	// and recursion here would be a stack overflow waiting for a test case.
	// `inside_double_quotes` says whether a single quote at `at` is a QUOTE or an
	// ordinary byte. It is not derivable from the bytes: `"${x-'}"` prints one
	// single quote at status zero in dash, because inside double quotes the `${...}`
	// body inherits the context, while `"$(echo 'x')"` really does quote - a
	// substitution starts the shell language over.
	// `terminated`, when given, reports whether the construct actually closed - the
	// caller needs it to say `unterminated command substitution` rather than
	// guessing from the returned position.
	//
	// `as_command` reads a `$((` as `$(` around a subshell; see scan_dollar_paren,
	// which is the one caller that asks. `inner_close`, when given, receives where
	// the level a starting `$((`'s SECOND paren opened first closed.
	//
	// `kManyHereDocs` is the scan's own: it starts over with it at the 17th
	// here-document of a line, so that the usual scan owns no memory.
	template <bool kManyHereDocs = false>
	[[nodiscard]] uint32_t skip_quoted_or_expansion(
		uint32_t at, bool inside_double_quotes = false,
		bool* terminated = nullptr, bool as_command = false,
		uint32_t* inner_close = nullptr, bool bare_paren = false) const noexcept;
	// The end of a `((...))` arithmetic command at `at`, or 0 when the parens
	// there are not one (#347). See token_kind::arith_command.
	[[nodiscard]] uint32_t scan_arith_command(uint32_t at) const noexcept;
	// The end of zsh's numeric range `<N-M>` at `at` (either number may be
	// absent: `<->`), or 0 when there is none (#347). Read as part of a WORD in
	// a conditional's operand, where `<` would otherwise be an operator.
	[[nodiscard]] uint32_t scan_numeric_range(uint32_t at) const noexcept;
	[[nodiscard, gnu::noinline]] bool opens_ksh_group(uint32_t word_start) const noexcept;

	// A `$(` or `$((` at `at` (the `$`): where it ends, whether it closed, and
	// which of the two it turned out to be (#272 B-12).
	struct paren_extent {
		uint32_t end = 0;
		bool closed = false;
		bool arithmetic = false;
	};
	[[nodiscard]] paren_extent scan_dollar_paren(uint32_t at) const noexcept;
	// Advances past a `$'...'` beginning at `at`, returning the position just after
	// the closing quote - or the end of the input when it never closes, which
	// `terminated` reports.
	//
	// `at` must be the `$`. The caller has already established that a `'` follows
	// it and that a single quote is a QUOTE in this context; inside double quotes
	// and in a here-document body it is an ordinary byte, so there is no construct
	// there to step over at all.
	//
	// Its own helper because THREE scans need the same extent and none of them can
	// borrow the single-quote one: in `'...'` a backslash is an ordinary byte, so a
	// scan for the next `'` stops at the one in `\'`. The word scan would then end
	// `$'a\'b c'` at `b` and split the word; the brace counter would let a `}`
	// inside escape; the segment scan would emit a short token. One escape rule in
	// one place is what keeps those three agreeing.
	[[nodiscard]] uint32_t skip_dollar_single_quote(uint32_t at,
	                                                bool* terminated = nullptr) const noexcept;
	// True where a word could begin, which is where a `#` opens a comment.
	[[nodiscard]] bool starts_a_word(uint32_t p, uint32_t begin) const noexcept;
	[[nodiscard]] bool starts_a_glob_flag(uint32_t p) const noexcept;
	// True where a COMMAND could begin, which is where `case` and `esac` are
	// reserved words rather than ordinary ones. Narrower than starts_a_word: a
	// BLANK separates two words and does not end a command, so `echo case` is an
	// argument spelled `case` and not a clause the scan has to follow (#68).
	[[nodiscard]] bool starts_a_command(uint32_t p, uint32_t begin) const noexcept;
	// How deep the scan will follow nesting. 256 matches the expander's own
	// kMaxExpansionDepth, which is the layer that refuses well-formed input nested
	// deeper than that anyway. PAST it the construct is reported as NESTED TOO
	// DEEPLY rather than mis-scanned: an unmatched closer would otherwise leave the
	// scan somewhere arbitrary and produce a silently wrong word, and a diagnostic
	// at status 2 is the answer this project gives to input it will not follow.
	// It said "unterminated" until #272, which sent a reader looking for a paren
	// that was there all along.
	static constexpr int kMaxScanNesting = 256;

	// Blanks and line continuations only. Comments are TOKENS now (#103), so
	// they are lexed, not skipped.
	bool skip_blanks() noexcept;  // returns whether anything was skipped
	[[gnu::always_inline]] inline token lex_operator() noexcept;
	[[gnu::always_inline]] inline token lex_word(lex_mode mode) noexcept;
	// Steps over `$[1 + 2]`, one word where process substitution is one: in dash
	// the blank ends it.
	bool skip_square_arithmetic() noexcept;
	// Inlined into its two callers: next(), where every word pays for it, and the
	// cold lex_segment_with_process_subs (#400).
	[[gnu::always_inline]] token lex_word_segment(lex_mode mode) noexcept;
};

// Does `line` equal the here-document delimiter spelled `raw`, once quote removal
// is applied to `raw`?
//
// POSIX applies quote removal to the delimiter word, so `<<\END`, `<<'END'`,
// `<<"END"` and `<<E'ND'` all end the body at a line reading `END`. Only the fully
// quoted forms were handled before, which meant `<<\END` - the spelling the yash
// conformance suite uses in every one of its ~1,700 here-documents - never matched
// its terminator, so the rest of the file silently became the body. Twenty signal
// files scored zero for that reason alone.
//
// This compares rather than unquoting into a buffer, because neither caller has
// any business allocating for a comparison it makes once per line.
//
// It lives HERE, beside the lexer, because TWO layers ask it and a second copy
// would drift. The parser asks to collect a body it will execute (#21); the
// SCAN asks to step over one while it looks for a command substitution's closing
// paren (#68). The two must agree on where a body ends or the parser would be
// handed text the scan already ruled out.
[[nodiscard]] bool here_doc_delimiter_matches(std::string_view raw,
                                              std::string_view line) noexcept;

// True when a here-document delimiter carries quoting that suppresses expansion
// in the body. A line continuation is not quoting, which flag_literal cannot say.
[[nodiscard]] bool here_doc_delimiter_is_quoted(std::string_view raw) noexcept;

// Where a here-document body that starts at `from` ends.
struct here_doc_extent {
	uint32_t body_end = 0;     // one past the body's last byte
	uint32_t resume = 0;       // one past the delimiter line, or the end of input
	bool terminated = false;   // a delimiter line was found
};

// Finds the body's end ONE LOGICAL LINE AT A TIME, for the reason
// here_doc_delimiter_matches lives here: the parser collecting a body and the
// scan stepping over one inside `$(...)` must agree on where it ends, so there
// is one answer. `joins_lines` is true for an EXPANDING body (an unquoted
// delimiter), where a backslash-newline joins two physical lines before the
// delimiter is compared (#272 B-16); a quoted delimiter makes the body literal
// and nothing joins.
[[nodiscard]] here_doc_extent find_here_doc_end(std::string_view source, uint32_t from,
                                                std::string_view delimiter, bool strip_tabs,
                                                bool joins_lines) noexcept;

// WHERE A COMMAND SUBSTITUTION'S INTERIOR IS, as real offsets into `source`.
//
// A `seg_command_sub` token spans the WHOLE construct - `$(ls -l)` including its
// delimiters - because segments are delimited and not interpreted (#9). The
// parser needs the inside of it to parse recursively (#104), and the inside is
// not at a fixed offset: the opener is two bytes for `$(`, three or more once a
// line continuation sits between the `$` and the `(`, and one for a backquote.
//
// Beside the lexer rather than in the parser, because this is the same escaping
// question the segment scan already answered and the answer must not exist twice.
// It is a free function over (source, token) for the reason the lexer itself is
// restartable at any offset: a caller holding a token and the bytes it came from
// can ask, without a parse.
//
// A process substitution's segment (#400) has one too: past its two-byte
// opener, `<(`, `>(` or `=(`.
//
// Returns false when there is no interior a SPAN can honestly describe - a
// backquoted body carrying a backslash, whose interior is text POSIX rewrites
// rather than a run of input bytes, and a token drawn from an alias body, which
// has no position in the input at all. `begin` and `end` are untouched then.
[[nodiscard]] bool command_sub_interior(std::string_view source, const token& segment,
                                        uint32_t& begin, uint32_t& end) noexcept;

// ONE STEP of `$'...'` decoding: what the bytes at `at` mean, and how many of
// them the step used.
//
// Returned rather than written, because the two callers have nowhere in common to
// write TO. The expander appends into the arena buffer it is already building the
// field in - which is the answer to where the decoded bytes live, since they are
// not in the source and the lexer owns no memory (#75) - while
// here_doc_delimiter_matches compares against a line and needs no buffer at all.
// A shared decoder that allocated would force a buffer on the comparison, and two
// copies of the escape table would drift the moment one grew an escape.
//
// At most SIX bytes out: `\u` and `\U` name a code point, written as UTF-8 the
// way bash and zsh write it - RFC 2279's, up to six bytes and 31 bits, so
// `\U7fffffff` has an encoding (#430). Every other step yields one or two, an
// UNRECOGNISED escape keeping both of its bytes: `\q` is `\q` as in bash, where
// zsh would give `q`. That is also what an incomplete `\x` does.
struct ansi_c_step {
	uint8_t bytes[6] = {0, 0, 0, 0, 0, 0};
	uint8_t count = 0;      // how many of `bytes` are output
	uint8_t consumed = 0;   // source bytes the step used; never 0, so a loop ends
	// The decoded byte is NUL, so the STRING ENDS HERE and `count` is 0, as in
	// bash. decode_zsh_escape keeps the NUL instead and says so here.
	bool truncates = false;
};

// `body` is the text BETWEEN the quotes, `at` an index into it. Never returns a
// zero `consumed`.
[[nodiscard]] ansi_c_step decode_ansi_c_escape(std::string_view body, size_t at) noexcept;

// The same as zsh reads it (#471): a NUL is a byte of the value (`count` is 1
// and `truncates` marks it), `\x`, `\u` and `\U` without a digit are a NUL,
// `\C-x` and `\M-x` are a control and a high-bit byte, and an escape it does not
// know loses its backslash. `\cX` stays bash's and POSIX's.
[[nodiscard]] ansi_c_step decode_zsh_escape(std::string_view body, size_t at) noexcept;

// True for bytes that end an unquoted word in command position. Not a NUL: it is
// a byte of the word, as in zsh; bash and dash drop it before a script gets here.
[[nodiscard, gnu::always_inline]] constexpr bool is_word_terminator(char c) noexcept {
	switch (c) {
		case ' ': case '\t': case '\n':
		case '|': case '&': case ';': case '(': case ')': case '<': case '>':
			return true;
		default:
			return false;
	}
}

} // namespace lesh::syntax
