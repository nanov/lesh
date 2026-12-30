#pragma once

#include "leshtl/arena_array.h"
#include "syntax/token.h"

#include <algorithm>
#include <cstdint>
#include <string_view>
#include <utility>

namespace lesh::syntax {

// The parse tree. See issue #10.
//
// Nodes live in one contiguous array and refer to each other by index, not by
// pointer. Indices are half the size, survive reallocation, and keep the tree
// relocatable and comparable. Children of a node are contiguous in a second flat
// array, so iterating a command's words is a linear walk rather than a pointer
// chase. This is the shape Zig's AST and rust-analyzer converged on, and it is
// what the data-oriented constraint in the scope spec actually asks for.
//
// Every node carries the token range it spans, and the tree keeps its tokens.
// That is not bookkeeping: zsh needs 3,093 lines of zle_tricky.c specifically
// because `struct eprog` carries no source offsets, so it cannot map its tree
// back to what the user typed - it regenerates canonical source in text.c and
// punts highlighting to userland. fish avoids a second parser entirely because
// its tree carries ranges. Spans are the difference between those two outcomes.

using node_index = uint32_t;
inline constexpr node_index no_node = 0xFFFFFFFFu;

enum class node_kind : uint16_t {
	error,           // a construct the parser could not make sense of
	program,         // the whole input: a sequence of and_or lists
	and_or,          // pipelines joined by && and ||
	pipeline,        // commands joined by |
	simple_command,  // a command name with arguments, assignments, redirections
	word,            // one word of a command; `aux` is its word_role
	assignment,      // NAME=value preceding a command
	redirect,        // an operator with its target

	// --- compound commands (#19) ---------------------------------------------
	// A sequence of and_or lists. The body of every construct below, and what
	// `program` itself is - so the same walker handles all of them.
	compound_list,
	// children: [cond, body, cond, body, ..., else_body?]
	// `aux` holds the number of (cond, body) pairs, so the optional trailing else
	// is whatever remains. That beats a distinct node kind per elif depth.
	if_clause,
	while_loop,      // children: [cond, body]
	until_loop,      // children: [cond, body]
	// children: [word, word, ..., body]. `aux` is the token index of the loop
	// variable's name; the body is always the last child. Its top bits are
	// for_loop_flags: an `in` clause was written, zsh's several names follow
	// the first (`for k v in ...`), the loop is a `select`.
	for_loop,
	// children: [subject, case_item, case_item, ...]. `aux` says whether a
	// pattern may have zsh's numeric range, `<N-M>`: kCaseHasRange below.
	case_clause,
	// children: [pattern, pattern, ..., body]. `aux` packs the pattern count in
	// its low bits and, in the top bit, whether the item was closed by `;&`
	// rather than `;;` or `esac` - the same shape for_loop uses for its name
	// token and `in` flag. `;&` (POSIX.1-2024) runs the NEXT item's body
	// without testing its pattern, so the executor has to know which terminator
	// closed this item to decide whether to keep going. kCaseTestsOn marks zsh's
	// `;|`, which goes on TESTING the items after it.
	case_item,
	subshell,        // children: [compound_list] - runs in its own environment
	brace_group,     // children: [compound_list] - runs in this one
	// A here-document. `aux` packs the body's source range, recorded separately
	// from the node's token range because the body is not made of tokens - the
	// lexer never sees it. See here_doc_body below.
	here_doc,
	// `name() compound-command`. children: [body]. `aux` is the name's token.
	function_definition,
	// A list terminated by `&`: runs in the background and is not waited for.
	async_list,
	// `! pipeline`. children: [pipeline]. POSIX makes `!` part of the pipeline
	// grammar rather than an operator, so it is a reserved WORD recognised by
	// position - the same rule `if` and `}` follow. Its own node kind rather than a
	// flag on `pipeline`, because a negated single command is not wrapped in a
	// pipeline node at all.
	negation,
	// An assignment POSIX has no spelling for (#283): `f=(a b)`, `f+=(c)`,
	// `f+=x`, and the subscripted `f[i]=x`, `f[i]+=x`, `f[a,b]=(...)`. Its first
	// token is the HEAD word - `f=`, `f+=`, `f[i]=` for a list, where the text
	// ends at the `=`, and the whole `f+=x` or `f[i]=x` otherwise. `aux` is
	// extended_assignment_flags. With a list, the children are its words
	// (`word_role::ordinary`), in order.
	extended_assignment,

	// --- the conditional expression (#320, ADR-0017) --------------------------
	// `[[ expr ]]`. children: [expr], where expr is one of the five below; none
	// when the expression is missing, which is then the node's defect.
	conditional,
	// A unary test, or a lone operand (`[[ $x ]]` is `-n`). `aux` is a cond_op;
	// children: [operand], or none for zsh's `[[ -f ]]`, which is the runtime
	// error "unknown condition". The operator's token is the node's first.
	cond_unary,
	// `aux` is a cond_op; children: [left, right].
	cond_binary,
	cond_not,  // children: [expr]
	cond_and,  // children: [left, right]
	cond_or,   // children: [left, right]

	// --- arithmetic commands (#347) ---------------------------------------------
	// `(( expr ))`: one token, an arith_command, which is the node's first and
	// last. No children.
	arith_command,
	// `for (( init; test; step )) do-group`. Its first token is `for` and the
	// arith_command token is the one after it; children: [body].
	for_arith,
	// zsh's `repeat word body` (#344). Its first token is `repeat`; children:
	// [word, body]. The word is expanded and evaluated as arithmetic.
	repeat_loop,
	// zsh's `{ try-list } always { always-list }`. children: [try, always], each
	// a brace_group. The always list runs however the try list ended - an
	// error, `return`, `break`, `exit` - with TRY_BLOCK_ERROR saying whether it
	// was an error, and then that ending goes on.
	try_always,

