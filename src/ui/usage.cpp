#include "ui/usage.h"

#include "leshtl/arena.h"
#include "syntax/parser.h"
#include "ui/completion.h"
#include "ui/history/directories.h"

#include <algorithm>
#include <ctime>
#include <utility>

namespace lesh::ui {
namespace {

using leshper::pager_candidate;
using leshper::pager_kind;
using leshper::pager_origin;

// A line longer than this is a paste, and what it runs is not a habit.
constexpr std::size_t kLongestLine = 4096;
constexpr std::size_t kLongestName = 64;
// The words kept behind a command's name: enough for `docker --context x compose
// up`, and a subcommand is never further down.
constexpr std::size_t kMostWords = 8;
constexpr std::size_t kMostOperands = 4;
constexpr std::size_t kLongestWord = 24;
constexpr int kNotFound = 127;
constexpr std::size_t kPoolBytes = 64u * 1024u;

[[nodiscard]] std::uint64_t seconds_now() { return static_cast<std::uint64_t>(std::time(nullptr)); }

[[nodiscard]] bool is_word_byte(char c) noexcept {
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-'
	       || c == '_' || c == ':';
}

// Whether `word` could name a subcommand. Everything else - a path, a message, a
// URL - is kept as a mark that something stood there.
[[nodiscard]] bool may_be_subcommand(std::string_view word) noexcept {
	return !word.empty() && word.size() <= kLongestWord && word.front() != '-'
	       && std::all_of(word.begin(), word.end(), is_word_byte);
}

// `/a/b/../c/` as `/a/c`. False when it is not absolute.
bool normalize(std::string_view path, tl::small_string& into) {
	into.clear();
	if (path.empty() || path.front() != '/')
		return false;
	for (std::size_t at = 0; at < path.size();) {
		const std::size_t end = std::min(path.find('/', at), path.size());
		const std::string_view part = path.substr(at, end - at);
		at = end + 1;
		if (part.empty() || part == ".")
			continue;
		if (part == "..") {
			const std::size_t up = std::string_view{into}.rfind('/');
			into.resize(up == std::string_view::npos ? 0 : up);
			continue;
		}
		into.push_back('/');
		into.append(part);
	}
	return true;
}

// `runs` of a line last run at `when`, as uses at `since`.
[[nodiscard]] float uses_of(std::uint32_t runs, std::uint64_t when, std::uint64_t since) noexcept {
	const std::uint64_t apart = when < since ? since - when : when - since;
	const auto factor = static_cast<float>(
		1u << std::min<std::uint64_t>(apart / completion_usage::k_half_life, 30));
	const auto uses = static_cast<float>(runs);
	return when < since ? uses / factor : uses * factor;
}

} // namespace

// ---------------------------------------------------------------------------
// Counting the history
// ---------------------------------------------------------------------------

bool completion_usage::read(const syntax::alias_source* aliases, std::size_t most) {
	if (_history == nullptr)
		return true;
	if (_walk == nullptr)
		_walk = _history->open_uses(_mark);
	if (_walk == nullptr)
		return true;
	tl::buffer_pool pool{kPoolBytes};
	history_cursor::item line;
	for (; most != 0; --most) {
		if (!_walk->next_item(line)) {
			_walk.reset();
			return true;
		}
		count(line, aliases, pool);
	}
	return false;
}

void completion_usage::count(const history_cursor::item& line, const syntax::alias_source* aliases,
                             tl::buffer_pool& pool) {
	if (line.exit_code == kNotFound || line.text.empty() || line.text.size() > kLongestLine)
		return;
	const typed_grammar plain;
	char* const mark = pool.at();
	{
		const syntax::tree tree = syntax::parse(pool, line.text, aliases != nullptr ? aliases : &plain,
		                                        syntax::parse_context::reactor);
		if (!tree.has_errors()) {
			const auto [place, fresh] =
				_places.try_emplace(line.cwd, static_cast<std::uint32_t>(_places.size()));
			(void)fresh;
			_line_place = *place;
			_line_when = static_cast<std::uint32_t>(std::min<std::uint64_t>(line.when, UINT32_MAX));
			// A time that has not come is a clock that was wrong, not a use of then.
			_line_uses = uses_of(line.runs, std::min(line.when, _now), _since);
			_in_line.clear();
			// AN ALIAS IS A USE OF ITS OWN NAME, and of what it stands for below.
			for (std::uint32_t i = 0; i < tree.region_count(); ++i) {
				const std::string_view name = tree.region_at(i).name;
				if (tree.region_at(i).invoked_at < line.text.size() && !name.empty()
				    && name.size() <= kLongestName)
					add(subject_for(name));
			}
			// Every command there is, the ones in a `$( )` included: they are
			// nodes of the same tree.
			for (std::uint32_t i = 0; i < tree.node_count(); ++i) {
				if (tree[i].kind != syntax::node_kind::simple_command)
					continue;
				line_context::words_of(tree, tree[i], _words);
				_views.clear();
				for (std::size_t w = 0; w < _words.size(); ++w)
					_views.push_back(_words[w]);
				count_command(_views);
			}
		}
	}
	pool.reset(mark);
}

void completion_usage::count_command(std::span<const std::string_view> words) {
	for (int depth = 0; depth < 4 && !words.empty(); ++depth) {
		std::string_view name = words[0];
		if (name.empty() || name.find_first_of("$`*?(){}<>~ \t\n") != std::string_view::npos)
			return;
		// `/usr/bin/git` is not how `git` is typed, and its subcommands are git's.
		const std::size_t slash = name.rfind('/');
		if (slash != std::string_view::npos)
			name.remove_prefix(slash + 1);
		if (name.empty() || name.size() > kLongestName)
			return;
		if (slash == std::string_view::npos)
			add(subject_for(name));
		if (const std::size_t inner = wrapped_command(words); inner != 0) {
			words = words.subspan(inner);
			continue;
		}

		_key.assign(name);
		std::size_t keep = 0;
		std::size_t operands = 0;
		for (std::size_t i = 1; i < words.size() && i <= kMostWords && operands < kMostOperands; ++i) {
			std::string_view word = words[i];
			_key.push_back('\n');
			if (word.size() > 1 && word.front() == '-') {
				// The option, and that its value was joined to it.
				if (const std::size_t equals = word.find('='); equals != std::string_view::npos)
					word = word.substr(0, equals + 1);
				const bool cut = word.size() > kLongestWord;
				_key.append(word.substr(0, cut ? 2 : word.size()));
				if (cut)
					_key.push_back('.');
				continue;
			}
			++operands;
			if (!may_be_subcommand(word)) {
				_key.push_back('.');
				continue;
			}
			_key.append(word);
			keep = _key.size();
		}
		if (keep == 0)
			return;
		_key.resize(keep);
		subject& whole = subject_for(name);
		subject& first_words = subject_for(_key);
		if (first_words.next == k_none && first_words.first_words == k_none) {
			// New. The last of a list names itself, so that it too is on one.
			first_words.next = whole.first_words == k_none ? first_words.id : whole.first_words;
			whole.first_words = first_words.id;
		}
		add(first_words);
		return;
	}
}

completion_usage::subject& completion_usage::subject_for(std::string_view key) {
	const auto [found, fresh] = _names.try_emplace(key);
	if (fresh) {
		found->id = static_cast<std::uint32_t>(_subjects.size());
		_subjects.push_back(found);
	}
	return *found;
}

// ONE LINE IS ONE USE, however often it names the command: `ls` through `alias
// ls='ls -G'` is not two.
void completion_usage::add(subject& what) {
	if (std::find(_in_line.begin(), _in_line.end(), what.id) != _in_line.end())
		return;
	_in_line.push_back(what.id);
	tally& one = tally_for(what.id, _line_place);
	one.count += _line_uses;
	one.last = std::max(one.last, _line_when);
}

completion_usage::tally& completion_usage::tally_for(std::uint32_t subject, std::uint32_t place) {
	const auto home = [&](std::uint32_t s, std::uint32_t p) {
		std::uint64_t mixed = (std::uint64_t{s} << 32 | p) * 0x9E3779B97F4A7C15ull;
		return static_cast<std::size_t>(mixed ^ mixed >> 32) & (_slots.size() - 1);
	};
	if ((_tallies.size() + 1) * 2 > _slots.size()) {
		_slots.assign(std::max<std::size_t>(256, _slots.size() * 2), 0u);
		for (std::size_t i = 0; i < _tallies.size(); ++i) {
			std::size_t at = home(_tallies[i].subject, _tallies[i].place);
			while (_slots[at] != 0)
				at = (at + 1) & (_slots.size() - 1);
			_slots[at] = static_cast<std::uint32_t>(i + 1);
		}
	}
	std::size_t at = home(subject, place);
	for (; _slots[at] != 0; at = (at + 1) & (_slots.size() - 1)) {
		tally& one = _tallies[_slots[at] - 1];
		if (one.subject == subject && one.place == place)
			return one;
	}
	_tallies.push_back(tally{subject, place, 0.0f, 0});
	_slots[at] = static_cast<std::uint32_t>(_tallies.size());
	return _tallies.back();
}

completion_usage::counts completion_usage::size() const noexcept {
	// A name table's slot is its value and 72 bytes; a long name is in its pool.
	std::size_t bytes = _tallies.capacity() * sizeof(tally) + _slots.capacity() * sizeof _slots[0]
	                    + _subjects.capacity() * (sizeof(subject) + 72 + sizeof _subjects[0])
	                    + _used.capacity() * sizeof(used);
	for (const subject* one : _subjects)
		bytes += tl::name_table<subject>::name_of(one).size() > 24 ? 64 : 0;
	return {_subjects.size(), _tallies.size(), bytes};
}

// ---------------------------------------------------------------------------
// One completion
// ---------------------------------------------------------------------------

void completion_usage::begin(std::string_view before, bool open, std::string_view here,
                             const syntax::alias_source* aliases) {
	if (open && _begun && before == std::string_view{_before})
		return;
	_begun = true;
	_before.assign(before);
	_here.assign(here);
	_now = _clock != nullptr ? _clock() : seconds_now();
	if (_since == 0)
		_since = _now;
	_summed = false;
	_refreshed = false;
	_offered.clear();
	// A walk under way is the idle work's to finish.
	_ready = _walk == nullptr && read(aliases, k_inline_entries);
	if (!_ready && _owe != nullptr)
		_owe(_owe_userdata);
}

void completion_usage::sum_up() {
	if (_summed)
		return;
	_summed = true;
	const std::uint32_t* const found = _places.find(_here);
	const std::uint32_t here = found == nullptr ? k_none : *found;
	_used.assign(_subjects.size(), used{});
	for (const tally& one : _tallies) {
		used& sum = _used[one.subject];
		sum.weight += one.count * static_cast<float>(one.place == here ? k_here : 1u);
		sum.last = std::max(sum.last, one.last);
	}
}

double completion_usage::score(const used& one) const noexcept {
	return one.weight == 0 ? 0.0 : history::frecency(one.weight, one.last, _now);
}

void completion_usage::subcommands_of(std::string_view command, const spec::command_spec& spec,
                                      spec::index node) {
	_offered.clear();
	if (!_ready)
		return;
	const subject* const whole = _names.find(command);
	if (whole == nullptr || whole->first_words == k_none)
		return;
	sum_up();
	// What the spec lists here; an argument that is none of it does not count.
	const auto listed = [&](std::string_view word) {
		if (spec.find_child(node, word) != spec::kNone)
			return true;
		if (spec.at(node).positional_count == 0)
			return false;
		const spec::index v = spec.operand_value(node, 0);
		if (v == spec::kNone)
			return false;
		for (const spec::choice& one : spec.choices(spec.value_at(v)))
			if (spec.view(one.label) == word)
				return true;
		return false;
	};
	std::string_view words[kMostWords + 1];
	for (std::uint32_t id = whole->first_words;;) {
		const subject& one = *_subjects[id];
		std::string_view key = tl::name_table<subject>::name_of(&one);
		std::size_t count = 0;
		while (count < std::size(words)) {
			const std::size_t end = key.find('\n');
			words[count++] = key.substr(0, end);
			if (end == std::string_view::npos)
				break;
			key.remove_prefix(end + 1);
		}
		const std::span<const std::string_view> all{words, count};
		for (std::size_t i = 1; i < count; ++i) {
			if (words[i].front() == '-' || !may_be_subcommand(words[i]))
				continue;
			spec::position at;
			spec::resolve(spec, all, i, at);
			if (at.what != spec::position::kind::operand || at.node != node || !at.subcommand)
				continue;
			if (listed(words[i])) {
				used& sum = _offered[words[i]];
				sum.weight += _used[id].weight;
				sum.last = std::max(sum.last, _used[id].last);
			}
			break;
		}
		if (one.next == id)
			break;
		id = one.next;
	}
}

// A DIRECTORY COUNTS FOR THE VISITS BELOW IT TOO: `cd pr` finds `projects` by
// the work done in `projects/lesh`. The current directory is nobody's target.
void completion_usage::directories_in(std::string_view base) {
	if (_directories == nullptr || !normalize(base, _unquoted))
		return;
	if (!std::exchange(_refreshed, true))
		_directories->refresh_for_completion();
	const std::string_view above{_unquoted};
	_directories->for_each([&](std::string_view path, double rank, std::uint64_t last) {
		if (path.size() < above.size() + 2 || path.substr(0, above.size()) != above
		    || path[above.size()] != '/' || path == std::string_view{_here})
			return;
		const std::string_view rest = path.substr(above.size() + 1);
		_below[rest.substr(0, rest.find('/'))] += history::frecency(rank, last, _now);
	});
}

double completion_usage::score_of(by what, const pager_candidate& one) {
	std::string_view name{one.text};
	if (name.find('\\') != std::string_view::npos) {
		_unquoted.clear();
		unquote_into(name, _unquoted);
		name = _unquoted;
	}
	switch (what) {
		case by::nothing:
			return 0;
		case by::commands: {
			const auto origin = static_cast<pager_origin>(one.origin);
			if (origin != pager_origin::command && origin != pager_origin::builtin
			    && origin != pager_origin::function && origin != pager_origin::alias)
				return 0;
			const subject* const found = _names.find(name);
			return found == nullptr ? 0 : score(_used[found->id]);
		}
		case by::subcommands: {
			if (one.kind != pager_kind::word)
				return 0;
			const used* const found = _offered.find(name);
			return found == nullptr ? 0 : score(*found);
		}
		case by::directories: {
			if (one.kind != pager_kind::directory)
				return 0;
			const double* const found = _below.find(name);
			return found == nullptr ? 0 : *found;
		}
	}
	return 0;
}

void completion_usage::rank(by what, tl::vector<pager_candidate>& candidates, bool groups) {
	if (what == by::nothing || candidates.size() < 2)
		return;
	if (what == by::directories ? _below.empty() : !_ready)
		return;
	if (what == by::commands)
		sum_up();

	struct pick {
		double score = 0;
		std::size_t at = 0;
	};
	pick best[k_moved];
	std::size_t count = 0;
	for (std::size_t i = 0; i < candidates.size(); ++i) {
		const double score = score_of(what, candidates[i]);
		if (score <= 0 || (count == k_moved && score <= best[count - 1].score))
			continue;
		// Below the ones that score the same: they stand first in the list too.
		std::size_t at = count < k_moved ? count++ : k_moved - 1;
		for (; at > 0 && best[at - 1].score < score; --at)
			best[at] = best[at - 1];
		best[at] = {score, i};
	}

	// Each run of one group, or the whole list: its picks out, the rest closed up
	// behind them, and the picks in front.
	for (std::size_t begin = 0; count != 0 && begin < candidates.size();) {
		std::size_t end = groups ? begin + 1 : candidates.size();
		while (end < candidates.size() && candidates[end].group == candidates[begin].group)
			++end;
		pager_candidate moved[k_moved];
		std::size_t taken = 0;
		std::size_t last = begin;
		const auto mine = [&](std::size_t at) {
			return std::any_of(best, best + count, [&](const pick& one) { return one.at == at; });
		};
		for (std::size_t i = 0; i < count; ++i) {
			if (best[i].at < begin || best[i].at >= end)
				continue;
			last = std::max(last, best[i].at);
			moved[taken++] = std::move(candidates[best[i].at]);
		}
		if (taken != 0) {
			std::size_t into = last + 1;
			for (std::size_t from = last + 1; from-- > begin;)
				if (!mine(from) && --into != from)
					candidates[into] = std::move(candidates[from]);
			for (std::size_t i = 0; i < taken; ++i)
				candidates[begin + i] = std::move(moved[i]);
		}
		begin = end;
	}
}

} // namespace lesh::ui
