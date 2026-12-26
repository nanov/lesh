#include "runtime/arithmetic.h"

#include <gtest/gtest.h>

#include <map>
#include <set>
#include <string>

using namespace lesh::runtime;

namespace {

class FakeVars final : public arithmetic_variables {
public:
	std::map<std::string, int64_t> values;
	// Names that refuse a write, standing in for a readonly variable.
	std::set<std::string> refusing;
	uint8_t mode = arith_octal_zeroes | arith_c_precedences;
	arith_modes arithmetic_mode() const noexcept override { return mode; }
	int64_t get(std::string_view name) const override {
		const auto it = values.find(std::string(name));
		return it == values.end() ? 0 : it->second;
	}
	bool set(std::string_view name, int64_t value) override {
		if (refusing.count(std::string(name)) != 0)
			return false;
		values[std::string(name)] = value;
		return true;
	}
	bool defined(std::string_view name) const override {
		return values.find(std::string(name)) != values.end();
	}
	[[nodiscard]] bool assigned(std::string_view name) const {
		return values.find(std::string(name)) != values.end();
	}
};

class ArithmeticTest : public ::testing::Test {
protected:
	FakeVars vars;
	int64_t eval(std::string_view e) {
		const auto r = evaluate(e, vars);
		EXPECT_TRUE(r.ok) << e << ": " << (r.error ? r.error : "");
		return r.value;
	}
	bool fails(std::string_view e) { return !evaluate(e, vars).ok; }
};

} // namespace

TEST_F(ArithmeticTest, Literals) {
	EXPECT_EQ(eval("0"), 0);
	EXPECT_EQ(eval("42"), 42);
	EXPECT_EQ(eval("  7  "), 7) << "blanks are insignificant";
}

TEST_F(ArithmeticTest, BasesFollowC) {
	EXPECT_EQ(eval("0x1f"), 31);
	EXPECT_EQ(eval("0X1F"), 31);
	EXPECT_EQ(eval("010"), 8) << "a leading zero is octal";
	EXPECT_EQ(eval("10"), 10);
}

// Without cprecedences, zsh's default, zsh's table (#340): the shifts and
// the bitwise operators bind tighter than `**`, `**` tighter than `*`.
TEST_F(ArithmeticTest, ZshPrecedenceWithoutCPrecedences) {
	EXPECT_EQ(eval("1 << 2 + 1"), 8) << "C's table by default";
	vars.mode = arith_octal_zeroes;
	EXPECT_EQ(eval("1 << 2 + 1"), 5);
	EXPECT_EQ(eval("1 & 2 == 2"), 0);
	EXPECT_EQ(eval("7 - 1 | 8 / 2"), 3);
	EXPECT_EQ(eval("2 ** 3 | 1"), 8);
	EXPECT_EQ(eval("2 * 3 ** 2"), 18);
	EXPECT_EQ(eval("2 ** 3 ** 2"), 512) << "still right associative";
	EXPECT_EQ(eval("-2 ** 2"), 4) << "unary binds tighter";
	EXPECT_EQ(eval("1 || 0 && 0"), 1);
}

// Without octalzeroes, zsh's default, a leading zero is decimal (#339).
TEST_F(ArithmeticTest, LeadingZeroIsDecimalWithoutOctalZeroes) {
	vars.mode = arith_c_precedences;
	EXPECT_EQ(eval("010"), 10);
	EXPECT_EQ(eval("-010 + 08"), -2);
	EXPECT_EQ(eval("0x10"), 16) << "hex is unaffected";
	EXPECT_EQ(eval("0"), 0);
}

TEST_F(ArithmeticTest, PrecedenceIsCs) {
	EXPECT_EQ(eval("2 + 3 * 4"), 14) << "multiplication binds tighter";
	EXPECT_EQ(eval("(2 + 3) * 4"), 20);
	EXPECT_EQ(eval("2 * 3 + 4"), 10);
	EXPECT_EQ(eval("1 + 2 < 4"), 1) << "additive binds tighter than relational";
	EXPECT_EQ(eval("1 | 2 & 3"), 3) << "& binds tighter than |";
}

TEST_F(ArithmeticTest, LeftAssociativity) {
	EXPECT_EQ(eval("10 - 3 - 2"), 5) << "(10-3)-2, not 10-(3-2)";
	EXPECT_EQ(eval("100 / 5 / 2"), 10);
}

TEST_F(ArithmeticTest, UnaryOperators) {
	EXPECT_EQ(eval("-5"), -5);
	EXPECT_EQ(eval("+5"), 5);
	EXPECT_EQ(eval("!0"), 1);
	EXPECT_EQ(eval("!5"), 0);
	EXPECT_EQ(eval("~0"), -1);
	EXPECT_EQ(eval("- -5"), 5);
}

