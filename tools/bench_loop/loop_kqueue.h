// The hand-rolled kqueue path (issue #115).
//
// Deliberately the smallest loop that does leshper's job and no more: one
// kqueue, five registrations (pty, signal self-pipe, cross-thread wakeup, stop
// wakeup, timer), a dispatch switch on udata. No handle lifecycle, no pending
// queue, no idle/prepare/check phases. That absence IS the thing being measured
// against libuv, so nothing is added here to make the two look alike.
//
// Two cross-thread wakeup mechanisms are implemented, because the honest
// comparison needs both: EVFILT_USER is what you would write by hand on a
// BSD-only loop, and a self-pipe write is what libuv's uv_async_send actually
// does on this platform. Selecting one does not change the number of
// registrations, so the fd set stays the same size either way.

#ifndef LESH_TOOLS_BENCH_LOOP_LOOP_KQUEUE_H
#define LESH_TOOLS_BENCH_LOOP_LOOP_KQUEUE_H

#include "probe_common.h"

#include <sys/event.h>
#include <sys/time.h>
#include <sys/types.h>

#include <cerrno>

namespace lesh::bench_loop {

class kqueue_loop {
public:
	static const char* name() { return "kqueue"; }

	bool open(probe_state& st, fd_set_fixture& fds, const config& cfg) {
		state_ = &st;
		fds_ = &fds;
		async_via_pipe_ = cfg.handrolled_async_pipe;
		timer_via_poll_ = cfg.kq_timer_poll;
		timer_ms_ = cfg.timer_ms;

		kq_ = ::kqueue();
		if (kq_ < 0)
			return false;

		if (async_via_pipe_) {
			int p[2];
			if (::pipe(p) != 0)
				return false;
			async_read_ = p[0];
			async_write_ = p[1];
			::fcntl(async_read_, F_SETFL, ::fcntl(async_read_, F_GETFL, 0) | O_NONBLOCK);
			::fcntl(async_write_, F_SETFL, ::fcntl(async_write_, F_GETFL, 0) | O_NONBLOCK);
		}

		struct kevent ch[5];
		int n = 0;
		EV_SET(&ch[n++], fds.pty_slave, EVFILT_READ, EV_ADD | EV_ENABLE, 0, 0, tag(wake_kind::tty));
		EV_SET(&ch[n++], fds.sig_read, EVFILT_READ, EV_ADD | EV_ENABLE, 0, 0, tag(wake_kind::sig));
		if (async_via_pipe_)
			EV_SET(&ch[n++], async_read_, EVFILT_READ, EV_ADD | EV_ENABLE, 0, 0, tag(wake_kind::async));
		else
			EV_SET(&ch[n++], kAsyncIdent, EVFILT_USER, EV_ADD | EV_ENABLE | EV_CLEAR, 0, 0,
			       tag(wake_kind::async));
		EV_SET(&ch[n++], kStopIdent, EVFILT_USER, EV_ADD | EV_ENABLE | EV_CLEAR, 0, 0,
		       tag(wake_kind::stop));
		// The background timer: present in every probe so the fd set is the
		// shape leshper needs (~4 plus the stop lever), armed long so it
		// contributes a poll wakeup roughly once a second on both paths.
		// Tagged `none`: the background tick must not publish, because libuv's
		// background tick does not either. An asymmetry here would show up as a
		// stray sub-deadline timer sample on one path only.
		EV_SET(&ch[n++], kTimerIdent, EVFILT_TIMER, EV_ADD | EV_ENABLE, 0, kIdleTimerMs,
		       tag(wake_kind::none));
		if (::kevent(kq_, ch, n, nullptr, 0, nullptr) < 0)
			return false;
		return true;
	}

	void close() {
		if (kq_ >= 0)
			::close(kq_);
		kq_ = -1;
		if (async_read_ >= 0)
			::close(async_read_);
		if (async_write_ >= 0)
			::close(async_write_);
		async_read_ = async_write_ = -1;
	}

	// ---- one turn of the loop -------------------------------------------
	// poll_nowait / poll_blocking are the per-iteration cost probe's unit. The
	// libuv side offers exactly the same two entry points.

	void poll_nowait() {
		const timespec ts{0, 0};
		turn(&ts);
	}

	void poll_blocking() { turn(nullptr); }

	// The syscall and nothing else - no dispatch, no callback. Used only to
	// establish the floor the two loops are measured against.
	void poll_syscall_only_nowait() {
		struct kevent evs[8];
		const timespec ts{0, 0};
		(void)::kevent(kq_, nullptr, 0, evs, 8, &ts);
	}

	// ---- loop-thread body ------------------------------------------------
	void run_forever() {
		// Deliberately not resetting stop_ here: a request_stop() that lands
		// before the loop thread is scheduled must still be seen, or shutdown
		// hangs on a race that only shows up on a loaded machine.
		while (!stop_.load(std::memory_order_relaxed))
			turn(nullptr);
	}

	// ---- levers, all callable from another thread -------------------------
	void wake_async() {
		if (async_via_pipe_) {
			const char c = 'A';
			[[maybe_unused]] const ssize_t r = ::write(async_write_, &c, 1);
		} else {
			struct kevent ch;
			EV_SET(&ch, kAsyncIdent, EVFILT_USER, 0, NOTE_TRIGGER, 0, tag(wake_kind::async));
			::kevent(kq_, &ch, 1, nullptr, 0, nullptr);
		}
	}

