#include "runtime/arithmetic.h"
#include "substrate/unwind_canary.h"

#include "substrate/char_utils.h"
#include "substrate/numeric.h"

#include <iterator>


namespace lesh::runtime {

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
//     is a saturated INT64_MAX negated - dash says -9223372036854775807.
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
// INT64_MIN. A negative exponent is the caller's error to raise.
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
// other one is left associative.
enum class binary_op : uint8_t {
	none, logical_or, logical_and, bit_or, bit_xor, bit_and, eq, ne,
	lt, le, gt, ge, shl, shr, add, sub, mul, div, mod, pow, count_,
};

// THE TWO PRECEDENCE TABLES (#340), higher binding tighter, indexed by
// binary_op. C's, which POSIX requires and cprecedences selects, puts `**`
// just below the unary operators. zsh's own (its math.c z_prec, and the
// manual's "Arithmetic Evaluation") binds the shifts, then `&`, `^` and `|`,
// tighter than `**`, and `**` tighter than `*`: `1 << 2 + 1` is 5 and
// `1 & 2 == 2` is 0. The unary operators bind tighter than either table.
inline constexpr uint8_t kCPrecedence[] = {
	0, 1, 2, 3, 4, 5, 6, 6, 7, 7, 7, 7, 8, 8, 9, 9, 10, 10, 10, 11,
};
inline constexpr uint8_t kZshPrecedence[] = {
	0, 1, 2, 8, 9, 10, 3, 3, 4, 4, 4, 4, 11, 11, 5, 5, 6, 6, 6, 7,
};
static_assert(std::size(kCPrecedence) == static_cast<size_t>(binary_op::count_));
static_assert(std::size(kZshPrecedence) == static_cast<size_t>(binary_op::count_));

struct binary_token {
	binary_op op;
	uint8_t precedence;  // C's; the evaluator reads its own table. 0 for none
	uint8_t length;
};

// What the byte at `p` begins as an infix operator, switching on that byte.
// Each answer is the one the recursive descent this replaced gave, operator by
// operator: `|=`, `^=`, `&=`, `*=` and `<<=` read as their FIRST operator - an
// assignment is only one at the start of an assignment, so `1|=2` is `|`
// followed by a malformed operand.
[[nodiscard]] inline binary_token classify_binary(const char* p, const char* end) noexcept {
	if (p == end)
		return {binary_op::none, 0, 0};
	const char next = p + 1 < end ? p[1] : '\0';
	switch (*p) {
		case '|':
			return next == '|' ? binary_token{binary_op::logical_or, 1, 2}
			                   : binary_token{binary_op::bit_or, 3, 1};
		case '&':
			return next == '&' ? binary_token{binary_op::logical_and, 2, 2}
			                   : binary_token{binary_op::bit_and, 5, 1};
		case '^': return {binary_op::bit_xor, 4, 1};
		case '=':
			return next == '=' ? binary_token{binary_op::eq, 6, 2}
			                   : binary_token{binary_op::none, 0, 0};
		case '!':
			return next == '=' ? binary_token{binary_op::ne, 6, 2}
			                   : binary_token{binary_op::none, 0, 0};
		case '<':
			if (next == '<') return {binary_op::shl, 8, 2};
			if (next == '=') return {binary_op::le, 7, 2};
			return {binary_op::lt, 7, 1};
		case '>':
			if (next == '>') return {binary_op::shr, 8, 2};
			if (next == '=') return {binary_op::ge, 7, 2};
			return {binary_op::gt, 7, 1};
		case '+': return {binary_op::add, 9, 1};
		case '-': return {binary_op::sub, 9, 1};
		case '*':
			return next == '*' ? binary_token{binary_op::pow, 11, 2}
			                   : binary_token{binary_op::mul, 10, 1};
		case '/': return {binary_op::div, 10, 1};
		case '%': return {binary_op::mod, 10, 1};
		default: return {binary_op::none, 0, 0};
	}
}

// The assignment operators, `=` and the eleven compound forms, by the bytes
// after a name - blanks between allowed, as in bash and zsh, though a newline
// there is not one (it never was). `kind` is the binary operator a compound one
// applies, or `none` for the plain `=`; `length` 0 is no assignment.
struct assignment_token {
	binary_op kind;
	bool power;
	uint8_t length;
};

[[nodiscard]] inline assignment_token classify_assignment(const char* p,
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

[[nodiscard]] inline bool is_blank_byte(char c) noexcept {
	return c == ' ' || c == '\t' || c == '\n';
}
[[nodiscard]] inline bool is_name_first(char c) noexcept {
	return lesh::string_utils::is_valid_var_name_first_char(static_cast<unsigned char>(c));
}
[[nodiscard]] inline bool is_name_rest(char c) noexcept {
	return lesh::string_utils::is_valid_var_name_non_first_char(static_cast<unsigned char>(c));
}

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
class evaluator {
public:
	evaluator(std::string_view text, arithmetic_variables& vars, uint8_t mode) noexcept
		: _p(text.data()), _end(text.data() + text.size()), _vars(vars),
		  _mode(mode),
		  _precedence((_mode & arith_c_precedences) != 0 ? kCPrecedence : kZshPrecedence) {}

	arithmetic_result run() noexcept {
		const int64_t value = parse_comma();
		skip_blanks();
		if (_failed)
			return {0, false, _error, {}, _refused};
		if (_p != _end)
			return {0, false, "unexpected character", {}, false};
		return {value, true, nullptr, _unset_name, false};
	}

private:
	const char* _p;
	const char* _end;
	arithmetic_variables& _vars;
	uint8_t _mode;
	const uint8_t* _precedence;
	bool _failed = false;
	bool _refused = false;
	// False while parsing an operand a short-circuit skipped. See the note above
	// the class: the text is still read, nothing it describes is done.
	bool _live = true;
	const char* _error = nullptr;
	// How many of the recursive productions are open. See kMaxNesting.
	int _depth = 0;
	// The first name read that the caller had never set. Only the first, because
	// that is the one `set -u` reports and the evaluation stops mattering after it.
	std::string_view _unset_name;

	[[nodiscard]] int64_t read_variable(std::string_view name) noexcept {
		// An operand that was not evaluated read nothing, so it owes the caller no
		// unset name either: `set -u; echo $((0 && y))` is not a nounset error. zsh,
		// which applies nounset inside arithmetic as lesh does, agrees; dash prints
		// the same 0 for the simpler reason that it never applies nounset there.
		if (!_live)
			return 0;
		// One lookup answers both questions: whether the name is set, for `set -u`,
		// and what it holds.
		bool is_set = true;
		const int64_t value = _vars.read_number(name, is_set);
		if (!is_set && _unset_name.empty())
			_unset_name = name;
		return value;
	}

	void fail(const char* why) noexcept {
		if (!_failed) {
			_failed = true;
			_error = why;
		}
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
	// levels too.
	static constexpr int kMaxNesting = 1024;

	// One level of a recursive production, refused past kMaxNesting. A counter and
	// a compare, which is all the guard may cost: the evaluator is on the path of
	// every `$(( ))`.
	struct nesting : private unwind_canary::guard {
		evaluator& e;
		bool too_deep;
		explicit nesting(evaluator& owner) noexcept
			: e(owner), too_deep(++owner._depth > kMaxNesting) {
			if (too_deep)
				e.fail("nested too deeply");
		}
		~nesting() { --e._depth; }
		nesting(const nesting&) = delete;
		nesting& operator=(const nesting&) = delete;
	};

	void skip_blanks() noexcept {
		while (_p != _end && is_blank_byte(*_p))
			++_p;
	}

	[[nodiscard]] char peek(size_t ahead = 0) const noexcept {
		return _p + ahead < _end ? _p[ahead] : '\0';
	}

	// True and past it when the next byte, after blanks, is `c`.
	bool take(char c) noexcept {
		skip_blanks();
		if (_p == _end || *_p != c)
			return false;
		++_p;
		return true;
	}

	[[nodiscard]] const char* name_end(const char* at) const noexcept {
		while (at != _end && is_name_rest(*at))
			++at;
		return at;
	}

	int64_t parse_comma() noexcept {
		int64_t value = parse_assignment();
		while (take(','))
			value = parse_assignment();
		return value;
	}

	int64_t parse_assignment() noexcept {
		const nesting level{*this};
		if (level.too_deep)
			return 0;
		skip_blanks();
		if (_p == _end || !is_name_first(*_p))
			return parse_conditional();

		// An assignment needs a NAME on the left, so the name is read first and the
		// operator after it decides. A name that is not assigned to is the operand
		// it would have been anyway, read once rather than re-lexed.
		const char* const start = _p;
		const char* const stop = name_end(start + 1);
		const std::string_view name{start, static_cast<size_t>(stop - start)};
		const char* after = stop;
		while (after != _end && (*after == ' ' || *after == '\t'))
			++after;
		const assignment_token op = classify_assignment(after, _end);
		if (op.length != 0) {
			_p = after + op.length;
			const int64_t rhs = parse_assignment();
			if (op.kind == binary_op::none && !op.power) {
				store(name, rhs);
				return rhs;
			}
			const int64_t lhs = read_variable(name);
			const int64_t result = op.power ? power(lhs, rhs) : apply_compound(op.kind, lhs, rhs);
			// A readonly variable refuses the write. Failing the whole expression is
			// the only honest answer: `$((x+=1))` that reports a value it did not
			// store would be a lie the caller cannot see through. An assignment that
			// never happened cannot be refused, so a skipped one does not ask.
			store(name, result);
			return result;
		}

		_p = stop;
		int64_t value = 0;
		{
			// The unary level the operand would have been parsed under.
			const nesting unary{*this};
			if (unary.too_deep)
				return 0;
			value = name_operand(name);
		}
		return conditional_tail(climb(value, 1));
	}

	// One write, gated twice. Not when the operand was skipped (#56), and not
	// when the value failed to compute: `x=5; $((x/=0))` stored the 0 the failed
	// division answered, where bash and zsh leave x at 5 (#273). An assignment
	// that completed before a LATER failure stays - `y=3, 1/0` keeps y at 3 in
	// both.
	void store(std::string_view name, int64_t value) noexcept {
		if (!_live || _failed)
			return;
		if (!_vars.set(name, value)) {
			_refused = true;
			fail("readonly variable");
		}
	}

	// `**`'s one evaluation error, gated like division by zero.
	int64_t power(int64_t base, int64_t exponent) noexcept {
		if (exponent < 0) {
			if (_live)
				fail("exponent less than 0");
			return 0;
		}
		return wrap_pow(base, exponent);
	}

	// A compound assignment's operator, applied. Division by zero answers 0 and
	// fails, which store() then declines to write.
	int64_t apply_compound(binary_op op, int64_t a, int64_t b) noexcept {
		switch (op) {
			case binary_op::add: return wrap_add(a, b);
			case binary_op::sub: return wrap_sub(a, b);
			case binary_op::mul: return wrap_mul(a, b);
			case binary_op::div:
				if (b == 0) { divide_by_zero(); return 0; }
				return wrap_div(a, b);
			case binary_op::mod:
				if (b == 0) { divide_by_zero(); return 0; }
				return wrap_mod(a, b);
			case binary_op::shl: return static_cast<int64_t>(static_cast<uint64_t>(a) << (b & 63));
			case binary_op::shr: return a >> (b & 63);
			case binary_op::bit_and: return a & b;
			case binary_op::bit_xor: return a ^ b;
			case binary_op::bit_or: return a | b;
			default: return b;
		}
	}

	int64_t parse_conditional() noexcept { return conditional_tail(parse_binary(1)); }

	// `?:` after its condition.
	int64_t conditional_tail(int64_t condition) noexcept {
		if (!take('?'))
			return condition;
		// Exactly one branch runs. Both are parsed, because a malformed branch is a
		// malformed expression whichever way the condition went.
		const bool live = _live;
		if (condition == 0)
			_live = false;
		const int64_t when_true = parse_assignment();
		_live = live;
		if (!take(':')) {
			fail("expected ':'");
			return 0;
		}
		if (condition != 0)
			_live = false;
		const nesting level{*this};
		if (level.too_deep)
			return 0;
		const int64_t when_false = parse_conditional();
		_live = live;
		return condition != 0 ? when_true : when_false;
	}

	int64_t parse_binary(uint8_t min_precedence) noexcept {
		return climb(parse_unary(), min_precedence);
	}

	// Precedence climbing from a parsed left operand: every operator at least as
	// tight as `min_precedence` is applied here, its right operand parsed one level
	// tighter, which is what makes each of them left associative.
	int64_t climb(int64_t value, uint8_t min_precedence) noexcept {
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
						return 0;
					value = power(value, parse_binary(precedence));
				} break;
				case binary_op::logical_or: {
					// A true left operand settles the answer, so the right one is
					// skipped - `$((1 || (x=1)))` must not assign.
					const bool live = _live;
					if (value != 0)
						_live = false;
					const int64_t rhs = parse_binary(tighter);
					_live = live;
					value = (value != 0 || rhs != 0) ? 1 : 0;
				} break;
				case binary_op::logical_and: {
					// Mirror of `||`: a false left operand settles the answer.
					const bool live = _live;
					if (value == 0)
						_live = false;
					const int64_t rhs = parse_binary(tighter);
					_live = live;
					value = (value != 0 && rhs != 0) ? 1 : 0;
				} break;
				case binary_op::div:
				case binary_op::mod: {
					const int64_t divisor = parse_binary(tighter);
					if (divisor == 0) {
						if (divide_by_zero())
							return 0;
						// Returning would abandon the rest of a skipped operand mid-text,
						// and what was left of it would fail the expression that skipped it.
						value = 0;
					} else {
						value = t.op == binary_op::div ? wrap_div(value, divisor)
						                               : wrap_mod(value, divisor);
					}
				} break;
				default: {
					const int64_t rhs = parse_binary(tighter);
					value = apply_binary(t.op, value, rhs);
				} break;
			}
		}
	}

