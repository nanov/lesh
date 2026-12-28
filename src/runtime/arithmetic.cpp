#include "runtime/arithmetic.h"
#include "runtime/diagnostic.h"
#include "runtime/name_filter.h"
#include "substrate/unwind_canary.h"
#include "substrate/stack_room.h"

#include "leshtl/decimal.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"
#include "substrate/grapheme.h"
#include "substrate/numeric.h"
#include "substrate/shell_name.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <limits>
#include <algorithm>
#include <array>


namespace lesh::runtime {

int64_t arith_value::as_integer() const noexcept {
	if (!is_float)
		return i;
	if (d != d)
		return 0;
	if (d >= 9223372036854775807.0)
		return INT64_MAX;
	if (d <= -9223372036854775808.0)
		return INT64_MIN;
	return static_cast<int64_t>(d);
}

namespace {

// SIGNED OVERFLOW IS UNDEFINED BEHAVIOUR, so every operation below that can
// overflow routes through one of these rather than being written out at its site.
// There were SIX such sites - `value * base + digit` in parse_number, `+`, `-`,
// `*`, unary minus, and `/` and `%` at INT64_MIN / -1 - and every one of them was
// reachable from a single line of input: `$((99999999999999999999))` was enough
// (#59). One place rather than six is the lesson #35 and #49 both taught, that N
// sites fixed individually become N subtly different behaviours.
//
// WHAT THE REFERENCE SHELLS DO, measured before choosing, because POSIX defers to
// C's signed-integer rules and so answers nothing:
//
//                                dash                  bash      zsh
//   $((99999999999999999999))    INT64_MAX (clamped)    wrapped   diagnosed, 19 digits kept
//   $((INT64_MAX + 1))           wrapped                wrapped   wrapped
//   $((-INT64_MAX - 2))          wrapped                wrapped   wrapped
//   $((INT64_MAX * 2))           wrapped                wrapped   wrapped
//   $((INT64_MIN / -1))          wrapped                wrapped   wrapped
//
// All three at status 0, and none of them refusing the expression. So:
//
//   - AN OPERATOR WRAPS. All three agree on all four operators and on `/`, and
//     unanimity among the reference shells is the best evidence available where
//     the standard defers. It is also what arithmetic that relies on wrapping -
//     hashing, mixing - is written against. Wrapping is only UB when it is done
//     by overflowing a SIGNED int, which is what the code did; the builtins below
//     produce the same two's-complement value with the overflow defined away.
//   - A LITERAL SATURATES at INT64_MAX. That is dash's answer, in all three bases,
//     and ADR-0001 makes dash the oracle for the floor - dash parses with
//     strtoimax, which clamps and sets ERANGE. It is right on the merits too: an
//     unrepresentable CONSTANT is not an operation that overflowed. It is visible
//     in `$((-9223372036854775808))`, which has no negative literal in it and so
//     is a saturated INT64_MAX negated - dash says -9223372036854775807. The bash
//     preset wraps it, as bash does (#469).
//
// NOTHING HERE FAILS THE EXPRESSION, which is a decision and not an omission. A
// diagnostic would be a FOURTH effect site to gate on `_live` (#56), and the gate
// could not work: the overflow in `$((0 && 99999999999999999999))` happens while
// the skipped operand is PARSED, and #56 requires it to be parsed. An answer that
// cannot report is an answer that cannot report on an operand nobody evaluated.

// True when the operation overflowed. `out` receives the two's-complement result
// either way, so a caller that means to wrap discards the answer.
[[nodiscard]] inline bool add_overflows(int64_t a, int64_t b, int64_t& out) noexcept {
	return __builtin_add_overflow(a, b, &out);
}
[[nodiscard]] inline bool sub_overflows(int64_t a, int64_t b, int64_t& out) noexcept {
	return __builtin_sub_overflow(a, b, &out);
}
[[nodiscard]] inline bool mul_overflows(int64_t a, int64_t b, int64_t& out) noexcept {
	return __builtin_mul_overflow(a, b, &out);
}

// The wrapping forms the operators use: the same computation, answer discarded.
[[nodiscard]] inline int64_t wrap_add(int64_t a, int64_t b) noexcept {
	int64_t out = 0;
	(void)add_overflows(a, b, out);
	return out;
}
[[nodiscard]] inline int64_t wrap_sub(int64_t a, int64_t b) noexcept {
	int64_t out = 0;
	(void)sub_overflows(a, b, out);
	return out;
}
[[nodiscard]] inline int64_t wrap_mul(int64_t a, int64_t b) noexcept {
	int64_t out = 0;
	(void)mul_overflows(a, b, out);
	return out;
}
[[nodiscard]] inline int64_t wrap_neg(int64_t a) noexcept { return wrap_sub(0, a); }

// `**` by squaring, wrapping as `*` does: bash and zsh both answer 2**63 with
// INT64_MIN. A negative exponent is the caller's to decide.
[[nodiscard]] inline int64_t wrap_pow(int64_t base, int64_t exponent) noexcept {
	int64_t result = 1;
	for (; exponent > 0; exponent >>= 1) {
		if ((exponent & 1) != 0)
			result = wrap_mul(result, base);
		base = wrap_mul(base, base);
	}
	return result;
}

// `/` and `%` overflow in exactly one case, INT64_MIN / -1, whose true quotient is
// one past INT64_MAX. Dividing by -1 IS negation, so the wrapped negation is the
// answer for every operand and not just that one; `a % -1` is 0 for every a. A
// ZERO divisor is not handled here - it is an evaluation error the caller gates on
// `_live` - so these are only ever reached with b non-zero.
[[nodiscard]] inline int64_t wrap_div(int64_t a, int64_t b) noexcept {
	return b == -1 ? wrap_neg(a) : a / b;
}
[[nodiscard]] inline int64_t wrap_mod(int64_t a, int64_t b) noexcept {
	return b == -1 ? 0 : a % b;
}

// The binary operators below the ternary. `**` is right associative; every
// other one is left associative. `^^` is zsh's logical exclusive or.
enum class binary_op : uint8_t {
	none, logical_or, logical_xor, logical_and, bit_or, bit_xor, bit_and, eq, ne,
	lt, le, gt, ge, shl, shr, add, sub, mul, div, mod, pow,
	format,  // zsh's `[#base]`, which may stand after an operand too
	count_,
};

// THE TWO PRECEDENCE TABLES (#340), higher binding tighter, indexed by
// binary_op. C's, which POSIX requires and cprecedences selects, puts `**`
// just below the unary operators and zsh's `^^` between `||` and `&&`. zsh's
// own (its math.c z_prec, and the manual's "Arithmetic Evaluation") binds the
// shifts, then `&`, `^` and `|`, tighter than `**`, `**` tighter than `*`, and
// `^^` with `||`: `1 << 2 + 1` is 5 and `1 & 2 == 2` is 0. The unary
// operators bind tighter than either table.
inline constexpr uint8_t kCPrecedence[] = {
	0, 1, 2, 3, 4, 5, 6, 7, 7, 8, 8, 8, 8, 9, 9, 10, 10, 11, 11, 11, 12, 255,
};
inline constexpr uint8_t kZshPrecedence[] = {
	0, 1, 1, 2, 8, 9, 10, 3, 3, 4, 4, 4, 4, 11, 11, 5, 5, 6, 6, 6, 7, 255,
};
static_assert(std::size(kCPrecedence) == static_cast<size_t>(binary_op::count_));
static_assert(std::size(kZshPrecedence) == static_cast<size_t>(binary_op::count_));

struct binary_token {
	binary_op op;
	uint8_t length;
};

// What each byte begins as an infix operator: alone, doubled (`||`, `<<`,
// `**`, `==`) and followed by `=` (`<=`, `!=`). A table rather than a switch:
// clang lowered the switch to constants that climb re-materialised after
// every call it made, about ten instructions per operator.
struct operator_start {
	binary_op single = binary_op::none;
	binary_op doubled = binary_op::none;
	binary_op with_equals = binary_op::none;
};
constexpr auto kOperatorStart = [] {
	std::array<operator_start, 256> t{};
	const auto set = [&](char c, binary_op single, binary_op doubled, binary_op with_equals) {
		t[static_cast<unsigned char>(c)] = {single, doubled, with_equals};
	};
	using enum binary_op;
	set('|', bit_or, logical_or, none);
	set('&', bit_and, logical_and, none);
	set('^', bit_xor, logical_xor, none);
	set('=', none, eq, none);
	set('!', none, none, ne);
	set('<', lt, shl, le);
	set('>', gt, shr, ge);
	set('+', add, none, none);
	set('-', sub, none, none);
	set('*', mul, pow, none);
	set('/', div, none, none);
	set('%', mod, none, none);
	set('[', format, none, none);
	return t;
}();

// What the bytes at `p` begin as an infix operator. Each answer is the one the
// recursive descent this replaced gave, operator by operator: `|=`, `^=`,
// `&=`, `*=` and `<<=` read as their FIRST operator - an assignment is only one
// at the start of an assignment, so `1|=2` is `|` followed by a malformed
// operand.
[[nodiscard, gnu::always_inline]] inline binary_token classify_binary(const char* p, const char* end) noexcept {
	if (p == end)
		return {binary_op::none, 0};
	const operator_start& s = kOperatorStart[static_cast<unsigned char>(*p)];
	const char next = p + 1 < end ? p[1] : '\0';
	if (next == *p && s.doubled != binary_op::none)
		return {s.doubled, 2};
	if (next == '=' && s.with_equals != binary_op::none)
		return {s.with_equals, 2};
	return {s.single, static_cast<uint8_t>(s.single != binary_op::none ? 1 : 0)};
}

// The assignment operators, `=` and the compound forms, by the bytes after a
// name - blanks between allowed, as in bash and zsh, though a newline there is
// not one (it never was). `kind` is the binary operator a compound one
// applies, or `none` for the plain `=`; `length` 0 is no assignment. zsh's
// `&&=`, `||=` and `^^=` are the three logical kinds.
struct assignment_token {
	binary_op kind;
	bool power;
	uint8_t length;
};

[[nodiscard, gnu::always_inline]] inline assignment_token classify_assignment(const char* p,
                                                          const char* end) noexcept {
	const auto at = [&](size_t i) { return p + i < end ? p[i] : '\0'; };
	const char c = at(0);
	const char next = at(1);
	switch (c) {
		case '=':
			return next == '=' ? assignment_token{binary_op::none, false, 0}
			                   : assignment_token{binary_op::none, false, 1};
		case '<':
			return next == '<' && at(2) == '='
				? assignment_token{binary_op::shl, false, 3}
				: assignment_token{binary_op::none, false, 0};
		case '>':
			return next == '>' && at(2) == '='
				? assignment_token{binary_op::shr, false, 3}
				: assignment_token{binary_op::none, false, 0};
		case '*':
			if (next == '*' && at(2) == '=') return {binary_op::none, true, 3};
			return next == '=' ? assignment_token{binary_op::mul, false, 2}
			                   : assignment_token{binary_op::none, false, 0};
		case '&':
		case '|':
		case '^':
			if (next == c && at(2) == '=')
				return {c == '&' ? binary_op::logical_and
				        : c == '|' ? binary_op::logical_or
				                   : binary_op::logical_xor,
				        false, 3};
			break;
		default: break;
	}
	if (next != '=')
		return {binary_op::none, false, 0};
	switch (c) {
		case '+': return {binary_op::add, false, 2};
		case '-': return {binary_op::sub, false, 2};
		case '/': return {binary_op::div, false, 2};
		case '%': return {binary_op::mod, false, 2};
		case '&': return {binary_op::bit_and, false, 2};
		case '^': return {binary_op::bit_xor, false, 2};
		case '|': return {binary_op::bit_or, false, 2};
		default: return {binary_op::none, false, 0};
	}
}

[[nodiscard]] inline bool is_logical(binary_op op) noexcept {
	return op == binary_op::logical_or || op == binary_op::logical_xor ||
	       op == binary_op::logical_and;
}

[[nodiscard]] inline bool is_blank_byte(char c) noexcept {
	return c == ' ' || c == '\t' || c == '\n';
}
[[nodiscard]] inline bool is_digit(char c) noexcept { return c >= '0' && c <= '9'; }

[[nodiscard]] inline arith_value integer_answer(bool b) noexcept {
	return arith_value{b ? int64_t{1} : int64_t{0}};
}

// The integer operators, on two integers. Division is the caller's, which
// owns the zero test.
[[nodiscard, gnu::always_inline]] inline int64_t apply_integer(binary_op op, int64_t a, int64_t b) noexcept {
	switch (op) {
		case binary_op::bit_or: return a | b;
		case binary_op::bit_xor: return a ^ b;
		case binary_op::bit_and: return a & b;
		case binary_op::eq: return a == b ? 1 : 0;
		case binary_op::ne: return a != b ? 1 : 0;
		case binary_op::lt: return a < b ? 1 : 0;
		case binary_op::le: return a <= b ? 1 : 0;
		case binary_op::gt: return a > b ? 1 : 0;
		case binary_op::ge: return a >= b ? 1 : 0;
		case binary_op::shl: return static_cast<int64_t>(static_cast<uint64_t>(a) << (b & 63));
		case binary_op::shr: return a >> (b & 63);
		case binary_op::add: return wrap_add(a, b);
		case binary_op::sub: return wrap_sub(a, b);
		case binary_op::mul: return wrap_mul(a, b);
		default: return b;
	}
}

// The same operators when either side is floating point, as zsh does
// them: the bitwise operators and the shifts on the integer parts, the
// comparisons answering an integer, `/` by zero IEEE's Inf or NaN rather than
// an error, `%` C's fmod.
[[gnu::noinline]] arith_value apply_float(binary_op op, arith_value a, arith_value b) noexcept {
	const double x = a.as_double();
	const double y = b.as_double();
	switch (op) {
		case binary_op::bit_or:
		case binary_op::bit_xor:
		case binary_op::bit_and:
		case binary_op::shl:
		case binary_op::shr:
			return arith_value{apply_integer(op, a.as_integer(), b.as_integer())};
		case binary_op::eq: return integer_answer(x == y);
		case binary_op::ne: return integer_answer(x != y);
		case binary_op::lt: return integer_answer(x < y);
		case binary_op::le: return integer_answer(x <= y);
		case binary_op::gt: return integer_answer(x > y);
		case binary_op::ge: return integer_answer(x >= y);
		case binary_op::add: return arith_value::real(x + y);
		case binary_op::sub: return arith_value::real(x - y);
		case binary_op::mul: return arith_value::real(x * y);
		case binary_op::div: return arith_value::real(x / y);
		case binary_op::mod: return arith_value::real(std::fmod(x, y));
		default: return b;
	}
}

[[nodiscard]] inline arith_value apply_binary(binary_op op, arith_value a, arith_value b) noexcept {
	if (!(a.is_float || b.is_float)) [[likely]]
		return arith_value{apply_integer(op, a.i, b.i)};
	return apply_float(op, a, b);
}

[[nodiscard]] inline arith_value step(arith_value v, bool up) noexcept {
	if (v.is_float) [[unlikely]]
		return arith_value::real(up ? v.d + 1 : v.d - 1);
	return arith_value{up ? wrap_add(v.i, 1) : wrap_sub(v.i, 1)};
}

// zsh's Inf and NaN, any case, as constants rather than names.
[[nodiscard]] bool constant_named(std::string_view name, arith_value& out) noexcept {
	if (name.size() != 3)
		return false;
	char lower[3];
	for (size_t i = 0; i < 3; ++i)
		lower[i] = static_cast<char>(name[i] | 0x20);
	const std::string_view l{lower, 3};
	if (l == "inf") {
		out = arith_value::real(HUGE_VAL);
		return true;
	}
	if (l == "nan") {
		out = arith_value::real(std::numeric_limits<double>::quiet_NaN());
		return true;
	}
	return false;
}

// zsh's words for a failure that has them, built when the failure happens -
// which is rare - so the success path carries one pointer it never sets. One
// thread runs the shell (ADR-0011); thread_local keeps a test runner honest.
thread_local char t_zsh_words[192];
// The unset name a nested evaluation reported, outliving the text it read.
thread_local char t_nested_unset[64];
// The last answer an evaluation gave while math functions exist: see
// note_math_value.
thread_local arith_value t_last_value;
// Evaluations open while math functions exist, one inside another through the
// shell functions they call. zsh's MAX_MLEVEL, and what stops `f() { (( f() )) }`.
thread_local int t_open_evaluations = 0;
constexpr int kMaxEvaluations = 256;

// One pass over the text: each operator is classified by switching on its first
// byte, and the binary operators are parsed by PRECEDENCE CLIMBING - one loop
// that reads an operator and recurses only for a tighter one - in place of the
// thirteen recursive levels this replaced, each of which compared every one of
// its operators against the text before handing the operand down (#325). The
// grammar is C's, which POSIX requires.
//
// SHORT-CIRCUITING IS A PARSE WITH ITS EFFECTS OFF, not a subtree left unvisited
// (issue #56). This evaluator computes AS IT PARSES - there is no tree standing
// between the two for `&&` to decline to descend into - so an operand it must
// skip is parsed anyway, with `_live` false: reads answer 0, writes do not
// happen, and a division by zero is not an error.
//
// Building the tree instead was the alternative, and it buys nothing the flag
// does not. The skipped operand has to be PARSED either way, because `$((0 && +))`
// is still a malformed expression - dash, bash and zsh all say so - and the parse
// is the only pass that can find that out. What a tree would cost is an arena in
// evaluate()'s signature; #30 deliberately gave the arithmetic port exactly two
// things, an expression and a variables interface, and every caller would have to
// find an allocator to hand it a node representation nobody reads twice.
//
// What the flag must not do is silence a SYNTAX error, and it does not: only the
// three effect sites consult it - reading a variable, writing one, and dividing
// by zero. `_live` also only ever goes off, never on, so an operand skipped from
// outside stays skipped however its own conditions come out.
//
// VALUES ARE TAGGED IN THE WIDE PASS. There every production answers an
// arith_value, and an operator tests the two tags once and takes the integer
// path unless either is floating point, which only zsh's reading (arith_zsh)
// can produce. POSIX's and bash's readings never see a double. The integer pass
// every expression starts in is described above the class.

// The bytes after a decimal run that make it a longer constant: a float, `_`
// grouping, or `base#digits`. Any other byte ends the constant in both readings.
constexpr auto kContinuesConstant = [] {
	std::array<bool, 256> t{};
	for (const char c : {'.', 'e', 'E', '_', '#'})
		t[static_cast<unsigned char>(c)] = true;
	return t;
}();

// THE INTEGER PASS'S VALUE: an int64 whose tag is a constant false, so
// every float test in the evaluator folds away in that instantiation.
struct narrow_value {
	int64_t i;
	static constexpr bool is_float = false;
	static constexpr double d = 0;
	constexpr narrow_value() noexcept : i(0) {}
	constexpr explicit narrow_value(int64_t v) noexcept : i(v) {}
	[[nodiscard]] double as_double() const noexcept { return static_cast<double>(i); }
	[[nodiscard]] int64_t as_integer() const noexcept { return i; }
	[[nodiscard]] bool truth() const noexcept { return i != 0; }
};

// The integer pass's writes, for undoing (see arith_undo).
struct undo_log {
	static constexpr uint8_t kCapacity = 8;
	uint8_t count = 0;
	arith_undo entries[kCapacity];
};
struct no_undo_log {};

// TWO INSTANTIATIONS. `Wide` false is the integer pass every expression
// takes first: values are int64, as before floats existed. Whatever would
// make a float there - a float constant, Inf or NaN, a variable that is not an
// integer, `**` with a negative exponent, a write to anything but a plain
// scalar - stops it, undoes its writes and hands the expression to the wide
// pass, whose values are tagged arith_values. Effects happen once: the integer
// pass's are undone before the wide pass makes them again.
template <bool Wide>
class evaluator {
	using V = std::conditional_t<Wide, arith_value, narrow_value>;

public:
	evaluator(std::string_view text, arithmetic_variables& vars, arith_modes mode,
	          int depth = 0, int16_t recursion = 0, int16_t frames = 0) noexcept
		: _p(text.data()), _end(text.data() + text.size()), _begin(text.data()), _vars(vars),
		  _mode(mode),
		  _precedence((_mode & arith_c_precedences) != 0 ? kCPrecedence : kZshPrecedence),
		  _depth(depth), _recursion(recursion), _frames(frames) {}

