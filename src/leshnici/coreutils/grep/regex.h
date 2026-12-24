#pragma once

// GREP'S MATCHER (#436): a pattern list to a line test and to match spans.
//
// ugrep's search (ugrep_search.h) finds places a match could be; what decides
// is a DFA over the line, built one state at a time as the text asks for it and
// kept in a table of fixed size. That half is lesh's own. Every line is read by
// the DFA at most once, so a search is linear in the text whatever the pattern.
//
// THE ALPHABET IS CHARACTERS, not bytes, above U+007F. A byte below 0x80 goes
// through a table to its column; a UTF-8 sequence is decoded and its column is
// found by asking each set of the pattern whether it holds the character. So a
// class like `[[:alpha:]]` costs one function call per character that needs it
// and nothing to compile, where its byte ranges are a thousand states. A byte
// that is no UTF-8 is a column of its own that no set holds. In the C locale
// every byte goes through the table.
//
// WHAT compile() REFUSES is what grep.cpp then leaves to the real grep: a
// back-reference, a pattern that is an error, one the two greps read
// differently, and one too large (kMaxInstructions).

#include "leshnici/coreutils/grep/ugrep_search.h"
#include "leshtl/string.h"
#include "leshtl/vector.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace lesh::leshnici::coreutils::grep {

enum class flavour : std::uint8_t { none, bsd, gnu };
enum class syntax_kind : std::uint8_t { basic, extended, fixed };

struct regex_options {
	flavour real = flavour::gnu;
	syntax_kind syntax = syntax_kind::basic;
	bool utf8 = false;
	bool ignore_case = false;
	bool whole_line = false;
	// GNU's -w, which is part of the pattern: a match may start and end
	// anywhere no word character touches it. BSD's -w is grep.cpp's to do.
	bool whole_word = false;
	// The search in front of the DFA; off only to test it against itself.
	bool filter = true;

	friend bool operator==(const regex_options&, const regex_options&) = default;
};

// One character's length and value at the front of [s, e), or 0 when the bytes
// there are not UTF-8: a truncated or overlong sequence, a surrogate, or past
// U+10FFFF. Which is what mbrtowc says of them in a UTF-8 locale.
struct decoded {
	char32_t cp = 0;
	unsigned size = 0;
};
[[nodiscard]] decoded decode_utf8(const char* s, const char* e) noexcept;

namespace detail {

// A set of characters. `ascii` is the answer for one byte - all 256 in the C
// locale - and the rest the rule for a character above U+007F.
struct char_set {
	std::array<std::uint64_t, 4> ascii{};
	std::array<std::uint64_t, 2> named{};  // the ASCII members, before `negated`
	std::uint16_t classes = 0;             // of unicode::posix_class
	enum class fold : std::uint8_t { none, bsd, gnu } folds = fold::none;
	bool negated = false;
	bool decimal = false;  // any Nd, which macOS's iswdigit and iswxdigit hold
	bool digits = false;   // GNU grep's [:digit:] in UTF-8; see regex::two_answers
	std::uint32_t first = 0, count = 0;  // single characters, in `singles`

	friend bool operator==(const char_set&, const char_set&) = default;
	[[nodiscard]] bool holds_byte(unsigned b) const noexcept {
		return (ascii[b / 64] >> (b % 64) & 1) != 0;
	}
};

enum class op : std::uint8_t { chars, split, jump, assert_, match };
enum class look : std::uint8_t {
	line_start, line_end, true_end, word_start, word_end, boundary, inside,
	no_word_before, no_word_after,
};

struct instruction {
	op what;
	look condition;
	std::uint16_t set;
	std::uint32_t next, other;
};

struct program {
	tl::vector<instruction> code;
	tl::vector<char_set> sets;
	tl::vector<char32_t> singles;
	std::uint32_t start = 0;
	bool utf8 = false;
	bool nul_ends = false;      // BSD: `$` is true before a NUL
	bool words = false;         // some condition asks about word characters
	// GNU grep, UTF-8: `\b` takes a byte that is no character for the character
	// of that number, so 0xE9 is a letter, and -w does not.
	bool byte_words = false;
	// `.` alone among sets GNU grep's second matcher compares byte by byte: it
	// then takes what only has the shape of a UTF-8 character, U+D800 or six
	// bytes of one. Shows where a match is printed.
	bool dot = false, complex_set = false, loose_dot = false;
	bool line_starts = false;
	bool high_matters = false;  // two characters above U+007F may differ

