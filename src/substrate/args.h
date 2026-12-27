#pragma once

// POSIX option parsing, once, for everything that has options (#148).
//
// The tree had THIRTEEN hand-rolled option loops - 336 lines across builtins.cpp
// and invocation.cpp - and they disagreed on seven axes: seven different
// unknown-option wordings, inconsistent clustering, inconsistent option-argument
// attachment. The research note
// (docs/superpowers/research/2026-08-26-builtin-option-definition.md) catalogues
// every divergence and measured every off-the-shelf candidate. None of them
// clears the tree's gates: no mainstream C++ option library achieves a zero-heap
// parse, because all of them copy argv into a vector<string> first.
//
// WHY THIS LIVES IN THE SUBSTRATE, and not in runtime/ beside the builtins. It
// depends on nothing - argv, the standard library, and a table - which is the
// substrate's entry requirement, and it has three consumers in three different
// modules: runtime's builtins, invocation.cpp's reading of the shell's own
// command line, and leshper's `bind`. The same argument that put grapheme here
// (#108): a type several modules need and none of them owns.
//
// THE SHAPE, in one screen:
//
//     struct cd_opts {
//         cd_mode mode = cd_mode::logical;   // the DEFAULT is a member initializer
//         bool    e    = false;
//     };
//
//     constexpr auto kCd = args::spec<cd_opts>(
//         args::option{'L', args::field<&cd_opts::mode>, cd_mode::logical},
//         args::option{'P', args::field<&cd_opts::mode>, cd_mode::physical},
//         args::option{'e', args::field<&cd_opts::e>});
//
//     const auto r = args::parse(kCd, argv);
//     if (r.err)
//         return {report_option_error("cd", r.err)};
//     for (char** a = r.rest; *a != nullptr; ++a) ...   // the untouched operands
//
// Three properties follow from binding options to FIELDS rather than to a
// bitmask, and each of them was a bug class in the loops this replaces:
//
//   - LAST ONE WINS, FREE. `-L` and `-P` write the same field, so `cd -P -L -PL`
//     is -L for the same reason `x = 1; x = 2` is 2 - no mode-group bookkeeping,
//     no tie-break code to get wrong inside a cluster. cd-p.tst:354 and :365 are
//     the corpus's one real tripwire here (research note S3.5) and this is what
//     answers them.
//   - NO LOOKUP EXISTS. The body reads `o.mode`, not `r.has(0)`. Table positions
//     were magic numbers; a field name is checked by the compiler.
//   - THE DEFAULT IS DECLARED ONCE, as the struct's member initializer, where a
//     reader looking for it will look.
//
// WHAT IS SHARED AND WHAT IS PER-UTILITY. The parse loop is in args.cpp, ONE
// copy, reached through erased rows: each row carries a projection to its bound
// field plus a setter kind, never the field's type. A utility costs a table in
// .rodata and one tiny projection per row, not an instantiated parser - the
// difference the note measured as 77 bytes against clip.hpp's 2,238 per builtin.
//
// WHY `field<&S::m>` AND NOT A BARE `&S::m`. The language forces the wrapper,
// and this was measured rather than assumed. Erasing a bound field needs its
// BYTE OFFSET, and C++23 offers no way to obtain one from a pointer-to-member
// passed as an ordinary function argument: `std::bit_cast` from a member pointer
// is explicitly not a constant expression ([bit.cast]/3), `reinterpret_cast` is
// barred from constant evaluation, and `offsetof` needs a member designator
// rather than a value. Passing the member pointer as a TEMPLATE argument does
// work, and `field<&cd_opts::mode>` is exactly that - a nullary object whose
// type carries the pointer, so it can emit a projection function. One word at
// the declaration, no macro, and the argument order of the row is unchanged.
//
// WHAT IS AND IS NOT A CONSTANT EXPRESSION. `scan` - the whole POSIX grammar,
// which is where every tripwire lives - is constexpr and this header asserts it
// against the note's conformance cases below, so the grammar cannot regress
// without failing the build. `parse` is not, and cannot be under C++23: storing
// into a field through an erased base requires recovering a typed pointer from
// `void*`, which constant evaluation does not permit until C++26's P2738. The
// stores are asserted at runtime instead, in tests/unit/args_tests.cpp, which is
// also where the corpus's last-one-wins cases live.
//
// VOCABULARY (#84): POSIX's words and only POSIX's. An OPTION is `-x`. An
// OPERAND is what follows the options. A SPEC is one utility's table, a ROW is
// one entry in it, and a SETTER KIND is how a row writes its field. Never flag,
// never positional.

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <type_traits>

namespace lesh::args {

// ---------------------------------------------------------------------------
// Vocabulary
// ---------------------------------------------------------------------------

// Whether the option takes an option-argument. POSIX XBD 12.2 Guideline 7: it
// may be attached (`-dX`) or separate (`-d X`), and a row does not get to
// choose - both spellings are accepted, which is half of what the hand-rolled
// loops disagreed about.
//
// `optional` IS getopt_long's optional_argument, WHOLE (#224): the argument
// arrives only attached with `=` (`--color=auto`), and a bare `--color` NEVER
// consumes the next word - it means the value the row baked for that spelling,
// which is how coreutils' `--color` is `--color=always` while `ls --color x`
// still lists `x`. A greedy variant that read the next word would turn every
// operand after the option into a WHEN nobody typed.
enum class arg : std::uint8_t { none, required, optional };

// How a row writes its bound field. This enumerates the SETTERS, not the
// features: `-L`/`-P` mode groups, `-vvv` counters, `set -o name` sub-options
// and long names are all combinations of a matcher and one of these.
enum class setter : std::uint8_t {
	set_bool,        // `-e` -> field = true
	set_enum_value,  // `-L` -> field = cd_mode::logical
	increment,       // `-v` -> ++field
	store_view,      // `-d X` -> field = string_view into argv, never copied
	store_integral,  // `-n 5` -> field = 5, range-checked against the field
	store_count,     // `-n +5` -> field = a `counted`, sigil and letter kept
	store_word,      // `--format=long` -> field = the value that WORD names
	push_view,       // `--ignore=PAT` -> a view handed to a sink, once per occurrence
	toggle,          // `-x` -> true, `+x` -> false, the same field
};

enum class error_kind : std::uint8_t {
	none,
	unknown_option,    // no row matches the letter, or `+x` where `-x` only
	missing_argument,  // the last word was an option that needed an argument
	invalid_argument,  // store_integral could not read the argument, or it did not fit
	// A COUNT'S TEXT WAS NOT A NUMBER, or was one no field can hold (#178). It is
	// separate from `invalid_argument` for one reason and it is not the wording:
	// coreutils exits 1 for a bad NUMBER and the tree exits 2 for a bad OPTION, so
	// the two have to be distinguishable by the one shared reporter. See
	// runtime/diagnostic.h, which is where the statuses are.
	invalid_number,
};

// WHICH OPTION WENT WRONG, so one shared reporter can write every utility's
// diagnostic (see runtime/diagnostic.h's report_option_error).
//
// AN OPTION'S IDENTITY IS ITS LETTER, OR ITS NAME WHEN IT HAS NO LETTER (#219).
// This was two bytes and a letter until `ls` grew `--format=WORD`,
// `--indicator-style=WORD` and `--hide=PAT` - long-only rows, exactly as
// coreutils declares them, with no letter to report. "invalid argument to
// option" with the option left out is a diagnostic a person cannot act on, so
// the name travels with the error and `name` is filled in EXACTLY when `letter`
// is `'\0'`: every short option's error is the two bytes it always was, which is
// what keeps every existing case comparing equal.
struct error {
	error_kind kind = error_kind::none;
	char letter = '\0';
	const char* name = nullptr;  // the long name, for a row that has no letter

