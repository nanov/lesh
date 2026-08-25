// The event-loop probes: libuv against a hand-rolled kqueue loop. Issue #115.
//
// This target produces NUMBERS, not a decision. The decision returns to the map
// with them.
//
// Build:
//   cmake --preset release && cmake --build --preset release -j8 --target lesh_bench_loop
// Run (all probes, both backends):
//   ./build/release/tools/bench_loop/lesh_bench_loop
//
// Latency numbers are only meaningful on an idle machine and only from a
// Release build. The tool prints the build configuration it was compiled in and
// says so out loud when it is the wrong one, because a remembered number from
// the wrong binary is how four tickets on this map opened with a stale
// headline.
//
// -------------------------------------------------------------------------
// WHY THE TWO PATHS ARE COMPARABLE
//
// Every driver below is a template over the backend. Both backends are handed
// the same fd_set_fixture, the same probe_state, the same config, the same
// warmup and sample counts, and the same clock. The sample protocol - arm the
// expectation, timestamp, poke, spin until the callback publishes - lives in
// one place and runs unchanged over both. The callback bodies are the same
// statements in the same order on both sides: timestamp first, publish, then
// drain.
//
// The differences that remain are the ones actually under test, and they are
// named in the output so nobody has to reverse-engineer them:
//   * libuv's turn does timer-heap, pending-queue and idle/prepare/check
//     bookkeeping around the same kevent() the hand-rolled path makes bare;
//   * libuv's timer is a userspace heap that sets the poll timeout, the
//     hand-rolled timer is EVFILT_TIMER in the kernel;
//   * uv_async_send is a self-pipe write on this platform, so the hand-rolled
//     path is measured with BOTH an EVFILT_USER wakeup (what you would write)
//     and a self-pipe wakeup (what libuv does), and both rows are printed.

#include "probe_common.h"

#include "loop_kqueue.h"
#include "loop_uv.h"

#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace lesh::bench_loop {
namespace {

// --------------------------------------------------------------------------
// A loop running on its own thread, with the fixture it watches. Both backends
// are driven through this identically.
// --------------------------------------------------------------------------
template <typename Backend>
struct running_loop {
	probe_state st;
	fd_set_fixture fds;
	Backend backend;
	std::thread thread;
	bool ok = false;

	explicit running_loop(const config& cfg) {
		ok = fds.open_all(cfg.tty_as_pipe) && backend.open(st, fds, cfg);
		if (!ok)
			return;
		thread = std::thread([this] {
			pin_qos();
			backend.run_forever();
		});
	}