	// --- zsh's and bash's job keywords ----------------------------------------
	// `time pipeline`, or a bare `time`. Its first token is `time`; children:
	// [pipeline], or none. `aux` is kTimePosix when bash's `-p` was written.
	timed_pipeline,
	// zsh's `coproc pipeline` and bash's `coproc [NAME] command`. Its first
	// token is `coproc`; children: [command]. `aux` is the NAME's token when
	// bash's name was written, kCoprocUnnamed otherwise.
	coproc,
};

// A timed_pipeline's `aux`: bash's `time -p`, the POSIX format.
inline constexpr uint32_t kTimePosix = 1u << 0;
// A coproc's `aux` when no NAME was written.
inline constexpr uint32_t kCoprocUnnamed = 0xFFFFFFFFu;
// An async_list's `aux`: zsh's `&|` or `&!` ended it, so the job is disowned.
inline constexpr uint32_t kAsyncDisown = 1u << 0;

// The top bits of a for_loop's `aux`; the token index is below them.
enum for_loop_flags : uint32_t {
	for_has_in = 1u << 31,
	for_several_names = 1u << 30,  // zsh's `for a b in ...`: names up to `in` or `(`
	for_select = 1u << 29,         // `select name in ...`
	for_name_mask = (1u << 29) - 1,
};

// A case_clause's aux: a pattern may have a `<N-M>` in its own text or through
// `$~x`; or only through an expansion's value, which globsubst reads as one.
inline constexpr uint32_t kCaseHasRange = 1;
inline constexpr uint32_t kCaseMayExpandToRange = 2;

// The top bits of a case_item's `aux`; the pattern count is below them.
inline constexpr uint32_t kCaseFallsThrough = 1u << 31;  // `;&`
inline constexpr uint32_t kCaseTestsOn = 1u << 30;       // `;|`
inline constexpr uint32_t kCasePatternMask = (1u << 30) - 1;

// A simple_command's `aux`: zsh's `noglob` precommand modifier stands before the
// command's name, first or behind `-`, `builtin`, `exec` or another `noglob`.
// Decided by the parser, as zsh's does. Above the bit, how many words there are
// up to the last `noglob`.
inline constexpr uint32_t kSimpleNoglob = 1u << 0;
inline constexpr uint32_t kSimpleNoglobShift = 1;
// Alone in the `aux`: a declaration written as one, `typeset x=$(cmd) 2>f`, with a
// redirection, which zsh applies before it expands the first assignment (#471).
inline constexpr uint32_t kSimpleRedirectsFirst = 1u << 31;

// A function_definition's `aux` is its name's token; this bit says zsh's
// several names follow it (`function a b { }`, `a b () { }`).
inline constexpr uint32_t kFunctionSeveralNames = 1u << 31;
// zsh's anonymous function, `() { body } args` or `function { body } args`:
// defined and called at once, named `(anon)`. Its children are the body and,
// when words or redirections follow it, a simple_command holding them.
inline constexpr uint32_t kFunctionAnonymous = 1u << 30;
// zsh's `function -T name { }` and `function -T { }`: defined traced, as
// `functions -T name` would leave it.
inline constexpr uint32_t kFunctionTraced = 1u << 29;
inline constexpr uint32_t kFunctionNameMask = kFunctionTraced - 1;

// The aux of a conditional that did not parse: the token where a condition was
// expected, or the one the parser stopped at, or nothing.
inline constexpr uint32_t cond_stopped_at = 1u << 31;
inline constexpr uint32_t cond_after_whole = 1u << 30;  // a word after a whole condition

// What a conditional's test is (#320). Resolved by the parser from the
// operator's text, so the executor switches on a number and never compares a
// string. Unary first, binary from str_eq.
enum class cond_op : uint32_t {
	// `-X` zsh does not know, or a two-byte `-X` standing alone: zsh parses both
	// and refuses at run time, `unknown condition: -X`, status 2.
	unknown,
	nonempty,     // -n, and a lone operand
	empty,        // -z
	exists,       // -e -a
	regular,      // -f
	directory,    // -d
	readable,     // -r
	writable,     // -w
	executable,   // -x
	non_empty_file,  // -s
	symlink,      // -h -L
	block,        // -b
	character,    // -c
	fifo,         // -p
	socket,       // -S
	setgid,       // -g
	setuid,       // -u
	sticky,       // -k
	owned,        // -O
	group_owned,  // -G
	modified,     // -N: accessed no later than modified
	terminal,     // -t
	option,       // -o
	variable,     // -v
	// binary
	str_eq,       // = ==   the right side is a pattern
	str_ne,       // !=     ditto
	str_lt,       // <
	str_gt,       // >
	regex,        // =~
	int_eq, int_ne, int_lt, int_le, int_gt, int_ge,
	newer,        // -nt
	older,        // -ot
	same_file,    // -ef
};

// What an extended_assignment says beyond its head's text.
enum extended_assignment_flags : uint32_t {
	extended_append = 1u << 0,     // `+=`
	extended_list = 1u << 1,       // `=( ... )`: the children are the list's words
	extended_subscript = 1u << 2,  // the head names an element: `f[i]=`
	// An OPERAND of `typeset`, `local`, `declare` or `integer` (#285): `local
	// f=(a b)`, `typeset f[2]=x`. Read after the command name, as zsh reads
	// them, and handed to the builtin rather than assigned before it runs.
	extended_operand = 1u << 3,
	// A word of the list opens with `[`, so it may be zsh's `[key]=value`: the
	// executor looks closer only then, and a list without one pays a bit test.
	extended_bracket = 1u << 4,
};

// POSIX's two declaration builtins, whose operands may be array assignments
// where alias_source::posix_declarations_take_lists says so.
[[nodiscard, gnu::always_inline]] constexpr bool posix_declaration(std::string_view word) noexcept {
	switch (word.size()) {
		case 6: return word == "export";
		case 8: return word == "readonly";
		default: return false;
	}
}

// Whether a command word, as written, names a declaration builtin whose
// operands may be array assignments (#285). zsh parses these as reserved words; lesh reads the literal name, so `v=local; $v f=(a)` is a syntax error.
// By length first: every simple command's first word asks.
[[nodiscard, gnu::always_inline]] constexpr bool declares_arrays(std::string_view word) noexcept {
	switch (word.size()) {
		case 5: return word == "local" || word == "float";
		case 7: return word == "typeset" || word == "declare" || word == "integer" || word == "private";
		default: return false;
	}
}

// What the GRAMMAR makes of a word, which decides how the expander treats it.
//
// A `case` pattern is a pattern and one value: quoting inside it becomes a
// backslash escape rather than nothing - the matcher's only channel for "this
// asterisk is data" - and it is neither field-split nor pathname-expanded, so a
// pattern that expands to nothing is an EMPTY pattern rather than no pattern at
// all. Nothing about the word itself says so: `*)` and the `*` in `echo *` are
// the same token and the same node, and only the position the parser read them
// in tells them apart.
//
// It therefore travels on the node, the way `for_loop` carries whether an `in`
// clause was written, rather than as an argument every caller of expand_word has
// to remember. Marking it at the one place that can know it beats spreading the
// knowledge over the callers, and there is no way to expand a case pattern as
// though it were a command argument by forgetting a flag.
enum class word_role : uint32_t {
	// A command argument, an assignment's left half, a `for` list word: split,
	// globbed, and quote-removed.
	ordinary = 0,
	// One of a `case` item's patterns.
	pattern = 1,
	// The word a `case` matches AGAINST. Quote-removed like an ordinary word - it
	// is text, not a pattern - but one value rather than a field list, because
	// POSIX subjects it to the expansions and not to field splitting, and there is
	// nowhere for a second field to go. `IFS=:; case a:b in 'a:b')` matched
	// nothing, having compared the pattern against `a` alone.
	case_subject = 2,
	// The word that NAMES the command. Expanded exactly as an ordinary word -
	// field splitting applies, so `$cmd` carrying arguments still works - which
	// is why the expander must never branch on it. Recorded because the
	// highlighter and the completer both need to know which word resolves
	// against $PATH, and #95's probe showed a client re-deriving "first
	// ordinary word" gets the alias case wrong.
	command_name = 3,
	// A redirection's target. POSIX 2.7 expands it but never field-splits it.
	// The executor does not read this node - it expands the token's text through
	// value_context::redirection_operand as before - the node exists so the
	// target has a span for a painter and a place for completion to stand (#95).
	redirect_target = 4,
	// An operand of `[[ ... ]]` (#320): one value, quote-removed, never split or
	// globbed - the case subject's treatment.
	cond_operand = 5,
	// The right side of `==`, `=` and `!=`: a case pattern's treatment, except
	// that without `globsubst` an expansion's value is text, as in zsh
	// (ADR-0017).
	cond_pattern = 6,
	// The right side of `=~`: one value for regcomp. Without
	// `rematchquoteliteral` quotes are only removed, as in zsh; with it a
	// quoted byte is a literal one, as in bash (ADR-0018).
	cond_regex = 7,
};

enum class parse_error : uint8_t {
	none,
	unexpected_operator,   // an operator where a word was required
	// Something the grammar requires after a keyword or an operator, and the parse
	// found nothing there: `echo >` with no target, `for ; do` with no name,
	// `while; do` with an empty condition. Carried by an ERROR node when the
	// redirection is the whole of what went wrong, and by the COMPOUND NODE itself
	// when a construct is missing its operand - see missing_operand_phrase (#58).
	missing_operand,
	unterminated_word,     // the lexer reported the word incomplete
	// A compound command the grammar requires a keyword or a closing token to
	// finish, and the parse never found one: `{ echo x` with no `}`, `if true`
	// with no `then`. Carried by the COMPOUND node, the way unterminated_word is
	// carried by the word - a construct with a piece missing is still that
	// construct, which is what the line editor wants to highlight (#49).
	missing_terminator,
	// The input nests compound commands deeper than kMaxParseDepth. Not
	// incomplete - closing every construct would leave it just as deep - and
	// carried by an ERROR node standing where the next level would have begun
	// (#271 B-2).
	nested_too_deeply,
	// `f() { }` where f is an alias, without zsh's aliasfuncdef (#347). Carried
	// by an ERROR node whose `aux` is the token the alias left.
	function_of_alias,
	// dash's: `a-b() { }`, where the name could not be a variable's.
	bad_function_name,
};

// What a compound command with a piece missing is CALLED in a diagnostic. The
// node's kind is the whole answer.
//
// Which keyword was wanted is deliberately NOT recorded: `aux` is already spoken
// for on three of these kinds, and one parse_error value per keyword would have
// been nine mechanisms where #49 asked for one. dash names the keyword
// (`expecting "fi"`); this names the construct, which is the same information one
// word less precisely, and nothing in either test suite compares the text.
[[nodiscard]] constexpr const char* unterminated_phrase(node_kind kind) noexcept {
	switch (kind) {
		case node_kind::if_clause:   return "unterminated if command";
		case node_kind::while_loop:  return "unterminated while loop";
		case node_kind::until_loop:  return "unterminated until loop";
		case node_kind::for_loop:
		case node_kind::for_arith:   return "unterminated for loop";
		case node_kind::repeat_loop: return "unterminated repeat loop";
		case node_kind::try_always:  return "unterminated always block";
		case node_kind::case_clause: return "unterminated case command";
		case node_kind::case_item:   return "unterminated case pattern list";
		case node_kind::subshell:    return "unterminated subshell";
		case node_kind::brace_group: return "unterminated brace group";
		case node_kind::extended_assignment: return "unterminated array assignment";
		case node_kind::conditional: return "unterminated conditional expression";
		default:                     return nullptr;
	}
}

// The same, for a compound command whose OPERAND is missing rather than its
// terminator: `while; do echo x; done` closed the condition with nothing in it,
// `for ; do` named no variable, `{ }` holds no command. POSIX makes a
// `compound_list` at least one `and_or`, so an empty one is a syntax error
// wherever the grammar requires one - which is every position below and NOT a
// `case` item or the program itself, where an empty list is legitimate.
//
// Which POSITION was empty is not recorded, for #49's reason: `aux` is spoken for
// on three of these kinds and one parse_error value per position would have been
// ten mechanisms where one does. The phrase names both places worth looking
// instead, which is one word less precise than dash's `";" unexpected` and, as
// #47 established, compared by nothing.
[[nodiscard]] constexpr const char* missing_operand_phrase(node_kind kind) noexcept {
	switch (kind) {
		case node_kind::if_clause:   return "if command with an empty condition or body";
		case node_kind::while_loop:  return "while loop with an empty condition or body";
		case node_kind::until_loop:  return "until loop with an empty condition or body";
		case node_kind::for_loop:    return "for loop with no variable name or an empty body";
		case node_kind::for_arith:   return "for loop with an empty body";
		case node_kind::repeat_loop: return "repeat loop with no count or an empty body";
		case node_kind::subshell:    return "empty subshell";
		case node_kind::brace_group: return "empty brace group";
		// `case; echo x` and `case a in ) ...` (#272): the subject and a pattern
		// are the two operands a case clause cannot do without.
		case node_kind::case_clause: return "case command with no word";
		case node_kind::case_item:   return "case item with no pattern";
		// zsh's words for every malformed `[[`: an empty one, an operator with
		// no operand, two operands with no operator between them (#320).
		case node_kind::conditional:
		case node_kind::cond_unary:
		case node_kind::cond_binary:
		case node_kind::cond_not:
		case node_kind::cond_and:
		case node_kind::cond_or:     return "condition expected";
		default:                     return nullptr;
	}
}

// 20 bytes. Children are (start, count) into the tree's child-index array, so a
// node's children are contiguous and iterating them is sequential.
struct node {
	node_kind kind = node_kind::error;
	parse_error error = parse_error::none;
	// node_flags: what the tree knows about the node once its children are in,
	// set by tree::add_node.
	uint8_t flags = 0;
	uint32_t first_token = 0;      // inclusive
	uint32_t last_token = 0;       // inclusive
	uint32_t children_start = 0;   // index into the tree's child array
	uint32_t children_count = 0;
	// Kind-specific slot: for and_or, the index of the joining && or || token;
	// for redirect, the file descriptor. Zig's AST calls the same idea `data`.
	// One slot beats one node kind per variant, and beats deriving the operator
	// by re-scanning the tokens between two children.
	uint32_t aux = 0;

