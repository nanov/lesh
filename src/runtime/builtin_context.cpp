#include "runtime/builtin_context.h"

#include "leshtl/clock.h"
#include "runtime/shell_state.h"
#include "runtime/signals.h"
#include "substrate/grapheme.h"
#include "substrate/numeric.h"
#include "substrate/terminal_host.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

// The builtin context's refresh and its calls back (#433). See
// builtin_context.h and shell_state::builtin_context_for_call.

namespace lesh::runtime {

bool builtin_context::vprintf(const char* format, va_list args) const {
	if (capture == nullptr)
		return std::vfprintf(stdout, format, args) >= 0;
	va_list again;
	va_copy(again, args);
	char small[256];
	const int n = std::vsnprintf(small, sizeof small, format, args);
	if (n < 0) {
		va_end(again);
		return false;
	}
	if (static_cast<size_t>(n) < sizeof small) {
		capture->append(std::string_view{small, static_cast<size_t>(n)});
	} else {
		const size_t at = capture->size();
		capture->resize(at + static_cast<size_t>(n) + 1);
		(void)std::vsnprintf(capture->data() + at, static_cast<size_t>(n) + 1, format, again);
		capture->resize(at + static_cast<size_t>(n));
	}
	va_end(again);
	return true;
}

namespace {

const builtin_context& full(const lesh_builtin_context* ctx) noexcept {
	// Every context the shell hands out is one of its own.
	return *static_cast<const builtin_context*>(ctx);
}

uint8_t kind_of(int fd) noexcept {
	struct stat st {};
	if (::fstat(fd, &st) != 0)
		return LESH_STREAM_CLOSED;
	if (S_ISFIFO(st.st_mode) || S_ISSOCK(st.st_mode))
		return LESH_STREAM_PIPE;
	if (S_ISCHR(st.st_mode) && ::isatty(fd) != 0)
		return LESH_STREAM_TERMINAL;
	return LESH_STREAM_FILE;
}

int32_t write_through(const lesh_builtin_context* ctx, int32_t fd, const char* data, size_t len) {
	if (ctx == nullptr || (data == nullptr && len != 0) || (fd != 1 && fd != 2)) {
		errno = EINVAL;
		return -1;
	}
	if (fd == 1 && full(ctx).capture != nullptr) {
		full(ctx).capture->append(std::string_view{data, len});
		return 0;
	}
	// Straight to the descriptor, after what stdio already holds for it, so a
	// plugin that mixes this with write(2) sees its bytes in the order it
	// wrote them.
	std::FILE* const stream = fd == 1 ? stdout : stderr;
	if (std::fflush(stream) != 0)
		return -1;
	size_t done = 0;
	while (done < len) {
		const ssize_t put = ::write(fd, data + done, len - done);
		if (put < 0 && errno == EINTR)
			continue;
		if (put <= 0)
			return -1;
		done += static_cast<size_t>(put);
	}
	return 0;
}

int32_t getvar_of(const lesh_builtin_context* ctx, const char* name, size_t name_len,
                  const char** value_out, size_t* value_len_out) {
	if (ctx == nullptr || full(ctx).state == nullptr || (name == nullptr && name_len != 0) ||
	    value_out == nullptr || value_len_out == nullptr)
		return LESH_ERR_INVAL;
	std::string_view value;
	if (!full(ctx).state->lookup(std::string_view{name, name_len}, value))
		return LESH_ERR_NOTFOUND;
	*value_out = value.data();
	*value_len_out = value.size();
	return LESH_OK;
}

int32_t option_of(const lesh_builtin_context* ctx, const char* name, size_t name_len) {
	if (ctx == nullptr || ctx->shell == nullptr)
		return LESH_ERR_INVAL;
	int32_t on = 0;
	const int32_t rc = lesh_option_get(ctx->shell, name, name_len, &on);
	return rc == LESH_OK ? on : rc;
}

int32_t interrupted_now(const lesh_builtin_context*) {
	return g_pending[SIGINT] != 0 ? 1 : 0;
}

uint64_t now_ms_of(const lesh_builtin_context*) {
	return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
		tl::steady_clock::now().time_since_epoch()).count());
}

