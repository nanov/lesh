// #409's signals below the wire: the bytes of OSC 7501 (Rex's program
// status), OSC 7577 (program resume, with its SHA-256 mac), OSC 9;4
// (progress) and the three notification forms, and which host takes which.
// The wire itself is ui_pty_tests.cpp's. Expected macs and base64 were made
// with Python's hashlib and base64, not with the code under test.

#include "ui/terminal_signals.h"

#include <gtest/gtest.h>

#include <string>
#include <string_view>

namespace signals = lesh::ui::terminal_signals;
using lesh::terminal_host;
using lesh::tl::small_string;

namespace {

std::string str(const small_string& s) { return std::string{s.data(), s.size()}; }

std::string sha(std::string_view a, std::string_view b = {}, std::string_view c = {}) {
	char hex[64];
	signals::sha256_hex(a, b, c, hex);
	return std::string{hex, sizeof hex};
}

constexpr std::string_view kToken = "abcdefghijklmnopqrstuv";

} // namespace

TEST(TerminalSignals, Sha256MatchesFips180Vectors) {
	EXPECT_EQ(sha(""), "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
	EXPECT_EQ(sha("abc"), "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
	// Two blocks, and split across the three parts.
	EXPECT_EQ(sha("abcdbcdecdefdefgefghfghighij", "hijkijkljklmklmnlmnomnop", "nopq"),
	          "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
}

TEST(TerminalSignals, ProgramStatusIsRexsKeyValueFormWithABase64Message) {
	small_string out;
	signals::append_program_status(out, signals::program_state::idle);
	EXPECT_EQ(str(out), "\x1b]7501;state=idle:id=lesh:app=lesh\x1b\\");
	out.clear();
	signals::append_program_status(out, signals::program_state::working, "echo hi");
	EXPECT_EQ(str(out), "\x1b]7501;state=working:id=lesh:app=lesh:msg=ZWNobyBoaQ==\x1b\\");
	out.clear();
	signals::append_program_status(out, signals::program_state::error, "make test (exit 2)");
	EXPECT_EQ(str(out), "\x1b]7501;state=error:id=lesh:app=lesh:msg=bWFrZSB0ZXN0IChleGl0IDIp\x1b\\");
	out.clear();
	signals::append_program_status_clear(out);
	EXPECT_EQ(str(out), "\x1b]7501;state=clear:id=lesh\x1b\\");
}

TEST(TerminalSignals, AMessageIsOneCleanLineOfAtMost2048Bytes) {
	small_string out;
	// A newline and a tab are spaces; ESC, BEL, a C1 and a stray byte go.
	signals::append_line(out, "a\nb\tc\x1b\a\xc2\x9c \xff\xc3\xa9", 100);
	EXPECT_EQ(str(out), "a b c \xc3\xa9");
	// Never cut inside a sequence.
	out.clear();
	signals::append_line(out, "ab\xc3\xa9", 3);
	EXPECT_EQ(str(out), "ab");
	out.clear();
	signals::append_program_status(out, signals::program_state::working, std::string(5000, 'x'));
	const std::string wire = str(out);
	const std::size_t at = wire.find("msg=") + 4;
	EXPECT_EQ(wire.size() - at - 2, (signals::kStatusMessageBytes + 2) / 3 * 4);
	// A message with nothing left is no `msg` at all.
	out.clear();
	signals::append_program_status(out, signals::program_state::working, "\x1b\x07");
	EXPECT_EQ(str(out), "\x1b]7501;state=working:id=lesh:app=lesh\x1b\\");
}

TEST(TerminalSignals, ResumeTokenShape) {
	EXPECT_TRUE(signals::resume_token_valid(kToken));
	EXPECT_TRUE(signals::resume_token_valid(std::string(64, '_')));
	EXPECT_FALSE(signals::resume_token_valid(std::string(21, 'a')));
	EXPECT_FALSE(signals::resume_token_valid(std::string(65, 'a')));
	EXPECT_FALSE(signals::resume_token_valid("abcdefghijklmnopqrstu="));
	EXPECT_FALSE(signals::resume_token_valid(""));
}

TEST(TerminalSignals, ProgramResumeIsSignedWithTheTokenAndNeverCarriesIt) {
	small_string out;
	signals::append_program_resume(out, 42, 1795543200, "/usr/local/bin/lesh", "/home/user", kToken);
	EXPECT_EQ(str(out),
	          "\x1b]7577;pid=42:time=1795543200:argv=L3Vzci9sb2NhbC9iaW4vbGVzaA==:cwd=L2hvbWUvdXNlcg=="
	          ":mac=a8b9129726924fe74ff264aa84b6345e9acead1e12fbaf3d441afa7a04bc5dbb\x1b\\");
	EXPECT_EQ(str(out).find(kToken), std::string::npos);
	out.clear();
	signals::append_program_resume_clear(out, 42, 1795543200, kToken);
	EXPECT_EQ(str(out),
	          "\x1b]7577;pid=42:time=1795543200:clear=1"
	          ":mac=3a9b4d4557ad267668d81c1afb8e77d3f2399e2faef50abe75cac5e4910ace20\x1b\\");
	// A relative program is no report; a relative cwd is left out.
	out.clear();
	signals::append_program_resume(out, 42, 1, "lesh", "/home", kToken);
	EXPECT_TRUE(out.empty());
	signals::append_program_resume(out, 42, 1, "/bin/lesh", "home", kToken);
	EXPECT_EQ(str(out).find(":cwd="), std::string::npos);
}

TEST(TerminalSignals, ProgressIsConEmusNineFour) {
	small_string out;
	signals::append_progress(out, signals::progress_state::busy);
	EXPECT_EQ(str(out), "\x1b]9;4;3\x1b\\");
	out.clear();
	signals::append_progress(out, signals::progress_state::remove);
	EXPECT_EQ(str(out), "\x1b]9;4;0\x1b\\");
	out.clear();
	signals::append_progress(out, signals::progress_state::value, 42);
	EXPECT_EQ(str(out), "\x1b]9;4;1;42\x1b\\");
	out.clear();
	signals::append_progress(out, signals::progress_state::error);
	EXPECT_EQ(str(out), "\x1b]9;4;2\x1b\\");
	out.clear();
	signals::append_progress(out, signals::progress_state::paused, 140);
	EXPECT_EQ(str(out), "\x1b]9;4;4;100\x1b\\");
}

TEST(TerminalSignals, ProgressOnlyWhereNineFourIsKnown) {
	EXPECT_TRUE(signals::host_takes_progress(terminal_host::ghostty));
	EXPECT_TRUE(signals::host_takes_progress(terminal_host::rex));
	EXPECT_FALSE(signals::host_takes_progress(terminal_host::iterm));
	EXPECT_FALSE(signals::host_takes_progress(terminal_host::kitty));
	EXPECT_FALSE(signals::host_takes_progress(terminal_host::wezterm));
	EXPECT_FALSE(signals::host_takes_progress(terminal_host::other));
	EXPECT_FALSE(signals::host_takes_progress(terminal_host::unknown));
}

TEST(TerminalSignals, NotificationsTakeTheirHostsForm) {
	EXPECT_EQ(signals::notification_form(terminal_host::kitty), signals::notify_form::osc99);
	EXPECT_EQ(signals::notification_form(terminal_host::ghostty), signals::notify_form::osc777);
	EXPECT_EQ(signals::notification_form(terminal_host::rex), signals::notify_form::osc777);
	EXPECT_EQ(signals::notification_form(terminal_host::wezterm), signals::notify_form::osc777);
	EXPECT_EQ(signals::notification_form(terminal_host::iterm), signals::notify_form::osc9);
	EXPECT_EQ(signals::notification_form(terminal_host::other), signals::notify_form::none);
	EXPECT_EQ(signals::notification_form(terminal_host::unknown), signals::notify_form::none);

	small_string out;
	signals::append_notification(out, signals::notify_form::osc777, "make; done", "status\n0");
	EXPECT_EQ(str(out), "\x1b]777;notify;make, done;status 0\x1b\\");
	out.clear();
	signals::append_notification(out, signals::notify_form::osc9, "make", "done");
	EXPECT_EQ(str(out), "\x1b]9;make: done\x1b\\");
	out.clear();
	signals::append_notification(out, signals::notify_form::osc99, "make", "");
	EXPECT_EQ(str(out), "\x1b]99;;make\x1b\\");
	out.clear();
	signals::append_notification(out, signals::notify_form::osc99, "make", "done");
	EXPECT_EQ(str(out), "\x1b]99;i=1:d=0;make\x1b\\\x1b]99;i=1:p=body;done\x1b\\");
	out.clear();
	signals::append_notification(out, signals::notify_form::none, "make", "done");
	EXPECT_TRUE(out.empty());
	// Nothing in the text ends the sequence early.
	signals::append_notification(out, signals::notify_form::osc9, "a\x1b\\b", "c\a");
	EXPECT_EQ(str(out), "\x1b]9;a\\b: c\x1b\\");
}