	[[nodiscard]] constexpr bool is_error() const noexcept { return kind == node_kind::error; }
};

static_assert(sizeof(node) == 24, "nodes are the bulk of the tree; the size is a cache property");

// Which commands record their status in $pipestatus as a pipeline of one
// (#421), decided as the tree is built so the executor tests one bit.
//
// zsh's parser (par_simple, par_cmd) marks a command complex when it has a
// word or a redirection, assigns an array, is a subshell, `time`, `select`, `!`
// or a pipeline, or holds such a command; what is left runs through
// execsimple(), which leaves pipestats alone. records_zsh is that "complex",
// on every node, so a parent reads it off its children. bash records every
// simple command, `(( ))`, `[[ ]]` and `( )` - and a brace group that only
// carries the redirections written after one of those - and no other compound
// command. A pipeline, `!` and `time` record for themselves.
enum node_flags : uint8_t {
	records_zsh = 1u << 0,
	records_bash = 1u << 1,
	// A brace group with redirections of its own, written or attached.
	redirected = 1u << 2,
};

// A redirect's (or a here-document body's) descriptor when it is `{name}`:
// the shell picks one and stores it in `name`, the node's first token.
inline constexpr uint32_t kVariableFd = 0xFFFFFFFEu;

// Where a here-document's body lives in the source, and how to treat it.
//
// The lexer emits only the operator and the delimiter; the BODY is collected by
// the parser and recorded as a plain source range. That is what keeps the lexer
// pure: zsh's lexer performs I/O to read here-doc bodies and mksh's runs the
// expander on the delimiter, while Oils keeps bodies as re-parseable lines behind
// a reader. This is the Oils shape, minus the reader, because the parser already
// has the whole buffer.
struct here_doc_body {
	uint32_t offset = 0;
	uint32_t length = 0;
	bool expand = true;   // false when the delimiter was quoted: <<'EOF'
	bool strip_tabs = false;  // <<- strips leading tabs from every line
	// Which fd the body is fed to. `3<<END` is legal and means fd 3, not stdin;
	// the fd lives here rather than in the node's `aux` because `aux` already
	// holds the index of this record.
	uint32_t fd = 0;
};

// Byte range in the source. Derived from the token range rather than stored, so
// there is exactly one representation and it cannot drift.
struct span {
	uint32_t offset = 0;
	uint32_t length = 0;
	[[nodiscard]] constexpr uint32_t end() const noexcept { return offset + length; }
	[[nodiscard]] constexpr bool contains(uint32_t at) const noexcept {
		return at >= offset && at < offset + length;
	}
};

// ONE COMMAND SUBSTITUTION'S INTERIOR, PARSED. See issue #104.
//
// `$(ls -l foo | grep bar)` reaches the tree as one opaque segment of one word
// token, so a painter walking the tree sees a blob where a pipeline was typed.
// The interior is parsed recursively and recorded HERE, beside the tree, rather
// than as a child of the word node - the here-document and comment shape (#103),
// chosen for the same reason and one more:
//
//   - Node children are contiguous runs, and a word node has none today. Giving
//     it some would put a subtree where every existing walker expects a leaf.
//   - The EXECUTOR must be able to keep ignoring this entirely. It re-parses
//     interiors through the expander at expansion time and C-5's one-grammar
//     migration is not this ticket, so the subtree has to be additive in the
//     strict sense: nothing the executor reads may move. A side table cannot move
//     anything, because nothing the executor reads points at it.
//   - The word node's `aux` already holds its word_role, which the expander
//     reads. There is no second slot, and overloading the first one is how a role
//     comes to mean two things.
//
// The nodes themselves live in this tree's OWN node array - one arena, one tree,
// one set of spans, all of them real input offsets - with `root` naming where the
// interior's parse begins. They are added only after the top-level parse is
// finished, which is what makes `node_begin` a watermark: see seal_top_level().
struct sub_parse {
	// The word token the segment was found in. A word may hold more than one
	// substitution - `echo $(a)$(b)` - so this is not a key, and a painter that
	// wants a word's interiors scans for every record naming its token.
	uint32_t word_token = 0;
	// The text BETWEEN the delimiters, at its true offset in the input. Never in
	// an alias body and never a rewritten string: see command_sub_interior.
	span interior;
	node_index root = no_node;
	// How many substitutions enclose this one. 0 for one written in the input.
	uint32_t depth = 0;
	// The half-open run of nodes this interior's parse produced. Records are
	// filled in discovery order and a nested interior is parsed after the one
	// containing it finishes, so these runs never overlap - which is what lets a
	// painter walk one interior's nodes linearly instead of recursing.
	uint32_t node_begin = 0;
	uint32_t node_end = 0;
};

// How deeply the parser follows `$(...)` inside `$(...)`. Mirrors the lexer's
// kMaxScanNesting and the expander's kMaxExpansionDepth, which are the layers
// that refuse well-formed input nested deeper than this anyway - a fourth number
// would be a fourth place for the three to disagree.
//
// The ceiling guards WORK, not stack: interiors are drained from a worklist, so
// depth costs no parser frames. It exists because the parser is on the keystroke
// path and each level re-reads the text of every level inside it.
inline constexpr uint32_t kMaxSubParseDepth = 256;

// How deeply compound commands may nest before an EXECUTION parse refuses with
// "nested too deeply" (#271 B-2; parse_context). The parser is recursive
// descent, so a level is stack: a `(` is six frames, and 10,000 of them killed
// `lesh -n` with SIGSEGV.
//
// SIZED FROM THE SMALLEST STACK AN EXECUTION PARSE RUNS ON, the 8 MB main
// stack (the execution fiber has 8 MB in release and 16 MB under ASan), and from
// the dearest production, `case`, under ASan - the build where frames are five
// times fatter. Measured on that stack (2026-12): `case` overflows at 1,336
// levels under ASan, `if` at 1,556, `{` at 1,599; every shape at ~7,900 in
// release. 1,000 levels of `case` peak at 6,100 KB of the 8,176 under ASan,
// just over a quarter free; ParserStack asserts a fifth, so frame layout may
// drift a little without the test calling it an overflow.
//
// ONE NUMBER FOR BOTH BUILDS, though release could take five times as many: a
// script must not parse in the shell the user runs and be refused by the one
// the corpus gates on. bash, dash and zsh take 20,000; no script a person wrote
// nests a thousand deep, and a generated one that does gets a diagnostic
// instead of a crash.
//
// The number is for a parse that starts near the top of a stack. One that starts
// deep in a script, from `eval` or `.`, also stops at the end of the stack
// (#485): see tree::out_of_stack. Running the tree asks the same question.
//
// A counter compare per command, and nothing else: see depth_guard.
inline constexpr uint32_t kMaxParseDepth = 1000;

// The same limit for a REACTOR parse - the editor's, on every keystroke, on a
// fiber::default_stack_size() stack: 512 KB in release and 1 MB under ASan.
// Measured per level (2026-12): ~1.1 KB in release and ~5.2 KB under ASan for
// a subshell, ~6.2 KB under ASan for `case`. 100 levels of `case` peak at 615 KB
// of that 1 MB including the fiber's own frames, and ParserStack asserts a
// quarter of it stays free. Past it the parse degrades rather than refuses: see
// parse_context.
inline constexpr uint32_t kMaxReactorParseDepth = 100;

// How many alias bodies a chain may cross. The parser's own substitution ceiling,
// so the chain below can never be truncated - `alias a=b; alias b=c; ...` stops
// being substituted before it stops being reportable.
inline constexpr uint32_t kMaxAliasChain = 16;

// WHERE A VIRTUAL OFFSET REALLY CAME FROM, and what it passed through. See
// issue #76 and add_text_region.
//
// A token lexed from an alias body has no position in the text the user typed -
// the body was never in the script. Reporting a defect at its virtual offset
// would name a line of a file that does not exist, so the rule is explicit: fall
// back to the INVOCATION SITE, the word the user can see and edit, and name the
// aliases crossed on the way out.
//
// A fixed array rather than a vector: this is built on the stack while a
// diagnostic is being printed, and a diagnostic that allocated would be the one
// thing guaranteed to run when the shell is already in trouble.
struct invocation_site {
	// A real offset into source(). Equal to the offset asked about whenever that
	// offset was already in the input, which is the overwhelmingly common case.
	uint32_t offset = 0;
	// The aliases crossed, OUTERMOST FIRST: `alias a=b; alias b=nosuchcmd` gives
	// {a, b}, which is the order a reader follows - a became b became the command
	// that failed.
	std::string_view chain[kMaxAliasChain];
	uint32_t depth = 0;
};

// A number no other tree in this process has had or will have (#332), for an
// identity that outlives an address: a tree on the stack dies, and the next one
// built in the same frame has the same `this`.
[[nodiscard]] uint64_t next_tree_serial() noexcept;

class tree {
public:
	// Text that is not the input, and where the user's own text asked for it. One
	// entry per alias substitution. See add_text_region and invocation_of.
	struct text_region {
		std::string_view text;
		std::string_view name;
		uint32_t invoked_at = 0;
		// The virtual offset of the region's first byte. Ascending across the
		// array, which is what lets region_of search rather than walk.
		uint32_t base = 0;
	};

