#include "ui/slow_paths.h"

#include "lua/run.h"

#include <algorithm>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace lesh::ui {

namespace {

// One letter for each path, as soon as it is known. A directory is READ, which a
// server's client cannot answer from what it remembers of the directory itself.
constexpr std::string_view kScript =
	"for p do\n"
	"if [ -d \"$p\" ]; then set -- \"$p\"/*; printf d\n"
	"elif [ -f \"$p\" ] && [ -x \"$p\" ]; then printf x\n"
	"else printf n; fi\n"
	"done";

} // namespace

// `access(X_OK)` alone says yes for a DIRECTORY, so `/tmp` would be a command.
bool runs(const char* path) noexcept {
	struct ::stat info {};
	return ::stat(path, &info) == 0 && S_ISREG(info.st_mode) && ::access(path, X_OK) == 0;
}

std::string_view slow_paths::directory() const {
	std::string_view pwd;
	return _shell != nullptr && _shell->variable("PWD", pwd) ? pwd : std::string_view{};
}

std::optional<bool> slow_paths::is_command(const char* path, bool asks) {
	const local_paths::found found = _table.look(path, directory());
	switch (found.what) {
		case local_paths::answer::nothing: return false;
		case local_paths::answer::file: return ::access(path, X_OK) == 0;
		case local_paths::answer::other: return runs(path);
		case local_paths::answer::refused: break;
	}
	if (found.on == nullptr)
		return std::nullopt;
	tl::small_string whole;
	if (*path != '/') {
		whole.assign(directory());
		whole.push_back('/');
	}
	whole.append(std::string_view{path});
	if (const bool* const said = _commands.find(whole); said != nullptr)
		return *said;
	if (asks && !rests(found.on->point))
		ask(whole, found.on->point, false);
	return std::nullopt;
}

void slow_paths::begin(bool by_key, bool asks, patience waits) noexcept {
	_by_key = by_key;
	_asks = asks;
	_waits = waits;
	_pending = false;
}

bool slow_paths::may_read(std::string_view path, bool named, bool* regular) {
	if (path.empty())
		path = ".";
	const local_paths::found found = _table.look(path, directory());
	if (regular != nullptr)
		*regular = found.what == local_paths::answer::file;
	if (found.what != local_paths::answer::refused)
		return true;
	if (found.on == nullptr)
		return _by_key;  // `$PWD` is unset, or the path too long for any disk
	const local_paths::mount& on = *found.on;
	if (on.network && !_by_key)
		return false;
	if (const mount_state* const state = _mounts.find(on.point);
	    state != nullptr && state->answered.has_value()
	    && _now() - *state->answered < (on.network ? k_good_network : k_good_disk))
		return true;
	if (!_asks)
		return false;
	// ONE ANSWER SPEAKS FOR ITS MOUNT, and a completion may have a hundred
	// questions about one.
	bool running = false;
	for (const tl::vector<question>* const list : {&_queue, &_asked})
		for (const question& one : *list)
			running = running || (one.completion && one.mount == on.point);
	// A key waits for as long as the child is at work, which has its limit; a
	// pause waits once.
	if (_waits == patience::waited) {
		_pending = _pending || (running && _by_key);
		return false;
	}
	if (!running) {
		if (!(named && _by_key) && rests(on.point))
			return false;
		tl::small_string whole;
		if (path.front() != '/') {
			whole.assign(directory());
			whole.push_back('/');
		}
		whole.append(path);
		ask(whole, on.point, true);
	}
	_pending = _pending || _waits == patience::may_wait;
	return false;
}

void slow_paths::command_boundary() noexcept {
	_table.expire();
	_commands.clear();
	_queue.clear();
	_outdated = !_asked.empty();
}

bool slow_paths::rests(std::string_view mount) {
	const mount_state* const state = _mounts.find(mount);
	return state != nullptr && _now() < state->rests_until;
}

void slow_paths::ask(std::string_view path, std::string_view mount, bool completion) {
	if (_run == nullptr)
		return;
	for (tl::vector<question>* const list : {&_queue, &_asked})
		for (question& one : *list)
			if (one.path == path && !(_outdated && list == &_asked)) {
				one.completion = one.completion || completion;
				return;
			}
	if (_queue.size() >= k_most)
		_queue.clear();  // for words that have been typed over since
	question one;
	one.path.assign(path);
	one.mount.assign(mount);
	one.completion = completion;
	_queue.push_back(std::move(one));
	if (_owe != nullptr)
		_owe(_owe_userdata);
}

bool slow_paths::step() {
	if (_queue.empty() || !_asked.empty() || _run == nullptr)
		return false;
	_asked.swap(_queue);
	_outdated = false;
	lua::run_spec run;
	for (const std::string_view word : {std::string_view{"/bin/sh"}, std::string_view{"-c"}, kScript,
	                                    std::string_view{"sh"}})
		run.argv.emplace_back(word);
	for (const question& one : _asked)
		run.argv.push_back(one.path);
	// NOT THE SHELL'S DIRECTORY: it may be the one that does not answer.
	run.cwd = tl::small_string{"/"};
	run.clear_env = true;
	run.capture_stderr = false;
	run.own_group = true;
	run.timeout = k_seconds;
	if (!_run(_runner, run,
	          [](void* self, const lua::run_outcome& outcome) {
		          static_cast<slow_paths*>(self)->take(&outcome);
	          },
	          this))
		take(nullptr);
	return true;
}

void slow_paths::take(const lua::run_outcome* outcome) {
	const tl::vector<question> asked = std::move(_asked);
	_asked = {};
	const std::string_view said = outcome == nullptr ? std::string_view{} : std::string_view{outcome->out};
	const clock::time_point now = _now();
	bool completion = false;
	for (std::size_t i = 0; i < asked.size(); ++i) {
		const question& one = asked[i];
		mount_state& state = _mounts[one.mount];
		if (i < said.size()) {
			state = {now, {}};
			if (!_outdated)
				_commands[one.path] = said[i] == 'x';
		} else if (i == said.size() || outcome == nullptr || !outcome->timed_out) {
			state.rests_until = now + k_rest;
		} else if (!_outdated && now >= state.rests_until) {
			// Behind the one it stopped at, and on another mount.
			ask(one.path, one.mount, one.completion);
			continue;
		}
		completion = completion || one.completion;
	}
	_outdated = false;
	if (_answer != nullptr)
		_answer(_answer_userdata, completion);
}

} // namespace lesh::ui
