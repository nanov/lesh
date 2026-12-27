#include "substrate/args.h"

// THE REAL TABLES, not stand-ins. The allocation count below is the number the
// whole design exists for, and measuring it against a spec written for the test
// would leave `set`'s twelve rows and the shell's own fourteen unmeasured - the
// two biggest in the tree, and the only two driven one option word at a time.
// `parse_invocation` is the production path for the second and reachable from a
// test; runtime/option_word.h is the driver both of them use.
//
// The malloc hook is installed ONCE FOR THE WHOLE FILE (see below), which is why
// these live here rather than beside the code they exercise.
#include "runtime/invocation.h"
#include "runtime/option_word.h"

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

// Whether this build can count REAL mallocs. Only an ASan build can, which is
// the build the gate runs (`ctest --preset debug`), so the zero-allocation
// invariant is asserted exactly where it can be asserted at all.
#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#define LESH_COUNTS_REAL_MALLOCS 1
#include <sanitizer/allocator_interface.h>
#endif
#endif

using namespace lesh;

// lesh::args, against POSIX XBD 12.2 and against the four corpus cases that
// broke the loops this replaces.
//
// THE HEADER ALREADY ASSERTS THE GRAMMAR. `scan` is a constant expression and
// src/substrate/args.h ends in static_asserts over the same cases; if one of
// those regresses the build fails before this file runs. What is left here is
// everything the grammar cannot decide on its own - which FIELD a letter wrote,
// and with what - plus the two properties that are only observable at runtime:
// that nothing allocates, and that the usage writer produces text.

namespace {

enum class cd_mode : std::uint8_t { logical, physical };

struct cd_opts {
	// THE DEFAULTS ARE HERE, and nowhere else. POSIX: `cd` and `pwd` are -L
	// unless told otherwise.
	cd_mode mode = cd_mode::logical;
	bool e = false;
};

constexpr auto kCd = args::spec<cd_opts>(
	args::option{'L', args::field<&cd_opts::mode>, cd_mode::logical}.help("resolve .. logically"),
	args::option{'P', args::field<&cd_opts::mode>, cd_mode::physical}.help("resolve .. physically"),
	args::option{'e', args::field<&cd_opts::e>}.help("fail if PWD cannot be determined"));

// Every setter kind in one table, so a change to the core has one place that
// notices. `-o` and `-n` also exercise both attachment spellings.
struct wide_opts {
	bool xtrace = false;
	int verbosity = 0;
	std::string_view name{};
	long count = 0;
	std::uint8_t narrow = 0;
	cd_mode mode = cd_mode::logical;
	args::counted lines{};
};

constexpr auto kWide = args::spec<wide_opts>(
	args::option{'x', args::field<&wide_opts::xtrace>, args::toggle},
	args::option{'v', "verbose", args::field<&wide_opts::verbosity>, args::count},
	args::option{'o', args::field<&wide_opts::name>, args::value("NAME")},
	args::option{'n', "number", args::field<&wide_opts::count>, args::value("N")},
	args::option{'b', args::field<&wide_opts::narrow>, args::value("BYTE")},
	args::option{'P', args::field<&wide_opts::mode>, cd_mode::physical},
	args::option{'k', args::field<&wide_opts::lines>, args::value("COUNT")});

// `head`'s and `tail`'s own shape: ONE count, TWO letters (#177). The unit a
// utility acts on is the letter that last wrote the count, which is the only
// reason `counted` carries one.
struct count_opts {
	args::counted count{.value = 10, .letter = 'n'};
};

constexpr auto kCount = args::spec<count_opts>(
	args::option{'n', args::field<&count_opts::count>, args::value("COUNT")},
	args::option{'c', args::field<&count_opts::count>, args::value("COUNT")});

// The same shape with coreutils' count grammar on it (#178): a leading `-` is
// data, and a NUM may carry a multiplier suffix. `--quiet`/`--silent` ride along
// because a second long name is the third thing this ticket taught a row.
struct scaled_opts {
	args::counted count{.value = 10, .letter = 'n'};
	int quiet = 0;
};

constexpr args::count_spec kCoreutils{.minus_is_data = true, .suffixes = "bkKmMGTPEZYRQ0"};

constexpr auto kScaled = args::spec<scaled_opts>(
	args::option{'n', args::field<&scaled_opts::count>, args::value("COUNT")}.counting(kCoreutils),
	args::option{'c', args::field<&scaled_opts::count>, args::value("COUNT")}.counting(kCoreutils),
	args::option{'q', "quiet", args::field<&scaled_opts::quiet>, args::count}
		.also_named("silent"));

// THE OBSOLETE LEADING-NUMERIC HOOK, on the spec that declares one. The hook is a
// plain function so the test can read exactly what the parser hands it: argv, the
// struct, and an error to fill.
[[nodiscard]] bool obsolete_count(char** argv, count_opts& into, args::error& err) noexcept {
	// `tail.c`'s gate: at most one operand after the word, and it may not itself be
	// an option word.
	int argc = 0;
	for (char** a = argv; *a != nullptr; ++a)
		++argc;
	const bool room = argc == 2 || (argc == 3 && !(argv[2][0] == '-' && argv[2][1] != '\0')) ||
	                  (argc >= 3 && argc <= 4 && std::string_view{argv[2]} == "--");
	if (!room)
		return false;

	const char* const word = argv[1];
	std::size_t at = 1;
	while (word[at] >= '0' && word[at] <= '9')
		++at;
	const std::size_t digits = at - 1;
	char letter = 'n';
	bool blocks = false;
	switch (word[at]) {
	case 'b': letter = 'c'; blocks = true; ++at; break;
	case 'c': letter = 'c'; ++at; break;
	case 'l': letter = 'n'; ++at; break;
	default: break;
	}
	if (word[at] != '\0')
		return false;

	args::counted parsed;
	const args::count_spec how{.minus_is_data = false, .suffixes = blocks ? "b" : nullptr};
	if (!args::read_count({word + 1, digits + (blocks ? 1u : 0u)}, how, parsed)) {
		err = args::error{args::error_kind::invalid_number, letter};
		return true;
	}
	into.count.value = parsed.value;
	into.count.letter = letter;
	into.count.spelled = word[0] == '+' ? args::sigil::plus : args::sigil::none;
	return true;
}

constexpr auto kObsolete = args::spec<count_opts>(
	args::option{'n', args::field<&count_opts::count>, args::value("COUNT")},
	args::option{'c', args::field<&count_opts::count>, args::value("COUNT")})
	.leading_numeric<&obsolete_count>();

// A utility's argv, owned and MUTABLE, because that is what a utility is handed
// and because a `string_view` field points straight into it.
class words {
public:
	explicit words(std::initializer_list<const char*> from) {
		storage_.reserve(from.size());
		for (const char* w : from)
			storage_.emplace_back(w);
		argv_.reserve(from.size() + 1);
		for (std::string& w : storage_)
			argv_.push_back(w.data());
		argv_.push_back(nullptr);
	}

	char** argv() { return argv_.data(); }
	// Which argv slot `rest` landed on, which is what the POSIX cases assert.
	std::ptrdiff_t index_of(char** rest) const { return rest - argv_.data(); }

private:
	std::vector<std::string> storage_;
	std::vector<char*> argv_;
};

} // namespace

