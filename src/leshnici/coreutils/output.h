#pragma once

// WHERE A LESHNICI BUILTIN'S STANDARD OUTPUT GOES (#433).
//
// Through the builtin context, never straight to fd 1: inside a `$( )` the
// shell runs in itself, the context's stdout is the capture's string and fd 1
// is still the shell's terminal. Outside one it is stdio's stdout, exactly as
// before - buffered, flushed by the extension seam, `ferror(stdout)` read
// after the call - so nothing changes for `ls` at a prompt.
//
// ONE POINTER, SET FOR THE CALL. Each builtin's entry opens an
// `output_scope` over the context it was handed; everything below it - ls's
// lister, the byte loops of cat, head and tail - writes through the three
// verbs here instead of naming `stdout`. A builtin run from inside another
// (a Lua command's `lesh.cmd('cat f')`) opens its own and puts the outer one
// back. Not a thread_local: builtins run on the shell's one thread.

#include "runtime/builtin_context.h"
#include "runtime/signals.h"

#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <string_view>

namespace lesh::leshnici::coreutils {

inline const runtime::builtin_context* g_output = nullptr;

class output_scope {
public:
	explicit output_scope(const runtime::builtin_context& ctx) noexcept : _outer(g_output) {
		g_output = &ctx;
	}
	~output_scope() { g_output = _outer; }
	output_scope(const output_scope&) = delete;
	output_scope& operator=(const output_scope&) = delete;

private:
	const runtime::builtin_context* _outer;
};

// The capture's string, or null for stdio's stdout.
[[nodiscard]] inline lesh::tl::string* output_capture() noexcept {
	return g_output != nullptr ? g_output->capture : nullptr;
}

// The whole span, or false: a short stdio write IS the error, and
// `ferror(stdout)` carries the reason on to the executor. False too once a
// signal has ended the utility (#470): `write_failed` then says nothing.
[[nodiscard]] inline bool out_write(const char* data, std::size_t size) {
	if (runtime::utility_ended()) [[unlikely]]
		return false;
	if (lesh::tl::string* const into = output_capture(); into != nullptr) [[unlikely]] {
		into->append(std::string_view{data, size});
		return true;
	}
	return size == 0 || std::fwrite(data, 1, size, stdout) == size;
}

// What is written so far, handed on: before a read that may wait, for whoever
// reads the other end.
[[nodiscard]] inline bool out_flush() {
	return g_output != nullptr ? g_output->flush() : std::fflush(stdout) == 0;
}

inline bool out_put(char c) {
	if (lesh::tl::string* const into = output_capture(); into != nullptr) [[unlikely]] {
		into->push_back(c);
		return true;
	}
	return std::fputc(c, stdout) != EOF;
}

__attribute__((format(printf, 1, 2))) inline bool out_printf(const char* format, ...) {
	va_list args;
	va_start(args, format);
	bool ok = false;
	if (g_output != nullptr)
		ok = g_output->vprintf(format, args);
	else
		ok = std::vfprintf(stdout, format, args) >= 0;
	va_end(args);
	return ok;
}

} // namespace lesh::leshnici::coreutils
