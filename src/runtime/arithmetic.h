#pragma once

#include "leshtl/heap.h"
#include "leshtl/small_string.h"
#include "leshtl/string.h"
#include "runtime/zsh_tables.h"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace lesh::runtime {

// How many associative arrays exist in the process (#365): a hash's storage
// counts itself in and out. A subscript asks it before anything else, a load
// and a branch, and asks its source whether the name is a hash only when it
// is not zero - so a script with no hash pays no call. A process with
// several shells shares it, which costs a shell with none a call, never a
// wrong answer.
inline std::atomic<uint32_t> g_hashes_alive{0};

// Arithmetic expansion: $(( )). See issue #30.
//
// A separate mini-parser, not part of the shell grammar. Arithmetic is a
// genuinely different language - infix with precedence, no words, no quoting,
// variables read WITHOUT `$` - so folding it into the shell grammar would cost
// more than it saves. Every shell surveyed in #14 reaches the same conclusion.

// Reading and writing variables during evaluation. Arithmetic both reads
// (`$((i + 1))`) and ASSIGNS (`$((i = 3))`, `$((i += 1))`), which is why this is
// its own port rather than the expander's read-only parameter_source.
// zsh's options that change what an expression MEANS, as the port reports
// them. The first two are on for a port that says nothing, which is C's
// reading and POSIX's: the sh and bash presets set both, the lesh and zsh
// presets neither.
using arith_modes = uint16_t;  // a set of these
// The bits evaluate_into tests together - force_float, calls, no_narrow - are
// neighbours, so the test is one instruction.
enum arithmetic_mode : arith_modes {
	// A leading `0` makes a constant octal (#339). Off, `010` is ten.
	arith_octal_zeroes = 1u << 0,
	// C's precedence table (#340). Off, zsh's own, which binds the shifts and
	// the bitwise operators tighter than `**` and `*`, and `**` looser than
	// them; see arithmetic.cpp.
	arith_c_precedences = 1u << 1,
	// ZSH'S ARITHMETIC, the zsharithmetic option: floating point
	// (`1.5`, `1e3`, Inf and NaN), `0b101`, `_` inside a constant, `#c` and
	// `##c` character codes, `[#16]` output bases, `^^`, `**` with a negative
	// exponent, `$(( ))` as zero, and a variable whose value is not a number
	// read as an EXPRESSION. Off - the sh and bash presets - none of it parses.
	arith_zsh = 1u << 2,
	// zsh's forcefloat: constants and integer variables read as floating point.
	arith_force_float = 1u << 6,
	// zsh's cbases: `[#16]` prints `0xFF` rather than `16#FF`.
	arith_c_bases = 1u << 3,
	// `$(( ))` and `(( ))` with nothing in them are zero under arith_zsh, as in
	// zsh; a subscript or any other operand that is blank stays an error.
	arith_blank_zero = 1u << 4,
	// `functions -M` has named a math function (#444), so `name(args)` may run
	// shell code: evaluate_into keeps the text it reads and records each answer
	// for the function's own. Without the bit every call is an unknown one.
	arith_calls = 1u << 7,
	// BASH'S ARITHMETIC (#469): a variable's text is read as an expression, as
	// under arith_zsh but without floats; bases run to 64; and a digit past a
	// constant's base, `08` or `16#g`, is an error.
	arith_bash = 1u << 5,
	// Some number shows fewer characters than it has (`integer -Z 2 i=123`), so
	// the integer pass, which reads a variable's text, may not run.
	arith_no_narrow = 1u << 8,
	// The caller asks only whether the answer is zero, as `(( ))` does: a float's
	// is 1 or 0, not its integer part, which `(( 0.5 ))` has none of.
	arith_truth = 1u << 9,
	// The caller keeps the base of the last constant (literal_base): an
	// assignment to an integer variable.
	arith_want_base = 1u << 10,
};

// ONE ARITHMETIC VALUE: an integer or, under zsh's reading, a double. Sixteen
// bytes, so a function returning one returns it in two registers; the integer
// path tests one byte and never touches the double.
struct arith_value {
	union {
		int64_t i;
		double d;
	};
	bool is_float;
	constexpr arith_value() noexcept : i(0), is_float(false) {}
	constexpr explicit arith_value(int64_t v) noexcept : i(v), is_float(false) {}
	[[nodiscard]] static constexpr arith_value real(double v) noexcept {
		arith_value r;
		r.d = v;
		r.is_float = true;
		return r;
	}
	[[nodiscard]] double as_double() const noexcept {
		return is_float ? d : static_cast<double>(i);
	}
	// Truncated toward zero, as zsh converts. NaN is 0, and a double past the
	// range saturates rather than being the undefined behaviour C's cast is.
	[[nodiscard]] int64_t as_integer() const noexcept;
	[[nodiscard]] bool truth() const noexcept { return is_float ? d != 0 : i != 0; }
};