// ---------------------------------------------------------------------------
// The corpus's tripwire: last one wins, inside a cluster as well as across words
// ---------------------------------------------------------------------------

TEST(Args, TheLastOfLAndPWinsInAllFourOrderings) {
	// cd-p.tst:354 and :365, which the research note (S3.5) identifies as the one
	// place the corpus actually constrains this parser. A table-driven parse that
	// records only WHETHER a letter appeared cannot answer them; binding both
	// letters to one field answers them by construction.
	struct {
		std::initializer_list<const char*> argv;
		cd_mode expected;
	} const cases[] = {
		{{"cd", "-P", "-L", "-PL"}, cd_mode::logical},
		{{"cd", "-L", "-P", "-LP"}, cd_mode::physical},
		{{"cd", "-LP"}, cd_mode::physical},
		{{"cd", "-PL"}, cd_mode::logical},
	};
	for (const auto& c : cases) {
		words w{c.argv};
		const auto r = args::parse(kCd, w.argv());
		EXPECT_FALSE(r.err);
		EXPECT_EQ(r.opts.mode, c.expected);
	}
}

TEST(Args, AnUngroupedLetterIsUnaffectedByTheModeLetters) {
	words w{{"cd", "-Pe"}};
	const auto r = args::parse(kCd, w.argv());
	EXPECT_FALSE(r.err);
	EXPECT_EQ(r.opts.mode, cd_mode::physical);
	EXPECT_TRUE(r.opts.e);
}

TEST(Args, TheDefaultsAreTheStructsMemberInitializers) {
	words w({"cd"});
	const auto r = args::parse(kCd, w.argv());
	EXPECT_FALSE(r.err);
	EXPECT_EQ(r.opts.mode, cd_mode::logical);
	EXPECT_FALSE(r.opts.e);
	EXPECT_EQ(w.index_of(r.rest), 1);
	EXPECT_EQ(*r.rest, nullptr);
}

// ---------------------------------------------------------------------------
// POSIX XBD 12.2 - the note's 17-case suite, here against the STORES
// ---------------------------------------------------------------------------

TEST(Args, OptionsCluster) {
	words w{{"cd", "-LP", "/tmp"}};
	const auto r = args::parse(kCd, w.argv());
	EXPECT_FALSE(r.err);
	EXPECT_EQ(r.opts.mode, cd_mode::physical);
	EXPECT_EQ(w.index_of(r.rest), 2);
	EXPECT_STREQ(*r.rest, "/tmp");
}

TEST(Args, AnOptionArgumentMayBeAttachedOrSeparate) {
	words attached{{"read", "-o:", "v"}};
	const auto a = args::parse(kWide, attached.argv());
	EXPECT_FALSE(a.err);
	EXPECT_EQ(a.opts.name, ":");
	EXPECT_EQ(attached.index_of(a.rest), 2);

	words separate{{"read", "-o", ":", "v"}};
	const auto s = args::parse(kWide, separate.argv());
	EXPECT_FALSE(s.err);
	EXPECT_EQ(s.opts.name, ":");
	EXPECT_EQ(separate.index_of(s.rest), 3);
}

TEST(Args, AClusterMayEndInAnArgumentTakingOption) {
	words w{{"read", "-vo:", "v"}};
	const auto r = args::parse(kWide, w.argv());
	EXPECT_FALSE(r.err);
	EXPECT_EQ(r.opts.verbosity, 1);
	EXPECT_EQ(r.opts.name, ":");
	EXPECT_EQ(w.index_of(r.rest), 2);
}

TEST(Args, ADoubleDashEndsTheOptions) {
	words w{{"read", "--", "-x"}};
	const auto r = args::parse(kWide, w.argv());
	EXPECT_FALSE(r.err);
	EXPECT_FALSE(r.opts.xtrace);
	EXPECT_EQ(w.index_of(r.rest), 2);
	EXPECT_STREQ(*r.rest, "-x");
}

TEST(Args, ALoneDashIsAnOperand) {
	// cd's OLDPWD operand, and trap's reset action. Reading it as an empty option
	// group is the bug this case exists to catch.
	words w{{"cd", "-"}};
	const auto r = args::parse(kCd, w.argv());
	EXPECT_FALSE(r.err);
	EXPECT_EQ(w.index_of(r.rest), 1);
	EXPECT_STREQ(*r.rest, "-");
}

TEST(Args, ALoneDashEndsTheOptionsWhereTheCallerSaysSo) {
	// zsh's reading (#347): once, and `--` still ends them as before.
	words w{{"cd", "-P", "-", "-L"}};
	const auto r = args::parse(kCd, w.argv(), true);
	EXPECT_FALSE(r.err);
	EXPECT_EQ(r.opts.mode, cd_mode::physical);
	EXPECT_EQ(w.index_of(r.rest), 3);
	words twice{{"cd", "-", "-"}};
	EXPECT_EQ(twice.index_of(args::parse(kCd, twice.argv(), true).rest), 2);
	words after{{"cd", "--", "-"}};
	EXPECT_EQ(after.index_of(args::parse(kCd, after.argv(), true).rest), 2);
}

TEST(Args, OperandsFollowTheOptionsAndAreNotPermuted) {
	words w{{"cd", "-L", "a", "-P"}};
	const auto r = args::parse(kCd, w.argv());
	EXPECT_FALSE(r.err);
	// POSIX Guideline 9: the `-P` after an operand is an OPERAND, not an option,
	// so the mode is still the -L the first word asked for.
	EXPECT_EQ(r.opts.mode, cd_mode::logical);
	EXPECT_EQ(w.index_of(r.rest), 2);
}

// ---------------------------------------------------------------------------
// The setters
// ---------------------------------------------------------------------------

TEST(Args, AToggleWritesTrueForMinusAndFalseForPlus) {
	words minus_then_plus{{"set", "-x", "+x"}};
	EXPECT_FALSE(args::parse(kWide, minus_then_plus.argv()).opts.xtrace);

	words plus_then_minus{{"set", "+x", "-x"}};
	EXPECT_TRUE(args::parse(kWide, plus_then_minus.argv()).opts.xtrace);

	words clustered{{"set", "+xx"}};
	EXPECT_FALSE(args::parse(kWide, clustered.argv()).opts.xtrace);
}

TEST(Args, ThePlusSigilExistsOnlyForASpecThatHasAToggle) {
	// `set +z` is an illegal option because `set` reads `+` as a sigil, but
	// `cd +1` is a chdir into a directory named `+1` - which is dash's behaviour
	// and this tree's before the table replaced cd's loop. The distinction is per
	// SPEC, not per letter: a table with no toggle row never reads `+` at all.
	words unknown_toggle{{"set", "+z"}};
	EXPECT_EQ(args::parse(kWide, unknown_toggle.argv()).err,
	          (args::error{args::error_kind::unknown_option, 'z'}));

	words a_path{{"cd", "+1"}};
	const auto r = args::parse(kCd, a_path.argv());
	EXPECT_FALSE(r.err);
	EXPECT_EQ(a_path.index_of(r.rest), 1);
	EXPECT_STREQ(*r.rest, "+1");

	// And a letter cd DOES know is still an operand behind a `+`.
	words looks_like_an_option{{"cd", "+L"}};
	const auto p = args::parse(kCd, looks_like_an_option.argv());
	EXPECT_FALSE(p.err);
	EXPECT_STREQ(*p.rest, "+L");
	EXPECT_EQ(p.opts.mode, cd_mode::logical);
}

