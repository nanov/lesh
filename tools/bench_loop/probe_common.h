// Shared measurement layer for the event-loop probes (issue #115).
//
// THE POINT OF THIS FILE is fairness. Both paths under test - libuv and a
// hand-rolled kqueue loop - reach the same kernel calls, so any large gap is
// far more likely to be a harness artifact than a real difference (#115's own
// trap list says so). Everything that could differ *other than the loop
// implementation* is therefore hoisted here and shared verbatim:
//
//   * one clock, for both paths (and its own overhead is measured and printed,
//     so a reader can subtract it);
//   * one sample protocol, one warmup count, one sample count;
//   * one statistics function;
//   * one fd set - a real pty, a self-pipe, a cross-thread wakeup, a timer -
//     registered identically on both;
//   * one wait primitive (a spin on an atomic), so no condition variable's
//     wakeup cost lands inside a latency sample.
//
// The drivers in main.cpp are templates over the backend, so the two paths
// literally execute the same measurement code with a different loop underneath.

#ifndef LESH_TOOLS_BENCH_LOOP_PROBE_COMMON_H
#define LESH_TOOLS_BENCH_LOOP_PROBE_COMMON_H

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include <fcntl.h>
#include <termios.h>
#include <unistd.h>
#include <util.h> // openpty(3) on macOS/BSD

#include <mach/mach.h>
#include <pthread.h>
#include <pthread/qos.h>

namespace lesh::bench_loop {

// --------------------------------------------------------------------------
// The clock. One function, called from both paths and from inside every
// callback. steady_clock on this platform is a monotonic raw counter; what
// matters for the comparison is only that it is the same one on both sides.
// --------------------------------------------------------------------------
inline uint64_t now_ns() {
	return static_cast<uint64_t>(
		std::chrono::duration_cast<std::chrono::nanoseconds>(
			std::chrono::steady_clock::now().time_since_epoch())
			.count());
}

// Apple silicon schedules a thread that only makes syscalls onto an efficiency
// core at a low clock, and it does so *asymmetrically over the run* - the first
// timed loop in the process measured 13 us per non-blocking turn while a later
// loop doing strictly more work measured 0.86 us. That inversion appeared on
// BOTH backends, which is how it was identified as a harness artifact rather
// than a finding.
//
// Two fixes, applied identically to both paths:
//   * every thread that takes or serves a measurement declares
//     USER_INTERACTIVE, which is also what leshper's input path would be;
//   * the process spends a stretch of real work before the first timed loop,
//     and each per-iteration probe is run twice with only the second reported.
inline void pin_qos() {
	::pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
}

inline void cpu_relax() {
#if defined(__aarch64__) || defined(__arm64__)
	__asm__ __volatile__("yield" ::: "memory");
#elif defined(__x86_64__)
	__builtin_ia32_pause();
#else
	std::atomic_signal_fence(std::memory_order_seq_cst);
#endif
}

// Real work, long enough for the scheduler and the DVFS governor to settle,
// before anything is timed. Not a substitute for a per-probe warmup - it is the
// thing that stops the FIRST probe in the process from measuring the ramp.
inline void spin_warmup(unsigned ms) {
	const uint64_t until = now_ns() + static_cast<uint64_t>(ms) * 1000000ull;
	volatile uint64_t acc = 0;
	while (now_ns() < until)
		acc = acc + 1;
	(void)acc;
}

// --------------------------------------------------------------------------
// Statistics. Percentiles, not a mean: a dispatch path's tail is the number
// that decides whether a keystroke feels instant, and a mean hides it.
// --------------------------------------------------------------------------
struct stats {
	uint64_t n = 0;
	double min = 0, p50 = 0, p90 = 0, p99 = 0, max = 0, mean = 0;
};

inline stats summarize(std::vector<uint64_t>& samples) {
	stats s;
	if (samples.empty())
		return s;
	std::sort(samples.begin(), samples.end());
	const auto pick = [&](double q) -> double {
		const size_t i = static_cast<size_t>(q * static_cast<double>(samples.size() - 1) + 0.5);
		return static_cast<double>(samples[i]);
	};
	double sum = 0;
	for (const uint64_t v : samples)
		sum += static_cast<double>(v);
	s.n = samples.size();
	s.min = static_cast<double>(samples.front());
	s.max = static_cast<double>(samples.back());
	s.p50 = pick(0.50);
	s.p90 = pick(0.90);
	s.p99 = pick(0.99);
	s.mean = sum / static_cast<double>(samples.size());
	return s;
}

inline void row_header(const char* title) {
	std::printf("\n%s\n", title);
	std::printf("  %-36s %8s %9s %9s %9s %9s %9s\n",
	            "row", "n", "min", "p50", "p90", "p99", "max");
	std::printf("  %-36s %8s %9s %9s %9s %9s %9s\n",
	            "------------------------------------", "--------", "---------",
	            "---------", "---------", "---------", "---------");
}

inline void print_row(const char* label, const stats& s) {
	std::printf("  %-36s %8llu %9.0f %9.0f %9.0f %9.0f %9.0f\n", label,
	            static_cast<unsigned long long>(s.n), s.min, s.p50, s.p90, s.p99, s.max);
}

// --------------------------------------------------------------------------
// What fired, and when. The callbacks on both backends write into this and
// nothing else, so the publication cost is identical on both sides.
//
// The waiter spins on `fired`. A condition variable would put a futex wake
// inside every latency sample - the same cost on both paths, but large enough
// to swamp the thing being compared.
// --------------------------------------------------------------------------
enum class wake_kind : int { none = -1, tty = 0, sig = 1, async = 2, timer = 3, stop = 4 };

struct probe_state {
	std::atomic<uint64_t> fire_ns{0};
	std::atomic<int> fired{static_cast<int>(wake_kind::none)};
	std::atomic<uint64_t> callbacks{0};

