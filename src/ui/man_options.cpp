#include "ui/man_options.h"

#include "ui/foreign_files.h"
#include "ui/slow_paths.h"
#include "ui/spec_completion.h"

#include <algorithm>
#include <climits>
#include <cstdlib>
#include <optional>
#include <unistd.h>

namespace lesh::ui {
namespace {

constexpr std::size_t kMostSource = std::size_t{2} << 20;
constexpr std::size_t kMostOptions = 2000;
constexpr std::size_t kMostName = 48;
constexpr std::size_t kMostSentence = 200;

// Around what a page sets in italics, the font of a value to fill in. No page has
// these bytes: a control character is dropped on the way.
constexpr char kValueFrom = '\x01';
constexpr char kValueTo = '\x02';

[[nodiscard]] bool is_blank(char c) noexcept { return c == ' ' || c == '\t'; }
[[nodiscard]] bool is_letter(char c) noexcept {
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}
[[nodiscard]] bool is_name(char c) noexcept {
	return is_letter(c) || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '+' || c == '.'
	       || c == ':' || c == '?' || c == '@' || c == '#';
}

// ---------------------------------------------------------------------------
// Roff, as far as a list of options goes
// ---------------------------------------------------------------------------

// What `\(xx` or `\[xx]` stands for.
[[nodiscard]] std::string_view special(std::string_view name) noexcept {
	struct row {
		std::string_view name;
		std::string_view text;
	};
	static constexpr row kRows[] = {
		{"hy", "-"}, {"mi", "-"}, {"en", "-"}, {"em", " - "}, {"aq", "'"}, {"cq", "'"}, {"oq", "'"},
		{"dq", "\""}, {"lq", "\""}, {"rq", "\""}, {"ha", "^"}, {"ti", "~"}, {"rs", "\\"},
		{"bv", "|"}, {"ba", "|"}, {"or", "|"}, {"at", "@"}, {"sh", "#"}, {"lB", "["}, {"rB", "]"},
		{"lC", "{"}, {"rC", "}"}, {"ga", "`"}, {"sl", "/"}, {"la", "<"}, {"ra", ">"}, {"->", "->"},
		{"co", "(c)"}, {"mu", "x"}, {"*(", ""},
	};
	for (const row& one : kRows)
		if (one.name == name)
			return one.text;
	return {};
}

class page_reader {
public:
	page_reader(std::string_view command, std::string_view source)
		: _builder(command), _command(command), _left(source) {}

	tl::unique<spec::command_spec> read() {
		std::string_view line;
		while (next_line(line) && _made < kMostOptions)
			take(line);
		flush();
		return _builder.finish();
	}

private:
	// --- lines -------------------------------------------------------------

	bool next_line(std::string_view& line) {
		if (_left.empty())
			return false;
		const std::size_t end = _left.find('\n');
		line = _left.substr(0, end);
		_left.remove_prefix(end == std::string_view::npos ? _left.size() : end + 1);
		if (line.ends_with('\r'))
			line.remove_suffix(1);
		return true;
	}
	static bool is_macro(std::string_view line) noexcept {
		return !line.empty() && (line.front() == '.' || line.front() == '\'');
	}
	// `.TP 4` is `TP`, with `4` left in `line`.
	static std::string_view macro_of(std::string_view& line) noexcept {
		line.remove_prefix(1);
		while (!line.empty() && is_blank(line.front()))
			line.remove_prefix(1);
		const std::string_view name = line.substr(0, line.find_first_of(" \t"));
		line.remove_prefix(name.size());
		return name;
	}

	// Skips to the line `.<end>`.
	void skip_to(std::string_view end) {
		std::string_view line;
		while (next_line(line))
			if (is_macro(line) && macro_of(line) == end)
				return;
	}