	// True when there IS an error, so a call site reads `if (r.err)`.
	constexpr explicit operator bool() const noexcept { return kind != error_kind::none; }
	constexpr bool operator==(const error&) const noexcept = default;
};

static_assert(sizeof(error) == 2 * sizeof(void*),
              "the error is meant to be two registers: the kind and letter in one, the "
              "long-only row's name in the other");

// ---------------------------------------------------------------------------
// A count, whose spelling is data
// ---------------------------------------------------------------------------

// THE FIELD TYPE `store_count` WRITES: the number, plus the two facts about how
// it was SPELLED that a plain integral field throws away (#177).
//
// THE `+` IS NOT DECORATION. POSIX writes `tail -n number` where the number may
// carry a `+`, and the two spellings are two different algorithms reading two
// different ends of the file: `tail -n 5` is the last five lines, `tail -n +5` is
// everything from line five on. `substrate/numeric.h` reads `+5` and `5` as the
// same 5 and is right to - at every OTHER numeric site in the shell they are the
// same number - so the sigil has to be lifted out of the text before the digits
// are read, and this is where it lands.
//
// `letter` IS WHAT LETS TWO ROWS SHARE ONE COUNT. `tail -c 5 -n 2` asks for lines
// and `tail -n 2 -c 5` asks for bytes; binding both letters to this one field
// makes the UNIT last-one-wins for the same reason `cd`'s `-L`/`-P` are - the
// second store overwrites the first - with no mode field to keep in step and no
// group bookkeeping to get wrong inside a cluster. GNU's `head` and `tail` take
// the last of the two this way; BSD's refuse the combination, and refusing would
// need an error kind that means neither "unknown" nor "invalid argument".
//
// THE SIGIL IS THREE-VALUED AND NOT TWO BOOLEANS (#178). #177 wrote it as
// `bool plus`, because there were two spellings; a `-N` is the third, and a pair
// of bools would make `plus && minus` a state the type admits and no reader can
// name. What each of them means is the utility's - `head -n -5` is all but the
// last five lines while `tail -n -5` is the last five, which is coreutils being
// deliberately generous rather than this header being vague - and both of them
// arrive here as `sigil::minus`.
enum class sigil : std::uint8_t {
	none,  // `5`
	plus,  // `+5`: the position is measured from the START of the input
	minus, // `-5`: coreutils' data-minus, whatever the utility makes of it
};

struct counted {
	long long value = 0;
	sigil spelled = sigil::none;
	char letter = '\0'; // the option letter that last wrote it

	constexpr bool operator==(const counted&) const noexcept = default;
};

// WHAT A COUNT'S TEXT MAY SAY BESIDES DIGITS, per row (#178).
//
// A count is not one grammar. `getopts`-shaped counts want digits and nothing
// else; coreutils' `head` and `tail` want two more things, and both of them are
// DATA rather than grammar - the parse still reads one word and stores one
// number, and what changes is only which words it will read. So this is a field
// of the row, not a setter kind and not a second parse loop.
//
// `minus_is_data`: a leading `-` is part of the NUMBER rather than a malformed
// one. Without it `head -n -5` is `invalid number`, which is what #177 shipped
// and what this replaces.
//
// `suffixes`: the multiplier letters this count admits, spelled exactly as
// coreutils spells the same set - `xnumtoumax(..., "bkKmMGTPEZYRQ0")` for `head`
// and `tail`. WHAT EACH LETTER MULTIPLIES BY lives in args.cpp with the rest of
// the conversion; which of them a utility ADMITS is the utility's, which is why
// this is a string and not a bool. The `0` in that set is coreutils' own flag
// character and not a suffix: it says a second suffix (`B` for a power of 1000,
// `iB` for a power of 1024) may follow the first, so `kB` is 1000 and `KiB` is
// 1024. It is carried verbatim so the two spellings stay comparable.
struct count_spec {
	bool minus_is_data = false;
	const char* suffixes = nullptr;

	constexpr bool operator==(const count_spec&) const noexcept = default;
};

// ONE READING OF A COUNT, for the parse and for whatever else has to read one.
//
// `store_count` calls this, and so does the obsolete-option hook that `tail -5`
// arrives through - which is the reason it is declared here rather than kept in
// args.cpp with the other setters. Two readings of `5` in one utility is exactly
// how `tail -5` and `tail -n 5` come to disagree about what a `b` multiplies by,
// and substrate/numeric.h's whole header comment is about the fifteen sites that
// happened to.
//
// False means the text is not a count this spec admits; `out` is then untouched.
[[nodiscard]] bool read_count(std::string_view text, const count_spec& how,
                              counted& out) noexcept;

// ---------------------------------------------------------------------------
// Binding a field
// ---------------------------------------------------------------------------

// A string_view is the widest field a row may bind; the pre-baked bytes of an
// enum value never need more.
inline constexpr std::size_t MAX_BOUND_FIELD = sizeof(std::string_view);

static_assert(sizeof(counted) <= MAX_BOUND_FIELD,
              "a count is a bound field like any other and may not be the widest");

namespace detail {

template <class>
struct member_of;

template <class S, class M>
struct member_of<M S::*> {
	using klass = S;
	using type = M;
};

// A distinct address per option struct, so a spec can check at compile time
// that all of its rows bind the SAME struct. Cheaper than carrying the type.
template <class S>
inline constexpr char key = 0;

// The value's object representation, written at compile time. Doing it here
// rather than in the core is what keeps the core free of both the field's type
// and any assumption about byte order.
template <class V>
consteval std::array<std::byte, MAX_BOUND_FIELD> baked(V v) {
	static_assert(sizeof(V) <= MAX_BOUND_FIELD);
	std::array<std::byte, MAX_BOUND_FIELD> out{};
	const auto bytes = std::bit_cast<std::array<std::byte, sizeof(V)>>(v);
	for (std::size_t i = 0; i < sizeof(V); ++i)
		out[i] = bytes[i];
	return out;
}

} // namespace detail

// The projection a row is built from. `binding<&cd_opts::mode>::at(base)` is the
// address of that field inside a `cd_opts` the parser was handed as `void*` -
// the one thing the erased core cannot work out for itself.
template <auto Member>
struct binding {
	using klass = typename detail::member_of<decltype(Member)>::klass;
	using type = typename detail::member_of<decltype(Member)>::type;

