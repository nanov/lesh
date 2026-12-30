// THE HAND-WRITTEN CORE (#308 phase 1): the providers lesh ships, one per
// family of commands, registered under every name in the family.
//
// Each is a static object with no state but a cache the one loop thread
// owns. What a provider reads of the shell it reads through the request's
// `shell_knowledge` - the same door the trio uses - and what it reads of the
// filesystem (an ssh config) it reads with plain POSIX calls the release binary
// already imports. A repository's names are git_refs.h's, a project's scripts and
// targets project_completion.h's.

#include "ui/completion_provider.h"

#include "ui/background_names.h"
#include "ui/completion.h"
#include "ui/git_refs.h"
#include "ui/project_completion.h"
#include "ui/spec_completion.h"
#include "ui/ssh_hosts.h"
#include "leshper/abi.h"
#include "lua/themes.h"
#include "ui/prompt/themes.h"
#include "runtime/alias_packs.h"
#include "runtime/builtins.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"

#include <csignal>
#include <cstdio>
#include <initializer_list>
#include <cstdint>
#include <string_view>

namespace lesh::ui {
namespace {

using leshper::pager_kind;
using leshper::pager_origin;

[[nodiscard]] bool starts_with(std::string_view text, std::string_view head) noexcept {
	return text.size() >= head.size() && text.substr(0, head.size()) == head;
}


// One domain of the shell's tables, described, into the sink.
void offer_domain(const provider_request& request, provider_sink& sink, name_domain which,
                  pager_origin origin) {
	if (request.knowledge == nullptr)
		return;
	tl::vector<tl::small_string> names;
	tl::vector<tl::small_string> details;
	request.knowledge->enumerate_described(which, names, details);
	for (std::size_t i = 0; i < names.size(); ++i)
		sink.add(names[i], pager_kind::word, i < details.size() ? std::string_view{details[i]}
		                                                        : std::string_view{},
		         origin);
}

// --- cd, pushd, popd, rmdir, zi ----------------------------------------------

class directories_provider final : public completion_provider {
public:
	bool complete(const provider_request& request, provider_sink& sink) const override {
		const std::string_view command = request.command();
		const std::string_view prefix = request.prefix;
		const bool stack_command = command == "cd" || command == "pushd" || command == "popd";
		// `cd -<Tab>` (#308): the directory stack. `cd` takes no `+N`, so it is
		// offered the directories themselves, replacing the `-`; `pushd` and
		// `popd` take the positions.
		if (stack_command && (prefix == "-" || (!prefix.empty() && prefix.front() == '+'))) {
			if (request.knowledge == nullptr)
				return true;
			tl::vector<tl::small_string> names;
			tl::vector<tl::small_string> details;
			request.knowledge->enumerate_described(name_domain::directory_stack, names, details);
			char position[16];
			for (std::size_t i = 0; i < names.size(); ++i) {
				const int n = std::snprintf(position, sizeof position, "+%zu", i + 1);
				const std::string_view at{position, static_cast<std::size_t>(n)};
				if (command == "cd")
					sink.add_replacement(names[i], pager_kind::directory, at);
				else
					sink.add(at, pager_kind::word, names[i]);
			}
			if (command == "cd" && prefix == "-") {
				std::string_view previous;
				if (request.knowledge->variable("OLDPWD", previous) && !previous.empty())
					sink.add_replacement("-", pager_kind::word, previous);
			}
			return true;
		}
		if (command == "popd")
			return true;
		sink.directories();
		// CDPATH, for a relative word: its directories' subdirectories too.
		if ((command == "cd" || command == "pushd") && request.knowledge != nullptr
		    && !starts_with(prefix, "/") && !starts_with(prefix, ".") && !starts_with(prefix, "~")) {
			std::string_view cdpath;
			if (request.knowledge->variable("CDPATH", cdpath)) {
				for (std::size_t at = 0; at <= cdpath.size();) {
					std::size_t colon = cdpath.find(':', at);
					if (colon == std::string_view::npos)
						colon = cdpath.size();
					const std::string_view one = cdpath.substr(at, colon - at);
					if (!one.empty() && one != ".")
						sink.directories_in(one);
					at = colon + 1;
				}
			}
		}
		return true;
	}
};

// --- source, . -----------------------------------------------------------------

class files_provider final : public completion_provider {
public:
	bool complete(const provider_request&, provider_sink& sink) const override {
		sink.files();
		return true;
	}
};

// --- kill ----------------------------------------------------------------------

struct signal_row {
	std::string_view name;
	std::string_view description;
};

constexpr signal_row kSignals[] = {
	{"HUP", "hangup"},
	{"INT", "interrupt"},
	{"QUIT", "quit"},
	{"ILL", "illegal instruction"},
	{"TRAP", "trace trap"},
	{"ABRT", "abort"},
	{"BUS", "bus error"},
	{"FPE", "floating-point exception"},
	{"KILL", "kill, cannot be caught"},
	{"USR1", "user signal 1"},
	{"SEGV", "segmentation fault"},
	{"USR2", "user signal 2"},
	{"PIPE", "broken pipe"},
	{"ALRM", "alarm clock"},
	{"TERM", "terminate"},
	{"CHLD", "child stopped or exited"},
	{"CONT", "continue if stopped"},
	{"STOP", "stop, cannot be caught"},
	{"TSTP", "stop from the terminal"},
	{"TTIN", "background read from the terminal"},
	{"TTOU", "background write to the terminal"},
	{"URG", "urgent socket condition"},
	{"XCPU", "CPU time limit exceeded"},
	{"XFSZ", "file size limit exceeded"},
	{"VTALRM", "virtual alarm clock"},
	{"PROF", "profiling alarm clock"},
	{"WINCH", "window size changed"},
	{"IO", "I/O possible"},
	{"SYS", "bad system call"},
#ifdef SIGINFO
	{"INFO", "status request from the terminal"},
#endif
};

template <typename Each>
void each_signal_option(Each&& each) {
	tl::small_string spelled;
	for (const signal_row& one : kSignals)
		each(std::string_view{spelled.assign("-").append(one.name)}, one.description);
}

// A SPEC (#407): `-s`/`-n` take a signal, every `-NAME` is one, the operands
// are jobs.
tl::unique<spec::command_spec> build_kill() {
	spec::builder b{"kill", "send a signal to a process or job"};
	const spec::index signal = b.value(spec::signal, "SIGNAL");
	b.option(spec::builder::root, {"-s"}, "send the signal named next", signal);
	b.option(spec::builder::root, {"-n"}, "send the signal numbered next", signal);
	b.option(spec::builder::root, {"-l"}, "list the signal names");
	each_signal_option([&](std::string_view spelled, std::string_view description) {
		b.option(spec::builder::root, {spelled}, description);
	});
	b.rest(spec::builder::root, b.value(spec::job, "JOB"));
	return b.finish();
}

// --- leshper ----------------------------------------------------------------------

// From the table the builtin runs by (#448), so nothing it has is missing here.
tl::unique<spec::command_spec> build_leshper() {
	spec::builder b{"leshper", "the editor's and lesh's own commands"};
	const spec::index nothing = b.value();
	b.rest(spec::builder::root, nothing);
	const std::span<const runtime::leshper_command> rows = runtime::leshper_commands();
	tl::vector<spec::index> made;
	tl::small_string path;
	for (const runtime::leshper_command& one : rows) {
		spec::index parent = spec::builder::root;
		for (std::size_t i = 0; i < made.size(); ++i) {
			path.assign(rows[i].under);
			if (!path.empty())
				path.push_back(' ');
			path.append(rows[i].name);
			if (path == one.under)
				parent = made[i];
		}
		if (is_option(one.name)) {
			made.push_back(parent);
			if (one.operand.empty())
				b.option(parent, {one.name}, one.description);
			else
				b.option(parent, {one.name}, one.description, b.value(spec::directory, one.operand));
			continue;
		}
		const spec::index node = b.subcommand(parent, one.name, one.description);
		made.push_back(node);
		if (!one.operand.empty())
			b.positional(node, b.value(one.operand == "THEME" || one.operand == "PLUGIN" ? 0 : spec::file, one.operand));
		b.rest(node, nothing);
	}
	return b.finish();
}

const spec_provider kLeshperSpec{&build_leshper};

// `leshper prompt THEME` (#514) names the shipped themes and the user's, which are
// files, and `leshper plugins PLUGIN` (#519, #540) lesh's and the user's;
// the rest is the spec's.
class leshper_provider final : public completion_provider {
public:
	bool complete(const provider_request& request, provider_sink& sink) const override {
		if (request.current == 2 && request.word(1) == "plugins" && !starts_with(request.prefix, "-")) {
			for (std::size_t p = 0; p < runtime::alias_packs::kPacks; ++p) {
				const runtime::alias_packs::pack_info one = runtime::alias_packs::pack(p);
				sink.add(one.name, pager_kind::word, one.about);
			}
			if (request.knowledge != nullptr) {
				tl::vector<tl::small_string> names;
				tl::vector<tl::small_string> details;
				request.knowledge->enumerate_described(name_domain::plugin, names, details);
				for (std::size_t i = 0; i < names.size(); ++i)
					sink.add(names[i], pager_kind::word, details[i]);
			}
			return true;
		}
		if (request.current != 2 || request.word(1) != "prompt" || starts_with(request.prefix, "-"))
			return kLeshperSpec.complete(request, sink);
		tl::vector<tl::small_string> own;
		std::string_view folder;
		tl::small_string config;
		if (request.knowledge != nullptr) {
			if (request.knowledge->variable("XDG_CONFIG_HOME", folder) && starts_with(folder, "/"))
				config.assign(folder).append("/lesh");
			else if (request.knowledge->variable("HOME", folder) && !folder.empty())
				config.assign(folder).append("/.config/lesh");
		}
		if (!config.empty() && request.may_read_own(config))
			lua::own_themes(config, own);
		const auto mine = [&](std::string_view name) {
			for (const tl::small_string& one : own)
				if (one == name)
					return true;
			return false;
		};
		for (const prompt::shipped_theme& one : prompt::kShippedThemes)
			if (!mine(one.name))
				sink.add(one.name, pager_kind::word, one.about);
		for (const tl::small_string& one : own)
			sink.add(one, pager_kind::word, "your own");
		return true;
	}
};

// --- path --------------------------------------------------------------------------

// From the table the builtin runs by (#502), its options from the ones it parses.
tl::unique<spec::command_spec> build_path() {
	spec::builder b{"path", "edit PATH and take paths apart"};
	b.rest(spec::builder::root, b.value());
	const spec::index files = b.value(spec::file, "PATH");
	const spec::index folders = b.value(spec::directory, "DIR");
	const spec::index variables = b.value(spec::variable, "NAME");
	tl::small_string letter;
	tl::small_string name;
	for (const runtime::path_command& one : runtime::path_commands()) {
		const spec::index node = b.subcommand(spec::builder::root, one.name, one.description);
		for (const args::option& row : one.options) {
			spec::index value = spec::kNone;
			if (row.takes == args::arg::required) {
				value = row.name == nullptr ? variables : b.value(0, row.placeholder);
				if (row.name != nullptr)
					for (const std::string_view word : runtime::path_option_words(row.name))
						b.choice(value, word);
			}
			std::string_view spelled[2];
			std::size_t count = 0;
			if (row.letter != '\0') {
				letter.assign("-").push_back(row.letter);
				spelled[count++] = letter;
			}
			if (row.name != nullptr)
				spelled[count++] = name.assign("--").append(row.name);
			b.option(node, std::span<const std::string_view>{spelled, count}, row.help_text, value);
		}
		if (one.operand == "EXTENSION")
			b.positional(node, b.value(0, one.operand));
		b.rest(node, one.operand == "DIR" ? folders : files);
	}
	return b.finish();
}

// --- fg, bg, wait, disown, jobs --------------------------------------------------

class jobs_provider final : public completion_provider {
public:
	bool complete(const provider_request& request, provider_sink& sink) const override {
		if (is_option(request.prefix))
			return false;
		offer_domain(request, sink, name_domain::job, pager_origin::none);
		return true;
	}
};

// --- the shell's tables: parameters, aliases, functions, options ---------------

// `abbr` (#383): its options, and the names behind one that takes them.
tl::unique<spec::command_spec> build_abbr() {
	spec::builder b{"abbr", "words that become longer ones as you type"};
	const auto option = [&](std::string_view letter, std::string_view name, std::string_view what,
	                        spec::index value = spec::kNone) {
		const std::string_view spelled[] = {name, letter};
		b.option(spec::builder::root, std::span{spelled, letter.empty() ? 1u : 2u}, what, value);
	};
	option("-a", "--add", "add an abbreviation");
	option("-e", "--erase", "take abbreviations away");
	option("-l", "--list", "print the names");
	option("-q", "--query", "whether one of the names is there");
	option("-s", "--show", "print all as commands");
	option("", "--rename", "give one another name");
	const spec::index where = b.value(0, "WHERE");
	b.choice(where, "command");
	b.choice(where, "anywhere");
	option("-p", "--position", "where it expands", where);
	option("-c", "--command", "only as an argument of this command", b.value(spec::command, "COMMAND"));
	option("", "--set-cursor", "put the cursor at the % of the text");
	return b.finish();
}
const spec_provider kAbbrOptions{&build_abbr};

class abbr_provider final : public completion_provider {
public:
	bool complete(const provider_request& request, provider_sink& sink) const override {
		if (!is_option(request.prefix))
			for (const std::string_view word : request.words.first(request.current))
				if (word == "--erase" || word == "--query" || word == "--rename" || word == "-e" || word == "-q") {
					offer_domain(request, sink, name_domain::abbreviation, pager_origin::alias);
					return true;
				}
		return kAbbrOptions.complete(request, sink);
	}
};

class table_provider final : public completion_provider {
public:
	constexpr table_provider(name_domain which, pager_origin origin) noexcept
		: _which(which), _origin(origin) {}

