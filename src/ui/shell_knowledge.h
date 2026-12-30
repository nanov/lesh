#pragma once

// WHAT THE SHELL KNOWS, as an interface THE HOST owns (#130, #135; spec §6.7,
// narrowed by ADR-0009; moved out of `src/leshper/` by #168 Phase B).
//
// The highlighter has to say whether `ll` is an alias, `cd` a builtin, `deploy`
// a function and `ls` a thing on `$PATH` (F-21). All four answers live in
// `shell_state`. This header used to be leshper's, declaring the SHAPE of the
// question so the editor could ask it without linking `lesh_runtime` - the CMake
// rule spec §4.4 made enforceable rather than reviewable. That was the right
// arrangement while the highlighter was leshper's too. It is not: what a command
// name IS is shell knowledge, and the editor only colours regions. So the whole
// question lives on this side now, `src/ui/shell_state_knowledge.h` implements it
// over the real state, and a test fakes it with a map. What crosses to the editor
// is `leshper::host::classify_command`, one `std::uint32_t` in abi.h's own
// LESH_COMMAND_* space, with everything below it - tables, `$PATH`, the sweep -
// on this side of the door.
//
// ONE OWNER, NO VERSION. #130 resolved this over a copy-on-write definitions
// version held by the request token, because the highlighter then ran on a
// helper thread while the loop mutated the tables. ADR-0009 dissolved that and
// ADR-0011 keeps it: the shell is the main thread, it owns `shell_state`, and a
// highlight, a port call and an execution are serialized on it - the highlight
// because it is a fiber the host resumes on that same thread, never beside it.
// So the implementation may hand back views into the state's own storage - there
// is nothing that could invalidate one mid-call - and this interface is a plain const reference, not a refcounted
// snapshot. The only version left is the editor's generation, already on the
// token.
//
// WHY TWO METHODS AND NOT ONE. #130 wrote "one method: command_kind(name)". The
// `$PATH` walk is a stat per directory and the request MEMOIZES it (F-22 keeps
// the filesystem off the keystroke path), so the walk has to run where the memo
// can see it. The shell's contribution to it is the VALUE of `$PATH` and nothing
// else. Folding the walk behind `classify` would put a filesystem sweep where
// the memo cannot see it and re-stat every candidate for every repeat of a name
// on the line. Both methods below are pure lookups; neither touches disk.
//
// The two are joined by `ui::classify_command_name` (`editor_host.h`), which is
// where the walk itself lives; the memo stayed on the request token, in leshper,
// because a cost cache that can never change an answer belongs with the caller
// (#168 Phase B).

#include "leshtl/small_string.h"
#include "substrate/unwind_canary.h"
#include "leshtl/heap.h"
#include "leshtl/vector.h"

#include <cstdint>
#include <cstdlib>
#include <string_view>

namespace lesh::syntax {
class alias_source;
}