	static constexpr std::byte* at(void* base) noexcept {
		// Both casts are the sanctioned ones: `void*` back to the type it came
		// from, and an object's address to `std::byte*` for byte access.
		return reinterpret_cast<std::byte*>(&(static_cast<klass*>(base)->*Member));
	}
};

// `field<&cd_opts::mode>` - see the header comment for why the wrapper exists.
template <auto Member>
inline constexpr binding<Member> field{};

// ---------------------------------------------------------------------------
// An option-argument spelled as a WORD
// ---------------------------------------------------------------------------

// `--format=long`, `--time=ctime`, `--indicator-style=file-type` (#219).
//
// GNU'S ARGMATCH, WHICH IS A GRAMMAR AND NOT A LOOKUP. coreutils spells these
// with a pair of parallel arrays - the words and the values they name - and
// matches an argument against them by UNAMBIGUOUS PREFIX: `--format=comm` is
// `commas` because nothing else begins that way, and `--time=c` is refused
// because `ctime` and `creation` both do and mean different things. The last
// half of that sentence is the subtle part and the reason this is not a plain
// prefix scan: `--time=a` matches `atime`, `access` and `use`... three words,
// ONE value, so it is not ambiguous at all. argmatch compares the VALUES of the
// candidates rather than counting them, and so does the core (see args.cpp).
//
// WHY THE VALUES ARE BAKED BYTES, like `set_enum_value`'s: the erased core must
// be able to store one and to compare two without knowing the field's type, and
// baking is what buys both. `type` is the same `detail::key` pointer a row
// carries, so a table whose words write the wrong enum is a compile error rather
// than sixteen reinterpreted bytes.
struct word_choice {
	const char* word = nullptr;
	const void* type = nullptr;  // detail::key<V> of the value's type
	std::array<std::byte, MAX_BOUND_FIELD> value{};
};

// `args::word("verbose", layout::long_form)` - one row of coreutils' pair of
// arrays, with the two halves next to each other where a reader can check them.
template <class V>
[[nodiscard]] consteval word_choice word(const char* text, V v) {
	return word_choice{text, &detail::key<V>, detail::baked(v)};
}

struct words_t {
	const word_choice* items = nullptr;
	std::size_t count = 0;
	const char* placeholder = "WORD";
};

// `option{'\0', "format", field<&o::shape>, from_words(kFormatWords)}`.
//
// The set is a `constexpr` array the utility declares beside its table, so the
// row carries a pointer into .rodata and the words themselves are shared by
// every row that admits them - which is what `--sort=WORD` and `--time=WORD`
// will want when they arrive.
template <std::size_t N>
[[nodiscard]] consteval words_t from_words(const std::array<word_choice, N>& set,
                                           const char* placeholder = "WORD") {
	return words_t{set.data(), N, placeholder};
}

// ---------------------------------------------------------------------------
// An option that may be given more than once
// ---------------------------------------------------------------------------

// WHERE A REPEATABLE OPTION-ARGUMENT GOES (#219).
//
// `store_view` keeps the LAST word, which is what `read -d` and `set -o` want
// and what every row in the tree wanted until `ls --ignore=PAT`. coreutils
// accumulates that one - `ls -I '*.o' -I '*.a'` drops both - so the second
// occurrence has nowhere to land, and a field wide enough for a list is a field
// that allocates.
//
// A SINK RATHER THAN A LIST, for the property this whole header is built on:
// args still owns no memory and copies no word. The utility declares where the
// views go, the core hands them over one at a time, and whether that is a
// vector, a fixed array or a bloom filter is none of the parser's business. It
// is `args::sink` (the usage writer's) with a `string_view` instead of text, and
// for the same reason.
//
// A ROW BOUND TO ONE IS DECLARED WITH `value(...)` LIKE ANY OTHER: the setter
// follows the FIELD, exactly as `counted`'s does.
struct view_sink {
	void (*push)(void* context, std::string_view text) = nullptr;
	void* context = nullptr;
};

static_assert(sizeof(view_sink) <= MAX_BOUND_FIELD,
              "a sink is a bound field like any other and may not be the widest");

// The tags that pick a setter where the field's type alone cannot.
struct count_t {};
struct toggle_t {};
struct value_t {
	const char* placeholder = "ARG";
};

// `option{'v', field<&o::verbosity>, count}` - each `-v` adds one.
inline constexpr count_t count{};
// `option{'x', field<&o::xtrace>, toggle}` - `-x` sets, `+x` clears. POSIX's
// `set` spells its options both ways and this makes that an ordinary row.
inline constexpr toggle_t toggle{};
// `option{'d', field<&o::delimiter>, value("SEP")}` - takes an option-argument;
// the placeholder is what the usage writer prints.
constexpr value_t value(const char* placeholder = "ARG") noexcept { return value_t{placeholder}; }

// ---------------------------------------------------------------------------
// The row
// ---------------------------------------------------------------------------

// Declared and deliberately never defined. A malformed table names one of these
// in the compiler's diagnostic, which reads better than a string literal and -
// unlike `throw` - is ill-formed in a constant expression under every policy,
// including the `-fno-exceptions` build the note measured (S8.2).
void malformed_option_spec_duplicate_letter();
void malformed_option_spec_non_alphanumeric_letter();
void malformed_option_spec_row_has_neither_a_letter_nor_a_name();
void malformed_option_spec_duplicate_long_name();
void malformed_option_spec_rows_bind_different_structs();
void malformed_option_spec_more_than_64_rows();
void malformed_option_spec_setter_disagrees_with_option_argument();
void malformed_option_spec_companion_binds_a_different_struct();
void malformed_option_spec_too_many_companions();
void malformed_option_spec_word_writes_a_different_type();
void malformed_option_spec_count_grammar_on_a_row_that_is_not_a_count();
void malformed_option_spec_alias_without_a_long_name();
void malformed_option_spec_optional_argument_without_words();

// HOW MANY FIELDS ONE ROW MAY WRITE BESIDES ITS OWN. See `also()` below for the
// argument; the count has grown a fact at a time because `ls --zero` keeps
// being the widest option anyone ships - three facts at #219, four at #222,
// five at #224 (coreutils' ZERO_OPTION also writes `print_with_color = false`),
// each a mode-group store a later option must still overwrite on its own.
inline constexpr std::size_t MAX_COMPANIONS = 4;

// One entry of a spec, already erased: the letter, the optional long name, a
// projection to the bound field, and how to write it. Declaring a row and
// storing one are the same type, so there is no second representation to keep
// in step.
//
// A ROW MAY HAVE NO LETTER (#219). `letter == '\0'` with a `name` is a LONG-ONLY
// option, which is how coreutils declares `--format`, `--indicator-style`,
// `--hide` and `--zero`: they have no short spelling, and inventing one would be
// a letter `ls` would then have to keep forever. Such a row is unreachable from
// a cluster - `index_of` never answers for `'\0'` - and reports through its name.
struct option {
	char letter = '\0';
	setter set = setter::set_bool;
	arg takes = arg::none;
	bool plus = false;      // admits `+x` as well as `-x`
	std::uint8_t width = 0; // sizeof the bound field
	bool is_signed = false; // of an integral field, for the range check
	const char* name = nullptr;        // the long name, or none
	const char* alias = nullptr;       // a SECOND long name - see also_named()
	const char* placeholder = nullptr; // usage: the option-argument's name
	const char* help_text = nullptr;
	bool unlisted = false;             // parsed, never in the usage - see hidden()
	count_spec counts{};               // store_count's grammar - see count_spec
	std::byte* (*at)(void*) noexcept = nullptr;
	const void* bound_to = nullptr; // detail::key<S> of the struct this binds
	// set_enum_value's value, byte-baked at compile time so the core needs no
	// knowledge of the field's type and no assumption about byte order.
	std::array<std::byte, MAX_BOUND_FIELD> value{};
	// store_word's table: the WORDs this row's option-argument may be spelled
	// with, and the values they name. Points into the utility's own .rodata.
	const word_choice* choices = nullptr;
	std::uint8_t choice_count = 0;
	// THE COMPANIONS - see `also()` below. Further fields this row writes with
	// fixed values; `also_count` of them, never more than MAX_COMPANIONS.
	std::uint8_t also_count = 0;
	std::byte* (*also_at[MAX_COMPANIONS])(void*) noexcept = {};
	const void* also_bound_to[MAX_COMPANIONS] = {};
	std::uint8_t also_width[MAX_COMPANIONS] = {};
	std::array<std::byte, MAX_BOUND_FIELD> also_value[MAX_COMPANIONS] = {};

	// --- the declaration forms ---------------------------------------------

	// `option{'e', field<&cd_opts::e>}` - a bool field set by the option's
	// presence, or an integral one named for a later `value(...)`/`count`.
	template <auto Member>
	consteval option(char l, binding<Member> b) : option(l, nullptr, b) {}

	template <auto Member>
	consteval option(char l, const char* long_name, binding<Member>)
		: letter{l}, name{long_name}, at{&binding<Member>::at},
		  bound_to{&detail::key<typename binding<Member>::klass>} {
		using field_type = typename binding<Member>::type;
		static_assert(std::is_same_v<field_type, bool>,
		              "a row with no value and no tag must bind a bool; pass the value "
		              "for an enum field, or count / toggle / value(...) otherwise");
		set = setter::set_bool;
		width = sizeof(bool);
		bake(true);
	}

	// `option{'L', field<&cd_opts::mode>, cd_mode::logical}` - writes a fixed
	// value. Two rows naming one field are a mode group, and last-one-wins is
	// then just the second store.
	template <auto Member, class V>
	consteval option(char l, binding<Member> b, V v) : option(l, nullptr, b, v) {}

