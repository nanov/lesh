#pragma once

// A `git status` THAT READS NO CONFIGURATION OF THE REPOSITORY'S (#517, #518).
//
// `git status` starts programs that the repository's own configuration names: a
// file system monitor, and the filters of changed files. Its files may be somebody
// else's while their owner is the user (an unpacked archive, a shared folder), so
// git's `safe.directory` does not help.
//
// So git gets ANOTHER COMMON DIRECTORY (`GIT_COMMON_DIR`), where it looks for the
// objects, the refs and `config`: a folder of lesh's own with links to the real
// ones, and with a `config` that lesh wrote. The index and HEAD are still the
// repository's. In that `config` is what a status needs (`copied` in the .cpp has
// the list) and nothing that can name a program. The user's own configuration is
// read by git as ever, so his filters run, git-lfs for one.
//
// NOTHING IS CHECKED, SO NOTHING CAN CHANGE BEHIND A CHECK. Whatever becomes of the
// repository's configuration between two prompts, or while git runs, git does not
// read it.
//
// WHAT THE COPY IS MADE FROM is `git config --list`, a run of its own. It is good
// while both of the repository's files (`config`, `config.worktree`) have the bytes
// they had. A file whose size, inode and times are the same, and that had been left
// alone for `k_settled` when it was read, is not read again. A configuration that
// includes other files, or lies where a look could wait, is asked for every time. An old
// copy could show an old setting; it can start nothing.
//
// The folders go with the shell, before an `exec` too; a shell that a signal ends at
// once, as SIGKILL does, leaves its own behind.
//
// Needs git 2.26.

#include "leshtl/small_string.h"
#include "ui/foreign_files.h"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <sys/types.h>

namespace lesh::lua {
struct run_spec;
}

namespace lesh::ui {

class local_paths;

// The directories of one repository, as absolute paths; the same one twice but for a
// linked worktree. And its configuration when it was looked at last.
struct git_place {
	tl::small_string git;
	tl::small_string common;
	tl::small_string settings;
	struct seen {
		file_stamp stamp;
		std::int64_t changed = 0;  // the inode's own time, which nobody can set back
		bool settled = false;
		friend bool operator==(const seen&, const seen&) noexcept = default;
	};
	seen files[2];
	tl::small_string link;  // the `.git` that is a file, and what it was
	file_stamp link_stamp;
	bool compared = false;  // `settings` is all there is to compare
};

class git_stand_ins {
public:
	// Longer than the clock of any filesystem takes to move on.
	static constexpr std::chrono::seconds k_settled{2};
	// `paths` says what may be looked at. The folders are made in what `temporary`
	// answers, when the first is.
	using temporary_fn = tl::small_string (*)(const void* userdata);
	explicit git_stand_ins(local_paths& paths, temporary_fn temporary = nullptr,
	                       const void* userdata = nullptr) noexcept
		: _paths(&paths), _temporary(temporary), _userdata(userdata) {}
	~git_stand_ins() { clear(); }
	git_stand_ins(const git_stand_ins&) = delete;
	git_stand_ins& operator=(const git_stand_ins&) = delete;

	// The repository whose `.git` is in `top`. False when there is none to look at.
	[[nodiscard]] bool locate(std::string_view top, git_place& place);
	// Looks at the configuration of `place`. The folder to use, or empty: then the
	// configuration is to be asked for (`question`), and `make` takes the answer.
	[[nodiscard]] std::string_view find(git_place& place);
	static void question(lua::run_spec& run);
	// Empty when it cannot be made.
	[[nodiscard]] std::string_view make(const git_place& place, std::string_view answer);
	// Has git use the folder.
	static void use(std::string_view directory, lua::run_spec& run);
	// Git did not like it: somebody may have cleaned up.
	void forget(std::string_view directory) noexcept;
	// All of them. The next question makes another.
	void clear() noexcept;

private:
	struct entry {
		tl::small_string git;
		tl::small_string common;
		tl::small_string settings;
		bool compared = false;
		tl::small_string directory;  // empty: free
	};
	bool look(git_place& place);
	void remove(entry& one) noexcept;

	local_paths* _paths;
	temporary_fn _temporary;
	const void* _userdata;
	std::array<entry, 4> _entries;
	std::size_t _next = 0;
	std::uint32_t _made = 0;
	::pid_t _owner = -1;  // a child of a fork removes nothing
};

} // namespace lesh::ui
