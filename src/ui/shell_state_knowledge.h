#pragma once

// `ui::shell_knowledge`, answered by the real `shell_state` (#135).
//
// THIS HEADER IS IN `lesh_ui` AND IN NO OTHER LIBRARY, and that is the point.
// `lesh_leshper` links `lesh_substrate` and nothing else - CMakeLists.txt says so
// and spec §4.4 is why - so a header that reads `shell_state` can only live in
// the one target that links both halves. `session.cpp` is its user (#164 moved
// both here from `src/leshper/read.*`). If some file inside `lesh_leshper` ever
// includes it, the link fails - which is the rule enforcing itself rather than
// being remembered.
//
// The SHAPE is `ui/shell_knowledge.h`'s, and since #168 Phase B both sides of
// that are here: the interface used to be leshper's, on the argument that the
// editor had to ask the question without linking the runtime, and Phase B found
// that the editor had no business asking it at all. What crosses to the editor is
// `leshper::host::classify_command` and nothing wider. The arrangement that
// survives is the one that was always the point: the shape is filled in where
// both halves are already linked, and the tests fake it.
//
// HEADER-ONLY because there is nothing to hide: four lookups, each one line, and
// no state but a pointer.

#include "ui/shell_knowledge.h"
#include "runtime/builtins.h"
#include "runtime/history_expand.h"
#include "runtime/shell_state.h"
#include "runtime/zsh_options.h"
#include "substrate/assert.h"
#include "leshtl/decimal.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"

#include <algorithm>
#include <cstdio>
#include <sys/types.h>

#include <csignal>
#include <cstddef>
#include <string_view>

namespace lesh::ui {

// `shell_state`, read through the one window leshper is allowed.
//
// NO VERSION, NO LOCK, NO COPY - ADR-0011. The shell is the main thread and owns
// `shell_state`; a highlight, a port call that writes state and an execution are
// serialized on it, so a view into the state's own storage cannot be invalidated
// while the call that took it is running. #130's copy-on-write definitions
// version existed to make this safe across threads and was deleted with the
// second thread, not kept as insurance.
//
// The state must outlive this adapter, which must outlive every request token
// that points at it.
//
// AND IT IS WHERE ADR-0011 IS CHECKED (#151). Every method below opens with
// `assert_readable`, which fails if the shell side is inside `execute` or
// `port_call` - the two verbs that can WRITE the state this reads. The check
// belongs here rather than in the base class because this is the adapter over
// the REAL state: a fake over a map has nothing a running command could change,
// and a check it could never fail is a check nobody would trust. Debug-only:
// `LESH_ASSERT` compiles out in release.
class shell_state_knowledge final : public shell_knowledge {
public:
	// `executing` is the flag the loop raises around the two writers. Null - the
	// default - means "unchecked", which is what every adapter built over a state
	// no loop is driving gets, and what the tests that own their own `shell_state`
	// want.
	explicit shell_state_knowledge(const runtime::shell_state& state,
	                               const shell_executing_flag* executing = nullptr) noexcept
		: _state(&state), _executing(executing) {}

	// Alias, function, builtin - the executor's own order, and the reason it is
	// worth reading beside `executor.cpp`'s command search rather than inventing
	// here: a highlighter that disagreed with the executor about what a name IS
	// is C-5's bug class wearing a colour.
	//
	// `external` is never answered: it costs a stat, and the token is the side
	// that memoizes those. `unknown` from here means "not in the three tables",
	// and the token walks `$PATH` next.
	[[nodiscard]] command_kind classify(std::string_view name) const override {
		assert_readable();
		// Before the rest: it is gone from the line before any of them is looked up.
		if (const auto* const table = _state->abbreviations();
		    table != nullptr && table->match(name, true, {}) != nullptr) [[unlikely]]
			return command_kind::alias;
		std::string_view ignored;
		if (_state->lookup_alias(name, ignored))
			return command_kind::alias;
		if (_state->has_function(name))
			return command_kind::function;
		// The SHELL'S answer rather than the program's (#165): an extension builtin
		// is a builtin to a shell with `set -o leshnici` on and nothing at all to
		// one without it, and a highlighter that disagreed with the executor about
		// that would be C-5's bug class wearing a colour once more.
		if (runtime::classify_builtin(*_state, name) != runtime::builtin_kind::none)
			return command_kind::builtin;
		return command_kind::unknown;
	}

