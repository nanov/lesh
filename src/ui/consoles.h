#pragma once

// The runtime's consoles, implemented over the editor (#118, #134, #186).
//
// `lesh_runtime` declares what a builtin or a variable lookup needs to SAY to
// the line editor (runtime/builtins.h) and links nothing above itself; this is
// the side that links both and says it. `prompt_console`'s implementation stays
// in session.cpp beside the engine it fronts - it crosses the runtime/ui line,
// not the ui/editor one.
//
// IN A HEADER since #186 rather than in session.cpp's anonymous namespace, so
// the `bind` tests drive THIS class instead of a copy of it: the copy they kept
// could not grow `-x` without becoming a second implementation of it.

#include "leshper/abi.h"
#include "leshper/registry.h"
#include "runtime/builtins.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"

#include <cstddef>
#include <cstdint>
#include "leshtl/heap.h"
#include <string_view>
#include <utility>

namespace lesh::leshper {
class editing_context;
struct state;
}

namespace lesh::ui {

// The actions `session::register_line_actions` adds to the editor's own, in
// the order of its bodies (#316: it registers from this list). A
// console or a check with no session registers them as no-ops, so a binding to
// `accept_line` binds a real action there too.
inline constexpr const char* session_action_names[] = {
	"accept_line", "cancel_line", "end_of_file", "prompt_tick", "directory_picker",
	"edit_command_line", "copy_to_clipboard", "copy_kill_to_clipboard",
};

// The widgets zsh's editor runs by itself (#488), a bit each in this order.
enum line_hook : std::uint8_t {
	hook_line_init, hook_line_finish, hook_keymap_select, hook_line_pre_redraw,
	hook_history_line_set,
};
inline constexpr std::string_view kLineHooks[] = {
	"zle-line-init", "zle-line-finish", "zle-keymap-select", "zle-line-pre-redraw",
	"zle-history-line-set",
};
[[nodiscard]] constexpr std::uint8_t hook_bit(line_hook which) noexcept {
	return static_cast<std::uint8_t>(1u << which);
}

// `bind`, from the other side of the link boundary.
//
// `bind -x KEYS FUNCTION` (#186) registers one ACTION per function, through
// `lesh_action_register` like every other action, and binds KEYS to it. The
// action's body is one call - `lesh_run_shell_function` - so what a key bound
// with `-x` does is raise the `run_shell_function` effect, and the host does
// the rest. Its name is derived from the function's (`atuin-search` becomes
// `function_atuin_search`) because action names are snake_case and function
// names need not be; `function_of` maps it back, which is how `bind` lists the
// binding as `-x KEYS FUNCTION`.
//
// WITH NO CONTEXT (#369) it keeps keymaps of its own, made on first use: the
// console a non-interactive shell has, so `bindkey` and `zle -N` work on
// keymaps in a script as zsh's do with zle off. A script that never binds a key
// pays for nothing.
class buffer_console;

class leshper_binding_console final : public runtime::binding_console {
public:
	explicit leshper_binding_console(leshper::editing_context& context) noexcept;
	leshper_binding_console() noexcept;
	~leshper_binding_console() override;

	// Which of `kLineHooks` `zle -N` has defined, a bit each. The loop reads this
	// one byte where a hook would run.
	[[nodiscard]] const std::uint8_t& line_hooks() const noexcept { return _hooks; }

	// The shell whose styles and aliases url-quote-magic reads; without one,
	// as in a script, it stays off.
	void read_shell(const runtime::shell_state& shell) noexcept { _shell = &shell; }
	// Where a pressed widget's name and keys go, for its parameters.
	void tell(buffer_console& line) noexcept { _line = &line; }

	void keymap_names(tl::vector<tl::small_string>& into) const override;
	void action_names(tl::vector<tl::small_string>& into) const override;
	outcome create_keymap(std::string_view name, std::string_view from) override;
	outcome bind_key(std::string_view name, std::string_view notation,
	                 std::string_view action) override;
	outcome lookup_key(std::string_view name, std::string_view notation,
	                   tl::small_string& action_out) const override;
	outcome list_bindings(
		std::string_view name,
		tl::vector<std::pair<tl::small_string, tl::small_string>>& into) const override;
	outcome bind_function(std::string_view name, std::string_view notation,
	                      std::string_view function) override;
	[[nodiscard]] bool function_of(std::string_view action,
	                               tl::small_string& function_out) const override;