	tree(tl::buffer_pool& pool, std::string_view source) noexcept
		: _source(source), _nodes(pool, 32), _children(pool, 64), _tokens(pool, 32),
		  _here_docs(pool, 4), _comments(pool, 4), _sub_parses(pool, 4), _regions(pool, 4),
		  _region_end(static_cast<uint32_t>(source.size())), _serial(next_tree_serial()) {}

	// EXACT capacities, for a tree whose size is known before it is built: a
	// function body copied out of the tree it was parsed in (#234, see
	// owned_subtree). No array grows, so none abandons a block in the arena, and
	// the two side tables a body never reads - comments and command-substitution
	// interiors, both painter-only - take nothing at all.
	struct capacities {
		uint32_t nodes = 0;
		uint32_t children = 0;
		uint32_t tokens = 0;
		uint32_t here_docs = 0;
		uint32_t regions = 0;
	};
	tree(tl::buffer_pool& pool, std::string_view source, const capacities& exact) noexcept
		: _source(source), _nodes(pool, exact.nodes), _children(pool, exact.children),
		  _tokens(pool, exact.tokens), _here_docs(pool, exact.here_docs), _comments(pool, 0),
		  _sub_parses(pool, 0), _regions(pool, exact.regions),
		  _region_end(static_cast<uint32_t>(source.size())), _serial(next_tree_serial()) {}

