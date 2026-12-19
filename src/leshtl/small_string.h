#pragma once

// OWNED BYTES WITH ROOM FOR N IN THE OBJECT (#350 stage 6b): what `std::string`
// was in the line editor, where short strings are created and dropped on the
// keystroke path - a keymap layer's name, a held key prefix, an action name, the
// typed text of a `.` record - and the small-string buffer is what kept them
// off the heap.
//
// `tl::string` (stage 5) has no small buffer on purpose: its values are paths
// and diagnostics, made a handful of times per process. This is the other
// shape. The first N bytes live in the object; past them the bytes move to a
// block from `tl::alloc` and stay there, capacity kept, until the object goes -
// so a string that is cleared and refilled every keystroke allocates once.
//
// Bytes, not text: a NUL or invalid UTF-8 inside is kept and `size()` counts
// bytes. Always NUL-terminated, so `c_str()` is a C string up to the first NUL
// inside, as `std::string`'s is.
//
// IMPLICIT FROM ANYTHING THAT IS A `string_view`: a literal, a view, a
// `tl::string`, or a test's `std::string`. That is what lets a value type that
// holds one keep its aggregate initialisation (`pager_candidate{"bin", kind}`).
// It converts back to `std::string_view` the same way, which is how it is read.
//
// EDITS IN PLACE. `replace`, `insert` and `erase` move the tail inside the
// block and allocate only when the result outgrows the capacity, growing to at
// least twice it. A source that points into this string is copied out first.
// `substr` and `find` answer in views and offsets and allocate nothing.

#include "leshtl/heap.h"

#include <compare>
#include <cstddef>
#include <cstring>
#include <new>
#include <string_view>
#include <type_traits>
#include <utility>

namespace lesh::tl {

template <std::size_t N = 23>
class small_string {
	static_assert(N > 0, "a small_string with no room in the object is a tl::string");

public:
	using size_type = std::size_t;
	using value_type = char;
	using iterator = char*;
	using const_iterator = const char*;
	static constexpr size_type npos = std::string_view::npos;
	static constexpr size_type inline_capacity = N;

	small_string() noexcept { _inline[0] = '\0'; }

	small_string(std::string_view text) {
		_inline[0] = '\0';
		assign(text);
	}
	small_string(const char* text) : small_string(std::string_view{text}) {}
	small_string(const char* bytes, size_type count)
		: small_string(std::string_view{bytes, count}) {}

	// Anything else that converts to a view: `tl::string`, a test's `std::string`.
	template <typename S>
		requires(std::is_convertible_v<const S&, std::string_view>
		         && !std::is_convertible_v<const S&, const char*>
		         && !std::is_same_v<std::remove_cvref_t<S>, std::string_view>
		         && !std::is_same_v<std::remove_cvref_t<S>, small_string>)
	small_string(const S& text) : small_string(std::string_view{text}) {}

	small_string(size_type count, char fill) {
		_inline[0] = '\0';
		resize(count, fill);
	}

	small_string(const small_string& other) {
		_inline[0] = '\0';
		assign(other.view());
	}

	small_string(small_string&& other) noexcept { take(other); }

	small_string& operator=(const small_string& other) {
		if (this != &other)
			assign(other.view());
		return *this;
	}

	small_string& operator=(small_string&& other) noexcept {
		if (this == &other)
			return *this;
		if (other._heap == nullptr) {
			// Its bytes are in its object; copying them keeps any block of ours.
			std::memcpy(data(), other._inline, other._size + 1);
			_size = other._size;
			other.clear();
			return *this;
		}
		tl::free(_heap);
		take(other);
		return *this;
	}

	small_string& operator=(std::string_view text) { return assign(text); }
	small_string& operator=(const char* text) { return assign(std::string_view{text}); }

	~small_string() { tl::free(_heap); }

	// --- Reading ------------------------------------------------------------

	[[nodiscard]] size_type size() const noexcept { return _size; }
	[[nodiscard]] size_type length() const noexcept { return _size; }
	[[nodiscard]] size_type capacity() const noexcept { return _capacity; }
	[[nodiscard]] bool empty() const noexcept { return _size == 0; }
	// Whether the bytes have left the object.
	[[nodiscard]] bool spilled() const noexcept { return _heap != nullptr; }

