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
	char letter = '\0';
	bool lacking = false;
	uint64_t bit = 0;  // the option's own, in options::shopts
};
constexpr std::array kSetNames = {
	set_name{"allexport", 'a'}, set_name{"braceexpand", 'B'}, set_name{"emacs"},
	set_name{"errexit", 'e'}, set_name{"errtrace", 'E', false, shopt::kErrTrace},
	set_name{"functrace", 'T', false, shopt::kFuncTrace},
	set_name{"hashall", 'h'}, set_name{"histexpand", 'H'}, set_name{"history"},
	set_name{"ignoreeof"}, set_name{"interactive-comments"}, set_name{"keyword", 'k', true},
	set_name{"monitor", 'm'}, set_name{"noclobber", 'C'}, set_name{"noexec", 'n'},
	set_name{"noglob", 'f'}, set_name{"nolog"}, set_name{"notify", 'b'}, set_name{"nounset", 'u'},
	set_name{"onecmd", 't', true}, set_name{"physical", 'P'}, set_name{"pipefail"},
	set_name{"posix", '\0', false, shopt::kPosix}, set_name{"privileged", 'p'}, set_name{"verbose", 'v'},
	set_name{"vi"}, set_name{"xtrace", 'x'},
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
		return state.history_recorded() || (state.interactive() && state.runs_command_string());
	if (one.name == "monitor")
		return state.opts().monitor || state.forms_process_groups();
	if (one.bit != 0)
		return (state.opts().shopts & one.bit) != 0;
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
		return d.name == "login_shell" && state.login_shell();
	return state.shopt_on(row);
}

} // namespace

option_change set_bash_option(shell_state& state, std::string_view name, bool enable) {
	const set_name* const one = find_set_name(name);
	if (one == nullptr)
		return option_change::unknown;
	if (one->lacking)
		return enable == set_name_on(state, *one) ? option_change::applied : option_change::refused;
	if (one->bit != 0) {
		state.set_shopt_bit(one->bit, enable);
		// Posix mode: special builtins come before functions, their errors end
		// a script and an assignment before one stays; a script has aliases.
		if (one->bit == shopt::kPosix) {
			(void)change_option_word(state, "posixbuiltins", enable);
			(void)change_option_word(state, "aliases", enable || state.interactive());
			if (enable)
				(void)state.set("POSIXLY_CORRECT", "y");
			else
				(void)state.unset("POSIXLY_CORRECT");
		}
		return option_change::applied;
	}
	if (one->name == "history") {
		state.record_history(enable);
		return option_change::applied;
	}
	if (one->name == "monitor") {
		state.mutable_opts().monitor = enable;
		state.set_job_control(enable);
		return option_change::applied;
	}
	return change_option_word(state, spelling(*one), enable);
}

std::string_view bash_option_name(char letter) noexcept {
	for (const set_name& one : kSetNames)
		if (one.letter == letter && letter != '\0')
			return one.name;
	return {};
}

std::string_view bash_option_name_at(size_t row) noexcept {
	return row < kSetNames.size() ? kSetNames[row].name : std::string_view{};
}

bool is_bash_option_name(std::string_view name) noexcept {
	return find_set_name(name) != nullptr;
}

bool is_bash_option_on(const shell_state& state, std::string_view name) {
	const set_name* const one = find_set_name(name);
	return one != nullptr && set_name_on(state, *one);
}

void join_bash_flags(const shell_state& state, lesh::tl::string& out) {
	for (const char letter : std::string_view{"abefhikmnptuvxBCEHPT"})
		if (letter == 'i' ? state.interactive()
		                  : set_name_on(state, *find_set_name(bash_option_name(letter))))
			out.push_back(letter);
	if (state.runs_command_string())
		out.push_back('c');
	else if (state.reads_commands_from_stdin())
		out.push_back('s');
}

uint32_t bash_set_options(const shell_state& state) noexcept {
	static_assert(kSetNames.size() <= 32);
	uint32_t on = 0;
	for (size_t i = 0; i < kSetNames.size(); ++i)
		on |= set_name_on(state, kSetNames[i]) ? 1u << i : 0u;
	return on;
}

void restore_bash_set_options(shell_state& state, uint32_t on) {
	const uint32_t changed = on ^ bash_set_options(state);
	for (size_t i = 0; i < kSetNames.size(); ++i)
		if ((changed >> i & 1u) != 0)
			(void)set_bash_option(state, kSetNames[i].name, (on >> i & 1u) != 0);
}

void take_bash_option_list(shell_state& state, bool set_names, std::string_view list) {
	while (!list.empty()) {
		const size_t colon = list.find(':');
		const std::string_view name = list.substr(0, colon);
		list.remove_prefix(colon == std::string_view::npos ? list.size() : colon + 1);
		if (set_names) {
			if (set_bash_option(state, name, true) == option_change::unknown)
				report("%.*s: invalid option name", static_cast<int>(name.size()), name.data());
		} else if (const int row = shopt::row(name); row >= 0) {
			(void)change_shopt(state, static_cast<size_t>(row), true);
		}
	}
}

option_change change_shopt(shell_state& state, size_t row, bool on) {
	const shopt::descriptor& d = shopt::kTable[row];
	// bash answers 0 and changes nothing.
	if (d.what == shopt::kind::state)
		return option_change::applied;
	if (d.what == shopt::kind::fixed)
		return on == d.on_by_default ? option_change::applied : option_change::refused;
	state.set_shopt(row, on);
	// `set -E` and `set -T` come and go with it.
	if (d.name == "extdebug") {
		state.set_shopt_bit(shopt::kErrTrace, on);
		state.set_shopt_bit(shopt::kFuncTrace, on);
	}
	return option_change::applied;
}

void list_shopt(const shell_state& state, output_sink& out, bool reusable) {
	for (size_t row = 0; row < shopt::kTable.size(); ++row)
		put_line(out, shopt::kTable[row].name, shopt_value(state, row), kShoptWidth, reusable, false);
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
		if (change_shopt(state, static_cast<size_t>(row), set) == option_change::refused) {
			report("shopt: %s: not supported", *word);
			status = 1;
		}
	}
	return {status};
}

} // namespace lesh::runtime