	[[nodiscard]] bool has_keymap(std::string_view keymap) const override;
	outcome bind_bytes(std::string_view keymap, std::string_view bytes,
	                   std::string_view action) override;
	outcome lookup_bytes(std::string_view keymap, std::string_view bytes,
	                     tl::small_string& action_out) const override;
	outcome list_bytes(
		std::string_view keymap,
		tl::vector<std::pair<tl::small_string, tl::small_string>>& into) const override;
	bool define_widget(std::string_view name, std::string_view function) override;
	bool widget_action(std::string_view name, tl::small_string& action_out) override;
	[[nodiscard]] bool widget_defined(std::string_view name) const override;
	[[nodiscard]] bool widget_function(std::string_view name,
	                                   tl::small_string& function_out) const override;
	bool alias_widget(std::string_view name, std::string_view action) override;
	[[nodiscard]] std::string_view widget_alias(std::string_view name) const override;
	void widgets(
		tl::vector<std::pair<tl::small_string, tl::small_string>>& into) const override;
	bool macro_action(std::string_view bytes, tl::small_string& action_out) override;
	[[nodiscard]] maker made_by(std::string_view action,
	                            tl::small_string& text_out) const override;

private:
	// One per function ever bound, and the action's userdata: each its own block
	// so the address the registry holds never moves.
	struct bound_function {
		tl::small_string function;
		tl::small_string action;
	};

	[[nodiscard]] const bound_function* record_for_action(std::string_view action) const;
	// The record for `function`, registering its action on first use.
	[[nodiscard]] const bound_function* record_for_function(std::string_view function);

	static std::int32_t run_bound(lesh_editor* editor, const lesh_invocation* how,
	                              void* record);

	// A zsh widget `zle -N` made, or a name `bindkey` bound before it did
	// (#369). Undefined - `function` empty - it does nothing when pressed.
	struct user_widget {
		tl::small_string name;
		tl::small_string function;
		tl::small_string action;
		tl::small_string alias;  // `zle -A` of one of lesh's own: the action it runs
		leshper_binding_console* console = nullptr;
	};
	// A `bindkey -s` string.
	struct macro {
		tl::small_string bytes;
		tl::small_string action;
	};

	// zsh's url-quote-magic and its pastes (#418), which are lesh's own code:
	// `zle -N self-insert` and `zle -N bracketed-paste` name them, and any
	// other function there turns them off again.
	void take_magic(std::string_view widget, std::string_view function);
	static std::int32_t run_url_insert(lesh_editor* editor, const lesh_invocation* how,
	                                   void* record);

	// An action name no other action has: `stem` folded to snake_case, and a
	// suffix when that is taken.
	void fresh_action(std::string_view prefix, std::string_view stem, tl::small_string& into);
	static std::int32_t run_widget(lesh_editor* editor, const lesh_invocation* how,
	                               void* record);
	static std::int32_t run_macro(lesh_editor* editor, const lesh_invocation* how,
	                              void* record);

	// The context, made here on first use when the console was given none.
	leshper::editing_context& context() const;