// How an element write went: `a[i]=` in arithmetic.
enum class element_write : uint8_t { ok, refused, bad_subscript };

// THE INTEGER PASS'S WRITES. Arithmetic runs first as pure int64; when a
// float turns up part way through, that pass is undone and the expression is
// evaluated again with floats. A write the integer pass made is undone from
// the old text kept here. A target whose old text does not fit, or that is
// anything but a plain scalar, is not written by that pass at all.
struct arith_undo {
	// Raw rather than a string_view, so a log of these costs nothing to create.
	const char* name;
	uint32_t name_length;
	uint8_t length;
	char text[43];
	[[nodiscard]] std::string_view name_view() const noexcept { return {name, name_length}; }
};
enum class integer_write : uint8_t { ok, slow };

class arithmetic_variables {
public:
	virtual ~arithmetic_variables() = default;
	LESH_TL_CLASS_HEAP
	// Read once per evaluation.
	[[nodiscard]] virtual arith_modes arithmetic_mode() const noexcept {
		return arith_octal_zeroes | arith_c_precedences;
	}
	// An unset or non-numeric variable evaluates to 0 rather than erroring, which
	// is what makes `i=$((i+1))` work without initialising i first.
	[[nodiscard]] virtual int64_t get(std::string_view name) const = 0;
	// `$?`, for zsh's operand `?`.
	[[nodiscard]] virtual int64_t status_value() const noexcept { return 0; }
	// False when the write was REFUSED - a readonly variable - having already
	// reported it. `$((x=1))` on a readonly x is a variable assignment error, and
	// POSIX makes that fatal to a non-interactive shell, so the evaluator has to
	// be able to see the refusal rather than compute a value nothing stored.
	[[nodiscard]] virtual bool set(std::string_view name, int64_t value) = 0;
	// Whether the variable exists at all. get() cannot say - it answers 0 for
	// "unset" and for "set to 0" alike - and `set -u` has to tell them apart.
	[[nodiscard]] virtual bool defined(std::string_view name) const = 0;
	// get() and defined() in one: the value, with `is_set` saying whether the
	// variable exists. The evaluator asks this once per read; a table that can
	// answer both from one lookup overrides it (#325).
	[[nodiscard]] virtual int64_t read_number(std::string_view name, bool& is_set) const {
		is_set = defined(name);
		return get(name);
	}
	// THE READ THE EVALUATOR MAKES: read_number's answer, and - when the
	// value is set but is not an integer - its text in `expression`, which zsh's
	// reading evaluates (`x=1+2; $((x))` is 3, `x=3.5` is a float) and POSIX's
	// reads as 0. `expression` is left empty for a number.
	[[nodiscard]] virtual arith_value read_value(std::string_view name, bool& is_set,
	                                             std::string_view& expression) const {
		(void)expression;
		return arith_value{read_number(name, is_set)};
	}
	// The write the evaluator makes. `value` comes back as what was STORED: an
	// integer variable keeps the integer part of `x = 5.5 / 2`, and that is what
	// the assignment answers, as in zsh. The default stores an integer.
	[[nodiscard]] virtual bool set_value(std::string_view name, arith_value& value) {
		value = arith_value{value.as_integer()};
		return set(name, value.i);
	}
	// A variable's text, for zsh's `#name` (the code of its first character).
	[[nodiscard]] virtual bool read_text(std::string_view name, std::string_view& text) const {
		(void)name;
		(void)text;
		return false;
	}
	// set_value for a write `[#base]` came before: any variable but an integer or
	// a float takes the text in that form.
	[[nodiscard]] virtual bool set_shaped(std::string_view name, arith_value& value) {
		return set_value(name, value);
	}
	// That form while such a write is made, to an element too; else null.
	const struct arithmetic_format* output_form = nullptr;
	// zsh: an integer variable without an output base takes that of the last
	// constant read before the write, and one the write makes `[#base]`'s first.
	// The write follows set_value's; `output` is 0 for a variable that was there.
	virtual void keep_base(std::string_view name, int8_t literal, int8_t output) {
		(void)name, (void)literal, (void)output;
	}
	// Under arith_want_base, the base of the last constant that names one, 0 for none.
	int8_t literal_base = 0;
	// `name[index]`, the index as written - 1-based, or 0-based under
	// ksharrays, which the table applies. `expression` as for read_value.
	[[nodiscard]] virtual arith_value read_element(std::string_view name, int64_t index,
	                                               bool& is_set,
	                                               std::string_view& expression) const {
		(void)name;
		(void)index;
		(void)expression;
		is_set = false;
		return {};
	}
	[[nodiscard]] virtual element_write set_element_value(std::string_view name, int64_t index,
	                                                      arith_value& value) {
		(void)name;
		(void)index;
		(void)value;
		return element_write::bad_subscript;
	}
	// An associative array, whose subscript is a key: the text between the
	// brackets, not a number. Asked only at a `[`, and only while a hash exists
	// (`g_hashes_alive`, #365).
	[[nodiscard]] virtual bool is_keyed(std::string_view name) const noexcept {
		(void)name;
		return false;
	}
	[[nodiscard]] virtual arith_value read_keyed(std::string_view name, std::string_view key,
	                                             std::string_view& expression) const {
		(void)name;
		(void)key;
		(void)expression;
		return {};
	}
	[[nodiscard]] virtual element_write set_keyed(std::string_view name, std::string_view key,
	                                              arith_value& value) {
		(void)name;
		(void)key;
		(void)value;
		return element_write::bad_subscript;
	}
	// `a[(I)x]`: the text zsh's subscript flags find, `subscript` with its
	// brackets, and a write to the element they name. False when refused, and
	// reported.
	[[nodiscard]] virtual bool read_searched(std::string_view name, std::string_view subscript,
	                                         tl::string& found) {
		(void)name, (void)subscript, (void)found;
		return false;
	}
	[[nodiscard]] virtual element_write set_searched(std::string_view name,
	                                                 std::string_view subscript,
	                                                 arith_value& value) {
		(void)name, (void)subscript, (void)value;
		return element_write::bad_subscript;
	}
	// THE INTEGER PASS'S READ AND WRITE. read_integer is read_value for a
	// value that is an integer; `plain` false says it is not - a float, or text
	// zsh's reading evaluates - and the pass gives way to the full one.
	// write_integer stores a plain scalar's new digits, keeping its old text in
	// `undo`, and answers `slow`, having written nothing, for anything else.
	[[nodiscard]] virtual int64_t read_integer(std::string_view name, bool& is_set,
	                                           bool& plain) const {
		std::string_view expression;
		const arith_value v = read_value(name, is_set, expression);
		plain = !v.is_float && expression.empty();
		return v.is_float ? 0 : v.i;
	}
	[[nodiscard]] virtual integer_write write_integer(std::string_view name, int64_t value,
	                                                  arith_undo& undo) {
		(void)name;
		(void)value;
		(void)undo;
		return integer_write::slow;
	}
	// One write_integer undone.
	virtual void restore_integer(const arith_undo& undo) { (void)undo; }
	// parameter_source's, for a value read as an expression.
	[[nodiscard]] virtual bool leaves_to_read(std::string_view text) const {
		(void)text;
		return false;
	}
	// zsh's `name(args)` (#444). The entry is good until shell code runs.
	[[nodiscard]] virtual const math_function* find_math_function(
		std::string_view name) const noexcept {
		(void)name;
		return nullptr;
	}
	[[nodiscard]] virtual math_call_end call_math_function(const math_function& f,
	                                                       std::span<const tl::small_string> args) {
		(void)f;
		(void)args;
		return math_call_end::no_shell_function;
	}
	// The mode bits that come from zsh options lesh RECORDS rather than reads
	// from its option word - forcefloat and cbases - and arith_calls, kept current by the table
	// that owns them, so a reader takes them with one load and no call.
	[[nodiscard]] arith_modes recorded_mode() const noexcept { return _recorded_mode; }
	// zsh's posixstrings, recorded like the two above: a `$'...'` ends at a NUL.
	[[nodiscard]] bool strings_end_at_nul() const noexcept { return _strings_end_at_nul; }

protected:
	arith_modes _recorded_mode = 0;
	bool _strings_end_at_nul = false;
};