namespace lesh::ui {

// What a command name IS, in the shell's own resolution order.
//
// The numbers are the ABI's `LESH_COMMAND_*` and registry.cpp static_asserts
// that they still agree. `unknown` is zero so that a caller who ignored a
// failed status reads the harmless answer rather than a confident wrong one.
enum class command_kind : std::uint8_t {
	unknown = 0,   // no table holds it and no $PATH directory has it
	external = 1,  // a regular executable file, found by the $PATH walk or named directly
	builtin = 2,   // the static builtin registry
	function = 3,  // a shell function
	alias = 4,     // an alias
};

// WHICH NAMES the completer is asking for (#139, spec 6.9).
//
// FIVE DOMAINS AND NOT ONE MERGED LIST, and the argument is F-21's. The first
// three are the same three tables the highlighter paints distinctly - a builtin
// is not a function is not an alias - and the completion pager's only v1
// description is a kind marker (spec 6.9), so a merged list would arrive with
// the one fact the marker needs already thrown away. Re-deriving it would mean
// `classify` per candidate, which is a second crossing per NAME instead of a
// second crossing per TABLE.
//
// `path_directory` is here rather than as a `$PATH` walk on the shell side for
// exactly #135's reason: the walk is a readdir per directory and it belongs
// where the memo and the other readdir already are, which is the completer, on
// the loop. What the shell contributes is the SPLIT of its own `$PATH` - the
// value it already owns, cut on `:` with POSIX's empty-element-means-`.` rule
// applied once, in the one place that knows whether the variable was unset or
// merely empty.
enum class name_domain : std::uint8_t {
	builtin = 0,         // the static builtin registry
	function = 1,        // shell functions
	alias = 2,           // aliases
	// Variable names, for a token that leads with `$`. The names only - a value
	// is not a completion, and copying every value out would copy the
	// environment on every Tab.
	variable = 3,
	// The elements of `$PATH`, in order, already split. Directories, not
	// commands: what is IN them is the completer's readdir.
	path_directory = 4,
	// The provider registry's domains (#308), appended and never reordered.
	// The shell's jobs, as `%n` with their text.
	job = 5,
	// The option names `setopt` takes.
	option = 6,
	// zsh's directory stack below the working directory, nearest first.
	directory_stack = 7,
	// Abbreviations (#383), as a command's name, with what they stand for.
	abbreviation = 8,
	// The user's own plugins (#540), with what they wait for.
	plugin = 9,
};

// ADR-0009's rule, made checkable (#151) - AND IT IS ABOUT EXECUTION, NOT ABOUT
// ONE WRITE (#211 §2.2, which is where the name came from).
//
// THE RULE IS "THE SHELL WRITES ITS OWN STATE, AND NOBODY READS IT WHILE IT
// DOES". Everything above depends on it - the bare pointers on the request
// token, the borrowed `string_view` out of `path`, the deleted copy-on-write
// version of #130 - and until this type existed it was a paragraph in an ADR
// that a future reader could only obey by remembering. What makes the rule
// checkable is that there are exactly TWO writers, `shell_side::execute` and
// `shell_side::port_call`, and both are entered from one place: the loop
// calling them (`event_loop::accept_current_line`, `finish_cancelled_line`,
// `call_port`).
//
// IT IS UP FOR A WHOLE COMMAND'S WALL-CLOCK, including every turn the host takes
// while the execution fiber is parked in a wait - so what it says is not "a write
// is in progress" but "the shell is executing, and a read taken now would be a
// read of state a command owns". The load-bearing guard against a reactor doing
// that is the emitters group's park; this is the tripwire that says so out loud.
//
// A PLAIN BOOL. It was an atomic because the flag was written on the shell
// thread and read wherever a reader happened to be, and a `bool` across those
// would have been the data race the assertion exists to catch. There is one
// thread.
//
// DEBUG-ONLY COST. The load lives inside `LESH_ASSERT` and compiles out in
// release; what remains is two stores per execution or port call, which is per
// COMMAND and not per keystroke.
class shell_executing_flag {
public:
	[[nodiscard]] bool executing() const noexcept { return _executing; }

	// Raised for the length of one execution. RAII rather than a pair of calls,
	// because what it brackets is a `virtual` the shell implements and may leave
	// by throwing.
	class scope : private unwind_canary::guard {
	public:
		explicit scope(shell_executing_flag& flag) noexcept : _flag(&flag) {
			_flag->_executing = true;
		}
		~scope() { _flag->_executing = false; }

		scope(const scope&) = delete;
		scope& operator=(const scope&) = delete;

	private:
		shell_executing_flag* _flag;
	};

	// Lowered for the length of a NESTED READ (#251's `zi`): the command is
	// stopped inside a builtin that is waiting for the editor, so nothing writes
	// shell state until it returns, and the editor's reads - the theme's
	// variables on a repaint - are the reads of an idle shell. Put back as it was.
	class pause : private unwind_canary::guard {
	public:
		explicit pause(shell_executing_flag& flag) noexcept
			: _flag(&flag), _was(flag._executing) {
			_flag->_executing = false;
		}
		~pause() { _flag->_executing = _was; }

