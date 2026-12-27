#pragma once

// OWNED BYTES WITH A SMALL BUFFER (#350 stage 6): a variable's value, and what
// `std::string` was in the line editor.
//
// `tl::string` has no small buffer, because what it holds is built a handful of
// times per process. This is the other shape. A variable's value is written a
// million times by `i=$((i+1))` and is usually short; the editor makes and drops
// short strings on the keystroke path - a keymap layer's name, a held key
// prefix, an action name, the typed text of a `.` record. So this type keeps up
// to 23 bytes inside its own 24, with no heap block at all, and a longer value
// in a `tl::alloc` block.
//
// Stage 6a (the runtime) and stage 6b (the editor) each wrote one, in parallel:
// 6a the compact representation, 6b a template of about 48 bytes with the
// std::string-shaped API the editor needs. This is the one type that came out
// of merging them: 6a's layout, 6b's operations.
//
// A WRITE REUSES WHAT IS THERE. `assign` copies into the bytes the string
// already has whenever the new value fits them - inline or heap - so a loop
// that re-sets a variable allocates nothing after its first pass (#276), and a
// heap value that shrinks keeps its block for the next write. `clear` keeps the
// block too, so a buffer cleared and refilled every keystroke allocates once.
// A value that does not fit takes a block at least twice the old one, so
// `s=$s.x` grows its block a logarithmic number of times.
//
// EDITS IN PLACE. `replace`, `insert` and `erase` move the tail inside the
// storage and allocate only when the result outgrows the capacity. A source
// that points into this string is copied out first. `substr` and `find` answer
// in views and offsets and allocate nothing.
//
// IMPLICIT FROM ANYTHING THAT IS A `string_view`: a literal, a view, a
// `tl::string`, or a test's `std::string`. That is what lets a value type that
// holds one keep its aggregate initialisation (`pager_candidate{"bin", kind}`).
// It converts back to `std::string_view` the same way, which is how it is read.
//
// LAYOUT. 24 bytes, read through the last one:
//   inline  bytes[0..22] hold the value, bytes[23] holds 23 - size. A value of
//           exactly 23 bytes makes that byte 0, which is also its NUL.
//   heap    {pointer, size, capacity}; the capacity word's top byte has its high
//           bit set (the tag), which an inline count of at most 23 never has.
// That reading of the last byte assumes a little-endian machine, which every
// target lesh builds for is; the static_assert below says so.
//
// Bytes, not text: a NUL or invalid UTF-8 inside is kept and `size()` counts
// bytes. `data()` is always NUL-terminated, so `c_str()` is a C string up to the
// first NUL inside, as `std::string`'s is.

#include "leshtl/heap.h"

#include <bit>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <new>
#include <string_view>
#include <type_traits>

namespace lesh::tl {

class small_string;

namespace detail {
// Anything else that converts to a view - `tl::string`, a test's `std::string` -
// but not a C string, a view or a small_string, which have their own overloads.
template <typename S>
concept other_string_view_source =
	!std::is_same_v<std::remove_cvref_t<S>, small_string>
	&& !std::is_same_v<std::remove_cvref_t<S>, std::string_view>
	&& std::is_convertible_v<const S&, std::string_view>
	&& !std::is_convertible_v<const S&, const char*>;
} // namespace detail

class small_string {
	static_assert(std::endian::native == std::endian::little,
	              "the tag is the top byte of the capacity word");
	static_assert(sizeof(void*) == 8, "three 8-byte words");

public:
	using size_type = std::size_t;
	using value_type = char;
	using iterator = char*;
	using const_iterator = const char*;
	static constexpr size_type npos = std::string_view::npos;
	static constexpr size_type inline_capacity = 23;

	small_string() noexcept { set_inline_size(0); }

	small_string(std::string_view text) {
		set_inline_size(0);
		assign(text);
	}
	small_string(const char* text) : small_string(std::string_view{text}) {}
	small_string(const char* bytes, size_type count)
		: small_string(std::string_view{bytes, count}) {}
	template <detail::other_string_view_source S>
	small_string(const S& text) : small_string(std::string_view{text}) {}

	small_string(size_type count, char fill) {
		set_inline_size(0);
		append(count, fill);
	}

	small_string(const small_string& other) {
		set_inline_size(0);
		assign(other.view());
	}
	small_string(small_string&& other) noexcept {
		_rep = other._rep;
		other.set_inline_size(0);
	}

