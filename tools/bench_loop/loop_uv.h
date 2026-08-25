// The libuv path (issue #115).
//
// Written the way you would actually write it, not the way that would make it
// win. In particular the tty and signal fds go through uv_poll_t rather than
// uv_tty_t/uv_pipe_t + uv_read_start, because that is the shape leshper needs:
// spec A-3 says lesh's loop owns the terminal fds and does its own decoding, so
// it wants readiness notification and not libuv's stream reader with its alloc
// callback and its own buffer. uv_poll_t is also the closest structural match
// to a bare EVFILT_READ registration, which keeps the comparison about the loop
// rather than about how much extra work each side was made to do.
//
// The stream shape is measured too (--uv-stream), precisely so that choosing
// uv_poll_t cannot be read as stacking the deck: if uv_read_start is materially
// slower, that is a cost of the idiomatic libuv spelling and the decision
// should see it.

#ifndef LESH_TOOLS_BENCH_LOOP_LOOP_UV_H
#define LESH_TOOLS_BENCH_LOOP_LOOP_UV_H

#include "probe_common.h"

#include <uv.h>

namespace lesh::bench_loop {

class uv_loop_backend {
public:
	static const char* name() { return "libuv"; }

	bool open(probe_state& st, fd_set_fixture& fds, const config& cfg) {
		state_ = &st;
		fds_ = &fds;
		if (uv_loop_init(&loop_) != 0)
			return false;
		loop_.data = this;

		if (uv_poll_init(&loop_, &tty_, fds.pty_slave) != 0)
			return false;
		tty_.data = this;
		if (uv_poll_start(&tty_, UV_READABLE, &on_tty) != 0)
			return false;

		if (uv_poll_init(&loop_, &sig_, fds.sig_read) != 0)
			return false;
		sig_.data = this;
		if (uv_poll_start(&sig_, UV_READABLE, &on_sig) != 0)
			return false;

		if (uv_async_init(&loop_, &async_, &on_async) != 0)
			return false;
		async_.data = this;
		if (uv_async_init(&loop_, &stop_async_, &on_stop) != 0)
			return false;
		stop_async_.data = this;

		// The one-shot used by the timer probe and the background tick share a
		// handle count with the kqueue path: one measured timer, one idle tick.
		if (uv_timer_init(&loop_, &oneshot_) != 0)
			return false;
		oneshot_.data = this;
		if (uv_timer_init(&loop_, &bg_timer_) != 0)
			return false;
		bg_timer_.data = this;
		if (uv_timer_start(&bg_timer_, &on_bg_timer, kIdleTimerMs, kIdleTimerMs) != 0)
			return false;
		(void)cfg;
		return true;
	}

	void close() {
		uv_close(reinterpret_cast<uv_handle_t*>(&tty_), nullptr);
		uv_close(reinterpret_cast<uv_handle_t*>(&sig_), nullptr);
		uv_close(reinterpret_cast<uv_handle_t*>(&async_), nullptr);
		uv_close(reinterpret_cast<uv_handle_t*>(&stop_async_), nullptr);
		uv_close(reinterpret_cast<uv_handle_t*>(&oneshot_), nullptr);
		uv_close(reinterpret_cast<uv_handle_t*>(&bg_timer_), nullptr);
		uv_run(&loop_, UV_RUN_DEFAULT);
		uv_loop_close(&loop_);
	}

	// ---- one turn of the loop -------------------------------------------
	void poll_nowait() { uv_run(&loop_, UV_RUN_NOWAIT); }
	void poll_blocking() { uv_run(&loop_, UV_RUN_ONCE); }

	// ---- loop-thread body ------------------------------------------------
	// UV_RUN_DEFAULT, the idiomatic spelling, and the one with the least
	// per-turn bookkeeping. The kqueue path's `while (!stop) kevent()` is its
	// equivalent; neither re-enters its run function per turn.
	void run_forever() { uv_run(&loop_, UV_RUN_DEFAULT); }

	// ---- levers, all callable from another thread -------------------------
	void wake_async() { uv_async_send(&async_); }
	void request_stop() { uv_async_send(&stop_async_); }

	void arm_timer_once(unsigned ms) { uv_timer_start(&oneshot_, &on_oneshot, ms, 0); }

	// For the thread-census probe only: it needs to submit one threadpool
	// request to find out when libuv spawns its pool.
	uv_loop_t* loop_for_probe() { return &loop_; }

private:
	static constexpr uint64_t kIdleTimerMs = 1000;

	static uv_loop_backend* self(void* data) { return static_cast<uv_loop_backend*>(data); }

	static void on_tty(uv_poll_t* h, int, int) {
		const uint64_t t = now_ns();
		auto* b = self(h->data);
		drain_fd(b->fds_->pty_slave);
		b->state_->publish(wake_kind::tty, t);
	}

	static void on_sig(uv_poll_t* h, int, int) {
		const uint64_t t = now_ns();
		auto* b = self(h->data);
		drain_fd(b->fds_->sig_read);
		b->state_->publish(wake_kind::sig, t);
	}

	// Byte-for-byte the same body as kqueue_loop::on_async.
	static void on_async(uv_async_t* h) {
		const uint64_t t = now_ns();
		auto* b = self(h->data);
		probe_state* st = b->state_;
		const unsigned ms = st->timer_request_ms.exchange(0, std::memory_order_acq_rel);
		if (ms != 0) {
			const uint64_t armed = now_ns();
			st->timer_armed_ns.store(armed, std::memory_order_relaxed);
			st->timer_deadline_ns.store(armed + uint64_t(ms) * 1000000ull,
			                            std::memory_order_release);
			b->arm_timer_once(ms);
			return;
		}
		st->publish(wake_kind::async, t);
		if (st->park_requested.load(std::memory_order_acquire)) {
			st->loop_parked.store(true, std::memory_order_release);
			while (st->park_requested.load(std::memory_order_acquire))
				cpu_relax();
			st->loop_parked.store(false, std::memory_order_release);
		}
	}

	static void on_oneshot(uv_timer_t* h) {
		const uint64_t t = now_ns();
		auto* b = self(h->data);
		if (b->state_->timer_deadline_ns.load(std::memory_order_acquire) != 0)
			b->state_->publish(wake_kind::timer, t);
	}

	static void on_bg_timer(uv_timer_t*) {}

	static void on_stop(uv_async_t* h) { uv_stop(h->loop); }

	probe_state* state_ = nullptr;
	fd_set_fixture* fds_ = nullptr;
	uv_loop_t loop_{};
	uv_poll_t tty_{};
	uv_poll_t sig_{};
	uv_async_t async_{};
	uv_async_t stop_async_{};
	uv_timer_t oneshot_{};
	uv_timer_t bg_timer_{};
};

} // namespace lesh::bench_loop

#endif // LESH_TOOLS_BENCH_LOOP_LOOP_UV_H