		pause(const pause&) = delete;
		pause& operator=(const pause&) = delete;

	private:
		shell_executing_flag* _flag;
		bool _was;
	};

private:
	bool _executing = false;
};

// The shell's tables, asked one name at a time.
//
// Const throughout: leshper never mutates shell state, which is the whole of
// what makes ADR-0009's single owner work.
class shell_knowledge {
public:
	shell_knowledge() = default;
	virtual ~shell_knowledge() = default;
	LESH_TL_CLASS_HEAP

	shell_knowledge(const shell_knowledge&) = delete;
	shell_knowledge& operator=(const shell_knowledge&) = delete;

	// Alias, then function, then builtin - POSIX's order (2.3.1 for the alias,
	// 2.9.1.1 for the rest), and the order the executor searches in.
	//
	// `unknown` means "none of the three tables", NOT "no such command": the
	// caller walks `$PATH` next. An implementation that already knows a name is
	// external may answer `external` and skip the walk; the `shell_state` adapter
	// does not, because knowing costs a stat and the token is the side that
	// memoizes those.
	//
	// ONE LEVEL OF RESOLUTION FOR AN ALIAS, and never an expansion. `ll` in
	// `alias ll='ls -l'` is an alias and the answer stops there - the body is not
	// re-resolved to see what `ls` is. #95 is why: the highlighter's spans are
	// over the bytes the user typed, and an expanded alias's tokens live in a
	// text region that no position in the line can name.
	[[nodiscard]] virtual command_kind classify(std::string_view name) const = 0;

	// The shell's `$PATH`, borrowed. False when the variable is unset, which is
	// not the same as empty: POSIX gives an empty PATH one empty element, and an
	// empty element means the current directory.
	[[nodiscard]] virtual bool path(std::string_view& out) const = 0;

	// ANY of the shell's scalar variables, borrowed, by name (#216).
	//
	// `path` above is this method's one special case, and it was always one: the
	// only reason it has a name of its own is that `$PATH` is the one variable the
	// classifier needs and the split is POSIX's rather than the caller's. What
	// made a second, general method necessary is the theme - `LESH_COLOR_KEYWORD`,
	// `LESH_COLOR_COMMAND_UNKNOWN` and every other name an interning derives - and
	// there is no curated list of those to hard-wire, because ANY interned id is
	// themeable, a plugin's included.
	//
	// THE SHELL'S VARIABLE, NOT THE ENVIRONMENT'S, and the distinction is the same
	// one #124 recorded for `$PATH`: `LESH_COLOR_KEYWORD=blue` in `~/.leshrc` needs
	// no `export` to be seen, because what is read is `shell_state`'s own table.
	//
	// A READ AND NOTHING ELSE. It is why this is `shell_knowledge` and not
	// `shell_side`: shell_side's two verbs RUN CODE, this runs none, and #151's
	// precedent - the completer reading the tables directly from inside an
	// action - is the one this follows. ADR-0011 makes it a plain call: one
	// thread, and a read taken outside `execute`/`port_call` cannot be racing a
	// write.
	//
	// FALSE MEANS UNSET, which for the theme means "the default pen stands"; an
	// EMPTY value is set, and `style_grammar` reads it as the legal no-styling.
	// The two must not be flattened.
	//
	// A DEFAULTED BODY for `enumerate`'s reason: the growth rule for this door is
	// additive, every twelve-line fake in the tests keeps compiling, and a
	// knowledge with no shell behind it has no variables - which is the same
	// answer as "unset" and the right one.
	[[nodiscard]] virtual bool variable(std::string_view name, std::string_view& out) const {
		(void)name;
		(void)out;
		return false;
	}