	small_string& operator=(const small_string& other) {
		if (this != &other)
			assign(other.view());
		return *this;
	}
	small_string& operator=(small_string&& other) noexcept {
		if (this == &other)
			return *this;
		if (!other.on_heap()) {
			// Its bytes are in its object; copying them keeps any block of ours.
			assign_inline_source(other);
			other.set_inline_size(0);
			return *this;
		}
		release();
		_rep = other._rep;
		other.set_inline_size(0);
		return *this;
	}
	small_string& operator=(std::string_view text) { return assign(text); }
	small_string& operator=(const char* text) { return assign(std::string_view{text}); }

	~small_string() { release(); }

	// --- Reading ------------------------------------------------------------

	[[nodiscard]] bool on_heap() const noexcept {
		return (static_cast<unsigned char>(_rep.bytes[inline_capacity]) & 0x80u) != 0;
	}
	[[nodiscard]] size_type size() const noexcept {
		return on_heap() ? _rep.heap.size : inline_size();
	}
	[[nodiscard]] size_type length() const noexcept { return size(); }
	[[nodiscard]] size_type capacity() const noexcept {
		return on_heap() ? (_rep.heap.capacity & ~kTagBits) : inline_capacity;
	}
	[[nodiscard]] bool empty() const noexcept { return size() == 0; }
	// Whether the shell has the memory (#493) for a value of `n` bytes here.
	[[nodiscard]] bool can_hold(size_type n) const noexcept {
		return n < memory_limit::kCounted ||
		       (!memory_limit::passed() && (n <= capacity() || memory_limit::has_room(grown(n))));
	}

	[[nodiscard]] const char* data() const noexcept {
		return on_heap() ? _rep.heap.data : _rep.bytes;
	}
	[[nodiscard]] char* data() noexcept { return on_heap() ? _rep.heap.data : _rep.bytes; }
	[[nodiscard]] const char* c_str() const noexcept { return data(); }
	// One test of the tag for both halves: this is what every variable read is.
	[[nodiscard]] std::string_view view() const noexcept {
		if (on_heap())
			return {_rep.heap.data, _rep.heap.size};
		return {_rep.bytes, inline_size()};
	}
	operator std::string_view() const noexcept { return view(); }

	// To any other string built from bytes and a length - in practice a test's
	// or an unmigrated caller's `std::string`, which is how one still gets a
	// copy without this header naming the type it is leaving behind.
	template <typename S>
		requires(!std::is_same_v<S, small_string> && !std::is_same_v<S, std::string_view>
		         && std::is_constructible_v<S, const char*, size_type>)
	operator S() const {
		const std::string_view bytes = view();
		return S(bytes.data(), bytes.size());
	}

	[[nodiscard]] iterator begin() noexcept { return data(); }
	[[nodiscard]] iterator end() noexcept { return data() + size(); }
	[[nodiscard]] const_iterator begin() const noexcept { return data(); }
	[[nodiscard]] const_iterator end() const noexcept { return data() + size(); }

	[[nodiscard]] char& operator[](size_type at) noexcept { return data()[at]; }
	[[nodiscard]] const char& operator[](size_type at) const noexcept { return data()[at]; }
	[[nodiscard]] char& front() noexcept { return data()[0]; }
	[[nodiscard]] char front() const noexcept { return data()[0]; }
	[[nodiscard]] char& back() noexcept { return data()[size() - 1]; }
	[[nodiscard]] char back() const noexcept { return data()[size() - 1]; }

	// A VIEW, not a copy: what `std::string::substr` was used for was always
	// read and dropped.
	[[nodiscard]] std::string_view substr(size_type at, size_type count = npos) const noexcept {
		return view().substr(at, count);
	}
	[[nodiscard]] size_type find(char one, size_type from = 0) const noexcept {
		return view().find(one, from);
	}
	[[nodiscard]] size_type find(std::string_view what, size_type from = 0) const noexcept {
		return view().find(what, from);
	}
	[[nodiscard]] size_type rfind(char one, size_type from = npos) const noexcept {
		return view().rfind(one, from);
	}
	[[nodiscard]] size_type rfind(std::string_view what, size_type from = npos) const noexcept {
		return view().rfind(what, from);
	}
	[[nodiscard]] bool starts_with(std::string_view prefix) const noexcept {
		return view().starts_with(prefix);
	}
	[[nodiscard]] bool starts_with(char one) const noexcept { return view().starts_with(one); }
	[[nodiscard]] bool ends_with(std::string_view suffix) const noexcept {
		return view().ends_with(suffix);
	}
	[[nodiscard]] bool ends_with(char one) const noexcept { return view().ends_with(one); }

	// --- Writing ------------------------------------------------------------

