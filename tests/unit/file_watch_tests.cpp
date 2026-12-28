#include "substrate/file_watch.h"

#include "temp_path.h"

#include <gtest/gtest.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>

#include <fcntl.h>
#include <poll.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

// THE FILE WATCH (#217), asserted through the only things a consumer sees: a
// descriptor that becomes readable, a drain that answers which kinds of thing
// happened, and a refusal that is an answer rather than a crash. Every case
// asks the KERNEL - nothing here is faked - so these run on whichever backend
// the platform has (kqueue on macOS, inotify on Linux) and say the same thing
// about both.

using lesh::file_watch;
using lesh::watch_content;
using lesh::watch_entries;
using lesh::watch_identity;

namespace {

// Readable within `ms`, the way every consumer's poll would see it.
[[nodiscard]] bool readable_within(int fd, int ms) {
	struct pollfd one {};
	one.fd = fd;
	one.events = POLLIN;
	return ::poll(&one, 1, ms) > 0 && (one.revents & POLLIN) != 0;
}

void write_to(const std::string& path, std::string_view text, int flags = O_APPEND) {
	const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | flags, 0644);
	ASSERT_GE(fd, 0) << path;
	ASSERT_EQ(::write(fd, text.data(), text.size()), static_cast<ssize_t>(text.size()));
	::close(fd);
}

class FileWatch : public ::testing::Test {
protected:
	lesh::testing::temp_path scratch;
	file_watch watch;

	[[nodiscard]] std::string at(std::string_view name) const { return scratch.file(name); }
};

} // namespace

TEST_F(FileWatch, AnAppendMakesTheDescriptorReadableAndDrainsAsContent) {
	const std::string log = at("log");
	write_to(log, "a\n");
	const int fd = ::open(log.c_str(), O_RDONLY);
	ASSERT_GE(fd, 0);
	ASSERT_TRUE(watch.open()) << std::strerror(watch.error());
	ASSERT_TRUE(watch.add_file(fd, log.c_str())) << std::strerror(watch.error());

	EXPECT_FALSE(readable_within(watch.fd(), 0)) << "nothing has happened yet";
	EXPECT_EQ(watch.drain(), 0u);

	write_to(log, "b\n");
	ASSERT_TRUE(readable_within(watch.fd(), 2000)) << "the append was not heard";
	EXPECT_NE(watch.drain() & watch_content, 0u);
	// EDGE-TRIGGERED: drained is quiet, or every poll it is in would spin.
	EXPECT_FALSE(readable_within(watch.fd(), 0)) << "a drained watch is still readable";
	::close(fd);
}

TEST_F(FileWatch, ManyAppendsAreOneDrain) {
	const std::string log = at("log");
	write_to(log, "");
	const int fd = ::open(log.c_str(), O_RDONLY);
	ASSERT_TRUE(watch.open());
	ASSERT_TRUE(watch.add_file(fd, log.c_str()));
	for (int i = 0; i < 50; ++i)
		write_to(log, "x\n");
	ASSERT_TRUE(readable_within(watch.fd(), 2000));
	EXPECT_NE(watch.drain(), 0u);
	EXPECT_EQ(watch.drain(), 0u) << "the drain left events behind";
	::close(fd);
}

TEST_F(FileWatch, AnUnlinkOrARenameOfAnOpenFileIsItsIdentity) {
	// HELD OPEN, which is the state a follower is always in: Linux's
	// IN_DELETE_SELF waits for the last reference, so the unlink must be heard
	// some other way (the link count, IN_ATTRIB) or `tail -F` misses it.
	for (const bool rename_it : {false, true}) {
		const std::string log = at("log");
		write_to(log, "a\n");
		const int fd = ::open(log.c_str(), O_RDONLY);
		ASSERT_TRUE(watch.open());
		ASSERT_TRUE(watch.add_file(fd, log.c_str()));
		if (rename_it)
			ASSERT_EQ(::rename(log.c_str(), at("log.1").c_str()), 0);
		else
			ASSERT_EQ(::unlink(log.c_str()), 0);
		ASSERT_TRUE(readable_within(watch.fd(), 2000)) << "rename=" << rename_it;
		EXPECT_NE(watch.drain() & watch_identity, 0u) << "rename=" << rename_it;
		::close(fd);
		(void)::unlink(at("log.1").c_str());
	}
}

