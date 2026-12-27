#include "substrate/args.h"

#include "substrate/numeric.h"

#include <cstring>

namespace lesh::args {

namespace {

// ---------------------------------------------------------------------------
// Reading and writing a bound field
// ---------------------------------------------------------------------------
//
// EVERYTHING GOES THROUGH memcpy, and that is not timidity. The core is handed a
// `std::byte*` into a field whose type it deliberately does not know; touching
// it through any other pointer type would be a strict-aliasing violation that no
// sanitizer in the gate reports and that -O2 is entitled to act on. memcpy of a
// trivially copyable object is the one access the standard blesses, and clang
// lowers each of these to the single load or store it looks like.

template <class T>
T load(const std::byte* at) noexcept {
	T value{};
	std::memcpy(&value, at, sizeof(T));
	return value;
}

template <class T>
void store(std::byte* at, T value) noexcept {
	std::memcpy(at, &value, sizeof(T));
}

// `-v` again. The width and signedness come off the row because the field's own
// type does not reach here; a bool field is rejected at compile time, so every
// case below is a real integer.
void increment_field(std::byte* at, std::uint8_t width, bool is_signed) noexcept {
	switch (width) {
	case 1:
		is_signed ? store<std::int8_t>(at, static_cast<std::int8_t>(load<std::int8_t>(at) + 1))
		          : store<std::uint8_t>(at, static_cast<std::uint8_t>(load<std::uint8_t>(at) + 1));
		break;
	case 2:
		is_signed ? store<std::int16_t>(at, static_cast<std::int16_t>(load<std::int16_t>(at) + 1))
		          : store<std::uint16_t>(at,
		                                 static_cast<std::uint16_t>(load<std::uint16_t>(at) + 1));
		break;
	case 4:
		is_signed ? store<std::int32_t>(at, load<std::int32_t>(at) + 1)
		          : store<std::uint32_t>(at, load<std::uint32_t>(at) + 1);
		break;
	default:
		is_signed ? store<std::int64_t>(at, load<std::int64_t>(at) + 1)
		          : store<std::uint64_t>(at, load<std::uint64_t>(at) + 1);
		break;
	}
}

// ---------------------------------------------------------------------------
// The integral option-argument
// ---------------------------------------------------------------------------
//
// THROUGH THE TREE'S ONE NUMERIC PARSER, not through a converter of its own.
// The obvious thing here is clip.hpp's constexpr reader, which the research
// note recommends taking - but substrate/numeric.h already IS that reader, for
// every site in the shell, and tests/unit/builtin_registry_tests.cpp greps the
// tree for anything that reads digits without it. #63 consolidated fifteen
// sites and six idioms after two of them shipped wrong answers a script could
// branch on; adding a sixteenth reader here would be the state that header
// exists to end. So `option_argument` is a numeric_site with a policy row, and
// what is left in this file is the half numeric.h deliberately does not know:
// how wide the FIELD is.
//
// The policy row's range is the widest field a row can bind. The narrower bound
// belongs here because only the row knows it - `-b 256` does not fit the
// uint8_t it binds, and `-b -1` is a well-formed number that an unsigned field
// still has no room for.

bool convert(std::string_view text, std::uint8_t width, bool is_signed,
             std::uint64_t& bits) noexcept {
	const numeric_result read = parse_integer(text, numeric_site::option_argument);
	if (read.status != numeric_parse::ok)
		return false;
	const std::int64_t value = read.value;
	const unsigned field_bits = static_cast<unsigned>(width) * 8u;
	if (is_signed) {
		if (field_bits < 64) {
			const std::int64_t high = (std::int64_t{1} << (field_bits - 1)) - 1;
			if (value < -high - 1 || value > high)
				return false;
		}
	} else {
		if (value < 0)
			return false;
		if (field_bits < 64 &&
		    static_cast<std::uint64_t>(value) > (std::uint64_t{1} << field_bits) - 1)
			return false;
	}
	// Two's complement, well defined since C++20: the low `width` bytes of this
	// are the field's whole object representation.
	bits = static_cast<std::uint64_t>(value);
	return true;
}

// ---------------------------------------------------------------------------
// The multiplier suffix
// ---------------------------------------------------------------------------
//
// coreutils' `xstrtoumax` suffix grammar, which `head -c 1M` and `tail -c 512b`
// are the whole reason anyone has ever typed. It is one table because the letters
// are one table in coreutils, and a second copy in `head` and a third in `tail` is
// the state args exists to end.
//
// THE POWER, NOT THE PRODUCT. Every letter names an exponent over a base that the
// SECOND suffix chooses - `K` is base^1 and `M` is base^2, with the base 1024
// unless a `B` follows (`kB` is 1000) - so one small table serves both families
// and `KiB` and `K` land on the same answer by naming the same row. Spelling out
// twenty products instead would be twenty chances to mistype a zero.
//
// The lower-case letters are coreutils' own compatibility spellings and are here
// for the same reason its comment gives: `m` is undocumented and accepted. Which
// of these a UTILITY admits is the row's `count_spec::suffixes`, so a spec that
// wants only `b` gets only `b`.
struct multiplier {
	char letter;
	unsigned power; // over the base the second suffix picks
};

constexpr multiplier kMultipliers[] = {
	{'k', 1}, {'K', 1}, {'m', 2}, {'M', 2}, {'G', 3}, {'g', 3}, {'T', 4}, {'t', 4},
	{'P', 5}, {'E', 6}, {'Z', 7}, {'Y', 8}, {'R', 9}, {'Q', 10},
};

[[nodiscard]] constexpr const multiplier* multiplier_for(char letter) noexcept {
	for (const multiplier& m : kMultipliers)
		if (m.letter == letter)
			return &m;
	return nullptr;
}

[[nodiscard]] constexpr bool admits(const char* set, char letter) noexcept {
	if (set == nullptr)
		return false;
	for (const char* p = set; *p != '\0'; ++p)
		if (*p == letter)
			return true;
	return false;
}

// `value * base^power`, refused rather than wrapped. `1Q` is 2^100 and `1Y` is
// 2^80, so overflow is not an exotic input here - it is what the last four letters
// of the alphabet DO on a 64-bit machine, and the check has to be in the loop
// rather than after it.
[[nodiscard]] bool scale_by_power(long long& value, unsigned long long base,
                                 unsigned power) noexcept {
	constexpr unsigned long long kMax = static_cast<unsigned long long>(INT64_MAX);
	unsigned long long scaled = static_cast<unsigned long long>(value);
	for (unsigned i = 0; i < power; ++i) {
		if (scaled != 0 && scaled > kMax / base)
			return false;
		scaled *= base;
	}
	value = static_cast<long long>(scaled);
	return true;
}

// THE SUFFIX, EXACTLY AS `xstrtoumax` READS ONE. `text` is what follows the
// digits; false means the whole count is invalid, which is coreutils' answer to
// a trailing character it does not know.
//
// `b` IS THE ODD ONE OUT and is not in the table above: it is a flat 512 with no
// base to choose, which is why coreutils' switch handles it before the base is
// consulted and why `bB` is not a spelling of anything.
[[nodiscard]] bool apply_suffix(std::string_view text, const count_spec& how,
                                long long& value) noexcept {
	if (text.empty())
		return true;
	if (!admits(how.suffixes, text[0]))
		return false;
	if (text[0] == 'b')
		return text.size() == 1 && scale_by_power(value, 512, 1);

	const multiplier* const m = multiplier_for(text[0]);
	if (m == nullptr)
		return false;
	// The `0` flag in the admitted set is what says a SECOND suffix may follow -
	// see count_spec. Without it `1kB` is a trailing `B` and the count is refused,
	// which is what coreutils does for a caller that did not ask for the flag.
	std::size_t consumed = 1;
	unsigned long long base = 1024;
	if (admits(how.suffixes, '0') && text.size() > 1) {
		if (text[1] == 'i' && text.size() > 2 && text[2] == 'B') {
			consumed = 3;
		} else if (text[1] == 'B' || text[1] == 'D') { // `D` is coreutils' obsolescent spelling
			base = 1000;
			consumed = 2;
		}
	}
	return text.size() == consumed && scale_by_power(value, base, m->power);
}

// ---------------------------------------------------------------------------
// The WORD option-argument
// ---------------------------------------------------------------------------

// GNU'S `argmatch`, ported whole (#219), because `--format=comm` and
// `--time=c` are the two halves of one rule and neither is guessable:
//
//   - AN EXACT MATCH WINS OUTRIGHT, even where it is also a prefix of something
//     longer. Nothing in `ls`'s tables needs that today; argmatch does it, and a
//     later table with `time` and `time-style` in it would.
//   - OTHERWISE THE UNIQUE PREFIX WINS. `comm` names `commas` because no other
//     word begins that way.
//   - AMBIGUITY IS ABOUT VALUES, NOT COUNTS, and this is the half a reader
//     invents wrongly. `--time=a` matches `atime`, `access` AND `use`... no,
//     `atime` and `access`, two words meaning ONE time, so it is accepted.
//     `--time=c` matches `ctime` and `creation`, two words meaning two different
//     times, so it is refused. argmatch compares the candidates' VALUES with
//     memcmp, which here means the row's baked bytes, and so does this.
//
// The bytes are compared over the FIELD's width rather than the whole baked
// array: the tail past `width` is zero in every choice and comparing it would
// cost the same and mean less.
bool match_word(const option& row, std::string_view text, std::byte* at) noexcept {
	std::size_t found = row.choice_count;
	bool ambiguous = false;
	for (std::size_t i = 0; i < row.choice_count; ++i) {
		const std::string_view word{row.choices[i].word};
		if (word.size() < text.size() ||
		    (!text.empty() && std::memcmp(word.data(), text.data(), text.size()) != 0))
			continue;
		if (word.size() == text.size()) {
			found = i;
			ambiguous = false;
			break;
		}
		if (found == row.choice_count)
			found = i;
		else if (std::memcmp(row.choices[found].value.data(), row.choices[i].value.data(),
		                     row.width) != 0)
			ambiguous = true;
	}
	if (found == row.choice_count || ambiguous)
		return false;
	std::memcpy(at, row.choices[found].value.data(), row.width);
	return true;
}

void store_number(std::byte* at, std::uint64_t bits, std::uint8_t width) noexcept {
	switch (width) {
	case 1: store<std::uint8_t>(at, static_cast<std::uint8_t>(bits)); break;
	case 2: store<std::uint16_t>(at, static_cast<std::uint16_t>(bits)); break;
	case 4: store<std::uint32_t>(at, static_cast<std::uint32_t>(bits)); break;
	default: store<std::uint64_t>(at, bits); break;
	}
}

// ---------------------------------------------------------------------------
// The setters
// ---------------------------------------------------------------------------

// One row's write. `plus` is the sigil the option was spelled with, which only
// a toggle looks at.
error apply(const option& row, void* into, bool plus, const char* argument) noexcept {
	std::byte* const at = row.at(into);
	switch (row.set) {
	case setter::set_bool:
		store<bool>(at, true);
		break;
	case setter::toggle:
		// `set -x` enables, `set +x` disables. The deviant becomes an ordinary row.
		store<bool>(at, !plus);
		break;
	case setter::set_enum_value:
		// The bytes were baked by the row's consteval constructor, so the core
		// needs neither the enum's type nor a byte-order assumption.
		std::memcpy(at, row.value.data(), row.width);
		break;
	case setter::increment:
		increment_field(at, row.width, row.is_signed);
		break;
	case setter::store_view:
		// A VIEW INTO argv. Nothing is copied and nothing is owned, which is why
		// the whole parse allocates nothing; the operand tail stays the caller's.
		store<std::string_view>(at, std::string_view{argument});
		break;
	case setter::store_integral: {
		std::uint64_t bits = 0;
		if (!convert(std::string_view{argument}, row.width, row.is_signed, bits))
			return detail::failure(row, error_kind::invalid_argument);
		store_number(at, bits, row.width);
		break;
	}
	case setter::store_word:
		// A NULL ARGUMENT IS THE BARE SPELLING of an `arg::optional` row (#224):
		// `--color` with no `=WORD` writes the value the row baked for it, the
		// same store set_enum_value makes. The grammar hands a required row a
		// non-null argument or fails before reaching here, so the null is never
		// ambiguous.
		if (argument == nullptr) {
			std::memcpy(at, row.value.data(), row.width);
			break;
		}
		if (!match_word(row, std::string_view{argument}, at))
			return detail::failure(row, error_kind::invalid_argument);
		break;
	case setter::push_view: {
		// A VIEW INTO argv, handed over rather than stored, so the second
		// `--ignore=PAT` has somewhere to go and args still owns nothing. A row
		// whose sink was never wired up drops the word on the floor rather than
		// dereferencing a null - a utility that declares the row and forgets the
		// sink has a bug, and a crash inside the parser is not how it should read.
		const view_sink into = load<view_sink>(at);
		if (into.push != nullptr)
			into.push(into.context, std::string_view{argument});
		break;
	}
	case setter::store_count: {
		// WHOLE, AND THROUGH THE ROW'S OWN LETTER. `counted` is args' own type, so
		// unlike an integral field there is no width to erase and no byte order to
		// stay out of - the store is the object. The letter is what makes two rows
		// sharing one count last-one-wins for the UNIT as well as the number.
		counted written;
		if (!read_count(std::string_view{argument}, row.counts, written))
			// `invalid_number`, NOT `invalid_argument`: coreutils exits 1 for a
			// number it cannot read and this tree exits 2 for an option it cannot
			// read, and the two have to stay tellable apart at the reporter (#178).
			return detail::failure(row, error_kind::invalid_number);
		written.letter = row.letter;
		store<counted>(at, written);
		break;
	}
	}
	// THE COMPANIONS, AFTER the setter and never instead of it: a row that failed
	// to convert its option-argument returned above, so the further fields are
	// written exactly when the first one was. The bytes were baked by
	// `option::also`, so these are the same type-free, byte-order-free store
	// `set_enum_value` makes, and they land in declaration order.
	for (std::size_t i = 0; i < row.also_count; ++i)
		std::memcpy(row.also_at[i](into), row.also_value[i].data(), row.also_width[i]);
	return error{};
}

} // namespace

// `+5`, `5`, `05`, `-5`, `1MiB` - a count as coreutils spells one.
//
// THE SIGIL COMES OFF THE TEXT HERE rather than in numeric.h, and that division is
// the same one the whole of that header is built on: what a number MEANS is the
// caller's. A leading `+` is part of an ordinary signed operand at every other
// numeric site in the shell and carries no information there; at a count it is the
// only thing that tells `tail`'s two algorithms apart, so it is lifted into the
// field before the digits are read and `parse_integer` never sees it.
//
// A LEADING `-` IS DATA ONLY WHERE THE SPEC SAYS SO (#178). `head -n -5` is all but
// the last five lines and `tail -n -5` is the last five, so the minus reaches the
// utility as `sigil::minus` and the utility decides; a spec that declares no
// `minus_is_data` still refuses it, because a count that quietly accepted a sign
// nothing reads would be a wrong answer wearing a right one's clothes. `+-5` is
// refused either way: the second sign is not a digit and not a suffix.
//
// THE SUFFIX IS SPLIT OFF BEFORE THE DIGITS ARE READ, because parse_integer
// deliberately refuses a trailing anything (`exit 3x` exiting 3 is the bug that
// rule exists to prevent). So the digits are found here, handed over whole, and
// what is left is the suffix's.
bool read_count(std::string_view text, const count_spec& how, counted& out) noexcept {
	sigil spelled = sigil::none;
	if (!text.empty() && (text[0] == '+' || text[0] == '-')) {
		if (text[0] == '-') {
			if (!how.minus_is_data)
				return false;
			spelled = sigil::minus;
		} else {
			spelled = sigil::plus;
		}
		text.remove_prefix(1);
	}
	std::size_t digits = 0;
	while (digits < text.size() && text[digits] >= '0' && text[digits] <= '9')
		++digits;
	if (digits == 0)
		return false;
	const numeric_result read =
		parse_integer(text.substr(0, digits), numeric_site::option_argument);
	if (read.status != numeric_parse::ok || read.value < 0)
		return false;
	long long value = read.value;
	if (!apply_suffix(text.substr(digits), how, value))
		return false;
	out.value = value;
	out.spelled = spelled;
	return true;
}

namespace detail {

// THE PARSE, and there is one of it in the program. The grammar is the constexpr
// stepper in the header - shared with the self-tests, so a change to POSIX
// conformance fails the build before it reaches a test - and everything here is
// the store the grammar cannot do at compile time.
scan_result parse_core(std::span<const option> rows, leading_numeric_hook leading, char** argv,
                       void* into, bool dash_ends) noexcept {
	// THE OBSOLETE LEADING-NUMERIC WORD, BEFORE THE GRAMMAR SEES IT (#178). The
	// gate is here rather than in the hook so that every spec that declares one is
	// consulted under the same rule, and so that a spec that declares none pays a
	// null check: `cd +1` is a directory named `+1` and must not become a call.
	std::size_t first = 1;
	if (leading != nullptr && argv[1] != nullptr &&
	    (argv[1][0] == '-' || argv[1][0] == '+') && argv[1][1] >= '0' && argv[1][1] <= '9') {
		error err{};
		if (leading(argv, into, err)) {
			if (err)
				return scan_result{nullptr, err};
			first = 2; // consumed: the ordinary grammar starts after it
		}
	}
	cursor c{argv, first, 1, dash_ends};
	while (true) {
		const step s = next(c, rows);
		if (s.what == step_kind::failed)
			return scan_result{nullptr, s.err};
		if (s.what == step_kind::done)
			return scan_result{argv + c.word, {}};
		if (const error err = apply(rows[s.index], into, s.plus, s.argument))
			return scan_result{nullptr, err};
	}
}

} // namespace detail

// ---------------------------------------------------------------------------
// Usage
// ---------------------------------------------------------------------------
//
// Compiled once, like the parse, and for the same reason: it is driven by the
// table rather than instantiated per utility. It writes through the sink and
// touches no heap - the only buffer is four bytes of stack for `-x`.
//
// The shape is dash's synopsis line followed by one line per row:
//
//     usage: cd [-L] [-P] [-e] [operand...]
//       -L            resolve `..` against the logical working directory
//
// No `--help` is wired to it: POSIX builtins do not have one. The `help`
// builtin (#148) is its caller, through each utility's `usage_*`.

void write_usage(const sink& out, std::string_view name, std::span<const option> rows) {
	// A LONG-ONLY ROW IS SPELLED BY ITS NAME in both halves - `[--zero]` in the
	// synopsis and `  --zero` in the list - because it has no letter to print and
	// `-` followed by a NUL is not a diagnostic anybody can read (#219).
	const auto argument_of = [&out](const option& row) {
		if (row.takes == arg::none)
			return;
		// An optional argument is spelled the only way it can be given: attached
		// with `=`, and bracketed because it may be left off (`--color[=WHEN]`).
		out(row.takes == arg::optional ? "[=" : " ");
		out(row.placeholder != nullptr ? std::string_view{row.placeholder}
		                               : std::string_view{"ARG"});
		if (row.takes == arg::optional)
			out("]");
	};

	out("usage: ");
	out(name);
	for (const option& row : rows) {
		if (row.unlisted)
			continue;
		if (row.letter == '\0') {
			out(" [--");
			out(std::string_view{row.name});
		} else {
			const char spelled[4] = {' ', '[', '-', row.letter};
			out(std::string_view{spelled, sizeof(spelled)});
		}
		argument_of(row);
		out("]");
	}
	out(" [operand...]\n");

	for (const option& row : rows) {
		if (row.unlisted)
			continue;
		if (row.letter == '\0') {
			out("  --");
			out(std::string_view{row.name});
		} else {
			const char spelled[4] = {' ', ' ', '-', row.letter};
			out(std::string_view{spelled, sizeof(spelled)});
			if (row.name != nullptr) {
				out(", --");
				out(std::string_view{row.name});
			}
		}
		// A synonym is a spelling the reader may have typed, so the usage names it
		// too - it costs one line's worth of text and answers "is it --silent?".
		if (row.alias != nullptr) {
			out(", --");
			out(std::string_view{row.alias});
		}
		argument_of(row);
		if (row.help_text != nullptr) {
			out("   ");
			out(std::string_view{row.help_text});
		}
		out("\n");
	}
}

} // namespace lesh::args