	// `text` may be a view of these very bytes. The tag is read once: the
	// `memmove` between would otherwise make the compiler read it again.
	small_string& assign(std::string_view text) {
		const size_type n = text.size();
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
		const size_type wanted = grown(n);
		char* const fresh = allocate(wanted);
		std::memcpy(fresh, text.data(), n);
		adopt(fresh, n, wanted);
		return *this;
	}
	small_string& assign(const char* bytes, size_type count) {
		return assign(std::string_view{bytes, count});
	}
	small_string& assign(size_type count, char fill) {
		clear();
		return append(count, fill);
	}

	small_string& append(std::string_view text) {
		if (text.empty())
			return *this;
		const bool heap = on_heap();
		const size_type had = heap ? _rep.heap.size : inline_size();
		const size_type room = heap ? (_rep.heap.capacity & ~kTagBits) : inline_capacity;
		const size_type n = had + text.size();
		if (n > room) {
			// The old storage is still alive during the copy, so `text` may
			// point into it.
			const size_type wanted = grown(n);
			char* const fresh = allocate(wanted);
			std::memcpy(fresh, heap ? _rep.heap.data : _rep.bytes, had);
			std::memcpy(fresh + had, text.data(), text.size());
			adopt(fresh, n, wanted);
			return *this;
		}
		// No overlap is possible: a source inside this string ends at or before
		// `had`, where the copy starts. One byte - a cell's ASCII cluster, the
		// blitter's commonest append - skips the call.
		char* const base = heap ? _rep.heap.data : _rep.bytes;
		if (text.size() == 1)
			base[had] = text.front();
		else
			std::memcpy(base + had, text.data(), text.size());
		if (heap) {
			base[n] = '\0';
			_rep.heap.size = n;
		} else {
			set_inline_size(n);
		}
		return *this;
	}
	small_string& append(const char* bytes, size_type count) {
		return append(std::string_view{bytes, count});
	}
	small_string& append(size_type count, char fill) {
		if (count == 0)
			return *this;
		const size_type had = size();
		reserve_grown(had + count);
		std::memset(data() + had, fill, count);
		set_size(had + count);
		return *this;
	}
	small_string& push_back(char one) { return append(std::string_view{&one, 1}); }
	void pop_back() noexcept { set_size(size() - 1); }

	small_string& operator+=(std::string_view text) { return append(text); }
	small_string& operator+=(const char* text) { return append(std::string_view{text}); }
	small_string& operator+=(char one) { return push_back(one); }

	// Replaces [at, at + count) with `with`. `count` is clamped to the end.
	small_string& replace(size_type at, size_type count, std::string_view with) {
		const size_type had = size();
		if (at > had)
			at = had;
		if (count > had - at)
			count = had - at;
		if (overlaps(with)) {
			const small_string copy{with};
			return replace(at, count, copy.view());
		}
		const size_type tail = had - at - count;
		const size_type n = had - count + with.size();
		if (n > capacity()) {
			const size_type wanted = grown(n);
			char* const fresh = allocate(wanted);
			const char* const old = data();
			std::memcpy(fresh, old, at);
			std::memcpy(fresh + at, with.data(), with.size());
			std::memcpy(fresh + at + with.size(), old + at + count, tail);
			adopt(fresh, n, wanted);
			return *this;
		}
		char* const bytes = data();
		if (with.size() != count && tail != 0)
			std::memmove(bytes + at + with.size(), bytes + at + count, tail);
		if (!with.empty())
			std::memcpy(bytes + at, with.data(), with.size());
		set_size(n);
		return *this;
	}
	small_string& replace(size_type at, size_type count, const char* bytes, size_type length) {
		return replace(at, count, std::string_view{bytes, length});
	}
	small_string& insert(size_type at, std::string_view with) { return replace(at, 0, with); }
	small_string& insert(size_type at, const char* bytes, size_type length) {
		return replace(at, 0, std::string_view{bytes, length});
	}
	small_string& insert(size_type at, size_type count, char fill) {
		const small_string run(count, fill);
		return replace(at, 0, run.view());
	}
	small_string& erase(size_type at = 0, size_type count = npos) {
		return replace(at, count, std::string_view{});
	}

	// Grows with `fill`, or cuts the tail. The capacity stays either way.
	void resize(size_type wanted, char fill = '\0') {
		const size_type had = size();
		if (wanted <= had) {
			set_size(wanted);
			return;
		}
		append(wanted - had, fill);
	}

	void reserve(size_type wanted) {
		if (wanted <= capacity())
			return;
		const size_type had = size();
		char* const fresh = allocate(wanted);
		std::memcpy(fresh, data(), had);
		adopt(fresh, had, wanted);
	}

	// Empty; the block, if there is one, is kept.
	void clear() noexcept { set_size(0); }

