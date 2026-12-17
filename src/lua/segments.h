#pragma once

// The typed prompt's segment pool (#284, ADR-0013 "Prompts are typed values").
//
// A SEGMENT IS ONE INTEGER, AN INTERNED ID, as a key and a style are. Every
// `lesh.prompt` constructor - `P.path(style)`, `P.literal(text, style)`,
// `P.group(...)`, `P(...)` - interns one row here and answers its id; nothing
// is built on the Lua heap. A group's or a prompt's row holds its children's
// row indices, contiguous in one array, so `P(...)` takes its segments as
// varargs and keeps no table.
//
// INTERNED: an identical call answers the same id, so composing the same
// prompt again is a hash lookup and allocates nothing. Rows are never freed
// while the state lives, which is what lets an id a user keeps
// (`local branch = P.git(s)`) stand in any number of later `P.set` calls.
//
// STORED DATA. Rows are config-time state: one growth reserve up front, a
// row's strings in `std::string`s (short ones inline), and a row's provenance -
// the file:line that first made it - for a refusal at `set` to name.
//
// `lay_out` turns one prompt row into the `lesh_prompt_segment` array that
// `lesh_prompt_set_surfaces` takes, pointing into the rows; it is valid until
// the next row is added.

#include "ui/prompt/abi.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace lesh::lua {

class segment_pool {
public:
	enum class kind : std::uint8_t { segment, group, prompt };

	// What a constructor asks for. The views are borrowed for the call.
	struct query {
		kind what = kind::segment;
		std::string_view module;
		lesh_prompt_pen pen{};
		std::string_view type;
		std::string_view prefix;
		std::string_view postfix;
		std::span<const std::uint32_t> children;  // row indices
	};

	struct row {
		kind what;
		lesh_prompt_pen pen;
		std::string module;
		std::string type;
		std::string prefix;
		std::string postfix;
		std::uint32_t first_child;
		std::uint32_t child_count;
		std::uint32_t file;  // into `_files`
		std::uint32_t line;
		std::uint64_t hash;
	};

	static constexpr std::uint32_t npos = UINT32_MAX;

	// Ids start at 2^32, past every key code and style id, so a style or a
	// key passed where a segment is wanted is refused rather than misread.
	static constexpr double kFirstId = 4294967296.0;

	segment_pool();

	[[nodiscard]] static double id_of(std::uint32_t index) noexcept { return kFirstId + index; }
	// The row index of `id`, or npos when it names no row.
	[[nodiscard]] std::uint32_t index_of(double id) const noexcept;

	[[nodiscard]] static std::uint64_t hash(const query& q) noexcept;
	// The row equal to `q`, or npos. Allocates nothing.
	[[nodiscard]] std::uint32_t find(const query& q, std::uint64_t h) const noexcept;
	// A new row for `q` (not found before), made at `file:line`.
	std::uint32_t add(const query& q, std::uint64_t h, std::string_view file, std::uint32_t line);

	[[nodiscard]] const row& at(std::uint32_t index) const noexcept { return _rows[index]; }
	[[nodiscard]] std::span<const std::uint32_t> children(const row& r) const noexcept {
		return {_children.data() + r.first_child, r.child_count};
	}
	[[nodiscard]] std::string_view file(const row& r) const noexcept { return _files[r.file]; }
	[[nodiscard]] std::size_t size() const noexcept { return _rows.size(); }

	// How many `lesh_prompt_segment`s prompt row `index` lays out to.
	[[nodiscard]] std::size_t count(std::uint32_t index) const noexcept;
	// Lays out the children of row `index` at `out`, each group's children a
	// contiguous block from `base + next`, as `lesh_prompt_set_surfaces` reads.
	void lay_out(std::uint32_t index, lesh_prompt_segment* base, lesh_prompt_segment* out,
	             std::size_t& next) const noexcept;

	// Child scratch for a constructor's varargs, and the char module's slot:
	// members, so a warm call reuses their capacity.
	std::vector<std::uint32_t>& child_scratch() noexcept { return _child_scratch; }
	std::string& text_scratch() noexcept { return _text_scratch; }
	// `P.set`'s layout block.
	std::vector<lesh_prompt_segment>& layout() noexcept { return _layout; }

private:
	[[nodiscard]] bool equal(const row& r, const query& q) const noexcept;
	void rehash(std::size_t slots);

	std::vector<row> _rows;
	std::vector<std::uint32_t> _children;
	std::vector<std::uint32_t> _slots;  // open addressing over `_rows`, npos empty
	std::vector<std::string> _files;
	std::vector<std::uint32_t> _child_scratch;
	std::string _text_scratch;
	std::vector<lesh_prompt_segment> _layout;
};

} // namespace lesh::lua
