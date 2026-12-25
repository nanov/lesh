// zsh's `zstyle` (#372): values under a style's name and a pattern, looked up
// with a context the pattern has to match.
//
// THE STORE is a list per style, the most specific pattern first, so a lookup
// stops at the first match. It is behind shell_state's zsh_tables: nothing is
// allocated until a style is set, and a layer puts it back whole.

#include "runtime/builtins.h"
#include "runtime/diagnostic.h"
#include "runtime/output_sink.h"
#include "runtime/pattern.h"
#include "runtime/shell_state.h"
#include "runtime/zpattern.h"
#include "runtime/zsh_tables.h"

#include <algorithm>
#include <cstdint>
#include <string_view>

namespace lesh::runtime {

namespace {

constexpr std::string_view kWho{"zstyle"};

[[nodiscard]] uint8_t dialect_of(const shell_state& state) noexcept {
	return static_cast<uint8_t>(zsh_opt::pattern_dialect(state.opts().flags) | pattern_numeric);
}

[[nodiscard]] bool matches(const shell_state& state, std::string_view pattern,
                           std::string_view text) noexcept {
	return pattern_match(pattern, text, false, dialect_of(state));
}

// zsh's bad pattern: a group or a bracket that never closes, or what the
// extended reading refuses.
[[nodiscard]] bool well_formed(const shell_state& state, std::string_view pattern) noexcept {
	int groups = 0;
	for (std::size_t i = 0; i < pattern.size(); ++i) {
		switch (pattern[i]) {
			case '\\': ++i; break;
			case '(': ++groups; break;
			case ')':
				if (--groups < 0)
					return false;
				break;
			case '[': {
				std::size_t end = i + 1;
				if (end < pattern.size() && (pattern[end] == '!' || pattern[end] == '^'))
					++end;
				end = pattern.find(']', end + 1);
				if (end == std::string_view::npos)
					return false;
				i = end;
				break;
			}
			default: break;
		}
	}
	const uint8_t dialect = dialect_of(state);
	return groups == 0 &&
	       (!needs_extended(pattern, dialect) || extended_cached(pattern, dialect) != nullptr);
}

// How specific a pattern is, as zsh counts it: the components between colons
// first, then 2 for each that is plain text, 1 for a pattern, 0 for `*` alone.
[[nodiscard]] uint64_t weight_of(std::string_view pattern) noexcept {
	uint32_t parts = 0;
	uint32_t score = 0;
	uint32_t part = 2;
	bool first = true;
	for (std::size_t i = 0; i < pattern.size(); ++i) {
		const char c = pattern[i];
		if (first && c == '*' && (i + 1 == pattern.size() || pattern[i + 1] == ':')) {
			part = 0;
			continue;
		}
		first = false;
		if (std::string_view{"(|*[<?#^"}.find(c) != std::string_view::npos)
			part = 1;
		if (c == ':') {
			first = true;
			++parts;
			score += part;
			part = 2;
		}
	}
	return uint64_t{parts} << 32 | (score + part);
}

[[nodiscard]] const zsh_style* find_style(const shell_state& state, std::string_view name) noexcept {
	const zsh_tables* const tables = state.zsh_tables_or_null();
	if (tables == nullptr)
		return nullptr;
	const auto& all = tables->styles;
	const zsh_style* const at = std::lower_bound(
		all.begin(), all.end(), name,
		[](const zsh_style& s, std::string_view n) { return s.name.view() < n; });
	return at != all.end() && at->name.view() == name ? at : nullptr;
}

void set_style(shell_state& state, std::string_view pattern, std::string_view name, bool eval,
               char** values) {
	auto& all = state.writable_zsh_tables().styles;
	zsh_style* at = std::lower_bound(
		all.begin(), all.end(), name,
		[](const zsh_style& s, std::string_view n) { return s.name.view() < n; });
	if (at == all.end() || at->name.view() != name) {
		zsh_style made;
		made.name = name;
		at = all.insert(at, std::move(made));
	}
	auto& rows = at->patterns;
	style_values* row = std::find_if(rows.begin(), rows.end(), [&](const style_values& one) {
		return one.pattern.view() == pattern;
	});
	if (row == rows.end()) {
		const uint64_t weight = weight_of(pattern);
		row = std::find_if(rows.begin(), rows.end(),
		                   [&](const style_values& one) { return one.weight < weight; });
		style_values made;
		made.pattern = pattern;
		made.weight = weight;
		row = rows.insert(row, std::move(made));
	}
	row->eval = eval;
	row->values.clear();
	for (; *values != nullptr; ++values)
		row->values.emplace_back(std::string_view{*values});
}

void list_styles(shell_state& state, bool as_commands, const char* pattern, const char* style) {
	const zsh_tables* const tables = state.zsh_tables_or_null();
	if (tables == nullptr)
		return;
	output_sink out{state.captured_output()};
	for (const zsh_style& s : tables->styles) {
		if (style != nullptr && s.name.view() != style)
			continue;
		if (!as_commands) {
			out.put(s.name.view());
			out.put('\n');
		}
		for (const style_values& row : s.patterns) {
			if (pattern != nullptr && !matches(state, pattern, row.pattern.view()))
				continue;
			if (as_commands) {
				out.put(row.eval ? "zstyle -e " : "zstyle ");
				put_zsh_quoted(out, row.pattern.view());
				out.put(' ');
				put_zsh_quoted(out, s.name.view());
			} else {
				out.put(row.eval ? "(eval)  " : "        ");
				out.put(row.pattern.view());
			}
			for (const tl::small_string& value : row.values) {
				out.put(' ');
				put_zsh_quoted(out, value.view());
			}
			out.put('\n');
		}
	}
}

void delete_styles(shell_state& state, char** at) {
	if (state.zsh_tables_or_null() == nullptr)
		return;
	auto& all = state.writable_zsh_tables().styles;
	if (*at == nullptr) {
		all.clear();
		return;
	}
	const std::string_view pattern{*at++};
	const auto from = [&](zsh_style& s) {
		tl::erase_if(s.patterns,
		             [&](const style_values& row) { return row.pattern.view() == pattern; });
	};
	for (zsh_style& s : all) {
		bool named = *at == nullptr;
		for (char** name = at; *name != nullptr && !named; ++name)
			named = s.name.view() == *name;
		if (named)
			from(s);
	}
	tl::erase_if(all, [](const zsh_style& s) { return s.patterns.empty(); });
}

[[nodiscard]] bool is_true(std::string_view value) noexcept {
	return value == "true" || value == "yes" || value == "on" || value == "1";
}

struct answer {
	bool set = false;
	bool leaving = false;  // an `-e` style's code ended the shell
	tl::vector<tl::small_string> values;
};

// `name`'s values for `context`. An `-e` style's code runs here, in the shell,
// and what it leaves in `reply` are the values.
answer look_up(shell_state& state, std::string_view context, std::string_view name) {
	const zsh_style* const style = find_style(state, name);
	if (style == nullptr)
		return {};
	for (const style_values& row : style->patterns) {
		if (!matches(state, row.pattern.view(), context))
			continue;
		if (!row.eval)
			return {true, false, row.values};
		// A copy: the code may set styles.
		tl::string code;
		for (const tl::small_string& value : row.values) {
			if (!code.empty())
				code.push_back(' ');
			code.append(value.view());
		}
		answer found;
		(void)state.unset("reply");
		if (!state.run_in_builtin(code.view()))
			return {false, true, {}};
		if (parameter_value reply; state.lookup_value("reply", reply)) {
			found.set = true;
			if (reply.is_array)
				for (uint32_t i = 0; i < reply.elements.count; ++i)
					found.values.emplace_back(reply.elements[i]);
			else
				found.values.emplace_back(reply.scalar);
		}
		(void)state.unset("reply");
		return found;
	}
	return {};
}

builtin_result retrieve(shell_state& state, const char* into, const char* pattern, const char* name) {
	tl::vector<tl::small_string> found;
	bool any = pattern == nullptr || name == nullptr;
	if (const zsh_tables* const tables = state.zsh_tables_or_null())
		for (const zsh_style& s : tables->styles) {
			if (name != nullptr && s.name.view() != name)
				continue;
			for (const style_values& row : s.patterns) {
				if (pattern == nullptr) {
					if (std::none_of(found.begin(), found.end(), [&](const tl::small_string& one) {
						    return one.view() == row.pattern.view();
					    }))
						found.push_back(row.pattern);
				} else if (row.pattern.view() == pattern) {
					any = true;
					if (name == nullptr)
						found.push_back(s.name);
					else
						found = row.values;
				}
			}
		}
	return give_array(state, into, found, any ? 0 : 1);
}

builtin_result usage(const char* why) {
	report_zsh(kWho, "%s arguments", why);
	return {1};
}

} // namespace

const style_values* style_row(const shell_state& state, std::string_view context,
                              std::string_view name) noexcept {
	if (const zsh_style* const style = find_style(state, name))
		for (const style_values& row : style->patterns)
			if (matches(state, row.pattern.view(), context))
				return &row;
	return nullptr;
}

builtin_result builtin_zstyle(shell_state& state, char** argv) {
	char** at = argv + 1;
	char letter = 0;
	if (*at != nullptr && (*at)[0] == '-') {
		const std::string_view word{*at++};
		if (word.size() > 2) {
			report_zsh(kWho, "invalid argument: %s", word.data());
			return {1};
		}
		letter = word.size() == 2 ? word[1] : '-';
	}
	size_t count = 0;
	while (at[count] != nullptr)
		++count;
	const bool adds = letter == 0 || letter == '-' || letter == 'e';
	if (adds && count == 0 && letter == 0) {
		list_styles(state, false, nullptr, nullptr);
		return {0};
	}

	struct shape {
		char letter;
		size_t low;
		size_t high;
	};
	static constexpr shape kShapes[] = {
		{0, 2, SIZE_MAX}, {'-', 2, SIZE_MAX}, {'e', 2, SIZE_MAX}, {'L', 0, 2}, {'d', 0, SIZE_MAX},
		{'s', 3, 4}, {'b', 3, 3}, {'a', 3, 3}, {'t', 2, SIZE_MAX}, {'T', 2, SIZE_MAX}, {'m', 3, 3},
		{'g', 1, 3},
	};
	const shape* const form =
		std::find_if(std::begin(kShapes), std::end(kShapes),
	                 [&](const shape& s) { return s.letter == letter; });
	if (form == std::end(kShapes)) {
		report_zsh(kWho, "invalid option: -%c", letter);
		return {1};
	}
	if (count < form->low)
		return usage("not enough");
	if (count > form->high)
		return usage("too many");

	if (adds) {
		if (!well_formed(state, at[0])) {
			report_zsh(kWho, "invalid pattern: %s", at[0]);
			return {1};
		}
		state.note_module_used('b', kWho);
		set_style(state, at[0], at[1], letter == 'e', at + 2);
		return {0};
	}
	switch (letter) {
		case 'L':
			list_styles(state, true, at[0], count > 1 ? at[1] : nullptr);
			return {0};
		case 'd': delete_styles(state, at); return {0};
		case 'g': return retrieve(state, at[0], count > 1 ? at[1] : nullptr, count > 2 ? at[2] : nullptr);
		default: break;
	}

	const answer found = look_up(state, at[0], at[1]);
	if (found.leaving)
		return {state.last_status()};
	const auto& values = found.values;
	switch (letter) {
		case 's': {
			tl::string joined;
			for (const tl::small_string& value : values) {
				if (&value != values.begin())
					joined.append(count > 3 ? std::string_view{at[3]} : std::string_view{" "});
				joined.append(value.view());
			}
			return give_scalar(state, at[2], joined.view(), values.empty() ? 1 : 0);
		}
		case 'b': {
			const bool yes = values.size() == 1 && is_true(values[0].view());
			return give_scalar(state, at[2], yes ? "yes" : "no", yes ? 0 : 1);
		}
		case 'a': return give_array(state, at[2], values, found.set ? 0 : 1);
		case 'm':
			for (const tl::small_string& value : values)
				if (matches(state, at[2], value.view()))
					return {0};
			return {1};
		default: break;
	}
	// -t and -T: whether the style is on, or has one of the strings.
	if (!found.set || (letter == 'T' && values.empty()))
		return {letter == 't' ? 2 : 0};
	if (at[2] == nullptr)
		return {!values.empty() && is_true(values[0].view()) ? 0 : 1};
	for (char** want = at + 2; *want != nullptr; ++want)
		for (const tl::small_string& value : values)
			if (value.view() == *want)
				return {0};
	return {1};
}

} // namespace lesh::runtime