	void take(std::string_view line) {
		if (!is_macro(line)) {
			const bool indented = !line.empty() && is_blank(line.front());
			while (!line.empty() && is_blank(line.front()))
				line.remove_prefix(1);
			if (line.empty()) {
				paragraph();
				return;
			}
			if (_literal)
				return;
			_line.clear();
			text(line, _line);
			// pandoc's and docbook's lists: a paragraph that is the option, and what
			// it does behind that.
			if (_fresh && !indented && begins_option(_line)) {
				one_option made;
				if (names_of(_line, made, false).empty()) {
					tag(_line, false);
					return;
				}
			}
			sentence(_line);
			return;
		}
		const std::string_view whole = line;
		const std::string_view name = macro_of(line);
		if (name.empty() || name.starts_with("\\\"") || name == "PD" || name == "ns" || name == "rs")
			return;
		if (name == "de" || name == "de1" || name == "ig" || name == "am") {
			skip_to(".");
			return;
		}
		if (name == "SH" || name == "Sh" || name == "SS" || name == "Ss") {
			flush();
			_sentence_over = true;
			_literal = false;
			if (name.back() == 'H' || name == "Sh") {
				_line.clear();
				text(line, _line);
				while (!_line.empty() && (_line.front() == ' ' || _line.front() == '"'))
					_line.erase(0, 1);
				_quiet = std::string_view{_line}.starts_with("EXAMPLE") || std::string_view{_line}.starts_with("SEE")
				         || std::string_view{_line}.starts_with("HISTORY") || std::string_view{_line}.starts_with("SYNOPSIS")
				         || std::string_view{_line}.starts_with("BUGS") || std::string_view{_line}.starts_with("NAME");
			}
			_fresh = true;
			return;
		}
		if (name == "nf" || name == "EX" || name == "Vb" || name == "Bd") {
			_literal = true;
			return;
		}
		if (name == "fi" || name == "EE" || name == "Ve" || name == "Ed") {
			_literal = false;
			paragraph();
			return;
		}
		if (_literal)
			return;
		if (name == "TP" || name == "TQ") {
			std::string_view next;
			// The next line with words is the tag.
			while (next_line(next)) {
				if (!is_macro(next))
					break;
				std::string_view rest = next;
				const std::string_view what = macro_of(rest);
				if (what != "PD" && !what.starts_with("\\\""))
					break;
			}
			_line.clear();
			render(next, _line);
			if (begins_option(_line))
				tag(_line, name == "TQ");
			else
				paragraph();
			return;
		}
		if (name == "IP") {
			_line.clear();
			std::string_view first;
			if (argument(line, first))
				text(first, _line);
			// `.IP` with nothing goes on with what was said.
			if (_line.empty())
				return;
			if (begins_option(_line))
				tag(_line, false);
			else
				paragraph();
			return;
		}
		if (name == "It") {
			_line.clear();
			mdoc(line, _line);
			// `.It Fl a Xo` goes on until `.Xc`.
			if (trailing_xo(whole)) {
				std::string_view more;
				while (next_line(more)) {
					if (is_macro(more)) {
						std::string_view rest = more;
						if (macro_of(rest) == "Xc")
							break;
						mdoc(more.substr(1), _line);
					} else {
						text(more, _line);
					}
				}
			}
			if (begins_option(_line))
				tag(_line, false, true);
			else
				paragraph();
			return;
		}
		if (name == "PP" || name == "P" || name == "LP" || name == "HP" || name == "Pp" || name == "sp"
		    || name == "El" || name == "Bl") {
			paragraph();
			return;
		}
		if (name == "RS" || name == "RE" || name == "br" || name == "ad" || name == "in" || name == "ti")
			return;
		_line.clear();
		render(whole, _line);
		if (_line.empty())
			return;
		if (_fresh && begins_option(_line) && !is_mdoc(name))
			tag(_line, false);
		else
			sentence(_line);
	}

	static bool trailing_xo(std::string_view line) noexcept {
		while (!line.empty() && is_blank(line.back()))
			line.remove_suffix(1);
		return line.ends_with(" Xo");
	}

	// A line of text, or of a macro that sets some.
	void render(std::string_view line, tl::small_string& into) {
		if (!is_macro(line)) {
			text(line, into);
			return;
		}
		std::string_view rest = line;
		const std::string_view name = macro_of(rest);
		if (name == "B" || name == "I" || name == "SB" || name == "SM" || name == "BI" || name == "BR"
		    || name == "IB" || name == "IR" || name == "RB" || name == "RI") {
			// Two letters are two fonts in turn, with no blank between the words.
			const bool turns = name.size() == 2 && name != "SB" && name != "SM";
			std::string_view word;
			for (std::size_t n = 0; argument(rest, word); ++n) {
				const char font = turns ? name[n % 2] : name.back();
				if (n != 0 && !turns)
					into.push_back(' ');
				if (font == 'I')
					into.push_back(kValueFrom);
				text(word, into);
				if (font == 'I')
					into.push_back(kValueTo);
			}
			return;
		}
		if (is_mdoc(name))
			mdoc(line.substr(1), into);
	}