TEST(Args, ACounterCountsEveryAppearance) {
	words w{{"x", "-vvv", "-v"}};
	const auto r = args::parse(kWide, w.argv());
	EXPECT_FALSE(r.err);
	EXPECT_EQ(r.opts.verbosity, 4);
}

// ---------------------------------------------------------------------------
// The companion: one letter, two fields (#180)
// ---------------------------------------------------------------------------

namespace {

// `ls`'s shape, reduced to the part that needed the feature. `-n` is the long
// format AND numeric ids; `-C` is a different format AND clears the flag `-1`
// sets. Neither pair is derivable from the other, which is the whole argument.
enum class shape : std::uint8_t { undecided, one, columns, long_form };

struct twin_opts {
	shape how = shape::undecided;
	bool numeric = false;
	bool one_last = false;
};

constexpr auto kTwin = args::spec<twin_opts>(
	args::option{'C', args::field<&twin_opts::how>, shape::columns}
		.also(args::field<&twin_opts::one_last>, false),
	args::option{'l', args::field<&twin_opts::how>, shape::long_form}
		.also(args::field<&twin_opts::one_last>, false),
	args::option{'n', args::field<&twin_opts::how>, shape::long_form}
		.also(args::field<&twin_opts::numeric>),
	args::option{'1', args::field<&twin_opts::one_last>});

} // namespace

TEST(Args, ACompanionWritesASecondFieldFromTheSameLetter) {
	words w{{"x", "-n"}};
	const auto r = args::parse(kTwin, w.argv());
	EXPECT_FALSE(r.err);
	EXPECT_EQ(r.opts.how, shape::long_form);
	EXPECT_TRUE(r.opts.numeric) << "the companion is the second half of the letter";
	EXPECT_FALSE(r.opts.one_last);
}

TEST(Args, ACompanionMayWriteFalseAndTheTwoFieldsStayIndependent) {
	// `-n -C`: the format moves and the numeric ids stay, which is the case one
	// wider enum could not hold - it would have to forget the modifier to change
	// the format.
	words moved{{"x", "-n", "-C"}};
	const auto r = args::parse(kTwin, moved.argv());
	EXPECT_EQ(r.opts.how, shape::columns);
	EXPECT_TRUE(r.opts.numeric);

	// `-1 -C` and `-C -1`: the flag the companion clears is what makes `-1`'s
	// position mean something at all.
	words one_then_columns{{"x", "-1", "-C"}};
	EXPECT_FALSE(args::parse(kTwin, one_then_columns.argv()).opts.one_last);
	words columns_then_one{{"x", "-C", "-1"}};
	EXPECT_TRUE(args::parse(kTwin, columns_then_one.argv()).opts.one_last);
}

TEST(Args, ACompanionFiresInsideAClusterAndOnEveryAppearance) {
	words clustered{{"x", "-Cn"}};
	const auto r = args::parse(kTwin, clustered.argv());
	EXPECT_EQ(r.opts.how, shape::long_form);
	EXPECT_TRUE(r.opts.numeric);
	// The grammar does not know a companion exists: it is the row's store, so a
	// clustered letter and a separate word are the same thing here as everywhere.
	words separate{{"x", "-C", "-n"}};
	const auto s = args::parse(kTwin, separate.argv());
	EXPECT_EQ(s.opts.how, r.opts.how);
	EXPECT_EQ(s.opts.numeric, r.opts.numeric);
}

TEST(Args, AStoredViewPointsIntoArgvRatherThanCopyingIt) {
	words w{{"x", "-o", "errexit"}};
	const auto r = args::parse(kWide, w.argv());
	EXPECT_FALSE(r.err);
	EXPECT_EQ(r.opts.name, "errexit");
	// The whole zero-heap claim in one assertion: the field IS the caller's word.
	EXPECT_EQ(r.opts.name.data(), w.argv()[2]);
}

TEST(Args, AnIntegralOptionArgumentIsConvertedAndRangeChecked) {
	words plain{{"x", "-n", "42"}};
	EXPECT_EQ(args::parse(kWide, plain.argv()).opts.count, 42);

	words negative{{"x", "-n-7"}};
	EXPECT_EQ(args::parse(kWide, negative.argv()).opts.count, -7);

	words not_a_number{{"x", "-n", "4x"}};
	EXPECT_EQ(args::parse(kWide, not_a_number.argv()).err,
	          (args::error{args::error_kind::invalid_argument, 'n'}));

	// The range check is against the FIELD, not against the widest integer: 256
	// does not fit the uint8_t `-b` binds, and 255 does.
	words too_wide{{"x", "-b", "256"}};
	EXPECT_EQ(args::parse(kWide, too_wide.argv()).err,
	          (args::error{args::error_kind::invalid_argument, 'b'}));
	words fits{{"x", "-b", "255"}};
	EXPECT_EQ(args::parse(kWide, fits.argv()).opts.narrow, 255);
	words unsigned_negative{{"x", "-b", "-1"}};
	EXPECT_EQ(args::parse(kWide, unsigned_negative.argv()).err,
	          (args::error{args::error_kind::invalid_argument, 'b'}));
}

// ---------------------------------------------------------------------------
// A count, whose spelling is data (#177)
// ---------------------------------------------------------------------------

TEST(Args, ACountKeepsThePlusItWasSpelledWith) {
	// The whole reason `counted` exists. `tail -n 5` and `tail -n +5` read opposite
	// ends of the file, and substrate/numeric.h reads both as the number 5 -
	// correctly, because at every other numeric site in the shell they ARE the same
	// number. So the sigil has to come off the text before the digits do.
	words plain{{"tail", "-n", "5"}};
	EXPECT_EQ(args::parse(kCount, plain.argv()).opts.count,
	          (args::counted{5, args::sigil::none, 'n'}));

	words from_start{{"tail", "-n", "+5"}};
	EXPECT_EQ(args::parse(kCount, from_start.argv()).opts.count,
	          (args::counted{5, args::sigil::plus, 'n'}));

	// Guideline 7 again, and it is worth its own assertion here: the sigil lives in
	// the option-ARGUMENT, so an attached spelling must not read the `+` as part of
	// the option word.
	words attached{{"tail", "-n5"}};
	EXPECT_EQ(args::parse(kCount, attached.argv()).opts.count,
	          (args::counted{5, args::sigil::none, 'n'}));
	words attached_plus{{"tail", "-n+5"}};
	EXPECT_EQ(args::parse(kCount, attached_plus.argv()).opts.count,
	          (args::counted{5, args::sigil::plus, 'n'}));
}

TEST(Args, TheDefaultCountCarriesItsLetterAsWellAsItsNumber) {
	// `tail` with no options is `-n 10`, not ten of nothing: a count with no letter
	// would leave the utility to guess its own default unit in a second place.
	words w({"tail"});
	EXPECT_EQ(args::parse(kCount, w.argv()).opts.count,
	          (args::counted{10, args::sigil::none, 'n'}));
}

