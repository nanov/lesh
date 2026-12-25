// zsh's `fc`, `history` and `r` (#347), and `print -s`'s place to put a line.
//
// The events are the console's walk, numbered from the oldest as run_fc's POSIX
// form numbers them (builtins_utility.cpp): the line running now is not among
// them. At a prompt they are lesh's stored history, in a script what `print -s`
// added. There is one history and every session shares it, so `-I` and `-L`
// change nothing, and `-R`, `-W` and `-A` without a file have nothing to do.

#include "leshtl/string.h"
#include "leshtl/vector.h"
#include "runtime/bash_tables.h"
#include "runtime/builtins.h"
#include "runtime/diagnostic.h"
#include "runtime/output_sink.h"
#include "runtime/pattern.h"
#include "runtime/shell_state.h"
#include "substrate/numeric.h"

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string_view>

namespace lesh::runtime {

namespace {

struct listing_options {
	bool list = false;
	bool numbers = true;
	bool reverse = false;
	bool rerun = false;        // -s, `-e -` and `r`
	bool durations = false;    // -D
	bool match = false;        // -m
	char stamps = '\0';        // d, f, E, i, or t for `format`
	const char* format = nullptr;
	const char* editor = nullptr;
	char file = '\0';          // -R, -W or -A
	bool new_only = false;     // -I
};

struct events {
	// A script's last line is the one that runs, as far as zsh is concerned:
	// nothing searches it or runs it again, and a number from the end is 0.
	events(const history_console* console, bool in_script) : from(console), script(in_script) {
		if (from != nullptr)
			from->for_each_record_newest_first([this](const history_console::record&) {
				++count;
				return true;
			});
	}
	// The number of the newest that starts with `text`, 0 for none.
	[[nodiscard]] int64_t starting_with(std::string_view text) const {
		int64_t number = count + 1;
		int64_t found = 0;
		if (from != nullptr)
			from->for_each_record_newest_first([&](const history_console::record& one) {
				--number;
				if (!(script && number == count) && one.text.starts_with(text))
					found = number;
				return found == 0;
			});
		return found;
	}
	const history_console* from;
	const bool script;
	int64_t count = 0;
};

// What a `first` or `last` names: a number, from the end when it is negative,
// or the start of a line.
bool resolve(const events& all, const char* word, int64_t& out) {
	const numeric_result number = parse_integer(std::string_view{word}, numeric_site::fc_event);
	if (number.status == numeric_parse::ok) {
		out = number.value >= 0 ? number.value
		      : all.script      ? 0
		                        : std::max<int64_t>(all.count + 1 + number.value, 0);
		return true;
	}
	out = all.starting_with(word);
	if (out == 0)
		report_zsh("fc", "event not found: %s", word);
	return out != 0;
}

// A line as a listing shows it, on one line of the screen.
void put_shown(output_sink& out, std::string_view text) {
	for (const char c : text) {
		const auto byte = static_cast<unsigned char>(c);
		if (c == '\n') {
			out.put("\\n");
		} else if (c == '\t') {
			out.put("\\t");
		} else if (byte < 0x20 || byte == 0x7f) {
			out.put('^');
			out.put(static_cast<char>(byte ^ 0x40));
		} else {
			out.put(c);
		}
	}
	out.put('\n');
}

void put_stamp(output_sink& out, const listing_options& o, uint64_t when) {
	const auto at = static_cast<time_t>(when);
	struct ::tm local{};
	::localtime_r(&at, &local);
	char text[256];
	int n = 0;
	const int year = local.tm_year + 1900;
	const int month = local.tm_mon + 1;
	const int hour = local.tm_hour;
	const int minute = local.tm_min;
	switch (o.stamps) {
		case 't': n = static_cast<int>(std::strftime(text, sizeof text, o.format, &local)); break;
		case 'f': n = std::snprintf(text, sizeof text, "%d/%d/%d %02d:%02d", month, local.tm_mday, year,
		                            hour, minute); break;
		case 'E': n = std::snprintf(text, sizeof text, "%d.%d.%d %02d:%02d", local.tm_mday, month, year,
		                            hour, minute); break;
		case 'i': n = std::snprintf(text, sizeof text, "%d-%02d-%02d %02d:%02d", year, month,
		                            local.tm_mday, hour, minute); break;
		default: n = std::snprintf(text, sizeof text, "%02d:%02d", hour, minute); break;
	}
	out.put(std::string_view{text, static_cast<size_t>(n)});
	out.put("  ");
}

void put_event(output_sink& out, const listing_options& o, int64_t number,
               const history_console::record& one) {
	char text[48];
	if (o.numbers)
		out.put(std::string_view{text, static_cast<size_t>(std::snprintf(
			text, sizeof text, "%5lld  ", static_cast<long long>(number)))});
	if (o.stamps != '\0')
		put_stamp(out, o, one.when);
	if (o.durations) {
		const int64_t seconds = one.duration_ms < 0 ? 0 : one.duration_ms / 1000;
		out.put(std::string_view{text, static_cast<size_t>(std::snprintf(
			text, sizeof text, "%lld:%02lld  ", static_cast<long long>(seconds / 60),
			static_cast<long long>(seconds % 60)))});
	}
	put_shown(out, one.text);
}

// `-W file` and `-A file`: every event, oldest first, in zsh's file format -
// with the times under extendedhistory - so zsh can read it.
int write_file(const shell_state& state, const events& all, const char* path, bool append) {
	std::FILE* const file = std::fopen(path, append ? "a" : "w");
	if (file == nullptr) {
		report_zsh_errno("fc", errno, path);
		return 1;
	}
	struct kept {
		tl::string text;
		uint64_t when;
		int64_t seconds;
	};
	tl::vector<kept> lines;
	if (all.from != nullptr)
		all.from->for_each_record_newest_first([&](const history_console::record& one) {
			lines.push_back({tl::string{one.text}, one.when,
			                 one.duration_ms < 0 ? 0 : one.duration_ms / 1000});
			return true;
		});
	constexpr size_t kExtended = static_cast<size_t>(zsh_opt::row("extendedhistory"));
	const bool extended = state.zsh_option_on(kExtended);
	for (size_t i = lines.size(); i-- != 0;) {
		if (extended)
			std::fprintf(file, ": %llu:%lld;", static_cast<unsigned long long>(lines[i].when),
			             static_cast<long long>(lines[i].seconds));
		for (const char c : lines[i].text.view()) {
			if (c == '\n')
				std::fputc('\\', file);
			std::fputc(c, file);
		}
		std::fputc('\n', file);
	}
	if (std::fclose(file) == 0)
		return 0;
	report_zsh_errno("fc", errno, path);
	return 1;
}

// `old=new`, every occurrence of each in turn. False when none was there.
bool replace_words(char* const* from, char* const* to, tl::string& text) {
	bool any = from == to;
	for (; from != to; ++from) {
		const std::string_view word{*from};
		const std::string_view old = word.substr(0, word.find('='));
		const std::string_view fresh = word.substr(old.size() + 1);
		tl::string built;
		size_t at = 0;
		for (size_t hit = 0; !old.empty() && (hit = text.view().find(old, at)) != std::string_view::npos;
		     at = hit + old.size()) {
			built.append(text.view().substr(at, hit - at));
			built.append(fresh);
			any = true;
		}
		built.append(text.view().substr(at));
		text = std::move(built);
	}
	return any;
}

// Run what was found in place of the `fc` line, which the history then holds.
int run_text(shell_state& state, std::string_view text, source_runner run, void* self) {
	std::fwrite(text.data(), 1, text.size(), stderr);
	std::fputc('\n', stderr);
	if (history_console* const console = state.history())
		console->replace_current(text);
	return run(self, text);
}

} // namespace

uint64_t zsh_history_number(const shell_state& state) {
	const events all{state.history(), !state.interactive()};
	// A script runs no line of its history.
	return static_cast<uint64_t>(all.count) + (state.interactive() ? 1 : 0);
}

int run_zsh_fc(shell_state& state, char** argv, source_runner run, void* self) {
	const char* const who = argv[0];
	listing_options o;
	o.list = std::strcmp(who, "history") == 0;
	o.rerun = std::strcmp(who, "r") == 0;
	const bool only_lists = o.list;
	const bool takes_options = !o.rerun;
	char** at = argv + 1;
	for (; takes_options && *at != nullptr && (*at)[0] == '-' && (*at)[1] != '\0' &&
	       ((*at)[1] < '0' || (*at)[1] > '9');
	     ++at) {
		if (std::strcmp(*at, "--") == 0) {
			++at;
			break;
		}
		for (const char* c = *at + 1; *c != '\0'; ++c) {
			const auto argument = [&]() -> const char* {
				const char* const rest = c[1] != '\0' ? c + 1 : *(at + 1) != nullptr ? *++at : nullptr;
				if (rest == nullptr)
					report_zsh(who, "argument expected: -%c", *c);
				return rest;
			};
			bool taken = false;
			switch (only_lists && std::strchr("lepPRWAIs", *c) != nullptr ? '\0' : *c) {
				case 'l': o.list = true; break;
				case 'n': o.numbers = false; break;
				case 'r': o.reverse = true; break;
				case 's': o.rerun = true; break;
				case 'D': o.durations = true; break;
				case 'm': o.match = true; break;
				case 'L': break;
				case 'I': o.new_only = true; break;
				case 'd':
					if (o.stamps == '\0')
						o.stamps = 'd';
					break;
				case 'f':
				case 'E':
				case 'i': o.stamps = *c; break;
				case 't':
					if ((o.format = argument()) == nullptr)
						return 1;
					o.stamps = 't';
					taken = true;
					break;
				case 'e':
					if ((o.editor = argument()) == nullptr)
						return 1;
					o.rerun = std::strcmp(o.editor, "-") == 0;
					taken = true;
					break;
				case 'R':
				case 'W':
				case 'A': o.file = *c; break;
				case 'p':
				case 'P':
				case 'a':
					report_zsh(who, "-%c: lesh has one history, which every session shares", *c);
					return 1;
				default:
					report_zsh(who, "bad option: -%c", *c);
					return 1;
			}
			if (taken)
				break;
		}
	}

	if (o.file != '\0') {
		if (*at == nullptr)
			return 0;
		if (o.file == 'R') {
			report_zsh(who, "-R: lesh reads its own history alone");
			return 1;
		}
		return write_file(state, events{state.history(), !state.interactive()}, *at, o.file == 'A');
	}

	const char* pattern = nullptr;
	if (o.match) {
		if (*at == nullptr) {
			report_zsh(who, "-m: pattern expected");
			return 1;
		}
		pattern = *at++;
	}
	const events all{state.history(), !state.interactive()};
	char** const changes = at;
	if (!o.list)
		while (*at != nullptr && std::strchr(*at, '=') != nullptr)
			++at;
	char** const changes_end = at;

	const auto recurses = [] {
		report_zsh("fc", "current history line would recurse endlessly, aborted");
		return 1;
	};
	const auto is_current = [&](int64_t number) { return all.script && number >= all.count; };
	if (o.rerun) {
		int64_t which = all.count;
		if (*at != nullptr && !resolve(all, *at, which))
			return 1;
		if (run == nullptr || is_current(which))
			return recurses();
		tl::string text;
		bool found = false;
		int64_t number = all.count + 1;
		if (all.from != nullptr)
			all.from->for_each_record_newest_first([&](const history_console::record& one) {
				found = --number == which;
				if (found)
					text.assign(one.text);
				return !found;
			});
		if (!found) {
			report_zsh("fc", "no such event: %lld", static_cast<long long>(which == 0 && !all.script ? 1 : which));
			return 1;
		}
		if (!replace_words(changes, changes_end, text)) {
			report_zsh("fc", "no substitutions performed");
			return 1;
		}
		return run_text(state, text.view(), run, self);
	}

	if (at[0] != nullptr && at[1] != nullptr && at[2] != nullptr) {
		report_zsh("fc", "too many arguments");
		return 1;
	}
	// What may run again: all but a script's last line. Without an event a
	// script edits its first one, as zsh's negative default ends up there.
	const int64_t newest = o.list || !all.script ? all.count : all.count - 1;
	int64_t first = o.list ? std::max<int64_t>(all.count - (all.script ? 16 : 15), 1)
	                       : all.script ? 1 : newest;
	int64_t last = o.list ? newest : first;
	if (at[0] != nullptr) {
		if (!resolve(all, at[0], first) || (at[1] != nullptr && !resolve(all, at[1], last)))
			return 1;
		if (at[1] == nullptr && !o.list)
			last = first;
	}
	if (!o.list) {
		if (o.reverse || first > last) {
			report_zsh("fc", "history events can't be executed backwards, aborted");
			return 1;
		}
		if (at[0] != nullptr && at[1] != nullptr)
			last = std::min(last, newest);
		if (run == nullptr || is_current(std::max(first, last)))
			return recurses();
	}
	// `fc -l 5 2` is the same events, the other way round.
	if (at[0] != nullptr && at[1] != nullptr && first > last) {
		std::swap(first, last);
		o.reverse = !o.reverse;
	}
	if (all.count == 0 || first > all.count || last < 1) {
		if (at[0] != nullptr && at[1] != nullptr && first != last)
			report_zsh("fc", "no events in that range");
		else
			report_zsh("fc", "no such event: %lld", static_cast<long long>(first < 1 && !all.script ? 1 : first));
		return 1;
	}

	struct kept {
		tl::string text;
		int64_t number;
		uint64_t when;
		int64_t duration_ms;
	};
	tl::vector<kept> chosen;  // newest first
	int64_t number = all.count + 1;
	all.from->for_each_record_newest_first([&](const history_console::record& one) {
		if (--number < first)
			return false;
		if (number <= last && (pattern == nullptr || state.name_matches(pattern, one.text)))
			chosen.push_back({tl::string{one.text}, number, one.when, one.duration_ms});
		return true;
	});

	if (o.list) {
		output_sink out{state.captured_output()};
		for (size_t i = 0; i < chosen.size(); ++i) {
			const kept& one = chosen[o.reverse ? i : chosen.size() - 1 - i];
			put_event(out, o, one.number, {one.text.view(), one.when, one.duration_ms});
		}
		return 0;
	}

	tl::string text;
	for (size_t i = 0; i < chosen.size(); ++i) {
		text.append(chosen[o.reverse ? i : chosen.size() - 1 - i].text.view());
		text.push_back('\n');
	}
	(void)replace_words(changes, changes_end, text);
	tl::string edited;
	if (const int status = edit_for_fc(state, o.editor != nullptr ? o.editor : "", text, edited, run, self);
	    status != 0)
		return status;
	std::string_view left = edited.view();
	while (left.ends_with('\n'))
		left.remove_suffix(1);
	return left.empty() ? 0 : run_text(state, left, run, self);
}

} // namespace lesh::runtime
