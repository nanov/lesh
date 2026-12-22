#pragma once

// WHAT THE TERMINAL ANSWERED TO THE STARTUP PROBE (#410), as the decoder read
// it. Raw facts, no judgement: `ui::terminal_caps` turns them into a host and
// per-feature answers.
//
// The probe is ONE write at the first prompt (ui/tty.h `kStartupProbe`):
// OSC 10/11 (the colours, kept in `input_decoder::colors`), DECRQM for each
// mode below, the kitty keyboard query `CSI ? u`, XTVERSION `CSI > 0 q`, DA2
// `CSI > c` and DA1 `CSI c` last. Terminals answer in the order asked, so DA1
// closes the batch: whatever has not answered by then never will.
//
// A POD, so a test writes one down instead of feeding bytes.

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace lesh::leshper {

// The DEC private modes the probe asks DECRQM about, in the batch's order.
enum class probed_mode : std::uint8_t {
	synchronized_output,   // 2026 (#411)
	grapheme_clusters,     // 2027
	color_scheme_reports,  // 2031
	focus_reporting,       // 1004
	sgr_mouse,             // 1006
	count,
};

inline constexpr std::array<std::uint16_t, static_cast<std::size_t>(probed_mode::count)>
	probed_mode_numbers{2026, 2027, 2031, 1004, 1006};

// DECRPM's Pm, as received: 0 not recognised, 1 set, 2 reset, 3 permanently
// set, 4 permanently reset. `no_mode_reply` while nothing has come back.
inline constexpr std::uint8_t no_mode_reply = 0xFF;

struct terminal_replies {
	// DA1 arrived: the batch is closed.
	bool primary = false;
	// DA1's attributes below 64, bit n for attribute n (52 is OSC 52, 4 sixel).
	std::uint64_t primary_attributes = 0;
	// `CSI ? flags u`: the kitty keyboard protocol answered.
	bool kitty_keyboard = false;
	// DA2, `CSI > Pp ; Pv ; Pc c`.
	bool secondary = false;
	unsigned secondary_type = 0;
	unsigned secondary_version = 0;
	// XTVERSION's text, `DCS > | text ST`, cut at the buffer's size.
	std::uint8_t version_size = 0;
	char version[63] = {};
	// The last DSR 997, `CSI ? 997 ; Ps n` (mode 2031's report): 1 dark, 2
	// light, 0 none yet. Not a probe answer - the terminal sends it unasked
	// whenever its scheme changes while 2031 is set - but a fact about it.
	std::uint8_t color_scheme = 0;
	// The last focus report, `CSI I` (1, focused) or `CSI O` (2, not), sent
	// unasked while mode 1004 is set; 0 none yet.
	std::uint8_t focus = 0;
	std::array<std::uint8_t, static_cast<std::size_t>(probed_mode::count)> modes = [] {
		std::array<std::uint8_t, static_cast<std::size_t>(probed_mode::count)> all{};
		all.fill(no_mode_reply);
		return all;
	}();

	[[nodiscard]] std::string_view version_text() const noexcept {
		return std::string_view{version, version_size};
	}
	[[nodiscard]] std::uint8_t mode(probed_mode which) const noexcept {
		return modes[static_cast<std::size_t>(which)];
	}
	// The terminal knows the mode: set or reset, permanently or not.
	[[nodiscard]] bool mode_known(probed_mode which) const noexcept {
		const std::uint8_t value = mode(which);
		return value >= 1 && value <= 3;
	}
};

} // namespace lesh::leshper