	template <auto Member, class V>
	consteval option(char l, const char* long_name, binding<Member>, V v)
		: letter{l}, name{long_name}, at{&binding<Member>::at},
		  bound_to{&detail::key<typename binding<Member>::klass>} {
		using field_type = typename binding<Member>::type;
		width = static_cast<std::uint8_t>(sizeof(field_type));
		if constexpr (std::is_same_v<V, count_t>) {
			static_assert(std::is_integral_v<field_type> && !std::is_same_v<field_type, bool>,
			              "count binds an integral field");
			set = setter::increment;
			is_signed = std::is_signed_v<field_type>;
		} else if constexpr (std::is_same_v<V, toggle_t>) {
			static_assert(std::is_same_v<field_type, bool>, "toggle binds a bool field");
			set = setter::toggle;
			plus = true;
		} else if constexpr (std::is_same_v<V, words_t>) {
			// `--format=WORD`. The row takes an option-argument and the WORDS say
			// what that argument may be; the field's type is checked against every
			// one of them here, so a table whose words write some other enum is a
			// compile error and not sixteen reinterpreted bytes.
			takes = arg::required;
			placeholder = v.placeholder;
			set = setter::store_word;
			choices = v.items;
			choice_count = static_cast<std::uint8_t>(v.count);
			for (std::size_t i = 0; i < v.count; ++i)
				if (v.items[i].type != &detail::key<field_type>)
					malformed_option_spec_word_writes_a_different_type();
		} else if constexpr (std::is_same_v<V, value_t>) {
			takes = arg::required;
			placeholder = v.placeholder;
			if constexpr (std::is_same_v<field_type, std::string_view>) {
				set = setter::store_view;
			} else if constexpr (std::is_same_v<field_type, view_sink>) {
				// The setter follows the FIELD, as store_view's and store_count's do:
				// a row bound to a sink is a row that may be given more than once.
				set = setter::push_view;
			} else if constexpr (std::is_same_v<field_type, counted>) {
				// The setter follows the FIELD, as store_view's does. A count is
				// declared by binding one, not by a tag of its own: `value("COUNT")`
				// says the row takes an option-argument and the field says what kind
				// of number that argument is.
				set = setter::store_count;
			} else {
				static_assert(std::is_integral_v<field_type> || std::is_enum_v<field_type>,
				              "value(...) binds a string_view, a view_sink, a counted, an "
				              "integral or an enum field");
				set = setter::store_integral;
				is_signed = std::is_signed_v<underlying_of<field_type>>;
			}
		} else {
			static_assert(std::is_same_v<V, field_type>,
			              "the value a row writes must have the bound field's own type");
			set = setter::set_enum_value;
			bake(v);
		}
	}

	// `option{'\0', "color", field<&o::color>, from_words(kWhenWords), when::always}`
	// - a WORD row whose option-argument is OPTIONAL (#224). `--color=WORD` goes
	// through the word table like any store_word row; a bare `--color` writes the
	// fifth argument's value - baked here exactly as set_enum_value bakes one -
	// and consumes nothing else. See `arg::optional` for why bare never reads the
	// next word. The bare value is checked against the field's type the same way
	// every word in the table is.
	template <auto Member, class V>
	consteval option(char l, const char* long_name, binding<Member>, words_t w, V bare)
		: letter{l}, name{long_name}, at{&binding<Member>::at},
		  bound_to{&detail::key<typename binding<Member>::klass>} {
		using field_type = typename binding<Member>::type;
		static_assert(std::is_same_v<V, field_type>,
		              "the bare spelling's value must have the bound field's own type");
		width = static_cast<std::uint8_t>(sizeof(field_type));
		takes = arg::optional;
		placeholder = w.placeholder;
		set = setter::store_word;
		choices = w.items;
		choice_count = static_cast<std::uint8_t>(w.count);
		for (std::size_t i = 0; i < w.count; ++i)
			if (w.items[i].type != &detail::key<field_type>)
				malformed_option_spec_word_writes_a_different_type();
		bake(bare);
	}

	// The help text, so the declaration reads as one expression:
	// `option{'e', field<&cd_opts::e>}.help("fail if PWD cannot be determined")`.
	[[nodiscard]] consteval option help(const char* text) const {
		option copy = *this;
		copy.help_text = text;
		return copy;
	}

	// A ROW THE PARSE KNOWS AND THE USAGE DOES NOT (#217). coreutils keeps a few
	// options out of `--help` on purpose - `tail ---disable-inotify` is its test
	// suite's way to force the polling path - and a row spelled for one of those
	// is parsed like any other and simply not written by `write_usage`.
	[[nodiscard]] consteval option hidden() const {
		option copy = *this;
		copy.unlisted = true;
		return copy;
	}

	// A SECOND FIELD THE SAME LETTER WRITES (#180).
	//
	//     option{'n', field<&ls_opts::shape>, format::long_form}
	//         .also(field<&ls_opts::numeric_ids>, true)
	//
	// One letter, two facts. `ls -n` is "the long format" AND "numeric ids", `ls
	// -f` is "unsorted" AND "show the dot files", and neither pair is derivable
	// from the other: a `-C` after the `-n` must take the format away and leave
	// the numeric ids where they are, which is exactly what two independent
	// fields do and exactly what one wider enum could not.
	//
	// WHY THE COMPANION IS A FIXED VALUE AND NOT A SETTER KIND. Everything a
	// second field ever needs here is "write this constant" - `true`, `false`,
	// an enum member. An option-argument has one destination by construction (the
	// grammar reads one word), and a counter that two rows shared would be a
	// counter neither of them owns. So the companion is `set_enum_value`'s store
	// and nothing else, which is why it costs a pointer and a baked value rather
	// than a second setter switch.
	//
	// WHY NOT A SECOND ROW FOR THE SAME LETTER. Because the spec refuses
	// duplicate letters, and that refusal is load-bearing: it is the defect a
	// hand-rolled if-chain hides forever. Admitting duplicates to serve one
	// utility would trade a compile-time error every other spec relies on for a
	// feature that fits in one field of a row.
	//
	// EVERY COMPANION WAS EARNED, and by the same option. This said "one,
	// deliberately - a letter that really needs three fields wants a wider field"
	// until `ls --zero` arrived (#219), and that option is the counter-example
	// the sentence assumed away: coreutils' ZERO_OPTION writes the line
	// TERMINATOR, the FORMAT (`--zero` is `-1`'s rule, verbatim), and - once
	// #222 split what had been one conflated field - the QUOTING STYLE and the
	// `?`-substitution, four facts with nothing in common, each of which a later
	// option word must still be able to overwrite on its own. No wider field can
	// hold them, because widening them into one is exactly what makes
	// `ls --zero -q` or `ls --zero --quoting-style=shell` stop working.
	//
	// The cap stays, at three. Rows are chained `.also(...).also(...)`, in
	// declaration order, and a fourth is a compile error rather than a silently
	// dropped fact.
	template <auto Member, class V>
	[[nodiscard]] consteval option also(binding<Member>, V v) const {
		using field_type = typename binding<Member>::type;
		static_assert(std::is_same_v<V, field_type>,
		              "the value a companion writes must have the bound field's own type");
		option copy = *this;
		if (copy.also_count >= MAX_COMPANIONS) {
			malformed_option_spec_too_many_companions();
			return copy;
		}
		copy.also_at[copy.also_count] = &binding<Member>::at;
		copy.also_bound_to[copy.also_count] = &detail::key<typename binding<Member>::klass>;
		copy.also_width[copy.also_count] = static_cast<std::uint8_t>(sizeof(field_type));
		copy.also_value[copy.also_count] = detail::baked(v);
		++copy.also_count;
		return copy;
	}

	// `.also(field<&o::all>)` - a bool companion set to true, which is what most
	// of them are.
	template <auto Member>
	[[nodiscard]] consteval option also(binding<Member> b) const {
		return also(b, true);
	}

	// A SECOND LONG NAME FOR THE SAME LETTER (#178).
	//
	//     option{'q', "quiet", field<&head_opts::headers>, header_mode::never}
	//         .also_named("silent")
	//
	// `head --quiet` and `head --silent` are one option with two spellings, and
	// coreutils has had both since the flag existed. A second ROW cannot say that:
	// the spec refuses duplicate letters, and that refusal is the defect a
	// hand-rolled if-chain hides forever - trading it away to serve one utility
	// would be a bad exchange. So the synonym costs one pointer and one compare in
	// the long-name matcher, which is the same argument `also()` makes for the
	// companion field.
	//
	// ONE ALIAS, DELIBERATELY, for `also()`'s reason: two would widen every row in
	// the tree for a case no utility here has.
	[[nodiscard]] consteval option also_named(const char* second) const {
		option copy = *this;
		copy.alias = second;
		return copy;
	}

