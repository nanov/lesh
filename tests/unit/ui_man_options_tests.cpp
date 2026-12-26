// Options read from the manual page of a command nobody knows (#407). No program
// runs, neither the command nor `man`.

#include "project_fixture.h"

#include "ui/man_options.h"

#include <sstream>

namespace {

using namespace lesh::ui;
using lesh::testing::strings;

// `-o --output <file>F | What it does`: the names, the value, `?` for one that may
// be left out, F, D or the words it takes, and the sentence.
strings page(std::string_view source) {
	const auto made = read_man_page("tool", source);
	strings out;
	for (lesh::spec::index o = 0; o < made->option_count(); ++o) {
		const lesh::spec::option& one = made->option_at(o);
		std::ostringstream line;
		for (const lesh::spec::text& name : made->names(one))
			line << made->view(name) << ' ';
		if (one.takes_value()) {
			const lesh::spec::value& v = made->value_at(one.value);
			line << ((one.flags & lesh::spec::option_value_optional) != 0 ? "?" : "") << '<'
				 << made->view(v.placeholder) << '>' << (v.from == lesh::spec::file ? "F" : "")
				 << (v.from == lesh::spec::directory ? "D" : "");
			for (const lesh::spec::choice& c : made->choices(v))
				line << '/' << made->view(c.label);
			line << ' ';
		}
		line << "| " << made->view(one.description);
		out.push_back(line.str());
	}
	return out;
}

class UiCompleteMan : public ::testing::Test, public lesh::testing::project_fixture {
public:
	std::string prefix = scratch.file("prefix");
	int asked = 0;

	UiCompleteMan() { shell.values["PATH"] = prefix + "/bin"; }
	void program(const std::string& name) {
		put(prefix + "/bin/" + name, "#!/bin/sh\necho ran >> " + root + "/ran\n");
		std::filesystem::permissions(prefix + "/bin/" + name, std::filesystem::perms::owner_all);
	}
	void manual(const std::string& name, std::string_view text) {
		put(prefix + "/share/man/man1/" + name + ".1", text);
	}
	// As the prompt does: the question, the idle work it owes, and again.
	strings settled(std::string_view line) {
		const completion_result first = ask(line, source_patience::may_wait);
		if (first.waiting) {
			++asked;
			while (providers.read_step()) {
			}
		}
		strings out;
		for (const candidate& one : ask(line, source_patience::waited).candidates)
			out.emplace_back(one.text);
		return out;
	}
	[[nodiscard]] bool ran() const { return std::filesystem::exists(root + "/ran"); }
};

constexpr std::string_view kPage = ".TH TOOL 1\n.SH OPTIONS\n"
								   ".TP\n\\fB\\-a\\fR, \\fB\\-\\-all\\fR\nTake all of them. And more.\n"
								   ".TP\n\\fB\\-o\\fR \\fIfile\\fR\nWrite there\n";

} // namespace

// ---------------------------------------------------------------------------
// The page
// ---------------------------------------------------------------------------

TEST(UiManPage, AsTheBsdsWriteIt) {
	EXPECT_EQ(page(".Dt TOOL 1\n.Sh SYNOPSIS\n.Nm\n.Op Fl q\n.Sh DESCRIPTION\n.Bl -tag -width x\n"
	               ".It Fl c , Fl Fl check , Fl C , Fl Fl check=silent|quiet\nCheck that it is\nsorted.\n"
	               "If not, it fails.\n"
	               ".It Fl o Ar output , Fl Fl output Ns = Ns Ar output\nPrint to the\n.Ar output\nfile.\n"
	               ".It Fl g , Fl Fl general , Fl Fl sort Ns = Ns Cm general\nBy value.\n"
	               ".It Fl T Ar dir\nWhere.\n"
	               ".It Fl -long\n.Nm\nis long.\n"
	               ".It Fl b Xo\n.Ar bind_address :\n.Ar port\n.Xc\nBinds.\n"
	               ".It Ev HOME\nNot one.\n.El\n"),
	          (strings{"-c --check -C ?<silent|quiet>/silent/quiet | Check that it is sorted",
	                   "-o --output <output> | Print to the output file", "-g --general | By value",
	                   "-T <dir>D | Where", "--long | tool is long", "-b <bind_address> | Binds"}));
}

TEST(UiManPage, WithTheManMacros) {
	EXPECT_EQ(page(".SH OPTIONS\n"
	               ".TP 4\n.B \\-a\nFirst.  Second.\n"
	               ".TP\n.BI \\-n \" num\"\n.PD 0\n.TP\n.BI \\-\\-lines= num\n.PD\nHow many, e.g. five.\n"
	               ".TP\n.B \\-x\n.TQ\n.B \\-\\-exclude \\fIglob\\fR\nLeave out.\n"
	               ".IP \"\\fB\\-\\-color\\fR[=\\fIwhen\\fR]\" 4\n.IX Item \"--color\"\nIn \\fIcolour\\fR.\n"
	               ".IP \\(bu 2\nA point, not an option.\n"
	               ".TP\n\\fB\\-\\-[no\\-]pager\\fP\nPage it.\n"
	               ".TP\n\\fB\\-\\-when\\fP=\\fI{always,never}\\fP\nThen.\n"
	               ".TP\nPLAIN\nNot one.\n"
	               ".SH EXAMPLES\n.TP\n\\fB\\-z\\fP\nAn example.\n"),
	          (strings{"-a | First", "-n <num> | How many, e.g. five", "--lines <num> | How many, e.g. five",
	                   "-x --exclude <glob> | Leave out", "--color ?<when> | In colour",
	                   "--pager --no-pager | Page it", "--when <always,never>/always/never | Then"}));
}