	// In the child that holds the rest of the command this tree's list is at
	// (#275): nothing after that command runs. The list has no more commands, and
	// the right side of a `&&` or `||` above it is the empty command, which
	// leaves `$?` alone.
	void end_at_running_command() noexcept {
		node& top = _nodes[_root];
		for (uint32_t i = 0; i < top.children_count; ++i)
			for (node_index at = _children[top.children_start + i];
			     _nodes[at].kind == node_kind::and_or; at = _children[_nodes[at].children_start])
				_children[_nodes[at].children_start + 1] = _root;
		top.kind = node_kind::simple_command;
		top.children_count = 0;
	}

	// --- construction ---------------------------------------------------------

	uint32_t add_token(const token& t) noexcept {
		if ((t.flags & flag_process_sub) != 0) [[unlikely]]
			_process_subs = true;
		return _tokens.push(t);
	}

	// Marks an already-recorded word as a reserved word the parser ACCEPTED (#105).
	//
	// The only mutation of a token after it is added, and deliberately the narrowest
	// one: it sets a bit nothing already in the tree reads, so no span, no index and
	// no node's meaning can move. The parser cannot set it as the token is added,
	// because at that moment it is only a word - `done` becomes a keyword when the
	// grammar accepts it there, one production later.
	void mark_keyword(uint32_t i) noexcept { _tokens[i].flags |= flag_keyword; }
	// Replaces the token at `i`, which the parser re-lexed in another mode
	// before any node referred to it (a zsh `case` pattern).
	void set_token(uint32_t i, const token& t) noexcept { _tokens[i] = t; }

	// The source grows while it is parsed (source_feed): the same bytes and more
	// after them. What is not the input starts above all it can become.
	void set_growing(uint32_t largest) noexcept { _region_end = largest; }
	void extend_source(std::string_view source) noexcept { _source = source; }
	void redraw_token(uint32_t i, const token& t) noexcept {
		_process_subs |= (t.flags & flag_process_sub) != 0;
		_tokens[i] = t;
	}

	// Registers text a token may point into that is NOT the input, and returns the
	// virtual offset of its first byte.
	//
	// An alias's replacement is RE-SCANNED as if it had been typed, so the tokens
	// it yields have no position in the input at all. Left pointing at their offset
	// within the alias body, they were read back as a slice of the input: with
	// `alias e=echo`, the four bytes of `echo` came out as the first four bytes of
	// the script and the shell looked for a command called `alia`. Alias
	// substitution could therefore never actually run a command (#40) - #27 built
	// the read-time machinery, but nothing that executed a substituted word.
	//
	// Regions give those tokens somewhere real to point. The input keeps
	// [0, source.size()), so every span into what the user typed is still its true
	// position - which is what the line editor's highlighting needs (#10) - and each
	// registered region takes the next len bytes above it.
	//
	// The views are the alias table's bytes, and the TABLE keeps them alive for
	// as long as the tree: a loop's body runs `alias a=...` or `unalias a` while
	// its own tokens still read `a`'s old body, so a redefinition retires the
	// body it replaces rather than rewriting or freeing it, and the shell frees
	// retired bodies only where no parsed tree is left (#359,
	// runtime::shell_state::alias_hold). A tree kept past that - a function's
	// body - copies them once, as it is stored (owned_subtree).
	//
	// `name` and `invoked_at` are what turn a region from a place to READ bytes
	// into a place a diagnostic can be reported FROM (#76). `invoked_at` is the
	// offset of the word this body replaced - itself possibly in an outer region,
	// which is exactly how a nested alias chain is walked - and `name` is the alias
	// that word named. Both are already in the substituting caller's hand, and
	// neither can be recovered afterwards: an alias body is just bytes, and two
	// aliases may share the same ones.
	uint32_t add_text_region(std::string_view text, std::string_view name,
	                         uint32_t invoked_at) noexcept {
		const uint32_t base = _region_end;
		_regions.push({text, name, invoked_at, base});
		_region_end += static_cast<uint32_t>(text.size());
		return base;
	}

	// Here-doc bodies are stored separately and referenced by index from a
	// here_doc node's `aux`, because a body is a source range rather than tokens.
	uint32_t add_here_doc(const here_doc_body& b) noexcept { return _here_docs.push(b); }

