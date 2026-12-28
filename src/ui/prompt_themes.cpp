#include "ui/prompt_themes.h"

#include "leshper/keymap.h"
#include "leshper/registry.h"
#include "leshper/state.h"
#include "leshtl/arena.h"
#include "lua/check.h"
#include "lua/runtime.h"
#include "lua/themes.h"
#include "runtime/builtins.h"
#include "runtime/executor.h"
#include "runtime/shell_state.h"
#include "ui/lua_prompt_verbs.h"
#include "ui/prompt/themes.h"
#include "ui/prompt_facts.h"
#include "substrate/measure.h"
#include "ui/virtual_clock.h"

#include <algorithm>
#include <charconv>
#include <sys/stat.h>

namespace lesh::ui {

namespace {

// One render with the shell's facts as they are now.
void draw(const runtime::shell_state& live, prompt::engine& engine, tl::small_string& out) {
	prompt_facts facts;
	facts.pwd = live.logical_working_directory().view();
	std::string_view home;
	if (live.lookup("HOME", home))
		facts.home.assign(home);
	facts.status = live.last_status();
	facts.tick = tick_now();
	fill_wall_clock(facts, engine.needs());
	fill_host(facts, engine.needs());
	facts.getvar = [](const void* shell, std::string_view variable, std::string_view& value) {
		return static_cast<const runtime::shell_state*>(shell)->lookup(variable, value);
	};
	facts.getvar_ctx = &live;
	engine.render_full(facts.view());
	const std::string_view left = engine.output(prompt::surface_id::left);
	const std::string_view right = engine.right(prompt::surface_id::left);
	out += left;
	// The right side where a prompt has it, one column short of the edge.
	if (!right.empty()) {
		std::string_view columns;
		std::size_t edge = 80;
		if (live.lookup("COLUMNS", columns)) {
			std::size_t said = 0;
			if (std::from_chars(columns.data(), columns.data() + columns.size(), said).ec == std::errc{} && said != 0)
				edge = said;
		}
		const std::string_view last = left.substr(left.rfind('\n') + 1);
		const std::size_t taken = static_cast<std::size_t>(grapheme::display_width(last) + grapheme::display_width(right)) + 1;
		if (taken < edge) {
			out.append(edge - taken, ' ');
			out += right;
		}
	}
	out += '\n';
}

// A user's theme, run, set on `engine` and drawn in a Lua state of its own: the
// theme's modules live as long as that state.
bool draw_own_theme(const runtime::shell_state& live, const lua::locations& where,
                    prompt::engine& engine, std::string_view name, tl::small_string& out,
                    tl::small_string& error) {
	tl::buffer_pool pool{1024 * 64};
	runtime::shell_state shell;
	shell.mutable_opts() = live.opts();
	shell.signals().set_table_only(true);
	shell.set_interactive(true);
	runtime::tree_walking_executor executor{pool, shell};
	leshper::state editor;
	leshper::registry& actions = leshper::context_of(editor).actions();
	actions.host_prompt = &engine;

	// A check's rules: what reaches outside the process is counted and not done, and
	// no bytecode is written.
	lua::check_counts counts;
	lua::runtime lua{shell, executor, lua::locations{where.config, tl::small_string{}}};
	lua.set_reporting(false);
	lua.set_check(&counts);
	lua.attach_editor(&actions, nullptr);
	lua.attach_prompt(&kLuaPromptVerbs);

	tl::small_string code{"lesh.prompt.preset(\""};
	for (const char c : name) {
		if (c == '"' || c == '\\')
			code += '\\';
		code += c;
	}
	code += "\")";
	bool ok = lua.run_string(code, "leshper prompt");
	// A module of the user's own is made in init.lua, or by what that loads.
	if (!ok && std::string_view{lua.last_error()}.find("unknown module '") != std::string_view::npos) {
		(void)lua.run_file(where.init_file(), "init.lua");
		ok = lua.run_string(code, "leshper prompt");
	}
	if (!ok) {
		constexpr std::string_view says = "lesh.prompt.preset: ";
		const std::string_view why{lua.last_error()};
		const std::size_t at = why.find(says);
		error = at == std::string_view::npos ? why : why.substr(at + says.size());
		return false;
	}
	draw(live, engine, out);
	return true;
}

} // namespace

void list_prompt_themes(const runtime::shell_state& live, std::string_view config,
                        tl::small_string& out) {
	tl::small_string chosen;
	bool chosen_own = false;
	const runtime::prompt_console* const console = live.prompts();
	const bool known = console != nullptr && console->theme(chosen, chosen_own);

	tl::vector<tl::small_string> own;
	lua::own_themes(config, own);
	const auto mine = [&](std::string_view name) {
		return std::ranges::any_of(own, [&](const tl::small_string& one) { return one == name; });
	};
	std::size_t width = 0;
	for (const prompt::shipped_theme& one : prompt::kShippedThemes)
		width = std::max(width, std::string_view{one.name}.size());
	for (const tl::small_string& one : own)
		width = std::max(width, one.size());

	const auto line = [&](std::string_view name, bool is_own) {
		out += known && chosen_own == is_own && chosen == name ? "* " : "  ";
		out += name;
		out.append(width - name.size() + 2, ' ');
	};
	for (const prompt::shipped_theme& one : prompt::kShippedThemes) {
		line(one.name, false);
		out += one.about;
		if (mine(one.name))
			out += " (your file of this name wins)";
		out += '\n';
	}
	std::string_view home;
	if (!live.lookup("HOME", home) || home.empty())
		home = {};
	for (const tl::small_string& one : own) {
		line(one, true);
		const tl::small_string path = lua::theme_path(config, one);
		const std::string_view whole{path};
		if (!home.empty() && whole.starts_with(home) && whole.substr(home.size()).starts_with('/'))
			out.append("~").append(whole.substr(home.size()));
		else
			out += whole;
		out += '\n';
	}
}

bool show_prompt_theme(const runtime::shell_state& live, const lua::locations& where,
                       void (*install)(prompt::engine&), std::string_view name,
                       tl::small_string& out, tl::small_string& error) {
	prompt::engine engine;
	if (install != nullptr)
		install(engine);
	const auto* const shipped = std::ranges::find_if(
		prompt::kShippedThemes, [&](const prompt::shipped_theme& one) { return name == one.name; });
	const bool is_shipped = shipped != std::end(prompt::kShippedThemes);
	struct stat st{};
	if (!is_shipped || ::stat(lua::theme_path(where.config, name).c_str(), &st) == 0) {
		if (lua::theme_name_ok(name))
			return draw_own_theme(live, where, engine, name, out, error);
		error = tl::small_string{"'"} + name + "' cannot name a theme";
		return false;
	}
	if (!engine.set_template(prompt::surface_id::left, shipped->main, error))
		return false;
	draw(live, engine, out);
	return true;
}

} // namespace lesh::ui
