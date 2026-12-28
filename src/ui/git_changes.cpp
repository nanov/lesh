#include "ui/git_changes.h"

#include "lua/run.h"

#include <iterator>

namespace lesh::ui {
namespace {

using leshper::pager_kind;

[[nodiscard]] std::string_view take(std::string_view& text, char end) noexcept {
	const std::size_t at = text.find(end);
	const std::string_view piece = text.substr(0, at);
	text.remove_prefix(at == std::string_view::npos ? text.size() : at + 1);
	return piece;
}

} // namespace

bool git_changes::holds(const place& where) const noexcept {
	if (_stage == stage::none || std::string_view{_directory} != where.directory
	    || _inside.size() != where.inside.size())
		return false;
	for (std::size_t i = 0; i < _inside.size(); ++i)
		if (std::string_view{_inside[i]} != where.inside[i])
			return false;
	return true;
}

bool git_changes::resting(clock::time_point now) const noexcept {
	return !_slow.empty() && std::string_view{_slow} == std::string_view{_directory}
	       && now < _rests_until;
}

void git_changes::begin(const place& where) {
	_outdated = _outdated || running();
	_directory.assign(where.directory);
	_inside.clear();
	for (const std::string_view one : where.inside)
		_inside.emplace_back(one);
	const clock::time_point now = _now();
	if (resting(now)) {
		_stage = stage::failed;
		_at = now;
		return;
	}
	_stage = stage::owed;
}

git_changes::verdict git_changes::ask(const place& where, source_patience waits, bool open) {
	const bool same = holds(where);
	// AN OPEN LIST STAYS WHAT IT IS: made from this answer, or without it.
	if (open)
		return same && _stage == stage::known && !_fell_back ? verdict::known : verdict::files;
	_fell_back = false;
	const bool over = _stage == stage::known || _stage == stage::failed;
	// One that was waited for came just now, whatever the clock says.
	if (!same || (over && waits != source_patience::waited && _now() - _at >= k_good))
		begin(where);
	if (_stage == stage::known)
		return verdict::known;
	if (_stage != stage::failed && waits == source_patience::may_wait)
		return verdict::waiting;
	_fell_back = true;
	return verdict::files;
}

void git_changes::ask_ahead(const place& where) {
	const bool over = _stage == stage::known || _stage == stage::failed;
	if (!holds(where) || (over && _now() - _at >= k_good))
		begin(where);
}

void quiet_git(std::string_view program, std::string_view directory, double seconds,
               lua::run_spec& run) {
	const auto say = [&](std::string_view word) { run.argv.emplace_back(word); };
	say(program);
	// GIT GOES THERE ITSELF: a directory given to the spawn is entered on the thread
	// that spawns, which a server that is gone would hold (#477).
	if (!directory.empty()) {
		say("-C");
		say(directory);
	}
	say("--no-pager");
	say("-c");
	say("core.fsmonitor=false");  // may name a program
	const auto set = [&](std::string_view name, std::string_view value) {
		run.env.emplace_back(tl::small_string{name}, tl::small_string{value});
	};
	set("GIT_OPTIONAL_LOCKS", "0");
	set("GIT_TERMINAL_PROMPT", "0");
	set("GIT_NO_LAZY_FETCH", "1");
	for (const std::string_view name : {"GIT_TRACE", "GIT_TRACE_SETUP", "GIT_TRACE_PERFORMANCE",
	                                    "GIT_TRACE2", "GIT_TRACE2_EVENT", "GIT_TRACE2_PERF"})
		run.env.emplace_back(tl::small_string{name}, std::nullopt);
	run.cwd = tl::small_string{"/"};
	run.capture_stderr = false;
	run.own_group = true;
	run.timeout = seconds;
}

void git_changes::put(std::string_view program, lua::run_spec& run) {
	quiet_git(program, _directory, k_seconds, run);
	const auto say = [&](std::string_view word) { run.argv.emplace_back(word); };
	for (const tl::small_string& one : _inside) {
		say("-C");
		say(one);
	}
	if (_stage == stage::owed) {
		_stage = stage::placing;
		say("rev-parse");
		say("--is-inside-work-tree");
		say("--absolute-git-dir");
		say("--git-common-dir");
		say("--show-prefix");
	} else if (_stage == stage::placed) {
		_stage = stage::copying;
		git_stand_ins::question(run);
		return;
	} else {
		_stage = stage::looking;
		git_stand_ins::use(_stand_in, run);
		say("status");
		say("--porcelain=v2");
		say("-z");
		say("--untracked-files=normal");
		say("--ignore-submodules=dirty");
		// A renamed file is one deleted and one new, which is how each path is
		// added and restored; and finding renames reads the files.
		say("--no-renames");
		// Says when there is no commit yet; how far the branch is from another
		// would be a walk through the commits.
		say("--branch");
		say("--no-ahead-behind");
	}
	run.max_bytes = k_most_output;
}

bool git_changes::answered(const lua::run_outcome* outcome) {
	if (_outdated) {
		_outdated = false;
		return false;
	}
	const bool ran = outcome != nullptr && outcome->code == 0 && outcome->signal == 0
	                 && !outcome->timed_out && !outcome->truncated && !outcome->interrupted;
	if (ran && _stage == stage::placing) {
		// `true`, the directories, and the prefix up to the last line's end: it may hold
		// others.
		std::string_view out{outcome->out};
		if (take(out, '\n') == "true" && _stand_ins != nullptr) {
			_place.git.assign(take(out, '\n'));
			// Relative to somewhere, but for a linked worktree: then it is the same one.
			const std::string_view common = take(out, '\n');
			_place.common.assign(common.starts_with('/') ? common : std::string_view{_place.git});
			if (!out.empty()) {
				_prefix.assign(out.substr(0, out.size() - 1));
				_stand_in = _stand_ins->find(_place);
				_stage = _stand_in.empty() ? stage::placed : stage::copied;
				return false;
			}
		}
	}
	if (ran && _stage == stage::copying) {
		_stand_in = _stand_ins->make(_place, outcome->out);
		if (!_stand_in.empty()) {
			_stage = stage::copied;
			return false;
		}
	}
	const bool good = ran && _stage == stage::looking && read(outcome->out);
	if (outcome != nullptr && !ran && _stage == stage::looking && outcome->signal == 0)
		_stand_ins->forget(_stand_in);
	_stage = good ? stage::known : stage::failed;
	_at = _now();
	if (outcome != nullptr && (outcome->timed_out || outcome->truncated)) {
		_slow = _directory;
		_rests_until = _at + k_rest;
	}
	return true;
}

void git_changes::command_boundary() noexcept {
	_outdated = _outdated || running();
	_stage = stage::none;
}

// `path` as it is named from the directory asked about.
void git_changes::add(std::string_view path, change one) {
	std::string_view left{_prefix};
	while (!left.empty()) {
		const std::string_view head = left.substr(0, left.find('/') + 1);
		if (head.empty() || path.substr(0, head.size()) != head)
			break;
		path.remove_prefix(head.size());
		left.remove_prefix(head.size());
	}
	one.at = static_cast<std::uint32_t>(_text.size());
	for (const char c : left)
		if (c == '/')
			_text.append("../");
	_text.append(path);
	if (_text.size() > one.at && _text.back() == '/') {
		_text.pop_back();
		one.kind = pager_kind::directory;
	}
	one.length = static_cast<std::uint32_t>(_text.size() - one.at);
	_changes.push_back(one);
}

// Porcelain v2 with `-z`: a record is some fields with a blank after each, then
// the path as it is, then a NUL.
bool git_changes::read(std::string_view output) {
	_changes.clear();
	_text.clear();
	_unborn = false;
	while (!output.empty()) {
		std::string_view record = take(output, '\0');
		const std::string_view what = take(record, ' ');
		change one;
		if (what == "#")
			_unborn |= record == "branch.oid (initial)";
		if (what == "#" || what == "!")
			continue;
		if (what == "?") {
			one.index = one.tree = '?';
			add(record, one);
			continue;
		}
		const bool conflict = what == "u";
		if (what != "1" && !conflict)
			return false;
		const std::string_view letters = take(record, ' ');
		const std::string_view module = take(record, ' ');
		if (letters.size() != 2 || module.empty())
			return false;
		one.index = conflict ? 'U' : letters[0];
		one.tree = conflict ? 'U' : letters[1];
		// The mode in the working tree: the third, or behind the three stages'.
		std::string_view mode;
		for (int i = conflict ? 4 : 3; i > 0; --i)
			mode = take(record, ' ');
		for (int i = conflict ? 3 : 2; i > 0; --i)
			(void)take(record, ' ');
		if (record.empty())
			return false;
		one.submodule = module.front() == 'S';
		one.kind = one.submodule      ? pager_kind::word
		           : mode == "100755" ? pager_kind::executable
		           : mode == "120000" ? pager_kind::symlink
		                              : pager_kind::file;
		add(record, one);
	}
	return true;
}

} // namespace lesh::ui