	// THE ALIAS TABLE, as the parser reads it (#456): what a command stands for is
	// worked out by the parser over this, so completion follows the rules the line
	// will run by. Valid until a command runs. Null is no shell, and no alias.
	[[nodiscard]] virtual const syntax::alias_source* aliases() const { return nullptr; }

	// zsh's option of that name: `a{bc}` is `ab ac`, so what is inserted quotes it.
	[[nodiscard]] virtual bool braceccl() const { return false; }

	// Whether Enter may put something from the history in place of `word`, `!!`
	// or `^a^b^`: it names no command yet, and no unknown one either.
	[[nodiscard]] virtual bool history_word(std::string_view word) const {
		(void)word;
		return false;
	}

	// THE SHELL'S OWN EXECUTABLE, absolute (#409): what OSC 7577 tells a
	// terminal to start again. Empty when unknown, and nothing is reported.
	[[nodiscard]] virtual std::string_view own_path() const { return {}; }

	// WHETHER A UI SETTING MAY HAVE MOVED (#381 follow-up): the shell's count
	// of writes to `LESH_COLOR_*` and `LESH_<SCOPE>_CHROME`, into `out`. The
	// loop reads those variables again only when it moved. False - the default,
	// for a knowledge with no such count - is "unknown", and the loop reads
	// them every repaint, as it did before the count existed.
	[[nodiscard]] virtual bool ui_settings_generation(std::uint64_t& out) const {
		(void)out;
		return false;
	}

	// --- The enumeration read (#130's third verb, #139, spec 6.9) -------------

	// Every name of one domain, APPENDED to `into`. The caller clears.
	//
	// COPY-OUT, WHERE THE OTHER TWO BORROW, and that is the whole point of the
	// method existing rather than an iterator or a view. `classify` and `path`
	// answer ONE question and are asked at keystroke frequency, so borrowing is
	// what keeps them free. This one hands over a WHOLE TABLE to a caller that
	// then sorts, filters and de-duplicates it, and it is asked once per Tab per
	// domain - human frequency. A view would be a view over storage that the
	// next `unset`, `alias` or function definition invalidates, held by a
	// completer that has already gone back to the loop's poll; the copy is what
	// makes the lifetime the caller's. #137 records a cached command list as the
	// v2 that makes it free.
	//
	// ASKED FROM INSIDE AN ACTION (#151), and that is legal by ADR-0009 rather
	// than in spite of it. The loop reads shell state while nothing EXECUTES,
	// and nothing can: `execute` and `port_call` are the only writers, and the
	// loop is what CALLS them - so a dispatch is by construction not inside
	// either (it was "blocked in `wait_on_shell` for the whole of each" until
	// #201, which is the same argument with a thread in it). #139 routed this
	// through a round trip on the actor's `enumerate` slot; #151 deleted the
	// slot, because a copy the loop makes for itself and a copy the shell makes
	// for it are the same copy with one less protocol. `shell_executing_flag`
	// above is the tripwire that keeps the argument true.
	//
	// NO `$PATH` WALK HERE, for the same reason #135 gave for splitting `path`
	// out of `classify`: the walk is a readdir per directory and it belongs on
	// the side that memoizes it - which is the completer, in the loop, where the
	// directory walk it is already doing lives. `path_directory` hands over the
	// SPLIT of the value and stops there. Folding the sweep in would put a
	// filesystem walk on the shell's side of the two roles, serialized ahead of
	// the next execution, to answer a question the loop was about to walk anyway.
	//
	// A DEFAULTED BODY, not a pure virtual: this arrived after two
	// implementations and several fakes, and #130's growth rule for this door is
	// additive. A knowledge with no tables to walk answers nothing, which reads
	// as an empty shell rather than as an error.
	virtual void enumerate(name_domain which, tl::vector<tl::small_string>& into) const {
		(void)which;
		(void)into;
	}

