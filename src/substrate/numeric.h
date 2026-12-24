#pragma once
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <iterator>
#include <string_view>

namespace lesh {

// ONE READING OF A NUMERIC OPERAND, for every site in the shell that has one.
//
// Surveyed at `1319724` there were FIFTEEN sites and SIX idioms for the same
// question - saturate, clamp, break-before-overflow, unsigned-magnitude, refuse,
// and wrap - plus four calls to `std::atoi`, which cannot report failure at all
// and so answered 0 for `notanumber`. Three of those four were wrong answers a
// script could branch on (`exit notanumber` reported SUCCESS) and the fourth
// reached `waitpid` as pid 0, which means ANY CHILD IN THE PROCESS GROUP - the
// wrong-syscall half of #45 verbatim, in the one path that ticket did not fix.
//
// #59 and #62 each fixed a subset independently, which is precisely how N sites
// become N behaviours. This header is the consolidation (#63).
//
// THE MECHANISM IS SHARED; THE POLICY STAYS WITH THE CALLER. #62 established that
// the policies genuinely differ and must not be flattened:
//
//   - `shell_state::get` answers 0 for a non-number DELIBERATELY - that is what
//     lets `i=$((i+1))` work without initialising i.
//   - `OPTIND` and `break`/`continue` levels CLAMP on purpose.
//   - an out-of-range SIGNAL NUMBER is refused, because a clamped one names a
//     real signal the script never asked for.
//   - a bad FILE DESCRIPTOR takes the same diagnostic an already-invalid fd
//     takes; saturating is meaningless because there is no "largest fd".
//   - `test` refuses out of range, but INT64_MIN is a LEGAL operand.
//   - an arithmetic LITERAL saturates while its OPERATORS wrap (#59, settled
//     against 18 probes).
//
// So what is shared is the parse plus WHICH WAY IT FAILED, and each caller keeps
// its own answer. `numeric_result` carries both at once: a caller that clamps
// reads `value`, one that refuses reads `status`, and neither pays for the other.
//
// WHY THIS LIVES IN substrate/. It is the only layer both `syntax` and `runtime`
// can see - the parser reads a redirection fd and the builtins read everything
// else - and the whole point of the table below is that it is ONE list. A second
// copy in `runtime` for the runtime's sites is the state this header exists to
// end.
//
// NO ALLOCATION AND NO ERRNO. Everything here is constexpr over a string_view and
// two integers, which is what keeps it usable on the command path that
// tests/unit/allocation_tests.cpp gates - `strtoll` would have been the obvious
// alternative and it needs a NUL-terminated buffer that a string_view has not
// got, which is how three of these sites came to build their own digits instead.

// Which way the parse failed. The whole content of the consolidation: every
// caller needs to tell these two apart, and six of them used to answer both with
// the same value.
enum class numeric_parse : uint8_t {
	ok,
	not_a_number,   // no digits at all, or a character that is not one
	out_of_range,   // well formed, but past the range the site can hold
};

// The answer, and which way it failed.
struct numeric_result {
	numeric_parse status = numeric_parse::not_a_number;
	// CLAMPED into the site's range when `status` is out_of_range, and zero when
	// it is not_a_number. Both are deliberate: `OPTIND=<huge>` wants the clamp and
	// `shell_state::get` wants the zero, so the two policies that do not refuse
	// get their answer without a second pass over the digits.
	int64_t value = 0;
};

// Which blanks a site tolerates around its operand. Not one rule for all of them,
// because two of the sites copied dash's tolerances DELIBERATELY - `test` takes a
// newline where `kill` does not - and flattening them here would be exactly the
// kind of quiet policy change this header exists to prevent.
enum class numeric_blanks : uint8_t {
	none,
	space_tab,    // dash's `kill`: a pid may already arrive with blanks around it
	whitespace,   // dash's `getn`, which `test` copies: space, tab and newline
	c_space,      // C's isspace, LEADING only: what strtoimax skips (`printf`)
};

// EVERY SITE IN THE SHELL THAT READS A NUMBER, named once.
//
// This is the #35 shape, and #35's registry is the precedent that actually
// prevented recurrence: a new site cannot be added without adding an enumerator
// here, and adding an enumerator without adding its row below is a COMPILE ERROR
// from the static_asserts underneath the table. A site that wanted to skip the
// mechanism would have to write its own digits, and the guard test in
// tests/unit/builtin_registry_tests.cpp greps the tree for exactly that.
enum class numeric_site : uint8_t {
	arithmetic_literal,           // `$((99))`                     arithmetic.cpp
	variable_as_number,           // `$((x))`                    shell_state.cpp
	test_operand,                 // `test 1 -eq 1`                 builtins.cpp
	trap_signal_number,           // `trap - 2`                      signals.cpp
	kill_list_operand,            // `kill -l 9`                    builtins.cpp
	kill_pid_operand,             // `kill -s TERM 123`             builtins.cpp
	optind,                       // `OPTIND=3; getopts ...`        builtins.cpp
	loop_flow_level,              // `break 2`                      builtins.cpp
	exit_status,                  // `exit 3`                       builtins.cpp
	return_status,                // `return 3`                     builtins.cpp
	shift_count,                  // `shift 2`                      builtins.cpp
	wait_pid_operand,             // `wait 123`                     executor.cpp
	redirection_target_fd,        // `>&3`                          executor.cpp
	redirection_word_fd,          // `3>file`               parser.cpp/lexer.cpp
	positional_parameter_index,   // `${12}`                        expander.cpp
	csi_parameter,                // `ESC [ 1 ; 5 C`                  decode.cpp
	editor_repeat_count,          // `3dd` at the prompt                  vi.cpp
	option_argument,              // `-n 5` for any utility              args.cpp
	terminal_columns,             // `$TABSIZE` read by `ls`               ls.cpp
	line_length,                  // `ls -w 0x50`, `$COLUMNS`             ls.cpp
	follow_pid,                   // `tail -f --pid=123`                 tail.cpp
	follow_unchanged_stats,       // `tail --max-unchanged-stats=5`      tail.cpp
	substring_operand,            // `${x:3:5}`                     expander.cpp
	function_nest_limit,          // `FUNCNEST=500`               shell_state.cpp
	umask_octal,                  // `umask 022`            builtins_utility.cpp
	ulimit_value,                 // `ulimit -n 64`         builtins_utility.cpp
	fc_event,                     // `fc -l -5 12`          builtins_utility.cpp
	brace_range_endpoint,         // `{1..10..3}`                   expander.cpp
	printf_argument,              // `printf %d 0x1f`        builtin_printf.cpp
	dir_stack_index,              // `popd +2`                      builtins.cpp
	numeric_range_bound,          // `[[ 5 == <1-10> ]]`             pattern.cpp
	descriptor_listing,           // `/dev/fd/7`                 script_host.cpp
	print_descriptor,             // `print -u 2`            builtin_print.cpp
	print_count,                  // `print -C 3`, `print -x 4` builtin_print.cpp
	hook_period,                  // `PERIOD=60`                     session.cpp
	modifier_count,               // `${x:h2}`             expander_modifiers.cpp
	prompt_argument,              // `%3~`, `%F{123}`, `#ff0000`  prompt_escapes.cpp
	prompt_variable,              // `$SHLVL` for `%L`          prompt_escapes.cpp
	panel_option,                 // `height = 35`, `max_height = 0.5`  panel.cpp
	completion_setting,           // `popup.max_height = 8`  completion_settings.h
	rex_message,                  // `"pid":4242` in a Rex reply       rex/wire.cpp
	osc_color_reply,              // `OSC 4 ; 12 ; rgb:8/8/8`          decode.cpp
	theme_amount,                 // `darken(bg,6%)`, `0.06`      theme_spec.cpp
	module_number,                // `strftime %s 5`, `syserror 2`   zsh's modules
	module_descriptor,            // `sysread -i 3`, `stat -f 3`     zsh's modules
	format_width,                 // `zformat`'s `%5.3x`    builtin_zparseopts.cpp
	count_,                       // must stay last
};

// The RANGE A SITE CAN REPRESENT, and nothing else. A semantic bound narrower
// than the representation stays with the caller: `trap` takes [0, NSIG) and
// `getopts` takes [1, $#+1], and neither of those is knowable here - NSIG is a
// platform constant this layer must not include, and $# is a runtime value. The
// division is the point. This table stops the UNDEFINED BEHAVIOUR (#59, #62);
// what a number MEANS is the caller's, and always was.
struct numeric_policy {
	numeric_site site;
	int64_t low;
	int64_t high;
	// Whether a leading `-` or `+` belongs to the operand. False is not an
	// oversight at any of the sites that have it: `shift -1` and `break -1` are
	// operands POSIX writes as positive decimal integers, and a sign there is a
	// malformed operand rather than a negative one - which is what lets
	// `read_flow_level` tell `break -1` from `break 1`.
	bool sign;
	numeric_blanks blanks;
	// C's bases after the sign - `0x` hex, a leading `0` then an octal digit -
	// as strtoimax(base 0) reads them. One site has it: a variable's value read
	// inside `$(( ))`, where bash, dash and zsh all take `0x10` as 16 (#273 B-8).
	bool c_bases = false;
};

// An fd, a pid, a signal number and a `break` level are all `int` (or, for a pid,
// an `int`-sized `pid_t` on every platform lesh builds for), so the widest value
// each of them can hold is the same one. Named rather than repeated, because a
// table of bare literals is a table nobody reads.
inline constexpr int64_t kNumericIntMax = 2147483647;
inline constexpr int64_t kNumericIntMin = -2147483647 - 1;
inline constexpr int64_t kNumericUnsignedMax = 4294967295;

inline constexpr numeric_policy kNumericPolicies[] = {
	// An arithmetic literal has no sign: `-1` is unary minus applied to `1`, which
	// is why `$((-9223372036854775808))` is a SATURATED INT64_MAX negated.
	{numeric_site::arithmetic_literal,         0,              INT64_MAX,      false, numeric_blanks::none},
	// A variable's value is what the three reference shells' strtoimax-shaped
	// reader takes: whitespace round it and C's bases, so a count `wc -l` padded
	// with spaces is still a count (#273 B-8). The leading-zero rule is the
	// literal's own - `08` is decimal 8, as parse_number reads it.
	{numeric_site::variable_as_number,         INT64_MIN,      INT64_MAX,      true,  numeric_blanks::whitespace, true},
	// INT64_MIN is a LEGAL `test` operand - dash, bash and zsh all compare it
	// without complaint - so the low bound admits magnitude 2^63 and the negation
	// below happens in the unsigned domain, where it is defined (#62).
	{numeric_site::test_operand,               INT64_MIN,      INT64_MAX,      true,  numeric_blanks::whitespace},
	{numeric_site::trap_signal_number,         0,              kNumericIntMax, false, numeric_blanks::none},
	{numeric_site::kill_list_operand,          0,              kNumericIntMax, false, numeric_blanks::none},
	{numeric_site::kill_pid_operand,           -kNumericIntMax, kNumericIntMax, true, numeric_blanks::space_tab},
	// OPTIND indexes the positional parameters, which the caller clamps against
	// $#+1; nothing narrower than the widest value it can hold belongs here.
	{numeric_site::optind,                     0,              INT64_MAX,      false, numeric_blanks::none},
	{numeric_site::loop_flow_level,            0,              kNumericIntMax, false, numeric_blanks::none},
	// `exit` and `return` take dash's range, which is an `int`. The MODULO 256
	// POSIX applies to a status is not this - `exit 256` is 0 because 256 is in
	// range and the low byte is what a parent can read - and conflating the two is
	// how `return 99999999999999999999` came to report -1.
	{numeric_site::exit_status,                kNumericIntMin, kNumericIntMax, true,  numeric_blanks::none},
	{numeric_site::return_status,              kNumericIntMin, kNumericIntMax, true,  numeric_blanks::none},
	{numeric_site::shift_count,                0,              kNumericIntMax, false, numeric_blanks::none},
	{numeric_site::wait_pid_operand,           0,              kNumericIntMax, false, numeric_blanks::none},
	{numeric_site::redirection_target_fd,      0,              kNumericIntMax, false, numeric_blanks::none},
	{numeric_site::redirection_word_fd,        0,              kNumericIntMax, false, numeric_blanks::none},
	// An index past the end is an UNSET parameter, which is what the clamp lands
	// on: `${18446744073709551617}` used to wrap a size_t onto `$1`.
	{numeric_site::positional_parameter_index, 0,              INT64_MAX,      false, numeric_blanks::none},
	// A CSI parameter is held in an `unsigned`. That no key at the terminal floor
	// sends one above 201 is the decoder's knowledge, not this table's.
	{numeric_site::csi_parameter,              0,              kNumericUnsignedMax, false, numeric_blanks::none},
	// A repeat count is typed one digit at a time and lands in an int64 numeric
	// argument. What a sane count IS - the ceiling past which `dd` stops being a
	// command and starts being a hang - is the editor's knowledge, not this
	// table's, exactly as the CSI row above says of key codes.
	{numeric_site::editor_repeat_count,        0,              kNumericIntMax, false, numeric_blanks::none},
	// An option-argument bound to an integral field by lesh::args. The range here
	// is the REPRESENTATION - the widest field a row can bind - and the narrower
	// bound is the caller's, exactly as the two rows above say of key codes and
	// repeat counts: args.cpp knows the field's own width and signedness from the
	// row and refuses what will not fit it. A `-1` for an unsigned field is
	// refused there rather than here, because the sign is well formed and the
	// field is what makes it wrong.
	{numeric_site::option_argument,            INT64_MIN,      INT64_MAX,      true,  numeric_blanks::none},
	// `$COLUMNS`, which `ls -C` measures its columns against. Non-negative and
	// bounded by the representation, because the SEMANTIC bound - a width of
	// zero is no width at all, and coreutils then falls back to 80 - is the
	// caller's, exactly as `trap`'s NSIG is. A variable a user typed by hand is
	// the ordinary way this arrives wrong, so refusing rather than clamping is
	// what the caller wants, and `not_a_number` is what tells it so.
	{numeric_site::terminal_columns,           0,              kNumericIntMax, false, numeric_blanks::none},
	// coreutils' `decode_line_length` (#266): xstrtoumax with base 0 - leading
	// whitespace, a sign the caller refuses if it is `-`, C's bases. A value past
	// PTRDIFF_MAX, overflow included, is NO LIMIT rather than an error, which is
	// the caller's: it reads `overflowed` and the magnitude itself.
	{numeric_site::line_length,                0,              INT64_MAX,      true,  numeric_blanks::c_space,    true},
	// `tail --pid` and `--max-unchanged-stats` (#179): tail.c's `xdectoumax` with
	// no suffixes - plain decimal, no sign, no blanks. A pid is an `int`; the
	// stat count is a counter that only has to fit, so the representation is the
	// bound.
	{numeric_site::follow_pid,                 0,              kNumericIntMax, false, numeric_blanks::none},
	{numeric_site::follow_unchanged_stats,     0,              INT64_MAX,      false, numeric_blanks::none},
	// A substring offset or length written as a plain decimal (#239), read
	// without evaluating it but answering exactly what arithmetic would for the
	// same text: blanks are arithmetic's, a sign is unary, and a literal too
	// large SATURATES at INT64_MAX before the minus applies - so the low bound is
	// -INT64_MAX, not INT64_MIN, and `${x: -99999999999999999999}` lands where
	// `${x:$((-99999999999999999999))}` does. The caller scans with this row's
	// limit and takes the clamp without refusing, because arithmetic does not
	// refuse an overlong literal either.
	{numeric_site::substring_operand,          -INT64_MAX,     INT64_MAX,      true,  numeric_blanks::whitespace},
	// zsh's FUNCNEST (#269): a depth compared against an `int` counter, signed
	// because a negative value means "no limit" in zsh, and clamped rather than
	// refused - `FUNCNEST=99999999999` asks for more than any stack holds either
	// way.
	{numeric_site::function_nest_limit,        kNumericIntMin, kNumericIntMax, true,  numeric_blanks::none},
	// A file mode creation mask is twelve bits; the caller scans BASE 8 with
	// this limit, so `umask 99999` is out of range rather than wrapped (#274).
	{numeric_site::umask_octal,                0,              07777,          false, numeric_blanks::none},
	// A limit in the resource's unit, multiplied by its block size afterwards -
	// the multiplication's overflow is the caller's, the digits' is this row's.
	{numeric_site::ulimit_value,               0,              INT64_MAX,      false, numeric_blanks::none},
	// An event number: negative counts back from the newest. Out of range is
	// CLAMPED into the history by the caller, as bash clamps `fc -l 99`.
	{numeric_site::fc_event,                   -INT64_MAX,     INT64_MAX,      true,  numeric_blanks::none},
	// A brace range's endpoint or step (#283), after expansion. Out of range is
	// not a range at all, and the word stays as written; the caller refuses a
	// leading `+`, which zsh does not read as a range either.
	{numeric_site::brace_range_endpoint,       -INT64_MAX,     INT64_MAX,      true,  numeric_blanks::none},
	// A `printf` numeric argument (#299), read as dash reads it: strtoimax with
	// base 0, so leading blanks, a sign, `0x` and a leading-`0` octal, and a
	// PREFIX - `12abc` prints 12 and complains. The prefix scan is
	// scan_c_integer below; the range is %d's, and %u's wider one is the
	// caller's, because an unsigned 64-bit limit has no row to live in.
	{numeric_site::printf_argument,            INT64_MIN,      INT64_MAX,      true,  numeric_blanks::c_space, true},
	// `pushd +N` and `popd -N` (#347): the sign is the caller's, it says which
	// end N counts from. Past the stack is the caller's refusal.
	{numeric_site::dir_stack_index,            0,              INT64_MAX,      false, numeric_blanks::none},
	// A bound of zsh's `<N-M>` and the digits it is matched against (#347).
	// Past the representation a run SATURATES, so an over-long number still
	// compares above every bound a pattern can write.
	{numeric_site::numeric_range_bound,        0,              INT64_MAX,      false, numeric_blanks::none},
	// A name under /dev/fd, read while a forked child closes what exec would
	// have (#330). An fd is an `int`; anything else there is not one of ours.
	{numeric_site::descriptor_listing,         0,              kNumericIntMax, false, numeric_blanks::none},
	// zsh's `print -u N` (#368): a descriptor, which is an `int`.
	{numeric_site::print_descriptor,           0,              kNumericIntMax, false, numeric_blanks::none},
	// zsh's `print -C N`, `-x N` and `-X N`: a column count or a tab stop,
	// signed as zsh's zstrtol reads it, so `-C -1` is an invalid count rather
	// than not a number. Past an `int` it saturates; positive is the caller's.
	{numeric_site::print_count,                kNumericIntMin, kNumericIntMax, true,  numeric_blanks::none},
	// zsh's $PERIOD (#368), in seconds. Anything that is not a plain count -
	// a sign, a blank, past the representation - runs no `periodic` at all.
	{numeric_site::hook_period,                0,              INT64_MAX,      false, numeric_blanks::none},
	// zsh's `${x:h2}` and `${x:t3}` (#372): how many path components to keep.
	// Past the representation is more than any path has, so the clamp is the
	// answer - the whole path.
	{numeric_site::modifier_count,             0,              INT64_MAX,      false, numeric_blanks::none},
	// zsh's prompt escapes (#370): a count after `%`, a colour number or a
	// `#rrggbb` digit pair. The meaning - 0-255 for a colour, how many path
	// components - is the caller's; past the representation saturates.
	{numeric_site::prompt_argument,            0,              INT64_MAX,      false, numeric_blanks::none},
	// `$SHLVL`, `$LINENO`, `$SECONDS` and `$COLUMNS` read for the prompt. A
	// value that is not a number is 0, as zsh's own integer parameters read it.
	{numeric_site::prompt_variable,            INT64_MIN,      INT64_MAX,      true,  numeric_blanks::none},
	// A panel's option set (ADR-0023 step 5): `height`, a `max_height` count,
	// and the digits after a `max_height` fraction's point. Which range an
	// option takes is the caller's.
	{numeric_site::panel_option,               0,              INT64_MAX,      false, numeric_blanks::none},
	// `lesh.complete`'s counts, and the whole part and the decimals of
	// `popup.max_width`. Which range a setting takes is the caller's.
	{numeric_site::completion_setting,         0,              INT64_MAX,      false, numeric_blanks::none},
	// A JSON integer in a Rex control message (#406): a pid, a size, a byte
	// count. JSON's own range as lesh can hold it; what it means is the caller's.
	{numeric_site::rex_message,                INT64_MIN,      INT64_MAX,      true,  numeric_blanks::none},
	// A terminal's colour answer (#381 follow-up): the palette slot and each
	// channel's one to four hex digits. Which range each takes is the caller's.
	{numeric_site::osc_color_reply,            0,              INT64_MAX,      false, numeric_blanks::none},
	// A derived colour's amount: the whole part and the decimals, each a run.
	{numeric_site::theme_amount,               0,              INT64_MAX,      false, numeric_blanks::none},
	// The operands of zsh's modules (#347), which zsh reads with strtol: blanks
	// before, a sign. What a caller says about a bad one is its own.
	{numeric_site::module_number,              INT64_MIN,      INT64_MAX,      true,  numeric_blanks::c_space},
	{numeric_site::module_descriptor,          0,              kNumericIntMax, true,  numeric_blanks::c_space},
	// A width or a precision in a format. No output is wider than this, so a
	// longer number is this one.
	{numeric_site::format_width,               0,              1'000'000,      false, numeric_blanks::none},
};

// The registry guard, in #35's shape. The first catches a site added to the enum
// and forgotten here; the second catches a row inserted in the wrong place, which
// would silently hand one site another's range.
static_assert(std::size(kNumericPolicies) == static_cast<size_t>(numeric_site::count_),
              "every numeric_site needs a row in kNumericPolicies");

[[nodiscard]] constexpr bool numeric_policies_are_ordered() noexcept {
	for (size_t i = 0; i < std::size(kNumericPolicies); ++i)
		if (kNumericPolicies[i].site != static_cast<numeric_site>(i))
			return false;
	return true;
}
static_assert(numeric_policies_are_ordered(),
              "kNumericPolicies must be in numeric_site order, one row per site");

[[nodiscard]] constexpr const numeric_policy& policy_for(numeric_site site) noexcept {
	return kNumericPolicies[static_cast<size_t>(site)];
}

// The largest number this site can hold, as a MAGNITUDE. Unsigned because the
// negative limit is one past the positive one - 2^63 negated is INT64_MIN, and
// there is no int64_t for it to be until the negation has happened.
[[nodiscard]] constexpr uint64_t numeric_limit(const numeric_policy& p, bool negative) noexcept {
	return negative ? uint64_t{0} - static_cast<uint64_t>(p.low)
	                : static_cast<uint64_t>(p.high);
}

// ONE DIGIT, ACCUMULATED WITH THE OVERFLOW CHECKED. This is the atom #59 built
// and #62 copied twice: `value * base + digit` in a signed accumulator is
// undefined behaviour past the limit, and every one of the fifteen sites was
// reachable from a single line of input.
//
// False when the digit would carry `value` past `limit`, which leaves `value` AT
// `limit` - so a caller that saturates or clamps has its answer already and one
// that refuses has its flag. The digit is still the caller's to consume: an
// arithmetic literal must swallow the rest of its digits after overflowing,
// because stopping at the one that overflowed would leave the remainder behind to
// be parsed as though it were operators.
[[nodiscard]] constexpr bool accumulate_digit(uint64_t& value, uint64_t digit,
                                              uint64_t base, uint64_t limit) noexcept {
	if (digit > limit || value > (limit - digit) / base) {
		value = limit;
		return false;
	}
	value = value * base + digit;
	return true;
}

// This character's value in `base`, or -1 when it is not a digit of that base.
// Letters run to `z` for zsh's `36#z`; a base of 16 or less sees only `a`-`f`.
[[nodiscard]] constexpr int digit_value(char c, uint64_t base) noexcept {
	int digit = -1;
	if (c >= '0' && c <= '9') digit = c - '0';
	else if (c >= 'a' && c <= 'z') digit = c - 'a' + 10;
	else if (c >= 'A' && c <= 'Z') digit = c - 'A' + 10;
	return digit >= 0 && static_cast<uint64_t>(digit) < base ? digit : -1;
}

// A run of digits read from the FRONT of `text`, for the two callers that are
// scanners rather than whole-string parsers: arithmetic's literal, which sits
// inside a larger expression, and the redirection fd, whose token may have line
// continuations between its digits. Both need to know how far they got.
struct digit_run {
	size_t consumed = 0;    // zero means there were no digits here at all
	uint64_t value = 0;     // clamped at `limit` when `overflowed`
	bool overflowed = false;
};

[[nodiscard]] constexpr digit_run scan_digits(std::string_view text, uint64_t base,
                                              uint64_t limit) noexcept {
	digit_run run;
	for (; run.consumed < text.size(); ++run.consumed) {
		const int digit = digit_value(text[run.consumed], base);
		if (digit < 0)
			break;
		if (!accumulate_digit(run.value, static_cast<uint64_t>(digit), base, limit))
			run.overflowed = true;
	}
	return run;
}

// zsh's form: an `_` anywhere after the first digit is skipped, so
// `1_000` is a thousand and `0x_ff_` is 255 (`_` straight after the `0x` too,
// since the prefix's `0` counts as the first digit: `leading_digit`).
// `consumed` counts the underscores.
[[nodiscard]] constexpr digit_run scan_digits_underscored(std::string_view text, uint64_t base,
                                                          uint64_t limit,
                                                          bool leading_digit = false) noexcept {
	digit_run run;
	bool any = leading_digit;
	bool digits = false;
	for (; run.consumed < text.size(); ++run.consumed) {
		const char c = text[run.consumed];
		if (c == '_' && any)
			continue;
		const int digit = digit_value(c, base);
		if (digit < 0)
			break;
		any = digits = true;
		if (!accumulate_digit(run.value, static_cast<uint64_t>(digit), base, limit))
			run.overflowed = true;
	}
	if (!digits && !leading_digit)
		run.consumed = 0;
	return run;
}

// bash's form, for the bases to 64 it has: the whole run of letters, digits,
// `@` and `_`, whatever the base. Past 36 the lower-case letters come first,
// then the upper-case ones, `@` and `_`. `bad` says one of them is not under the
// base, which bash makes an error rather than the end of the number. A number
// past the range keeps what is left of it: 2^63 is the smallest one, 2^64 is 0.
struct bash_digit_run {
	size_t consumed = 0;
	uint64_t value = 0;
	bool bad = false;
};
[[nodiscard]] constexpr bash_digit_run scan_digits_bash(std::string_view text,
                                                        uint64_t base) noexcept {
	bash_digit_run out;
	for (; out.consumed < text.size(); ++out.consumed) {
		const char c = text[out.consumed];
		uint64_t digit = 0;
		if (c == '@')
			digit = 62;
		else if (c == '_')
			digit = 63;
		else if (c >= 'A' && c <= 'Z' && base > 36)
			digit = static_cast<uint64_t>(c - 'A') + 36;
		else if (const int plain = digit_value(c, 36); plain >= 0)
			digit = static_cast<uint64_t>(plain);
		else
			break;
		out.bad = out.bad || digit >= base;
		out.value = out.value * base + digit;
	}
	return out;
}

// A DECIMAL FLOATING-POINT CONSTANT as zsh's arithmetic reads one:
// digits, an optional `.` and digits, an optional exponent - `e` or `E`, a sign,
// digits - with `_` skipped among the digits when `underscores` says so. The
// extent is what C's strtod would take, so `1e` is the constant 1 with `e`
// left over. `consumed` is 0 when there is no digit at all (a lone `.`). The
// value comes from strtod over the digits copied without their underscores; the
// shell never calls setlocale, so the point is `.`. Past 120 digits the rest
// are dropped from the copy, which only a constant nobody writes reaches.
struct float_run {
	size_t consumed = 0;
	double value = 0;
};

[[nodiscard]] inline float_run scan_float(std::string_view text, bool underscores) noexcept {
	float_run out;
	char digits[128];
	size_t n = 0;
	size_t at = 0;
	bool any = false;
	const auto put = [&](char c) {
		if (n + 2 < sizeof digits)
			digits[n++] = c;
	};
	const auto run_of_digits = [&] {
		while (at < text.size()) {
			const char c = text[at];
			if (c >= '0' && c <= '9') {
				put(c);
				any = true;
			} else if (!(c == '_' && underscores && any)) {
				break;
			}
			++at;
		}
	};
	run_of_digits();
	const bool whole = any;
	if (at < text.size() && text[at] == '.') {
		put('.');
		++at;
		run_of_digits();
	}
	if (!any && !whole)
		return out;
	if (at < text.size() && (text[at] == 'e' || text[at] == 'E')) {
		size_t e = at + 1;
		const bool negative = e < text.size() && text[e] == '-';
		if (e < text.size() && (text[e] == '+' || text[e] == '-'))
			++e;
		if (e < text.size() && text[e] >= '0' && text[e] <= '9') {
			put('e');
			if (negative)
				put('-');
			at = e;
			run_of_digits();
		}
	}
	digits[n] = '\0';
	out.consumed = at;
	out.value = std::strtod(digits, nullptr);
	return out;
}

[[nodiscard]] constexpr bool is_blank(char c, numeric_blanks blanks) noexcept {
	switch (blanks) {
		case numeric_blanks::none:      return false;
		case numeric_blanks::space_tab: return c == ' ' || c == '\t';
		case numeric_blanks::whitespace: return c == ' ' || c == '\t' || c == '\n';
		case numeric_blanks::c_space:
			return c == ' ' || (c >= '\t' && c <= '\r');
	}
	return false;
}

// THE WHOLE-STRING FORM, which is what twelve of the fifteen sites want: the text
// is an operand and anything left over makes it not a number. `12x` is refused
// here rather than truncated to 12, which is what `std::atoi` did and what let
// `exit 3x` exit 3.
[[nodiscard]] constexpr numeric_result parse_integer(std::string_view text,
                                                     numeric_site site) noexcept {
	const numeric_policy& policy = policy_for(site);
	numeric_result result;

	size_t at = 0;
	while (at < text.size() && is_blank(text[at], policy.blanks))
		++at;

	bool negative = false;
	if (policy.sign && at < text.size() && (text[at] == '-' || text[at] == '+'))
		negative = text[at++] == '-';

	uint64_t base = 10;
	if (policy.c_bases && at + 1 < text.size() && text[at] == '0') {
		if (text[at + 1] == 'x' || text[at + 1] == 'X') {
			base = 16;
			at += 2;
		} else if (text[at + 1] >= '0' && text[at + 1] <= '7') {
			base = 8;
			++at;
		}
	}

	const uint64_t limit = numeric_limit(policy, negative);
	const digit_run run = scan_digits(text.substr(at), base, limit);
	at += run.consumed;
	if (run.consumed == 0)
		return result;   // not_a_number: a sign, a blank or a bare `0x` is not a number

	while (at < text.size() && is_blank(text[at], policy.blanks))
		++at;
	if (at != text.size())
		return result;   // not_a_number: trailing anything

	// NEGATED IN THE UNSIGNED DOMAIN, because -INT64_MIN has no int64_t to be and
	// the limit above deliberately admits magnitude 2^63 for `test` (#62).
	// Unsigned wrapping is defined, and 0 - 2^63 converts back to exactly INT64_MIN.
	result.value = static_cast<int64_t>(negative ? uint64_t{0} - run.value : run.value);
	result.status = run.overflowed ? numeric_parse::out_of_range : numeric_parse::ok;
	return result;
}

// THE PREFIX FORM, for the one site that reads a number the way C's
// strtoimax/strtoumax with base 0 does (#299): `printf` prints what it could read
// from `12abc` and says it stopped early, so it needs to know HOW FAR the number
// went, which parse_integer's whole-string answer cannot say.
//
// Blanks are skipped in FRONT only - `'12 '` is not completely converted, in dash
// as in C. A leading `0` makes the run octal and is itself a digit, so `08` reads
// as 0 with `8` left over; `0x` is hex only when a hex digit follows, so `0x`
// alone reads as 0 with `x` left over. Both are strtoimax's answers.
//
// The MAGNITUDE is accumulated against UINT64_MAX, the widest thing either %d or
// %u can be; which range applies is the caller's, through numeric_limit for the
// signed one.
struct c_integer {
	size_t consumed = 0;      // 0: there was no number at the front at all
	bool negative = false;
	uint64_t magnitude = 0;   // saturated at UINT64_MAX when `overflowed`
	bool overflowed = false;
};

[[nodiscard]] constexpr c_integer scan_c_integer(std::string_view text,
                                                 numeric_site site) noexcept {
	const numeric_policy& policy = policy_for(site);
	c_integer out;

	size_t at = 0;
	while (at < text.size() && is_blank(text[at], policy.blanks))
		++at;
	bool negative = false;
	if (policy.sign && at < text.size() && (text[at] == '-' || text[at] == '+'))
		negative = text[at++] == '-';

	uint64_t base = 10;
	if (policy.c_bases && at < text.size() && text[at] == '0') {
		if (at + 2 < text.size() && (text[at + 1] == 'x' || text[at + 1] == 'X') &&
		    digit_value(text[at + 2], 16) >= 0) {
			base = 16;
			at += 2;
		} else {
			base = 8;   // the `0` is an octal digit itself
		}
	}

	const digit_run run = scan_digits(text.substr(at), base, UINT64_MAX);
	if (run.consumed == 0)
		return out;
	out.consumed = at + run.consumed;
	out.negative = negative;
	out.magnitude = run.value;
	out.overflowed = run.overflowed;
	return out;
}

} // namespace lesh