struct arithmetic_result {
	// The answer, as an integer: a floating-point one truncated toward zero.
	int64_t value = 0;
	bool ok = true;
	// True when the expression tried to ASSIGN to a variable that refused the
	// write, or called a math function the shell is leaving from. Separate from `error` because the caller acts on it differently: a
	// malformed expression is a bad expansion, while a refused assignment is a
	// variable assignment error POSIX makes fatal to a non-interactive shell.
	bool assignment_refused = false;
	// The answer is floating point or asked for an output base: the
	// arithmetic_format the caller passed says how, and format_arithmetic prints it.
	bool formatted = false;
	const char* error = nullptr;  // set when ok is false: lesh's words
	// zsh's words for the same failure, whole: `bad math expression: operand
	// expected at end of string`, `division by zero`. Set with `error`.
	const char* zsh_error = nullptr;
	// The first variable READ that was not set. Reported rather than acted on:
	// POSIX makes it an error under `set -u` and 0 otherwise, and which of those
	// applies is the caller's policy, not the evaluator's.
	std::string_view unset_name;
};
static_assert(sizeof(arithmetic_result) <= 48, "the integer answer's result stays small");

// The rare half of an answer, filled only when arithmetic_result says
// `formatted`, so the integer path never initialises it. `real` holds a float
// answer; `[#base]` asks for `base`, `[##base]` with no prefix (`bare`), `[#_]`
// groups the digits `group` at a time; cbases and octalzeroes were on.
struct arithmetic_format {
	double real;
	bool is_float;
	uint8_t base;
	uint8_t group;
	bool bare;
	bool c_bases;
	bool octal_zeroes;
	// The answer's truth: a float's is not its truncation (`(( 0.5 ))` is true).
	[[nodiscard]] bool truth(int64_t value) const noexcept { return is_float ? real != 0 : value != 0; }
};