	bool complete(const provider_request& request, provider_sink& sink) const override {
		if (is_option(request.prefix))
			return false;
		// `export NAME=va<Tab>` is a value, not a name: pass, and the word is
		// completed as it was before #308. Splitting at the `=` the way an
		// assignment in command position is split is phase 2's.
		if (_which == name_domain::variable && request.prefix.find('=') != std::string_view::npos)
			return false;
		offer_domain(request, sink, _which, _origin);
		return true;
	}

private:
	name_domain _which;
	pager_origin _origin;
};

// --- bindkey, zle: widgets and keymaps -------------------------------------------

void offer_registry_names(provider_sink& sink, bool keymaps) {
	lesh_registry* const registry = sink.editor_registry();
	if (registry == nullptr)
		return;
	char name[128];
	for (std::size_t i = 0;; ++i) {
		std::size_t length = 0;
		const int32_t status = keymaps
			? lesh_keymap_name(registry, i, name, sizeof name, &length)
			: lesh_action_name(registry, i, name, sizeof name, &length);
		if (status == LESH_ERR_NOTFOUND)
			break;
		if (status != LESH_OK || length == 0 || name[0] == '.')
			continue;
		sink.add(std::string_view{name, length}, pager_kind::word,
		         keymaps ? std::string_view{"keymap"} : std::string_view{"widget"});
	}
}

class widgets_provider final : public completion_provider {
public:
	bool complete(const provider_request& request, provider_sink& sink) const override {
		if (is_option(request.prefix))
			return false;
		const std::string_view before = request.previous();
		if (before == "-M" || before == "-A" || before == "-N") {
			offer_registry_names(sink, true);
			return true;
		}
		// `bindkey KEY WIDGET`: the first operand is a key sequence, which
		// nothing lists.
		if (request.command() == "bindkey") {
			std::size_t operands = 0;
			for (std::size_t i = 1; i < request.current; ++i) {
				if (request.words[i] == "-M" || request.words[i] == "-A") {
					++i;
					continue;
				}
				if (!is_option(request.words[i]))
					++operands;
			}
			if (operands == 0)
				return true;
		}
		offer_registry_names(sink, false);
		return true;
	}
};

// --- sudo, env, time, nice, exec, command, nohup... --------------------------------

struct wrapper_row {
	std::string_view name;
	// The short options that take a value, so `sudo -u root git<Tab>` knows
	// `root` is not the command.
	std::string_view value_options;
	bool assignments = false;  // `env NAME=value cmd`
	bool programs = false;     // it can only run a file: no builtin, no function
};

constexpr wrapper_row kWrappers[] = {
	{"sudo", "ugCDhpRrtTU", true, true},
	{"doas", "uC", false, true},
	{"env", "uSCP", true, true},
	{"nice", "n", false, true},
	{"nohup", "", false, true},
	{"time", ""},
	{"exec", "a", false, true},
	{"command", ""},
	{"builtin", ""},
	{"noglob", ""},
	{"caffeinate", "tw", false, true},
	{"xargs", "IEJLnPRsS", false, true},
	{"watch", "nd", false, true},
	{"timeout", "sk", false, true},
};

[[nodiscard]] const wrapper_row* wrapper_named(std::string_view command) noexcept {
	for (const wrapper_row& one : kWrappers)
		if (one.name == command)
			return &one;
	return nullptr;
}

// The command inside `words`, which `row`'s begins; 0 for none among them.
// `value` is whether the word after them is an option's.
std::size_t inner_command(const wrapper_row& row, std::span<const std::string_view> words,
                          bool& value) noexcept {
	value = false;
	// `timeout 5 cmd`: its first operand is the duration.
	bool duration = row.name == "timeout";
	for (std::size_t i = 1; i < words.size(); ++i) {
		const std::string_view w = words[i];
		if (value) {
			value = false;
			continue;
		}
		if (w == "--")
			return i + 1;
		if (is_option(w)) {
			// `-u root`: the value is the next word unless it was joined.
			if (w.size() == 2 && w[1] != '-'
			    && row.value_options.find(w[1]) != std::string_view::npos)
				value = true;
			continue;
		}
		if (row.assignments && w.find('=') != std::string_view::npos)
			continue;
		if (duration) {
			duration = false;
			continue;
		}
		return i;
	}
	return 0;
}

class wrapper_provider final : public completion_provider {
public:
	bool complete(const provider_request& request, provider_sink& sink) const override {
		const wrapper_row* const row = wrapper_named(request.command());
		if (row == nullptr)
			return false;
		bool value = false;
		const std::size_t inner = inner_command(*row, request.words.first(request.current), value);
		if (inner == 0) {
			if (value || is_option(request.prefix))
				return false;
			if (row->programs)
				sink.programs();
			else
				sink.commands();
			return true;
		}
		sink.delegate(request, inner);
		return true;
	}
};

// --- which, whence, man, type, where ---------------------------------------------

class command_names_provider final : public completion_provider {
public:
	bool complete(const provider_request& request, provider_sink& sink) const override {
		if (is_option(request.prefix))
			return false;
		sink.commands();
		return true;
	}
};

// --- ssh, scp, sftp, rsync: hosts --------------------------------------------------

// One list for the ssh family and for a spec's `host` source.
ssh_hosts& shared_hosts() {
	static ssh_hosts one;
	return one;
}

// Each host, behind the `user@` the word has already, and with `after` at its end.
void offer_hosts(const provider_request& request, provider_sink& sink, std::string_view after,
                 pager_kind kind) {
	const std::size_t sign = is_option(request.prefix) ? std::string_view::npos : request.prefix.find('@');
	const std::string_view user = request.prefix.substr(0, sign == std::string_view::npos ? 0 : sign + 1);
	static tl::small_string label;  // one thread; kept for its capacity
	for (const ssh_hosts::host& one : shared_hosts().of(request)) {
		label.assign(user).append(one.name).append(after);
		sink.add(label, kind, one.about.empty() ? std::string_view{"host"} : std::string_view{one.about});
	}
}

class hosts_provider final : public completion_provider {
public:
	bool complete(const provider_request& request, provider_sink& sink) const override {
		const std::string_view command = request.command();
		const std::string_view prefix = request.prefix;
		if (is_option(prefix))
			return false;
		const std::string_view before = request.previous();
		// `-J one,two` goes through hosts.
		if (before == "-J") {
			offer_hosts(request, sink, {}, pager_kind::word);
			return true;
		}
		// Another option's value (`-i key`, `-p 22`, `-F config`) is not a host.
		if (before.size() == 2 && before.front() == '-'
		    && std::string_view{"bcDEeFIiJLlmOoPpQRSWw"}.find(before[1]) != std::string_view::npos)
			return false;
		const bool copies = command != "ssh" && command != "mosh";
		// A remote path (`host:/etc/<Tab>`) is the remote's to list.
		if (copies && prefix.find(':') != std::string_view::npos)
			return true;
		if (copies && (prefix.find('/') != std::string_view::npos || starts_with(prefix, ".")
		               || starts_with(prefix, "~"))) {
			sink.files();
			return true;
		}
		offer_hosts(request, sink, copies ? ":" : "", copies ? pager_kind::plain : pager_kind::word);
		if (copies)
			sink.files();
		return true;
	}
};

// --- the registrations ------------------------------------------------------------

const directories_provider kDirectories;
const files_provider kFiles;
const spec_provider kKill{&build_kill};
const leshper_provider kLeshper;
const spec_provider kPath{&build_path};
const abbr_provider kAbbr;
const jobs_provider kJobs;
const table_provider kParameters{name_domain::variable, pager_origin::variable};
const table_provider kAliases{name_domain::alias, pager_origin::alias};
const table_provider kFunctions{name_domain::function, pager_origin::function};
const table_provider kOptions{name_domain::option, pager_origin::option};
const widgets_provider kWidgets;
const wrapper_provider kWrapper;
const command_names_provider kCommandNames;
const hosts_provider kHosts;

} // namespace

void offer_sources(spec::sources from, const provider_request& request, provider_sink& sink) {
	if ((from & spec::file) != 0)
		sink.files();
	else if ((from & spec::directory) != 0)
		sink.directories();
	if ((from & spec::command) != 0)
		sink.commands();
	if ((from & spec::signal) != 0)
		for (const signal_row& one : kSignals)
			sink.add(one.name, pager_kind::word, one.description);
	if ((from & spec::job) != 0)
		offer_domain(request, sink, name_domain::job, pager_origin::none);
	if ((from & spec::variable) != 0)
		offer_domain(request, sink, name_domain::variable, pager_origin::variable);
	if ((from & spec::alias) != 0)
		offer_domain(request, sink, name_domain::alias, pager_origin::alias);
	if ((from & spec::function) != 0)
		offer_domain(request, sink, name_domain::function, pager_origin::function);
	if ((from & spec::shell_option) != 0)
		offer_domain(request, sink, name_domain::option, pager_origin::option);
	if ((from & spec::host) != 0)
		offer_hosts(request, sink, {}, pager_kind::word);
	if ((from & spec::widget) != 0)
		offer_registry_names(sink, false);
	if ((from & spec::keymap) != 0)
		offer_registry_names(sink, true);

	constexpr spec::sources kRepository =
		spec::branch | spec::remote_branch | spec::remote | spec::tag | spec::stash;
	if ((from & kRepository) != 0 && request.refs != nullptr)
		request.refs->offer(from, request, sink);
}

void offer_signal_options(provider_sink& sink) {
	each_signal_option([&](std::string_view spelled, std::string_view description) {
		sink.add(spelled, pager_kind::word, description, pager_origin::option);
	});
}

std::size_t wrapped_command(std::span<const std::string_view> words) noexcept {
	const wrapper_row* const row = words.empty() ? nullptr : wrapper_named(words[0]);
	bool value = false;
	const std::size_t inner = row == nullptr ? 0 : inner_command(*row, words, value);
	return inner < words.size() ? inner : 0;
}

void register_core_providers(provider_registry& into) {
	for (const std::string_view name : {"cd", "pushd", "popd", "rmdir", "zi"})
		into.set_core(name, &kDirectories);
	for (const std::string_view name : {"source", "."})
		into.set_core(name, &kFiles);
	into.set_core("kill", &kKill);
	into.set_core("leshper", &kLeshper);
	into.set_core("path", &kPath);
	into.set_core("abbr", &kAbbr);
	for (const std::string_view name : {"fg", "bg", "wait", "disown", "jobs"})
		into.set_core(name, &kJobs);
	for (const std::string_view name : {"unset", "export", "typeset", "local", "declare",
	                                    "readonly", "integer", "float", "unexport"})
		into.set_core(name, &kParameters);
	into.set_core("unalias", &kAliases);
	for (const std::string_view name : {"unfunction", "functions"})
		into.set_core(name, &kFunctions);
	for (const std::string_view name : {"setopt", "unsetopt"})
		into.set_core(name, &kOptions);
	for (const std::string_view name : {"bindkey", "zle"})
		into.set_core(name, &kWidgets);
	for (const wrapper_row& one : kWrappers)
		into.set_core(one.name, &kWrapper);
	for (const std::string_view name : {"which", "whence", "man", "type", "where", "whatis"})
		into.set_core(name, &kCommandNames);
	for (const std::string_view name : {"ssh", "scp", "sftp", "rsync", "mosh"})
		into.set_core(name, &kHosts);
	register_project_providers(into);
}

} // namespace lesh::ui
