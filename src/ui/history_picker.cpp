#include "ui/history_picker.h"
#include "leshtl/hash.h"
#include "leshtl/vector.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <ctime>

namespace lesh::ui {

namespace {

// The header's words for the three filters. The editor draws whatever the host
// says here, which is what keeps "global" and "directory" history knowledge.
constexpr std::string_view k_labels[history_picker::filter_count] = {
	"history · global",
	"history · session",
	"history · directory",
};

// The same three as the in-panel query's footer names them (`[ GLOBAL ]`,
// atuin's spelling).
constexpr std::string_view k_modes[history_picker::filter_count] = {
	"GLOBAL",
	"SESSION",
	"DIRECTORY",
};

// `YYYY-MM-DD HH:MM` in local time into `out` (16 bytes), or nothing for an
// unknown time. No strftime: sixteen digits and three separators.
std::size_t local_time_text(std::int64_t when, char* out) noexcept {
	if (when <= 0)
		return 0;
	const std::time_t at = static_cast<std::time_t>(when);
	std::tm parts{};
	if (::localtime_r(&at, &parts) == nullptr)
		return 0;
	const auto two = [](char* to, int v) {
		to[0] = static_cast<char>('0' + (v / 10) % 10);
		to[1] = static_cast<char>('0' + v % 10);
	};
	const int year = parts.tm_year + 1900;
	two(out, year / 100);
	two(out + 2, year % 100);
	out[4] = '-';
	two(out + 5, parts.tm_mon + 1);
	out[7] = '-';
	two(out + 8, parts.tm_mday);
	out[10] = ' ';
	two(out + 11, parts.tm_hour);
	out[13] = ':';
	two(out + 14, parts.tm_min);
	return 16;
}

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

// A text's hash, for a fold looking for its older copy: 32 bits, because the
// pass is over these and a collision costs one compare of the bytes.
std::uint32_t hash_of(std::string_view text) noexcept {
	const std::uint64_t whole = tl::hash_bytes(text);
	return static_cast<std::uint32_t>(whole ^ (whole >> 32));
}

} // namespace

// ---------------------------------------------------------------------------
// The kept index (#378)
// ---------------------------------------------------------------------------

void history_picker::refresh(const history_source& source) {
	const history_source::revision now = source.revision_now();
	if (!_built || _source != &source || now.layout == 0 || now.layout != _revision.layout) {
		rebuild(source);
		return;
	}
	if (now.own == _revision.own)
		return;   // THE COMMON CASE: nothing to do, and nothing done
	_revision.own = source.own_since(
		_revision.own, [this](const history_cursor::item& one) { fold(one); });
	++_changes;
}

void history_picker::rebuild(const history_source& source) {
	// The revision BEFORE the cursor: both describe the history as it is now,
	// and nothing records between the two calls.
	_revision = source.revision_now();
	_source = &source;
	_built = true;
	++_builds;
	++_changes;
	_arena.clear();
	_raw.clear();
	_entries.clear();
	_facts.clear();
	_hashes.clear();
	_directories.clear();
	_directory_bytes.clear();
	_directory_at.clear();
	_base = 0;
	_own_prefix = 0;

	const tl::unique<history_cursor> cursor = source.open_cursor();
	if (!cursor)
		return;
	const history_source::extent about = source.about_how_much();
	_arena.reserve(about.bytes);
	_raw.reserve(about.bytes);
	_entries.reserve(about.entries);
	_facts.reserve(about.entries);
	_hashes.reserve(about.entries);
	// THE ONE WALK of this index. Rank order in, rank order kept: the arena IS
	// the list a query filters, so nothing downstream ever sorts.
	history_cursor::item one;
	bool own_run = true;
	// Neighbours mostly share a directory, so the last one is compared before
	// the table is asked. A view into the cursor's bytes, alive for the loop.
	std::string_view last_cwd;
	std::uint32_t last_id = 0;
	while (cursor->next_item(one)) {
		if (one.cwd != last_cwd || last_id == 0) {
			last_cwd = one.cwd;
			last_id = intern(one.cwd);
		}
		if (!append(one.text, last_id, one))
			break;   // a 4 GiB history is not one this index holds
		// The own tiers come first in the walk, so "this session" is a PREFIX of
		// the base. An own entry after another session's cannot happen in the
		// store's order; if a provider yields one, it is ranked, and found by
		// the global filter, but the session filter is the prefix.
		if (own_run && one.own)
			++_own_prefix;
		else
			own_run = false;
	}
	_base = _entries.size();
}

// This session's newest command, on top. Its older copy - in the base or folded
// before - is retired, which is the store's dedup ("each line once at its
// highest rank") done once here instead of on every walk.
void history_picker::fold(const history_cursor::item& item) {
	const std::string_view text = item.text;
	const std::uint32_t hash = hash_of(text);
	const std::uint32_t* const hashes = _hashes.data();
	const std::size_t count = _hashes.size();
	const auto retire_if_same = [&](std::size_t at) {
		entry& one = _entries[at];
		if (one.retired || raw_of(one) != text)
			return;
		one.retired = true;
		// No scan can hit it now: no query holds a NUL.
		std::memset(_arena.data() + one.offset, 0, one.length);
	};
	// Sixteen hashes compared at once, branch-free, so the pass vectorises; a
	// block that holds the hash is looked at one by one.
	constexpr std::size_t k_block = 16;
	std::size_t at = 0;
	for (; at + k_block <= count; at += k_block) {
		unsigned any = 0;
		for (std::size_t k = 0; k < k_block; ++k)
			any |= static_cast<unsigned>(hashes[at + k] == hash);
		if (any != 0)
			for (std::size_t k = 0; k < k_block; ++k)
				if (hashes[at + k] == hash)
					retire_if_same(at + k);
	}
	for (; at < count; ++at)
		if (hashes[at] == hash)
			retire_if_same(at);
	if (append(text, intern(item.cwd), item))
		++_folds;
}

bool history_picker::append(std::string_view text, std::uint32_t cwd,
                            const history_cursor::item& one) {
	if (text.size() > UINT32_MAX - _arena.size() - 1)
		return false;
	const auto offset = static_cast<std::uint32_t>(_arena.size());
	_arena.resize(_arena.size() + text.size() + 1);
	lower_into(text, _arena.data() + offset);
	_raw.append(text);
	_raw.append(1, '\0');
	_entries.push_back(entry{offset, static_cast<std::uint32_t>(text.size()), cwd, false});
	facts_row facts;
	facts.when = one.when > UINT32_MAX ? UINT32_MAX : static_cast<std::uint32_t>(one.when);
	facts.exit_code = one.exit_code;
	if (one.duration_ms >= 0)
		facts.duration = one.duration_ms >= k_no_duration
		                     ? k_no_duration - 1
		                     : static_cast<std::uint32_t>(one.duration_ms);
	_facts.push_back(facts);
	_hashes.push_back(hash_of(text));
	return true;
}

std::uint32_t history_picker::intern(std::string_view cwd) {
	if (cwd.empty())
		return 0;
	const auto next = static_cast<std::uint32_t>(_directories.size() + 1);
	const auto made = _directories.try_emplace(cwd, next);
	if (made.second) {
		_directory_at.push_back(static_cast<std::uint32_t>(_directory_bytes.size()));
		_directory_bytes.append(cwd);
	}
	return *made.first;
}

std::string_view history_picker::directory_name(std::uint32_t id) const noexcept {
	if (id == 0 || id > _directory_at.size())
		return {};
	const std::size_t from = _directory_at[id - 1];
	const std::size_t to = id < _directory_at.size() ? _directory_at[id] : _directory_bytes.size();
	return std::string_view{_directory_bytes}.substr(from, to - from);
}

std::uint32_t history_picker::directory_of(std::string_view pwd) const {
	if (pwd.empty())
		return k_no_directory;
	const std::uint32_t* found = _directories.find(pwd);
	return found != nullptr ? *found : k_no_directory;
}

std::size_t history_picker::resident_bytes() const noexcept {
	std::size_t total = _arena.capacity() + _raw.capacity()
	                    + _entries.capacity() * sizeof(entry)
	                    + _facts.capacity() * sizeof(facts_row)
	                    + _directory_bytes.capacity()
	                    + _directory_at.capacity() * sizeof(std::uint32_t)
	                    + (_hashes.capacity() + _order.capacity() + _here.capacity()
	                       + _folded_hits.capacity() + _walk_hits.capacity()
	                       + _walk_order.capacity())
	                          * sizeof(std::uint32_t)
	                    + _walk_tiers.capacity();
	for (const level& one : _levels)
		total += one.matches.capacity() * sizeof(std::uint32_t);
	return total;
}

// ---------------------------------------------------------------------------
// A picker session
// ---------------------------------------------------------------------------

void history_picker::open(const history_source& source, std::string_view pwd) {
	refresh(source);
	_open = true;
	_open_at = _changes;
	_here_id = directory_of(pwd);
	_checked = 0;
	_scans = 0;
	reset_levels(global);
}

void history_picker::close() noexcept {
	_open = false;
	_depth = 0;
}

// ---------------------------------------------------------------------------
// The base sets and the levels
// ---------------------------------------------------------------------------

// Live entries in rank order - the folded ones newest first, then the base -
// and, for the directory filter, the ones that ran in the session's directory.
// Each is made once per change of the index: a Ctrl-R over an index nothing
// was folded into since the last one makes neither again.
void history_picker::prepare_bases(std::uint32_t which) {
	if (!_order_ready || _order_at != _changes) {
		_order_ready = true;
		_order_at = _changes;
		_here_ready = false;
		_order.resize(_entries.size());
		std::uint32_t* out = _order.data();
		for (std::size_t at = _entries.size(); at-- > _base;)
			if (!_entries[at].retired)
				*out++ = static_cast<std::uint32_t>(at);
		for (std::size_t at = 0; at < _base; ++at)
			if (!_entries[at].retired)
				*out++ = static_cast<std::uint32_t>(at);
		_order.resize(static_cast<std::size_t>(out - _order.data()));
		_own_live = 0;
		while (_own_live < _order.size() && is_own(_order[_own_live]))
			++_own_live;
	}
	if (which == directory && (!_here_ready || _here_for != _here_id)) {
		_here_ready = true;
		_here_for = _here_id;
		_here.clear();
		if (_here_id != k_no_directory)
			for (const std::uint32_t index : _order)
				if (_entries[index].cwd == _here_id)
					_here.push_back(index);
	}
}

std::size_t history_picker::base_size() const noexcept {
	switch (_filter) {
		case session:
			return _own_live;
		case directory:
			return _here.size();
		default:
			return _order.size();
	}
}

std::uint32_t history_picker::base_at(std::size_t at) const noexcept {
	return _filter == directory ? _here[at] : _order[at];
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
	if (one.retired)
		return false;
	const std::string_view folded = folded_of(one);
	const std::string_view raw = raw_of(one);
	for (std::size_t at = from_word; at < _words.size(); ++at) {
		if (at == known)
			continue;
		const word& each = _words[at];
		if (!(each.sensitive ? contains(raw, each.raw) : contains(folded, each.lowered)))
			return false;
	}
	return true;
}

// Every entry of `[from, to)` - contiguous in the arena - that matches, in index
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
	std::size_t at = _entries[from].offset;
	const std::size_t end = static_cast<std::size_t>(_entries[to - 1].offset) + _entries[to - 1].length;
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
		while (step < 8 && index + 1 < to && _entries[index + 1].offset <= offset) {
			++index;
			++step;
		}
		if (step == 8) {
			const auto past = std::upper_bound(
				_entries.begin() + index, _entries.begin() + to, offset,
				[](std::uint32_t value, const entry& one) { return value < one.offset; });
			index = static_cast<std::uint32_t>((past - _entries.begin()) - 1);
		}
		if (entry_matches(index, 0, known))
			into.push_back(index);
		at = static_cast<std::size_t>(_entries[index].offset) + _entries[index].length + 1;
		++index;
		if (index >= to)
			break;
	}
}