TEST(Args, TwoLettersSharingOneCountAreLastOneWinsForTheUnitToo) {
	// The `-L`/`-P` property, one level up: the second store overwrites the first,
	// so `tail -c 5 -n 2` is two lines and `tail -n 2 -c 5` is five bytes with no
	// mode variable and no group bookkeeping anywhere. GNU's head and tail answer
	// these two the same way.
	words lines_last{{"tail", "-c", "5", "-n", "2"}};
	EXPECT_EQ(args::parse(kCount, lines_last.argv()).opts.count,
	          (args::counted{2, args::sigil::none, 'n'}));

	words bytes_last{{"tail", "-n", "2", "-c", "5"}};
	EXPECT_EQ(args::parse(kCount, bytes_last.argv()).opts.count,
	          (args::counted{5, args::sigil::none, 'c'}));

	// And the sigil belongs to the winner rather than to the field's history.
	words plus_then_plain{{"tail", "-c", "+5", "-n", "2"}};
	EXPECT_EQ(args::parse(kCount, plus_then_plain.argv()).opts.count,
	          (args::counted{2, args::sigil::none, 'n'}));
}

TEST(Args, AMinusIsRefusedUnlessTheRowSaysItIsData) {
	// A count that quietly accepted a sign nothing reads would be a wrong answer
	// wearing a right one's clothes, so the default is still #177's refusal - and
	// `+-5` and `-+5` are refused whatever the row says, because the second sign is
	// neither a digit nor a suffix.
	for (const char* spelling : {"-5", "-0"}) {
		words w{{"tail", "-n", spelling}};
		EXPECT_EQ(args::parse(kCount, w.argv()).err,
		          (args::error{args::error_kind::invalid_number, 'n'}))
			<< spelling;
	}
	for (const char* spelling : {"+-5", "-+5"}) {
		words w{{"tail", "-n", spelling}};
		EXPECT_EQ(args::parse(kScaled, w.argv()).err,
		          (args::error{args::error_kind::invalid_number, 'n'}))
			<< spelling;
	}
}

TEST(Args, ACountKeepsTheMinusItWasSpelledWithWhereTheRowAdmitsOne) {
	// #178's data-minus. `head -n -5` is all but the last five lines and
	// `tail -n -5` is the last five: two utilities, one spelling, two meanings, so
	// the parse hands the sigil on rather than deciding.
	words w{{"head", "-n", "-5"}};
	EXPECT_EQ(args::parse(kScaled, w.argv()).opts.count,
	          (args::counted{5, args::sigil::minus, 'n'}));

	words attached{{"head", "-c-5"}};
	EXPECT_EQ(args::parse(kScaled, attached.argv()).opts.count,
	          (args::counted{5, args::sigil::minus, 'c'}));

	words zero{{"head", "-n", "-0"}};
	EXPECT_EQ(args::parse(kScaled, zero.argv()).opts.count,
	          (args::counted{0, args::sigil::minus, 'n'}));
}

TEST(Args, ACountRefusesWhatIsNotANumberAndWhatWillNotFit) {
	for (const char* spelling : {"abc", "", "+", "4x", "99999999999999999999"}) {
		words w{{"tail", "-c", spelling}};
		EXPECT_EQ(args::parse(kCount, w.argv()).err,
		          (args::error{args::error_kind::invalid_number, 'c'}))
			<< spelling;
	}
}

TEST(Args, ACountTakesTheMultiplierSuffixesCoreutilsTakes) {
	// `xnumtoumax(..., "bkKmMGTPEZYRQ0")`, letter for letter. The `0` in that set
	// is not a suffix: it says a SECOND one may follow, which is what makes `kB` a
	// thousand and `K` a kibibyte.
	struct {
		const char* spelling;
		long long value;
	} const cases[] = {
		{"1b", 512},          {"1k", 1024},          {"1K", 1024},
		{"1kB", 1000},        {"1KB", 1000},         {"1KiB", 1024},
		{"1m", 1024LL * 1024},{"1M", 1024LL * 1024}, {"1MB", 1000LL * 1000},
		{"1MiB", 1024LL * 1024}, {"1kiB", 1024},
		{"2G", 2LL * 1024 * 1024 * 1024},
		{"1T", 1024LL * 1024 * 1024 * 1024},
		{"1P", 1024LL * 1024 * 1024 * 1024 * 1024},
		{"1E", 1024LL * 1024 * 1024 * 1024 * 1024 * 1024},
		// A leading zero is a decimal zero, not an octal escape: coreutils reads
		// these through `xdectoumax`, which is base ten.
		{"007", 7},           {"0", 0},              {"010k", 10 * 1024},
	};
	for (const auto& c : cases) {
		words w{{"head", "-c", c.spelling}};
		const auto r = args::parse(kScaled, w.argv());
		EXPECT_FALSE(r.err) << c.spelling;
		EXPECT_EQ(r.opts.count.value, c.value) << c.spelling;
	}
}

TEST(Args, ASuffixThatOverflowsOrIsNotAdmittedIsAnInvalidNumber) {
	// `1Z` is 2^70 and `1Q` is 2^100, so overflow is what the last letters of the
	// alphabet DO on a 64-bit machine rather than an exotic input. `1w` and `1c`
	// are `xstrtoumax` suffixes that head and tail deliberately do not pass, and
	// `1bB` is not a spelling of anything - `b` has no base for a second suffix to
	// choose.
	for (const char* spelling : {"1Z", "1Y", "1R", "1Q", "9999E", "1w", "1c", "1bB", "1i", "1KI"}) {
		words w{{"head", "-c", spelling}};
		EXPECT_EQ(args::parse(kScaled, w.argv()).err,
		          (args::error{args::error_kind::invalid_number, 'c'}))
			<< spelling;
	}
}

TEST(Args, ACountWithNoSuffixSetTakesNoSuffix) {
	// The set is the ROW's, not the library's: a spec that asked for none gets
	// none, and `-n 1k` is then the trailing character it looks like.
	words w{{"tail", "-n", "1k"}};
	EXPECT_EQ(args::parse(kCount, w.argv()).err,
	          (args::error{args::error_kind::invalid_number, 'n'}));
}

// ---------------------------------------------------------------------------
// The obsolete leading-numeric operand (#178)
// ---------------------------------------------------------------------------

TEST(Args, AnObsoleteLeadingNumericWordIsConsumedBeforeTheGrammar) {
	// `tail -5` and `tail +5c`: one word carrying a sigil, digits and a unit, read
	// by the spec's own hook because `5` is not a letter any table can hold.
	words plain{{"tail", "-5"}};
	auto r = args::parse(kObsolete, plain.argv());
	EXPECT_FALSE(r.err);
	EXPECT_EQ(r.opts.count, (args::counted{5, args::sigil::none, 'n'}));
	EXPECT_EQ(plain.index_of(r.rest), 2) << "the operands begin after the consumed word";

	words from_start{{"tail", "+5c"}};
	r = args::parse(kObsolete, from_start.argv());
	EXPECT_FALSE(r.err);
	EXPECT_EQ(r.opts.count, (args::counted{5, args::sigil::plus, 'c'}));

	words lines{{"tail", "-5l", "f"}};
	r = args::parse(kObsolete, lines.argv());
	EXPECT_FALSE(r.err);
	EXPECT_EQ(r.opts.count, (args::counted{5, args::sigil::none, 'n'}));
	EXPECT_STREQ(*r.rest, "f");

	// `b` is 512-byte blocks, which reaches `read_count` as the suffix it already
	// is rather than as a multiplication of this hook's own.
	words blocks{{"tail", "-2b"}};
	r = args::parse(kObsolete, blocks.argv());
	EXPECT_FALSE(r.err);
	EXPECT_EQ(r.opts.count, (args::counted{1024, args::sigil::none, 'c'}));
}