	// THE COUNT'S GRAMMAR, for a `store_count` row (#178).
	//
	//     option{'n', field<&head_opts::count>, value("COUNT")}
	//         .counting({.minus_is_data = true, .suffixes = "bkKmMGTPEZYRQ0"})
	//
	// See `count_spec`. A row that is not a count may not carry one - the spec
	// says so at compile time, because a grammar that nothing reads is a grammar
	// the reader will believe.
	[[nodiscard]] consteval option counting(count_spec how) const {
		option copy = *this;
		copy.counts = how;
		return copy;
	}

	// `+o NAME` as well as `-o NAME`.
	//
	// A TOGGLE gets the `+` sigil from its tag, because polarity is what a toggle
	// IS. Every other setter has to ask, and exactly one row in the tree does:
	// POSIX writes `set` as
	// `set [-abCefhmnuvx] [-o option]... [+abCefhmnuvx] [+o option]...`, so the
	// sub-option takes both sigils and stores the same name under either. WHICH
	// sigil it arrived under is the caller's to read - from the word the stored
	// view points into - because a `store_view` row keeps a name and not a
	// polarity; the row records only that `+` is legal here.
	//
	// This is a DECLARATION form, not a grammar change: `detail::next` has always
	// admitted `+` per row and refused it where no row declares one. Before this
	// there was simply no way to say it except by being a toggle.
	[[nodiscard]] consteval option plus_sigil() const {
		option copy = *this;
		copy.plus = true;
		return copy;
	}

private:
	template <class T>
	using underlying_of = typename std::conditional_t<std::is_enum_v<T>, std::underlying_type<T>,
	                                                  std::type_identity<T>>::type;

	template <class V>
	consteval void bake(V v) {
		value = detail::baked(v);
	}
};

// ---------------------------------------------------------------------------
// The spec, and its compile-time validation
// ---------------------------------------------------------------------------

// THE OBSOLETE LEADING-NUMERIC OPERAND, erased (#178).
//
// `tail -5`, `tail +5c`, `head -5l` are the spellings fingers learned before
// POSIX wrote `-n`, and every tail on every machine still takes them. They are
// not options: `5` is not a letter any table can hold, and the word is one token
// whose whole shape - sigil, digits, unit letter - has to be read at once. So a
// spec that wants them names a FUNCTION, consulted once, before the grammar sees
// argv[1], and only when argv[1] matches `^[-+][0-9]` - which is the narrowest
// gate that admits every obsolete spelling and no ordinary option word.
//
// IT RETURNS WHETHER IT CONSUMED THE WORD. Declining is the common answer and
// must be free: `tail -5x` is not an obsolete option, so the word falls through
// to the ordinary grammar and comes back as the illegal option it is. Consuming
// means the operands begin one word later, which the parse arranges by starting
// its cursor at argv[2] - so `tail -5 -- f` still reads the `--` through the same
// grammar as every other utility.
//
// IT IS A PARSE-TIME AFFAIR AND NOT A GRAMMAR ONE. The hook WRITES a field, and
// `scan` is deliberately store-free so that it can be a constant expression; a
// spec that declares one therefore has a `scan` that does not know about it.
// Nothing in the tree scans a hooked spec, and the tests for the hook are the
// runtime ones in tests/unit/args_tests.cpp for exactly this reason.
using leading_numeric_hook = bool (*)(char** argv, void* into, error& err) noexcept;

template <class T, std::size_t N>
struct spec_table {
	using bound = T;
	std::array<option, N> rows;
	leading_numeric_hook leading = nullptr;

	[[nodiscard]] constexpr std::span<const option> view() const noexcept { return rows; }

