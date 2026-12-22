#pragma once

// WHAT THE TERMINAL IS AND WHAT IT TAKES (#410): the capability probe's answer.
//
// NOT `$TERM_PROGRAM` SNIFFING, though the environment is where it starts:
// `from_environment` is the instant answer every shell has, and the probe -
// one batched write at the first interactive prompt (tty.h `kStartupProbe`),
// its replies read by the decoder like keys, never waited for - refines it as
// they arrive. Until then, and on a terminal that never answers, every feature
// is `unknown`, and a feature is used only when it is `yes`.
//
// THE CACHE is the session: the probe is written once per process and its
// answer kept here. A cache across sessions (per terminal and version) is
// #410's open question - where it lives is not decided - and nothing here
// presumes one.
//
// Read by the UI (`event_loop::terminal_caps`) and, as the host and the colour
// depth, by every extension builtin through the builtin context (#433).

#include "leshper/terminal_replies.h"
#include "substrate/terminal_host.h"

#include <cstdint>
#include <string_view>

namespace lesh::ui {

enum class capability : std::uint8_t { unknown, no, yes };

struct terminal_caps {
	// The emulator. The environment's until the probe names one.
	terminal_host host = terminal_host::unknown;
	// DA1 came back: the probe is closed, and every `unknown` below is a no.
	bool answered = false;
	// XTVERSION's text, `ghostty 1.2.0`; empty when the terminal did not say.
	std::uint8_t version_size = 0;
	char version[sizeof(leshper::terminal_replies::version)] = {};

	capability kitty_keyboard = capability::unknown;       // CSI ? u (#278)
	capability synchronized_output = capability::unknown;  // DECRQM 2026 (#411)
	capability grapheme_clusters = capability::unknown;    // DECRQM 2027
	capability color_scheme_reports = capability::unknown; // DECRQM 2031
	capability focus_reporting = capability::unknown;      // DECRQM 1004
	capability sgr_mouse = capability::unknown;            // DECRQM 1006
	capability clipboard = capability::unknown;            // DA1 attribute 52 (OSC 52)
	// The host draws 24-bit colour whatever COLORTERM says.
	bool truecolor = false;
	// The scheme the terminal last reported (DSR 997, while mode 2031 is on):
	// 0 not reported, 1 dark, 2 light. Set by the loop as reports arrive, not
	// by `absorb`, so the loop sees each change once.
	std::uint8_t color_scheme = 0;

	[[nodiscard]] std::string_view version_text() const noexcept {
		return std::string_view{version, version_size};
	}

	// The environment's answer, at startup. `get` is `getenv`'s shape.
	template <typename Get>
	[[nodiscard]] static terminal_caps from_environment(Get get) noexcept {
		terminal_caps caps;
		caps.host = terminal_host_from_environment(get);
		caps.truecolor = terminal_host_draws_truecolor(caps.host);
		return caps;
	}

	// Folds in what the terminal has answered so far. Idempotent: the loop
	// calls it after every batch of replies.
	void absorb(const leshper::terminal_replies& replies) noexcept;
};

} // namespace lesh::ui
