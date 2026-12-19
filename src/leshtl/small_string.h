#pragma once

// OWNED BYTES WITH A SMALL BUFFER (#350 stage 6): a variable's value.
//
// `tl::string` has no small buffer, because what it holds is built a handful of
// times per process. A variable's value is the opposite: `i=$((i+1))` writes
// one a million times, and most values are short. So this type keeps up to 23
// bytes inside its own 24, with no heap block at all, and a longer value in a
// `tl::alloc` block.
//
// A WRITE REUSES WHAT IS THERE. `assign` copies into the bytes the string
// already has whenever the new value fits them - inline or heap - so a loop
// that re-sets a variable allocates nothing after its first pass (#276), and a
// heap value that shrinks keeps its block for the next write. A value that
// does not fit takes a block at least twice the old one, so `s=$s.x` grows its
// block a logarithmic number of times.
//
// LAYOUT. 24 bytes, read through the last one:
//   inline  bytes[0..22] hold the value, bytes[23] holds 23 - size. A value of
//           exactly 23 bytes makes that byte 0, which is also its NUL.
//   heap    {pointer, size, capacity}; the capacity word's top byte has its high
//           bit set (the tag), which an inline count of at most 23 never has.
// That reading of the last byte assumes a little-endian machine, which every
// target lesh builds for is; the static_assert below says so.
//
// Bytes, not text: a NUL inside is kept, and `c_str()` is a C string only up to
// it. `data()` is always NUL-terminated.

#include "leshtl/heap.h"

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <new>
#include <string_view>

namespace lesh::tl {

class small_string {
	static_assert(std::endian::native == std::endian::little,
	              "the tag is the top byte of the capacity word");
	static_assert(sizeof(void*) == 8, "three 8-byte words");

public:
	static constexpr std::size_t inline_capacity = 23;

	small_string() noexcept { set_inline_size(0); }
	explicit small_string(std::string_view text) {
		set_inline_size(0);
		assign(text);
	}
	small_string(const small_string& other) {
		set_inline_size(0);
		assign(other.view());
	}
	small_string(small_string&& other) noexcept {
		std::memcpy(static_cast<void*>(this), &other, sizeof(*this));
		other.set_inline_size(0);
	}
	small_string& operator=(const small_string& other) {
		if (this != &other)
			assign(other.view());
		return *this;
	}
	small_string& operator=(small_string&& other) noexcept {
		if (this != &other) {
			release();
			std::memcpy(static_cast<void*>(this), &other, sizeof(*this));
			other.set_inline_size(0);
		}
		return *this;
	}
	small_string& operator=(std::string_view text) { return assign(text); }
	~small_string() { release(); }

	[[nodiscard]] bool on_heap() const noexcept {
		return (static_cast<unsigned char>(_rep.bytes[inline_capacity]) & 0x80u) != 0;
	}
	[[nodiscard]] std::size_t size() const noexcept {
		return on_heap() ? _rep.heap.size
		                 : inline_capacity - static_cast<unsigned char>(_rep.bytes[inline_capacity]);
	}
	[[nodiscard]] std::size_t capacity() const noexcept {
		return on_heap() ? (_rep.heap.capacity & ~kTagBits) : inline_capacity;
	}
	[[nodiscard]] bool empty() const noexcept { return size() == 0; }
	[[nodiscard]] const char* data() const noexcept {
		return on_heap() ? _rep.heap.data : _rep.bytes;
	}
	[[nodiscard]] char* data() noexcept { return on_heap() ? _rep.heap.data : _rep.bytes; }
	[[nodiscard]] const char* c_str() const noexcept { return data(); }
	// One test of the tag for both halves: this is what every variable read is.
	[[nodiscard]] std::string_view view() const noexcept {
		if (on_heap())
			return {_rep.heap.data, _rep.heap.size};
		return {_rep.bytes,
		        inline_capacity - static_cast<unsigned char>(_rep.bytes[inline_capacity])};
	}
	operator std::string_view() const noexcept { return view(); }

