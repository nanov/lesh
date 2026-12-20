#include "ui/history_picker.h"
#include "leshtl/vector.h"

#include <algorithm>
#include <cstdint>
#include <cstring>

namespace lesh::ui {

namespace {

// The header's words for the three filters. The editor draws whatever the host
// says here, which is what keeps "global" and "directory" history knowledge.
constexpr std::string_view k_labels[history_picker::filter_count] = {
	"history · global",
	"history · session",
	"history · directory",
};

// Matched spans drawn per row at most. A row with more occurrences than this is
// still a match - the rest are simply not highlighted - so a pathological entry
// costs a bounded amount (the searcher's `max_ranges` rule).
constexpr std::size_t k_spans_per_row = 32;

constexpr char lower(char byte) noexcept {
	return byte >= 'A' && byte <= 'Z' ? static_cast<char>(byte - 'A' + 'a') : byte;
}

void lower_into(std::string_view text, char* out) noexcept {
	for (std::size_t at = 0; at < text.size(); ++at)
		out[at] = lower(text[at]);
}

// `needle` in `[hay, hay + length)`, or null. `memchr` finds the candidates -
// it is the vectorised primitive every libc has - and `memcmp` confirms them.
// Not `memmem`: it is not declared on every platform this builds on without
// feature macros, and for the short needles a query has, this is as fast.
const char* find_bytes(const char* hay, std::size_t length, std::string_view needle) noexcept {
	if (needle.empty())
		return hay;
	if (needle.size() > length)
		return nullptr;
	const char first = needle.front();
	const std::size_t rest = needle.size() - 1;
	const char* const last = hay + (length - needle.size());
	const char* at = hay;
	while (at <= last) {
		const void* found =
			std::memchr(at, static_cast<unsigned char>(first), static_cast<std::size_t>(last - at) + 1);
		if (found == nullptr)
			return nullptr;
		const char* candidate = static_cast<const char*>(found);
		if (rest == 0 || std::memcmp(candidate + 1, needle.data() + 1, rest) == 0)
			return candidate;
		at = candidate + 1;
	}
	return nullptr;
}

bool contains(std::string_view hay, std::string_view needle) noexcept {
	return find_bytes(hay.data(), hay.size(), needle) != nullptr;
}

} // namespace

void history_picker::open(const history_source& source, std::string_view pwd) {
	close();
	_cursor = source.open_cursor();
	_checked = 0;
	_scans = 0;
	if (!_cursor) {
		reset_levels(global);
		return;
	}

	// THE ONE WALK of this picker session. Rank order in, rank order kept: the
	// arena IS the list a query filters, so nothing downstream ever sorts.
	history_cursor::item one;
	bool own_run = true;
	while (_cursor->next_item(one)) {
		if (one.text.size() > UINT32_MAX - _arena.size() - 1)
			break;   // a 4 GiB history is not one this index holds
		const auto index = static_cast<std::uint32_t>(_entries.size());
		const auto offset = static_cast<std::uint32_t>(_arena.size());
		_arena.resize(_arena.size() + one.text.size() + 1);
		lower_into(one.text, _arena.data() + offset);
		_arena[offset + one.text.size()] = '\0';
		_entries.push_back(entry{offset, static_cast<std::uint32_t>(one.text.size()),
		                         one.text.data()});
		// The own tiers come first in the walk, so "this session" is a PREFIX of
		// the arena. An own entry after another session's cannot happen in the
		// store's order; if a provider yields one, it is ranked, and found by
		// the global filter, but the session filter is the prefix.
		if (own_run && one.own)
			++_own_prefix;
		else
			own_run = false;
		if (!pwd.empty() && one.cwd == pwd)
			_here.push_back(index);
	}
	reset_levels(global);
}

void history_picker::close() noexcept {
	_cursor.reset();
	_arena.clear();
	_entries.clear();
	_own_prefix = 0;
	_here.clear();
	_depth = 0;
	_walk_query.clear();
	_walk_hits.clear();
	_walk_tiers.clear();
	_walk_order.clear();
	_walk_at = 0;
	_walk_seen.clear();
}

// ---------------------------------------------------------------------------
// The base sets and the levels
// ---------------------------------------------------------------------------

std::size_t history_picker::base_size() const noexcept {
	switch (_filter) {
		case session:
			return _own_prefix;
		case directory:
			return _here.size();
		default:
			return _entries.size();
	}
}

std::uint32_t history_picker::base_at(std::size_t at) const noexcept {
	return _filter == directory ? _here[at] : static_cast<std::uint32_t>(at);
}

std::size_t history_picker::level_size(const level& one) const noexcept {
	return one.whole_base ? base_size() : one.matches.size();
}

std::uint32_t history_picker::level_at(const level& one, std::size_t at) const noexcept {
	return one.whole_base ? base_at(at) : one.matches[at];
}

void history_picker::reset_levels(std::uint32_t which) {
	_filter = which;
	if (_levels.empty())
		_levels.emplace_back();
	level& base = _levels.front();
	base.query.clear();
	base.matches.clear();
	base.whole_base = true;
	base.words = 0;
	_depth = 1;
}

// ---------------------------------------------------------------------------
// Matching
// ---------------------------------------------------------------------------

void history_picker::parse(std::string_view query) {
	_query_lowered.resize(query.size());
	lower_into(query, _query_lowered.data());
	_words.clear();
	_anchor = 0;
	std::size_t at = 0;
	while (at < query.size()) {
		while (at < query.size() && query[at] == ' ')
			++at;
		const std::size_t start = at;
		while (at < query.size() && query[at] != ' ')
			++at;
		if (at == start)
			break;
		word one;
		one.raw = query.substr(start, at - start);
		one.lowered = std::string_view{_query_lowered}.substr(start, at - start);
		one.sensitive = std::any_of(one.raw.begin(), one.raw.end(),
		                            [](char byte) { return byte >= 'A' && byte <= 'Z'; });
		// The arena scan looks for the LONGEST word: the fewer the candidate
		// hits, the fewer entries are checked one at a time.
		if (_words.empty() || one.raw.size() > _words[_anchor].raw.size())
			_anchor = _words.size();
		_words.push_back(one);
	}
}

// The whole query as one word, spaces and all: Up's text is a line's start,
// not a set of words. Smart case over all of it.
void history_picker::parse_whole(std::string_view query) {
	_query_lowered.resize(query.size());
	lower_into(query, _query_lowered.data());
	_words.clear();
	_anchor = 0;
	word one;
	one.raw = query;
	one.lowered = std::string_view{_query_lowered};
	one.sensitive = std::any_of(query.begin(), query.end(),
	                            [](char byte) { return byte >= 'A' && byte <= 'Z'; });
	_words.push_back(one);
}

// Words before `from_word` are already known to match (the parent level's), and
// `known` is one already found in this entry - the arena scan's anchor - so
// neither is looked for twice.
bool history_picker::entry_matches(std::uint32_t index, std::size_t from_word, std::size_t known) {
	++_checked;
	const entry& one = _entries[index];
	const std::string_view folded{_arena.data() + one.lowered, one.length};
	const std::string_view raw{one.text, one.length};
	for (std::size_t at = from_word; at < _words.size(); ++at) {
		if (at == known)
			continue;
		const word& each = _words[at];
		if (!(each.sensitive ? contains(raw, each.raw) : contains(folded, each.lowered)))
			return false;
	}
	return true;
}

// Every entry of `[from, to)` - contiguous in the arena - that matches, in rank
// order. ONE `find_bytes` over the arena per candidate, for the longest word's
// folded bytes: a hit names its entry by offset, the entry is checked whole,
// and the scan resumes past it. An entry with no hit is never looked at.
void history_picker::scan_range(std::uint32_t from, std::uint32_t to,
                                tl::vector<std::uint32_t>& into) {
	if (from >= to)
		return;
	++_scans;
	const std::string_view anchor = _words[_anchor].lowered;
	// A folded hit proves a folded word; a sensitive one is still checked raw.
	const std::size_t known = _words[_anchor].sensitive ? SIZE_MAX : _anchor;
	const char* const base = _arena.data();
	std::size_t at = _entries[from].lowered;
	const std::size_t end = static_cast<std::size_t>(_entries[to - 1].lowered) + _entries[to - 1].length;
	std::uint32_t index = from;
	while (at < end) {
		const char* hit = find_bytes(base + at, end - at, anchor);
		if (hit == nullptr)
			break;
		const auto offset = static_cast<std::uint32_t>(hit - base);
		// The entry holding the hit: the last one starting at or before it. A
		// broad word hits the very next entry, so a few steps forward first and
		// a binary search only past them.
		std::uint32_t step = 0;
		while (step < 8 && index + 1 < to && _entries[index + 1].lowered <= offset) {
			++index;
			++step;
		}
		if (step == 8) {
			const auto past = std::upper_bound(
				_entries.begin() + index, _entries.begin() + to, offset,
				[](std::uint32_t value, const entry& one) { return value < one.lowered; });
			index = static_cast<std::uint32_t>((past - _entries.begin()) - 1);
		}
		if (entry_matches(index, 0, known))
			into.push_back(index);
		at = static_cast<std::size_t>(_entries[index].lowered) + _entries[index].length + 1;
		++index;
		if (index >= to)
			break;
	}
}

void history_picker::narrow(const level& from, std::size_t from_word,
                            tl::vector<std::uint32_t>& into) {
	const std::size_t count = level_size(from);
	for (std::size_t at = 0; at < count; ++at) {
		const std::uint32_t index = level_at(from, at);
		if (entry_matches(index, from_word))
			into.push_back(index);
	}
}

const history_picker::level& history_picker::level_for(std::string_view query) {
	// BACK UP to the deepest level this query extends. Backspace lands exactly on
	// a level already computed; an edit in the middle lands on the common prefix.
	while (_depth > 1 && !query.starts_with(_levels[_depth - 1].query))
		--_depth;
	if (_levels[_depth - 1].query == query)
		return _levels[_depth - 1];

	parse(query);
	if (_depth == _levels.size())
		_levels.emplace_back();
	level& made = _levels[_depth];
	const level& parent = _levels[_depth - 1];
	made.query.assign(query);
	made.matches.clear();
	made.whole_base = false;
	made.words = _words.size();

	if (_words.empty()) {
		// Blanks only: no constraint, the parent's set exactly.
		made.whole_base = parent.whole_base;
		if (!parent.whole_base)
			made.matches.assign(parent.matches.begin(), parent.matches.end());
	} else if (_filter != directory
	           && (parent.whole_base || level_size(parent) * 4 > base_size())) {
		// The base is a contiguous run of the arena (everything, or the own
		// prefix), and the parent is most of it: scanning the run for the
		// longest word beats checking that many entries one by one.
		scan_range(0, static_cast<std::uint32_t>(base_size()), made.matches);
	} else {
		// The parent's words but its last are this query's, unchanged.
		narrow(parent, parent.words == 0 ? 0 : parent.words - 1, made.matches);
	}
	++_depth;
	return made;
}

// ---------------------------------------------------------------------------
// Up with text (#378)
// ---------------------------------------------------------------------------

void history_picker::open_walk(const history_source& source, std::string_view pwd,
                               std::string_view query) {
	open(source, pwd);
	_walk_query.assign(query);
	// A NUL is the arena's separator: a query holding one could match across
	// two entries, and no command line holds one.
	if (_entries.empty() || query.empty() || query.find('\0') != std::string_view::npos)
		return;
	parse_whole(query);
	scan_range(0, static_cast<std::uint32_t>(_entries.size()), _walk_hits);

	// The tier of each hit: 0 begins with the text and ran here, 1 begins with
	// it, 2 contains it and ran here, 3 contains it. `_here` and the hits are
	// both in arena order, so "ran here" is a merge, not a search.
	const word& whole = _words.front();
	std::size_t counts[4] = {};
	std::size_t here = 0;
	_walk_tiers.resize(_walk_hits.size());
	for (std::size_t at = 0; at < _walk_hits.size(); ++at) {
		const std::uint32_t index = _walk_hits[at];
		const entry& one = _entries[index];
		const bool prefix = whole.sensitive
			? std::string_view{one.text, one.length}.starts_with(whole.raw)
			: std::string_view{_arena.data() + one.lowered, one.length}.starts_with(whole.lowered);
		while (here < _here.size() && _here[here] < index)
			++here;
		const bool in_pwd = here < _here.size() && _here[here] == index;
		const auto tier = static_cast<std::uint8_t>((prefix ? 0 : 2) + (in_pwd ? 0 : 1));
		_walk_tiers[at] = tier;
		++counts[tier];
	}
	// Each tier keeps the arena's order: a counting sort, stable by construction.
	std::size_t starts[4] = {0, counts[0], counts[0] + counts[1], counts[0] + counts[1] + counts[2]};
	_walk_order.resize(_walk_hits.size());
	for (std::size_t at = 0; at < _walk_hits.size(); ++at)
		_walk_order[starts[_walk_tiers[at]]++] = _walk_hits[at];
}

bool history_picker::walk_next(std::string_view& text) {
	const std::string_view query{_walk_query};
	while (_walk_at < _walk_order.size()) {
		const entry& one = _entries[_walk_order[_walk_at++]];
		const std::string_view candidate{one.text, one.length};
		// The store gives each line once already (#248); a provider that does
		// not is deduped here, at its first - its best-tiered - place.
		if (candidate == query || !_walk_seen.try_emplace(candidate).second)
			continue;
		text = candidate;
		return true;
	}
	return false;
}

// ---------------------------------------------------------------------------
// The answer
// ---------------------------------------------------------------------------

// Every occurrence of every word in `one`, as sorted disjoint spans of its
// ORIGINAL bytes - the folded copy has the same length, so an offset into one is
// an offset into the other.
void history_picker::spans_of(const entry& one, tl::vector<leshper::picker_span>& into) const {
	const std::size_t start = into.size();
	const std::string_view folded{_arena.data() + one.lowered, one.length};
	const std::string_view raw{one.text, one.length};
	for (const word& each : _words) {
		const std::string_view hay = each.sensitive ? raw : folded;
		const std::string_view needle = each.sensitive ? each.raw : each.lowered;
		std::size_t at = 0;
		while (into.size() - start < k_spans_per_row) {
			const char* hit = find_bytes(hay.data() + at, hay.size() - at, needle);
			if (hit == nullptr)
				break;
			const auto from = static_cast<std::uint32_t>(hit - hay.data());
			into.push_back(leshper::picker_span{from, static_cast<std::uint32_t>(from + needle.size())});
			at = from + needle.size();
		}
	}
	// Words overlap each other's occurrences (`git gi`): sorted, then merged, so
	// the renderer walks disjoint spans left to right.
	std::sort(into.begin() + static_cast<std::ptrdiff_t>(start), into.end(),
	          [](const leshper::picker_span& a, const leshper::picker_span& b) {
		          return a.start < b.start;
	          });
	std::size_t kept = start;
	for (std::size_t at = start; at < into.size(); ++at) {
		if (kept > start && into[at].start <= into[kept - 1].end) {
			into[kept - 1].end = std::max(into[kept - 1].end, into[at].end);
			continue;
		}
		into[kept++] = into[at];
	}
	into.resize(kept);
}

void history_picker::answer(std::string_view query, std::uint32_t which, std::size_t first,
                            std::size_t count, leshper::picker_rows& out) {
	which %= filter_count;
	if (_depth == 0 || which != _filter)
		reset_levels(which);
	const level& found = level_for(query);
	// The words of THIS query, for the spans, whether or not its level was
	// already computed (a cached level parsed some other query last).
	parse(query);

	const std::size_t total = level_size(found);
	const std::size_t end = first < total ? std::min(total, first + count) : first;
	_rows.clear();
	_spans.clear();
	_row_spans.clear();
	for (std::size_t at = first; at < end; ++at) {
		const entry& one = _entries[level_at(found, at)];
		_row_spans.push_back(_spans.size());
		spans_of(one, _spans);
		_rows.push_back(leshper::picker_row_view{one.text, one.length, nullptr,
		                                         _spans.size() - _row_spans.back()});
	}
	// The span pointers once the vector has stopped growing.
	for (std::size_t row = 0; row < _rows.size(); ++row)
		_rows[row].spans = _spans.data() + _row_spans[row];

	out.filter = which;
	out.label = k_labels[which].data();
	out.label_length = k_labels[which].size();
	out.total = total;
	out.rows = _rows.data();
	out.row_count = _rows.size();
}

} // namespace lesh::ui
