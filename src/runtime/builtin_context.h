#pragma once

// WHAT A BUILTIN IS RUN IN (#433), the C++ side of `lesh_builtin_context`.
//
// THE PROMPT ENGINE'S PARADIGM (src/ui/prompt/module.h `struct state`): a
// plain struct of facts, not an interface. Borrowed views, lookups as function
// pointers, filled on the shell's side and read-only to the builtin - so a
// builtin is a function of a value, and a test writes the facts down instead
// of building a shell.
//
// ONE SET OF FACTS, TWO SPELLINGS. `builtin_context` IS a
// `lesh_builtin_context` - the C struct is its base, so the one the shell
// prepares is handed to a C plugin as `this` and to leshnici as `*this` - with
// two C++-only words after it: the capture's string, which leshnici appends to
// without a call through `write`, and the shell. `size` still says the C
// struct's size, which is what a plugin checks.
//
// PREPARED, NEVER BUILT PER CALL: `shell_state::builtin_context_for_call`
// refreshes it only when its generation moved - see shell_state.h.

#include "runtime/abi.h"
#include "leshtl/string.h"

#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <string_view>

namespace lesh::runtime {

class shell_state;

struct builtin_context : lesh_builtin_context {
	// Where stdout goes while `stdout_kind` is LESH_STREAM_CAPTURE, null
	// otherwise: the in-process `$( )`'s string.
	lesh::tl::string* capture = nullptr;
	shell_state* state = nullptr;

	[[nodiscard]] bool stdout_is_terminal() const noexcept {
		return stdout_kind == LESH_STREAM_TERMINAL;
	}
	[[nodiscard]] bool stdin_is_terminal() const noexcept {
		return stdin_kind == LESH_STREAM_TERMINAL;
	}
	// A pipe or a FIFO a reader may leave: what `tail -f` watches.
	[[nodiscard]] bool stdout_is_pipe() const noexcept { return stdout_kind == LESH_STREAM_PIPE; }

	[[nodiscard]] std::string_view cwd_view() const noexcept {
		return cwd == nullptr ? std::string_view{} : std::string_view{cwd, cwd_len};
	}
	[[nodiscard]] std::string_view home_view() const noexcept {
		return home == nullptr ? std::string_view{} : std::string_view{home, home_len};
	}
	[[nodiscard]] std::string_view term_view() const noexcept {
		return term == nullptr ? std::string_view{} : std::string_view{term, term_len};
	}

	// A shell variable, through the shell: the layer's current value.
	[[nodiscard]] bool lookup(std::string_view name, std::string_view& out) const noexcept {
		if (getvar == nullptr)
			return false;
		const char* value = nullptr;
		size_t length = 0;
		if (getvar(this, name.data(), name.size(), &value, &length) != LESH_OK)
			return false;
		out = std::string_view{value, length};
		return true;
	}
	[[nodiscard]] bool interrupt_pending() const noexcept {
		return interrupted != nullptr && interrupted(this) != 0;
	}

	// STANDARD OUTPUT, THE BUILTIN'S WAY: the capture's string inside an
	// in-process `$( )`, stdio's stdout otherwise - buffered either way, and a
	// failed stdio write leaves ferror(stdout) for the executor, as every core
	// builtin's does. One pointer test per call.
	bool out(const char* data, size_t size) const {
		if (capture != nullptr) {
			capture->append(std::string_view{data, size});
			return true;
		}
		return size == 0 || std::fwrite(data, 1, size, stdout) == size;
	}
	bool out(std::string_view text) const { return out(text.data(), text.size()); }
	bool put(char c) const {
		if (capture != nullptr) {
			capture->push_back(c);
			return true;
		}
		return std::fputc(c, stdout) != EOF;
	}
	__attribute__((format(printf, 2, 3))) bool printf(const char* format, ...) const {
		va_list args;
		va_start(args, format);
		const bool ok = vprintf(format, args);
		va_end(args);
		return ok;
	}
	__attribute__((format(printf, 2, 0))) bool vprintf(const char* format, va_list args) const;
	// What stdio may still hold for stdout, out; a no-op for a capture.
	bool flush() const noexcept { return capture != nullptr || std::fflush(stdout) == 0; }
};

} // namespace lesh::runtime
