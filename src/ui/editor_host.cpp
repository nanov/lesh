#include "ui/editor_host.h"

#include "leshper/abi.h"
#include "ui/directory_cache.h"
#include "ui/history/directories.h"

#include <sys/stat.h>
#include <unistd.h>

#include <cstddef>
#include <cstring>
#include <ctime>
#include <optional>
#include <string_view>
#include <utility>

namespace lesh::ui {

namespace {

// The C numbers and the C++ enumerators are one space, and this is what keeps
// them one. A reordered enum would otherwise repaint every command name in the
// wrong colour and compile silently. The assertions were `registry.cpp`'s until
// #168 Phase B took `command_kind` out of leshper; they travelled with the enum,
// because the side that owns the names is the side that has to keep them
// agreeing with the numbers.
static_assert(static_cast<std::uint32_t>(command_kind::unknown) == LESH_COMMAND_UNKNOWN);
static_assert(static_cast<std::uint32_t>(command_kind::external) == LESH_COMMAND_EXTERNAL);
static_assert(static_cast<std::uint32_t>(command_kind::builtin) == LESH_COMMAND_BUILTIN);
static_assert(static_cast<std::uint32_t>(command_kind::function) == LESH_COMMAND_FUNCTION);
static_assert(static_cast<std::uint32_t>(command_kind::alias) == LESH_COMMAND_ALIAS);

// Longer than any PATH_MAX this runs on. A candidate that would not fit is
// DECLINED rather than truncated, because a truncated path names a different
// file - and answering about a different file is worse than not answering.
constexpr std::size_t kPathBytes = 4096;

// Moved here verbatim from builtin_reactors.cpp, where it was the highlighter's
// private getenv-based guess (#124).
//
// access(X_OK) alone says yes for a DIRECTORY, so `echo /tmp` would paint as a
// command. The mode test is what makes the answer mean "this is a thing exec
// would run".
bool is_executable_file(const char* path) noexcept {
	struct stat info;
	if (::stat(path, &info) != 0)
		return false;
	if (!S_ISREG(info.st_mode))
		return false;
	return ::access(path, X_OK) == 0;
}

// One stat per directory in `path`, in order, first hit wins - the search the
// shell itself would do (POSIX 2.9.1.1).
bool resolves_on_path(std::string_view path, std::string_view name) noexcept {
	char candidate[kPathBytes];
	std::string_view rest = path;
	for (;;) {
		const std::size_t colon = rest.find(':');
		std::string_view dir = colon == std::string_view::npos ? rest : rest.substr(0, colon);
		// POSIX: an empty PATH element means the current directory.
		if (dir.empty())
			dir = std::string_view{"."};
		if (dir.size() + name.size() + 2 <= sizeof(candidate)) {
			std::memcpy(candidate, dir.data(), dir.size());
			candidate[dir.size()] = '/';
			std::memcpy(candidate + dir.size() + 1, name.data(), name.size());
			candidate[dir.size() + 1 + name.size()] = '\0';
			if (is_executable_file(candidate))
				return true;
		}
		if (colon == std::string_view::npos)
			break;
		rest.remove_prefix(colon + 1);
	}
	return false;
}

// A name with a slash is a PATHNAME, not a lookup: POSIX 2.9.1.1 sends it
// straight to the filesystem, past every table. `./configure` is not shadowed by
// an alias called `./configure`, and could not be - no table can hold that name.
bool names_a_pathname(std::string_view name) noexcept {
	return name.find('/') != std::string_view::npos;
}

bool resolves_as_pathname(std::string_view name) noexcept {
	char candidate[kPathBytes];
	if (name.size() >= sizeof(candidate))
		return false;
	std::memcpy(candidate, name.data(), name.size());
	candidate[name.size()] = '\0';
	return is_executable_file(candidate);
}

} // namespace

command_kind classify_command_name(const shell_knowledge& shell, std::string_view name,
                                   directory_cache* directories) {
	if (!names_a_pathname(name)) {
		const command_kind known = shell.classify(name);
		if (known != command_kind::unknown)
			return known;
	} else {
		return resolves_as_pathname(name) ? command_kind::external : command_kind::unknown;
	}
	std::string_view path;
	if (!shell.path(path))
		return command_kind::unknown;
	if (directories != nullptr)
		return directories->path_has_command(path, name) ? command_kind::external
		                                                 : command_kind::unknown;
	return resolves_on_path(path, name) ? command_kind::external : command_kind::unknown;
}

std::uint32_t editor_host::classify_command(std::string_view name) const {
	// No shell attached. `unknown` and not a guess: a `$PATH` sweep with no
	// tables in front of it would paint `ll` as external the moment something on
	// the path happened to be called that, and the caller who ignores a status
	// reads the harmless answer.
	if (_knowledge == nullptr)
		return LESH_COMMAND_UNKNOWN;
	const command_kind kind = classify_command_name(*_knowledge, name, _directories);
	if (kind == command_kind::external || kind == command_kind::unknown)
		remember(name, static_cast<std::uint32_t>(kind));
	return static_cast<std::uint32_t>(kind);
}

void editor_host::remember(std::string_view name, std::uint32_t kind) const noexcept {
	if (name.size() > sizeof(told::name))
		return;
	std::size_t at = 0;
	while (at < _told_count && std::string_view{_told[at].name, _told[at].length} != name)
		++at;
	// Out of its place and to the end, or over the oldest.
	if (at == _told_count) {
		if (_told_count < kTold)
			++_told_count;
		else
			at = 0;
	}
	for (; at + 1 < _told_count; ++at)
		_told[at] = _told[at + 1];
	told& last = _told[at];
	last.kind = kind;
	last.length = static_cast<std::uint16_t>(name.size());
	std::memcpy(last.name, name.data(), name.size());
}

local_paths& editor_host::local() const {
	if (!std::exchange(_local_read, true))
		_local.refresh();
	return _local;
}

bool editor_host::classify_command_at_once(std::string_view name, std::uint32_t& kind) const {
	kind = LESH_COMMAND_UNKNOWN;
	if (_knowledge == nullptr)
		return true;
	std::optional<bool> found;
	if (names_a_pathname(name)) {
		if (local().reaches(name, logical_pwd()))
			found = resolves_as_pathname(name);
	} else {
		kind = static_cast<std::uint32_t>(_knowledge->classify(name));
		std::string_view path;
		if (kind != LESH_COMMAND_UNKNOWN || !_knowledge->path(path))
			return true;
		if (_directories == nullptr)
			found = resolves_on_path(path, name);
		else
			found = _directories->path_has_command_at_once(path, name, local(), logical_pwd());
	}
	if (found.has_value()) {
		kind = *found ? LESH_COMMAND_EXTERNAL : LESH_COMMAND_UNKNOWN;
		return true;
	}
	for (std::size_t at = 0; at < _told_count; ++at) {
		if (std::string_view{_told[at].name, _told[at].length} == name) {
			kind = _told[at].kind;
			return true;
		}
	}
	return false;
}

void editor_host::word_begins(std::string_view line, std::size_t cursor) {
	if (_completion != nullptr)
		_completion->word_begins(line, cursor);
}

bool editor_host::carry_out(const leshper::want_completion& what,
                            leshper::completion_candidates& answer) {
	if (_completion == nullptr)
		return false;

	completion_query query;
	// Borrowed from the effect, which borrowed it from the staging area of the
	// action that asked - alive for the whole of this call. An empty buffer with
	// a null pointer is a legal question and `string_view{nullptr, 0}` is not, so
	// the empty case is spelled out.
	query.buffer = what.buffer == nullptr ? std::string_view{}
	                                      : std::string_view{what.buffer, what.length};
	query.cursor = what.cursor;
	query.settings = what.settings;
	query.popup = what.popup;
	query.automatic = what.automatic;
	query.follows = what.follows;
	query.held = what.held;
	query.open = what.open;
	query.waits = what.waits;
	_completion->complete(query, _answer);
	answer.serial = ++_answer_serial;
	if (what.follows) {
		// ROOM FOR THE KEYS THAT FILTER IT (#457), taken here so they take none:
		// every row, and the spans a longer word gives them - one each, but for
		// a subsequence's, which has at most one a letter.
		_refiltered.rows.reserve(_answer.candidates.size());
		_refiltered.spans.reserve(_answer.candidates.size() + 2 * _answer.spans.size());
	}

	answer.waiting = _answer.waiting;
	answer.computed_against = what.computed_against;
	answer.items = _answer.candidates.empty() ? nullptr : _answer.candidates.data();
	answer.count = _answer.candidates.size();
	answer.replace_from = _answer.replace_from;
	answer.replace_to = _answer.replace_to;
	// A popup's answer carries its spans; an empty vector's `data()` may be
	// null, so the flag says whether there are any to ask for.
	static constexpr leshper::panel_span none{};
	answer.spans = !_answer.has_spans ? nullptr
	                                  : _answer.spans.empty() ? &none : _answer.spans.data();
	answer.descriptions = _answer.descriptions.empty() ? nullptr : _answer.descriptions.data();
	answer.descriptions_size = _answer.descriptions.size();
	answer.link_directory = _answer.link_directory.empty() ? nullptr : _answer.link_directory.data();
	answer.link_directory_size = _answer.link_directory.size();
	return true;
}

leshper::refiltered_candidates editor_host::carry_out(const leshper::want_refilter& what) {
	using leshper::refiltered_candidates;
	refiltered_candidates answer;
	if (_completion == nullptr || what.serial != _answer_serial || what.buffer == nullptr)
		return answer;
	completion_query query;
	query.buffer = std::string_view{what.buffer, what.length};
	query.cursor = what.cursor;
	query.settings = what.settings;
	query.popup = true;
	query.automatic = true;
	query.follows = true;
	switch (_completion->refilter(query, _answer, _refiltered)) {
		case completion_refilter::verdict::later: return answer;
		case completion_refilter::verdict::at_once:
			answer.what = refiltered_candidates::verdict::at_once;
			return answer;
		case completion_refilter::verdict::rows: break;
	}
	answer.what = refiltered_candidates::verdict::rows;
	answer.rows = _refiltered.rows.data();
	answer.count = _refiltered.rows.size();
	answer.spans = _refiltered.spans.data();
	answer.span_count = _refiltered.spans.size();
	return answer;
}

bool editor_host::carry_out(const leshper::want_history& what, leshper::history_entry& answer) {
	if (_history == nullptr || what.index == 0)
		return false;
	// A NEW WALK TAKES A NEW SNAPSHOT, and only a new walk does. A question that
	// is not fresh but finds no walk held - the session dropped it at accept and
	// the editor's walk outlived the line - opens one too, rather than answering
	// nothing for a key that obviously meant something.
	// THE QUERY ARRIVES ONCE (#374), on the fresh question, and is kept here
	// beside the cursor opened for it: a walk reopened without a fresh question
	// is the same walk, queried the same way.
	if (what.fresh)
		_walk_query.assign(what.query);
	// A query walk is also over when a Ctrl-R refreshed the index under it: its
	// texts may have moved, so it is reopened, and `_walked` with it.
	const bool held = _walk_query.empty() ? _walk != nullptr : _picker.walk_open();
	if (what.fresh || !held) {
		_walked.clear();
		_walk.reset();
		_picker.end_walk();
		// Up with text (#378) walks Ctrl-R's kept index, ordered for the query
		// and against the logical `$PWD` read here, once per walk.
		if (_walk_query.empty())
			_walk = _history->open_cursor();
		else
			_picker.open_walk(*_history, logical_pwd(), std::string_view{_walk_query});
	}
	// PULL ONLY WHAT THE INDEX NEEDS. An Up asks for one more than it has; a
	// Down asks for one it already holds and pulls nothing.
	std::string_view entry;
	while (_walked.size() < what.index) {
		const bool more = _walk ? _walk->next(entry) : _picker.walk_next(entry);
		if (!more)
			return false;
		_walked.push_back(entry);
	}
	const std::string_view found = _walked[what.index - 1];
	answer.computed_against = what.computed_against;
	answer.text = found.data();
	answer.length = found.size();
	return true;
}

std::string_view editor_host::logical_pwd() const {
	std::string_view pwd;
	if (_knowledge == nullptr || !_knowledge->variable("PWD", pwd))
		return {};
	return pwd;
}

void editor_host::end_history_walk() noexcept {
	_walk.reset();
	_walked.clear();
	// And the picker's sessions, for the same reason: a line ended under them.
	// The index itself is kept (#378) - it borrows nothing from the history -
	// and the next walk or Ctrl-R refreshes it.
	_picker.end_walk();
	_picker.close();
}

bool editor_host::carry_out(const leshper::want_picker& what, leshper::picker_rows& answer) {
	if (what.source == LESH_PICKER_DIRECTORIES)
		return answer_directories(what, answer);
	if (what.source != LESH_PICKER_HISTORY || _history == nullptr)
		return false;
	if (what.closing) {
		_picker.close();
		return true;
	}
	// A NEW PICKER SEES THE HISTORY AS IT IS NOW, and only a new one does - the
	// rule Up's walk follows. Its open refreshes the kept index (#378): nothing
	// when nothing changed, this session's new commands folded in, a rebuild
	// otherwise. A question that finds none held (the line ended under an open
	// picker, or a query walk's refresh changed the index) opens one rather than
	// answering nothing.
	if (what.fresh || !_picker.is_open())
		_picker.open(*_history, logical_pwd());
	_picker.answer(std::string_view{what.query == nullptr ? "" : what.query, what.query_length},
	               what.filter, what.first, what.count, answer, what.facts,
	               what.facts == 0 ? 0 : static_cast<std::int64_t>(std::time(nullptr)));
	answer.computed_against = what.computed_against;
	return true;
}

// `zi`'s source (#251). One filter, so the asked one is ignored and 0 is
// answered: Ctrl-R in a `zi` picker asks for the next and stays where it is.
bool editor_host::answer_directories(const leshper::want_picker& what,
                                     leshper::picker_rows& answer) {
	if (_visited == nullptr)
		return false;
	if (what.closing) {
		if (what.accepted)
			_directory_picker.accept(what.first);
		_directory_picker.close();
		return true;
	}
	if (what.fresh || !_directory_picker.is_open())
		_directory_picker.open(*_visited, static_cast<std::uint64_t>(std::time(nullptr)));
	_directory_picker.answer(
		std::string_view{what.query == nullptr ? "" : what.query, what.query_length},
		what.first, what.count, answer);
	answer.computed_against = what.computed_against;
	return true;
}

} // namespace lesh::ui