	// Timer probe: the loop thread arms the timer from inside the async
	// callback (libuv timers are not thread-safe to arm from outside the loop
	// thread, so the hand-rolled path is made to do exactly the same thing).
	std::atomic<uint64_t> timer_armed_ns{0};
	std::atomic<uint64_t> timer_deadline_ns{0};
	std::atomic<unsigned> timer_request_ms{0};

	// Quiesce probe: the loop thread parks inside the async callback.
	std::atomic<bool> park_requested{false};
	std::atomic<bool> loop_parked{false};

	// Stream spelling only (uv_read_start): how long libuv spent between
	// noticing the fd was readable and handing us the bytes - its alloc
	// callback, its read(2), and its stream bookkeeping. Zero on every other
	// path, which is why it is reset per sample rather than left to leak into
	// the async row.
	std::atomic<uint64_t> stream_gap_ns{0};

	void arm_expectation() {
		stream_gap_ns.store(0, std::memory_order_relaxed);
		fired.store(static_cast<int>(wake_kind::none), std::memory_order_release);
	}

	// The timestamp `t` is taken on entry to the callback, so the number is
	// dispatch latency and not dispatch-plus-read. Publication, however, must
	// come AFTER the callback has drained its fd: publishing first lets the
	// driver arm and poke again while the callback is still reading, the drain
	// eats the new byte, and the loop never wakes again. Timestamp early,
	// publish late - on both backends, in the same order.
	void publish(wake_kind k, uint64_t t) {
		fire_ns.store(t, std::memory_order_relaxed);
		callbacks.fetch_add(1, std::memory_order_relaxed);
		fired.store(static_cast<int>(k), std::memory_order_release);
	}

	uint64_t await_fire() {
		while (fired.load(std::memory_order_acquire) == static_cast<int>(wake_kind::none))
			cpu_relax();
		return fire_ns.load(std::memory_order_relaxed);
	}
};

// --------------------------------------------------------------------------
// The fd set. leshper's loop owns a tty, a signal self-pipe, a worker-completion
// wakeup and one timer (spec A-3, A-4). The first two are real file descriptors
// and are created here once, so both backends watch the same kinds of object.
//
// The tty is a REAL pty, not a pipe standing in for one: a character device and
// a pipe take different paths into EVFILT_READ, and libuv's tty handling is not
// its pipe handling. The self-pipe is a real pipe, which is also what a
// signal-handler wakeup is in practice.
// --------------------------------------------------------------------------
struct fd_set_fixture {
	int pty_master = -1; // written by the driver thread
	int pty_slave = -1;  // watched by the loop
	int sig_read = -1;   // watched by the loop
	int sig_write = -1;  // written by the driver thread
	bool tty_is_pty = true;