TEST_F(ArithmeticTest, ComparisonYieldsOneOrZero) {
	EXPECT_EQ(eval("1 < 2"), 1);
	EXPECT_EQ(eval("2 < 1"), 0);
	EXPECT_EQ(eval("2 <= 2"), 1);
	EXPECT_EQ(eval("1 == 1"), 1);
	EXPECT_EQ(eval("1 != 1"), 0);
}

TEST_F(ArithmeticTest, LogicalOperators) {
	EXPECT_EQ(eval("1 && 1"), 1);
	EXPECT_EQ(eval("1 && 0"), 0);
	EXPECT_EQ(eval("0 || 1"), 1);
	EXPECT_EQ(eval("0 || 0"), 0);
	EXPECT_EQ(eval("5 && 3"), 1) << "the result is 1, not the operand";
}

TEST_F(ArithmeticTest, BitwiseAndShifts) {
	EXPECT_EQ(eval("7 & 3"), 3);
	EXPECT_EQ(eval("4 | 1"), 5);
	EXPECT_EQ(eval("5 ^ 3"), 6);
	EXPECT_EQ(eval("1 << 4"), 16);
	EXPECT_EQ(eval("16 >> 2"), 4);
}

TEST_F(ArithmeticTest, Conditional) {
	EXPECT_EQ(eval("1 ? 42 : 7"), 42);
	EXPECT_EQ(eval("0 ? 42 : 7"), 7);
	EXPECT_EQ(eval("1 ? 2 : 3 ? 4 : 5"), 2) << "nests to the right";
}

TEST_F(ArithmeticTest, VariablesAreReadWithoutADollar) {
	vars.values["i"] = 5;
	EXPECT_EQ(eval("i"), 5);
	EXPECT_EQ(eval("i + 1"), 6);
	EXPECT_EQ(eval("i * i"), 25);
}

TEST_F(ArithmeticTest, UnsetVariableIsZeroNotAnError) {
	// What makes `i=$((i+1))` work without initialising i.
	EXPECT_EQ(eval("nothing"), 0);
	EXPECT_EQ(eval("nothing + 1"), 1);
}

TEST_F(ArithmeticTest, AssignmentWritesBack) {
	EXPECT_EQ(eval("x = 7"), 7);
	EXPECT_EQ(vars.values["x"], 7);
}

TEST_F(ArithmeticTest, CompoundAssignment) {
	vars.values["i"] = 5;
	EXPECT_EQ(eval("i += 3"), 8);
	EXPECT_EQ(vars.values["i"], 8);
	EXPECT_EQ(eval("i *= 2"), 16);
	EXPECT_EQ(vars.values["i"], 16);
	EXPECT_EQ(eval("i <<= 1"), 32);
}

// #273: an assignment whose own value failed to compute stored it anyway, so
// `x=5; $((x/=0))` left x at 0. bash and zsh leave x at 5; dash exits.
TEST_F(ArithmeticTest, AFailedAssignmentStoresNothing) {
	vars.values["x"] = 5;
	EXPECT_TRUE(fails("x /= 0"));
	EXPECT_EQ(vars.values["x"], 5);
	EXPECT_TRUE(fails("x %= 0"));
	EXPECT_TRUE(fails("x = x / 0"));
	EXPECT_EQ(vars.values["x"], 5);
	// An assignment that COMPLETED before a later failure stays, as in bash and
	// zsh: `y=3, 1/0` leaves y at 3.
	EXPECT_TRUE(fails("y = 3, 1 / 0"));
	EXPECT_EQ(vars.values["y"], 3);
}

// #273, zsh parity (bash agrees): `++`, `--` both ways, and `**`.
TEST_F(ArithmeticTest, IncrementAndDecrement) {
	vars.values["i"] = 1;
	EXPECT_EQ(eval("++i"), 2);
	EXPECT_EQ(vars.values["i"], 2);
	EXPECT_EQ(eval("i++"), 2) << "postfix answers the old value";
	EXPECT_EQ(vars.values["i"], 3);
	EXPECT_EQ(eval("i--"), 3);
	EXPECT_EQ(eval("--i"), 1);
	EXPECT_EQ(eval("i ++"), 1) << "blanks between are allowed, as in bash and zsh";
	EXPECT_EQ(eval("++ i"), 3);
	EXPECT_EQ(eval("i++ + ++i"), 8) << "3, then i is 4, then 5";
	EXPECT_EQ(vars.values["i"], 5);
	EXPECT_EQ(eval("i+++1"), 6) << "i++ + 1";
	EXPECT_EQ(eval("-++i"), -7);
	EXPECT_EQ(eval("u++"), 0) << "unset counts from zero";
	EXPECT_EQ(vars.values["u"], 1);
	// Not before a name, it is two unary operators, as in bash and dash.
	EXPECT_EQ(eval("--5"), 5);
	EXPECT_EQ(eval("- -5"), 5);
	EXPECT_TRUE(fails("++"));
	EXPECT_TRUE(fails("i--1")) << "bash and zsh: an operand after the postfix";
	// The decrement before the error stands, as in bash (zsh parses first).
	EXPECT_EQ(vars.values["i"], 6);
	// A skipped operand increments nothing.
	EXPECT_EQ(eval("0 && i++"), 0);
	EXPECT_EQ(vars.values["i"], 6);
	vars.refusing.insert("r");
	EXPECT_TRUE(fails("r++"));
}