TEST_F(FileWatch, ADirectoryHearsANameAppearAndAReplacementRenamedOverIt) {
	ASSERT_TRUE(watch.open());
	ASSERT_TRUE(watch.add_directory(scratch.dir().c_str())) << std::strerror(watch.error());

	write_to(at("new"), "n\n");
	ASSERT_TRUE(readable_within(watch.fd(), 2000)) << "a name appearing was not heard";
	EXPECT_NE(watch.drain() & watch_entries, 0u);

	// LOG ROTATION AND THE ATOMIC SAVE: a rename over the name. The old inode is
	// never touched, so only the directory can see this.
	write_to(at("tmp"), "t\n");
	(void)watch.drain();
	ASSERT_EQ(::rename(at("tmp").c_str(), at("new").c_str()), 0);
	ASSERT_TRUE(readable_within(watch.fd(), 2000)) << "the rename over was not heard";
	EXPECT_NE(watch.drain() & watch_entries, 0u);
}

TEST_F(FileWatch, AWriteToAFileInAWatchedDirectoryDoesNotWakeTheDirectory) {
	// #195's reason, kept: a sibling shell appending to its history log must not
	// wake every shell watching the directory once per command.
	write_to(at("log"), "a\n");
	ASSERT_TRUE(watch.open());
	ASSERT_TRUE(watch.add_directory(scratch.dir().c_str()));
	write_to(at("log"), "b\n");
	EXPECT_FALSE(readable_within(watch.fd(), 200)) << "a content write woke a directory watch";
	EXPECT_EQ(watch.drain(), 0u);
}

TEST_F(FileWatch, ASetOfEntriesIsOneDescriptor) {
	const std::string a = at("a"), b = at("b");
	write_to(a, "");
	write_to(b, "");
	const int fa = ::open(a.c_str(), O_RDONLY), fb = ::open(b.c_str(), O_RDONLY);
	ASSERT_TRUE(watch.open());
	ASSERT_TRUE(watch.add_file(fa, a.c_str()));
	ASSERT_TRUE(watch.add_file(fb, b.c_str()));
	ASSERT_TRUE(watch.add_directory(scratch.dir().c_str()));
	write_to(b, "x\n");
	ASSERT_TRUE(readable_within(watch.fd(), 2000)) << "the second file was not heard";
	EXPECT_NE(watch.drain() & watch_content, 0u);
	::close(fa);
	::close(fb);
}

TEST_F(FileWatch, RefusalsAreAnswersWithAReason) {
	// No instance yet.
	EXPECT_FALSE(watch.add_directory(scratch.dir().c_str()));
	EXPECT_EQ(watch.error(), EBADF);
	EXPECT_EQ(watch.fd(), -1);
	EXPECT_EQ(watch.drain(), 0u);

	ASSERT_TRUE(watch.open());
	EXPECT_EQ(watch.error(), 0);
	// A directory that is not there.
	EXPECT_FALSE(watch.add_directory(at("missing").c_str()));
	EXPECT_EQ(watch.error(), ENOENT);

	// A PIPE IS NOT A FILE ON DISK, and the two backends refuse it for their own
	// reasons with the same errno: kqueue has no vnode to register against, and
	// inotify has no name to watch (standard input's case - coreutils' rule).
	int ends[2] = {-1, -1};
	ASSERT_EQ(::pipe(ends), 0);
	EXPECT_FALSE(watch.add_file(ends[0], nullptr));
	EXPECT_EQ(watch.error(), EINVAL);
	::close(ends[0]);
	::close(ends[1]);

	// AND A REFUSAL LEAVES THE WATCH USABLE.
	ASSERT_TRUE(watch.add_directory(scratch.dir().c_str()));
	write_to(at("x"), "");
	EXPECT_TRUE(readable_within(watch.fd(), 2000));
}

