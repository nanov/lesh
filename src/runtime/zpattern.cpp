#include "runtime/zpattern.h"

#include "substrate/grapheme.h"
#include "substrate/numeric.h"
#include "substrate/unicode_ctype.h"
#include "runtime/zsh_options.h"

#include <cstring>
#include <tuple>
#include <utility>

namespace lesh::runtime {

namespace {

constexpr uint32_t kNone = UINT32_MAX;
constexpr uint64_t kUnbounded = UINT64_MAX;
constexpr size_t npos = static_cast<size_t>(-1);
// Past this many nodes a pattern is refused as a bad one: `x(#c100000)` unrolls.
constexpr size_t kMaxNodes = size_t{1} << 16;
// Groups nested deeper than this are refused too: the parser recurses on them.
constexpr int kMaxDepth = 64;

// (#i) and (#l) fold by the simple case mapping (#397), as zsh's towlower:
// `(#i)é` matches `É`, `(#i)ẞ` matches `ß` and `(#i)k` the Kelvin sign, while
// `(#i)ς` does not match `Σ`, whose lowercase is `σ`. ASCII never reads a table.
// A byte that starts no character is packed above the codespace and folds to
// itself. The table lookups stay out of line: an ASCII character pays one
// compare for them (measured: +0.2% instructions on an `(#i)` match).
[[gnu::noinline]] char32_t wide_lower(char32_t c) noexcept {
	return c > 0x10FFFF ? c : unicode::to_lower(c);
}
[[gnu::noinline]] char32_t wide_upper(char32_t c) noexcept {
	return c > 0x10FFFF ? c : unicode::to_upper(c);
}
inline char32_t lower(char32_t c) noexcept {
	if (c >= 0x80) [[unlikely]]
		return wide_lower(c);
	return c >= 'A' && c <= 'Z' ? c + 32 : c;
}
inline char32_t upper(char32_t c) noexcept {
	if (c >= 0x80) [[unlikely]]
		return wide_upper(c);
	return c >= 'a' && c <= 'z' ? c - 32 : c;
}

} // namespace

struct extended_pattern::ast {
	enum class kind : uint8_t {
		empty, seq, alt, chr, any, star, bracket, num, repeat, group, exclude, negate, at_start, at_end,
		slack
	};
	kind what = kind::empty;
	uint8_t fold = 0;
	uint8_t group = 0;          // group: its number, 1-based
	uint8_t errors = 0;         // what `(#aN)` allows here
	uint32_t first = kNone;     // first child
	uint32_t sibling = kNone;   // next child of the same parent
	char32_t value = 0;
	uint32_t at = 0;
	uint64_t low = 0;           // num bounds; repeat min and max; chr: see node
	uint64_t high = 0;
};

namespace {

using ast = extended_pattern::ast;

// zsh's pattern grammar, read into a tree. See zpattern.h for what it accepts.
struct parser {
	std::string_view p;
	uint8_t dialect;
	tl::vector<ast>& tree;
	size_t i = 0;
	uint8_t fold = 0;
	uint8_t errors = 0;
	uint8_t most_errors = 0;
	bool backrefs = false;
	bool any_backrefs = false;
	bool whole = false;
	unsigned groups = 0;
	int depth = 0;
	int bare = 0;  // pattern_bash: literal `(` open in this group, whose `)` are literal too
	bool bad = false;

	[[nodiscard]] bool extended() const noexcept { return (dialect & pattern_extended) != 0; }
	[[nodiscard]] bool ksh() const noexcept { return (dialect & pattern_ksh) != 0; }

	[[nodiscard]] uint8_t initial_fold() const noexcept {
		return (dialect & pattern_nocase) != 0 ? 1 : 0;
	}
	[[nodiscard]] bool bash() const noexcept { return (dialect & pattern_bash) != 0; }

	uint32_t add(ast::kind what) {
		ast a;
		a.what = what;
		a.fold = fold;
		a.errors = errors;
		tree.push_back(a);
		return static_cast<uint32_t>(tree.size() - 1);
	}

	// Links `kids` under `parent`, in order.
	void adopt(uint32_t parent, const uint32_t* kids, size_t count) {
		uint32_t previous = kNone;
		for (size_t k = 0; k < count; ++k) {
			if (previous == kNone)
				tree[parent].first = kids[k];
			else
				tree[previous].sibling = kids[k];
			previous = kids[k];
		}
	}

	// zsh's rule for a `~` that excludes: not before the end of a segment,
	// which is the end, `|`, `)` or another `~` - `foo~` and `(foo~|)` hold a
	// literal one - though `~/` still excludes.
	[[nodiscard]] bool at_tilde() const noexcept {
		if (!extended() || i >= p.size() || p[i] != '~' || i + 1 >= p.size())
			return false;
		const char c = p[i + 1];
		return c == '/' || !(c == '|' || c == ')' || c == '~');
	}

	// `one` and then as many characters more as there are errors left.
	uint32_t slackened(uint32_t one) {
		if (errors == 0 || bad) [[likely]]
			return one;
		const uint32_t kids[] = {one, add(ast::kind::slack)};
		const uint32_t s = add(ast::kind::seq);
		adopt(s, kids, 2);
		return s;
	}

	uint32_t alternation(bool paren) {
		tl::vector<uint32_t> kids;
		kids.push_back(paren ? exclusion(paren) : slackened(exclusion(paren)));
		while (!bad && i < p.size() && p[i] == '|') {
			++i;
			// At the top, each alternative starts from no flags, as zsh's
			// patcompswitch resets them; inside a group they carry on.
			if (!paren) {
				fold = initial_fold();
				backrefs = false;
				errors = 0;
			}
			kids.push_back(paren ? exclusion(paren) : slackened(exclusion(paren)));
		}
		if (kids.size() == 1)
			return kids[0];
		const uint32_t a = add(ast::kind::alt);
		adopt(a, kids.data(), kids.size());
		return a;
	}

	uint32_t exclusion(bool paren) {
		const uint32_t main = branch(paren);
		if (!at_tilde())
			return main;
		tl::vector<uint32_t> kids;
		kids.push_back(main);
		// What is excluded is matched exactly, unless it says otherwise itself.
		const uint8_t saved_errors = errors;
		while (!bad && at_tilde()) {
			++i;
			errors = 0;
			kids.push_back(slackened(branch(paren)));
		}
		errors = saved_errors;
		const uint32_t e = add(ast::kind::exclude);
		adopt(e, kids.data(), kids.size());
		return e;
	}

