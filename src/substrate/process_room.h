#pragma once

// WHEN THE SYSTEM HAS NO PROCESS TO SPARE (#497). fork and posix_spawn fail
// with EAGAIN at the user's process limit, and under load the room is back in a
// moment. A shell that gave up at once lost a command another run had, so
// everything that starts a process asks again: soon at first, then every fifth
// of a second, for a few seconds. bash waits 1, 2, 4 and 8 s; dash and zsh do
// not wait.
//
//	process_room room;
//	while (rc == EAGAIN && room.wait())
//		rc = start();
//
// Made only once a start has failed: one that succeeds pays nothing.
//
// THE PATIENCE IS THE FAMILY'S. A forked child has what its parent had left, so
// `f() { f | f; }` ends within one patience: were each to wait its own, every
// branch that gave up would make room for another one, without an end. It comes
// back slowly, with the time that passes; and in a shell nobody forked, whose last wait
// ended with a start, at once.

namespace lesh {

class process_room {
public:
	static constexpr int kPatience = 4000;  // milliseconds

	explicit process_room(int patience = kPatience) noexcept : _most(patience) {}
	// Some time has passed, or a signal came: ask again. False when the time is
	// over, or when no waiting can help.
	[[nodiscard]] bool wait() noexcept;
	// In a forked child, right after the fork.
	static void in_child() noexcept { s_child = true; }

private:
	static bool s_child;

	int _most;
	int _step = 5;
	bool _asked = false;
};

} // namespace lesh
