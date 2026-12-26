#pragma once

// THE PROVIDER REGISTRY (#308 phase 1): context-aware completion, fish's shape.
//
// WHAT CHANGES AT TAB. The v1 trio (completion.h) answered every argument with
// paths. A Tab on an ARGUMENT now first asks the registry for the command the
// argument belongs to - one hash lookup on its name - and a provider that
// answers decides what is offered: `cd` answers directories, `kill` signals
// and jobs, `git` its subcommands and branches. A command nobody provides for
// pays that one lookup and gets the paths it always got. Command position, a
// `$name` and a redirection target never reach the registry: the trio already
// answers those exactly.
//
// FOUR TIERS, first answer wins: the USER's (`lesh.complete.provider`, Lua),
// the hand-written CORE (completion_core.cpp), FISH's completion files read at
// runtime (fish_completion.h), and the generic FALLBACK - a user's `*`
// provider, then the paths. A provider that returns false passes the question
// down a tier, which is how a user provider can refine one command and leave
// the rest of it to the core.
//
// A PROVIDER FINDS, THE COMPLETER FILTERS. A provider is called ONCE per Tab
// and puts every candidate it has into the sink, unfiltered; the completer
// then runs its own matcher over them, stage by stage, exactly as it does over
// a directory listing - so `case`, `fuzzy`, quoting and the popup's match
// spans apply to a provider's candidates for free and no provider re-implements
// them. What a provider cannot list - the files of the word's directory, the
// commands on `$PATH` - it asks for (`files`, `directories`, `commands`), and
// the completer's own cached walks answer.
//
// NOTHING ALLOCATES PER KEYSTROKE. The registry is touched only by a Tab (and
// by the re-list a typed character over an open menu is). The staging arena,
// the word arena and the candidate vectors are the completer's members, kept
// across Tabs at their high-water marks.

#include "spec/command_spec.h"
#include "ui/shell_knowledge.h"
#include "ui/slow_paths.h"
#include "leshper/effect.h"
#include "leshper/state.h"
#include "leshtl/heap.h"
#include "leshtl/name_table.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

typedef struct lesh_registry lesh_registry;

namespace lesh::ui {

class docker_names;
class background_names;
class fish_completions;
class git_completion;
class git_refs;
class man_options;
class provider_sink;
class suitable_files;

using source_patience = leshper::want_completion::patience;

// Where in the command the word being completed sits (#308). Command
// position, a parameter and a redirection target are answered by the trio and
// never reach a provider; they are named so a provider's context is one
// vocabulary with the completer's.
enum class completion_context : std::uint8_t {
	argument = 0,      // an operand
	option = 1,        // the word starts with `-`
	option_value = 2,  // the word after one that starts with `-`
	command = 3,
	parameter = 4,
	redirection = 5,
};

// The context's name, as Lua sees it.
[[nodiscard]] std::string_view context_name(completion_context context) noexcept;

// Which tier answered.
enum class provider_source : std::uint8_t {
	none = 0,      // the trio, no provider asked
	user = 1,      // `lesh.complete.provider`
	core = 2,      // hand-written, shipped
	fish = 3,      // a fish completion file
	fallback = 4,  // the user's `*` provider
	man = 5,       // the options of its manual page (#407)
};

// What a provider is asked.
//
// `words` are the words of the simple command the cursor is in, UNQUOTED, the
// command name first and the word being completed last - as typed up to the
// cursor. Assignments before the command and redirections are not words.
// Views into the completer's arena, valid for the call.
struct provider_request {
	std::span<const std::string_view> words;
	std::size_t current = 0;  // into `words`; always its last index
	std::string_view prefix;  // `words[current]`
	completion_context context = completion_context::argument;
	// The shell's tables, or null with no shell attached.
	const shell_knowledge* knowledge = nullptr;
	// A pause in the typing asked (#453), and no key.
	bool automatic = false;
	// A list for this word is on the screen already (#461).
	bool open = false;
	// What to do about a program that has not answered yet (#475).
	source_patience waits = source_patience::none;
	// What may not answer (#474), or null: a file is asked only through it.
	slow_paths* slow = nullptr;
	// The names in repositories (#407), or null: then none are offered. The
	// repository is the one `repository` is in, or with none given `$PWD`.
	git_refs* refs = nullptr;
	std::string_view repository;
	// The branch HEAD is on goes behind the other local ones: what the command does
	// is never wanted for it.
	bool current_last = false;
	[[nodiscard]] bool may_read(std::string_view path, bool named = false) const {
		return slow == nullptr || slow->may_read(path, named);
	}
	// For a file that was read without a look at where it is (`slow_paths`).
	[[nodiscard]] bool may_read_own(std::string_view path) const {
		return slow == nullptr || slow->may_read_own(path);
	}

