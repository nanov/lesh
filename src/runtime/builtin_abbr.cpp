// `abbr` (#383), fish 4.9's: the abbreviations by hand and in a startup file. In the
// lesh preset alone, and a function of that name goes before it (zsh-abbr's).
//
// `--regex` and `--function` are not there yet (#549) and say so.
//
// WHERE IT DIFFERS FROM FISH: a wrong use says one line, in lesh's words, with fish's
// status. `-U` is not known; `-g` is taken and means nothing, as in fish.

#include "runtime/abbreviations.h"
#include "runtime/builtins.h"
#include "runtime/diagnostic.h"
#include "runtime/output_sink.h"
#include "runtime/shell_state.h"

#include <string_view>

namespace lesh::runtime {

namespace {

constexpr builtin_result kWrongUse{2};

enum class verb : unsigned char { none, add, erase, list, query, rename, show };
constexpr const char* kVerbs[] = {"", "--add", "--erase", "--list", "--query", "--rename", "--show"};

struct abbr_words {
	verb what = verb::none;
	const char* position = nullptr;
	abbreviation row;
	char** rest = nullptr;
};

[[nodiscard]] verb verb_of(std::string_view name) noexcept {
	for (std::size_t i = 1; i < std::size(kVerbs); ++i)
		if (std::string_view{kVerbs[i]}.substr(2) == name)
			return static_cast<verb>(i);
	return verb::none;
}

[[nodiscard]] bool take_verb(abbr_words& into, verb what) {
	if (into.what != verb::none && into.what != what) {
		report("abbr: %s and %s cannot go together", kVerbs[static_cast<int>(into.what)],
		       kVerbs[static_cast<int>(what)]);
		return false;
	}
	into.what = what;
	return true;
}

// OPTIONS MAY COME BEHIND THE NAME, `abbr -a L --position anywhere "| less"`, and none
// behind the text: `abbr -a ll ls -la` needs no quotes. The name is moved in front of
// what is left, which is why `rest` can be one list. False when it was reported.
[[nodiscard]] bool read_words(char** argv, abbr_words& into) {
	char* name = nullptr;
	char** at = argv + 1;
	bool options = true;
	for (; *at != nullptr; ++at) {
		std::string_view word{*at};
		if (!options || word.size() < 2 || word[0] != '-') {
			if (name != nullptr)
				break;
			name = *at;
			continue;
		}
		if (word == "--") {
			options = false;
			continue;
		}
		std::string_view long_name;
		const char* value = nullptr;
		if (word[1] == '-') {
			long_name = word.substr(2);
			if (const std::size_t equals = long_name.find('='); equals != std::string_view::npos) {
				value = long_name.data() + equals + 1;
				long_name = long_name.substr(0, equals);
			}
		}
		const auto letter_or = [&](char letter, std::string_view name_of) {
			return long_name.empty() ? word[1] == letter : long_name == name_of;
		};
		// The options with an argument, which may be the rest of the word or the next.
		const bool command = letter_or('c', "command");
		const bool position = letter_or('p', "position");
		if (command || position) {
			if (value == nullptr && long_name.empty() && word.size() > 2)
				value = *at + 2;
			if (value == nullptr && (value = *++at) == nullptr) {
				report("abbr: %s wants an argument", command ? "--command" : "--position");
				return false;
			}
			if (command)
				into.row.commands.emplace_back(value);
			else
				into.position = value;
			continue;
		}
		if (letter_or('r', "regex") || letter_or('f', "function")) {
			report("abbr: %s is not there yet", letter_or('r', "regex") ? "--regex" : "--function");
			return false;
		}
		if (long_name == "set-cursor") {
			into.row.marker.assign(value != nullptr ? value : "%");
			if (into.row.marker.empty()) {
				report("abbr: --set-cursor=MARKER wants a marker");
				return false;
			}
			continue;
		}
		if (!long_name.empty()) {
			const verb what = value == nullptr ? verb_of(long_name) : verb::none;
			if (what == verb::none && long_name != "global") {
				report("abbr: unknown option %s", *at);
				return false;
			}
			if (what != verb::none && !take_verb(into, what))
				return false;
			continue;
		}
		for (const char letter : word.substr(1)) {
			const verb what = letter == 'a'   ? verb::add
			                  : letter == 'e' ? verb::erase
			                  : letter == 'l' ? verb::list
			                  : letter == 'q' ? verb::query
			                  : letter == 's' ? verb::show
			                                  : verb::none;
			if (what == verb::none && letter != 'g') {
				report("abbr: unknown option -%c", letter);
				return false;
			}
			if (what != verb::none && !take_verb(into, what))
				return false;
		}
	}
	into.rest = at;
	if (name != nullptr)
		*--into.rest = name;
	return true;
}

// As it is read back.
void show(output_sink& out, const abbreviation& one) {
	out.put("abbr -a");
	if (one.anywhere)
		out.put(" --position anywhere");
	for (const tl::small_string& command : one.commands) {
		out.put(" --command ");
		put_zsh_quoted(out, command);
	}
	if (!one.marker.empty()) {
		out.put(" --set-cursor=");
		put_zsh_quoted(out, one.marker);
	}
	out.put(" -- ");
	put_zsh_quoted(out, one.name);
	out.put(' ');
	put_zsh_quoted(out, one.text);
	out.put('\n');
}

builtin_result add(shell_state& state, abbr_words& words) {
	char** const rest = words.rest;
	if (rest[0] == nullptr || rest[1] == nullptr) {
		report("abbr: --add wants a name and a text");
		return kWrongUse;
	}
	if (const char* const why = bad_abbreviation_name(rest[0]); why != nullptr) {
		report("abbr: %s: %s", rest[0], why);
		return kWrongUse;
	}
	abbreviation& row = words.row;
	const std::string_view position{words.position != nullptr ? words.position : ""};
	if (words.position != nullptr && position != "command" && position != "anywhere") {
		report("abbr: --position is command or anywhere, not %s", words.position);
		return kWrongUse;
	}
	if (position == "command" && !row.commands.empty()) {
		report("abbr: --command and --position command cannot go together");
		return kWrongUse;
	}
	row.anywhere = position == "anywhere" || !row.commands.empty();
	row.name.assign(rest[0]);
	for (char** word = rest + 1; *word != nullptr; ++word) {
		if (word != rest + 1)
			row.text.push_back(' ');
		row.text.append(*word);
	}
	state.change_abbreviations().add(std::move(row));
	state.abbreviations_changed();
	return {0};
}

builtin_result rename(shell_state& state, const abbr_words& words) {
	char** const rest = words.rest;
	if (rest[0] == nullptr || rest[1] == nullptr || rest[2] != nullptr) {
		report("abbr: --rename wants the old name and the new one");
		return kWrongUse;
	}
	if (const char* const why = bad_abbreviation_name(rest[1]); why != nullptr) {
		report("abbr: %s: %s", rest[1], why);
		return kWrongUse;
	}
	const std::span<const tl::small_string> commands{words.row.commands.data(), words.row.commands.size()};
	const bool any = state.abbreviations() != nullptr;
	abbreviation* const row = any ? state.change_abbreviations().find(rest[0], commands) : nullptr;
	if (row == nullptr) {
		report("abbr: %s: no such abbreviation", rest[0]);
		return {1};
	}
	if (state.change_abbreviations().find(rest[1], commands) != nullptr) {
		report("abbr: %s: there is one of that name", rest[1]);
		return kWrongUse;
	}
	row->name.assign(rest[1]);
	return {0};
}

} // namespace

builtin_result builtin_abbr(shell_state& state, char** argv) {
	abbr_words words;
	if (!read_words(argv, words))
		return kWrongUse;
	if (words.what == verb::none)
		words.what = words.rest[0] != nullptr ? verb::add : verb::show;
	if (words.what != verb::add && (words.position != nullptr || !words.row.marker.empty())) {
		report("abbr: %s goes with --add", words.position != nullptr ? "--position" : "--set-cursor");
		return kWrongUse;
	}
	const abbreviation_table* const table = state.abbreviations();
	const std::span<const abbreviation> rows =
		table != nullptr ? table->rows() : std::span<const abbreviation>{};
	listing_sink out{state.captured_output()};
	switch (words.what) {
	case verb::add:
		return add(state, words);
	case verb::rename:
		return rename(state, words);
	case verb::list:
		if (words.rest[0] != nullptr) {
			report("abbr: --list takes no name");
			return kWrongUse;
		}
		for (std::size_t i = 0; i < rows.size(); ++i) {
			if (std::ranges::any_of(rows.first(i), [&](const abbreviation& one) { return one.name == rows[i].name; }))
				continue;
			out.put(rows[i].name);
			out.put('\n');
		}
		return {0};
	case verb::query:
		for (char** name = words.rest; *name != nullptr; ++name)
			if (table != nullptr && table->has(*name))
				return {0};
		return {1};
	case verb::erase: {
		if (words.rest[0] == nullptr)
			return {1};
		bool all = true;
		for (char** name = words.rest; *name != nullptr; ++name)
			all = state.abbreviations() != nullptr &&
			      state.change_abbreviations().erase(
					  *name, {words.row.commands.data(), words.row.commands.size()}) &&
			      all;
		state.abbreviations_changed();
		return {all ? 0 : 4};
	}
	default:
		for (const abbreviation& one : rows)
			show(out, one);
		return {0};
	}
}

} // namespace lesh::runtime
