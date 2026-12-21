#include "ui/rex/save_under.h"

#include "substrate/log.h"

namespace lesh::ui::rex {

namespace {

constexpr std::uint16_t unknown_top = 0xFFFF;
// A prompt reads its snapshot at most this many times: a read that lands
// before Rex has drawn the prompt is dropped and asked again on the next frame.
constexpr int kTries = 3;

bool row_matches(const leshper::surface& popup, const leshper::cluster_pool& pool,
                 std::uint16_t popup_row, const grid_row& row, int left) {
	for (std::uint16_t c = 0; c < popup.columns(); ++c) {
		const std::size_t at = static_cast<std::size_t>(left) + c;
		if (at >= row.cells.size())
			return false;
		const leshper::cell& p = popup.at(popup_row, c);
		const grid_cell& f = row.cells[at];
		if (p.glyph.is_continuation()) {
			if (f.kind != cell_kind::glyph || f.width != 0)
				return false;
			continue;
		}
		const std::string_view text = pool.cluster_of(p.glyph);
		if (text == " ") {
			if (f.kind == cell_kind::glyph && !(f.width == 1 && row.text_of(f) == " "))
				return false;
			continue;
		}
		if (f.kind != cell_kind::glyph || f.width == 0 || row.text_of(f) != text)
			return false;
	}
	return true;
}

} // namespace

restore_plan plan_restore(const leshper::surface& popup, const leshper::cluster_pool& pool,
                          int top, int left, const screen_grid& fresh) {
	restore_plan plan;
	const int height = popup.rows();
	if (height == 0 || height > restore_plan::most || fresh.columns() == 0)
		return plan;
	// The popup can only have gone UP: output scrolls the screen, nothing
	// scrolls it down. The smallest shift that finds the most intact rows wins.
	int best = 0;
	for (int shift = 0; shift <= top + height - 1; ++shift) {
		int found = 0;
		std::array<bool, restore_plan::most> intact{};
		for (int i = 0; i < height; ++i) {
			const int r = top + i - shift;
			if (r < 0 || !fresh.holds(r))
				continue;
			if (row_matches(popup, pool, static_cast<std::uint16_t>(i), fresh.at(r), left)) {
				intact[static_cast<std::size_t>(i)] = true;
				++found;
			}
		}
		if (found > best) {
			best = found;
			plan.found = true;
			plan.shift = shift;
			plan.intact = intact;
			if (found == height)
				break;
		}
	}
	return plan;
}

save_under::save_under(tl::unique<transport> via, const rex_environment& where,
                       std::int64_t own_pid, write_fn write, void* context)
	: _via(std::move(via)), _where(where), _client(*_via, _where, own_pid), _write(write),
	  _context(context) {}

void save_under::note_frame(std::uint16_t frame_top, std::uint16_t cursor_row,
                            std::uint16_t columns, std::uint16_t rows) noexcept {
	if ((_columns != 0 && columns != _columns) || (_rows != 0 && rows != _rows))
		resized();
	_columns = columns;
	_rows = rows;
	if (frame_top == unknown_top) {
		// A frame painted from wherever the cursor was: nothing above it is
		// known to be where it was read.
		if (_frame_top != unknown_top && !_shown && !_closing)
			_valid = false;
		_frame_top = unknown_top;
		_cursor_row = cursor_row;
		return;
	}
	if (_frame_top != unknown_top && frame_top < _frame_top)
		shift_up(_frame_top - frame_top);
	_frame_top = frame_top;
	_cursor_row = cursor_row;
}

void save_under::shift_up(int rows) noexcept {
	// The frame grew past the bottom and scrolled the screen: everything above
	// it, the popup and the rows it covers included, went up with it.
	_grid.shift_up(rows);
	_popup_top -= rows;
}

void save_under::new_prompt() noexcept {
	++_generation;
	_valid = false;
	_tries = 0;
	_owe_snapshot = false;
	_owe_verify = false;
	_shown = false;
	_closing = false;
	_frame_top = unknown_top;
}

void save_under::resized() noexcept {
	new_prompt();
	_columns = 0;
	_rows = 0;
}

bool save_under::wants_snapshot(std::uint16_t frame_rows, std::uint16_t popup_rows) const noexcept {
	if (_off || _valid || _owe_snapshot || _working || _shown || _closing || _tries >= kTries
	    || _frame_top == unknown_top || _frame_top == 0 || _rows == 0)
		return false;
	// Near the bottom: the rows under the frame cannot hold the tallest popup.
	const int below = static_cast<int>(_rows) - static_cast<int>(_frame_top) - frame_rows;
	return below < popup_rows;
}

void save_under::owe_snapshot(std::uint16_t popup_rows) noexcept {
	_owe_snapshot = true;
	_want_rows = snapshot_rows(popup_rows);
	++_tries;
}

std::uint16_t save_under::rows_above() const noexcept {
	if (_off || !_valid || _closing || _owe_verify || _frame_top == unknown_top)
		return 0;
	if (_grid.first_row() + _grid.row_count() != _frame_top)
		return 0;
	return _grid.row_count();
}

void save_under::restore_all(tl::small_string& out) {
	if (_popup.rows() == 0)
		return;
	const std::size_t opened = open_frame(out);
	begin_overpaint(out);
	encode_restore(_grid, _popup_top, _popup_top + _popup.rows() - 1, 0,
	               static_cast<std::uint16_t>(_popup_left),
	               static_cast<std::uint16_t>(_popup_left + _popup.columns()), out);
	end_overpaint(out);
	close_frame(out, opened);
}

bool save_under::paint(const leshper::surface* popup, std::uint16_t left,
                       const leshper::blitter& blit, const leshper::cluster_pool& pool,
                       tl::small_string& out) {
	(void)pool;
	const bool want = popup != nullptr && popup->rows() != 0 && _valid
	                  && _frame_top != unknown_top && popup->rows() <= _frame_top;
	if (!want) {
		if (!_shown)
			return false;
		// CLOSED: the picture stays until a fresh read says where it is.
		_shown = false;
		_closing = true;
		_owe_verify = true;
		return true;
	}
	const int top = static_cast<int>(_frame_top) - popup->rows();
	if (_shown && top == _popup_top && left == _popup_left && *popup == _popup)
		return false;
	const std::size_t opened = open_frame(out);
	begin_overpaint(out);
	// A popup that changed its shape gives back every row it had first, then
	// paints over what it covers now - in one synchronized update (#411), so
	// nothing shows between the two.
	if (_shown && (top != _popup_top || left != _popup_left || popup->rows() != _popup.rows()
	               || popup->columns() != _popup.columns()))
		encode_restore(_grid, _popup_top, _popup_top + _popup.rows() - 1, 0,
		               static_cast<std::uint16_t>(_popup_left),
		               static_cast<std::uint16_t>(_popup_left + _popup.columns()), out);
	blit.paint_at(*popup, static_cast<std::uint16_t>(top), left, out);
	end_overpaint(out);
	close_frame(out, opened);
	_popup = *popup;
	_popup_top = top;
	_popup_left = left;
	_shown = true;
	return false;
}

void save_under::work(const leshper::cluster_pool& pool) {
	_working = true;
	while (!_off && (_owe_verify || _owe_snapshot)) {
		const std::uint64_t generation = _generation;
		if (_owe_verify) {
			_owe_verify = false;
			const read_outcome got =
				_client.read(0, _rows, clock::now() + verify_budget, _fresh, &_stats);
			if (generation != _generation)
				continue;  // abandoned: the host already put the rows back
			_bytes.clear();
			if (got == read_outcome::failed || got == read_outcome::refused) {
				LESH_LOG(log::level::debug, log::category::render,
				         "rex: the verification read failed; save-under off");
				_off = true;
				restore_all(_bytes);
			} else if (_fresh.columns() == _grid.columns() && _fresh.screen_rows() == _grid.screen_rows()) {
				const restore_plan plan = plan_restore(_popup, pool, _popup_top, _popup_left, _fresh);
				if (plan.found) {
					const std::size_t opened = open_frame(_bytes);
					begin_overpaint(_bytes);
					for (int i = 0; i < _popup.rows(); ++i) {
						if (!plan.intact[static_cast<std::size_t>(i)])
							continue;
						const int r = _popup_top + i;
						encode_restore(_grid, r, r, plan.shift, static_cast<std::uint16_t>(_popup_left),
						               static_cast<std::uint16_t>(_popup_left + _popup.columns()),
						               _bytes);
					}
					end_overpaint(_bytes);
					close_frame(_bytes, opened);
				}
				// Moved or gone: the rows read are no longer where they are.
				if (!plan.found || plan.shift != 0)
					_valid = false;
				LESH_LOG(log::level::debug, log::category::render,
				         "rex: popup closed (%s, shift %d), verified in %.2f ms",
				         plan.found ? "found" : "not found", plan.shift, _stats.milliseconds);
			}
			_closing = false;
			if (!_bytes.empty() && _write != nullptr)
				_write(_context, _bytes.view());
			continue;
		}
		_owe_snapshot = false;
		const std::uint16_t top = _frame_top;
		if (top == unknown_top || top == 0)
			continue;
		const std::uint16_t first = top > _want_rows ? static_cast<std::uint16_t>(top - _want_rows) : 0;
		const read_outcome got = _client.read(first, static_cast<std::uint16_t>(top - first),
		                                      clock::now() + snapshot_budget, _grid, &_stats);
		if (generation != _generation)
			continue;
		if (got == read_outcome::failed || got == read_outcome::refused) {
			LESH_LOG(log::level::debug, log::category::render, "rex: snapshot read failed; save-under off");
			_off = true;
			continue;
		}
		// THE SNAPSHOT MUST BE OF THIS FRAME: the terminal's size, its cursor
		// on the frame's cursor row, and the rows ending at the frame's top as
		// it is now (a scroll during the read moved them).
		_valid = _grid.columns() == _columns && _grid.screen_rows() == _rows
		         && _frame_top != unknown_top && _grid.cursor_row == _frame_top + _cursor_row
		         && _grid.first_row() + _grid.row_count() == _frame_top && _grid.row_count() != 0;
		LESH_LOG(log::level::debug, log::category::render,
		         "rex: snapshot %s in %.2f ms (%zu bytes%s)", _valid ? "taken" : "stale",
		         _stats.milliseconds, _stats.bytes, _stats.fell_back ? ", format vt" : "");
	}
	_working = false;
}

void save_under::abandon(tl::small_string& out) {
	++_generation;
	_owe_snapshot = false;
	_owe_verify = false;
	if (_shown || _closing)
		restore_all(out);
	_shown = false;
	_closing = false;
	_valid = false;
}

} // namespace lesh::ui::rex
