// zsh's user math functions (#444): `functions -M`, the table behind it, and
// what the evaluator asks of it. The call itself is the executor's
// (run_math_function) and the reading of `name(args)` the evaluator's.

#include "runtime/builtins.h"
#include "runtime/diagnostic.h"
#include "runtime/output_sink.h"
#include "runtime/pattern.h"
#include "runtime/shell_state.h"
#include "runtime/zsh_tables.h"
#include "substrate/char_utils.h"

#include <algorithm>
#include <charconv>
#include <cstdarg>
#include <cstdio>
#include <string_view>

namespace lesh::runtime {

// --- the table ----------------------------------------------------------------

const math_function* shell_state::find_math_function(std::string_view name) const noexcept {
	if (_zsh_tables == nullptr)
		return nullptr;
	for (const math_function& f : _zsh_tables->math)
		if (f.name.view() == name)
			return &f;
	return find_module_math(name);
}

void shell_state::define_math_function(math_function f) {
	auto& all = writable_zsh_tables().math;
	tl::erase_if(all, [&](const math_function& old) { return old.name.view() == f.name.view(); });
	(void)all.insert(all.begin(), std::move(f));
	refresh_recorded_mode();
}

void shell_state::remove_math_functions(std::string_view name, bool pattern) {
	const auto named = [&](const math_function& f) {
		return pattern ? pattern_match(name, f.name.view()) : f.name.view() == name;
	};
	if (_zsh_tables == nullptr ||
	    std::none_of(_zsh_tables->math.begin(), _zsh_tables->math.end(), named))
		return;
	tl::erase_if(writable_zsh_tables().math, named);
	refresh_recorded_mode();
}

math_call_end shell_state::call_math_function(const math_function& f,
                                              std::span<const tl::small_string> args) {
	if (f.native != 0)
		return call_module_math(f, args);
	return _hook_runner != nullptr ? _hook_runner->run_math_function(f, args)
	                               : math_call_end::no_shell_function;
}

// --- functions -M ---------------------------------------------------------------

namespace {

__attribute__((format(printf, 1, 2))) int refuse(const char* fmt, ...) {
	std::va_list args;
	va_start(args, fmt);
	write_zsh_prefix(stderr, "functions");
	std::vfprintf(stderr, fmt, args);
	va_end(args);
	std::fputc('\n', stderr);
	return 1;
}

bool parse_whole_number(const char* text, int& out) noexcept {
	const std::string_view all{text};
	const auto r = std::from_chars(all.data(), all.data() + all.size(), out);
	return r.ec == std::errc{} && r.ptr == all.data() + all.size();
}

bool is_math_name(std::string_view name) noexcept {
	if (name.empty() || (name[0] >= '0' && name[0] <= '9'))
		return false;
	for (const char c : name)
		if (!string_utils::is_valid_var_name_non_first_char(static_cast<unsigned char>(c)))
			return false;
	return true;
}

// The line that defines it, with the counts zsh's listmathfunc writes: the
// maximum only when it is not what the minimum alone would give.
void put_math(output_sink& out, const math_function& f) {
	out.put(f.string ? "functions -Ms " : "functions -M ");
	out.put(f.name.view());
	const bool named = !f.shell_function.empty();
	const bool maximum = named || f.max != (f.min != 0 ? f.min : -1);
	char counts[32];
	if (maximum)
		std::snprintf(counts, sizeof counts, " %d %d", f.min, f.max);
	else if (f.min != 0)
		std::snprintf(counts, sizeof counts, " %d", f.min);
	else
		counts[0] = '\0';
	out.put(counts);
	if (named) {
		out.put(' ');
		out.put(f.shell_function.view());
	}
	out.put('\n');
}

} // namespace

int math_functions(shell_state& state, char** operands, bool remove, bool string, bool match) {
	if (match || *operands == nullptr) {
		if (remove) {
			for (; *operands != nullptr; ++operands)
				state.remove_math_functions(*operands, true);
			return 0;
		}
		output_sink out{state.captured_output()};
		if (const zsh_tables* const tables = state.zsh_tables_or_null())
			for (const math_function& f : tables->math) {
				bool shown = *operands == nullptr;
				for (char** at = operands; *at != nullptr && !shown; ++at)
					shown = pattern_match(*at, f.name.view());
				if (shown)
					put_math(out, f);
			}
		return 0;
	}
	if (remove) {
		for (; *operands != nullptr; ++operands)
			state.remove_math_functions(*operands, false);
		return 0;
	}
	math_function f;
	f.name.assign(std::string_view{operands[0]});
	f.string = string;
	if (!is_math_name(f.name.view()))
		return refuse("-M %s: bad math function name", operands[0]);
	if (string)
		f.min = f.max = 1;
	if (const char* const min = operands[1]; min != nullptr) {
		if (!parse_whole_number(min, f.min) || f.min < 0)
			return refuse("-M: invalid min number of arguments: %s", min);
		if (string && f.min != 1)
			return refuse("-Ms: must take a single string argument");
		f.max = f.min;
		if (const char* const max = operands[2]; max != nullptr) {
			if (!parse_whole_number(max, f.max) || f.max < -1 || (f.max != -1 && f.max < f.min))
				return refuse("-M: invalid max number of arguments: %s", max);
			if (string && f.max != 1)
				return refuse("-Ms: must take a single string argument");
			if (operands[3] != nullptr) {
				if (operands[4] != nullptr)
					return refuse("-M: too many arguments");
				f.shell_function.assign(std::string_view{operands[3]});
			}
		}
	}
	state.define_math_function(std::move(f));
	return 0;
}

} // namespace lesh::runtime