	// `spec<tail_opts>(...).leading_numeric<&tail_obsolete>()`, where the function
	// is `bool (char** argv, tail_opts& into, error& err) noexcept`. Typed at the
	// declaration, erased in the table, exactly as a row's projection is.
	template <auto Fn>
	[[nodiscard]] consteval spec_table leading_numeric() const {
		static_assert(std::is_same_v<decltype(Fn), bool (*)(char**, T&, error&) noexcept>,
		              "a leading-numeric hook is bool(char**, T&, error&) noexcept, where T "
		              "is the struct the spec binds");
		spec_table copy = *this;
		copy.leading = +[](char** argv, void* into, error& err) noexcept -> bool {
			return Fn(argv, *static_cast<T*>(into), err);
		};
		return copy;
	}
};

namespace detail {

constexpr bool alphanumeric(char c) noexcept {
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}

// XBD 12.2 Guideline 3 says alphanumeric, and `@` is the one letter admitted
// past it (#225): BSD `ls -@` is a real spelling with decades of fingers behind
// it, apple file_cmds declares it exactly as a short option, and refusing it
// here would force an invented long name onto a letter that has none. The
// refusal below still catches the typo it exists for; it just knows this one
// deliberate exception.
constexpr bool option_letter(char c) noexcept {
	return alphanumeric(c) || c == '@';
}

constexpr bool same_name(const char* a, const char* b) noexcept {
	if (a == nullptr || b == nullptr)
		return false;
	return std::string_view{a} == std::string_view{b};
}

template <class T, std::size_t N>
consteval void validate(const std::array<option, N>& rows) {
	if constexpr (N > 64)
		malformed_option_spec_more_than_64_rows();
	for (std::size_t i = 0; i < N; ++i) {
		// XBD 12.2 Guideline 3: an option is a single alphanumeric character - or
		// no character at all, for a LONG-ONLY row, which must then have a name to
		// be reachable by and to report through. `option_letter` carries the one
		// exception (#225's BSD `-@`); see its comment.
		if (rows[i].letter == '\0') {
			if (rows[i].name == nullptr)
				malformed_option_spec_row_has_neither_a_letter_nor_a_name();
		} else if (!option_letter(rows[i].letter)) {
			malformed_option_spec_non_alphanumeric_letter();
		}
		if (rows[i].bound_to != &key<T>)
			malformed_option_spec_rows_bind_different_structs();
		// A companion is a field of the SAME struct, checked here rather than in
		// `also()` so the whole family of diagnostics stays in one place.
		for (std::size_t c = 0; c < rows[i].also_count; ++c)
			if (rows[i].also_bound_to[c] != &key<T>)
				malformed_option_spec_companion_binds_a_different_struct();
		// The setter and the grammar have to agree, or a row would silently
		// read an argument it never stores, or store one it never read. An
		// OPTIONAL argument is store_word's alone: a bare spelling needs baked
		// bytes to write, and only the word constructor above bakes them.
		if (rows[i].takes == arg::optional) {
			if (rows[i].set != setter::store_word)
				malformed_option_spec_optional_argument_without_words();
		} else {
			const bool wants_argument =
					rows[i].set == setter::store_view || rows[i].set == setter::store_integral ||
					rows[i].set == setter::store_count || rows[i].set == setter::store_word ||
					rows[i].set == setter::push_view;
			if (wants_argument != (rows[i].takes == arg::required))
				malformed_option_spec_setter_disagrees_with_option_argument();
		}
		// A grammar nothing reads is a grammar the reader will believe.
		if (rows[i].counts != count_spec{} && rows[i].set != setter::store_count)
			malformed_option_spec_count_grammar_on_a_row_that_is_not_a_count();
		if (rows[i].alias != nullptr && rows[i].name == nullptr)
			malformed_option_spec_alias_without_a_long_name();
		for (std::size_t j = i + 1; j < N; ++j) {
			// The defect a hand-rolled if-chain hides forever, because the
			// second branch is simply never reached. Two long-only rows share the
			// absent letter and are told apart by their names, which the next
			// line refuses to let collide.
			if (rows[i].letter != '\0' && rows[j].letter == rows[i].letter)
				malformed_option_spec_duplicate_letter();
			// Every spelling against every other one: an alias that collides is
			// as unreachable as a duplicate primary name, and harder to see.
			if (same_name(rows[i].name, rows[j].name) ||
			    same_name(rows[i].name, rows[j].alias) ||
			    same_name(rows[i].alias, rows[j].name) ||
			    same_name(rows[i].alias, rows[j].alias))
				malformed_option_spec_duplicate_long_name();
		}
		if (same_name(rows[i].name, rows[i].alias))
			malformed_option_spec_duplicate_long_name();
	}
}

} // namespace detail

// `constexpr auto kCd = args::spec<cd_opts>(option{...}, option{...});`
//
// The struct is named rather than deduced: it is the thing a reader wants to see
// at the top of the table, and naming it lets the validation say so when a row
// binds a field of some other struct.
template <class T, class... Rows>
[[nodiscard]] consteval spec_table<T, sizeof...(Rows)> spec(const Rows&... rows) {
	const spec_table<T, sizeof...(Rows)> table{{rows...}};
	detail::validate<T>(table.rows);
	return table;
}

// ---------------------------------------------------------------------------
// The grammar
// ---------------------------------------------------------------------------
//
// POSIX XBD 12.2, and the four rules a hand-rolled loop keeps getting separately
// wrong: clustering (`-abc`), an option-argument attached (`-dX`) or separate
// (`-d X`), `--` ending the options, and a LONE `-` being an operand rather than
// an empty option group.
//
// A resumable STEP rather than a loop, so the one grammar serves both the erased
// core in args.cpp and the constexpr self-tests at the bottom of this header.
// There is no second copy of it to drift.

namespace detail {

struct cursor {
	char** argv = nullptr;
	std::size_t word = 1;   // argv index; argv[0] is the utility's own name
	std::size_t letter = 1; // index into argv[word]; 1 is just past the sigil
	bool dash_ends = false; // a lone `-` ends the options as `--` does (zsh)
};

enum class step_kind : std::uint8_t { done, matched, failed };

struct step {
	step_kind what = step_kind::done;
	std::size_t index = 0;          // the row that matched
	bool plus = false;              // it was spelled `+x`
	const char* argument = nullptr; // the option-argument, when the row takes one
	error err{};
};

// Whether the spec admits the `+` sigil AT ALL. It decides whether `+x` is an
// option word or an operand, and the distinction is not cosmetic: `set +x`
// clears an option, while `cd +1` is a chdir into a directory called `+1`, which
// is what dash does and what this tree did before the table replaced its loop.
// So a spec with no toggle row never reads `+` as a sigil, and a spec with one
// reads every `+` word as options - `set +z` is an illegal option, not a file.
[[nodiscard]] constexpr bool admits_plus(std::span<const option> rows) noexcept {
	for (const option& row : rows)
		if (row.plus)
			return true;
	return false;
}

[[nodiscard]] constexpr std::size_t index_of(std::span<const option> rows, char letter) noexcept {
	// A linear scan, which is what zsh and dash do (`strchr` over an optstring).
	// Tables here run to two or three rows and `set`'s to twelve; at that size a
	// scan is a few byte compares in one cache line and beats any hash.
	//
	// A LONG-ONLY ROW IS NEVER THE ANSWER: its letter is `'\0'`, and a `'\0'`
	// inside an option word is impossible anyway, but saying so here is what makes
	// that an invariant rather than a coincidence of the caller's bounds.
	for (std::size_t i = 0; i < rows.size(); ++i)
		if (rows[i].letter != '\0' && rows[i].letter == letter)
			return i;
	return rows.size();
}

// `--name` and `--name=value`, for the rows that declare a long name.
//
// POSIX BUILTINS NEVER DECLARE ONE - XBD 12.2 has no long options, and a `cd
// --logical` that worked here and nowhere else would be a divergence nobody
// asked for. The matcher exists for the ported commands - leshnici's `ls`,
// `head` and `tail` - and a spec that names no long option cannot reach this:
// `--anything` is then an unknown option.
//
// An unrecognised long name has no letter to report AND no row to name, so the
// error carries neither and the shared reporter drops both from its wording. A
// RECOGNISED one reports through `failure` below - its letter, or its name when
// it is a long-only row.
[[nodiscard]] constexpr error failure(const option& row, error_kind kind) noexcept {
	return error{kind, row.letter, row.letter == '\0' ? row.name : nullptr};
}

[[nodiscard]] constexpr step long_option(cursor& c, std::span<const option> rows,
                                         std::string_view word) noexcept {
	// Explicit views rather than substr(): substr throws out_of_range on a bad
	// position, and the compiler cannot prove this one is good, so it emitted the
	// throw path and __clang_call_terminate into a noexcept substrate function -
	// 400 bytes of unreachable unwinding, found by reading llvm-nm on args.o.
	const std::string_view body{word.data() + 2, word.size() - 2};
	const std::size_t equals = body.find('=');
	const std::string_view name{body.data(),
	                            equals == std::string_view::npos ? body.size() : equals};

	std::size_t i = rows.size();
	for (std::size_t k = 0; k < rows.size(); ++k)
		// Both spellings, because `--silent` is `--quiet` (see also_named()).
		if ((rows[k].name != nullptr && std::string_view{rows[k].name} == name) ||
		    (rows[k].alias != nullptr && std::string_view{rows[k].alias} == name)) {
			i = k;
			break;
		}
	if (i == rows.size())
		return step{step_kind::failed, 0, false, nullptr, {error_kind::unknown_option, '\0'}};

	if (rows[i].takes == arg::none) {
		// `--verbose=3` on a row that takes nothing: the value has nowhere to go,
		// and silently dropping it is how a script gets a wrong answer.
		if (equals != std::string_view::npos)
			return step{step_kind::failed, 0, false, nullptr,
			            failure(rows[i], error_kind::invalid_argument)};
		++c.word;
		return step{step_kind::matched, i, false, nullptr, {}};
	}

	const char* argument = nullptr;
	if (equals != std::string_view::npos) {
		argument = c.argv[c.word] + 2 + equals + 1;
	} else if (rows[i].takes == arg::optional) {
		// A bare `--color`: matched with NO argument, and the next word stays an
		// operand - getopt_long's optional_argument, see `arg::optional`. The
		// setter reads the null and writes the row's baked bare value.
		++c.word;
		return step{step_kind::matched, i, false, nullptr, {}};
	} else if (c.argv[c.word + 1] != nullptr) {
		argument = c.argv[++c.word];
	} else {
		return step{step_kind::failed, 0, false, nullptr,
		            failure(rows[i], error_kind::missing_argument)};
	}
	++c.word;
	return step{step_kind::matched, i, false, argument, {}};
}

[[nodiscard]] constexpr step next(cursor& c, std::span<const option> rows) noexcept {
	while (true) {
		char* const w = c.argv[c.word];
		if (w == nullptr)
			return step{};
		const std::string_view word{w};
		if (c.letter == 1) {
			if (word == "--") {
				++c.word; // consumed: the operands begin after it
				return step{};
			}
			// A lone `-` is an operand - cd's OLDPWD, trap's reset action - unless
			// the caller reads it zsh's way, as another `--`. A word starting with neither sigil ends the options. POSIX does not
			// permute: everything from here on is an operand.
			// Length first: an empty word (`cd ''`) has no [0] to read.
			if (word.size() < 2) {
				if (c.dash_ends && word == "-")
					++c.word;
				return step{};
			}
			const bool sigil = word[0] == '-' || (word[0] == '+' && admits_plus(rows));
			if (!sigil)
				return step{};
			if (word[0] == '-' && word[1] == '-')
				return long_option(c, rows, word);
		}
		if (c.letter >= word.size()) {
			++c.word;
			c.letter = 1;
			continue;
		}

		const bool plus = word[0] == '+';
		const char letter = word[c.letter];
		++c.letter;
		const std::size_t i = index_of(rows, letter);
		if (i == rows.size() || (plus && !rows[i].plus))
			return step{step_kind::failed, 0, false, nullptr, {error_kind::unknown_option, letter}};

		if (rows[i].takes != arg::required)
			return step{step_kind::matched, i, plus, nullptr, {}};

		const char* argument = nullptr;
		if (c.letter < word.size()) {
			argument = w + c.letter; // attached: -dX, and the rest of the word is it
		} else if (c.argv[c.word + 1] != nullptr) {
			argument = c.argv[++c.word]; // separate: -d X
		} else {
			return step{step_kind::failed, 0, false, nullptr,
			            {error_kind::missing_argument, letter}};
		}
		++c.word;
		c.letter = 1;
		return step{step_kind::matched, i, plus, argument, {}};
	}
}

} // namespace detail

// What the grammar alone decides: where the operands begin, and whether the
// option words were well formed. `rest` is null on failure, so an unchecked
// result cannot be iterated.
struct scan_result {
	char** rest = nullptr;
	error err{};
};

// The grammar, with no stores - a constant expression, and the half of the parse
// this header asserts against the note's POSIX cases below.
[[nodiscard]] constexpr scan_result scan(std::span<const option> rows, char** argv) noexcept {
	detail::cursor c{argv, 1, 1};
	while (true) {
		const detail::step s = detail::next(c, rows);
		if (s.what == detail::step_kind::failed)
			return scan_result{nullptr, s.err};
		if (s.what == detail::step_kind::done)
			return scan_result{argv + c.word, {}};
	}
}

template <class T, std::size_t N>
[[nodiscard]] constexpr scan_result scan(const spec_table<T, N>& s, char** argv) noexcept {
	return scan(s.view(), argv);
}

// ---------------------------------------------------------------------------
// The parse
// ---------------------------------------------------------------------------

// The options as the utility declared them, the untouched operand tail, and the
// error. Returned by value; nothing here allocates and nothing here is a copy of
// argv - a `string_view` field points into the caller's own words.
template <class T>
struct result {
	T opts{};
	char** rest = nullptr;
	error err{};