	// Comments are TRIVIA, held beside the tree the way here-doc bodies are: the
	// lexer emits them (#103), the parser records them here and excludes them
	// from the token array, so token indices and every node's span are unchanged
	// by a comment anywhere. A painter greys them from this list; the grammar
	// never sees them.
	uint32_t add_comment(const span& s) noexcept { return _comments.push(s); }
	[[nodiscard]] size_t comment_count() const noexcept { return _comments.size(); }
	[[nodiscard]] const span& comment_at(uint32_t i) const noexcept { return _comments[i]; }
	[[nodiscard]] const here_doc_body& here_doc_at(uint32_t i) const noexcept {
		return _here_docs[i];
	}
	// Through text_at, not _source: a here-document can be written entirely inside
	// an ALIAS body, so its bytes may live in a registered region above the input
	// rather than in the script (alias-p.tst:223). Reading _source directly also
	// made this noexcept function able to terminate the process - std::string_view
	// ::substr throws when the offset is past the end, which is exactly what an
	// alias-sourced body's offset is.
	[[nodiscard]] std::string_view here_doc_text(uint32_t i) const noexcept {
		const here_doc_body& b = _here_docs[i];
		return text_at(b.offset, b.length);
	}

	// A command substitution's interior, recorded beside the tree. See sub_parse.
	uint32_t add_sub_parse(const sub_parse& s) noexcept { return _sub_parses.push(s); }
	[[nodiscard]] size_t sub_parse_count() const noexcept { return _sub_parses.size(); }
	[[nodiscard]] const sub_parse& sub_parse_at(uint32_t i) const noexcept {
		return _sub_parses[i];
	}
	// Filled in once the interior has been parsed. The record is created when the
	// interior is FOUND, so the table stays in source order while the roots arrive
	// later.
	void set_sub_parse_result(uint32_t i, node_index root, uint32_t node_begin,
	                          uint32_t node_end) noexcept {
		_sub_parses[i].root = root;
		_sub_parses[i].node_begin = node_begin;
		_sub_parses[i].node_end = node_end;
	}

	// DRAWS THE LINE THE EXECUTOR IS ANSWERABLE FOR. Every node added after this
	// call belongs to a command substitution's interior (#104).
	//
	// This is what keeps a recursive interior parse invisible to execution. A
	// syntax error INSIDE `$(...)` is not a syntax error in the command containing
	// it: the executor re-parses the interior through the expander and reports it
	// at expansion time, at status 2, which is what #57 settled. Let those defects
	// into has_errors() and `lesh -c 'echo $(if true)'` stops running at all -
	// the tree the executor refuses would not be the tree it was given, which is
	// #47 read backwards.
	//
	// A watermark rather than a flag on the node, because a node is exactly 24
	// bytes and that is a cache property this tree is built around. It works
	// because interiors are parsed AFTER the top-level parse finishes, so every
	// node and every token the executor reads sits below the line.
	void seal_top_level() noexcept {
		_top_level_node_end = static_cast<uint32_t>(_nodes.size());
	}

	node_index add_node(node n) noexcept {
		n.flags = status_flags(n);
		return _nodes.push(n);
	}

	// node_flags for `n`, whose children are all in already (#421).
	[[nodiscard]] uint8_t status_flags(const node& n) const noexcept {
		const auto child = [&](uint32_t i) -> const node& {
			return _nodes[_children[n.children_start + i]];
		};
		// zsh's "complex" for a node made of commands: any of them is.
		const auto any_complex = [&](uint32_t from, uint32_t to) {
			for (uint32_t i = from; i < to; ++i)
				if ((child(i).flags & records_zsh) != 0)
					return true;
			return false;
		};
		switch (n.kind) {
			case node_kind::simple_command: {
				uint8_t flags = records_bash;
				for (uint32_t i = 0; i < n.children_count; ++i) {
					const node& c = child(i);
					if (c.kind == node_kind::assignment)
						continue;
					if (c.kind != node_kind::extended_assignment || (c.aux & extended_list) != 0)
						return flags | records_zsh;  // a word, a redirection, an array
				}
				return flags;
			}
			case node_kind::arith_command:
			case node_kind::conditional:
				return records_bash;
			case node_kind::subshell:
				return records_zsh | records_bash;
			case node_kind::function_definition:
				// `() { } args` runs the body now, with words.
				return (n.aux & kFunctionAnonymous) != 0 && n.children_count > 1 ? records_zsh : 0;
			case node_kind::for_loop:
				if ((n.aux & for_select) != 0)
					return records_zsh;
				return n.children_count != 0 && any_complex(n.children_count - 1, n.children_count)
				           ? records_zsh
				           : 0;
			case node_kind::for_arith:
				return n.children_count != 0 && any_complex(0, 1) ? records_zsh : 0;
			case node_kind::repeat_loop:
				return n.children_count >= 2 && any_complex(1, 2) ? records_zsh : 0;
			case node_kind::case_clause:
				// The subject and the patterns are words, which make nothing complex.
				for (uint32_t i = 1; i < n.children_count; ++i) {
					const node& item = child(i);
					const uint32_t patterns = item.aux & kCasePatternMask;
					if (item.children_count > patterns &&
					    (_nodes[_children[item.children_start + item.children_count - 1]].flags &
					     records_zsh) != 0)
						return records_zsh;
				}
				return 0;
			case node_kind::brace_group: {
				bool redirected = false;
				for (uint32_t i = 0; i < n.children_count; ++i) {
					const node_kind k = child(i).kind;
					if (k == node_kind::redirect || k == node_kind::here_doc)
						redirected = true;
				}
				if (!redirected)
					return any_complex(0, n.children_count) ? records_zsh : 0;
				const auto flags = static_cast<uint8_t>(records_zsh | syntax::redirected);
				// attach_trailing_redirects wraps `(( )) > f` in one: still that command.
				const node_kind wrapped = n.children_count != 0 ? child(0).kind : node_kind::error;
				const bool command = wrapped == node_kind::arith_command ||
				                     wrapped == node_kind::conditional ||
				                     wrapped == node_kind::subshell;
				return static_cast<uint8_t>(flags | (command ? records_bash : 0));
			}
			case node_kind::compound_list:
			case node_kind::and_or:
			case node_kind::if_clause:
			case node_kind::while_loop:
			case node_kind::until_loop:
			case node_kind::try_always:
				return any_complex(0, n.children_count) ? records_zsh : 0;
			default:
				// A word, a pipeline, `!`, `time`, a job: complex in zsh's eyes.
				return records_zsh;
		}
	}

	// Copies a completed run of children in and returns where it landed.
	//
	// Children cannot simply be appended as they are discovered: parsing is
	// recursive, so a child's own descendants would be appended between it and its
	// siblings and the run would not be contiguous. The caller accumulates on a
	// scratch stack and commits the finished run here.
	[[nodiscard]] uint32_t add_children(const node_index* first, uint32_t count) noexcept {
		const uint32_t start = static_cast<uint32_t>(_children.size());
		for (uint32_t i = 0; i < count; ++i)
			_children.push(first[i]);
		return start;
	}

	void set_root(node_index root) noexcept { _root = root; }

