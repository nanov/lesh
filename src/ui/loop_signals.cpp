// The loop's half of #409's signals: WHEN each one is written and to which
// host. What the bytes are is ui/terminal_signals.h.
//
// ZERO COST WHERE NOT ASKED. Every signal is behind `_integrate` (a terminal
// this loop manages - never `-c`, a script or a pipe) and then behind what the
// terminal said it reads: OSC 7501 to Rex alone, OSC 7577 only with a valid
// `OSC7577_TOKEN`, 9;4 only to a host known to read it. Everything rides a
// write the loop makes anyway: the prompt's frame, the accept's newline.

#include "ui/loop.h"
#include "ui/terminal_signals.h"

#include "leshtl/decimal.h"

#include <csignal>
#include <ctime>
#include <unistd.h>

namespace lesh::ui {

namespace {

using terminal_signals::program_state;

// The token OSC 7577's mac is made with, or empty for none.
[[nodiscard]] std::string_view resume_token(const shell_knowledge* knowledge) {
	std::string_view token;
	if (knowledge == nullptr || !knowledge->variable("OSC7577_TOKEN", token)
	    || !terminal_signals::resume_token_valid(token))
		return {};
	return token;
}

} // namespace

bool event_loop::write_signal(std::string_view bytes) {
	if (_fds.output < 0 || _exiting || bytes.empty())
		return false;
	// As `write_osc`: inside the next frame's synchronized update at the
	// prompt, at once when a command, a hook or the boundary has the screen.
	if (_phase == phase::editing) {
		_osc_owed.append(bytes);
		_needs_render = true;
		return true;
	}
	return write_all(_fds.output, bytes);
}

bool event_loop::write_notification(std::string_view title, std::string_view body) {
	if (!_options.manage_terminal || !_terminal.is_terminal())
		return false;
	const terminal_signals::notify_form form = terminal_signals::notification_form(_caps.host);
	if (form == terminal_signals::notify_form::none)
		return false;
	tl::small_string bytes;
	terminal_signals::append_notification(bytes, form, title, body);
	return write_signal(std::string_view{bytes.data(), bytes.size()});
}

bool event_loop::write_progress(std::uint8_t state, int percent) {
	if (!_options.manage_terminal || !_terminal.is_terminal() || state > 4
	    || !terminal_signals::host_takes_progress(_caps.host))
		return false;
	tl::small_string bytes;
	terminal_signals::append_progress(bytes, static_cast<terminal_signals::progress_state>(state),
	                                  percent);
	return write_signal(std::string_view{bytes.data(), bytes.size()});
}

void event_loop::append_prompt_signals(tl::small_string& out, bool ran, int status) {
	const lua::terminal_settings& want = _options.terminal;
	// The busy bar the accept put up comes down.
	if (std::exchange(_progress_shown, false))
		terminal_signals::append_progress(out, terminal_signals::progress_state::remove);
	// OSC 7501: error for a line that failed - a Ctrl-C is the user's, not a
	// failure - and idle otherwise, written only when it changes what Rex
	// was last told.
	if (want.status && _caps.host == terminal_host::rex) {
		const bool failed = ran && status != 0 && status != 128 + SIGINT;
		if (failed) {
			tl::small_string msg;
			msg.append(std::string_view{_accepted.data(), _accepted.size()});
			msg.append(" (exit ");
			msg.append(tl::decimal{status}.view());
			msg.push_back(')');
			terminal_signals::append_program_status(out, program_state::error,
			                                        std::string_view{msg.data(), msg.size()});
			_status_sent = static_cast<std::uint8_t>(program_state::error);
		} else if (_status_sent != static_cast<std::uint8_t>(program_state::idle)) {
			terminal_signals::append_program_status(out, program_state::idle);
			_status_sent = static_cast<std::uint8_t>(program_state::idle);
		}
	}
	// THE NOTIFICATION AFTER A LONG COMMAND (#409): one test when off.
	if (want.notify_ms != 0 && ran && _shell != nullptr)
		(void)terminal_signals::append_finished_notification(
			out, terminal_signals::notification_form(_caps.host), want.notify_ms,
			std::string_view{_accepted.data(), _accepted.size()}, _shell->last_duration_ms(),
			status, _unfocused_at_start);
	// OSC 7577 at the first prompt and whenever the terminal comes back from
	// a command - which may have changed the directory, or been a child that
	// reported a record of its own on the token it was passed.
	if (want.resume && (ran || !_resume_reported)) {
		const std::string_view token = resume_token(_shell_knowledge);
		if (!token.empty()) {
			std::string_view pwd;
			if (!_shell_knowledge->variable("PWD", pwd))
				pwd = {};
			const std::size_t before = out.size();
			terminal_signals::append_program_resume(out, ::getpid(), ::time(nullptr),
			                                        _shell_knowledge->own_path(), pwd, token);
			_resume_reported = _resume_reported || out.size() != before;
		}
	}
}

bool event_loop::notify_wants_focus() const noexcept {
	if (_options.terminal.notify_ms == 0 || !_options.manage_terminal)
		return false;
	const terminal_signals::notify_form form = terminal_signals::notification_form(_caps.host);
	return form == terminal_signals::notify_form::osc777 || form == terminal_signals::notify_form::osc9;
}

void event_loop::append_command_signals(tl::small_string& out) {
	const lua::terminal_settings& want = _options.terminal;
	// Where the user was as the command started: the last focus report.
	_unfocused_at_start = _focus == 2;
	if (want.status && _caps.host == terminal_host::rex) {
		terminal_signals::append_program_status(out, program_state::working,
		                                        std::string_view{_accepted.data(), _accepted.size()});
		_status_sent = static_cast<std::uint8_t>(program_state::working);
	}
	if (want.progress && terminal_signals::host_takes_progress(_caps.host)) {
		terminal_signals::append_progress(out, terminal_signals::progress_state::busy);
		_progress_shown = true;
	}
}

void event_loop::append_goodbye_signals(tl::small_string& out) {
	if (_status_sent != static_cast<std::uint8_t>(program_state::none)) {
		terminal_signals::append_program_status_clear(out);
		_status_sent = 0;
	}
	if (_progress_shown) {
		terminal_signals::append_progress(out, terminal_signals::progress_state::remove);
		_progress_shown = false;
	}
	// "Send clear when the user ends the program" - and only then: a hangup
	// leaves the record for the pane Rex restores.
	if (std::exchange(_resume_reported, false)) {
		const std::string_view token = resume_token(_shell_knowledge);
		if (!token.empty())
			terminal_signals::append_program_resume_clear(out, ::getpid(), ::time(nullptr), token);
	}
}

bool event_loop::theme_follows_scheme() const noexcept {
	return _registry != nullptr && _theme.reads_terminal()
	       && _caps.color_scheme_reports == capability::yes && _options.terminal.protocols;
}

void event_loop::scheme_switched() noexcept {
	// The terminal's colours changed with its scheme; a theme made from them
	// asks for them again, and the answers repaint it (`note_terminal_colors`).
	if (_registry == nullptr || !_theme.reads_terminal() || _phase != phase::editing)
		return;
	if (_terminal.requery_colors())
		_decoder.expect_replies();
}

} // namespace lesh::ui