uint64_t tick_of(const lesh_builtin_context* ctx) { return now_ms_of(ctx) / 10; }

int32_t physical_cwd_of(const lesh_builtin_context*, char* out, size_t capacity,
                        size_t* length_out) {
	if (out == nullptr && capacity != 0)
		return LESH_ERR_INVAL;
	const tl::string here = shell_state::physical_working_directory();
	if (length_out != nullptr)
		*length_out = here.size();
	if (here.size() > capacity)
		return LESH_ERR_TOOSMALL;
	if (!here.empty())
		std::memcpy(out, here.data(), here.size());
	return LESH_OK;
}

size_t text_width_of(const lesh_builtin_context*, const char* text, size_t len) {
	if (text == nullptr || len == 0)
		return 0;
	return static_cast<size_t>(grapheme::string_width(std::string_view{text, len}));
}

bool names_utf8(std::string_view locale) noexcept {
	for (size_t i = 0; i + 3 < locale.size(); ++i) {
		const auto lower = [&](size_t k) {
			const char c = locale[k];
			return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
		};
		if (lower(i) == 'u' && lower(i + 1) == 't' && lower(i + 2) == 'f') {
			size_t k = i + 3;
			if (k < locale.size() && locale[k] == '-')
				++k;
			if (k < locale.size() && locale[k] == '8')
				return true;
		}
	}
	return false;
}

uint8_t host_of_environment() noexcept {
	return static_cast<uint8_t>(
	    terminal_host_from_environment([](const char* name) { return std::getenv(name); }));
}

static_assert(static_cast<unsigned>(terminal_host::unknown) == LESH_HOST_UNKNOWN);
static_assert(static_cast<unsigned>(terminal_host::rex) == LESH_HOST_REX);
static_assert(static_cast<unsigned>(terminal_host::ghostty) == LESH_HOST_GHOSTTY);
static_assert(static_cast<unsigned>(terminal_host::kitty) == LESH_HOST_KITTY);
static_assert(static_cast<unsigned>(terminal_host::other) == LESH_HOST_OTHER);
static_assert(static_cast<unsigned>(terminal_host::iterm) == LESH_HOST_ITERM);
static_assert(static_cast<unsigned>(terminal_host::wezterm) == LESH_HOST_WEZTERM);

} // namespace

