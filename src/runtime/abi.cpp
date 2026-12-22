#include "runtime/abi.h"

#include "runtime/builtins.h"
#include "runtime/shell_state.h"

#include <cstring>
#include <iterator>
#include <string_view>
#include <sys/uio.h>
#include <unistd.h>

// The shell-state verbs (#276). Each one is a loop over borrowed views into the
// shell's own tables: no std::string or std::vector is built per call, and a
// batch is reserved once by its count. See runtime/abi.h for the contract.

namespace lesh::runtime {

namespace {

uint64_t g_crossings = 0;

shell_state& state_of(lesh_shell* shell) noexcept { return *reinterpret_cast<shell_state*>(shell); }

std::string_view view(const char* data, size_t length) noexcept {
	return length == 0 ? std::string_view{} : std::string_view{data, length};
}

// A shell NAME (XCU 3.235): a letter or underscore, then letters, digits and
// underscores. ASCII only, whatever the locale says.
bool is_name(std::string_view name) noexcept {
	if (name.empty() || (name[0] >= '0' && name[0] <= '9'))
		return false;
	for (const char c : name)
		if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'))
			return false;
	return true;
}

// `alias NAME=value` takes a name up to its first `=`, so a name holding one
// could not be written back by the listing; empty is no name at all.
bool is_alias_name(std::string_view name) noexcept {
	return !name.empty() && name.find('=') == std::string_view::npos;
}

shell_state::origin origin_of(shell_state& state, const lesh_origin* origin) {
	if (origin == nullptr || origin->file == nullptr)
		return {};
	return state.make_origin(view(origin->file, origin->file_len), origin->line);
}

// A batch's arrays: a handle, and every array there when the count says
// entries exist. `values` is the one array a batch may leave null: an
// option batch has none.
bool malformed_batch(lesh_shell* shell, size_t count, const void* names, const void* name_lens,
                     const void* values, const void* value_lens, const int32_t* status) noexcept {
	return shell == nullptr
	       || (count != 0
	           && (names == nullptr || name_lens == nullptr || values == nullptr
	               || value_lens == nullptr || status == nullptr));
}

std::string_view entry(const char* const* strings, const size_t* lengths, size_t i) noexcept {
	return strings[i] == nullptr ? std::string_view{} : view(strings[i], lengths[i]);
}

int32_t copy_out(std::string_view value, char* out, size_t capacity, size_t* length_out) noexcept {
	if (length_out != nullptr)
		*length_out = value.size();
	if (value.size() > capacity)
		return LESH_ERR_TOOSMALL;
	if (!value.empty())
		std::memcpy(out, value.data(), value.size());
	return LESH_OK;
}

// The getters' shared preamble: a handle, a name, and an out buffer that is
// there when it is claimed to be.
bool malformed_get(lesh_shell* shell, const char* name, size_t name_len, const char* out,
                   size_t capacity) noexcept {
	return shell == nullptr || (name == nullptr && name_len != 0) || (out == nullptr && capacity != 0);
}

int32_t set_variables(lesh_shell* shell, const char* const* names, const size_t* name_lens,
                      const char* const* values, const size_t* value_lens, size_t count,
                      const lesh_origin* origin, int32_t* status, bool exported) {
	++g_crossings;
	if (malformed_batch(shell, count, names, name_lens, values, value_lens, status))
		return LESH_ERR_INVAL;
	shell_state& state = state_of(shell);
	const shell_state::origin where = origin_of(state, origin);
	int32_t failed = 0;
	for (size_t i = 0; i < count; ++i) {
		const std::string_view name = entry(names, name_lens, i);
		int32_t result = LESH_OK;
		if (!is_name(name)) {
			result = LESH_ERR_INVAL;
		} else if (values[i] == nullptr) {
			if (!state.unset(name))
				result = LESH_ERR_REFUSED;
		} else {
			const std::string_view value = entry(values, value_lens, i);
			const bool ok = exported ? state.set_exported(name, value, where, count - i)
			                         : state.set(name, value, where, count - i);
			if (!ok)
				result = LESH_ERR_REFUSED;
		}
		status[i] = result;
		failed += result != LESH_OK ? 1 : 0;
	}
	return failed;
}

// The hook events' names, in `LESH_HOOK_*` order (#260).
constexpr std::string_view kHookNames[] = {"preexec", "precmd", "chpwd", "exit", "term_caps",
                                           "color_scheme", "focus"};
static_assert(std::size(kHookNames) == shell_state::kHookEvents);

// A word that can be typed as a command name and found by the command search:
// not empty, no `/` (which would make it a path), and nothing the parser would
// split or quote (#260).
bool is_command_word(std::string_view name) noexcept {
	if (name.empty())
		return false;
	for (const char c : name)
		switch (c) {
		case '/': case '=': case ' ': case '\t': case '\n': case '\'': case '"': case '$':
		case '`': case '\\': case '|': case '&': case ';': case '<': case '>': case '(':
		case ')': case '\0':
			return false;
		default:
			break;
		}
	return true;
}

} // namespace

uint64_t abi_crossings() noexcept { return g_crossings; }

} // namespace lesh::runtime

