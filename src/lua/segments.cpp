#include "lua/segments.h"

#include <cmath>

namespace lesh::lua {

namespace {

// One growth reserve: the worked example's prompt is 13 rows (seven segments,
// four text, one group, one prompt), a large one a few dozen.
constexpr std::size_t kRows = 64;
constexpr std::size_t kSlots = 128;  // a power of two, kept at least twice the rows

constexpr std::uint64_t kOffset = 1469598103934665603ull;
constexpr std::uint64_t kPrime = 1099511628211ull;

std::uint64_t mix(std::uint64_t h, std::uint64_t v) noexcept {
	for (int i = 0; i < 8; ++i) {
		h ^= (v >> (i * 8)) & 0xff;
		h *= kPrime;
	}
	return h;
}

std::uint64_t mix(std::uint64_t h, std::string_view s) noexcept {
	h = mix(h, s.size());
	for (const char c : s) {
		h ^= static_cast<unsigned char>(c);
		h *= kPrime;
	}
	return h;
}

} // namespace

segment_pool::segment_pool() {
	_rows.reserve(kRows);
	_children.reserve(kRows * 2);
	_slots.assign(kSlots, npos);
	_child_scratch.reserve(32);
	_text_scratch.reserve(32);
	_layout.reserve(kRows);
}

std::uint32_t segment_pool::index_of(double id) const noexcept {
	const double index = id - kFirstId;
	if (!(index >= 0) || index >= static_cast<double>(_rows.size()) || std::floor(index) != index)
		return npos;
	return static_cast<std::uint32_t>(index);
}

std::uint64_t segment_pool::hash(const query& q) noexcept {
	std::uint64_t h = mix(kOffset, static_cast<std::uint64_t>(q.what));
	h = mix(h, q.module);
	h = mix(h, (static_cast<std::uint64_t>(q.pen.fg) << 32) | q.pen.bg);
	h = mix(h, q.pen.attrs);
	h = mix(h, q.type);
	h = mix(h, q.prefix);
	h = mix(h, q.postfix);
	h = mix(h, q.children.size());
	for (const std::uint32_t child : q.children)
		h = mix(h, child);
	return h;
}

bool segment_pool::equal(const row& r, const query& q) const noexcept {
	if (r.what != q.what || r.pen.fg != q.pen.fg || r.pen.bg != q.pen.bg || r.pen.attrs != q.pen.attrs
	    || r.module != q.module || r.type != q.type || r.prefix != q.prefix || r.postfix != q.postfix
	    || r.child_count != q.children.size())
		return false;
	const std::span<const std::uint32_t> mine = children(r);
	for (std::size_t i = 0; i < mine.size(); ++i)
		if (mine[i] != q.children[i])
			return false;
	return true;
}

std::uint32_t segment_pool::find(const query& q, std::uint64_t h) const noexcept {
	const std::size_t mask = _slots.size() - 1;
	for (std::size_t at = h & mask;; at = (at + 1) & mask) {
		const std::uint32_t index = _slots[at];
		if (index == npos)
			return npos;
		if (_rows[index].hash == h && equal(_rows[index], q))
			return index;
	}
}

void segment_pool::rehash(std::size_t slots) {
	_slots.assign(slots, npos);
	const std::size_t mask = slots - 1;
	for (std::uint32_t index = 0; index < _rows.size(); ++index) {
		std::size_t at = _rows[index].hash & mask;
		while (_slots[at] != npos)
			at = (at + 1) & mask;
		_slots[at] = index;
	}
}

std::uint32_t segment_pool::add(const query& q, std::uint64_t h, std::string_view file,
                                std::uint32_t line) {
	std::uint32_t file_index = 0;
	while (file_index < _files.size() && _files[file_index] != file)
		++file_index;
	if (file_index == _files.size())
		_files.emplace_back(file);

	const auto index = static_cast<std::uint32_t>(_rows.size());
	const auto first = static_cast<std::uint32_t>(_children.size());
	_children.insert(_children.end(), q.children.begin(), q.children.end());
	_rows.push_back(row{q.what, q.pen, std::string{q.module}, std::string{q.type},
	                    std::string{q.prefix}, std::string{q.postfix}, first,
	                    static_cast<std::uint32_t>(q.children.size()), file_index, line, h});
	if (_rows.size() * 2 > _slots.size()) {
		rehash(_slots.size() * 2);
	} else {
		const std::size_t mask = _slots.size() - 1;
		std::size_t at = h & mask;
		while (_slots[at] != npos)
			at = (at + 1) & mask;
		_slots[at] = index;
	}
	return index;
}

std::size_t segment_pool::count(std::uint32_t index) const noexcept {
	const row& r = _rows[index];
	std::size_t total = r.child_count;
	for (const std::uint32_t child : children(r))
		if (_rows[child].what == kind::group)
			total += count(child);
	return total;
}

void segment_pool::lay_out(std::uint32_t index, lesh_prompt_segment* base, lesh_prompt_segment* out,
                           std::size_t& next) const noexcept {
	const std::span<const std::uint32_t> list = children(_rows[index]);
	for (std::size_t i = 0; i < list.size(); ++i) {
		const row& r = _rows[list[i]];
		lesh_prompt_segment& seg = out[i];
		seg = lesh_prompt_segment{};
		if (r.what == kind::group) {
			seg.children = base + next;
			seg.child_count = r.child_count;
			lesh_prompt_segment* const block = base + next;
			next += r.child_count;
			lay_out(list[i], base, block, next);
			continue;
		}
		seg.module = r.module.c_str();
		seg.pen = r.pen;
		seg.type = r.type.data();
		seg.type_len = r.type.size();
		seg.prefix = r.prefix.data();
		seg.prefix_len = r.prefix.size();
		seg.postfix = r.postfix.data();
		seg.postfix_len = r.postfix.size();
	}
}

} // namespace lesh::lua
