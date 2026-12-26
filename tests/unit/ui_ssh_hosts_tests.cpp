// The hosts of ssh's configuration with what it includes (#407). Every file is in a
// scratch HOME: the user's own ~/.ssh is never looked at.

#include "project_fixture.h"

#include <chrono>

namespace {

using namespace lesh::ui;
using lesh::testing::strings;

class UiSshHosts : public ::testing::Test, public lesh::testing::project_fixture {
public:
	std::string home = scratch.file("home");
	void config(std::string_view text) const { put(home + "/.ssh/config", text); }
};

} // namespace

TEST_F(UiSshHosts, SayWhereTheyLead) {
	config("# mine\nHost web www # the site\n\tHostName 10.0.0.5\r\n\tUser deploy\n\tUser other\n"
	       "host = \"db\"\n user root\nHost *.example.org !not\n  HostName x\nHost plain\n"
	       "Host tail\n  HostName %h.example.org\nHost bad\x1b[2J -oProxyCommand=x\nHOSTNAME nowhere\n");
	EXPECT_EQ(told("ssh "), (strings{"db: root@db", "plain: host", "tail: host", "web: deploy@10.0.0.5",
	                                 "www: deploy@10.0.0.5"}));
	EXPECT_EQ(told("ssh me@we"), (strings{"me@web: deploy@10.0.0.5"}));
	EXPECT_EQ(told("scp w"), (strings{"web:: deploy@10.0.0.5", "www:: deploy@10.0.0.5"}));
	EXPECT_EQ(offered("ssh -J pl"), (strings{"plain"}));
}

TEST_F(UiSshHosts, IncludedFilesAreRead) {
	put(home + "/.ssh/conf.d/one", "Host one\n  Include deeper\n  User u\n");
	put(home + "/.ssh/conf.d/two", "Host two\n");
	put(home + "/.ssh/conf.d/.hidden", "Host hidden\n");
	put(home + "/.ssh/deeper", "Host deeper\n Include config\n Include deeper\n");
	put(home + "/tools/a/ssh", "Host tool-a\n");
	put(home + "/tools/b/ssh", "Host tool-b\n");
	put(home + "/my config", "Host spaced\n");
	put(scratch.file("etc/more"), "Host absolute\n");
	config("Include conf.d/* ~/tools/*/ssh \"~/my config\"\nInclude " + scratch.file("etc/more")
	       + " $HOME/no missing ~nobody/x\nHost last\n");
	EXPECT_EQ(offered("ssh "), (strings{"absolute", "deeper", "last", "one", "spaced", "tool-a", "tool-b", "two"}));
	EXPECT_EQ(told("ssh on"), (strings{"one: u@one"}));
	// A file more in the directory, and another text in one of the files.
	put(home + "/.ssh/conf.d/three", "Host three\n");
	put(home + "/.ssh/deeper", "Host changed-name\n");
	EXPECT_EQ(offered("ssh "), (strings{"absolute", "changed-name", "last", "one", "spaced", "three", "tool-a",
	                                    "tool-b", "two"}));
}

TEST_F(UiSshHosts, AKeyIsNeverOpened) {
	// Were one opened its time of access would move, and its `Host` line be offered.
	const std::string text = "-----BEGIN OPENSSH PRIVATE KEY-----\nHost leaked\n";
	const strings keys{"id_ed25519", "id_work", "server.pem", "deploy.key", "github_rsa", "odd", "odd.pub"};
	for (const std::string& one : keys)
		put(home + "/.ssh/" + one, text);
	put(home + "/.ssh/hosts", "Host fine\n");
	config("Host mine\nInclude ~/.ssh/*\n");
	const auto accessed = [&](const std::string& name) {
		struct ::stat info {};
		EXPECT_EQ(::stat((home + "/.ssh/" + name).c_str(), &info), 0);
#ifdef __APPLE__
		return info.st_atimespec.tv_nsec + info.st_atimespec.tv_sec * 1000000000L;
#else
		return info.st_atim.tv_nsec + info.st_atim.tv_sec * 1000000000L;
#endif
	};
	std::vector<long> before;
	for (const std::string& one : keys)
		before.push_back(accessed(one));
	EXPECT_EQ(offered("ssh "), (strings{"fine", "mine"}));
	for (std::size_t i = 0; i < keys.size(); ++i)
		EXPECT_EQ(accessed(keys[i]), before[i]) << keys[i];
}

TEST_F(UiSshHosts, AnotherConfiguration) {
	config("Host mine\n");
	put("theirs", "Host theirs\n");
	put(home + "/.ssh/known_hosts", "seen ssh-rsa A\n[ported]:22,10.1.1.1 ssh-rsa A\n|1|x= ssh-rsa A\n[broken\n");
	EXPECT_EQ(offered("ssh -F theirs "), (strings{"10.1.1.1", "ported", "seen", "theirs"}));
	EXPECT_EQ(offered("ssh -Ftheirs t"), (strings{"theirs"}));
	EXPECT_EQ(offered("ssh -F none "), (strings{"10.1.1.1", "ported", "seen"}));
	EXPECT_EQ(offered("ssh "), (strings{"10.1.1.1", "mine", "ported", "seen"}));
}

TEST_F(UiSshHosts, NothingHoldsATabUp) {
	fifo("../home/.ssh/conf.d/pipe");
	put(home + "/.ssh/conf.d/large", std::string(std::size_t{2} << 20, '#') + "\nHost large\n");
	for (int i = 0; i < 300; ++i)
		put(home + "/.ssh/many/f" + std::to_string(i), "Host h" + std::to_string(i) + "\nInclude many/*\n");
	config("Host first\nInclude conf.d/*\nInclude many/*\n");
	const strings hosts = offered("ssh ");
	EXPECT_LE(hosts.size(), 64u) << "so many files and no more";
	EXPECT_GE(hosts.size(), 40u);
	EXPECT_EQ(hosts.front(), "first");
}
