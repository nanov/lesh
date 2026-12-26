#pragma once

// THE CONTAINERS AND IMAGES OF DOCKER (#407): `docker stop`, `rm`, `exec`, `logs`
// and the others that take one, each with its image and state behind it.
//
// NO DOCKER PROGRAM RUNS. The two lists are asked of Docker itself, over the Unix
// socket the program would use: `DOCKER_HOST`, or the context in use, or
// `/var/run/docker.sock`. Nothing but `GET` of these two lists is ever sent.
//
// NEVER ON A KEY. The completion writes the question down, the session's idle work
// sends it, and the loop's poll brings the answer; a Tab waits for it as it does
// for git (#475). An answer is good for two seconds and until the next command.
//
// WITHOUT A SOCKET NOTHING IS OFFERED and nothing waits. One that is there and says
// nothing is given up after a second, and then left alone for half a minute. A
// Docker behind `tcp:` or `ssh:` is not asked.

#include "leshtl/clock.h"
#include "leshtl/heap.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"
#include "ui/completion_provider.h"

#include <chrono>
#include <cstdint>
#include <string_view>

namespace lesh::ui {

class docker_names final : public completion_provider {
public:
	using clock = tl::steady_clock;
	static constexpr std::chrono::seconds k_good{2};
	static constexpr std::chrono::seconds k_patience{1};
	static constexpr std::chrono::seconds k_rest{30};
	static constexpr std::size_t k_most_answer = std::size_t{8} << 20;

	docker_names() noexcept = default;
	~docker_names() override;

	bool complete(const provider_request& request, provider_sink& sink) const override;
	// Sends one question. False when none is owed.
	bool step();
	void command_boundary() noexcept;

	using owe_fn = void (*)(void* userdata) noexcept;
	void on_work(owe_fn owe, void* userdata) noexcept {
		_owe = owe;
		_owe_userdata = userdata;
	}
	void on_read(owe_fn ready, void* userdata) noexcept {
		_ready = ready;
		_ready_userdata = userdata;
	}
	// The loop's poll: `readable` is called with `userdata` while `fd` has something
	// to read; a negative `fd` ends that. Without one Docker is never asked.
	using watch_fn = bool (*)(void* loop, int fd, void (*readable)(void* userdata), void* userdata);
	void set_watch(watch_fn watch, void* loop) noexcept {
		_watch = watch;
		_loop = loop;
	}
	using clock_fn = clock::time_point (*)();
	void set_clock(clock_fn now) noexcept { _now = now; }

private:
	enum class what : std::uint8_t { containers, images };
	enum class stage : std::uint8_t { none, owed, asked, known, failed };
	struct run {
		std::uint32_t at = 0;
		std::uint32_t length = 0;
	};
	struct row {
		run name;
		run about;
		enum class state : std::uint8_t { running, paused, stopped } is = state::stopped;
	};
	struct list {
		stage at = stage::none;
		bool fell_back = false;  // the open list was made without it
		clock::time_point when{};
		tl::small_string text;
		tl::vector<row> rows;
	};
	// Whether `one`'s rows may be offered; may ask for them.
	enum class verdict : std::uint8_t { nothing, waiting, known };
	verdict want(what one, const provider_request& request);
	void ask(what one);
	void close();
	void settle(stage how);
	void read();
	bool take(std::string_view answer);
	[[nodiscard]] bool endpoint(tl::small_string& socket) const;

	mutable list _lists[2];
	what _asking{};
	int _fd = -1;
	clock::time_point _begun{};
	clock::time_point _rests_until{};
	tl::small_string _answer;
	// The variables that say which Docker, as the last question saw them.
	tl::small_string _host;
	tl::small_string _context;
	tl::small_string _config;
	tl::small_string _home;
	slow_paths* _slow = nullptr;
	owe_fn _owe = nullptr;
	void* _owe_userdata = nullptr;
	owe_fn _ready = nullptr;
	void* _ready_userdata = nullptr;
	watch_fn _watch = nullptr;
	void* _loop = nullptr;
	clock_fn _now = &clock::now;
};

} // namespace lesh::ui