TEST_F(ArithmeticTest, Exponentiation) {
	EXPECT_EQ(eval("2 ** 10"), 1024);
	EXPECT_EQ(eval("2 ** 3 ** 2"), 512) << "right associative";
	EXPECT_EQ(eval("2 * 3 ** 2"), 18) << "tighter than *";
	EXPECT_EQ(eval("-3 ** 2"), 9) << "looser than unary minus, as in bash and zsh";
	EXPECT_EQ(eval("0 ** 0"), 1);
	EXPECT_EQ(eval("2 ** 63"), INT64_MIN) << "wraps, as every operator here does";
	EXPECT_EQ(eval("2 ** 64"), 0);
	EXPECT_TRUE(fails("2 ** -1")) << "bash refuses; zsh answers a float lesh has not got";
	EXPECT_EQ(eval("0 && 2 ** -1"), 0) << "only when evaluated";
	vars.values["i"] = 2;
	EXPECT_EQ(eval("i **= 3"), 8) << "zsh's compound form";
	EXPECT_EQ(vars.values["i"], 8);
	EXPECT_EQ(eval("3*2"), 6);
	EXPECT_EQ(eval("i *= 2"), 16);
}

TEST_F(ArithmeticTest, AssignmentIsNotConfusedWithEquality) {
	vars.values["i"] = 5;
	EXPECT_EQ(eval("i == 5"), 1);
	EXPECT_EQ(vars.values["i"], 5) << "== must not assign";
}

TEST_F(ArithmeticTest, RelationalIsNotConfusedWithShift) {
	EXPECT_EQ(eval("1 < 2"), 1);
	EXPECT_EQ(eval("1 << 2"), 4);
	EXPECT_EQ(eval("8 > 2"), 1);
	EXPECT_EQ(eval("8 >> 2"), 2);
}

TEST_F(ArithmeticTest, DivisionByZeroIsAnErrorNotUndefinedBehaviour) {
	EXPECT_TRUE(fails("1 / 0"));
	EXPECT_TRUE(fails("1 % 0"));
}

TEST_F(ArithmeticTest, MalformedExpressionsFailRatherThanGuess) {
	EXPECT_TRUE(fails("1 +"));
	EXPECT_TRUE(fails("(1 + 2"));
	EXPECT_TRUE(fails("1 ? 2"));
	EXPECT_TRUE(fails("@"));
}

TEST_F(ArithmeticTest, EmptyExpressionFails) {
	EXPECT_TRUE(fails(""));
}

// Short-circuiting is about the operand NOT taken. The value was always right -
// `0 && (x=1)` answered 0 - and the assignment happened anyway, because the
// evaluator computes as it parses. See issue #56.

TEST_F(ArithmeticTest, LogicalAndDoesNotEvaluateTheOperandItSkips) {
	EXPECT_EQ(eval("0 && (x = 1)"), 0);
	EXPECT_FALSE(vars.assigned("x")) << "the skipped operand must not assign";
}

TEST_F(ArithmeticTest, LogicalOrDoesNotEvaluateTheOperandItSkips) {
	EXPECT_EQ(eval("1 || (x = 1)"), 1);
	EXPECT_FALSE(vars.assigned("x")) << "the skipped operand must not assign";
}

TEST_F(ArithmeticTest, ConditionalEvaluatesOnlyTheBranchItTakes) {
	EXPECT_EQ(eval("1 ? (a = 2) : (b = 3)"), 2);
	EXPECT_EQ(vars.values["a"], 2);
	EXPECT_FALSE(vars.assigned("b"));

	EXPECT_EQ(eval("0 ? (c = 2) : (d = 3)"), 3);
	EXPECT_FALSE(vars.assigned("c"));
	EXPECT_EQ(vars.values["d"], 3);
}

TEST_F(ArithmeticTest, AnOperandThatIsReachedStillAssigns) {
	// The other half of the fix, and the half a suppression that overreached
	// would break: `$((x = 1))` is POSIX, and these operators depend on it.
	EXPECT_EQ(eval("1 && (x = 1)"), 1);
	EXPECT_EQ(vars.values["x"], 1);
	EXPECT_EQ(eval("0 || (y = 2)"), 1);
	EXPECT_EQ(vars.values["y"], 2);
	EXPECT_EQ(eval("z = 3"), 3);
	EXPECT_EQ(vars.values["z"], 3);
	EXPECT_EQ(eval("z += 4"), 7);
	EXPECT_EQ(vars.values["z"], 7);
}