// Every live entry that matches, in RANK order: the folded entries are scanned
// in arena order and read back newest first, then the base (or only its own
// prefix) in arena order, which is its rank order.
void history_picker::scan_ranked(bool own_only, tl::vector<std::uint32_t>& into) {
	_folded_hits.clear();
	scan_range(static_cast<std::uint32_t>(_base), static_cast<std::uint32_t>(_entries.size()),
	           _folded_hits);
	for (std::size_t at = _folded_hits.size(); at-- > 0;)
		into.push_back(_folded_hits[at]);
	scan_range(0, static_cast<std::uint32_t>(own_only ? _own_prefix : _base), into);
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
		// The base is the arena (everything, or the own entries), and the parent
		// is most of it: scanning the arena for the longest word beats checking
		// that many entries one by one.
		scan_ranked(_filter == session, made.matches);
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
	refresh(source);
	_walking = true;
	_walk_at_change = _changes;
	_walk_query.assign(query);
	_walk_hits.clear();
	_walk_tiers.clear();
	_walk_order.clear();
	_walk_at = 0;
	_walk_seen.clear();
	// A NUL is the arena's separator, and a retired entry's lowered bytes: a
	// query holding one could match across entries. No command line holds one.
	if (_entries.empty() || query.empty() || query.find('\0') != std::string_view::npos)
		return;
	const std::uint32_t here = directory_of(pwd);
	parse_whole(query);
	scan_ranked(false, _walk_hits);

	// The tier of each hit: 0 begins with the text and ran here, 1 begins with
	// it, 2 contains it and ran here, 3 contains it.
	const word& whole = _words.front();
	std::size_t counts[4] = {};
	_walk_tiers.resize(_walk_hits.size());
	for (std::size_t at = 0; at < _walk_hits.size(); ++at) {
		const entry& one = _entries[_walk_hits[at]];
		const bool prefix = whole.sensitive ? raw_of(one).starts_with(whole.raw)
		                                    : folded_of(one).starts_with(whole.lowered);
		const bool in_pwd = here != k_no_directory && one.cwd == here;
		const auto tier = static_cast<std::uint8_t>((prefix ? 0 : 2) + (in_pwd ? 0 : 1));
		_walk_tiers[at] = tier;
		++counts[tier];
	}
	// Each tier keeps the rank order: a counting sort, stable by construction.
	std::size_t starts[4] = {0, counts[0], counts[0] + counts[1], counts[0] + counts[1] + counts[2]};
	_walk_order.resize(_walk_hits.size());
	for (std::size_t at = 0; at < _walk_hits.size(); ++at)
		_walk_order[starts[_walk_tiers[at]]++] = _walk_hits[at];
}

