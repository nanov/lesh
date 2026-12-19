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
	template <class T>
	[[nodiscard]] bool format(const char* spec, const int* stars, int count, T value) {
		if (_into == nullptr)
			return emit(stdout, spec, stars, count, value) >= 0 || std::ferror(stdout) != 0;
		return append_formatted(*_into, spec, stars, count, value);
	}

	template <class T>
	[[nodiscard]] static bool append_formatted(lesh::tl::string& to, const char* spec, const int* stars,
	                                           int count, T value) {
		const int n = write_into(nullptr, 0, spec, stars, count, value);
		if (n <= 0)
			return n == 0;
		const size_t at = to.size();
		to.resize(at + static_cast<size_t>(n) + 1);
		(void)write_into(to.data() + at, static_cast<size_t>(n) + 1, spec, stars, count, value);
		to.resize(at + static_cast<size_t>(n));
		return true;
	}

private:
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

} // namespace lesh::runtime
