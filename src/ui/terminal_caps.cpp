#include "ui/terminal_caps.h"

#include <algorithm>
#include <cstring>

namespace lesh::ui {

namespace {

capability of_mode(const leshper::terminal_replies& replies, leshper::probed_mode mode,
                   bool answered) noexcept {
	if (replies.mode_known(mode))
		return capability::yes;
	// 0 or 4 is a no; silence is a no only once DA1 has closed the batch.
	if (replies.mode(mode) != leshper::no_mode_reply || answered)
		return capability::no;
	return capability::unknown;
}

} // namespace

void terminal_caps::absorb(const leshper::terminal_replies& replies) noexcept {
	using leshper::probed_mode;
	answered = answered || replies.primary;

	const std::string_view said = replies.version_text();
	if (!said.empty()) {
		version_size = static_cast<std::uint8_t>(std::min(said.size(), sizeof version));
		std::memcpy(version, said.data(), version_size);
		// REX STAYS REX: it is libghostty inside and may answer as Ghostty, and
		// `REX_SERVER` is the one thing only it sets (#406).
		if (host != terminal_host::rex)
			host = terminal_host_from_version(said);
	} else if (answered && host == terminal_host::unknown) {
		host = terminal_host::other;  // a terminal, just not one that names itself
	}
	truecolor = terminal_host_draws_truecolor(host);

	kitty_keyboard = replies.kitty_keyboard ? capability::yes
	                 : answered             ? capability::no
	                                        : capability::unknown;
	// #411's rule, kept: 1 or 2 is support; 3 (permanently set) is a terminal
	// that brackets on its own and needs no marker from us.
	const std::uint8_t sync = replies.mode(probed_mode::synchronized_output);
	synchronized_output = sync == 1 || sync == 2 ? capability::yes
	                      : sync != leshper::no_mode_reply || answered ? capability::no
	                                                                   : capability::unknown;
	grapheme_clusters = of_mode(replies, probed_mode::grapheme_clusters, answered);
	color_scheme_reports = of_mode(replies, probed_mode::color_scheme_reports, answered);
	focus_reporting = of_mode(replies, probed_mode::focus_reporting, answered);
	sgr_mouse = of_mode(replies, probed_mode::sgr_mouse, answered);
	clipboard = !replies.primary                                ? capability::unknown
	            : (replies.primary_attributes >> 52 & 1u) != 0 ? capability::yes
	                                                            : capability::no;
}

} // namespace lesh::ui
