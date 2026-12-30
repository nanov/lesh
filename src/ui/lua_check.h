#pragma once

// `leshper lua check` (#277): the console that dry-runs a Lua config.
//
// A CHECK IS A REAL RUN AGAINST A SCRATCH WORLD. Each call builds what a new
// interactive shell would hand init.lua - a shell state seeded from the
// environment with the live shell's options and extension builtins, an editor
// registry with the default keymaps and built-in actions, a prompt engine with
// the shipped modules - and a Lua state over them with `check_counts` attached
// (lua/check.h). Every setter runs and is checked as it would be at startup,
// into tables that are freed when the call returns; what reaches outside the
// process (`lesh.cmd`, `lesh.run`, `lesh.job`, a timer) is counted and stubbed.
// The live shell, its editor and its Lua state are never touched.
//
// `lesh.lazy` modules are loaded at the end of a clean run, so their errors
// show now rather than on their first key.

#include "lua/locations.h"
#include "runtime/builtins.h"
#include "leshtl/small_string.h"

#include <string_view>
#include <utility>

namespace lesh::runtime {
class shell_state;
}
namespace lesh::lua {
class runtime;
}
namespace lesh::ui::prompt {
class engine;
}

namespace lesh::ui {

class lua_check_console final : public runtime::lua_console {
public:
	using prompt_installer = void (*)(prompt::engine&);

	// `live` lends its options and extension builtins to each scratch shell;
	// `install` is the shipped prompt modules' installer, or null.
	lua_check_console(const runtime::shell_state& live, lua::locations where,
	                  prompt_installer install) noexcept
		: _live(live), _where(std::move(where)), _install(install) {}

	int check(std::string_view file, tl::small_string& out) override;
	int types(bool luarc, tl::small_string& out, tl::small_string& error) override;
	int convert(std::string_view file, std::string_view directory, bool to_stdout,
	            tl::small_string& out, tl::small_string& report, tl::small_string& error) override;
	void themes(tl::small_string& out) override;
	int show_theme(std::string_view name, tl::small_string& out, tl::small_string& error) override;

private:
	const runtime::shell_state& _live;
	lua::locations _where;
	prompt_installer _install;
};

// `leshper lua reload` (#277): an interactive session's console. It hands a
// check to the console it replaces and a reload to the session's own Lua
// runtime, and puts that console back when it goes - which the session makes
// happen before the runtime goes.
class lua_reload_console final : public runtime::lua_console {
public:
	lua_reload_console(runtime::shell_state& state, lua::runtime& live) noexcept;
	~lua_reload_console() override;

	int check(std::string_view file, tl::small_string& out) override;
	int reload() override;
	int types(bool luarc, tl::small_string& out, tl::small_string& error) override;
	int convert(std::string_view file, std::string_view directory, bool to_stdout,
	            tl::small_string& out, tl::small_string& report, tl::small_string& error) override;
	void themes(tl::small_string& out) override;
	int show_theme(std::string_view name, tl::small_string& out, tl::small_string& error) override;
	void own_plugins(tl::small_string& out) override;
	bool own_plugin(std::string_view name, tl::small_string& out) override;
	void own_plugin_names(tl::vector<tl::small_string>& names, tl::vector<tl::small_string>& details) override;

private:
	runtime::shell_state& _state;
	runtime::lua_console* _inner;
	lua::runtime& _live;
};

} // namespace lesh::ui
