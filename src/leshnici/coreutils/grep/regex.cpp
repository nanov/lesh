#include "leshnici/coreutils/grep/regex.h"

#include "substrate/numeric.h"
#include "substrate/unicode_ctype.h"

#include <algorithm>
#include <bit>
#include <cstring>

namespace lesh::leshnici::coreutils::grep {

namespace u = lesh::unicode;

decoded decode_utf8(const char* s, const char* e) noexcept {
	if (s >= e)
		return {};
	const auto lead = static_cast<unsigned char>(*s);
	if (lead < 0x80)
		return {lead, 1};
	if (lead < 0xC2 || lead > 0xF4)
		return {};
	const unsigned size = lead < 0xE0 ? 2 : lead < 0xF0 ? 3 : 4;
	if (static_cast<std::size_t>(e - s) < size)
		return {};
	char32_t cp = lead & (0x7FU >> size);
	for (unsigned i = 1; i < size; ++i) {
		const auto more = static_cast<unsigned char>(s[i]);
		if ((more & 0xC0) != 0x80)
			return {};
		cp = cp << 6 | (more & 0x3F);
	}
	constexpr char32_t kLeast[] = {0, 0, 0x80, 0x800, 0x10000};
	if (cp < kLeast[size] || cp > 0x10FFFF || (cp >= 0xD800 && cp < 0xE000))
		return {};
	return {cp, size};
}

namespace {

[[nodiscard]] constexpr bool is_letter(unsigned c) noexcept {
	return (c | 0x20) >= 'a' && (c | 0x20) <= 'z';
}
[[nodiscard]] constexpr bool is_digit(unsigned c) noexcept { return c >= '0' && c <= '9'; }
[[nodiscard]] bool is_word(char32_t cp) noexcept { return cp == '_' || u::is_alnum(cp); }

using detail::char_set;
using detail::look;
using detail::op;

constexpr std::uint32_t kNone = ~0U;
constexpr std::uint32_t kEndless = ~0U;
// The largest count macOS takes in `{n,m}`; GNU's own limit is higher.
constexpr std::uint32_t kMaxRepeat = 255;
constexpr unsigned kMaxDepth = 100;  // of parentheses

enum class kind : std::uint8_t { empty, chars, condition, sequence, choice, repeat };

struct node {
	kind what;
	look condition{};
	std::uint16_t set = 0;
	std::uint32_t min = 0, max = 0;
	std::uint32_t child = kNone, next = kNone;
};

[[nodiscard]] bool may_hold_high(const char_set& s) noexcept {
	return s.negated || s.classes != 0 || s.decimal || s.count != 0 ||
	       s.folds != char_set::fold::none;
}

// --- the pattern, read ------------------------------------------------------

// One pattern of the list into nodes. False on anything the real grep is to
// see: an error, a back-reference, and the forms the two greps, or a grep and
// POSIX, read differently.
class parser {
public:
	parser(tl::vector<node>& nodes, detail::program& into, const regex_options& options)
		: _nodes(nodes), _into(into), _options(options) {}

	[[nodiscard]] bool parse(std::string_view text, std::uint32_t& root) {
		_text = text;
		_at = 0;
		if (_options.syntax == syntax_kind::fixed) {
			list items;
			while (_at < _text.size())
				if (std::uint32_t one = kNone; !literal(one))
					return false;
				else
					items.add(_nodes, one);
			root = sequence_of(items);
			return true;
		}
		return choice(root, 0) && _at == _text.size();
	}

private:
	struct list {
		std::uint32_t first = kNone, last = kNone;
		void add(tl::vector<node>& nodes, std::uint32_t one) {
			if (first == kNone)
				first = one;
			else
				nodes[last].next = one;
			last = one;
		}
	};

	[[nodiscard]] std::uint32_t make(node n) {
		_nodes.push_back(n);
		return static_cast<std::uint32_t>(_nodes.size() - 1);
	}
	[[nodiscard]] std::uint32_t sequence_of(const list& items) {
		if (items.first == kNone)
			return make({.what = kind::empty});
		if (items.first == items.last)
			return items.first;
		return make({.what = kind::sequence, .child = items.first});
	}
	[[nodiscard]] std::uint32_t condition(look which) {
		return make({.what = kind::condition, .condition = which});
	}

	[[nodiscard]] bool ahead(std::string_view what) const noexcept {
		return _text.substr(_at).starts_with(what);
	}
	[[nodiscard]] bool extended() const noexcept {
		return _options.syntax == syntax_kind::extended;
	}
	[[nodiscard]] bool at_bar() const noexcept { return ahead(extended() ? "|" : "\\|"); }
	[[nodiscard]] bool at_close() const noexcept { return ahead(extended() ? ")" : "\\)"); }

	[[nodiscard]] bool choice(std::uint32_t& out, unsigned depth) {
		if (depth > kMaxDepth)
			return false;
		list branches;
		unsigned count = 0;
		bool empty = false;
		for (;;) {
			std::uint32_t one = kNone;
			if (!branch(one, depth))
				return false;
			empty = empty || _nodes[one].what == kind::empty;
			branches.add(_nodes, one);
			++count;
			if (!at_bar())
				break;
			_at += extended() ? 1 : 2;
		}
		// `a|` is an error to BSD grep.
		if (count > 1 && empty)
			return false;
		out = count == 1 ? branches.first
		                 : make({.what = kind::choice, .child = branches.first});
		return true;
	}

	[[nodiscard]] bool branch(std::uint32_t& out, unsigned depth) {
		list items;
		bool start = true;  // a `*` here is a star in a basic pattern
		while (_at < _text.size() && !at_bar() && !at_close()) {
			std::uint32_t one = kNone;
			bool repeats = true;
			if (!piece(one, start, repeats, depth))
				return false;
			start = start && _nodes[one].what == kind::condition &&
			        _nodes[one].condition == look::line_start;
			if (!repeat(one, repeats))
				return false;
			items.add(_nodes, one);
		}
		// An unmatched `)` in an extended pattern is a character to both, and
		// one in a basic pattern an error to both.
		if (_at < _text.size() && at_close() && depth == 0)
			return false;
		out = sequence_of(items);
		return true;
	}

	// `repeats`: whether a repetition may follow. After an anchor or at a start
	// it is an error to BSD grep, or a character.
	[[nodiscard]] bool piece(std::uint32_t& out, bool start, bool& repeats, unsigned depth) {
		const char c = _text[_at];
		switch (c) {
			case '.':
				++_at;
				_into.dot = true;
				out = set_node(negation_of({}));
				return true;
			case '[':
				return bracket(out);
			case '\\':
				return escape(out, start, repeats, depth);
			case '^':
				if (!extended() && !start)
					break;
				++_at;
				if (!extended() && _at < _text.size() && _text[_at] == '^')
					return false;
				repeats = !extended();  // `^*` is a star in a basic pattern
				out = condition(look::line_start);
				return true;
			case '$':
				if (!extended() && _at + 1 != _text.size()) {
					// BSD reads `a$\|b` as a dollar.
					if (_text.substr(_at + 1).starts_with("\\|"))
						return false;
					if (!_text.substr(_at + 1).starts_with("\\)"))
						break;
				}
				++_at;
				repeats = false;
				out = condition(look::line_end);
				return true;
			case '*':
				if (extended() || !start)
					return false;
				break;
			case '(':
				if (!extended())
					break;
				++_at;
				return group(out, depth, 1);
			case '+': case '?':
				if (extended())
					return false;
				break;
			case '{':
				if (extended() && start)
					return false;
				break;
			default:
				break;
		}
		return literal(out);
	}