	[[nodiscard]] bool holds(const char_set& set, char32_t cp) const noexcept;
};

// The lazily built DFA. One for the line test, which may start a match at any
// character, and one that starts only where it is told.
class automaton {
public:
	void build(const program& of, bool anywhere);

	// What is before the text: the start of its line, a character, or a cut in
	// the middle of the line that BSD grep takes for a start but not for `^`.
	enum class before : std::uint8_t { line_start, other, word, byte_word, cut };

	// The first place in [p, end) - end is past a '\n', p is where a line
	// starts - at which a match is known to exist in the line, or null. A line
	// that has none is passed over.
	[[nodiscard]] const char* find_line(const char* p, const char* end,
	                                    before context = before::line_start);
	// The end of the longest match that starts at p, or null. `end` is where
	// the line's '\n' is, and that byte is readable.
	[[nodiscard]] const char* longest(const char* p, const char* end, before context);

	[[nodiscard]] std::size_t bytes_held() const noexcept;
	// How often the table was full and thrown away.
	[[nodiscard]] unsigned long flushes() const noexcept { return _flushes; }

private:
	// A transition is where the next state's row begins, or, with kSpecial set,
	// something the loop has to look at.
	static constexpr std::uint32_t kSpecial = 1U << 31;
	static constexpr std::uint32_t kMatched = 1U << 30;  // before this character
	static constexpr std::uint32_t kIndex = kMatched - 1;
	static constexpr std::uint32_t kUnknown = kSpecial | kIndex;
	static constexpr std::uint32_t kDecode = kSpecial | (kIndex - 1);
	// The columns every table has; the characters' own come after.
	static constexpr std::uint32_t kHighByte = 0, kLineEnd = 1, kInvalid = 2, kInvalidWord = 3,
	                               kFirst = 4;

	[[nodiscard]] std::uint32_t step(std::uint32_t state, std::uint32_t column);
	[[nodiscard]] std::uint32_t start_state(before context);
	[[nodiscard]] std::uint32_t intern(before context);
	void add(tl::vector<std::uint32_t>& to, std::uint32_t at);
	void flush();
	// `state` is where the caller is; a flush in here moves it.
	[[nodiscard]] std::uint32_t column_of(char32_t cp, std::uint32_t& state);
	[[nodiscard]] bool in_set(std::uint32_t set, std::uint32_t column) const noexcept {
		return (_members[set * _words + column / 64] >> (column % 64) & 1) != 0;
	}
	[[nodiscard]] std::uint32_t invalid(char byte) const noexcept;
	void set_member(std::uint32_t set, std::uint32_t column) noexcept {
		_members[set * _words + column / 64] |= std::uint64_t{1} << (column % 64);
	}
	[[nodiscard]] bool holds(look condition, before context, std::uint32_t column) const noexcept;

	struct state_record {
		std::uint32_t first, count;  // its instructions, in `_pool`
		before context;
	};
	struct seen_character {
		char32_t cp = 0;  // 0 is no entry: U+0000 is a byte
		std::uint32_t column = 0;
	};

	const program* _of = nullptr;
	bool _anywhere = false;
	std::array<std::uint16_t, 256> _column{};
	std::uint32_t _stride = 0;       // columns in a row
	std::uint32_t _first_high = 0;   // the first column a decoded character may take
	std::uint32_t _columns = 0;      // taken so far
	std::uint32_t _words = 0;        // of 64 columns, per set
	tl::vector<std::uint64_t> _members;  // which columns each set holds
	tl::vector<before> _kind;            // per column: other, word or byte_word
	tl::vector<std::uint32_t> _rows;
	tl::vector<state_record> _states;
	tl::vector<std::uint32_t> _pool;
	tl::vector<std::uint32_t> _buckets;  // state number + 1, by hash
	std::array<std::uint32_t, 5> _starts{};
	std::array<seen_character, 64> _seen{};
	// One step's work.
	tl::vector<std::uint32_t> _now, _next, _stack, _mark;
	std::uint32_t _stamp = 0;
	unsigned long _flushes = 0;
};

} // namespace detail