	// One scalar variable of the shell's own table (#216). One line, because that
	// is all the door ever was.
	[[nodiscard]] bool variable(std::string_view name, std::string_view& out) const override {
		assert_readable();
		return _state->lookup(name, out);
	}

	[[nodiscard]] const syntax::alias_source* aliases() const override {
		assert_readable();
		return _state;
	}

	[[nodiscard]] bool braceccl() const override {
		assert_readable();
		return _state->opts().on(runtime::zsh_opt::opt::braceccl);
	}

	[[nodiscard]] bool history_word(std::string_view word) const override {
		assert_readable();
		return runtime::editor_expands_history(*_state, word);
	}

	[[nodiscard]] std::string_view own_path() const override { return _state->own_path(); }
	[[nodiscard]] bool ui_settings_generation(std::uint64_t& out) const override {
		out = _state->ui_settings_generation();
		return true;
	}

	// The SHELL's `$PATH` - the variable, not the environment. They part company
	// the moment the line being typed is `PATH=/opt/bin` and the assignment has
	// run, which is exactly the case #124 recorded `getenv` as getting wrong.
	//
	// SPELLED AS THE SPECIAL CASE IT ALWAYS WAS, since #216 gave the general read
	// a name. What `path` still contributes over `variable("PATH", …)` is that the
	// name is not the caller's to spell - a highlighter that asked for `Path` would
	// classify every external unknown, silently, and there would be nothing in the
	// type to catch it.
	[[nodiscard]] bool path(std::string_view& out) const override {
		return variable(std::string_view{"PATH"}, out);
	}

	// The handler's flag, read without taking it (#241): the command boundary
	// that answers it - `interrupt_at_prompt`, via the cancel this gates - is
	// still the one that clears it.
	[[nodiscard]] bool interrupt_pending() const override {
		return _state->signals().pending(SIGINT);
	}
	[[nodiscard]] bool trap_owed(bool job_ended) const override {
		return _state->signals().trap_owed(job_ended);
	}

	// NO `assert_readable` IN EITHER, on purpose: they are asked while a command
	// runs (the input wait is inside `execute`), and what they read is the
	// handler's `sig_atomic_t` and the trap table, neither of which a running
	// command can be half-way through writing on this one thread.
	[[nodiscard]] bool interrupt_abandons_command() const override {
		return runtime::hung_up() ||
		       (_state->signals().pending(SIGINT) && _state->signals().interrupts_command(SIGINT));
	}

	// The enumeration read (#139, spec 6.9). Copies, because the answer is about
	// to outlive the window it was read in - see the comment on the base class.
	//
	// ONE TABLE PER DOMAIN AND NO MERGING, so a candidate keeps the fact that
	// decides its marker. Builtins come from the same `kBuiltinRegistry`
	// `classify_builtin` reads, so the completer cannot offer a builtin the
	// classifier would then call unknown. Nothing here touches the filesystem.
	void enumerate(name_domain which, tl::vector<tl::small_string>& into) const override {
		assert_readable();
		switch (which) {
			case name_domain::builtin:
				for (const runtime::builtin_descriptor& one : runtime::kBuiltinRegistry)
					into.emplace_back(one.name);
				// And whatever leshnici installed, when this shell consults it (#165).
				// The completer offers exactly what `classify` above would call a
				// builtin; offering a name the classifier then called unknown is the
				// drift this file's note is about.
				if (_state->extension_builtins_enabled())
					for (const runtime::extension_builtin& one : _state->extension_builtins())
						into.emplace_back(one.name);
				break;
			case name_domain::function:
				for (std::string_view name : _state->function_names())
					into.emplace_back(name);
				break;
			case name_domain::alias:
				for (const runtime::shell_state::alias_row& row : _state->aliases())
					into.emplace_back(row.name);
				break;
			case name_domain::variable:
				for (const runtime::shell_state::variable_row& row : _state->variables()) {
					// A name that was marked (`export x`) but never assigned is
					// still a name the user can complete to: `$x` expands to
					// nothing, which is what an unset variable does anyway, and
					// hiding it would make `export FOO; echo $F<Tab>` offer less
					// than `set` lists.
					into.emplace_back(row.name);
				}
				break;
			case name_domain::path_directory:
				split_path(into);
				break;
			case name_domain::job:
			case name_domain::option:
			case name_domain::directory_stack:
			case name_domain::plugin:
			case name_domain::abbreviation: {
				tl::vector<tl::small_string> details;
				enumerate_described(which, into, details);
				break;
			}
		}
	}

