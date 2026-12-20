#pragma once

#include "leshtl/string.h"

#include <cstdint>
#include <string_view>

namespace lesh {

// What `time` measured (zsh's and bash's reserved word): wall-clock and CPU
// seconds, and the resource counters zsh's TIMEFMT can name.
struct time_report {
	double elapsed = 0;
	double user = 0;
	double system = 0;
	int64_t max_rss_kb = 0;   // %M
	int64_t shared_text = 0;  // %X: integral KB, as getrusage reports it
	int64_t unshared = 0;     // %D: data and stack
	int64_t swaps = 0;        // %W
	int64_t major_faults = 0; // %F
	int64_t minor_faults = 0; // %R
	int64_t inputs = 0;       // %I
	int64_t outputs = 0;      // %O
	int64_t received = 0;     // %r
	int64_t sent = 0;         // %s
	int64_t signals = 0;      // %k
	int64_t voluntary = 0;    // %w
	int64_t involuntary = 0;  // %c
};

// zsh's default TIMEFMT, and bash's default and `-p` TIMEFORMAT.
inline constexpr std::string_view kZshTimeFormat = "%J  %U user %S system %P cpu %*E total";
inline constexpr std::string_view kBashTimeFormat = "\nreal\t%3lR\nuser\t%3lU\nsys\t%3lS";
inline constexpr std::string_view kBashPosixTimeFormat = "real %2R\nuser %2U\nsys %2S";

// One report line as zsh's printtime writes it for TIMEFMT `format`, `job`
// standing for %J. The newline is appended.
void format_zsh_time(std::string_view format, const time_report& r, std::string_view job,
                     tl::string& out);

// bash's print_formatted_time. False, with `out` holding bash's diagnostic
// instead, when the format has a character bash refuses: nothing of the report
// is printed then. The newline is appended.
bool format_bash_time(std::string_view format, const time_report& r, tl::string& out);

} // namespace lesh