	// Into a default-constructed result: an integer answer writes two fields.
	// False, with every write undone and `r` untouched, when the integer pass
	// must give way to the wide one.
	bool run(arithmetic_result& r, arithmetic_format* format) noexcept {
		const V value = parse_whole();
		if constexpr (!Wide) {
			if (_mark != 0) [[unlikely]] {
				undo();
				return false;
			}
		}
		if (_failed) [[unlikely]] {
			// zsh's `name(args)` stops this pass at the `(`. The wide one
			// reads it, and finds any other failure again.
			if constexpr (!Wide) {
				if (zsh()) {
					undo();
					return false;
				}
			}
			failure(r);
			return true;
		}
		r.value = value.i;
		r.unset_name = _unset_name;
		if (value.is_float || _out_spec) [[unlikely]]
			fill_format(r, format, value);
		return true;
	}

private:

	[[gnu::noinline]] void need_wide() noexcept {
		_mark = 1;
		_failed = true;  // no further writes
		_p = _end;
	}

	[[gnu::noinline]] void undo() noexcept {
		if constexpr (!Wide) {
			for (uint8_t k = _log.count; k-- > 0;)
				_vars.restore_integer(_log.entries[k]);
		}
	}

	[[nodiscard]] static V answer(bool b) noexcept { return V{b ? int64_t{1} : int64_t{0}}; }

