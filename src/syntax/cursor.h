#pragma once

#include "syntax/ast.h"

#include <cstddef>
#include <cstdint>
#include <span>

namespace lesh::syntax {

// WHERE A CURSOR STANDS IN A PARSED LINE (#455): the word under it, what the
// grammar makes of that word, and the command it belongs to. Asked of a tree by
// whoever needs it, so completion, a hint and a highlighter cannot come to
// disagree about what `foo` in `if foo` is.
//
// AN UNFINISHED LINE IS THE NORMAL CASE. The word may not exist yet (`ls |`),
// its quote may be open, and the `fi` is still to come; every question has an
// answer all the same.

enum class cursor_role : std::uint8_t {
	// Nothing a word could be: inside a comment, an operator or `(( ))`.
	none,
	command_name,
	// A word after the command's name.
	argument,
	redirect_target,
	// `NAME=value` before a command, `NAME+=`, `NAME[i]=`.
	assignment,
	// A reserved word the parser took as one. Under the cursor it may still turn
	// into something else: `do` on its way to `docker`.
	keyword,
	// A word of a construct and of no command: a `for` list, a `case` subject or
	// pattern, an array's elements, the name of a function.
	construct_word,
	// A here-document's body: text.
	here_doc,
};

inline constexpr std::uint32_t no_token = 0xFFFFFFFFu;
inline constexpr std::uint32_t no_interior = 0xFFFFFFFFu;

struct cursor_facts {
	cursor_role role = cursor_role::none;
	// The word under the cursor, whole; empty at the cursor when a word would
	// begin there. A cursor at a word's end is still on it.
	span word;
	// Its token, or no_token when there is none yet.
	std::uint32_t token = no_token;
	// The simple_command or `[[ ]]` the word belongs to, once that has a name:
	// no_node for the name of a command not typed yet.
	node_index command = no_node;
	// Which `$( )`, by index among the tree's sub_parses: the innermost whose
	// interior holds the cursor, or no_interior for the line itself.
	std::uint32_t interior = no_interior;
};

// The facts at `cursor`, a byte offset into the tree's source. Walks the
// tokens and nodes once or twice; allocates nothing.
[[nodiscard]] cursor_facts locate(const tree& t, std::uint32_t cursor) noexcept;

// The same for a word that would follow everything in the tree - for a text
// parsed WITH its aliases, whose tokens are not in the order of their offsets.
// `word` is empty.
[[nodiscard]] cursor_facts locate_after(const tree& t) noexcept;

// One construct the cursor is inside of.
struct enclosing_construct {
	// `program` is the inside of a `$( )`, whose sub_parse `interior` names.
	node_kind kind = node_kind::error;
	node_index node = no_node;
	std::uint32_t interior = no_interior;
};

// Compound commands and `$( )` around the cursor, innermost first, as many as
// `into` holds; how many were written. A construct whose end is not typed yet
// reaches to the end of the text it stands in.
std::size_t enclosing_constructs(const tree& t, const cursor_facts& at, std::uint32_t cursor,
                                 std::span<enclosing_construct> into) noexcept;

} // namespace lesh::syntax
