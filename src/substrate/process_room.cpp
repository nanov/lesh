#include "substrate/process_room.h"

#include "leshtl/clock.h"

#include <algorithm>
#include <chrono>
#include <poll.h>
#include <sys/resource.h>

namespace lesh {

bool process_room::s_child = false;

namespace {
// Copied by a fork, which is how a child has what its parent left.
int g_left = process_room::kPatience;
bool g_gave_up = false;
tl::steady_clock::time_point g_waited_at{};
} // namespace

bool process_room::wait() noexcept {
	if (!_asked) {
		_asked = true;
		// This process alone fills a limit of one.
		rlimit most{};
		if (::getrlimit(RLIMIT_NPROC, &most) == 0 && most.rlim_cur <= 1)
			return false;
		// Slowly, or a chain of scripts would earn its next wait by starting up.
		const auto idle = std::chrono::duration_cast<std::chrono::milliseconds>(
			tl::steady_clock::now() - g_waited_at).count();
		g_left = !s_child && !g_gave_up
		             ? kPatience
		             : static_cast<int>(std::min<long long>(kPatience, g_left + idle / 16));
		g_gave_up = false;
	}
	const int now = std::min({_step, _most, g_left});
	if (now <= 0) {
		g_gave_up = true;
		return false;
	}
	// A wait a signal cut short counts whole: the end comes whatever arrives.
	(void)::poll(nullptr, 0, now);
	_most -= now;
	g_left -= now;
	g_waited_at = tl::steady_clock::now();
	_step = std::min(_step * 2, 200);
	return true;
}

} // namespace lesh
