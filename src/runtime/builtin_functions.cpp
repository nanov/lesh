// zsh's `functions`, the `-f` forms of `typeset` and `declare`, and `whence`
// and `which`: everything that prints a shell function back as text. The text
// is syntax::deparse_function's; this file decides which functions, which
// flags and where the bytes go.

#include "runtime/builtins.h"
#include "runtime/command_hash.h"
#include "runtime/diagnostic.h"
#include "runtime/output_sink.h"
#include "runtime/pattern.h"
#include "runtime/shell_state.h"
#include "syntax/deparse.h"
#include "substrate/numeric.h"
#include "syntax/parser.h"

#include "leshtl/nul_terminated.h"
#include "leshtl/string.h"
#include "leshtl/vector.h"

#include <dirent.h>
#include <algorithm>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string_view>

#include <sys/stat.h>
#include <unistd.h>

namespace lesh::runtime {

namespace {

void complain(const shell_state& state, std::string_view who, const char* fmt, std::string_view arg) {
	if (state.opts().on(zsh_opt::opt::zshdiagnostics)) {
		write_zsh_prefix(stderr, who);
		std::fprintf(stderr, fmt, static_cast<int>(arg.size()), arg.data());
	} else {
		write_diagnostic_prefix(stderr);
		std::fprintf(stderr, "%.*s: ", static_cast<int>(who.size()), who.data());
		std::fprintf(stderr, fmt, static_cast<int>(arg.size()), arg.data());
		write_alias_chain(stderr);
	}
	std::fputc('\n', stderr);
}

void put_definition(output_sink& out, std::string_view name,
                    const shell_state::function_definition& def, uint32_t indent_spaces) {
	tl::string text;
	syntax::deparse_options o;
	o.indent_spaces = indent_spaces;
	o.undefined = (def.flags & shell_state::function_undefined) != 0;
	o.traced = (def.flags & (shell_state::function_traced | shell_state::function_traced_local)) != 0;
	syntax::deparse_function(text, name, *def.tree, def.body, o);
	out.put(text.view());
}

// What a listing of every function prints, in name order: the whole text, or
// with `names_only` the names. `want` limits it to the functions with one of
// those flags; `pattern` to the names it matches.
int list_all(const shell_state& state, output_sink& out, bool names_only, uint16_t want,
             const tl::vector<std::string_view>* patterns, uint32_t indent_spaces) {
	const tl::vector<std::string_view> names = state.function_names();
	int status = patterns != nullptr ? 1 : 0;
	for (const std::string_view name : names) {
		const shell_state::function_definition* def = state.lookup_function(name);
		if (def == nullptr || (want != 0 && (def->flags & want) == 0))
			continue;
		if (patterns != nullptr) {
			bool matched = false;
			for (const std::string_view p : *patterns)
				matched = matched || state.name_matches(p, name);
			if (!matched)
				continue;
			status = 0;
		}
		if (names_only) {
			out.put(name);
			out.put('\n');
		} else {
			put_definition(out, name, *def, indent_spaces);
		}
	}
	return status;
}

[[nodiscard]] bool parse_count(std::string_view text, uint32_t& value) {
	if (text.empty() || text.size() > 4)
		return false;
	const lesh::digit_run run = lesh::scan_digits(text, 10, 9999);
	value = static_cast<uint32_t>(run.value);
	return run.consumed == text.size();
}

} // namespace

void write_function_text(tl::string& out, const shell_state& state, std::string_view name) {
	const shell_state::function_definition* def = state.lookup_function(name);
	if (def == nullptr)
		return;
	syntax::deparse_options o;
	o.undefined = (def->flags & shell_state::function_undefined) != 0;
	o.traced = (def->flags & (shell_state::function_traced | shell_state::function_traced_local)) != 0;
	syntax::deparse_function(out, name, *def->tree, def->body, o);
}

void write_function_body(tl::string& out, const shell_state& state, std::string_view name) {
	const shell_state::function_definition* def = state.lookup_function(name);
	if (def == nullptr)
		return;
	syntax::deparse_body(out, *def->tree, def->body, 1);
}

// `functions [{+|-}tTuUkzWm] [-x N] [name...]`, `functions -c old new`,
// `functions -M` (math functions, math_functions.cpp).
//
// `run(self, text)` runs shell text in this shell: `-u`/`-U` with names are
// `autoload`, and `-c` loads an autoload stub before it copies it.
int run_functions(shell_state& state, char** argv, source_runner run, void* self) {
	const std::string_view who{"functions"};
	uint16_t set = 0;
	uint16_t clear = 0;
	uint16_t want = 0;
	bool plus = false;     // a `+` word: names only
	bool match = false;    // -m
	bool copy = false;     // -c
	bool math = false;     // -M
	bool string = false;   // -s, with -M only
	bool autoload_u = false, autoload_upper = false, autoload_z = false, autoload_k = false;
	uint32_t indent_spaces = 0;
	size_t i = 1;
	for (; argv[i] != nullptr; ++i) {
		const std::string_view word{argv[i]};
		if (word == "--") {
			++i;
			break;
		}
		if (word.size() < 1 || (word[0] != '-' && word[0] != '+'))
			break;
		const bool minus = word[0] == '-';
		if (word.size() == 1) {
			if (!minus)
				plus = true;
			else
				++i;
			if (minus)
				break;
			continue;
		}
		// `+m` alone still prints the text, as zsh's does.
		if (!minus && word != "+m")
			plus = true;
		for (size_t k = 1; k < word.size(); ++k) {
			switch (const char c = word[k]) {
				case 't':
					if (minus) set |= shell_state::function_traced;
					else clear |= shell_state::function_traced;
					want |= shell_state::function_traced;
					break;
				case 'T':
					if (minus) set |= shell_state::function_traced_local;
					else clear |= shell_state::function_traced_local;
					want |= shell_state::function_traced_local;
					break;
				case 'u': autoload_u = true; want |= shell_state::function_undefined; break;
				case 'U': autoload_upper = true; want |= shell_state::function_undefined; break;
				case 'z': autoload_z = true; break;
				case 'k': autoload_k = true; break;
				case 'W': break;
				case 'm': match = true; break;
				case 'c': copy = true; break;
				case 'M': math = true; break;
				case 's': string = true; break;
				case 'x': {
					std::string_view count = word.substr(k + 1);
					if (count.empty() && argv[i + 1] != nullptr)
						count = argv[++i];
					if (!parse_count(count, indent_spaces)) {
						complain(state, who, "-x: %.*s: invalid indent", count);
						return 1;
					}
					k = word.size();
					break;
				}
				default: {
					const char bad[2] = {c, '\0'};
					complain(state, who, "bad option: %.*s", std::string_view{bad, 1});
					return 1;
				}
			}
		}
	}
	char** operands = argv + i;
	output_sink out{state.captured_output()};

	if (string && !math) {
		complain(state, who, "bad option: %.*s", std::string_view{"-s"});
		return 1;
	}
	if (math && state.has_zsh_tables_preset()) {
		if ((set | clear | want) != 0 || copy || autoload_z || autoload_k || indent_spaces != 0) {
			complain(state, who, "%.*s", std::string_view{"invalid option(s)"});
			return 1;
		}
		return math_functions(state, operands, plus, string, match);
	}
	if (math) {
		if (*operands == nullptr)
			return 0;
		complain(state, who, "-M: %.*s: math functions are not supported", operands[0]);
		return 1;
	}

	if (copy) {
		if (operands[0] == nullptr || operands[1] == nullptr || operands[2] != nullptr) {
			complain(state, who, "-c: %.*s", std::string_view{"two arguments expected"});
			return 1;
		}
		const std::string_view from{operands[0]};
		const shell_state::function_definition* def = state.lookup_function(from);
		if (def == nullptr) {
			complain(state, who, "no such function: %.*s", from);
			return 1;
		}
		if ((def->flags & shell_state::function_undefined) != 0) {
			// zsh loads it first, so the copy is the real body.
			tl::string load{"builtin autoload +X "};
			load.append(from);
			const shell_state::lineno_pin pin = state.lineno_pin_now();
			if (!state.lineno_is_pinned())
				state.pin_lineno();  // a complaint names this command's line
			const int loaded = run(self, load);
			state.set_lineno_pin(pin);
			if (loaded != 0)
				return 1;
			def = state.lookup_function(from);
			if (def == nullptr)
				return 1;
		}
		const shell_state::function_definition source = *def;
		state.define_function(operands[1], *source.tree, source.body, source.sticky);
		state.set_function_file(operands[1], state.function_file(source));
		return 0;
	}

	// Marking names for autoload is `autoload` itself.
	if ((autoload_u || autoload_upper) && *operands != nullptr && !match) {
		tl::string text{"builtin autoload"};
		text.append(autoload_upper ? " -U" : " -u");
		if (autoload_z)
			text.append("z");
		if (autoload_k)
			text.append("k");
		for (char** at = operands; *at != nullptr; ++at) {
			text.push_back(' ');
			text.append(*at);
		}
		return run(self, text);
	}

	tl::vector<std::string_view> patterns;
	if (match)
		for (char** at = operands; *at != nullptr; ++at)
			patterns.push_back(*at);

	// Flags with names: set or clear them, print nothing.
	if ((set | clear) != 0 && *operands != nullptr) {
		int status = 0;
		if (match) {
			for (const std::string_view name : state.function_names())
				for (const std::string_view p : patterns)
					if (state.name_matches(p, name)) {
						state.set_function_flags(name, set, clear);
						break;
					}
			return 0;
		}
		for (char** at = operands; *at != nullptr; ++at)
			if (!state.set_function_flags(*at, set, clear)) {
				complain(state, who, "no such function: %.*s", std::string_view{*at});
				status = 1;
			}
		return status;
	}

	if (*operands == nullptr || match) {
		// `functions +t` lists the traced names, `functions -t` lists nothing:
		// zsh's listing filter is the `+` form only.
		const uint16_t filter = plus ? want : static_cast<uint16_t>(want & shell_state::function_undefined);
		if (!plus && (set | clear) != 0)
			return 0;
		return list_all(state, out, plus, filter, match ? &patterns : nullptr, indent_spaces);
	}

	int status = 0;
	for (char** at = operands; *at != nullptr; ++at) {
		const std::string_view name{*at};
		const shell_state::function_definition* def = state.lookup_function(name);
		if (def == nullptr) {
			status = 1;
			continue;
		}
		if (plus) {
			out.put(name);
			out.put('\n');
		} else {
			put_definition(out, name, *def, indent_spaces);
		}
	}
	return status;
}

// `typeset -f`, `typeset +f`, `declare -f`, `declare -F`: the function
// listings of the declaration builtins. Every option word is read for the
// letters that matter here; the rest are taken as zsh takes them, as
// attributes a function does not have.
builtin_result typeset_functions(shell_state& state, char** argv) {
	bool names_only = false;
	bool declare_lines = false;  // bash's `declare -F`
	bool match = false;
	uint16_t set = 0, clear = 0;
	char autoload = '\0';  // `typeset -fu name`
	size_t i = 1;
	for (; argv[i] != nullptr; ++i) {
		const std::string_view word{argv[i]};
		if (ends_options(state, argv[i])) {
			++i;
			break;
		}
		if (word.size() < 2 || (word[0] != '-' && word[0] != '+'))
			break;
		const bool minus = word[0] == '-';
		for (size_t k = 1; k < word.size(); ++k) {
			switch (word[k]) {
				case 'f': names_only = names_only || !minus; break;
				case 'F': declare_lines = true; break;
				case 'm': match = true; break;
				case 't':
					if (minus) set |= shell_state::function_traced;
					else clear |= shell_state::function_traced;
					break;
				case 'u':
				case 'U': autoload = word[k]; break;
				default: break;
			}
		}
	}
	char** operands = argv + i;
	output_sink out{state.captured_output()};
	if (autoload != '\0' && *operands != nullptr && state.like_zsh()) {
		for (char** at = operands; *at != nullptr; ++at)
			if (!state.has_function(*at))
				state.define_autoload_stub(*at, autoload == 'U');
		return {0};
	}
	if ((set | clear) != 0 && *operands != nullptr) {
		int status = 0;
		for (char** at = operands; *at != nullptr; ++at)
			if (!state.set_function_flags(*at, set, clear))
				status = 1;
		return {status, control_flow::normal, 1, failure_kind::operational};
	}
	const auto put_one = [&](std::string_view name, const shell_state::function_definition& def) {
		if (declare_lines) {
			// bash's `declare -F` lists that way, and answers a name with the name.
			if (*operands == nullptr)
				out.put("declare -f ");
			out.put(name);
			// And under `shopt -s extdebug` with its line and its file.
			if (*operands != nullptr && (state.opts().shopts & shopt::kExtDebug) != 0) {
				std::string_view file = state.function_file(def);
				if (file.empty())
					file = state.script_name();
				out.put(' ');
				out.put(tl::decimal{def.tree->first_line() -
				                    (def.owner != nullptr ? def.owner->name_above() : 0)}.view());
				out.put(' ');
				out.put(file);
			}
			out.put('\n');
		} else if (names_only) {
			out.put(name);
			out.put('\n');
		} else {
			put_definition(out, name, def, 0);
		}
	};
	if (*operands == nullptr || match) {
		int status = match ? 1 : 0;
		for (const std::string_view name : state.function_names()) {
			bool matched = !match;
			for (char** at = operands; match && *at != nullptr; ++at)
				matched = matched || state.name_matches(*at, name);
			if (!matched)
				continue;
			status = 0;
			put_one(name, *state.lookup_function(name));
		}
		return {status, control_flow::normal, 1, failure_kind::operational};
	}
	int status = 0;
	for (char** at = operands; *at != nullptr; ++at) {
		const shell_state::function_definition* def = state.lookup_function(*at);
		if (def == nullptr) {
			status = 1;
			continue;
		}
		put_one(*at, *def);
	}
	return {status, control_flow::normal, 1, failure_kind::operational};
}

// zsh's `whence [-vcwfpamsSx N] name...`, `which` (`whence -c`), `where`
// (`whence -ca`), `type` (`whence -v`) and `command -v`: what each name runs
// as, in the command search's order - alias, reserved word, function, builtin,
// file - the first answer only unless `-a`.
namespace {

// The commands of $PATH and of `hash` whose name the pattern matches, sorted.
tl::vector<tl::small_string> commands_matching(const shell_state& state, std::string_view pattern) {
	tl::vector<tl::small_string> names;
	const auto take = [&](std::string_view name) {
		if (state.name_matches(pattern, name))
			names.emplace_back(name);
	};
	std::string_view path = state.search_path();
	state.commands().for_each_now(path, [&](std::string_view name, const auto&) { take(name); });
	while (!path.empty()) {
		const size_t colon = path.find(':');
		const tl::string dir{path.substr(0, colon)};
		path = colon == std::string_view::npos ? std::string_view{} : path.substr(colon + 1);
		DIR* const open = dir.view().starts_with('/') ? ::opendir(dir.c_str()) : nullptr;
		if (open == nullptr)
			continue;
		while (const dirent* const one = ::readdir(open))
			take(one->d_name);
		::closedir(open);
	}
	std::sort(names.begin(), names.end(), [](const tl::small_string& a, const tl::small_string& b) {
		return a.view() < b.view();
	});
	const auto same = [](const tl::small_string& a, const tl::small_string& b) {
		return a.view() == b.view();
	};
	names.erase(std::unique(names.begin(), names.end(), same), names.end());
	return names;
}

} // namespace

builtin_result builtin_whence(shell_state& state, char** argv) {
	const std::string_view who{argv[0]};
	whence_options o;
	o.mode = who == "which" || who == "where" ? 'c' : who == "type" ? 'v' : '\0';
	o.all = who == "where";
	bool match = false;
	size_t i = 1;
	for (; argv[i] != nullptr; ++i) {
		const std::string_view word{argv[i]};
		if (ends_options(state, argv[i])) {
			++i;
			break;
		}
		if (word.size() < 2 || word[0] != '-')
			break;
		for (size_t k = 1; k < word.size(); ++k) {
			switch (const char c = word[k]) {
				case 'v': case 'c': case 'w': o.mode = c; break;
				case 'f': o.bodies = true; break;
				case 'p': o.path_only = true; break;
				case 'a': o.all = true; break;
				case 'm': match = true; break;
				case 's': case 'S': o.links = c; break;
				case 'x': {
					std::string_view count = word.substr(k + 1);
					if (count.empty() && argv[i + 1] != nullptr)
						count = argv[++i];
					if (!parse_count(count, o.indent_spaces)) {
						complain(state, who, "-x: %.*s: invalid indent", count);
						return {1};
					}
					k = word.size();
					break;
				}
				default: {
					const char bad[2] = {c, '\0'};
					complain(state, who, "bad option: -%.*s", std::string_view{bad, 1});
					return {1};
				}
			}
		}
	}
	if (!match)
		return whence_names(state, o, argv + i);
	// Every name of every table, a table at a time.
	bool any = false;
	for (char** at = argv + i; *at != nullptr; ++at)
		for (const char table : std::string_view{"arfbp"}) {
			if (o.path_only && table != 'p')
				continue;
			o.only = table;
			const tl::vector<tl::small_string> names =
				table == 'p' ? commands_matching(state, *at) : state.names_disabled(table, false);
			for (const tl::small_string& name : names) {
				if (table != 'p' && !state.name_matches(*at, name.view()))
					continue;
				tl::string one{name.view()};
				char* const names_of_one[] = {one.data(), nullptr};
				any = whence_names(state, o, names_of_one).status == 0 || any;
			}
		}
	return {any ? 0 : 1, control_flow::normal, 1, failure_kind::operational};
}

namespace {

// The path with the first link in it replaced, wherever that link is: `/bin/ls`
// is `/usr/bin/ls` where /bin is one. False when nothing in it is a link.
bool follow_one_link(std::string_view path, tl::string& next) {
	char target[PATH_MAX];
	next.clear();
	while (!path.empty()) {
		path.remove_prefix(1);
		const std::string_view part = path.substr(0, path.find('/'));
		path.remove_prefix(part.size());
		if (part.empty() || part == ".")
			continue;
		const size_t above = next.size();
		if (part == "..") {
			if (above != 0)
				next.resize(next.view().rfind('/'));
			continue;
		}
		next.append("/");
		next.append(part);
		const ssize_t n = ::readlink(next.c_str(), target, sizeof target);
		if (n <= 0)
			continue;
		next.resize(target[0] == '/' ? 0 : above + 1);
		next.append({target, static_cast<size_t>(n)});
		for (bool slash = false; const char c : path) {
			if (c != '/')
				next.push_back(c);
			else if (!slash)
				next.push_back('/');
			slash = c == '/';
		}
		return true;
	}
	return false;
}

// zsh's `-s` and `-S`: ` -> ` and the file behind the links, or every link on
// the way to it. An absolute path only, and under `-s` even when that file is
// the path itself, as zsh's.
void put_links(output_sink& out, const char* path, char links) {
	if (path[0] != '/')
		return;
	if (links == 's') {
		char now[PATH_MAX];
		if (::realpath(path, now) != nullptr) {
			out.put(" -> ");
			out.put(now);
		}
		return;
	}
	tl::string at{path};
	tl::string next;
	// A bound, not a cycle check: the file was found, so its links end.
	for (int step = 0; step < 64 && follow_one_link(at.view(), next); ++step) {
		out.put(" -> ");
		out.put(next.view());
		at.assign(next.view());
	}
}

} // namespace

bool path_dirs_find(const shell_state& state, std::string_view name, int access_mode,
                    tl::string& out) {
	constexpr int kPathDirs = zsh_opt::row("pathdirs");
	if (!state.zsh_option_on(static_cast<size_t>(kPathDirs)) || name.starts_with('/') ||
	    name.starts_with("./") || name.starts_with("../"))
		return false;
	const tl::nul_terminated given{name};
	if (::access(given.c_str(), F_OK) == 0)
		return false;
	std::string_view path = state.search_path();
	while (!path.empty()) {
		const size_t colon = path.find(':');
		out.assign(path.substr(0, colon));
		if (!out.empty())
			out.push_back('/');
		out.append(name);
		struct stat info;
		if (::access(out.c_str(), access_mode) == 0 && ::stat(out.c_str(), &info) == 0 &&
		    S_ISREG(info.st_mode))
			return true;
		path = colon == std::string_view::npos ? std::string_view{} : path.substr(colon + 1);
	}
	return false;
}

builtin_result whence_names(shell_state& state, const whence_options& o, char* const* names) {
	if (names[0] == nullptr)
		return {1, control_flow::normal, 1, failure_kind::operational};
	const char mode = o.mode;
	output_sink out{state.captured_output()};
	const auto line = [&](std::string_view name, std::string_view middle, std::string_view rest) {
		out.put(name);
		out.put(middle);
		out.put(rest);
		out.put('\n');
	};
	// One name: every answer it has (or the first), status 0 when any.
	const auto answer = [&](std::string_view name) -> bool {
		bool found = false;
		if (!o.path_only) {
			const auto in = [&](char table) { return o.only == '\0' || o.only == table; };
			if (std::string_view value; in('a') && state.find_alias(name, value)) {
				found = true;
				const bool global = state.alias_is_global(name);
				if (mode == 'v')
					line(name, global ? " is a global alias for " : " is an alias for ", value);
				else if (mode == 'c')
					line(name, global ? ": globally aliased to " : ": aliased to ", value);
				else if (mode == 'w')
					line(name, global ? ": global alias" : ": alias", {});
				else if (mode == 'd') {
					// A line that defines it again, for `command -v`.
					out.put(global ? "alias -g " : "alias ");
					put_zsh_quoted(out, name);
					out.put('=');
					put_zsh_quoted(out, value);
					out.put('\n');
				} else
					line(value, {}, {});
			}
			if (std::string_view suffix, value; o.only == '\0' && state.suffix_alias_of(name, suffix, value)) [[unlikely]] {
				found = true;
				if (mode == 'v')
					line(suffix, " is a suffix alias for ", value);
				else if (mode == 'c')
					line(suffix, ": suffix aliased to ", value);
				else if (mode == 'w')
					line(suffix, ": suffix alias", {});
				else
					line(value, {}, {});
			}
			if ((!found || o.all) && in('r') &&
			    (o.only != '\0' || syntax::is_reserved_word(name))) {
				found = true;
				if (mode == 'v') line(name, " is a reserved word", {});
				else if (mode == 'c') line(name, ": shell reserved word", {});
				else if (mode == 'w') line(name, ": reserved", {});
				else line(name, {}, {});
			}
			if ((!found || o.all) && in('f')) {
				if (const shell_state::function_definition* def = state.lookup_function(name)) {
					found = true;
					if (mode == 'w')
						line(name, ": function", {});
					else if (mode == 'c' || o.bodies)
						put_definition(out, name, *def, o.indent_spaces);
					else if (mode == 'v') {
						if ((def->flags & shell_state::function_undefined) != 0) {
							line(name, " is an autoload shell function", {});
						} else {
							const std::string_view file = state.function_file(*def);
							line(name, file.empty() ? " is a shell function"
							                        : " is a shell function from ", file);
						}
					} else
						line(name, {}, {});
				}
			}
			if ((!found || o.all) && in('b') && classify_builtin(state, name) != builtin_kind::none) {
				found = true;
				if (mode == 'v') line(name, " is a shell builtin", {});
				else if (mode == 'c') line(name, ": shell built-in command", {});
				else if (mode == 'w') line(name, ": builtin", {});
				else line(name, {}, {});
			}
		}
		if ((!found || o.all) && !name.empty() && (o.only == '\0' || o.only == 'p')) {
			const auto say = [&](const char* path, bool hashed, bool given = false) {
				found = true;
				if (mode == 'w') {
					line(name, hashed ? ": hashed" : ": command", {});
					return;
				}
				if (mode == 'v') {
					out.put(name);
					out.put(hashed ? " is hashed to " : " is ");
					put_zsh_quoted(out, path);
				} else {
					out.put(path);
				}
				// zsh prints an entry of its table as it is.
				if (o.links != '\0' && !given && o.only == '\0')
					put_links(out, path, o.links);
				out.put('\n');
			};
			const std::string_view path = o.path.data() != nullptr ? o.path : state.search_path();
			const auto everywhere = [&] {
				for_each_on_path(name, path, [&](const char* hit) {
					say(hit, false);
					return o.all;
				});
			};
			if (name.find('/') != std::string_view::npos) {
				const tl::nul_terminated given{name};
				tl::string below;
				// zsh's -a puts a relative one below every directory, `./f` too.
				if (o.all && name[0] != '/')
					everywhere();
				else if (is_executable_file(given.c_str()))
					say(given.c_str(), false);
				else if (path_dirs_find(state, name, X_OK, below))
					say(below.c_str(), false);
			} else {
				// `hash name=path` comes before the directories; -pa asks for these alone.
				if (o.path.data() == nullptr && !(o.path_only && o.all))
					if (const char* const given = state.commands().find_given(name, path))
						say(given, !o.path_only, !o.path_only);
				if (!found || o.all)
					everywhere();
			}
		}
		if (!found && o.only == '\0') {
			if (mode == 'v' || mode == 'c') line(name, " not found", {});
			else if (mode == 'w') line(name, ": none", {});
		}
		return found;
	};
	int status = 0;
	for (char* const* at = names; *at != nullptr; ++at)
		if (!answer(*at))
			status = 1;
	return {status, control_flow::normal, 1, failure_kind::operational};
}

} // namespace lesh::runtime
