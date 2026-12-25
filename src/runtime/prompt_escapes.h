#pragma once

// zsh's PROMPT EXPANSION (#370): `%` escapes, `%(x.a.b)` ternaries, `%N<..<`
// truncation, PROMPT_BANG's `!`, and PROMPT_SUBST's `$var` and `$(cmd)`.
//
// ONE RENDERER, THREE CALLERS: the session's `PROMPT`/`PS1`/`RPROMPT` (ADR-0021
// says when it is the one painting), `print -P`, and the `(%)` parameter flag.
// It lives in the runtime rather than beside the Lua module engine in
// `src/ui/prompt/` because two of its callers are builtins and the expander,
// which a script reaches with no session at all, and `lesh_runtime` cannot
// link `lesh_ui`.
//
// THE ORACLE IS `zsh -f`, zsh 5.9: tests/spec_zsh_native/prompt.spec holds the
// cases. Where zsh's bytes depend on terminfo this writes the plain SGR an
// xterm-family terminal reads, whatever `$TERM` says: `ESC[9Xm` for colours
// 8-15, `ESC[38;5;Nm` above them, and `ESC[0m` for `%b`, after which what
// other escapes have on is written again.
// The screen is the same; the bytes are fewer and do not depend on a database
// lesh does not read.
//
// WIDTH is lesh's grapheme width (`substrate/measure.h`), escape sequences
// counted as nothing - so `%{ %}` is accepted and emits its contents, and the
// layout never needs it: the line editor measures a prompt's bytes itself.
//
// SPLIT IN TWO so the escapes can be tested without a shell: `render_prompt`
// is a pure function of the text, a `prompt_facts` and two option bits;
// `expand_prompt` gathers the facts from a `shell_state` and runs PROMPT_SUBST
// first, as zsh does - substitution on the whole string, then the escapes on
// its result.

#include "leshtl/string.h"

#include <cstddef>
#include <cstdint>
#include <ctime>
#include <string_view>

namespace lesh::runtime {

class shell_state;

// strftime with zsh's additions: `%D{...}`, and zsh/datetime's `strftime`.
void put_time(std::string_view format, const std::tm& tm, long nanoseconds, lesh::tl::string& out);

// What a render reads. A view whose `data()` is null is "ask the system":
// `user`, `host` and `tty` are looked up lazily, only when an escape names
// them, so a prompt without `%m` never calls gethostname.
struct prompt_facts {
	std::string_view pwd;      // %~ %/ %d %c %. %C, and the path conditions
	std::string_view home;     // the `~` contraction; empty is none
	std::string_view home_name; // the name after its `~`: a named directory's (#444)
	std::string_view user;     // %n
	std::string_view host;     // %m %M
	std::string_view tty;      // %l %y: ttyname(0); empty but non-null is "no tty"
	std::string_view script;   // %N: $0, a function's name, `(eval)`, a dot script
	std::string_view file;     // %x: the file the running code came from
	int status = 0;            // %? and %(?..)
	std::size_t jobs = 0;      // %j and %(j..)
	std::int64_t shlvl = 0;    // %L and %(L..)
	std::int64_t lineno = 0;   // %i: counted from a function's definition, as zsh does
	std::int64_t file_line = 0; // %I: the line in the file %x names
	std::uint64_t history = 0; // %h %! and PROMPT_BANG's `!`
	std::int64_t seconds = 0;  // %(S..)
	std::int64_t columns = 80; // %(-Nl..)
	int euid = -1;             // %# %(#..) %(!..); -1 asks geteuid
	// $psvar, for %v and %(v..)/%(V..): `count` elements, read by `element`.
	std::uint32_t psvar_count = 0;
	std::string_view (*psvar_element)(const void* ctx, std::uint32_t index) = nullptr;
	const void* psvar_ctx = nullptr;
	// The clock, for %T %t %@ %* %w %W %D and %(t..) and friends. Null asks
	// clock_gettime and localtime_r, once per render and only if an escape
	// needs it.
	const std::tm* time = nullptr;
	long nanoseconds = 0;
};

// The two options the escapes themselves read. PROMPT_SUBST is not here: it
// runs before the escapes, in `expand_prompt`.
struct prompt_flags {
	bool percent = true;   // PROMPT_PERCENT: `%` escapes at all
	bool bang = false;     // PROMPT_BANG: `!` is the history number, `!!` a `!`
};

// What `%F`, `%K`, `%B`, `%U` and `%S` have on, as a text leaves it.
struct prompt_attributes {
	struct color {
		char bytes[20];  // the longest is `ESC[38;2;255;255;255m`
		std::uint8_t size = 0;
		[[nodiscard]] bool operator==(const color& other) const noexcept {
			return std::string_view{bytes, size} == std::string_view{other.bytes, other.size};
		}
	};
	color foreground, background;
	bool bold = false;
	bool underline = false;
	bool standout = false;
	[[nodiscard]] bool operator==(const prompt_attributes&) const noexcept = default;
};

// The escapes of `text`, appended to `out`. `carried` holds what is on where
// the text begins, and then where it ends: `print -P`'s operands are one text.
void render_prompt(std::string_view text, const prompt_facts& facts, prompt_flags flags,
                   lesh::tl::string& out, prompt_attributes* carried = nullptr);

// How much of zsh's prompt expansion a caller wants.
enum class prompt_expansion : std::uint8_t {
	// The `%` escapes only, whatever the options say: `${(%)x}`.
	escapes,
	// What a prompt gets: PROMPT_SUBST, PROMPT_PERCENT and PROMPT_BANG as they
	// are set. `print -P`, `${(%%)x}` and the session's prompts.
	full,
};

// `text` expanded against the shell, appended to `out`. %h is the number the
// session last recorded (`shell_state::history_event`); a script's is 0, as
// zsh's is.
void expand_prompt(const shell_state& state, std::string_view text, prompt_expansion how,
                   lesh::tl::string& out, prompt_attributes* carried = nullptr);

} // namespace lesh::runtime