	[[nodiscard]] char* data() noexcept { return _heap != nullptr ? _heap : _inline; }
	[[nodiscard]] const char* data() const noexcept { return _heap != nullptr ? _heap : _inline; }
	[[nodiscard]] const char* c_str() const noexcept { return data(); }
	[[nodiscard]] std::string_view view() const noexcept { return {data(), _size}; }
	operator std::string_view() const noexcept { return view(); }

	// To any other string built from bytes and a length - in practice a test's
	// or an unmigrated caller's `std::string`, which is how one still gets a
	// copy without this header naming the type it is leaving behind.
	template <typename S>
		requires(std::is_constructible_v<S, const char*, size_type>
		         && !std::is_same_v<S, std::string_view> && !std::is_same_v<S, small_string>)
	operator S() const {
		return S(data(), _size);
	}

	[[nodiscard]] iterator begin() noexcept { return data(); }
	[[nodiscard]] iterator end() noexcept { return data() + _size; }
	[[nodiscard]] const_iterator begin() const noexcept { return data(); }
	[[nodiscard]] const_iterator end() const noexcept { return data() + _size; }

	[[nodiscard]] char& operator[](size_type at) noexcept { return data()[at]; }
	[[nodiscard]] const char& operator[](size_type at) const noexcept { return data()[at]; }
	[[nodiscard]] char& front() noexcept { return data()[0]; }
	[[nodiscard]] char front() const noexcept { return data()[0]; }
	[[nodiscard]] char& back() noexcept { return data()[_size - 1]; }
	[[nodiscard]] char back() const noexcept { return data()[_size - 1]; }

	// A VIEW, not a copy: what `std::string::substr` was used for here was always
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

	small_string& assign(std::string_view text) {
		if (text.size() > _capacity) {
			char* const fresh = allocate(text.size());
			std::memcpy(fresh, text.data(), text.size());
			adopt(fresh, text.size());
		} else if (!text.empty()) {
			std::memmove(data(), text.data(), text.size());
		}
		set_size(text.size());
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
		const size_type wanted = _size + text.size();
		if (wanted > _capacity) {
			// The old block is still alive during the copy, so `text` may point
			// into it.
			char* const fresh = allocate(grown(wanted));
			std::memcpy(fresh, data(), _size);
			std::memcpy(fresh + _size, text.data(), text.size());
			adopt(fresh, grown(wanted));
		} else {
			// No overlap is possible: a source inside this string ends at or
			// before `_size`, where the copy starts. One byte - a cell's ASCII
			// cluster, the blitter's commonest append - skips the call.
			char* const at = data() + _size;
			if (text.size() == 1)
				*at = text.front();
			else
				std::memcpy(at, text.data(), text.size());
		}
		set_size(wanted);
		return *this;
	}
	small_string& append(const char* bytes, size_type count) {
		return append(std::string_view{bytes, count});
	}
	small_string& append(size_type count, char fill) {
		if (count == 0)
			return *this;
		reserve_grown(_size + count);
		std::memset(data() + _size, fill, count);
		set_size(_size + count);
		return *this;
	}
	small_string& push_back(char one) {
		if (_size == _capacity)
			reserve_grown(_size + 1);
		data()[_size] = one;
		set_size(_size + 1);
		return *this;
	}
	void pop_back() noexcept { set_size(_size - 1); }

	small_string& operator+=(std::string_view text) { return append(text); }
	small_string& operator+=(const char* text) { return append(std::string_view{text}); }
	small_string& operator+=(char one) { return push_back(one); }

