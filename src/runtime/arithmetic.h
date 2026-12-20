#pragma once

#include "leshtl/heap.h"
#include <cstdint>
#include <string_view>

namespace lesh::runtime {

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
// them. Both are on for a port that says nothing, which is C's reading and
// POSIX's: the sh and bash presets set both, the lesh and zsh presets neither.
enum arithmetic_mode : uint8_t {
	// A leading `0` makes a constant octal (#339). Off, `010` is ten.
	arith_octal_zeroes = 1u << 0,
	// C's precedence table (#340). Off, zsh's own, which binds the shifts and
	// the bitwise operators tighter than `**` and `*`, and `**` looser than
	// them; see arithmetic.cpp.
	arith_c_precedences = 1u << 1,
};

class arithmetic_variables {
public:
	virtual ~arithmetic_variables() = default;
	LESH_TL_CLASS_HEAP
	// Read once per evaluation.
	[[nodiscard]] virtual uint8_t arithmetic_mode() const noexcept {
		return arith_octal_zeroes | arith_c_precedences;
	}
	// An unset or non-numeric variable evaluates to 0 rather than erroring, which
	// is what makes `i=$((i+1))` work without initialising i first.
	[[nodiscard]] virtual int64_t get(std::string_view name) const = 0;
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
};

struct arithmetic_result {
	int64_t value = 0;
	bool ok = true;
	const char* error = nullptr;  // set when ok is false
	// The first variable READ that was not set. Reported rather than acted on:
	// POSIX makes it an error under `set -u` and 0 otherwise, and which of those
	// applies is the caller's policy, not the evaluator's.
	std::string_view unset_name;
	// True when the expression tried to ASSIGN to a variable that refused the
	// write. Separate from `error` because the caller acts on it differently: a
	// malformed expression is a bad expansion, while a refused assignment is a
	// variable assignment error POSIX makes fatal to a non-interactive shell.
	bool assignment_refused = false;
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
                                         uint8_t mode) noexcept;

} // namespace lesh::runtime