	[[nodiscard]] char operator[](std::size_t at) const noexcept { return data()[at]; }
	[[nodiscard]] char back() const noexcept { return data()[size() - 1]; }

	// `text` may be a view of these very bytes. The tag is read once: the
	// `memmove` between would otherwise make the compiler read it again.
	small_string& assign(std::string_view text) {
		const std::size_t n = text.size();
		if (!on_heap()) {
			if (n <= inline_capacity) {
				if (n != 0)
					std::memmove(_rep.bytes, text.data(), n);
				set_inline_size(n);
				return *this;
			}
		} else if (n <= (_rep.heap.capacity & ~kTagBits)) {
			char* const into = _rep.heap.data;
			if (n != 0)
				std::memmove(into, text.data(), n);
			into[n] = '\0';
			_rep.heap.size = n;
			return *this;
		}
		// A fresh block, filled before the old one goes, so `text` may still
		// point into the old one.
		const std::size_t old = capacity();
		std::size_t wanted = old * 2;
		if (wanted < n)
			wanted = n;
		char* const fresh = allocate(wanted);
		std::memcpy(fresh, text.data(), n);
		fresh[n] = '\0';
		release();
		_rep.heap.data = fresh;
		_rep.heap.size = n;
		_rep.heap.capacity = wanted | kTagBits;
		return *this;
	}

	small_string& append(std::string_view text) {
		if (text.empty())
			return *this;
		const std::size_t had = size();
		const std::size_t n = had + text.size();
		if (n > capacity()) {
			const std::size_t old = capacity();
			std::size_t wanted = old * 2;
			if (wanted < n)
				wanted = n;
			char* const fresh = allocate(wanted);
			std::memcpy(fresh, data(), had);
			std::memcpy(fresh + had, text.data(), text.size());
			fresh[n] = '\0';
			release();
			_rep.heap.data = fresh;
			_rep.heap.size = n;
			_rep.heap.capacity = wanted | kTagBits;
			return *this;
		}
		std::memmove(data() + had, text.data(), text.size());
		set_size(n);
		return *this;
	}
	small_string& append(const char* bytes, std::size_t count) { return append(std::string_view{bytes, count}); }
	small_string& push_back(char one) { return append(std::string_view{&one, 1}); }
	small_string& operator+=(std::string_view text) { return append(text); }
	small_string& operator+=(char one) { return push_back(one); }

	void clear() noexcept { set_size(0); }

	// Frees a heap block and goes back to the inline buffer, empty. What a
	// value that will not be written again should do with a large block.
	void reset() noexcept {
		release();
		set_inline_size(0);
	}

	friend bool operator==(const small_string& a, std::string_view b) noexcept {
		return a.view() == b;
	}
	friend bool operator==(const small_string& a, const small_string& b) noexcept {
		return a.view() == b.view();
	}

private:
	static constexpr std::size_t kTagBits = std::size_t{0x80} << 56;

	static char* allocate(std::size_t capacity) {
		char* const block = static_cast<char*>(tl::alloc(capacity + 1));
		if (block == nullptr)
			throw std::bad_alloc{};
		return block;
	}

	void release() noexcept {
		if (on_heap())
			tl::free(_rep.heap.data);
	}

	void set_inline_size(std::size_t n) noexcept {
		_rep.bytes[n] = '\0';
		_rep.bytes[inline_capacity] = static_cast<char>(inline_capacity - n);
	}

	void set_size(std::size_t n) noexcept {
		if (on_heap()) {
			_rep.heap.size = n;
			_rep.heap.data[n] = '\0';
		} else {
			set_inline_size(n);
		}
	}

	union rep {
		struct {
			char* data;
			std::size_t size;
			std::size_t capacity;
		} heap;
		char bytes[24];
	} _rep;
};

static_assert(sizeof(small_string) == 24);

} // namespace lesh::tl