bool history_picker::walk_next(std::string_view& text) {
	if (!walk_open())
		return false;
	const std::string_view query{_walk_query};
	while (_walk_at < _walk_order.size()) {
		const std::string_view candidate = raw_of(_entries[_walk_order[_walk_at++]]);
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
	const std::string_view folded = folded_of(one);
	const std::string_view raw = raw_of(one);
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
                            std::size_t count, leshper::picker_rows& out, std::uint32_t facts,
                            std::int64_t now) {
	which %= filter_count;
	prepare_bases(which);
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
	const bool time_text = (facts & leshper::picker_facts_time_text) != 0;
	if (time_text)
		_time_texts.resize(16 * (end > first ? end - first : 0));
	for (std::size_t at = first; at < end; ++at) {
		const std::uint32_t index = level_at(found, at);
		const entry& one = _entries[index];
		_row_spans.push_back(_spans.size());
		spans_of(one, _spans);
		_rows.push_back(leshper::picker_row_view{_raw.data() + one.offset, one.length, nullptr,
		                                         _spans.size() - _row_spans.back()});
		if (facts == 0)
			continue;
		// THE FACTS, only when asked: Ctrl-R's plain list asks for none.
		leshper::picker_facts& made = _rows.back().facts;
		const facts_row& known = _facts[index];
		made.time = known.when;
		made.duration_ms = known.duration == k_no_duration ? std::int64_t{-1}
		                                                     : std::int64_t{known.duration};
		made.status = known.exit_code;
		made.has_status = true;
		made.own = is_own(index);
		if ((facts & leshper::picker_facts_path) != 0) {
			const std::string_view path = directory_name(one.cwd);
			made.path = path.data();
			made.path_length = path.size();
		}
		if (time_text) {
			char* const into = _time_texts.data() + 16 * (at - first);
			made.time_text = into;
			made.time_text_length = local_time_text(known.when, into);
		}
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
	out.now = now;
	out.mode = k_modes[which].data();
	out.mode_length = k_modes[which].size();
}

} // namespace lesh::ui