	[[nodiscard, gnu::always_inline]] static V binary(binary_op op, V a, V b) noexcept {
		if constexpr (Wide)
			return apply_binary(op, a, b);
		else
			return V{apply_integer(op, a.i, b.i)};
	}

	[[nodiscard]] static V stepped(V v, bool up) noexcept {
		if constexpr (Wide)
			return step(v, up);
		else
			return V{up ? wrap_add(v.i, 1) : wrap_sub(v.i, 1)};
	}

	// A float, which only the wide pass holds.
	[[nodiscard]] V make_real(double x) noexcept {
		if constexpr (Wide) {
			return arith_value::real(x);
		} else {
			(void)x;
			need_wide();
			return {};
		}
	}

	// zsh's Inf and NaN.
	[[nodiscard]] bool named_constant(std::string_view name, V& out) noexcept {
		arith_value c;
		if (!constant_named(name, c))
			return false;
		if constexpr (Wide)
			out = c;
		else
			out = make_real(0);
		return true;
	}

	const char* _p;
	const char* _end;
	const char* _begin;
	arithmetic_variables& _vars;
	arith_modes _mode;
	const uint8_t* _precedence;
	bool _failed = false;
	bool _refused = false;
	// False while parsing an operand a short-circuit skipped. See the note above
	// the class: the text is still read, nothing it describes is done.
	bool _live = true;
	// `[#base]` was written.
	bool _out_spec = false;
	bool _out_bare = false;
	uint8_t _out_base = 0;
	uint8_t _out_group = 0;
	// The integer pass: it met something only the wide one can do. The wide pass:
	// the base of the last constant that names one. One byte, so that the eight
	// of them start as one store.
	int8_t _mark = 0;
	const char* _error = nullptr;
	const char* _zsh_error = nullptr;
	// How many of the recursive productions are open. See kMaxNesting.
	int _depth = 0;
	// How many variables' values this evaluation is inside: `a=b b=a`
	// read as expressions would never end. _frames counts those that took an
	// evaluator of their own, and so stack.
	int16_t _recursion = 0;
	int16_t _frames = 0;
	// The first name read that the caller had never set. Only the first, because
	// that is the one `set -u` reports and the evaluation stops mattering after it.
	std::string_view _unset_name;
	// The integer pass's writes, last: only its count is set up front.
	[[no_unique_address]] std::conditional_t<Wide, no_undo_log, undo_log> _log;

	struct lvalue {
		std::string_view name;
		int64_t index = 0;
		bool indexed = false;
		bool searched = false;   // `key` is `[(I)x]`, flags and all
		std::string_view key{};  // an associative array's; no data otherwise
	};

	[[nodiscard]] bool zsh() const noexcept { return (_mode & arith_zsh) != 0; }
	[[nodiscard]] bool bash() const noexcept { return (_mode & arith_bash) != 0; }
	// Whether a variable's text is an expression of its own.
	[[nodiscard]] bool reads_values() const noexcept {
		return (_mode & (arith_zsh | arith_bash)) != 0;
	}

	// The whole text, its trailing bytes refused.
	V parse_whole() noexcept {
		const V value = parse_comma();
		skip_blanks();
		if (!_failed && _p != _end) [[unlikely]]
			trailing_failure();
		return value;
	}

	[[gnu::noinline]] void failure(arithmetic_result& r) noexcept {
		// zsh's `$(( ))` and `(( ))`, and either after an expansion that left
		// nothing: zero. Its caller says so; anywhere else, a subscript `$f[]`
		// say, blank text is zsh's "empty string".
		bool blank = false;
		if (zsh() && !_refused) {
			const char* at = _begin;
			while (at != _end && is_blank_byte(*at))
				++at;
			blank = at == _end;
			if (blank && (_mode & arith_blank_zero) != 0)
				return;
		}
		r.ok = false;
		r.error = _error;
		r.zsh_error = blank ? "bad math expression: empty string"
		              : _zsh_error != nullptr ? _zsh_error : _error;
		r.assignment_refused = _refused;
	}

	[[gnu::noinline]] void fill_format(arithmetic_result& r, arithmetic_format* f,
	                                   V value) const noexcept {
		if constexpr (Wide) {
			if (value.is_float)
				r.value = (_mode & arith_truth) != 0 ? value.truth() : value.as_integer();
		}
		if (f == nullptr)
			return;
		r.formatted = true;
		f->is_float = value.is_float;
		f->real = value.is_float ? value.d : 0;
		shape(*f);
	}

	[[nodiscard, gnu::always_inline]] V read_variable(std::string_view name) noexcept {
		// An operand that was not evaluated read nothing, so it owes the caller no
		// unset name either: `set -u; echo $((0 && y))` is not a nounset error. zsh,
		// which applies nounset inside arithmetic as lesh does, agrees; dash prints
		// the same 0 for the simpler reason that it never applies nounset there.
		if (!_live)
			return {};
		// One lookup answers both questions: whether the name is set, for `set -u`,
		// and what it holds.
		bool is_set = true;
		if constexpr (!Wide) {
			bool plain = true;
			const int64_t value = _vars.read_integer(name, is_set, plain);
			if (!is_set && _unset_name.empty()) [[unlikely]]
				_unset_name = name;
			if (!plain) [[unlikely]]
				return not_an_integer();
			return V{value};
		} else {
			std::string_view expression;
			V value = _vars.read_value(name, is_set, expression);
			if (!is_set && _unset_name.empty()) [[unlikely]]
				_unset_name = name;
			if (!expression.empty()) [[unlikely]]
				return evaluate_value(expression);
			if ((_mode & arith_force_float) != 0) [[unlikely]]
				value = make_real(value.as_double());
			return value;
		}
	}

	// A value the integer pass cannot hold: a float, or text zsh's reading
	// evaluates. POSIX's reading is 0.
	[[gnu::noinline]] V not_an_integer() noexcept {
		if (reads_values())
			need_wide();
		return {};
	}

	[[nodiscard]] V read_lvalue(const lvalue& lv) noexcept {
		if (!lv.indexed)
			return read_variable(lv.name);
		return read_element(lv);
	}

	[[gnu::noinline]] V read_element(const lvalue& lv) noexcept {
		if (!_live)
			return {};
		if constexpr (Wide) {
			if (lv.key.data() != nullptr && lv.searched) [[unlikely]]
				return read_searched(lv);
		}
		bool is_set = true;
		std::string_view expression;
		const arith_value value =
			lv.key.data() != nullptr
				? _vars.read_keyed(lv.name, lv.key, expression)
				: _vars.read_element(lv.name, lv.index, is_set, expression);
		// The name, not the element: `a[9]` of a short a is 0 under nounset.
		if (!is_set && _unset_name.empty()) [[unlikely]]
			_unset_name = lv.name;
		if constexpr (!Wide) {
			if (value.is_float || !expression.empty())
				return not_an_integer();
			return V{value.i};
		} else {
			if (!expression.empty())
				return evaluate_value(expression);
			if ((_mode & arith_force_float) != 0)
				return make_real(value.as_double());
			return value;
		}
	}

	[[gnu::cold, gnu::noinline]] V read_searched(const lvalue& lv) noexcept {
		tl::string found;
		if (!_vars.read_searched(lv.name, lv.key, found)) {
			_refused = true;
			fail("bad subscript");
			return {};
		}
		return found.empty() ? V{} : evaluate_value(found.view());
	}

	// A VALUE THAT IS NOT A NUMBER, read the way zsh reads it: as an
	// expression of its own, so `x=1+2` reads as 3, `x=3.5` as a float and
	// `x=y` as whatever y holds. bash reads it so too, without the floats.
	// POSIX's reading is 0.
	[[gnu::noinline]] V evaluate_value(std::string_view expression) noexcept {
		// A failure ends the evaluation. `x='x+x'` names itself twice, so going
		// on at every level would be 2^limit evaluations (#481).
		if (!reads_values() || _failed)
			return {};
		if (_vars.leaves_to_read(expression)) [[unlikely]] {
			_refused = true;
			fail("the shell is leaving");
			return {};
		}
		// The levels zsh and bash allow, the expression itself being the first.
		// Values that need an evaluator of their own stop at zsh's number in bash
		// too: 1,024 of them do not fit a fiber's 512 KB stack.
		static constexpr int kMaxFrames = 256;
		const int max_recursion = bash() ? 1024 : kMaxFrames;
		// A copy: the expression may assign to the very variable it came from.
		tl::small_string text{expression};
		int16_t level = _recursion;
		for (;;) {
			if (++level >= max_recursion) {
				too_many_levels(text.view());
				return {};
			}
			if (!is_plain_name(text.view()))
				break;
			// A value that is one name, `x1=x2`, is followed without a frame.
			bool is_set = true;
			std::string_view next;
			const V value = _vars.read_value(text.view(), is_set, next);
			if (!is_set)
				note_unset(text.view());
			if (next.empty()) {
				// Both shells open a number like any other text.
				if (is_set && level + 1 >= max_recursion) {
					too_many_levels(tl::decimal{value.as_integer()});
					return {};
				}
				return forced(value);
			}
			text = tl::small_string{next};
		}
		if (_frames + 1 >= kMaxFrames) {
			too_many_levels(text.view());
			return {};
		}
		evaluator inner{text.view(), _vars, static_cast<arith_modes>(_mode & ~arith_want_base), _depth, level,
		                static_cast<int16_t>(_frames + 1)};
		inner._out_spec = _out_spec;
		inner._out_bare = _out_bare;
		inner._out_base = _out_base;
		inner._out_group = _out_group;
		V value = inner.parse_whole();
		if (inner._failed) {
			const char* at = inner._begin;
			while (at != inner._end && is_blank_byte(*at))
				++at;
			if (at == inner._end && !inner._refused)
				return {};  // blank is zero
			_refused = _refused || inner._refused;
			fail_words(inner._error, inner._zsh_error);
			return {};
		}
		if (inner._out_spec) [[unlikely]]
			take_format(inner);
		if (!inner._unset_name.empty())
			note_unset(inner._unset_name);
		return forced(value);
	}

	// An unset name whose text goes away before the answer is used.
	void note_unset(std::string_view name) noexcept {
		if (!_unset_name.empty())
			return;
		const size_t n = std::min(name.size(), sizeof t_nested_unset);
		std::memmove(t_nested_unset, name.data(), n);
		_unset_name = std::string_view{t_nested_unset, n};
	}

