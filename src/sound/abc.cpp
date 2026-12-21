// ABC notation to MIDI events (#416, phase 2): a measured subset, enough for
// the single-voice melodies most ABC files hold.
//
// WHAT IS READ
//   Header  X: (a tune starts), T: (ignored), M: meter (`4/4`, `C`, `C|`),
//           L: unit length (`1/8`; default 1/16 under a meter below 3/4, else
//           1/8), Q: tempo (`1/4=120`, or a bare `120` meaning quarters), K:
//           key (`G`, `Dm`, `F#m`, `Bb`, `Ador`, `Emix`, ... `none`). K: ends
//           the header. M:, L:, Q: and K: are also read in the body, on a
//           line of their own or inline as `[K:D]`.
//   Notes   `C D E F G A B` are the octave from middle C, `c ... b` the one
//           above; each `,` lowers an octave and each `'` raises one. `^` sharp,
//           `^^` double sharp, `_` flat, `__` double flat, `=` natural; an
//           accidental holds to the end of its bar, and the key signature
//           applies otherwise.
//   Lengths a multiplier of L: `2`, `3/2`, `/2`, `/` (a half), `//` (a
//           quarter). `>` and `<` (broken rhythm) make a pair dotted-short and
//           short-dotted.
//   Rests   `z` and `x` with a length; `Z` (or `Z4`) whole bars.
//   Ties    `-` after a note joins it to the next note of the same pitch.
//   Chords  `[CEG]`, with a length after the `]` or on the first note.
//   Tuplets `(2`, `(3`, `(4`: the next n notes in the time of 3, 2 and 3.
//   Bars    `|`, `||`, `|]`, `[|`; repeats `|:` ... `:|`, `::`, and first and
//           second endings `|1` / `[1` ... `:|2` / `[2`.
//   Skipped `%` comments, `"..."` chord symbols and annotations, `!...!` and
//           `+...+` decorations, the one-letter decorations `.~HLMOPSTuv`,
//           `{...}` grace notes, slurs `(` `)`, `w:` lyrics and every other
//           field line.
//
// WHAT IS NOT: more than one voice (V: is ignored, so voices would play one
// after the other), nested repeats, third and later endings, and every tune
// after the first in the file.

#include "sound/song.h"
#include "substrate/numeric.h"

#include <algorithm>
#include <cstdint>
#include <iterator>

namespace lesh::sound {

namespace {

// A duration, in whole notes, as a fraction kept small.
struct ratio {
	int64_t num = 0;
	int64_t den = 1;
};

int64_t gcd(int64_t a, int64_t b) {
	while (b != 0) {
		const int64_t t = a % b;
		a = b;
		b = t;
	}
	return a < 0 ? -a : a;
}

ratio reduce(ratio r) {
	const int64_t g = gcd(r.num, r.den);
	return g == 0 ? ratio{0, 1} : ratio{r.num / g, r.den / g};
}

ratio times(ratio a, ratio b) { return reduce({a.num * b.num, a.den * b.den}); }
double value(ratio r) { return static_cast<double>(r.num) / static_cast<double>(r.den); }

// What the first pass makes: notes, rests and the repeat structure.
struct item {
	enum class kind : uint8_t { notes, rest, repeat_start, repeat_end, ending1, ending2, tempo };
	kind what = kind::notes;
	uint8_t count = 0;    // pitches in a chord
	uint8_t pitch[8]{};   // MIDI keys
	bool tied[8]{};       // a `-` after that pitch
	ratio length;         // whole notes; for `tempo`, the seconds a whole note lasts, as num/den ms
};

struct reader {
	std::string_view text;
	std::size_t at = 0;