using lesh::runtime::shell_state;
using namespace lesh::runtime;

extern "C" {

int32_t lesh_option_get(lesh_shell* shell, const char* name, size_t name_len, int32_t* enable_out) {
	++g_crossings;
	if (shell == nullptr || enable_out == nullptr || (name == nullptr && name_len != 0))
		return LESH_ERR_INVAL;
	const std::string_view wanted = view(name, name_len);
	for (const auto& row : shell_state::option_table()) {
		if (!row.name.empty() && row.name == wanted) {
			const shell_state& state = state_of(shell);
			*enable_out = (row.field == &shell_state::options::sound ? state.sound_on()
			                                                         : state.opts().*(row.field))
			                  ? 1 : 0;
			return LESH_OK;
		}
	}
	// Every other option `setopt` names, by zsh's rules (#415).
	switch (query_option(state_of(shell), wanted)) {
	case option_query::on: *enable_out = 1; return LESH_OK;
	case option_query::off: *enable_out = 0; return LESH_OK;
	case option_query::unknown: break;
	}
	return LESH_ERR_NOTFOUND;
}

int32_t lesh_option_set(lesh_shell* shell, const char* const* names, const size_t* name_lens,
                        const int32_t* enable, size_t count, const lesh_origin* origin,
                        int32_t* status) {
	++g_crossings;
	if (malformed_batch(shell, count, names, name_lens, enable, enable, status))
		return LESH_ERR_INVAL;
	shell_state& state = state_of(shell);
	const shell_state::origin where = origin_of(state, origin);
	int32_t failed = 0;
	for (size_t i = 0; i < count; ++i) {
		const std::string_view name = entry(names, name_lens, i);
		// #416: `sound` on where there is no audio device stays off.
		if (name == "sound" && state.sound_refused(enable[i] != 0)) {
			status[i] = LESH_ERR_REFUSED;
			++failed;
			continue;
		}
		int32_t rc = LESH_ERR_NOTFOUND;
		if (name.empty())
			rc = LESH_ERR_NOTFOUND;
		else if (state.set_option(name, enable[i] != 0, where))
			rc = LESH_OK;
		else
			switch (change_option_word(state, name, enable[i] != 0)) {
			case option_change::applied: rc = LESH_OK; break;
			case option_change::refused: rc = LESH_ERR_REFUSED; break;
			case option_change::unknown: break;
			}
		status[i] = rc;
		failed += rc == LESH_OK ? 0 : 1;
	}
	return failed;
}

int32_t lesh_option_name(lesh_shell* shell, size_t index, char* out, size_t capacity,
                         size_t* length_out) {
	++g_crossings;
	if (shell == nullptr || (out == nullptr && capacity != 0))
		return LESH_ERR_INVAL;
	const auto& table = shell_state::option_table();
	for (const auto& row : table) {
		if (row.name.empty())
			continue;
		if (index-- == 0)
			return copy_out(row.name, out, capacity, length_out);
	}
	// Then every row `setopt` knows (#415), but one `set -o` already spelled.
	for (size_t r = 0; r < zsh_opt::kRowCount; ++r) {
		const std::string_view name = zsh_opt::at(r).name;
		bool listed = false;
		for (const auto& row : table)
			listed = listed || row.name == name;
		if (listed)
			continue;
		if (index-- == 0)
			return copy_out(name, out, capacity, length_out);
	}
	return LESH_ERR_NOTFOUND;
}

int32_t lesh_var_get(lesh_shell* shell, const char* name, size_t name_len, char* out,
                     size_t capacity, size_t* length_out) {
	++g_crossings;
	if (malformed_get(shell, name, name_len, out, capacity))
		return LESH_ERR_INVAL;
	parameter_value value;
	if (!state_of(shell).lookup_value(view(name, name_len), value))
		return LESH_ERR_NOTFOUND;
	if (!value.is_array)
		return copy_out(value.scalar, out, capacity, length_out);
	// An Array (#283) comes out as its elements joined by one space, which is
	// what `"$f"` gives under the default IFS. Written piece by piece, so the
	// copy-in/copy-out contract still allocates nothing.
	const array_view& e = value.elements;
	size_t total = e.count == 0 ? 0 : e.count - 1;
	for (uint32_t i = 0; i < e.count; ++i)
		total += e[i].size();
	if (length_out != nullptr)
		*length_out = total;
	if (total > capacity)
		return LESH_ERR_TOOSMALL;
	size_t at = 0;
	for (uint32_t i = 0; i < e.count; ++i) {
		if (i > 0)
			out[at++] = ' ';
		const std::string_view piece = e[i];
		if (!piece.empty())
			std::memcpy(out + at, piece.data(), piece.size());
		at += piece.size();
	}
	return LESH_OK;
}

int32_t lesh_var_set(lesh_shell* shell, const char* const* names, const size_t* name_lens,
                     const char* const* values, const size_t* value_lens, size_t count,
                     const lesh_origin* origin, int32_t* status) {
	return set_variables(shell, names, name_lens, values, value_lens, count, origin, status, false);
}

int32_t lesh_env_get(lesh_shell* shell, const char* name, size_t name_len, char* out,
                     size_t capacity, size_t* length_out) {
	++g_crossings;
	if (malformed_get(shell, name, name_len, out, capacity))
		return LESH_ERR_INVAL;
	const std::string_view wanted = view(name, name_len);
	std::string_view value;
	shell_state& state = state_of(shell);
	if (!state.lookup(wanted, value) || !state.is_exported(wanted))
		return LESH_ERR_NOTFOUND;
	return copy_out(value, out, capacity, length_out);
}

int32_t lesh_env_set(lesh_shell* shell, const char* const* names, const size_t* name_lens,
                     const char* const* values, const size_t* value_lens, size_t count,
                     const lesh_origin* origin, int32_t* status) {
	return set_variables(shell, names, name_lens, values, value_lens, count, origin, status, true);
}

int32_t lesh_alias_get(lesh_shell* shell, const char* name, size_t name_len, char* out,
                       size_t capacity, size_t* length_out) {
	++g_crossings;
	if (malformed_get(shell, name, name_len, out, capacity))
		return LESH_ERR_INVAL;
	std::string_view value;
	if (!state_of(shell).lookup_alias(view(name, name_len), value))
		return LESH_ERR_NOTFOUND;
	return copy_out(value, out, capacity, length_out);
}

int32_t lesh_alias_set(lesh_shell* shell, const char* const* names, const size_t* name_lens,
                       const char* const* values, const size_t* value_lens, size_t count,
                       const lesh_origin* origin, int32_t* status) {
	++g_crossings;
	if (malformed_batch(shell, count, names, name_lens, values, value_lens, status))
		return LESH_ERR_INVAL;
	shell_state& state = state_of(shell);
	const shell_state::origin where = origin_of(state, origin);
	int32_t failed = 0;
	for (size_t i = 0; i < count; ++i) {
		const std::string_view name = entry(names, name_lens, i);
		int32_t result = LESH_OK;
		if (!is_alias_name(name))
			result = LESH_ERR_INVAL;
		else if (values[i] == nullptr)
			result = state.unset_alias(name) ? LESH_OK : LESH_ERR_NOTFOUND;
		else
			state.set_alias(name, entry(values, value_lens, i), where, count - i);
		status[i] = result;
		failed += result != LESH_OK ? 1 : 0;
	}
	return failed;
}

// --- hooks (#260) ---------------------------------------------------------------

int32_t lesh_hook_add(lesh_shell* shell, uint32_t event, lesh_hook_fn fn, void* userdata,
                      uint64_t* id_out) {
	++g_crossings;
	if (shell == nullptr || fn == nullptr || id_out == nullptr)
		return LESH_ERR_INVAL;
	return state_of(shell).add_hook(event, fn, userdata, *id_out);
}

int32_t lesh_hook_remove(lesh_shell* shell, uint64_t id) {
	++g_crossings;
	if (shell == nullptr)
		return LESH_ERR_INVAL;
	return state_of(shell).remove_hook(id) ? LESH_OK : LESH_ERR_NOTFOUND;
}

int32_t lesh_hook_event_id(const char* name, size_t name_len, uint32_t* event_out) {
	++g_crossings;
	if ((name == nullptr && name_len != 0) || event_out == nullptr)
		return LESH_ERR_INVAL;
	const std::string_view wanted = view(name, name_len);
	for (uint32_t i = 0; i < shell_state::kHookEvents; ++i)
		if (kHookNames[i] == wanted) {
			*event_out = i;
			return LESH_OK;
		}
	return LESH_ERR_NOTFOUND;
}

int32_t lesh_hook_event_name(size_t index, char* out, size_t capacity, size_t* length_out) {
	++g_crossings;
	if ((out == nullptr && capacity != 0) || length_out == nullptr)
		return LESH_ERR_INVAL;
	if (index >= shell_state::kHookEvents)
		return LESH_ERR_NOTFOUND;
	return copy_out(kHookNames[index], out, capacity, length_out);
}

// --- builtins (#260) ------------------------------------------------------------

int32_t lesh_builtin_register(lesh_shell* shell, const char* name, size_t name_len,
                              lesh_builtin_fn fn, void* userdata) {
	++g_crossings;
	if (shell == nullptr || fn == nullptr || (name == nullptr && name_len != 0))
		return LESH_ERR_INVAL;
	const std::string_view word = view(name, name_len);
	if (!is_command_word(word))
		return LESH_ERR_INVAL;
	return state_of(shell).add_extension_builtin(word, fn, userdata);
}

int32_t lesh_builtin_unregister(lesh_shell* shell, const char* name, size_t name_len) {
	++g_crossings;
	if (shell == nullptr || (name == nullptr && name_len != 0))
		return LESH_ERR_INVAL;
	return state_of(shell).remove_extension_builtin(view(name, name_len)) ? LESH_OK
	                                                                      : LESH_ERR_NOTFOUND;
}

int32_t lesh_builtin_set_help(lesh_shell* shell, const char* name, size_t name_len,
                              lesh_builtin_help_fn fn, void* userdata) {
	++g_crossings;
	if (shell == nullptr || (name == nullptr && name_len != 0))
		return LESH_ERR_INVAL;
	return state_of(shell).set_extension_help(view(name, name_len), fn, userdata) ? LESH_OK
	                                                                              : LESH_ERR_NOTFOUND;
}

int32_t lesh_builtin_lookup(lesh_shell* shell, const char* name, size_t name_len,
                            lesh_builtin_fn* fn_out, void** userdata_out) {
	++g_crossings;
	if (shell == nullptr || (name == nullptr && name_len != 0) || fn_out == nullptr
	    || userdata_out == nullptr)
		return LESH_ERR_INVAL;
	const extension_builtin* const row = state_of(shell).registered_builtin(view(name, name_len));
	if (row == nullptr)
		return LESH_ERR_NOTFOUND;
	*fn_out = row->abi_fn;
	*userdata_out = row->userdata;
	return LESH_OK;
}

int32_t lesh_report(lesh_shell* shell, const char* text, size_t text_len) {
	++g_crossings;
	if (shell == nullptr || (text == nullptr && text_len != 0))
		return LESH_ERR_INVAL;
	// One writev, so the line cannot interleave with another writer's, and no
	// buffer is built to join the three parts.
	char prefix[] = "lesh: ";
	char newline[] = "\n";
	iovec parts[3] = {{prefix, sizeof prefix - 1},
	                  {const_cast<char*>(text), text_len},
	                  {newline, 1}};
	(void)::writev(STDERR_FILENO, parts, 3);
	return LESH_OK;
}

} // extern "C"