	[[nodiscard]] std::string_view word(std::size_t at) const noexcept {
		return at < words.size() ? words[at] : std::string_view{};
	}
	// The command's name: `words[0]` with any directory taken off, so
	// `/usr/bin/git` asks for `git`.
	[[nodiscard]] std::string_view command() const noexcept;
	// The word before the one being completed, or empty.
	[[nodiscard]] std::string_view previous() const noexcept {
		return current == 0 ? std::string_view{} : words[current - 1];
	}
};

// One provider. Stateless as far as the registry is concerned: called on the
// loop's thread, inside an action, and never concurrently.
class completion_provider {
public:
	completion_provider() = default;
	virtual ~completion_provider() = default;
	LESH_TL_CLASS_HEAP

	completion_provider(const completion_provider&) = delete;
	completion_provider& operator=(const completion_provider&) = delete;

	// True when it answered, even with nothing; false passes the request to the
	// next tier.
	[[nodiscard]] virtual bool complete(const provider_request& request,
	                                    provider_sink& sink) const = 0;
};

// What a provider writes into. Implemented by the completer (completion.cpp),
// which owns every byte of it.
class provider_sink {
public:
	provider_sink() = default;
	provider_sink(const provider_sink&) = delete;
	provider_sink& operator=(const provider_sink&) = delete;

	// One candidate: its bare label (quoted by the completer), how it trails,
	// its description (clipped, at a character boundary, to 200 bytes), and
	// where it came from - which is what the popup's kind letter says.
	virtual void add(std::string_view label,
	                 leshper::pager_kind kind = leshper::pager_kind::word,
	                 std::string_view description = {},
	                 leshper::pager_origin origin = leshper::pager_origin::none) = 0;
	// A candidate the matcher does NOT filter: it replaces the word whatever
	// was typed (`cd -<Tab>` offering the directory stack).
	virtual void add_replacement(std::string_view label, leshper::pager_kind kind,
	                             std::string_view description) = 0;

	// What follows completes only the word's tail past its first `bytes`
	// (unquoted) bytes: `--color=al<Tab>` narrows by 8 and offers `always`,
	// which replaces `al` (#407). Ignored when those bytes are quoted in the
	// buffer; call it before adding.
	virtual void narrow(std::size_t bytes) = 0;

	// The generic answers, from the completer's own walks: the entries of the
	// word's directory, only its directories, the subdirectories of `base`
	// (CDPATH) offered as names relative to it, and the command names.
	virtual void files() = 0;
	// This word is a key's to complete (#453): an automatic popup shows nothing
	// for it, not even what another source has.
	virtual void leave_to_key() = 0;
	// This answer may be another one for another letter of the same word (#457):
	// a function of the user's was asked. The open popup then asks again after
	// the pause instead of filtering what it holds. A native provider and a
	// spec answer alike for every spelling `same_answer_for` (completion.cpp)
	// accepts, and need not say so.
	virtual void answer_depends_on_word() = 0;
	// This answer is one thing for a word that begins with `head` and another for
	// one that does not (#464); the open popup asks again when that changes. One
	// `head` per answer, a literal.
	virtual void answer_changes_at(std::string_view head) { (void)head; }
	// A program is still being asked (#475), and nothing is offered: only where
	// `provider_request::waits` allows it. The question is put again.
	virtual void wait() {}
	// The files after all, where nothing that was put in matches (#475).
	virtual void files_if_nothing() {}
	// The candidate `label`, a literal, stands first in the list whatever its
	// order is (#475).
	virtual void put_first(std::string_view label) { (void)label; }
	// What is added from here on stands in the list as it was added, behind what
	// was added before, and in front of the files (#407).
	virtual void in_order() {}
	// What was added is an answer although this provider passes the question on
	// (#407): the scripts of `yarn`, beside whatever a spec says of its commands.
	virtual void answers_in_part() {}
	// The rows from here on are listed under `title` where the list shows groups
	// (`lesh.complete{ groups = true }`), or under none (#407).
	virtual void section(std::string_view title) { (void)title; }
	// The files that `suits` names (`spec::suits_a`) stand in front of the others.
	virtual void suitable(std::string_view suits) { (void)suits; }
	virtual void directories() = 0;
	virtual void directories_in(std::string_view base) = 0;
	virtual void commands() = 0;
	// Only those that are files: what `sudo` can run (#407).
	virtual void programs() { commands(); }