TEST_F(ArithmeticTest, SkippingNestsRatherThanResuming) {
	// The inner `||` would take its right operand on its own account. The outer
	// `&&` skipped the whole thing, so nothing inside it runs.
	EXPECT_EQ(eval("0 && (0 || (x = 1))"), 0);
	EXPECT_FALSE(vars.assigned("x"));
	EXPECT_EQ(eval("1 || (1 ? (y = 1) : (z = 1))"), 1);
	EXPECT_FALSE(vars.assigned("y"));
	EXPECT_FALSE(vars.assigned("z"));
}

TEST_F(ArithmeticTest, SkippingEndsWhereTheSkippedOperandEnds) {
	// `0 && (x=1)` is 0, so `||` does reach its right operand. A suppression that
	// leaked past the operand it was for would lose the assignment to y.
	EXPECT_EQ(eval("0 && (x = 1) || (y = 2)"), 1);
	EXPECT_FALSE(vars.assigned("x"));
	EXPECT_EQ(vars.values["y"], 2);
}

TEST_F(ArithmeticTest, ASkippedOperandIsStillParsed) {
	// Not evaluating it is not the same as not reading it: a malformed operand is
	// a malformed expression however the condition came out, and the parse is the
	// only pass that can say so.
	EXPECT_TRUE(fails("0 && +"));
	EXPECT_TRUE(fails("1 || (1"));
	EXPECT_TRUE(fails("1 ? 2 :"));
	EXPECT_TRUE(fails("0 && @"));
	// And it is consumed to its end, or the text left over would itself fail.
	EXPECT_EQ(eval("0 && 1 / 0 * 2 + 3"), 0);
}

TEST_F(ArithmeticTest, DivisionByZeroInASkippedOperandIsNotAnError) {
	EXPECT_EQ(eval("0 && 1 / 0"), 0);
	EXPECT_EQ(eval("1 || 1 % 0"), 1);
	EXPECT_EQ(eval("1 ? 2 : 1 / 0"), 2);
	vars.values["i"] = 4;
	EXPECT_EQ(eval("0 && (i /= 0)"), 0);
	EXPECT_EQ(vars.values["i"], 4);
}

TEST_F(ArithmeticTest, ASkippedReadIsNotAReadForNounset) {
	// unset_name is what the caller turns into a `set -u` error. An operand that
	// was never evaluated read nothing, so there is nothing to report.
	EXPECT_EQ(evaluate("missing", vars).unset_name, "missing");
	EXPECT_TRUE(evaluate("0 && missing", vars).unset_name.empty());
	EXPECT_TRUE(evaluate("1 || missing", vars).unset_name.empty());
	EXPECT_TRUE(evaluate("1 ? 0 : missing", vars).unset_name.empty());
}

TEST_F(ArithmeticTest, ASkippedAssignmentCannotBeRefused) {
	// A readonly variable refuses the write, and POSIX makes that fatal. An
	// assignment that never happened cannot be refused.
	vars.refusing.insert("r");
	EXPECT_TRUE(evaluate("r = 1", vars).assignment_refused);
	const auto skipped = evaluate("0 && (r = 1)", vars);
	EXPECT_TRUE(skipped.ok) << (skipped.error ? skipped.error : "");
	EXPECT_FALSE(skipped.assignment_refused);
	EXPECT_EQ(skipped.value, 0);
}

// Signed overflow was undefined behaviour at six sites, every one of them
// reachable from a single line of input - `$((99999999999999999999))` was enough.
// See issue #59. POSIX defers to C's signed-integer rules and so decides nothing,
// so dash, bash and zsh were measured before choosing: an operator WRAPS, which
// all three do, and a literal too large to represent SATURATES, which is dash's
// answer and therefore the floor's.

TEST_F(ArithmeticTest, ALiteralTooLargeToRepresentSaturates) {
	// dash parses with strtoimax, which clamps at ERANGE. All three bases share the
	// one accumulation loop, so all three clamp alike.
	EXPECT_EQ(eval("99999999999999999999"), INT64_MAX);
	EXPECT_EQ(eval("0xFFFFFFFFFFFFFFFFF"), INT64_MAX);
	EXPECT_EQ(eval("077777777777777777777777"), INT64_MAX);
	// Exactly representable, so untouched - the clamp must not be off by one.
	EXPECT_EQ(eval("9223372036854775807"), INT64_MAX);
	EXPECT_EQ(eval("0x7fffffffffffffff"), INT64_MAX);
	EXPECT_EQ(eval("0777777777777777777777"), INT64_MAX);
}

