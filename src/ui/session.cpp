#include "ui/session.h"
#include "ui/virtual_clock.h"
#include "leshtl/clock.h"

#include "leshper/abi.h"
#include "leshper/chrome_setting.h"
#include "leshper/theme_spec.h"
#include "leshper/keymap.h"
#include "leshper/registry.h"
#include "lua/callbacks.h"
#include "lua/run.h"
#include "lua/runtime.h"
#include "ui/lua_prompt_verbs.h"
#include "ui/prompt/abi.h"
#include "ui/completion.h"
#include "ui/completion_provider.h"
#include "ui/lua_complete_verbs.h"
#include "ui/consoles.h"
#include "ui/directory_cache.h"
#include "ui/directory_trail.h"
#include "ui/docker_names.h"
#include "ui/editor_host.h"
#include "ui/function_completion.h"
#include "ui/git_completion.h"
#include "ui/history/directories.h"
#include "ui/history/store.h"
#include "ui/loop.h"
#include "ui/lua_check.h"
#include "ui/prompt/prompt.h"
#include "ui/prompt_facts.h"
#include "ui/prompt_git.h"
#include "ui/reactors.h"
#include "ui/shell_side.h"
#include "ui/shell_state_knowledge.h"
#include "ui/usage.h"
#include "ui/word_actions.h"
#include "ui/tty.h"
#include "runtime/alias_packs.h"
#include "runtime/builtins.h"
#include "runtime/diagnostic.h"
#include "runtime/executor.h"
#include "runtime/prompt_escapes.h"
#include "runtime/zsh_options.h"
#include "runtime/history_store.h"
#include "runtime/shell_state.h"
#include "substrate/read_file.h"
#include "leshtl/decimal.h"
#include "leshtl/arena.h"
#include "substrate/assert.h"
#include "substrate/log.h"
#include "substrate/numeric.h"
#include "syntax/parser.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"

#include <dirent.h>
#include <sys/stat.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <iterator>
#include <span>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <optional>
#include <string_view>
#include <utility>

namespace lesh::ui {

// ---------------------------------------------------------------------------
// The providers
// ---------------------------------------------------------------------------

bool shell_syntax_layer::line_is_complete(std::string_view line) const {
	// A pool of its OWN, rewound per call. The shell's pool holds the trees a
	// function body is a node in (#106) and this parse is a throwaway; a
	// reactor's arena is #90's and is not this. Nothing here outlives the call -
	// the answer is one bool - so the whole parse is bump-allocated and forgotten.
	//
	// THE SHELL'S OWN GRAMMAR (#447), because the shell parses this line next and
	// the two answers have to be one. The options say whether `}` closes a body
	// without a `;` before it, whether `repeat` opens a loop and what `foreach`
	// is; with no source at all the parser reads POSIX's grammar, so the zsh
	// preset's `e() { exit 7 }` was held at the continuation prompt. The aliases
	// are in it for the same reason: after `alias w='while true; do'` a line `w`
	// is an open loop, to zsh too. A read of `shell_state` from an editor
	// callback is legal: one thread, and the loop is not inside `execute`
	// (ADR-0011).
	static thread_local tl::buffer_pool scratch{BUFFER_POOL_SIZE};
	static thread_local char* const base = scratch.at();
	scratch.reset(base);

	const syntax::tree parsed = syntax::parse(scratch, line, _grammar);
	// C-2's tristate, and only its first branch is asked here: `incomplete()`
	// wins over a defect while more input could still arrive, because the
	// continuation prompt is the right answer to an unterminated quote and a
	// syntax error is not. A line that is malformed and NOT incomplete is
	// COMPLETE for F-35's purposes - the shell should run it and report the
	// error, not hold the user in a continuation they cannot escape.
	return !parsed.incomplete();
}

void shell_prompt_source::expand(std::string_view zsh_name, std::string_view posix_name,
                                 tl::small_string& into) const {
	std::string_view text;
	if (!_state->lookup(zsh_name, text) && !_state->lookup(posix_name, text)) {
		into.clear();
		return;
	}
	_scratch.clear();
	runtime::expand_prompt(*_state, text, runtime::prompt_expansion::full, _scratch);
	into.assign(_scratch.view());
}

void shell_prompt_source::left(tl::small_string& into) const {
	expand("PROMPT", "PS1", into);
}

void shell_prompt_source::continuation(tl::small_string& into) const {
	expand("PROMPT2", "PS2", into);
}

void shell_prompt_source::right(tl::small_string& into) const {
	expand("RPROMPT", "RPS1", into);
}

void shell_prompt_source::right_continuation(tl::small_string& into) const {
	expand("RPROMPT2", "RPS2", into);
}

bool shell_prompt_source::chosen() const {
	// PROMPT is PS1 by another name where zsh ties them (prompt_partner), so a
	// set PROMPT is a choice only when it is not the seeded `$ `: what the
	// prompt reads - PROMPT, else PS1 - is what is compared, through either.
	const auto differs = [this](std::string_view zsh, std::string_view posix,
	                            std::string_view seeded) {
		std::string_view value;
		return (_state->lookup(zsh, value) || _state->lookup(posix, value)) && value != seeded;
	};
	return differs("PROMPT", "PS1", kPosixPrompt) || differs("PROMPT2", "PS2", kPosixContinuation);
}

void history_store_source::for_each_newest_first(
	tl::function_ref<bool(std::string_view)> fn) const {
	// The store's callback answers void, so "stop" is a flag rather than a
	// return: the rest of the walk still happens and every entry after the stop
	// is skipped without being shown. See the note on the class - the v1 store
	// has already read the whole file by the time it calls anybody, so this is a
	// loop over spans in memory and no further I/O.
	bool going = true;
	_store->for_each_newest_first([&](std::string_view entry) {
		if (going)
			going = fn(entry);
	});
}

bool terminal_meets_floor(const char* term) noexcept {
	// Unset and empty are assumed xterm-256color (#393); only `dumb` is below.
	return term == nullptr || std::strcmp(term, "dumb") != 0;
}

namespace {

// `bind`'s console is `leshper_binding_console`, in ui/consoles.h since #186 -
// the `bind` tests drive it directly rather than a copy of it.

// ---------------------------------------------------------------------------
// The prompt, from the other side of the same boundary (#157, §6.10).
// ---------------------------------------------------------------------------

// `binding_console`'s twin, and for the identical reason: the prompt registry,
// the composer and the tick wheel are the SESSION's - `src/ui/prompt/` since
// #170 - and a builtin cannot reach them. The runtime declares what a
// configuration builtin needs to say and this is the implementation, verb for
// verb over `prompt::engine`.
//
// IT NO LONGER BRIDGES TO leshper, which is why it is not called
// `leshper_prompt_console` any more: both sides of it are the host's, and what
// it crosses is the runtime/ui line rather than the ui/editor one.
//
// IT WAS INSTALLED BEFORE IT HAD A CALLER, and that is why `prompt` cost a
// builtin and no wiring at all: the seam and the session that owns it were here
// first, and the builtin found a console rather than a reason to re-open the
// argument. `set` and `text` are the two verbs the template language finally
// gives real bodies - the operand grammar the builtin hands over is the language,
// and the parse happens on this side of the boundary because only this side has
// the registry to resolve a module name against.

class prompt_console_impl final : public runtime::prompt_console {
public:
	prompt_console_impl(ui::prompt::engine& engine, const prompt_source* zsh) noexcept
		: _engine(&engine), _zsh(zsh) {}

	void module_names(tl::vector<tl::small_string>& into) const override {
		_engine->module_names(into);
	}

	outcome clear(surface which) override {
		_engine->clear(surface_of(which));
		return outcome::ok;
	}

	outcome use_default(surface which) override {
		_engine->use_default(surface_of(which));
		return outcome::ok;
	}

	// The parse-and-swap, one call over. The atomicity the runtime's declaration
	// promises is the engine's to keep and it keeps it: a refusal leaves the
	// surface exactly as it was, and what comes back here is only the sentence to
	// print.
	outcome set(surface which, std::string_view template_text, tl::small_string& error_out) override {
		return _engine->set_template(surface_of(which), template_text, error_out)
			? outcome::ok
			: outcome::bad_template;
	}

	// The remembered SOURCE, not a walk of the elements: see the declaration in
	// builtins.h for why that door stays closed.
	void text(surface which, tl::small_string& out) const override {
		out.assign(_engine->template_text(surface_of(which)));
	}

	// The default is `lesh` however it came to be there: nothing configured, unless
	// zsh's variables have the prompt (ADR-0021), or its text set again.
	bool theme(tl::small_string& name, bool& own) const override {
		name.assign(_engine->theme());
		own = _engine->own_theme();
		if (!name.empty())
			return true;
		own = false;
		name.assign("lesh");
		return _engine->configured()
			? _engine->template_text(ui::prompt::surface_id::left) == ui::prompt::kDefaultLeftTemplate
			: _zsh == nullptr || !_zsh->chosen();
	}

private:
	// TWO ENUMS, TRANSLATED HERE. The runtime's `surface` cannot BE the engine's
	// `surface_id` without the runtime including a `ui/` header, which is the
	// link this whole arrangement exists to prevent; so the mapping is three lines
	// at the one point that legitimately sees both.
	[[nodiscard]] static ui::prompt::surface_id surface_of(surface which) noexcept {
		return which == surface::continuation ? ui::prompt::surface_id::continuation
		                                      : ui::prompt::surface_id::left;
	}

	ui::prompt::engine* _engine;
	const prompt_source* _zsh;
};

// ---------------------------------------------------------------------------
// The visited directories, from the other side of the boundary (#251)
// ---------------------------------------------------------------------------

// What the `directory_picker` action runs (#251): the `zi` builtin, by name,
// through the door `bind -x` uses - which takes only functions, and this one
// builtin as well, so that the action is `zi` and not a second copy of it.
constexpr const char* kDirectoryPickerCommand = "zi";

// What the `edit_command_line` action asks the host to run (#374): not a
// function, and no name a function can have, so a user's own
// `edit-command-line` - zsh's autoloaded one, written against zle - is never
// what runs. `session::run_function` answers it in C++.
constexpr std::string_view kEditCommandLine = "\x01lesh edit-command-line";
// Ctrl-D on an empty line under `set -o ignoreeof`: zsh's notice, printed
// from the shell side as a bound function's output is, so the line redraws.
constexpr std::string_view kIgnoredEof = "\x01lesh ignored-eof";
// And with background jobs: whether it leaves is the shell's to say (#460).
constexpr std::string_view kLeaveWithJobs = "\x01lesh leave-with-jobs";
// The keys of `dirhistory` (#539).
constexpr std::string_view kDirectoryMoves[] = {
	"\x01lesh directory back", "\x01lesh directory forward", "\x01lesh directory parent",
	"\x01lesh directory child"};

[[nodiscard]] std::uint64_t unix_seconds() noexcept {
	return static_cast<std::uint64_t>(std::time(nullptr));
}

// `fc`'s door onto the session's history (#274), and `leshper import atuin`'s
// still: the import is handed on to the console `src/main.cpp` installed
// before the session started, which this one stands in front of for the
// session's life and puts back when it ends.
class history_console_impl final : public runtime::history_console {
public:
	history_console_impl(runtime::history_console* importer, const history_source& history,
	                     history_recorder* recorder, const runtime::shell_state& state) noexcept
		: _importer(importer), _history(&history), _recorder(recorder), _state(&state) {}

	import_result import_atuin(std::string_view path) override {
		if (_importer == nullptr) {
			import_result none;
			none.error = "no history";
			return none;
		}
		return _importer->import_atuin(path);
	}

	// The walk Up reads, so `fc`'s numbering is the order a user sees. The `fc`
	// line itself is pending while it runs, and pending items are not walked.
	void for_each_event_newest_first(
		tl::function_ref<bool(std::string_view)> fn) const override {
		_history->for_each_newest_first(fn);
	}

	void replace_current(std::string_view command) override {
		if (_recorder != nullptr)
			(void)_recorder->replace_pending(command);
	}

	void for_each_record_newest_first(tl::function_ref<bool(const record&)> fn) const override {
		// Times are the store's to know; a provider of the user's has text alone.
		if (static_cast<const history_source*>(_recorder) == _history)
			_recorder->for_each_merged_newest_first([&](const history::merged_entry& one) {
				return fn({{reinterpret_cast<const char*>(one.what.cmd.data()), one.what.cmd.size()},
				           one.what.when, one.what.duration_ms});
			});
		else
			_history->for_each_newest_first([&](std::string_view text) { return fn({text}); });
	}

	[[nodiscard]] std::string_view current() const override {
		return _recorder == nullptr ? std::string_view{} : _recorder->pending();
	}

	void append(std::string_view line) override {
		if (_recorder != nullptr)
			_recorder->append(line, _state->logical_working_directory());
	}

	[[nodiscard]] runtime::history_console* importer() const noexcept { return _importer; }

private:
	runtime::history_console* _importer;
	const history_source* _history;
	history_recorder* _recorder;
	const runtime::shell_state* _state;
};

// `z`'s and `leshper import zoxide`'s door onto the session's directory store:
// the fourth console, verb for verb over `history::directory_store`. Every call
// arrives inside a builtin, so the shell's variables (`$HOME`, `$_ZO_DATA_DIR`,
// `$XDG_DATA_HOME`) are read here, in the window where the shell owns them.
class directory_console_impl final : public runtime::directory_console {
public:
	directory_console_impl(history::directory_store& store, runtime::shell_state& state) noexcept
		: _store(&store), _state(&state) {}

	outcome best(std::span<const std::string_view> words, std::string_view exclude,
	             tl::small_string& out) override {
		history::directory_query question;
		question.words = words;
		question.now = unix_seconds();
		switch (_store->best(question, exclude, out)) {
		case history::jump_outcome::found:
			return outcome::found;
		case history::jump_outcome::only_excluded:
			return outcome::only_excluded;
		case history::jump_outcome::no_match:
			break;
		}
		return outcome::no_match;
	}

	void list(std::span<const std::string_view> words, tl::small_string& out) override {
		history::directory_query question;
		question.words = words;
		question.now = unix_seconds();
		char score[32];
		_store->query(question, [&](std::string_view path, double value) {
			// zoxide's `DirDisplay::with_score`: `{score:>6.1}`, clamped.
			const int n = std::snprintf(score, sizeof(score), "%6.1f ",
			                            std::clamp(value, 0.0, 9999.0));
			out.append(score, static_cast<std::size_t>(n));
			out.append(path);
			out.push_back('\n');
			return true;
		});
	}

	bool import_zoxide(std::string_view path, tl::small_string& line) override {
		tl::vector<tl::small_string> candidates;
		if (!path.empty()) {
			// A directory is zoxide's data directory; anything else is the file.
			struct ::stat st{};
			const tl::small_string given{path};
			if (::stat(given.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
				candidates.push_back(given + "/db.txt");
				candidates.push_back(given + "/db.zo");
			} else {
				candidates.push_back(given);
			}
		} else {
			candidates = history::zoxide_database_candidates(variable("_ZO_DATA_DIR"),
			                                                 variable("XDG_DATA_HOME"),
			                                                 variable("HOME"));
		}

		tl::small_string file;
		tl::small_string bytes;
		for (const tl::small_string& candidate : candidates) {
			bytes.clear();
			if (!read_file(candidate, bytes))
				continue;
			file = candidate;
			break;
		}
		if (file.empty()) {
			line = "no zoxide database found";
			if (!candidates.empty()) {
				line += " (looked for ";
				line += candidates.front();
				line += candidates.size() > 1 ? " and others)" : ")";
			}
			return false;
		}

		tl::vector<history::imported_directory> rows;
		std::size_t unreadable = 0;
		if (file.ends_with(".zo")) {
			if (!history::parse_zoxide_binary(
				    std::as_bytes(std::span<const char>{bytes.data(), bytes.size()}), rows)) {
				line = file + ": not a zoxide database this lesh can read (db.zo version 3)";
				return false;
			}
		} else {
			history::parse_zoxide_text(bytes, rows, unreadable);
		}

		const history::directory_import_report report = _store->import(rows, variable("HOME"));
		line = "zoxide: ";
		line += tl::decimal{report.read + unreadable};
		line += " directories from ";
		line += file;
		line += ": ";
		line += tl::decimal{report.added};
		line += " new, ";
		line += tl::decimal{report.raised};
		line += " raised, ";
		line += tl::decimal{report.unchanged};
		line += " unchanged, ";
		line += tl::decimal{report.skipped + unreadable};
		line += " skipped";
		return true;
	}

	// `zi` (#251). The words are the picker's initial query, joined as typed;
	// the list is the editor's picker over LESH_PICKER_DIRECTORIES, which
	// `editor_host` answers from this same store, opened by the loop as a
	// nested read; the choice comes back through the host, never the buffer.
	pick_outcome pick(std::span<const std::string_view> words, tl::small_string& out) override {
		if (_loop == nullptr || _host == nullptr)
			return pick_outcome::no_terminal;
		// zoxide's `--exit-0`: words that match nothing end `zi` with "no match
		// found" rather than an empty list - and so does an empty store.
		history::directory_query question;
		question.words = words;
		question.now = unix_seconds();
		tl::small_string first;
		if (_store->best(question, {}, first) == history::jump_outcome::no_match)
			return pick_outcome::no_match;

		_query.clear();
		for (const std::string_view word : words) {
			if (!_query.empty())
				_query.push_back(' ');
			_query.append(word);
		}
		tl::small_string stale;
		(void)_host->take_directory_choice(stale);
		switch (_loop->pick(LESH_PICKER_DIRECTORIES, _query, "> ")) {
		case event_loop::pick_end::unavailable:
			return pick_outcome::no_terminal;
		case event_loop::pick_end::interrupted:
			(void)_host->take_directory_choice(stale);
			return pick_outcome::cancelled;
		case event_loop::pick_end::closed:
			break;
		}
		return _host->take_directory_choice(out) ? pick_outcome::picked : pick_outcome::cancelled;
	}

	// The loop that draws the list and the host that answers it. Set by the
	// session once both exist; null - a console built by a test - is no
	// terminal.
	void attach_picker(event_loop& loop, editor_host& host) noexcept {
		_loop = &loop;
		_host = &host;
	}

private:
	[[nodiscard]] std::string_view variable(std::string_view name) const {
		std::string_view value;
		return _state->lookup(name, value) ? value : std::string_view{};
	}

	history::directory_store* _store;
	runtime::shell_state* _state;
	event_loop* _loop = nullptr;
	editor_host* _host = nullptr;
	tl::small_string _query;
};

// ---------------------------------------------------------------------------
// The session
// ---------------------------------------------------------------------------

// The shell's half of ADR-0011's two roles, and the owner of everything an
// interactive shell has that a non-interactive one does not.
//
// ONE THREAD SINCE #201. This was the SHELL thread's half, and `run` below
// spawned the loop's thread and then served its three slots on this one; the
// loop runs on this thread now and reaches the shell by calling the two methods
// below. What is left of the split is the two ROLES, which is all it ever bought:
// the shell owns `shell_state` and the loop owns editor state and the terminal,
// and they take turns rather than taking locks.
//
// ONE OBJECT, so that ADR-0007 is answered by its destructor: the loop (and with
// it the scheduler and both reactor fibers), the two reactor contexts, the signal
// hub and the four adapters all die together and in the reverse order they were
// built. Nothing
// here is a global and nothing is leaked on any exit path, which is what lets
// the leak gate expect zero.
class session final : public shell_side {
public:
	session(runtime::shell_state& state, tl::buffer_pool& pool, const provider_bundle& providers,
	        int in, int out, prompt_extension_installer install_extensions);