// Every descriptor the watch holds sits at 10 or above, out of the way of the
// ones a script names: a redirection's save and restore over a low one cleared
// its close-on-exec flag, and the git prompt's watched directories reached a
// `more` the shell ran later (high_fd.h).
TEST_F(FileWatch, ItsDescriptorsStayAboveTheOnesAScriptNames) {
	const int probe = ::open("/dev/null", O_RDONLY);
	ASSERT_GE(probe, 0);
	::close(probe);
	ASSERT_LT(probe, 10) << "the test needs a free descriptor below 10";
	ASSERT_TRUE(watch.open());
	ASSERT_TRUE(watch.add_directory(scratch.dir().c_str()));
	EXPECT_GE(watch.fd(), 10);
	const int after = ::open("/dev/null", O_RDONLY);
	::close(after);
	EXPECT_EQ(after, probe) << "a held descriptor took a slot below 10";
}

TEST_F(FileWatch, TheDescriptorIsCloseOnExecAndCloseReleasesIt) {
	ASSERT_TRUE(watch.open());
	ASSERT_TRUE(watch.add_directory(scratch.dir().c_str()));
	const int fd = watch.fd();
	EXPECT_NE(::fcntl(fd, F_GETFD) & FD_CLOEXEC, 0) << "every command line forks";
	watch.close();
	EXPECT_EQ(watch.fd(), -1);
	EXPECT_EQ(::fcntl(fd, F_GETFD), -1) << "close did not close the kernel instance";
	watch.close();  // idempotent
}

TEST_F(FileWatch, AMovedWatchIsTheSameWatch) {
	ASSERT_TRUE(watch.open());
	ASSERT_TRUE(watch.add_directory(scratch.dir().c_str()));
	file_watch moved = std::move(watch);
	EXPECT_EQ(watch.fd(), -1);
	write_to(at("y"), "");
	ASSERT_TRUE(readable_within(moved.fd(), 2000));
	EXPECT_NE(moved.drain() & watch_entries, 0u);
}

TEST_F(FileWatch, AChangeIsInTheNextDrainWithoutAPoll) {
	// #247's cache drains at the read and never polls first: a change made before
	// the drain must already be in it - the kernel queues it inside the writer's
	// own syscall - and an unchanged watch must drain as nothing.
	ASSERT_TRUE(watch.open());
	ASSERT_TRUE(watch.add_directory(scratch.dir().c_str()));
	EXPECT_EQ(watch.drain(), 0u);
	for (int round = 0; round < 3; ++round) {
		const std::string name = at("n" + std::to_string(round));
		write_to(name, "x");
		EXPECT_NE(watch.drain() & watch_entries, 0u) << "round " << round;
		EXPECT_EQ(watch.drain(), 0u) << "round " << round;
		ASSERT_EQ(::rename(name.c_str(), (name + ".moved").c_str()), 0);
		EXPECT_NE(watch.drain() & watch_entries, 0u) << "round " << round;
	}
}

TEST_F(FileWatch, ADrainThatCannotReadReportsEverything) {
	// "Nothing changed" is a claim a broken descriptor cannot make (#247): a
	// consumer that trusts a drain to keep a cached answer would keep it forever.
	ASSERT_TRUE(watch.open());
	ASSERT_TRUE(watch.add_directory(scratch.dir().c_str()));
	// The instance closed behind the watch's back. Nothing is opened before the
	// drain, so the number stays unused and the drain's call fails with EBADF.
	::close(watch.fd());
	EXPECT_EQ(watch.drain(), lesh::watch_everything);
}

#ifdef FD_CLOFORK
// Each one that a spawn copies costs it 42,000 instructions (#518).
TEST_F(FileWatch, AChildGetsNoneOfTheWatchedDirectories) {
	ASSERT_TRUE(watch.open());
	ASSERT_TRUE(watch.add_directory(scratch.file("").c_str())) << std::strerror(watch.error());
	struct stat wanted{};
	ASSERT_EQ(::stat(scratch.file("").c_str(), &wanted), 0);
	const auto held = [&] {
		int count = 0;
		for (int fd = 3; fd < 1024; ++fd) {
			struct stat one{};
			count += ::fstat(fd, &one) == 0 && one.st_ino == wanted.st_ino && one.st_dev == wanted.st_dev;
		}
		return count;
	};
	watch.keep_from_children();
	EXPECT_EQ(held(), 1);
	const pid_t child = ::fork();
	if (child == 0)
		::_exit(held());
	ASSERT_GT(child, 0);
	int status = -1;
	ASSERT_EQ(::waitpid(child, &status, 0), child);
	EXPECT_EQ(status, 0);
}
#endif
