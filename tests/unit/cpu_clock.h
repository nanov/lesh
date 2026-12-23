#pragma once

#include <chrono>

#include <time.h>

namespace lesh::testing {

// THE CPU TIME OF THE CALLING THREAD, for a test that bounds what something
// COSTS ("quadratic again"): the machine being busy with other work does not
// count (#443). A test that something ENDS takes the ordinary clock and a bound
// no busy machine reaches.
struct thread_cpu_clock {
	using duration = std::chrono::nanoseconds;
	using rep = duration::rep;
	using period = duration::period;
	using time_point = std::chrono::time_point<thread_cpu_clock>;
	static constexpr bool is_steady = true;

	[[nodiscard]] static time_point now() noexcept {
		timespec at{};
		(void)::clock_gettime(CLOCK_THREAD_CPUTIME_ID, &at);
		return time_point{std::chrono::seconds{at.tv_sec} + std::chrono::nanoseconds{at.tv_nsec}};
	}
};

} // namespace lesh::testing