	bool open_all(bool use_pipe_for_tty) {
		if (use_pipe_for_tty) {
			int p[2];
			if (::pipe(p) != 0)
				return false;
			pty_slave = p[0];
			pty_master = p[1];
			tty_is_pty = false;
		} else {
			if (::openpty(&pty_master, &pty_slave, nullptr, nullptr, nullptr) != 0)
				return false;
			// Raw, no echo: an echoing pty would bounce our probe byte back at
			// the writer and add a second wakeup nobody asked for.
			termios t{};
			if (::tcgetattr(pty_slave, &t) == 0) {
				::cfmakeraw(&t);
				t.c_cc[VMIN] = 1;
				t.c_cc[VTIME] = 0;
				::tcsetattr(pty_slave, TCSANOW, &t);
			}
			tty_is_pty = true;
		}
		int p[2];
		if (::pipe(p) != 0)
			return false;
		sig_read = p[0];
		sig_write = p[1];

		// Identical fd flags on both paths. libuv wants non-blocking fds under
		// uv_poll_t; giving the hand-rolled path anything else would be a
		// difference in the fixture rather than in the loop.
		for (const int fd : {pty_master, pty_slave, sig_read, sig_write})
			::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
		return true;
	}

	void close_all() {
		for (int* fd : {&pty_master, &pty_slave, &sig_read, &sig_write}) {
			if (*fd >= 0)
				::close(*fd);
			*fd = -1;
		}
	}

	void poke_tty() const {
		const char c = 'x';
		[[maybe_unused]] const ssize_t r = ::write(pty_master, &c, 1);
	}
	void poke_sig() const {
		const char c = 'S';
		[[maybe_unused]] const ssize_t r = ::write(sig_write, &c, 1);
	}
};

// Drain helper used by every read callback on both backends, so the post-
// timestamp work is byte-identical.
inline void drain_fd(int fd) {
	char buf[256];
	while (::read(fd, buf, sizeof buf) > 0) {
	}
}

// --------------------------------------------------------------------------
// Thread census. #91 requires the loop be quiescable at accept - every worker
// parked. A loop library that starts threads of its own, that we have no API to
// park, is a fact about the decision and not about latency, so it is measured
// rather than argued.
// --------------------------------------------------------------------------
inline unsigned live_thread_count() {
	thread_act_array_t list = nullptr;
	mach_msg_type_number_t count = 0;
	if (::task_threads(mach_task_self(), &list, &count) != KERN_SUCCESS)
		return 0;
	for (mach_msg_type_number_t i = 0; i < count; ++i)
		::mach_port_deallocate(mach_task_self(), list[i]);
	::vm_deallocate(mach_task_self(), reinterpret_cast<vm_address_t>(list),
	                count * sizeof(thread_act_t));
	return static_cast<unsigned>(count);
}

// --------------------------------------------------------------------------
// Run configuration. Shared by both backends by construction: the driver reads
// it once and hands the same struct to each.
// --------------------------------------------------------------------------
struct config {
	size_t samples = 20000;
	size_t warmup = 2000;
	size_t iters = 200000;   // per-iteration cost probe
	size_t quiesce_reps = 500;
	unsigned workers = 4;
	unsigned timer_ms = 1;
	unsigned task_us = 5;    // worker task granularity in the quiesce probe
	bool tty_as_pipe = false;
	bool handrolled_async_pipe = false;
	// Hand-rolled only: time the one-shot with a computed kevent() timeout, the
	// way libuv does, instead of an EVFILT_TIMER kernel timer object. The two
	// mechanisms get very different coalescing slack from XNU, so this decides
	// whether libuv's timer advantage is intrinsic or just a choice of lever.
	bool kq_timer_poll = false;
	// libuv only: register the tty and signal fds as streams (uv_tty_t /
	// uv_pipe_t + uv_read_start) instead of as uv_poll_t readiness watchers.
	bool uv_stream = false;
};

} // namespace lesh::bench_loop

#endif // LESH_TOOLS_BENCH_LOOP_PROBE_COMMON_H