	[[nodiscard]] bool done() const { return at >= text.size(); }
	[[nodiscard]] char peek(std::size_t ahead = 0) const {
		return at + ahead < text.size() ? text[at + ahead] : '\0';
	}
	void skip_line() {
		while (!done() && text[at] != '\n')
			++at;
	}
	std::string_view rest_of_line() {
		const std::size_t from = at;
		skip_line();
		std::size_t to = at;
		if (const std::size_t pct = text.substr(from, to - from).find('%');
		    pct != std::string_view::npos)
			to = from + pct;
		while (to > from && (text[to - 1] == ' ' || text[to - 1] == '\t' || text[to - 1] == '\r'))
			--to;
		std::size_t start = from;
		while (start < to && (text[start] == ' ' || text[start] == '\t'))
			++start;
		return text.substr(start, to - start);
	}
};

bool digit(char c) { return c >= '0' && c <= '9'; }

// The digits at `i`, clamped at 100000; `i` moves past them.
int64_t read_int(std::string_view s, std::size_t& i) {
	const digit_run run = scan_digits(s.substr(std::min(i, s.size())), 10, 100000);
	i += run.consumed;
	return static_cast<int64_t>(run.value);
}

// `3/4`, `C`, `C|`, `none`: the meter as a fraction of a whole note.
ratio parse_meter(std::string_view s) {
	if (s == "C")
		return {4, 4};
	if (s == "C|")
		return {2, 2};
	std::size_t i = 0;
	const int64_t n = read_int(s, i);
	if (n == 0 || i >= s.size() || s[i] != '/')
		return {4, 4};
	++i;
	const int64_t d = read_int(s, i);
	return d == 0 ? ratio{4, 4} : reduce({n, d});
}

ratio parse_fraction(std::string_view s, ratio fallback) {
	std::size_t i = 0;
	const int64_t n = read_int(s, i);
	if (n == 0 || i >= s.size() || s[i] != '/')
		return fallback;
	++i;
	const int64_t d = read_int(s, i);
	return d == 0 ? fallback : reduce({n, d});
}

// `Q:1/4=120`, `Q:120`, `Q:"Allegro" 1/4=120`: milliseconds per whole note.
bool parse_tempo(std::string_view s, double& whole_ms) {
	ratio beat{1, 4};
	std::size_t eq = s.find('=');
	std::size_t i = 0;
	if (eq != std::string_view::npos) {
		std::size_t b = eq;
		while (b > 0 && s[b - 1] != ' ' && s[b - 1] != '"')
			--b;
		beat = parse_fraction(s.substr(b, eq - b), beat);
		i = eq + 1;
	} else {
		while (i < s.size() && !digit(s[i]))
			++i;
	}
	const int64_t bpm = read_int(s, i);
	if (bpm <= 0 || bpm > 2000)
		return false;
	whole_ms = 60000.0 / static_cast<double>(bpm) / value(beat);
	return true;
}

// The key signature: per letter (C D E F G A B), -2..2 semitones.
struct key_signature {
	int8_t alter[7]{};
};

int letter_index(char upper) {
	switch (upper) {
	case 'C': return 0;
	case 'D': return 1;
	case 'E': return 2;
	case 'F': return 3;
	case 'G': return 4;
	case 'A': return 5;
	case 'B': return 6;
	default: return -1;
	}
}

key_signature parse_key(std::string_view s) {
	key_signature k;
	if (s.empty() || s.starts_with("none") || s.starts_with("Hp") || s.starts_with("HP"))
		return k;
	char tonic = s[0];
	if (tonic >= 'a' && tonic <= 'g')
		tonic = static_cast<char>(tonic - 'a' + 'A');
	const int index = letter_index(tonic);
	if (index < 0)
		return k;
	constexpr int kFifthsOfMajor[7] = {0, 2, 4, -1, 1, 3, 5};  // C D E F G A B
	int fifths = kFifthsOfMajor[index];
	std::size_t i = 1;
	if (i < s.size() && s[i] == '#') {
		fifths += 7;
		++i;
	} else if (i < s.size() && s[i] == 'b') {
		fifths -= 7;
		++i;
	}
	while (i < s.size() && s[i] == ' ')
		++i;
	std::string_view mode = s.substr(i);
	if (const std::size_t space = mode.find(' '); space != std::string_view::npos)
		mode = mode.substr(0, space);
	char m[4] = {};
	for (std::size_t j = 0; j < 3 && j < mode.size(); ++j)
		m[j] = static_cast<char>(mode[j] >= 'A' && mode[j] <= 'Z' ? mode[j] - 'A' + 'a' : mode[j]);
	const std::string_view three{m};
	if (three == "m" || three == "min" || three == "aeo")
		fifths -= 3;
	else if (three == "dor")
		fifths -= 2;
	else if (three == "phr")
		fifths -= 4;
	else if (three == "lyd")
		fifths += 1;
	else if (three == "mix")
		fifths -= 1;
	else if (three == "loc")
		fifths -= 5;
	fifths = std::clamp(fifths, -7, 7);
	constexpr int kSharps[7] = {3, 0, 4, 1, 5, 2, 6};  // F C G D A E B
	constexpr int kFlats[7] = {6, 2, 5, 1, 4, 0, 3};   // B E A D G C F
	for (int f = 0; f < fifths; ++f)
		k.alter[kSharps[f]] = 1;
	for (int f = 0; f < -fifths; ++f)
		k.alter[kFlats[f]] = -1;
	return k;
}

class parser {
public:
	explicit parser(std::string_view text) : _in{text} {}

