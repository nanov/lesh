// `time`'s report formats: zsh's TIMEFMT (jobs.c printtime) and bash's
// TIMEFORMAT (print_formatted_time), on fixed measurements.

#include "runtime/job_report.h"

#include <gtest/gtest.h>

#include <string>

using lesh::format_bash_time;
using lesh::format_zsh_time;
using lesh::time_report;

namespace {

time_report sample() {
	time_report r;
	r.elapsed = 65.4321;
	r.user = 1.25;
	r.system = 0.5;
	r.max_rss_kb = 1088;
	r.voluntary = 7;
	return r;
}

std::string zsh(std::string_view format, const time_report& r = sample()) {
	lesh::tl::string out;
	format_zsh_time(format, r, "sleep 1", out);
	return std::string{out.view()};
}

std::string bash(std::string_view format, const time_report& r = sample()) {
	lesh::tl::string out;
	EXPECT_TRUE(format_bash_time(format, r, out)) << format;
	return std::string{out.view()};
}

} // namespace

TEST(JobReport, ZshDefaultFormat) {
	EXPECT_EQ(zsh(lesh::kZshTimeFormat),
	          "sleep 1  1.25s user 0.50s system 2% cpu 1:05.432 total\n");
}

TEST(JobReport, ZshUnitsAndUnknownSequences) {
	EXPECT_EQ(zsh("%E %mE %uU %*S"), "65.43s 65432ms 1250000us 0.500\n");
	// Unknown letters, and %m %u %* before anything but E U S, print as written.
	EXPECT_EQ(zsh("%* %m%mm %u%uu %Z %%"), "%* %m%mm %u%uu %Z %\n");
	EXPECT_EQ(zsh("%M %w %J"), "1088 7 sleep 1\n");
	time_report hours = sample();
	hours.elapsed = 3725.5;
	EXPECT_EQ(zsh("%*E", hours), "1:02:05.500\n");
}

TEST(JobReport, BashDefaultAndPosixFormats) {
	EXPECT_EQ(bash(lesh::kBashTimeFormat), "\nreal\t1m5.432s\nuser\t0m1.250s\nsys\t0m0.500s\n");
	EXPECT_EQ(bash(lesh::kBashPosixTimeFormat), "real 65.43\nuser 1.25\nsys 0.50\n");
}

TEST(JobReport, BashPrecisionPercentAndErrors) {
	EXPECT_EQ(bash("%0R|%1U|%9S|%P|%%|%"), "65|1.2|0.500|2.67|%|%\n");
	lesh::tl::string out;
	EXPECT_FALSE(format_bash_time("%3x", sample(), out));
	EXPECT_EQ(out.view(), "TIMEFORMAT: `x': invalid format character");
}
