#pragma once

// NAMES THAT ARE READ BEHIND A TAB (#407): what one of the everyday commands takes and
// the machine knows: its processes, the packages of Homebrew, the contexts of a
// kubeconfig, the pages of the manual, the users, the parts of a cargo
// project, Python's packages.
//
// NEVER ON A KEY, as with Docker's (docker_names.h). The completion writes the question
// down, the session's idle work reads the answer in small pieces, and the Tab waits for
// it as it does for git (#475). An answer is good for two seconds and until the next
// command. No program is started and no network is asked.
//
// NOTHING IS KEPT ELSEWHERE. The names are in this process until the next command and
// go into no cache, no history and no log.
//
// NOTHING AT STARTUP. `background_kind_of` is a table in the binary, and a source is
// made by the first Tab behind one of its commands.

#include "leshtl/clock.h"
#include "leshtl/heap.h"
#include "leshtl/small_string.h"
#include "ui/completion_provider.h"

#include <chrono>
#include <cstdint>
#include <string_view>

namespace lesh::ui {

class background_names : public completion_provider {
public:
	using clock = tl::steady_clock;
	static constexpr std::chrono::seconds k_good{2};

	using owe_fn = void (*)(void* userdata) noexcept;
	void on_work(owe_fn owe, void* userdata) noexcept {
		_owe = owe;
		_owe_userdata = userdata;
	}
	void on_read(owe_fn ready, void* userdata) noexcept {
		_ready = ready;
		_ready_userdata = userdata;
	}
	using clock_fn = clock::time_point (*)();
	void set_clock(clock_fn now) noexcept { _now = now; }

	// Reads one piece. False when none is owed.
	bool step();
	void command_boundary() noexcept;

protected:
	background_names() noexcept = default;

	// Whether the names may be offered; may ask for them.
	enum class verdict : std::uint8_t { nothing, waiting, known };
	verdict want(const provider_request& request);

	// What `read` has to know of the shell: it runs when the request is gone. True
	// when this asks for something else than the last time.
	virtual bool prepare(const provider_request& request) = 0;
	// Reads one piece, the first with `begins`. True when that was the last.
	virtual bool read(bool begins) = 0;
	virtual void forget() noexcept = 0;

private:
	enum class stage : std::uint8_t { none, owed, reading, known };
	stage _at = stage::none;
	bool _fell_back = false;  // the open list was made without them
	clock::time_point _when{};
	owe_fn _owe = nullptr;
	void* _owe_userdata = nullptr;
	owe_fn _ready = nullptr;
	void* _ready_userdata = nullptr;
	clock_fn _now = &clock::now;
};

// `count` of them; `none` for a command that no source here knows.
enum class background_kind : std::uint8_t { processes, brew, kube, manual, accounts, cargo, pip, count, none = count };
[[nodiscard]] background_kind background_kind_of(std::string_view command) noexcept;
[[nodiscard]] tl::unique<background_names> make_background(background_kind kind);

// Whether `word` is one of `words`, which have a blank around each.
[[nodiscard]] bool listed(std::string_view words, std::string_view word) noexcept;
[[nodiscard]] inline bool is_option(std::string_view word) noexcept {
	return word.size() > 1 && word.front() == '-';
}
// Whether `word` stands before the cursor's word already, from `first` on.
[[nodiscard]] bool given_already(const provider_request& request, std::size_t first,
                                 std::string_view word) noexcept;

} // namespace lesh::ui