	bool run(song_events& out, const char*& why) {
		if (!header()) {
			why = "not an ABC tune (no X: or K: line)";
			return false;
		}
		body();
		if (_items.size() == 0 || !emit(out)) {
			why = "the ABC tune has no notes";
			return false;
		}
		return true;
	}

private:
	reader _in;
	tl::vector<item> _items;
	ratio _unit{1, 8};
	bool _unit_set = false;
	ratio _meter{4, 4};
	key_signature _key;
	int8_t _bar_alter[128]{};  // per MIDI key without its accidental; 127 = none
	bool _bar_altered[128]{};
	int _tuplet_left = 0;
	ratio _tuplet{1, 1};
	int _broken = 0;  // the next note's length: 0 as written, 1 halved, 2 dotted

	// Field lines up to K:, from the first X:. False with no tune at all.
	bool header() {
		bool tune = false;
		while (!_in.done()) {
			const char c = _in.peek();
			if (c == '%' || c == '\n' || c == '\r' || c == ' ' || c == '\t') {
				_in.skip_line();
				++_in.at;
				continue;
			}
			if (_in.peek(1) != ':') {
				if (!tune) {  // text before the first tune
					_in.skip_line();
					++_in.at;
					continue;
				}
				return true;  // a body with no K: - read it anyway
			}
			_in.at += 2;
			const std::string_view value = _in.rest_of_line();
			++_in.at;
			if (c == 'X')
				tune = true;
			else if (tune || c == 'K')
				field(c, value);
			if (c == 'K')
				return true;
		}
		return tune;
	}

	void field(char name, std::string_view text) {
		switch (name) {
		case 'M':
			_meter = parse_meter(text);
			if (!_unit_set)
				_unit = value(_meter) < 0.75 ? ratio{1, 16} : ratio{1, 8};
			break;
		case 'L':
			_unit = parse_fraction(text, _unit);
			_unit_set = true;
			break;
		case 'Q': {
			double whole_ms = 0;
			if (parse_tempo(text, whole_ms)) {
				item t;
				t.what = item::kind::tempo;
				t.length = {static_cast<int64_t>(whole_ms * 1000), 1000};
				_items.push_back(t);
			}
			break;
		}
		case 'K':
			_key = parse_key(text);
			break;
		default:
			break;
		}
	}

	void bar() { std::fill(std::begin(_bar_altered), std::end(_bar_altered), false); }

	void push(item::kind k) {
		item i;
		i.what = k;
		_items.push_back(i);
	}

