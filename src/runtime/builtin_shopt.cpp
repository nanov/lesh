#include "runtime/builtins.h"
#include "runtime/diagnostic.h"
#include "runtime/output_sink.h"
#include "runtime/shell_state.h"
#include "runtime/shopt.h"

#include <array>
#include <cstring>
#include <string_view>

// BASH'S `shopt` (#469), and bash's names for `set -o`, which `shopt -o` and
// the bash preset's `set -o` share. Both exist in the bash preset alone. What
// each name is to lesh is runtime/shopt.h's.

namespace lesh::runtime {

namespace {

// bash 5.3's `set -o` names in its order. Every one that is not `lacking` is
// an option setopt knows under the same name; what lesh lacks stays off, and
// turning it on is refused.
struct set_name {
	std::string_view name;
	bool lacking = false;
};
constexpr std::array kSetNames = {
	set_name{"allexport"}, set_name{"braceexpand"}, set_name{"emacs"}, set_name{"errexit"},
	set_name{"errtrace", true}, set_name{"functrace", true}, set_name{"hashall"},
	set_name{"histexpand"}, set_name{"history", true}, set_name{"ignoreeof"},
	set_name{"interactive-comments"}, set_name{"keyword", true}, set_name{"monitor"},
	set_name{"noclobber"}, set_name{"noexec"}, set_name{"noglob"}, set_name{"nolog"},
	set_name{"notify"}, set_name{"nounset"}, set_name{"onecmd", true}, set_name{"physical"},
	set_name{"pipefail"}, set_name{"posix", true}, set_name{"privileged"}, set_name{"verbose"},
	set_name{"vi"}, set_name{"xtrace"},
};

const set_name* find_set_name(std::string_view name) noexcept {
	for (const set_name& one : kSetNames)
		if (one.name == name)
			return &one;
	return nullptr;
}

std::string_view spelling(const set_name& one) noexcept {
	return one.name == "interactive-comments" ? std::string_view{"interactivecomments"} : one.name;
}

bool set_name_on(const shell_state& state, const set_name& one) {
	if (one.name == "history")
		return state.interactive();
	return !one.lacking && query_option(state, spelling(one)) == option_query::on;
}

// One line of a listing: `name<pad><tab>on`, or the command that sets it.
void put_line(output_sink& out, std::string_view name, bool on, size_t width, bool reusable,
              bool set_form) {
	if (reusable) {
		out.put(set_form ? (on ? "set -o " : "set +o ") : (on ? "shopt -s " : "shopt -u "));
		out.put(name);
	} else {
		out.put(name);
		for (size_t pad = name.size(); pad < width; ++pad)
			out.put(' ');
		out.put(on ? "\ton" : "\toff");
	}
	out.put('\n');
}

constexpr size_t kShoptWidth = 20;
constexpr size_t kSetWidth = 15;

// The value of a name that `shopt` lists; login_shell and restricted_shell
// are facts lesh's own options hold.
bool shopt_value(const shell_state& state, size_t row) {
	const shopt::descriptor& d = shopt::kTable[row];
	if (d.what == shopt::kind::state)
		return d.name == "login_shell" && query_option(state, "login") == option_query::on;
	return state.shopt_on(row);
}

} // namespace

option_change set_bash_option(shell_state& state, std::string_view name, bool enable) {
	const set_name* const one = find_set_name(name);
	if (one == nullptr)
		return option_change::unknown;
	if (one->lacking)
		return enable == set_name_on(state, *one) ? option_change::applied : option_change::refused;
	return change_option_word(state, spelling(*one), enable);
}

void list_bash_options(const shell_state& state, output_sink& out, bool reusable) {
	for (const set_name& one : kSetNames)
		put_line(out, one.name, set_name_on(state, one), kSetWidth, reusable, true);
}

void join_bash_options(const shell_state& state, bool set_names, lesh::tl::string& out) {
	const auto add = [&out](std::string_view name) {
		if (!out.empty())
			out.push_back(':');
		out.append(name);
	};
	if (set_names) {
		for (const set_name& one : kSetNames)
			if (set_name_on(state, one))
				add(one.name);
		return;
	}
	for (size_t row = 0; row < shopt::kTable.size(); ++row)
		if (shopt_value(state, row))
			add(shopt::kTable[row].name);
}

builtin_result builtin_shopt(shell_state& state, char** argv) {
	bool set = false, unset = false, quiet = false, reusable = false, set_names = false;
	char** word = argv + 1;
	for (; *word != nullptr && (*word)[0] == '-' && (*word)[1] != '\0'; ++word) {
		if (std::strcmp(*word, "--") == 0) {
			++word;
			break;
		}
		for (const char* letter = *word + 1; *letter != '\0'; ++letter) {
			switch (*letter) {
				case 's': set = true; break;
				case 'u': unset = true; break;
				case 'q': quiet = true; break;
				case 'p': reusable = true; break;
				case 'o': set_names = true; break;
				default:
					report("shopt: -%c: invalid option", *letter);
					std::fputs("shopt: usage: shopt [-pqsu] [-o] [optname ...]\n", stderr);
					return {2};
			}
		}
	}
	if (set && unset) {
		report("shopt: cannot set and unset shell options simultaneously");
		return {1};
	}
	output_sink out{state.captured_output()};

	// Without a name: the listing, or with -s or -u the options so set.
	if (*word == nullptr) {
		if (quiet)
			return {0};
		const auto listed = [&](bool on) { return set ? on : unset ? !on : true; };
		if (set_names) {
			for (const set_name& one : kSetNames)
				if (const bool on = set_name_on(state, one); listed(on))
					put_line(out, one.name, on, kSetWidth, reusable, true);
		} else {
			for (size_t row = 0; row < shopt::kTable.size(); ++row)
				if (const bool on = shopt_value(state, row); listed(on))
					put_line(out, shopt::kTable[row].name, on, kShoptWidth, reusable, false);
		}
		return {0};
	}

	int status = 0;
	for (; *word != nullptr; ++word) {
		const std::string_view name{*word};
		const set_name* const named = set_names ? find_set_name(name) : nullptr;
		const int row = set_names ? -1 : shopt::row(name);
		if (named == nullptr && row < 0) {
			report("shopt: %s: invalid %soption name", *word, set_names ? "" : "shell ");
			status = 1;
			continue;
		}
		if (!set && !unset) {
			const bool on = named != nullptr ? set_name_on(state, *named)
			                                 : shopt_value(state, static_cast<size_t>(row));
			if (!on)
				status = 1;
			if (!quiet)
				put_line(out, name, on, kShoptWidth, reusable, named != nullptr);
			continue;
		}
		if (named != nullptr) {
			if (set_bash_option(state, name, set) == option_change::refused) {
				report("shopt: %s: not supported", *word);
				status = 1;
			}
			continue;
		}
		const shopt::descriptor& d = shopt::kTable[static_cast<size_t>(row)];
		// bash answers 0 and changes nothing.
		if (d.what == shopt::kind::state)
			continue;
		if (d.what == shopt::kind::fixed) {
			if (set != d.on_by_default) {
				report("shopt: %s: not supported", *word);
				status = 1;
			}
			continue;
		}
		state.set_shopt(static_cast<size_t>(row), set);
	}
	return {status};
}

} // namespace lesh::runtime
