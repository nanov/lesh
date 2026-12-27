// zsh's named directories (#444): the table, `hash -d` and `unhash`. What reads
// the table is where a tilde is expanded or a path shortened; see
// shell_state::home_directory_of and directory_base_of.

#include "runtime/builtins.h"
#include "runtime/command_hash.h"
#include "runtime/diagnostic.h"
#include "runtime/output_sink.h"
#include "runtime/pattern.h"
#include "runtime/shell_state.h"
#include "runtime/zsh_tables.h"
#include "substrate/char_utils.h"

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <string_view>

namespace lesh::runtime {

// --- the table ----------------------------------------------------------------

namespace {

named_directory* position_of(zsh_tables& tables, std::string_view name) noexcept {
	return std::lower_bound(tables.directories.begin(), tables.directories.end(), name,
	                        [](const named_directory& d, std::string_view n) { return d.name.view() < n; });
}

named_directory* find_in(zsh_tables* tables, std::string_view name) noexcept {
	if (tables == nullptr)
		return nullptr;
	named_directory* const at = position_of(*tables, name);
	return at != tables->directories.end() && at->name.view() == name ? at : nullptr;
}

void put_in(zsh_tables& tables, std::string_view name, std::string_view path,
            directory_source source) {
	named_directory* const at = position_of(tables, name);
	if (at != tables.directories.end() && at->name.view() == name) {
		at->path.assign(path);
		at->source = source;
		return;
	}
	(void)tables.directories.insert(at, named_directory{name, path, source});
}

bool is_parameter_name(std::string_view text) noexcept {
	if (text.empty() || !string_utils::is_valid_var_name_first_char(static_cast<unsigned char>(text[0])))
		return false;
	for (const char c : text)
		if (!string_utils::is_valid_var_name_non_first_char(static_cast<unsigned char>(c)))
			return false;
	return true;
}

// zsh keeps a parameter's or a user's directory without its final slashes.
std::string_view without_final_slashes(std::string_view path) noexcept {
	size_t end = path.size();
	while (end > 0 && path[end - 1] == '/')
		--end;
	return end == 0 ? path : path.substr(0, end);
}

} // namespace

zsh_tables& shell_state::writable_zsh_tables() {
	if (layer_depth() != 0) [[unlikely]] {
		layer_frame& f = _layers.back();
		if (!f.zsh_tables_saved) {
			f.zsh = _zsh_tables == nullptr ? nullptr : new zsh_tables(*_zsh_tables);
			f.zsh_tables_saved = true;
		}
	}
	if (_zsh_tables == nullptr)
		_zsh_tables = new zsh_tables;
	return *_zsh_tables;
}

void shell_state::drop_zsh_tables(zsh_tables*& tables) noexcept {
	delete tables;
	tables = nullptr;
}

void shell_state::name_directory(std::string_view name, std::string_view path) {
	put_in(writable_zsh_tables(), name, path, directory_source::given);
}

bool shell_state::unname_directory(std::string_view name) {
	if (find_in(_zsh_tables, name) == nullptr)
		return false;
	zsh_tables& tables = writable_zsh_tables();
	tables.directories.erase(find_in(&tables, name));
	return true;
}

void shell_state::clear_named_directories() {
	if (_zsh_tables != nullptr && !_zsh_tables->directories.empty())
		writable_zsh_tables().directories.clear();
}

// zsh's test for a parameter that names a directory: a scalar whose value
// begins with a slash.
bool shell_state::absolute_parameter(std::string_view name, std::string_view& path) const {
	parameter_value v;
	if (!is_parameter_name(name) || !lookup_value(name, v) || v.is_array || v.scalar.empty() ||
	    v.scalar[0] != '/')
		return false;
	path = v.scalar;
	return true;
}

bool shell_state::named_directory_of(std::string_view name, std::string_view& path) const {
	if (const named_directory* const d = find_in(_zsh_tables, name);
	    d != nullptr && d->source == directory_source::given) {
		path = d->path.view();
		return true;
	}
	if (!absolute_parameter(name, path))
		return false;
	if (_interactive)
		remember_directory(name, path, directory_source::parameter);
	return true;
}

// A cache behind a const question: what the shell says of itself is the same.
void shell_state::remember_directory(std::string_view name, std::string_view path,
                                     directory_source source) const {
	const named_directory* const d = find_in(_zsh_tables, name);
	// A user's entry never replaces another (zsh's ND_USERNAME).
	if (d != nullptr && (d->source == source || source == directory_source::user))
		return;
	put_in(const_cast<shell_state*>(this)->writable_zsh_tables(), name,
	       without_final_slashes(path), source);
}

const tl::vector<named_directory>& shell_state::named_directories() const {
	static const tl::vector<named_directory> kNone;
	if (_zsh_tables == nullptr)
		return kNone;
	auto& all = _zsh_tables->directories;
	if (std::none_of(all.begin(), all.end(), [](const named_directory& d) {
		    return d.source == directory_source::parameter;
	    }))
		return all;
	// A parameter's entry is what the parameter says now, and goes with it.
	(void)const_cast<shell_state*>(this)->writable_zsh_tables();
	for (named_directory* at = all.begin(); at != all.end();) {
		std::string_view now;
		if (at->source != directory_source::parameter) {
			++at;
		} else if (absolute_parameter(at->name.view(), now)) {
			at->path.assign(without_final_slashes(now));
			++at;
		} else {
			at = all.erase(at);
		}
	}
	return all;
}

// zsh's finddir: of the directories `path` is under, the one whose name saves
// the most characters. $HOME is the one with an empty name, and wins a tie.
directory_base shell_state::named_base_of(std::string_view path, std::string_view home) const {
	directory_base best{home, {}};
	if (!has_zsh_tables_preset())
		return best;
	size_t saved = under_directory(path, home) ? home.size() : 0;
	for (const named_directory& d : named_directories()) {
		const std::string_view name = d.name.view();
		const std::string_view dir = d.path.view();
		if (dir.size() <= name.size() + saved || !under_directory(path, dir))
			continue;
		// zsh never writes ~PWD or ~OLDPWD.
		if (d.source == directory_source::parameter && (name == "PWD" || name == "OLDPWD"))
			continue;
		saved = dir.size() - name.size();
		best = {dir, name};
	}
	return best;
}

// The function's name for the path wins when it covers more characters than the
// best of the others saves, as in zsh's finddir.
directory_base shell_state::base_by_function(std::string_view path, directory_base best) const {
	static bool asking = false;  // a prompt in the function itself
	static lesh::tl::string name;
	if (asking || _hook_runner == nullptr || !path.starts_with('/'))
		return best;
	lesh::tl::vector<lesh::tl::small_string> answer;
	asking = true;
	_hook_runner->name_of_directory(path, answer);
	asking = false;
	if (answer.size() < 2)
		return best;
	const size_t covers = scan_digits(answer[1].view(), 10, path.size() + 1).value;
	const size_t saved = under_directory(path, best.path) ? best.path.size() - best.name.size() : 0;
	if (covers <= saved || covers > path.size())
		return best;
	name.assign("[");
	name.append(answer[0].view());
	name += "]";
	return {path.substr(0, covers), name.view()};
}

// --- hash -d and unhash ---------------------------------------------------------

namespace {

__attribute__((format(printf, 3, 4)))
void complain(const shell_state& state, std::string_view who, const char* fmt, ...) {
	std::va_list args;
	va_start(args, fmt);
	if (state.opts().on(zsh_opt::opt::zshdiagnostics))
		write_zsh_prefix(stderr, who);
	else {
		write_diagnostic_prefix(stderr);
		std::fprintf(stderr, "%.*s: ", static_cast<int>(who.size()), who.data());
	}
	write_visible(stderr, fmt, args);
	va_end(args);
	std::fputc('\n', stderr);
}

constexpr builtin_result operational(int status) {
	return {status, control_flow::normal, 1, failure_kind::operational};
}

// `name=value`, or after a `prefix` (-L) the `hash` line that makes it.
void put_named(output_sink& out, const named_directory& d, std::string_view prefix) {
	if (!prefix.empty()) {
		out.put(prefix);
		if (!d.name.empty() && d.name.view()[0] == '-')
			out.put("-- ");
	}
	put_zsh_quoted(out, d.name.view());
	out.put('=');
	put_zsh_quoted(out, d.path.view());
	out.put('\n');
}

// zsh's IUSER: what a user name may hold.
bool is_user_name(std::string_view name) noexcept {
	for (const char c : name) {
		const auto b = static_cast<unsigned char>(c);
		if (!(b >= 0x80 || (b >= '0' && b <= '9') || (b >= 'A' && b <= 'Z') ||
		      (b >= 'a' && b <= 'z') || b == '_' || b == '-' || b == '.'))
			return false;
	}
	return true;
}

// zsh's `hash` is one of its magic-equals builtins: `hash -d src=~/src` has its
// tilde expanded as an assignment's is, and lesh passes the operand as written.
// Done here rather than where words are expanded, which would cost every
// command, so a QUOTED tilde at the start is expanded too, unlike zsh's.
tl::small_string expand_directory(const shell_state& state, std::string_view path) {
	if (path.empty() || path[0] != '~')
		return path;
	const size_t end = std::min(path.find('/'), path.size());
	std::string_view home = state.home_directory();
	if (end > 1 && !state.home_directory_of(path.substr(1, end - 1), home))
		return path;
	tl::small_string out{home};
	out.append(path.substr(end));
	return out;
}

} // namespace

bool hash_is_zshs(const shell_state& state, char* const* argv) noexcept {
	if (!state.has_zsh_tables_preset())
		return false;
	for (size_t i = 1; argv[i] != nullptr; ++i) {
		const std::string_view word{argv[i]};
		if (word.size() < 2 || word[0] != '-' || word == "--")
			break;
		// bash's -l, -p and -t; its -d is zsh's named directories.
		if (word.find('d') != std::string_view::npos)
			break;
		if (word.find_first_of("lpt", 1) != std::string_view::npos)
			return false;
	}
	return true;
}

// zsh's `hash [-Ldfmrv] [name[=value]]...` over the command hash or, with -d,
// the named directories; and `rehash [-df]`, which is `hash -r`.
builtin_result zsh_hash_builtin(shell_state& state, char** argv) {
	const std::string_view who{argv[0]};
	const bool rehash = who == "rehash";
	bool directories = false, reset = rehash, fill = false, reusable = false, match = false,
	     verbose = false;
	size_t i = 1;
	for (; argv[i] != nullptr && argv[i][0] == '-'; ++i) {
		const std::string_view word{argv[i]};
		if (word == "--" || word == "-") {
			++i;
			break;
		}
		for (const char c : word.substr(1)) {
			switch (rehash && c != 'd' && c != 'f' ? '?' : c) {
				case 'd': directories = true; break;
				case 'r': reset = true; break;
				case 'f': fill = true; break;
				case 'L': reusable = true; break;
				case 'm': match = true; break;
				case 'v': verbose = true; break;
				default:
					complain(state, who, "bad option: -%c", c);
					return operational(1);
			}
		}
	}
	char** const names = argv + i;
	const std::string_view path = state.search_path();
	// A listing changes nothing, but the rest does (#331).
	if (!directories && (reset || fill || (*names != nullptr && !match)))
		state.note_command_hash_write();
	if (reset || fill) {
		if (*names != nullptr) {
			complain(state, who, "too many arguments");
			return operational(1);
		}
		// `-df` names every user the password database lists, in zsh's
		// interactive shell only; here a user is remembered when `~user` is read.
		if (reset && directories)
			state.clear_named_directories();
		else if (reset)
			state.commands().clear();
		if (fill && !directories)
			state.commands().fill(path);
		return {0};
	}

	output_sink out{state.captured_output()};
	// The entries as they are listed, by name.
	const auto each = [&](auto&& visit) {
		if (directories) {
			for (const named_directory& d : state.named_directories())
				visit(d);
			return;
		}
		tl::vector<named_directory> rows;
		state.commands().for_each(path, [&](std::string_view name, const command_hash::entry& one) {
			rows.push_back({name, one.path.view()});
		});
		std::sort(rows.begin(), rows.end(), [](const named_directory& a, const named_directory& b) {
			return a.name.view() < b.name.view();
		});
		for (const named_directory& row : rows)
			visit(row);
	};
	const std::string_view prefix = !reusable ? "" : directories ? "hash -d " : "hash ";
	if (*names == nullptr) {
		each([&](const named_directory& row) { put_named(out, row, prefix); });
		return {0};
	}
	int status = 0;
	for (char** at = names; *at != nullptr; ++at) {
		const std::string_view word{*at};
		if (match) {
			each([&](const named_directory& row) {
				if (state.name_matches(word, row.name.view()))
					put_named(out, row, prefix);
			});
			continue;
		}
		const size_t equals = word.find('=');
		const std::string_view name = word.substr(0, equals);
		if (equals != std::string_view::npos) {
			if (name.empty()) {
				complain(state, who, "bad assignment");
				return operational(1);
			}
			if (directories && !is_user_name(name)) {
				complain(state, who, "invalid character in directory name: %.*s",
				         static_cast<int>(name.size()), name.data());
				status = 1;
				continue;
			}
			const tl::small_string value = expand_directory(state, word.substr(equals + 1));
			if (directories)
				state.name_directory(name, value.view());
			else
				state.commands().assign(name, value.view(), path);
			if (verbose)
				put_named(out, {name, value}, {});
			continue;
		}
		if (!directories) {
			const command_hash::entry* const found =
				name.find('/') != std::string_view::npos ? nullptr
				                                         : state.commands().remember(name, path, false);
			if (found == nullptr) {
				complain(state, who, "no such command: %s", *at);
				status = 1;
			} else if (verbose) {
				put_named(out, {name, found->path.view()}, {});
			}
			continue;
		}
		const auto& all = state.named_directories();
		const auto found = std::find_if(all.begin(), all.end(), [&](const named_directory& d) {
			return d.name.view() == name;
		});
		if (found == all.end()) {
			complain(state, who, "no such directory name: %s", *at);
			status = 1;
		} else if (verbose) {
			put_named(out, *found, {});
		}
	}
	return operational(status);
}

// zsh's `unhash [-adfm] name...`: takes entries out of the command hash, or
// with -d the named directories, -f the functions, -a the aliases. With -m each
// operand is a pattern, and it is an error when none matches anything.
builtin_result builtin_unhash(shell_state& state, char** argv) {
	// `unfunction` is `unhash -f`, with -m its only option.
	const std::string_view who{argv[0]};
	const bool functions = who == "unfunction";
	char table = functions ? 'f' : 'c';
	bool match = false;
	size_t i = 1;
	for (; argv[i] != nullptr && argv[i][0] == '-' && argv[i][1] != '\0'; ++i) {
		const std::string_view word{argv[i]};
		if (word == "--") {
			++i;
			break;
		}
		for (const char c : word.substr(1)) {
			switch (functions && c != 'm' ? '\0' : c) {
				case 'a':
				case 'd':
				case 'f': table = c; break;
				case 'm': match = true; break;
				default:
					complain(state, who, "bad option: -%c", c);
					return operational(1);
			}
		}
	}
	if (argv[i] == nullptr) {
		complain(state, who, "not enough arguments");
		return operational(1);
	}
	const std::string_view path = state.search_path();
	if (table == 'c')
		state.note_command_hash_write();
	const auto remove = [&](std::string_view name) {
		switch (table) {
			case 'a': return state.unset_alias(name);
			case 'd': return state.unname_directory(name);
			case 'f':
				if (!state.has_function(name))
					return false;
				state.unset_function(name);
				return true;
			default: return state.commands().forget(name, path);
		}
	};
	if (!match) {
		int status = 0;
		for (; argv[i] != nullptr; ++i) {
			if (!remove(argv[i])) {
				complain(state, who, "no such hash table element: %s", argv[i]);
				status = 1;
			}
		}
		return operational(status);
	}
	// The names first: removing one moves the table a walk would be over.
	tl::vector<tl::small_string> names;
	switch (table) {
		case 'a':
			for (const auto& row : state.aliases())
				names.emplace_back(row.name);
			break;
		case 'd':
			for (const named_directory& d : state.named_directories())
				names.push_back(d.name);
			break;
		case 'f':
			for (const std::string_view name : state.function_names())
				names.emplace_back(name);
			break;
		default:
			state.commands().for_each(path, [&](std::string_view name, const command_hash::entry&) {
				names.emplace_back(name);
			});
			break;
	}
	bool any = false;
	for (; argv[i] != nullptr; ++i)
		for (const tl::small_string& name : names)
			if (state.name_matches(argv[i], name.view()))
				any = remove(name.view()) || any;
	return operational(any ? 0 : 1);
}

} // namespace lesh::runtime