	// Completes as if `words[from]` were the command: `sudo git ch<Tab>`
	// asks git's provider. Files when nothing answers.
	virtual void delegate(const provider_request& request, std::size_t from) = 0;

	// `command`'s `node` may take a subcommand where the word stands (#461), which
	// is where the ones used most are listed first. For a spec to say.
	virtual void subcommands_of(std::string_view command, const spec::command_spec& spec,
	                            spec::index node) {
		(void)command;
		(void)spec;
		(void)node;
	}

	// The editor's registry, for the widget and keymap names; null without one.
	[[nodiscard]] virtual lesh_registry* editor_registry() const noexcept = 0;

protected:
	~provider_sink() = default;
};

// A user's provider, as the registry stores it: a function and its data.
// `request` is an opaque `provider_call` the function hands back to the
// accessors below; true when it answered.
using user_provider_fn = bool (*)(void* call, void* userdata);

// The accessors a `user_provider_fn` reaches its call through - what the Lua
// door (`lesh.complete.provider`) calls, and what a C++ test does.
struct provider_call {
	const provider_request* request;
	provider_sink* sink;
};

// THE REGISTRY. Owned by the session; the completer borrows it.
class provider_registry {
public:
	provider_registry() noexcept;
	~provider_registry();
	LESH_TL_CLASS_HEAP

	provider_registry(const provider_registry&) = delete;
	provider_registry& operator=(const provider_registry&) = delete;

	// The hand-written core for `name`, replacing any. Borrowed: the core's
	// providers are statics. The constructor registers the shipped set.
	void set_core(std::string_view name, const completion_provider* provider);

	// A user provider for `name` (`*` is the fallback tier), replacing the
	// one registered before; a null `fn` removes it. The registrant keeps the
	// handle's generation: this table only knows who answers now.
	void set_user(std::string_view name, user_provider_fn fn, void* userdata);
	// A user SPEC for `name` (#407), in the same slot: `hooks` resolve it -
	// building it on its first Tab - and answer its escape hatches. Borrowed;
	// replaced or removed as `set_user` replaces and removes.
	void set_user_spec(std::string_view name, const spec::owner_hooks* hooks, void* userdata);
	[[nodiscard]] bool has_user(std::string_view name) const noexcept;
	// A LUA BUILTIN'S SPEC (#422), in a slot of its own: asked after the user
	// provider of the name and before the core. Null `hooks` removes it.
	void set_builtin_spec(std::string_view name, const spec::owner_hooks* hooks, void* userdata);
	// The builtin spec of `name`, built if it was not; null for none. What the
	// highlighter checks a line against: a builtin's spec is the whole truth
	// about its arguments, where a completion source's need not be.
	[[nodiscard]] const spec::command_spec* builtin_spec(std::string_view name) const;

	// Fish's files (fish_completion.h). Owned; replaceable for tests.
	void set_fish(tl::unique<fish_completions> fish) noexcept;
	[[nodiscard]] fish_completions* fish() noexcept { return _fish.get(); }
	// Git's own (git_completion.h), which may want a program run.
	[[nodiscard]] git_completion& git() noexcept { return *_git; }
	// Docker's containers and images (#407), which want the loop's poll.
	[[nodiscard]] docker_names& docker() noexcept { return *_docker; }
	// What an everyday command takes and the machine knows (background_names.h): the
	// source for `command`, made by the first question to it, or null.
	[[nodiscard]] background_names* background(std::string_view command);
	// The names in repositories (#407). Reads nothing until it is asked.
	[[nodiscard]] git_refs& refs() noexcept { return *_refs; }