// POSIX specifies signed long arithmetic. Division by zero is an error rather
// than undefined behaviour, and integer bases follow C: 0x hex, 0 octal.
//
// OVERFLOW NEVER FAILS THE EXPRESSION. An operator WRAPS - dash, bash and zsh all
// do, on every one of `+`, `-`, `*`, `/` and the shifts - and a LITERAL too large
// to represent SATURATES at INT64_MAX, which is dash's answer in all three bases.
// Both are computed so that no signed overflow is ever executed, because that is
// undefined behaviour whatever the shell then prints (#59). Returning a value
// rather than an error is also what keeps overflow off the list of effect sites
// `_live` has to gate: an overflowing literal in a SKIPPED operand still has to be
// parsed, so an error there could not have been suppressed.
//
// `&&`, `||` and `?:` SHORT-CIRCUIT, which is observable because arithmetic can
// assign: `$((0 && (x=1)))` leaves x alone. The skipped operand is still parsed,
// so a malformed one still fails, but nothing it describes is done - no write, no
// read for the caller's `set -u` to act on, and no division by zero. See #56.
[[nodiscard]] arithmetic_result evaluate(std::string_view expression,
                                         arithmetic_variables& vars) noexcept;
// The same with the mode given, for a caller that already holds the options
// (the expander's snapshot) and so need not ask `vars` for it.
[[nodiscard]] arithmetic_result evaluate(std::string_view expression, arithmetic_variables& vars,
                                         arith_modes mode) noexcept;
// The same into a result the caller holds, default-constructed: the path
// `$(( ))` and `(( ))` take, which writes only the fields an answer sets.
// `format`, when given, receives a float or `[#base]` answer's form; without
// one such an answer is its integer part.
void evaluate_into(std::string_view expression, arithmetic_variables& vars, arith_modes mode,
                   arithmetic_result& out, arithmetic_format* format = nullptr) noexcept;

// What a math function answers (#444): the last expression evaluated, `return`'s
// operand among them - which `return N` tells here, having no expression to
// evaluate. Kept only while the mode has arith_calls.
void note_math_value(int64_t value) noexcept;
void note_math_value(double value) noexcept;

// What `$(( ))` substitutes for a result that is floating point or asked for
// an output base; an integer with neither is the caller's to_chars.
// zsh's forms: a double with 17 significant digits and a `.` when it would
// otherwise read as an integer (`3.`, `0.75`, `1e+20`), `Inf`, `-Inf`, `NaN`;
// `16#FF`, `FF` for `[##16]`, `0xFF` under cbases; `1_000_000` grouped.
inline constexpr size_t kArithmeticTextMax = 160;
[[nodiscard]] size_t format_arithmetic(int64_t value, const arithmetic_format& f, char* out,
                                       size_t capacity) noexcept;
// A double as a variable shows it: `kind` 'e' is `typeset -E` (`precision`
// significant digits, scientific), 'f' is `typeset -F` (`precision` decimals),
// and 0 is the form `$(( ))` prints. Inf and NaN as zsh spells them.
[[nodiscard]] size_t format_float(double value, char kind, int precision, char* out,
                                  size_t capacity) noexcept;

} // namespace lesh::runtime