TEST(Args, AnObsoleteWordThatDeclinesFallsThroughToTheOrdinaryGrammar) {
	// `-5f` is `tail -n 5 -f`, and `-f` is another ticket; the hook declines and
	// the word comes back as the illegal option it is. `-5x` is the same shape with
	// no meaning at all.
	for (const char* word : {"-5f", "-5x", "-5cc"}) {
		words w{{"tail", word}};
		EXPECT_EQ(args::parse(kObsolete, w.argv()).err,
		          (args::error{args::error_kind::unknown_option, '5'}))
			<< word;
	}
}

TEST(Args, TheObsoleteFormIsHonouredOnlyWithAtMostOneOperandAfterIt) {
	// coreutils' own gate, carried over: `tail -5 a b` is an illegal option there,
	// not a two-file tail, and a shell that quietly accepted it would be teaching a
	// script a spelling no other tail takes. `--` is the documented escape.
	words two{{"tail", "-5", "a", "b"}};
	EXPECT_EQ(args::parse(kObsolete, two.argv()).err,
	          (args::error{args::error_kind::unknown_option, '5'}));

	words option_after{{"tail", "-5", "-n", "2"}};
	EXPECT_EQ(args::parse(kObsolete, option_after.argv()).err,
	          (args::error{args::error_kind::unknown_option, '5'}));

	words separated{{"tail", "-5", "--", "a"}};
	auto r = args::parse(kObsolete, separated.argv());
	EXPECT_FALSE(r.err);
	EXPECT_EQ(r.opts.count.value, 5);
	EXPECT_STREQ(*r.rest, "a") << "the -- is still read by the ordinary grammar";

	// A lone `-` is an operand, so it does not count as an option word.
	words dash{{"tail", "-5", "-"}};
	EXPECT_FALSE(args::parse(kObsolete, dash.argv()).err);
}

TEST(Args, OnlyTheFIRSTWordCanBeAnObsoleteOne) {
	// `tail f -5` is a tail of two files, one of them named `-5`... except that the
	// grammar stops at the first operand, so `-5` is simply an operand. Either way
	// the hook must not see it.
	words w{{"tail", "f", "-5"}};
	const auto r = args::parse(kObsolete, w.argv());
	EXPECT_FALSE(r.err);
	EXPECT_EQ(r.opts.count, (args::counted{10, args::sigil::none, 'n'}));
	EXPECT_EQ(w.index_of(r.rest), 1);
}

TEST(Args, ASpecWithNoHookReadsALeadingNumericWordAsAnOperand) {
	// The gate is the parser's, so a spec that declares no hook is untouched by it:
	// `cd +1` is still a directory named `+1`.
	words w{{"cd", "+1"}};
	const auto r = args::parse(kCd, w.argv());
	EXPECT_FALSE(r.err);
	EXPECT_EQ(w.index_of(r.rest), 1);
}

TEST(Args, AnObsoleteWordWhoseDigitsDoNotFitIsAnInvalidNumber) {
	words w{{"tail", "-99999999999999999999"}};
	EXPECT_EQ(args::parse(kObsolete, w.argv()).err,
	          (args::error{args::error_kind::invalid_number, 'n'}));
}

// ---------------------------------------------------------------------------
// A second long name for one row (#178)
// ---------------------------------------------------------------------------

TEST(Args, ASecondLongNameWritesTheSameField) {
	// `head --quiet` and `head --silent` are one option with two spellings. The
	// header's static_asserts already prove the GRAMMAR accepts both; this is the
	// store.
	words quiet{{"head", "--quiet"}};
	EXPECT_EQ(args::parse(kScaled, quiet.argv()).opts.quiet, 1);

	words silent{{"head", "--silent"}};
	EXPECT_EQ(args::parse(kScaled, silent.argv()).opts.quiet, 1);

	words both{{"head", "--quiet", "--silent"}};
	EXPECT_EQ(args::parse(kScaled, both.argv()).opts.quiet, 2)
		<< "two spellings of one row are two occurrences of one option";
}

TEST(Args, ZeroIsACountAndSoIsPlusZero) {
	// `tail -n 0` is the last no lines and `tail -n +0` is the whole file, so the
	// two spellings of zero are not the same request and neither is an error.
	words zero{{"tail", "-n", "0"}};
	EXPECT_EQ(args::parse(kCount, zero.argv()).opts.count,
	          (args::counted{0, args::sigil::none, 'n'}));

	words plus_zero{{"tail", "-n", "+0"}};
	EXPECT_EQ(args::parse(kCount, plus_zero.argv()).opts.count,
	          (args::counted{0, args::sigil::plus, 'n'}));
}

// ---------------------------------------------------------------------------
// Long names - never for a POSIX builtin, always available to a ported one
// ---------------------------------------------------------------------------

TEST(Args, ALongNameMatchesBesideItsLetter) {
	words separate{{"x", "--number", "9"}};
	EXPECT_EQ(args::parse(kWide, separate.argv()).opts.count, 9);

	words attached{{"x", "--number=9"}};
	EXPECT_EQ(args::parse(kWide, attached.argv()).opts.count, 9);

	words no_argument{{"x", "--verbose", "--verbose"}};
	EXPECT_EQ(args::parse(kWide, no_argument.argv()).opts.verbosity, 2);
}

TEST(Args, AnUnknownLongNameHasNoLetterToReport) {
	words w{{"x", "--nosuch"}};
	const auto r = args::parse(kWide, w.argv());
	EXPECT_EQ(r.err, (args::error{args::error_kind::unknown_option, '\0'}));
}

TEST(Args, ASpecWithoutLongNamesTreatsThemAsUnknownOptions) {
	// cd declares letters only, so `cd --logical` must fail exactly as it does
	// today rather than quietly growing a GNU spelling.
	words w{{"cd", "--logical"}};
	EXPECT_EQ(args::parse(kCd, w.argv()).err.kind, args::error_kind::unknown_option);
}

TEST(Args, AValueOnALongNameThatTakesNoneIsRejected) {
	words w{{"x", "--verbose=3"}};
	EXPECT_EQ(args::parse(kWide, w.argv()).err,
	          (args::error{args::error_kind::invalid_argument, 'v'}));
}

// ---------------------------------------------------------------------------
// A row with no letter, WORDs, a sink, and a second companion (#219)
// ---------------------------------------------------------------------------

