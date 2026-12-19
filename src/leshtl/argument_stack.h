#pragma once

// A STACK OF ARGUMENT LISTS, PACKED (#350 stage 3, ADR-0019).
//
// The positional parameters: one list per function call in progress, the
// shell's own at the bottom. Each list ("frame") is its arguments' bytes,
// NUL-terminated and back to back, plus an offsets array that says where each
// one starts. A call pushes a frame, its return pops it, `set --` replaces the
// top one and `shift` moves a counter.
//
// WHAT IT COSTS. A push copies the arguments' bytes into the stack and writes
// n+1 offsets, with no allocation per argument and, once the stack is warm, no
// allocation at all: a pop only rewinds, and the next push writes over the same
// bytes. `shift` is O(1) and moves nothing. `set -- $(seq 100000)` is one byte
// block and one offsets array, where a `vector<string>` was 100k strings.
//
// THE STABILITY CONTRACT, which is what the bytes being in blocks is for:
//
//   * A view into a frame - `at(i)`, `c_str(i)` - stays valid while frames
//     are pushed above it and popped again. The bytes live in blocks that are
//     never moved or freed while the stack lives; a frame that does not fit in
//     the rest of the current block starts a new block rather than growing the
//     old one. So `f "$@"` may copy the caller's arguments into a frame for f
//     while the caller's are still being read.
//   * `shift` invalidates nothing: the bytes stay where they were.
//   * `replace` (`set --`) and `pop` INVALIDATE every view into the frame they
//     replace or pop. Its bytes are reused. Anyone who reads the positional
//     parameters and then runs code that could `set --` - a `for` loop with no
//     word list running its body - copies them first.
//   * `replace` may itself be handed views into the frame it replaces
//     (`set -- "$@" x`, when the arguments point at the frame): it notices,
//     builds the new frame above the old one and moves it down afterwards.
//
// INLINE CAPACITY. The first block, the first offsets and the first frames
// live in the object, so a shell whose arguments fit, and the shallow calls
// most scripts make, never allocate at all.
//
// A frame holds fewer than 2^31 bytes and the stack fewer than 2^31 offsets;
// past that a push throws std::bad_alloc, as an allocation failure does.
//
// ONE THREAD (ADR-0011). Nothing here is atomic.

#include "leshtl/heap.h"

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <new>
#include <string_view>

namespace lesh::tl {

template <std::uint32_t InlineBytes = 256, std::uint32_t InlineOffsets = 32,
          std::uint32_t InlineFrames = 4>
class argument_stack {
	static_assert(InlineOffsets >= 2 && InlineFrames >= 1);

public:
	argument_stack() noexcept {
		_blocks[0] = {_inline_bytes, InlineBytes};
		_frames[0] = frame{_inline_bytes, 0, 0, 0, 0, 0, 0, 0};
		_offsets[0] = 0;
		_offsets_size = 1;
		_depth = 1;
	}

	argument_stack(const argument_stack&) = delete;
	argument_stack& operator=(const argument_stack&) = delete;

	~argument_stack() {
		for (std::uint32_t b = 1; b < kMaxBlocks; ++b)
			tl::free(_blocks[b].data);
		if (_offsets != _inline_offsets)
			tl::free(_offsets);
		if (_frames != _inline_frames)
			tl::free(_frames);
	}

	// The top frame's arguments, `shift`ed ones excluded. Indices are 0-based.
	[[nodiscard]] std::size_t size() const noexcept {
		const frame& f = top();
		return f.count - f.shifted;
	}
	[[nodiscard]] std::string_view operator[](std::size_t at) const noexcept {
		const frame& f = top();
		const std::uint32_t* off = _offsets + f.first + f.shifted + at;
		return {f.base + off[0], off[1] - off[0] - 1};
	}
	// The same bytes, NUL-terminated - an argv can point at them.
	[[nodiscard]] const char* c_str(std::size_t at) const noexcept {
		const frame& f = top();
		return f.base + _offsets[f.first + f.shifted + at];
	}

	// Frames on the stack, the bottom one included: 1 when no call is running.
	[[nodiscard]] std::size_t depth() const noexcept { return _depth; }

	// Drops the first n arguments of the top frame. False, and nothing dropped,
	// when there are fewer than n.
	bool shift(std::size_t n) noexcept {
		frame& f = top();
		if (n > f.count - f.shifted)
			return false;
		f.shifted += static_cast<std::uint32_t>(n);
		return true;
	}