	[[nodiscard]] V forced(V value) noexcept {
		return (_mode & arith_force_float) != 0 ? make_real(value.as_double()) : value;
	}

	// Whether a value's text is one variable's name and nothing else.
	[[nodiscard]] bool is_plain_name(std::string_view text) const noexcept {
		if (!shell_name::is(text))
			return false;
		arith_value constant;
		return !zsh() || !constant_named(text, constant);
	}

	// zsh's and bash's words when the values an expression names go too deep.
	// zsh shows the text it would not open.
	void too_many_levels(std::string_view text) noexcept {
		std::snprintf(t_zsh_words, sizeof t_zsh_words, "math recursion limit exceeded: %.*s",
		              static_cast<int>(text.size()), text.data());
		fail_words("expression recursion level exceeded", t_zsh_words);
	}

	void fail(const char* why) noexcept { fail_words(why, why); }

	void fail_words(const char* why, const char* zsh_words) noexcept {
		if (!_failed) {
			_failed = true;
			_error = why;
			_zsh_error = zsh_words;
			// Nothing is left to read, so every production returns.
			_p = _end;
		}
	}

	// zsh's "operand expected at `...'" and "operator expected": the text from
	// the offending token, ten characters of it, or "at end of string".
	[[gnu::noinline]] void fail_expected(const char* why, const char* what) noexcept {
		if (_failed)
			return;
		skip_blanks();
		if (_p == _end) {
			std::snprintf(t_zsh_words, sizeof t_zsh_words,
			              "bad math expression: %s expected at end of string", what);
		} else {
			const auto rest = static_cast<size_t>(_end - _p);
			const size_t shown = rest > 10 ? 10 : rest;
			std::snprintf(t_zsh_words, sizeof t_zsh_words, "bad math expression: %s expected at `%.*s%s'",
			              what, static_cast<int>(shown), _p, rest > 10 ? "..." : "");
		}
		fail_words(why, t_zsh_words);
	}

	[[gnu::noinline]] void fail_illegal(char c) noexcept {
		std::snprintf(t_zsh_words, sizeof t_zsh_words, "bad math expression: illegal character: %c", c);
		fail_words("unexpected character", t_zsh_words);
	}

	[[gnu::noinline]] void fail_base(uint64_t base) noexcept {
		std::snprintf(t_zsh_words, sizeof t_zsh_words,
		              "invalid base (must be 2 to 36 inclusive): %llu",
		              static_cast<unsigned long long>(base));
		fail_words("invalid base", t_zsh_words);
	}

	void fail_lvalue() noexcept {
		fail_words("lvalue required", "bad math expression: lvalue required");
	}

	// An operand was due and this byte is not one.
	[[gnu::noinline]] void operand_failure() noexcept {
		const char c = *_p;
		if (std::strchr(")*/%<>=&|^,?:", c) != nullptr)
			fail_expected("unexpected character", "operand");
		else
			fail_illegal(c);
	}

	// Bytes after a whole expression.
	[[gnu::noinline]] void trailing_failure() noexcept {
		const char c = *_p;
		const char next = _p + 1 < _end ? _p[1] : '\0';
		if (c == ')')
			fail_words("unexpected character", "bad math expression: unexpected ')'");
		else if (c == ':')
			fail_words("unexpected character", "bad math expression: ':' without '?'");
		else if (classify_assignment(_p, _end).length != 0 ||
		         ((c == '+' || c == '-') && next == c))
			fail_words("unexpected character", "bad math expression: lvalue required");
		else if (is_digit(c) || shell_name::starts(_p, _end) || c == '(' || c == '.' || c == '#' ||
		         c == '[' || c == '!' || c == '~')
			fail_expected("unexpected character", "operator");
		else
			fail_illegal(c);
	}

	// bash reads one token past a value before it assigns it, so `a=1 # x` leaves
	// `a` alone.
	[[gnu::noinline]] void check_after_value() noexcept {
		skip_blanks();
		if (!_failed && _p != _end && std::strchr(",):]", *_p) == nullptr)
			trailing_failure();
	}

	// Dividing by zero is an evaluation error, not a syntax one, so an operand
	// that is only being parsed does not commit it: `$((0 && 1/0))` is 0 in dash
	// and in zsh. bash reports the error there; dash is the POSIX oracle. True
	// when the caller must abandon what it was computing.
	bool divide_by_zero() noexcept {
		if (!_live)
			return false;
		fail("division by zero");
		return true;
	}

	// BOUNDED RECURSION (#271 B-3). The evaluator recurses on nesting in the
	// expression, so nesting there is nesting on the C++ stack, and four
	// productions recurse on their own input: a parenthesis, a unary operator, the
	// right of an assignment and the false branch of `?:` - with `**`'s right
	// operand a fifth. The lexer's 256-paren limit sees only what is WRITTEN between
	// `$((` and `))`; `$(( $p 1 $q ))` hands the evaluator whatever the variables
	// hold, and 10,000 parentheses that way, or a 200,000-long `-` chain, took the
	// shell down with SIGSEGV.
	//
	// Each takes one level, and a parenthesis takes two - its assignment and its
	// unary - so 1,024 levels is 512 parentheses, the same count the recursive
	// descent this replaced kept, level for level. The precedence climb between
	// them recurses once per TIGHTER operator, so at most ten frames deep whatever
	// the input, and needs no level of its own. bash refuses at 1,024 recursion
	// levels too. A variable read as an expression starts its evaluator at
	// the reader's depth, so the budget is shared.
	static constexpr int kMaxNesting = 1024;

	// Values that name each other through parentheses run out of levels here first.
	[[gnu::cold, gnu::noinline]] void nested_too_deeply() noexcept {
		if (_recursion != 0)
			too_many_levels({_begin, static_cast<size_t>(_end - _begin)});
		else
			fail("nested too deeply");
	}

	// One level of a recursive production, refused past kMaxNesting. A counter and
	// a compare, which is all the guard may cost: the evaluator is on the path of
	// every `$(( ))`.
	struct nesting : private unwind_canary::guard {
		evaluator& e;
		bool too_deep;
		explicit nesting(evaluator& owner) noexcept
			: e(owner), too_deep(++owner._depth > kMaxNesting || stack_room::ended()) {
			if (too_deep)
				e.nested_too_deeply();
		}
		~nesting() { --e._depth; }
		nesting(const nesting&) = delete;
		nesting& operator=(const nesting&) = delete;
	};

	[[gnu::always_inline]] void skip_blanks() noexcept {
		while (_p != _end && is_blank_byte(*_p))
			++_p;
	}

	[[nodiscard, gnu::always_inline]] char peek(size_t ahead = 0) const noexcept {
		return _p + ahead < _end ? _p[ahead] : '\0';
	}

	// True and past it when the next byte, after blanks, is `c`.
	[[gnu::always_inline]] bool take(char c) noexcept {
		skip_blanks();
		if (_p == _end || *_p != c)
			return false;
		++_p;
		return true;
	}

	// Past the name that begins at `at`, or `at` when none does.
	[[nodiscard, gnu::always_inline]] const char* name_end(const char* at) const noexcept {
		return shell_name::take(at, _end);
	}

	[[nodiscard]] std::string_view rest() const noexcept {
		return {_p, static_cast<size_t>(_end - _p)};
	}

	[[gnu::always_inline]] V parse_comma() noexcept {
		V value = parse_assignment();
		while (take(','))
			value = parse_assignment();
		return value;
	}

	// One past the `]` of the subscript `_p` is in, or `_end`.
	[[nodiscard]] const char* subscript_close() const noexcept {
		int depth = 1;
		const char* at = _p;
		for (; at != _end; ++at) {
			if (*at == '[')
				++depth;
			else if (*at == ']' && --depth == 0)
				break;
		}
		return at;
	}

	// Whether `_p`, on a `(` that opens a subscript, starts zsh's flags; the
	// expander's parse_subscript_flags reads them.
	[[nodiscard, gnu::cold, gnu::noinline]] bool at_subscript_flags() const noexcept {
		const std::string_view text = rest();
		size_t at = 1;
		for (; at < text.size() && text[at] != ')'; ++at) {
			if (std::string_view{"rRiIkKewfp"}.find(text[at]) != std::string_view::npos)
				continue;
			if ((text[at] != 'n' && text[at] != 'b' && text[at] != 's') || at + 1 == text.size())
				return false;
			at = text.find(text[at + 1], at + 2);
			if (at == std::string_view::npos)
				return false;
		}
		return at < text.size() && at > 1;
	}

	// `[index]` after a name, `_p` just past the `[`. The index is
	// evaluated here, once, whatever the name is then used for: `a[++x]++`
	// steps x once.
	bool subscript(lvalue& lv) noexcept {
		if ((g_hashes_alive.load(std::memory_order_relaxed) != 0 || kZshHashNames.may_have(lv.name)) &&
		    _vars.is_keyed(lv.name))
			[[unlikely]] {
			if (_p != _end && *_p == '(' && zsh() && at_subscript_flags())
				return searched_subscript(lv);
			const char* const start = _p;
			_p = subscript_close();
			lv.key = {start, static_cast<size_t>(_p - start)};
			// Quotes a variable's text still has: `x="m['a b']"; $((x))`.
			if (bash() && lv.key.size() > 1 && (lv.key[0] == '\'' || lv.key[0] == '"') &&
			    lv.key.back() == lv.key[0])
				lv.key = lv.key.substr(1, lv.key.size() - 2);
			lv.indexed = true;
			if (_p != _end) {
				++_p;
				return !_failed;
			}
			fail_words("expected ']'", "bad math expression: ']' expected");
			return false;
		}
		if (_p != _end && *_p == '(' && zsh() && at_subscript_flags()) [[unlikely]]
			return searched_subscript(lv);
		if constexpr (Wide) {
			const int8_t before = _mark;
			lv.index = parse_comma().as_integer();
			if (_mark != before) [[unlikely]]
				forget_subscript_base(before);
		} else {
			lv.index = parse_comma().as_integer();
		}
		lv.indexed = true;
		if (!take(']')) {
			fail_words("expected ']'", "bad math expression: ']' expected");
			return false;
		}
		return !_failed;
	}

	[[gnu::cold, gnu::noinline]] bool searched_subscript(lvalue& lv) noexcept {
		if constexpr (!Wide) {
			need_wide();
			return false;
		}
		const char* const start = _p - 1;
		_p = subscript_close();
		if (_p == _end) {
			fail_words("expected ']'", "bad math expression: ']' expected");
			return false;
		}
		++_p;
		lv.key = {start, static_cast<size_t>(_p - start)};
		lv.indexed = lv.searched = true;
		return !_failed;
	}

