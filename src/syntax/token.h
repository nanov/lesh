#pragma once

#include <cstdint>

namespace lesh::syntax {

// What the lexer emits. See issue #9.
//
// POSIX distinguishes tokens that are operators from tokens that are words.
// Reserved words (`if`, `while`, ...) are deliberately absent: POSIX recognises
// them by grammatical position, not lexically, so `if` is a keyword in command
// position and an ordinary word as an argument. That decision belongs to the
// parser, which is why the lexer takes a mode rather than deciding for itself.
enum class token_kind : uint16_t {
	end,          // end of input
	newline,      // significant in the shell grammar, unlike other blanks
	word,         // anything that is not an operator
	io_number,    // a digit run immediately before < or >
	// `{name}` immediately before < or >: zsh's and bash's named descriptor,
	// which the shell allocates (10 or above) and stores in `name`.
	io_varname,
	// `((...))` where a command may begin, the arithmetic command of zsh, bash
	// and ksh (#347): one token over both pairs of parens. Only when the paren
	// matching the second `(` is followed at once by the one matching the
	// first, as for `$((`; anything else is a subshell inside a subshell, which
	// is how `((exit 2); exit)` stays what dash reads.
	arith_command,
	// A comment, from `#` to the end of the line. EMITTED, not skipped (#103):
	// a painter needs the span and a token is the lexer's only channel. The
	// parser records comments on the tree's side list and keeps them out of the
	// token array, so the grammar never sees one and no node's span moves.
	// Before the operators so is_operator() stays a range test.
	comment,
	// control operators
	pipe,         // |
	// `|&`: a pipe that takes standard error too, zsh's and bash's spelling
	// of `2>&1 |`. Lexed only where the lexer was told (allow_amp_redirects);
	// POSIX reads `|` then `&`. The parser gives the command before it a
	// `2>&1` of its own, a redirect node whose operator is this token.
	pipe_amp,
	and_if,       // &&
	or_if,        // ||
	semi,         // ;
	dsemi,        // ;;
	semi_and,     // ;& - POSIX.1-2024 case fallthrough, distinct from `;` `&`
	// `;|` - zsh's case terminator: go on TESTING the items after this one.
	// Lexed in every preset; outside zsh's grammar the parser refuses it, as
	// `;` then `|` with nothing before it is refused.
	semi_pipe,
	// `&`, and zsh's `&|` and `&!` (allow_zsh_operators): the same separator,
	// two bytes long, that also DISOWNS the job. One kind rather than two,
	// because every rule about `&` holds for them; the parser reads the last
	// byte to mark the async_list (kAsyncDisown).
	amp,
	lparen,       // (
	rparen,       // )
	// redirection operators
	less,         // <
	great,        // >
	dless,        // <<
	dgreat,       // >>
	dless_dash,   // <<-
	tless,        // <<< - a here-string (#352): zsh, bash and ksh
	less_and,     // <&
	great_and,    // >&
	less_great,   // <>
	clobber,      // >|
	// `&>` and `&>>`: standard output and standard error both, zsh's and
	// bash's. Lexed only where the lexer was told (allow_amp_redirects);
	// POSIX reads `&` then `>`.
	amp_great,
	amp_dgreat,
	// zsh's clobbering forms (#379), lexed only in zsh's grammar: `>>|` and
	// `>>!` append and create whatever noclobber says; `>&|`, `>&!`, `&>|` and
	// `&>!` are `&>` past noclobber, and `>>&|`, `&>>|` and their `!`
	// spellings are `&>>` so. (`>!` is `>|`, and `>>&` is `&>>`.)
	dgreat_clobber,
	amp_clobber,
	amp_dgreat_clobber,