	[[nodiscard]] static int64_t apply_binary(binary_op op, int64_t a, int64_t b) noexcept {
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

	int64_t parse_unary() noexcept {
		const nesting level{*this};
		if (level.too_deep)
			return 0;
		skip_blanks();
		if (_p == _end) {
			fail("unexpected end of expression");
			return 0;
		}
		const char c = *_p;
		switch (c) {
			case '+':
			case '-': {
				// `++name` and `--name` (#273, zsh and bash). Before anything but a
				// name they are two unary operators, as bash and dash read `--5`.
				if (peek(1) == c) {
					const char* at = _p + 2;
					while (at != _end && is_blank_byte(*at))
						++at;
					if (at != _end && is_name_first(*at)) {
						const char* const stop = name_end(at + 1);
						const std::string_view name{at, static_cast<size_t>(stop - at)};
						_p = stop;
						const int64_t value = c == '+' ? wrap_add(read_variable(name), 1)
						                               : wrap_sub(read_variable(name), 1);
						store(name, value);
						return value;
					}
				}
				++_p;
				return c == '-' ? wrap_neg(parse_unary()) : parse_unary();
			}
			case '!': ++_p; return parse_unary() == 0 ? 1 : 0;
			case '~': ++_p; return ~parse_unary();
			case '(': {
				++_p;
				const int64_t value = parse_comma();
				if (!take(')'))
					fail("expected ')'");
				return value;
			}
			default: break;
		}
		if (c >= '0' && c <= '9')
			return parse_number();
		if (is_name_first(c)) {
			const char* const stop = name_end(_p + 1);
			const std::string_view name{_p, static_cast<size_t>(stop - _p)};
			_p = stop;
			return name_operand(name);
		}
		fail("unexpected character");
		return 0;
	}

	// A name read as an operand, `_p` just past it. Variables are read WITHOUT `$`
	// inside arithmetic, and an unset or non-numeric one is 0 rather than an
	// error - which is what lets `i=$((i+1))` work without initialising i.
	int64_t name_operand(std::string_view name) noexcept {
		const int64_t value = read_variable(name);
		// `name++` and `name--` answer the old value (#273). Blanks may come
		// between, as in bash and zsh.
		skip_blanks();
		const char c = peek();
		if ((c == '+' || c == '-') && peek(1) == c) {
			_p += 2;
			store(name, c == '+' ? wrap_add(value, 1) : wrap_sub(value, 1));
		}
		return value;
	}

	int64_t parse_number() noexcept {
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
		//
		// The limit comes from the numeric policy table (#63) rather than from an
		// INT64_MAX written out here, so this site and the fourteen others answer
		// one question in one place. Saturating is still THIS caller's choice: the
		// mechanism reports that the value ran past the range and hands back the
		// clamped magnitude, and what that means is decided here.
		const uint64_t limit =
			static_cast<uint64_t>(policy_for(numeric_site::arithmetic_literal).high);
		const digit_run run =
			scan_digits(std::string_view{_p, static_cast<size_t>(_end - _p)}, base, limit);
		_p += run.consumed;
		// "0x" with nothing after it names no number. A bare "0" is a valid decimal
		// zero and the octal branch above has already eaten its leading digit, so
		// only the hex prefix can leave the scan with nothing to read.
		if (run.consumed == 0 && base == 16)
			fail("malformed number");
		return static_cast<int64_t>(run.value);
	}
};

} // namespace

arithmetic_result evaluate(std::string_view expression,
                           arithmetic_variables& vars) noexcept {
	evaluator e{expression, vars, vars.arithmetic_mode()};
	return e.run();
}

arithmetic_result evaluate(std::string_view expression, arithmetic_variables& vars,
                           uint8_t mode) noexcept {
	evaluator e{expression, vars, mode};
	return e.run();
}

} // namespace lesh::runtime