	[[nodiscard]] bool group(std::uint32_t& out, unsigned depth, std::size_t closing) {
		if (!choice(out, depth + 1) || !at_close())
			return false;
		_at += closing;
		return true;
	}

	[[nodiscard]] bool escape(std::uint32_t& out, bool start, bool& repeats, unsigned depth) {
		if (_at + 1 == _text.size())
			return false;
		const char c = _text[_at + 1];
		char_set set;
		const auto simple = [&](look which) {
			_at += 2;
			repeats = false;
			_into.words = true;
			_into.line_starts |= _options.real == flavour::bsd;
			out = condition(which);
			return true;
		};
		switch (c) {
			case 'w': case 'W':
				add_class(set, u::posix_class::alnum);
				add_byte(set, '_');
				break;
			case 's': case 'S':
				add_class(set, u::posix_class::space);
				break;
			case 'd': case 'D':
				if (_options.real != flavour::bsd)
					return false;
				add_class(set, u::posix_class::digit);
				break;
			case 'b': return simple(look::boundary);
			case 'B': return simple(look::inside);
			case '<': return simple(look::word_start);
			case '>': return simple(look::word_end);
			case '(':
				if (!extended()) {
					_at += 2;
					return group(out, depth, 2);
				}
				[[fallthrough]];
			case ')': case '{': case '}': case '+': case '?': case '|':
				if (!extended())
					return false;
				[[fallthrough]];
			case '.': case '*': case '[': case ']': case '^': case '$': case '\\':
				++_at;
				return literal(out);
			default:
				// GNU grep warns about any other; BSD's reads a letter or a
				// quote its own way.
				if (_options.real != flavour::bsd || static_cast<unsigned char>(c) >= 0x80 ||
				    is_letter(static_cast<unsigned char>(c)) || is_digit(static_cast<unsigned char>(c)) ||
				    c == '\'' || c == '`' || static_cast<unsigned char>(c) <= ' ')
					return false;
				++_at;
				return literal(out);
		}
		(void)start;
		_into.complex_set = true;
		_at += 2;
		if (c == 'W' || c == 'S' || c == 'D')
			set = negation_of(set);
		else
			finish(set);
		out = set_node(set);
		return true;
	}

	// The repetition after a piece, if there is one, and never a second.
	[[nodiscard]] bool repeat(std::uint32_t& one, bool repeats) {
		std::uint32_t min = 0, max = 0;
		bool found = false;
		if (!read_repeat(found, min, max, _nodes[one].what == kind::condition))
			return false;
		if (!found)
			return true;
		if (!repeats)
			return false;
		one = make({.what = kind::repeat, .min = min, .max = max, .child = one});
		if (!read_repeat(found, min, max, false))
			return false;
		return !found;
	}
	[[nodiscard]] bool read_repeat(bool& found, std::uint32_t& min, std::uint32_t& max,
	                               bool after_condition) {
		found = false;
		if (_at == _text.size())
			return true;
		const char c = _text[_at];
		if (c == '*') {
			// After a basic pattern's `^` it is the next piece.
			if (!extended() && after_condition)
				return true;
			++_at;
			min = 0, max = kEndless, found = true;
			return true;
		}
		const bool escaped = !extended() && c == '\\' && _at + 1 < _text.size();
		if (!extended() && !escaped)
			return true;
		const char what = escaped ? _text[_at + 1] : c;
		const std::size_t width = escaped ? 2 : 1;
		if (what == '+' || what == '?') {
			_at += width;
			min = what == '+' ? 1 : 0;
			max = what == '+' ? kEndless : 1;
			found = true;
			return true;
		}
		if (what != '{')
			return true;
		std::size_t at = _at + width;
		// `a{` and `a{b` are characters in an extended pattern to both.
		if (!escaped && (at == _text.size() || (!is_digit(static_cast<unsigned char>(_text[at])) &&
		                                        _text[at] != ',')))
			return true;
		if (!number(at, min))
			return false;
		max = min;
		if (at < _text.size() && _text[at] == ',') {
			++at;
			max = kEndless;
			if (at < _text.size() && is_digit(static_cast<unsigned char>(_text[at])) &&
			    !number(at, max))
				return false;
		}
		if (!_text.substr(at).starts_with(escaped ? "\\}" : "}") || max < min)
			return false;
		_at = at + width;
		found = true;
		return true;
	}
	[[nodiscard]] bool number(std::size_t& at, std::uint32_t& out) const noexcept {
		const digit_run run = scan_digits(_text.substr(at), 10, kMaxRepeat);
		at += run.consumed;
		out = static_cast<std::uint32_t>(run.value);
		return run.consumed != 0 && !run.overflowed;
	}

	// --- characters

	void add_byte(char_set& set, unsigned b) const noexcept {
		set.ascii[b / 64] |= std::uint64_t{1} << (b % 64);
	}
	void add_class(char_set& set, u::posix_class k) const noexcept {
		for (unsigned b = 0; b < 128; ++b)
			if (u::in_class(k, b))
				add_byte(set, b);
		if (!_options.utf8)
			return;
		set.classes |= static_cast<std::uint16_t>(1U << static_cast<unsigned>(k));
		// macOS's iswdigit holds every decimal digit, which GNU grep's `digit`
		// does not ask it about, and its iswxdigit does too.
		if (k == u::posix_class::xdigit ||
		    (k == u::posix_class::digit && _options.real == flavour::bsd))
			set.decimal = true;
		else if (k == u::posix_class::digit)
			set.digits = true;
	}
	void add_character(char_set& set, char32_t cp) {
		if (cp < 0x80 || !_options.utf8) {
			add_byte(set, cp);
			return;
		}
		if (set.count == 0)
			set.first = static_cast<std::uint32_t>(_into.singles.size());
		_into.singles.push_back(cp);
		++set.count;
	}
	// The other case of every ASCII member, and what `holds` needs to answer for
	// the few characters above U+007F that fold to one.
	void finish(char_set& set, bool folds = false) const noexcept {
		// BSD's asks for either case of the character in the set as it is written.
		const std::array<std::uint64_t, 2> written{set.ascii[0], set.ascii[1]};
		if (folds && _options.ignore_case)
			for (unsigned b = 'a'; b <= 'z'; ++b)
				if (set.holds_byte(b) || set.holds_byte(b - 32)) {
					add_byte(set, b);
					add_byte(set, b - 32);
				}
		set.named = _options.real == flavour::bsd ? written
		                                          : std::array{set.ascii[0], set.ascii[1]};
		// U+0130, U+0131, U+017F and U+212A are the four, of i, k and s.
		if (folds && _options.ignore_case && _options.utf8 &&
		    (set.holds_byte('i') || set.holds_byte('k') || set.holds_byte('s')))
			set.folds = _options.real == flavour::bsd ? char_set::fold::bsd : char_set::fold::gnu;
	}
	[[nodiscard]] char_set negation_of(char_set set, bool folds = false) const noexcept {
		finish(set, folds);
		for (std::uint64_t& word : set.ascii)
			word = ~word;
		if (_options.utf8)
			set.ascii[2] = set.ascii[3] = 0;
		set.negated = true;
		return set;
	}

