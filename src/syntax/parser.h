#pragma once

#include "leshtl/arena.h"
#include "leshtl/heap.h"
#include "syntax/ast.h"
#include "syntax/lexer.h"

#include <string_view>

namespace lesh::syntax {

// Parses shell input into a tree. See issue #10.
//
// THE PARSER NEVER FAILS. Invalid input produces error nodes and the parse
// continues; incomplete input sets tree::incomplete(). There is no error return
// and nothing throws. That is not politeness - it is what makes the same parser
// usable by a line editor, which must parse input that is by definition
// half-typed, on every keystroke.
//
// Error recovery is built in rather than retrofitted. Retrofitting it is
// notoriously worse: Oils, whose front end is otherwise the most deliberate of
// any shell surveyed, runs its real parser for completion and catches the
// exception, then reads a side-channel to find out where it got to.
// Supplies alias definitions to the parser. POSIX alias substitution happens at
// READ time and is lexical, so it belongs to the parser rather than to any later
// stage - which is why this is a port rather than a lookup on shell state.
//
// Completion may pass nullptr: expanding aliases while drawing a suggestion is
// safe, but not doing it keeps the tree's spans pointing at what the user typed.
class alias_source {
public:
	virtual ~alias_source() = default;
	LESH_TL_CLASS_HEAP
	[[nodiscard]] virtual bool lookup_alias(std::string_view name,
	                                        std::string_view& value) const = 0;
	// zsh's global aliases (#347), substituted for a word in any position. The
	// parser asks has_global_aliases once per parse and looks a word up only
	// when it said yes, so a shell without one pays nothing per word.
	// zsh's `alias -s`: the whole text a command word becomes.
	[[nodiscard]] virtual bool lookup_suffix_alias(std::string_view, std::string_view&) const {
		return false;
	}
	// Text made for one parse, kept as long as an alias's body is. Null when the
	// source has nowhere to keep it.
	[[nodiscard]] virtual std::string_view keep_text(std::string_view) const { return {}; }
	[[nodiscard]] virtual bool has_global_aliases() const noexcept { return false; }
	[[nodiscard]] virtual bool lookup_global_alias(std::string_view,
	                                               std::string_view&) const {
		return false;
	}
	// The OPTIONS the grammar reads (#347), through the same port because this
	// is the shell's only channel into a parse. Asked once per parse; a parse
	// without a source (completion) reads neither.
	enum grammar_option : uint16_t {
		// zsh's rule that a sole unquoted `}` closes the brace group around it
		// wherever it stands, so `{ echo x }` needs no `;`: neither ignorebraces
		// nor ignoreclosebraces set.
		close_brace_ends_command = 1u << 0,
		// zsh's parenthesised group INSIDE a word, `*(N)` and `*~(.)#`: not
		// shglob. See lexer::allow_word_groups.
		groups_in_words = 1u << 1,
		// zsh's alternate loop forms (#344): `for x (a b)`, a brace group for a
		// loop's or an if's body, `repeat`, `foreach ... end`. Every preset but
		// sh's, which keeps POSIX's grammar unless a short form is asked for.
		zsh_loop_forms = 1u << 2,
		// zsh's shortloops: a loop's or an if's body may be one sublist.
		short_loops = 1u << 3,
		// shortrepeat, or shortloops: `repeat N command`.
		short_repeat = 1u << 4,
		// zsh's own grammar beyond its loop forms: `{ } always { }`, several
		// loop variables, `function a b`, `case x { }`, `;|`, a `;` standing
		// for a newline after `|`, `&&` and `||`. Every preset but sh's and
		// bash's, whose shells refuse each of these.
		zsh_grammar = 1u << 5,
		// `&>file` and `&>>file` (and `>&file` naming no descriptor) send
		// standard output and standard error both: zsh's and bash's.
		amp_redirects = 1u << 6,
		// Process substitution (#400): zsh's and bash's `<(cmd)` and `>(cmd)`,
		// and zsh's `=(cmd)`. See lexer::allow_process_subs.
		process_substitution = 1u << 7,
		equals_substitution = 1u << 8,
		// bash's extglob (#469): `@(...)`, `*(...)`, `+(...)`, `?(...)` and
		// `!(...)` are part of a word. See lexer::allow_ksh_groups.
		ksh_groups_in_words = 1u << 9,
		// `export a=(1 2)` and `readonly a=(1 2)`, which zsh and bash take as
		// they take `typeset a=(1 2)` and dash refuses.
		posix_declarations_take_lists = 1u << 10,
		// zsh's `disable -r`: reserved_word_disabled has an answer.
		words_disabled = 1u << 11,
		// `alias -s` was used: lookup_suffix_alias may have an answer.
		suffix_aliases = 1u << 12,
		// An alias was named like a reserved word or an operator, `{` or `&&`:
		// lookup_token_alias may have an answer.
		token_aliases = 1u << 13,
		// ignorebraces is off: in zsh's grammar a `}` at the end of a group's
		// word is a word of its own, also where ignoreclosebraces keeps it from
		// ending the command.
		brace_words = 1u << 14,
		// `a | time b` (#510): `time` times the rest of the pipeline there too.
		// zsh's; a stage of the sh, bash and ksh presets runs the program.
		timed_stages = 1u << 15,
	};
	// zsh's alias of a reserved word or an operator, not under posixaliases.
	// `anywhere`: only a global one will do.
	[[nodiscard]] virtual bool lookup_token_alias(std::string_view, std::string_view&,
	                                              bool /*anywhere*/) const {
		return false;
	}
	// zsh's cshjunkieloops: a loop's body may be a list up to `end`.
	[[nodiscard]] virtual bool loops_end_with_end() const noexcept { return false; }
	// zsh's aliasfuncdef: `f() { }` may define what the alias f stands for.
	[[nodiscard]] virtual bool aliases_name_functions() const noexcept { return true; }
	// Whether `value`, which a lookup answered, stands for its word only where the
	// word does not name a function being defined: an alias pack's (#519), which a
	// user's function of the name replaces.
	[[nodiscard]] virtual bool gives_way_to_function(std::string_view /*value*/) const noexcept {
		return false;
	}
	[[nodiscard]] virtual bool reserved_word_disabled(std::string_view) const noexcept {
		return false;
	}
	[[nodiscard]] virtual uint16_t grammar_options() const noexcept { return 0; }
};

// Input read a line at a time (#347): a script on a pipe, where what follows the
// command being read is that command's. A parse that runs out inside a command
// asks for the next line.
class source_feed {
public:
	// No text is longer, so a tree's other text begins here.
	static constexpr uint32_t kLargest = uint32_t{1} << 30;
	// One more line at the end of `source`, whose bytes stay where they are. False
	// at the end of the input.
	[[nodiscard]] virtual bool more(std::string_view& source) noexcept = 0;

protected:
	~source_feed() = default;
};

// Which stack the parse runs on, and so how deep it may nest (#271 B-2).
//
// EXECUTION is everything whose tree is run: `-c`, a script, `.`, `eval`, an
// accepted interactive line, a `$( )` body at run time. Those run on the main
// stack or the execution fiber, and a tree deeper than kMaxParseDepth is refused
// with "nested too deeply".
//
// REACTOR is the editor's parse of the buffer on every keystroke, on a reactor
// fiber a sixteenth of that size. Past kMaxReactorParseDepth it stops descending
// and marks the tree too_deep() rather than reporting anything: the user may be
// typing a line the shell will happily run, and Enter re-parses it with the
// execution limit.
enum class parse_context : uint8_t { execution, reactor };

tree parse(tl::buffer_pool& pool, std::string_view source,
           const alias_source* aliases = nullptr,
           parse_context context = parse_context::execution) noexcept;

// Parses ONE complete command out of `source`, starting at `position`, and moves
// `position` past what was read.
//
// A shell does not read its input all at once: POSIX substitutes an alias when
// the command containing it is READ, so `alias e=echo` on one line is in effect
// for the next line and not for the rest of its own. Parsing a whole script first
// made every such script wrong, which is the larger of the two reasons alias-p.tst
// scored 13/67 (#40; the other was that a token from an alias body could not be
// read back at all - see tree::add_text_region). dash reads the same unit,
// and so does `-c`: `dash -c 'alias e=echo<newline>e hi'` prints hi, while
// `dash -c 'alias e=echo; e hi'` reports `e: not found`.
//
// The unit is a complete command terminated by a NEWLINE of the input, not by
// `;`, and a newline inside a compound command or inside an alias body does not
// end one.
//
// `position` reaches `source.size()` when nothing executable is left, which is
// what ends the caller's loop. The whole source is passed every time so that
// spans stay offsets into the real input.
tree parse_next_command(tl::buffer_pool& pool, std::string_view source, size_t& position,
                        const alias_source* aliases = nullptr) noexcept;
// The same out of a `feed`, of which `source` is what was read so far.
tree parse_next_command(tl::buffer_pool& pool, std::string_view source, size_t& position,
                        const alias_source* aliases, source_feed& feed) noexcept;

// True for one of the shell's reserved words.
//
// Exported because `command -v if` must print `if`, and the RUNTIME has no other
// way to ask: a reserved word is recognised by POSITION here rather than by the
// lexer, so the table lives inside the parser. Asking through this rather than
// keeping a second list in the runtime is the whole point - two lists of the
// sixteen keywords would drift, which is exactly how `test` and `readonly` came
// to be classified with no implementation (#35).
[[nodiscard]] bool is_reserved_word(std::string_view text) noexcept;

} // namespace lesh::syntax