	V parse_assignment() noexcept {
		const nesting level{*this};
		if (level.too_deep)
			return {};
		skip_blanks();
		const char* const start = _p;
		const char* const stop = name_end(start);
		if (stop == start)
			return parse_conditional();

		// An assignment needs a NAME on the left, so the name is read first and the
		// operator after it decides. A name that is not assigned to is the operand
		// it would have been anyway, read once rather than re-lexed.
		const std::string_view name{start, static_cast<size_t>(stop - start)};
		if constexpr (Wide) {
			if (stop != _end && *stop == '(' && zsh()) [[unlikely]] {
				_p = stop;
				return conditional_tail(climb(call(name), 1));
			}
		}
		if (stop - start == 3 && zsh()) [[unlikely]] {
			// Inf and NaN are constants, so never assigned to: `NaN = 1` is
			// zsh's "lvalue required", which the trailing `=` reports.
			V constant;
			if (named_constant(name, constant)) {
				_p = stop;
				return conditional_tail(climb(constant, 1));
			}
		}
		if (stop != _end && *stop == '[') [[unlikely]]
			return element_assignment(name, stop);
		const char* op_at = stop;
		while (op_at != _end && (*op_at == ' ' || *op_at == '\t'))
			++op_at;
		const assignment_token op = classify_assignment(op_at, _end);
		if (op.length != 0 && (!is_logical(op.kind) || zsh())) {
			_p = op_at + op.length;
			V rhs = parse_assignment();
			if (bash()) [[unlikely]]
				check_after_value();
			if (op.kind == binary_op::none && !op.power) {
				store_variable(name, rhs);
				return rhs;
			}
			const V lhs = read_variable(name);
			V result = op.power ? power(lhs, rhs) : apply_compound(op.kind, lhs, rhs);
			// A readonly variable refuses the write. Failing the whole expression is
			// the only honest answer: `$((x+=1))` that reports a value it did not
			// store would be a lie the caller cannot see through. An assignment that
			// never happened cannot be refused, so a skipped one does not ask.
			store_variable(name, result);
			return result;
		}

		_p = stop;
		V value;
		{
			// The unary level the operand would have been parsed under.
			const nesting unary{*this};
			if (unary.too_deep)
				return {};
			value = named_operand(name);
		}
		return conditional_tail(climb(value, 1));
	}

	// parse_assignment for `name[index]`, `at` on the `[`: the same, with
	// the element as the lvalue.
	[[gnu::noinline]] V element_assignment(std::string_view name, const char* at) noexcept {
		lvalue lv{name};
		_p = at + 1;
		if (!subscript(lv))
			return {};
		const char* op_at = _p;
		while (op_at != _end && (*op_at == ' ' || *op_at == '\t'))
			++op_at;
		const assignment_token op = classify_assignment(op_at, _end);
		if (op.length != 0 && (!is_logical(op.kind) || zsh())) {
			if (leaves_element_to_wide())
				return {};
			_p = op_at + op.length;
			V rhs = parse_assignment();
			if (bash()) [[unlikely]]
				check_after_value();
			if (op.kind == binary_op::none && !op.power) {
				store(lv, rhs);
				return rhs;
			}
			const V lhs = read_lvalue(lv);
			V result = op.power ? power(lhs, rhs) : apply_compound(op.kind, lhs, rhs);
			store(lv, result);
			return result;
		}
		V value;
		{
			const nesting unary{*this};
			if (unary.too_deep)
				return {};
			value = operand(lv);
		}
		return conditional_tail(climb(value, 1));
	}

	// One write, gated twice. Not when the operand was skipped (#56), and not
	// when the value failed to compute: `x=5; $((x/=0))` stored the 0 the failed
	// division answered, where bash and zsh leave x at 5 (#273). An assignment
	// that completed before a LATER failure stays - `y=3, 1/0` keeps y at 3 in
	// both. `value` comes back as what was stored.
	[[gnu::always_inline]] void store_variable(std::string_view name, V& value) noexcept {
		if (!_live || _failed)
			return;
		if constexpr (!Wide) {
			// A plain scalar's new digits, its old text kept to undo; anything
			// else is the wide pass's to write.
			if (_log.count == undo_log::kCapacity) [[unlikely]] {
				need_wide();
				return;
			}
			if (_vars.write_integer(name, value.i, _log.entries[_log.count]) == integer_write::ok)
				[[likely]]
				++_log.count;
			else
				need_wide();
		} else {
			if (_mark != 0 || _out_spec) [[unlikely]] {
				store_based(name, value);
				return;
			}
			if (!_vars.set_value(name, value)) [[unlikely]] {
				_refused = true;
				fail("readonly variable");
			}
		}
	}

	// The form a write is made in, for as long as it is being made.
	struct shaped_write {
		arithmetic_variables& vars;
		arithmetic_format format;
		explicit shaped_write(const evaluator& e) noexcept : vars(e._vars) {
			if (!e._out_spec)
				return;
			e.shape(format);
			vars.output_form = &format;
		}
		~shaped_write() { vars.output_form = nullptr; }
		shaped_write(const shaped_write&) = delete;
		shaped_write& operator=(const shaped_write&) = delete;
	};

	void shape(arithmetic_format& f) const noexcept {
		f.base = _out_base;
		f.group = _out_group;
		f.bare = _out_bare;
		f.c_bases = (_mode & arith_c_bases) != 0;
		f.octal_zeroes = (_mode & arith_octal_zeroes) != 0;
	}

	// The last `[#base]` read counts from there on, wherever it was read.
	void take_format(const evaluator& from) noexcept {
		_out_spec = true;
		_out_base = from._out_base;
		_out_group = from._out_group;
		_out_bare = from._out_bare;
	}

	[[gnu::cold, gnu::noinline]] void store_based(std::string_view name, V& value) noexcept {
		if constexpr (Wide) {
			const bool made = _out_spec && !_vars.defined(name);
			const shaped_write shape{*this};
			if (!(_out_spec ? _vars.set_shaped(name, value) : _vars.set_value(name, value))) {
				_refused = true;
				fail("readonly variable");
				return;
			}
			const auto output = static_cast<int8_t>(_out_bare ? -_out_base : _out_base);
			_vars.keep_base(name, _mark, made ? output : int8_t{0});
		}
	}

	// A constant named its base. Only zsh's reading remembers it, and only the
	// wide pass writes integer variables, which keep it.
	[[gnu::always_inline]] void note_base(uint64_t base) noexcept {
		if constexpr (Wide)
			_mark = static_cast<int8_t>(base);
		if ((_mode & arith_want_base) != 0) [[unlikely]]
			tell_base(base);
	}

	[[gnu::cold, gnu::noinline]] void tell_base(uint64_t base) noexcept {
		// A subscript's constants do not count, and only the wide pass knows
		// that it is in one.
		if constexpr (!Wide) {
			if (std::memchr(_begin, '[', static_cast<size_t>(_end - _begin)) != nullptr) {
				need_wide();
				return;
			}
		}
		_vars.literal_base = static_cast<int8_t>(base);
	}

	[[gnu::cold, gnu::noinline]] void forget_subscript_base(int8_t before) noexcept {
		_mark = before;
		if ((_mode & arith_want_base) != 0)
			_vars.literal_base = before;
	}

	// The integer pass writes no element, so it stops where it sees that one
	// will be written.
	[[nodiscard]] bool leaves_element_to_wide() noexcept {
		if constexpr (Wide)
			return false;
		if (!_live || _failed)
			return false;
		need_wide();
		return true;
	}

	void store(const lvalue& lv, V& value) noexcept {
		if (!lv.indexed)
			store_variable(lv.name, value);
		else
			store_element(lv, value);
	}

	[[gnu::noinline]] void store_element(const lvalue& lv, V& value) noexcept {
		if (!_live || _failed)
			return;
		if constexpr (!Wide) {
			(void)value;
			need_wide();
			return;
		} else {
			const shaped_write shape{*this};
			switch (lv.key.data() != nullptr
			            ? lv.searched ? _vars.set_searched(lv.name, lv.key, value)
			                          : _vars.set_keyed(lv.name, lv.key, value)
			            : _vars.set_element_value(lv.name, lv.index, value)) {
				case element_write::ok: return;
				case element_write::refused:
					_refused = true;
					fail("readonly variable");
					return;
				case element_write::bad_subscript:
					if (bash()) {
						// bash says so and goes on with the value.
						report("%.*s[%lld]: bad array subscript", static_cast<int>(lv.name.size()),
						       lv.name.data(), static_cast<long long>(lv.index));
						return;
					}
					std::snprintf(t_zsh_words, sizeof t_zsh_words,
					              "%.*s: assignment to invalid subscript range",
					              static_cast<int>(lv.name.size()), lv.name.data());
					fail_words("assignment to invalid subscript range", t_zsh_words);
					return;
			}
		}
	}

	// `**`. An integer to a negative power is an error in POSIX's and bash's
	// reading and a float in zsh's (`2**-1` is 0.5), gated like division by zero.
	V power(V base, V exponent) noexcept {
		if (!(base.is_float || exponent.is_float)) [[likely]] {
			if (exponent.i >= 0)
				return V{wrap_pow(base.i, exponent.i)};
			if (zsh())
				return make_real(
					std::pow(static_cast<double>(base.i), static_cast<double>(exponent.i)));
			if (_live)
				fail("exponent less than 0");
			return {};
		}
		return make_real(std::pow(base.as_double(), exponent.as_double()));
	}

	// `/` and `%` on integers own the zero test; on a float they are IEEE's.
	// Division by zero answers 0 and fails, which store() then declines to write.
	V divide(binary_op op, V a, V b) noexcept {
		if (!(a.is_float || b.is_float)) [[likely]] {
			if (b.i == 0) {
				divide_by_zero();
				return {};
			}
			return V{op == binary_op::div ? wrap_div(a.i, b.i) : wrap_mod(a.i, b.i)};
		}
		if constexpr (Wide)
			return apply_float(op, a, b);
		else
			return {};
	}

	// A compound assignment's operator, applied.
	[[gnu::always_inline]] V apply_compound(binary_op op, V a, V b) noexcept {
		switch (op) {
			case binary_op::div:
			case binary_op::mod: return divide(op, a, b);
			case binary_op::logical_and: return answer(a.truth() && b.truth());
			case binary_op::logical_or: return answer(a.truth() || b.truth());
			// zsh 5.9 leaves the variable as it was: `c=5; (( c ^^= 3 ))` is 5.
			case binary_op::logical_xor: return a;
			default: return binary(op, a, b);
		}
	}

	[[gnu::always_inline]] V parse_conditional() noexcept { return conditional_tail(parse_binary(1)); }

