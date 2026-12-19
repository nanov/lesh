#include "ui/directory_picker.h"

#include "ui/history/directories.h"
#include "leshtl/small_string.h"

#include <algorithm>
#include <cstdint>
#include <span>

namespace lesh::ui {

namespace {

constexpr char fold(char byte) noexcept {
	return byte >= 'A' && byte <= 'Z' ? static_cast<char>(byte - 'A' + 'a') : byte;
}

// zoxide splits its keywords on whitespace; so does the picker's query.
constexpr bool is_space(char byte) noexcept {
	return byte == ' ' || byte == '\t';
}

} // namespace

void directory_picker::open(history::directory_store& store, std::uint64_t now) {
	close();
	history::directory_query question;
	question.now = now;
	question.existing_only = true;
	store.query(question, [&](std::string_view path, double) {
		if (path.size() > UINT32_MAX - _paths.size() - 1)
			return false;
		const auto offset = static_cast<std::uint32_t>(_paths.size());
		_paths.append(path);
		_paths.push_back('\0');
		_folded.append(path);
		_folded.push_back('\0');
		for (std::size_t at = offset; at < offset + path.size(); ++at)
			_folded[at] = fold(_folded[at]);
		_entries.push_back(entry{offset, static_cast<std::uint32_t>(path.size())});
		return true;
	});
	_open = true;
	_matched = false;
	_checked = 0;
}

void directory_picker::close() noexcept {
	_open = false;
	_paths.clear();
	_folded.clear();
	_entries.clear();
	_query.clear();
	_matched = false;
	_word_count = 0;
	_matches.clear();
}

void directory_picker::parse(std::string_view query) {
	_word_count = 0;
	std::size_t at = 0;
	while (at < query.size()) {
		while (at < query.size() && is_space(query[at]))
			++at;
		const std::size_t start = at;
		while (at < query.size() && !is_space(query[at]))
			++at;
		if (at == start)
			break;
		if (_word_count == _words.size())
			_words.emplace_back();
		tl::small_string& word = _words[_word_count++];
		word.clear();
		for (std::size_t i = start; i < at; ++i)
			word.push_back(fold(query[i]));
	}
}

void directory_picker::rematch() {
	_matches.clear();
	const std::span<const tl::small_string> words{_words.data(), _word_count};
	for (std::size_t index = 0; index < _entries.size(); ++index) {
		const entry& one = _entries[index];
		if (history::matches_keywords(std::string_view{_folded.data() + one.offset, one.length},
		                              words))
			_matches.push_back(static_cast<std::uint32_t>(index));
	}
	_checked += _entries.size();
}

void directory_picker::answer(std::string_view query, std::size_t first, std::size_t count,
                              leshper::picker_rows& answer) {
	// A question that only moves the window asks the same query again; the
	// matches stand.
	if (!_matched || query != _query) {
		_query.assign(query);
		parse(query);
		rematch();
		_matched = true;
	}

	if (_starts.size() < _word_count)
		_starts.resize(_word_count);
	_rows.clear();
	_spans.clear();
	_row_spans.clear();
	const std::span<const tl::small_string> words{_words.data(), _word_count};
	for (std::size_t at = first; at < _matches.size() && at < first + count; ++at) {
		const entry& one = _entries[_matches[at]];
		_row_spans.push_back(_spans.size());
		// Where each word matched, by the rule that matched it: the words are in
		// order and each lies wholly before the next, so the spans are sorted and
		// disjoint as the renderer wants them.
		if (history::matches_keywords(
				std::string_view{_folded.data() + one.offset, one.length}, words,
				std::span<std::size_t>{_starts.data(), _word_count}))
			for (std::size_t w = 0; w < _word_count; ++w)
				_spans.push_back(leshper::picker_span{
					static_cast<std::uint32_t>(_starts[w]),
					static_cast<std::uint32_t>(_starts[w] + _words[w].size())});
		_rows.push_back(leshper::picker_row_view{_paths.data() + one.offset, one.length,
		                                         nullptr, 0});
	}
	// The span pointers last: `_spans` may have moved while it grew.
	for (std::size_t row = 0; row < _rows.size(); ++row) {
		const std::size_t from = _row_spans[row];
		const std::size_t to = row + 1 < _rows.size() ? _row_spans[row + 1] : _spans.size();
		_rows[row].spans = to > from ? _spans.data() + from : nullptr;
		_rows[row].span_count = to - from;
	}

	answer.filter = 0;
	answer.label = k_label.data();
	answer.label_length = k_label.size();
	answer.total = _matches.size();
	answer.rows = _rows.data();
	answer.row_count = _rows.size();
}

void directory_picker::accept(std::size_t index) {
	if (index >= _matches.size())
		return;
	const entry& one = _entries[_matches[index]];
	_choice.assign(_paths.data() + one.offset, one.length);
	_chosen = true;
}

bool directory_picker::take_choice(tl::small_string& out) {
	if (!_chosen)
		return false;
	_chosen = false;
	out.assign(_choice);
	return true;
}

} // namespace lesh::ui
