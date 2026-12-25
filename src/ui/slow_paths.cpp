#include "ui/slow_paths.h"

#include "lua/run.h"

#include <algorithm>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace lesh::ui {

namespace {

// Each question is a letter and a path. One letter is the answer to `f` and `r`, as
// soon as it is known; for `r` the bytes are READ first, which a server's client
// cannot do from what it remembers of the file itself. The answer to `l` is `d`,
// every name with a NUL behind it, a NUL, a letter for each, a line's end. THE NAMES
// COME FIRST, whole: when there is no time for all the letters they are a list.
//
// Upper case is a link, `-` a name that is not there: a pattern nothing matched.
constexpr std::string_view kScript =
	"for p do\n"
	"q=$p p=${p#?}\n"
	"case $q in l*)\n"
	"if [ -d \"$p\" ]; then\n"
	"printf d; set -- \"$p\"/.* \"$p\"/*; printf '%s\\0' \"$@\"; printf '\\0'\n"
	"for e do\n"
	"if [ -L \"$e\" ]; then\n"
	"if [ -d \"$e\" ]; then printf D\n"
	"elif [ -f \"$e\" ] && [ -x \"$e\" ]; then printf X; else printf L; fi\n"
	"elif [ -d \"$e\" ]; then printf d\n"
	"elif [ -f \"$e\" ] && [ -x \"$e\" ]; then printf x\n"
	"elif [ -e \"$e\" ]; then printf f; else printf -- -; fi\n"
	"done; printf '\\n'\n"
	"else printf n; fi\n"
	"continue;;\n"
	"r*) if [ -d \"$p\" ]; then set -- \"$p\"/*; elif [ -f \"$p\" ]; then /usr/bin/head -c 4194304 \"$p\" >/dev/null; fi;;\n"
	"esac\n"
	"if [ -d \"$p\" ]; then printf d\n"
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

tl::small_string slow_paths::absolute(std::string_view path) const {
	tl::small_string whole;
	if (!path.starts_with('/')) {
		whole.assign(directory());
		whole.push_back('/');
	}
	whole.append(path);
	return whole;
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
	const tl::small_string whole = absolute(path);
	if (const bool* const said = _commands.find(whole); said != nullptr)
		return *said;
	if (asks && !rests(found.on->point))
		ask(whole, found.on->point, about::file, false, false);
	return std::nullopt;
}

void slow_paths::begin(bool by_key, bool asks, patience waits) noexcept {
	_by_key = by_key;
	_asks = asks;
	_waits = waits;
	_pending = false;
	if (waits != patience::waited)
		++_wait;
	if (!asks || (_directories.empty() && _links.empty()))
		return;
	// A list on the screen keeps what it was made from.
	tl::erase_if(_directories, [this](const auto& one) { return !stands(one->said); });
	bool all = true;
	_links.for_each([&](std::string_view, const told& one) { all = all && stands(one); });
	if (!all)
		_links.clear();
}

bool slow_paths::stands(const told& said) const {
	// That it did not answer is for the key that asked: the next one may ask again.
	return !_asks || said.wait == _wait || (said.known && _now() - said.at < k_good);
}

// Whether the mount answered so lately that this thread may ask it as well. A
// network has to have done so for this very completion.
bool slow_paths::answered(const local_paths::mount& on) const {
	const mount_state* const state = _mounts.find(on.point);
	if (state == nullptr || !state->answered.has_value())
		return false;
	return on.network ? _waits == patience::waited && state->wait == _wait
	                  : _now() - *state->answered < k_good_disk;
}

const directory_listing* slow_paths::entries(std::string_view path, bool named, bool& here) {
	if (path.empty())
		path = ".";
	const local_paths::found found = _table.look(path, directory());
	// `$PWD` is unset, or the path too long for any disk: a key may try.
	here = found.what != local_paths::answer::refused || (found.on == nullptr && _by_key);
	if (here || found.on == nullptr)
		return nullptr;
	const tl::small_string whole = absolute(path);
	for (const auto& one : _directories)
		if (one->path == whole && stands(one->said))
			return one->said.known ? &one->names : nullptr;
	if (!found.on->network && answered(*found.on)) {
		here = true;
		return nullptr;
	}
	want(whole, *found.on, about::listing, named, false);
	return nullptr;
}

std::optional<std::uint8_t> slow_paths::kind(std::string_view path, bool& here, bool& regular) {
	const local_paths::found found = _table.look(path, directory());
	regular = found.what == local_paths::answer::file;
	here = found.what != local_paths::answer::refused || (found.on == nullptr && _by_key);
	if (here || found.on == nullptr)
		return std::nullopt;
	const tl::small_string whole = absolute(path);
	if (const told* const said = _links.find(whole); said != nullptr && stands(*said))
		return said->known ? std::optional{said->kind} : std::nullopt;
	if (!found.on->network && answered(*found.on)) {
		here = true;
		return std::nullopt;
	}
	want(whole, *found.on, about::file, false, false);
	return std::nullopt;
}

bool slow_paths::readable(std::string_view path, bool named, bool own) {
	if (path.empty())
		path = ".";
	const local_paths::found found = _table.look(path, directory());
	_was_slow = found.what == local_paths::answer::refused;
	if (!_was_slow)
		return true;
	if (found.on == nullptr)
		return _by_key;
	if ((!found.on->network || _by_key || own) && answered(*found.on))
		return true;
	want(absolute(path), *found.on, about::inside, named, own);
	return false;
}

// A question of the completion that runs: put, and waited for as long as it waits.
void slow_paths::want(const tl::small_string& path, const local_paths::mount& on, about what,
                      bool named, bool own) {
	if (!_asks || (on.network && !_by_key && !own))
		return;
	// A key waits for as long as the child is at work, which has its limit; a
	// pause waits once.
	if (_waits == patience::waited && !_by_key)
		return;
	bool running = false;
	for (const tl::vector<question>* const list : {&_queue, &_asked}) {
		if (list == &_asked && _outdated)
			continue;
		for (const question& one : *list)
			// FOR A FILE ONE ANSWER SPEAKS FOR ITS MOUNT, and a completion may have a
			// hundred questions about one.
			running = running || (one.completion && one.mount == on.point
			                      && (what == about::inside || (one.what == what && one.path == path)));
	}
	if (!running) {
		if (!(named && _by_key && _waits != patience::waited) && rests(on.point))
			return;
		ask(path, on.point, what, true, false);
	}
	_pending = _pending || _waits != patience::none;
}

bool slow_paths::settled(std::string_view path) {
	const local_paths::found found = _table.look(path, {});
	if (found.what != local_paths::answer::refused || found.on == nullptr
	    || _settling == found.on->point)
		return true;
	if (!rests(found.on->point))
		ask(path, found.on->point, about::inside, false, true);
	return false;
}

bool slow_paths::wait_for(std::string_view path, runtime::shell_state& state) {
	const local_paths::found found = _table.look(path, {});
	if (found.what != local_paths::answer::refused || found.on == nullptr)
		return true;
	_settling.clear();
	if (rests(found.on->point))
		return false;
	const tl::small_string mount = found.on->point;
	_queue.clear();
	_asked.clear();
	ask(path, mount, about::inside, false, true);
	if (_queue.empty())
		return false;
	_asked.swap(_queue);
	lua::run_spec run;
	put(run);
	lua::run_outcome outcome;
	lua::run_blocking(run, state, outcome);
	_asked.clear();
	if (outcome.out.empty()) {
		_mounts[mount].rests_until = _now() + k_rest;
		return false;
	}
	_settling = mount;
	return true;
}

void slow_paths::command_boundary() noexcept {
	_table.command_boundary();
	_commands.clear();
	_links.clear();
	_directories.clear();
	tl::erase_if(_queue, [](const question& one) { return !one.own; });
	_outdated = !_asked.empty();
}

bool slow_paths::rests(std::string_view mount) {
	const mount_state* const state = _mounts.find(mount);
	return state != nullptr && _now() < state->rests_until;
}

void slow_paths::ask(std::string_view path, std::string_view mount, about what, bool completion,
                     bool own) {
	if (_run == nullptr && !own)
		return;
	for (tl::vector<question>* const list : {&_queue, &_asked})
		for (question& one : *list)
			// A child at work may have read it before the change that is asked about;
			// `settled` only wants to know whether it answers.
			if (one.path == path && one.what == what && (own || !(_outdated && list == &_asked))) {
				one.completion = one.completion || completion;
				one.own = one.own || own;
				return;
			}
	if (_queue.size() >= k_most) {
		if (completion)
			return;
		// Words that have been typed over since.
		tl::erase_if(_queue, [](const question& one) { return !one.own && !one.completion; });
	}
	question one;
	one.path.assign(path);
	one.mount.assign(mount);
	one.what = what;
	one.completion = completion;
	one.own = own;
	_queue.push_back(std::move(one));
	if (_owe != nullptr)
		_owe(_owe_userdata);
}

void slow_paths::put(lua::run_spec& run) const {
	for (const std::string_view word : {std::string_view{"/bin/sh"}, std::string_view{"-c"}, kScript,
	                                    std::string_view{"sh"}})
		run.argv.emplace_back(word);
	for (const question& one : _asked) {
		tl::small_string& word = run.argv.emplace_back();
		word.push_back(one.what == about::listing ? 'l' : one.what == about::inside ? 'r' : 'f');
		word.append(one.path);
	}
	// NOT THE SHELL'S DIRECTORY: it may be the one that does not answer.
	run.cwd = tl::small_string{"/"};
	run.clear_env = true;
	run.capture_stderr = false;
	run.own_group = true;
	run.timeout = k_seconds;
	run.max_bytes = std::size_t{64} * 1024 * 1024;  // of names
}

bool slow_paths::step() {
	if (_queue.empty() || !_asked.empty() || _run == nullptr)
		return false;
	_asked.swap(_queue);
	_outdated = false;
	lua::run_spec run;
	put(run);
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
	std::string_view said = outcome == nullptr ? std::string_view{} : std::string_view{outcome->out};
	const clock::time_point now = _now();
	bool completion = false;
	bool others = false;
	bool stopped = false;  // at a question before this one
	tl::vector<tl::small_string> settled;
	for (const question& one : asked) {
		mount_state& state = _mounts[one.mount];
		std::string_view names;
		std::string_view kinds;
		const char letter = said.empty() ? '\0' : said.front();
		bool any = letter != '\0';
		bool all = any;
		if (any)
			said.remove_prefix(1);
		if (any && one.what == about::listing && letter == 'd') {
			const std::size_t end = said.find(std::string_view{"\0\0", 2});
			any = all = end != std::string_view::npos;
			if (any) {
				names = said.substr(0, end + 1);
				said.remove_prefix(end + 2);
				kinds = said.substr(0, said.find('\n'));
				all = kinds.size() != said.size();
			}
			said.remove_prefix(any ? std::min(kinds.size() + 1, said.size()) : said.size());
		}
		if (any) {
			// A `stat` may be answered without the server.
			state = {now, one.what == about::file ? state.wait : _wait, {}};
			if (one.own && std::find(settled.begin(), settled.end(), one.mount) == settled.end())
				settled.push_back(one.mount);
		} else if (!stopped || outcome == nullptr || !outcome->timed_out) {
			state.rests_until = now + k_rest;
		} else if ((!_outdated || one.own) && now >= state.rests_until) {
			// Behind the one it stopped at.
			ask(one.path, one.mount, one.what, one.completion, one.own);
			continue;
		}
		stopped = stopped || !all;
		completion = completion || one.completion;
		others = others || !one.own || one.completion;
		if (_outdated)
			continue;
		const told what{now, _wait, any,
		                static_cast<std::uint8_t>(letter == 'd'   ? entry_directory
		                                          : letter == 'x' ? entry_executable
		                                                          : 0)};
		if (one.what == about::listing) {
			tl::erase_if(_directories, [&](const auto& old) { return old->path == one.path; });
			auto made = tl::make_unique<told_directory>();
			made->path = one.path;
			made->said = what;
			made->said.known = any && letter == 'd';
			if (made->said.known)
				made->names.told(names, kinds);
			_directories.push_back(std::move(made));
		} else if (one.what == about::file && one.completion) {
			_links[one.path] = what;
		}
		if (any && one.what == about::file)
			_commands[one.path] = letter == 'x';
	}
	_outdated = false;
	for (const tl::small_string& mount : settled) {
		_settling = mount;
		if (_settled != nullptr)
			_settled(_settled_userdata);
	}
	_settling.clear();
	if (_answer != nullptr && others)
		_answer(_answer_userdata, completion);
}

} // namespace lesh::ui