	// `2`, `3/2`, `/`, `//`, `/4`: the multiplier of L.
	ratio length_suffix() {
		ratio r{1, 1};
		if (digit(_in.peek())) {
			std::size_t i = _in.at;
			r.num = std::max<int64_t>(1, read_int(_in.text, i));
			_in.at = i;
		}
		while (_in.peek() == '/') {
			++_in.at;
			if (digit(_in.peek())) {
				std::size_t i = _in.at;
				const int64_t d = std::max<int64_t>(1, read_int(_in.text, i));
				_in.at = i;
				r.den *= d;
			} else {
				r.den *= 2;
			}
		}
		return reduce(r);
	}

	// An accidental, a letter and octave marks: a MIDI key, or -1.
	int pitch() {
		int accidental = 0;
		bool explicit_accidental = false;
		while (_in.peek() == '^' || _in.peek() == '_' || _in.peek() == '=') {
			explicit_accidental = true;
			const char a = _in.peek();
			accidental = a == '=' ? 0 : accidental + (a == '^' ? 1 : -1);
			++_in.at;
		}
		const char c = _in.peek();
		int octave = 0;
		char upper = c;
		if (c >= 'a' && c <= 'g') {
			upper = static_cast<char>(c - 'a' + 'A');
			octave = 1;
		}
		const int index = letter_index(upper);
		if (index < 0)
			return -1;
		++_in.at;
		while (_in.peek() == ',' || _in.peek() == '\'') {
			octave += _in.peek() == ',' ? -1 : 1;
			++_in.at;
		}
		constexpr int kSemitone[7] = {0, 2, 4, 5, 7, 9, 11};
		const int natural = 60 + 12 * octave + kSemitone[index];
		if (natural < 0 || natural > 127)
			return -1;
		int alter = _key.alter[index];
		if (explicit_accidental) {
			_bar_alter[natural] = static_cast<int8_t>(accidental);
			_bar_altered[natural] = true;
			alter = accidental;
		} else if (_bar_altered[natural]) {
			alter = _bar_alter[natural];
		}
		return std::clamp(natural + alter, 0, 127);
	}

	ratio shaped(ratio length) {
		if (_broken == 1)
			length = times(length, {1, 2});
		else if (_broken == 2)
			length = times(length, {3, 2});
		_broken = 0;
		if (_tuplet_left > 0) {
			length = times(length, _tuplet);
			--_tuplet_left;
		}
		return length;
	}

	// After a note or chord: `>` or `<` reshapes it and the next.
	void broken_rhythm(item& just) {
		if (_in.peek() == '>') {
			++_in.at;
			just.length = times(just.length, {3, 2});
			_broken = 1;
		} else if (_in.peek() == '<') {
			++_in.at;
			just.length = times(just.length, {1, 2});
			_broken = 2;
		}
	}

	void note() {
		item n;
		const int key = pitch();
		if (key < 0) {
			++_in.at;
			return;
		}
		n.count = 1;
		n.pitch[0] = static_cast<uint8_t>(key);
		n.length = shaped(times(_unit, length_suffix()));
		if (_in.peek() == '-') {
			n.tied[0] = true;
			++_in.at;
		}
		broken_rhythm(n);
		_items.push_back(n);
	}

	void chord() {
		++_in.at;  // `[`
		item n;
		ratio first{0, 1};
		while (!_in.done() && _in.peek() != ']' && _in.peek() != '\n') {
			const char c = _in.peek();
			if (c == '^' || c == '_' || c == '=' || (c >= 'A' && c <= 'G') || (c >= 'a' && c <= 'g')) {
				const int key = pitch();
				const ratio len = length_suffix();
				bool tie = false;
				if (_in.peek() == '-') {
					tie = true;
					++_in.at;
				}
				if (key >= 0 && n.count < 8) {
					n.pitch[n.count] = static_cast<uint8_t>(key);
					n.tied[n.count] = tie;
					++n.count;
					if (first.num == 0)
						first = len;
				}
			} else {
				++_in.at;
			}
		}
		if (_in.peek() == ']')
			++_in.at;
		if (n.count == 0)
			return;
		n.length = shaped(times(times(_unit, first), length_suffix()));
		if (_in.peek() == '-') {
			for (int i = 0; i < n.count; ++i)
				n.tied[i] = true;
			++_in.at;
		}
		broken_rhythm(n);
		_items.push_back(n);
	}

