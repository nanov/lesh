#pragma once

// THE POPUP'S SAVE-UNDER (#406, ADR-0023): the completion popup opens ABOVE
// the prompt, over the output, when the prompt sits at the screen's bottom and
// the popup would not fit below - and the output under it comes back exactly
// when it closes. No scroll, nothing pushed into the scrollback.
//
// This class is the state and the bytes. The event loop owns one only when a
// terminal can be read back (`rex::detect_rex` said so), feeds it the facts of
// each frame, runs its owed reads on a fiber, and writes what it answers.
//
//   1. THE SNAPSHOT, once per prompt, after the prompt is drawn and only when
//      the frame is within a popup's height of the bottom: the rows just above
//      the frame, read from the terminal (`rex_client`). It is checked
//      against the frame - the terminal's cursor must be on the frame's
//      cursor row - so a snapshot taken before Rex had the prompt is dropped
//      and read again.
//   2. OPEN: the layout is told how many saved rows sit directly above the
//      frame (`rows_above`); a popup that does not fit below and fits there
//      is placed OVER them (`popup_placement::over`) and painted here, at
//      absolute rows, with DECSC/DECRC, as a frame of its own: `?2026` around
//      it when the terminal takes the bracket (#411). Filtering repaints it
//      from the snapshot it has; nothing is read again.
//   3. CLOSE: a fresh read verifies the screen. The popup found where it was:
//      the saved rows go back. Found `k` rows higher (output scrolled the
//      screen meanwhile): each row still showing it gets its saved row at
//      `row - k`. Not found (the screen was cleared): nothing.
//   4. A RESIZE drops everything without painting: the reflow moved it all.
//
// Any read that fails - connect, handshake, the confirmation that this block
// is this lesh's terminal - turns the whole path off for the session, quietly.
// The popup then opens by the placement it always had.

#include "leshper/blit.h"
#include "leshper/panel.h"
#include "leshper/surface.h"
#include "leshper/synchronized_output.h"
#include "leshtl/heap.h"
#include "leshtl/small_string.h"
#include "ui/rex/client.h"
#include "ui/rex/grid.h"

#include <array>
#include <cstdint>

namespace lesh::ui::rex {

// The rows a snapshot keeps above the frame: the tallest popup, its chrome
// (border and padding), and a little room for the frame to scroll under it.
[[nodiscard]] constexpr std::uint16_t snapshot_rows(std::uint16_t max_height) noexcept {
	return static_cast<std::uint16_t>(max_height + 6);
}

// What a verification read found.
struct restore_plan {
	static constexpr int most = 128;  // rows a popup can have (max_height is 100)
	bool found = false;
	int shift = 0;  // rows the screen moved up since the popup was painted
	std::array<bool, most> intact{};  // popup row i still shows: it is restored
};

// The plan for `popup` (painted at screen row `top`, column `left`) against a
// fresh read of the screen. Pure; `SaveUnderPlan.*` is its test.
[[nodiscard]] restore_plan plan_restore(const leshper::surface& popup,
                                        const leshper::cluster_pool& pool, int top, int left,
                                        const screen_grid& fresh);

class save_under {
public:
	// Where restored bytes go when a read finishes on the fiber.
	using write_fn = void (*)(void* context, std::string_view bytes) noexcept;

	save_under(tl::unique<transport> via, const rex_environment& where, std::int64_t own_pid,
	           write_fn write, void* context);

	// --- facts from the loop --------------------------------------------------

	// After every frame at the prompt: where it is and where its cursor is. A
	// frame that moved up (it scrolled the screen) moves the saved rows with it.
	void note_frame(std::uint16_t frame_top, std::uint16_t cursor_row, std::uint16_t columns,
	                std::uint16_t rows) noexcept;
	// A new prompt, or the screen no longer the one read: forget the snapshot.
	// A popup still on screen is restored first by `settle`, not here.
	void new_prompt() noexcept;
	// SIGWINCH: drop everything, paint nothing.
	void resized() noexcept;