	// The described read (#308). Every description is a VALUE the shell holds,
	// clipped: a popup row has room for a glance, not for a function body.
	void enumerate_described(name_domain which, tl::vector<tl::small_string>& names,
	                         tl::vector<tl::small_string>& details) const override {
		assert_readable();
		const auto put = [&](std::string_view name, std::string_view detail) {
			names.emplace_back(name);
			details.emplace_back(detail.substr(0, std::min<std::size_t>(detail.size(), 60)));
		};
		switch (which) {
			case name_domain::variable:
				for (const runtime::shell_state::variable_row& row : _state->variables())
					put(row.name, row.is_array ? std::string_view{"array"}
					              : row.is_hash ? std::string_view{"association"} : row.value);
				return;
			case name_domain::alias:
				for (const runtime::shell_state::alias_row& row : _state->aliases())
					put(row.name, row.value);
				return;
			case name_domain::job: {
				// `%1`, and what it is (#275).
				tl::vector<runtime::shell_state::job_row> rows;
				_state->list_jobs(rows);
				tl::string name;
				for (const runtime::shell_state::job_row& row : rows) {
					name = "%";
					name.append(tl::decimal{row.number});
					put(name, row.stopped ? tl::concat("suspended  ", row.text) : row.text);
				}
				return;
			}
			case name_domain::option:
				for (std::size_t row = 0; row < runtime::zsh_opt::kRowCount; ++row) {
					put(runtime::zsh_opt::at(row).name,
					    _state->zsh_option_on(row) ? std::string_view{"on"} : std::string_view{"off"});
				}
				return;
			case name_domain::directory_stack: {
				const auto& stack = const_cast<runtime::shell_state*>(_state)->directory_stack();
				for (const auto& dir : stack)
					put(std::string_view{dir.data(), dir.size()}, {});
				return;
			}
			case name_domain::plugin:
				if (runtime::lua_console* const lua = _state->lua(); lua != nullptr)
					lua->own_plugin_names(names, details);
				return;
			case name_domain::abbreviation:
				if (const auto* const table = _state->abbreviations(); table != nullptr)
					for (const runtime::abbreviation& one : table->rows())
						if (const auto* const first = table->match(one.name, true, {});
						    first == nullptr || first == &one)
							put(one.name, one.text);
				return;
			default:
				break;
		}
		shell_knowledge::enumerate_described(which, names, details);
	}

private:
	// ADR-0011 in one line, and the reason the rest of this file may borrow.
	//
	// NOT A GUARD ON THE CALLER - it says nothing about WHO is reading, only that
	// no command is running. That is the whole invariant: the highlighter
	// reads inside a slice the loop gave it, the completer reads inside an action
	// the loop dispatched, and neither of those is inside `execute` - so either is
	// safe exactly when this is false.
	void assert_readable() const noexcept {
		// The discard is for RELEASE, where `LESH_ASSERT` expands to nothing and
		// the flag is a member nobody reads. Keeping the member in both builds
		// rather than compiling it out keeps this class one layout, which is what
		// lets the same header be compiled into `lesh` and into `lesh_tests`.
		(void)_executing;
		LESH_ASSERT(_executing == nullptr || !_executing->executing());
	}

	// `$PATH`, cut on `:`, with POSIX 2.6's rule applied HERE and nowhere else:
	// an empty element means the current directory. An UNSET `PATH` yields no
	// directories at all, which is not the same as an empty one - an empty
	// `PATH` has exactly one element and that element is `.`, which is why the
	// distinction survives this far rather than being flattened at `lookup`.
	void split_path(tl::vector<tl::small_string>& into) const {
		std::string_view value;
		if (!path(value))
			return;
		for (std::size_t at = 0;;) {
			const std::size_t colon = value.find(':', at);
			const std::string_view element = colon == std::string_view::npos
				? value.substr(at)
				: value.substr(at, colon - at);
			into.emplace_back(element.empty() ? std::string_view{"."} : element);
			if (colon == std::string_view::npos)
				break;
			at = colon + 1;
		}
	}

	const runtime::shell_state* _state;
	const shell_executing_flag* _executing;
};

} // namespace lesh::ui