	// `enumerate`, with a short DESCRIPTION per name appended to `details` in
	// step (#308): a variable's or an alias's value, an option's state, a
	// stack entry's position. What a completion popup's detail column shows.
	// Defaulted to `enumerate` with every description empty.
	virtual void enumerate_described(name_domain which, tl::vector<tl::small_string>& names,
	                                 tl::vector<tl::small_string>& details) const {
		enumerate(which, names);
		details.resize(names.size());
	}

	// --- The interrupt read (#241) -------------------------------------------

	// Whether the shell still owes a SIGINT: its handler recorded one, and no
	// command boundary has answered it yet.
	//
	// ASKED BY THE LOOP BEFORE A SIGINT BECOMES `cancel_line`. The hub hears every
	// SIGINT the shell does, including the ones that land while a command runs -
	// a busy loop, a `$( )` whose child shares the shell's group - and the command
	// answers those itself: it abandons the line, or the INT trap runs and the
	// line goes on. By the time the loop is back at the prompt, the byte the
	// signal left in the self-pipe (inline) or in `_deferred_signals` (on the
	// fiber) is the SAME interrupt, and replaying it painted `^C` and a prompt a
	// second time and overwrote `$?` with 130. A Ctrl-C typed at the prompt is
	// still pending here when the loop asks, because nothing between the
	// handler and this read runs a command boundary.
	//
	// A READ AND NOTHING ELSE, so it is knowledge and not a `shell_side` verb.
	// DEFAULTED TO TRUE: with no shell behind the loop, every SIGINT is the
	// editor's - which is what every fake in the loop's tests has always meant.
	[[nodiscard]] virtual bool interrupt_pending() const { return true; }
	// Whether a trap waits for another signal, which zsh runs at the prompt too.
	// For SIGCHLD only when a job's process ended (`job_ended`): the programs of
	// lesh's own prompt would start it over and over.
	[[nodiscard]] virtual bool trap_owed(bool /*job_ended*/) const { return false; }

	// Whether that interrupt ABANDONS the command running now (#242): pending,
	// no INT trap, an interactive shell - #52's interactive default. Asked by
	// the input wait, which ends early for exactly this and nothing else, so
	// `read` can return 130 rather than go on reading the next line. With a trap
	// the command goes on, and so does the read.
	//
	// DEFAULTED TO FALSE: with no shell behind the loop there is no command for
	// an interrupt to abandon, and an input wait ends only when it is readable.
	[[nodiscard]] virtual bool interrupt_abandons_command() const { return false; }
};

// The answer when no shell has been attached to the token.
//
// Tables empty, `$PATH` from the process environment - which is precisely what
// the highlighter did before this door existed, and what a leshper embedded in
// something that is not this shell would want. Named rather than left as a
// silent `getenv` inside the ABI, so that "where did that PATH come from" has an
// object to point at.
//
// The environment belongs to the shell, which is the only side that writes it;
// a reader that is not the shell is reading a table that could be changing under
// it. That is a pre-existing property of `getenv`, unchanged
// here, and it is one more reason the wired-up path passes a real
// `shell_knowledge` instead.
class environment_knowledge final : public shell_knowledge {
public:
	[[nodiscard]] command_kind classify(std::string_view) const override {
		return command_kind::unknown;
	}

	[[nodiscard]] bool path(std::string_view& out) const override {
		const char* value = std::getenv("PATH");
		if (value == nullptr)
			return false;
		out = std::string_view{value};
		return true;
	}

	// AND `variable` IS NOT EXTENDED TO THE ENVIRONMENT (#216). `$PATH` is here
	// because the classifier is useless without one and the process environment is
	// the only honest guess left when no shell is attached. A theme has no such
	// need: with no shell there is nothing to theme but the defaults, and reading
	// `LESH_COLOR_*` out of `environ` would be a second configuration source with
	// different rules from the documented one - the shell's variable, no `export`
	// required. The base class's false is the answer, and it means "no shell, no
	// overrides".
};

} // namespace lesh::ui