	// The next character of the pattern.
	[[nodiscard]] bool character(char32_t& cp) noexcept {
		if (_at == _text.size() || _text[_at] == '\0')
			return false;
		if (!_options.utf8) {
			cp = static_cast<unsigned char>(_text[_at++]);
			return true;
		}
		const decoded d = decode_utf8(_text.data() + _at, _text.data() + _text.size());
		if (d.size == 0)
			return false;
		_at += d.size;
		cp = d.cp;
		// The two greps fold beyond ASCII by rules of their own.
		return cp < 0x80 || !_options.ignore_case ||
		       (u::to_upper(cp) == cp && u::to_lower(cp) == cp);
	}

	[[nodiscard]] bool literal(std::uint32_t& out) {
		char32_t cp = 0;
		if (!character(cp))
			return false;
		char_set set;
		add_character(set, cp);
		if (_options.ignore_case && cp < 0x80 && is_letter(cp)) {
			add_byte(set, cp ^ 0x20);
			// GNU grep takes every character that has this upper case.
			if (_options.utf8 && _options.real == flavour::gnu && (cp | 0x20) == 's')
				add_character(set, 0x17F);
			if (_options.utf8 && _options.real == flavour::gnu && (cp | 0x20) == 'i')
				add_character(set, 0x131);
		}
		finish(set);
		out = set_node(set);
		return true;
	}

	[[nodiscard]] bool bracket(std::uint32_t& out) {
		const std::size_t open = _at++;
		const bool negated = ahead("^");
		if (negated)
			++_at;
		char_set set;
		for (bool first = true;; first = false) {
			if (_at == _text.size())
				return false;
			if (_text[_at] == ']' && !first)
				break;
			if (_text[_at] == '[' && _at + 1 < _text.size()) {
				const char next = _text[_at + 1];
				if (next == '.' || next == '=')
					return false;
				if (next == ':') {
					const std::size_t close = _text.find(":]", _at + 2);
					u::posix_class k{};
					if (close == std::string_view::npos ||
					    !u::posix_class_named(_text.substr(_at + 2, close - _at - 2), k))
						return false;
					if (_options.ignore_case &&
					    (k == u::posix_class::upper || k == u::posix_class::lower))
						return false;
					add_class(set, k);
					_at = close + 2;
					if (ahead("-") && !ahead("-]"))
						return false;
					continue;
				}
			}
			char32_t low = 0;
			if (!character(low))
				return false;
			if (!ahead("-") || ahead("-]")) {
				add_character(set, low);
				continue;
			}
			++_at;
			char32_t high = 0;
			if (ahead("[") || !character(high) || !range_is_plain(low, high))
				return false;
			for (char32_t cp = low; cp <= high; ++cp)
				add_byte(set, cp);
			_into.complex_set = true;
			if (ahead("-") && !ahead("-]"))
				return false;
		}
		_into.complex_set |= negated || set.classes != 0 || set.count != 0;
		++_at;
		// `[:space:]` is an error to GNU grep.
		if (const std::string_view whole = _text.substr(open, _at - open);
		    whole.size() > 3 && whole[1] == ':' && whole[whole.size() - 2] == ':')
			return false;
		if (negated)
			set = negation_of(set, true);
		else
			finish(set, true);
		out = set_node(set);
		return true;
	}
	// BSD grep orders a range by the locale's collation, where only letters of
	// one case and digits are sure to be in the order of their codes.
	[[nodiscard]] bool range_is_plain(char32_t low, char32_t high) const noexcept {
		if (low > high || high >= 0x80)
			return false;
		if (_options.real == flavour::gnu || !_options.utf8)
			return true;
		return (is_digit(low) && is_digit(high)) ||
		       (is_letter(low) && is_letter(high) && (low & 0x20) == (high & 0x20));
	}

	[[nodiscard]] bool same(const char_set& a, const char_set& b) const noexcept {
		char_set without = b;
		without.first = a.first;
		return a == without && std::equal(_into.singles.begin() + a.first,
		                                  _into.singles.begin() + a.first + a.count,
		                                  _into.singles.begin() + b.first);
	}
	[[nodiscard]] std::uint32_t set_node(const char_set& set) {
		std::size_t at = 0;
		while (at < _into.sets.size() && !same(_into.sets[at], set))
			++at;
		if (at == _into.sets.size())
			_into.sets.push_back(set);
		return make({.what = kind::chars, .set = static_cast<std::uint16_t>(at)});
	}

	tl::vector<node>& _nodes;
	detail::program& _into;
	const regex_options& _options;
	std::string_view _text;
	std::size_t _at = 0;
};

// --- nodes to instructions --------------------------------------------------

// Built from the end: each node is emitted knowing what follows it.
class emitter {
public:
	emitter(const tl::vector<node>& nodes, detail::program& into) : _nodes(nodes), _into(into) {}

	[[nodiscard]] std::uint32_t emit(std::uint32_t at, std::uint32_t next) {
		const node& n = _nodes[at];
		switch (n.what) {
			case kind::empty:
				return next;
			case kind::chars:
				return add({op::chars, {}, n.set, next, 0});
			case kind::condition:
				return add({op::assert_, n.condition, 0, next, 0});
			case kind::sequence: {
				tl::vector<std::uint32_t> parts;
				for (std::uint32_t one = n.child; one != kNone; one = _nodes[one].next)
					parts.push_back(one);
				for (std::size_t i = parts.size(); i-- > 0;)
					next = emit(parts[i], next);
				return next;
			}
			case kind::choice: {
				std::uint32_t so_far = kNone;
				for (std::uint32_t one = n.child; one != kNone; one = _nodes[one].next) {
					const std::uint32_t entry = emit(one, next);
					so_far = so_far == kNone ? entry : add({op::split, {}, 0, so_far, entry});
				}
				return so_far;
			}
			case kind::repeat: {
				std::uint32_t entry = next;
				if (n.max == kEndless) {
					entry = add({op::split, {}, 0, next, next});
					const std::uint32_t body = emit(n.child, entry);
					_into.code[entry].next = body;
				} else {
					for (std::uint32_t i = n.min; i < n.max && !full(); ++i)
						entry = add({op::split, {}, 0, emit(n.child, entry), next});
				}
				for (std::uint32_t i = 0; i < n.min && !full(); ++i)
					entry = emit(n.child, entry);
				return entry;
			}
		}
		return next;
	}
	[[nodiscard]] std::uint32_t add(detail::instruction one) {
		if (!full())
			_into.code.push_back(one);
		return static_cast<std::uint32_t>(_into.code.size() - 1);
	}
	[[nodiscard]] bool full() const noexcept {
		return _into.code.size() > regex::kMaxInstructions;
	}

private:
	const tl::vector<node>& _nodes;
	detail::program& _into;
};

// --- the string every match contains ----------------------------------------

struct required {
	const tl::vector<node>& nodes;
	const detail::program& of;
	needle best, run;
	bool whole = true;  // the run so far is the whole pattern so far