	// The editor's registry, for widget and keymap names. Borrowed.
	void set_editor_registry(lesh_registry* registry) noexcept { _editor = registry; }
	[[nodiscard]] lesh_registry* editor_registry() const noexcept { return _editor; }

	// The end of a command: the fish directories' watch is drained, and a
	// change forgets every spec read so far.
	void command_boundary() noexcept;

	// What a completion leaves for later: the spec cache's writes (#407 phase 4)
	// and the questions to git (#464). `owe` is called when there is any, and
	// `idle_step` does one, false when there was none. The session calls it as
	// idle work, after the frame.
	using owe_fn = void (*)(void* userdata) noexcept;
	void on_work(owe_fn owe, void* userdata) noexcept;
	bool idle_step();
	// Reads one more piece of a large repository, a manual page or a background
	// source, or asks Docker (#407); false when none is owed.
	// It starts no program, so it need not wait for one that runs.
	bool read_step();
	// `ready` is called when a source that a completion waits for has its answer.
	void on_source_done(owe_fn ready, void* userdata) noexcept;

	// Which files suit the word, where the source that answered did not say (#407).
	[[nodiscard]] std::string_view suitable_for(const provider_request& request);

	// Asks the tiers for `request`, in order. True when one answered, and
	// `source` says which.
	bool dispatch(const provider_request& request, provider_sink& sink, provider_source& source);

	// A word begins after `words` (#475): git's own programs may start on what it
	// takes. False, after one comparison, for any other command.
	void word_begins(const provider_request& request);

	// For the tests and the bench: how many lookups found no entry at all.
	[[nodiscard]] std::size_t lookups() const noexcept { return _lookups; }

private:
	struct user_slot {
		user_provider_fn fn = nullptr;
		const spec::owner_hooks* spec = nullptr;
		void* userdata = nullptr;

		[[nodiscard]] bool live() const noexcept { return fn != nullptr || spec != nullptr; }
		// Asks it; true when it answered.
		bool ask(const provider_request& request, provider_sink& sink) const;
	};
	struct entry {
		user_slot user;
		user_slot builtin;
		const completion_provider* core = nullptr;
	};

	tl::name_table<entry> _entries;
	user_slot _fallback;
	tl::unique<fish_completions> _fish;
	tl::unique<git_completion> _git;
	tl::unique<git_refs> _refs;
	tl::unique<docker_names> _docker;
	static constexpr std::size_t k_backgrounds = 4;
	tl::unique<background_names> _backgrounds[k_backgrounds];
	tl::unique<man_options> _man;            // made by the first `-` nobody else knows
	tl::unique<suitable_files> _suitable;  // made by the first list of files
	owe_fn _owe = nullptr;
	void* _owe_userdata = nullptr;
	owe_fn _source_done = nullptr;
	void* _source_done_userdata = nullptr;
	lesh_registry* _editor = nullptr;
	std::size_t _lookups = 0;
};

// The directory a command would start in: `$PWD`, without a `/` at its end. False
// when the shell has none.
[[nodiscard]] bool start_directory(const provider_request& request, tl::small_string& into);
// And where `-C value` takes it from `at`, by the text alone, with `~` read. False,
// and `at` as it was, when only the shell can say.
[[nodiscard]] bool go_to(const provider_request& request, std::string_view value,
                         tl::small_string& at);

// Where the command begins that `words` run through another (`sudo -u root git
// ...`), as an index into them; 0 when `words[0]` is no such command or names
// none yet.
[[nodiscard]] std::size_t wrapped_command(std::span<const std::string_view> words) noexcept;

// The shipped core (completion_core.cpp): registers every hand-written
// provider into `into`.
void register_core_providers(provider_registry& into);

} // namespace lesh::ui