	// Replaces [at, at + count) with `with`. `count` is clamped to the end.
	small_string& replace(size_type at, size_type count, std::string_view with) {
		if (at > _size)
			at = _size;
		if (count > _size - at)
			count = _size - at;
		if (overlaps(with)) {
			const small_string copy{with};
			return replace(at, count, copy.view());
		}
		const size_type tail = _size - at - count;
		const size_type wanted = _size - count + with.size();
		if (wanted > _capacity) {
			const size_type capacity = grown(wanted);
			char* const fresh = allocate(capacity);
			std::memcpy(fresh, data(), at);
			std::memcpy(fresh + at, with.data(), with.size());
			std::memcpy(fresh + at + with.size(), data() + at + count, tail);
			adopt(fresh, capacity);
		} else {
			char* const bytes = data();
			if (with.size() != count && tail != 0)
				std::memmove(bytes + at + with.size(), bytes + at + count, tail);
			if (!with.empty())
				std::memcpy(bytes + at, with.data(), with.size());
		}
		set_size(wanted);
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
		if (wanted <= _size) {
			set_size(wanted);
			return;
		}
		append(wanted - _size, fill);
	}

	void reserve(size_type wanted) {
		if (wanted <= _capacity)
			return;
		char* const fresh = allocate(wanted);
		std::memcpy(fresh, data(), _size);
		adopt(fresh, wanted);
		set_size(_size);
	}

	// Empty; the block, if there is one, is kept.
	void clear() noexcept { set_size(0); }

	void swap(small_string& other) noexcept {
		small_string held{std::move(other)};
		other = std::move(*this);
		*this = std::move(held);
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
	// Anything else that is a view - `tl::string`, a test's `std::string` - as an
	// exact match, which the implicit constructor would otherwise make ambiguous.
	template <typename S>
		requires(std::is_convertible_v<const S&, std::string_view>
		         && !std::is_convertible_v<const S&, const char*>
		         && !std::is_same_v<std::remove_cvref_t<S>, std::string_view>
		         && !std::is_same_v<std::remove_cvref_t<S>, small_string>)
	friend bool operator==(const small_string& a, const S& b) noexcept {
		return a.view() == std::string_view{b};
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
	template <typename S>
		requires(std::is_convertible_v<const S&, std::string_view>
		         && !std::is_convertible_v<const S&, const char*>
		         && !std::is_same_v<std::remove_cvref_t<S>, small_string>)
	friend small_string operator+(const small_string& a, const S& b) {
		return a + std::string_view{b};
	}
	template <typename S>
		requires(std::is_convertible_v<const S&, std::string_view>
		         && !std::is_convertible_v<const S&, const char*>
		         && !std::is_same_v<std::remove_cvref_t<S>, small_string>)
	friend small_string operator+(const S& a, const small_string& b) {
		return small_string{std::string_view{a}} + b.view();
	}

	friend std::strong_ordering operator<=>(const small_string& a, const small_string& b) noexcept {
		return a.view() <=> b.view();
	}
	friend std::strong_ordering operator<=>(const small_string& a, std::string_view b) noexcept {
		return a.view() <=> b;
	}

private:
	static char* allocate(size_type capacity) {
		char* const block = static_cast<char*>(tl::alloc(capacity + 1));
		if (block == nullptr)
			throw std::bad_alloc{};
		return block;
	}

	[[nodiscard]] size_type grown(size_type wanted) const noexcept {
		const size_type doubled = _capacity * 2;
		return doubled > wanted ? doubled : wanted;
	}

	void reserve_grown(size_type wanted) {
		if (wanted > _capacity)
			reserve(grown(wanted));
	}

	// `fresh` already holds the bytes it should; the old block goes.
	void adopt(char* fresh, size_type capacity) noexcept {
		tl::free(_heap);
		_heap = fresh;
		_capacity = capacity;
	}

	void set_size(size_type size) noexcept {
		_size = size;
		data()[size] = '\0';
	}

	[[nodiscard]] bool overlaps(std::string_view text) const noexcept {
		if (text.empty())
			return false;
		const char* const first = data();
		return text.data() >= first && text.data() <= first + _size;
	}

	// Takes `other`'s bytes; `other` is left empty, in its own buffer.
	void take(small_string& other) noexcept {
		if (other._heap != nullptr) {
			_heap = other._heap;
			_capacity = other._capacity;
			other._heap = nullptr;
			other._capacity = N;
		} else {
			std::memcpy(_inline, other._inline, other._size + 1);
		}
		_size = other._size;
		other._size = 0;
		other._inline[0] = '\0';
	}

	char* _heap = nullptr;
	size_type _size = 0;
	size_type _capacity = N;
	char _inline[N + 1];
};

} // namespace lesh::tl
