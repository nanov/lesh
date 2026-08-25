// The binary-size probe (issue #115, deliverable 3), under ADR-0005.
//
// ADR-0005 constrains the shipped artifact: lesh is one self-contained binary
// with no runtime shared-library dependencies, so a vendored libuv is statically
// linked and its whole cost lands in the executable. Dependencies are permitted;
// the number just has to be visible.
//
// ONE source file, compiled twice. `-DLESH_LOOP_UV` picks libuv, the other
// target links no libuv at all. Both targets do the same work with the same
// compiler flags and the same link flags, so the difference between the two
// stripped binaries is exactly what vendoring libuv costs at this usage.
//
// The number is a floor, not a ceiling: the linker dead-strips archive members
// nothing references, so this measures what THIS usage pulls in - a loop, poll
// handles, an async, timers. Reaching for uv_fs_*, uv_process_* or
// uv_getaddrinfo would pull in more. The archive's own size is reported
// alongside for that reason.
//
// Measure:
//   cmake --preset release && cmake --build --preset release -j8 \
//     --target lesh_bench_loop_size_hand lesh_bench_loop_size_uv
//   ls -l build/release/tools/bench_loop/lesh_bench_loop_size_*
//   size  build/release/tools/bench_loop/lesh_bench_loop_size_*

#include "probe_common.h"

#ifdef LESH_LOOP_UV
#include "loop_uv.h"
using probe_backend = lesh::bench_loop::uv_loop_backend;
#else
#include "loop_kqueue.h"
using probe_backend = lesh::bench_loop::kqueue_loop;
#endif

int main() {
	using namespace lesh::bench_loop;

	config cfg;
	probe_state st;
	fd_set_fixture fds;
	probe_backend backend;

	if (!fds.open_all(false))
		return 1;
	if (!backend.open(st, fds, cfg))
		return 1;

	backend.arm_timer_once(1);
	backend.wake_async();
	fds.poke_tty();
	fds.poke_sig();
	for (int i = 0; i < 8; ++i)
		backend.poll_nowait();

	std::printf("%s: %llu callbacks\n", probe_backend::name(),
	            static_cast<unsigned long long>(st.callbacks.load()));

	backend.close();
	fds.close_all();
	return 0;
}
