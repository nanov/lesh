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

namespace lesh::syntax {
class tree;
}

namespace lesh::runtime {

class shell_state;
using source_runner = int (*)(void* self, std::string_view source);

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

// The history list `history` and `fc` read. The number of a line is
// `first + index`.
struct bash_history {
	struct line {
		tl::string text;
		int64_t when = 0;      // seconds
		bool stamped = false;  // `when` goes into a file: it was read there, or ran
		bool unsaved = false;  // for `history -a` to write
	};
	tl::vector<line> lines;
	uint64_t first = 1;
	uint64_t file_lines = 0;     // how far `history -n` has read
	uint64_t added = 0;          // by this shell since `history -a`
	bool multi_line_file = false;  // $HISTTIMEFORMAT was set once: a time in a
	                               // file begins a line that may hold newlines
	bool current = false;        // the last line is the command that runs now
	bool seeded = false;         // the editor's history was copied into it
	tl::string running;          // at a prompt until then: the line that runs
	tl::string comments;         // read behind it, recorded once it has run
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

// Under `shopt -s extdebug`, the calls on the stack: their arguments, outermost
// call first, and how many each has.
struct call_arguments {
	tl::vector<tl::small_string> words;
	tl::vector<uint32_t> counts;
};

// $COMP_WORDBREAKS until somebody sets it.
inline constexpr std::string_view kWordBreaks = " \t\n\"'@><=;|&(:";

struct bash_tables {
	LESH_TL_CLASS_HEAP
	tl::vector<completion_spec> completions;
	completion_spec* running = nullptr;  // what Tab runs now, `compopt`'s without a name
	bash_history history;
	call_arguments arguments;
	tl::vector<bash_binding> commands;
	tl::vector<bash_line_variable> variables;
};

// --- the history, builtin_history.cpp ---------------------------------------------
// The command about to run, as it was read.
void record_bash_line(shell_state& state, const syntax::tree& read, std::string_view text);
void finish_bash_line(shell_state& state);  // and it has run
// `bash -i` that reads a pipe: $HISTFILE in, and out again.
void load_bash_history(shell_state& state);
void save_bash_history(shell_state& state);
// $HISTSIZE and $HISTFILESIZE were set.
void limit_bash_history(shell_state& state, std::string_view limit);
void cut_bash_history_file(const shell_state& state, std::string_view limit);
// $HISTCMD, and `\!` in a prompt; 0 while nothing records.
[[nodiscard]] uint64_t bash_history_number(const shell_state& state);
// `fc` in the bash preset.
[[nodiscard]] int run_bash_fc(shell_state& state, char** argv, source_runner run, void* self);

// builtins_utility.cpp's: the editor on `text`, and what it left in `result`.
[[nodiscard]] int edit_for_fc(shell_state& state, std::string_view editor, const tl::string& text,
                              tl::string& result, source_runner run, void* self);

// --- `bind`, builtin_bash_bind.cpp --------------------------------------------------
// The names `bind -l` lists.
[[nodiscard]] std::span<const std::string_view> line_editor_functions() noexcept;

} // namespace lesh::runtime