TEST_F(ArithmeticTest, ASaturatedLiteralIsConsumedToItsEnd) {
	// Stopping at the digit that overflowed would leave the rest of the literal
	// behind to be parsed as operators, turning a representable answer into a
	// syntax error.
	EXPECT_EQ(eval("99999999999999999999 - 7"), INT64_MAX - 7);
	EXPECT_TRUE(evaluate("99999999999999999999", vars).ok);
	// There is no negative literal - `-` is unary - so this is a saturated
	// INT64_MAX negated, which is why dash answers -9223372036854775807 and not
	// INT64_MIN. Saturation is observable here and nowhere else.
	EXPECT_EQ(eval("-9223372036854775808"), -INT64_MAX);
}

TEST_F(ArithmeticTest, AnOperatorWrapsRatherThanOverflowing) {
	// dash, bash and zsh agree on each of these, all at status 0.
	EXPECT_EQ(eval("9223372036854775807 + 1"), INT64_MIN);
	EXPECT_EQ(eval("-9223372036854775807 - 2"), INT64_MAX);
	EXPECT_EQ(eval("9223372036854775807 * 2"), -2);
	EXPECT_TRUE(evaluate("9223372036854775807 + 1", vars).ok)
		<< "overflow refuses no expression in any reference shell";
}

TEST_F(ArithmeticTest, UnaryMinusWrapsAtTheNegativeLimit) {
	// INT64_MIN has no positive counterpart, so negating it overflows. Reached
	// through a variable, because a literal that large saturates before it arrives.
	vars.values["m"] = INT64_MIN;
	EXPECT_EQ(eval("-m"), INT64_MIN);
	EXPECT_EQ(eval("- -m"), INT64_MIN);
}

TEST_F(ArithmeticTest, DivisionAndModuloWrapAtTheNegativeLimit) {
	// INT64_MIN / -1 is the one overflowing division - its true quotient is one
	// past INT64_MAX - and it was a UB site the ticket had not counted. dash, bash
	// and zsh all answer INT64_MIN.
	vars.values["m"] = INT64_MIN;
	EXPECT_EQ(eval("m / -1"), INT64_MIN);
	EXPECT_EQ(eval("m % -1"), 0);
	// The ordinary cases still divide, which the `b == -1` shortcut must not break.
	EXPECT_EQ(eval("-7 / -1"), 7);
	EXPECT_EQ(eval("7 % -1"), 0);
	EXPECT_EQ(eval("7 / -2"), -3);
}

TEST_F(ArithmeticTest, CompoundAssignmentOverflowsThroughTheSameHelpers) {
	// apply_compound held a second copy of `+`, `-`, `*`, `/` and `%`, which is
	// precisely the N-sites-become-N-behaviours trap #35 and #49 both recorded.
	vars.values["x"] = INT64_MAX;
	EXPECT_EQ(eval("x += 1"), INT64_MIN);
	EXPECT_EQ(vars.values["x"], INT64_MIN);
	vars.values["y"] = INT64_MAX;
	EXPECT_EQ(eval("y *= 2"), -2);
	vars.values["z"] = INT64_MIN;
	EXPECT_EQ(eval("z /= -1"), INT64_MIN);
	vars.values["w"] = INT64_MIN;
	EXPECT_EQ(eval("w -= 1"), INT64_MAX);
	vars.values["v"] = INT64_MIN;
	EXPECT_EQ(eval("v %= -1"), 0);
}

TEST_F(ArithmeticTest, OverflowInASkippedOperandIsNotReported) {
	// The FOURTH effect site #56's `_live` rule would have had to gate, had
	// overflow been made an error. It is not one, and this is the reason it is not
	// one: a skipped operand is still PARSED, so its literal is still accumulated,
	// and an error raised there could not have been suppressed by a flag that the
	// accumulation does not consult.
	EXPECT_EQ(eval("0 && 99999999999999999999"), 0);
	EXPECT_EQ(eval("1 || 99999999999999999999"), 1);
	EXPECT_EQ(eval("1 ? 2 : 99999999999999999999"), 2);
	EXPECT_EQ(eval("0 && 9223372036854775807 + 1"), 0);
	EXPECT_EQ(eval("0 && (x = 99999999999999999999)"), 0);
	EXPECT_FALSE(vars.assigned("x")) << "a skipped operand still writes nothing";
}