	// `?:` after its condition.
	V conditional_tail(V condition) noexcept {
		if (!take('?'))
			return condition;
		// Exactly one branch runs. Both are parsed, because a malformed branch is a
		// malformed expression whichever way the condition went.
		const bool truth = condition.truth();
		const bool live = _live;
		if (!truth)
			_live = false;
		const V when_true = parse_assignment();
		_live = live;
		if (!take(':')) {
			fail_words("expected ':'", "bad math expression: ':' expected");
			return {};
		}
		if (truth)
			_live = false;
		const nesting level{*this};
		if (level.too_deep)
			return {};
		const V when_false = parse_conditional();
		_live = live;
		return truth ? when_true : when_false;
	}

	[[gnu::always_inline]] V parse_binary(uint8_t min_precedence) noexcept {
		return climb(parse_unary(), min_precedence);
	}

	// Precedence climbing from a parsed left operand: every operator at least as
	// tight as `min_precedence` is applied here, its right operand parsed one level
	// tighter, which is what makes each of them left associative.
	V climb(V value, uint8_t min_precedence) noexcept {
		for (;;) {
			skip_blanks();
			const binary_token t = classify_binary(_p, _end);
			const uint8_t precedence = _precedence[static_cast<size_t>(t.op)];
			if (precedence < min_precedence || t.op == binary_op::none)
				return value;
			_p += t.length;
			const auto tighter = static_cast<uint8_t>(precedence + 1);
			switch (t.op) {
				case binary_op::pow: {
					// Right associative: the right operand takes another `**` at
					// this same level, so this recursion is bounded like every
					// other recursive production.
					const nesting level{*this};
					if (level.too_deep)
						return {};
					value = power(value, parse_binary(precedence));
				} break;
				case binary_op::logical_or: {
					// A true left operand settles the answer, so the right one is
					// skipped - `$((1 || (x=1)))` must not assign.
					const bool live = _live;
					const bool left = value.truth();
					if (left)
						_live = false;
					const V rhs = parse_binary(tighter);
					_live = live;
					value = answer(left || rhs.truth());
				} break;
				case binary_op::logical_and: {
					// Mirror of `||`: a false left operand settles the answer.
					const bool live = _live;
					const bool left = value.truth();
					if (!left)
						_live = false;
					const V rhs = parse_binary(tighter);
					_live = live;
					value = answer(left && rhs.truth());
				} break;
				case binary_op::logical_xor: {
					// zsh's `^^`: both sides always count. Not an operator elsewhere.
					if (!zsh()) {
						_p -= t.length;
						trailing_failure();
						return {};
					}
					const V rhs = parse_binary(tighter);
					value = answer(value.truth() != rhs.truth());
				} break;
				case binary_op::div:
				case binary_op::mod: {
					const V divisor = parse_binary(tighter);
					if (!(value.is_float || divisor.is_float) && divisor.i == 0) {
						if (divide_by_zero())
							return {};
						// Returning would abandon the rest of a skipped operand mid-text,
						// and what was left of it would fail the expression that skipped it.
						value = {};
					} else {
						value = divide(t.op, value, divisor);
					}
				} break;
				case binary_op::format:
					--_p;
					if (!format_after_operand())
						return value;
					break;
				default: {
					const V rhs = parse_binary(tighter);
					value = binary(t.op, value, rhs);
				} break;
			}
		}
	}

	V parse_unary() noexcept {
		const nesting level{*this};
		if (level.too_deep)
			return {};
		skip_blanks();
		if (_p == _end) {
			fail_expected("unexpected end of expression", "operand");
			return {};
		}
		const char c = *_p;
		// The two operands nearly every expression is made of, before the switch.
		if (is_digit(c))
			return parse_number();
		if (const char* const stop = name_end(_p); stop != _p) {
			const std::string_view name{_p, static_cast<size_t>(stop - _p)};
			_p = stop;
			if constexpr (Wide) {
				if (stop != _end && *stop == '(' && zsh()) [[unlikely]]
					return call(name);
			}
			if (name.size() == 3 && zsh()) [[unlikely]] {
				V constant;
				if (named_constant(name, constant))
					return constant;
			}
			if (_p != _end && *_p == '[') [[unlikely]]
				return element_operand(name);
			return named_operand(name);
		}
		switch (c) {
			case '+':
			case '-': {
				// `++name` and `--name` (#273, zsh and bash). Before anything but a
				// name they are two unary operators, as bash and dash read `--5`.
				if (peek(1) == c) {
					const char* at = _p + 2;
					while (at != _end && is_blank_byte(*at))
						++at;
					if (const char* const stop = name_end(at); stop != at) {
						lvalue lv{std::string_view{at, static_cast<size_t>(stop - at)}};
						_p = stop;
						if (_p != _end && *_p == '[' && (++_p, !subscript(lv)))
							return {};
						V value = stepped(read_lvalue(lv), c == '+');
						store(lv, value);
						// `++a++`: what `++a` answers is a value, not a variable.
						const char after = peek();
						if ((after == '+' || after == '-') && peek(1) == after) {
							fail_lvalue();
							return {};
						}
						return value;
					}
				}
				++_p;
				const V operand = parse_unary();
				if (c == '+')
					return operand;
				return operand.is_float ? make_real(-operand.d)
				                        : V{wrap_neg(operand.i)};
			}
			case '!': ++_p; return answer(!parse_unary().truth());
			case '~': ++_p; return V{~parse_unary().as_integer()};
			case '(': {
				++_p;
				const V value = parse_comma();
				if (!take(')')) {
					if (classify_assignment(_p, _end).length != 0)
						fail_words("expected ')'", "bad math expression: lvalue required");
					else
						fail_words("expected ')'", "bad math expression: ')' expected");
				}
				return value;
			}
			case '#':
				if (zsh())
					return character_code();
				break;
			case '[':
				if (zsh())
					return output_format();
				break;
			case '?':
				// zsh's `$((?))`, the last status.
				if (zsh()) {
					++_p;
					return static_cast<V>(_vars.status_value());
				}
				break;
			case '.':
				if (zsh() && is_digit(peek(1)))
					return number_slowly(_p);
				break;
			default: break;
		}
		operand_failure();
		return {};
	}

	// zsh's `name(args)` (#444), `_p` on the `(`: a function `functions -M`
	// named. The arguments are expressions, evaluated here and handed over as
	// text; `-s` hands over the text itself. A name nothing defines is an error
	// only where the call would have been made.
	[[gnu::cold, gnu::noinline]] V call(std::string_view name) noexcept {
		const char* const open = _p;
		int parentheses = 0;
		for (; _p != _end; ++_p) {
			if (*_p == '(')
				++parentheses;
			else if (*_p == ')' && --parentheses == 0)
				break;
		}
		if (_p == _end) {
			fail_words("expected ')'", "bad math expression: ')' expected");
			return {};
		}
		const std::string_view inside{open + 1, static_cast<size_t>(_p - open - 1)};
		++_p;
		const std::string_view whole{name.data(), static_cast<size_t>(_p - name.data())};
		if (!_live || _failed)
			return {};
		const math_function* const found = _vars.find_math_function(name);
		if (found == nullptr) {
			fail_call("unknown function", name);
			return {};
		}
		// A copy: an argument may itself call a function that redefines it.
		const math_function f = *found;
		tl::vector<tl::small_string> args;
		if (f.string) {
			args.emplace_back(inside);
		} else {
			evaluator each{inside, _vars, static_cast<arith_modes>(_mode & ~arith_want_base), _depth, _recursion,
			               _frames};
			if (_out_spec)
				each.take_format(*this);
			each.arguments(args);
			if (each._out_spec)
				take_format(each);
			if (!each._unset_name.empty() && _unset_name.empty())
				_unset_name = each._unset_name;
			if (each._failed) {
				_refused = _refused || each._refused;
				fail_words(each._error, each._zsh_error);
				return {};
			}
		}
		const auto count = static_cast<int>(args.size());
		if (count < f.min || (f.max >= 0 && count > f.max)) {
			fail_call("wrong number of arguments", whole);
			return {};
		}
		const int8_t before = _vars.literal_base;
		const math_call_end end = _vars.call_math_function(f, args);
		_vars.literal_base = before;
		switch (end) {
			case math_call_end::ok: break;
			case math_call_end::left:
				_refused = true;
				fail("the shell is leaving");
				return {};
			case math_call_end::no_shell_function:
				fail_call("no such function",
				          f.shell_function.empty() ? name : f.shell_function.view());
				return {};
		}
		const V value = t_last_value;
		// What a call answers is a value, not a variable.
		skip_blanks();
		const char c = peek();
		if (classify_assignment(_p, _end).length != 0 || ((c == '+' || c == '-') && peek(1) == c))
			fail_call("not an identifier", whole);
		return value;
	}

	// The whole text as call()'s arguments, as `$(( ))` would print each one.
	void arguments(tl::vector<tl::small_string>& out) noexcept {
		skip_blanks();
		while (_p != _end) {
			const V value = parse_assignment();
			if (_failed)
				return;
			t_last_value = value;
			if (value.is_float) {
				char text[64];
				out.emplace_back(std::string_view{text, format_float(value.d, 0, 0, text, sizeof text)});
			} else {
				out.emplace_back(tl::decimal{value.i});
			}
			if (!take(','))
				break;
			skip_blanks();
		}
		if (_p != _end)
			trailing_failure();
	}

	// zsh's `unknown function: f` and its like.
	void fail_call(const char* why, std::string_view what) noexcept {
		if (_failed)
			return;
		std::snprintf(t_zsh_words, sizeof t_zsh_words, "%s: %.*s", why,
		              static_cast<int>(what.size()), what.data());
		fail_words(t_zsh_words, t_zsh_words);
	}

	// `name[index]` as an operand, `_p` on the `[`.
	[[gnu::noinline]] V element_operand(std::string_view name) noexcept {
		lvalue lv{name};
		++_p;
		if (!subscript(lv))
			return {};
		return operand(lv);
	}

	// A name read as an operand, `_p` just past it. Variables are read WITHOUT `$`
	// inside arithmetic, and an unset or non-numeric one is 0 rather than an
	// error - which is what lets `i=$((i+1))` work without initialising i.
	[[gnu::always_inline]] V named_operand(std::string_view name) noexcept {
		const V value = read_variable(name);
		// `name++` and `name--` answer the old value (#273). Blanks may come
		// between, as in bash and zsh.
		skip_blanks();
		const char c = peek();
		if ((c == '+' || c == '-') && peek(1) == c) {
			_p += 2;
			V next = stepped(value, c == '+');
			store_variable(name, next);
		}
		return value;
	}

	// The same for an element.
	[[gnu::noinline]] V operand(const lvalue& lv) noexcept {
		skip_blanks();
		const char c = peek();
		const bool steps = (c == '+' || c == '-') && peek(1) == c;
		if (steps && leaves_element_to_wide())
			return {};
		const V value = read_lvalue(lv);
		if (steps) {
			_p += 2;
			V next = stepped(value, c == '+');
			store(lv, next);
		}
		return value;
	}