	// The next argument of a macro, in double quotes or up to a blank.
	static bool argument(std::string_view& rest, std::string_view& word) noexcept {
		while (!rest.empty() && is_blank(rest.front()))
			rest.remove_prefix(1);
		if (rest.empty())
			return false;
		if (rest.front() == '"') {
			rest.remove_prefix(1);
			word = rest.substr(0, rest.find('"'));
			rest.remove_prefix(std::min(word.size() + 1, rest.size()));
			return true;
		}
		std::size_t end = 0;
		// `\ ` is a blank inside the word.
		while (end < rest.size() && !is_blank(rest[end]))
			end += rest[end] == '\\' && end + 1 < rest.size() ? 2 : 1;
		word = rest.substr(0, end);
		rest.remove_prefix(word.size());
		return true;
	}

	// `text` without its escapes.
	void text(std::string_view line, tl::small_string& into) {
		bool value = false;
		const auto font = [&](std::string_view name) {
			const bool now = name == "I" || name == "2";
			if (now != value)
				into.push_back(now ? kValueFrom : kValueTo);
			value = now;
		};
		for (std::size_t at = 0; at < line.size(); ++at) {
			const char c = line[at];
			if (c != '\\') {
				if (static_cast<unsigned char>(c) >= 0x20)
					into.push_back(c);
				else if (c == '\t')
					into.push_back(' ');
				continue;
			}
			if (++at == line.size())
				break;
			// The name of an escape: one byte, `(xx` or `[...]`.
			const auto name = [&](std::size_t from) {
				if (from >= line.size())
					return std::string_view{};
				if (line[from] == '(') {
					at = std::min(from + 2, line.size() - 1);
					return line.substr(from + 1, 2);
				}
				if (line[from] == '[') {
					const std::size_t end = line.find(']', from);
					at = end == std::string_view::npos ? line.size() - 1 : end;
					return line.substr(from + 1, at - from - 1);
				}
				at = from;
				return line.substr(from, 1);
			};
			switch (line[at]) {
				case 'f': font(name(at + 1)); break;
				case '-': into.push_back('-'); break;
				case 'e':
				case '\\': into.push_back('\\'); break;
				case ' ':
				case '~':
				case '0': into.push_back(' '); break;
				case '.': into.push_back('.'); break;
				case '\'': into.push_back('\''); break;
				case '`': into.push_back('`'); break;
				case '"': at = line.size(); break;  // a comment
				case '(':
				case '[': into.append(special(name(at))); break;
				case '*':
					// pod2man's `\*(--`.
					if (const std::string_view one = name(at + 1); one == "--" || one == "-")
						into.append(one);
					break;
				case 's':
					// `\s-1`, `\s0`.
					if (at + 1 < line.size() && (line[at + 1] == '+' || line[at + 1] == '-'))
						++at;
					(void)name(at + 1);
					break;
				case 'm':
				case 'M':
				case 'F':
				case 'k':
				case 'n':
				case 'g': (void)name(at + 1); break;
				case 'h':
				case 'v':
				case 'w':
				case 'X':
				case 'Z':
				case 'l':
				case 'L':
				case 'o':
					// `\h'...'`.
					if (at + 1 < line.size()) {
						const std::size_t end = line.find(line[at + 1], at + 2);
						at = end == std::string_view::npos ? line.size() : end;
					}
					break;
				default: break;  // `\&`, `\|`, `\c` and their like set nothing
			}
		}
		if (value)
			into.push_back(kValueTo);
	}

	// --- mdoc --------------------------------------------------------------