	// --- inspection -----------------------------------------------------------

	[[nodiscard]] node_index root() const noexcept { return _root; }
	[[nodiscard]] size_t node_count() const noexcept { return _nodes.size(); }
	[[nodiscard]] size_t token_count() const noexcept { return _tokens.size(); }
	[[nodiscard]] std::string_view source() const noexcept { return _source; }
	// Which tree this is, never zero. Kept by a move, so it names the tree and not
	// where it lives.
	[[nodiscard]] uint64_t serial() const noexcept { return _serial; }

	// Which line of the text it was written in source()'s first byte is on. 1 for
	// every tree the parser builds; a function body copied out of one starts at
	// the line its definition did (#234), so `$LINENO` inside it still counts the
	// script's lines rather than the body's.
	[[nodiscard]] uint32_t first_line() const noexcept {
		if (_outer != nullptr) [[unlikely]]
			resolve_outer();
		return _first_line;
	}
	void set_first_line(uint32_t line) noexcept { _first_line = line; }
	// Where the text came from, an index the shell gives meaning to; 0 for
	// nowhere.
	[[nodiscard]] uint32_t file() const noexcept { return _file; }
	void set_file(uint32_t file) noexcept { _file = file; }
	// A `$( )` body starts on the line of the command it is in: two stores
	// here, and the line is worked out the first time something asks. `outer`
	// must outlive this tree or that question.
	void set_outer(const tree* outer, uint32_t offset) noexcept {
		_outer = outer;
		_first_line = outer == nullptr ? 1 : offset;
	}

	[[nodiscard]] size_t region_count() const noexcept { return _regions.size(); }
	[[nodiscard]] const text_region& region_at(uint32_t i) const noexcept { return _regions[i]; }

	[[nodiscard]] const node& operator[](node_index i) const noexcept { return _nodes[i]; }
	[[nodiscard]] const token& token_at(uint32_t i) const noexcept { return _tokens[i]; }

	[[nodiscard]] node_index child_of(const node& parent, uint32_t nth) const noexcept {
		return _children[parent.children_start + nth];
	}

	// True when this unit holds NOTHING TO EXECUTE - blanks, a comment, a bare
	// newline. Two spellings reach it: no root at all, and a program node with no
	// children, which is what `# only a comment` parses to. They are one question
	// and asking only the first one got `eval '' '' ''` wrong, so they are answered
	// in one place rather than at each caller (#74).
	[[nodiscard]] bool holds_no_command() const noexcept {
		return _root == no_node || _nodes[_root].children_count == 0;
	}


	[[nodiscard]] span span_of(const node& n) const noexcept {
		if (_tokens.empty())
			return {};
		const token& first = _tokens[n.first_token];
		const token& last = _tokens[n.last_token];
		// A node can START in an alias body and END in the input - that is exactly
		// what `alias e='echo '` followed by `e foo` produces, because a definition
		// ending in a blank makes the next word eligible too. Subtracting then would
		// wrap the length round to four billion.
		if (last.end_offset() < first.offset)
			return {first.offset, first.length};
		return {first.offset, last.end_offset() - first.offset};
	}

	[[nodiscard]] std::string_view text_of(const node& n) const noexcept {
		const span s = span_of(n);
		return text_at(s.offset, s.length);
	}

	[[nodiscard]] std::string_view text_of_token(const token& t) const noexcept {
		return text_at(t.offset, t.length);
	}

	// The bytes at a virtual offset: the input, or an alias body registered above
	// it. See add_text_region.
	//
	// The length is CLAMPED to the region the offset falls in rather than trusted,
	// because a node's span can begin in one region and end in another and there is
	// no run of bytes that means. Reading past the region instead would read
	// whatever happens to sit after somebody else's std::string.
	[[nodiscard]] std::string_view text_at(uint32_t offset, uint32_t length) const noexcept {
		if (offset < _source.size())
			return _source.substr(offset, std::min<size_t>(length, _source.size() - offset));
		const text_region* region = region_of(offset);
		if (region == nullptr)
			return {};
		const uint32_t end = region->base + static_cast<uint32_t>(region->text.size());
		return region->text.substr(offset - region->base,
		                           std::min<size_t>(length, end - offset));
	}

	// The registered region a virtual offset above the input falls in, or nullptr.
	//
	// A BINARY SEARCH, because there is one region per alias substitution and a
	// script that leans on aliases registers tens of thousands: every token from
	// an alias body is read back through here, so the linear walk this replaced
	// made 80,000 `a x` lines in a brace group take 14 seconds where dash takes
	// 0.17 (#272). An empty region holds no offset and is passed over.
	[[nodiscard]] const text_region* region_of(uint32_t offset) const noexcept {
		size_t lo = 0;
		size_t hi = _regions.size();
		while (lo < hi) {
			const size_t mid = lo + (hi - lo) / 2;
			const text_region& r = _regions[mid];
			if (r.base + r.text.size() <= offset)
				lo = mid + 1;
			else
				hi = mid;
		}
		if (lo == _regions.size() || offset < _regions[lo].base)
			return nullptr;
		return &_regions[lo];
	}

	// Walks a virtual offset out to the text the user typed. See invocation_site.
	//
	// The test is a COMPARISON, not a heuristic, and that is what #40's region
	// scheme bought: typed text is [0, source.size()) and every alias body sits
	// above it, so an offset either has a real position or names the region that
	// supplied it. Each step replaces the offset with the one the substituted word
	// stood at, which is strictly lower - an alias body is registered only once the
	// word it replaces has been read - so the walk terminates. The depth guard is
	// belt and braces against a malformed tree, not against a shape the parser can
	// build.
	[[nodiscard]] invocation_site invocation_of(uint32_t offset) const noexcept {
		invocation_site site;
		while (offset >= _source.size() && site.depth < kMaxAliasChain) {
			const text_region* found = region_of(offset);
			// Above every region: nothing named this offset, so there is no invocation
			// site to fall back to and the last real position is the best answer.
			if (found == nullptr)
				break;
			site.chain[site.depth++] = found->name;
			offset = found->invoked_at;
		}
		// OUTERMOST FIRST. The walk collects innermost first, because it goes from
		// where the token really is toward what the user typed; a reader wants the
		// other direction - `a → b` reads as "a became b".
		for (uint32_t i = 0, j = site.depth; i + 1 < j; ++i, --j)
			std::swap(site.chain[i], site.chain[j - 1]);
		site.offset = offset;
		return site;
	}

	// The deepest node whose span contains a byte offset. This is what completion
	// asks: "what am I inside of?". Because the tree carries spans, it is a query
	// rather than a re-derivation - which is exactly what zsh cannot do and what
	// forces it to maintain a second, worse parser for its line editor.
	[[nodiscard]] node_index node_at(uint32_t offset) const noexcept {
		if (_root == no_node || _nodes.empty())
			return no_node;
		node_index best = no_node;
		node_index current = _root;
		for (;;) {
			const node& n = _nodes[current];
			if (!span_of(n).contains(offset))
				break;
			best = current;
			node_index descend = no_node;
			for (uint32_t i = 0; i < n.children_count; ++i) {
				const node_index child = _children[n.children_start + i];
				if (span_of(_nodes[child]).contains(offset)) {
					descend = child;
					break;
				}
			}
			if (descend == no_node)
				break;
			current = descend;
		}
		return best;
	}