TEST(UiManPage, AsTheGeneratorsWriteIt) {
	EXPECT_EQ(page(".SH OPTIONS\n"
	               // go-md2man, docbook, pandoc
	               ".PP\n\\fB-a\\fP, \\fB--assignee\\fP \\fB<login>\\fR\n    Assign people. More.\n"
	               "\n\\fB--web\\fP\n\tOpen it\n"
	               ".PP\n\\fB\\-\\-depth\\fR \\fI<n>\\fR\n.RS 4\nHow deep.\n.RE\n"
	               // prose that begins with one
	               ".PP\n\\fB--head\\fR supports more than this. It does.\n"
	               ".nf\n\\-q in an example\n.fi\n"),
	          (strings{"-a --assignee <login> | Assign people", "--web | Open it", "--depth <n> | How deep"}));
}

TEST(UiManPage, OneThatMeansHarm) {
	EXPECT_EQ(page(".TP\n\\fB\\-a\x1b[2J\\fR\nSay \x1b]0;x\x07it.\n.TP\n\\-\\-\\-\nx\n.TP\n\\-;rm\nx\n"),
	          (strings{"-a ?<2J> | Say ]0;xit"}));
	for (const std::string& text :
	     {std::string{}, std::string{"."}, std::string{"\\"}, std::string{".TP"}, std::string{".TP\n"},
	      std::string{".It Fl"}, std::string{".It Fl a Xo"}, std::string{".de x\n"}, std::string{".IP \"\\-a"},
	      std::string{".TP\n\\-a\\f"}, std::string{".TP\n\\-a\\f["}, std::string{".TP\n\\-a\\("},
	      std::string{".TP\n\\-a\\h'"}, std::string{".TP\n\\-a[="}, std::string{".TP\n\\-a <"},
	      std::string{".It Op Op Op"}, std::string{"\0\0", 2}})
		(void)page(text);
	std::string many;
	for (int i = 0; i < 5000; ++i)
		many += ".TP\n\\-\\-o" + std::to_string(i) + "\nx\n";
	EXPECT_LE(page(many).size(), 2001u);
	EXPECT_TRUE(page(".TP\n\\-" + std::string(100'000, 'a') + "\nx\n").empty());
}

// ---------------------------------------------------------------------------
// Which page, and when
// ---------------------------------------------------------------------------

TEST_F(UiCompleteMan, AfterAMomentAndWithoutRunningAnything) {
	program("tool");
	manual("tool", kPage);
	put("-file", "");
	EXPECT_EQ(offered("tool -"), (strings{"-file"})) << "a pause does not wait";
	EXPECT_GT(owed, 0);
	EXPECT_EQ(settled("tool -"), (strings{"--all", "-a", "-o"}));
	EXPECT_EQ(asked, 1);
	EXPECT_GT(ready, 0);
	EXPECT_EQ(told("tool -"), (strings{"--all: Take all of them", "-a: Take all of them", "-o: Write there"}));
	EXPECT_EQ(ask("tool -").source, provider_source::man);
	// One that is on the line is not offered again; one with a value may be.
	EXPECT_EQ(settled("tool -a -o x -"), (strings{"-o"}));
	EXPECT_EQ(settled("sudo tool --a"), (strings{"--all"}));
	EXPECT_EQ(offered(prefix + "/bin/tool --a"), strings{}) << "not known yet under that name";
	EXPECT_EQ(settled(prefix + "/bin/tool --a"), (strings{"--all"}));
	// Files are files, with a page and without one.
	put("album", "");
	EXPECT_EQ(offered("tool al"), (strings{"album"}));
	EXPECT_EQ(offered("tool -- -"), (strings{"-file"}));
	EXPECT_FALSE(ran());
	// Kept for the next session, under the page's own name.
	EXPECT_TRUE(std::filesystem::exists(scratch.file("home") + "/.cache/lesh/specs/tool.man"));
}

TEST_F(UiCompleteMan, ASubcommandsPageIsItsOwn) {
	program("tool");
	manual("tool", kPage);
	manual("tool-build", ".TP\n\\-\\-release\nFast.\n");
	EXPECT_EQ(settled("tool build --"), (strings{"--release"}));
	EXPECT_EQ(settled("tool other --"), (strings{"--all"})) << "it has none";
	EXPECT_EQ(settled("tool ../x --"), (strings{"--all"}));
	EXPECT_FALSE(ran());
}

TEST_F(UiCompleteMan, NothingWhereThereIsNoPageToRead) {
	program("bare");
	EXPECT_EQ(settled("bare -"), strings{});
	EXPECT_FALSE(ask("bare -", source_patience::may_wait).waiting) << "asked once";
	// It may come with an installation, which is a command.
	manual("bare", kPage);
	providers.command_boundary();
	EXPECT_EQ(settled("bare --"), (strings{"--all"}));
	EXPECT_EQ(settled("missing -"), strings{});
	program("packed");
	manual("packed", "\x1f\x8b\x08 not text");
	EXPECT_EQ(settled("packed -"), strings{});
	// The page of another name, and none outside of the manual.
	program("second");
	manual("second", ".so man1/tool.1\n");
	manual("tool", kPage);
	EXPECT_EQ(settled("second --"), (strings{"--all"}));
	program("sly");
	put(prefix + "/share/secret", kPage);
	manual("sly", ".so ../secret\n");
	EXPECT_EQ(settled("sly --"), strings{});
	program("pipe");
	std::filesystem::create_directories(prefix + "/share/man/man1");
	ASSERT_EQ(::mkfifo((prefix + "/share/man/man1/pipe.1").c_str(), 0600), 0);
	EXPECT_EQ(settled("pipe -"), strings{});
	EXPECT_FALSE(ran());
}