	~running_loop() {
		if (thread.joinable()) {
			backend.request_stop();
			thread.join();
		}
		if (ok)
			backend.close();
		fds.close_all();
	}
};

// One sample: arm, timestamp, poke, spin until the callback publishes. Shared
// by every wake row on both backends.
template <typename Poke>
uint64_t one_wake_sample(probe_state& st, Poke&& poke) {
	st.arm_expectation();
	const uint64_t t0 = now_ns();
	poke();
	const uint64_t t1 = st.await_fire();
	return t1 > t0 ? t1 - t0 : 0;
}

// `in_hand`, when supplied, collects the SAME samples measured to a later
// instant: wake -> libuv's read callback, i.e. bytes actually delivered. It is
// only meaningful under the stream spelling; on every other path the gap is
// zero and the two series are identical.
template <typename Poke>
stats measure_wake(probe_state& st, const config& cfg, Poke&& poke,
                   std::vector<uint64_t>* in_hand = nullptr) {
	for (size_t i = 0; i < cfg.warmup; ++i)
		(void)one_wake_sample(st, poke);
	std::vector<uint64_t> samples;
	samples.reserve(cfg.samples);
	if (in_hand)
		in_hand->reserve(cfg.samples);
	for (size_t i = 0; i < cfg.samples; ++i) {
		const uint64_t s = one_wake_sample(st, poke);
		samples.push_back(s);
		if (in_hand)
			in_hand->push_back(s + st.stream_gap_ns.load(std::memory_order_relaxed));
	}
	return summarize(samples);
}

// --------------------------------------------------------------------------
// Probe 1a: wake-to-callback latency, for the three wake sources leshper has.
// --------------------------------------------------------------------------
// `stream_rows` adds, for each fd-backed source, a second row measured to the
// instant libuv handed over the bytes. Readiness and read-completion are not the
// same instant, and quoting one path's readiness against another's data-in-hand
// is exactly the artifact #115 warns about - so both are printed and neither is
// called "the" number.
template <typename Backend>
void probe_wake(const config& cfg, const char* label, bool stream_rows = false) {
	running_loop<Backend> rl(cfg);
	if (!rl.ok) {
		std::printf("  %-36s FAILED to open\n", label);
		return;
	}
	char row[96];
	const bool pty = rl.fds.tty_is_pty;

	{
		std::vector<uint64_t> in_hand;
		std::snprintf(row, sizeof row, "%s / tty %s", label, pty ? "(pty)" : "(pipe)");
		print_row(row, measure_wake(rl.st, cfg, [&] { rl.fds.poke_tty(); },
		                            stream_rows ? &in_hand : nullptr));
		if (stream_rows) {
			std::snprintf(row, sizeof row, "%s / tty, data in hand", label);
			print_row(row, summarize(in_hand));
		}
	}
	{
		std::vector<uint64_t> in_hand;
		std::snprintf(row, sizeof row, "%s / signal self-pipe", label);
		print_row(row, measure_wake(rl.st, cfg, [&] { rl.fds.poke_sig(); },
		                            stream_rows ? &in_hand : nullptr));
		if (stream_rows) {
			std::snprintf(row, sizeof row, "%s / signal, data in hand", label);
			print_row(row, summarize(in_hand));
		}
	}
	// The wakeup is a uv_async_t in both libuv spellings, so this row is a
	// control: it should match the uv_poll_t run. If it does not, the harness
	// moved, not the loop.
	std::snprintf(row, sizeof row, "%s / worker wakeup", label);
	print_row(row, measure_wake(rl.st, cfg, [&] { rl.backend.wake_async(); }));
}

// --------------------------------------------------------------------------
// Probe 1b: timer overshoot. The timer is armed from inside the loop thread on
// both paths (libuv timers may only be armed there, so the hand-rolled path is
// made to do the same rather than being given a shortcut). The number is how
// late the callback ran against `arm time + N ms` - the deadline a CALLER
// asked for, which is what a debounce cares about.
//
// A known asymmetry, reported rather than hidden: uv_timer_start computes its
// deadline from loop->time, a cached clock refreshed once per loop iteration
// and NOT refreshed by uv_timer_start itself. If the loop had been blocked in
// io_poll for a while, that cache is stale and the timer fires EARLY in wall-
// clock terms. The hand-rolled EVFILT_TIMER is armed against the kernel's
// current time and cannot do this. So the `early` column below is not noise: it
// counts samples where the callback beat the deadline the caller asked for, and
// a non-zero count on the libuv row is that cache showing through. Early
// samples are excluded from the percentiles - an early fire is not a small
// overshoot, it is a different defect.
// --------------------------------------------------------------------------
template <typename Backend>
void probe_timer(const config& cfg, const char* label) {
	running_loop<Backend> rl(cfg);
	if (!rl.ok) {
		std::printf("  %-36s FAILED to open\n", label);
		return;
	}
	const size_t reps = std::min<size_t>(cfg.samples, 2000);
	std::vector<uint64_t> samples;
	samples.reserve(reps);
	size_t early = 0;
	for (size_t i = 0; i < reps + 50; ++i) {
		rl.st.timer_deadline_ns.store(0, std::memory_order_release);
		rl.st.arm_expectation();
		rl.st.timer_request_ms.store(cfg.timer_ms, std::memory_order_release);
		rl.backend.wake_async();
		const uint64_t fire = rl.st.await_fire();
		const uint64_t deadline = rl.st.timer_deadline_ns.load(std::memory_order_acquire);
		rl.st.timer_deadline_ns.store(0, std::memory_order_release);
		if (i < 50 || deadline == 0)
			continue; // warmup
		if (fire < deadline) {
			++early;
			continue;
		}
		samples.push_back(fire - deadline);
	}
	char row[96];
	std::snprintf(row, sizeof row, "%s / %ums timer overshoot", label, cfg.timer_ms);
	print_row(row, summarize(samples));
	std::printf("  %-36s %8s fired EARLY (before the requested deadline): %zu of %zu\n", "", "",
	            early, reps);
}

// --------------------------------------------------------------------------
// Probe 1c: per-iteration cost. Single-threaded, no handshake, no other thread
// to wake - this is the loop's own bookkeeping and nothing else.
//
//   idle  : one turn with nothing ready and a zero timeout.
//   ready : one poke plus one turn that dispatches it. The poke is a write(2)
//           and appears identically on both paths; the `poke only` row below
//           gives its cost so it can be subtracted.
// --------------------------------------------------------------------------
void iteration_header() {
	std::printf("\ndispatch: per-iteration cost, single-threaded, no handshake\n");
	std::printf("  %-36s %10s %14s\n", "row", "turns", "ns/turn");
	std::printf("  %-36s %10s %14s\n", "------------------------------------", "----------",
	            "--------------");
}

void iteration_row(const char* label, size_t n, uint64_t elapsed) {
	std::printf("  %-36s %10zu %14.1f\n", label, n, double(elapsed) / double(n));
}

// Each loop is run twice and only the second is reported: on this platform the
// first timed loop in a process measures the frequency ramp, not the work. See
// pin_qos() in probe_common.h.
template <typename Body>
uint64_t timed_twice(size_t n, Body&& body) {
	uint64_t elapsed = 0;
	for (int pass = 0; pass < 2; ++pass) {
		const uint64_t t0 = now_ns();
		for (size_t i = 0; i < n; ++i)
			body();
		elapsed = now_ns() - t0;
	}
	return elapsed;
}

template <typename Backend>
void probe_iteration(const config& cfg, const char* label) {
	probe_state st;
	fd_set_fixture fds;
	Backend backend;
	if (!fds.open_all(cfg.tty_as_pipe) || !backend.open(st, fds, cfg)) {
		std::printf("  %-36s FAILED to open\n", label);
		return;
	}

	const size_t n = cfg.iters;
	char row[96];

	const uint64_t idle = timed_twice(n, [&] { backend.poll_nowait(); });
	std::snprintf(row, sizeof row, "%s / idle turn", label);
	iteration_row(row, n, idle);

	const uint64_t ready = timed_twice(n, [&] {
		fds.poke_sig();
		backend.poll_nowait();
	});
	std::snprintf(row, sizeof row, "%s / turn + 1 ready fd", label);
	iteration_row(row, n, ready);

	backend.close();
	fds.close_all();
}

// The floor. A bare kqueue with the same five registrations and no loop at all
// around it, so the two backends' rows can be read as "floor plus bookkeeping"
// instead of as raw numbers.
//
// This row exists because of what it turned up. On this machine a kevent() with
// NOTHING ready and a zero timeout costs ~13 us, while a kevent() that has an
// event to return costs ~0.6 us - Darwin puts the thread through a scheduler
// yield on the empty path, and under load the reschedule is the whole 13 us.
// Both backends inherit it identically. Without this row the `idle turn` numbers
// read as a loop costing 13 us per iteration, which is exactly the harness
// artifact #115 warned about; with it they read as the syscall floor plus
// roughly nothing, which is the truth.
void probe_syscall_floor(const config& cfg) {
	probe_state st;
	fd_set_fixture fds;
	kqueue_loop bare;
	if (!fds.open_all(cfg.tty_as_pipe) || !bare.open(st, fds, cfg))
		return;
	// Reach the same kqueue the hand-rolled loop uses, but time only the
	// syscall: no dispatch switch, no callback, no publish.
	const uint64_t idle = timed_twice(cfg.iters, [&] { bare.poll_syscall_only_nowait(); });
	iteration_row("(bare kevent, nothing ready)", cfg.iters, idle);
	bare.close();
	fds.close_all();
}

// The `turn + 1 ready fd` row contains one write(2), because an fd only becomes
// ready if something writes to it. That write is identical on both paths, so it
// cancels out of the comparison - but it is not free, and this row says how much
// of the number it is.
void probe_poke_baseline(const config& cfg) {
	fd_set_fixture fds;
	if (!fds.open_all(cfg.tty_as_pipe))
		return;
	const uint64_t elapsed = timed_twice(cfg.iters, [&] {
		fds.poke_sig();
		drain_fd(fds.sig_read);
	});
	iteration_row("(poke+drain only, no loop)", cfg.iters, elapsed);
	fds.close_all();
}

// --------------------------------------------------------------------------
// Probe 2: fork-quiesce cost.
//
// #91's requirement: at accept, every worker is parked and the loop thread is
// not mid-poll, so the child of a fork sees an effectively single-threaded
// world. The cost decomposes into two parts, and reporting them separately is
// the whole point - one part is backend-dependent and one is not:
//
//   loop park : from the quiesce request to the loop thread being out of poll
//               and parked. THIS is the backend's contribution.
//   pool park : from the same request to all K workers parked. Bounded below by
//               the task granularity, and identical on both paths by
//               construction, because the worker pool is ours either way.
//
// Resume is measured to the point where every thread has left the park barrier.
// Not to the point where the loop thread is provably back inside kevent(),
// which is not observable without another wake - the same definition applies to
// both paths.
// --------------------------------------------------------------------------
struct worker_pool {
	std::atomic<bool> park_requested{false};
	std::atomic<bool> stop{false};
	std::atomic<unsigned> parked{0};
	std::vector<std::thread> threads;
	unsigned task_us = 5;