	~session() override;

	session(const session&) = delete;
	session& operator=(const session&) = delete;

	[[nodiscard]] int run(std::string_view rc_path, const lua::locations* lua);

	// --- shell_side (A-5), called by the loop, on this thread ----------------

	std::int32_t execute(std::string_view line) override;
	std::int32_t port_call(std::string_view code) override;
	std::int32_t run_function(std::string_view name) override;
	// The probe's host and depth into the builtin context (#410, #433).
	void terminal_probed(const terminal_caps& caps) override {
		_state.set_terminal_probe(static_cast<std::uint8_t>(caps.host), caps.truecolor);
	}
	// `term_caps` and `color_scheme` (#410), at the prompt: `$?` is the last
	// command's before and after, whatever a handler ran.
	[[nodiscard]] bool terminal_hooked(std::uint32_t event) const override {
		return _state.hooked(event);
	}
	[[nodiscard]] std::uint64_t last_duration_ms() const override { return _last_duration_ms; }
	bool job_news(tl::string& out) override;
	void terminal_event(std::uint32_t event, std::int32_t status) override {
		if (!_state.hooked(event))
			return;
		lesh_hook_event ev{};
		ev.event = event;
		ev.status = status;
		const int kept = _state.last_status();
		_state.run_hooks(ev);
		_state.set_last_status(kept);
	}
	// zsh's `edit-command-line` (#374), run where `run_function` runs a bound
	// function: the terminal handed back and `$BUFFER` live.
	std::int32_t edit_command_line();

	// --- what the loop reads, between calls ---------------------------------

	[[nodiscard]] const syntax_layer& syntax() const noexcept { return *_providers.syntax; }

	// Set by the `cancel_line` action, read and cleared by `execute` - which the
	// loop calls the moment the action returns, on this thread.
	void note_cancel() noexcept { _cancelled = true; }
	[[nodiscard]] bool line_given_up() const noexcept override { return _given_up != 0; }
	[[nodiscard]] bool given_up_by_ctrl_c() const noexcept override {
		return _given_up == 0 || _given_up == 128 + SIGINT;
	}
	void keep_line() noexcept override { _given_up = 0; }

private:
	void register_line_actions();
	static void bind_line_keys(void* self, std::string_view name, leshper::keymap& into);
	// THE NAMES OF `lesh.plugins` WITHOUT ALIASES (#539). Their keys come and go with
	// them, and leave alone what the user bound or took away, before or after.
	static void bind_plugin_keys(leshper::keymap& into, std::string_view name, std::uint16_t on,
	                             std::uint16_t was);
	void plugins_changed(std::uint16_t was);

	// Abbreviations (#383). The editor asks about every word that a key ends, but only
	// while there are some.
	void abbreviations_changed();
	static void bind_abbreviation_keys(leshper::keymap& into, bool on);
	static bool expand_word(void* self, std::string_view text, std::size_t end,
	                        leshper::registry::word_expansion& into);
	[[nodiscard]] bool expand_abbreviation(std::string_view text, std::size_t from, std::size_t to,
	                                       leshper::registry::word_expansion& into);
	// The word at the cursor of `_accept_scratch`, there and in the line.
	std::int32_t expand_at_cursor(lesh_editor* editor);
	static std::int32_t expand_abbreviation_here(lesh_editor* editor, const lesh_invocation* how,
	                                             void* self);
	static std::int32_t insert_space(lesh_editor* editor, const lesh_invocation* how, void* self);
	void read_option_arrows();
	void color_man(tl::vector<tl::string>& into);
	template <int Way>
	static std::int32_t move_directory(lesh_editor* editor, const lesh_invocation* how, void* self);
	std::int32_t move_to_directory(std::string_view which);
	void refresh_prompt();
	// Its two halves: what every way out of a command settles, and the prompts.
	void command_boundary();
	void render_prompt() override;
	void before_exec() noexcept override;
	void show_prompt();
	void settle_right_prompt();
	void fill_prompt_facts();
	void reconcile_prompt_timer();
	// The prompt's question to git (#515): the next run of it, what a run said, and
	// the end of it.
	void ask_git();
	void take_git(const lua::run_outcome* outcome);
	void render_prompt_facts();
	void drop_stray_marks();
	void stop_git(bool hidden = true);
	void kill_git(bool hidden = true);
	void hide_git_child();
	static tl::small_string temporary_directory(const void* self);
	void source_rc(std::string_view path);
	// Scores a visit when the logical `$PWD` is not the one the last boundary
	// saw (#251).
	void note_working_directory();
	// `periodic` and `periodic_functions` (#368): before a prompt, once $PERIOD
	// seconds have passed since they last ran.
	void run_periodic();
	// A zsh hook function and its Array. An error in one ends the hooks after it,
	// as in zsh, and never the session.
	void run_hook(runtime::shell_state::hook_function which,
	              std::span<const std::string_view> args = {}) {
		_state.run_hook(which, args);
		_executor.end_abort();
	}
	// `precmd`: the function, its Array, then the Lua subscribers, before a prompt.
	void before_prompt(int status, std::uint64_t duration_ms);
	// bash's $PROMPT_COMMAND (#469), in its preset only.
	[[nodiscard]] bool has_prompt_command() const;
	// THE EDITOR'S SETTINGS (#262), brought in line with `set -o` at a command
	// boundary: the highlighter and the autosuggester registered or unregistered
	// as `highlight` and `autosuggest` say, and the mode `vi` or `emacs` selects.
	// Steady state is three bool compares and a mode compare; nothing allocates.
	void apply_editor_settings();
	// THE HISTORY'S SETTINGS (#262): `$SAVEHIST` as the store's save limit, and
	// `$LESH_HISTDIR` as where it lives, opening or re-targeting both stores.
	// Nothing until the startup files have run; after that, one integer
	// compare when neither variable was written.
	void apply_history_settings();
	void apply_word_chars();
	// TERM, COLORTERM and NO_COLOR as the terminal's colour depth (#377),
	// recomputed when one was written. One integer compare when none was.
	void apply_terminal_settings();
	// Opens both stores in `_history_dir`, now.
	void open_history();
	// The owed first open (#356), if it is still owed: for whatever needs the
	// history before the idle work has run.
	void ensure_history_open();
	// The history's directory watch, attached to the loop for the recorder's
	// current descriptor (re-attached after each open).
	void attach_history_watch();

	// The composer's door to `shell_state`, for the `env` module. A trampoline
	// because `prompt::state` carries a C function pointer and a context - it is
	// the shape the ABI hands a module, and the C++ side uses the same one rather
	// than a second.
	//
	// SHELL SIDE ONLY. `fill_prompt_facts` installs it and the tick path takes
	// it away again; see `prompt_tick`.
	static bool prompt_variable(const void* ctx, std::string_view name,
	                            std::string_view& out);

	// The three line-reading actions, RUN INSIDE THE LOOP'S DISPATCH.
	//
	// REGISTERED IN THE UI LAYER rather than in builtin_actions.cpp, and the
	// reason is their userdata: each needs the session - the syntax layer for
	// F-35, the cancel flag for #98 decision 3 - where the ten built-ins are
	// pure editor verbs registered with a null context because they have none to
	// need. They still cross through `lesh_action_register` and by no other
	// route (A-11), so a user rebinding `accept_line` replaces one of these
	// exactly as it replaces any other.
	static std::int32_t accept_line(lesh_editor* editor, const lesh_invocation* how, void* self);
	static std::int32_t cancel_line(lesh_editor* editor, const lesh_invocation* how, void* self);
	static std::int32_t end_of_file(lesh_editor* editor, const lesh_invocation* how, void* self);

	// `copy_to_clipboard`: the active region, else the whole buffer, to the
	// system clipboard (OSC 52). `copy_kill_to_clipboard`: the last kill.
	// Here and not in builtin_actions.cpp because the writer is the loop's.
	static std::int32_t copy_to_clipboard(lesh_editor* editor, const lesh_invocation* how,
	                                      void* self);
	static std::int32_t copy_kill_to_clipboard(lesh_editor* editor, const lesh_invocation* how,
	                                           void* self);

	// zsh's `insert-last-word` and `copy-prev-shell-word` (#418). Here because a
	// word is the shell's, and the first reads the history.
	static std::int32_t insert_last_word(lesh_editor* editor, const lesh_invocation* how,
	                                     void* self);
	static std::int32_t copy_previous_shell_word(lesh_editor* editor, const lesh_invocation* how,
	                                             void* self);
	// `sudo` before the line or away from it (#418), on no key until
	// `lesh.plugins{ "sudo" }` gives it Esc Esc.
	static std::int32_t toggle_sudo(lesh_editor* editor, const lesh_invocation* how, void* self);

	// The prompt's own wake, dispatched by the loop's timer topic (#129's
	// `lesh_timer_start`, §6.10's tick). A fourth action for the same reason the
	// three above are here: it needs the session.
	static std::int32_t prompt_tick(lesh_editor* editor, const lesh_invocation* how, void* self);

	// THE IDLE WORK (#356), one step per call, on the loop's idle fiber after a
	// prompt is on the screen: the history's first open, then the `$PATH` warm
	// the command boundary owed. True
	// when nothing is left. Reads `$PATH` through `_knowledge`, because it runs
	// at the prompt and not inside `execute`.
	static bool idle_step(void* self);

	runtime::shell_state& _state;
	const provider_bundle& _providers;
	runtime::tree_walking_executor _executor;
	// THE PROCESS'S ONE `lua_State`, owner and all (#258, ADR-0012). Empty unless
	// `run` was given Lua locations; built there, before init.lua, and AFTER the
	// executor in this list so it is destroyed first - `lua_close` while the
	// executor its `lesh.cmd` re-enters still exists (ADR-0007).
	// THE COMPLETION PROVIDER REGISTRY (#308) and the verbs Lua registers into
	// it through. DECLARED BEFORE `_lua`, so it outlives the Lua runtime whose
	// destructor takes its registrations back out of it.
	provider_registry _completion_providers;
	lua::complete_abi _complete_abi;
	std::optional<lua::runtime> _lua;
	// `leshper lua reload` (#277): the console that reaches `_lua`, installed
	// with it and declared after it, so it is gone - and the console it
	// replaced is back - before `_lua` is.
	std::optional<lua_reload_console> _lua_console;
	// ADR-0009's tripwire (#151), DECLARED BEFORE THE ADAPTER AND THE LOOP
	// because both borrow it: the loop raises it around the `execute` and
	// `port_call` calls it makes below, and the adapter asserts it is down on
	// every read. One flag, so the two cannot be talking about different windows.
	shell_executing_flag _executing;
	shell_state_knowledge _knowledge;
	// WHAT EITHER OF THE NEXT MAY ASK of a file that may not answer (#474).
	slow_paths _slow{&_knowledge};
	// THE DIRECTORY CACHE (#249): the `$PATH` directories and the directories
	// Tab lists, each kept until a file watch says its entries changed. The
	// completer's walks and the highlighter's "is `gi` a command" both read
	// through it, so it is declared before both. `refresh_prompt` - the end of
	// every command this session runs - is its command boundary.
	directory_cache _directories;
	// THE LINE'S ONE PARSE (#455), read by the completer, the highlighter and
	// whoever subscribes. Declared before all of them and before the loop, whose
	// registry holds its reactor.
	line_context _lines;
	// --- The completer, and the one door the editor has ----------------------

	// THE SAME ADAPTER THE HIGHLIGHTER'S TOKENS READ THROUGH (#139, direct since
	// #151). There is one statement anywhere in this tree of what the editor may
	// see of `shell_state`, and both readers go through it.
	//
	// #139 put a `name_source` and a round trip on the actor between these two
	// lines; the owner's reading of ADR-0009 removed the need. `complete` is
	// called from inside an action, dispatched by the loop; the only writers are
	// `execute` and `port_call`, both of which the loop CALLS and is therefore not
	// inside while it dispatches. So while this call runs, nothing is executing -
	// and `_executing` above is what says so out loud if that ever stops being
	// true.
	shell_completer _completer;
	function_completions _functions{_state, _executor};
	// What is used most, for the order it lists things in (#461). Empty until the
	// first completion.
	completion_usage _usage;

	// THE ONE DOOR THE EDITOR HAS (#168 Phase B, `leshper/host.h`).
	//
	// It replaces two borrowed pointers on the registry, `knowledge` and
	// `completion`, which were the same idea said twice: the editor asking the
	// side that knows the shell a question it cannot answer itself. It answers
	// `lesh_request_command_kind` inside a reactor's slice and carries out
	// `want_completion` inside the loop's dispatch.
	//
	// DECLARED HERE AND NOT AT THE BOTTOM, which is the same lifetime rule the
	// loop is placed by: the loop stamps this on every token it mints for the
	// shell-state reactor and the registry it owns holds a borrowed pointer to
	// it, and members die in reverse - so it has to outlive the loop. The two IT
	// borrows are the two lines above it.
	editor_host _host;

	owned_highlighter _highlighter{&_lines};
	owned_autosuggester _autosuggester;
	// THERE IS NO WORKER POOL (#202). The four helper threads, their arenas, their
	// latest-wins slots and the completion queue that carried their answers back
	// are gone: both reactors are fibers in the loop's own scheduler, so this
	// process has one thread. What the two contexts above still own is what they
	// always owned - the highlighter's parse arena and the autosuggester's history
	// source - and the loop is what runs them.
	signal_hub _signals;
	// DECLARED BEFORE THE LOOP: the registry the loop owns holds a borrowed
	// pointer to this engine (see the constructor), and members die in reverse -
	// so the loop, and the registry with it, has to go first.
	ui::prompt::engine _prompt_engine;
	prompt_facts _prompt_facts;
	prompt_git _prompt_git;
	// For the prompt's question to git and the completion's.
	git_stand_ins _stand_ins{_slow.table(), &session::temporary_directory, this};
	bool _git_anew = true;  // a command ran since git was asked
	bool _no_repository = false;  // the branch's module found none in this frame
	// AND THE LOOP LAST OF THE BIG THREE (#201). The actor used to be declared on
	// the line above this one, because `~event_loop` recycled the pooled messages
	// back into the channel the actor owned; there is no channel and no actor, and
	// what is left of that rule is what everything above is ordered by - the loop
	// borrows the host, the engine, the pool and the hub, so it must die first,
	// which means being declared last.
	event_loop _loop;
	// THE RUNTIME'S HOST (#208). Declared after the loop it points at and
	// therefore destroyed before it; installed on `shell_state` in the
	// constructor and taken away again in the destructor, because a `shell_state`
	// outlives the session that borrowed it and a dangling host would be worse
	// than no host at all.
	loop_cooperation _cooperation;
	std::optional<leshper_binding_console> _console;
	std::optional<prompt_console_impl> _prompt_console;
	// `z`'s door (#251); empty when the bundle has no directory store.
	std::optional<directory_console_impl> _directory_console;
	std::optional<history_console_impl> _history_console;
	// The logical `$PWD` the last command boundary saw - zoxide's
	// `__zoxide_oldpwd`. Seeded by the first boundary, which scores nothing: the
	// directory a shell starts in is not a visit, as it is not to zoxide's hook.
	tl::small_string _visited_pwd;
	bool _visited_seeded = false;
	// The `chpwd` event's `old`, copied before `_visited_pwd` moves on (#260).
	tl::small_string _previous_pwd;
	// `dirhistory` (#539): null until it is turned on.
	tl::unique<directory_trail> _trail;
	bool _option_arrows = false;
	runtime::shell_state::pack_host _pack_host;
	// When `periodic` last ran (#368), in seconds; zero before the first run.
	std::int64_t _periodic_at = 0;

	bool _cancelled = false;
	// What `insert_last_word` put into the line, for the press after it: that one
	// takes the word away again and goes a command further back.
	struct last_word {
		tl::small_string text;
		std::size_t end = 0;        // the cursor it left
		std::size_t entries = 0;    // how far back it went
	};
	last_word _last_word;
	int _given_up = 0;  // the status of a trap that gave the line up
	// Scratch for the accept action, and scratch for the prompt. Members so
	// neither path allocates once the session is warm.
	//
	// One for each of zsh's four prompts: `show_prompt` copies them all.
	tl::small_string _accept_scratch;
	tl::small_string _prompt_left_scratch;
	tl::small_string _prompt_continuation_scratch;
	tl::small_string _prompt_right_scratch;
	tl::small_string _prompt_right_continuation_scratch;

	// Whether the engine is the surface the loop is showing - the precedence rule's
	// answer, cached rather than re-asked. `refresh_prompt` is the only writer and
	// `prompt_tick` the only other reader, which is the SAME serialization every
	// other option write here has (ADR-0011): the write happens inside the
	// `execute` the loop called, and the read happens on a later turn - a
	// sequence rather than a handshake, because there is one thread. Cached rather than
	// recomputed because recomputing it on the tick path would mean reading
	// `shell_state` from a timer expiry - legal now, and still the wrong place to
	// re-decide a question `refresh_prompt` owns.
	//
	// TRUE TO BEGIN WITH, and the constructor's `refresh_prompt` settles it before
	// the loop starts.
	bool _engine_owns_prompt = true;
	// And the right side: only a prompt that was set has one (ADR-0021).
	bool _engine_owns_right = false;

	// How long the last command took, measured around `run_input` in `execute`
	// and read by the next `fill_prompt_facts`. The `duration` module's fact, and
	// the shell is the only side that can know it.
	std::uint64_t _last_duration_ms = 0;