	// A constant, as forcefloat reads it.
	[[nodiscard]] V constant(uint64_t magnitude) const noexcept {
		// forcefloat always takes the wide pass.
		if constexpr (Wide) {
			if ((_mode & arith_force_float) != 0) [[unlikely]]
				return arith_value::real(static_cast<double>(magnitude));
		}
		return V{static_cast<int64_t>(magnitude)};
	}

	[[nodiscard]] static uint64_t literal_limit() noexcept {
		// The limit comes from the numeric policy table (#63) rather than from an
		// INT64_MAX written out here, so this site and the fourteen others answer
		// one question in one place. Saturating is still THIS caller's choice: the
		// mechanism reports that the value ran past the range and hands back the
		// clamped magnitude, and what that means is decided here.
		return static_cast<uint64_t>(policy_for(numeric_site::arithmetic_literal).high);
	}

	// THE CONSTANT EVERY LOOP COUNTER IS: decimal, no leading `0`, and no byte
	// after it that a longer constant could continue with. Both readings take
	// it with one scan and one table look; everything else is read below.
	[[gnu::always_inline]] V parse_number() noexcept {
		if (*_p != '0') [[likely]] {
			const digit_run run = scan_digits(rest(), 10, literal_limit());
			const char* const after = _p + run.consumed;
			if (after == _end || !kContinuesConstant[static_cast<unsigned char>(*after)]) [[likely]] {
				if (run.overflowed && bash()) [[unlikely]]
					return constant(bash_digits(10));
				_p = after;
				return constant(run.value);
			}
		}
		return any_number();
	}

	[[gnu::noinline]] V any_number() noexcept {
		if (zsh())
			return zsh_number();
		if (bash())
			return bash_number();
		// C bases, as POSIX requires: 0x hex, leading 0 octal, otherwise decimal.
		// Without octalzeroes a leading 0 is decimal, as in zsh (#339).
		uint64_t base = 10;
		if (peek() == '0' && (peek(1) == 'x' || peek(1) == 'X')) {
			base = 16;
			_p += 2;
		} else if (peek() == '0' && peek(1) >= '0' && peek(1) <= '7' &&
		           (_mode & arith_octal_zeroes) != 0) {
			base = 8;
			++_p;
		}

		// A literal too large to represent SATURATES at INT64_MAX, which is dash's
		// answer in each of the three bases. The digits are consumed either way -
		// scan_digits keeps reading past the one that overflowed - because the
		// literal ends where it ends, and stopping early would leave the rest of it
		// behind to be parsed as though it were operators, turning a representable
		// answer into a syntax error.
		const digit_run run = scan_digits(rest(), base, literal_limit());
		_p += run.consumed;
		// "0x" with nothing after it names no number. A bare "0" is a valid decimal
		// zero and the octal branch above has already eaten its leading digit, so
		// only the hex prefix can leave the scan with nothing to read.
		if (run.consumed == 0 && base == 16)
			fail("malformed number");
		// bash's `base#digits`: `16#ff`, `2#101`.
		if (base == 10 && peek() == '#') [[unlikely]]
			return based(run.value, false);
		return V{static_cast<int64_t>(run.value)};
	}

	// A constant as bash reads one: `0x`, a leading 0 for octal, `base#digits`.
	V bash_number() noexcept {
		uint64_t base = 10;
		if (peek() == '0' && (peek(1) == 'x' || peek(1) == 'X')) {
			base = 16;
			_p += 2;
		} else if (peek() == '0' && (_mode & arith_octal_zeroes) != 0) {
			base = 8;
		}
		uint64_t value = bash_digits(base);
		if (peek() == '#' && !_failed) {
			if (base != 10 || value < 2 || value > 64) {
				fail("invalid base");
				return {};
			}
			++_p;
			const char* const start = _p;
			value = bash_digits(value);
			if (_p == start)
				fail("invalid integer constant");
		}
		return constant(value);
	}
	uint64_t bash_digits(uint64_t base) noexcept {
		const bash_digit_run found = scan_digits_bash(rest(), base);
		_p += found.consumed;
		if (found.bad)
			fail("value too great for base");
		return found.value;
	}

	// `base#digits`, `_p` at the `#`.
	V based(uint64_t base, bool underscores) noexcept {
		++_p;
		if (base < 2 || base > 36) {
			fail_base(base);
			return {};
		}
		const digit_run run = underscores ? scan_digits_underscored(rest(), base, literal_limit())
		                                  : scan_digits(rest(), base, literal_limit());
		_p += run.consumed;
		if (zsh())
			note_base(base);
		return constant(run.value);
	}

	// A constant as zsh reads one: `0x` and `0b` prefixes, `_` among the
	// digits, `base#digits`, and a float when a `.` or an exponent follows the
	// digits. The plain decimal integer every loop counter is costs one scan
	// and one look at the byte after it.
	V zsh_number() noexcept {
		const char* const start = _p;
		if (*_p == '0' && _p + 1 < _end) [[unlikely]] {
			const char x = static_cast<char>(_p[1] | 0x20);
			if (x == 'x' || x == 'b') {
				_p += 2;
				const digit_run run =
					scan_digits_underscored(rest(), x == 'x' ? 16 : 2, literal_limit(), true);
				_p += run.consumed;
				note_base(x == 'x' ? 16 : 2);
				return constant(run.value);
			}
		}
		const digit_run run = scan_digits(rest(), 10, literal_limit());
		const char* const after = _p + run.consumed;
		if (after != _end) {
			switch (*after) {
				case '.':
				case 'e':
				case 'E':
				case '_': return number_slowly(start);
				case '#':
					_p = after;
					return based(run.value, true);
				default: break;
			}
		}
		if ((_mode & arith_octal_zeroes) != 0 && *start == '0' && run.consumed > 1) [[unlikely]] {
			// octalzeroes: the run again in base 8, which stops at an 8 or a 9
			// and leaves it for the caller to refuse.
			const digit_run octal = scan_digits(rest(), 8, literal_limit());
			_p += octal.consumed;
			note_base(8);
			return constant(octal.value);
		}
		_p = after;
		return constant(run.value);
	}

	// The constants zsh_number sends here: a float, or digits with `_` in them.
	[[gnu::noinline]] V number_slowly(const char* start) noexcept {
		const char* q = start;
		while (q != _end && (is_digit(*q) || *q == '_'))
			++q;
		if (q != _end && (*q == '.' || *q == 'e' || *q == 'E')) {
			const float_run f = scan_float(rest(), true);
			if (f.consumed == 0) {
				fail("bad floating point constant");
				return {};
			}
			_p = start + f.consumed;
			if (_p != _end && *_p == '.') {
				fail("bad floating point constant");
				return {};
			}
			return make_real(f.value);
		}
		const uint64_t base = (_mode & arith_octal_zeroes) != 0 && *start == '0' ? 8 : 10;
		const digit_run run = scan_digits_underscored(rest(), base, literal_limit());
		_p += run.consumed;
		if (base == 10 && peek() == '#')
			return based(run.value, true);
		if (base == 8)
			note_base(8);
		return constant(run.value);
	}

	// zsh's `#name` and `##c`: the code of a character. `##` takes the
	// next character, as a key binding spells one (`##\C-a`, `##^A`, `##\e`);
	// `#name` the first character of name's value. `#` alone is 0.
	[[gnu::noinline]] V character_code() noexcept {
		++_p;
		if (_p != _end && (*_p == '#' || *_p == '\\')) {
			if (*_p == '#')
				++_p;
			if (_p == _end) {
				fail_words("character missing after ##",
				           "bad math expression: character missing after ##");
				return {};
			}
			return V{read_key()};
		}
		const char* const stop = name_end(_p);
		if (stop == _p)
			return {};
		const std::string_view name{_p, static_cast<size_t>(stop - _p)};
		_p = stop;
		// `#name[sub]` is 0 in zsh: it looks for a parameter of that whole name.
		if (_p != _end && *_p == '[') [[unlikely]] {
			for (int open = 0; _p != _end;) {
				const char c = *_p++;
				open += c == '[' ? 1 : c == ']' ? -1 : 0;
				if (open == 0)
					break;
			}
			return {};
		}
		std::string_view text;
		if (!_live || !_vars.read_text(name, text) || text.empty())
			return {};
		// A byte that starts no character is its own value, as zsh reads it.
		const grapheme::decoded d = grapheme::decode(text, 0);
		return V{d.valid ? static_cast<int64_t>(d.cp) : static_cast<int64_t>(static_cast<unsigned char>(text[0]))};
	}

	// One key as zsh's getkeystring reads it for `##`.
	int64_t read_key() noexcept {
		const char c = *_p;
		if (c == '^' && _p + 1 < _end) {
			const char k = _p[1];
			_p += 2;
			return k == '?' ? 127 : (k & 0x1f);
		}
		if (c == '\\' && _p + 1 < _end) {
			const char e = _p[1];
			if ((e == 'C' || e == 'M') && peek(2) == '-' && _p + 3 < _end) {
				_p += 3;
				const int64_t k = read_key();
				return e == 'M' ? (k | 0x80) : (k == '?' ? 127 : (k & 0x1f));
			}
			_p += 2;
			switch (e) {
				case 'a': return 7;
				case 'b': return 8;
				case 'e':
				case 'E': return 27;
				case 'f': return 12;
				case 'n': return 10;
				case 'r': return 13;
				case 't': return 9;
				case 'v': return 11;
				case 'x': {
					const digit_run run = scan_digits(rest().substr(0, 2), 16, 255);
					_p += run.consumed;
					return static_cast<int64_t>(run.value);
				}
				default:
					if (e >= '0' && e <= '7') {
						--_p;
						const digit_run run = scan_digits(rest().substr(0, 3), 8, 255);
						_p += run.consumed;
						return static_cast<int64_t>(run.value);
					}
					return static_cast<unsigned char>(e);
			}
		}
		const grapheme::decoded d = grapheme::decode(rest(), 0);
		_p += d.length != 0 ? d.length : 1;
		return d.valid ? static_cast<int64_t>(d.cp) : static_cast<unsigned char>(c);
	}

	// zsh's `[#base]`, `[##base]` and `[#base_group]`: how the answer is
	// printed, not a value - the operand after it is. `[base]digits` is zsh's
	// old spelling of `base#digits`.
	[[gnu::noinline]] V output_format() noexcept {
		const char* const bracket = _p;
		if (is_digit(peek(1))) {
			++_p;
			const digit_run base = scan_digits(rest(), 10, 1000);
			_p += base.consumed;
			if (_p == _end || *_p != ']') {
				bad_format();
				return {};
			}
			++_p;
			if (base.value < 2 || base.value > 36) {
				fail_base(base.value);
				return {};
			}
			const digit_run run = scan_digits(rest(), base.value, literal_limit());
			_p += run.consumed;
			note_base(base.value);
			return constant(run.value);
		}
		if (!read_format())
			return {};
		if constexpr (!Wide) {
			// The writes still to be made have the form too.
			const std::string_view whole{_begin, static_cast<size_t>(_end - _begin)};
			if (whole.find('=') != whole.npos || whole.find("++") != whole.npos ||
			    whole.find("--") != whole.npos) {
				need_wide();
				return {};
			}
		}
		skip_blanks();
		if (_p == _end)
			return {};  // `[#16]` alone is zero in that base
		return starts_assignment(bracket) ? parse_assignment() : parse_unary();
	}