// #271 B-3. The evaluator recurses on parentheses, on unary operators, on the
// right of an assignment and on the false branch of `?:` - and nothing bounded
// any of it. The lexer's own 256-paren limit only sees what is WRITTEN in
// `$(( ))`; parentheses that arrive through a variable reach the evaluator
// unchecked, so `$(( $p 1 $q ))` with 10,000 of each took the shell down with
// SIGSEGV. Every one of these must fail with a diagnostic instead.
TEST_F(ArithmeticTest, NestingTooDeepFailsInsteadOfOverflowingTheStack) {
	const auto deep = [this](std::string_view what) {
		const auto r = evaluate(what, vars);
		EXPECT_FALSE(r.ok);
		EXPECT_STREQ(r.error, "nested too deeply");
	};
	deep(std::string(10'000, '(') + "1" + std::string(10'000, ')'));
	deep(std::string(200'000, '-') + "1");
	deep(std::string(200'000, '!') + "1");
	std::string chain;
	for (int i = 0; i < 200'000; ++i)
		chain += "a=";
	deep(chain + "1");
	std::string ternary;
	for (int i = 0; i < 100'000; ++i)
		ternary += "0?1:";
	deep(ternary + "1");
	// `**` is right associative, so it recurses on its right operand too (#273).
	std::string power;
	for (int i = 0; i < 200'000; ++i)
		power += "1**";
	deep(power + "1");
}

TEST_F(ArithmeticTest, OrdinaryNestingIsWellInsideTheLimit) {
	// What a person writes nests a handful deep; generated code a few hundred.
	EXPECT_EQ(eval(std::string(400, '(') + "7" + std::string(400, ')')), 7) << "each takes two levels";
	EXPECT_EQ(eval(std::string(500, '-') + "7"), 7);
	std::string ternary;
	for (int i = 0; i < 500; ++i)
		ternary += "0?1:";
	EXPECT_EQ(eval(ternary + "7"), 7);
}

// #325 replaced the thirteen recursive levels with precedence climbing and gave
// a name that is not assigned to a shortcut past the levels it would have
// descended. Neither may move the limit: a parenthesis is still two levels, and
// the boundary is the same whether the innermost operand is a number or a name.
TEST_F(ArithmeticTest, TheNestingBoundaryIsExact) {
	vars.values["x"] = 7;
	for (const std::string inner : {"7", "x"}) {
		EXPECT_EQ(eval(std::string(511, '(') + inner + std::string(511, ')')), 7) << inner;
		const auto r = evaluate(std::string(512, '(') + inner + std::string(512, ')'), vars);
		EXPECT_FALSE(r.ok) << inner;
		EXPECT_STREQ(r.error, "nested too deeply") << inner;
	}
}

// The readings an operator-at-a-time tokenizer could get wrong, each pinned to
// what the recursive descent before #325 answered. `++` and `--` are one token
// only before or after a NAME; elsewhere they are two operators. An assignment
// operator is one only after a name at the start of an assignment.
TEST_F(ArithmeticTest, OperatorsReadAsTheyAlwaysHave) {
	EXPECT_EQ(eval("1 ++ 2"), 3);
	EXPECT_EQ(eval("1---2"), -1);
	EXPECT_EQ(eval("--5"), 5);
	EXPECT_EQ(eval("+-+5"), -5);
	EXPECT_EQ(eval("08"), 8) << "a leading zero before 8 is not octal";
	EXPECT_EQ(eval("1 << 2 < 5"), 1);
	EXPECT_EQ(eval("a = 7, a <<= 1, a"), 14);
	EXPECT_EQ(eval("a **= 2"), 196);
	for (const char* bad : {"1|=2", "1<<=2", "1 = 2", "a ++b", "1 ? 2 : b=3", "0778"}) {
		const auto r = evaluate(bad, vars);
		EXPECT_FALSE(r.ok) << bad;
		EXPECT_STREQ(r.error, "unexpected character") << bad;
	}
	EXPECT_STREQ(evaluate("(1 = 2)", vars).error, "expected ')'");
	EXPECT_STREQ(evaluate("1?2", vars).error, "expected ':'");
}

namespace {

// Counts lookups, to hold the evaluator to one per read.
class CountingVars final : public arithmetic_variables {
public:
	mutable int lookups = 0;
	int64_t get(std::string_view) const override { ++lookups; return 4; }
	bool set(std::string_view, int64_t) override { return true; }
	bool defined(std::string_view) const override { ++lookups; return true; }
	int64_t read_number(std::string_view, bool& is_set) const override {
		++lookups;
		is_set = true;
		return 4;
	}
};

} // namespace

namespace {

// Variables that hold text, and how many reads the evaluator made of them.
class TextVars final : public arithmetic_variables {
public:
	std::map<std::string, std::string, std::less<>> texts;
	mutable int reads = 0;
	int writes = 0;

	arith_value read_value(std::string_view name, bool& is_set,
	                       std::string_view& expression) const override {
		++reads;
		const auto it = texts.find(name);
		is_set = it != texts.end();
		if (is_set && it->second == "5")
			return arith_value{5};
		if (is_set)
			expression = it->second;
		return {};
	}
	arith_value read_element(std::string_view name, int64_t, bool& is_set,
	                         std::string_view& expression) const override {
		return read_value(name, is_set, expression);
	}
	bool is_keyed(std::string_view) const noexcept override { return false; }
	int64_t get(std::string_view) const override { return 0; }
	bool set(std::string_view, int64_t) override { return ++writes, true; }
	element_write set_element_value(std::string_view, int64_t, arith_value&) override {
		++writes;
		return element_write::ok;
	}
	bool defined(std::string_view) const override { return true; }
};

constexpr uint8_t kReadings[] = {arith_zsh, arith_bash};

} // namespace

// #481: `x='x+x'; $((x))` evaluated 2^limit expressions. A failure ends the
// whole evaluation, so the reads stay near the limit whatever the text is.
TEST(ArithmeticRecursion, AFailureEndsTheWholeEvaluation) {
	for (const uint8_t mode : kReadings) {
		for (const char* const text :
		     {"x+x", "x + x * x", "x,x", "x=x", "x+=x", "x+=(0||x)", "x+=(1&&x)", "x?x:x",
		      "0?1:x+x", "x&&x||x", "x||x", "(x)*(x)", "~x-!x", "-x- -x", "x++ + x", "++x + x",
		      "a[x]+a[x]", "a[0]+a[0]", "a[x]+=a[x]", "a[0]+=x+x", "x**x", "x/x", "x<x==x"}) {
			TextVars vars;
			vars.texts = {{"x", text}, {"a", text}};
			const auto r = evaluate("x", vars, mode);
			EXPECT_FALSE(r.ok) << text;
			EXPECT_STREQ(r.error, "expression recursion level exceeded") << text;
			EXPECT_EQ(std::string{r.zsh_error}, "math recursion limit exceeded: " + std::string{text});
			// One a level, and a compound assignment looks its target up as well.
			EXPECT_LE(vars.reads, 2 * 256) << text;
			EXPECT_EQ(vars.writes, 0) << text;
		}
	}
}

TEST(ArithmeticRecursion, NothingIsReadOrWrittenAfterAnError) {
	for (const uint8_t mode : kReadings) {
		TextVars vars;
		vars.texts = {{"x", "1/0+y+(y=2)"}, {"y", "5"}};
		const auto r = evaluate("x+y, y=3, a[y]=4", vars, mode);
		EXPECT_FALSE(r.ok);
		EXPECT_STREQ(r.error, "division by zero");
		EXPECT_EQ(vars.reads, 2);
		EXPECT_EQ(vars.writes, 0);
	}
}

// zsh opens 256 expressions one inside another and bash 1,024. The one written
// is the first and the number at the end the last.
TEST(ArithmeticRecursion, AChainOfNamesGoesAsDeepAsTheRealShells) {
	for (const uint8_t mode : kReadings) {
		const int deepest = mode == arith_zsh ? 254 : 1022;
		TextVars vars;
		for (int i = 0; i < deepest; ++i)
			vars.texts["x" + std::to_string(i)] = "x" + std::to_string(i + 1);
		const std::string last = "x" + std::to_string(deepest);
		vars.texts[last] = "5";
		const auto r = evaluate("x0", vars, mode);
		EXPECT_TRUE(r.ok) << r.error;
		EXPECT_EQ(r.value, 5);

		vars.texts[last] = "y";
		vars.texts["y"] = "5";
		vars.reads = 0;
		const auto over = evaluate("x0", vars, mode);
		EXPECT_FALSE(over.ok);
		EXPECT_STREQ(over.error, "expression recursion level exceeded");
		EXPECT_STREQ(over.zsh_error, "math recursion limit exceeded: 5");
		// x0 twice, for the integer pass, then the rest and y.
		EXPECT_EQ(vars.reads, deepest + 3);
	}
}

// Followed without an evaluator, a chain still ends as one: an unset name is
// reported, Inf is a constant and an expression at the end is evaluated.
TEST(ArithmeticRecursion, WhatAChainOfNamesEndsIn) {
	for (const uint8_t mode : kReadings) {
		TextVars vars;
		vars.texts = {{"x", "y"}, {"y", "gone"}, {"p", "q"}, {"q", "r"}, {"r", "2*z"}, {"z", "5"}};
		const auto unset = evaluate("x", vars, mode);
		EXPECT_TRUE(unset.ok);
		EXPECT_EQ(unset.value, 0);
		EXPECT_EQ(unset.unset_name, "gone");
		const auto product = evaluate("p", vars, mode);
		EXPECT_TRUE(product.ok);
		EXPECT_EQ(product.value, 10);
	}
	TextVars vars;
	vars.texts = {{"x", "Inf"}};
	EXPECT_EQ(evaluate("x > 5", vars, arith_zsh).value, 1);
	EXPECT_EQ(evaluate("x > 5", vars, arith_bash).unset_name, "Inf");
}

TEST(ArithmeticLookups, EachReadIsOneLookup) {
	CountingVars counting;
	const auto r = evaluate("i + i * 2", counting);
	EXPECT_TRUE(r.ok);
	EXPECT_EQ(r.value, 12);
	EXPECT_EQ(counting.lookups, 2);
}

// zsh's arithmetic: the arith_zsh mode bit, which the zsharithmetic
// option sets. FakeVars reads integers only, so a value read as an expression
// is exercised through shell_state in the spec corpus instead.
namespace {

class ZshArithmeticTest : public ::testing::Test {
protected:
	FakeVars vars;
	void SetUp() override { vars.mode = arith_zsh; }
	arithmetic_result run(std::string_view e) { return evaluate(e, vars); }
	std::string shown(std::string_view e) {
		arithmetic_result r;
		arithmetic_format format{};
		evaluate_into(e, vars, vars.mode, r, &format);
		EXPECT_TRUE(r.ok) << e << ": " << (r.error ? r.error : "");
		if (!r.formatted)
			return std::to_string(r.value);
		char text[kArithmeticTextMax];
		return std::string(text, format_arithmetic(r.value, format, text, sizeof text));
	}
	std::string zsh_error(std::string_view e) {
		const arithmetic_result r = run(e);
		EXPECT_FALSE(r.ok) << e;
		return r.zsh_error != nullptr ? r.zsh_error : "";
	}
};

} // namespace

TEST_F(ZshArithmeticTest, FloatingPointConstantsAndOperators) {
	EXPECT_EQ(shown("1.5"), "1.5");
	EXPECT_EQ(shown("3.0 / 2"), "1.5");
	EXPECT_EQ(shown("7 / 2"), "3") << "two integers stay integer";
	EXPECT_EQ(shown("7 / 2."), "3.5");
	EXPECT_EQ(shown("1e3"), "1000.");
	EXPECT_EQ(shown("0.1 + 0.2"), "0.30000000000000004");
	EXPECT_EQ(shown("2 ** -1"), "0.5");
	EXPECT_EQ(shown("1.5 < 2"), "1") << "a comparison answers an integer";
	EXPECT_EQ(run("7.9").value, 7) << "the integer field truncates";
}

TEST_F(ZshArithmeticTest, InfinityAndNaN) {
	EXPECT_EQ(shown("1.0 / 0"), "Inf");
	EXPECT_EQ(shown("-1.0 / 0"), "-Inf");
	EXPECT_EQ(shown("NaN"), "NaN");
	EXPECT_EQ(zsh_error("1 / 0"), "division by zero") << "integers still refuse";
}

TEST_F(ZshArithmeticTest, ConstantsAndOutputBases) {
	EXPECT_EQ(shown("0b101"), "5");
	EXPECT_EQ(shown("1_000"), "1000");
	EXPECT_EQ(shown("36#z"), "35");
	EXPECT_EQ(shown("[#16] 255"), "16#FF");
	EXPECT_EQ(shown("[##16] 255"), "FF");
	EXPECT_EQ(shown("[#_] 1234567"), "1_234_567");
	vars.mode |= arith_c_bases;
	EXPECT_EQ(shown("[#16] 255"), "0xFF");
}

TEST_F(ZshArithmeticTest, CharacterCodesAndLogicalXor) {
	EXPECT_EQ(shown("##A"), "65");
	EXPECT_EQ(shown("##^A"), "1");
	EXPECT_EQ(shown("1 ^^ 1"), "0");
	EXPECT_EQ(shown("1 ^^ 0"), "1");
}

TEST_F(ZshArithmeticTest, ForceFloatReadsConstantsAsFloat) {
	vars.mode |= arith_force_float;
	EXPECT_EQ(shown("1 / 2"), "0.5");
}

TEST_F(ZshArithmeticTest, BlankIsZeroAndErrorsAreWordedAsZshWordsThem) {
	EXPECT_EQ(zsh_error("  "), "bad math expression: empty string") << "a subscript, say";
	vars.mode |= arith_blank_zero;
	EXPECT_EQ(shown(""), "0") << "`$(( ))` and `(( ))`";
	EXPECT_EQ(shown("  "), "0");
	EXPECT_EQ(zsh_error("1 +"), "bad math expression: operand expected at end of string");
	EXPECT_EQ(zsh_error("3 4"), "bad math expression: operator expected at `4'");
	EXPECT_EQ(zsh_error("1 ? 2"), "bad math expression: ':' expected");
}

TEST_F(ArithmeticTest, ZshSyntaxIsRefusedWithoutTheZshBit) {
	EXPECT_TRUE(fails("1.5"));
	EXPECT_TRUE(fails("1 ^^ 0"));
	EXPECT_TRUE(fails("[#16] 255"));
	EXPECT_TRUE(fails("0b101"));
	EXPECT_EQ(eval("16#ff"), 255) << "bash's base#digits";
}
