#pragma once

// What `print` (builtin_print.cpp) and `printf` (builtin_printf.cpp) share: the
// backslash decoder print, echo and printf's zsh `%b` read, and the format
// engine printf and `print -f` both run.
//
// Header-only declarations for the reason runtime/escape.h is header-only:
// CMakeLists.txt lists sources explicitly, and the two definitions already have
// translation units.

#include "leshtl/string.h"
#include "leshtl/vector.h"
#include "runtime/output_sink.h"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace lesh::runtime {

class shell_state;

// Which reading of a backslash. `print` is zsh's print set; `echo` is zsh's
// GETKEYS_ECHO set (#341); `printf_b` is echo's set as printf's `%b` reads it in
// zsh, except that `\E` is ESC, lesh's deliberate reading (#299).
enum class escape_set : uint8_t { print, echo, printf_b, bash_echo };

// One argument, escapes decoded, into `sink`. False when it met `\c`, which
// ends all output. Defined in builtin_print.cpp.
bool put_decoded(output_sink& sink, const char* text, escape_set set);
// The same for a word of the running command, which may hold a NUL.
bool put_decoded_word(const shell_state& state, output_sink& sink, const char* word,
                      escape_set set);

// Whether printf reads its format as zsh does - `%q`, `%n`, `%N$`, `\c`, `\x`
// in the format and arithmetic operands - or as dash does. zsh's under every
// emulation but sh and bash, whose printf stays dash's and bash's floor.
[[nodiscard]] bool zsh_printf(const shell_state& state) noexcept;

// THE FORMAT ENGINE: `format` applied to `args` (NULL-terminated), reused while
// arguments remain, into `out`. `who` names the builtin in a diagnostic. When
// `pass_ends` is given, the size of `*measured` - the string `out` writes into -
// is recorded after each pass, for the array `-v` assigns.
struct printf_status {
	int status = 0;
	bool refused = false;   // a directive refused: nothing more was printed
};
printf_status run_printf(shell_state& state, std::string_view who, bool zsh, const char* format,
               char** args, output_sink& out, const tl::string* measured,
               tl::vector<size_t>* pass_ends);

// `-v NAME`: `text` assigned to NAME - one element per pass when zsh reads it,
// NAME is an indexed array and there was more than one pass, a scalar
// otherwise. False, reported, when NAME refused the write.
bool assign_printed(shell_state& state, std::string_view who, std::string_view name,
                    const tl::string& text, const tl::vector<size_t>* pass_ends, bool zsh);

} // namespace lesh::runtime
