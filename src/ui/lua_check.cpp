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
#include "ui/prompt/abi.h"
#include "ui/prompt/prompt.h"
#include "leshtl/small_string.h"

#include <sys/stat.h>

namespace lesh::ui {

namespace {

// session.cpp's, for the same reason: `lesh_lua` cannot link them.
constexpr lua::prompt_abi kPromptVerbs{
	&lesh_prompt_module_register, &lesh_prompt_write, &lesh_prompt_arg, &lesh_prompt_last_status,
	&lesh_prompt_set_surfaces, &lesh_prompt_save_surface, &lesh_prompt_save_module, &lesh_prompt_restore,
	&lesh_prompt_discard,
};

// The actions an interactive session registers on top of the editor's own
// (`session::register_line_actions`), as no-ops: a config that binds a key to
// `accept_line` is binding a real action, and a check must not warn about it.
constexpr const char* kSessionActions[] = {
	"accept_line", "cancel_line", "end_of_file", "prompt_tick", "directory_picker",
};

std::int32_t nothing(lesh_editor*, const lesh_invocation*, void*) { return LESH_OK; }

// The string type `lua::runtime::reload` reports its error in: the Lua layer's
// own, named by the signature so this file follows it when that layer's strings
// change (#350 stage 6c).
template <typename>
struct error_type_of;
template <typename C, typename R, typename E, typename... Rest>
struct error_type_of<R (C::*)(E&, Rest...)> {
	using type = E;
};

tl::small_string base_name(std::string_view path) {
	const std::size_t slash = path.rfind('/');
	return tl::small_string{slash == std::string_view::npos ? path : path.substr(slash + 1)};
}

} // namespace

int lua_check_console::check(std::string_view file, tl::small_string& out) {
	tl::small_string path{file};
	if (file.empty())
		path = std::string_view{_where.init_file()};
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
	shell.set_interactive(true);
	(void)shell.set_extension_builtins(_live.extension_builtins());
	runtime::tree_walking_executor executor{pool, shell};
	leshper::state editor;
	leshper::registry& actions = leshper::context_of(editor).actions();
	for (const char* const action : kSessionActions)
		(void)lesh_action_register(&actions, action, &nothing, nullptr);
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
	lua.attach_prompt(&kPromptVerbs);
	const bool ok = lua.run_file(path, name);
	if (ok && lua.lazy_modules() != nullptr)
		lua.lazy_modules()->load_all();

	out += name + ": " + counts.summary() + "\n";
	for (const auto& warning : counts.warnings)
		out += warning + "\n";
	if (!ok) {
		out += lua.last_error();
		out += '\n';
		return 2;
	}
	return counts.warnings.empty() ? 0 : 1;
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

int lua_reload_console::reload() {
	error_type_of<decltype(&lua::runtime::reload)>::type error;
	return _live.reload(error, true);
}

} // namespace lesh::ui
