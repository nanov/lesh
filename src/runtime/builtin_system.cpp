// zsh/system (#347): sysopen, sysread, syswrite, sysseek, syserror and
// `zsystem flock`. $errnos, $sysparams and systell() are in zsh_parameters.cpp
// and zsh_math.cpp.
//
// The descriptors are the process's, so a `$( )` that runs in a layer forks
// before any of these but syserror and sysseek (builtin_fits_layer).

#include "leshtl/clock.h"
#include "leshtl/decimal.h"
#include "runtime/arithmetic.h"
#include "runtime/builtins.h"
#include "runtime/diagnostic.h"
#include "runtime/errno_names.h"
#include "runtime/letter_options.h"
#include "runtime/nul_values.h"
#include "runtime/shell_state.h"
#include "runtime/signals.h"
#include "runtime/zsh_tables.h"
#include "substrate/numeric.h"

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <string_view>
#include <unistd.h>

namespace lesh::runtime {

namespace {

// What the last of these to fail left, for a bare `syserror`.
int t_last_error = 0;

int fail(std::string_view who, const char* text) {
	report_zsh(who, "%s", text);
	return 1;
}

bool read_descriptor(std::string_view who, const char* text, int& fd) {
	if (text == nullptr)
		return true;
	const numeric_result number = parse_integer(text, numeric_site::module_descriptor);
	if (number.status != numeric_parse::ok) {
		report_zsh(who, "integer expected: %s", text);
		return false;
	}
	fd = static_cast<int>(number.value);
	return true;
}

// An expression's value; false once reported, and then the command is over.
bool read_expression(shell_state& state, std::string_view text, double& out) {
	arithmetic_result r;
	arithmetic_format format{};
	evaluate_into(text, state, static_cast<std::uint8_t>(state.arithmetic_mode() | arith_blank_zero), r,
	              &format);
	if (!r.ok) {
		if (!r.assignment_refused)
			report_zsh({}, "%s", r.zsh_error != nullptr ? r.zsh_error : "bad math expression");
		return false;
	}
	out = r.formatted && format.is_float ? format.real : static_cast<double>(r.value);
	return true;
}

constexpr builtin_result kAborts{1, control_flow::exit_shell, 1, failure_kind::aborts};

builtin_result store_count(shell_state& state, const char* name, std::size_t count, int status) {
	return name == nullptr ? builtin_result{status}
	                       : give_scalar(state, name, tl::decimal{count}, status);
}

// Everything in `data`, or as much as goes before an error. The bytes written.
std::size_t write_all(shell_state& state, int fd, std::string_view data) {
	std::size_t at = 0;
	while (at < data.size()) {
		const ssize_t n = ::write(fd, data.data() + at, data.size() - at);
		if (n >= 0) {
			at += static_cast<std::size_t>(n);
			continue;
		}
		if (errno != EINTR || state.signals().pending(SIGINT))
			break;
	}
	return at;
}

// --- zsystem flock ----------------------------------------------------------------

int flock_words(const char* text) {
	report_zsh("zsystem", "flock: %s", text);
	return 1;
}

builtin_result unlock(shell_state& state, const char* text) {
	double value = 0;
	if (!read_expression(state, text, value))
		return kAborts;
	const int fd = static_cast<int>(value);
	const zsh_tables* const tables = state.zsh_tables_or_null();
	if (tables != nullptr &&
	    std::find(tables->locks.begin(), tables->locks.end(), fd) != tables->locks.end()) {
		tl::erase_if(state.writable_zsh_tables().locks, [&](int one) { return one == fd; });
		if (::close(fd) == 0)
			return {0};
	}
	report_zsh("zsystem", "flock: file descriptor %d not in use for locking", fd);
	return {1};
}

builtin_result lock(shell_state& state, char** at) {
	bool reads = false, keeps = false;
	const char* name = nullptr;
	double limit = -1, interval = 1;
	for (; *at != nullptr && (*at)[0] == '-'; ++at) {
		const char* c = *at + 1;
		if (*c == '\0' || (*c == '-' && c[1] == '\0')) {
			++at;
			break;
		}
		for (; *c != '\0'; ++c) {
			if (*c == 'e' || *c == 'r') {
				(*c == 'e' ? keeps : reads) = true;
				continue;
			}
			const char letter = *c;
			if (letter != 'f' && letter != 't' && letter != 'i' && letter != 'u') {
				report_zsh("zsystem", "flock: unknown option: %c", letter);
				return {1};
			}
			const char* const value = c[1] != '\0' ? c + 1 : at[1] != nullptr ? *++at : nullptr;
			if (letter == 'u')
				return value == nullptr ? builtin_result{flock_words("not enough arguments")}
				                        : unlock(state, value);
			if (letter == 'f') {
				name = value;
				if (value == nullptr || *value == '\0' || (*value >= '0' && *value <= '9'))
					return {flock_words("option f requires a variable name")};
			} else if (value == nullptr) {
				return {flock_words(letter == 't' ? "option t requires a numeric timeout"
				                                  : "option i requires a numeric retry interval")};
			} else if (letter == 't') {
				if (!read_expression(state, value, limit))
					return kAborts;
				if (limit > 1073741823) {
					report_zsh("zsystem", "flock: invalid timeout value: '%s'", value);
					return {1};
				}
			} else {
				if (!read_expression(state, value, interval))
					return kAborts;
				if (!(interval > 0 && interval * 1e6 <= 0.999 * static_cast<double>(INT64_MAX))) {
					report_zsh("zsystem", "flock: invalid interval value: '%s'", value);
					return {1};
				}
			}
			break;
		}
	}
	if (*at == nullptr)
		return {flock_words("not enough arguments")};
	if (at[1] != nullptr)
		return {flock_words("too many arguments")};

	int fd = ::open(at[0], (reads ? O_RDONLY : O_RDWR) | O_NOCTTY | O_CLOEXEC);
	if (fd < 0) {
		t_last_error = errno;
		char what[PATH_MAX + 64];
		std::snprintf(what, sizeof what, "failed to open %s for writing", at[0]);
		report_zsh_reason("zsystem", what, errno);
		return {1};
	}
	if (const int high = ::fcntl(fd, keeps ? F_DUPFD : F_DUPFD_CLOEXEC, 10); high >= 0) {
		::close(fd);
		fd = high;
	}
	struct flock range {};
	range.l_type = reads ? F_RDLCK : F_WRLCK;
	range.l_whence = SEEK_SET;
	const std::int64_t begun = tl::steady_clock::now().time_since_epoch().count();
	const auto passed = [&] {
		return static_cast<double>(tl::steady_clock::now().time_since_epoch().count() - begun) / 1e9;
	};
	for (;;) {
		if (::fcntl(fd, limit < 0 ? F_SETLKW : F_SETLK, &range) == 0)
			break;
		const int error = errno;
		const bool interrupted = state.signals().pending(SIGINT);
		if (!interrupted && error == EINTR)
			continue;
		const double left = limit - passed();
		if (!interrupted && limit > 0 && (error == EAGAIN || error == EACCES) && left > 0) {
			const double pause = std::min({left, interval, 3600.0});
			(void)::poll(nullptr, 0, std::max(1, static_cast<int>(std::ceil(pause * 1000))));
			if (!state.signals().pending(SIGINT))
				continue;
		}
		::close(fd);
		if (interrupted || state.signals().pending(SIGINT))
			return {128 + SIGINT};
		if (limit > 0 && (error == EAGAIN || error == EACCES))
			return {2};
		t_last_error = error;
		char what[PATH_MAX + 64];
		std::snprintf(what, sizeof what, "failed to lock file %s", at[0]);
		report_zsh_reason("zsystem", what, error);
		return {1};
	}
	state.writable_zsh_tables().locks.push_back(fd);
	return name == nullptr ? builtin_result{0} : give_scalar(state, name, tl::decimal{fd});
}

} // namespace

builtin_result builtin_zsystem(shell_state& state, char** argv) {
	constexpr std::string_view kWho{"zsystem"};
	if (argv[1] == nullptr)
		return {fail(kWho, "not enough arguments")};
	const std::string_view what{argv[1]};
	if (what == "flock")
		return lock(state, argv + 2);
	if (what == "supports") {
		if (argv[2] == nullptr || argv[3] != nullptr) {
			report_zsh(kWho, "supports: %s", argv[2] == nullptr ? "not enough arguments"
			                                                    : "too many arguments");
			return {255};
		}
		const std::string_view asked{argv[2]};
		return {asked == "flock" || asked == "supports" ? 0 : 1};
	}
	report_zsh(kWho, "unknown subcommand: %s", argv[1]);
	return {1};
}

builtin_result builtin_sysopen(shell_state& state, char** argv) {
	constexpr std::string_view kWho{"sysopen"};
	char** at = argv + 1;
	letter_options given;
	if (!given.read(kWho, at, "arw", "mou"))
		return {1};
	int flags = given.has('w') || given.has('a') ? (given.has('r') ? O_RDWR : O_WRONLY) : O_RDONLY;
	flags |= O_NOCTTY | (given.has('a') ? O_APPEND : 0);
	bool closes = false;
	if (const char* const words = given.value('o'); words != nullptr) {
		constexpr struct { std::string_view name; int flag; } kFlags[] = {
			{"cloexec", O_CLOEXEC}, {"nofollow", O_NOFOLLOW}, {"sync", O_SYNC},
#if defined(O_NOATIME)
			{"noatime", O_NOATIME},
#endif
			{"nonblock", O_NONBLOCK}, {"excl", O_EXCL | O_CREAT}, {"creat", O_CREAT},
			{"create", O_CREAT}, {"truncate", O_TRUNC}, {"trunc", O_TRUNC},
		};
		std::string_view rest{words};
		for (bool more = true; more;) {
			const std::size_t comma = rest.find(',');
			const std::string_view written = rest.substr(0, comma);
			more = comma != std::string_view::npos;
			if (more)
				rest.remove_prefix(comma + 1);
			const auto same = [](std::string_view a, std::string_view b) {
				return std::equal(a.begin(), a.end(), b.begin(), b.end(), [](char x, char y) {
					return (x >= 'A' && x <= 'Z' ? x - 'A' + 'a' : x) == y;
				});
			};
			std::string_view word = written;
			if (word.size() > 2 && same(word.substr(0, 2), "o_"))
				word.remove_prefix(2);
			int flag = 0;
			for (const auto& row : kFlags)
				if (same(word, row.name))
					flag = row.flag;
			if (flag == 0) {
				report_zsh(kWho, "unsupported option: %.*s", static_cast<int>(written.size()),
				           written.data());
				return {1};
			}
			closes = closes || flag == O_CLOEXEC;
			flags |= flag;
		}
	}
	mode_t mode = 0666;
	if (const char* const text = given.value('m'); text != nullptr) {
		const digit_run run =
			scan_digits(text, 8, numeric_limit(policy_for(numeric_site::umask_octal), false));
		if (run.consumed == 0 || text[run.consumed] != '\0' || run.overflowed) {
			report_zsh(kWho, "invalid mode %s", text);
			return {1};
		}
		mode = static_cast<mode_t>(run.value);
	}
	const char* const target = given.value('u');
	if (target == nullptr)
		return {fail(kWho, "file descriptor not specified")};
	if (!names_parameter(kWho, target))
		return {1};
	if (*at == nullptr)
		return {fail(kWho, "not enough arguments")};
	if (at[1] != nullptr)
		return {fail(kWho, "too many arguments")};

	tl::small_string path{std::string_view{*at}};
	const int opened = open_unless(path.data(), flags, mode, [&] { return state.signals().pending(SIGINT); });
	if (opened < 0) {
		t_last_error = errno;
		if (errno == EINTR)
			return {128 + SIGINT};
		char what[PATH_MAX + 64];
		std::snprintf(what, sizeof what, "can't open file %s", *at);
		report_zsh_reason(kWho, what, errno);
		return {1};
	}
	// `-u 5` is that descriptor; a name is given one above the script's own.
	const bool numbered = target[0] >= '0' && target[0] <= '9' && target[1] == '\0';
	int fd = opened;
	if (numbered) {
		fd = target[0] - '0';
		if (fd != opened) {
			::dup2(opened, fd);
			::close(opened);
		}
	} else if (const int high = ::fcntl(opened, F_DUPFD, 10); high >= 0) {
		::close(opened);
		fd = high;
	}
	if (closes)
		(void)::fcntl(fd, F_SETFD, FD_CLOEXEC);
	return numbered ? builtin_result{0} : give_scalar(state, target, tl::decimal{fd});
}

builtin_result builtin_sysread(shell_state& state, char** argv) {
	constexpr std::string_view kWho{"sysread"};
	char** at = argv + 1;
	letter_options given;
	if (!given.read(kWho, at, "", "ciost"))
		return {1};
	if (*at != nullptr && at[1] != nullptr)
		return {fail(kWho, "too many arguments")};
	if (!names_parameter(kWho, *at) || !names_parameter(kWho, given.value('c')))
		return {1};
	int in = STDIN_FILENO, out = -1, room = 8192;
	if (!read_descriptor(kWho, given.value('i'), in) || !read_descriptor(kWho, given.value('o'), out) ||
	    !read_descriptor(kWho, given.value('s'), room))
		return {1};
	double seconds = -1;
	if (const char* const text = given.value('t'); text != nullptr)
		if (!read_expression(state, text, seconds))
			return kAborts;
	const char* const count = given.value('c');

	if (seconds >= 0)
		switch (readable_within(state, in, seconds)) {
			case byte_read::byte: break;
			case byte_read::left: return {state.last_status()};
			case byte_read::interrupted: return {128 + SIGINT};
			default: return {4};
		}
	if (!tl::memory_limit::has_room(static_cast<std::size_t>(room))) {
		tl::memory_limit::pass();
		return {1};
	}
	tl::string buffer;
	buffer.resize(static_cast<std::size_t>(room));
	ssize_t got = 0;
	switch (read_some(state, in, buffer.data(), buffer.size(), got)) {
		case byte_read::left: return {state.last_status()};
		case byte_read::interrupted: return {128 + SIGINT};
		default: break;
	}
	if (got < 0) {
		t_last_error = errno;
		return count == nullptr ? builtin_result{2} : give_scalar(state, count, "-1", 2);
	}
	const std::string_view data{buffer.data(), static_cast<std::size_t>(got)};
	note_value(data);
	if (out >= 0 && got > 0) {
		std::fflush(stdout);
		const std::size_t written = write_all(state, out, data);
		if (written == data.size())
			return store_count(state, count, written, 0);
		t_last_error = errno;
		if (*at != nullptr)
			if (const builtin_result r = give_scalar(state, *at, data.substr(written)); r.status != 0)
				return r;
		return store_count(state, count, data.size() - written, 3);
	}
	if (const builtin_result r = store_count(state, count, data.size(), 0); r.status != 0)
		return r;
	const int status = got == 0 ? 5 : 0;
	return out >= 0 ? builtin_result{status}
	                : give_scalar(state, *at != nullptr ? *at : "REPLY", data, status);
}

builtin_result builtin_syswrite(shell_state& state, char** argv) {
	constexpr std::string_view kWho{"syswrite"};
	char** at = argv + 1;
	letter_options given;
	if (!given.read(kWho, at, "", "co"))
		return {1};
	int out = STDOUT_FILENO;
	if (!read_descriptor(kWho, given.value('o'), out))
		return {1};
	if (*at == nullptr)
		return {fail(kWho, "not enough arguments")};
	if (at[1] != nullptr)
		return {fail(kWho, "too many arguments")};
	if (!names_parameter(kWho, given.value('c')))
		return {1};
	const std::string_view data = state.argument(*at);
	std::fflush(stdout);
	const std::size_t written = write_all(state, out, data);
	const int status = written == data.size() ? 0 : 2;
	if (status != 0)
		t_last_error = errno;
	return store_count(state, given.value('c'), written, status);
}

builtin_result builtin_sysseek(shell_state& state, char** argv) {
	constexpr std::string_view kWho{"sysseek"};
	char** at = argv + 1;
	letter_options given;
	if (!given.read(kWho, at, "", "uw", true))
		return {1};
	int fd = STDIN_FILENO;
	if (!read_descriptor(kWho, given.value('u'), fd))
		return {1};
	int from = SEEK_SET;
	if (const char* const word = given.value('w'); word != nullptr) {
		const std::string_view name{word};
		if (name != "start" && name != "end" && name != "current") {
			report_zsh(kWho, "unknown argument to -w: %s", word);
			return {1};
		}
		from = name == "end" ? SEEK_END : name == "current" ? SEEK_CUR : SEEK_SET;
	}
	if (*at == nullptr)
		return {fail(kWho, "not enough arguments")};
	if (at[1] != nullptr)
		return {fail(kWho, "too many arguments")};
	double offset = 0;
	if (!read_expression(state, *at, offset))
		return kAborts;
	if (::lseek(fd, static_cast<off_t>(offset), from) >= 0)
		return {0};
	t_last_error = errno;
	return {2};
}

builtin_result builtin_syserror(shell_state& state, char** argv) {
	constexpr std::string_view kWho{"syserror"};
	char** at = argv + 1;
	letter_options given;
	if (!given.read(kWho, at, "", "ep"))
		return {1};
	if (*at != nullptr && at[1] != nullptr)
		return {fail(kWho, "too many arguments")};
	if (!names_parameter(kWho, given.value('e')))
		return {1};
	int number = t_last_error;
	if (*at != nullptr) {
		const std::string_view text{*at};
		if (!text.empty() && text.find_first_not_of("0123456789") == std::string_view::npos)
			number = static_cast<int>(parse_integer(text, numeric_site::module_number).value);
		else if ((number = errno_named(text)) == 0)
			return {2};
	}
	tl::string message;
	if (const char* const prefix = given.value('p'); prefix != nullptr)
		message.append(std::string_view{prefix});
	message.append(std::string_view{std::strerror(number)});
	if (const char* const name = given.value('e'); name != nullptr)
		return give_scalar(state, name, message.view());
	message.push_back('\n');
	std::fwrite(message.data(), 1, message.size(), stderr);
	return {0};
}

} // namespace lesh::runtime
