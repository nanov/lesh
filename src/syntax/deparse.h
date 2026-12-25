#pragma once

#include "leshtl/string.h"
#include "syntax/ast.h"

#include <cstdint>
#include <string_view>

namespace lesh::syntax {

// A FUNCTION'S BODY TURNED BACK INTO TEXT: what `functions f`, `typeset -f f`,
// `declare -f f`, `whence -f f` and `$functions[f]` print.
//
// THE REQUIREMENT IS THE ROUND TRIP: the text re-parses to an equivalent
// function, so `eval "$(typeset -f f)"` and `ssh host "$(typeset -f f); f"`
// work. It reads the tree the parser built and nothing else, and the tree is
// enough: every word is printed AS WRITTEN - its token's text, quoting and all,
// with line continuations taken out - so nothing is re-quoted and nothing can
// be quoted wrong. Comments and the blanks between words are not in the tree
// and are not printed.
//
// The layout is zsh's (text.c, getpermtext) wherever that cost nothing: one
// command per line, a tab per level (or `indent_spaces` spaces), `then` and
// `do` on lines of their own, a case item on one line ending in its
// terminator, redirections after the words, here-document bodies after the
// line that opened them. One format for every preset (owner, 2026-12-20).
struct deparse_options {
	// zsh's `functions -x N`: N spaces a level instead of a tab. 0 is a tab.
	uint32_t indent_spaces = 0;
	// zsh's comment lines after the header: `# undefined`, `# traced`.
	bool undefined = false;
	bool traced = false;
	// A job's text (#275): one line, `; ` where a line would end, and no
	// here-document bodies.
	bool one_line = false;
};

// Appends `name () {`, the body of the function whose body node is `body` in
// `t`, and the closing `}` with the body's redirections, then a newline.
void deparse_function(tl::string& out, std::string_view name, const tree& t, node_index body,
                      const deparse_options& options);

// The same without the header and the closing brace: the body's list alone,
// at indentation level `indent` - zsh's `$functions[f]`, a tab before each
// line.
void deparse_body(tl::string& out, const tree& t, node_index body, uint32_t indent);

// One command of a list - an and-or list, `&` and all - as zsh's
// getpermtext prints a sublist: the DEBUG trap's `$ZSH_DEBUG_CMD` (#428).
void deparse_command(tl::string& out, const tree& t, node_index command);

// The same on one line: what `jobs` calls a job (#275).
void deparse_job(tl::string& out, const tree& t, node_index command);

} // namespace lesh::syntax
