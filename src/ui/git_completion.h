#pragma once

// GIT'S COMPLETIONS (#464): its subcommands, their options, and what stands
// after them.
//
// TWO SOURCES MAKE ONE SPEC. lesh's own text (`git_options.h`) says what the
// options of the common subcommands do. Git itself says which options there are:
// `git <cmd> --git-completion-helper-all` prints a subcommand's, without a word
// about them. Where git has answered, a described option it does not name is not
// offered, and one that only git names is offered without a description - or
// with that of fish's `git.fish`, when there is one.
//
// GIT IS NEVER ASKED ON A KEY. A completion that would like an answer writes the
// question down; `step`, the session's idle work, puts one at a time, and the
// next completion has the answer. The first list is what lesh knows by itself.
//
// WHAT IS RUN. Only the git `$PATH` finds, and only for a subcommand that `git
// --list-cmds=parseopt` names: the builtins whose arguments git's own parser
// reads, so no `git-foo` of `$PATH`, no alias and no script ever runs. It runs
// in an empty repository of its own beside the spec cache, never in the user's:
// a few of git's programs write files whatever they are asked.
//
// KEPT PER SUBCOMMAND AND GIT BINARY, in memory and in the spec cache (`git.
// helper` is the list of builtins, `git-commit.helper` the options of commit),
// under the binary's path, size, times and inode: an updated git is asked again.
//
// NOTHING BEFORE THE FIRST COMPLETION OF GIT, not even the state below. Then a
// subcommand is built when a line first names it.
//
// AND THE FILES THAT CHANGED (#475), for `add`, `restore` and the others that
// take them: git_changes.h has where they come from, `offer_changes` which of
// them each subcommand is offered. That question does go to git in the user's
// own repository.

#include "spec/command_spec.h"
#include "ui/completion_provider.h"
#include "ui/git_changes.h"
#include "leshtl/heap.h"

#include <string_view>

namespace lesh::lua {
struct run_spec;
struct run_outcome;
}

namespace lesh::ui {

class git_completion final : public completion_provider {
public:
	git_completion() noexcept;
	~git_completion() override;

	bool complete(const provider_request& request, provider_sink& sink) const override;
	// A word begins (#475): `git add `, and what changed is asked before Tab is.
	void word_begins(const provider_request& request);

	// Fish's files, borrowed: `git.fish` when there is one.
	void set_fish(fish_completions* fish) noexcept { _fish = fish; }

	// Runs a program and gives its output to `done`, later and never inside the
	// call. False when it did not start. Without one git is never asked.
	using done_fn = void (*)(void* userdata, const lua::run_outcome& outcome);
	using run_fn = bool (*)(void* runner, const lua::run_spec& spec, done_fn done, void* userdata);
	void set_runner(run_fn run, void* runner) noexcept {
		_run = run;
		_runner = runner;
	}
	// What `git status` reads for the repository's configuration (git_stand_in.h).
	void set_stand_ins(git_stand_ins* stand_ins) noexcept { _stand_ins = stand_ins; }
	// Called when there is work for `step`.
	using owe_fn = void (*)(void* userdata) noexcept;
	void on_work(owe_fn owe, void* userdata) noexcept {
		_owe = owe;
		_owe_userdata = userdata;
	}
	// Called when what changed is known, or will not be.
	void on_changes(owe_fn ready, void* userdata) noexcept {
		_ready = ready;
		_ready_userdata = userdata;
	}
	void set_clock(git_changes::clock_fn now);
	// Asks git one question, or writes one answer to the cache. False when there
	// was nothing to do.
	bool step();
	// Any command may have changed `$PATH` or git.
	void command_boundary() noexcept;

private:
	struct state;
	[[nodiscard]] state& state_for(const provider_request& request) const;
	enum class changes : std::uint8_t {
		not_here,  // the spec answers
		offered,
	};
	changes offer_changes(const provider_request& request, const spec::position& at,
	                      provider_sink& sink) const;
	// Whether the subcommand is one that nobody gives the branch they are on.
	bool leaves_the_current(const spec::position& at) const;
	// What stands after a subcommand whose names its spec cannot tell apart
	// (#407): `tag -d` takes tags, `push --delete origin` branches of there.
	bool offer_names(const provider_request& request, const spec::position& at,
	                 provider_sink& sink) const;
	// `request` with the alias it uses in its place, and with where git looks.
	// False when it is in a repository that only the shell can name.
	bool meant(provider_request& request) const;
	static void answered(void* self, const lua::run_outcome& outcome);
	static void changes_answered(void* self, const lua::run_outcome& outcome);
	void take_changes(const lua::run_outcome* outcome);

	fish_completions* _fish = nullptr;
	run_fn _run = nullptr;
	void* _runner = nullptr;
	git_stand_ins* _stand_ins = nullptr;
	owe_fn _owe = nullptr;
	void* _owe_userdata = nullptr;
	owe_fn _ready = nullptr;
	void* _ready_userdata = nullptr;
	tl::unique<state> _state;  // made by the first completion
};

} // namespace lesh::ui
