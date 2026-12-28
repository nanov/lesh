#include "ui/prompt_git.h"

#include "lua/run.h"
#include "substrate/numeric.h"
#include "ui/git_changes.h"
#include "ui/git_program.h"
#include "ui/local_paths.h"

#include <algorithm>
#include <sys/stat.h>
#include <unistd.h>

namespace lesh::ui {
namespace {

[[nodiscard]] std::string_view take(std::string_view& text, char end) noexcept {
	const std::size_t at = text.find(end);
	const std::string_view piece = text.substr(0, at);
	text.remove_prefix(at == std::string_view::npos ? text.size() : at + 1);
	return piece;
}

// `+3` or `-2`.
[[nodiscard]] std::uint32_t count_of(std::string_view text) noexcept {
	text.remove_prefix(text.empty() ? 0 : 1);
	return static_cast<std::uint32_t>(scan_digits(text, 10, UINT32_MAX).value);
}

} // namespace

void prompt_git::find_top(std::string_view directory, local_paths& paths) {
	_scratch.assign(directory);
	// Where a look could wait, only git goes, and the folder stands for its repository.
	if (directory.empty() || directory.front() != '/' || !paths.reaches(directory, {}))
		return;
	for (;;) {
		const std::size_t length = _scratch.size();
		if (_scratch.back() != '/')
			_scratch.push_back('/');
		_scratch.append(".git");
		struct stat st{};
		const bool here = ::lstat(_scratch.c_str(), &st) == 0;
		_scratch.resize(length);
		if (here || length <= 1) {
			if (!here)
				_scratch.clear();
			return;
		}
		const std::size_t slash = std::string_view{_scratch}.rfind('/');
		_scratch.resize(slash == 0 ? 1 : slash);
	}
}

bool prompt_git::at_prompt(std::string_view directory, std::uint8_t needs, bool anew,
                           local_paths& paths) {
	find_top(directory, paths);
	if (_scratch != _top) {
		std::swap(_top, _scratch);
		_facts = {};
		anew = true;
	}
	// A module that was not on the prompt before wants what was not asked.
	if ((needs & ~_needs) != 0)
		anew = true;
	_needs = needs;
	if (!anew)
		return false;
	const bool runs = _stage == stage::filters || _stage == stage::status;
	const bool rests = !_slow.empty() && _slow == _top && _now() < _rests_until;
	_stage = _top.empty() || rests ? stage::none : stage::owed;
	return runs;
}

bool prompt_git::find_program(std::string_view path, local_paths& paths) {
	if (!_program.empty() && _path == path)
		return true;
	_path.assign(path);
	_program.clear();
	const auto there = [&](const tl::small_string& file) {
		struct stat st{};
		return paths.reaches(file, {}) && ::stat(file.c_str(), &st) == 0 && S_ISREG(st.st_mode)
		       && ::access(file.c_str(), X_OK) == 0;
	};
	while (!path.empty() && _program.empty()) {
		const std::string_view directory = take(path, ':');
		// A `git` lying in the current directory is not ours to run.
		if (directory.empty() || directory.front() != '/')
			continue;
		_program.assign(directory);
		_program.append("/git");
		if (!there(_program))
			_program.clear();
	}
	behind_the_shim(_program, there);
	return !_program.empty();
}

bool prompt_git::put(std::string_view path, local_paths& paths, lua::run_spec& run) {
	if (!find_program(path, paths)) {
		_stage = stage::none;
		return false;
	}
	quiet_git(_program, _top, k_seconds, run);
	// The repository the shell stands in, as the branch module sees it.
	for (const std::string_view name : {"GIT_DIR", "GIT_WORK_TREE", "GIT_COMMON_DIR", "GIT_INDEX_FILE",
	                                    "GIT_OBJECT_DIRECTORY", "GIT_NAMESPACE"})
		run.env.emplace_back(tl::small_string{name}, std::nullopt);
	// An older git does not know GIT_NO_LAZY_FETCH.
	run.env.emplace_back(tl::small_string{"GIT_ALLOW_PROTOCOL"}, tl::small_string{"none"});
	// A longer list has said by then that there are changes.
	run.max_bytes = std::size_t{64} * 1024;
	const auto say = [&](std::string_view word) { run.argv.emplace_back(word); };
	if (_stage == stage::owed) {
		_stage = stage::filters;
		for (const std::string_view word :
		     {"config", "--show-scope", "-z", "--name-only", "--get-regexp", "^filter\\."})
			say(word);
		return true;
	}
	_stage = stage::status;
	for (const tl::small_string& name : _filters)
		for (const std::string_view off : {".clean=", ".process=", ".required=false"}) {
			say("-c");
			tl::small_string setting{"filter."};
			setting.append(name);
			setting.append(off);
			say(setting);
		}
	for (const std::string_view word :
	     {"status", "--porcelain=v2", "-z", "--ignore-submodules=dirty", "--no-renames"})
		say(word);
	// Else as `status.showUntrackedFiles` says, which is git's own default.
	if ((_needs & prompt::need_git_untracked) == 0)
		say("--untracked-files=no");
	if ((_needs & prompt::need_git_upstream) != 0) {
		say("--branch");
		say("--ahead-behind");
	}
	return true;
}

void prompt_git::answered(const lua::run_outcome* outcome) {
	const stage was = std::exchange(_stage, stage::none);
	const bool ran = outcome != nullptr && outcome->signal == 0 && !outcome->timed_out
	                 && !outcome->interrupted;
	// `git config` answers 1 when there is none.
	if (ran && was == stage::filters && (outcome->code == 0 || outcome->code == 1)
	    && !outcome->truncated && read_filters(outcome->out)) {
		_stage = stage::filtered;
		return;
	}
	if (ran && was == stage::status && outcome->code == 0) {
		read_status(outcome->out);
		return;
	}
	_facts = {};
	if (outcome == nullptr)
		_program.clear();  // it may be gone
	else if (outcome->timed_out) {
		_slow = _top;
		_rests_until = _now() + k_rest;
	}
}

// Pairs of a scope and a name, `local` and `filter.lfs.clean`, a NUL after each.
bool prompt_git::read_filters(std::string_view output) {
	_filters.clear();
	while (!output.empty()) {
		const std::string_view scope = take(output, '\0');
		std::string_view name = take(output, '\0');
		if (scope == "system" || scope == "global" || scope == "command")
			continue;
		const std::size_t from = name.find('.') + 1;
		const std::size_t to = name.rfind('.');
		if (to < from)
			continue;  // `filter.clean` is nobody's filter
		name = name.substr(from, to - from);
		// `-c` would end the name at the `=`, and the filter would run.
		if (name.find('=') != std::string_view::npos)
			return false;
		if (std::find(_filters.begin(), _filters.end(), name) != _filters.end())
			continue;
		if (_filters.size() == k_most_filters)
			return false;
		_filters.emplace_back(name);
	}
	return true;
}

// Porcelain v2 with `-z`: the headers, the changed files, then the unknown ones.
void prompt_git::read_status(std::string_view output) {
	_facts = {.known = true};
	while (!output.empty()) {
		std::string_view record = take(output, '\0');
		const std::string_view what = take(record, ' ');
		if (what == "#") {
			if (take(record, ' ') == "branch.ab") {
				_facts.ahead = count_of(take(record, ' '));
				_facts.behind = count_of(record);
			}
			continue;
		}
		_facts.changed = _facts.changed || what != "?";
		_facts.untracked = what == "?";
		if (_facts.untracked)
			return;
	}
}

} // namespace lesh::ui
