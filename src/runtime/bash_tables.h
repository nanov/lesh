#pragma once

// WHAT ONLY BASH'S BUILTINS KEEP (#469): the completion specifications, the
// history list and what `bind` was told.
//
// BEHIND ONE POINTER of shell_state's, null until the first write, so a shell
// that uses none of them pays nothing at startup and nothing later. No layer
// saves it: the builtins that write it fork out of a layered `$( )` first
// (tree_walking_executor::builtin_fits_layer), and the child has its own copy.

#include "leshtl/heap.h"
#include "leshtl/small_string.h"
#include "leshtl/string.h"
#include "leshtl/vector.h"

#include <cstdint>
#include <span>
#include <string_view>

namespace lesh::runtime {

class shell_state;
class output_sink;

// `complete`'s answer for one command, or for the three cases without a name.
struct completion_spec {
	enum class subject : uint8_t { command, by_default, empty_line, first_word };
	// Which of the texts below were given: an empty one is not an absent one.
	enum part : uint8_t {
		has_glob = 1u << 0, has_words = 1u << 1, has_prefix = 1u << 2, has_suffix = 1u << 3,
		has_filter = 1u << 4, has_command = 1u << 5, has_function = 1u << 6,
	};
	subject of = subject::command;
	uint8_t given = 0;
	uint16_t options = 0;   // a bit per row of kCompletionOptions
	uint32_t actions = 0;   // a bit per row of kCompletionActions
	tl::small_string name;
	tl::small_string glob, words, prefix, suffix, filter, command, function;
};

// The history list `history` and `fc` read. The numbers bash gives the lines
// are `first + index`.
struct bash_history {
	struct line {
		tl::string text;
		int64_t when = 0;  // seconds, 0 when unknown
	};
	tl::vector<line> lines;
	uint64_t first = 1;
	uint64_t session_lines = 0;  // those `history -a` has not written yet
	uint64_t file_lines = 0;     // how far `history -n` has read
	int64_t limit = -1;          // $HISTSIZE, -1 for none
	bool times_in_file = false;  // $HISTTIMEFORMAT was set once
	bool from_console = false;   // it began as a copy of the editor's history
	bool current = false;        // the last line is the command that runs now
};

// `bind`'s variables that a script set, and its `-x` commands.
struct bash_binding {
	tl::small_string keymap;
	tl::small_string keys;     // the bytes
	tl::small_string command;
};
struct bash_line_variable {
	tl::small_string name;
	tl::small_string value;
};

struct bash_tables {
	LESH_TL_CLASS_HEAP
	tl::vector<completion_spec> completions;
	bash_history history;
	tl::vector<bash_binding> commands;
	tl::vector<bash_line_variable> variables;
};

// The names `bind -l` lists (builtin_bash_bind.cpp).
[[nodiscard]] std::span<const std::string_view> line_editor_functions() noexcept;

} // namespace lesh::runtime