	void start(unsigned n, unsigned us) {
		task_us = us;
		for (unsigned i = 0; i < n; ++i)
			threads.emplace_back([this] {
				pin_qos();
				body();
			});
	}

	void body() {
		while (!stop.load(std::memory_order_relaxed)) {
			const uint64_t until = now_ns() + uint64_t(task_us) * 1000ull;
			while (now_ns() < until)
				cpu_relax();
			if (park_requested.load(std::memory_order_acquire)) {
				parked.fetch_add(1, std::memory_order_acq_rel);
				while (park_requested.load(std::memory_order_acquire) &&
				       !stop.load(std::memory_order_relaxed))
					cpu_relax();
				parked.fetch_sub(1, std::memory_order_acq_rel);
			}
		}
	}

	void shutdown() {
		stop.store(true, std::memory_order_relaxed);
		park_requested.store(false, std::memory_order_release);
		for (auto& t : threads)
			t.join();
		threads.clear();
	}
};

template <typename Backend>
void probe_quiesce(const config& cfg, const char* label) {
	running_loop<Backend> rl(cfg);
	if (!rl.ok) {
		std::printf("  %-36s FAILED to open\n", label);
		return;
	}
	worker_pool pool;
	pool.start(cfg.workers, cfg.task_us);

	std::vector<uint64_t> loop_park, pool_park, resume;
	loop_park.reserve(cfg.quiesce_reps);
	pool_park.reserve(cfg.quiesce_reps);
	resume.reserve(cfg.quiesce_reps);

	const size_t warm = std::min<size_t>(cfg.quiesce_reps / 10 + 1, 50);
	for (size_t i = 0; i < cfg.quiesce_reps + warm; ++i) {
		const uint64_t t0 = now_ns();
		rl.st.park_requested.store(true, std::memory_order_release);
		pool.park_requested.store(true, std::memory_order_release);
		rl.backend.wake_async();

		while (!rl.st.loop_parked.load(std::memory_order_acquire))
			cpu_relax();
		const uint64_t t_loop = now_ns();
		while (pool.parked.load(std::memory_order_acquire) != cfg.workers)
			cpu_relax();
		const uint64_t t_pool = now_ns();

		// A fork() would happen here. Nothing is forked in the probe: the cost
		// being measured is reaching and leaving the state, not fork itself.

		const uint64_t t2 = now_ns();
		rl.st.park_requested.store(false, std::memory_order_release);
		pool.park_requested.store(false, std::memory_order_release);
		while (rl.st.loop_parked.load(std::memory_order_acquire) ||
		       pool.parked.load(std::memory_order_acquire) != 0)
			cpu_relax();
		const uint64_t t3 = now_ns();

		if (i < warm)
			continue;
		loop_park.push_back(t_loop - t0);
		pool_park.push_back(t_pool - t0);
		resume.push_back(t3 - t2);
	}
	pool.shutdown();

	char row[96];
	std::snprintf(row, sizeof row, "%s / loop park", label);
	print_row(row, summarize(loop_park));
	std::snprintf(row, sizeof row, "%s / +%u workers parked", label, cfg.workers);
	print_row(row, summarize(pool_park));
	std::snprintf(row, sizeof row, "%s / resume all", label);
	print_row(row, summarize(resume));
}

// --------------------------------------------------------------------------
// Probe 3: the thread census.
//
// Not a latency number - a structural fact #91 asked for. libuv owns a process-
// global threadpool (UV_THREADPOOL_SIZE, default 4) with no public API to park
// or join it. This probe establishes when those threads come into existence and
// whether they ever go away, because "quiescable at accept" is a claim about
// every thread in the process and not only about ours.
// --------------------------------------------------------------------------
void probe_threads(const config& cfg) {
	std::printf("\nthread census - #91 wants every thread parked at accept\n");
	std::printf("  %-52s %s\n", "point", "live threads");
	std::printf("  %-52s %s\n", "----------------------------------------------------",
	            "------------");
	const auto say = [](const char* what, unsigned n) {
		std::printf("  %-52s %12u\n", what, n);
	};
	say("process baseline (main thread only)", live_thread_count());

	{
		probe_state st;
		fd_set_fixture fds;
		kqueue_loop k;
		fds.open_all(cfg.tty_as_pipe);
		k.open(st, fds, cfg);
		say("hand-rolled: kqueue open, 5 registrations", live_thread_count());
		k.poll_nowait();
		say("hand-rolled: after a loop turn", live_thread_count());
		k.close();
		fds.close_all();
	}
	{
		probe_state st;
		fd_set_fixture fds;
		uv_loop_backend u;
		fds.open_all(cfg.tty_as_pipe);
		u.open(st, fds, cfg);
		say("libuv: uv_loop_init + handles registered", live_thread_count());
		u.poll_nowait();
		say("libuv: after a loop turn", live_thread_count());

		// One threadpool request, which is what actually spawns them. leshper
		// would hit this through any uv_fs_*, uv_getaddrinfo or uv_queue_work.
		struct req_t {
			uv_work_t w{};
			std::atomic<bool> done{false};
		} req;
		req.w.data = &req;
		uv_queue_work(
			u.loop_for_probe(), &req.w, [](uv_work_t*) {},
			[](uv_work_t* w, int) { static_cast<req_t*>(w->data)->done.store(true); });
		while (!req.done.load())
			u.poll_blocking();
		say("libuv: after ONE uv_queue_work completes", live_thread_count());
		u.close();
		fds.close_all();
		say("libuv: after uv_loop_close", live_thread_count());
	}
	std::printf("\n  libuv exposes uv_loop_fork() (post-fork repair) but no API to park or\n"
	            "  join the threadpool; UV_THREADPOOL_SIZE only sizes it. #91 requires quiet\n"
	            "  BEFORE the fork, which uv_loop_fork() does not provide.\n");
}

// --------------------------------------------------------------------------

void clock_overhead(const config& cfg) {
	const size_t n = cfg.iters;
	volatile uint64_t sink = 0;
	for (size_t i = 0; i < n / 10; ++i)
		sink = now_ns();
	const uint64_t t0 = now_ns();
	for (size_t i = 0; i < n; ++i)
		sink = now_ns();
	const uint64_t elapsed = now_ns() - t0;
	(void)sink;
	std::printf("clock: steady_clock, %.1f ns per call (subtract from any row below)\n",
	            double(elapsed) / double(n));
}

bool arg_num(const char* a, const char* key, size_t& out) {
	const size_t klen = std::strlen(key);
	if (std::strncmp(a, key, klen) != 0)
		return false;
	out = static_cast<size_t>(std::strtoull(a + klen, nullptr, 10));
	return true;
}

void usage() {
	std::printf(
		"usage: lesh_bench_loop [options]\n"
		"  --probe=dispatch|wake|timer|iter|quiesce|threads|all   (default all)\n"
		"                dispatch = wake + timer + iter\n"
		"  --backend=uv|kqueue|both               (default both)\n"
		"  --samples=N   wake-latency samples per row     (default 20000)\n"
		"  --warmup=N    discarded samples per row        (default 2000)\n"
		"  --iters=N     per-iteration-cost iterations    (default 200000)\n"
		"  --quiesce=N   quiesce/resume repetitions       (default 500)\n"
		"  --workers=N   worker threads in the quiesce probe (default 4)\n"
		"  --timer-ms=N  one-shot timer deadline          (default 1)\n"
		"  --task-us=N   worker task granularity          (default 5)\n"
		"  --tty-as-pipe use a pipe instead of a real pty for the tty fd\n"
		"  --async-pipe  hand-rolled wakeup via self-pipe as well as EVFILT_USER\n"
		"  --uv-stream   libuv reads the tty and signal fds with uv_read_start\n"
		"                (uv_tty_t / uv_pipe_t) instead of uv_poll_t readiness.\n"
		"                The dispatch probe runs BOTH spellings regardless; this\n"
		"                flag forces the stream shape for the other probes too.\n");
}

} // namespace
} // namespace lesh::bench_loop