	// A new top frame of n arguments, `source(i)` returning the i-th as a
	// string_view. It is called twice per argument - once to measure, once to
	// copy, and the copy reads only `.data()` - and may point anywhere, the
	// stack included.
	template <typename Source>
	void push(std::size_t n, Source&& source) {
		if (n == 0) {
			push_empty();  // `f` with no arguments: every call of most loops
			return;
		}
		const std::size_t total = measure(n, source, nullptr, nullptr, nullptr);
		const frame f = place(n, total, source, _offsets_size);
		_offsets_size += static_cast<std::uint32_t>(n) + 1;
		push_frame(f);
	}

	// Pops the top frame. The bottom frame is never popped.
	void pop() noexcept {
		if (_depth <= 1)
			return;
		const frame& f = top();
		_block = f.prev_block;
		_used = f.prev_used;
		_offsets_size = f.first;
		--_depth;
	}

	// The top frame's arguments become these n (`set --`), and nothing is
	// shifted any more. Views into the old top frame are invalid afterwards.
	template <typename Source>
	void replace(std::size_t n, Source&& source) {
		frame& old = top();
		const char* const old_begin = old.base;
		const char* const old_end = _blocks[old.block].data + _used;
		bool aliases = false;
		// Measured into the offsets above the top frame's, which nothing reads.
		const std::uint32_t scratch = _offsets_size;
		const std::size_t total =
			old_end != old_begin ? measure(n, source, old_begin, old_end, &aliases)
			                     : measure(n, source, nullptr, nullptr, nullptr);
		const std::uint32_t first = old.first;
		const std::uint32_t old_block = old.block;
		const std::uint32_t old_at = old.begin;
		const std::uint32_t prev_block = old.prev_block;
		const std::uint32_t prev_used = old.prev_used;
		frame f;
		if (!aliases) {
			// Nothing reads the old bytes, so the new ones go where they were.
			_block = old_block;
			_used = old_at;
			f = place(n, total, source, scratch);
		} else {
			// Built above the old frame, which the source is still reading,
			// then moved down over it.
			f = place(n, total, source, scratch);
			if (f.block == old_block) {
				char* const to = _blocks[old_block].data + old_at;
				std::memmove(to, f.base, total);
				f.base = to;
				f.begin = old_at;
				_used = old_at + static_cast<std::uint32_t>(total);
			}
		}
		std::memmove(_offsets + first, _offsets + scratch, (n + 1) * sizeof(std::uint32_t));
		_offsets_size = first + static_cast<std::uint32_t>(n) + 1;
		f.first = first;
		f.prev_block = prev_block;
		f.prev_used = prev_used;
		top() = f;
	}

	// Blocks allocated beyond the inline one, for the tests that pin the
	// allocation behaviour.
	[[nodiscard]] std::size_t heap_blocks() const noexcept {
		std::size_t n = 0;
		for (std::uint32_t b = 1; b < kMaxBlocks; ++b)
			n += _blocks[b].data != nullptr;
		return n;
	}

private:
	// Each block at least doubles the one before it, so 32 cover any frame
	// smaller than 2^31 bytes.
	static constexpr std::uint32_t kMaxBlocks = 32;
	static constexpr std::size_t kMinBlock = 4096;

	struct block {
		char* data;
		std::size_t capacity;
	};
	struct frame {
		const char* base;         // argument 0's first byte
		std::uint32_t first;      // argument 0's entry in _offsets
		std::uint32_t count;      // arguments, shifted ones included
		std::uint32_t shifted;
		std::uint32_t block;      // the block holding base
		std::uint32_t begin;      // base's offset in that block
		std::uint32_t prev_block; // where the top was before this frame
		std::uint32_t prev_used;
	};

	[[nodiscard]] frame& top() noexcept { return _frames[_depth - 1]; }
	[[nodiscard]] const frame& top() const noexcept { return _frames[_depth - 1]; }

	// Writes the n arguments' offsets at _offsets[_offsets_size], the one past
	// every live frame's, and returns the bytes they take. Given a range, also
	// says whether any argument points into it, in the same pass.
	template <typename Source>
	[[nodiscard]] std::size_t measure(std::size_t n, Source& source, const char* lo,
	                                  const char* hi, bool* aliases) {
		if (n >= UINT32_MAX / 2 - _offsets_size)
			throw std::bad_alloc{};
		reserve_offsets(_offsets_size + n + 1);
		std::uint32_t* const off = _offsets + _offsets_size;
		std::size_t total = 0;
		for (std::size_t i = 0; i < n; ++i) {
			const std::string_view arg = source(i);
			off[i] = static_cast<std::uint32_t>(total);
			total += arg.size() + 1;
			if (total > UINT32_MAX / 2)
				throw std::bad_alloc{};
			if (aliases != nullptr && arg.data() >= lo && arg.data() < hi)
				*aliases = true;
		}
		off[n] = static_cast<std::uint32_t>(total);
		return total;
	}