namespace {

// `ls`'s #219 shape, reduced to the four things the library grew for it. The
// enum values are deliberately NOT all distinct across the word set: `verbose`
// and `long` name one format, which is what makes the ambiguity rule about
// values rather than about counts.
enum class form : std::uint8_t { undecided, one, columns, long_form, commas };

struct long_opts {
	form shape = form::undecided;
	bool one_last = false;
	bool literal = false;
	char eol = '\n';
	args::view_sink patterns{};
};

constexpr std::array<args::word_choice, 5> kFormWords{{
	args::word("verbose", form::long_form),
	args::word("long", form::long_form),
	args::word("commas", form::commas),
	args::word("columns", form::columns),
	args::word("single-column", form::one),
}};

constexpr auto kLong = args::spec<long_opts>(
	args::option{'C', args::field<&long_opts::shape>, form::columns}
		.also(args::field<&long_opts::one_last>, false),
	args::option{'1', args::field<&long_opts::one_last>},
	args::option{'I', "ignore", args::field<&long_opts::patterns>, args::value("PATTERN")},
	args::option{'\0', "format", args::field<&long_opts::shape>, args::from_words(kFormWords)}
		.also(args::field<&long_opts::one_last>, false),
	// The three-fact row the second companion exists for.
	args::option{'\0', "zero", args::field<&long_opts::eol>, '\0'}
		.also(args::field<&long_opts::one_last>, true)
		.also(args::field<&long_opts::literal>, true));

// The sink the `-I` row writes through, and the vector it fills.
struct collector {
	std::vector<std::string_view> seen;

	static void push(void* context, std::string_view text) {
		static_cast<collector*>(context)->seen.push_back(text);
	}

	[[nodiscard]] args::view_sink sink() { return {&push, this}; }
};

} // namespace

TEST(Args, ALongOnlyRowIsReachedByItsNameAndNotByAnyLetter) {
	words w{{"ls", "--format=commas"}};
	long_opts opts;
	EXPECT_FALSE(args::parse_into(kLong, w.argv(), opts).err);
	EXPECT_EQ(opts.shape, form::commas);

	// There is no letter to cluster, so nothing can reach the row by accident.
	words letters{{"ls", "-C1"}};
	long_opts clustered;
	EXPECT_FALSE(args::parse_into(kLong, letters.argv(), clustered).err);
	EXPECT_EQ(clustered.shape, form::columns);
}

TEST(Args, AWordArgumentMatchesExactlyOrByAnUnambiguousPrefix) {
	const auto shape_of = [](const char* word) {
		std::string spelled = "--format=";
		spelled += word;
		words w{{"ls", spelled.c_str()}};
		long_opts opts;
		const args::scan_result r = args::parse_into(kLong, w.argv(), opts);
		return std::pair{r.err.kind, opts.shape};
	};

	// Exact.
	EXPECT_EQ(shape_of("commas").second, form::commas);
	// A unique prefix. `comm` is `commas` because `columns` diverges at `o`.
	EXPECT_EQ(shape_of("comm").second, form::commas);
	EXPECT_EQ(shape_of("col").second, form::columns);
	// A prefix of TWO words that name ONE value is not ambiguous - argmatch
	// compares the values, and `verbose` and `long` are the same format.
	EXPECT_EQ(shape_of("l").second, form::long_form);
	// A prefix of two words naming two values IS. `co` is `commas` or `columns`.
	EXPECT_EQ(shape_of("co").first, args::error_kind::invalid_argument);
	// And a word nothing begins with is simply not one of them.
	EXPECT_EQ(shape_of("bogus").first, args::error_kind::invalid_argument);
	// An empty word is every prefix at once, so it is ambiguous rather than a
	// silent default.
	EXPECT_EQ(shape_of("").first, args::error_kind::invalid_argument);
}

TEST(Args, AWordArgumentIsALastOneWinsStoreLikeAnyOther) {
	// The row is a store into the same field the letters write, so the whole
	// group stays last-one-wins across the short and long spellings.
	words w{{"ls", "-C", "--format=long", "--format=single-column"}};
	long_opts opts;
	EXPECT_FALSE(args::parse_into(kLong, w.argv(), opts).err);
	EXPECT_EQ(opts.shape, form::one);

	// A separate word is the same as an attached one, as for every other
	// argument-taking row.
	words separate{{"ls", "--format", "commas"}};
	long_opts split;
	EXPECT_FALSE(args::parse_into(kLong, separate.argv(), split).err);
	EXPECT_EQ(split.shape, form::commas);
}

TEST(Args, AnOptionalWordRowStoresTheBareValueOrTheGivenWord) {
	// #224's `--color[=WHEN]`: getopt_long's optional_argument. The argument
	// arrives only attached with `=`; a bare spelling writes the value the row
	// baked and NEVER consumes the next word - the header's static_assert holds
	// the grammar half, this holds the stores.
	static constexpr auto kOptional = args::spec<long_opts>(
		args::option{'\0', "format", args::field<&long_opts::shape>,
	                 args::from_words(kFormWords), form::long_form});

	words bare{{"ls", "--format"}};
	long_opts opts;
	EXPECT_FALSE(args::parse_into(kOptional, bare.argv(), opts).err);
	EXPECT_EQ(opts.shape, form::long_form);

	words given{{"ls", "--format=commas"}};
	long_opts worded;
	EXPECT_FALSE(args::parse_into(kOptional, given.argv(), worded).err);
	EXPECT_EQ(worded.shape, form::commas);

	// The next word is an OPERAND, even when it spells a valid word.
	words trailing{{"ls", "--format", "commas"}};
	long_opts kept;
	const args::scan_result r = args::parse_into(kOptional, trailing.argv(), kept);
	EXPECT_FALSE(r.err);
	EXPECT_EQ(kept.shape, form::long_form);
	ASSERT_NE(r.rest, nullptr);
	EXPECT_STREQ(*r.rest, "commas");

	// An attached word still goes through argmatch, refusals included.
	words bogus{{"ls", "--format=bogus"}};
	long_opts refused;
	EXPECT_EQ(args::parse_into(kOptional, bogus.argv(), refused).err.kind,
	          args::error_kind::invalid_argument);
}

TEST(Args, ASinkTakesEveryOccurrenceRatherThanTheLastOne) {
	collector into;
	long_opts opts;
	opts.patterns = into.sink();
	// All three spellings of an option-argument, so the sink is fed by the
	// grammar and not by one path through it.
	words w{{"ls", "-I", "*.o", "-I*.a", "--ignore=*~"}};
	EXPECT_FALSE(args::parse_into(kLong, w.argv(), opts).err);
	ASSERT_EQ(into.seen.size(), 3u);
	EXPECT_EQ(into.seen[0], "*.o");
	EXPECT_EQ(into.seen[1], "*.a");
	EXPECT_EQ(into.seen[2], "*~");
	// VIEWS INTO argv, not copies: the sink is handed the caller's own bytes.
	EXPECT_EQ(into.seen[0].data(), w.argv()[2]);
}

TEST(Args, ARowWhoseSinkWasNeverWiredUpDropsTheWordRatherThanCrashing) {
	words w{{"ls", "--ignore=*~"}};
	long_opts opts;  // `patterns` left as it is declared: no push, no context
	EXPECT_FALSE(args::parse_into(kLong, w.argv(), opts).err);
}

TEST(Args, ARowMayWriteTwoCompanionsAndEachStaysItsOwnFact) {
	words w{{"ls", "--zero"}};
	long_opts opts;
	EXPECT_FALSE(args::parse_into(kLong, w.argv(), opts).err);
	EXPECT_EQ(opts.eol, '\0');
	EXPECT_TRUE(opts.one_last) << "the first companion";
	EXPECT_TRUE(opts.literal) << "the second companion";

	// A later option takes back the fact it owns and leaves the other two. This
	// is the case one wider field could not hold, and the reason for the second
	// companion: `--zero -C` is NUL-terminated columns.
	words then_columns{{"ls", "--zero", "-C"}};
	long_opts moved;
	EXPECT_FALSE(args::parse_into(kLong, then_columns.argv(), moved).err);
	EXPECT_EQ(moved.eol, '\0');
	EXPECT_FALSE(moved.one_last);
	EXPECT_TRUE(moved.literal);
}

