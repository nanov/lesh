// zsh's `alias` and `unalias` (#347), in the zsh and lesh presets: `-g`, `-r`
// and `-s` name a kind of alias, `-L` writes commands that define them again,
// `-m` takes patterns, and a `+` letter lists names alone. The sh and bash
// presets keep POSIX's in builtins.cpp.

#include "leshtl/small_string.h"
#include "leshtl/vector.h"
#include "runtime/builtins.h"
#include "runtime/diagnostic.h"
#include "runtime/output_sink.h"
#include "runtime/pattern.h"
#include "runtime/shell_state.h"

#include <string_view>

namespace lesh::runtime {

namespace {

constexpr builtin_result kFailed{1, control_flow::normal, 1, failure_kind::operational};

struct alias_letters {
	bool list = false;   // -L
	bool match = false;  // -m
	bool all = false;    // unalias -a
	bool names = false;  // a + letter
	bool global = false, regular = false, suffix = false;
};

// The first operand, or null with the refusal reported.
char** read_letters(const shell_state& state, std::string_view who, char** argv,
                    std::string_view known, alias_letters& o) {
	char** at = argv + 1;
	for (; *at != nullptr; ++at) {
		const std::string_view word{*at};
		if (ends_options(state, *at))
			return at + 1;
		if (word.size() < 2 || (word[0] != '-' && word[0] != '+'))
			break;
		if (word[0] == '+' && known.find('+') == std::string_view::npos)
			break;
		for (const char c : word.substr(1)) {
			if (known.find(c) == std::string_view::npos || (word[0] == '+' && c == 'L') || c == '+') {
				report_zsh(who, "bad option: %c%c", word[0], c);
				return nullptr;
			}
			o.names |= word[0] == '+';
			switch (c) {
				case 'L': o.list = true; break;
				case 'm': o.match = true; break;
				case 'a': o.all = true; break;
				case 'g': o.global = true; break;
				case 'r': o.regular = true; break;
				default: o.suffix = true; break;
			}
		}
	}
	return at;
}

} // namespace

builtin_result zsh_alias(shell_state& state, char** argv) {
	constexpr std::string_view who{"alias"};
	alias_letters o;
	char** at = read_letters(state, who, argv, "Lmrgs+", o);
	if (at == nullptr)
		return kFailed;
	if (o.global + o.regular + o.suffix > 1) {
		report_zsh(who, "illegal combination of options");
		return kFailed;
	}
	listing_sink out{state.captured_output()};
	const auto kind = o.suffix ? shell_state::alias_kind::suffix : shell_state::alias_kind::command;
	const auto wanted = [&](std::string_view name) {
		return (!o.global && !o.regular) || state.alias_is_global(name) == o.global;
	};
	const auto put = [&](const shell_state::alias_row& row) {
		if (o.names) {
			put_zsh_quoted(out, row.name);
			out.put('\n');
			out.flush();
			return;
		}
		if (o.list) {
			if (row.name.find('=') != std::string_view::npos) {
				report_zsh({}, "invalid alias '%.*s' encountered while printing aliases",
				           static_cast<int>(row.name.size()), row.name.data());
				return;
			}
			out.put(o.suffix ? "alias -s " : state.alias_is_global(row.name) ? "alias -g " : "alias ");
			if (row.name.starts_with('-') || row.name.starts_with('+'))
				out.put("-- ");
		}
		put_zsh_quoted(out, row.name);
		out.put('=');
		put_zsh_quoted(out, row.value);
		out.put('\n');
		out.flush();
	};
	if (*at == nullptr) {
		for (const auto& row : state.aliases(kind))
			if (wanted(row.name))
				put(row);
		return {0};
	}
	if (o.match) {
		const auto rows = state.aliases(kind);
		for (; *at != nullptr; ++at)
			for (const auto& row : rows)
				if (wanted(row.name) && state.name_matches(*at, row.name))
					put(row);
		return {0};
	}
	int status = 0;
	for (; *at != nullptr; ++at) {
		const std::string_view arg{*at};
		const size_t eq = arg.find('=', 1);
		if (eq != std::string_view::npos && !o.list) {
			const std::string_view name = arg.substr(0, eq);
			if (o.suffix) {
				state.set_suffix_alias(name, arg.substr(eq + 1));
			} else {
				state.set_alias(name, arg.substr(eq + 1));
				state.set_alias_global(name, o.global);
			}
			continue;
		}
		std::string_view value;
		if (o.suffix ? state.find_suffix_alias(arg, value)
		             : state.find_alias(arg, value) && wanted(arg))
			put({arg, value});
		else
			status = 1;  // zsh says it with the status alone
	}
	return status == 0 ? builtin_result{0} : kFailed;
}

builtin_result zsh_unalias(shell_state& state, char** argv) {
	constexpr std::string_view who{"unalias"};
	alias_letters o;
	char** at = read_letters(state, who, argv, "ams", o);
	if (at == nullptr)
		return kFailed;
	if (o.all) {
		if (*at != nullptr) {
			report_zsh(who, "-a: too many arguments");
			return kFailed;
		}
		if (o.suffix)
			state.clear_suffix_aliases();
		else
			state.clear_aliases();
		return {0};
	}
	if (*at == nullptr) {
		report_zsh(who, "not enough arguments");
		return kFailed;
	}
	const auto remove = [&](std::string_view name) {
		return o.suffix ? state.unset_suffix_alias(name) : state.unset_alias(name);
	};
	bool ok = true;
	if (o.match) {
		// The names first: removing one moves the table.
		tl::vector<tl::small_string> names;
		for (const auto& row : state.aliases(o.suffix ? shell_state::alias_kind::suffix
		                                              : shell_state::alias_kind::command))
			names.emplace_back(row.name);
		ok = false;
		for (; *at != nullptr; ++at)
			for (const tl::small_string& name : names)
				if (state.name_matches(*at, name.view()))
					ok = remove(name.view()) || ok;
	} else {
		for (; *at != nullptr; ++at)
			// zsh starts with these two, and a .zshrc takes them away.
			if (!remove(*at) && std::strcmp(*at, "run-help") != 0 &&
			    std::strcmp(*at, "which-command") != 0) {
				report_zsh(who, "no such hash table element: %s", *at);
				ok = false;
			}
	}
	return ok ? builtin_result{0} : kFailed;
}

} // namespace lesh::runtime