	// What the prompt timer is armed with, or zero for "nothing armed". The
	// interval is remembered beside the id because reconciliation compares
	// intervals: an unchanged cadence must LEAVE the timer alone, or a spinner
	// would be disarmed and re-armed on every frame and the loop's rearm-from-fire
	// would never get to do its job.
	std::uint64_t _prompt_timer_id = 0;
	std::uint64_t _prompt_timer_interval = 0;
	// What `apply_editor_settings` last applied: whether each built-in reactor is
	// registered, and whether the editor is in vi (#262).
	// Whether the startup files have run, so the history may open; the
	// settings generation last applied; and the directory the stores have open
	// (empty: none).
	bool _history_ready = false;
	std::uint64_t _history_applied = 0;
	// The terminal-settings generation the loop's colour depth answers for
	// (#377). Starts at the generation an unwritten shell has, which the
	// startup read already answers.
	std::uint64_t _terminal_applied = 0;
	tl::small_string _history_dir;
	// The first open, owed to the idle work (#356); whether any open has run;
	// whether `_history_dir` is one the user named, for the one warning.
	bool _history_open_owed = false;
	bool _history_opened = false;
	bool _history_dir_named = false;
	// Whether that directory is on a server, which is asked before a write (#477).
	bool _history_gated = false;
	bool _highlighting = false;
	bool _suggesting = false;
	bool _vi = false;
	bool _ignore_eof = false;
	// Leaving with background jobs (#460). `_has_jobs` is for Ctrl-D, which is
	// answered inside the loop's dispatch and asks the shell nothing.
	bool _has_jobs = false;
	bool _warned_of_jobs = false;
	bool stays_for_jobs();
	[[gnu::cold]] std::string_view expand_typed_line(std::string_view line, std::string_view& runs,
	                                                 tl::string& run, tl::string& shown);
	bool record_line(std::string_view line);
	bool typed_line_is_complete(std::string_view line);
	bool leaves();
	bool leave_jobs();

};


// The loop's options, built once. A function rather than an initializer list in
// the member init, because half of it is environment reading and the ctor is
// already long enough.
loop_options options_for(const provider_bundle& providers, bool manage_terminal) {
	loop_options options;
	if (providers.prompt != nullptr) {
		providers.prompt->left(options.prompt);
		providers.prompt->continuation(options.continuation);
	}
	// #97 decision 2, "assume first": the trivial environment reads and nothing
	// else. Never terminfo, and no startup query that is WAITED for - a DA1
	// round trip with a timeout is a latency tax on everyone. The one query
	// there is, #278's keyboard protocol, is asked at the first prompt and its
	// answer taken whenever it arrives (`event_loop::enter_read`).
	//
	// THE FIRST ANSWER ONLY (#377): a later write of any of the three in the
	// shell is a write hook, and `apply_terminal_settings` recomputes from the
	// shell's own values at the next command boundary.
	options.capabilities = leshper::terminal_capabilities::from_env(
		std::getenv("TERM"), std::getenv("COLORTERM"), std::getenv("NO_COLOR"));
	options.manage_terminal = manage_terminal;
	// HOW AN ACCEPTED LINE IS RUN (#208). The fiber by default; `LESH_EXECUTION=
	// inline` picks the direct call, which is the shell exactly as it ran before
	// this ticket.
	//
	// AN ENVIRONMENT KNOB AND NOT A BUILD FLAG, for two reasons that are the same
	// reason: the pty tests exec the real binary and must be able to drive both
	// paths through it, and the inline path is the recorded fallback if a fiber
	// stack ever turns out to be the wrong place to fork from - a user who hits
	// that needs a way out that is not a rebuild. Anything other than `inline` -
	// including the variable being absent, which is the ordinary case - is the
	// fiber.
	if (const char* how = std::getenv("LESH_EXECUTION");
	    how != nullptr && std::string_view{how} == "inline")
		options.execution = execution_mode::inline_;
	return options;
}

namespace {

// Why a `LESH_COLOR_*` or chrome value is refused, or null: the theme spec
// grammar for a colour, the chrome grammar for the four chrome variables.
// Worded into thread-local storage the refusal copies at once.
const char* ui_setting_refusal(std::string_view name, std::string_view value) {
	thread_local char why[96];
	for (const std::string_view chrome : leshper::chrome_variables) {
		if (name != chrome)
			continue;
		leshper::chrome_parse_error error;
		if (leshper::check_chrome_setting(value, &error))
			return nullptr;
		std::snprintf(why, sizeof why, "at byte %zu: %.*s", error.at + 1, static_cast<int>(error.why.size()),
		              error.why.data());
		return why;
	}
	const leshper::theme_spec_parse parsed = leshper::parse_theme_spec(value);
	if (parsed.ok)
		return nullptr;
	std::snprintf(why, sizeof why, "not a style (at byte %zu)", parsed.error_at + 1);
	return why;
}

} // namespace

session::session(runtime::shell_state& state, tl::buffer_pool& pool,
                 const provider_bundle& providers, int in, int out,
                 prompt_extension_installer install_extensions)
	: _state(state),
	  _providers(providers),
	  _executor(pool, state),
	  _knowledge(state, &_executing),
	  _completer(&_knowledge, _directories),
	  // #94's `Completer` override point, filled (#139). The bundle's field wins
	  // when a caller supplied one - which is what makes it an override point and
	  // not a hard-wired provider - and the session's own trio is the default.
	  _host(&_knowledge,
	        providers.completion != nullptr ? providers.completion : &_completer,
	        &_directories),
	  _autosuggester(providers.history),
	  _loop(loop_fds{in, out}, options_for(providers, true)),
	  _cooperation(_loop) {
	// THE UI SETTINGS' ONE VALIDATOR (#381 follow-up): `LESH_COLOR_*` and the
	// chrome variables refused at assignment, in the grammar the loop reads.
	_state.set_ui_setting_check(&ui_setting_refusal);

	// UP/DOWN'S HISTORY (#253): the same read side the autosuggester walks, so
	// the two agree on the order.
	_host.set_history(providers.history);

	// THE SHIPPED EXTENSION SET, ON THE ENGINE THAT WAS JUST BUILT (#163),
	// THROUGH A HOOK THIS LAYER CANNOT NAME ITSELF (#164).
	//
	// FIRST THING, and the reason is precedence rather than taste: everything
	// below this - `use_default`, `source_rc`, the first paint - may name a
	// prompt module, and a module registered afterwards would be one a template
	// set before it could not resolve. The engine's constructor seeds the seven
	// built-ins; this is where the ones lesh ships on top of them arrive, and
	// leshper itself never learns their names.
	//
	// INDIRECT, because leshnici is ABOVE this layer: `lesh_ui` links
	// `lesh_leshper` and `lesh_runtime` and nothing else, so
	// `install_prompt_modules` is a name only `main.cpp` may say. Null - what
	// every unit test passes - is what makes an engine built by a test a bare
	// one: `{git}` on it is an unknown module, refused at `set`.
	if (install_extensions != nullptr)
		install_extensions(_prompt_engine);

	// The EXIT trap belongs to the session and not to the first line of it. See
	// tree_walking_executor::defer_exit_trap; `run` runs it on the way out.
	_executor.defer_exit_trap(true);

	// THE EDITING CONTEXT IS THE STATE'S. editor.cpp dispatches through
	// `context_of(state)`, so the registries the loop attaches and the registries
	// a keystroke reaches have to be the same object - and they are, because this
	// asks the loop's own editor state for its context rather than building a
	// second one beside it.
	leshper::editing_context& context = context_of(_loop.editor());
	// The ten built-in actions and the three default keymaps are the context's
	// constructor's; what is added here is everything that needs a shell.
	// The highlighter and the autosuggester, unless `set +o highlight` or `set +o
	// autosuggest` came first (#262). Registered here rather than at the first
	// boundary so the order is the one it was: below everything a binding registers.
	apply_editor_settings();
	register_line_actions();
	context_of(_loop.editor()).keymaps().set_host_keys(&bind_line_keys, this);
	_pack_host = {this,
	              [](void* self, std::uint16_t was) { static_cast<session*>(self)->plugins_changed(was); },
	              [](void* self, tl::vector<tl::string>& into) {
		              static_cast<session*>(self)->color_man(into);
	              },
	              [](void* self) { static_cast<session*>(self)->abbreviations_changed(); }};
	_state.set_pack_host(&_pack_host);
	if (_state.abbreviations() != nullptr)
		abbreviations_changed();
	// THE HOST, LENT TO THE REGISTRY (#135, #139, re-seated by #168 Phase B).
	// `knowledge` and `completion` were two borrowed pointers here; they are one
	// now, on the same terms - null would be "no host attached", the owner
	// outlives the registry, and it is the route every `lesh_request_command_kind`
	// and every `lesh_complete` takes out of the editor.
	context.actions().host = &_host;
	// THE PROVIDER REGISTRY (#308): an argument's Tab asks it first.
	_completer.set_providers(&_completion_providers);
	_completer.set_lines(&_lines);
	_completer.set_usage(&_usage);
	_completer.set_slow(&_slow);
	_completer.set_functions(&_functions);
	_directories.set_slow(&_slow);
	_host.set_slow(&_slow);
	_usage.attach(providers.history, providers.directories);
	_usage.on_work([](void* self) noexcept { static_cast<session*>(self)->_loop.owe_idle_work(); },
	               this);
	// Its reactor is there once somebody subscribes (#455); nobody does yet.
	_lines.attach(&context.actions());
	_completion_providers.set_editor_registry(&context.actions());
	_complete_abi = make_complete_abi(_completion_providers);
	// The highlighter checks a Lua builtin's arguments against its spec (#422).
	highlighter_set_specs(
		_highlighter.get(),
		[](void* r, std::string_view name) -> const spec::command_spec* {
			return static_cast<const provider_registry*>(r)->builtin_spec(name);
		},
		&_completion_providers);
	// §6.10's engine, lent to the registry the same way and on the same terms:
	// BORROWED, null when there is no session, and the route every
	// `lesh_prompt_*` verb takes into the composer. A binding that registers a
	// prompt module reaches this object and no other.
	// THE OPAQUE SLOT (#170). The registry declares it `void* host_prompt` and
	// does not name the type; `ui/prompt/abi.h`'s verbs cast it back, and this is
	// the one place it is filled in.
	context.actions().host_prompt = &_prompt_engine;

	_console.emplace(context);
	_console->read_shell(_state);
	_console->tell(_loop.editor_console());
	_loop.attach_widgets(&*_console);
	// `bind` reaches the keymaps through here and by no other route, and only for
	// as long as this session lives (#118, #134).
	_state.set_binding_console(&*_console);

	_prompt_console.emplace(_prompt_engine, _providers.prompt);
	// And the prompt's console, which `prompt` reaches through and by no other
	// route (#157) - see the class above.
	_state.set_prompt_console(&*_prompt_console);

	// And the history's (#274), which `fc` reads and `leshper import atuin`
	// still reaches through, handed on to whatever was installed before.
	if (providers.history != nullptr) {
		_history_console.emplace(_state.history(), *providers.history, providers.recorder, _state);
		_state.set_history_console(&*_history_console);
	}

	// And the visited directories' (#251), which `z` reaches and nothing else.
	if (providers.directories != nullptr) {
		_directory_console.emplace(*providers.directories, _state);
		_state.set_directory_console(&*_directory_console);
		// And `zi`'s list (#251): the host answers the directory source from the
		// same store, and the loop draws it.
		_host.set_visited(providers.directories);
		_directory_console->attach_picker(_loop, _host);
	}

	// And the editor's (#186): `$BUFFER` and friends, answered by the loop's
	// console - open only while a `bind -x` function runs, so every other read
	// of them in this shell is unset and every other write is "not editing".
	_state.set_editor_console(&_loop.editor_console());
	// The builtin context's terminal size follows SIGWINCH (#433).
	_state.set_resize_counter(_signals.resize_counter());

	_loop.attach_registry(context.actions());
	// THE SHELL, AND WHAT IT KNOWS, AND THE TRIPWIRE, in one call (#201). All
	// three used to be `shell_actor`'s constructor arguments; the loop is what
	// calls `execute` and `port_call` now, so the loop is what holds them.
	//
	// AND A FOURTH SINCE #216: the same knowledge, handed to the LOOP ITSELF and
	// not only stamped on reactor tokens through `_host`. The theme's
	// `LESH_COLOR_*` overrides are resolved in `render`, which is the loop's own
	// code with no token in hand, and this is the only route it has to the shell's
	// variables. One object either way - `_host` reads through `_knowledge` too -
	// which is what stops a reactor and the repaint from ever seeing two shells.
	_loop.attach_shell(*this, &_host, &_executing, &_knowledge);
	// What the session leaves for after the prompt (#356): `idle_step`.
	_loop.set_idle_work(&session::idle_step, this);
	// And what a completion leaves for later: the spec cache's writes (#407
	// phase 4), after the frame that answered the Tab, and the questions to git.
	_completion_providers.on_work(
		[](void* self) noexcept { static_cast<session*>(self)->_loop.owe_idle_work(); }, this);
	_completion_providers.git().set_runner(
		[](void* self, const lua::run_spec& spec, git_completion::done_fn done, void* userdata) {
			session& me = *static_cast<session*>(self);
			return me._loop.run_aside(spec, me._state, done, userdata);
		},
		this);
	_completion_providers.git().set_stand_ins(&_stand_ins);
	_completion_providers.docker().set_watch(
		[](void* self, int fd, void (*readable)(void*), void* userdata) {
			event_loop& loop = static_cast<session*>(self)->_loop;
			if (fd >= 0)
				return loop.attach_watch(fd, readable, userdata);
			loop.detach_watch(userdata);
			return true;
		},
		this);
	_completion_providers.on_source_done(
		[](void* self) noexcept { static_cast<session*>(self)->_loop.completion_source_done(); }, this);
	_slow.set_runner(
		[](void* self, const lua::run_spec& spec, slow_paths::done_fn done, void* userdata) {
			session& me = *static_cast<session*>(self);
			return me._loop.run_aside(spec, me._state, done, userdata);
		},
		this);
	_slow.on_work([](void* self) noexcept { static_cast<session*>(self)->_loop.owe_idle_work(); }, this);
	// WHAT WAITED FOR A SERVER is written now, for it has just answered (#477).
	_slow.on_settled(
		[](void* self) {
			session& me = *static_cast<session*>(self);
			if (me._providers.own_history != nullptr)
				me._providers.own_history->write_waiting();
			if (me._providers.own_directories != nullptr)
				me._providers.own_directories->write_waiting();
			while (!me._loop.aside_active() && me._completion_providers.idle_step()) {
			}
		},
		this);
	_slow.on_answer(
		[](void* self, bool completion) noexcept {
			session& me = *static_cast<session*>(self);
			if (completion)
				me._loop.completion_source_done();
			(void)lesh_reactor_wake(&context_of(me._loop.editor()).actions(), "highlighter");
			me._loop.owe_idle_work();
		},
		this);
	// AND THE OTHER DIRECTION (#208): what the RUNTIME may ask of the host. One
	// pointer, never null, reset to the static no-op in every forked child by
	// `enter_subshell` - so a `( )`, a `$( )` and a non-exec pipeline stage each
	// wait with a plain `::waitpid` on their own stack and never call into a
	// scheduler that does not exist in their address space.
	_state.set_cooperation(_cooperation);
	_loop.attach_signals(_signals);
	// THE HISTORY'S DIRECTORY WATCH, as the loop's sixth topic (#195, ADR-0010
	// §Locking and staleness; fish #3565). One `int` and one function pointer:
	// the loop learns that a descriptor exists and that something wants to be
	// told when it is readable, and nothing else - not inotify, not kqueue, not
	// what a history is.
	//
	// THE RECORDER AND NOT THE `history_source`, because the drain MUTATES: it
	// re-maps Tier 1 and publishes a new view, which is a write and belongs to
	// the write-side pointer. A bundle with no recorder (every test, and `vared`)
	// attaches nothing and the topic does not exist, which is exactly right - a
	// memory-only history has no directory to watch.
	//
	// ONE REGISTRATION AMONG SEVERAL since #247: the topic is keyed by consumer,
	// and the recorder is this one's key. A topic that is full refuses, and the
	// history then does what it does without a watch - re-checks on its next
	// action - so the answer is not checked here.
	//
	// AGAIN AFTER EVERY OPEN (#262): the session's own store opens after the
	// startup files and may re-target, and each open is a new descriptor.
	attach_history_watch();
	// #135's door arrives WITH THE SHELL (#151, #201). It is not an attachment of
	// its own, because it is not something the loop knows - it is the shell's own
	// tables, handed over with the shell so that a token minted for the
	// shell-state reactor can find them; see `event_loop`'s note where
	// `attach_shell_knowledge` used to be. One object, and this is what says so: a
	// token minted for the highlighter and a Tab dispatched from a keymap reach
	// the same host.
	LESH_ASSERT(_loop.shell_host() == &_host);
	LESH_ASSERT(context.actions().host == &_host);
	// And #216's, on the same terms: the repaint's read of `LESH_COLOR_*` reaches
	// this session's own state and not a default-constructed nothing.
	LESH_ASSERT(_loop.shell_knowledge_read() == &_knowledge);

	// THE FIRST PAINT, and it needs saying here or the first prompt of every
	// session is the wrong one. `options_for` seeded the loop's options from the
	// provider, which was the whole story while `$PS1` was the default; since the
	// flip it is the fallback, and a shell with no rc file would otherwise paint
	// `$ ` once and go native only after the first command. `source_rc` cannot
	// cover it - it returns immediately when there is no rc to read.
	//
	// AFTER THE CONSOLES AND THE ENGINE, BEFORE `run`. After, because this renders
	// the engine and writes `_loop.options()`, and both have to exist and be wired
	// to the registry the loop attached; before, because `run` sources the rc and
	// then starts the loop, and the loop's first render must find the answer
	// already there. The rc's own `refresh_prompt` still runs after the rc, so a
	// `PS1=` set in `~/.leshrc` takes the surface back before anything is painted.
	//
	// ADR-0009 IS TRIVIALLY SATISFIED HERE: nothing is reading, because the loop
	// is not running yet - `_loop.run()` is one call away, in `run`.
	refresh_prompt();
}

session::~session() {
	_state.set_ui_setting_check(nullptr);
	_state.set_pack_host(nullptr);
	// Before the console dies, and before the context it points into does. A
	// `bind` from a shell whose editor has gone is "no line editor", which is the
	// truth (ADR-0007: the owner takes the view away as it takes the object).
	_state.set_binding_console(nullptr);
	// And the prompt's, before the engine it points at goes. Same rule, same
	// sentence: the owner takes the view away as it takes the object.
	_state.set_prompt_console(nullptr);
	// And the editor's, before the loop that owns it goes.
	_state.set_editor_console(nullptr);
	_state.set_resize_counter(nullptr);
	_state.set_directory_console(nullptr);
	// The history's goes back to the one it stood in front of.
	if (_history_console.has_value())
		_state.set_history_console(_history_console->importer());
	// And the host (#208), by the same rule and with the same sentence - except
	// that here "nothing" is an object rather than a null, because a command
	// boundary happens in every shell and "nobody is waiting for it" is a
	// behaviour. A `shell_state` that outlives this session goes back to being a
	// non-interactive one.
	_state.set_cooperation(runtime::noop_cooperation());
	// The last line may have ended a question to git, and no turn came after it.
	lua::kill_dropped();
}

void session::register_line_actions() {
	// ONE LIST OF NAMES (#316): `session_action_names` (consoles.h) is what a
	// check or a console registers as no-ops, and these are the bodies, in its
	// order - a name added there without a body here, or here without a name
	// there, fails the assertions below rather than a check warning later.
	static constexpr leshper::default_action bodies[] = {
		{".accept_line", &session::accept_line},
		{".cancel_line", &session::cancel_line},
		{".end_of_file", &session::end_of_file},
		// BY NAME, resolved at expiry (see `lesh_timer_start`) - so this
		// registration and the arming are independent, and a user who rebinds
		// `prompt_tick` to their own action gets their own action ticked. That
		// is the same rule a key follows, which is the point of routing the
		// prompt's wake through the action table at all.
		{".prompt_tick", &session::prompt_tick},
		// `zi` as a key (#251), bound to nothing: `bind '<M-c>' directory_picker`.
		// It runs `zi` through `bind -x`'s door, so the line under it is kept,
		// the prompt comes back in the new directory and nothing enters the
		// history - fish's Alt-C, and zoxide's own advice for a key.
		{".directory_picker", [](lesh_editor* editor, const lesh_invocation*, void*) -> std::int32_t {
			return lesh_run_shell_function(editor, kDirectoryPickerCommand);
		}},
		// zsh's `edit-command-line` (#374), through the same door: the editor
		// runs with the terminal, and what it leaves in the file lands as one edit.
		{".edit_command_line", [](lesh_editor* editor, const lesh_invocation*, void*) -> std::int32_t {
			return lesh_run_shell_function(editor, kEditCommandLine.data());
		}},
		// #410's opt-in copies, bound to nothing: OSC 52 through the loop's
		// `write_clipboard`, framed, gated and capped as `lesh.term.clipboard`
		// is. Kill and yank never reach the system clipboard by themselves.
		{".copy_to_clipboard", &session::copy_to_clipboard},
		{".copy_kill_to_clipboard", &session::copy_kill_to_clipboard},
		{".insert_last_word", &session::insert_last_word},
		{".copy_previous_shell_word", &session::copy_previous_shell_word},
		{".toggle_sudo", &session::toggle_sudo},
		{".directory_back", &session::move_directory<0>},
		{".directory_forward", &session::move_directory<1>},
		{".directory_parent", &session::move_directory<2>},
		{".directory_child", &session::move_directory<3>},
		{".expand_abbreviation", &session::expand_abbreviation_here},
		{".insert_space", &session::insert_space},
	};
	static_assert(std::ranges::equal(bodies, session_action_names, [](const leshper::default_action& one, const char* name) {
		              return std::string_view{one.name()} == name;
	              }),
	              "one body per name in session_action_names");
	static constexpr auto index = leshper::index_default_actions(bodies);
	static constexpr leshper::default_action_set set = leshper::default_actions_of(bodies, index);
	leshper::add_default_actions(context_of(_loop.editor()).actions(), set, this);
}

// Called for each default keymap when it is first used (#354).
namespace {

// A key of a name in `lesh.plugins`, in each of the three maps, and what lesh itself
// ships there, which comes back when the name goes.
struct plugin_key {
	std::size_t pack;
	const char* notation;
	std::string_view action;
	std::string_view in_emacs{};
	std::string_view in_vi_insert{};
};
constexpr plugin_key kPluginKeys[] = {
	{runtime::alias_packs::kSudo, "<Esc><Esc>", "toggle_sudo"},
	{runtime::alias_packs::kCopyBuffer, "<C-o>", "copy_to_clipboard"},
	{runtime::alias_packs::kDirHistory, "<A-Left>", "directory_back", "backward_word"},
	{runtime::alias_packs::kDirHistory, "<A-Right>", "directory_forward",
	 "accept_suggestion_or_forward_word", "accept_suggestion_or_forward_word"},
	{runtime::alias_packs::kDirHistory, "<A-Up>", "directory_parent"},
	{runtime::alias_packs::kDirHistory, "<A-Down>", "directory_child"},
};
constexpr std::string_view kPluginMaps[] = {leshper::keymap_registry::emacs,
                                            leshper::keymap_registry::vi_insert,
                                            leshper::keymap_registry::vi_command};

} // namespace

void session::bind_plugin_keys(leshper::keymap& into, std::string_view name, std::uint16_t on,
                               std::uint16_t was) {
	using leshper::keymap;
	for (const plugin_key& one : kPluginKeys) {
		if (((on ^ was) >> one.pack & 1) == 0)
			continue;
		tl::small_string keys;
		if (!leshper::parse_key_notation(one.notation, keys))
			continue;
		const std::string_view shipped = name == leshper::keymap_registry::emacs       ? one.in_emacs
		                                 : name == leshper::keymap_registry::vi_insert ? one.in_vi_insert
		                                                                              : std::string_view{};
		const keymap::entry* const row = into.row_of(keys);
		if ((on >> one.pack & 1) != 0) {
			// One that lesh ships and that is not there was taken away.
			if (row != nullptr ? row->origin == 0 : shipped.empty())
				into.bind(keys, one.action, keymap::by_plugin);
		} else if (row != nullptr && row->origin == keymap::by_plugin) {
			(void)into.unbind(keys);
			into.bind(keys, shipped);
		}
	}
}

void session::plugins_changed(std::uint16_t was) {
	std::uint16_t on = 0;
	for (std::size_t p = 0; p < runtime::alias_packs::kPacks; ++p)
		on = static_cast<std::uint16_t>(on | (_state.pack_is_on(p) ? 1u << p : 0u));
	// A map nobody has used yet gets them when it is filled.
	leshper::keymap_registry& maps = context_of(_loop.editor()).keymaps();
	for (const std::string_view name : kPluginMaps)
		if (leshper::keymap* const map = maps.filled(name); map != nullptr)
			bind_plugin_keys(*map, name, on, was);
	if (!_state.pack_is_on(runtime::alias_packs::kDirHistory))
		_trail.reset();
	else if (_trail == nullptr)
		_trail = tl::make_unique<directory_trail>();
}

// --- Abbreviations (#383) ----------------------------------------------------

// Ctrl-Space puts a space in and expands nothing, as in fish. The user's own binding
// of it stays.
void session::bind_abbreviation_keys(leshper::keymap& into, bool on) {
	using leshper::keymap;
	tl::small_string keys;
	if (!leshper::parse_key_notation("<C-Space>", keys))
		return;
	const keymap::entry* const row = into.row_of(keys);
	if (on && row == nullptr)
		into.bind(keys, "insert_space", keymap::by_plugin);
	else if (!on && row != nullptr && row->origin == keymap::by_plugin)
		(void)into.unbind(keys);
}

void session::abbreviations_changed() {
	const bool on = _state.abbreviations() != nullptr;
	leshper::editing_context& context = context_of(_loop.editor());
	if (on == (context.actions().expand_word != nullptr))
		return;
	context.actions().expand_word = on ? &expand_word : nullptr;
	context.actions().expand_word_data = this;
	for (const std::string_view name : {leshper::keymap_registry::emacs, leshper::keymap_registry::vi_insert})
		if (leshper::keymap* const map = context.keymaps().filled(name); map != nullptr)
			bind_abbreviation_keys(*map, on);
}

// THE TABLE IS ASKED FIRST, with the bytes as typed: only a word that is a name in it
// costs a parse, and the highlighter reads that one when nothing comes of it.
//
// WHERE IT EXPANDS is fish 4.9's, by lesh's grammar: as a command's name, also behind
// what only runs the next word (`command gco`, but not `sudo gco`), and with
// `anywhere` as an argument and as a redirection's file. A name the user quoted in part
// is a word that is spelled differently, and so is none.
bool session::expand_abbreviation(std::string_view text, std::size_t from, std::size_t to,
                                  leshper::registry::word_expansion& into) {
	const runtime::abbreviation_table* const table = _state.abbreviations();
	const std::string_view word = text.substr(from, to - from);
	if (table == nullptr || !table->has(word) || _loop.editing_value())
		return false;
	const line_context::place at = _lines.at(text, to);
	if (at.facts.word.offset != from || at.facts.word.length != word.size())
		return false;
	bool names_command = at.facts.role == syntax::cursor_role::command_name;
	word_list words;
	std::string_view command;
	if (at.facts.role == syntax::cursor_role::argument) {
		line_context::words_before(at.tree, at.facts, words);
		constexpr std::string_view kRunTheNext[] = {"command", "builtin", "exec", "noglob", "nocorrect", "-"};
		std::size_t name = 0;
		while (name < words.size() && std::ranges::find(kRunTheNext, words[name]) != std::end(kRunTheNext))
			++name;
		names_command = name == words.size();
		if (!names_command)
			command = words[name];
	} else if (!names_command && at.facts.role != syntax::cursor_role::redirect_target) {
		return false;
	}
	const runtime::abbreviation* const one = table->match(word, names_command, command);
	if (one == nullptr)
		return false;
	into.from = from;
	into.to = to;
	into.text.assign(one->text);
	if (!one->marker.empty())
		if (const std::size_t mark = one->text.view().find(one->marker); mark != std::string_view::npos) {
			into.text.assign(one->text.view().substr(0, mark));
			into.text.append(one->text.view().substr(mark + one->marker.size()));
			into.cursor = mark;
		}
	return true;
}

bool session::expand_word(void* self, std::string_view text, std::size_t end,
                          leshper::registry::word_expansion& into) {
	const std::size_t start = leshper::typed_word_start(text, end);
	return start < end && static_cast<session*>(self)->expand_abbreviation(text, start, end, into);
}

// Enter's, and that of a key of the user's own: the whole word the cursor touches, as
// fish takes it.
std::int32_t session::expand_at_cursor(lesh_editor* editor) {
	std::size_t cursor = 0;
	if (lesh_cursor_get(editor, &cursor) != LESH_OK)
		return LESH_ERR_INVAL;
	const std::string_view text = _accept_scratch;
	const std::size_t from = leshper::typed_word_start(text, cursor);
	const std::size_t to = std::min(text.find_first_of(" \t\n;|&<>()", cursor), text.size());
	leshper::registry::word_expansion found;
	if (from == to || !expand_abbreviation(text, from, to, found))
		return LESH_OK;
	const std::int32_t status = lesh_buffer_replace(editor, from, to, found.text.data(), found.text.size());
	if (status != LESH_OK)
		return status;
	(void)lesh_proposal_dismiss(editor, LESH_PROPOSAL_AUTOSUGGESTION);
	_loop.editor().marks.replaced(from, to, found.text.size());
	tl::small_string line{text.substr(0, from)};
	line.append(found.text);
	line.append(text.substr(to));
	_accept_scratch = std::move(line);
	return lesh_cursor_set(editor, from + (found.cursor == leshper::registry::no_word ? found.text.size()
	                                                                                  : found.cursor));
}

std::int32_t session::expand_abbreviation_here(lesh_editor* editor, const lesh_invocation*, void* self) {
	session& me = *static_cast<session*>(self);
	std::size_t length = 0;
	if (me._state.abbreviations() == nullptr || lesh_buffer_length(editor, &length) != LESH_OK)
		return LESH_OK;
	me._accept_scratch.resize(length);
	if (lesh_buffer_get(editor, me._accept_scratch.data(), length, &length) != LESH_OK)
		return LESH_ERR_INVAL;
	return me.expand_at_cursor(editor);
}

std::int32_t session::insert_space(lesh_editor* editor, const lesh_invocation*, void*) {
	std::size_t cursor = 0;
	if (lesh_cursor_get(editor, &cursor) != LESH_OK)
		return LESH_ERR_INVAL;
	return lesh_buffer_replace(editor, cursor, cursor, " ", 1);
}

// THE TERMINALS WHOSE OPTION-ARROWS ARE `ESC b` AND `ESC f` (#539), by TERM_PROGRAM as
// the plugin has it. Alt-b and Alt-f are the same bytes there and go the same way,
// unless the user bound them. Asked at the prompt: he may bind them later.
void session::read_option_arrows() {
	bool left = false;
	bool right = false;
	std::string_view program;
	if (_state.pack_is_on(runtime::alias_packs::kDirHistory)
	    && _state.lookup(std::string_view{"TERM_PROGRAM"}, program)
	    && (program == "Apple_Terminal" || program == "iTerm.app" || program == "ghostty")) {
		const leshper::keymap* const map =
			context_of(_loop.editor())
				.keymaps()
				.find(_vi ? leshper::keymap_registry::vi_insert : leshper::keymap_registry::emacs);
		const auto unbound = [&](const char* notation) {
			tl::small_string keys;
			if (map == nullptr || !leshper::parse_key_notation(notation, keys))
				return false;
			const leshper::keymap::entry* const row = map->row_of(keys);
			return row == nullptr || row->origin == 0;
		};
		left = unbound("<A-b>");
		right = unbound("<A-f>");
	}
	_option_arrows = left || right;
	_loop.read_as_arrows(left, right);
}

// `man` IN COLOURS (#539): what `less` shows bold, marked and underlined text as.
// `lesh.theme.set("man.bold", ...)` and its like go before the plugin's own colours, and
// a value that is in the environment already before both.
void session::color_man(tl::vector<tl::string>& into) {
	using namespace leshper;
	const auto put = [&](std::string_view name, std::string_view value) {
		if (_state.has_entry(name))
			return;
		tl::string& one = into.emplace_back(name);
		one.push_back('=');
		one.append(value);
	};
	const auto pen = [&](std::string_view variable, style otherwise) {
		if (std::string_view spec; _state.lookup(variable, spec) && !spec.empty())
			if (const theme_spec_parse own = parse_theme_spec(spec); own.ok)
				otherwise = own.value;
		tl::small_string bytes;
		ui::prompt::emit_sgr(otherwise, bytes);
		return bytes;
	};
	constexpr std::string_view kPlain = "\x1b[0m";
	const style red{color::of_index(1), color::of_default(), attribute::bold};
	const tl::small_string bold = pen("LESH_COLOR_MAN_BOLD", red);
	put("LESS_TERMCAP_mb", bold);
	put("LESS_TERMCAP_md", bold);
	put("LESS_TERMCAP_me", kPlain);
	put("LESS_TERMCAP_so", pen("LESH_COLOR_MAN_STANDOUT",
	                           style{color::of_index(3), color::of_index(4), attribute::bold}));
	put("LESS_TERMCAP_se", kPlain);
	put("LESS_TERMCAP_us", pen("LESH_COLOR_MAN_UNDERLINE",
	                           style{color::of_index(2), color::of_default(), attribute::bold}));
	put("LESS_TERMCAP_ue", kPlain);
	put("GROFF_NO_SGR", "1");
}

// THE FOUR KEYS OF `dirhistory` (#539). What is typed goes, as with the plugin, into the
// kill store; where there is nowhere to go, nothing happens and the line stays.
template <int Way>
std::int32_t session::move_directory(lesh_editor* editor, const lesh_invocation*, void* self) {
	session& me = *static_cast<session*>(self);
	using step = directory_trail::step;
	if constexpr (Way < 2)
		if (me._trail == nullptr || !me._trail->has(Way == 0 ? step::back : step::forward))
			return LESH_OK;
	std::size_t length = 0;
	if (lesh_buffer_length(editor, &length) != LESH_OK)
		return LESH_ERR_INVAL;
	if (length != 0) {
		tl::small_string& line = me._accept_scratch;
		line.resize(length);
		if (lesh_buffer_get(editor, line.data(), length, &length) != LESH_OK)
			return LESH_ERR_INVAL;
		(void)lesh_kill_set(editor, nullptr, line.data(), length, LESH_KILL_CHARWISE);
		if (const std::int32_t status = lesh_buffer_replace(editor, 0, length, "", 0); status != LESH_OK)
			return status;
	}
	return lesh_run_shell_function(editor, kDirectoryMoves[Way].data());
}

std::int32_t session::move_to_directory(std::string_view which) {
	tl::string to;
	if (which == kDirectoryMoves[2]) {
		to.assign("..");
	} else if (which == kDirectoryMoves[3]) {
		// The first by name, hidden ones too and no links: `find -type d | sort`.
		DIR* const open = ::opendir(".");
		if (open == nullptr)
			return 1;
		while (const dirent* const entry = ::readdir(open)) {
			const std::string_view name{entry->d_name};
			if (name == "." || name == ".." || (!to.empty() && name >= to.view()))
				continue;
			struct stat st{};
			if (entry->d_type == DT_DIR
			    || (entry->d_type == DT_UNKNOWN && ::lstat(entry->d_name, &st) == 0 && S_ISDIR(st.st_mode)))
				to.assign(name);
		}
		(void)::closedir(open);
		if (!to.empty())  // `./-x`
			to = std::move(tl::string{"./"}.append(to.view()));
	} else if (_trail != nullptr) {
		using step = directory_trail::step;
		to = _trail->take(which == kDirectoryMoves[0] ? step::back : step::forward);
	}
	if (to.empty())
		return 0;
	// `\cd`: a function of that name, as the plugin calls it, and no alias.
	tl::small_string call{"\\cd '"};
	for (const char c : to.view()) {
		if (c == '\'')
			call += "'\\''";
		else
			call += c;
	}
	call += '\'';
	_executor.begin_line();
	return _executor.run_input(call);
}

void session::bind_line_keys(void* self, std::string_view name, leshper::keymap& into) {
	using leshper::keymap_registry;
	const bool emacs = name == keymap_registry::emacs;
	const bool insert = name == keymap_registry::vi_insert;
	if (!emacs && !insert && name != keymap_registry::vi_command)
		return;
	const auto bind = [&](const char* notation, std::string_view action) {
		tl::small_string encoded;
		if (!leshper::parse_key_notation(notation, encoded)) {
			LESH_ASSERT(false && "a default binding does not parse");
			return;
		}
		into.bind(encoded, action);
	};

	// ENTER IS BOTH `<C-m>` AND `<C-j>`, and both are required. The key sends
	// U+000D (Ctrl-M), but `enter_raw` forces only the handful of bits the editor needs
	// and leaves the rest of the line discipline as the last command left it -
	// so ICRNL is usually still on and what the reader actually gets is U+000A
	// (Ctrl-J). readline and zle bind both for exactly this reason. keymap.cpp
	// left Enter deliberately unbound - "F-35 makes it a decision the parser takes
	// part in, and binding it to self_insert here would answer that question
	// wrongly and quietly" - and this is that decision arriving, as a binding to
	// an action that asks the syntax layer.
	//
	// CTRL-C IS NOT BOUND, and cannot be. ISIG stays on (tty.h's first rule), so
	// the driver turns Ctrl-C into SIGINT and no byte ever reaches a keymap;
	// `loop_options::interrupt_action` is where that key is "bound", by name, and
	// it names the same `cancel_line` a user could rebind here.
	//
	// The autosuggestion accept keys are #140's and UNDECIDED, so nothing is bound
	// to `accept_autosuggestion` - a registered name with no key, which is exactly
	// what an rc file binds.
	bind("<C-m>", "accept_line");
	bind("<C-j>", "accept_line");
	if (const runtime::shell_state& state = static_cast<session*>(self)->_state;
	    std::ranges::any_of(kPluginKeys, [&](const plugin_key& one) { return state.pack_is_on(one.pack); }))
		[[unlikely]] {
		std::uint16_t on = 0;
		for (const plugin_key& one : kPluginKeys)
			on = static_cast<std::uint16_t>(on | (state.pack_is_on(one.pack) ? 1u << one.pack : 0u));
		bind_plugin_keys(into, name, on, 0);
	}
	if (!emacs && !insert)
		return;
	if (static_cast<session*>(self)->_state.abbreviations() != nullptr) [[unlikely]]
		bind_abbreviation_keys(into, true);
	// Ctrl-D is zsh's `delete-char-or-list` (owner, 2026-12-20): the character
	// under the cursor, the list at the end of the line, and `end_of_file` - with
	// its ignoreeof rule - on an empty one.
	bind("<C-d>", "delete_char_or_list");

	// TAB COMPLETES, and it is bound HERE rather than in keymap.cpp's default
	// tables for the same reason `accept_line` is: a completion needs a
	// completer, and a completer needs a shell. keymap.cpp builds the tables an
	// editor has with no session at all - `vared` (#102) will pass a bundle whose
	// completer is a different one, and a Tab hard-wired into the default emacs
	// map would have decided that for it.
	//
	// NOT IN `vi_command`: Tab there is not an insertion, and vi's own repertoire
	// has no completion verb. Insert mode has it, which is where text is being
	// entered.
	bind("<Tab>", "complete_word");
	bind("<S-Tab>", "reverse_menu_complete");

	// zsh's `edit-command-line` has no default key; bash's `C-x C-e` and fish's
	// Alt-e are what a hand reaches for, and both are free here.
	if (emacs) {
		bind("<C-x><C-e>", "edit_command_line");
		bind("<A-e>", "edit_command_line");

		// zsh's two keys for `insert-last-word`, and oh-my-zsh's for the other (#418).
		bind("<A-.>", "insert_last_word");
		bind("<A-_>", "insert_last_word");
		bind("<A-m>", "copy_previous_shell_word");
	}
}

bool session::prompt_variable(const void* ctx, std::string_view name, std::string_view& out) {
	return static_cast<const runtime::shell_state*>(ctx)->lookup(name, out);
}

void session::fill_prompt_facts() {
	// ON THE SHELL SIDE, every one of them. This is the only place `shell_state`
	// is read for the prompt, and it runs inside ADR-0009's window - see
	// `refresh_prompt`. The composer never reaches across the boundary itself
	// (§6.10: "shell facts reach modules through the provider seam"); it is handed
	// a snapshot that has already been taken.
	//
	// THE NAME THE SHELL REMEMBERS (#334), which asks no disk: a server that is gone
	// would hold every prompt of a shell that stands there (#477).
	_prompt_facts.pwd = _state.logical_working_directory().view();

	std::string_view home;
	_prompt_facts.home.assign(_state.lookup(std::string_view{"HOME"}, home)
	                              ? home
	                              : std::string_view{});

	_prompt_facts.status = _state.last_status();
	_prompt_facts.duration_ms = _last_duration_ms;

	// Running and stopped ones; a null check without any (#275).
	_prompt_facts.jobs = _executor.live_jobs();

	_prompt_facts.tick = tick_now();
	const std::uint8_t needs = _prompt_engine.needs();
	fill_wall_clock(_prompt_facts, needs);
	fill_host(_prompt_facts, needs);
	if ((needs & ui::prompt::need_git) != 0) {
		if (_prompt_git.at_prompt(_prompt_facts.pwd, needs, std::exchange(_git_anew, false),
		                          _slow.table())
		    && _loop.aside_active(event_loop::aside_lane::prompt))
			kill_git();
		_prompt_facts.git = _prompt_git.facts();
		if (_prompt_git.owed())
			_loop.owe_idle_work();
	}

	// LEGAL HERE AND NOWHERE ELSE. `lookup` reads `shell_state`, so the door is
	// open only on the shell's own path out of a command; the tick path shuts it
	// again.
	_prompt_facts.getvar = &session::prompt_variable;
	_prompt_facts.getvar_ctx = &_state;
}

bool session::idle_step(void* self) {
	session& me = *static_cast<session*>(self);
	// The history first, and alone in its step: see `apply_history_settings`.
	if (me._history_open_owed) {
		me.open_history();
		return false;
	}
	// The prompt's marks before what nobody waits for yet.
	if (me._prompt_git.owed() && !me._loop.aside_active(event_loop::aside_lane::prompt)) {
		me.ask_git();
		return false;
	}
	// The history a completion wants counted (#461).
	if (me._usage.working()) {
		me._usage.step(me._knowledge.aliases());
		return false;
	}
	std::string_view path;
	const bool any = me._knowledge.path(path);
	if (!any)
		me._directories.cancel_warm();
	else if (!me._directories.warm_step(path))
		return false;
	// A large repository, for the list that waits for its branches (#407).
	if (me._completion_providers.read_step())
		return false;
	// WHAT ASKS A PROGRAM, one at a time (#464): whoever is second is owed again
	// when the first is over. A file that may not answer (#474) comes first, for
	// a word on the screen waits for it.
	if (!me._loop.aside_active()) {
		if (me._slow.step())
			return false;
		// A spec cache entry to write, or a question to git (#464), one per step.
		if (me._completion_providers.idle_step())
			return false;
	}
	// What init.lua left as garbage (#282).
	if (me._lua && me._lua->collect_slice())
		return false;
	// The history's rewrite last: nothing on the screen waits for it.
	return me._providers.own_history == nullptr || !me._providers.own_history->step_vacuum();
}

void session::refresh_prompt() {
	command_boundary();
	render_prompt();
}

void session::command_boundary() {
	// WRITTEN FROM THE SHELL SIDE, and safe because of WHEN. This runs inside
	// `execute`, which since #201 is a call the loop made - so the loop is inside
	// this call, renders nothing and reads no option until it returns. There is
	// no happens-before to argue about any more (it used to be the reply
	// channel's mutex); there is one thread and a return. ADR-0011 in one line:
	// the shell owns its state, and leshper reads it at a moment the shell
	// chose.
	//
	// THE SAME SENTENCE COVERS THE ENGINE, whose header says the loop owns it.
	// That means "one caller at a time and no locking", and this is the other
	// moment the loop is provably not a caller - the same window
	// `_loop.options()` is written in, one line down, and has been since #129.
	//
	// AND THE DIRECTORY CACHE'S COMMAND BOUNDARY (#249). Every way a command runs
	// here - `execute`, `port_call`, `run_function`, the rc - ends in this call,
	// so this is where an entry's kept kind goes stale: a `chmod +x` the command
	// just ran is seen by the next highlight and the next Tab.
	_directories.command_boundary();
	_slow.command_boundary();
	// And fish's completion directories' watch (#308): a changed directory
	// forgets the specs read from it.
	_completion_providers.command_boundary();
	// AND THE EDITOR'S SETTINGS (#262): `set -o vi`, `set +o highlight` or
	// `lesh.opt.autosuggest = false`, from whichever door, take effect here.
	apply_editor_settings();
	apply_history_settings();
	apply_word_chars();
	apply_terminal_settings();
	// AND THE VISIT (#251), at the same boundary for the same reason: a `cd`,
	// a `z`, a sourced script that moved, a bound function that moved - every
	// way the shell's directory changes ends here.
	note_working_directory();
	// And the cold `$PATH` read: OWED here, PAID after the prompt is on the
	// screen (#356), as idle work - `idle_step`. It used to be read here, and
	// every prompt waited ~1.8 ms for 27 directories nobody had asked about yet.
	_directories.owe_warm();
	_loop.owe_idle_work();
}

void session::render_prompt() {
	_state.leave_attributes({});
	// THE PRECEDENCE RULE, ADR-0021 (#370), which turned #157's round once more.
	// The ENGINE renders unless the user chose a prompt of zsh's: an explicit
	// engine configuration - `lesh.prompt` in init.lua, the `prompt` builtin -
	// outranks a `PROMPT` a .zshrc-style rc set, and a `PROMPT` or a `$PS1` the
	// user changed outranks the engine's built-in default.
	//
	// AN UNTOUCHED `$PS1` IS NOT A PREFERENCE. `shell_state`'s constructor seeds
	// `PS1='$ '` and `PS2='> '` because POSIX says those are the defaults, so
	// every session starts holding bytes nobody typed; `chosen` is false for
	// exactly those. `PS1='$ '` TYPED DELIBERATELY reads the same way, which is
	// #157's accepted imprecision and still the cheaper side of it.
	//
	// BOTH LEFT SURFACES TOGETHER, never one each: a user prompt and a native
	// continuation would be two prompts arguing about which shell this is.
	//
	// ASKED BEFORE EITHER IS RENDERED, so the one not shown costs nothing - a
	// PROMPT_SUBST `$( )` in a `PROMPT` the engine outranks never forks.
	_engine_owns_prompt = _providers.prompt == nullptr || _prompt_engine.configured()
	                      || !_providers.prompt->chosen();

	if (_engine_owns_prompt) {
		fill_prompt_facts();
		render_prompt_facts();
	} else {
		_providers.prompt->left(_prompt_left_scratch);
		_providers.prompt->continuation(_prompt_continuation_scratch);
	}

	// THE RIGHT SIDE (#516): a prompt that was set in lesh's language brings its own or
	// has none; beside a zsh prompt, and beside the built-in default that nobody chose,
	// it is RPROMPT's.
	_engine_owns_right = _engine_owns_prompt && _prompt_engine.configured();
	if (!_engine_owns_right && _providers.prompt != nullptr) {
		_providers.prompt->right(_prompt_right_scratch);
		_providers.prompt->right_continuation(_prompt_right_continuation_scratch);
	}
	show_prompt();
	settle_right_prompt();
	reconcile_prompt_timer();
}

// What was rendered last, handed to the loop.
void session::show_prompt() {
	using ui::prompt::surface_id;
	loop_options& shown = _loop.options();
	if (_engine_owns_prompt) {
		shown.prompt = _prompt_engine.output(surface_id::left);
		shown.continuation = _prompt_engine.output(surface_id::continuation);
	} else {
		shown.prompt = _prompt_left_scratch;
		shown.continuation = _prompt_continuation_scratch;
	}
	if (_engine_owns_right) {
		shown.right_prompt = _prompt_engine.right(surface_id::left);
		shown.right_continuation = _prompt_engine.right(surface_id::continuation);
	} else {
		shown.right_prompt = _prompt_right_scratch;
		shown.right_continuation = _prompt_right_continuation_scratch;
	}
}

// TRANSIENT_RPROMPT and ZLE_RPROMPT_INDENT, read only for a prompt with a right side.
// zsh's indent: 1 when unset, 0 for what is not a number above it.
void session::settle_right_prompt() {
	using ui::prompt::surface_id;
	loop_options& shown = _loop.options();
	if (shown.right_prompt.empty() && shown.right_continuation.empty()) [[likely]]
		return;
	const bool all = _state.zsh_option_on(static_cast<std::size_t>(runtime::zsh_opt::row("transientrprompt")));
	shown.transient_right_prompt =
		all || (_engine_owns_right && _prompt_engine.right_transient(surface_id::left));
	shown.transient_right_continuation =
		all || (_engine_owns_right && _prompt_engine.right_transient(surface_id::continuation));
	shown.right_indent = 1;
	if (std::string_view value; _state.lookup("ZLE_RPROMPT_INDENT", value)) {
		const digit_run read = scan_digits(value, 10, UINT16_MAX);
		shown.right_indent = read.consumed == value.size() ? static_cast<std::uint16_t>(read.value) : 0;
	}
}

void session::ask_git() {
	_directories.keep_from_children();
	lua::run_spec run;
	if (_prompt_git.put(_state.search_path(), _slow.table(), _stand_ins, run)
	    && _loop.run_aside(
			run, _state,
			[](void* self, const lua::run_outcome& outcome) {
				session& me = *static_cast<session*>(self);
				me.hide_git_child();
				me.take_git(&outcome);
			},
			this, event_loop::aside_lane::prompt))
		return;
	take_git(nullptr);
}

tl::small_string session::temporary_directory(const void* self) {
	std::string_view directory;
	(void)static_cast<const session*>(self)->_state.lookup(std::string_view{"TMPDIR"}, directory);
	return tl::small_string{directory};
}

// ON THE LOOP'S OWN TURN at the prompt, as `job_news` is, so the shell's variables
// may be read. Only the segments git is asked for are made again, and the frame is
// drawn only when one of them is another text: over a line half typed, a list or a
// second line, as after any other change to the prompt.
void session::take_git(const lua::run_outcome* outcome) {
	_prompt_git.answered(outcome, _stand_ins);
	if (_prompt_git.owed())
		return ask_git();
	if (_prompt_facts.git == _prompt_git.facts() || !_engine_owns_prompt)
		return;
	_prompt_facts.git = _prompt_git.facts();
	_prompt_facts.tick = tick_now();
	_prompt_facts.getvar = &session::prompt_variable;
	_prompt_facts.getvar_ctx = &_state;
	_no_repository = false;
	if (!_prompt_engine.render_late(_prompt_facts.view(), ui::prompt::need_git))
		return;
	drop_stray_marks();
	show_prompt();
	settle_right_prompt();  // it may have had nothing on it till now
	_loop.prompt_changed();
	reconcile_prompt_timer();
}

void session::render_prompt_facts() {
	_prompt_facts.no_repository = &_no_repository;
	_no_repository = false;
	_prompt_engine.render_full(_prompt_facts.view());
	drop_stray_marks();
}

// THE MARKS ARE THE LAST ANSWER'S, and `prompt_git` looks for its repository behind the
// frame. The branch is looked for in it: where that found none, no mark is drawn (#520).
void session::drop_stray_marks() {
	if (!_no_repository || !_prompt_facts.git.known) [[likely]]
		return;
	_prompt_git.forget();
	_prompt_facts.git = {};
	(void)_prompt_engine.render_late(_prompt_facts.view(), ui::prompt::need_git);
}

// Should the exec fail, the next prompt asks again.
void session::before_exec() noexcept {
	stop_git();
	// The program would have a child that it does not know.
	while (lua::collect_one_dropped()) {}
	_git_anew = true;
	_stand_ins.clear();
}

// Nothing of a question outlives the prompt it was asked for.
void session::stop_git(bool hidden) {
	_prompt_git.drop();
	if (_loop.aside_active(event_loop::aside_lane::prompt)) [[unlikely]]
		kill_git(hidden);
}

// Enter waits neither for git to go nor for the kill, which comes when the line
// starts a process or reads a tree, or else behind the next frame. An inline line has no
// turns beside it, and a `read` in it may wait for long: there it is done here. Only a
// CHLD trap wants git gone first, the one that is set or the one that the next line sets.
void session::kill_git(bool hidden) {
	_loop.stop_aside(event_loop::aside_lane::prompt);
	if (!_state.traps_sigchld()) {
		runtime::reap_host_child = &lua::collect_one_dropped;
		if (_loop.options().execution == execution_mode::inline_)
			lua::kill_dropped();
		else
			runtime::before_work = &lua::kill_dropped;
		return;
	}
	while (lua::collect_one_dropped())
		if (hidden)
			hide_git_child();
}

// A CHLD TRAP DOES NOT HEAR OF IT: the child's signal is taken off again, unless a
// job's may be the one that is pending.
void session::hide_git_child() {
	if (!_state.traps_sigchld()) [[likely]]
		return;
	runtime::await_sigchld();
	if (!_loop.job_trap_due() && !_executor.has_job_news())
		_state.signals().discard_pending(SIGCHLD);
}

void session::apply_editor_settings() {
	_has_jobs = _executor.has_jobs();
	const runtime::shell_state::options& want = _state.opts();
	_ignore_eof = want.ignore_eof;
	leshper::editing_context& context = context_of(_loop.editor());
	// The options the accepted line is parsed with (#452), whatever changed them.
	_lines.set_grammar(_state.grammar_options(), &_state);
	if (want.highlight != _highlighting) {
		_highlighting = want.highlight;
		if (_highlighting)
			register_reactors(context.actions(), _highlighter.get());
		else
			(void)lesh_reactor_unregister(&context.actions(), "highlighter");
	}
	if (want.autosuggest != _suggesting) {
		_suggesting = want.autosuggest;
		if (_suggesting)
			register_autosuggester(context.actions(), _autosuggester.get());
		else
			(void)lesh_reactor_unregister(&context.actions(), "autosuggester");
	}
	// THE MODE, set on the switch only, so a mode a binding chose survives a
	// command. vi also starts every fresh line in insert (`line_mode`), as zsh's
	// `bindkey -v` does, so a line accepted from command mode does not leave the
	// next one there.
	if (want.vi != _vi) {
		_vi = want.vi;
		_loop.editor().keymaps.set_mode(_vi ? leshper::keymap_registry::vi_insert
		                                    : leshper::keymap_registry::emacs);
		_loop.options().line_mode = _vi ? leshper::keymap_registry::vi_insert
		                                : std::string_view{};
	}
	if (_trail != nullptr || _option_arrows) [[unlikely]]
		read_option_arrows();
}

void session::attach_history_watch() {
	if (_providers.recorder == nullptr)
		return;
	(void)_loop.attach_watch(
		_providers.recorder->watch_fd(),
		[](void* userdata) {
			static_cast<history_recorder*>(userdata)->drain_watch();
		},
		_providers.recorder);
}

// `$WORDCHARS` PUSHED, never pulled (#374): the editor holds a table of word
// bytes and its motions test a bit of it. The variable's write hook moves a
// generation, and this boundary - which every command ends at - hands the
// editor the new table, or zsh's default when the variable is unset.
//
// The generation the table answers for is the shell's (`word_chars_settled`),
// not this session's, because `lesh.opt.wordchars` writes the table too and
// settles it: a `$WORDCHARS` write made before that is not pushed over it (#375).
void session::apply_word_chars() {
	const std::uint64_t generation = _state.editor_settings_generation();
	if (generation == _state.word_chars_settled()) [[likely]]
		return;
	_state.settle_word_chars(generation);
	lesh_registry& actions = context_of(_loop.editor()).actions();
	std::string_view chars;
	if (_state.lookup(std::string_view{"WORDCHARS"}, chars))
		(void)lesh_word_chars_set(&actions, chars.data() != nullptr ? chars.data() : "",
		                          chars.size());
	else
		(void)lesh_word_chars_set(&actions, nullptr, 0);
}

// TERM, COLORTERM and NO_COLOR PUSHED, never pulled (#377). Startup read them
// from the environment (`options_for`); a write of any of them in the shell
// moves a generation, and this boundary recomputes the colour depth from the
// shell's values and hands it to the loop's blitter. `export NO_COLOR=1` makes
// the next line monochrome, `unset NO_COLOR` gives the colour back, and no
// keystroke or render reads a variable for it.
//
// NOTHING ELSE CACHES THE ANSWER. The theme's pens are colours whatever the
// terminal is, and the blitter drops or quantizes them at emit time. The
// completion menu's LS_COLORS palette and the `ls` builtin's read TERM and
// COLORTERM from the shell each time they resolve, so they follow already.
void session::apply_terminal_settings() {
	const std::uint64_t generation = _state.terminal_settings_generation();
	if (generation == _terminal_applied) [[likely]]
		return;
	_terminal_applied = generation;
	const auto value = [this](std::string_view name) {
		std::string_view out;
		if (!_state.lookup(name, out))
			return std::string_view{};
		return out;
	};
	_loop.set_capabilities(leshper::terminal_capabilities::from_values(
		value("TERM"), value("COLORTERM"), value("NO_COLOR")));
}

void session::apply_history_settings() {
	if (!_history_ready || _providers.own_history == nullptr)
		return;
	const std::uint64_t generation = _state.history_settings_generation();
	if (generation == _history_applied && !_history_dir.empty())
		return;
	_history_applied = generation;
	history::store& own = *_providers.own_history;
	if (_state.save_history_set())
		own.set_save_limit(static_cast<std::size_t>(
			std::min<std::uint64_t>(_state.save_history(), SIZE_MAX)));
	else
		own.reset_save_limit();

	std::string_view chosen;
	(void)_state.lookup(std::string_view{"LESH_HISTDIR"}, chosen);
	const std::optional<tl::string> dir = history::store::data_directory(chosen);
	if (!dir || dir->view() == _history_dir.view())
		return;
	// RE-TARGETED FROM HERE ON, as zsh's HISTFILE is: what this session
	// already wrote stays where it went, and the next command goes to the new
	// directory's log. The visited directories move with it - one data
	// directory holds both.
	_history_dir = dir->view();
	_history_dir_named = !chosen.empty() && chosen.front() == '/';
	// THE FIRST OPEN WAITS FOR THE PROMPT (#356): mapping the blob, reading the
	// log, creating the directory and its watch are ~0.1-0.2 ms the first prompt
	// does not need. It is the idle work's FIRST step, and that step runs in the
	// first turn's leading slice - before the loop has read a single key - so
	// nothing at the prompt can ask the history before it is open. A re-target
	// later in the session opens here, inside the command that asked for it.
	if (!_history_opened) {
		_history_open_owed = true;
		_loop.owe_idle_work();
		return;
	}
	open_history();
}

void session::open_history() {
	_history_open_owed = false;
	_history_opened = true;
	history::store& own = *_providers.own_history;
	const std::size_t warned = own.warnings();
	const history::open_report opened = own.open(_history_dir);
	attach_history_watch();
	// A directory the user NAMED that cannot be made is worth one line; the
	// session goes on remembering its own commands. The default directory stays
	// silent, as it was (#101).
	bool wrote = own.warnings() != warned;
	if (opened.directory_unusable && _history_dir_named) {
		std::fprintf(stderr, "lesh: LESH_HISTDIR: %s: cannot be used; history stays in memory\n",
		             _history_dir.c_str());
		wrote = true;
	}
	if (_providers.own_directories != nullptr)
		(void)_providers.own_directories->open(_history_dir);
	const history::store::gate_fn gate =
		opened.directory_remote ? [](void* self) {
			session& me = *static_cast<session*>(self);
			return me._slow.settled(me._history_dir);
		} : history::store::gate_fn{};
	_history_gated = gate != nullptr;
	own.set_gate(gate, this);
	if (_providers.own_directories != nullptr)
		_providers.own_directories->set_gate(gate, this);
	// A home that a link leads to: fish's files and the cache are there as well.
	std::string_view home;
	if (opened.directory_remote && _state.lookup(std::string_view{"HOME"}, home)
	    && std::string_view{_history_dir}.starts_with(home)
	    && _slow.table().spelled_on(_history_dir) == nullptr)
		_slow.table().note_network(home);
	// AND A LINE WRITTEN WHILE THE PROMPT IS UP is drawn under, not over (#98):
	// the frame is painted again below it.
	if (wrote && _loop.idle_fiber() != nullptr)
		_loop.repaint_all();
}

void session::ensure_history_open() {
	if (_history_open_owed)
		open_history();
}

void session::note_working_directory() {
	// zoxide's `--hook pwd` as bash and every POSIX shell run it: at the prompt,
	// compare `$PWD` with the last one seen and add it if it moved. One lookup
	// and one compare when nothing moved; `visit`'s own cost when something did.
	// zsh's `chpwd` variant would also score the directories a single line
	// passed THROUGH (`cd a; cd b`) - the boundary sees where it ended.
	//
	// AND `chpwd` (#260), at the same boundary: the directory is tracked whether
	// or not a store exists, and the event fires - a flag check when nobody
	// listens - when it moved. Like the visit, the first boundary only seeds: the
	// directory a shell starts in is not a change.
	std::string_view pwd;
	if (!_state.lookup(std::string_view{"PWD"}, pwd) || pwd.empty())
		return;
	if (_visited_seeded && pwd == _visited_pwd)
		return;
	// The `chpwd` FUNCTION and `chpwd_functions` are not run here: `cd` runs
	// them itself, in a script as at the prompt, as zsh does (#368).
	const bool first = !_visited_seeded;
	const bool hooked = _state.hooked(LESH_HOOK_CHPWD);
	if (_trail != nullptr && !first) [[unlikely]]
		_trail->moved_from(_visited_pwd);
	if (hooked && !first)
		_previous_pwd.swap(_visited_pwd);
	_visited_pwd.assign(pwd);
	_visited_seeded = true;
	if (first)
		return;
	if (hooked) {
		lesh_hook_event ev{};
		ev.event = LESH_HOOK_CHPWD;
		ev.old_dir = _previous_pwd.data();
		ev.old_dir_len = _previous_pwd.size();
		ev.new_dir = _visited_pwd.data();
		ev.new_dir_len = _visited_pwd.size();
		_state.run_hooks(ev);
	}
	if (_providers.directories == nullptr)
		return;
	std::string_view home;
	if (!_state.lookup(std::string_view{"HOME"}, home))
		home = {};
	_providers.directories->visit(_visited_pwd, unix_seconds(), home);
}

void session::run_periodic() {
	// zsh's rule: one period for the function and its Array together, run only
	// when $PERIOD is a positive count and more than that many seconds have
	// passed - the first prompt included - and the clock restarts when they ran.
	std::string_view text;
	if (!_state.lookup(std::string_view{"PERIOD"}, text) || text.empty())
		return;
	const numeric_result parsed = parse_integer(text, numeric_site::hook_period);
	if (parsed.status != numeric_parse::ok)
		return;
	const std::int64_t period = parsed.value;
	const auto now = static_cast<std::int64_t>(unix_seconds());
	if (period <= 0 || now - _periodic_at <= period)
		return;
	run_hook(runtime::shell_state::hook_function::periodic);
	_periodic_at = now;
}

bool session::has_prompt_command() const {
	return _state.current_emulation().shell == runtime::emulation::bash &&
	       _state.has_entry("PROMPT_COMMAND");
}

void session::before_prompt(int status, std::uint64_t duration_ms) {
	if (has_prompt_command()) [[unlikely]]
		_executor.run_prompt_command();
	// zsh's preprompt order: `precmd`, then `periodic` (#368). Each is one
	// flag test when nothing is defined.
	run_hook(runtime::shell_state::hook_function::precmd);
	if (_state.has_hook(runtime::shell_state::hook_function::periodic)) [[unlikely]]
		run_periodic();
	if (!_state.hooked(LESH_HOOK_PRECMD))
		return;
	lesh_hook_event ev{};
	ev.event = LESH_HOOK_PRECMD;
	ev.status = status;
	ev.duration_ms = duration_ms;
	_state.run_hooks(ev);
	_state.set_last_status(status);
}

void session::reconcile_prompt_timer() {
	// TWO CALLERS, ONE THREAD, AND NO LOCK (ADR-0011, #201). The shell side calls
	// this from `refresh_prompt`, inside the `execute` the loop is waiting in; the
	// loop calls it from `prompt_tick`, where it IS the loop. There is no third
	// caller and the two windows cannot overlap - which is what makes the
	// registry's "the registry is the loop's" rule (ADR-0008) hold here rather
	// than be bent. It held for the same reason across two threads; now it is
	// arithmetic.
	leshper::registry& actions = context_of(_loop.editor()).actions();

	// A zsh prompt has no tick (#370): the engine's wake is for the engine's
	// surfaces, and they are not on the screen.
	const std::uint64_t desired =
		_engine_owns_prompt
			? ui::prompt::timer_interval_ms(_prompt_engine.next_wake(), _prompt_facts.tick)
			: 0;

	// UNCHANGED CADENCE LEAVES THE TIMER ALONE, and this is the load-bearing
	// branch rather than an optimisation: the loop rearms a timer from the moment
	// it fires (#129), so a spinner that keeps asking for the same cadence keeps
	// one steady timer. Stopping and starting it every frame would restart the
	// interval from inside the dispatch each time, and the cadence would drift by
	// however long a render took.
	if (desired == _prompt_timer_interval)
		return;

	if (_prompt_timer_interval != 0) {
		(void)lesh_timer_stop(&actions, _prompt_timer_id);
		_prompt_timer_id = 0;
		_prompt_timer_interval = 0;
	}
	// ZERO IS NO TIMER AT ALL - `next_wake()`'s own zero, carried through. A
	// static prompt costs no idle wakeups (§6.10), and the way that is guaranteed
	// is that there is nothing armed to wake for.
	if (desired == 0)
		return;

	if (lesh_timer_start(&actions, desired, "prompt_tick", &_prompt_timer_id) == LESH_OK)
		_prompt_timer_interval = desired;
}

// The first `exit` or Ctrl-D with jobs left says so and the shell stays, the
// second leaves. A command in between starts over (`execute`).
bool session::stays_for_jobs() {
	if (_warned_of_jobs || _executor.listed_jobs() || !_executor.jobs_object())
		return false;
	_warned_of_jobs = true;
	return true;
}

// ON THE LOOP'S OWN TURN, between two keys: no command runs and no reactor is
// in a slice. The prompt is drawn again below the notice with the new count,
// except a PROMPT whose expansion could run a command.
bool session::job_news(tl::string& out) {
	if (!_state.opts().notify || !_executor.job_news(out))
		return false;
	_has_jobs = _executor.has_jobs();
	if (_engine_owns_prompt) {
		_prompt_facts.jobs = _executor.live_jobs();
		_prompt_facts.getvar = &session::prompt_variable;
		_prompt_facts.getvar_ctx = &_state;
		// The job may have been the one that changed the files. The CHLD trap it is owed
		// has yet to run, so its signal stays.
		if ((_prompt_engine.needs() & ui::prompt::need_git) != 0) {
			stop_git(false);
			if (_prompt_git.again())
				_loop.owe_idle_work();
		}
		render_prompt_facts();
	}
	if (_providers.prompt != nullptr && !_engine_owns_right
	    && !_state.zsh_option_on(static_cast<std::size_t>(runtime::zsh_opt::row("promptsubst")))) {
		if (!_engine_owns_prompt)
			_providers.prompt->left(_prompt_left_scratch);
		_providers.prompt->right(_prompt_right_scratch);
	}
	show_prompt();
	return true;
}

// Whether what just ran ends the session. An `exit` that only warned is taken
// back here, and with it the rest of its line.
bool session::leaves() {
	if (runtime::hung_up())
		return true;
	_executor.end_abort();  // whatever failed since the last line, a trap or a widget
	if (!_executor.exit_requested())
		return false;
	if (!_executor.exit_called() || !stays_for_jobs())
		return true;
	_executor.take_back_exit();
	return false;
}

// SIGHUP to the jobs the session leaves behind (#460): zsh's HUP, and bash's
// when the shell was hung up itself. dash sends none. False when the shell is
// to die of its own SIGHUP, as bash and dash do; zsh exits.
bool session::leave_jobs() {
	const bool hangup = runtime::hung_up();
	runtime::hangup_taken();
	const runtime::emulation shell = _state.current_emulation().shell;
	const bool option =
		_state.zsh_option_on(static_cast<std::size_t>(runtime::zsh_opt::row("hup")));
	if (option || (hangup && shell == runtime::emulation::bash)) {
		const std::size_t told = _executor.hang_up_jobs();
		if (told != 0 && option)
			runtime::report_zsh("", "warning: %zu jobs SIGHUPed", told);
	}
	if (!hangup)
		return true;
	_state.set_last_status(1);
	return shell != runtime::emulation::bash && shell != runtime::emulation::sh;
}

// What `line` is for the history, `runs` what of it the shell runs. Empty when
// nothing runs: the event is not there, `:p` asked to see it only, or histverify
// put it on the next prompt.
std::string_view session::expand_typed_line(std::string_view line, std::string_view& runs,
                                            tl::string& run, tl::string& shown) {
	static constexpr auto verify = static_cast<std::size_t>(runtime::zsh_opt::row("histverify"));
	using runtime::history_answer;
	const history_answer answer = _executor.expand_typed(line, run, shown);
	if (answer == history_answer::unchanged)
		return line;
	if (answer == history_answer::failed) {
		_state.set_last_status(1);
		return {};
	}
	if (answer == history_answer::quiet) {
		runs = run.view();
		return shown.view();
	}
	if (_state.zsh_option_on(verify)) {
		_state.push_buffer(shown.view());
		return {};
	}
	// To the terminal and not to standard error, which may be a file: what is
	// about to run is for the person who typed it.
	tl::string text{shown.view()};
	text.push_back('\n');
	runtime::write_to_terminal(_state, text.view());
	if (answer == history_answer::print_only) {
		record_line(shown.view());
		if (_providers.recorder != nullptr)
			_providers.recorder->resolve_pending(_state.last_status());
		return {};
	}
	runs = run.view();
	return shown.view();
}

// The history's entry for a line about to run, pending until it has.
bool session::record_line(std::string_view line) {
	bool recorded = false;
	if (_providers.recorder != nullptr && !runtime::bash_history_refuses(_state, line)) {
		std::string_view pwd;
		if (!_state.lookup(std::string_view{"PWD"}, pwd))
			pwd = {};
		recorded = _providers.recorder->add(line, pwd) != history::add_status::rejected;
	}
	// %h's number (#370): one more event, as this session counts them.
	if (recorded)
		_state.set_history_event(_state.history_event() + 1);
	return recorded;
}

std::int32_t session::execute(std::string_view line) {
	// An Enter alone changes nothing git is being asked about. A CHLD trap would run
	// at its command boundary, though, and hear of the child.
	if (!line.empty() || _cancelled || _given_up != 0 || !_prompt_git.asking()
	    || _state.traps_sigchld()) {
		stop_git();
		_git_anew = true;
	}
	// The next line's first Alt-. puts a word in and takes none away.
	_last_word.text.clear();
	// A CANCEL ARRIVES AS AN EMPTY LINE (see event_loop::finish_cancelled_line):
	// nothing to run, at a command boundary. `$?` = 130 and the INT trap are what
	// it is for.
	if (std::exchange(_cancelled, false))
		_executor.interrupt_at_prompt();
	// Or a trap gave the line up, with a status of its own.
	else if (const int given_up = std::exchange(_given_up, 0); given_up != 0) [[unlikely]]
		_state.set_last_status(given_up), _state.cooperation().on_command_boundary();
	// The idle work has opened the history by now (#356); this is the floor
	// under that, one flag, for a caller that drives `execute` without turns.
	ensure_history_open();

	// UP/DOWN'S HELD SNAPSHOT GOES WITH THE LINE (#253): accepted or
	// cancelled, the next Up is a new walk over the history this command is
	// about to join. Dropped here rather than left to the next `fresh` question
	// so a view - and a mapping a vacuum has since replaced - is not kept alive
	// for as long as the user stays away from the arrow keys.
	_host.end_history_walk();

	// ZEROED FIRST, so that a cancel and an Enter on an empty line both report
	// nothing rather than re-reporting the last command's time. A prompt redrawn
	// after a bare Enter that said "took 4s" would be claiming that the Enter
	// took four seconds; the truth is that nothing ran, and the `duration`
	// module's floor already omits a zero.
	_last_duration_ms = 0;

	// `!!` and its like, before the line is anybody's: the history, `preexec` and
	// the shell get what it stands for (#512).
	tl::string expanded;
	tl::string shown;
	std::string_view runs = line;
	if (runtime::editor_expands_history(_state, line)) [[unlikely]]
		line = expand_typed_line(line, runs, expanded, shown);

	if (!line.empty()) {
		// F-34 and ADR-0010 §Recording: the entry goes in with its newlines,
		// BEFORE it runs, so a command that ends the session is still in the
		// history - and as PENDING, so nothing can read it until it has an exit
		// status. Empty, whitespace-only and leading-space lines are the store's
		// rules and not this call site's; `add` answers `rejected` for the first
		// two, which is what `recorded` below carries.
		//
		// THE LOGICAL `$PWD`, from the shell's own variable rather than
		// `getcwd`. A directory reached through a symlink is the path the user
		// typed, and a history that silently resolved it would be recording
		// somewhere they have never been.
		const bool recorded = record_line(line);

		// AROUND `run_input` AND NOTHING ELSE, on the monotonic clock. Wall time is
		// what a user means by "how long did that take", and it is measured here
		// because this call is the only side that knows when the command began and
		// when it ended - the loop is inside it for the whole of it.
		// `preexec` (#260): the function, then `preexec_functions` (#368), then
		// the Lua subscribers - each a flag check when there is none. zsh's
		// three arguments are the line as typed, a one-line summary of it and
		// the full text; lesh passes the line as typed for all three.
		bool called_off = false;
		if (_state.has_hook(runtime::shell_state::hook_function::preexec)) [[unlikely]] {
			const std::string_view args[] = {line, line, line};
			_executor.begin_line();
			run_hook(runtime::shell_state::hook_function::preexec, args);
			// A Ctrl-C in it is meant for the line, as in zsh (#500).
			called_off = _executor.interrupter() == SIGINT;
		}
		if (_state.hooked(LESH_HOOK_PREEXEC)) {
			lesh_hook_event ev{};
			ev.event = LESH_HOOK_PREEXEC;
			ev.line = line.data();
			ev.line_len = line.size();
			_state.run_hooks(ev);
			// Nor one in these (#423), which leave it to be taken here.
			if (_state.signals().pending(SIGINT)) [[unlikely]] {
				if (!called_off)
					_executor.begin_line();
				(void)_executor.traps_at_prompt();
				called_off = called_off || _executor.interrupter() == SIGINT;
			}
		}

		const auto began = tl::steady_clock::now();
		_executor.begin_line();
		if (called_off) [[unlikely]]
			_state.set_last_status(128 + SIGINT);
		const int status = called_off ? 128 + SIGINT : _executor.run_input(runs);
		const auto elapsed = tl::steady_clock::now() - began;
		runtime::close_line_for_keys();

		_last_duration_ms = static_cast<std::uint64_t>(
			std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count());
		// AFTER THE WAIT, which is the point of the split: this is where the
		// exit code exists, and it is where the frame reaches the log. The
		// duration (ADR-0023 B8) is the one the prompt's `duration` module
		// shows, measured above: recording it reads no clock of its own.
		if (recorded)
			_providers.recorder->resolve_pending(status,
			                                     static_cast<std::int64_t>(_last_duration_ms));
	}

	// An `exit` typed at the prompt ends the session, and the shell is the only
	// side that can know. A FLAG AND NOT A JOIN, still, for a simpler reason than
	// the deadlock it used to avoid: this call is a frame inside
	// `event_loop::accept_current_line`, which reads the flag the statement after
	// it returns.
	// THE HOOKS (#260), on the command lane - here, inside `execute` - where
	// waiting is allowed: `chpwd` if the line moved, then `precmd`, so a prompt
	// variable either sets is in the render below. zsh's order.
	const bool warned = _warned_of_jobs;
	if (!leaves()) {
		if (warned && !line.empty() && _executor.ran_command())
			_warned_of_jobs = false;
		_warned_of_jobs = _warned_of_jobs || _executor.listed_jobs();
		if (tl::string said; _executor.job_news(said)) [[unlikely]] {
			_executor.tell_of_job(said);
			// Behind the line's last boundary, so the CHLD trap has yet to hear of it.
			if (_state.signals().trap_owed(true))
				(void)_executor.traps_at_prompt();
		}
		note_working_directory();
		before_prompt(_state.last_status(), _last_duration_ms);
	}
	// Asked again: a hook or $PROMPT_COMMAND may have said `exit`.
	if (leaves())
		_loop.request_stop();

	refresh_prompt();
	// THE DISPOSITIONS, RE-ASSERTED HERE AND NOT IN THE LOOP (#142). The line that
	// just ran may have been a `trap`, which `sigaction`s from inside this call;
	// the hub takes them back from inside it too. The loop used to do it in
	// `enter_read` and on the unpark, which made two writers of one piece of
	// process-wide state; now the loop only reads the hub.
	//
	// BEFORE THIS RETURNS, which is what "before the loop resumes" means: the
	// return is the loop's cue to reclaim the terminal, so everything above it is
	// ordered ahead of the next keystroke.
	_signals.reassert();
	return _state.last_status();
}

std::int32_t session::port_call(std::string_view code) {
	// #92's port, lane discipline and all, is the executor's - and in v1 the
	// editor has no ABI door that reaches this, so nothing calls it yet. It is
	// implemented rather than left abstract because A-5 is an interface with two
	// methods and a session that answered only one of them would be a session
	// that cannot be attached to a loop.
	//
	// The three lanes (#92 decision 1) are not enforced here: `run_input` runs
	// what it is given. The refusal of the forking forms belongs with the door
	// that opens this, and there is none.
	LESH_LOG(log::level::debug, log::category::exec, "port: %zu bytes", code.size());
	(void)_executor.run_input(code);
	refresh_prompt();
	// The other door onto `run_input`, so the other place a `trap` can have run;
	// see `execute`.
	_signals.reassert();
	return _state.last_status();
}

std::int32_t session::run_function(std::string_view name) {
	// AN EDITOR ACTION, NOT A COMMAND (#186): nothing goes into the history, the
	// `duration` module keeps the last command's time, and `$?` is put back the
	// way the last command left it - zsh restores it round a widget too - so a
	// prompt that shows the status does not start reporting the key.
	const int status_before = _state.last_status();
	if (_providers.own_history != nullptr)
		_providers.own_history->settle_vacuum();
	// Its boundaries run the CHLD trap, which must not find git's child.
	const std::uint32_t children_before = _executor.children_seen();
	const bool asked = _state.traps_sigchld() && _prompt_git.asking();
	if (asked) [[unlikely]]
		stop_git();

	std::string_view arguments;
	tl::small_string quoted_argument;
	std::optional<runtime::widget_scope> scope;
	runtime::editor_console::widget_call& call = _loop.editor_console().call;
	const bool hook = _loop.in_line_hook();
	if (name == kWidgetCall) {
		name = call.function;
		if (call.has_argument) {
			quoted_argument = "'";
			for (const char c : call.argument) {
				if (c == '\'')
					quoted_argument += "'\\''";
				else
					quoted_argument += c;
			}
			quoted_argument += '\'';
			arguments = quoted_argument;
		}
		scope.emplace(_state, _loop.editor_console(), call);
	} else if (name.starts_with(kDescriptorHandler)) {
		name.remove_prefix(kDescriptorHandler.size());
		const std::size_t end = name.find('\n');
		arguments = name.substr(0, end);
		name.remove_prefix(end + 1);
		call = {};
		call.widget.assign(name);
		call.function.assign(name);
		scope.emplace(_state, _loop.editor_console(), call);
	} else if (name == kTraps) {
		// $WIDGET, $KEYMAP and the rest are the line's here too.
		call = {};
		tl::small_string last;
		call.widget.assign(_loop.last_widget(last));
		call.reads_only = true;
		scope.emplace(_state, _loop.editor_console(), call);
	}
	std::int32_t status = 127;
	// A user's own `zi` function - zoxide's init script defines one - wins, as
	// it does at the prompt; the builtin is what runs otherwise.
	if (name == kTraps) {
		_given_up = _executor.traps_at_prompt();
		status = 0;
	} else if (name == kCompletion) {
		_executor.begin_line();
		status = _functions.run() ? 0 : 128 + SIGINT;
	} else if (name == kEditCommandLine) {
		status = edit_command_line();
	} else if (name == kIgnoredEof) {
		runtime::report("use 'exit' to exit.");
		status = 0;
	} else if (std::ranges::find(kDirectoryMoves, name) != std::end(kDirectoryMoves)) {
		status = move_to_directory(name);
	} else if (name == kLeaveWithJobs) {
		if (!stays_for_jobs())
			_loop.request_stop();
		status = 0;
	} else if (name.starts_with(kScheduledCommand)) {
		_executor.begin_line();
		status = _executor.run_input(name.substr(kScheduledCommand.size()));
	} else if (runtime::run_bash_key_command(_state, name, [](void* self, std::string_view text) {
		           auto& executor = *static_cast<runtime::tree_walking_executor*>(self);
		           executor.begin_line();
		           return executor.run_input(text);
	           }, &_executor)) {
		status = _state.last_status();
	} else if (!_state.has_function(name) && name != kDirectoryPickerCommand) {
		// ONLY A FUNCTION, and checked HERE rather than at `bind -x` time: bash
		// and zsh both take a name nothing defines yet - an rc file binds before
		// the plugin that defines the function is sourced - and both say so when
		// the key is pressed.
		runtime::report("%.*s: no such function", static_cast<int>(name.size()), name.data());
	} else {
		// BY NAME, QUOTED, through the executor's own door: a quoted word still
		// finds a function and never an alias, and the name may hold any byte a
		// function name may.
		tl::small_string call{"'"};
		for (const char c : name) {
			if (c == '\'')
				call += "'\\''";
			else
				call += c;
		}
		call += '\'';
		if (!arguments.empty())
			call.append(" ").append(arguments);
		_executor.begin_line();
		status = _executor.run_input(call);
		// AN INTERRUPT IN A WIDGET GIVES THE LINE UP, and so does a TRAPxxx that
		// returns non-zero. A hook of the line is left alone by all but SIGINT's.
		if (const int by = _executor.interrupter();
		    by != 0 && !_executor.exit_requested() && (!hook || std::abs(by) == SIGINT)) [[unlikely]]
			_given_up = by > 0 ? 128 + by : 1;
	}
	// The rest is `execute`'s way out, for `execute`'s reasons: an `exit` in the
	// function ends the session, a `cd` in it (zoxide's widget) moves the prompt,
	// and a `trap` in it re-takes a disposition.
	if (scope.has_value()) {
		scope.reset();
	}
	// `exit 3` in it is the session's status; anything else leaves $? alone.
	if (leaves())
		_loop.request_stop();
	else
		_state.set_last_status(status_before);
	// A hook makes the prompt again only when it asks, and what it asked for is
	// what it had set at that moment (`PROMPT=x; zle reset-prompt; PROMPT=$old`).
	if (!hook)
		command_boundary();
	if (_trail != nullptr) [[unlikely]]
		_trail->settle();
	// It may have run a `git add`.
	_git_anew = _git_anew || children_before != _executor.children_seen();
	if (!hook && !_loop.prompt_was_reset())
		render_prompt();
	if (asked && !_prompt_git.asking() && _prompt_git.again()) [[unlikely]]
		_loop.owe_idle_work();
	_signals.reassert();
	return status;
}

std::int32_t session::edit_command_line() {
	// zsh 5.9's contrib `edit-command-line`, in C++: the line into a temporary
	// file, `${=${VISUAL:-${EDITOR:-vi}}} $file` on the terminal, and whatever
	// the file holds afterwards - trailing newlines dropped, as `$(<file)` drops
	// them - is the line, cursor at its end. The editor's status is not asked:
	// zsh reads the file back whatever it was.
	runtime::editor_console* const line = _state.editor();
	std::string_view text;
	if (line == nullptr || !line->read(runtime::editor_console::variable::buffer, text))
		return 1;

	std::string_view directory;
	if (!_state.lookup(std::string_view{"TMPDIR"}, directory) || directory.empty())
		directory = "/tmp";
	while (directory.size() > 1 && directory.ends_with('/'))
		directory.remove_suffix(1);
	tl::small_string path{directory};
	path += "/lesh-ecl.XXXXXX";
	const int fd = ::mkstemp(path.data());
	if (fd < 0) {
		runtime::report("edit-command-line: %.*s: %s", static_cast<int>(path.size()),
		                path.data(), std::strerror(errno));
		return 1;
	}
	(void)::fcntl(fd, F_SETFD, FD_CLOEXEC);
	tl::small_string contents{text};
	contents += '\n';
	bool wrote = true;
	for (std::size_t at = 0; at < contents.size();) {
		const ::ssize_t n = ::write(fd, contents.data() + at, contents.size() - at);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0) {
			wrote = false;
			break;
		}
		at += static_cast<std::size_t>(n);
	}
	::close(fd);
	if (!wrote) {
		runtime::report("edit-command-line: %.*s: %s", static_cast<int>(path.size()),
		                path.data(), std::strerror(errno));
		(void)::unlink(path.c_str());
		return 1;
	}

