#pragma once

// WHAT A REPOSITORY HAS NAMES FOR (#407): branches, tags, remotes, the entries of
// the stash, and the aliases of git's configuration. For git's own completion, and
// for every spec that names one of these as a source.
//
// THE FILES ARE READ, GIT IS NOT RUN: HEAD, `refs/`, `packed-refs`, `config` and
// the reflogs, in the repository the directory is in. A `.git` that is a file leads
// to the real place, for a worktree and a submodule, and `commondir` to the
// repository a worktree shares its refs with.
//
// WHAT IS NOT ASKED FOR IS NOT READ: `git push ` opens the configuration and no
// ref. What was read is kept, each file under its size, times and inode, each
// directory of refs too; the next Tab looks at those again and reads what changed.
//
// A LARGE REPOSITORY IS READ ASIDE. A key reads up to `k_inline_bytes` of
// `packed-refs` and `k_inline_entries` of directories, which is all of nearly
// every repository. The rest is the session's idle work, a piece at a time, while
// the completion waits as it does for `git status` (#475): keys and Ctrl-C work,
// and when the wait is over the names there are so far are offered.
//
// THE ORDER is not the alphabet's for local branches: first the ones HEAD was on,
// the last one first, from its reflog. The current one is therefore on top, and
// says so. Then the rest, then the branches of the remotes, then the tags.
//
// NOT READ: a repository with reftables, where no file has the names.

#include "spec/command_spec.h"
#include "ui/completion_provider.h"
#include "ui/foreign_files.h"
#include "leshtl/clock.h"
#include "leshtl/heap.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <dirent.h>
#include <string_view>

namespace lesh::ui {

// A remote's URL WITHOUT WHAT SIGNS IN THERE: `https://me:token@host/x` would put
// the token on the screen, and `https://token@host/x` too.
void append_url(std::string_view url, tl::small_string& into);

class git_refs {
public:
	using clock = tl::steady_clock;
	static constexpr std::size_t k_inline_bytes = std::size_t{1} << 20;
	static constexpr std::size_t k_inline_entries = 4096;
	// One idle step.
	static constexpr std::size_t k_step_bytes = std::size_t{1} << 19;
	static constexpr std::size_t k_step_entries = 1024;
	// What is read at all.
	static constexpr std::size_t k_most_bytes = std::size_t{128} << 20;
	static constexpr std::size_t k_most_names = 500'000;
	static constexpr std::size_t k_most_config = std::size_t{256} * 1024;
	static constexpr std::size_t k_most_log = std::size_t{256} * 1024;
	// Up to this many directories of refs are looked at again by each Tab. With
	// more, what was read is good for `k_good` or until a command has run.
	static constexpr std::size_t k_most_looks = 256;
	static constexpr std::chrono::seconds k_good{2};
	// The most rows one answer has. With more names than that they are matched
	// here, so that no name is out of reach.
	static constexpr std::size_t k_most_rows = 5000;

	git_refs() noexcept = default;
	~git_refs();
	git_refs(const git_refs&) = delete;
	git_refs& operator=(const git_refs&) = delete;
	LESH_TL_CLASS_HEAP

	// The candidates of `from`'s branches, remotes, tags and stash entries, in
	// `request`'s directory.
	void offer(spec::sources from, const provider_request& request, provider_sink& sink);
	// The branches `remote` has, by the name they have there. False without any.
	bool offer_branches_of(std::string_view remote, const provider_request& request,
	                       provider_sink& sink);
	// What `git switch` takes: local branches, then those of one remote only, by
	// the name of the local branch git would make.
	void offer_to_switch(const provider_request& request, provider_sink& sink);

	// The aliases of git's configuration, the user's and the repository's.
	struct pair {
		std::string_view name;
		std::string_view value;
	};
	[[nodiscard]] const tl::vector<pair>& aliases(const provider_request& request);

	// Reads on where a key stopped. False when nothing is left to read.
	bool step();
	using owe_fn = void (*)(void* userdata) noexcept;
	// Called when there is work for `step`.
	void on_work(owe_fn owe, void* userdata) noexcept {
		_owe = owe;
		_owe_userdata = userdata;
	}
	// Called when `step` has read everything.
	void on_read(owe_fn ready, void* userdata) noexcept {
		_ready = ready;
		_ready_userdata = userdata;
	}
	void command_boundary() noexcept { _command_ran = true; }