	// The lexer reported the input ran out mid-construct. ORTHOGONAL to
	// has_errors(), not a weaker form of it:
	//
	//   incomplete() && has_errors()   `echo "x`   - more input would fix it, but
	//                                              as it stands it is a defect
	//   incomplete() && !has_errors()  `echo a\`   - and an unterminated
	//                                              here-document; dash runs both
	//   !incomplete() && has_errors()  `echo ;;`   - malformed, no continuation helps
	//
	// A caller reading interactively asks THIS FIRST and answers it with a
	// continuation prompt; only when no more input is coming does the defect
	// become a diagnostic. A caller with the whole input already in hand - `-c`, a
	// script, stdin - has nothing to continue, so it asks has_errors() alone.
	// Collapsing the two either loses the continuation prompt or makes a trailing
	// backslash a syntax error, and dash proves it is not one.
	[[nodiscard]] bool incomplete() const noexcept { return _incomplete; }
	void set_incomplete(bool v) noexcept { _incomplete = v; }

	// The parse stopped descending at its depth limit (parse_context), so the
	// tree below that level is error nodes rather than the input's structure. An
	// execution parse has also recorded the nested_too_deeply defect; a reactor's
	// has a tree whose defects past the limit are an artefact of the limit, and the
	// highlighter paints none of them.
	[[nodiscard]] bool too_deep() const noexcept { return _too_deep; }
	void set_too_deep(bool v) noexcept { _too_deep = v; }
	// And it stopped because the stack it ran on had no room for a level, not
	// because the text nests too deeply (#485): the same text parses elsewhere.
	[[nodiscard]] bool out_of_stack() const noexcept { return _out_of_stack; }
	void set_out_of_stack(bool v) noexcept { _out_of_stack = v; }

	// A token of this tree holds a process substitution (#400), noted as it is
	// added: the one bit a command of a tree without any pays for them.
	[[nodiscard]] bool has_process_subs() const noexcept { return _process_subs; }

	// The first node carrying a defect, or no_node. Nodes are added as they are
	// completed, so among defective ones the first is the earliest in the source -
	// which is the one worth naming in a diagnostic.
	//
	// Nodes BELOW THE TOP-LEVEL WATERMARK only: a defect inside a command
	// substitution's interior is the expander's to report at expansion time, not
	// this command's to refuse. See seal_top_level().
	[[nodiscard]] node_index first_error() const noexcept {
		const uint32_t end = std::min<uint32_t>(static_cast<uint32_t>(_nodes.size()),
		                                        _top_level_node_end);
		for (uint32_t i = 0; i < end; ++i)
			if (is_defective(_nodes[i]))
				return i;
		return no_node;
	}

	// True when any node is defective. Distinct from "the parse failed", because it
	// never does.
	//
	// An ERROR NODE is not the only defect a tree can hold. A word whose quote was
	// never closed is still a word - that is what the line editor wants to
	// highlight and what completion wants to be inside of (ADR-0002) - so the
	// parser records the defect in the node's `error` field and leaves the kind
	// alone. Testing only the kind made that field invisible to the one check that
	// consults it: `lesh -c "echo it's"` printed `it` and reported success (#47).
	[[nodiscard]] bool has_errors() const noexcept { return first_error() != no_node; }

	// What a defective node left unterminated, as a phrase for a diagnostic, or
	// nullptr when its tokens say nothing more than "syntax error".
	//
	// dash names the construct - `Syntax error: Unterminated quoted string` - and
	// lesh can too for the cost of one lookup, because the lexer already recorded
	// WHICH byte opened it. Tokens are scanned rather than indexed because the
	// defect is not always the node's first one: a redirect's first token is the
	// operator and the unterminated word is its target.
	//
	// The phrases themselves live beside token_error, because the expander names
	// the same defects on a bare segment token of a word it is expanding (#48).
	[[nodiscard]] const char* error_detail(const node& n) const noexcept {
		// A missing terminator is the NODE's own defect and its kind names it, so it
		// is asked FIRST: a compound command spans every token of its body, and any
		// phrase the scan below found there would describe something else.
		if (n.error == parse_error::missing_terminator)
			if (const char* phrase = unterminated_phrase(n.kind))
				return phrase;
		// A missing operand is asked for the same reason, and the phrase lookup is
		// what keeps the two apart: missing_operand also travels on the ERROR node a
		// bad redirection becomes, and there the kind names nothing, so the lookup
		// declines and the token scan below answers exactly as it did before (#58).
		if (n.error == parse_error::missing_operand)
			if (const char* phrase = missing_operand_phrase(n.kind))
				return phrase;
		if (n.error == parse_error::nested_too_deeply)
			return "nested too deeply";
		if (n.error == parse_error::bad_function_name)
			return "bad function name";
		for (uint32_t i = n.first_token; i <= n.last_token && i < _tokens.size(); ++i)
			if (const char* phrase = error_phrase(_tokens[i].error))
				return phrase;
		return nullptr;
	}

	// A defect is either the node's own kind or the error it carries. One
	// definition, so has_errors() and first_error() cannot come to disagree.
	[[nodiscard]] static constexpr bool is_defective(const node& n) noexcept {
		return n.is_error() || n.error != parse_error::none;
	}

private:
	std::string_view _source;
	tl::arena_array<node> _nodes;
	tl::arena_array<uint32_t> _children;
	tl::arena_array<token> _tokens;
	tl::arena_array<here_doc_body> _here_docs;
	tl::arena_array<span> _comments;
	tl::arena_array<sub_parse> _sub_parses;
	tl::arena_array<text_region> _regions;
	uint32_t _region_end = 0;
	void resolve_outer() const noexcept;

	// With an `_outer`, the offset in it until somebody asks for the line.
	mutable uint32_t _first_line = 1;
	node_index _root = no_node;
	// Where the nodes the executor is answerable for end. All of them until
	// seal_top_level() says otherwise, so a tree nobody sealed - a hand-built one,
	// or one from a caller that never asked for interiors - reads exactly as it
	// did before #104.
	uint32_t _top_level_node_end = 0xFFFFFFFFu;
	uint64_t _serial;
	mutable const tree* _outer = nullptr;
	bool _incomplete = false;
	bool _too_deep = false;
	bool _out_of_stack = false;
	bool _process_subs = false;
	uint32_t _file = 0;
};

// A redirect node's OPERATOR token: its first, or the one after an IO_NUMBER.
// Not `last_token - 1`: a global alias substituted for the target (#347)
// leaves its own word between the operator and the replacement.
[[nodiscard]] inline const token& redirect_operator(const tree& t, const node& r) noexcept {
	const token& first = t.token_at(r.first_token);
	return is_io_prefix(first.kind) ? t.token_at(r.first_token + 1) : first;
}

} // namespace lesh::syntax
