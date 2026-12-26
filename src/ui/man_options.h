#pragma once

// OPTIONS FROM THE MANUAL PAGE (#407), for a command nothing else knows: `foo -`
// and Tab, where no provider and no fish file has a word on `foo`.
//
// NO PROGRAM RUNS, neither the command nor `man`. Asking an unknown program for
// its `--help` is asking it to do something, and some do. The page's source is
// read as text; one that gives no options leaves the command without any.
//
// THE PAGE OF THE FILE `$PATH` FINDS, from the manual that was installed with it:
// `share/man` beside its `bin`. `cargo build -` is looked for as `cargo-build`
// first. A compressed page is not read, nor one on a disk that may not answer.
//
// NEVER ON A KEY. A completion that would like a page writes that down; `step`,
// the session's idle work, finds and reads it, and the completion is asked again.
// What was read is kept, and in the spec cache as `<command>.man`.

#include "leshtl/heap.h"
#include "leshtl/name_table.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"
#include "spec/command_spec.h"
#include "ui/completion_provider.h"
#include "ui/spec_cache.h"

#include <cstdint>
#include <string_view>

namespace lesh::ui {

// The options a page's source describes, each with the first sentence about it. One
// without options is a spec that has none.
[[nodiscard]] tl::unique<spec::command_spec> read_man_page(std::string_view command,
                                                           std::string_view source);

// The producer version in the cache's key: a change in what `read_man_page` makes
// of a page is a new one.
inline constexpr std::uint32_t kManReaderVersion = 1;

class man_options {
public:
	LESH_TL_CLASS_HEAP

	// Options for a word that begins with `-`. False when there are none, or none
	// are known yet; then `sink.wait` may have been called, and it is true.
	bool complete(const provider_request& request, provider_sink& sink);
	// Reads one page. False when none is owed.
	bool step();
	// A page that was not there may be now.
	void command_boundary() noexcept { ++_boundary; }

	using owe_fn = void (*)(void* userdata) noexcept;
	void on_work(owe_fn owe, void* userdata) noexcept {
		_owe = owe;
		_owe_userdata = userdata;
	}
	void on_read(owe_fn ready, void* userdata) noexcept {
		_ready = ready;
		_ready_userdata = userdata;
	}

private:
	struct entry {
		enum class status : std::uint8_t { unasked, owed, known } is = status::unasked;
		bool of_command = false;  // no page of the subcommand's own: the command's
		std::uint32_t looked = 0;    // `_boundary` then
		tl::unique<spec::command_spec> spec;
	};
	void look(std::string_view asked, entry& one);
	[[nodiscard]] bool page_beside(std::string_view directory, std::string_view name,
	                               tl::small_string& page) const;
	[[nodiscard]] bool usable(std::string_view path) const;

	tl::name_table<entry> _entries;       // `cargo`, `cargo build`
	tl::vector<tl::small_string> _queue;
	tl::small_string _path;               // $PATH, as the last completion saw it
	spec_cache _cache;
	bool _cache_known = false;
	slow_paths* _slow = nullptr;
	std::uint32_t _boundary = 0;
	owe_fn _owe = nullptr;
	void* _owe_userdata = nullptr;
	owe_fn _ready = nullptr;
	void* _ready_userdata = nullptr;
};

} // namespace lesh::ui
