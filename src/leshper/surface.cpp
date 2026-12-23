#include "leshper/surface.h"

#include "substrate/assert.h"
#include "leshtl/small_string.h"

#include <algorithm>
#include <array>

namespace lesh::leshper {

namespace {

// True when a cluster is a control character, a carriage return or a line
// feed. Such a cluster is always exactly one codepoint - GB4 and GB5 break on
// both sides of one - so looking at the first is looking at all of it.
bool is_control_cluster(std::string_view cluster) {
	const grapheme::decoded first = grapheme::decode(cluster, 0);
	if (first.length == 0)
		return false;
	switch (grapheme::lookup(first.cp).cluster_break) {
		case grapheme::gcb::control:
		case grapheme::gcb::cr:
		case grapheme::gcb::lf:
			return true;
		default:
			return false;
	}
}

} // namespace

// ---------------------------------------------------------------------------
// cluster_pool
// ---------------------------------------------------------------------------

cluster_pool::cluster_pool() {
	// Seeded so that the two ids `grapheme_ref` fixes at compile time - the
	// continuation marker and every single ASCII byte - are already the ids
	// interning would hand out. A blank cell is then a constant rather than a
	// lookup, and an ASCII glyph costs an index rather than a hash, which is
	// what a shell prompt is made of.
	static constexpr auto ascii = [] {
		std::array<char, 128> bytes{};
		for (unsigned byte = 0; byte < 128; ++byte)
			bytes[byte] = static_cast<char>(byte);
		return bytes;
	}();
	_clusters.reserve(129);
	_clusters.emplace_back();  // id 0: the continuation marker, no bytes
	for (unsigned byte = 0; byte < 128; ++byte)
		_clusters.emplace_back(&ascii[byte], 1);

	// The seeded entries are reachable by arithmetic and deliberately absent
	// from the map: `intern` answers every one of them without hashing.
	LESH_ASSERT(_clusters[grapheme_ref::continuation().id()].empty());
	LESH_ASSERT(_clusters[grapheme_ref::blank().id()] == " ");
}

grapheme_ref cluster_pool::intern(std::string_view cluster) {
	if (cluster.empty())
		return grapheme_ref::continuation();
	if (cluster.size() == 1 && static_cast<unsigned char>(cluster[0]) < 0x80)
		return grapheme_ref::of_ascii(cluster[0]);

	const auto id = static_cast<std::uint32_t>(_clusters.size());
	const auto [found, added] = _by_bytes.try_emplace(cluster, id);
	if (!added)
		return grapheme_ref::from_id(*found);
	// The table's copy of the bytes, never the caller's view: the caller's bytes
	// are usually a slice of a buffer that is about to be edited.
	_clusters.push_back(tl::name_table<std::uint32_t>::name_of(found));
	return grapheme_ref::from_id(id);
}

std::string_view cluster_pool::cluster_of(grapheme_ref ref) const noexcept {
	LESH_ASSERT(ref.id() < _clusters.size());
	if (ref.id() >= _clusters.size())
		return {};
	return _clusters[ref.id()];
}

// ---------------------------------------------------------------------------
// surface
// ---------------------------------------------------------------------------

surface::surface(std::uint16_t columns, std::uint16_t rows) { resize(columns, rows); }

void surface::resize(std::uint16_t columns, std::uint16_t rows) {
	// The old picture goes under the geometry it was drawn in; after this the
	// whole storage is blank, whatever shape it is read in next (#401).
	scrub();
	_columns = columns;
	_rows = rows;
	// Cells a grow adds are value-initialised, which is `blank_cell`: the
	// storage keeps its "blank outside the touched spans" invariant. It never
	// shrinks, so a layout's resize to zero and back writes nothing.
	static_assert(blank_cell == cell{});
	const std::size_t count = cell_count();
	if (count > _cells.size()) {
		if (count > _cells.capacity())
			_cells.reserve(count > 2 * _cells.capacity() ? count : 2 * _cells.capacity());
		_cells.resize(count);
	}
	if (rows != 0 && _hard_rows.capacity() < hard_rows_reserved) {
		_hard_rows.reserve(hard_rows_reserved);
		_touched.reserve(hard_rows_reserved);
	}
	_hard_rows.assign(rows, true);
	_touched.assign(rows, touched_span{});
}

void surface::clear() {
	scrub();
	_hard_rows.assign(_hard_rows.size(), true);
}

void surface::add_link(std::uint16_t row, std::uint16_t begin, std::uint16_t end,
                       std::string_view uri) {
	if (row >= _rows || uri.empty())
		return;
	if (end > _columns)
		end = _columns;
	if (begin >= end)
		return;
	const auto at = static_cast<std::uint32_t>(_link_text.size());
	_link_text.append(uri);
	_links.push_back(cell_link{row, begin, end, at, static_cast<std::uint32_t>(uri.size())});
}

void surface::scrub() noexcept {
	if (!_links.empty()) {
		_links.clear();
		_link_text.clear();
	}
	const std::size_t rows = _touched.size();
	for (std::size_t row = 0; row < rows; ++row) {
		touched_span& span = _touched[row];
		if (span.begin < span.end) {
			cell* const start = _cells.data() + row * _columns;
			std::fill(start + span.begin, start + span.end, blank_cell);
		}
		span = touched_span{};
	}
}

bool surface::row_starts_hard_line(std::uint16_t row) const noexcept {
	LESH_ASSERT(row < _rows);
	// Hard when the answer is not known, which is the whole of the default:
	// positioning to a row is what the blitter did before #189 and is correct
	// for every row that is not a continuation of the one above it.
	return row >= _hard_rows.size() || _hard_rows[row];
}

void surface::set_row_starts_hard_line(std::uint16_t row, bool starts) noexcept {
	LESH_ASSERT(row < _rows);
	if (row < _hard_rows.size())
		_hard_rows[row] = starts;
}

const cell& surface::at(std::uint16_t row, std::uint16_t column) const noexcept {
	LESH_ASSERT(row < _rows && column < _columns);
	return _cells[static_cast<std::size_t>(row) * _columns + column];
}

cell& surface::at(std::uint16_t row, std::uint16_t column) noexcept {
	LESH_ASSERT(row < _rows && column < _columns);
	touch(row, column, static_cast<std::uint16_t>(column + 1));
	return _cells[static_cast<std::size_t>(row) * _columns + column];
}

cell* surface::touch_run(std::uint16_t row, std::uint16_t from, std::uint16_t to) noexcept {
	LESH_ASSERT(row < _rows && from <= to && to <= _columns);
	if (from < to)
		touch(row, from, to);
	return _cells.data() + static_cast<std::size_t>(row) * _columns;
}

std::uint16_t surface::write(cluster_pool& pool, std::uint16_t row, std::uint16_t column,
                             std::string_view text, const style& pen,
                             const grapheme::width_policy& policy) {
	if (row >= _rows || column >= _columns)
		return column;

	// Every cell this call changes is in [column, col) of `row`; the span is
	// marked once on the way out rather than per cell (#401).
	cell* const line = _cells.data() + static_cast<std::size_t>(row) * _columns;
	std::uint16_t col = column;
	// Where the last cluster that owned a column landed, so a zero-width
	// cluster arriving with no base of its own can join it. Absent until the
	// first glyph lands, in which case such a cluster is dropped: there is
	// nothing on this surface for the terminal to attach it to.
	bool have_base = false;
	std::uint16_t base_column = 0;

	for (std::size_t i = 0; i < text.size();) {
		// Printable ASCII on its own (#301): one column, its seeded id, and
		// none of the questions below to ask. The predicate is the
		// substrate's (#305), the one cluster_width short-circuits on - which
		// is why the width below comes from its general half rather than ask
		// it a second time.
		if (grapheme::is_lone_printable_ascii(text, i)) {
			if (col >= _columns)
				break;  // clipped at the right edge, as below
			cell& target = line[col];
			target.glyph = grapheme_ref::of_ascii(text[i]);
			target.pen = pen;
			target.width = 1;
			base_column = col;
			have_base = true;
			++col;
			++i;
			continue;
		}

		const std::size_t end = grapheme::next_boundary(text, i);
		const std::string_view cluster = text.substr(i, end - i);
		i = end;

		if (is_control_cluster(cluster))
			continue;

		const int width = grapheme::cluster_width_general(cluster, policy);
		if (width <= 0) {
			if (have_base) {
				cell& base = line[base_column];
				tl::small_string joined{pool.cluster_of(base.glyph)};
				joined.append(cluster);
				base.glyph = pool.intern(joined);
			}
			continue;
		}

		if (static_cast<int>(col) + width > static_cast<int>(_columns))
			break;  // clipped at the right edge; wrapping is F-38's, not ours

		cell& target = line[col];
		target.glyph = pool.intern(cluster);
		target.pen = pen;
		target.width = static_cast<std::uint8_t>(width);
		base_column = col;
		have_base = true;

		// The columns the cluster covers but does not own. The blitter never
		// emits one: writing the cluster already moved the terminal across them.
		for (int extra = 1; extra < width; ++extra) {
			cell& follower = line[col + extra];
			follower.glyph = grapheme_ref::continuation();
			follower.pen = pen;
			follower.width = 0;
		}
		col = static_cast<std::uint16_t>(col + width);
	}

	if (col > column)
		touch(row, column, col);
	return col;
}

} // namespace lesh::leshper