void shell_state::refresh_builtin_context() {
	builtin_context& c = _builtin_context;
	const auto var = [this](std::string_view name, std::string_view& out) {
		return lookup(name, out);
	};
	const auto view_into = [&](std::string_view name, const char*& data, size_t& length) {
		std::string_view value;
		if (var(name, value)) {
			data = value.data();
			length = value.size();
		} else {
			data = nullptr;
			length = 0;
		}
	};

	c.size = sizeof(lesh_builtin_context);
	c.version = LESH_BUILTIN_CONTEXT_VERSION;
	c.state = this;
	c.shell = abi_handle(*this);
	c.write = &write_through;
	c.getvar = &getvar_of;
	c.option = &option_of;
	c.interrupted = &interrupted_now;
	c.now_ms = &now_ms_of;
	c.tick = &tick_of;
	c.physical_cwd = &physical_cwd_of;
	c.text_width = &text_width_of;

	// The streams. Inside an in-process `$( )` stdout is the capture whatever
	// fd 1 is; a redirection around the builtin took the capture aside, and
	// then fd 1 is what it says.
	c.capture = _captured_output;
	c.stdin_kind = kind_of(STDIN_FILENO);
	c.stdout_kind = c.capture != nullptr ? static_cast<uint8_t>(LESH_STREAM_CAPTURE)
	                                     : kind_of(STDOUT_FILENO);
	c.stderr_kind = kind_of(STDERR_FILENO);
	c.columns = 0;
	c.rows = 0;
	if (c.stdout_kind == LESH_STREAM_TERMINAL) {
		struct winsize ws {};
		if (::ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0) {
			c.columns = ws.ws_col;
			c.rows = ws.ws_row;
		}
	}
	if (_resize_counter != nullptr)
		_context_resizes = *_resize_counter;

	// Colour: what the terminal takes, and whether stdout may have it.
	std::string_view term, colorterm, no_color, ignored;
	const bool has_term = var("TERM", term);
	view_into("TERM", c.term, c.term_len);
	(void)var("COLORTERM", colorterm);
	const bool no_color_set = var("NO_COLOR", no_color) && !no_color.empty();
	if (!has_term || term.empty() || term == "dumb")
		c.color_depth = LESH_COLOR_DEPTH_NONE;
	else if (colorterm == "truecolor" || colorterm == "24bit" || term.ends_with("-direct"))
		c.color_depth = LESH_COLOR_DEPTH_TRUECOLOR;
	else if (term.find("256") != std::string_view::npos)
		c.color_depth = LESH_COLOR_DEPTH_256;
	else
		c.color_depth = LESH_COLOR_DEPTH_16;
	const bool forced = var("CLICOLOR", ignored) && var("CLICOLOR_FORCE", ignored);
	c.color_allowed = forced || (c.stdout_kind == LESH_STREAM_TERMINAL && !no_color_set &&
	                             c.color_depth != LESH_COLOR_DEPTH_NONE)
		? 1 : 0;

	// UTF-8, POSIX's precedence; lesh's own text is UTF-8 whatever the locale
	// (#235), so with none of the three set the answer is yes.
	std::string_view locale;
	if (!(var("LC_ALL", locale) && !locale.empty()) && !(var("LC_CTYPE", locale) && !locale.empty()))
		(void)var("LANG", locale);
	c.utf8 = locale.empty() || names_utf8(locale) ? 1 : 0;
	if (_context_host == 0xFF)
		_context_host = host_of_environment();
	// THE PROBE'S ANSWER WINS ONCE IT IS IN (#410): XTVERSION names the
	// terminal through ssh and sudo, and a host known to draw 24-bit colour
	// lifts a depth only TERM guessed - the COLORTERM those dropped.
	c.host = _probed_host != 0xFF ? _probed_host : _context_host;
	if (_probed_truecolor && (c.color_depth == LESH_COLOR_DEPTH_16 || c.color_depth == LESH_COLOR_DEPTH_256))
		c.color_depth = LESH_COLOR_DEPTH_TRUECOLOR;

	// The shell.
	c.interactive = _interactive ? 1 : 0;
	c.emulation = static_cast<uint8_t>(_emulation.shell);
	c.layer_depth = layer_depth();
	c.in_layer = c.layer_depth != 0 ? 1 : 0;
	c.in_capture = c.capture != nullptr ? 1 : 0;
	c.in_subshell = c.in_layer != 0 || _in_subshell || c.in_capture != 0 ? 1 : 0;
	c.owns_terminal = _tty_fd >= 0 ? 1 : 0;
	c.has_line_editor = _editor_console != nullptr ? 1 : 0;
	c.privileged = ::geteuid() == 0 ? 1 : 0;
	c.pid = static_cast<int32_t>(::getpid());
	c.ppid = static_cast<int32_t>(::getppid());
	// Read as the prompt's `%L` reads it: not a number is 0.
	std::string_view shlvl;
	c.shlvl = 0;
	if (var("SHLVL", shlvl)) {
		const numeric_result parsed = parse_integer(shlvl, numeric_site::prompt_variable);
		if (parsed.status == numeric_parse::ok)
			c.shlvl = static_cast<int32_t>(std::clamp<int64_t>(parsed.value, INT32_MIN, INT32_MAX));
	}

	// The place.
	view_into("PWD", c.cwd, c.cwd_len);
	view_into("HOME", c.home, c.home_len);

	_context_built = _context_generation;
	++_context_refreshes;
}

} // namespace lesh::runtime
