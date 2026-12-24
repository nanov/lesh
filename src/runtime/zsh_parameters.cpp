// The parameters zsh computes from the shell's own tables (#347): the Arrays
// `$argv` and `$dirstack`, and the hashes `$commands`, `$aliases` and the rest
// of zsh/parameter's a config asks about. Nothing here is stored. A read answers
// from the table itself; a write to an Array goes through an ordinary entry that
// lives for that one write, a write to a key is a write to the table.

#include "leshtl/insertion_map.h"
#include "runtime/builtins.h"
#include "runtime/command_hash.h"
#include "runtime/diagnostic.h"
#include "runtime/shell_state.h"

#include <dirent.h>

#include <cstdint>
#include <span>
#include <string_view>

namespace lesh::runtime {

namespace {

using zsh_array = shell_state::zsh_array;

constexpr struct { std::string_view name; zsh_array what; } kArrays[] = {
	{"argv", zsh_array::argv},
	{"dirstack", zsh_array::dirstack},
};

} // namespace

shell_state::zsh_array shell_state::find_zsh_array(std::string_view name) const {
	for (const auto& row : kArrays)
		if (row.name == name)
			return like_zsh() ? row.what : zsh_array::none;
	return zsh_array::none;
}

array_view shell_state::zsh_array_view(zsh_array which) const {
	array_listing& l = _zsh_array_listings[static_cast<size_t>(which)];
	l.bytes.clear();
	l.ends.clear();
	const auto add = [&](std::string_view text) {
		l.bytes.append(text.data(), text.size());
		l.ends.push_back(static_cast<uint32_t>(l.bytes.size()));
	};
	switch (which) {
		case zsh_array::argv:
			l.ends.reserve(_positional.size());
			for (size_t i = 0; i < _positional.size(); ++i)
				add(_positional[i]);
			break;
		case zsh_array::dirstack:
			for (const tl::string& dir : _dir_stack)
				add(dir);
			break;
		case zsh_array::none: break;
	}
	return {l.bytes.data(), l.ends.data(), static_cast<uint32_t>(l.ends.size())};
}

// The write's entry: made from the table now, moved back into it by
// take_zsh_array once the writer is done with it.
shell_state::variable* shell_state::seed_zsh_array(std::string_view name) {
	const zsh_array which = zsh_array_named(name);
	if (which == zsh_array::none)
		return nullptr;
	variable* const v = _vars.try_emplace(name, std::string_view{}, false).first;
	array_storage& a = make_array(*v);
	const array_view now = zsh_array_view(which);
	if (now.count != 0) {
		a.bytes.append(now.bytes, now.ends[now.count - 1]);
		a.ends.append(now.ends, now.count);
	}
	v->assigned = true;
	_seeded_array = which;
	return v;
}

void shell_state::take_zsh_array(std::string_view name) {
	const zsh_array which = std::exchange(_seeded_array, zsh_array::none);
	variable* const v = _vars.find(name);
	if (v == nullptr || v->array_slot == 0)
		return;
	const array_view now = view_of(*v);
	if (which == zsh_array::argv) {
		note_positional_write();
		_positional.replace(now.count, [&](size_t i) { return now[static_cast<uint32_t>(i)]; });
	} else if (which == zsh_array::dirstack) {
		auto& stack = directory_stack();
		stack.clear();
		for (uint32_t i = 0; i < now.count; ++i)
			stack.emplace_back(now[i]);
	}
	release_array(*v);
	erase_variable(v);
}

namespace {

using zsh_hash = shell_state::zsh_hash;

constexpr struct { std::string_view name; zsh_hash what; } kHashes[] = {
	{"functions", zsh_hash::functions}, {"options", zsh_hash::options},
	{"commands", zsh_hash::commands}, {"aliases", zsh_hash::aliases},
	{"galiases", zsh_hash::galiases}, {"builtins", zsh_hash::builtins},
	{"parameters", zsh_hash::parameters}, {"nameddirs", zsh_hash::nameddirs},
};

// The longest `(t)` text: every attribute at once.
constexpr size_t kTypeRoom = 160;

} // namespace

struct shell_state::table_listings {
	LESH_TL_CLASS_HEAP
	function_listing of[static_cast<size_t>(zsh_hash::none)];
};

shell_state::zsh_hash shell_state::computed_hash_named(std::string_view name) const {
	for (const auto& row : kHashes)
		if (row.name == name)
			return computed_parameter_live(name) ? row.what : zsh_hash::none;
	return zsh_hash::none;
}

bool shell_state::lookup_table_key(zsh_hash which, std::string_view key,
                                   std::string_view& out) const {
	switch (which) {
		case zsh_hash::commands: {
			const std::string_view path = search_path();
			if (const char* const known = _commands.find(key, path); known != nullptr) {
				out = known;
				return true;
			}
			if (key.empty() || key.find('/') != std::string_view::npos)
				return false;
			bool found = false;
			for_each_on_path(key, path, [&](const char* file) {
				// zsh hashes no command of a relative element.
				if (file[0] != '/')
					return true;
				_table_value.assign(file);
				found = true;
				return false;
			});
			out = _table_value.view();
			return found;
		}
		case zsh_hash::aliases:
		case zsh_hash::galiases:
			return alias_is_global(key) == (which == zsh_hash::galiases) && find_alias(key, out);
		case zsh_hash::builtins:
			if (classify_builtin(key) == builtin_kind::none)
				return false;
			out = "defined";
			return true;
		case zsh_hash::parameters: {
			char type[kTypeRoom];
			const size_t n = describe_parameter(key, type, sizeof type);
			_table_value.assign({type, n});
			out = _table_value.view();
			return n != 0;
		}
		case zsh_hash::nameddirs:
			for (const named_directory& row : named_directories())
				if (row.name.view() == key) {
					out = row.path.view();
					return true;
				}
			return false;
		case zsh_hash::functions:
		case zsh_hash::options:
		case zsh_hash::none: break;
	}
	return false;
}

bool shell_state::set_table_key(zsh_hash which, std::string_view key, std::string_view value,
                                bool append) {
	tl::string whole;
	if (std::string_view was; append && lookup_table_key(which, key, was)) {
		whole.assign(was);
		whole.append(value);
		value = whole.view();
	}
	switch (which) {
		case zsh_hash::commands:
			note_command_hash_write();
			_commands.assign(key, value, search_path());
			return true;
		case zsh_hash::aliases:
		case zsh_hash::galiases:
			set_alias(key, value);
			set_alias_global(key, which == zsh_hash::galiases);
			return true;
		case zsh_hash::nameddirs:
			name_directory(key, value);
			return true;
		default: break;
	}
	return false;  // read-only, as zsh's are
}

void shell_state::unset_table_key(zsh_hash which, std::string_view key) {
	switch (which) {
		case zsh_hash::commands:
			note_command_hash_write();
			(void)_commands.forget(key, search_path());
			return;
		case zsh_hash::aliases:
		case zsh_hash::galiases:
			if (alias_is_global(key) == (which == zsh_hash::galiases))
				(void)unset_alias(key);
			return;
		case zsh_hash::nameddirs: (void)unname_directory(key); return;
		default: return;
	}
}

const shell_state::function_listing& shell_state::computed_listing(std::string_view name) const {
	const zsh_hash which = computed_hash_named(name);
	if (which == zsh_hash::functions)
		return functions_listing();
	if (which == zsh_hash::options)
		return options_listing();
	if (_table_listings == nullptr)
		_table_listings = new table_listings;
	function_listing& l = _table_listings->of[static_cast<size_t>(which)];
	l.keys.clear();
	l.key_ends.clear();
	l.values.clear();
	l.value_ends.clear();
	const auto add = [&](std::string_view key, std::string_view value) {
		l.keys.append(key);
		l.key_ends.push_back(static_cast<uint32_t>(l.keys.size()));
		l.values.append(value);
		l.value_ends.push_back(static_cast<uint32_t>(l.values.size()));
	};
	switch (which) {
		case zsh_hash::commands: {
			// What `hash` was told, then each directory's files, the first of a
			// name winning, as zsh fills its table.
			tl::insertion_map seen;
			const std::string_view path = search_path();
			const auto once = [&](std::string_view key, std::string_view value) {
				if (seen.find(key) == nullptr) {
					(void)seen.try_emplace(key);
					add(key, value);
				}
			};
			_commands.for_each_now(path, [&](std::string_view key, const command_hash::entry& e) {
				once(key, e.path.view());
			});
			tl::string dir;
			tl::string file;
			for (size_t at = 0; at <= path.size();) {
				const size_t colon = std::min(path.find(':', at), path.size());
				dir.assign(path.substr(at, colon - at));
				at = colon + 1;
				DIR* const handle =
					dir.empty() || dir.view()[0] != '/' ? nullptr : ::opendir(dir.c_str());
				if (handle == nullptr)
					continue;
				while (const dirent* const entry = ::readdir(handle)) {
					const std::string_view one{entry->d_name};
					if (one == "." || one == ".." || entry->d_type == DT_DIR)
						continue;
					file.assign(dir.view());
					file.push_back('/');
					file.append(one);
					once(one, file.view());
				}
				::closedir(handle);
			}
			break;
		}
		case zsh_hash::aliases:
		case zsh_hash::galiases:
			for (const alias_row& row : aliases())
				if (alias_is_global(row.name) == (which == zsh_hash::galiases))
					add(row.name, row.value);
			break;
		case zsh_hash::builtins:
			for (const builtin_descriptor& row : kBuiltinRegistry)
				add(row.name, "defined");
			break;
		case zsh_hash::parameters: {
			char type[kTypeRoom];
			for (const variable_row& row : variables())
				if (const size_t n = describe_parameter(row.name, type, sizeof type); n != 0)
					add(row.name, {type, n});
			break;
		}
		case zsh_hash::nameddirs:
			for (const named_directory& row : named_directories())
				add(row.name.view(), row.path.view());
			break;
		default: break;
	}
	return l;
}

void shell_state::drop_table_listings() noexcept { delete _table_listings; }

} // namespace lesh::runtime