	static bool is_mdoc(std::string_view name) noexcept {
		static constexpr std::string_view kMacros[] = {
			"Ad", "Ao", "Ac", "Ap", "Aq", "Ar", "Bo", "Bc", "Bq", "Brq", "Bro", "Brc", "Cm", "Do", "Dc",
			"Dq", "Dv", "Em", "Er", "Ev", "Fa", "Fl", "Fn", "Ic", "Li", "Lk", "Ms", "Nm", "No", "Ns", "Op",
			"Oo", "Oc", "Pa", "Pf", "Po", "Pc", "Pq", "Qo", "Qc", "Ql", "Qq", "So", "Sc", "Sq", "Sx", "Sy",
			"Tn", "Ux", "Va", "Vt", "Xo", "Xc", "Xr", "Bx", "Fx", "Nx", "Ox", "At", "Dl", "D1", "Xs"};
		return std::find(std::begin(kMacros), std::end(kMacros), name) != std::end(kMacros);
	}

	// `Fl o Ar file , Fl Fl output Ns = Ns Ar file` as it is set.
	void mdoc(std::string_view line, tl::small_string& into) {
		std::string_view word;
		std::string_view said;     // the macro that holds
		bool glued = into.empty();  // no blank before the next word
		bool named = true;         // `said` has had its word
		const auto space = [&] {
			if (!glued && !into.empty() && into.back() != ' ')
				into.push_back(' ');
			glued = false;
		};
		const auto finish = [&] {
			// `Fl` by itself is a dash, `Nm` the command, and `Ar` a file.
			if (named)
				return;
			named = true;
			if (said == "Nm") {
				space();
				into.append(_command);
			} else if (said == "Ar") {
				space();
				into.push_back(kValueFrom);
				into.append("file ...");
				into.push_back(kValueTo);
			} else if (said == "Fl") {
				space();
				into.push_back('-');
				glued = true;
			}
		};
		while (!line.empty() && is_blank(line.front()))
			line.remove_prefix(1);
		while (true) {
			const bool quoted = !line.empty() && line.find_first_not_of(" \t") != std::string_view::npos
			                    && line[line.find_first_not_of(" \t")] == '"';
			if (!argument(line, word))
				break;
			if (!quoted && is_mdoc(word)) {
				finish();
				said = word;
				named = !(said == "Fl" || said == "Ar" || said == "Nm");
				if (said == "Ns" || said == "Ap") {
					glued = true;
					if (said == "Ap")
						into.push_back('\'');
				} else if (said == "Op" || said == "Oo" || said == "Bq" || said == "Bo") {
					space();
					into.push_back('[');
					glued = true;
					_closing += said == "Op" || said == "Bq" ? 1 : 0;
				} else if (said == "Oc" || said == "Bc") {
					into.push_back(']');
				} else if (said == "Aq" || said == "Ao") {
					space();
					glued = true;
				}
				continue;
			}
			// Punctuation sits against the word before it.
			if (word.size() == 1 && std::string_view{",.;:)]|"}.find(word[0]) != std::string_view::npos) {
				finish();
				if (word[0] == '|')
					space();
				into.append(word);
				continue;
			}
			if (said == "Fl" && word == "\\&") {
				finish();
				continue;
			}
			named = true;
			space();
			if (said == "Fl") {
				into.push_back('-');
				text(word, into);
			} else if (said == "Ar" || said == "Va" || said == "Fa") {
				into.push_back(kValueFrom);
				text(word, into);
				into.push_back(kValueTo);
			} else {
				text(word, into);
			}
			if (said == "Pf") {
				glued = true;
				said = {};
			}
		}
		finish();
		for (; _closing > 0; --_closing)
			into.push_back(']');
	}

	// --- options -----------------------------------------------------------

	// Whether `line` names an option: `-x`, `--long`, `--[no-]long`.
	[[nodiscard]] static bool begins_option(std::string_view line) noexcept {
		while (!line.empty() && (line.front() == ' ' || line.front() == '"'))
			line.remove_prefix(1);
		std::size_t dashes = 0;
		while (dashes < line.size() && line[dashes] == '-')
			++dashes;
		if (dashes == 0 || dashes > 2 || dashes == line.size())
			return false;
		const char next = line[dashes];
		return is_letter(next) || (next >= '0' && next <= '9') || next == '?' || next == '@' || next == '#'
		       || line.substr(dashes).starts_with("[no");
	}

	void paragraph() {
		_fresh = true;
		_sentence_over = _sentence_over || !_sentence.empty();
	}

