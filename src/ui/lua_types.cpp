#include "ui/lua_types.h"

#include "leshper/abi.h"
#include "leshper/keymap.h"
#include "leshper/panel.h"
#include "leshper/registry.h"
#include "leshper/row_template.h"
#include "leshper/state.h"
#include "leshper/theme_roles.h"
#include "leshtl/vector.h"
#include "lua/cache.h"
#include "lua/spec_compile.h"
#include "lua/types.h"
#include "runtime/abi.h"
#include "runtime/alias_packs.h"
#include "runtime/shell_state.h"
#include "ui/consoles.h"
#include "ui/prompt/themes.h"

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace lesh::ui {

namespace {

using name_list = tl::vector<tl::small_string>;

std::int32_t nothing(lesh_editor*, const lesh_invocation*, void*) { return LESH_OK; }

// `verb(index, out, capacity, length)` from 0 until it has no more names.
template <typename Verb>
void names_from(Verb verb, name_list& into) {
	char name[256];
	std::size_t length = 0;
	for (std::size_t i = 0; verb(i, name, sizeof name, &length) == LESH_OK; ++i)
		into.emplace_back(name, length);
}

bool word_byte(char c) noexcept {
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

void append_quoted(tl::small_string& out, std::string_view name) {
	out += '"';
	for (const char c : name) {
		if (c == '"' || c == '\\')
			out += '\\';
		out += c;
	}
	out += '"';
}

// A field's name: bare, or `["/"]` where it is no Lua name.
void append_field(tl::small_string& out, std::string_view name) {
	bool plain = !name.empty() && !(name[0] >= '0' && name[0] <= '9');
	for (const char c : name)
		plain = plain && word_byte(c);
	if (plain) {
		out += name;
		return;
	}
	out += '[';
	append_quoted(out, name);
	out += ']';
}

// `line` for one name: `$q` quoted, `$f` as a field, `$` itself.
void append_line(tl::small_string& out, std::string_view line, std::string_view name) {
	for (std::size_t i = 0; i < line.size(); ++i) {
		if (line[i] != '$') {
			out += line[i];
			continue;
		}
		const char next = i + 1 < line.size() ? line[i + 1] : '\0';
		if (next == 'q')
			append_quoted(out, name);
		else if (next == 'f')
			append_field(out, name);
		else
			out += name;
		i += next == 'q' || next == 'f' ? 1 : 0;
	}
	out += '\n';
}

// The world the names are read from: a fresh editor and prompt engine, as
// `leshper lua check` builds them.
class name_source {
public:
	explicit name_source(void (*install)(prompt::engine&)) {
		for (const char* const action : session_action_names)
			(void)lesh_action_register(&registry(), action, &nothing, nullptr);
		if (install != nullptr)
			install(_engine);
	}

	// The names of the list `which`; false when there is none of that name.
	bool names(std::string_view which, name_list& into) {
		leshper::registry* const reg = &registry();
		if (which == "options") {
			lesh_shell* const shell = runtime::abi_handle(_shell);
			names_from([=](auto... at) { return lesh_option_name(shell, at...); }, into);
		} else if (which == "keys") {
			names_from([](auto... at) { return lesh_key_name(at...); }, into);
			// And every ASCII character: a key is named by what it types.
			for (char c = '!'; c <= '~'; ++c)
				into.emplace_back(&c, 1);
		} else if (which == "actions") {
			names_from([=](auto... at) { return lesh_action_name(reg, at...); }, into);
		} else if (which == "keymaps") {
			names_from([=](auto... at) { return lesh_keymap_name(reg, at...); }, into);
		} else if (which == "events") {
			names_from([](auto... at) { return lesh_hook_event_name(at...); }, into);
		} else if (which == "modules") {
			// Not `char` and `env`: `lesh.prompt` has a function of its own under
			// those names, with other arguments.
			name_list all;
			_engine.module_names(all);
			for (const tl::small_string& name : all)
				if (lua::kTypesSource.find("function lesh.prompt." + name + "(") == std::string_view::npos)
					into.emplace_back(name);
		} else if (which == "themes") {
			for (const prompt::shipped_theme& one : prompt::kShippedThemes)
				into.emplace_back(one.name);
		} else if (which == "packs") {
			for (std::size_t p = 0; p < runtime::alias_packs::kPacks; ++p)
				into.emplace_back(runtime::alias_packs::pack(p).name);
		} else if (which == "roles") {
			for (const leshper::role_row& row : leshper::role_rows)
				into.emplace_back(row.name);
		} else if (which == "row_fields") {
			for (const std::string_view name : leshper::popup_row_fields)
				into.emplace_back(name);
		} else if (which == "panel_actions") {
			for (const auto& one : reg->panels.find(LESH_PANEL_HISTORY)->actions)
				into.emplace_back(one.action);
		} else if (which == "sources") {
			for (std::size_t i = 0; !lua::source_name(i).empty(); ++i)
				into.emplace_back(lua::source_name(i));
		} else {
			return false;
		}
		return true;
	}

private:
	leshper::registry& registry() { return leshper::context_of(_editor).actions(); }

	runtime::shell_state _shell;
	leshper::state _editor;
	prompt::engine _engine;
};

// `{a,b}` as its names, else the list of that name.
void read_list(name_source& source, std::string_view which, name_list& into) {
	if (which.front() != '{') {
		const bool known = source.names(which, into);
		LESH_ASSERT(known);
		(void)known;
		return;
	}
	which = which.substr(1, which.size() - 2);
	while (!which.empty()) {
		const std::size_t comma = std::min(which.find(','), which.size());
		into.emplace_back(which.substr(0, comma));
		which.remove_prefix(std::min(comma + 1, which.size()));
	}
}

// What `require "lesh.sound"` answers, under the name it is required by.
constexpr std::string_view kSoundModule =
	"---@meta lesh.sound\n\n"
	"-- The table `require(\"lesh.sound\")` returns, written by `leshper lua types`.\n"
	"return lesh.sound\n";

// Writes `text` to `path` unless that is what it holds.
bool install_file(const tl::small_string& path, std::string_view text, tl::small_string& out,
                  tl::small_string& error) {
	tl::small_string now;
	if (lua::cache::read_file(path, now) && std::string_view{now} == text) {
		out += path + ": up to date\n";
		return true;
	}
	if (!lua::cache::replace_file(path, {}, text)) {
		error = path + ": " + std::strerror(errno);
		return false;
	}
	out += path + ": written\n";
	return true;
}

// `text` as a JSON string.
void append_json(tl::small_string& out, std::string_view text) {
	static constexpr char hex[] = "0123456789abcdef";
	out += '"';
	for (const char c : text) {
		const auto byte = static_cast<unsigned char>(c);
		if (byte < 0x20) {
			out += "\\u00";
			out += hex[byte >> 4];
			out += hex[byte & 0xF];
			continue;
		}
		if (c == '"' || c == '\\')
			out += '\\';
		out += c;
	}
	out += '"';
}

// The `.luarc.json` members. `io` and `os` are off because lesh ships its own,
// which the types describe; the server's would hide which calls lesh blocks.
tl::small_string luarc_members(std::string_view types) {
	tl::small_string text = "  \"runtime.version\": \"LuaJIT\",\n"
	                        "  \"runtime.builtin\": { \"io\": \"disable\", \"os\": \"disable\" },\n"
	                        "  \"workspace.library\": [";
	append_json(text, types);
	text += "],\n  \"diagnostics.globals\": [\"lesh\"]\n";
	return text;
}

// NEVER OVER A FILE THAT IS THERE, a dangling symlink included: O_EXCL decides,
// so one that appears meanwhile is kept too.
bool install_luarc(std::string_view config, std::string_view types, tl::small_string& out,
                   tl::small_string& error) {
	const tl::small_string path = tl::small_string{config} + "/.luarc.json";
	const tl::small_string members = luarc_members(types);
	const tl::small_string text = "{\n" + members + "}\n";
	const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
	if (fd < 0) {
		if (errno != EEXIST) {
			error = path + ": " + std::strerror(errno);
			return false;
		}
		out += path + ": exists, not changed. It needs:\n" + members;
		return true;
	}
	const ssize_t wrote = ::write(fd, text.data(), text.size());
	int failed = wrote < 0 ? errno : 0;
	if (wrote >= 0 && static_cast<std::size_t>(wrote) != text.size())
		failed = ENOSPC;
	if (::close(fd) != 0 && failed == 0)
		failed = errno;
	if (failed != 0) {
		(void)::unlink(path.c_str());
		error = path + ": " + std::strerror(failed);
		return false;
	}
	out += path + ": written\n";
	return true;
}

} // namespace

tl::small_string lua_types(void (*install)(prompt::engine&)) {
	name_source source{install};
	tl::small_string out;
	out.reserve(lua::kTypesSource.size() * 2);
	std::string_view rest = lua::kTypesSource;
	while (!rest.empty()) {
		const std::size_t end = std::min(rest.find('\n'), rest.size());
		std::string_view line = rest.substr(0, end);
		rest.remove_prefix(std::min(end + 1, rest.size()));
		constexpr std::string_view each = "--@each ";
		if (line.starts_with(each)) {
			line.remove_prefix(each.size());
			const std::size_t space = line.find(' ');
			name_list names;
			read_list(source, line.substr(0, space), names);
			for (const tl::small_string& name : names)
				append_line(out, line.substr(space + 1), name);
		} else if (!line.starts_with("--@ ") && line != "--@") {
			out += line;
			out += '\n';
		}
	}
	return out;
}

bool install_lua_types(const runtime::shell_state& shell, std::string_view config,
                       void (*install)(prompt::engine&), bool luarc, tl::small_string& out,
                       tl::small_string& error) {
	// Read now, through the shell: nothing at startup asks for this directory,
	// and `XDG_DATA_HOME=... leshper lua types` means what it says.
	tl::small_string directory;
	std::string_view value;
	if (shell.lookup("XDG_DATA_HOME", value) && value.starts_with('/')) {
		directory = value;
	} else if (shell.lookup("HOME", value) && !value.empty()) {
		directory = value;
		directory += "/.local/share";
	} else {
		error = "no HOME and no XDG_DATA_HOME";
		return false;
	}
	directory += "/lesh/types";
	if (!install_file(directory + "/lesh.lua", lua_types(install), out, error)
	    || !install_file(directory + "/sound.lua", kSoundModule, out, error))
		return false;
	if (!luarc)
		return true;
	if (config.empty()) {
		error = "no config directory for .luarc.json";
		return false;
	}
	return install_luarc(config, directory, out, error);
}

} // namespace lesh::ui
