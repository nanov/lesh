// zsh/sched's `sched` and $zsh_scheduled_events (#347): commands the line editor
// runs at a time of day, while the shell waits for a line. A script keeps the
// list and runs none of it, as in zsh.

#include "leshtl/heap.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"
#include "runtime/builtins.h"
#include "runtime/diagnostic.h"
#include "runtime/output_sink.h"
#include "runtime/shell_state.h"
#include "substrate/numeric.h"

#include <cstdio>
#include <cstring>
#include <ctime>
#include <string_view>

namespace lesh::runtime {

namespace {

constexpr std::string_view kWho{"sched"};

struct event {
	std::time_t at;
	bool own_line;  // `-o`: the line on the screen is to be erased first
	tl::small_string command;
};
// By time, the soonest first. Null until the first `sched TIME`.
tl::vector<event>* g_events = nullptr;

void note_next() noexcept {
	next_scheduled = g_events == nullptr || g_events->empty() ? 0 : (*g_events)[0].at;
	// A `sched 0 ...` is due, and 0 says there is none.
	if (next_scheduled <= 0 && g_events != nullptr && !g_events->empty())
		next_scheduled = 1;
}

// The number at `s`, which moves past it; none is zero.
long number_at(const char*& s) noexcept {
	const digit_run run = scan_digits(s, 10, 1'000'000'000'000'000);
	s += run.consumed;
	return static_cast<long>(run.value);
}

// `+SECONDS`, `+HH:MM[:SS]`, `HH:MM[:SS][am|pm]` or seconds since the epoch.
// zsh's reading, which adds twelve hours for `pm` whatever the hour is.
bool read_time(const char* s, std::time_t now, std::time_t& at) {
	const bool relative = *s == '+';
	if (relative)
		++s;
	long hours = number_at(s);
	if (*s == '\0') {
		at = relative ? now + hours : hours;
		return true;
	}
	if (*s++ != ':')
		return false;
	long seconds = number_at(s) * 60;
	if (*s == ':')
		seconds += number_at(++s);
	if (relative) {
		at = now + hours * 3600 + seconds;
		return *s == '\0';
	}
	if (*s != '\0' && std::strchr("aApP", *s) == nullptr)
		return false;
	if (*s == 'p' || *s == 'P')
		hours += 12;
	std::tm today{};
	(void)::localtime_r(&now, &today);
	at = now - (today.tm_hour * 3600L + today.tm_min * 60L + today.tm_sec) + hours * 3600 + seconds;
	if (at < now)
		at += 24 * 3600;
	return true;
}

void list(shell_state& state) {
	if (g_events == nullptr)
		return;
	output_sink out{state.captured_output()};
	int number = 0;
	for (const event& e : *g_events) {
		std::tm when{};
		char text[64];
		char day[40];
		(void)::localtime_r(&e.at, &when);
		(void)std::strftime(day, sizeof day, "%a %b %e %k:%M:%S", &when);
		const int n = std::snprintf(text, sizeof text, "%3d %s ", ++number, day);
		out.put({text, static_cast<size_t>(n)});
		if (e.own_line)
			out.put("-o ");
		else if (!e.command.empty() && e.command[0] == '-')
			out.put("-- ");
		out.put(e.command.view());
		out.put('\n');
	}
}

} // namespace

bool take_scheduled(tl::small_string& command) {
	if (g_events == nullptr || g_events->empty() || (*g_events)[0].at > std::time(nullptr))
		return false;
	command = std::move((*g_events)[0].command);
	g_events->erase(g_events->begin());
	note_next();
	return true;
}

void forget_scheduled() noexcept {
	g_events = nullptr;
	next_scheduled = 0;
}

void each_scheduled(void (*see)(void*, std::string_view), void* ctx) {
	if (g_events == nullptr)
		return;
	for (const event& e : *g_events) {
		tl::small_string line;
		line.append(tl::decimal{static_cast<long long>(e.at)});
		line.append(e.own_line ? ":-o:" : "::").append(e.command.view());
		see(ctx, line.view());
	}
}

builtin_result builtin_sched(shell_state& state, char** argv) {
	char** at = argv + 1;
	bool own_line = false;
	for (; *at != nullptr && **at == '-'; ++at) {
		const char* const option = *at + 1;
		if (*option >= '0' && *option <= '9') {
			const char* at_digits = option;
			const long item = number_at(at_digits);
			if (item == 0) {
				report_zsh(kWho, "usage for delete: sched -<item#>.");
				return {1};
			}
			if (g_events == nullptr || static_cast<size_t>(item) > g_events->size()) {
				report_zsh(kWho, "not that many entries");
				return {1};
			}
			g_events->erase(g_events->begin() + (item - 1));
			note_next();
			return {0};
		}
		if (*option == '-') {
			++at;
			break;
		}
		if (std::strcmp(option, "o") == 0) {
			own_line = true;
		} else if (*option != '\0') {
			report_zsh(kWho, "bad option: -%c", *option);
			return {1};
		} else {
			break;
		}
	}
	if (*at == nullptr) {
		list(state);
		return {0};
	}
	if (at[1] == nullptr) {
		report_zsh(kWho, "not enough arguments");
		return {1};
	}
	use_shell_time_zone(state);
	event e{0, own_line, {}};
	if (!read_time(*at++, std::time(nullptr), e.at)) {
		report_zsh(kWho, "bad time specifier");
		return {1};
	}
	for (; *at != nullptr; ++at) {
		if (!e.command.empty())
			e.command.push_back(' ');
		e.command.append(state.argument(*at));
	}
	if (g_events == nullptr)
		g_events = tl::make<tl::vector<event>>();
	auto place = g_events->begin();
	while (place != g_events->end() && place->at < e.at)
		++place;
	g_events->insert(place, std::move(e));
	note_next();
	return {0};
}

} // namespace lesh::runtime