	// Two characters written side by side, which may be swapped in the subject.
	void join(const tl::vector<uint32_t>& kids, uint32_t one) {
		const ast& now = tree[one];
		if (joins && now.what == ast::kind::chr && !kids.empty())
			if (ast& before = tree[kids.back()]; before.what == ast::kind::chr)
				before.low = 1;
		joins = now.what == ast::kind::chr;
	}
	bool joins = false;  // the piece before was a character no flag stands after

	uint32_t branch(bool paren) {
		tl::vector<uint32_t> kids;
		joins = false;
		while (!bad && i < p.size()) {
			const char c = p[i];
			if ((c == '|' && (paren || !bash())) || (c == ')' && paren && bare == 0) || at_tilde())
				break;
			if (c == ')' && paren)
				--bare;
			if (c == '^' && extended()) {
				// The rest of the branch, negated.
				++i;
				const uint8_t saved_errors = std::exchange(errors, 0);
				const uint32_t rest = slackened(branch(paren));
				errors = saved_errors;
				const uint32_t n = add(ast::kind::negate);
				tree[n].first = rest;
				kids.push_back(n);
				break;
			}
			const bool grouped = p[i] == '(' || (ksh() && p.substr(i + 1, 1) == "(");
			const uint32_t one = piece(paren);
			if (errors != 0 && !grouped && one != kNone) [[unlikely]]
				join(kids, one);
			if (one != kNone)
				kids.push_back(one);
			else
				joins = false;
		}
		if (kids.size() == 1)
			return kids[0];
		const uint32_t s = add(kids.empty() ? ast::kind::empty : ast::kind::seq);
		adopt(s, kids.data(), kids.size());
		return s;
	}

	// `(#cN,M)` at i: its bounds, consumed. False, consuming nothing, when it
	// is not one.
	bool counts(uint64_t& low, uint64_t& high) {
		if (!extended() || p.substr(i, 3) != "(#c")
			return false;
		size_t j = i + 3;
		const auto number = [&](uint64_t& out) {
			const lesh::digit_run digits = lesh::scan_digits(p.substr(j), 10, kUnbounded - 1);
			j += digits.consumed;
			out = digits.value;
			return digits.consumed != 0;
		};
		const bool has_low = number(low);
		if (!has_low)
			low = 0;
		if (j < p.size() && p[j] == ',') {
			++j;
			if (!number(high))
				high = kUnbounded;
		} else {
			if (!has_low) {
				bad = true;
				return false;
			}
			high = low;
		}
		if (j >= p.size() || p[j] != ')' || high < low) {
			bad = true;
			return false;
		}
		i = j + 1;
		return true;
	}

	uint32_t piece(bool paren) {
		uint32_t atom = this->atom(paren);
		if (atom == kNone || bad)
			return atom;
		const ast::kind k = tree[atom].what;
		if (k == ast::kind::at_start || k == ast::kind::at_end)
			return atom;
		// zsh refuses to repeat a star: `*#` and `*(#c2)` are bad patterns.
		if (k == ast::kind::star && extended() && i < p.size() &&
		    (p[i] == '#' || p.substr(i, 3) == "(#c")) {
			bad = true;
			return kNone;
		}
		uint64_t low = 0, high = 0;
		if (extended() && i < p.size() && p[i] == '#') {
			++i;
			low = 0;
			if (i < p.size() && p[i] == '#') {
				++i;
				low = 1;
			}
			high = kUnbounded;
		} else if (!counts(low, high)) {
			return atom;
		}
		const uint32_t r = add(ast::kind::repeat);
		tree[r].first = atom;
		tree[r].low = low;
		tree[r].high = high;
		return r;
	}

	uint32_t literal(char32_t value) {
		const uint32_t a = add(ast::kind::chr);
		tree[a].value = value;
		return a;
	}

	uint32_t literal_at() {
		size_t length = 1;
		const char32_t v = pattern_detail::read_char(p, i, length);
		i += length;
		return literal(v);
	}

	// `(` at i opens a group: its contents, or kNone with nothing consumed
	// when it never closes - then the `(` is a literal one, as an unclosed `[`
	// is. `wrap` is ksh's operator before it, or '\0'.
	uint32_t group(char wrap) {
		const size_t open = i;
		const uint8_t saved_fold = fold;
		const uint8_t saved_errors = errors;
		const bool saved_backrefs = backrefs;
		const unsigned saved_groups = groups;
		const uint8_t number = backrefs && groups < pattern_captures::kMax ? static_cast<uint8_t>(++groups) : 0;
		if (++depth > kMaxDepth) {
			bad = true;
			return kNone;
		}
		++i;
		const int saved_bare = std::exchange(bare, 0);
		const uint32_t inner = alternation(true);
		bare = saved_bare;
		--depth;
		fold = saved_fold;
		errors = saved_errors;
		joins = false;
		backrefs = saved_backrefs;
		if (bad)
			return kNone;
		if (i >= p.size() || p[i] != ')') {
			i = open;
			groups = saved_groups;
			return kNone;
		}
		++i;
		uint32_t g = inner;
		if (number != 0) {
			g = add(ast::kind::group);
			tree[g].first = inner;
			tree[g].group = number;
		}
		if (wrap == '\0' || wrap == '@')
			return g;
		if (wrap == '!') {
			const uint32_t n = add(ast::kind::negate);
			tree[n].first = g;
			return n;
		}
		const uint32_t r = add(ast::kind::repeat);
		tree[r].first = g;
		tree[r].low = wrap == '+' ? 1 : 0;
		tree[r].high = wrap == '?' ? 1 : kUnbounded;
		return r;
	}

	// `(#...)` at i: a flag group. Sets the flags it names and returns kNone,
	// or returns the zero-width atom for (#s) and (#e).
	uint32_t flags() {
		size_t j = i + 2;
		uint32_t result = kNone;
		while (j < p.size() && p[j] != ')') {
			const char c = p[j++];
			switch (c) {
				case 'i': fold = 1; break;
				case 'l': fold = 2; break;
				case 'I': fold = 0; break;
				case 'b': backrefs = any_backrefs = true; break;
				case 'B': backrefs = false; break;
				case 'm': whole = true; break;
				case 'M': break;
				case 'u': case 'U': break;
				case 's': result = add(ast::kind::at_start); break;
				case 'e': result = add(ast::kind::at_end); break;
				case 'a': {
					const lesh::digit_run digits = lesh::scan_digits(p.substr(j), 10, 255);
					if (digits.consumed == 0 || digits.value > 254) {
						bad = true;
						return kNone;
					}
					j += digits.consumed;
					errors = static_cast<uint8_t>(digits.value);
					most_errors = std::max(most_errors, errors);
					break;
				}
				case 'q':
					// A glob qualifier: the matcher ignores all of it.
					while (j < p.size() && p[j] != ')')
						++j;
					break;
				default:
					// (#c...) with nothing before it, or a flag zsh lacks.
					bad = true;
					return kNone;
			}
		}
		if (j >= p.size()) {
			bad = true;
			return kNone;
		}
		i = j + 1;
		return result;
	}