	// For the tests: how often `packed-refs` was opened, and the configuration read.
	[[nodiscard]] std::size_t packed_reads() const noexcept { return _packed_reads; }
	[[nodiscard]] std::size_t config_reads() const noexcept { return _config_reads; }

private:
	enum area : std::uint8_t { heads, remotes, tags, areas };
	// One name, in its list's text.
	struct row {
		std::uint32_t at = 0;
		std::uint32_t length = 0;
		area where = heads;
	};
	struct list {
		tl::small_string text;
		tl::vector<row> rows;
		void clear() noexcept {
			text.clear();
			rows.clear();
		}
		[[nodiscard]] std::string_view view(const row& one) const noexcept {
			return std::string_view{text}.substr(one.at, one.length);
		}
		void add(area where, std::string_view name);
		void sort();
	};
	struct directory {
		tl::small_string path;  // from the common directory: `refs/heads/feature`
		file_stamp stamp;
	};
	enum class verdict : std::uint8_t { none, some, waiting };

	bool find(const provider_request& request);
	void forget() noexcept;
	verdict read_refs(const provider_request& request);
	[[nodiscard]] bool loose_changed();
	void begin(bool packed, bool loose);
	void stop() noexcept;
	// Reads up to that much. True when all of it is read.
	bool read_on(std::size_t bytes, std::size_t entries);
	void read_packed(std::size_t& bytes);
	void take_lines();
	void read_loose(std::size_t& entries);
	void settle();
	void put_in_order();
	[[nodiscard]] bool has(area where, std::string_view head, std::string_view tail) const noexcept;
	void read_config(const provider_request& request);
	void read_config_file(std::string_view path, const provider_request& request, int depth);
	// The local branches, in their order.
	template <typename Rows>
	void put_locals(Rows& rows, bool current_last) const;
	void offer_stash(const provider_request& request, provider_sink& sink);
	// Calls `offer(matches)`, which returns how many rows it put in.
	template <typename Offer>
	void within_reach(std::size_t names, const provider_request& request, provider_sink& sink,
	                  Offer&& offer);

	// --- Where ---------------------------------------------------------------
	tl::small_string _directory;  // what the rest is about
	bool _found = false;
	bool _local = false;  // on a disk that may be read at any time
	tl::small_string _git;
	tl::small_string _common;

	// --- The names -----------------------------------------------------------
	list _packed;
	list _loose;
	file_stamp _packed_stamp;
	tl::vector<directory> _directories;
	bool _whole = false;  // everything was read
	clock::time_point _read_at{};
	bool _command_ran = false;
	// Both lists as one, sorted; views into them.
	tl::vector<std::string_view> _names[areas];
	bool _settled = false;

	// --- The reading ---------------------------------------------------------
	bool _reading = false;
	int _packed_fd = -1;
	std::size_t _packed_left = 0;
	tl::small_string _chunk;
	bool _loose_owed = false;
	DIR* _open = nullptr;
	std::size_t _walked = 0;  // into `_directories`

	// --- The order of the local branches ---------------------------------------
	file_stamp _head_stamp;
	file_stamp _log_stamp;
	tl::small_string _head;
	tl::small_string _log;
	tl::vector<std::uint32_t> _recent;  // into `_names[heads]`
	tl::vector<std::uint32_t> _others;
	std::uint32_t _current = UINT32_MAX;
	bool _ordered = false;

	// --- The configuration -----------------------------------------------------
	struct config_file {
		tl::small_string path;
		file_stamp stamp;
	};
	struct setting {
		row name;
		row value;
	};
	tl::vector<config_file> _config_files;
	tl::small_string _config_for;  // `_common` and the home it was read with
	tl::small_string _config_text;
	tl::vector<setting> _remote_rows;
	tl::vector<setting> _alias_rows;
	tl::vector<pair> _remotes;
	tl::vector<pair> _aliases;

	// --- The stash ---------------------------------------------------------------
	file_stamp _stash_stamp;
	tl::small_string _stash;

	tl::small_string _path;  // scratch, kept for its capacity
	tl::small_string _text;
	tl::small_string _place;
	tl::small_string _shared;
	std::size_t _packed_reads = 0;
	std::size_t _config_reads = 0;
	owe_fn _owe = nullptr;
	void* _owe_userdata = nullptr;
	owe_fn _ready = nullptr;
	void* _ready_userdata = nullptr;
};

} // namespace lesh::ui
