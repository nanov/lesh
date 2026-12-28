#pragma once

// See output_sink.

#include "leshtl/string.h"

#include <cstddef>
#include <cstdio>
#include <string_view>

namespace lesh::runtime {

// WHERE A BUILTIN'S STANDARD OUTPUT GOES (#291): stdout's stdio buffer, or a
// string - the buffer of a `$( )` the shell runs without a fork, or the value
// `printf -v` assigns.
//
// Buffered either way, never a write(2) per append: stdio's buffer for the one,
// the string's growth for the other, whose capacity the shell keeps between
// substitutions. One pointer test per append is the whole cost of the choice.
class output_sink {
public:
	explicit output_sink(lesh::tl::string* into = nullptr) noexcept : _into(into) {}

	void put(const char* text) { put(std::string_view{text}); }

	void put(char c) {
		if (_into != nullptr)
			_into->push_back(c);
		else
			std::fputc(c, stdout);
	}
	void put(std::string_view text) {
		if (_into != nullptr)
			_into->append(text);
		else
			std::fwrite(text.data(), 1, text.size(), stdout);
	}

	// One conversion, formatted by the C library as dash's `PF` macro formats it.
	// `spec` is a single conversion specification and `stars` the values of its
	// `*`s, `count` of them.
	//
	// FALSE WHEN THE C LIBRARY REFUSED THE CONVERSION - a width past INT_MAX
	// (`%*s 2147483648`) is EOVERFLOW - which dash reports and stops at, status
	// 2. A failed WRITE is not that: it leaves the stream's error flag set, and
	// the executor reports it as `printf: I/O error` the way it does `echo`'s.
	//
	// A REFUSAL WRITES NOTHING, on every C library (#380). glibc's fprintf
	// streams what it has formatted and only then reports the overflow - two
	// gigabytes of blanks before `%*s 2147483648`'s EOVERFLOW - where Apple's
	// refuses first, and so does dash, whose xvsnprintf measures before it
	// writes. A conversion whose width or precision could carry it past
	// INT_MAX is measured first, the same way; any other cannot be refused.
	template <class T>
	[[nodiscard]] bool format(const char* spec, const int* stars, int count, T value) {
		if (_into == nullptr) {
			if (could_overflow(spec, stars, count) && write_into(nullptr, 0, spec, stars, count, value) < 0) [[unlikely]]
				return false;
			return emit(stdout, spec, stars, count, value) >= 0 || std::ferror(stdout) != 0;
		}
		return append_formatted(*_into, spec, stars, count, value);
	}

	template <class T>
	[[nodiscard]] static bool append_formatted(lesh::tl::string& to, const char* spec, const int* stars,
	                                           int count, T value) {
		const int n = write_into(nullptr, 0, spec, stars, count, value);
		if (n <= 0)
			return n == 0;
		// A width the shell has no memory for (#493) is not written, and whoever
		// takes the text finds the limit passed.
		if (!lesh::tl::memory_limit::has_room(static_cast<size_t>(n))) [[unlikely]] {
			lesh::tl::memory_limit::pass();
			return true;
		}
		const size_t at = to.size();
		to.resize(at + static_cast<size_t>(n) + 1);
		(void)write_into(to.data() + at, static_cast<size_t>(n) + 1, spec, stars, count, value);
		to.resize(at + static_cast<size_t>(n));
		return true;
	}

private:
	// A width or precision of nine digits or more, written or starred. The
	// conversion's own text adds a few hundred bytes at most (a `%f` of 1e308),
	// so below this nothing can reach INT_MAX. Out of line and out of the hot
	// text: inlined into printf's directive loop it moved `%s` and `%5s|%d`,
	// which never call it, by about 1% (#380).
	__attribute__((noinline, cold)) static bool could_overflow(const char* spec, const int* stars, int count) noexcept {
		constexpr int kLarge = 100000000;
		for (int i = 0; i < count; ++i)
			if (stars[i] >= kLarge || stars[i] <= -kLarge)
				return true;
		int digits = 0;
		for (const char* at = spec; *at != '\0'; ++at) {
			digits = *at >= '0' && *at <= '9' ? digits + 1 : 0;
			if (digits >= 9)
				return true;
		}
		return false;
	}

	template <class T>
	static int emit(std::FILE* out, const char* spec, const int* stars, int count, T value) {
		switch (count) {
			case 0: return std::fprintf(out, spec, value);
			case 1: return std::fprintf(out, spec, stars[0], value);
			default: return std::fprintf(out, spec, stars[0], stars[1], value);
		}
	}
	template <class T>
	static int write_into(char* to, size_t room, const char* spec, const int* stars, int count,
	                      T value) {
		switch (count) {
			case 0: return std::snprintf(to, room, spec, value);
			case 1: return std::snprintf(to, room, spec, stars[0], value);
			default: return std::snprintf(to, room, spec, stars[0], stars[1], value);
		}
	}

	lesh::tl::string* _into;
};

// A sink for a listing, which is written in many small pieces. For stdout the
// pieces are put together here and handed over by `flush`, one fwrite in place of
// an fputc or fwrite each; a sink that is a string already takes them as they come.
// Call `flush` after each line, so that a message on stderr stays in its place, and
// `flush_if_long` after each element of a list, which may be of any length.
class listing_sink : public output_sink {
public:
	explicit listing_sink(lesh::tl::string* into = nullptr) noexcept
		: output_sink{into != nullptr ? into : &_text} {}
	listing_sink(const listing_sink&) = delete;
	listing_sink& operator=(const listing_sink&) = delete;
	~listing_sink() { flush(); }

	void flush() {
		if (_text.empty())
			return;
		std::fwrite(_text.data(), 1, _text.size(), stdout);
		_text.clear();
	}
	void flush_if_long() {
		if (_text.size() >= 4096)
			flush();
	}

private:
	lesh::tl::string _text;
};

// As bash's `declare -p` quotes a value and a hash's key (builtin_typeset.cpp).
void put_bash_quoted(output_sink& out, std::string_view text);
void put_bash_key(output_sink& out, std::string_view key);

} // namespace lesh::runtime