	// The options `line` names are the ones the text that follows is about. `more`:
	// other names of the last ones.
	void tag(std::string_view line, bool more, bool marked = false) {
		if (_quiet)
			return;
		if (!_sentence.empty() || (_sentence_over && !more))
			flush();
		_sentence_over = false;
		_fresh = false;
		if (!more || _pending.empty())
			_pending.emplace_back();
		(void)names_of(line, _pending.back(), marked);
	}

	struct one_option {
		tl::vector<tl::small_string> names;
		tl::small_string placeholder;
		bool takes = false;
		bool optional = false;
		bool bare_long = false;  // a long name that was written without the value
	};

	static void skip(std::string_view& line, std::string_view what) noexcept {
		while (!line.empty() && what.find(line.front()) != std::string_view::npos)
			line.remove_prefix(1);
	}

	// What is left of `line` behind them. `marked`: its values are, as mdoc's are.
	static std::string_view names_of(std::string_view line, one_option& into, bool marked) {
		const auto add = [&](std::string_view name) {
			if (name.size() < 2 || name.size() > kMostName || name == "--")
				return;
			for (const tl::small_string& had : into.names)
				if (had == name)
					return;
			into.names.emplace_back(name);
		};
		while (true) {
			skip(line, " \",;|/\x02");
			if (line.starts_with("or ") || line.starts_with("and "))
				line.remove_prefix(line.find(' ') + 1);
			skip(line, " ");
			if (!begins_option(line))
				return line;
			std::size_t at = line.starts_with("--") ? 2 : 1;
			tl::small_string name{line.substr(0, at)};
			// `--[no-]color` is two.
			std::string_view no;
			if (line.substr(at).starts_with("[no-]")) {
				no = "no-";
				at += 5;
			} else if (line.substr(at).starts_with("[no]")) {
				no = "no";
				at += 4;
			}
			const std::size_t from = at;
			while (at < line.size() && is_name(line[at]))
				++at;
			std::string_view spelled = line.substr(from, at - from);
			while (!spelled.empty() && (spelled.back() == '.' || spelled.back() == ':'))
				spelled.remove_suffix(1);
			name.append(spelled);
			const std::size_t had = into.names.size();
			add(name);
			if (!no.empty()) {
				name.assign(line.substr(0, 2)).append(no).append(spelled);
				add(name);
			}
			const bool long_name = name.size() > 2;
			line.remove_prefix(at);

			// Its value: `=file`, `[=file]`, ` file`, `file` in another font.
			bool optional = false;
			bool joined = false;
			std::string_view rest = line;
			if (rest.starts_with('[')) {
				optional = true;
				rest.remove_prefix(1);
			}
			skip(rest, "\x02");
			if (rest.starts_with('=')) {
				joined = true;
				rest.remove_prefix(1);
				if (rest.starts_with('[')) {
					optional = true;
					rest.remove_prefix(1);
				}
			}
			bool blank = false;
			while (!joined && !rest.empty() && rest.front() == ' ') {
				blank = true;
				rest.remove_prefix(1);
			}
			if (blank && rest.starts_with('[')) {
				optional = true;
				rest.remove_prefix(1);
				skip(rest, "=");
			}
			const bool italic = rest.starts_with(kValueFrom);
			const bool angled = rest.starts_with('<');
			// Without a sign that it is one, a value is a word in capitals or the only
			// word there is: `-o file`, but not `-v be verbose`.
			std::string_view value;
			if (joined || italic || angled || optional) {
				value = value_at(rest);
			} else if (blank && !rest.empty() && rest.front() != '-') {
				const std::string_view word = rest.substr(0, rest.find_first_of(" ,|/"));
				const std::string_view behind = rest.substr(word.size());
				if (word != "or" && word != "and" && (is_letter(word.empty() ? '\0' : word.front()) || rest.front() == '{')
				    && (behind.empty() || behind.front() != ' ' || behind.starts_with(" -")))
					value = value_at(rest);
			}
			// `-g, --sort=general`: another option's way to say this one.
			if (marked && joined && !italic && !angled && had != 0 && !into.takes && !lists_words(value)) {
				into.names.resize(had);
				line = rest.substr(value.size());
				continue;
			}
			if (!value.empty()) {
				into.takes = true;
				into.optional = into.optional || optional;
				if (into.placeholder.empty())
					clean_value(value, into.placeholder);
				line = rest.substr(static_cast<std::size_t>(value.data() + value.size() - rest.data()));
				skip(line, "]>}\x02");
			} else {
				into.bare_long = into.bare_long || long_name;
				if (optional || joined)
					return line;  // `[=` and nothing we can read
			}
		}
	}