int main(int argc, char** argv) {
	using namespace lesh::bench_loop;

	pin_qos();
	// Line-buffered even when redirected: an official run takes minutes, and
	// rows already measured should survive whatever happens to the rest.
	::setvbuf(stdout, nullptr, _IOLBF, 0);

	config cfg;
	std::string probe = "all";
	std::string backend = "both";
	size_t v = 0;

	for (int i = 1; i < argc; ++i) {
		const char* a = argv[i];
		if (std::strncmp(a, "--probe=", 8) == 0)
			probe = a + 8;
		else if (std::strncmp(a, "--backend=", 10) == 0)
			backend = a + 10;
		else if (arg_num(a, "--samples=", v))
			cfg.samples = v;
		else if (arg_num(a, "--warmup=", v))
			cfg.warmup = v;
		else if (arg_num(a, "--iters=", v))
			cfg.iters = v;
		else if (arg_num(a, "--quiesce=", v))
			cfg.quiesce_reps = v;
		else if (arg_num(a, "--workers=", v))
			cfg.workers = static_cast<unsigned>(v);
		else if (arg_num(a, "--timer-ms=", v))
			cfg.timer_ms = static_cast<unsigned>(v);
		else if (arg_num(a, "--task-us=", v))
			cfg.task_us = static_cast<unsigned>(v);
		else if (std::strcmp(a, "--tty-as-pipe") == 0)
			cfg.tty_as_pipe = true;
		else if (std::strcmp(a, "--async-pipe") == 0)
			cfg.handrolled_async_pipe = true;
		else if (std::strcmp(a, "--uv-stream") == 0)
			cfg.uv_stream = true;
		else if (std::strcmp(a, "--kq-timer-poll") == 0)
			cfg.kq_timer_poll = true;
		else {
			usage();
			return a[0] == '-' && std::strcmp(a, "--help") != 0 ? 2 : 0;
		}
	}

	const bool want_uv = backend == "uv" || backend == "both";
	const bool want_kq = backend == "kqueue" || backend == "both";

	std::printf("lesh event-loop probes (issue #115) - libuv %s vs hand-rolled kqueue\n",
	            uv_version_string());
#ifdef LESH_ENABLE_ASSERTS
	std::printf("*** NOT a Release build. Latency numbers here are NOISE. Rebuild:\n"
	            "***   cmake --preset release && cmake --build --preset release -j8\n");
#endif
	std::printf("config: samples=%zu warmup=%zu iters=%zu quiesce=%zu workers=%u timer=%ums "
	            "task=%uus tty=%s\n",
	            cfg.samples, cfg.warmup, cfg.iters, cfg.quiesce_reps, cfg.workers, cfg.timer_ms,
	            cfg.task_us, cfg.tty_as_pipe ? "pipe" : "pty");
	spin_warmup(300);
	clock_overhead(cfg);

	const bool all = probe == "all" || probe == "dispatch";

	if (all || probe == "wake") {
		row_header("dispatch: wake-to-callback latency, ns (fd set: pty, self-pipe, wakeup, timer)");
		if (want_kq)
			probe_wake<kqueue_loop>(cfg, "kqueue");
		if (want_kq) {
			config alt = cfg;
			alt.handrolled_async_pipe = true;
			probe_wake<kqueue_loop>(alt, "kqueue(pipe-wake)");
		}
		if (want_uv)
			probe_wake<uv_loop_backend>(cfg, "libuv-poll");
		if (want_uv) {
			config s = cfg;
			s.uv_stream = true;
			probe_wake<uv_loop_backend>(s, "libuv-stream", true);
		}
	}

	// Separately selectable, because the timer row is the one that wants
	// sweeping: a fixed offset and a coalescing window look identical at a
	// single deadline and completely different across several.
	if (all || probe == "timer") {
		row_header("dispatch: timer lateness against the requested deadline (arm + N ms), ns");
		if (want_kq)
			probe_timer<kqueue_loop>(cfg, "kqueue(EVFILT_TIMER)");
		if (want_kq) {
			// The same hand-rolled loop timing its one-shot the way libuv does.
			// If this row tracks libuv rather than EVFILT_TIMER, the timer gap
			// is a choice of kernel lever and not a property of either loop.
			config t = cfg;
			t.kq_timer_poll = true;
			probe_timer<kqueue_loop>(t, "kqueue(poll-timeout)");
		}
		if (want_uv)
			probe_timer<uv_loop_backend>(cfg, "libuv-poll");
	}

	if (all || probe == "iter") {
		iteration_header();
		probe_syscall_floor(cfg);
		probe_poke_baseline(cfg);
		if (want_kq)
			probe_iteration<kqueue_loop>(cfg, "kqueue");
		if (want_uv)
			probe_iteration<uv_loop_backend>(cfg, "libuv-poll");
	}

	if (probe == "all" || probe == "quiesce") {
		row_header("fork-quiesce: reaching and leaving the quiesced state, ns (#91)");
		if (want_kq)
			probe_quiesce<kqueue_loop>(cfg, "kqueue");
		if (want_uv)
			probe_quiesce<uv_loop_backend>(cfg, "libuv-poll");
	}

	if (probe == "all" || probe == "threads")
		probe_threads(cfg);

	std::printf("\n");
	return 0;
}