TEST(Args, ALongOnlyRowReportsThroughItsNameBecauseItHasNoLetter) {
	words bad{{"ls", "--format=bogus"}};
	long_opts opts;
	const args::scan_result r = args::parse_into(kLong, bad.argv(), opts);
	EXPECT_EQ(r.err.kind, args::error_kind::invalid_argument);
	EXPECT_EQ(r.err.letter, '\0');
	ASSERT_NE(r.err.name, nullptr);
	EXPECT_STREQ(r.err.name, "format");

	words missing{{"ls", "--format"}};
	const args::scan_result m = args::parse_into(kLong, missing.argv(), opts);
	EXPECT_EQ(m.err.kind, args::error_kind::missing_argument);
	EXPECT_STREQ(m.err.name, "format");

	// A row that HAS a letter still reports the letter and names nothing, which
	// is what keeps every existing diagnostic byte-identical.
	words letter{{"ls", "-I"}};
	const args::scan_result l = args::parse_into(kLong, letter.argv(), opts);
	EXPECT_EQ(l.err, (args::error{args::error_kind::missing_argument, 'I'}));
	EXPECT_EQ(l.err.name, nullptr);
}

TEST(Args, UsageSpellsALongOnlyRowByItsName) {
	std::string text;
	const args::sink out{[](void* context, std::string_view piece) {
		                     static_cast<std::string*>(context)->append(piece);
	                     },
	                     &text};
	args::write_usage(out, "ls", kLong);

	EXPECT_NE(text.find("[--zero]"), std::string::npos) << text;
	EXPECT_NE(text.find("[--format WORD]"), std::string::npos) << text;
	// And never a `-` with nothing after it.
	EXPECT_EQ(text.find("[-]"), std::string::npos) << text;
	EXPECT_EQ(text.find("  - "), std::string::npos) << text;
}

namespace {
struct hidden_opts {
	bool plain = false;
	bool secret = false;
};
// coreutils' own shape (#217): `tail ---disable-inotify` is a long name that
// itself begins with a dash, and it is not in `--help`.
constexpr auto kHidden = args::spec<hidden_opts>(
	args::option{'p', "plain", args::field<&hidden_opts::plain>}.help("listed"),
	args::option{'\0', "-disable-inotify", args::field<&hidden_opts::secret>}.hidden());
} // namespace

TEST(Args, AHiddenRowIsParsedButNeverListed) {
	words w{{"tail", "---disable-inotify", "-p", "f"}};
	const auto r = args::parse(kHidden, w.argv());
	ASSERT_FALSE(r.err);
	EXPECT_TRUE(r.opts.secret) << "three dashes are `--` and a name that starts with one";
	EXPECT_TRUE(r.opts.plain);

	std::string text;
	const args::sink out{[](void* context, std::string_view piece) {
		                     static_cast<std::string*>(context)->append(piece);
	                     },
	                     &text};
	args::write_usage(out, "tail", kHidden);
	EXPECT_EQ(text.find("inotify"), std::string::npos) << text;
	EXPECT_NE(text.find("--plain"), std::string::npos) << text;
}

// ---------------------------------------------------------------------------
// The error kinds
// ---------------------------------------------------------------------------

TEST(Args, AnUnknownOptionNamesItsLetterAndNullsTheOperandTail) {
	words w{{"cd", "-Z"}};
	const auto r = args::parse(kCd, w.argv());
	EXPECT_EQ(r.err, (args::error{args::error_kind::unknown_option, 'Z'}));
	// Null rather than a valid tail, so an unchecked result cannot be iterated.
	EXPECT_EQ(r.rest, nullptr);
	EXPECT_FALSE(static_cast<bool>(r));
}

TEST(Args, TheUnknownLetterInsideAClusterIsTheOneReported) {
	words w{{"cd", "-LZP"}};
	EXPECT_EQ(args::parse(kCd, w.argv()).err,
	          (args::error{args::error_kind::unknown_option, 'Z'}));
}

TEST(Args, AMissingOptionArgumentIsItsOwnErrorKind) {
	words bare{{"x", "-o"}};
	EXPECT_EQ(args::parse(kWide, bare.argv()).err,
	          (args::error{args::error_kind::missing_argument, 'o'}));

	words at_the_end_of_a_cluster{{"x", "-vo"}};
	EXPECT_EQ(args::parse(kWide, at_the_end_of_a_cluster.argv()).err,
	          (args::error{args::error_kind::missing_argument, 'o'}));
}

TEST(Args, AnEmptyOptionArgumentIsAcceptedRatherThanMissing) {
	// `-o ''` is a real, empty value; only a MISSING word is an error.
	words w{{"x", "-o", ""}};
	const auto r = args::parse(kWide, w.argv());
	EXPECT_FALSE(r.err);
	EXPECT_TRUE(r.opts.name.empty());
}

// ---------------------------------------------------------------------------
// The usage writer
// ---------------------------------------------------------------------------

TEST(Args, UsageIsAssembledFromTheSameTableTheParseReads) {
	std::string text;
	const args::sink out{[](void* context, std::string_view piece) {
		                     static_cast<std::string*>(context)->append(piece);
	                     },
	                     &text};
	args::write_usage(out, "cd", kCd);

	EXPECT_NE(text.find("usage: cd [-L] [-P] [-e] [operand...]"), std::string::npos) << text;
	EXPECT_NE(text.find("resolve .. logically"), std::string::npos) << text;
	EXPECT_NE(text.find("fail if PWD cannot be determined"), std::string::npos) << text;
}

TEST(Args, UsagePrintsTheArgumentPlaceholderAndTheLongName) {
	std::string text;
	const args::sink out{[](void* context, std::string_view piece) {
		                     static_cast<std::string*>(context)->append(piece);
	                     },
	                     &text};
	args::write_usage(out, "x", kWide);

	EXPECT_NE(text.find("[-o NAME]"), std::string::npos) << text;
	EXPECT_NE(text.find("[-n N]"), std::string::npos) << text;
	EXPECT_NE(text.find("--number N"), std::string::npos) << text;
}

// ---------------------------------------------------------------------------
// The invariant the whole design exists for
// ---------------------------------------------------------------------------

#ifdef LESH_COUNTS_REAL_MALLOCS

namespace {

std::atomic<size_t> g_mallocs{0};
std::atomic<bool> g_counting{false};

void note_malloc(const volatile void*, size_t) noexcept {
	if (g_counting.load(std::memory_order_relaxed))
		g_mallocs.fetch_add(1, std::memory_order_relaxed);
}
void note_free(const volatile void*) noexcept {}

// ONE INSTALL FOR THE WHOLE FILE. ASan keeps a fixed-size array of malloc hooks
// - five, in compiler-rt - and the installer APPENDS rather than replacing, so
// a per-call-site install silently stops counting once the array fills. #129
// paid for that lesson in allocation_tests.cpp; this file follows the same rule.
const bool g_hooks_installed =
	__sanitizer_install_malloc_and_free_hooks(note_malloc, note_free) != 0;

template <typename Work>
size_t mallocs_during(Work&& work) {
	EXPECT_TRUE(g_hooks_installed) << "the sanitizer allocator hook is what this measures with";
	g_mallocs.store(0, std::memory_order_relaxed);
	g_counting.store(true, std::memory_order_relaxed);
	work();
	g_counting.store(false, std::memory_order_relaxed);
	return g_mallocs.load(std::memory_order_relaxed);
}

} // namespace