	void flush() noexcept {
		run.choose();
		if (run.size() != 0 &&
		    (best.size() == 0 || std::min<std::size_t>(run.size(), 4) > std::min<std::size_t>(best.size(), 4) ||
		     (run.size() >= std::min<std::size_t>(best.size(), 4) && run.commonness() < best.commonness())))
			best = run;
		run.clear();
	}
	// The bytes of a set of one character, or of one letter in both cases.
	[[nodiscard]] bool single(const char_set& set) noexcept {
		int bytes = 0;
		for (const std::uint64_t word : set.ascii)
			bytes += std::popcount(word);
		if (set.negated || set.classes != 0 || set.decimal || set.folds != char_set::fold::none)
			return false;
		if (set.count == 1 && bytes == 0) {
			char text[4];
			const std::size_t size = u::encode_utf8(of.singles[set.first], text);
			for (std::size_t i = 0; i < size; ++i)
				run.push(text[i], false);
			return true;
		}
		if (set.count != 0 || bytes == 0 || bytes > 2)
			return false;
		unsigned low = 0;
		while (!set.holds_byte(low))
			++low;
		if (bytes == 1) {
			run.push(static_cast<char>(low), false);
			return true;
		}
		if (!is_letter(low) || !set.holds_byte(low | 0x20) || (low & 0x20) != 0)
			return false;
		run.push(static_cast<char>(low), true);
		return true;
	}
	void walk(std::uint32_t at) noexcept {
		const node& n = nodes[at];
		switch (n.what) {
			case kind::empty:
				return;
			case kind::condition:
				whole = false;
				return;
			case kind::chars:
				if (run.size() + 4 > needle::kMax || !single(of.sets[n.set])) {
					flush();
					whole = false;
				}
				return;
			case kind::sequence:
				for (std::uint32_t one = n.child; one != kNone; one = nodes[one].next)
					walk(one);
				return;
			case kind::repeat:
				whole = false;
				if (n.min != 0)
					walk(n.child);
				flush();
				return;
			case kind::choice:
				whole = false;
				flush();
				return;
		}
	}
};

} // namespace

// --- the program ------------------------------------------------------------

namespace detail {

bool program::holds(const char_set& set, char32_t cp) const noexcept {
	bool in = set.decimal && u::category_of(cp) == u::category::nd;
	for (unsigned k = 0, left = set.classes; left != 0 && !in; ++k, left >>= 1)
		in = (left & 1) != 0 && u::in_class(static_cast<u::posix_class>(k), cp);
	for (std::uint32_t i = 0; i < set.count && !in; ++i)
		in = singles[set.first + i] == cp;
	if (!in && set.folds != char_set::fold::none) {
		const auto named = [&](char32_t c) {
			return c < 0x80 && (set.named[c / 64] >> (c % 64) & 1) != 0;
		};
		in = named(u::to_upper(cp)) ||
		     (set.folds == char_set::fold::bsd && named(u::to_lower(cp)));
	}
	return in != set.negated;
}

// --- the lazy DFA -----------------------------------------------------------

void automaton::build(const program& of, bool anywhere) {
	_of = &of;
	_anywhere = anywhere;
	_flushes = 0;
	_seen = {};

	// Bytes no set tells apart share a column.
	const unsigned bytes = of.utf8 ? 128 : 256;
	std::array<std::uint16_t, 256> group{};
	unsigned groups = 1;
	const auto divide = [&](auto&& in) {
		std::array<std::uint16_t, 256> split{};
		std::array<bool, 256> has_out{}, has_in{};
		for (unsigned b = 0; b < bytes; ++b)
			(in(b) ? has_in : has_out)[group[b]] = true;
		const unsigned before_split = groups;
		for (unsigned g = 0; g < before_split; ++g)
			if (has_in[g] && has_out[g])
				split[g] = static_cast<std::uint16_t>(groups++);
		if (groups == before_split)
			return;
		for (unsigned b = 0; b < bytes; ++b)
			if (in(b) && split[group[b]] != 0)
				group[b] = split[group[b]];
	};
	for (const char_set& set : of.sets)
		divide([&](unsigned b) { return set.holds_byte(b); });
	if (of.words)
		divide([](unsigned b) { return is_word(b) && b < 0x80; });
	if (of.nul_ends)
		divide([](unsigned b) { return b == 0; });

	_first_high = kFirst + groups;
	_columns = _first_high;
	_stride = _first_high + (!of.utf8 ? 0 : of.high_matters ? 32 : 1);
	_words = (_stride + 63) / 64;
	_members.assign(of.sets.size() * _words, 0);
	_kind.assign(_stride, before::other);
	_kind[kInvalidWord] = before::byte_word;
	_column.fill(kHighByte);
	for (unsigned b = 0; b < bytes; ++b)
		_column[b] = static_cast<std::uint16_t>(kFirst + group[b]);
	for (unsigned b = 0; b < bytes; ++b) {
		for (std::uint32_t s = 0; s < of.sets.size(); ++s)
			if (of.sets[s].holds_byte(b))
				set_member(s, _column[b]);
		_kind[_column[b]] = of.words && b < 0x80 && is_word(b) ? before::word : before::other;
	}
	_column['\n'] = kLineEnd;
	if (of.utf8 && !of.high_matters) {
		for (std::uint32_t s = 0; s < of.sets.size(); ++s)
			if (of.holds(of.sets[s], 0x4E00))
				set_member(s, _first_high);
		++_columns;
	}
	_mark.assign(of.code.size(), 0);
	_stamp = 0;
	flush();
	_flushes = 0;
}

std::size_t automaton::bytes_held() const noexcept {
	return _rows.capacity() * sizeof(std::uint32_t) + _pool.capacity() * sizeof(std::uint32_t) +
	       _states.capacity() * sizeof(state_record) + _buckets.capacity() * sizeof(std::uint32_t);
}

// THE BOUND. The table is thrown away whole when it reaches regex::kMaxTable and
// built again from the state the search is in. What a pattern costs when it
// needs more states than fit is then one `step` per character - a walk over the
// pattern's instructions, as a search without a table would do - and the memory
// stays where it is.
void automaton::flush() {
	++_flushes;
	_states.clear();
	_rows.clear();
	_pool.clear();
	_buckets.assign(64, 0);
	_starts = {};
	// Row 0 is no state: a transition of 0 is the end of every match.
	_states.push_back({});
	_rows.resize(_stride);
}

void automaton::add(tl::vector<std::uint32_t>& to, std::uint32_t at) {
	_stack.clear();
	_stack.push_back(at);
	while (!_stack.empty()) {
		at = _stack.back();
		_stack.pop_back();
		if (_mark[at] == _stamp)
			continue;
		_mark[at] = _stamp;
		const instruction& one = _of->code[at];
		if (one.what == op::split) {
			_stack.push_back(one.other);
			_stack.push_back(one.next);
		} else if (one.what == op::jump) {
			_stack.push_back(one.next);
		} else {
			to.push_back(at);
		}
	}
}

namespace {

// `std::sort` of integers lives in libc++'s dylib, which lesh does not load.
void put_in_order(tl::vector<std::uint32_t>& list) noexcept {
	if (list.size() > 32) {
		std::make_heap(list.begin(), list.end());
		std::sort_heap(list.begin(), list.end());
		return;
	}
	for (std::size_t i = 1; i < list.size(); ++i) {
		const std::uint32_t one = list[i];
		std::size_t at = i;
		for (; at > 0 && list[at - 1] > one; --at)
			list[at] = list[at - 1];
		list[at] = one;
	}
}

} // namespace

// The bytes at p that have the shape of one UTF-8 character, or 0.
[[nodiscard]] static unsigned loose_character(const char* p, const char* end) noexcept {
	const auto lead = static_cast<unsigned char>(*p);
	if (lead < 0xC2 || lead >= 0xFE)
		return 0;
	const unsigned size = 2 + (lead >= 0xE0) + (lead >= 0xF0) + (lead >= 0xF8) + (lead >= 0xFC);
	if (static_cast<std::size_t>(end - p) < size)
		return 0;
	for (unsigned i = 1; i < size; ++i)
		if ((static_cast<unsigned char>(p[i]) & 0xC0) != 0x80)
			return 0;
	const auto second = static_cast<unsigned char>(p[1]);
	const bool overlong = (lead == 0xE0 && second < 0xA0) || (lead == 0xF0 && second < 0x90) ||
	                      (lead == 0xF8 && second < 0x88) || (lead == 0xFC && second < 0x84);
	return overlong ? 0 : size;
}

// The state whose instructions are in `_next`.
std::uint32_t automaton::intern(before context) {
	if (!_of->words && context != before::line_start)
		context = before::other;
	if (!_of->line_starts && context == before::line_start)
		context = before::other;
	put_in_order(_next);
	std::uint32_t hash = 2166136261U ^ static_cast<std::uint32_t>(context);
	for (const std::uint32_t one : _next)
		hash = (hash ^ one) * 16777619U;
	hash ^= hash >> 15;
	const auto place = [&] {
		std::size_t at = hash & (_buckets.size() - 1);
		for (; _buckets[at] != 0; at = (at + 1) & (_buckets.size() - 1)) {
			const state_record& s = _states[_buckets[at] - 1];
			if (s.context == context && s.count == _next.size() &&
			    std::equal(_next.begin(), _next.end(), _pool.begin() + s.first))
				break;
		}
		return at;
	};
	std::size_t at = place();
	if (_buckets[at] != 0)
		return (_buckets[at] - 1) * _stride;

	if ((_rows.size() + _stride + _pool.size() + _next.size()) * sizeof(std::uint32_t) >
	    regex::kMaxTable) {
		flush();
		at = place();
	} else if (_states.size() * 2 >= _buckets.size()) {
		tl::vector<std::uint32_t> old;
		old.swap(_buckets);
		_buckets.assign(old.size() * 2, 0);
		for (const std::uint32_t entry : old) {
			if (entry == 0)
				continue;
			const state_record& s = _states[entry - 1];
			std::uint32_t h = 2166136261U ^ static_cast<std::uint32_t>(s.context);
			for (std::uint32_t i = 0; i < s.count; ++i)
				h = (h ^ _pool[s.first + i]) * 16777619U;
			h ^= h >> 15;
			std::size_t to = h & (_buckets.size() - 1);
			while (_buckets[to] != 0)
				to = (to + 1) & (_buckets.size() - 1);
			_buckets[to] = entry;
		}
		at = place();
	}
	const auto number = static_cast<std::uint32_t>(_states.size());
	_states.push_back({static_cast<std::uint32_t>(_pool.size()),
	                   static_cast<std::uint32_t>(_next.size()), context});
	_pool.append(_next.data(), _next.size());
	const std::size_t row = _rows.size();
	_rows.resize(row + _stride);
	std::fill(_rows.begin() + row, _rows.end(), kUnknown);
	_rows[row + kHighByte] = kDecode;
	_buckets[at] = number + 1;
	return static_cast<std::uint32_t>(row);
}

std::uint32_t automaton::start_state(before context) {
	std::uint32_t& known = _starts[static_cast<std::size_t>(context)];
	if (known == 0) {
		++_stamp;
		_next.clear();
		add(_next, _of->start);
		const std::uint32_t made = intern(context);
		_starts[static_cast<std::size_t>(context)] = made;
		return made;
	}
	return known;
}

bool automaton::holds(look condition, before context, std::uint32_t column) const noexcept {
	const bool behind = context == before::word || context == before::byte_word;
	const bool ahead = _kind[column] != before::other;
	// macOS's regexec takes either end of its text for a `\b`, whatever is there.
	const bool edge = _of->nul_ends && (context == before::line_start || context == before::cut ||
	                                    column == kLineEnd || column == _column[0]);
	switch (condition) {
		case look::line_start:     return context == before::line_start;
		case look::line_end:       return column == kLineEnd || (_of->nul_ends && column == _column[0]);
		case look::true_end:       return column == kLineEnd;
		case look::word_start:     return !behind && ahead;
		case look::word_end:       return behind && !ahead;
		case look::boundary:       return edge || behind != ahead;
		case look::inside:         return !edge && behind == ahead;
		case look::no_word_before: return context != before::word;
		case look::no_word_after:  return _kind[column] != before::word;
	}
	return false;
}

// What `state` becomes on a character of `column`, worked out and remembered.
std::uint32_t automaton::step(std::uint32_t state, std::uint32_t column) {
	const state_record from = _states[state / _stride];
	const unsigned long flushes = _flushes;
	// Zero is "never marked".
	if (_stamp > ~0U - 4) {
		_mark.assign(_mark.size(), 0);
		_stamp = 0;
	}

	// The conditions this character settles, and what they lead to.
	++_stamp;
	_now.clear();
	for (std::uint32_t i = 0; i < from.count; ++i) {
		const std::uint32_t one = _pool[from.first + i];
		_mark[one] = _stamp;
		_now.push_back(one);
	}
	bool matched = false;
	for (std::size_t i = 0; i < _now.size(); ++i) {
		const instruction& one = _of->code[_now[i]];
		if (one.what == op::match)
			matched = true;
		else if (one.what == op::assert_ && holds(one.condition, from.context, column))
			add(_now, one.next);
	}

	std::uint32_t result = matched ? kSpecial | kMatched : kSpecial;
	if (_anywhere && matched) {
		// Known: there is nothing further to ask of this line.
	} else if (column == kLineEnd) {
		if (_anywhere)
			result = start_state(before::line_start);
	} else {
		++_stamp;
		_next.clear();
		for (const std::uint32_t at : _now) {
			const instruction& one = _of->code[at];
			if (one.what == op::chars && in_set(one.set, column))
				add(_next, one.next);
		}
		if (_anywhere)
			add(_next, _of->start);
		if (!_next.empty()) {
			const std::uint32_t next =
				intern(_kind[column]);
			result = matched ? kSpecial | kMatched | next : next;
		}
	}
	if (flushes == _flushes)
		_rows[state + column] = result;
	return result;
}

std::uint32_t automaton::invalid(char byte) const noexcept {
	return _of->byte_words && is_word(static_cast<unsigned char>(byte)) ? kInvalidWord : kInvalid;
}

std::uint32_t automaton::column_of(char32_t cp, std::uint32_t& state) {
	if (!_of->high_matters)
		return _first_high;
	seen_character& seen = _seen[cp % _seen.size()];
	if (seen.cp == cp)
		return seen.column;
	const bool word = _of->words && is_word(cp);
	const auto sets = static_cast<std::uint32_t>(_of->sets.size());
	const auto fits = [&](std::uint32_t column) {
		if ((_kind[column] == before::word) != word)
			return false;
		for (std::uint32_t s = 0; s < sets; ++s)
			if (in_set(s, column) != _of->holds(_of->sets[s], cp))
				return false;
		return true;
	};
	std::uint32_t column = _first_high;
	while (column < _columns && !fits(column))
		++column;
	if (column == _stride) {
		// More kinds of character than columns. The table is started again, as
		// when it is full.
		const state_record from = _states[state / _stride];
		_next.clear();
		_next.append(_pool.data() + from.first, from.count);
		flush();
		state = intern(from.context);
		for (std::uint32_t s = 0; s < sets; ++s)
			for (std::uint32_t c = _first_high; c < _stride; ++c)
				_members[s * _words + c / 64] &= ~(std::uint64_t{1} << (c % 64));
		_seen = {};
		_columns = column = _first_high;
	}
	if (column == _columns) {
		++_columns;
		_kind[column] = word ? before::word : before::other;
		for (std::uint32_t s = 0; s < sets; ++s)
			if (_of->holds(_of->sets[s], cp))
				set_member(s, column);
	}
	_seen[cp % _seen.size()] = {cp, column};
	return column;
}

const char* automaton::find_line(const char* p, const char* end, before context) {
	std::uint32_t state = start_state(context);
	const std::uint32_t* rows = _rows.data();
	while (p < end) {
		std::uint32_t next = rows[state + _column[static_cast<unsigned char>(*p)]];
		if ((next & kSpecial) == 0) [[likely]] {
			state = next;
			++p;
			continue;
		}
		std::uint32_t column = _column[static_cast<unsigned char>(*p)];
		unsigned size = 1;
		if (next == kDecode) {
			const decoded d = decode_utf8(p, end);
			column = d.size == 0 ? invalid(*p) : column_of(d.cp, state);
			size = d.size == 0 ? 1 : d.size;
			next = _rows[state + column];
		}
		if (next == kUnknown)
			next = step(state, column);
		rows = _rows.data();
		if ((next & (kSpecial | kMatched)) == (kSpecial | kMatched))
			return p;
		state = next & kIndex;
		p += size;
	}
	return nullptr;
}

const char* automaton::longest(const char* p, const char* end, before context) {
	std::uint32_t state = start_state(context);
	const char* best = nullptr;
	for (;;) {
		std::uint32_t column = _column[static_cast<unsigned char>(*p)];
		std::uint32_t next = _rows[state + column];
		unsigned size = 1;
		if (next == kDecode) {
			const decoded d = decode_utf8(p, end);
			column = d.size == 0 ? invalid(*p) : column_of(d.cp, state);
			size = d.size == 0 ? 1 : d.size;
			if (d.size == 0 && _of->loose_dot)
				if (const unsigned loose = loose_character(p, end); loose != 0) {
					// Any character's column: they are told apart nowhere.
					size = loose;
					column = column_of(0x4E00, state);
				}
			next = _rows[state + column];
		}
		if (next == kUnknown)
			next = step(state, column);
		if ((next & kSpecial) != 0 && (next & kMatched) != 0)
			best = p;
		state = next & kIndex;
		if (state == 0)
			return best;
		p += size;
	}
}

} // namespace detail

// --- the regex --------------------------------------------------------------

namespace {

// Where a real one does not do what the pattern says: with a condition that is
// repeated or optional (`(\>|x)?a`, `(^b){2}`), in both; and macOS's regexec
// with a `$` in a group with more after it.
[[nodiscard]] bool misleads(const tl::vector<node>& nodes, std::uint32_t at, bool repeated,
                            bool followed, bool macos) {
	for (; at != kNone; at = nodes[at].next) {
		const node& n = nodes[at];
		if (n.what == kind::condition &&
		    (repeated || (macos && followed && n.condition == look::line_end)))
			return true;
		// The branches of a choice are linked the same way, and follow nothing.
		if (n.child != kNone &&
		    misleads(nodes, n.child, repeated || n.what == kind::repeat,
		                   followed || (n.what == kind::choice && n.next != kNone), macos))
			return true;
	}
	return false;
}

[[nodiscard]] bool chooses_a_condition(const tl::vector<node>& nodes) {
	bool choice = false, condition = false;
	for (const node& n : nodes) {
		choice = choice || n.what == kind::choice;
		condition = condition || n.what == kind::condition;
	}
	return choice && condition;
}

// One character after another, and at most the last of them repeated without an
// end. The nodes of the pattern are those from `first` on.
[[nodiscard]] bool is_plain(const tl::vector<node>& nodes, std::size_t first, std::uint32_t root) {
	std::uint32_t last = root;
	if (nodes[root].what == kind::sequence)
		for (last = nodes[root].child; nodes[last].next != kNone;)
			last = nodes[last].next;
	for (std::size_t i = first; i < nodes.size(); ++i) {
		const node& n = nodes[i];
		if (n.what == kind::choice ||
		    (n.what == kind::repeat && (i != last || n.max != kEndless ||
		                                nodes[n.child].what != kind::chars)))
			return false;
	}
	return true;
}

} // namespace

bool regex::compile(std::span<const std::string_view> patterns, const regex_options& options) {
	_options = options;
	_program.code.clear();
	_program.sets.clear();
	_program.singles.clear();
	_program.utf8 = options.utf8;
	_program.nul_ends = options.real == flavour::bsd;
	_program.words = options.whole_word;
	_program.line_starts = options.whole_line;
	_program.high_matters = false;
	_program.dot = _program.complex_set = false;
	_line_ready = _anchored_ready = _exact = _all = _empty = _digits = false;
	_plain = _fixed = true;
	_needle.clear();
	_set_size = 0;
	_resume = nullptr;
	_pairs.reset();

	tl::vector<node> nodes;
	std::uint32_t root = kNone;
	std::uint32_t last = kNone;
	std::size_t length = 0;
	for (const std::string_view one : patterns) {
		// As long as the instructions could be, so parsing is bounded too.
		if ((length += one.size()) > 4 * kMaxInstructions)
			return false;
		std::uint32_t parsed = kNone;
		const std::size_t first = nodes.size();
		if (!parser{nodes, _program, options}.parse(one, parsed))
			return false;
		if (nodes[parsed].what == kind::empty && !options.whole_line && !options.whole_word)
			_all = true;
		if (misleads(nodes, parsed, false, false, options.real == flavour::bsd))
			return false;
		_plain = _plain && is_plain(nodes, first, parsed);
		for (std::size_t i = first; i < nodes.size(); ++i)
			_fixed = _fixed && nodes[i].what != kind::choice && nodes[i].what != kind::repeat;
		// A root that is itself a member of a list may not be linked twice.
		nodes.push_back({.what = kind::sequence, .child = parsed});
		const auto wrapped = static_cast<std::uint32_t>(nodes.size() - 1);
		if (root == kNone)
			root = wrapped;
		else
			nodes[last].next = wrapped;
		last = wrapped;
	}
	if (root == kNone)
		return false;
	const bool several = patterns.size() > 1;
	if (several) {
		nodes.push_back({.what = kind::choice, .child = root});
		root = static_cast<std::uint32_t>(nodes.size() - 1);
	}
	for (const node& n : nodes)
		if (n.what == kind::condition && n.condition == look::line_start)
			_program.line_starts = true;
	for (const char_set& s : _program.sets)
		if (s.classes != 0 || s.decimal || s.count != 0 || s.folds != char_set::fold::none)
			_program.high_matters = options.utf8;
	if (_program.words && options.utf8)
		_program.high_matters = true;
	_program.byte_words = _program.words && options.utf8 && options.real == flavour::gnu;
	_program.loose_dot = options.real == flavour::gnu && options.utf8 && _program.dot &&
	                     !_program.complex_set && !_program.words && !options.ignore_case;
	for (const char_set& s : _program.sets)
		_digits = _digits || s.digits;
	if (_digits) {
		// What sends a pattern to the second matcher: a condition on words, a set
		// that says what is not in it, a class of more than ASCII.
		constexpr auto kDigit =
			static_cast<std::uint16_t>(1U << static_cast<unsigned>(u::posix_class::digit));
		if (_program.words)
			return false;
		for (const char_set& s : _program.sets)
			if ((s.classes & ~kDigit) != 0 || s.count != 0 || s.folds != char_set::fold::none ||
			    (s.negated && (s.classes != 0 || s.named[0] != 0 || s.named[1] != 0)))
				return false;
	}

	emitter out{nodes, _program};
	std::uint32_t next = out.add({op::match, {}, 0, 0, 0});
	if (options.whole_line)
		next = out.add({op::assert_, look::true_end, 0, next, 0});
	if (options.whole_word)
		next = out.add({op::assert_, look::no_word_after, 0, next, 0});
	next = out.emit(root, next);
	if (options.whole_word)
		next = out.add({op::assert_, look::no_word_before, 0, next, 0});
	if (options.whole_line)
		next = out.add({op::assert_, look::line_start, 0, next, 0});
	_program.start = next;
	if (out.full())
		return false;

	if (options.filter) {
		required want{nodes, _program, {}, {}};
		want.walk(root);
		want.flush();
		_needle = want.best;
		if (_needle.size() == 0) {
			std::uint32_t top = root;
			while (nodes[top].what == kind::sequence && nodes[nodes[top].child].next == kNone)
				top = nodes[top].child;
			if (nodes[top].what == kind::choice) {
				for (std::uint32_t one = nodes[top].child; one != kNone; one = nodes[one].next) {
					required branch{nodes, _program, {}, {}};
					branch.walk(one);
					branch.flush();
					if (_set_size == kMaxSet || branch.best.size() < 2) {
						_set_size = 0;
						break;
					}
					_set[_set_size++] = branch.best;
				}
			}
		}
		_exact = want.whole && _needle.size() != 0 && _needle.size() < needle::kMax - 4 &&
		         !options.whole_line && !options.whole_word;
	}
	build_filter();
	if (!options.filter) {
		_can_start.fill(~std::uint64_t{0});
		_pairs.reset();
	}
	// macOS's regexec does not match an empty line with `a\>|b*`.
	return options.real != flavour::bsd || !_empty || !chooses_a_condition(nodes);
}

// WHAT A MATCH'S FIRST BYTES MAY BE, read off the instructions: level i holds
// every instruction that can take byte i of a match, with every condition taken
// as true, so what the levels allow is never less than what a match has. A
// character above U+007F ends it, at its first byte: how many bytes it has is
// not known.
void regex::build_filter() {
	tl::vector<std::uint32_t> level, after, stack;
	tl::vector<std::uint32_t> mark(_program.code.size(), 0), held(_program.code.size(), 0);
	std::uint32_t stamp = 0;
	const auto close = [&](std::uint32_t from, tl::vector<std::uint32_t>& into) {
		bool ends = false;
		++stamp;
		into.clear();
		stack.push_back(from);
		while (!stack.empty()) {
			const std::uint32_t at = stack.back();
			stack.pop_back();
			if (mark[at] == stamp)
				continue;
			mark[at] = stamp;
			const detail::instruction& one = _program.code[at];
			if (one.what == op::match)
				ends = true;
			else if (one.what == op::chars)
				into.push_back(at);
			else
				stack.push_back(one.next);
			if (one.what == op::split)
				stack.push_back(one.other);
		}
		return ends;
	};
	const auto set_of = [&](std::uint32_t at) -> const char_set& {
		return _program.sets[_program.code[at].set];
	};
	const auto high = [&](std::uint32_t at) {
		return _program.utf8 && may_hold_high(set_of(at));
	};
	const auto bytes_of = [&](std::uint32_t at) {
		std::array<std::uint64_t, 4> bytes = set_of(at).ascii;
		if (high(at))
			bytes[3] |= 0x001FFFFFFFFFFFFCU;  // 0xC2 to 0xF4
		return bytes;
	};
	const auto each = [](const std::array<std::uint64_t, 4>& bytes, auto&& with) {
		for (unsigned word = 0; word < 4; ++word)
			for (std::uint64_t left = bytes[word]; left != 0; left &= left - 1)
				with(static_cast<std::uint8_t>(word * 64 + static_cast<unsigned>(std::countr_zero(left))));
	};

	_can_start.fill(0);
	if (close(_program.start, level)) {
		_empty = true;
		_can_start.fill(~std::uint64_t{0});
		return;
	}
	for (const std::uint32_t at : level) {
		const auto bytes = bytes_of(at);
		for (unsigned i = 0; i < 4; ++i)
			_can_start[i] |= bytes[i];
	}
	if (_needle.size() != 0 || _set_size != 0)
		return;

	// A pair table that lets most of the text through is no filter, and what it
	// would cost to fill says which those are.
	std::size_t work = 0;
	unsigned length = 1;
	for (; length < pair_filter::kMaxLength; ++length) {
		tl::vector<std::uint32_t> next;
		bool ends = false;
		const std::uint32_t round = length;
		for (const std::uint32_t at : level)
			ends = ends || high(at);
		if (ends)
			break;
		for (const std::uint32_t at : level) {
			ends = close(_program.code[at].next, after) || ends;
			if (ends)
				break;
			const auto first = bytes_of(at);
			std::array<std::uint64_t, 4> second{};
			for (const std::uint32_t to : after) {
				const auto more = bytes_of(to);
				for (unsigned i = 0; i < 4; ++i)
					second[i] |= more[i];
				if (held[to] != round) {
					held[to] = round;
					next.push_back(to);
				}
			}
			each(first, [&](std::uint8_t a) {
				each(second, [&](std::uint8_t b) {
					_pairs.allow(length - 1, a, b);
					++work;
				});
			});
			if (work > 8192) {
				_pairs.set_length(0);
				return;
			}
		}
		if (ends)
			break;
		level.swap(next);
	}
	_pairs.set_length(length);
}

bool regex::takes_high() const noexcept {
	return std::any_of(_program.sets.begin(), _program.sets.end(), may_hold_high);
}

std::size_t regex::bytes_held() const noexcept {
	return sizeof *this + _line.bytes_held() + _anchored.bytes_held();
}

const char* regex::next_of_set(const char* p, const char* end) {
	const char* first = end;
	for (std::size_t i = 0; i < _set_size; ++i) {
		if (_set_at[i] == nullptr || _set_at[i] < p) {
			const char* const at = _set[i].find(p, end);
			_set_at[i] = at != nullptr ? at : end;
		}
		first = std::min(first, _set_at[i]);
	}
	return first == end ? nullptr : first;
}

bool regex::find(const char* p, const char* end, line& out) {
	if (_set_size != 0) {
		if (p != _resume || end != _set_end)
			_set_at.fill(nullptr);
		_set_end = end;
		_resume = nullptr;
	}
	const auto at_line_of = [&](const char* begin, const char* hit) {
		while (hit != begin && hit[-1] != '\n')
			--hit;
		return hit;
	};
	const auto end_of = [&](const char* from) {
		return static_cast<const char*>(
			std::memchr(from, '\n', static_cast<std::size_t>(end - from)));
	};
	if (p >= end)
		return false;
	if (_all) {
		out = {p, end_of(p)};
		return true;
	}
	const auto test = [&](const char* from, const char* to) {
		if (!_line_ready) {
			_line.build(_program, true);
			_line_ready = true;
		}
		return _line.find_line(from, to);
	};
	// A filter that stops at every other line costs more than it saves: what it
	// finds is counted, and one that finds too much is left.
	const bool by_needle = _needle.size() != 0;
	const bool by_set = _set_size != 0;
	unsigned stops = 0;
	const char* const from = p;
	while (by_needle || by_set || _pairs.usable()) {
		const char* const hit = by_needle ? _needle.find(p, end)
		                        : by_set  ? next_of_set(p, end)
		                                  : _pairs.find(p, end);
		if (hit == nullptr)
			return false;
		const char* const begin = at_line_of(p, hit);
		const char* const close = end_of(hit);
		if (_exact || test(begin, close + 1) != nullptr) {
			out = {begin, close};
			_resume = close + 1;
			return true;
		}
		p = close + 1;
		if (p == end)
			return false;
		if (++stops >= 16 && static_cast<std::size_t>(p - from) / stops < 128)
			break;
	}
	const char* const hit = test(p, end);
	if (hit == nullptr)
		return false;
	out = {at_line_of(p, hit), end_of(hit)};
	return true;
}

detail::automaton::before regex::context_at(const line& in, const char* at,
                                            bool split) const noexcept {
	using before = detail::automaton::before;
	if (at == in.begin)
		return before::line_start;
	if (split)
		return before::cut;
	if (!_program.words)
		return before::other;
	if (!_program.utf8 || static_cast<unsigned char>(at[-1]) < 0x80)
		return static_cast<unsigned char>(at[-1]) < 0x80 && is_word(static_cast<unsigned char>(at[-1]))
		           ? before::word
		           : before::other;
	for (const char* s = at - 1; s >= in.begin && at - s <= 4; --s)
		if (const decoded d = decode_utf8(s, at); d.size == static_cast<unsigned>(at - s))
			return is_word(d.cp) ? before::word : before::other;
	return _program.byte_words && is_word(static_cast<unsigned char>(at[-1])) ? before::byte_word
	                                                                          : before::other;
}

const char* regex::longest(const line& in, const char* at, bool split) {
	const auto first = static_cast<unsigned char>(*at);
	if ((_can_start[first / 64] >> (first % 64) & 1) == 0)
		return nullptr;
	if (!_anchored_ready) {
		_anchored.build(_program, false);
		_anchored_ready = true;
	}
	return _anchored.longest(at, in.end, context_at(in, at, split));
}

bool regex::span(const line& in, const char* from, bool split, const char*& begin,
                 const char*& end) {
	// Every start is tried in turn, so one that reads far and fails would be
	// paid for once per character: a long rest is asked first whether it has a
	// match at all.
	if (in.end - from > 256 && !_program.loose_dot) {
		if (!_line_ready) {
			_line.build(_program, true);
			_line_ready = true;
		}
		if (_line.find_line(from, in.end + 1, context_at(in, from, split)) == nullptr)
			return false;
	}
	for (const char* at = from;;) {
		if (const char* const to = longest(in, at, split && at == from); to != nullptr) {
			begin = at;
			end = to;
			return true;
		}
		if (at == in.end)
			return false;
		const unsigned size = _program.utf8 ? decode_utf8(at, in.end).size : 1;
		at += size == 0 ? 1 : size;
	}
}

} // namespace lesh::leshnici::coreutils::grep
