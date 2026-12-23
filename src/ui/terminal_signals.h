#pragma once

// THE TERMINAL'S OTHER SIGNALS (#409), as bytes: what a multiplexer or a
// terminal does with a shell beyond the prompt marks (terminal_integration.h).
// The loop decides when and on which host (ui/loop_signals.cpp); this file
// decides what, and appends to a buffer the loop was going to write anyway.
//
//   OSC 7501 ; state=S:id=lesh:app=lesh[:msg=B64] ST
//       Rex's program status (superlogical.com/rex/docs/build/program-status,
//       revision 0.4): `idle` at the prompt, `working` while a command runs
//       with the command as `msg`, `error` when it failed; `state=clear` on
//       the way out. `msg` is standard base64 of one line of UTF-8, at most
//       2048 bytes decoded, with no control character. Every record is
//       lesh's own, `id=lesh`, and not the root record another program in
//       the pane may report to; `state=clear:id=lesh` removes that one alone
//       (and anything under `lesh/`), never every record on the terminal.
//
//   OSC 7577 ; pid=P:time=T:argv=B64[:cwd=B64]:mac=HEX ST
//       Program resume (.../build/program-resume, revision 0.6): how to start
//       this lesh again in a restored pane. `mac` is SHA-256 over the body
//       before `:mac=`, a `:` and the terminal's `OSC7577_TOKEN` - a plain
//       hash, as the spec says, never the token itself. `clear=1` in place of
//       `argv` when the user ends the shell.
//
//   OSC 9 ; 4 ; st [; pr] ST
//       ConEmu's progress, which Windows Terminal and Ghostty read: st 0
//       removes it, 1 sets `pr` percent, 2 is an error, 3 indeterminate, 4
//       paused. OSC 9 alone is iTerm2's notification, so a terminal that knows
//       only that one would show the bytes as a message: written only to a
//       host known to read 9;4.
//
//   Notifications, one per host family:
//       OSC 99 ; i=1:d=0 ; TITLE ST  OSC 99 ; i=1:p=body ; BODY ST
//                                     kitty (sw.kovidgoyal.net/kitty/desktop-notifications)
//       OSC 777 ; notify ; TITLE ; BODY ST   Ghostty, Rex, WezTerm (rxvt's form)
//       OSC 9 ; TEXT ST                      iTerm2
//   With `:o=unfocused` in kitty's metadata the terminal shows it only when
//   its window is not focused - the form the automatic notification after a
//   long command takes (`append_finished_notification`).
//
// Every sequence ends in ST (ESC \), as Rex's and kitty's specs write them.
// Text that came from outside - a command line, a path, a plugin's message -
// is cleaned first: control characters (C0, DEL, C1) dropped, a newline or tab
// a space, a UTF-8 sequence never cut in half, invalid bytes dropped.

#include "leshtl/small_string.h"
#include "substrate/terminal_host.h"

#include <cstdint>
#include <string_view>

namespace lesh::ui::terminal_signals {

// --- OSC 7501 -----------------------------------------------------------------

enum class program_state : std::uint8_t { none, idle, working, error };

// The longest `msg` the spec takes, decoded.
inline constexpr std::size_t kStatusMessageBytes = 2048;

// `OSC 7501 ; state=S:id=lesh:app=lesh[:msg=...] ST`. `msg` is left out when empty.
void append_program_status(tl::small_string& out, program_state state, std::string_view msg = {});
// `OSC 7501 ; state=clear:id=lesh ST`: lesh's record gone, and no other.
void append_program_status_clear(tl::small_string& out);

// --- OSC 7577 -----------------------------------------------------------------

// `OSC7577_TOKEN`'s shape: 22 to 64 of [A-Za-z0-9_-]. Anything else is no
// token, and nothing is reported.
[[nodiscard]] bool resume_token_valid(std::string_view token) noexcept;

// The report that starts `program` (an absolute path) again in `cwd` (left
// out unless absolute). Nothing is written for a relative `program`.
void append_program_resume(tl::small_string& out, long long pid, long long time,
                           std::string_view program, std::string_view cwd,
                           std::string_view token);
// The report that removes this pid's record.
void append_program_resume_clear(tl::small_string& out, long long pid, long long time,
                                 std::string_view token);

// SHA-256 of `parts` concatenated, as 64 lowercase hex digits into `hex`.
void sha256_hex(std::string_view a, std::string_view b, std::string_view c, char hex[64]) noexcept;

// --- OSC 9;4 ------------------------------------------------------------------

enum class progress_state : std::uint8_t { remove = 0, value = 1, error = 2, busy = 3, paused = 4 };

// Hosts known to read 9;4 as progress rather than as OSC 9's text.
[[nodiscard]] bool host_takes_progress(terminal_host host) noexcept;
// `OSC 9 ; 4 ; st [; pr] ST`. `percent` is written for `value`, and for
// `error` and `paused` when it is 0..100; clamped to 100.
void append_progress(tl::small_string& out, progress_state state, int percent = -1);

// --- notifications ------------------------------------------------------------

// Which sequence a host's notifications take.
enum class notify_form : std::uint8_t { none, osc9, osc99, osc777 };
[[nodiscard]] notify_form notification_form(terminal_host host) noexcept;
// The notification in `form`; nothing for `none`. An empty `body` is a
// title alone. `unfocused_only` adds kitty's `o=unfocused`; the other forms
// have no such key, and the caller decides for them.
void append_notification(tl::small_string& out, notify_form form, std::string_view title,
                         std::string_view body, bool unfocused_only = false);

// THE NOTIFICATION AFTER A LONG COMMAND (#409, owner decision 1), or nothing:
// for `line`, which ran `ms` and ended with `status`, when `threshold_ms` is
// not 0, `ms` reached it and the status is not 130 (Ctrl-C: the user was
// there). kitty decides the focus itself (`o=unfocused`); the other forms are
// written only when `unfocused` - the last focus report the loop has. Title:
// the line, cleaned and capped as any notification's. Body: `finished in Ns`
// or `failed (exit N) after Ns`, whole seconds rounded down. Answers whether
// anything was written.
bool append_finished_notification(tl::small_string& out, notify_form form,
                                  std::uint32_t threshold_ms, std::string_view line,
                                  std::uint64_t ms, int status, bool unfocused);

// --- shared -------------------------------------------------------------------

// `text` as one line: controls dropped (a newline or tab a space), invalid
// UTF-8 dropped, at most `room` bytes and never a sequence cut in half.
void append_line(tl::small_string& out, std::string_view text, std::size_t room);

} // namespace lesh::ui::terminal_signals