	void rest(bool whole_bars) {
		++_in.at;
		item r;
		r.what = item::kind::rest;
		if (whole_bars) {
			std::size_t i = _in.at;
			const int64_t bars = digit(_in.peek()) ? std::max<int64_t>(1, read_int(_in.text, i)) : 1;
			_in.at = i;
			r.length = times(_meter, {bars, 1});
		} else {
			r.length = shaped(times(_unit, length_suffix()));
		}
		broken_rhythm(r);
		_items.push_back(r);
	}

	void skip_until(char close) {
		++_in.at;
		while (!_in.done() && _in.peek() != close && _in.peek() != '\n')
			++_in.at;
		if (_in.peek() == close)
			++_in.at;
	}

	// `|`, `||`, `|]`, `|:`, `|1`, `:|`, `:|2`, `::`, `:|:`.
	void bar_line() {
		bar();
		if (_in.peek() == ':') {
			int colons = 0;
			while (_in.peek() == ':') {
				++_in.at;
				++colons;
			}
			push(item::kind::repeat_end);
			while (_in.peek() == '|' || _in.peek() == ']')
				++_in.at;
			if (colons >= 2 || _in.peek() == ':') {  // `::`, `:|:`
				while (_in.peek() == ':')
					++_in.at;
				push(item::kind::repeat_start);
			}
		} else {
			++_in.at;  // `|`
			while (_in.peek() == '|' || _in.peek() == ']')
				++_in.at;
			if (_in.peek() == ':') {
				while (_in.peek() == ':')
					++_in.at;
				push(item::kind::repeat_start);
			}
		}
		if (_in.peek() == '1' || _in.peek() == '2') {
			push(_in.peek() == '1' ? item::kind::ending1 : item::kind::ending2);
			++_in.at;
		}
	}

	void body() {
		while (!_in.done()) {
			const char c = _in.peek();
			// A field line in the body: a letter and a colon at the start of a line.
			if ((_in.at == 0 || _in.text[_in.at - 1] == '\n') && _in.peek(1) == ':' &&
			    ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'))) {
				if (c == 'X')
					return;  // the next tune
				_in.at += 2;
				const std::string_view v = _in.rest_of_line();
				field(c, v);
				continue;
			}
			switch (c) {
			case '%':
				_in.skip_line();
				break;
			case '"':
				skip_until('"');
				break;
			case '!':
				skip_until('!');
				break;
			case '+':
				skip_until('+');
				break;
			case '{':
				skip_until('}');
				break;
			case '(':
				++_in.at;
				if (digit(_in.peek())) {
					const int p = _in.peek() - '0';
					++_in.at;
					if (p == 2)
						_tuplet = {3, 2};
					else if (p == 3)
						_tuplet = {2, 3};
					else if (p == 4)
						_tuplet = {3, 4};
					else
						break;
					_tuplet_left = p;
				}
				break;
			case '[':
				if (_in.peek(1) == '|') {
					++_in.at;
					bar_line();
				} else if (_in.peek(1) == '1' || _in.peek(1) == '2') {
					push(_in.peek(1) == '1' ? item::kind::ending1 : item::kind::ending2);
					_in.at += 2;
				} else if (_in.peek(2) == ':' && _in.peek(1) >= 'A' && _in.peek(1) <= 'Z') {
					const char name = _in.peek(1);
					_in.at += 3;
					const std::size_t from = _in.at;
					while (!_in.done() && _in.peek() != ']' && _in.peek() != '\n')
						++_in.at;
					field(name, _in.text.substr(from, _in.at - from));
					if (_in.peek() == ']')
						++_in.at;
				} else {
					chord();
				}
				break;
			case '|':
			case ':':
				bar_line();
				break;
			case 'z':
			case 'x':
				rest(false);
				break;
			case 'Z':
				rest(true);
				break;
			default:
				if (c == '^' || c == '_' || c == '=' || (c >= 'A' && c <= 'G') || (c >= 'a' && c <= 'g'))
					note();
				else
					++_in.at;  // blanks, `\`, `y`, decorations, slur ends, anything unknown
				break;
			}
		}
	}