	// `<N-M>` at i: a numeric range, or kNone with nothing consumed.
	uint32_t numeric() {
		const uint64_t limit = static_cast<uint64_t>(
			lesh::policy_for(lesh::numeric_site::numeric_range_bound).high);
		size_t j = i + 1;
		const lesh::digit_run low = lesh::scan_digits(p.substr(j), 10, limit);
		j += low.consumed;
		if (j >= p.size() || p[j] != '-')
			return kNone;
		++j;
		const lesh::digit_run high = lesh::scan_digits(p.substr(j), 10, limit);
		j += high.consumed;
		if (j >= p.size() || p[j] != '>')
			return kNone;
		i = j + 1;
		const uint32_t a = add(ast::kind::num);
		tree[a].low = low.value;
		tree[a].high = high.consumed != 0 ? high.value : kUnbounded;
		return a;
	}

	uint32_t atom(bool /*paren*/) {
		const char c = p[i];
		const bool before_paren = i + 1 < p.size() && p[i + 1] == '(';
		if (ksh() && before_paren && (c == '@' || c == '*' || c == '+' || c == '?' || c == '!')) {
			++i;
			// `@(#I)` is the flag, as zsh reads it: the operator wraps nothing.
			if (c == '@' && extended() && i + 1 < p.size() && p[i + 1] == '#')
				return flags();
			if (const uint32_t g = group(c); g != kNone || bad)
				return g;
			--i;
			// Not a group after all: the operator as itself.
		}
		switch (c) {
			case '\\':
				if (i + 1 < p.size()) {
					++i;
					return literal_at();
				}
				++i;
				return literal('\\');
			case '?':
				++i;
				return add(ast::kind::any);
			case '*':
				++i;
				return add(ast::kind::star);
			case '[': {
				size_t past = i;
				bool well_formed = true;
				std::ignore = pattern_detail::bracket(p, past, 0, well_formed);
				if (!well_formed) {
					++i;
					return literal('[');
				}
				const uint32_t a = add(ast::kind::bracket);
				tree[a].at = static_cast<uint32_t>(i);
				i = past;
				return a;
			}
			case '<':
				if ((dialect & pattern_numeric) != 0) {
					if (const uint32_t n = numeric(); n != kNone)
						return n;
				}
				break;
			case '#':
				// A `#` with nothing to repeat.
				if (extended()) {
					bad = true;
					return kNone;
				}
				break;
			case '(':
				if (extended() && i + 1 < p.size() && p[i + 1] == '#')
					return flags();
				if (!bash())
					if (const uint32_t g = group('\0'); g != kNone || bad)
						return g;
				++i;
				++bare;
				return literal('(');
			default:
				break;
		}
		return literal_at();
	}
};

} // namespace

// --- the graph ---------------------------------------------------------------

uint32_t extended_pattern::emit(const tl::vector<ast>& tree, uint32_t at, uint32_t next) noexcept {
	if (_nodes.size() >= kMaxNodes) {
		_too_big = true;
		return next;
	}
	const ast a = tree[at];
	const auto add = [&](node::kind what, uint32_t successor) {
		node n;
		n.what = what;
		n.fold = a.fold;
		n.slot = a.errors;
		n.next = successor;
		_nodes.push_back(n);
		return static_cast<uint32_t>(_nodes.size() - 1);
	};
	const auto children = [&](tl::vector<uint32_t>& out) {
		for (uint32_t k = a.first; k != kNone; k = tree[k].sibling)
			out.push_back(k);
	};
	switch (a.what) {
		case ast::kind::empty:
			return next;
		case ast::kind::chr: {
			const uint32_t n = add(node::kind::chr, next);
			_nodes[n].value = a.value;
			_nodes[n].low = a.low;
			return n;
		}
		case ast::kind::any: return add(node::kind::any, next);
		case ast::kind::star: return add(node::kind::star, next);
		case ast::kind::at_start: return add(node::kind::at_start, next);
		case ast::kind::at_end: return add(node::kind::at_end, next);
		case ast::kind::slack: return add(node::kind::slack, next);
		case ast::kind::bracket: {
			const uint32_t n = add(node::kind::bracket, next);
			_nodes[n].at = a.at;
			return n;
		}
		case ast::kind::num: {
			const uint32_t n = add(node::kind::num, next);
			_nodes[n].low = a.low;
			_nodes[n].high = a.high;
			_nodes[n].at = _numbers++;
			return n;
		}
		case ast::kind::seq: {
			tl::vector<uint32_t> kids;
			children(kids);
			for (size_t k = kids.size(); k-- > 0;)
				next = emit(tree, kids[k], next);
			return next;
		}
		case ast::kind::alt: {
			tl::vector<uint32_t> kids;
			children(kids);
			uint32_t start = emit(tree, kids.back(), next);
			for (size_t k = kids.size() - 1; k-- > 0;) {
				const uint32_t s = add(node::kind::split, 0);
				const uint32_t first = emit(tree, kids[k], next);
				_nodes[s].next = first;
				_nodes[s].alt = start;
				start = s;
			}
			return start;
		}
		case ast::kind::group: {
			const uint16_t slot = static_cast<uint16_t>(2 * (a.group - 1));
			const uint32_t close = add(node::kind::close, next);
			_nodes[close].slot = static_cast<uint16_t>(slot + 1);
			const uint32_t body = emit(tree, a.first, close);
			const uint32_t open = add(node::kind::open, body);
			_nodes[open].slot = slot;
			return open;
		}
		case ast::kind::repeat: {
			uint32_t tail = next;
			if (a.high == kUnbounded) {
				const uint32_t loop = add(node::kind::split, 0);
				const uint32_t body = emit(tree, a.first, loop);
				_nodes[loop].next = body;
				_nodes[loop].alt = next;
				tail = loop;
			} else {
				for (uint64_t k = a.low; k < a.high && !_too_big; ++k) {
					const uint32_t s = add(node::kind::split, 0);
					const uint32_t body = emit(tree, a.first, tail);
					_nodes[s].next = body;
					_nodes[s].alt = next;
					tail = s;
				}
			}
			for (uint64_t k = 0; k < a.low && !_too_big; ++k)
				tail = emit(tree, a.first, tail);
			return tail;
		}
		case ast::kind::exclude:
		case ast::kind::negate: {
			tl::vector<uint32_t> kids;
			children(kids);
			uint32_t main;
			size_t from = 1;
			if (a.what == ast::kind::negate) {
				node star;
				star.what = node::kind::star;
				star.next = 0;
				_nodes.push_back(star);
				main = static_cast<uint32_t>(_nodes.size() - 1);
				from = 0;
			} else {
				main = emit(tree, kids[0], 0);
			}
			tl::vector<uint32_t> excluded;
			for (size_t k = from; k < kids.size(); ++k)
				excluded.push_back(emit(tree, kids[k], 0));
			const uint32_t span = add(node::kind::span, next);
			_nodes[span].alt = main;
			_nodes[span].low = _exclusions.size();
			_nodes[span].high = excluded.size();
			for (const uint32_t x : excluded)
				_exclusions.push_back(x);
			return span;
		}
	}
	return next;
}

bool extended_pattern::compile(std::string_view pattern, uint8_t dialect) noexcept {
	_pattern = pattern;
	_nodes.clear();
	_exclusions.clear();
	_numbers = 0;
	_dead_in = {};
	_too_big = false;
	tl::vector<ast> tree;
	parser ps{pattern, dialect, tree};
	ps.fold = ps.initial_fold();
	uint32_t root = kNone;
	if (!pattern.empty())
		root = ps.alternation(false);
	if (ps.bad || (root != kNone && ps.i != pattern.size())) {
		_nodes.clear();
		return false;
	}
	node end;
	_nodes.push_back(end);  // node 0: the end of every program
	_start = root == kNone ? 0 : emit(tree, root, 0);
	_groups = ps.groups;
	_backrefs = ps.any_backrefs;
	_whole = ps.whole;
	_errors = ps.most_errors;
	_longest = (dialect & pattern_bash) != 0;
	if (_too_big) {
		_nodes.clear();
		return false;
	}
	return true;
}

// --- matching ----------------------------------------------------------------

struct extended_pattern::context {
	std::string_view text;
	size_t base;     // the first position a state is kept for
	size_t limit;    // nothing reads at or past this
	size_t width;    // limit - base + 1
	size_t visited;  // this context's first word in _visited
	size_t ends;     // and in _ends, when recording
	bool record;     // take any end rather than `limit` alone
	size_t* first;   // recording: where the first end goes, or null to collect them all
	bool period;
	bool ascii;
};

// The errors a state was reached with are part of it: `layers` states for each
// (node, position), and an end's bits likewise.
struct extended_pattern::approximate : context {
	size_t layers;
	uint32_t errors;  // what the walk starts with
};

namespace {

// A choice's node, and above it the errors: kMaxNodes is well below.
constexpr unsigned kErrorShift = 24;
static_assert(kMaxNodes <= size_t{1} << kErrorShift);


struct region {
	tl::vector<uint64_t>& words;
	size_t at;
	size_t saved;
	region(tl::vector<uint64_t>& w, size_t bits) : words(w), at(w.size()), saved(w.size()) {
		const size_t count = (bits + 63) / 64;
		words.resize(at + count);
		if (count != 0)
			std::memset(words.data() + at, 0, count * sizeof(uint64_t));
	}
	~region() { words.resize(saved); }
	region(const region&) = delete;
	region& operator=(const region&) = delete;
};

// Whether `v` is the character of the node `x`, as its flags have it.
[[gnu::always_inline]] inline bool is_character(const extended_pattern::node& x, char32_t v) noexcept {
	if (x.fold == 0)
		return v == x.value;
	if (x.fold == 1)
		return lower(v) == lower(x.value);
	return v == x.value || (upper(x.value) != x.value && v == upper(x.value));
}

[[gnu::always_inline]] inline bool in_bracket(std::string_view pattern, const extended_pattern::node& x,
                                              char32_t v) noexcept {
	size_t past = x.at;
	bool well_formed = true;
	const bool ok = pattern_detail::bracket(pattern, past, v, well_formed);
	if (x.fold == 0 || lower(v) == upper(v))
		return ok;
	// Either case of the subject, before any negation.
	const bool negated =
		x.at + 1 < pattern.size() && (pattern[x.at + 1] == '!' || pattern[x.at + 1] == '^');
	size_t again = x.at;
	const bool second =
		pattern_detail::bracket(pattern, again, lower(v) == v ? upper(v) : lower(v), well_formed);
	return negated ? ok && second : ok || second;
}

} // namespace

template <bool Approximate>
bool extended_pattern::run(context& c, uint32_t start, size_t from) const noexcept {
	const size_t layers = Approximate ? static_cast<const approximate&>(c).layers : 1;
	uint32_t errors = Approximate ? static_cast<const approximate&>(c).errors : 0;
	// The node with the errors made so far, as a choice keeps it.
	const auto with = [&](uint32_t node) { return Approximate ? node | errors << kErrorShift : node; };
	const size_t stack_base = _stack.size();
	const uint32_t log_base = static_cast<uint32_t>(_log.size());
	const std::string_view text = c.text;
	const auto rollback = [&](uint32_t to) {
		while (_log.size() > to) {
			_slots[_log.back().slot] = _log.back().value;
			_log.pop_back();
		}
	};
	const auto length_at = [&](size_t pos) -> size_t {
		if (c.ascii)
			return 1;
		size_t length = 1;
		std::ignore = pattern_detail::read_char(text, pos, length);
		return length;
	};
	const auto value_at = [&](size_t pos, size_t& length) -> char32_t {
		if (c.ascii) {
			length = 1;
			return static_cast<unsigned char>(text[pos]);
		}
		return pattern_detail::read_char(text, pos, length);
	};
	// A wildcard never takes a leading `.` of a name, when that is the rule.
	const auto hidden = [&](size_t pos) { return c.period && pos == 0 && !text.empty() && text[0] == '.'; };

	_stack.push_back({with(start), log_base, from, npos});
	while (_stack.size() > stack_base) {
		const choice ch = _stack.back();
		_stack.pop_back();
		rollback(ch.log);
		uint32_t n = ch.node;
		size_t pos = ch.pos;
		if constexpr (Approximate) {
			errors = n >> kErrorShift;
			n &= (1u << kErrorShift) - 1;
		}
		if (ch.low != npos) {
			// One position of a star's range; the next lower one waits below.
			if (pos > ch.low) {
				const size_t previous = c.ascii ? pos - 1 : grapheme::character_before(text, pos);
				_stack.push_back({ch.node, ch.log, previous < ch.low ? ch.low : previous, ch.low});
			}
			const node& after = _nodes[n];
			if (!Approximate && after.what == node::kind::chr && after.fold == 0 && after.value < 0x80 &&
			    (pos >= c.limit || static_cast<unsigned char>(text[pos]) != after.value))
				continue;
		}
		for (;;) {
			size_t bit = static_cast<size_t>(n) * c.width + (pos - c.base);
			if constexpr (Approximate)
				bit = bit * layers + errors;
			uint64_t& word = _visited[c.visited + bit / 64];
			const uint64_t mask = uint64_t{1} << (bit % 64);
			if ((word & mask) != 0)
				break;
			word |= mask;
			const node& x = _nodes[n];
			[[maybe_unused]] const size_t entered = pos;
			bool ok = false;
			switch (x.what) {
				case node::kind::end:
					if (c.record) {
						if (c.first != nullptr) {
							*c.first = pos;
							_stack.resize(stack_base);
							return true;
						}
						size_t e = pos - c.base;
						if constexpr (Approximate)
							e = e * layers + errors;
						_ends[c.ends + e / 64] |= uint64_t{1} << (e % 64);
						break;
					}
					if (pos == c.limit) {
						_stack.resize(stack_base);
						return true;
					}
					break;
				case node::kind::chr: {
					if (pos >= c.limit)
						break;
					size_t length = 1;
					const char32_t v = value_at(pos, length);
					if (pos + length > c.limit)
						break;
					ok = is_character(x, v);
					pos += length;
					break;
				}
				case node::kind::any: {
					if (pos >= c.limit || hidden(pos))
						break;
					const size_t length = length_at(pos);
					ok = pos + length <= c.limit;
					pos += length;
					break;
				}
				case node::kind::bracket: {
					if (pos >= c.limit || hidden(pos))
						break;
					size_t length = 1;
					const char32_t v = value_at(pos, length);
					if (pos + length > c.limit)
						break;
					ok = in_bracket(_pattern, x, v);
					pos += length;
					break;
				}
				case node::kind::star: {
					const size_t high = hidden(pos) ? pos : c.limit;
					if (!Approximate && x.next == 0 && !c.record) {
						if (high == c.limit) {
							pos = c.limit;
							ok = true;
						}
						break;
					}
					_stack.push_back({with(x.next), static_cast<uint32_t>(_log.size()), high, pos});
					if constexpr (Approximate)
						goto left;
					break;
				}
				case node::kind::num: {
					[[maybe_unused]] const size_t waiting = _stack.size();
					size_t run = 0;
					while (pos + run < c.limit && text[pos + run] >= '0' && text[pos + run] <= '9')
						++run;
					uint64_t value = 0;
					for (size_t length = 1; length <= run; ++length) {
						const auto d = static_cast<uint64_t>(text[pos + length - 1] - '0');
						std::ignore = lesh::accumulate_digit(value, d, 10, kUnbounded);
						if (value >= x.low && value <= x.high)
							_stack.push_back({with(x.next), static_cast<uint32_t>(_log.size()), pos + length, npos});
					}
					if constexpr (Approximate)
						if (_stack.size() > waiting)
							goto left;
					break;
				}
				case node::kind::split:
					_stack.push_back({with(x.alt), static_cast<uint32_t>(_log.size()), pos, npos});
					ok = true;
					n = x.next;
					continue;
				case node::kind::open:
				case node::kind::close:
					_log.push_back({x.slot, _slots[x.slot]});
					_slots[x.slot] = pos;
					ok = true;
					break;
				case node::kind::at_start:
					ok = pos == 0;
					break;
				case node::kind::at_end:
					ok = pos == text.size();
					break;
				case node::kind::slack:
					if constexpr (Approximate)
						if (errors < x.slot && pos < c.limit && !hidden(pos)) {
							const uint32_t before = errors++;
							_stack.push_back({with(n), static_cast<uint32_t>(_log.size()),
							                  pos + length_at(pos), npos});
							errors = before;
						}
					ok = true;
					break;
				case node::kind::span: {
					if constexpr (Approximate) {
						const size_t width = c.limit - pos + 1;
						region visited(_visited, _nodes.size() * width * layers);
						region ends(_ends, width * layers);
						approximate sub{{text, pos, c.limit, width, visited.at, ends.at, true, nullptr, c.period, c.ascii}, layers, errors};
						std::ignore = run<true>(sub, x.alt, pos);
						for (size_t e = 0; e < width; ++e) {
							int excluded = -1;  // not asked yet
							for (size_t made = layers; made-- > 0;) {
								const size_t at = e * layers + made;
								if ((_ends[ends.at + at / 64] & (uint64_t{1} << (at % 64))) == 0)
									continue;
								for (uint64_t k = 0; k < x.high && excluded <= 0; ++k) {
									region seen(_visited, _nodes.size() * (e + 1) * layers);
									approximate check{{text, pos, pos + e, e + 1, seen.at, 0, false, nullptr, false, c.ascii}, layers, 0};
									excluded = run<true>(check, _exclusions[x.low + k], pos) ? 1 : 0;
								}
								if (excluded == 1)
									break;
								_stack.push_back({x.next | static_cast<uint32_t>(made) << kErrorShift,
								                  static_cast<uint32_t>(_log.size()), pos + e, npos});
							}
						}
						goto left;
					}
					// Every end the main part reaches from here...
					const size_t width = c.limit - pos + 1;
					region visited(_visited, _nodes.size() * width);
					region ends(_ends, width);
					context sub{text, pos, c.limit, width, visited.at, ends.at, true, nullptr, c.period, c.ascii};
					std::ignore = run<false>(sub, x.alt, pos);
					// ...that no exclusion also matches, the longest tried first.
					for (size_t e = 0; e < width; ++e) {
						if ((_ends[ends.at + e / 64] & (uint64_t{1} << (e % 64))) == 0)
							continue;
						bool excluded = false;
						for (uint64_t k = 0; k < x.high && !excluded; ++k) {
							const size_t w = e + 1;
							region seen(_visited, _nodes.size() * w);
							context check{text, pos, pos + e, w, seen.at, 0, false, nullptr, false, c.ascii};
							excluded = run<false>(check, _exclusions[x.low + k], pos);
						}
						if (!excluded)
							_stack.push_back({x.next, static_cast<uint32_t>(_log.size()), pos + e, npos});
					}
					break;
				}
			}
			if (!ok) {
				if constexpr (!Approximate) {
					break;
				} else {
					// zsh's order, which decides what a group captures: a character of
					// the subject too many, two swapped, one wrong, one missing.
					if (errors >= x.slot || x.what == node::kind::end || (c.period && entered == 0 && !text.empty() && text[0] == '.'))
						break;
					++errors;
					const auto log = static_cast<uint32_t>(_log.size());
					const bool written = x.what == node::kind::chr;
					if (written)
						_stack.push_back({with(x.next), log, entered, npos});
					if (entered >= c.limit)
						break;
					const size_t past = entered + length_at(entered);
					if (past > c.limit)
						break;
					if (written) {
						_stack.push_back({with(x.next), log, past, npos});
						size_t length = 1;
						if (x.low != 0 && past < c.limit &&
						    is_character(_nodes[x.next], value_at(entered, length)) &&
						    is_character(x, value_at(past, length)) && past + length <= c.limit)
							_stack.push_back({with(_nodes[x.next].next), log, past + length, npos});
					}
					pos = past;
					continue;
				}
			}
			n = x.next;
		}
	left:;
	}
	rollback(log_base);
	return false;
}

bool extended_pattern::match(std::string_view text, size_t from, size_t to, bool period_is_special,
                             pattern_captures* caps) const noexcept {
	if (_nodes.empty())
		return false;
	for (size_t& s : _slots)
		s = npos;
	const size_t width = to - from + 1;
	const size_t layers = size_t{1} + _errors;
	region visited(_visited, _nodes.size() * width * layers);
	// Of the part that is matched: a search asks this of each match in a long value.
	const bool ascii = pattern_detail::ascii(text.substr(from, to - from));
	approximate c{{text, from, to, width, visited.at, 0, false, nullptr, period_is_special, ascii}, layers, 0};
	const uint32_t log_base = static_cast<uint32_t>(_log.size());
	const bool matched = _errors == 0 ? run<false>(c, _start, from) : run<true>(c, _start, from);
	_log.resize(log_base);
	if (matched && caps != nullptr) {
		caps->backrefs = _backrefs;
		caps->whole = _whole;
		caps->count = _groups;
		for (unsigned g = 0; g < _groups; ++g) {
			caps->begin[g] = _slots[2 * g];
			caps->end[g] = _slots[2 * g + 1];
			if (caps->begin[g] == npos || caps->end[g] == npos)
				caps->begin[g] = caps->end[g] = npos;
		}
		caps->match_begin = from;
		caps->match_end = to;
	}
	return matched;
}

bool extended_pattern::counts_errors(std::string_view text, uint32_t& errors) const noexcept {
	if (_errors == 0)
		return true;  // matched as it is
	const size_t width = text.size() + 1;
	const size_t layers = std::max<size_t>(_errors, errors) + 1;
	region visited(_visited, _nodes.size() * width * layers);
	region found(_ends, width * layers);
	approximate c{{text, 0, text.size(), width, visited.at, found.at, true, nullptr, false, pattern_detail::ascii(text)}, layers, errors};
	std::ignore = run<true>(c, _start, 0);
	for (size_t made = errors; made < layers; ++made) {
		const size_t at = text.size() * layers + made;
		if ((_ends[found.at + at / 64] & (uint64_t{1} << (at % 64))) != 0) {
			errors = static_cast<uint32_t>(made);
			return true;
		}
	}
	return false;
}

// The shortest is asked for one length at a time: what the subject holds after a
// match decides which characters count as missing.
size_t extended_pattern::approximate_end(std::string_view text, size_t from, size_t to,
                                         bool shortest) const noexcept {
	if (shortest) {
		for (size_t end = from;; end += grapheme::character_length(text, end)) {
			if (match(text, from, end, false, nullptr))
				return end;
			if (end >= to)
				return no_end;
		}
	}
	size_t out = no_end;
	const size_t width = to - from + 1;
	const size_t layers = size_t{1} + _errors;
	region visited(_visited, _nodes.size() * width * layers);
	approximate c{{text, from, to, width, visited.at, 0, true, &out, false, pattern_detail::ascii(text)}, layers, 0};
	const uint32_t log_base = static_cast<uint32_t>(_log.size());
	std::ignore = run<true>(c, _start, from);
	_log.resize(log_base);
	return out;
}

size_t extended_pattern::match_end(std::string_view text, size_t from, size_t to,
                                   bool shortest) const noexcept {
	size_t out = no_end;
	if (_nodes.empty())
		return out;
	if (_errors != 0) [[unlikely]]
		return approximate_end(text, from, to, shortest);
	const size_t width = to - from + 1;
	region visited(_visited, _nodes.size() * width);
	const bool ascii = pattern_detail::ascii(text);
	if (!shortest && !_longest) {
		context c{text, from, to, width, visited.at, 0, true, &out, false, ascii};
		const uint32_t log_base = static_cast<uint32_t>(_log.size());
		std::ignore = run<false>(c, _start, from);
		_log.resize(log_base);
		return out;
	}
	region found(_ends, width);
	context c{text, from, to, width, visited.at, found.at, true, nullptr, false, ascii};
	std::ignore = run<false>(c, _start, from);
	for (size_t e = 0; e < width; ++e) {
		if ((_ends[found.at + e / 64] & (uint64_t{1} << (e % 64))) == 0)
			continue;
		out = from + e;
		if (shortest)
			break;
	}
	return out;
}

// --- the search --------------------------------------------------------------
//
// The walk above goes down one way through the pattern and comes back to the choices
// it left. Here all of them go forward together, a character at a time (Pike's
// machine): the states alive, in the order the walk would come to them. A state
// reached twice at one position is kept for the first that reached it, as the walk's
// visited bit has it, so there are never more states than the pattern has. Those of
// an earlier start stand before those of a later one, or behind them where the last
// start is wanted. When the walk would have stopped at a match, the states behind it
// are dropped, and those before it go on: one of them may still match, and is
// preferred.
//
// A star is a state that takes any character and stays; that comes before going on
// behind it. A `<N-M>` is one for each value it may have at a position. The value is
// that of the last `digits` characters, so the number of digits names it, and what
// has 20 of them is past every bound that can be written.
//
// The states that go on past a match may read to the end of the text and find
// nothing better, and again after each match: `x(*y|)` where there is no y. What was
// alive after the last match and led nowhere is therefore remembered for the next
// search of the same text, and a state that is reached there again is dropped.

constexpr size_t kWorthNoting = 8;

struct extended_pattern::sweep {
	static constexpr uint32_t kDigits = 20;

