// THE HAND-WRITTEN CORE (#308 phase 1): the providers lesh ships, one per
// family of commands, registered under every name in the family.
//
// Each is a static object with no state but a cache the one loop thread
// owns. What a provider reads of the shell it reads through the request's
// `shell_knowledge` - the same door the trio uses - and what it reads of the
// filesystem (an ssh config, a repository's refs) it reads with plain POSIX
// calls the release binary already imports.

#include "ui/completion_provider.h"

#include "ui/completion.h"
#include "ui/spec_completion.h"
#include "leshper/abi.h"
#include "substrate/read_file.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"

#include <csignal>
#include <cstdio>
#include <initializer_list>
#include <cstdint>
#include <string_view>
#include <sys/stat.h>

namespace lesh::ui {
namespace {

using leshper::pager_kind;
using leshper::pager_origin;

[[nodiscard]] bool starts_with(std::string_view text, std::string_view head) noexcept {
	return text.size() >= head.size() && text.substr(0, head.size()) == head;
}

[[nodiscard]] bool is_option(std::string_view word) noexcept {
	return word.size() > 1 && word.front() == '-';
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

// A SPEC (#407): `-s`/`-n` take a signal, every `-NAME` is one, the operands
// are jobs.
tl::unique<spec::command_spec> build_kill() {
	spec::builder b{"kill", "send a signal to a process or job"};
	const spec::index signal = b.value(spec::signal, "SIGNAL");
	b.option(spec::builder::root, {"-s"}, "send the signal named next", signal);
	b.option(spec::builder::root, {"-n"}, "send the signal numbered next", signal);
	b.option(spec::builder::root, {"-l"}, "list the signal names");
	char spelled[16] = {'-'};
	for (const signal_row& one : kSignals) {
		const std::size_t n = one.name.size() < sizeof spelled - 1 ? one.name.size() : sizeof spelled - 1;
		for (std::size_t i = 0; i < n; ++i)
			spelled[i + 1] = one.name[i];
		b.option(spec::builder::root, {std::string_view{spelled, n + 1}}, one.description);
	}
	b.rest(spec::builder::root, b.value(spec::job, "JOB"));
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
};

constexpr wrapper_row kWrappers[] = {
	{"sudo", "ugCDhpRrtTU", false},
	{"doas", "uC", false},
	{"env", "uSCP", true},
	{"nice", "n", false},
	{"nohup", "", false},
	{"time", "", false},
	{"exec", "a", false},
	{"command", "", false},
	{"builtin", "", false},
	{"noglob", "", false},
	{"caffeinate", "tw", false},
	{"xargs", "IEJLnPRsS", false},
	{"watch", "nd", false},
	{"timeout", "sk", false},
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

// The hosts `~/.ssh/config` names and `~/.ssh/known_hosts` remembers, read
// again only when either file's size or modification time moved.
class host_list {
public:
	const tl::vector<tl::small_string>& hosts(const shell_knowledge* knowledge) {
		std::string_view home;
		if (knowledge == nullptr || !knowledge->variable("HOME", home) || home.empty())
			return _hosts;
		_config.assign(home);
		_config.append("/.ssh/config");
		_known.assign(home);
		_known.append("/.ssh/known_hosts");
		const stamp config = stamp_of(_config);
		const stamp known = stamp_of(_known);
		if (_read && config == _config_stamp && known == _known_stamp)
			return _hosts;
		_read = true;
		_config_stamp = config;
		_known_stamp = known;
		_hosts.clear();
		_text.clear();
		if (read_file(_config, _text))
			read_config(_text);
		_text.clear();
		if (read_file(_known, _text))
			read_known(_text);
		return _hosts;
	}

private:
	struct stamp {
		long long size = -1;
		long long seconds = 0;
		long long nanoseconds = 0;
		friend bool operator==(const stamp&, const stamp&) = default;
	};

	[[nodiscard]] static stamp stamp_of(const tl::small_string& path) {
		struct ::stat info {};
		stamp s;
		if (::stat(path.c_str(), &info) != 0)
			return s;
		s.size = static_cast<long long>(info.st_size);
#ifdef __APPLE__
		s.seconds = static_cast<long long>(info.st_mtimespec.tv_sec);
		s.nanoseconds = static_cast<long long>(info.st_mtimespec.tv_nsec);
#else
		s.seconds = static_cast<long long>(info.st_mtim.tv_sec);
		s.nanoseconds = static_cast<long long>(info.st_mtim.tv_nsec);
#endif
		return s;
	}

	void add(std::string_view host) {
		if (host.empty() || host.find_first_of("*?!") != std::string_view::npos)
			return;
		for (const tl::small_string& one : _hosts)
			if (one == host)
				return;
		_hosts.emplace_back(host);
	}

	template <typename Each>
	static void each_line(std::string_view text, Each&& each) {
		for (std::size_t at = 0; at < text.size();) {
			std::size_t end = text.find('\n', at);
			if (end == std::string_view::npos)
				end = text.size();
			each(text.substr(at, end - at));
			at = end + 1;
		}
	}

	template <typename Each>
	static void each_field(std::string_view line, std::string_view separators, Each&& each) {
		for (std::size_t at = 0; at < line.size();) {
			at = line.find_first_not_of(separators, at);
			if (at == std::string_view::npos)
				return;
			std::size_t end = line.find_first_of(separators, at);
			if (end == std::string_view::npos)
				end = line.size();
			each(line.substr(at, end - at));
			at = end;
		}
	}

	void read_config(std::string_view text) {
		each_line(text, [&](std::string_view line) {
			std::size_t at = line.find_first_not_of(" \t");
			if (at == std::string_view::npos)
				return;
			line.remove_prefix(at);
			if (line.size() < 5)
				return;
			const auto lower = [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c; };
			if (lower(line[0]) != 'h' || lower(line[1]) != 'o' || lower(line[2]) != 's'
			    || lower(line[3]) != 't' || (line[4] != ' ' && line[4] != '\t' && line[4] != '='))
				return;
			each_field(line.substr(5), " \t=", [&](std::string_view host) { add(host); });
		});
	}

	void read_known(std::string_view text) {
		each_line(text, [&](std::string_view line) {
			if (line.empty() || line.front() == '#' || line.front() == '|')
				return;
			// `@cert-authority host,... key`: the hosts are the second field.
			if (line.front() == '@') {
				const std::size_t space = line.find(' ');
				if (space == std::string_view::npos)
					return;
				line.remove_prefix(space + 1);
			}
			const std::size_t space = line.find_first_of(" \t");
			const std::string_view hosts = line.substr(0, space);
			each_field(hosts, ",", [&](std::string_view host) {
				// `[host]:port`
				if (!host.empty() && host.front() == '[') {
					const std::size_t close = host.find(']');
					host = close == std::string_view::npos ? std::string_view{} : host.substr(1, close - 1);
				}
				add(host);
			});
		});
	}

	tl::vector<tl::small_string> _hosts;
	tl::small_string _config;
	tl::small_string _known;
	tl::small_string _text;
	stamp _config_stamp;
	stamp _known_stamp;
	bool _read = false;
};

// One list for the ssh family and for a spec's `host` source.
host_list& shared_hosts() {
	static host_list one;
	return one;
}

class hosts_provider final : public completion_provider {
public:
	bool complete(const provider_request& request, provider_sink& sink) const override {
		const std::string_view command = request.command();
		const std::string_view prefix = request.prefix;
		if (is_option(prefix))
			return false;
		const std::string_view before = request.previous();
		// An option's value (`-i key`, `-p 22`, `-F config`) is not a host.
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
		const std::size_t at_sign = prefix.find('@');
		const std::string_view user = at_sign == std::string_view::npos
			? std::string_view{}
			: prefix.substr(0, at_sign + 1);
		tl::small_string label;
		for (const tl::small_string& host : shared_hosts().hosts(request.knowledge)) {
			label.assign(user);
			label.append(host);
			if (copies)
				label.push_back(':');
			sink.add(label, copies ? pager_kind::plain : pager_kind::word, "host");
		}
		if (copies)
			sink.files();
		return true;
	}
};

// --- git -------------------------------------------------------------------------

struct git_subcommand {
	std::string_view name;
	std::string_view summary;
};

constexpr git_subcommand kGitSubcommands[] = {
	{"add", "add file contents to the index"},
	{"am", "apply patches from a mailbox"},
	{"bisect", "find the commit that introduced a bug"},
	{"blame", "show who last changed each line"},
	{"branch", "list, create or delete branches"},
	{"checkout", "switch branches or restore files"},
	{"cherry-pick", "apply the changes of existing commits"},
	{"clean", "remove untracked files"},
	{"clone", "clone a repository into a new directory"},
	{"commit", "record changes to the repository"},
	{"config", "get and set options"},
	{"describe", "name a commit by its nearest tag"},
	{"diff", "show changes between commits and the tree"},
	{"fetch", "download objects and refs from a remote"},
	{"grep", "print lines matching a pattern"},
	{"init", "create an empty repository"},
	{"log", "show commit logs"},
	{"merge", "join two or more histories"},
	{"mv", "move or rename a file"},
	{"pull", "fetch and integrate a remote branch"},
	{"push", "update remote refs"},
	{"rebase", "reapply commits on top of another base"},
	{"reflog", "manage reflog information"},
	{"remote", "manage tracked repositories"},
	{"reset", "reset HEAD to a state"},
	{"restore", "restore working tree files"},
	{"revert", "revert existing commits"},
	{"rm", "remove files from the tree and the index"},
	{"show", "show objects"},
	{"stash", "stash away changes"},
	{"status", "show the working tree status"},
	{"submodule", "manage submodules"},
	{"switch", "switch branches"},
	{"tag", "create, list or delete tags"},
	{"worktree", "manage multiple working trees"},
};

constexpr git_subcommand kGitRemoteSubcommands[] = {
	{"add", "add a remote"},
	{"remove", "remove a remote"},
	{"rename", "rename a remote"},
	{"set-url", "change a remote's URL"},
	{"show", "show a remote"},
	{"prune", "delete stale remote-tracking branches"},
	{"get-url", "print a remote's URL"},
};

// The repository the logical working directory is in: its git directory and
// the common directory its refs live in (a worktree's differs).
struct git_repository {
	tl::small_string git_dir;
	tl::small_string common_dir;
};

bool find_repository(const shell_knowledge* knowledge, git_repository& out) {
	std::string_view pwd;
	if (knowledge == nullptr || !knowledge->variable("PWD", pwd) || pwd.empty() || pwd.front() != '/')
		return false;
	tl::small_string dir{pwd};
	while (dir.size() > 1 && dir.back() == '/')
		dir.pop_back();
	tl::small_string probe;
	tl::small_string text;
	for (;;) {
		probe.assign(dir == "/" ? std::string_view{} : std::string_view{dir});
		probe.append("/.git");
		struct ::stat info {};
		if (::stat(probe.c_str(), &info) == 0) {
			if (S_ISDIR(info.st_mode)) {
				out.git_dir = probe;
			} else {
				// A worktree or a submodule: `gitdir: <path>`.
				text.clear();
				if (!read_file(probe, text) || !starts_with(text, "gitdir: "))
					return false;
				std::string_view to{text};
				to.remove_prefix(8);
				while (!to.empty() && (to.back() == '\n' || to.back() == '\r'))
					to.remove_suffix(1);
				if (!to.empty() && to.front() == '/') {
					out.git_dir.assign(to);
				} else {
					out.git_dir.assign(dir);
					out.git_dir.push_back('/');
					out.git_dir.append(to);
				}
			}
			out.common_dir = out.git_dir;
			probe.assign(out.git_dir);
			probe.append("/commondir");
			text.clear();
			if (read_file(probe, text)) {
				std::string_view to{text};
				while (!to.empty() && (to.back() == '\n' || to.back() == '\r'))
					to.remove_suffix(1);
				if (!to.empty() && to.front() == '/') {
					out.common_dir.assign(to);
				} else if (!to.empty()) {
					out.common_dir.assign(out.git_dir);
					out.common_dir.push_back('/');
					out.common_dir.append(to);
				}
			}
			return true;
		}
		if (dir == "/")
			return false;
		const std::size_t slash = dir.rfind('/');
		if (slash == std::string_view::npos)
			return false;
		dir.resize(slash == 0 ? 1 : slash);
	}
}

// Every ref under `<common>/refs/<area>/`, loose and packed, as names relative
// to `refs/<area>/`. Into `out`, de-duplicated.
void read_refs(const git_repository& repository, std::string_view area,
               tl::vector<tl::small_string>& out) {
	const auto add = [&](std::string_view name) {
		if (name.empty())
			return;
		for (const tl::small_string& one : out)
			if (one == name)
				return;
		out.emplace_back(name);
	};
	// Loose refs, walked depth-first: `feature/x` is a directory and a file.
	tl::small_string root{repository.common_dir};
	root.append("/refs/");
	root.append(area);
	tl::vector<tl::small_string> pending;
	pending.emplace_back("");
	tl::vector<directory_reader::entry> entries;
	tl::small_string where;
	tl::small_string name;
	std::size_t walked = 0;
	while (!pending.empty() && walked < 256) {
		++walked;
		const tl::small_string relative = pending.back();
		pending.pop_back();
		where.assign(root);
		if (!relative.empty()) {
			where.push_back('/');
			where.append(relative);
		}
		entries.clear();
		if (!posix_directory_reader().read(where, entries))
			continue;
		for (const directory_reader::entry& one : entries) {
			name.assign(relative);
			if (!name.empty())
				name.push_back('/');
			name.append(one.name);
			if (one.directory)
				pending.push_back(name);
			else
				add(name);
		}
	}
	// Packed refs: `<sha> refs/<area>/<name>`.
	tl::small_string packed{repository.common_dir};
	packed.append("/packed-refs");
	tl::small_string text;
	if (!read_file(packed, text))
		return;
	tl::small_string head{"refs/"};
	head.append(area);
	head.push_back('/');
	const std::string_view all{text};
	for (std::size_t at = 0; at < all.size();) {
		std::size_t end = all.find('\n', at);
		if (end == std::string_view::npos)
			end = all.size();
		const std::string_view line = all.substr(at, end - at);
		at = end + 1;
		const std::size_t space = line.find(' ');
		if (space == std::string_view::npos || line.front() == '#' || line.front() == '^')
			continue;
		const std::string_view ref = line.substr(space + 1);
		if (starts_with(ref, head))
			add(ref.substr(head.size()));
	}
}

void read_remotes(const git_repository& repository, tl::vector<tl::small_string>& out) {
	tl::small_string config{repository.common_dir};
	config.append("/config");
	tl::small_string text;
	if (!read_file(config, text))
		return;
	const std::string_view all{text};
	for (std::size_t at = 0; at < all.size();) {
		std::size_t end = all.find('\n', at);
		if (end == std::string_view::npos)
			end = all.size();
		std::string_view line = all.substr(at, end - at);
		at = end + 1;
		const std::size_t open = line.find("[remote \"");
		if (open == std::string_view::npos)
			continue;
		line.remove_prefix(open + 9);
		const std::size_t close = line.find('"');
		if (close != std::string_view::npos && close != 0)
			out.emplace_back(line.substr(0, close));
	}
}

// A SPEC (#407). Git's own options are declared only so `-C dir` is parsed
// past - the rest of them, and every subcommand's, are fish's to list.
tl::unique<spec::command_spec> build_git() {
	constexpr spec::builder::node_id root = spec::builder::root;
	spec::builder b{"git", "the stupid content tracker"};
	b.set_node_flags(root, spec::node_options_incomplete);
	const spec::index directory = b.value(spec::directory, "DIR");
	const spec::index nothing = b.value(0, "VALUE");
	const spec::index files = b.value(spec::file, "PATH");
	const spec::index branches = b.value(spec::branch | spec::remote_branch, "BRANCH");
	const spec::index local = b.value(spec::branch, "BRANCH");
	const spec::index refs_or_files = b.value(spec::branch | spec::remote_branch | spec::file, "REF");
	const spec::index remote = b.value(spec::remote, "REMOTE");
	b.option(root, {"-C"}, "run as if started in DIR", directory);
	b.option(root, {"-c"}, "set a configuration variable", nothing);
	b.option(root, {"--git-dir"}, "the repository", directory);
	b.option(root, {"--work-tree"}, "the working tree", directory);
	// A subcommand not listed here: its paths.
	b.rest(root, files);

	const auto is = [](std::string_view name, std::initializer_list<std::string_view> among) {
		for (const std::string_view one : among)
			if (one == name)
				return true;
		return false;
	};
	for (const git_subcommand& one : kGitSubcommands) {
		const spec::builder::node_id sub = b.subcommand(root, one.name, one.summary);
		if (is(one.name, {"switch", "merge", "rebase", "cherry-pick"})) {
			b.rest(sub, branches);
		} else if (one.name == "branch") {
			b.rest(sub, local);
		} else if (is(one.name, {"checkout", "diff", "log", "reset", "show", "revert"})) {
			b.rest(sub, refs_or_files);
		} else if (is(one.name, {"push", "pull", "fetch"})) {
			b.positional(sub, remote);
			b.rest(sub, local);
		} else if (one.name == "remote") {
			b.rest(sub, remote);
			for (const git_subcommand& verb : kGitRemoteSubcommands)
				b.rest(b.subcommand(sub, verb.name, verb.summary),
				       verb.name == "add" ? nothing : remote);
		} else {
			b.rest(sub, files);
		}
	}
	return b.finish();
}

// --- the registrations ------------------------------------------------------------

const directories_provider kDirectories;
const files_provider kFiles;
const spec_provider kKill{&build_kill};
const jobs_provider kJobs;
const table_provider kParameters{name_domain::variable, pager_origin::variable};
const table_provider kAliases{name_domain::alias, pager_origin::alias};
const table_provider kFunctions{name_domain::function, pager_origin::function};
const table_provider kOptions{name_domain::option, pager_origin::option};
const widgets_provider kWidgets;
const wrapper_provider kWrapper;
const command_names_provider kCommandNames;
const hosts_provider kHosts;
const spec_provider kGit{&build_git};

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
		for (const tl::small_string& host : shared_hosts().hosts(request.knowledge))
			sink.add(host, pager_kind::word, "host");
	if ((from & spec::widget) != 0)
		offer_registry_names(sink, false);
	if ((from & spec::keymap) != 0)
		offer_registry_names(sink, true);

	constexpr spec::sources kRepository = spec::branch | spec::remote_branch | spec::remote;
	if ((from & kRepository) == 0)
		return;
	git_repository repository;
	if (!find_repository(request.knowledge, repository))
		return;
	tl::vector<tl::small_string> names;
	if ((from & spec::branch) != 0) {
		read_refs(repository, "heads", names);
		for (const tl::small_string& one : names)
			sink.add(one, pager_kind::word, "branch", pager_origin::branch);
	}
	if ((from & spec::remote_branch) != 0) {
		names.clear();
		read_refs(repository, "remotes", names);
		for (const tl::small_string& one : names)
			if (!starts_with(one, "HEAD") && one.find("/HEAD") == std::string_view::npos)
				sink.add(one, pager_kind::word, "remote branch", pager_origin::branch);
	}
	if ((from & spec::remote) != 0) {
		names.clear();
		read_remotes(repository, names);
		for (const tl::small_string& one : names)
			sink.add(one, pager_kind::word, "remote", pager_origin::branch);
	}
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
	into.set_core("git", &kGit);
}

} // namespace lesh::ui
