#pragma once

// A LUA BUILTIN'S STANDARD INPUT (#388): what `io.read`, `io.lines()` and
// `io.stdin` read while a `lesh.builtin` call runs. Outside such a call there is
// none, and they raise as they always did (stdlib.cpp).
//
// NOTHING IS TAKEN THAT THE BUILTIN DID NOT ASK FOR, because the next command
// may read on: `{ mycmd; cat; } < file`. How it is kept depends on fd 0:
//
//   - A REGULAR FILE is read in blocks, and the offset is put back over what is
//     left when the call ends and before shell code runs inside it (`release`).
//   - ANYTHING ELSE gives one byte at a time, as the shell's `read` has it, but
//     for a read whose size is known: `io.read(n)` asks for what is missing and
//     `io.read("*a")` takes everything there is.
//   - A PIPE THAT IS THE BUILTIN'S ALONE - it is a stage of a pipeline, so the
//     shell drops the pipe when it returns - gives `io.lines()` blocks. Only
//     `io.lines()`, which says that the rest is wanted: after `io.read()` a
//     command the builtin runs still finds the next line.
//
// A signal is answered as the shell's `read` answers it (runtime::read_some): a
// trap runs at once and the read goes on, and what ends `read` ends the
// builtin (`cut`).
//
// Entry and exit are a few stores. The first read asks what fd 0 is and takes
// the block.

#include "leshtl/heap.h"
#include "substrate/unwind_canary.h"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace lesh::runtime {
class shell_state;
}

namespace lesh::lua {

class key_bindings;

class builtin_input : unwind_canary::guard {
public:
	static constexpr std::size_t kBlock = 64 * 1024;

	// `alone`: fd 0 is a pipe that nothing reads after the call.
	builtin_input(lesh::runtime::shell_state& state, const key_bindings& hub, bool alone) noexcept;
	~builtin_input();
	builtin_input(const builtin_input&) = delete;
	builtin_input& operator=(const builtin_input&) = delete;

	// The input of the call that is running, or null: Lua that a builtin's
	// shell code reached by another way - a hook, a config load - has none.
	[[nodiscard]] static builtin_input* here() noexcept;
	// Before shell code runs inside the call: it reads on from where the
	// builtin has read to.
	static void release_here() noexcept;

	enum class got : std::uint8_t {
		bytes,
		end,
		error,  // errno says which
		cut,    // a signal ended the read, and the builtin with it
	};
	// Reads once, `want` bytes at most, behind what is held. Never called with a
	// full block. `ahead`: more than `want` may be taken where nobody misses it.
	[[nodiscard]] got fill(std::size_t want, bool ahead) noexcept;
	// Whether there is another byte, without taking one from a pipe.
	[[nodiscard]] got probe() noexcept;

	// What has been read and not used. Good until the next `fill`.
	[[nodiscard]] std::string_view held() const noexcept { return {_block + _at, _end - _at}; }
	void take(std::size_t bytes) noexcept { _at += static_cast<std::uint32_t>(bytes); }

	[[nodiscard]] bool was_cut() const noexcept { return _cut; }
	[[nodiscard]] int cut_status() const noexcept { return _cut_status; }

private:
	enum class kind : std::uint8_t { unknown, regular, terminal, other };
	void ask() noexcept;
	void release() noexcept;
	got cut_by(int status) noexcept;

	builtin_input* _outer;
	lesh::runtime::shell_state& _state;
	const key_bindings& _hub;
	char* _block = nullptr;
	std::uint32_t _at = 0;
	std::uint32_t _end = 0;
	int _cut_status = 0;
	kind _kind = kind::unknown;
	bool _alone;
	bool _cut = false;
	bool _read_before = false;
};

} // namespace lesh::lua