	void request_stop() {
		stop_.store(true, std::memory_order_relaxed);
		struct kevent ch;
		EV_SET(&ch, kStopIdent, EVFILT_USER, 0, NOTE_TRIGGER, 0, tag(wake_kind::stop));
		::kevent(kq_, &ch, 1, nullptr, 0, nullptr);
	}

	// Armed from the loop thread only - see probe_common.h. The kernel timer is
	// the hand-rolled path's whole timer implementation; libuv's is a userspace
	// heap that sets the poll timeout. Measuring overshoot against the same
	// deadline is the only way to compare them without picking a favourite.
	void arm_timer_once(unsigned ms) {
		if (timer_via_poll_) {
			// libuv's mechanism: keep the deadline in userspace and let it
			// shorten the poll timeout. Loop-thread only, so a plain member.
			poll_deadline_ns_ = now_ns() + static_cast<uint64_t>(ms) * 1000000ull;
			return;
		}
		struct kevent ch;
		EV_SET(&ch, kOneShotIdent, EVFILT_TIMER, EV_ADD | EV_ENABLE | EV_ONESHOT, 0, ms,
		       tag(wake_kind::timer));
		::kevent(kq_, &ch, 1, nullptr, 0, nullptr);
	}

private:
	static constexpr uintptr_t kAsyncIdent = 1;
	static constexpr uintptr_t kStopIdent = 2;
	static constexpr uintptr_t kTimerIdent = 3;
	static constexpr uintptr_t kOneShotIdent = 4;
	static constexpr int64_t kIdleTimerMs = 1000;

	static void* tag(wake_kind k) {
		return reinterpret_cast<void*>(static_cast<uintptr_t>(static_cast<int>(k)) + 1);
	}
	static wake_kind untag(void* p) {
		return static_cast<wake_kind>(static_cast<int>(reinterpret_cast<uintptr_t>(p)) - 1);
	}

	void turn(const timespec* ts) {
		timespec computed;
		if (timer_via_poll_ && poll_deadline_ns_ != 0) {
			const uint64_t now = now_ns();
			uint64_t rem = poll_deadline_ns_ > now ? poll_deadline_ns_ - now : 0;
			// A caller-supplied timeout still wins if it is shorter, so
			// poll_nowait stays non-blocking in this mode too.
			if (ts != nullptr) {
				const uint64_t given =
					static_cast<uint64_t>(ts->tv_sec) * 1000000000ull +
					static_cast<uint64_t>(ts->tv_nsec);
				if (given < rem)
					rem = given;
			}
			computed.tv_sec = static_cast<time_t>(rem / 1000000000ull);
			computed.tv_nsec = static_cast<long>(rem % 1000000000ull);
			ts = &computed;
		}
		struct kevent evs[8];
		const int n = ::kevent(kq_, nullptr, 0, evs, 8, ts);
		if (timer_via_poll_ && poll_deadline_ns_ != 0) {
			const uint64_t t = now_ns();
			if (t >= poll_deadline_ns_) {
				poll_deadline_ns_ = 0;
				if (state_->timer_deadline_ns.load(std::memory_order_acquire) != 0)
					state_->publish(wake_kind::timer, t);
			}
		}
		if (n <= 0)
			return;
		const uint64_t t = now_ns();
		for (int i = 0; i < n; ++i)
			dispatch(untag(evs[i].udata), t);
	}

	void dispatch(wake_kind k, uint64_t t) {
		switch (k) {
			case wake_kind::tty:
				drain_fd(fds_->pty_slave);
				state_->publish(wake_kind::tty, t);
				break;
			case wake_kind::sig:
				drain_fd(fds_->sig_read);
				state_->publish(wake_kind::sig, t);
				break;
			case wake_kind::async:
				if (async_via_pipe_)
					drain_fd(async_read_);
				on_async(t);
				break;
			case wake_kind::timer:
				// The background 1s tick and the one-shot both land here; only
				// a run that asked for a one-shot is measuring a timer.
				if (state_->timer_deadline_ns.load(std::memory_order_acquire) != 0)
					state_->publish(wake_kind::timer, t);
				break;
			case wake_kind::stop:
			case wake_kind::none:
				break;
		}
	}

	// Identical body to the libuv async callback: arm a timer if one was
	// requested, park if a park was requested, otherwise just publish.
	void on_async(uint64_t t) {
		const unsigned ms = state_->timer_request_ms.exchange(0, std::memory_order_acq_rel);
		if (ms != 0) {
			const uint64_t armed = now_ns();
			state_->timer_armed_ns.store(armed, std::memory_order_relaxed);
			state_->timer_deadline_ns.store(armed + uint64_t(ms) * 1000000ull,
			                                std::memory_order_release);
			arm_timer_once(ms);
			return;
		}
		state_->publish(wake_kind::async, t);
		if (state_->park_requested.load(std::memory_order_acquire)) {
			state_->loop_parked.store(true, std::memory_order_release);
			while (state_->park_requested.load(std::memory_order_acquire))
				cpu_relax();
			state_->loop_parked.store(false, std::memory_order_release);
		}
	}

	probe_state* state_ = nullptr;
	fd_set_fixture* fds_ = nullptr;
	int kq_ = -1;
	int async_read_ = -1;
	int async_write_ = -1;
	bool async_via_pipe_ = false;
	bool timer_via_poll_ = false;
	uint64_t poll_deadline_ns_ = 0; // loop thread only
	unsigned timer_ms_ = 1;
	std::atomic<bool> stop_{false};
};

} // namespace lesh::bench_loop

#endif // LESH_TOOLS_BENCH_LOOP_LOOP_KQUEUE_H