	// The repeats unrolled, the ties joined, the times in milliseconds.
	bool emit(song_events& out) {
		struct sounding {
			int64_t start_us = 0;
			int64_t end_us = 0;
			uint8_t key = 0;
		};
		tl::vector<sounding> notes;
		int open_tie[128];
		std::fill(std::begin(open_tie), std::end(open_tie), -1);
		double whole_ms = 2000;  // a quarter at 120
		double now_us = 0;
		std::size_t pos = 0;
		std::size_t start = 0;
		bool second = false;
		std::size_t steps = 0;
		while (pos < _items.size() && ++steps < 1'000'000) {
			const item& it = _items[pos];
			switch (it.what) {
			case item::kind::repeat_start:
				start = pos + 1;
				second = false;
				++pos;
				continue;
			case item::kind::repeat_end:
				if (!second) {
					second = true;
					pos = start;
				} else {
					second = false;
					start = pos + 1;
					++pos;
				}
				continue;
			case item::kind::ending1:
				if (second) {
					std::size_t next = pos + 1;
					while (next < _items.size() && _items[next].what != item::kind::ending2)
						++next;
					pos = next < _items.size() ? next + 1 : pos + 1;
					second = false;
					start = pos;
				} else {
					++pos;
				}
				continue;
			case item::kind::ending2:
				++pos;
				continue;
			case item::kind::tempo:
				whole_ms = value(it.length);
				++pos;
				continue;
			case item::kind::rest:
				now_us += value(it.length) * whole_ms * 1000;
				std::fill(std::begin(open_tie), std::end(open_tie), -1);
				++pos;
				continue;
			case item::kind::notes:
				break;
			}
			const double length_us = value(it.length) * whole_ms * 1000;
			int next_tie[128];
			std::fill(std::begin(next_tie), std::end(next_tie), -1);
			for (int i = 0; i < it.count; ++i) {
				const uint8_t key = it.pitch[i];
				int index = open_tie[key];
				if (index >= 0) {
					notes[static_cast<std::size_t>(index)].end_us = static_cast<int64_t>(now_us + length_us);
				} else {
					notes.push_back({static_cast<int64_t>(now_us), static_cast<int64_t>(now_us + length_us), key});
					index = static_cast<int>(notes.size() - 1);
				}
				if (it.tied[i])
					next_tie[key] = index;
			}
			std::copy(std::begin(next_tie), std::end(next_tie), std::begin(open_tie));
			now_us += length_us;
			++pos;
		}
		if (notes.size() == 0)
			return false;
		out.reserve(notes.size() * 2);
		for (const sounding& n : notes) {
			// A little short of the full length, so a repeated note strikes again.
			const int64_t gap = std::min<int64_t>((n.end_us - n.start_us) / 20, 20'000);
			song_event on;
			on.ms = static_cast<uint32_t>((n.start_us + 500) / 1000);
			on.what = song_event::kind::note_on;
			on.a = n.key;
			on.b = 90;
			song_event off = on;
			off.ms = static_cast<uint32_t>((n.end_us - gap) / 1000);
			off.what = song_event::kind::note_off;
			off.b = 0;
			out.push_back(on);
			out.push_back(off);
		}
		// By time, a note's end before another's start at the same moment.
		std::sort(out.begin(), out.end(), [](const song_event& x, const song_event& y) {
			if (x.ms != y.ms)
				return x.ms < y.ms;
			return x.what == song_event::kind::note_off && y.what != song_event::kind::note_off;
		});
		return true;
	}
};

} // namespace

bool parse_abc(std::string_view text, song_events& out, const char*& why) {
	parser p{text};
	return p.run(out, why);
}

} // namespace lesh::sound