	// The editor's words, split on blanks as `${=...}` splits and each quoted,
	// then the file: `code --wait` is two words and a name, never `eval`'d. A
	// Ctrl-Z does nothing in it: once the editor stopped, its file would be gone
	// and nothing would read what is saved later.
	std::string_view editor;
	if (!_state.lookup(std::string_view{"VISUAL"}, editor) || editor.empty())
		if (!_state.lookup(std::string_view{"EDITOR"}, editor) || editor.empty())
			editor = "vi";
	tl::small_string command{"(trap '' TSTP; "};
	const auto quoted = [&command](std::string_view word) {
		command += '\'';
		for (const char c : word) {
			if (c == '\'')
				command += "'\\''";
			else
				command += c;
		}
		command += "' ";
	};
	const auto blank = [](char c) { return c == ' ' || c == '\t' || c == '\n'; };
	for (std::size_t at = 0; at < editor.size();) {
		if (blank(editor[at])) {
			++at;
			continue;
		}
		std::size_t end = at;
		while (end < editor.size() && !blank(editor[end]))
			++end;
		quoted(editor.substr(at, end - at));
		at = end;
	}
	quoted(path.view());
	command += ')';
	const std::int32_t status = _executor.run_input(command);

	tl::small_string edited;
	const bool read = read_file(path.view(), edited);
	(void)::unlink(path.c_str());
	if (!read)
		return status;
	while (!edited.empty() && edited.view().back() == '\n')
		edited.resize(edited.size() - 1);
	(void)line->write(runtime::editor_console::variable::buffer, std::string_view{});
	(void)line->write(runtime::editor_console::variable::lbuffer, edited.view());
	return status;
}

// --- The actions ------------------------------------------------------------

// Read with its `!` expanded: `echo !?it's?` is whole, and a line that names no
// event is over, whatever else it lacks.
bool session::typed_line_is_complete(std::string_view line) {
	if (!runtime::editor_expands_history(_state, line)) [[likely]]
		return syntax().line_is_complete(line);
	ensure_history_open();
	tl::string run;
	tl::string shown;
	switch (_executor.expand_typed(line, run, shown, /*trial=*/true)) {
	case runtime::history_answer::failed: return true;
	case runtime::history_answer::unchanged: return syntax().line_is_complete(line);
	default: return syntax().line_is_complete(run.view());
	}
}

std::int32_t session::accept_line(lesh_editor* editor, const lesh_invocation*, void* self) {
	session& me = *static_cast<session*>(self);

	std::size_t length = 0;
	if (lesh_buffer_length(editor, &length) != LESH_OK)
		return LESH_ERR_INVAL;
	me._accept_scratch.resize(length);
	std::size_t copied = 0;
	if (lesh_buffer_get(editor, me._accept_scratch.data(), length, &copied) != LESH_OK)
		return LESH_ERR_INVAL;
	me._accept_scratch.resize(copied);
	if (me._state.abbreviations() != nullptr) [[unlikely]]
		if (const std::int32_t status = me.expand_at_cursor(editor); status != LESH_OK)
			return status;

	// F-35, and the whole of what the syntax layer is asked at a prompt. An
	// incomplete line does not accept: it grows a newline and the continuation
	// prompt appears, which is what `> ` has always meant.
	if (!me._loop.editing_value() && !me.typed_line_is_complete(me._accept_scratch)) {
		std::size_t cursor = 0;
		if (lesh_cursor_get(editor, &cursor) != LESH_OK)
			return LESH_ERR_INVAL;
		// STAGED like any other write (A-12): one undo entry, one generation
		// bump, one redraw, because the loop commits and the action does not.
		return lesh_buffer_replace(editor, cursor, cursor, "\n", 1);
	}
	return lesh_accept_line(editor);
}

std::int32_t session::copy_to_clipboard(lesh_editor* editor, const lesh_invocation*,
                                        void* self) {
	session& me = *static_cast<session*>(self);
	std::size_t from = 0;
	std::size_t to = 0;
	std::int32_t active = 0;
	if (lesh_selection_get(editor, &from, &to, &active) != LESH_OK)
		return LESH_ERR_INVAL;
	if (active == 0) {
		from = 0;
		to = SIZE_MAX;   // the read clamps: the whole buffer
	} else {
		// vi's visual region includes the cluster under the cursor, as its own
		// verbs make it (vi.cpp's `visual_finish`); the selection does not.
		const auto& layers = me._loop.editor().keymaps.layers;
		if (!layers.empty() && layers.back().view() == "vi_visual")
			(void)lesh_position_move(editor, to, LESH_MOTION_NEXT_CLUSTER, &to);
	}
	std::size_t length = 0;
	(void)lesh_buffer_read(editor, from, to, nullptr, 0, &length);
	me._accept_scratch.resize(length);
	if (lesh_buffer_read(editor, from, to, me._accept_scratch.data(), length, &length) != LESH_OK)
		return LESH_ERR_INVAL;
	(void)me._loop.write_clipboard(me._accept_scratch.view());
	return LESH_OK;
}

std::int32_t session::copy_kill_to_clipboard(lesh_editor* editor, const lesh_invocation*,
                                             void* self) {
	session& me = *static_cast<session*>(self);
	std::size_t length = 0;
	// Nothing killed yet: nothing to copy, and not an error.
	if (lesh_kill_get(editor, nullptr, nullptr, 0, &length, nullptr) == LESH_ERR_NOTFOUND)
		return LESH_OK;
	me._accept_scratch.resize(length);
	if (lesh_kill_get(editor, nullptr, me._accept_scratch.data(), length, &length, nullptr)
	    != LESH_OK)
		return LESH_ERR_INVAL;
	(void)me._loop.write_clipboard(me._accept_scratch.view());
	return LESH_OK;
}

std::int32_t session::insert_last_word(lesh_editor* editor, const lesh_invocation* how,
                                       void* self) {
	session& me = *static_cast<session*>(self);
	if (me._providers.history == nullptr)
		return LESH_OK;
	me.ensure_history_open();
	last_word& last = me._last_word;
	std::size_t cursor = 0;
	if (lesh_cursor_get(editor, &cursor) != LESH_OK)
		return LESH_ERR_INVAL;

	// THE NEXT PRESS IS KNOWN BY THE LINE, as in zsh: the word is still there,
	// before the cursor and in its place, whatever was typed and deleted since.
	std::size_t from = cursor;
	std::size_t entries = 0;
	const std::size_t size = last.text.size();
	if (size != 0 && last.end == cursor) {
		me._accept_scratch.resize(size);
		std::size_t copied = 0;
		if (lesh_buffer_read(editor, cursor - size, cursor, me._accept_scratch.data(), size,
		                     &copied) == LESH_OK
		    && copied == size && me._accept_scratch == last.text) {
			from = cursor - size;
			entries = last.entries;
		}
	}

	const tl::unique<history_cursor> walk = me._providers.history->open_cursor();
	std::string_view entry;
	for (std::size_t i = 0; i <= entries; ++i)
		if (walk == nullptr || !walk->next(entry))
			return LESH_OK;
	const bool counted = how != nullptr && how->has_numeric_argument != 0;
	// No such word in that command: the line stays, and the next press asks the
	// same command again, as in zsh.
	if (!history_word(entry, counted ? how->numeric_argument : 1, last.text)) {
		last.text.clear();
		return LESH_OK;
	}
	last.end = from + last.text.size();
	last.entries = entries + 1;
	const std::int32_t status =
		lesh_buffer_replace(editor, from, cursor, last.text.data(), last.text.size());
	return status == LESH_OK ? lesh_cursor_set(editor, last.end) : status;
}

std::int32_t session::copy_previous_shell_word(lesh_editor* editor, const lesh_invocation* how,
                                               void* self) {
	session& me = *static_cast<session*>(self);
	std::size_t length = 0;
	std::size_t cursor = 0;
	if (lesh_buffer_length(editor, &length) != LESH_OK || lesh_cursor_get(editor, &cursor) != LESH_OK)
		return LESH_ERR_INVAL;
	me._accept_scratch.resize(length);
	if (lesh_buffer_get(editor, me._accept_scratch.data(), length, &length) != LESH_OK)
		return LESH_ERR_INVAL;
	const bool counted = how != nullptr && how->has_numeric_argument != 0;
	tl::small_string word;
	if (!previous_shell_word(me._accept_scratch, cursor, counted ? how->numeric_argument : 1, word))
		return LESH_OK;
	const std::int32_t status =
		lesh_buffer_replace(editor, cursor, cursor, word.data(), word.size());
	return status == LESH_OK ? lesh_cursor_set(editor, cursor + word.size()) : status;
}

std::int32_t session::toggle_sudo(lesh_editor* editor, const lesh_invocation*, void* self) {
	session& me = *static_cast<session*>(self);
	std::size_t length = 0;
	std::size_t cursor = 0;
	if (lesh_buffer_length(editor, &length) != LESH_OK || lesh_cursor_get(editor, &cursor) != LESH_OK)
		return LESH_ERR_INVAL;
	tl::small_string& line = me._accept_scratch;
	line.resize(length);
	if (lesh_buffer_get(editor, line.data(), length, &length) != LESH_OK)
		return LESH_ERR_INVAL;
	if (line.empty()) {
		// Nothing typed: the command before, which most often is the one that
		// wanted it.
		if (me._providers.history == nullptr)
			return LESH_OK;
		me.ensure_history_open();
		const tl::unique<history_cursor> walk = me._providers.history->open_cursor();
		std::string_view entry;
		if (walk == nullptr || !walk->next(entry))
			return LESH_OK;
		line.assign(entry);
		cursor = line.size();
	}
	std::string_view program;
	for (const std::string_view name : {"SUDO_EDITOR", "VISUAL", "EDITOR"})
		if (me._knowledge.variable(name, program) && !program.empty())
			break;
	std::string_view alias;
	if (!me._knowledge.aliases()->lookup_alias(first_word(line), alias))
		alias = {};
	tl::small_string changed;
	ui::toggle_sudo(line, program, alias, changed, cursor);
	const std::int32_t status =
		lesh_buffer_replace(editor, 0, length, changed.data(), changed.size());
	return status == LESH_OK ? lesh_cursor_set(editor, cursor) : status;
}

std::int32_t session::cancel_line(lesh_editor* editor, const lesh_invocation*, void* self) {
	// The editor half is the loop's - discard, paint `^C`, fresh prompt. What
	// this adds is the shell half: `$?` = 130 and the user's INT trap, fired at
	// the prompt, the zsh way (#98 decision 3). The flag is read by `execute`,
	// which the loop posts as an empty line the moment this returns.
	session& me = *static_cast<session*>(self);
	if (me._given_up == 0)
		me.note_cancel();
	return lesh_cancel_line(editor);
}

std::int32_t session::end_of_file(lesh_editor* editor, const lesh_invocation*, void* self) {
	session& me = *static_cast<session*>(self);
	std::size_t length = 0;
	if (lesh_buffer_length(editor, &length) != LESH_OK)
		return LESH_ERR_INVAL;
	// ONLY ON AN EMPTY LINE, which is every shell's rule: Ctrl-D with text typed
	// deletes forward in bash and zsh, and `delete_forward_char` is #119's, so
	// here it does nothing rather than doing something else.
	if (length != 0)
		return LESH_OK;
	// ZERO, and the session's own answer replaces it. This runs inside the loop's
	// dispatch and `$?` is the shell's - reading it here would be reading state
	// ADR-0011 gives one owner. `run` returns the shell's last status, so nothing
	// is lost by not guessing at it from the wrong side.
	// `set -o ignoreeof` (zsh, bash): the key says how to leave and stays.
	if (me._ignore_eof)
		return lesh_run_shell_function(editor, kIgnoredEof.data());
	if (me._has_jobs)
		return lesh_run_shell_function(editor, kLeaveWithJobs.data());
	return lesh_exit(editor, 0);
}

std::int32_t session::prompt_tick(lesh_editor*, const lesh_invocation*, void* self) {
	session& me = *static_cast<session*>(self);

	// IN THE LOOP, inside `fire_timers`. Everything written onto the snapshot here
	// is derived from a CLOCK and from nothing the shell owns, which is what makes
	// the write legal from this side: no `shell_state`, no executor, no variable.
	me._prompt_facts.tick = tick_now();
	fill_wall_clock(me._prompt_facts, me._prompt_engine.needs());

	ui::prompt::state facts = me._prompt_facts.view();

	// AND THE VARIABLE DOOR IS SHUT. A tick may only re-invoke clock-derived
	// elements (`engine::render_tick`'s contract says so), but the engine cannot
	// enforce that on a module it did not write: an `env` module that asked for a
	// wake it had no business asking for would be re-invoked here and would read
	// `shell_state` from the wrong side of the two roles - a timer expiry, which
	// is nobody's window on the shell's tables. With `getvar` null it reads as
	// UNSET instead - a wrong prompt for one frame, which is a bug someone finds,
	// rather than a read of a table mid-rewrite, which is a bug nobody
	// reproduces.
	facts.getvar = nullptr;
	facts.getvar_ctx = nullptr;

	const bool moved = me._prompt_engine.render_tick(facts);

	// ONLY IF THE BYTES ACTUALLY MOVED, and only if the engine is what the loop is
	// showing. A tick against a `$PS1` prompt is possible - a module can register
	// and arm a wake while the user's own `$PS1` owns the surface - and writing the
	// engine's output over it here would hand the surface over behind the rule's
	// back. THE SAME RULE, NOT A SECOND ONE: `_engine_owns_prompt` is what
	// `refresh_prompt` decided, and asking it again from a timer expiry is not
	// available anyway - half the question is about `shell_state`.
	if (moved && me._engine_owns_prompt) {
		me.show_prompt();
		// DIRECTLY, and this is the one place an action calls it. The loop is the
		// caller and is mid-turn with nothing staged, and what changed is
		// an OPTION rather than editor state - so there is no generation to bump
		// and no batch to apply, and the `_needs_render` flag the loop checks at
		// the end of a turn would never be set by anything that happened here.
		// #112's diff is what keeps this cheap: the changed cells are the ones the
		// spinner moved, and an unchanged frame never got this far.
		me._loop.render();
	}

	me.reconcile_prompt_timer();
	return LESH_OK;
}

// --- Running ----------------------------------------------------------------

void session::source_rc(std::string_view path) {
	if (path.empty())
		return;
	// DOT-SCRIPT SEMANTICS, no new machinery (#101 decision 2). A missing file is
	// silence - a shell that complained about the config file you never wrote
	// would be wrong on every fresh machine. There is no watchdog: a hanging rc is
	// the user's own code, and Ctrl-C answers it.
	tl::small_string source;
	if (!read_file(path, source))
		return;
	// The bytes as the line-by-line read gave them: a last line without its
	// newline gets one. The descriptor is `O_CLOEXEC` and `read_file` closed it
	// before returning, so nothing the rc starts can inherit it (#302).
	if (!source.empty() && source.back() != '\n')
		source.push_back('\n');
	// ON THIS EXECUTOR, so a function or a trap the rc defines belongs to the
	// session rather than to a throwaway - and so the deferred EXIT trap stays
	// deferred rather than firing at the end of the config file.
	(void)_executor.run_input(source);
	// The prompt the rc set, before the first paint.
	refresh_prompt();
}

int session::run(std::string_view rc_path, const lua::locations* lua) {
	// #98 decision 5: SIGSEGV, SIGBUS, SIGILL, SIGFPE and SIGABRT restore the
	// terminal and re-raise. From THE UI LAYER and not from the loop, because
	// process-wide dispositions belong to whoever owns the process - and only
	// where the disposition is still SIG_DFL, so ASan keeps its own.
	install_fatal_restore_handlers();

	// #101 decision 3: state, then rc, THEN the first read. The editing context
	// and the binding console already exist - this object's constructor built
	// them - so `bind` in an rc file reaches a real keymap registry, while
	// anything that needs a live read answers "the editor is not reading" (F-18).
	//
	// THE TERMINAL FIRST, THEN THE RC (#236). The rc's commands are foreground
	// commands like any typed one: each hands the terminal to its own group with
	// `tcsetpgrp` and the executor takes it back after the wait, and both calls
	// are made from a background group - legal only while SIGTTOU is ignored.
	// Until the first read entry nothing ignored it, so every external command in
	// `~/.leshrc` was stopped by the kernel before its exec. bash and zsh take the terminal and ignore
	// the job-control signals before they read a startup file; this is that take.
	// Only SIGTTOU and SIGTTIN - the precondition, not the hub - so #142's rule
	// below, that the hub's first take follows the rc, still holds.
	//
	// AND THE WHOLE OF JOB CONTROL'S STARTUP SINCE #243: wait to be the
	// foreground job, ignore SIGTSTP as well, lead a process group of our own.
	// Ctrl-Z in a builtin-only stretch of the rc used to stop the shell itself.
	//
	// JOB CONTROL IS ON FROM HERE, so a child forms a process group of its own
	// (#304): the runtime's default is a script's, where it never does.
	// And `set -o` and `$-` say so, as in zsh and bash.
	_state.set_forms_process_groups(true);
	_state.mutable_opts().monitor = true;
	_state.signals().set_catches_hangup();
	_loop.start_job_control();
	_state.set_shell_modes(&_loop.tty().command_modes());
	// THE RC, THEN INIT.LUA (#355, ADR-0027): both run when both exist, and
	// init.lua has the last word. Same stack - the host's, before the loop - and
	// the same terms: an error is one line and the shell comes up regardless. No
	// init.lua costs one `stat` and creates no `lua_State`. What init.lua writes
	// to is there before the rc, which may ask for it too.
	if (lua != nullptr) {
		_lua.emplace(_state, _executor, *lua);
		// THE EDITOR'S REGISTRY AND THE LOOP AS THE HOST (#259), before init.lua
		// runs: `lesh.keymap` and `lesh.action` write into the same registry a
		// key dispatches through, and a binding's `lesh.run` suspends to the loop.
		_lua->attach_editor(&context_of(_loop.editor()).actions(), &_loop.lua_host());
		// And the prompt verbs `lesh.prompt` reaches the engine through (#260).
		_lua->attach_prompt(&kLuaPromptVerbs);
		// And the completion registry `lesh.complete.provider` writes (#308).
		_lua->attach_completion(&_complete_abi);
		_lua->attach_terminal(&_loop.options().terminal);
		_loop.attach_lua(&*_lua);
		_lua_console.emplace(_state, *_lua);
	}
	source_rc(rc_path);
	// An `exit` in the rc leaves, and nothing more is read.
	if (_lua && !_executor.exit_requested() && _lua->run_init())
		refresh_prompt();
	// THE HISTORY IS SETTLED NOW (#262), after init.lua and the rc, as zsh reads
	// its history after its startup files: a `$LESH_HISTDIR` or `$SAVEHIST`
	// either set is the one it opens with. The open itself is the idle work's
	// first step since #356, which runs before the loop reads its first key; a
	// warning it prints is drawn under by a full repaint.
	_history_ready = true;
	apply_history_settings();

	// AFTER THE RC AND BEFORE THE LOOP, and both halves matter (#142). `install`
	// IS the first take - the same disposition rules `reassert` applies, applied
	// once - so running it after the rc is what lets an rc's `trap 'cmd' CHLD`
	// be seen by the hub and chained to, rather than stomped by a hub that had
	// already decided. Before `_loop.run()`, because from there on the only writes
	// are the ones `execute` makes on the way out of a command, and the loop must
	// find them settled.
	if (!_signals.install())
		LESH_LOG(log::level::warn, log::category::loop,
		         "some signal dispositions could not be installed");

	// `precmd` BEFORE THE FIRST PROMPT TOO (#260), as zsh runs it: a prompt a
	// hook builds has to be there from the start. Nothing has run, so the event
	// says status 0 and no time. Only when a hook exists does the prompt render
	// again.
	if (_state.hooked(LESH_HOOK_PRECMD)
	    || _state.has_hook(runtime::shell_state::hook_function::precmd)
	    || _state.has_hook(runtime::shell_state::hook_function::periodic)
	    || has_prompt_command()) {
		// A hook may ask the history (`fc -l`), and it runs before the loop.
		ensure_history_open();
		before_prompt(_state.last_status(), 0);
		refresh_prompt();
	}

	// AND THE READ, ON THIS THREAD (#201). This was `_loop.start(); _actor.run();
	// _loop.stop();` - a thread spawned for the editor and this one turned into
	// the shell's slot server. There is no thread and no slots: the loop turns
	// here until Ctrl-D, an `exit` or a hangup, calls `execute` and `port_call`
	// on this object as it goes, and returns with the terminal already restored -
	// `event_loop::run` leaves the read before it returns, which is the path
	// every exit takes.
	if (!leaves())
		_loop.run();

	// HISTORY, ON THE WAY OUT (ADR-0010 §Vacuum: "`save()` on interactive exit
	// flushes unwritten items to the log and does not vacuum"). After the read,
	// so nothing is walking the history any more - the autosuggester's fiber is
	// parked on its slot and the loop that would resume it has returned;
	// before the EXIT trap, because the trap's commands are run through the
	// executor and never reach `execute`, so there is nothing of theirs to wait
	// for. A failure costs the last few commands their place on disk and is not
	// worth refusing to exit over - `unwritable_items()` is what a caller that
	// wants to complain would read.
	// And the visits, which are in the same directory. What a server that is gone
	// was to be given is lost with the shell, as a kill loses it.
	if (_history_gated) {
		history::directory_store* const visits = _providers.own_directories;
		if ((_providers.own_history->waiting() || (visits != nullptr && visits->pending_bytes() != 0))
		    && _slow.wait_for(_history_dir, _state) && visits != nullptr)
			visits->write_waiting();
	}
	if (_providers.recorder != nullptr)
		(void)_providers.recorder->save();

	const bool exits = leave_jobs();

	// `exit` (#260): the subscribers, once, with the status the shell is about
	// to leave with, before the EXIT trap and before anything is torn down. The
	// loop has returned, so this is the host's stack and waiting is allowed.
	if (_state.hooked(LESH_HOOK_EXIT)) {
		lesh_hook_event ev{};
		ev.event = LESH_HOOK_EXIT;
		ev.status = _state.last_status();
		const int status_before = _state.last_status();
		_state.run_hooks(ev);
		_state.set_last_status(status_before);
	}

	// The EXIT trap, deferred all session, runs exactly once and here.
	// dash dies of a hang-up without it.
	const int status = !exits && _state.current_emulation().shell == runtime::emulation::sh
		? 128 + SIGHUP
		: _executor.finish(_state.last_status());
	// And the terminal back to the group that had it before us (#243), after
	// the trap - whose commands are still this session's foreground jobs.
	_loop.end_job_control();
	_state.set_forms_process_groups(false);
	_state.set_shell_modes(nullptr);
	if (!exits) {
		std::fflush(nullptr);
		_stand_ins.clear();
		struct sigaction dies {};
		dies.sa_handler = SIG_DFL;
		(void)::sigaction(SIGHUP, &dies, nullptr);
		(void)::raise(SIGHUP);
	}
	return status;
}

} // namespace

int run_interactive_shell(runtime::shell_state& state, tl::buffer_pool& pool,
                          const provider_bundle& given, int in, int out,
                          std::string_view rc_path,
                          prompt_extension_installer install_extensions,
                          const lua::locations* lua) {
	LESH_ASSERT(given.syntax != nullptr);
	LESH_ASSERT(given.prompt != nullptr);

	// THE TWO-TIER HISTORY (#193, ADR-0010) IS THE UI'S OWN. `syntax` and
	// `prompt` are shell facts the caller lends; history is nothing but editor
	// state - its data directory, its two files, its watch descriptor, its save
	// on the way out - so `main.cpp` does not build one and does not know how.
	// A caller that INJECTS a `history` (the tests, with a `vector_history_source`
	// or a store of their own) is left alone; a caller that leaves both verbs null
	// gets the real store, built here, outliving the session that borrows it and
	// freed before this function returns (ADR-0007).
	//
	// #101's decision is unchanged and is still made by NOT BUILDING ONE: only
	// the interactive path reaches this function.
	//
	// OPENED BY THE SESSION after its startup files and before its first read
	// (#262), which keeps the one warning `open` can print off a live edit line
	// (#98). Every way `open` can go wrong is a field of the report and a session
	// that runs with less - a history file somebody else wrote costs Tier 1 and
	// is never touched; a directory that cannot be created costs the disk entirely
	// and the session still remembers its own commands.
	//
	// #113's `runtime::history_store` and `~/.lesh_history` are wired to nothing
	// from here on. The class stays in the tree, compiling and tested, as the
	// historical implementation (ADR-0010 §Placement).
	std::optional<history::store> own_history;
	// AND THE VISITED DIRECTORIES (#251), on the same terms and in the same data
	// directory: built only when the caller left the history to this function
	// (so a test that injects a history never writes `directories.log` either).
	//
	// BUILT HERE, OPENED BY THE SESSION (#262). Both are memory-only until the
	// session has run init.lua and the rc, which may name `$LESH_HISTDIR` or
	// `$SAVEHIST`; then it opens them where those say, or in the default data
	// directory. No `$LESH_HISTDIR`, `$XDG_DATA_HOME` or `$HOME` leaves them
	// memory-only, which reads back as an empty history rather than an error.
	std::optional<history::directory_store> own_directories;
	provider_bundle providers = given;
	if (providers.history == nullptr && providers.recorder == nullptr) {
		own_history.emplace();
		own_history->set_vacuum_in_steps(true);
		providers.own_history = &*own_history;
		if (providers.directories == nullptr) {
			own_directories.emplace();
			providers.directories = &*own_directories;
			providers.own_directories = &*own_directories;
		}
		// ONE OBJECT, TWO VERBS: the read side is the `history_source` it already
		// is, and the write side is the same pointer under the other name.
		providers.history = &*own_history;
		providers.recorder = &*own_history;
	}
	LESH_ASSERT(providers.history != nullptr);

	session interactive{state, pool, providers, in, out, install_extensions};
	return interactive.run(rc_path, lua);
}

} // namespace lesh::ui