	constexpr explicit operator bool() const noexcept { return !err; }
};

namespace detail {

// THE WHOLE PARSE LOOP, and there is one of it. Defined in args.cpp so it is
// compiled once for the program rather than once per utility - the property that
// separates this design from every templated option library the note measured.
[[nodiscard]] scan_result parse_core(std::span<const option> rows, leading_numeric_hook leading,
                                     char** argv, void* into, bool dash_ends = false) noexcept;

} // namespace detail

// `auto r = args::parse(kCd, argv);`
//
// A thin typed wrapper: it names the struct, hands the core a pointer to it, and
// gets out of the way. `argv` is the utility's own, argv[0] included. With
// `dash_ends` a lone `-` ends the options too.
template <class T, std::size_t N>
[[nodiscard]] result<T> parse(const spec_table<T, N>& s, char** argv,
                              bool dash_ends = false) noexcept {
	result<T> out;
	const scan_result r = detail::parse_core(s.view(), s.leading, argv, &out.opts, dash_ends);
	out.rest = r.rest;
	out.err = r.err;
	return out;
}

// The same parse, into a struct the CALLER already holds.
//
// `parse` default-constructs its result, which is what a utility wants when the
// member initializers ARE the defaults. Three callers want the other thing:
//
//   - `set` and the shell's own command line parse INTO the live option state, so
//     a word that is refused half way leaves the options it had already applied
//     applied - which is what the loops they replace did, and what dash does.
//   - a caller stepping through argv one option word at a time (see
//     `next_option_word` in runtime/builtins.cpp) accumulates across the steps.
//
// It is the same erased core and the same table; only the seed differs. Nothing
// about the grammar is reachable from here.
template <class T, std::size_t N>
[[nodiscard]] scan_result parse_into(const spec_table<T, N>& s, char** argv, T& into) noexcept {
	return detail::parse_core(s.view(), s.leading, argv, &into);
}

// ---------------------------------------------------------------------------
// Usage
// ---------------------------------------------------------------------------

// Where the usage text goes. A pair of words rather than a template, so the
// writer below is compiled once like the parse is, and so a caller can aim it at
// stderr, at a string, or at leshper's pager without any of them appearing here.
struct sink {
	void (*write)(void* context, std::string_view text) = nullptr;
	void* context = nullptr;