	// Whether a snapshot should be read now: the path is on, nothing is owed or
	// held, this prompt has tries left, and the frame is near the bottom.
	[[nodiscard]] bool wants_snapshot(std::uint16_t frame_rows, std::uint16_t popup_rows) const noexcept;
	void owe_snapshot(std::uint16_t popup_rows) noexcept;

	// SYNCHRONIZED OUTPUT (#411): the terminal's one flag, which brackets every
	// paint here as it does every frame the loop writes. Null, as a test's
	// save-under has it, is a terminal that does not take the bracket.
	void bracket_with(const leshper::synchronized_output* sync) noexcept { _sync = sync; }

	// --- the layout's one question -------------------------------------------

	// Saved rows directly above the frame's top that a popup may cover.
	[[nodiscard]] std::uint16_t rows_above() const noexcept;

	// --- painting, on the host, after the frame ------------------------------

	// The popup as the layout placed it over the output (`popup` null when no
	// popup is over it this frame), at frame columns `left`. Appends the bytes
	// that move the screen from what it showed to that, to `out`. Answers true
	// when a verification is now owed (the popup closed).
	bool paint(const leshper::surface* popup, std::uint16_t left, const leshper::blitter& blit,
	           const leshper::cluster_pool& pool, tl::small_string& out);

	// --- the fiber's work ----------------------------------------------------

	[[nodiscard]] bool owed() const noexcept { return _owe_snapshot || _owe_verify; }
	[[nodiscard]] bool busy() const noexcept { return owed() || _working; }
	[[nodiscard]] bool closing() const noexcept { return _closing; }
	[[nodiscard]] bool shown() const noexcept { return _shown; }
	// Runs what is owed, to the end. On the fiber, every wait parks it.
	void work(const leshper::cluster_pool& pool);
	// The host gave up waiting for `work`: whatever it finishes is dropped, and
	// a popup still on screen is put back without a verification.
	void abandon(tl::small_string& out);

	[[nodiscard]] bool enabled() const noexcept { return !_off; }
	[[nodiscard]] const screen_grid& saved() const noexcept { return _grid; }
	[[nodiscard]] bool holds_snapshot() const noexcept { return _valid; }
	[[nodiscard]] const read_stats& last_read() const noexcept { return _stats; }
	[[nodiscard]] rex_client& client() noexcept { return _client; }

	// How long a snapshot and a verification may take before they are given up.
	std::chrono::milliseconds snapshot_budget{1000};
	std::chrono::milliseconds verify_budget{250};

private:
	void restore_all(tl::small_string& out);
	// The bracket for one paint: `open` before its first byte, `close` after its
	// last, in the same buffer.
	[[nodiscard]] std::size_t open_frame(tl::small_string& out) const {
		return _sync != nullptr ? _sync->open(out) : leshper::synchronized_output::unopened;
	}
	void close_frame(tl::small_string& out, std::size_t opened) const {
		if (_sync != nullptr)
			_sync->close(out, opened);
	}
	void shift_up(int rows) noexcept;

	tl::unique<transport> _via;
	rex_environment _where;
	rex_client _client;
	write_fn _write;
	void* _context;
	const leshper::synchronized_output* _sync = nullptr;

	bool _off = false;
	std::uint64_t _generation = 0;

	// The frame, as last painted.
	std::uint16_t _frame_top = 0xFFFF;
	std::uint16_t _cursor_row = 0;
	std::uint16_t _columns = 0;
	std::uint16_t _rows = 0;

	// The snapshot.
	screen_grid _grid;
	bool _valid = false;
	int _tries = 0;
	bool _owe_snapshot = false;
	std::uint16_t _want_rows = 0;
	bool _working = false;

	// The popup on screen: its picture and where it is (screen rows).
	leshper::surface _popup;
	int _popup_top = 0;
	int _popup_left = 0;
	bool _shown = false;
	bool _closing = false;
	bool _owe_verify = false;

	screen_grid _fresh;
	read_stats _stats;
	tl::small_string _bytes;
};

} // namespace lesh::ui::rex