	// Copies n measured arguments (their offsets at _offsets[at]) to the top of
	// the stack - the rest of the current block, or the next block when they
	// do not fit - and returns their frame, not yet on the stack. Live bytes
	// are never written over and never moved.
	template <typename Source>
	frame place(std::size_t n, std::size_t total, Source& source, std::uint32_t at_offsets) {
		std::uint32_t b = _block;
		std::size_t at = _used;
		if (total > _blocks[b].capacity - at) {
			b = next_block(total);
			at = 0;
		}
		char* const base = _blocks[b].data + at;
		const std::uint32_t* const off = _offsets + at_offsets;
		for (std::size_t i = 0; i < n; ++i) {
			const std::uint32_t length = off[i + 1] - off[i] - 1;
			if (length != 0)
				std::memcpy(base + off[i], source(i).data(), length);
			base[off[i] + length] = '\0';
		}
		const frame f{base, at_offsets, static_cast<std::uint32_t>(n), 0, b,
		              static_cast<std::uint32_t>(at), _block, _used};
		_block = b;
		_used = static_cast<std::uint32_t>(at + total);
		return f;
	}

	// The block after the current one, with room for `total` bytes. A block
	// past the top holds nothing live, so one too small is freed and replaced.
	std::uint32_t next_block(std::size_t total) {
		const std::uint32_t b = _block + 1;
		if (b >= kMaxBlocks)
			throw std::bad_alloc{};
		if (_blocks[b].data != nullptr && _blocks[b].capacity >= total)
			return b;
		tl::free(_blocks[b].data);
		_blocks[b] = {nullptr, 0};
		std::size_t capacity = std::bit_ceil(total);
		if (capacity < _blocks[_block].capacity * 2)
			capacity = _blocks[_block].capacity * 2;
		if (capacity < kMinBlock)
			capacity = kMinBlock;
		if (capacity > UINT32_MAX)  // _used is 32 bits
			capacity = UINT32_MAX;
		char* const data = static_cast<char*>(tl::alloc(capacity));
		if (data == nullptr)
			throw std::bad_alloc{};
		_blocks[b] = {data, capacity};
		return b;
	}

	void reserve_offsets(std::size_t wanted) {
		if (wanted <= _offsets_capacity)
			return;
		std::size_t capacity = std::bit_ceil(wanted);
		if (capacity < std::size_t{_offsets_capacity} * 2)
			capacity = std::size_t{_offsets_capacity} * 2;
		_offsets = grow(_offsets, _inline_offsets, _offsets_size, capacity);
		_offsets_capacity = static_cast<std::uint32_t>(capacity);
	}

	void push_empty() {
		if (_offsets_size == _offsets_capacity) [[unlikely]]
			reserve_offsets(std::size_t{_offsets_size} + 1);
		_offsets[_offsets_size] = 0;
		push_frame(frame{_blocks[_block].data + _used, _offsets_size, 0, 0, _block, _used,
		                 _block, _used});
		++_offsets_size;
	}

	void push_frame(const frame& f) {
		if (_depth == _frames_capacity) [[unlikely]] {
			const std::size_t capacity = std::size_t{_frames_capacity} * 2;
			_frames = grow(_frames, _inline_frames, _depth, capacity);
			_frames_capacity = static_cast<std::uint32_t>(capacity);
		}
		_frames[_depth++] = f;
	}

	// An array out of its inline storage or into a bigger heap block. T is
	// trivially copyable, so the bytes are the objects.
	template <typename T>
	static T* grow(T* data, T* inline_data, std::size_t size, std::size_t capacity) {
		if (data == inline_data) {
			T* const fresh = static_cast<T*>(tl::alloc(capacity * sizeof(T)));
			if (fresh == nullptr)
				throw std::bad_alloc{};
			std::memcpy(fresh, data, size * sizeof(T));
			return fresh;
		}
		T* const fresh = static_cast<T*>(tl::realloc(data, capacity * sizeof(T)));
		if (fresh == nullptr)
			throw std::bad_alloc{};
		return fresh;
	}

	frame* _frames = _inline_frames;
	std::uint32_t* _offsets = _inline_offsets;
	std::uint32_t _depth = 0;
	std::uint32_t _offsets_size = 0;
	std::uint32_t _block = 0; // the block the top of the stack is in
	std::uint32_t _used = 0;  // bytes in use in that block
	std::uint32_t _frames_capacity = InlineFrames;
	std::uint32_t _offsets_capacity = InlineOffsets;
	block _blocks[kMaxBlocks]{};
	frame _inline_frames[InlineFrames];
	std::uint32_t _inline_offsets[InlineOffsets];
	char _inline_bytes[InlineBytes];
};

} // namespace lesh::tl
