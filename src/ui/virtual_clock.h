#pragma once

// THE VIRTUAL CLOCK (spec §6.10; #424): ticks of 10 ms off the monotonic clock.
//
// ONE CLOCK FOR EVERYTHING THAT ANIMATES. The prompt engine reads it as
// `lesh_prompt_tick` and asks to be woken in ticks; a reactor reads it as
// `lesh_request_tick` and asks to be run again in ticks. Both derive their frame
// from the tick and store nothing, so a spinner in the prompt and a reactor's
// animation on the line stay in phase, and both sit on the same 10 ms grid.
//
// The monotonic clock and not the wall's, which steps when the machine's does -
// a spinner must not stall or double-step because ntp moved the hour. It is
// `tl::steady_clock`, the clock the loop's deadlines are in, so a tick converts
// to a due instant the poll timeout can be computed from.

#include "leshtl/clock.h"

#include <chrono>
#include <cstdint>

namespace lesh::ui {

inline constexpr std::uint64_t tick_ms = 10;

[[nodiscard]] inline std::uint64_t tick_of(tl::steady_clock::time_point at) noexcept {
	const auto ms =
		std::chrono::duration_cast<std::chrono::milliseconds>(at.time_since_epoch()).count();
	return static_cast<std::uint64_t>(ms) / tick_ms;
}

[[nodiscard]] inline std::uint64_t tick_now() noexcept { return tick_of(tl::steady_clock::now()); }

// The instant tick `tick` begins: the first `now` for which `tick_of(now)` is
// at least `tick`.
[[nodiscard]] inline tl::steady_clock::time_point instant_of_tick(std::uint64_t tick) noexcept {
	return tl::steady_clock::time_point{std::chrono::duration_cast<tl::steady_clock::duration>(
		std::chrono::milliseconds{static_cast<std::int64_t>(tick * tick_ms)})};
}

} // namespace lesh::ui