	const extended_pattern& x;
	const std::string_view text;
	const taking what;
	span best{};
	bool any_dead = false;   // whether x._dead says something of this text
	uint64_t taken = 0;      // the step of the last match
	thread* next = nullptr;  // the states behind the character being read
	size_t count = 0;

	[[nodiscard]] bool newly_reached(size_t state) const noexcept {
		return std::exchange(x._reached[state], x._step) != x._step;
	}

	// A match. False when no state behind this one can be better.
	bool take(size_t start, size_t pos) noexcept {
		if ((what == taking::to_end || what == taking::to_end_last) && pos != text.size())
			return true;
		best = {start, pos};
		taken = x._step;
		return what == taking::longest;
	}

	[[nodiscard]] bool dead(uint32_t n, size_t pos) const noexcept {
		return any_dead && pos >= x._dead[n].from && pos < x._dead[n].to;
	}

	// The state of `n` at `pos`, past a match, reads the character that ends at `behind`.
	void note(uint32_t n, size_t pos, size_t behind) noexcept {
		dead_run& run = x._dead[n];
		if (run.since != taken || run.now_to != pos)
			run.now_from = pos;
		run.since = taken;
		run.now_to = behind;
	}

	// The search is over, and nothing came of what was noted since the last match.
	void remember() noexcept {
		for (dead_run& run : x._dead) {
			if (!any_dead)
				run.from = run.to = 0;  // of another text
			if (run.since != taken)
				continue;
			if (run.from == run.to || run.now_from > run.to || run.now_to < run.from) {
				run.from = run.now_from;
				run.to = run.now_to;
			} else {
				run.from = std::min(run.from, run.now_from);
				run.to = std::max(run.to, run.now_to);
			}
		}
		x._dead_in = text;
	}