	// A value up to its end: the closing bracket or font, or a blank or a comma.
	static std::string_view value_at(std::string_view rest) noexcept {
		const char open = rest.empty() ? '\0' : rest.front();
		const char close = open == kValueFrom ? kValueTo : open == '<' ? '>' : open == '{' ? '}' : '\0';
		if (close != '\0')
			if (const std::size_t end = rest.find(close); end != std::string_view::npos)
				return rest.substr(0, end + 1);
		return rest.substr(0, rest.find_first_of(" ,/]\x02"));
	}
	static void clean_value(std::string_view value, tl::small_string& into) {
		for (const char c : value)
			if (std::string_view{"<>{}[]\"\x01\x02"}.find(c) == std::string_view::npos
			    && ((c != '=' && c != ' ') || !into.empty()))
				into.push_back(c);
		while (!into.empty() && into.back() == ':')
			into.pop_back();
	}

	// Words after the options: the first sentence is what is said of them.
	void sentence(std::string_view line) {
		_fresh = false;
		if (_pending.empty() || _sentence_over)
			return;
		if (!_sentence.empty() && _sentence.back() != ' ' && !line.empty()
		    && std::string_view{",.;:)"}.find(line.front()) == std::string_view::npos)
			_sentence.push_back(' ');
		for (std::size_t at = 0; at < line.size(); ++at) {
			const char c = line[at];
			if (c == kValueFrom || c == kValueTo || (c == ' ' && !_sentence.empty() && _sentence.back() == ' '))
				continue;
			// A sentence ends at the end of a line, or before a capital.
			std::size_t next = at + 1;
			while (next < line.size() && (line[next] == ' ' || line[next] == kValueFrom || line[next] == kValueTo))
				++next;
			if (c == '.' && (next == line.size() || (line[at + 1] == ' ' && line[next] >= 'A' && line[next] <= 'Z'))
			    && !_sentence_ends_in_short(_sentence)) {
				_sentence_over = true;
				return;
			}
			_sentence.push_back(c);
		}
		if (_sentence.size() > kMostSentence)
			_sentence_over = true;
	}
	// `e.g.`, `i.e.`, `etc.`: no end.
	static bool _sentence_ends_in_short(std::string_view said) noexcept {
		return said.ends_with("e.g") || said.ends_with("i.e") || said.ends_with("etc") || said.ends_with("vs");
	}

	// `when|always`, as choices.
	static bool lists_words(std::string_view value) noexcept {
		return value.find_first_of("|,") != std::string_view::npos
		       && value.find_first_of(" .=*") == std::string_view::npos && is_letter(value.front());
	}
	static bool names(std::string_view value, std::string_view what) noexcept {
		return std::search(value.begin(), value.end(), what.begin(), what.end(), [](char a, char b) {
			       return (a >= 'A' && a <= 'Z' ? static_cast<char>(a + ('a' - 'A')) : a) == b;
		       }) != value.end();
	}

	void flush() {
		while (!_sentence.empty() && _sentence.back() == ' ')
			_sentence.pop_back();
		for (one_option& one : _pending) {
			tl::vector<std::string_view> fresh;
			for (const tl::small_string& name : one.names)
				if (bool& had = _seen[name]; !had) {
					had = true;
					fresh.push_back(name);
				}
			if (fresh.empty())
				continue;
			spec::index takes = spec::kNone;
			std::uint8_t flags = 0;
			if (one.takes) {
				const std::string_view value{one.placeholder};
				const bool listed = !value.empty() && lists_words(value);
				spec::sources from = 0;
				if (!listed && (names(value, "file") || names(value, "path")))
					from = spec::file;
				else if (!listed && names(value, "dir"))
					from = spec::directory;
				takes = _builder.value(from, value);
				for (std::string_view left = listed ? value : std::string_view{}; !left.empty();) {
					const std::string_view word = left.substr(0, left.find_first_of("|,"));
					left.remove_prefix(std::min(word.size() + 1, left.size()));
					if (usable_name(word))
						_builder.choice(takes, word);
				}
				flags = spec::option_repeatable;
				if (one.optional || one.bare_long)
					flags |= spec::option_value_optional;
			}
			(void)_builder.option(spec::builder::root, fresh, _sentence, takes, flags);
			++_made;
		}
		_pending.clear();
		_sentence.clear();
		_sentence_over = false;
	}

