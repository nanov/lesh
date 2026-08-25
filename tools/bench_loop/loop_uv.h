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
//
// -------------------------------------------------------------------------
// WHAT THE STREAM SPELLING TIMESTAMPS, AND WHY IT IS NOT ONE NUMBER
//
// Readiness and read-completion are not the same instant, and comparing one
// path's readiness against another's data-in-hand would be exactly the harness
// artifact #115 warns about. So the stream spelling reports BOTH, from the same
// samples:
//
//   readiness     - timestamped on entry to the ALLOC callback, which libuv
//                   calls immediately before its read(2). This is the same
//                   instant the uv_poll_t and kqueue paths timestamp: after the
//                   poll returned and the loop dispatched, before anyone has
//                   read a byte. This row is the apples-to-apples one.
//   data in hand  - timestamped on entry to the READ callback. Everything
//                   between the two is libuv's: the alloc callback, the read
//                   syscall, and the stream bookkeeping around it. The poll and
//                   kqueue paths do their own read AFTER their timestamp, so
//                   that work is outside their number too - which is what makes
//                   the pair comparable rather than the totals.
//
// Publication waits until libuv has finished reading, not until the first byte -
// the stream equivalent of the poll path's "drain fully, then publish", without
// which the driver races ahead into a half-finished batch. libuv signals "done"
// two different ways and both are handled: a read that did not fill the buffer
// (uv__read sets UV_HANDLE_READ_PARTIAL and returns), or a read callback
// carrying nread == 0 (EAGAIN after a batch that did fill it). Waiting only for
// the second one deadlocks, because a one-byte poke into a 512-byte buffer is
// always the first.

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
		stream_mode_ = cfg.uv_stream;
		if (uv_loop_init(&loop_) != 0)
			return false;
		loop_.data = this;

		if (!stream_mode_) {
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
		} else {
			// uv_tty_t only accepts a real terminal, so --tty-as-pipe falls
			// back to uv_pipe_t for that fd. The signal self-pipe is always a
			// pipe.
			if (fds.tty_is_pty) {
				if (uv_tty_init(&loop_, &tty_tty_, fds.pty_slave, 0) != 0)
					return false;
				tty_tty_.data = this;
				tty_stream_ = reinterpret_cast<uv_stream_t*>(&tty_tty_);
			} else {
				if (uv_pipe_init(&loop_, &tty_pipe_, 0) != 0)
					return false;
				if (uv_pipe_open(&tty_pipe_, fds.pty_slave) != 0)
					return false;
				tty_pipe_.data = this;
				tty_stream_ = reinterpret_cast<uv_stream_t*>(&tty_pipe_);
			}
			if (uv_read_start(tty_stream_, &on_tty_alloc, &on_tty_read) != 0)
				return false;

			if (uv_pipe_init(&loop_, &sig_pipe_, 0) != 0)
				return false;
			if (uv_pipe_open(&sig_pipe_, fds.sig_read) != 0)
				return false;
			sig_pipe_.data = this;
			sig_stream_ = reinterpret_cast<uv_stream_t*>(&sig_pipe_);
			if (uv_read_start(sig_stream_, &on_sig_alloc, &on_sig_read) != 0)
				return false;

			// libuv now owns these descriptors: uv_close on a stream closes the
			// fd, so the fixture must not close them a second time.
			fds.pty_slave = -1;
			fds.sig_read = -1;
		}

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
		if (!stream_mode_) {
			uv_close(reinterpret_cast<uv_handle_t*>(&tty_), nullptr);
			uv_close(reinterpret_cast<uv_handle_t*>(&sig_), nullptr);
		} else {
			uv_close(reinterpret_cast<uv_handle_t*>(tty_stream_), nullptr);
			uv_close(reinterpret_cast<uv_handle_t*>(sig_stream_), nullptr);
		}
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

	// ---- the stream spelling: uv_read_start ------------------------------
	//
	// The alloc callback is where readiness is timestamped: libuv calls it
	// immediately before each read(2), which is the same point in the turn that
	// on_tty/on_sig above timestamp. The read callback is where the bytes
	// arrive. Publication is deferred to the end of libuv's read batch - the
	// read callback carrying nread == 0, which is libuv's way of saying EAGAIN
	// - so the driver cannot race ahead into a half-finished batch.
	static void stream_alloc(uv_loop_backend* b, uv_buf_t* buf) {
		if (b->batch_ready_ns_ == 0)
			b->batch_ready_ns_ = now_ns();
		*buf = uv_buf_init(b->rdbuf_, sizeof b->rdbuf_);
	}

	static void stream_read(uv_loop_backend* b, wake_kind k, ssize_t nread) {
		if (nread > 0) {
			if (b->batch_read_ns_ == 0)
				b->batch_read_ns_ = now_ns();
			b->batch_kind_ = k;
			// uv__read returns immediately after a read that did not fill the
			// buffer - it sets UV_HANDLE_READ_PARTIAL and does NOT go round for
			// the EAGAIN that would produce an nread == 0 callback. Every poke
			// here is one byte into a 512-byte buffer, so a partial read is the
			// normal case and waiting for end-of-batch would wait forever. That
			// deadlock is exactly what the first cut of this did.
			if (static_cast<size_t>(nread) < sizeof b->rdbuf_)
				publish_batch(b);
			return;
		}
		// nread == 0 is EAGAIN, the end of a batch that did fill the buffer.
		// Anything negative is EOF or a real error, which this fixture never
		// produces.
		if (nread < 0 || b->batch_kind_ == wake_kind::none)
			return;
		publish_batch(b);
	}

	static void publish_batch(uv_loop_backend* b) {
		const uint64_t ready = b->batch_ready_ns_;
		const uint64_t got = b->batch_read_ns_;
		b->state_->stream_gap_ns.store(got > ready ? got - ready : 0,
		                               std::memory_order_relaxed);
		const wake_kind kind = b->batch_kind_;
		b->batch_ready_ns_ = 0;
		b->batch_read_ns_ = 0;
		b->batch_kind_ = wake_kind::none;
		b->state_->publish(kind, ready);
	}

	static void on_tty_alloc(uv_handle_t* h, size_t, uv_buf_t* buf) {
		stream_alloc(self(h->data), buf);
	}
	static void on_sig_alloc(uv_handle_t* h, size_t, uv_buf_t* buf) {
		stream_alloc(self(h->data), buf);
	}
	static void on_tty_read(uv_stream_t* s, ssize_t nread, const uv_buf_t*) {
		stream_read(self(s->data), wake_kind::tty, nread);
	}
	static void on_sig_read(uv_stream_t* s, ssize_t nread, const uv_buf_t*) {
		stream_read(self(s->data), wake_kind::sig, nread);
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

	// Stream spelling only. Both handle types are carried because uv_tty_t
	// refuses anything that is not a terminal.
	bool stream_mode_ = false;
	uv_tty_t tty_tty_{};
	uv_pipe_t tty_pipe_{};
	uv_pipe_t sig_pipe_{};
	uv_stream_t* tty_stream_ = nullptr;
	uv_stream_t* sig_stream_ = nullptr;
	char rdbuf_[512] = {};
	// Loop-thread-only scratch for the current read batch.
	uint64_t batch_ready_ns_ = 0;
	uint64_t batch_read_ns_ = 0;
	wake_kind batch_kind_ = wake_kind::none;
};

} // namespace lesh::bench_loop

#endif // LESH_TOOLS_BENCH_LOOP_LOOP_UV_H