TEST(Args, TheMallocCounterCountsAMallocWhenThereIsOne) {
	// The positive control, and it is not optional: the assertion below is a
	// ZERO, and a broken instrument reports zero for everything. No gtest macro
	// inside the window - an assertion that allocated would be measuring itself.
	size_t observed = 0;
	const size_t counted = mallocs_during([&observed] {
		const std::string big(4096, 'x');
		observed = big.size();
	});
	EXPECT_EQ(observed, 4096u);
	EXPECT_GT(counted, 0u);
}

TEST(Args, TenThousandParsesAllocateNothing) {
	// The number the whole design is for. Every off-the-shelf option library the
	// research note measured fails here, because all of them copy argv into a
	// vector<string> before they look at it.
	words w{{"set", "-vvx", "-o", "pipefail", "-n", "12", "--", "a", "b"}};
	char** const argv = w.argv();

	int verbosity = 0;
	const size_t counted = mallocs_during([argv, &verbosity] {
		for (int i = 0; i < 10'000; ++i) {
			const auto r = args::parse(kWide, argv);
			// Read the result, so nothing above can be optimised away.
			verbosity += r.opts.verbosity + (r.rest != nullptr ? 1 : 0);
		}
	});
	EXPECT_EQ(counted, 0u) << "the parse fell back to the heap";
	EXPECT_EQ(verbosity, 30'000);
}

// `set`'s table, transcribed - the same eleven toggles bound to bool fields and
// the same `-o NAME` with both sigils. The real one binds shell_state::options
// and is file-local to builtins.cpp; what is measured here is the SHAPE that
// costs: twelve rows, a store_view among them, driven one word at a time.
struct set_shape {
	bool a = false, b = false, c = false, e = false, f = false, h = false;
	bool m = false, n = false, u = false, v = false, x = false;
	std::string_view name{};
};

constexpr auto kSetShape = lesh::args::spec<set_shape>(
	lesh::args::option{'a', lesh::args::field<&set_shape::a>, lesh::args::toggle},
	lesh::args::option{'b', lesh::args::field<&set_shape::b>, lesh::args::toggle},
	lesh::args::option{'C', lesh::args::field<&set_shape::c>, lesh::args::toggle},
	lesh::args::option{'e', lesh::args::field<&set_shape::e>, lesh::args::toggle},
	lesh::args::option{'f', lesh::args::field<&set_shape::f>, lesh::args::toggle},
	lesh::args::option{'h', lesh::args::field<&set_shape::h>, lesh::args::toggle},
	lesh::args::option{'m', lesh::args::field<&set_shape::m>, lesh::args::toggle},
	lesh::args::option{'n', lesh::args::field<&set_shape::n>, lesh::args::toggle},
	lesh::args::option{'u', lesh::args::field<&set_shape::u>, lesh::args::toggle},
	lesh::args::option{'v', lesh::args::field<&set_shape::v>, lesh::args::toggle},
	lesh::args::option{'x', lesh::args::field<&set_shape::x>, lesh::args::toggle},
	lesh::args::option{'o', lesh::args::field<&set_shape::name>,
	                   lesh::args::value("NAME")}.plus_sigil());

TEST(Args, TenThousandSetStyleWordAtATimeScansAllocateNothing) {
	// `set -o allexport +o noglob -x -- a b`, stepped the way builtin_set steps it:
	// one option word at a time, so each `-o` is applied as it arrives. The driver
	// widens its window to two words for the separate-form name and re-parses the
	// first word inside it, which is the one place this design does extra WORK -
	// the point of the measurement is that it is not extra MEMORY.
	words w{{"set", "-o", "allexport", "+o", "noglob", "-x", "--", "a", "b"}};
	char** const argv = w.argv();

	int names = 0;
	const size_t counted = mallocs_during([argv, &names] {
		for (int i = 0; i < 10'000; ++i) {
			set_shape o;
			char** cur = argv;
			for (;;) {
				o.name = {};
				const lesh::runtime::option_word step =
					lesh::runtime::next_option_word(kSetShape, cur, o);
				if (step.err)
					break;
				if (o.name.data() != nullptr)
					names += static_cast<int>(o.name.size());
				cur += step.consumed;
				if (step.done)
					break;
			}
		}
	});
	EXPECT_EQ(counted, 0u) << "the word-at-a-time scan fell back to the heap";
	// allexport (9) + noglob (6), ten thousand times: both names arrived, and the
	// second did not overwrite the first unseen.
	EXPECT_EQ(names, 150'000);
}

TEST(Args, TenThousandCommandLineParsesAllocateNothing) {
	// THE PRODUCTION TABLE, fourteen rows: the eleven shell-option toggles, `-c`,
	// `-i`, `-s` and `-o NAME` with both sigils - stepped twice per word, because
	// `-i` is a tri-state that needs two seeds. If anything in the new machinery
	// reached the heap, the shell would touch it before it ran a single command.
	words w{{"sh", "-eux", "-o", "allexport", "+o", "noglob", "+i", "-c", "echo hi",
	         "name", "arg"}};
	char** const argv = w.argv();

	int reached = 0;
	const size_t counted = mallocs_during([argv, &reached] {
		for (int i = 0; i < 10'000; ++i) {
			const lesh::runtime::invocation inv = lesh::runtime::parse_invocation(11, argv);
			reached += (inv.error == nullptr) + (inv.command_string != nullptr);
		}
	});
	EXPECT_EQ(counted, 0u) << "parsing the shell's own command line fell back to the heap";
	EXPECT_EQ(reached, 20'000);

	// And it parsed what it was given, so the loop above measured a real parse.
	const lesh::runtime::invocation inv = lesh::runtime::parse_invocation(11, argv);
	EXPECT_STREQ(inv.command_string, "echo hi");
	EXPECT_TRUE(inv.options.all_export) << "the FIRST -o survived the second";
	EXPECT_FALSE(inv.options.no_glob) << "and +o cleared rather than set";
	ASSERT_TRUE(inv.interactive.has_value());
	EXPECT_FALSE(*inv.interactive) << "+i is a written false, not an absent one";
}

TEST(Args, TheUsageWriterIsHeapFreeToo) {
	// The sink is what owns memory, if anything does; writing into a fixed buffer
	// shows that the writer itself asks for none.
	struct fixed {
		char bytes[512]{};
		size_t used = 0;
	} buffer;
	const args::sink out{[](void* context, std::string_view piece) {
		                     auto* b = static_cast<fixed*>(context);
		                     for (char c : piece)
			                     if (b->used < sizeof(b->bytes))
				                     b->bytes[b->used++] = c;
	                     },
	                     &buffer};

	const size_t counted = mallocs_during([&out] { args::write_usage(out, "cd", kCd); });
	EXPECT_EQ(counted, 0u);
	EXPECT_GT(buffer.used, 0u);
}

#endif // LESH_COUNTS_REAL_MALLOCS