	// Frees a heap block and goes back to the inline buffer, empty. What a
	// value that will not be written again should do with a large block.
	void reset() noexcept {
		release();
		set_inline_size(0);
	}

	// Nothing in the representation points into the object, so the three words
	// trade places as they are.
	void swap(small_string& other) noexcept {
		const rep held = _rep;
		_rep = other._rep;
		other._rep = held;
	}

	// --- Comparing ----------------------------------------------------------

	friend bool operator==(const small_string& a, const small_string& b) noexcept {
		return a.view() == b.view();
	}
	friend bool operator==(const small_string& a, std::string_view b) noexcept {
		return a.view() == b;
	}
	friend bool operator==(const small_string& a, const char* b) noexcept {
		return a.view() == std::string_view{b};
	}
	// Anything else that is a view, as an exact match, which the implicit
	// constructor would otherwise make ambiguous.
	template <detail::other_string_view_source S>
	friend bool operator==(const small_string& a, const S& b) noexcept {
		return a.view() == std::string_view{b};
	}

	friend std::strong_ordering operator<=>(const small_string& a, const small_string& b) noexcept {
		return a.view() <=> b.view();
	}
	friend std::strong_ordering operator<=>(const small_string& a, std::string_view b) noexcept {
		return a.view() <=> b;
	}

	// Concatenation, for the cold paths that build a message or a name.
	friend small_string operator+(const small_string& a, std::string_view b) {
		small_string out;
		out.reserve(a.size() + b.size());
		out.append(a.view());
		out.append(b);
		return out;
	}
	friend small_string operator+(const small_string& a, const small_string& b) {
		return a + b.view();
	}
	friend small_string operator+(const small_string& a, const char* b) {
		return a + std::string_view{b};
	}
	friend small_string operator+(const small_string& a, char b) {
		return a + std::string_view{&b, 1};
	}
	friend small_string operator+(const char* a, const small_string& b) {
		return small_string{a} + b.view();
	}
	template <detail::other_string_view_source S>
	friend small_string operator+(const small_string& a, const S& b) {
		return a + std::string_view{b};
	}
	template <detail::other_string_view_source S>
	friend small_string operator+(const S& a, const small_string& b) {
		return small_string{std::string_view{a}} + b.view();
	}

private:
	static constexpr size_type kTagBits = size_type{0x80} << 56;

	static char* allocate(size_type capacity) {
		char* const block = static_cast<char*>(tl::alloc(capacity + 1));
		if (block == nullptr)
			tl::out_of_memory();
		return block;
	}

	[[nodiscard]] size_type inline_size() const noexcept {
		return inline_capacity - static_cast<unsigned char>(_rep.bytes[inline_capacity]);
	}

	// At least twice what there is now, so repeated growth is logarithmic.
	[[nodiscard]] size_type grown(size_type wanted) const noexcept {
		const size_type doubled = capacity() * 2;
		return doubled > wanted ? doubled : wanted;
	}

	void reserve_grown(size_type wanted) {
		if (wanted > capacity())
			reserve(grown(wanted));
	}

	// `fresh` already holds the `size` bytes it should; the old block goes.
	void adopt(char* fresh, size_type size, size_type capacity) noexcept {
		release();
		fresh[size] = '\0';
		_rep.heap.data = fresh;
		_rep.heap.size = size;
		_rep.heap.capacity = capacity | kTagBits;
	}

	void release() noexcept {
		if (on_heap())
			tl::free(_rep.heap.data);
	}

	// Copies an inline value of `other`'s into whatever storage this has.
	void assign_inline_source(const small_string& other) noexcept {
		const size_type n = other.inline_size();
		if (on_heap()) {
			std::memcpy(_rep.heap.data, other._rep.bytes, n + 1);
			_rep.heap.size = n;
		} else {
			_rep = other._rep;
		}
	}

	void set_inline_size(size_type n) noexcept {
		_rep.bytes[n] = '\0';
		_rep.bytes[inline_capacity] = static_cast<char>(inline_capacity - n);
	}

	void set_size(size_type n) noexcept {
		if (on_heap()) {
			_rep.heap.size = n;
			_rep.heap.data[n] = '\0';
		} else {
			set_inline_size(n);
		}
	}

	[[nodiscard]] bool overlaps(std::string_view text) const noexcept {
		if (text.empty())
			return false;
		const char* const first = data();
		return text.data() >= first && text.data() <= first + size();
	}

	union rep {
		struct {
			char* data;
			size_type size;
			size_type capacity;
		} heap;
		char bytes[24];
	};
	rep _rep;
};

static_assert(sizeof(small_string) == 24);

} // namespace lesh::tl