	mutable leshper::editing_context* _context;
	// What a context-less console edits; null until first use.
	mutable tl::unique<leshper::state> _own;
	tl::vector<tl::unique<bound_function>> _functions;
	tl::vector<tl::unique<user_widget>> _widgets;
	tl::vector<tl::unique<macro>> _macros;
	const runtime::shell_state* _shell = nullptr;
	buffer_console* _line = nullptr;
	std::uint8_t _hooks = 0;
	bool _typed_magic = false;
	bool _paste_magic = false;
	bool _paste_url_magic = false;
};

// The line being edited, as `$BUFFER`, `$LBUFFER`, `$RBUFFER` and `$CURSOR`
// (#186), for the length of one bound function.
//
// A SNAPSHOT AND A WORKING COPY, NOT A WINDOW ONTO THE EDITOR. `begin` takes the
// line and the cursor the user left when they pressed the key; reads answer from
// the copy and writes change it, so a function that assigns `LBUFFER` and then
// reads `BUFFER` sees its own write, as it does in zsh. Nothing reaches the
// editor until `end`, which hands back the copy if anything was written - and
// the loop applies it as ONE `set_buffer`. The editor's own state is never read
// or written from the shell's side of the boundary.
//
// THE SEMANTICS ARE ZSH'S, measured against zsh 5.9 (`zle -N` widgets):
//   - `CURSOR` counts characters (code points), not bytes, and clamps into
//     `[0, ${#BUFFER}]` in characters.
//   - `BUFFER=x` keeps the cursor at the same character offset, clamped to the
//     end of the new text.
//   - `LBUFFER=x` replaces the text before the cursor and leaves the cursor at
//     the end of the new left part; `RBUFFER=x` replaces the rest and leaves the
//     cursor where it was.
// ONE DIVERGENCE, and it is the editor's invariant rather than a choice: zsh
// lets `CURSOR` fall between a base letter and its combining mark; lesh's
// cursor never splits a grapheme cluster (F-3), so a write that lands inside
// one snaps back to its start - and a read after it says so.
//
// FORKS INHERIT IT AS MEMORY. A `$( )` inside the function reads the snapshot
// like any variable, and a write made in a subshell dies with it, like any
// variable.
class buffer_console : public runtime::editor_console {
public:
	// The function starts: `cursor` is a byte offset into `text`.
	void begin(std::string_view text, std::size_t cursor);
	// The function returned. True when it wrote anything, with the result in
	// `text_out` and `cursor_out` (a byte offset); either way the window closes.
	[[nodiscard]] bool end(tl::small_string& text_out, std::size_t& cursor_out);

	[[nodiscard]] bool editing() const noexcept override { return _editing; }
	bool read(variable which, std::string_view& out) override;
	outcome write(variable which, std::string_view value) override;
	outcome queue_action(std::string_view action) override;
	void push_line(std::string_view text) override;
	bool pop_line(tl::string& out) override;
	// The stack `push-line` uses, which the loop's registry owns.
	void set_stack(tl::vector<leshper::pushed_line>& stack) noexcept { _stack = &stack; }
	void watch(descriptor_watch&& one) override;
	bool unwatch(int fd) override;
	[[nodiscard]] std::span<const descriptor_watch> watches() const noexcept override {
		return {_watches.data(), _watches.size()};
	}

	// The actions `leshper` queued during the last function, in order, moved
	// into `out` (#186 step 2). Kept past `end` so the caller can take them
	// after the window closes; `begin` clears what nobody took.
	void take_actions(tl::vector<tl::small_string>& out);

	// The widget the key bound to it was pressed for (#488): what the loop makes
	// `$WIDGET` and its like from.
	widget_call call;

protected:
	// The writes so far, handed over with the window still open.
	[[nodiscard]] bool take_writes(tl::small_string& text_out, std::size_t& cursor_out);
	// The line as the editor has it now.
	void refresh(std::string_view text, std::size_t cursor);
	[[nodiscard]] std::string_view text() const noexcept { return _text; }
	// $CURSOR's unit, both ways.
	[[nodiscard]] static std::size_t characters(std::string_view text, std::size_t bytes) noexcept;
	[[nodiscard]] static std::size_t bytes_of(std::string_view text, std::size_t characters) noexcept;

private:
	void set_cursor_bytes(std::size_t at) noexcept;

	tl::vector<leshper::pushed_line>* _stack = nullptr;
	tl::small_string _text;
	tl::small_string _scratch;   // a write's new text, built before it replaces `_text`
	tl::small_string _digits;    // CURSOR's value, as text
	tl::vector<tl::small_string> _actions;   // queued by `leshper`, by registry name
	tl::vector<descriptor_watch> _watches;   // `zle -F`'s, across functions
	std::size_t _cursor = 0;
	bool _editing = false;
	bool _written = false;
};

} // namespace lesh::ui
