#include "lua/check.h"
#include "leshtl/decimal.h"
#include "leshtl/small_string.h"

#include <string_view>

namespace lesh::lua {

tl::small_string check_counts::summary() const {
	struct row {
		std::size_t count;
		std::string_view one;
		std::string_view many;
	};
	const row rows[] = {
		{options, "option", "options"},
		{variables, "variable", "variables"},
		{env, "env", "env"},
		{theme, "theme slot", "theme slots"},
		{aliases, "alias", "aliases"},
		{abbreviations, "abbreviation", "abbreviations"},
		{packs, "plugin", "plugins"},
		{keymaps, "keymap", "keymaps"},
		{keys, "key", "keys"},
		{actions, "action", "actions"},
		{hooks, "hook", "hooks"},
		{builtins, "builtin", "builtins"},
		{modules, "prompt module", "prompt modules"},
		{prompts, "prompt", "prompts"},
		{reactors, "reactor", "reactors"},
		{lazy, "lazy module", "lazy modules"},
		{timers, "timer (not started)", "timers (not started)"},
		{jobs, "job (not started)", "jobs (not started)"},
		{commands, "lesh.cmd (not run)", "lesh.cmd (not run)"},
		{sources, "lesh.source (not run)", "lesh.source (not run)"},
		{programs, "lesh.run (not run)", "lesh.run (not run)"},
	};
	tl::small_string out;
	for (const row& r : rows) {
		if (r.count == 0)
			continue;
		if (!out.empty())
			out += ", ";
		out += tl::decimal{r.count};
		out += ' ';
		out += r.count == 1 ? r.one : r.many;
	}
	return out.empty() ? tl::small_string{"nothing"} : out;
}

} // namespace lesh::lua