struct line {
	const char* begin = nullptr;
	const char* end = nullptr;  // at its '\n'
};

class regex {
public:
	// The states and rows of one automaton, at most; see automaton::flush.
	static constexpr std::size_t kMaxTable = 1024 * 1024;
	static constexpr std::size_t kMaxInstructions = 2000;

	// False when the pattern is one to leave to the real grep. `patterns` are
	// the lines of the pattern argument, one of which has to match.
	[[nodiscard]] bool compile(std::span<const std::string_view> patterns,
	                           const regex_options& options);

	// The first line in [p, end) that has a match, or false. p is where a line
	// starts and end is past a '\n'.
	[[nodiscard]] bool find(const char* p, const char* end, line& out);

	// The leftmost match in the line at or after `from`, and the longest there.
	// `split`: `from` is a new start of the text, as BSD grep's second call of
	// regexec has it, and what is before it is no word character.
	[[nodiscard]] bool span(const line& in, const char* from, bool split, const char*& begin,
	                        const char*& end);
	// The longest match that starts at `at`, or null.
	[[nodiscard]] const char* longest(const line& in, const char* at, bool split);

	// Every line matches, whatever is in it.
	[[nodiscard]] bool matches_all() const noexcept { return _all; }
	// Some match may be empty; conditions are taken as true.
	[[nodiscard]] bool matches_empty() const noexcept { return _empty; }
	// GNU grep has two matchers, and `[[:digit:]]` is ASCII's ten in the one that
	// chooses the lines and any decimal digit in the one that finds the matches
	// in them. A pattern the first one answers alone is fine as long as no match
	// is shown.
	[[nodiscard]] bool two_answers() const noexcept { return _digits; }
	// Some set in it may take a character above U+007F.
	[[nodiscard]] bool takes_high() const noexcept;
	// No pattern has a choice, or a repetition but `x*` or `x+` at its end: there
	// is one way to match it from any start, and every matcher finds that one.
	[[nodiscard]] bool plain() const noexcept { return _plain; }
	// No repetition at all.
	[[nodiscard]] bool fixed_length() const noexcept { return _fixed; }
	[[nodiscard]] std::size_t bytes_held() const noexcept;
	[[nodiscard]] unsigned long flushes() const noexcept {
		return _line.flushes() + _anchored.flushes();
	}

private:
	[[nodiscard]] detail::automaton::before context_at(const line& in, const char* at,
	                                                   bool split) const noexcept;
	void build_filter();
	[[nodiscard]] const char* next_of_set(const char* p, const char* end);

	detail::program _program;
	detail::automaton _line, _anchored;
	regex_options _options;
	needle _needle;
	pair_filter _pairs;
	// `ERROR|WARN`: one needle for each branch, any of which a match contains,
	// and where each stands next in the text of the last call: null is not
	// known, `_set_end` is nowhere. Kept while `find` goes on where it stopped,
	// so a rare one is not looked for again after every line with a common one.
	static constexpr std::size_t kMaxSet = 3;
	std::array<needle, kMaxSet> _set;
	std::array<const char*, kMaxSet> _set_at{};
	const char* _set_end = nullptr;
	const char* _resume = nullptr;
	std::size_t _set_size = 0;
	std::array<std::uint64_t, 4> _can_start{};  // the first bytes a match may have
	bool _exact = false;     // the needle is the whole pattern
	bool _all = false;
	bool _empty = false;
	bool _digits = false;
	bool _plain = false, _fixed = false;
	bool _anchored_ready = false, _line_ready = false;
};

} // namespace lesh::leshnici::coreutils::grep
