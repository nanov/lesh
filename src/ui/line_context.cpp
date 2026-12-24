#include "ui/line_context.h"

#include "leshper/abi.h"
#include "substrate/assert.h"
#include "ui/completion.h"

#include <cstring>

namespace lesh::ui {

using syntax::cursor_facts;
using syntax::cursor_role;
using syntax::node;
using syntax::node_index;
using syntax::node_kind;
using syntax::tree;

namespace {

constexpr const char* kReactorName = "buffer_parse";

// A pool for `stands_for`: one command's words with its aliases in place.
constexpr std::size_t kAsideBytes = 32u * 1024u;

} // namespace

void word_list::push(std::string_view raw) {
	const auto at = static_cast<std::uint32_t>(arena.size());
	unquote_into(raw, arena);
	bounds.push_back(at);
	bounds.push_back(static_cast<std::uint32_t>(arena.size()) - at);
}

// ---------------------------------------------------------------------------
// The two slots
// ---------------------------------------------------------------------------

// THE TEXT IS THE KEY, and the options it was parsed under. Two generations may
// hold one text (a letter typed and taken back), and one generation two (an
// action's staged edit), so the number alone would answer wrongly; comparing a
// line costs a few nanoseconds.
bool line_context::holds(const slot& s, std::string_view text) const noexcept {
	return s.serial != 0 && s.options == _grammar.options && s.parsed->source() == text;
}

void line_context::parse_into(slot& s, std::string_view text) {
	// Every byte of the last tree goes before its arena is rewound: the blocks
	// that did not fit it are the tree's to free.
	s.serial = 0;
	s.located = false;
	s.parsed.reset();
	s.text.reset();
	s.pool.reset(s.mark);

	s.text.emplace(s.pool);
	char* const copy = text.empty() ? nullptr : s.text->take(text.size(), 1);
	if (copy != nullptr)
		std::memcpy(copy, text.data(), text.size());
	// The reactor's depth limit: this runs on a fiber's stack. A line deeper than
	// that is parsed down to the limit, and once more when it is accepted.
	s.parsed.emplace(syntax::parse(s.pool,
	                               copy == nullptr ? std::string_view{""}
	                                               : std::string_view{copy, text.size()},
	                               &_grammar, syntax::parse_context::reactor));
	s.options = _grammar.options;
	s.serial = _next_serial++;
	++_parses;
}

line_context::slot& line_context::slot_for(std::string_view text) {
	if (holds(_slots[_line], text))
		return _slots[_line];
	slot& other = _slots[_line ^ 1];
	if (!holds(other, text))
		parse_into(other, text);
	return other;
}

line_context::handle line_context::follow(std::string_view text, std::uint64_t generation) {
	const slot& now = slot_for(text);
	_line = &now == &_slots[0] ? 0 : 1;
	handle out;
	out._serial = now.serial;
	out._generation = generation;
	return out;
}

const tree& line_context::read(std::string_view text) { return *slot_for(text).parsed; }

line_context::place line_context::at(std::string_view text, std::size_t cursor) {
	slot& s = slot_for(text);
	if (!s.located || s.cursor != cursor) {
		s.facts = syntax::locate(*s.parsed, static_cast<std::uint32_t>(cursor));
		s.cursor = cursor;
		s.located = true;
	}
	return {*s.parsed, s.facts};
}

// ---------------------------------------------------------------------------
// The command
// ---------------------------------------------------------------------------

namespace {

// Calls `each(node)` for the words of `command` in front of token `stop`: its
// name and arguments, and the operands only a declaration takes (`local f=(`).
template <typename Each>
void for_each_word(const tree& t, const node& command, std::uint32_t stop, Each&& each) {
	if (command.kind == node_kind::conditional) {
		// `[[` is a command to a provider; its operators and operands are the
		// tokens inside, as they were typed.
		for (std::uint32_t i = command.first_token; i <= command.last_token && i < stop; ++i)
			if (t.token_at(i).kind == syntax::token_kind::word)
				each(t.text_of_token(t.token_at(i)));
		return;
	}
	for (std::uint32_t i = 0; i < command.children_count; ++i) {
		const node& child = t[t.child_of(command, i)];
		if (child.first_token >= stop)
			return;
		const bool operand = child.kind == node_kind::extended_assignment
		                     && (child.aux & syntax::extended_operand) != 0;
		if (child.kind == node_kind::word || operand)
			each(t.text_of_token(t.token_at(child.first_token)));
	}
}

// The first token a word at the cursor would come before.
std::uint32_t stop_of(const tree& t, const cursor_facts& at, const node& command) noexcept {
	if (at.token != syntax::no_token)
		return at.token;
	std::uint32_t stop = command.first_token;
	while (stop <= command.last_token && t.token_at(stop).offset < at.word.offset)
		++stop;
	return stop;
}

} // namespace

void line_context::words_before(const tree& t, const cursor_facts& at, word_list& into) {
	into.clear();
	if (at.command == syntax::no_node)
		return;
	const node& command = t[at.command];
	for_each_word(t, command, stop_of(t, at, command),
	              [&](std::string_view word) { into.push(word); });
}

void line_context::words_of(const tree& t, const node& command, word_list& into) {
	into.clear();
	for_each_word(t, command, syntax::no_token, [&](std::string_view word) { into.push(word); });
}

std::string_view line_context::typed_command(const tree& t, const cursor_facts& at) noexcept {
	if (at.command == syntax::no_node)
		return {};
	const node& command = t[at.command];
	for (std::uint32_t i = 0; i < command.children_count; ++i) {
		const node& child = t[t.child_of(command, i)];
		if (child.kind == node_kind::word
		    && static_cast<syntax::word_role>(child.aux) == syntax::word_role::command_name)
			return t.text_of(child);
	}
	return {};
}

bool line_context::stands_for(const place& from, const syntax::alias_source& aliases,
                              cursor_role& role, word_list& words) {
	const std::string_view name = typed_command(from.tree, from.facts);
	if (name.empty())
		return false;
	std::string_view value;
	// A GLOBAL ALIAS MAY STAND ANYWHERE, so with one defined the whole command is
	// read; without, its name decides.
	if (!aliases.lookup_alias(name, value) && !aliases.has_global_aliases())
		return false;

	// From the name on: what stands in front of it (`A=1`, `>f`) is none of its
	// words, and the name is where a command begins with or without it.
	const auto begin = static_cast<std::size_t>(name.data() - from.tree.source().data());
	const std::string_view typed =
		from.tree.source().substr(begin, from.facts.word.offset - begin);
	if (!_aside)
		_aside.emplace(kAsideBytes);
	char* const mark = _aside->at();
	bool substituted = false;
	{
		const tree expanded =
			syntax::parse(*_aside, typed, &aliases, syntax::parse_context::reactor);
		substituted = expanded.region_count() != 0;
		if (substituted) {
			const cursor_facts at = syntax::locate_after(expanded);
			role = at.role;
			words.clear();
			if (at.command != syntax::no_node)
				for_each_word(expanded, expanded[at.command], syntax::no_token,
				              [&](std::string_view word) { words.push(word); });
		}
	}
	_aside->reset(mark);
	return substituted;
}

// ---------------------------------------------------------------------------
// The reactor
// ---------------------------------------------------------------------------

std::int32_t line_context::react(lesh_request* request, void* userdata) {
	line_context& self = *static_cast<line_context*>(userdata);
	std::size_t length = 0;
	std::int32_t status = lesh_request_buffer_length(request, &length);
	if (status != LESH_OK)
		return status;
	self._arriving.resize(length);
	if (length != 0) {
		status = lesh_request_buffer(request, self._arriving.data(), length, &length);
		if (status != LESH_OK)
			return status;
	}
	std::uint64_t generation = 0;
	(void)lesh_request_generation(request, &generation);
	const handle line = self.follow(self._arriving, generation);
	// By index: a subscriber may take itself off the list.
	for (std::size_t i = 0; i < self._subscribers.size(); ++i)
		self._subscribers[i].ready(self._subscribers[i].userdata, self, line);
	return LESH_OK;
}

void line_context::subscribe(void* userdata, ready_fn ready) {
	for (subscriber& one : _subscribers) {
		if (one.userdata != userdata)
			continue;
		one.ready = ready;
		return;
	}
	_subscribers.push_back({userdata, ready});
	settle();
}

void line_context::unsubscribe(void* userdata) noexcept {
	for (std::size_t i = 0; i < _subscribers.size(); ++i) {
		if (_subscribers[i].userdata != userdata)
			continue;
		_subscribers.erase(_subscribers.begin() + static_cast<std::ptrdiff_t>(i));
		break;
	}
	settle();
}

void line_context::attach(lesh_registry* registry) {
	if (registry == _registry)
		return;
	if (_registered)
		(void)lesh_reactor_unregister(_registry, kReactorName);
	_registered = false;
	_registry = registry;
	settle();
}

void line_context::settle() {
	const bool wanted = _registry != nullptr && !_subscribers.empty();
	if (wanted == _registered)
		return;
	_registered = wanted;
	if (wanted)
		(void)lesh_reactor_register(_registry, kReactorName, LESH_EVENT_BUFFER_CHANGED,
		                            &line_context::react, this);
	else
		(void)lesh_reactor_unregister(_registry, kReactorName);
}

} // namespace lesh::ui