	spec::builder _builder;
	std::string_view _command;
	std::string_view _left;
	tl::small_string _line;
	tl::vector<one_option> _pending;
	tl::small_string _sentence;
	tl::name_table<bool> _seen;
	std::size_t _made = 0;
	int _closing = 0;
	bool _sentence_over = false;
	bool _fresh = true;     // a paragraph begins
	bool _literal = false;  // an example, set as it is written
	bool _quiet = false;    // a section that explains no options
};

constexpr std::string_view kKind = "man";

} // namespace

tl::unique<spec::command_spec> read_man_page(std::string_view command, std::string_view source) {
	return page_reader{command, source}.read();
}

// ---------------------------------------------------------------------------
// Which page, and when
// ---------------------------------------------------------------------------

bool man_options::complete(const provider_request& request, provider_sink& sink) {
	const std::string_view command = request.word(0);
	if (command.empty() || request.knowledge == nullptr || _owe == nullptr)
		return false;
	std::string_view below;
	for (std::size_t at = 1; at < request.current; ++at) {
		const std::string_view word = request.words[at];
		if (word == "--")
			return false;
		if (below.empty() && !word.empty() && word.front() != '-')
			below = word;
	}
	// A function or a builtin of this name is not what the page is about.
	const command_kind is = request.knowledge->classify(command);
	if (is != command_kind::external && is != command_kind::unknown)
		return false;
	std::string_view path;
	(void)request.knowledge->path(path);
	if (_path != path) {
		_path.assign(path);
		_entries.clear();
		_queue.clear();
	}
	_slow = request.slow;
	if (!_cache_known) {
		_cache_known = true;
		std::string_view xdg;
		std::string_view home;
		(void)request.knowledge->variable("XDG_CACHE_HOME", xdg);
		(void)request.knowledge->variable("HOME", home);
		_cache = spec_cache{spec_cache::directory_for(xdg, home)};
	}

	tl::small_string key{command};
	// A word that could be part of a page's name.
	if (!below.empty() && below.size() <= kMostName
	    && std::all_of(below.begin(), below.end(), [](char c) { return is_name(c) && c != ':'; }))
		key.append(" ").append(below);
	for (;;) {
		entry& one = _entries[key];
		const bool none = one.spec == nullptr;
		if (one.is == entry::status::unasked
		    || (one.is == entry::status::known && none && one.looked != _boundary)) {
			one.is = entry::status::owed;
			_queue.push_back(key);
			_owe(_owe_userdata);
		}
		if (one.is == entry::status::owed) {
			if (request.waits != source_patience::may_wait)
				return false;
			sink.wait();
			return true;
		}
		if (!none)
			return complete_from_spec(*one.spec, request, sink);
		if (!one.of_command)
			return false;
		key.assign(command);
	}
}

bool man_options::usable(std::string_view path) const {
	return _slow == nullptr || _slow->local(path);
}

// `name`'s page in the manual that belongs to the programs in `directory`.
bool man_options::page_beside(std::string_view directory, std::string_view name,
                              tl::small_string& page) const {
	while (directory.size() > 1 && directory.back() == '/')
		directory.remove_suffix(1);
	const std::size_t slash = directory.rfind('/');
	const std::string_view last = slash == std::string_view::npos ? directory : directory.substr(slash + 1);
	if (last != "bin" && last != "sbin")
		return false;
	const std::string_view prefix = directory.substr(0, slash);
	const auto in = [&](std::string_view root, std::string_view below) {
		for (const char section : {'1', '8', '6'}) {
			page.assign(root).append(below).append("/man").push_back(section);
			page.append("/").append(name).append(".").push_back(section);
			struct source_stamp stamp;
			if (usable(page) && stamp_file(page.c_str(), stamp))
				return true;
		}
		return false;
	};
	if (in(prefix, "/share/man") || in(prefix, "/man") || (prefix.empty() && in("/usr", "/share/man")))
		return true;
#ifdef __APPLE__
	// What /usr/bin has of the developer tools is a stand-in for them.
	if (prefix == "/usr")
		for (const std::string_view tools : {"/var/db/xcode_select_link/usr", "/Library/Developer/CommandLineTools/usr",
		                                     "/Applications/Xcode.app/Contents/Developer/usr"})
			if (in(tools, "/share/man"))
				return true;
#endif
	return false;
}

[[gnu::cold]] void man_options::look(std::string_view asked, entry& one) {
	one.is = entry::status::known;
	one.looked = _boundary;
	one.spec = nullptr;
	const std::size_t blank = asked.find(' ');
	const std::string_view command = asked.substr(0, blank);
	const bool below = blank != std::string_view::npos;
	one.of_command = below;

	// The directory it runs from.
	tl::small_string file;
	if (const std::size_t slash = command.rfind('/'); slash != std::string_view::npos) {
		if (command.front() != '/')
			return;
		file.assign(command);
	} else {
		for (std::string_view left{_path}; !left.empty() && file.empty();) {
			const std::string_view directory = left.substr(0, left.find(':'));
			left.remove_prefix(std::min(directory.size() + 1, left.size()));
			if (directory.empty() || directory.front() != '/')
				continue;
			file.assign(directory).append("/").append(command);
			source_stamp stamp;
			if (!usable(file) || !stamp_file(file.c_str(), stamp) || ::access(file.c_str(), X_OK) != 0)
				file.clear();
		}
	}
	const std::size_t slash = std::string_view{file}.rfind('/');
	if (file.empty() || slash == std::string_view::npos || !usable(file))
		return;
	tl::small_string name{std::string_view{file}.substr(slash + 1)};
	if (below)
		name.append("-").append(asked.substr(blank + 1));

	tl::small_string page;
	if (!page_beside(std::string_view{file}.substr(0, slash), name, page)) {
		// A link into the place it was installed in, where its page is as well.
		char real[PATH_MAX];
		if (::realpath(file.c_str(), real) == nullptr)
			return;
		const std::string_view there{real};
		if (!usable(there) || !page_beside(there.substr(0, there.rfind('/')), name, page))
			return;
	}
	one.of_command = false;

	source_stamp stamp;
	if (!stamp_file(page.c_str(), stamp))
		return;
	const bool caches = _cache.enabled() && usable(_cache.directory());
	if (caches)
		one.spec = _cache.load(kKind, name, kManReaderVersion, page, stamp, {});
	if (one.spec == nullptr) {
		tl::small_string source;
		file_stamp read;
		if (!read_regular(page, source, kMostSource, read) || source.starts_with("\x1f\x8b"))
			return;
		// `.so man1/other.1` is the page of that name.
		if (std::string_view{source}.starts_with(".so ")) {
			std::string_view other = std::string_view{source}.substr(4);
			other = other.substr(0, other.find_first_of(" \t\r\n"));
			if (other.empty() || other.front() == '/' || other.find("..") != std::string_view::npos)
				return;
			const std::string_view here{page};
			const std::size_t section = here.rfind('/');
			tl::small_string next{other.find('/') == std::string_view::npos
			                          ? here.substr(0, section + 1)
			                          : here.substr(0, here.rfind('/', section - 1) + 1)};
			next.append(other);
			if (!usable(next) || !read_regular(next, source, kMostSource, read))
				return;
		}
		one.spec = read_man_page(name, source);
		if (caches)
			_cache.store(kKind, name, kManReaderVersion, page, stamp, *one.spec, {});
	}
	if (one.spec->option_count() == 0)
		one.spec = nullptr;
}

bool man_options::step() {
	if (_queue.empty())
		return false;
	const tl::small_string asked = std::move(_queue.front());
	_queue.erase(_queue.begin());
	entry& one = _entries[asked];
	look(asked, one);
	if (one.of_command) {
		const std::string_view command = std::string_view{asked}.substr(0, std::string_view{asked}.find(' '));
		if (entry& whole = _entries[command]; whole.is == entry::status::unasked)
			look(command, whole);
	}
	if (_ready != nullptr)
		_ready(_ready_userdata);
	return true;
}

} // namespace lesh::ui
