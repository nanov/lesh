#pragma once

// THE MONOTONIC CLOCK, without libc++ (#350 stage 6d, ADR-0019).
//
// `std::chrono::steady_clock::now()` is the one chrono function that is not in
// a header: it is an import from libc++.dylib. `tl::steady_clock` is a drop-in
// with the same member types - its `time_point` IS
// `std::chrono::steady_clock::time_point` - and a `now()` over `clock_gettime`,
// which lesh already imports from libSystem.
//
// THE SAME CLOCK AS libc++'s, not merely a monotonic one. Tests and callers
// still take `std::chrono::steady_clock::now()` and hand it to lesh, and the two
// must agree on the epoch: libc++ reads CLOCK_MONOTONIC_RAW on Apple platforms
// (stops while the machine sleeps) and CLOCK_MONOTONIC elsewhere, and so does
// this. `LeshtlClock.AgreesWithTheLibraryClock` holds them together.

#include <chrono>
#include <cstdint>

#include <time.h>

namespace lesh::tl {

struct steady_clock {
	using duration = std::chrono::steady_clock::duration;
	using rep = duration::rep;
	using period = duration::period;
	using time_point = std::chrono::steady_clock::time_point;
	static constexpr bool is_steady = true;

	[[nodiscard]] static time_point now() noexcept {
#if defined(__APPLE__)
		constexpr clockid_t source = CLOCK_MONOTONIC_RAW;
#else
		constexpr clockid_t source = CLOCK_MONOTONIC;
#endif
		timespec at{};
		::clock_gettime(source, &at);
		return time_point{std::chrono::duration_cast<duration>(
		    std::chrono::seconds{at.tv_sec} + std::chrono::nanoseconds{at.tv_nsec})};
	}
};

} // namespace lesh::tl
