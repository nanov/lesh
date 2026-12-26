#include "ui/function_completion.h"

#include "runtime/executor.h"
#include "runtime/shell_completion.h"
#include "ui/completion.h"

#include <algorithm>

namespace lesh::ui {

using place = completion_question::place;

function_completions::function_completions(runtime::shell_state& state,
                                           runtime::tree_walking_executor& executor) noexcept
	: _state(state), _executor(executor) {}

function_completions::~function_completions() = default;

completion_question function_completions::question() const noexcept {
	return {std::string_view{_line}.substr(_begin, _end - _begin), _cursor - _begin,
	        static_cast<place>(_place)};
}

bool function_completions::covers(std::string_view line, std::size_t cursor) const noexcept {
	const std::string_view asked{_line};
	const std::size_t word = _begin + _reply.from;
	const std::string_view typed = asked.substr(word, _cursor - word);
	if (cursor <= _cursor || line.substr(0, word) != asked.substr(0, word)
	    || line.substr(cursor) != asked.substr(_cursor)
	    || !line.substr(word, cursor - word).starts_with(typed))
		return false;
	if (_reply.matches.empty())
		return _reply.then != completion_reply::otherwise::nothing;  // the other sources'
	// Not the inside of a directory that went in whole.
	tl::small_string now;
	unquote_into(line.substr(word, cursor - word), now);
	for (std::size_t i = 0; i < _reply.matches.size(); ++i)
		if (_reply[i].starts_with(now))
			return true;
	return false;
}

function_completions::says function_completions::ask(const completion_query& query,
                                                     const line_context::place& at) {
	// Nobody registered anything: this is all it costs.
	if (_state.bash_tables_or_null() == nullptr)
		return says::nothing;
	const std::string_view line = query.buffer;
	const std::size_t cursor = std::min(query.cursor, line.size());
	const bool waited = query.waits == source_patience::waited;
	// Before the registration, which the function may have taken away.
	if (waited && line == std::string_view{_line} && cursor == _cursor)
		return _answered ? says::answered : says::nothing;
	if (!waited && !query.open)
		_answered = false;  // a new question

	std::size_t begin = 0, end = 0;
	place where = place::empty_line;
	const std::string_view name = line_context::typed_command(at.tree, at.facts);
	if (at.facts.role == syntax::cursor_role::argument && !name.empty()) {
		where = place::argument;
		begin = static_cast<std::size_t>(name.data() - at.tree.source().data());
	} else if (at.facts.role == syntax::cursor_role::command_name && at.facts.word.length != 0) {
		where = place::command_name;
		begin = at.facts.word.offset;
	} else if (!line.empty()) {
		return says::nothing;
	}
	if (where != place::empty_line) {
		end = std::max<std::size_t>(cursor, at.facts.word.offset + at.facts.word.length);
		if (at.facts.command != syntax::no_node) {
			const auto& last = at.tree.token_at(at.tree[at.facts.command].last_token);
			end = std::max<std::size_t>(end, last.offset + last.length);
		}
	}
	const completion_question now{line.substr(begin, end - begin), cursor - begin, where};
	if (cursor < begin || !runtime::completion_registered(_state, now))
		return says::nothing;

	if (query.waits == source_patience::none)
		return says::nothing;  // whoever asks could not be asked again
	// Only a key that asks runs it. The Tab put in what the matches have in
	// common, and lists them; a letter typed into the open list picks from what
	// the function said, and closes the list where that is not enough.
	if (waited || query.open)
		return _answered && covers(line, cursor) ? says::answered : says::left_to_key;
	if (query.automatic)
		return says::left_to_key;
	_line.assign(line);
	_cursor = cursor;
	_begin = begin;
	_end = end;
	_place = static_cast<std::uint8_t>(where);
	return says::run_first;
}

bool function_completions::run() {
	_executor.complete_at_prompt(question(), _reply);
	_answered = true;
	return !_reply.interrupted;
}

} // namespace lesh::ui
