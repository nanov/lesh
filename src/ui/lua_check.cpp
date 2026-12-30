#include "ui/lua_check.h"

#include "leshper/abi.h"
#include "leshper/keymap.h"
#include "leshper/registry.h"
#include "leshper/state.h"
#include "lua/callbacks.h"
#include "lua/check.h"
#include "lua/lazy.h"
#include "lua/runtime.h"
#include "runtime/executor.h"
#include "runtime/shell_state.h"
#include "leshtl/arena.h"
#include "ui/consoles.h"
#include "ui/convert.h"
#include "ui/lua_prompt_verbs.h"
#include "ui/lua_types.h"
#include "ui/prompt_themes.h"
#include "ui/prompt/prompt.h"
#include "leshtl/small_string.h"

#include <sys/stat.h>

namespace lesh::ui {

namespace {


std::int32_t nothing(lesh_editor*, const lesh_invocation*, void*) { return LESH_OK; }

tl::small_string base_name(std::string_view path) {
	const std::size_t slash = path.rfind('/');
	return tl::small_string{slash == std::string_view::npos ? path : path.substr(slash + 1)};
}

} // namespace

int lua_check_console::check(std::string_view file, tl::small_string& out) {
	tl::small_string path{file};
	if (file.empty())
		path = _where.init_file();
	const tl::small_string name = file.empty() ? tl::small_string{"init.lua"} : base_name(path);
	struct stat st{};
	if (path.empty() || ::stat(path.c_str(), &st) != 0) {
		out += (path.empty() ? tl::small_string{"init.lua"} : path) + ": no such file\n";
		return 2;
	}

	// THE SCRATCH WORLD, declared so it is torn down Lua first.
	tl::buffer_pool pool{1024 * 64};
	runtime::shell_state shell;
	shell.mutable_opts() = _live.opts();
	// The process's signals are the live shell's: a scratch one that installed its
	// own left SIGTERM ignored and a user's traps dead.
	shell.signals().set_table_only(true);
	shell.set_interactive(true);
	(void)shell.set_extension_builtins(_live.extension_builtins());
	runtime::tree_walking_executor executor{pool, shell};
	leshper::state editor;
	leshper::registry& actions = leshper::context_of(editor).actions();
	// The session's actions, as no-ops: a config that binds a key to
	// `accept_line` is binding a real action, and a check must not warn.
	for (const char* const action : session_action_names)
		(void)lesh_action_register(&actions, action, &nothing, nullptr);
	// AND WHAT THE LIVE EDITOR HAS GAINED SINCE (#316): a `bind -x` action and
	// a `bind -N` keymap from the rc file are there when init.lua runs, so a
	// config that binds to them loads clean and must check clean. Empty
	// keymaps and no-op actions: the check asks only whether the names exist.
	if (const runtime::binding_console* const live = _live.console(); live != nullptr) {
		tl::vector<tl::small_string> names;
		live->action_names(names);
		for (const tl::small_string& name : names) {
			std::int32_t exists = 0;
			if (lesh_action_exists(&actions, name.c_str(), &exists) == LESH_OK && exists == 0)
				(void)lesh_action_register(&actions, name.c_str(), &nothing, nullptr);
		}
		leshper::keymap_registry& maps = leshper::context_of(editor).keymaps();
		live->keymap_names(names);
		for (const tl::small_string& name : names)
			if (maps.find(name) == nullptr)
				(void)maps.create(name);
	}
	prompt::engine engine;
	if (_install != nullptr)
		_install(engine);
	actions.host_prompt = &engine;

	lua::check_counts counts;
	// No cache: a check writes no file, the bytecode cache's included.
	lua::runtime lua{shell, executor, lua::locations{_where.config, tl::small_string{}}};
	lua.set_reporting(false);
	lua.set_check(&counts);
	lua.attach_editor(&actions, nullptr);
	lua.attach_prompt(&kLuaPromptVerbs);
	const bool ok = lua.run_file(path, name);
	if (ok && lua.lazy_modules() != nullptr) {
		lua.lazy_modules()->load_all();
		lua.lazy_modules()->warn_unused();
	}
	if (ok)
		lua.check_prompt_modules();

	out += name + ": " + counts.summary() + "\n";
	for (const auto& warning : counts.warnings)
		out += warning + "\n";
	for (const auto& error : counts.errors)
		out += error + "\n";
	if (!ok) {
		out += lua.last_error();
		out += '\n';
		return 2;
	}
	return !counts.errors.empty() ? 2 : counts.warnings.empty() ? 0 : 1;
}

int lua_check_console::types(bool luarc, tl::small_string& out, tl::small_string& error) {
	return install_lua_types(_live, _where.config, _install, luarc, out, error) ? 0 : 1;
}

int lua_check_console::convert(std::string_view file, std::string_view directory, bool to_stdout,
                               tl::small_string& out, tl::small_string& report,
                               tl::small_string& error) {
	return convert_config_file(_live, file, directory.empty() ? _where.config.view() : directory,
	                           to_stdout, out, report, error)
	           ? 0 : 1;
}

void lua_check_console::themes(tl::small_string& out) {
	list_prompt_themes(_live, _where.config, out);
}

int lua_check_console::show_theme(std::string_view name, tl::small_string& out,
                                  tl::small_string& error) {
	return show_prompt_theme(_live, _where, _install, name, out, error) ? 0 : 1;
}

lua_reload_console::lua_reload_console(runtime::shell_state& state, lua::runtime& live) noexcept
	: _state(state), _inner(state.lua()), _live(live) {
	_state.set_lua_console(this);
}

lua_reload_console::~lua_reload_console() {
	if (_state.lua() == this)
		_state.set_lua_console(_inner);
}

int lua_reload_console::check(std::string_view file, tl::small_string& out) {
	if (_inner == nullptr) {
		out += "no check in this shell\n";
		return 2;
	}
	return _inner->check(file, out);
}

int lua_reload_console::types(bool luarc, tl::small_string& out, tl::small_string& error) {
	if (_inner == nullptr) {
		error = "no types in this shell";
		return 1;
	}
	return _inner->types(luarc, out, error);
}

int lua_reload_console::convert(std::string_view file, std::string_view directory, bool to_stdout,
                                tl::small_string& out, tl::small_string& report,
                                tl::small_string& error) {
	if (_inner == nullptr) {
		error = "no convert in this shell";
		return 1;
	}
	return _inner->convert(file, directory, to_stdout, out, report, error);
}

void lua_reload_console::themes(tl::small_string& out) {
	if (_inner != nullptr)
		_inner->themes(out);
}

int lua_reload_console::show_theme(std::string_view name, tl::small_string& out,
                                   tl::small_string& error) {
	if (_inner == nullptr) {
		error = "no themes in this shell";
		return 1;
	}
	return _inner->show_theme(name, out, error);
}

void lua_reload_console::own_plugins(tl::small_string& out) {
	if (_live.lazy_modules() != nullptr)
		_live.lazy_modules()->list_plugins(out);
}

bool lua_reload_console::own_plugin(std::string_view name, tl::small_string& out) {
	return _live.lazy_modules() != nullptr && _live.lazy_modules()->describe_plugin(name, out);
}

void lua_reload_console::own_plugin_names(tl::vector<tl::small_string>& names,
                                          tl::vector<tl::small_string>& details) {
	if (_live.lazy_modules() != nullptr)
		_live.lazy_modules()->plugin_names(names, details);
}

int lua_reload_console::reload() {
	tl::small_string error;
	return _live.reload(error, true);
}

} // namespace lesh::ui
