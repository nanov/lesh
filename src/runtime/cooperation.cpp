#include "runtime/cooperation.h"

#include <algorithm>
#include <array>

#include <poll.h>
#include <sys/wait.h>

namespace lesh::runtime {
namespace {

// The empty body, and the only implementation of `cooperation` that ships in
// this ticket. Local to this translation unit on purpose - see the note on
// `noop_cooperation`.
class noop_cooperation_impl final : public cooperation {
public:
	void on_command_boundary() noexcept override {}

	// AND THIS ONE IS NOT EMPTY: cooperating with nobody about a child is
	// `::waitpid` itself. The verb exists so that an interactive host can park a
	// fiber instead of blocking a thread; a shell with no host blocks, which is
	// what every shell in this tree did before #208 and what every non-interactive
	// one still does, through one indirect call into the same syscall.
	pid_t wait_child(pid_t pid, int flags, int* status) noexcept override {
		return ::waitpid(pid, status, flags);
	}

	// AND THIS ONE *IS* EMPTY (#209). Cooperating with nobody about a descriptor
	// is having nothing to say before the read; the `::read` that follows blocks,
	// which is what every shell in this tree did before #209 and what every
	// non-interactive one still does. One indirect call to a `return`.
	void await_readable(int) noexcept override {}

	// AND THIS ONE IS A SLEEP (#179) THAT A DESCRIPTOR MAY END (#217).
	// Cooperating with nobody about time is waiting it out on this stack. `poll`
	// rather than `nanosleep`, because `poll` is never restarted under
	// `SA_RESTART` on either platform: a caught signal ends it with EINTR, which
	// is the wake the caller checks its interrupt state on - and because `poll`
	// is also the thing that waits on descriptors. The answer is not reported -
	// see the verb.
	void await_deadline(int ms, std::span<const int> wake_on) noexcept override {
		std::array<struct pollfd, kMaxWakeDescriptors> set{};
		nfds_t count = 0;
		for (const int fd : wake_on.first(std::min(wake_on.size(), set.size()))) {
			if (fd < 0)
				continue;
			set[count].fd = fd;
			set[count].events = POLLIN;
			++count;
		}
		(void)::poll(count != 0 ? set.data() : nullptr, count, ms < 0 ? -1 : ms);
	}
};

} // namespace

cooperation& noop_cooperation() noexcept {
	// FUNCTION-LOCAL AND STATIC: no static initialisation order to reason about,
	// and nothing to free at exit, which is ADR-0007's "everything has an owner"
	// answered by there being nothing to own. The thread-safe-init guard costs an
	// atomic load per CALL to this function, and the only caller is
	// `shell_state`'s default member initialiser - once per shell state, never at
	// a command boundary.
	static noop_cooperation_impl instance;
	return instance;
}

} // namespace lesh::runtime