	// --- word interior -------------------------------------------------------
	// Emitted only in lex_mode::word_interior. A word is not one rich token (see
	// issue #9): it is a run of flat segments, which is what keeps the token small
	// and the lexer allocation-free. The expander consumes these rather than
	// re-scanning the word itself, so shell quoting rules live in exactly one
	// place. Two scanners for one grammar is how zsh ended up maintaining a second
	// parser for its line editor.
	seg_literal,        // plain bytes, possibly containing backslash escapes
	seg_single_quoted,  // '...' - no expansion inside, ever
	// $'...' - ANSI-C quoting (POSIX.1-2024). Quoted like '...', but its escapes
	// are DECODED, and the decoded bytes are not in the source text. That is the
	// whole reason it is its own kind rather than a flag on seg_single_quoted: the
	// lexer only delimits it - a backslash escapes the closing quote, which is
	// already an extent `'...'` does not have - and the expander does the decoding
	// as it writes the field, where the bytes have somewhere to live (#75).
	seg_dollar_single_quoted,
	seg_double_quoted,  // "..." - expansion inside, but no field splitting
	seg_parameter,      // $name or ${...}
	seg_command_sub,    // $(...) or `...`
	seg_arithmetic,     // $((...)), $[...]
	seg_tilde,          // a leading ~ eligible for tilde expansion
	// `<(...)`, `>(...)` and zsh's `=(...)` (#400): a process substitution,
	// delimited as `$(...)` is and spanning its opener and its `)`. Emitted only
	// by a lexer told the word holds one (allow_process_subs).
	seg_process_sub,
};

// Errors are data, not failures. Lexing always produces a token; a malformed one
// says so and carries where. This is what lets the same lexer serve a parser that
// must not throw and a highlighter that runs on every keystroke over half-typed
// input.
//
// ORTHOGONAL to lexer::incomplete(). An error says the token is DEFECTIVE as it
// stands; incomplete says more input could still complete it. Both are true of
// `echo "x`, which an interactive shell continues and a script must reject.
// Neither is a stand-in for the other: a trailing backslash and an unterminated
// here-document are incomplete without being defective, and dash runs both.
enum class token_error : uint8_t {
	none,
	unterminated_single_quote,
	unterminated_double_quote,
	unterminated_backquote,
	// `$(`, `$((` and `${` with the input running out before the closing
	// delimiter. These were once reported as incomplete and NOT as errors, so
	// `lesh -c 'echo $('` printed nothing and reported success (#47), and
	// `lesh -c 'echo $((1'` reached an expander that strips `$((` and `))` from a
	// segment too short to have them and recursed until the stack ran out.
	unterminated_command_sub,
	unterminated_arithmetic,
	unterminated_parameter_expansion,
	unterminated_group,  // bash's `@(` and its kin under extglob, and a list's `[key`
	unexpected_byte,
	// Quoting and expansions nested deeper than the lexer's scan follows. Not
	// incomplete: closing more of them cannot help (#272).
	nested_too_deeply,
};

// What an unterminated construct is CALLED in a diagnostic, or nullptr when the
// error says nothing beyond "syntax error".
//
// Beside the enum rather than in the tree, because TWO layers name the same
// defects on the same constructs: the parser, over the tokens of a defective
// node, and the expander, over one segment of a word it is expanding. The second
// is not optional - `${x-$((1}` is well formed at the command level, because the
// word scan counts braces and the `}` closes the expansion, so the unterminated
// `$((` is only ever seen when the default is expanded (#48). Two copies of these
// phrases would drift, and the user cannot tell which layer caught it.
[[nodiscard]] constexpr const char* error_phrase(token_error error) noexcept {
	switch (error) {
		case token_error::unterminated_single_quote:
		case token_error::unterminated_double_quote:
			return "unterminated quoted string";
		case token_error::unterminated_backquote:
		case token_error::unterminated_command_sub:
			return "unterminated command substitution";
		case token_error::unterminated_arithmetic:
			return "unterminated arithmetic expansion";
		case token_error::unterminated_parameter_expansion:
			return "unterminated parameter expansion";
		case token_error::unterminated_group:
			return "unterminated pattern group";
		case token_error::nested_too_deeply:
			return "nested too deeply";
		case token_error::unexpected_byte:
		case token_error::none:
			break;
	}
	return nullptr;
}

// Hints the lexer can supply for free, because it already looked at every byte.
enum token_flags : uint8_t {
	flag_none = 0,
	// The word contains none of $ ` ~ \ ' " * ? and no `[` a `]` could close - so
	// expansion and quote removal are provably no-ops and the expander can hand
	// the bytes through untouched. `[` and `[[` are literal (#326).
	// Recording it here costs nothing and saves the expander a second scan of
	// every literal word, which is most of them.
	flag_literal = 1 << 0,
	// A blank separated this token from the previous one. The parser needs this to
	// distinguish `a b` from `ab` after the lexer has already split them.
	flag_preceded_by_blank = 1 << 1,
	// The parser ACCEPTED this word as a reserved word. Set by the parser, never by
	// the lexer, which cannot know: keyword-ness is positional, so `done` is a
	// keyword in `for i in 1; do :; done` and an argument in `echo done`, and the
	// bytes are the same either way (see reserved_of in parser.cpp). It sits here
	// rather than in token_kind because POSIX is explicit that these are WORDS and
	// not a token class - a kind would make `echo done` lex differently from
	// `echo x`, which is exactly the mistake the comment on token_kind warns off.
	//
	// A painter's channel for fish's `fish_color_keyword` (#105). Execution must
	// not read it: the flag says how the word was PARSED, and every consequence of
	// that is already in the tree's shape.
	flag_keyword = 1 << 2,
	// The word holds an unquoted `{` outside every expansion, so it MAY be a
	// brace expansion (#283). A hint and not a verdict: `{`, `{}` and `{a}` set
	// it too, and the expander decides. What it buys is that a word without one
	// costs a brace test of one bit, and a literal word keeps its fast path
	// unless it has one.
	flag_brace = 1 << 3,
	// The word holds an unquoted `}` the scan took as a plain byte. A hint
	// for zsh's grammar, which may split a closing `}` off a word inside a
	// brace group: a word without one is not looked at.
	flag_close_brace = 1 << 4,
	// A literal word holding a `[` nothing closes: an ordinary byte to POSIX,
	// and a bad pattern to zsh's badpattern unless it is the whole word.
	flag_open_bracket = 1 << 5,
	// A literal word holding a `#` or `^`, which extendedglob makes a pattern.
	flag_extended = 1 << 6,
	// The word holds an unquoted process substitution, `<(...)`, `>(...)` or
	// `=(...)` (#400). The lexer that splits the word into segments is told
	// so, and only then looks for one: `$(( a<(b) ))` and every word without
	// one read as they always did.
	flag_process_sub = 1 << 7,
};

// 16 bytes, trivially copyable, owns nothing. Offsets rather than pointers so a
// token stays valid across buffer growth and can be serialised or compared.
struct token {
	uint32_t offset = 0;        // start, as a byte offset into the source
	uint32_t length = 0;        // extent in bytes
	uint32_t error_offset = 0;  // where the problem is, when error != none
	token_kind kind = token_kind::end;
	token_error error = token_error::none;
	uint8_t flags = flag_none;

	[[nodiscard]] constexpr bool is_error() const { return error != token_error::none; }
	[[nodiscard]] constexpr bool is_operator() const { return kind >= token_kind::pipe; }
	[[nodiscard]] constexpr uint32_t end_offset() const { return offset + length; }
};

// What may stand before a redirection operator: `2` in `2>f`, `{fd}` in `{fd}>f`.
[[nodiscard]] constexpr bool is_io_prefix(token_kind k) noexcept {
	return k == token_kind::io_number || k == token_kind::io_varname;
}

static_assert(sizeof(token) == 16, "token must stay small: one is produced per input byte run");
static_assert(alignof(token) == 4);

} // namespace lesh::syntax