	void bad_format() noexcept { fail_words("bad output format", "bad output format specification"); }

	// `[#base]`, `_p` on the `[`.
	bool read_format() noexcept {
		if (peek(1) != '#') {
			bad_format();
			return false;
		}
		_p += 2;
		const bool bare = peek() == '#';
		if (bare)
			++_p;
		const digit_run base = scan_digits(rest(), 10, 1000);
		_p += base.consumed;
		bool grouped = false;
		uint64_t group = 0;
		if (peek() == '_') {
			++_p;
			grouped = true;
			const digit_run size = scan_digits(rest(), 10, 100);
			_p += size.consumed;
			group = size.consumed != 0 ? size.value : 3;
		}
		if ((base.consumed == 0 && !grouped) || peek() != ']') {
			bad_format();
			return false;
		}
		++_p;
		if (base.consumed != 0 && (base.value < 2 || base.value > 36)) {
			fail_base(base.value);
			return false;
		}
		_out_spec = true;
		_out_base = static_cast<uint8_t>(base.consumed != 0 ? base.value : 0);
		_out_bare = bare;
		_out_group = static_cast<uint8_t>(group);
		return true;
	}

	// `255 [#16]`, `_p` on the `[`. False when the expression does not go on
	// behind it, and `_p` is then where it was.
	[[gnu::cold, gnu::noinline]] bool format_after_operand() noexcept {
		if (!zsh())
			return false;
		if constexpr (!Wide) {
			need_wide();
			return false;
		}
		const char* const bracket = _p;
		if (is_digit(peek(1))) {
			fail_words("bad output format", "bad base syntax");
			return false;
		}
		if (!read_format())
			return false;
		skip_blanks();
		if (_p == _end || std::strchr(".(#~", *_p) == nullptr) {
			if (_p == _end || (!is_digit(*_p) && name_end(_p) == _p))
				return true;
		}
		_p = bracket;
		return false;
	}

	// `[#16] x = 255`: whether an assignment may begin at the `[` at `at`.
	[[nodiscard]] bool starts_assignment(const char* at) const noexcept {
		while (at != _begin && is_blank_byte(at[-1]))
			--at;
		if (at == _begin)
			return true;
		switch (at[-1]) {
			case '(':
			case ',': return true;
			case '=':
				return at - 1 == _begin || std::strchr("=!<>", at[-2]) == nullptr ||
				       (at - 2 != _begin && at[-2] != '=' && at[-3] == at[-2]);
			default: return false;
		}
	}
};

// `_` between every `group` digits of `digits`, counted from the right when
// `from_right`.
size_t put_grouped(std::string_view digits, uint8_t group, bool from_right, char* out,
                   size_t capacity) noexcept {
	size_t n = 0;
	for (size_t i = 0; i < digits.size() && n + 1 < capacity; ++i) {
		const size_t position = from_right ? digits.size() - i : i;
		if (i != 0 && position % group == 0 && n + 2 < capacity)
			out[n++] = '_';
		out[n++] = digits[i];
	}
	return n;
}

} // namespace

size_t format_float(double value, char kind, int precision, char* out, size_t capacity) noexcept {
	if (capacity == 0)
		return 0;
	if (value != value)
		return static_cast<size_t>(std::snprintf(out, capacity, "NaN"));
	if (value == HUGE_VAL || value == -HUGE_VAL)
		return static_cast<size_t>(std::snprintf(out, capacity, "%sInf", value < 0 ? "-" : ""));
	int n = 0;
	if (kind == 'e')
		n = std::snprintf(out, capacity, "%.*e", precision > 0 ? precision - 1 : 0, value);
	else if (kind == 'f')
		n = std::snprintf(out, capacity, "%.*f", precision, value);
	else
		n = std::snprintf(out, capacity, "%.17g", value);
	if (n < 0)
		return 0;
	size_t length = static_cast<size_t>(n) < capacity ? static_cast<size_t>(n) : capacity - 1;
	// zsh's default form says it is a float: `3.`, never `3`.
	if (kind == 0 && std::memchr(out, '.', length) == nullptr &&
	    std::memchr(out, 'e', length) == nullptr && length + 1 < capacity) {
		out[length++] = '.';
		out[length] = '\0';
	}
	return length;
}

size_t format_arithmetic(int64_t value, const arithmetic_format& f, char* out,
                         size_t capacity) noexcept {
	if (f.is_float && f.base == 0) {
		char plain[64];
		const size_t n = format_float(f.real, 0, 0, plain, sizeof plain);
		const std::string_view text{plain, n};
		if (f.group == 0 || text.find_first_of("eIN") != std::string_view::npos) {
			const size_t m = n < capacity ? n : capacity - 1;
			std::memcpy(out, plain, m);
			return m;
		}
		// zsh groups the whole part from the point leftward and the fraction
		// from the point rightward: 610_351.562_5.
		size_t at = 0;
		size_t k = 0;
		if (text[0] == '-')
			out[k++] = '-', at = 1;
		const size_t point = text.find('.');
		k += put_grouped(text.substr(at, point - at), f.group, true, out + k, capacity - k);
		if (k + 1 < capacity)
			out[k++] = '.';
		k += put_grouped(text.substr(point + 1), f.group, false, out + k, capacity - k);
		return k;
	}
	const int64_t v = value;
	const uint64_t magnitude = v < 0 ? uint64_t{0} - static_cast<uint64_t>(v) : static_cast<uint64_t>(v);
	const unsigned base = f.base != 0 ? f.base : 10;
	char digits[72];
	size_t d = sizeof digits;
	uint64_t m = magnitude;
	do {
		const auto digit = static_cast<unsigned>(m % base);
		digits[--d] = static_cast<char>(digit < 10 ? '0' + digit : 'A' + digit - 10);
		m /= base;
	} while (m != 0);
	size_t k = 0;
	if (v < 0)
		out[k++] = '-';
	if (f.base != 0 && base != 10 && !f.bare) {
		if (f.c_bases && base == 16) {
			out[k++] = '0';
			out[k++] = 'x';
		} else if (f.c_bases && base == 8 && f.octal_zeroes) {
			out[k++] = '0';
		} else {
			if (base >= 10)
				out[k++] = static_cast<char>('0' + base / 10);
			out[k++] = static_cast<char>('0' + base % 10);
			out[k++] = '#';
		}
	}
	const std::string_view text{digits + d, sizeof digits - d};
	if (f.group != 0)
		return k + put_grouped(text, f.group, true, out + k, capacity - k);
	const size_t n = text.size() < capacity - k ? text.size() : capacity - k - 1;
	std::memcpy(out + k, text.data(), n);
	return k + n;
}

arithmetic_result evaluate(std::string_view expression,
                           arithmetic_variables& vars) noexcept {
	arithmetic_result r;
	evaluate_into(expression, vars, vars.arithmetic_mode(), r);
	return r;
}

arithmetic_result evaluate(std::string_view expression, arithmetic_variables& vars,
                           arith_modes mode) noexcept {
	arithmetic_result r;
	evaluate_into(expression, vars, mode, r);
	return r;
}

// The integer pass, and the wide one when it gives way (see evaluator).
// forcefloat makes every constant a float, so it starts wide.
namespace {
// Each pass in a frame of its own, so the integer one pays for none of the
// wide one's registers and evaluate_into keeps only what a retry needs.
[[gnu::noinline]] bool run_wide(std::string_view expression, arithmetic_variables& vars,
                                arith_modes mode, arithmetic_result& out,
                                arithmetic_format* format) noexcept {
	return evaluator<true>{expression, vars, mode}.run(out, format);
}
[[gnu::noinline]] bool run_narrow(std::string_view expression, arithmetic_variables& vars,
                                  arith_modes mode, arithmetic_result& out,
                                  arithmetic_format* format) noexcept {
	return evaluator<false>{expression, vars, mode}.run(out, format);
}

// While math functions exist: the same two passes, on a copy of the text when a
// function may run - the text can be a variable's own value, and the function
// may assign to it - with the answer recorded for the function this evaluation
// may itself be in.
[[gnu::cold, gnu::noinline]] void evaluate_with_calls(std::string_view expression,
                                                      arithmetic_variables& vars, arith_modes mode,
                                                      arithmetic_result& out,
                                                      arithmetic_format* format) noexcept {
	if (t_open_evaluations >= kMaxEvaluations) {
		std::snprintf(t_zsh_words, sizeof t_zsh_words, "math recursion limit exceeded: %.*s",
		              static_cast<int>(std::min<size_t>(expression.size(), 100)), expression.data());
		out.ok = false;
		out.error = out.zsh_error = t_zsh_words;
		return;
	}
	arithmetic_format own;
	arithmetic_format* const form = format != nullptr ? format : &own;
	++t_open_evaluations;
	if ((mode & (arith_force_float | arith_no_narrow)) != 0 || !run_narrow(expression, vars, mode, out, form)) {
		const tl::small_string text{expression};
		(void)run_wide(text.view(), vars, mode, out, form);
		if (!out.unset_name.empty()) {
			const size_t n = std::min(out.unset_name.size(), sizeof t_nested_unset);
			std::memmove(t_nested_unset, out.unset_name.data(), n);
			out.unset_name = std::string_view{t_nested_unset, n};
		}
	}
	--t_open_evaluations;
	if (out.ok)
		t_last_value = out.formatted && form->is_float ? arith_value::real(form->real)
		                                               : arith_value{out.value};
}
} // namespace

void note_math_value(int64_t value) noexcept { t_last_value = arith_value{value}; }
void note_math_value(double value) noexcept { t_last_value = arith_value::real(value); }

void evaluate_into(std::string_view expression, arithmetic_variables& vars, arith_modes mode,
                   arithmetic_result& out, arithmetic_format* format) noexcept {
	if ((mode & (arith_force_float | arith_calls | arith_no_narrow)) != 0) [[unlikely]] {
		if ((mode & arith_calls) != 0)
			evaluate_with_calls(expression, vars, mode, out, format);
		else
			(void)run_wide(expression, vars, mode, out, format);
		return;
	}
	if (!run_narrow(expression, vars, mode, out, format)) [[unlikely]]
		(void)run_wide(expression, vars, mode, out, format);
}

} // namespace lesh::runtime