	void operator()(std::string_view text) const { write(context, text); }
};

// The synopsis line and one line per row, assembled from the same table the
// parse reads. Heap-free: it writes through the sink and owns nothing.
//
// POSIX builtins do not grow `--help`; this exists for the usage line of a
// diagnostic and for the `help` builtin that #148 leaves to a later ticket, so
// for now the tests are its only caller.
void write_usage(const sink& out, std::string_view name, std::span<const option> rows);

template <class T, std::size_t N>
void write_usage(const sink& out, std::string_view name, const spec_table<T, N>& s) {
	write_usage(out, name, s.view());
}

// ---------------------------------------------------------------------------
// Self-tests
// ---------------------------------------------------------------------------
//
// The grammar's conformance cases, as static_asserts: they cost nothing at
// runtime and cannot be skipped by not running the tests, which is the argument
// builtins.cpp's registry static_assert already makes. The cases are the note's
// POSIX XBD 12.2 suite (S8.6); the ones that assert a STORED value live in
// tests/unit/args_tests.cpp instead, for the reason the header comment gives.

namespace self_test {

enum class mode : std::uint8_t { logical, physical };

struct opts {
	mode m = mode::logical;
	bool e = false;
	bool x = false;
	std::string_view delimiter{};
	int verbosity = 0;
};

inline constexpr auto kProbe = spec<opts>(
	option{'L', field<&opts::m>, mode::logical},
	option{'P', field<&opts::m>, mode::physical},
	option{'e', field<&opts::e>},
	option{'x', field<&opts::x>, toggle},
	option{'v', field<&opts::verbosity>, count},
	option{'d', "delimiter", field<&opts::delimiter>, value("SEP")}.also_named("sep"));

// The scan, over a mutable argv the way a utility receives one.
constexpr scan_result run(std::span<char*> argv) { return scan(kProbe.view(), argv.data()); }

constexpr bool operands_begin_after_a_cluster() {
	char a0[] = "cd", a1[] = "-LP", a2[] = "/tmp", *argv[] = {a0, a1, a2, nullptr};
	const auto r = run(argv);
	return !r.err && r.rest == argv + 2;
}

constexpr bool an_attached_option_argument_is_consumed() {
	char a0[] = "read", a1[] = "-d:", a2[] = "v", *argv[] = {a0, a1, a2, nullptr};
	const auto r = run(argv);
	return !r.err && r.rest == argv + 2;
}

constexpr bool a_separate_option_argument_is_consumed() {
	char a0[] = "read", a1[] = "-d", a2[] = ":", a3[] = "v", *argv[] = {a0, a1, a2, a3, nullptr};
	const auto r = run(argv);
	return !r.err && r.rest == argv + 3;
}

constexpr bool a_cluster_may_end_in_an_argument_taking_option() {
	char a0[] = "read", a1[] = "-vd:", a2[] = "v", *argv[] = {a0, a1, a2, nullptr};
	const auto r = run(argv);
	return !r.err && r.rest == argv + 2;
}

constexpr bool a_double_dash_ends_the_options() {
	char a0[] = "read", a1[] = "--", a2[] = "-e", *argv[] = {a0, a1, a2, nullptr};
	const auto r = run(argv);
	return !r.err && r.rest == argv + 2;
}

constexpr bool a_lone_dash_is_an_operand() {
	char a0[] = "cd", a1[] = "-", *argv[] = {a0, a1, nullptr};
	const auto r = run(argv);
	return !r.err && r.rest == argv + 1;
}

constexpr bool an_unknown_option_names_its_letter() {
	char a0[] = "cd", a1[] = "-Z", *argv[] = {a0, a1, nullptr};
	const auto r = run(argv);
	return r.err == error{error_kind::unknown_option, 'Z'} && r.rest == nullptr;
}

constexpr bool an_unknown_letter_inside_a_cluster_is_the_one_reported() {
	char a0[] = "cd", a1[] = "-LZP", *argv[] = {a0, a1, nullptr};
	const auto r = run(argv);
	return r.err == error{error_kind::unknown_option, 'Z'};
}

constexpr bool a_missing_option_argument_is_an_error() {
	char a0[] = "read", a1[] = "-d", *argv[] = {a0, a1, nullptr};
	const auto r = run(argv);
	return r.err == error{error_kind::missing_argument, 'd'};
}

constexpr bool operands_follow_the_options() {
	char a0[] = "cd", a1[] = "-L", a2[] = "a", a3[] = "b", *argv[] = {a0, a1, a2, a3, nullptr};
	const auto r = run(argv);
	return !r.err && r.rest == argv + 2;
}

constexpr bool a_plus_word_is_an_option_only_where_a_row_admits_the_sigil() {
	// kProbe has a toggle row, so `+` is a sigil for it and an unknown letter
	// after one is an error.
	char a0[] = "set", a1[] = "+x", *argv[] = {a0, a1, nullptr};
	char b0[] = "set", b1[] = "+L", *bad[] = {b0, b1, nullptr};
	return !run(argv).err && run(bad).err == error{error_kind::unknown_option, 'L'};
}

constexpr bool an_argument_taking_row_may_declare_the_plus_sigil() {
	// `set +o NAME`: both sigils, one stored name. The row is not a toggle, so it
	// says so with plus_sigil(), and the caller reads the polarity off the word.
	static constexpr auto kSub = spec<opts>(
		option{'x', field<&opts::x>, toggle},
		option{'o', field<&opts::delimiter>, value("NAME")}.plus_sigil());
	char a0[] = "set", a1[] = "+o", a2[] = "errexit", *argv[] = {a0, a1, a2, nullptr};
	char b0[] = "set", b1[] = "+d", *bad[] = {b0, b1, nullptr};
	return !scan(kSub.view(), argv).err && scan(kSub.view(), argv).rest == argv + 3 &&
	       scan(kSub.view(), bad).err == error{error_kind::unknown_option, 'd'};
}

constexpr bool a_spec_without_a_toggle_reads_a_plus_word_as_an_operand() {
	// `cd +1` is a chdir into a directory named `+1`, not an illegal option.
	static constexpr auto kNoPlus =
		spec<opts>(option{'L', field<&opts::m>, mode::logical},
	               option{'P', field<&opts::m>, mode::physical});
	char a0[] = "cd", a1[] = "+1", *argv[] = {a0, a1, nullptr};
	const auto r = scan(kNoPlus.view(), argv);
	return !r.err && r.rest == argv + 1;
}

constexpr bool no_options_at_all_leaves_the_first_word() {
	char a0[] = "cd", a1[] = "dir", *argv[] = {a0, a1, nullptr};
	const auto r = run(argv);
	return !r.err && r.rest == argv + 1;
}

constexpr bool an_empty_argv_tail_is_an_empty_operand_list() {
	char a0[] = "pwd", *argv[] = {a0, nullptr};
	const auto r = run(argv);
	return !r.err && r.rest == argv + 1 && *r.rest == nullptr;
}

constexpr bool an_empty_word_ends_the_options() {
	// `cd ''` - two bytes short of an option group, and cd diagnoses it as an
	// operand rather than reading it as one.
	char a0[] = "cd", a1[] = "", *argv[] = {a0, a1, nullptr};
	const auto r = run(argv);
	return !r.err && r.rest == argv + 1;
}

constexpr bool a_long_name_matches_where_a_row_declares_one() {
	char a0[] = "x", a1[] = "--delimiter", a2[] = ":", a3[] = "v", *argv[] = {a0, a1, a2, a3,
	                                                                          nullptr};
	char b0[] = "x", b1[] = "--delimiter=:", b2[] = "v", *attached[] = {b0, b1, b2, nullptr};
	char c0[] = "x", c1[] = "--nosuch", *unknown[] = {c0, c1, nullptr};
	return !run(argv).err && run(argv).rest == argv + 3 && !run(attached).err &&
	       run(attached).rest == attached + 2 &&
	       run(unknown).err == error{error_kind::unknown_option, '\0'};
}

constexpr bool an_optional_argument_never_consumes_the_next_word() {
	// `ls --color x` lists `x`; `ls --color=never x` too; a bare `--color` as the
	// last word is complete. getopt_long's optional_argument - see arg::optional.
	static constexpr std::array<word_choice, 2> kWords{{
		word("always", mode::physical),
		word("never", mode::logical),
	}};
	static constexpr auto kOpt = spec<opts>(
		option{'\0', "color", field<&opts::m>, from_words(kWords), mode::physical});
	char a0[] = "ls", a1[] = "--color", a2[] = "x", *bare[] = {a0, a1, a2, nullptr};
	char b0[] = "ls", b1[] = "--color=never", b2[] = "x", *given[] = {b0, b1, b2, nullptr};
	char c0[] = "ls", c1[] = "--color", *last[] = {c0, c1, nullptr};
	return !scan(kOpt.view(), bare).err && scan(kOpt.view(), bare).rest == bare + 2 &&
	       !scan(kOpt.view(), given).err && scan(kOpt.view(), given).rest == given + 2 &&
	       !scan(kOpt.view(), last).err && scan(kOpt.view(), last).rest == last + 2;
}

constexpr bool a_second_long_name_reaches_the_same_row() {
	// `head --quiet` and `head --silent` in one row - see also_named(). The alias
	// is a spelling of the option, so it takes its option-argument the same way and
	// is refused for the same reasons.
	char a0[] = "x", a1[] = "--sep", a2[] = ":", a3[] = "v", *separate[] = {a0, a1, a2, a3,
	                                                                        nullptr};
	char b0[] = "x", b1[] = "--sep=:", b2[] = "v", *attached[] = {b0, b1, b2, nullptr};
	char c0[] = "x", c1[] = "--sepp", *near_miss[] = {c0, c1, nullptr};
	return !run(separate).err && run(separate).rest == separate + 3 && !run(attached).err &&
	       run(attached).rest == attached + 2 &&
	       run(near_miss).err == error{error_kind::unknown_option, '\0'};
}

static_assert(operands_begin_after_a_cluster(), "XBD 12.2 Guideline 5: options may cluster");
static_assert(a_long_name_matches_where_a_row_declares_one(), "and only where one is declared");
static_assert(an_optional_argument_never_consumes_the_next_word(),
              "getopt_long's optional_argument: bare --color leaves the operands alone");
static_assert(a_second_long_name_reaches_the_same_row(), "--quiet and --silent are one row");
static_assert(an_attached_option_argument_is_consumed(), "Guideline 7: -dX");
static_assert(a_separate_option_argument_is_consumed(), "Guideline 7: -d X");
static_assert(a_cluster_may_end_in_an_argument_taking_option(), "Guideline 5 with Guideline 7");
static_assert(a_double_dash_ends_the_options(), "Guideline 10: --");
static_assert(a_lone_dash_is_an_operand(), "a lone - is cd's OLDPWD, not an empty option group");
static_assert(an_unknown_option_names_its_letter(), "the reporter needs the letter");
static_assert(an_unknown_letter_inside_a_cluster_is_the_one_reported(), "not the first letter");
static_assert(a_missing_option_argument_is_an_error(), "Guideline 7 with nothing after it");
static_assert(operands_follow_the_options(), "Guideline 9: no permutation");
static_assert(a_plus_word_is_an_option_only_where_a_row_admits_the_sigil(), "set's +x");
static_assert(an_argument_taking_row_may_declare_the_plus_sigil(), "set's +o NAME");
static_assert(a_spec_without_a_toggle_reads_a_plus_word_as_an_operand(), "and cd's +1 is a path");
static_assert(no_options_at_all_leaves_the_first_word(), "");
static_assert(an_empty_argv_tail_is_an_empty_operand_list(), "");
static_assert(an_empty_word_ends_the_options(), "");

} // namespace self_test

} // namespace lesh::args