	// Whether a state of this start, and so of all behind it, is worse than the match.
	[[nodiscard]] bool beaten(size_t start) const noexcept {
		if (best.begin == no_end)
			return false;
		return what == taking::longest ? start > best.begin
		       : what == taking::shortest ? start >= best.begin
		                                  : what == taking::last_start && start <= best.begin;
	}

	// What is reached from the node `n` at `pos` without reading. False as `take`.
	bool enter(uint32_t n, size_t start, size_t pos) noexcept {
		auto& choices = x._choices;
		for (;;) {
			bool goes_on = false;
			if (newly_reached(n)) {
				const node& at = x._nodes[n];
				switch (at.what) {
					case node::kind::end:
						if (!take(start, pos)) {
							choices.clear();
							return false;
						}
						break;
					case node::kind::split:
						choices.push_back(at.alt);
						goes_on = true;
						break;
					case node::kind::open:
					case node::kind::close:
						goes_on = true;
						break;
					case node::kind::at_start:
						goes_on = pos == 0;
						break;
					case node::kind::at_end:
						goes_on = pos == text.size();
						break;
					case node::kind::star:
						goes_on = true;
						[[fallthrough]];
					default:
						// Of a number the value matters too.
						if (at.what == node::kind::num || !dead(n, pos))
							next[count++] = {start, 0, n, 0};
						break;
				}
				n = at.next;
			}
			if (goes_on)
				continue;
			if (choices.empty())
				return true;
			n = choices.back();
			choices.pop_back();
		}
	}

