#pragma once

// WHICH PATHS MAY BE LOOKED UP WITHOUT WAITING (#462, #474).
//
// "Is this a command" is a question for a disk, and the prompt has one thread.
// The system's own disk answers in microseconds. A network mount whose server is
// gone answers after minutes, or never, and nothing wakes the thread that asked.
// This tells them apart without touching the second: the kernel's mount table is
// in memory, and a path is walked a component at a time, symbolic links included,
// stopping at the first one a refused filesystem is mounted on.
//
// REFUSED: network filesystems, FUSE, automounter triggers, and on macOS a disk
// under /Volumes that is not the system's, which may be asleep.
//
// A MOUNT THAT COMES OR GOES is seen by the first look a second after the table
// was last read: a clock on every look, and a few microseconds once a second. The
// process reads one table, whoever looks.

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <sys/types.h>

#include "leshtl/clock.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"

namespace lesh::ui {

class local_paths {
public:
	using clock = tl::steady_clock;
	static constexpr std::chrono::seconds k_fresh{1};

	struct mount {
		tl::small_string point;
		// Another machine has the files, or a program does; not a disk that sleeps.
		bool network = true;
		// `st_dev` of its files; zero when that is not known.
		dev_t device = 0;
	};
	enum class answer : std::uint8_t {
		refused,  // only `on` could say
		nothing,  // `stat` finds nothing, or an error, without waiting
		file,     // a regular file
		other,    // anything else that is there
	};
	struct found {
		answer what = answer::refused;
		// The mount, until the next call. Null when the path is too long, or
		// relative to nobody knows where.
		const mount* on = nullptr;
	};

	// Looks `path` up as far as that cannot wait. A relative path is under
	// `directory`; without an absolute one it is refused. Looks up the path's own
	// components (`lstat`, `readlink`) and nothing else.
	[[nodiscard]] found look(std::string_view path, std::string_view directory);
	[[nodiscard]] bool reaches(std::string_view path, std::string_view directory) {
		return look(path, directory).what != answer::refused;
	}

	// WITHOUT ONE LOOK AT A DISK (#477): the mount `path` is spelled under, or null.
	// Null is not "local", for a link may lead anywhere: it is for a file that was
	// always asked directly, where a `look` would cost a user of local disks more. So
	// it is answered from the last table anybody read, however old.
	[[nodiscard]] const mount* spelled_on(std::string_view path);
	// The mount whose files have this `st_dev`, or null.
	[[nodiscard]] const mount* with_device(dev_t device);
	// Something learnt otherwise: `directory` is on another machine, however it is
	// spelled. `spelled_on` knows it from here on.
	void note_network(std::string_view directory);

	// The next look takes the table anew.
	void expire() noexcept { _read = false; }
	// And the kernel is asked for it: a command ran.
	void command_boundary() noexcept;

	// Whatever is mounted on `point`, a path with no symbolic link in it, is not
	// to be asked, whatever the table says: how a test has a dead server.
	void refuse(std::string_view point, bool network = true);
	using clock_fn = clock::time_point (*)();
	void set_clock(clock_fn now) noexcept { _now = now; }

private:
	void settle();
	// Takes the mount table as it is now. Waits for no filesystem.
	void refresh();
	void take_last();
	[[nodiscard]] const mount* refused(std::string_view path) const noexcept;

	tl::vector<mount> _refused;  // `refuse`'s first
	std::size_t _kept = 0;       // how many those are
	tl::vector<mount> _noted;    // `note_network`'s
	// Directories the walk went through since the table was read, by the hash of
	// their path, so that a line's words and the links of one directory do not
	// each walk from the root.
	[[nodiscard]] bool walked_through(std::string_view directory) const noexcept;
	void remember(std::string_view directory) noexcept;
	static constexpr std::size_t k_walked = 256;
	std::uint64_t _walked[k_walked]{};
	bool _read = false;
	std::uint32_t _taken = 0;    // which of the process's tables
	clock::time_point _at{};
	clock_fn _now = &clock::now;
};

} // namespace lesh::ui