	// One more digit of the number `t` stands in. False as `take`.
	bool digit(const thread& t, char32_t c, size_t pos) noexcept {
		const node& at = x._nodes[t.node];
		if (c < '0' || c > '9')
			return true;
		uint64_t value = t.value;
		std::ignore = lesh::accumulate_digit(value, c - '0', 10, kUnbounded);
		if (value > at.high)
			return true;  // and any longer number is
		const uint32_t digits = value == 0 ? 0 : std::min(t.digits + 1, kDigits);
		// Read on first: of two numbers the walk tries the longer before.
		if (newly_reached(digits == 0 ? t.node : x._nodes.size() + at.at * kDigits + digits - 1))
			next[count++] = {t.start, value, t.node, digits};
		return value < at.low || enter(at.next, t.start, pos);
	}

	// `t` reads the character `c`, `pos` behind it. False as `take`.
	bool read(const thread& t, char32_t c, size_t pos) noexcept {
		const node& at = x._nodes[t.node];
		switch (at.what) {
			case node::kind::chr:
				return !is_character(at, c) || enter(at.next, t.start, pos);
			case node::kind::bracket:
				return !in_bracket(x._pattern, at, c) || enter(at.next, t.start, pos);
			case node::kind::star:
				return enter(t.node, t.start, pos);
			case node::kind::num:
				return digit(t, c, pos);
			default:
				return enter(at.next, t.start, pos);  // `?`
		}
	}
};

extended_pattern::span extended_pattern::search(std::string_view text, size_t from, size_t last,
                                                taking what) const noexcept {
	sweep s{*this, text, what};
	const size_t states = _nodes.size() + size_t{_numbers} * sweep::kDigits;
	if (_reached.size() < states) {
		_reached.resize(states);
		_alive[0].resize(states);
		_alive[1].resize(states);
	}
	// A search from the start is the first in its text.
	if (from == 0 || _dead_in.data() != text.data() || _dead_in.size() != text.size())
		_dead_in = {};
	s.any_dead = !_dead_in.empty();
	const bool later_first = what == taking::to_end_last || what == taking::last_start;
	// Whether a start is still to be tried behind a match.
	const bool all_starts = later_first || what == taking::to_end;
	size_t past = 0;  // characters read since there is a match
	unsigned now = 0;
	size_t alive = 0;
	++_step;
	s.next = _alive[now].data();
	std::ignore = s.enter(_start, from, from);
	for (size_t pos = from;;) {
		alive = std::exchange(s.count, 0);
		if (pos == text.size() || (alive == 0 && (pos >= last || (!all_starts && s.best.begin != no_end)))) {
			if (past > kWorthNoting)
				s.remember();
			return s.best;
		}
		size_t length = 1;
		char32_t c = static_cast<unsigned char>(text[pos]);
		if (c >= 0x80)
			c = pattern_detail::read_char(text, pos, length);
		// Not for a few characters: after most matches nothing goes on for long.
		const bool noting = !all_starts && s.best.begin != no_end && ++past > kWorthNoting;
		if (noting && _dead.size() < _nodes.size()) [[unlikely]]
			_dead.resize(_nodes.size());
		pos += length;
		const thread* const threads = _alive[now].data();
		now ^= 1;
		s.next = _alive[now].data();
		++_step;
		bool open = !later_first || pos > last || s.enter(_start, pos, pos);
		for (size_t t = 0; open && t < alive && !s.beaten(threads[t].start); ++t) {
			if (noting)
				s.note(threads[t].node, pos - length, pos);
			open = s.read(threads[t], c, pos);
		}
		if (open && !later_first && pos <= last && (all_starts || s.best.begin == no_end))
			std::ignore = s.enter(_start, pos, pos);
	}
}

size_t escape_disabled_patterns(std::string_view p, char* out) noexcept {
	static_assert(std::size(zsh_opt::kPatternNames) == 15);
	constexpr std::string_view kSingles = "|~(?*[<^#";
	const uint16_t off = zsh_opt::patterns_off;
	const auto is_off = [off](size_t row) { return (off >> row & 1u) != 0; };
	const bool ksh = zsh_opt::shell_flags != nullptr &&
	                 (*zsh_opt::shell_flags & zsh_opt::flag(zsh_opt::opt::kshglob)) != 0;
	size_t n = 0;
	for (size_t i = 0; i < p.size(); ++i) {
		const char c = p[i];
		if (c == '\\' && i + 1 < p.size()) {
			out[n++] = c;
			out[n++] = p[++i];
			continue;
		}
		if (c == '[' && !is_off(5)) {
			size_t past = i;
			bool well_formed = true;
			std::ignore = pattern_detail::bracket(p, past, 0, well_formed);
			if (well_formed) {
				while (i < past)
					out[n++] = p[i++];
				--i;
				continue;
			}
		}
		const size_t row = kSingles.find(c);
		// A group of kshglob's own is there while `(` alone is not.
		if (const size_t group = std::string_view{"?*+!!@"}.find(c);
		    ksh && group != std::string_view::npos && i + 1 < p.size() && p[i + 1] == '(' &&
		    !is_off(9 + group)) {
			out[n++] = c;
			out[n++] = p[++i];
			continue;
		}
		const bool before_group = i + 1 < p.size() && p[i + 1] == '(';
		if ((row != std::string_view::npos && is_off(row)) ||
		    (before_group && ((c == '+' && is_off(11)) || (c == '!' && is_off(12)) ||
		                      (c == '@' && is_off(14)))))
			out[n++] = '\\';
		out[n++] = c;
	}
	return n;
}

bool needs_extended(std::string_view p, uint8_t dialect) noexcept {
	if (dialect == 0)
		return false;
	if ((dialect & (pattern_nocase | pattern_off)) != 0)
		return true;
	const bool extended = (dialect & pattern_extended) != 0;
	const bool ksh = (dialect & pattern_ksh) != 0;
	const bool numeric = (dialect & pattern_numeric) != 0;
	for (size_t i = 0; i < p.size(); ++i) {
		const char c = p[i];
		if (c == '\\') {
			++i;
			continue;
		}
		if (c == '[') {
			size_t past = i;
			bool well_formed = true;
			std::ignore = pattern_detail::bracket(p, past, 0, well_formed);
			if (well_formed)
				i = past - 1;
			continue;
		}
		if (extended && (c == '#' || c == '^' || c == '~'))
			return true;
		if (numeric && c == '<')
			return true;
		if (c == '(' && (dialect & pattern_groups) != 0)
			return true;
		if (ksh && i + 1 < p.size() && p[i + 1] == '(' &&
		    (c == '@' || c == '*' || c == '+' || c == '?' || c == '!'))
			return true;
	}
	return false;
}

namespace {

// Four programs, the oldest replaced. Each keeps its own copy of the pattern,
// which the program's brackets are read from.
struct cache_entry {
	tl::vector<char> key;
	tl::vector<char> escaped;  // what is compiled, under pattern_off
	uint16_t reading = 0;
	uint8_t dialect = 0;
	bool valid = false;
	bool live = false;
	extended_pattern program;
};
constexpr size_t kCacheEntries = 4;
cache_entry g_cache[kCacheEntries];
size_t g_cache_next = 0;

// What a pattern is read by besides its dialect: the characters that are off, and
// in the bit above them whether `[]` is a set (#510).
uint16_t reading_now() noexcept {
	static_assert(std::size(zsh_opt::kPatternNames) == 15);
	const bool empty_sets = zsh_opt::shell_flags != nullptr &&
	                        (*zsh_opt::shell_flags & zsh_opt::flag(zsh_opt::opt::zshexpansion)) != 0;
	return static_cast<uint16_t>(zsh_opt::patterns_off | (empty_sets ? 1u << 15 : 0u));
}

} // namespace

const extended_pattern* extended_cached(std::string_view pattern, uint8_t dialect) noexcept {
	const uint16_t reading = reading_now();
	for (cache_entry& e : g_cache) {
		if (e.live && e.dialect == dialect && e.key.size() == pattern.size() &&
		    e.reading == reading &&
		    (pattern.empty() || std::memcmp(e.key.data(), pattern.data(), pattern.size()) == 0))
			return e.valid ? &e.program : nullptr;
	}
	cache_entry& e = g_cache[g_cache_next];
	g_cache_next = (g_cache_next + 1) % kCacheEntries;
	e.key.resize(pattern.size());
	if (!pattern.empty())
		std::memcpy(e.key.data(), pattern.data(), pattern.size());
	e.dialect = dialect;
	e.reading = reading;
	e.live = true;
	std::string_view text{e.key.data(), e.key.size()};
	if ((dialect & pattern_off) != 0) [[unlikely]] {
		e.escaped.resize(2 * text.size() + 1);
		text = {e.escaped.data(), escape_disabled_patterns(text, e.escaped.data())};
	}
	e.valid = e.program.compile(text, dialect);
	return e.valid ? &e.program : nullptr;
}

bool extended_match(std::string_view pattern, uint8_t dialect, std::string_view text,
                    bool period_is_special, pattern_captures* caps) noexcept {
	extended_pattern compiled;
	if (!compiled.compile(pattern, dialect))
		return false;
	return compiled.match(text, 0, text.size(), period_is_special, caps);
}

} // namespace lesh::runtime
