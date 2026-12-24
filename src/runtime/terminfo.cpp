// See terminfo.h.

#include "runtime/terminfo.h"

#include "substrate/numeric.h"

#include <algorithm>
#include <cstdio>
#include <fcntl.h>
#include <iterator>
#include <sys/types.h>
#include <unistd.h>
#include <utility>

namespace lesh::runtime {

namespace {

// term(5)'s order, which is the file's.
constexpr std::string_view kFlagNames{
	"bw am xsb xhp xenl eo gn hc km hs in da db mir msgr os eslok xt hz ul xon nxon mc5i chts "
	"nrrmc npc ndscr ccc bce hls xhpa crxm daisy xvpa sam cpix lpix OTbs OTns OTnc OTMT OTNL OTpt "
	"OTxr "};
constexpr std::string_view kNumberNames{
	"cols it lines lm xmc pb vt wsl nlab lh lw ma wnum colors pairs ncv bufsz spinv spinh maddr "
	"mjump mcs mls npins orc orl orhi orvi cps widcs btns bitwin bitype OTug OTdC OTdN OTdB OTdT "
	"OTkn "};
constexpr std::string_view kStringNames{
	"cbt bel cr csr tbc clear el ed hpa cmdch cup cud1 home civis cub1 mrcup cnorm cuf1 ll cuu1 "
	"cvvis dch1 dl1 dsl hd smacs blink bold smcup smdc dim smir invis prot rev smso smul ech "
	"rmacs sgr0 rmcup rmdc rmir rmso rmul flash ff fsl is1 is2 is3 if ich1 il1 ip kbs ktbc kclr "
	"kctab kdch1 kdl1 kcud1 krmir kel ked kf0 kf1 kf10 kf2 kf3 kf4 kf5 kf6 kf7 kf8 kf9 khome "
	"kich1 kil1 kcub1 kll knp kpp kcuf1 kind kri khts kcuu1 rmkx smkx lf0 lf1 lf10 lf2 lf3 lf4 "
	"lf5 lf6 lf7 lf8 lf9 rmm smm nel pad dch dl cud ich indn il cub cuf rin cuu pfkey pfloc pfx "
	"mc0 mc4 mc5 rep rs1 rs2 rs3 rf rc vpa sc ind ri sgr hts wind ht tsl uc hu iprog ka1 ka3 kb2 "
	"kc1 kc3 mc5p rmp acsc pln kcbt smxon rmxon smam rmam xonc xoffc enacs smln rmln kbeg kcan "
	"kclo kcmd kcpy kcrt kend kent kext kfnd khlp kmrk kmsg kmov knxt kopn kopt kprv kprt krdo "
	"kref krfr krpl krst kres ksav kspd kund kBEG kCAN kCMD kCPY kCRT kDC kDL kslt kEND kEOL kEXT "
	"kFND kHLP kHOM kIC kLFT kMSG kMOV kNXT kOPT kPRV kPRT kRDO kRPL kRIT kRES kSAV kSPD kUND rfi "
	"kf11 kf12 kf13 kf14 kf15 kf16 kf17 kf18 kf19 kf20 kf21 kf22 kf23 kf24 kf25 kf26 kf27 kf28 "
	"kf29 kf30 kf31 kf32 kf33 kf34 kf35 kf36 kf37 kf38 kf39 kf40 kf41 kf42 kf43 kf44 kf45 kf46 "
	"kf47 kf48 kf49 kf50 kf51 kf52 kf53 kf54 kf55 kf56 kf57 kf58 kf59 kf60 kf61 kf62 kf63 el1 mgc "
	"smgl smgr fln sclk dclk rmclk cwin wingo hup dial qdial tone pulse hook pause wait u0 u1 u2 "
	"u3 u4 u5 u6 u7 u8 u9 op oc initc initp scp setf setb cpi lpi chr cvr defc swidm sdrfq sitm "
	"slm smicm snlq snrmq sshm ssubm ssupm sum rwidm ritm rlm rmicm rshm rsubm rsupm rum mhpa "
	"mcud1 mcub1 mcuf1 mvpa mcuu1 porder mcud mcub mcuf mcuu scs smgb smgbp smglp smgrp smgt "
	"smgtp sbim scsd rbim rcsd subcs supcs docr zerom csnm kmous minfo reqmp getm setaf setab "
	"pfxl devt csin s0ds s1ds s2ds s3ds smglr smgtb birep binel bicr colornm defbi endbi setcolor "
	"slines dispc smpch rmpch smsc rmsc pctrm scesc scesa ehhlm elhlm elohlm erhlm ethlm evhlm "
	"sgr1 slength OTi2 OTrs OTnl OTbc OTko OTma OTG2 OTG3 OTG1 OTG4 OTGR OTGL OTGU OTGD OTGH OTGV "
	"OTGC meml memu box1 "};
constexpr std::string_view kNames[] = {kFlagNames, kNumberNames, kStringNames};

constexpr std::size_t kFlags = 0;
constexpr std::size_t kNumbers = 1;
constexpr std::size_t kStrings = 2;

constexpr std::size_t names_in(std::string_view list) noexcept {
	std::size_t n = 0;
	for (const char c : list)
		n += c == ' ';
	return n;
}
constexpr std::size_t kHowMany[] = {names_in(kFlagNames), names_in(kNumberNames),
                                    names_in(kStringNames)};
constexpr std::size_t kStandardNames = kHowMany[0] + kHowMany[1] + kHowMany[2];

// The longest file ncurses reads.
constexpr std::size_t kMostBytes = 32768;

std::string_view name_at(std::string_view list, std::size_t index) noexcept {
	for (; index != 0; --index)
		list.remove_prefix(list.find(' ') + 1);
	return list.substr(0, list.find(' '));
}

bool read_file(const tl::string& path, tl::string& into) {
	const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return false;
	char block[4096];
	ssize_t n = 0;
	while ((n = ::read(fd, block, sizeof block)) > 0 && into.size() < kMostBytes)
		into.append(block, static_cast<std::size_t>(n));
	::close(fd);
	return n >= 0;
}

} // namespace

std::string_view terminal_capability::shown(tl::decimal& room) const noexcept {
	if (what == kind::text)
		return text;
	if (what == kind::flag)
		return number != 0 ? "yes" : "no";
	room = tl::decimal{number};
	return room;
}

uint32_t terminal_description::short_at(std::size_t at) const noexcept {
	const std::string_view b = _bytes;
	if (at + 2 > b.size())
		return 0xffff;
	return static_cast<unsigned char>(b[at]) | static_cast<uint32_t>(static_cast<unsigned char>(b[at + 1])) << 8;
}

std::string_view terminal_description::text_at(std::size_t at, std::size_t end) const noexcept {
	const std::string_view table = _bytes.view().substr(0, end);
	if (at >= table.size())
		return {};
	const std::size_t stop = table.find('\0', at);
	return stop == std::string_view::npos ? std::string_view{} : table.substr(at, stop - at);
}

bool terminal_description::parse() noexcept {
	_standard = _extended = section{};
	const uint32_t magic = short_at(0);
	if (magic != 0432 && magic != 01036)
		return false;
	_number_size = magic == 01036 ? 4 : 2;
	const std::size_t whole = _bytes.size();
	// Lays `s` out from `at`; false when the file is too short for it.
	const auto lay = [&](section& s, std::size_t at, std::size_t more) {
		s.flags_at = static_cast<uint32_t>(at);
		at += s.flags;
		at += at & 1;
		s.numbers_at = static_cast<uint32_t>(at);
		at += std::size_t{s.numbers} * _number_size;
		s.strings_at = static_cast<uint32_t>(at);
		at += std::size_t{s.strings} * 2 + more * 2;
		s.table_at = static_cast<uint32_t>(at);
		return at + s.table_size <= whole;
	};
	section s;
	s.flags = short_at(4);
	s.numbers = short_at(6);
	s.strings = short_at(8);
	s.table_size = short_at(10);
	if (s.flags > kHowMany[kFlags] || s.numbers > kHowMany[kNumbers] ||
	    s.strings > kHowMany[kStrings] || !lay(s, 12 + std::size_t{short_at(2)}, 0))
		return false;
	_standard = s;

	std::size_t at = s.table_at + s.table_size;
	at += at & 1;
	if (at + 10 > whole)
		return true;
	section x;
	x.flags = short_at(at);
	x.numbers = short_at(at + 2);
	x.strings = short_at(at + 4);
	x.table_size = short_at(at + 8);
	const std::size_t names = std::size_t{x.flags} + x.numbers + x.strings;
	if (!lay(x, at + 10, names))
		return true;
	_names_at = x.strings_at + x.strings * 2;
	// The names' offsets count from the end of the last value.
	std::size_t end = x.table_at;
	for (std::size_t i = 0; i < x.strings; ++i)
		if (const uint32_t offset = short_at(x.strings_at + i * 2); offset < 0xfffe)
			end = std::max(end, x.table_at + offset + text_at(x.table_at + offset, whole).size() + 1);
	_names_table_at = static_cast<uint32_t>(end);
	_extended = x;
	return true;
}

void terminal_description::read(const place& from) {
	tl::string asked;
	for (const std::string_view one : {from.term, from.terminfo, from.home, from.directories}) {
		asked.append(one);
		asked.push_back('\0');
	}
	if (asked.view() == _asked.view())
		return;
	_asked = std::move(asked);
	_bytes.clear();
	const std::string_view term = from.term;
	if (term.empty() || term.find('/') != std::string_view::npos || term[0] == '.') {
		_standard = _extended = section{};
		return;
	}
	const auto from_directory = [&](std::string_view directory, std::string_view below = {}) {
		if (directory.empty())
			return false;
		// By the name's first letter, or, on macOS, by the letter's code.
		constexpr char kDigits[] = "0123456789abcdef";
		const auto first = static_cast<unsigned char>(term[0]);
		const char code[] = {kDigits[first >> 4], kDigits[first & 15]};
		for (const std::string_view sub : {term.substr(0, 1), std::string_view{code, 2}}) {
			tl::string path{directory};
			path.append(below);
			path.push_back('/');
			path.append(sub);
			path.push_back('/');
			path.append(term);
			_bytes.clear();
			if (read_file(path, _bytes) && parse())
				return true;
		}
		return false;
	};
	const auto from_system = [&] {
		return from_directory("/etc/terminfo") || from_directory("/lib/terminfo") ||
		       from_directory("/usr/share/terminfo");
	};
	if (from_directory(from.terminfo) || from_directory(from.home, "/.terminfo"))
		return;
	std::string_view rest = from.directories;
	while (!rest.empty()) {
		const std::size_t colon = std::min(rest.find(':'), rest.size());
		if (colon == 0 ? from_system() : from_directory(rest.substr(0, colon)))
			return;
		rest.remove_prefix(std::min(colon + 1, rest.size()));
	}
	if (!from_system()) {
		_bytes.clear();
		_standard = _extended = section{};
	}
}

std::size_t terminal_description::standard_size() const noexcept {
	return _bytes.empty() ? 0 : kStandardNames;
}

std::size_t terminal_description::size() const noexcept {
	return standard_size() + _extended.flags + _extended.numbers + _extended.strings;
}

terminal_capability terminal_description::of(const section& in, std::size_t kind,
                                             std::size_t index) const noexcept {
	using how = terminal_capability::kind;
	if (kind == kFlags)
		// One the file does not reach is off.
		return {how::flag, index < in.flags && _bytes.view()[in.flags_at + index] == 1, {}};
	if (kind == kNumbers) {
		if (index >= in.numbers)
			return {};
		const std::size_t at = in.numbers_at + index * _number_size;
		const uint32_t low = short_at(at);
		const int32_t n = _number_size == 4
		                      ? static_cast<int32_t>(low | short_at(at + 2) << 16)
		                      : static_cast<int32_t>(static_cast<int16_t>(low));
		return n < 0 ? terminal_capability{} : terminal_capability{how::number, n, {}};
	}
	if (index >= in.strings)
		return {};
	const uint32_t offset = short_at(in.strings_at + index * 2);
	if (offset >= 0xfffe)
		return {};
	return {how::text, 0, text_at(in.table_at + offset, in.table_at + in.table_size)};
}

terminal_capability terminal_description::at(std::size_t index,
                                             std::string_view& name) const noexcept {
	for (std::size_t kind = 0; kind < std::size(kNames); ++kind) {
		if (index < kHowMany[kind]) {
			const terminal_capability one = of(_standard, kind, index);
			if (one)
				name = name_at(kNames[kind], index);
			return one;
		}
		index -= kHowMany[kind];
	}
	name = text_at(_names_table_at + short_at(_names_at + index * 2),
	               _extended.table_at + _extended.table_size);
	if (name.empty())
		return {};
	for (std::size_t kind = 0; const std::size_t many :
	     {_extended.flags, _extended.numbers, _extended.strings}) {
		if (index < many)
			return of(_extended, kind, index);
		index -= many;
		++kind;
	}
	return {};
}

terminal_capability terminal_description::find(std::string_view name) const noexcept {
	if (_bytes.empty() || name.empty())
		return {};
	for (std::size_t kind = 0; kind < std::size(kNames); ++kind) {
		std::string_view list = kNames[kind];
		for (std::size_t i = 0; !list.empty(); ++i) {
			const std::size_t space = list.find(' ');
			if (list.substr(0, space) == name)
				return of(_standard, kind, i);
			list.remove_prefix(space + 1);
		}
	}
	for (std::size_t i = kStandardNames; i < size(); ++i) {
		std::string_view one;
		if (const terminal_capability found = at(i, one); one == name)
			return found;
	}
	return {};
}

// --- tparm -----------------------------------------------------------------

namespace {

// The capability's little language: a stack of numbers, two sets of
// variables, printf's conversions and `%? test %t then %e else %;`.
class capability_text {
public:
	capability_text(std::string_view text, std::span<const char* const> given, bool raw)
		: _text(text), _raw(raw) {
		for (std::size_t i = 0; i < given.size() && i < std::size(_given); ++i) {
			_given[i].text = given[i];
			const numeric_result n = parse_integer(given[i], numeric_site::module_number);
			_given[i].number =
				n.status == numeric_parse::ok ? std::clamp<int64_t>(n.value, INT32_MIN, INT32_MAX) : 0;
		}
	}

	tl::string run() {
		while (_at < _text.size()) {
			const char c = _text[_at++];
			if (c == '$' && _at < _text.size() && _text[_at] == '<') {
				if (const std::size_t close = _text.find('>', _at); close != std::string_view::npos) {
					_at = close + 1;
					continue;
				}
			}
			if (c != '%' || _raw || _at >= _text.size())
				_out.push_back(c);
			else
				directive(_text[_at++]);
		}
		return std::move(_out);
	}

private:
	struct value {
		int64_t number = 0;
		std::string_view text{};
	};

	void push(int64_t n) { push(value{n, {}}); }
	void push(value v) {
		if (_depth < std::size(_stack))
			_stack[_depth++] = v;
	}
	value pop() { return _depth == 0 ? value{} : _stack[--_depth]; }
	char next() { return _at < _text.size() ? _text[_at++] : '\0'; }

	void directive(char c) {
		switch (c) {
			case '%': _out.push_back('%'); return;
			case 'c': _out.push_back(static_cast<char>(pop().number)); return;
			case 'l': push(static_cast<int64_t>(pop().text.size())); return;
			case 'i':
				++_given[0].number;
				++_given[1].number;
				return;
			case 'p':
				if (const char which = next(); which >= '1' && which <= '9')
					push(_given[which - '1']);
				return;
			case 'P':
				if (value* const to = variable(next()); to != nullptr)
					*to = pop();
				return;
			case 'g':
				if (const value* const from = variable(next()); from != nullptr)
					push(*from);
				return;
			case '\'':
				push(static_cast<unsigned char>(next()));
				(void)next();
				return;
			case '{': {
				const std::size_t close = std::min(_text.find('}', _at), _text.size());
				push(static_cast<int64_t>(
					parse_integer(_text.substr(_at, close - _at), numeric_site::module_number).value));
				_at = std::min(close + 1, _text.size());
				return;
			}
			case '!': push(pop().number == 0); return;
			case '~': push(~pop().number); return;
			case '+': case '-': case '*': case '/': case 'm': case '&': case '|': case '^':
			case '=': case '<': case '>': case 'A': case 'O': binary(c); return;
			case 't':
				if (pop().number == 0)
					skip(true);
				return;
			case 'e': skip(false); return;
			case '?': case ';': return;
			default: --_at; conversion(); return;
		}
	}

	void binary(char c) {
		const auto y = static_cast<uint64_t>(pop().number);
		const auto x = static_cast<uint64_t>(pop().number);
		const auto a = static_cast<int32_t>(x);
		const auto b = static_cast<int32_t>(y);
		switch (c) {
			case '+': push(static_cast<int64_t>(x + y)); break;
			case '-': push(static_cast<int64_t>(x - y)); break;
			case '*': push(static_cast<int64_t>(x * y)); break;
			case '/': push(b == 0 ? 0 : int64_t{a} / b); break;
			case 'm': push(b == 0 ? 0 : int64_t{a} % b); break;
			case '&': push(static_cast<int64_t>(x & y)); break;
			case '|': push(static_cast<int64_t>(x | y)); break;
			case '^': push(static_cast<int64_t>(x ^ y)); break;
			case '=': push(x == y); break;
			case '<': push(a < b); break;
			case '>': push(a > b); break;
			case 'A': push(x != 0 && y != 0); break;
			default: push(x != 0 || y != 0); break;
		}
	}

	value* variable(char name) {
		if (name >= 'a' && name <= 'z')
			return &_variables[name - 'a'];
		return name >= 'A' && name <= 'Z' ? &_variables[26 + name - 'A'] : nullptr;
	}

	// Past the `%;` of this `%?`, or with `to_else` past its next `%e`.
	void skip(bool to_else) {
		for (int nested = 0; _at < _text.size();) {
			if (next() != '%')
				continue;
			const char c = next();
			if (c == '\'') {
				_at = std::min(_at + 2, _text.size());
			} else if (c == '?') {
				++nested;
			} else if (c == ';') {
				if (nested-- == 0)
					return;
			} else if (c == 'e' && to_else && nested == 0) {
				return;
			}
		}
	}

	// `[[:]flags][width[.precision]]` and one of d o x X s.
	void conversion() {
		char format[16] = "%";
		std::size_t n = 1;
		if (_at < _text.size() && _text[_at] == ':')
			++_at;
		int digits = 0;
		while (_at < _text.size() && n < 10 &&
		       std::string_view{"-+# .0123456789"}.find(_text[_at]) != std::string_view::npos) {
			const char c = _text[_at++];
			digits = c >= '0' && c <= '9' ? digits + 1 : 0;
			if (digits <= 3)
				format[n++] = c;
		}
		const char c = next();
		char room[2048];
		int wrote = 0;
		if (c == 's') {
			const value v = pop();
			const tl::string text{v.text};
			format[n] = 's';
			wrote = std::snprintf(room, sizeof room, format, text.c_str());
		} else if (c == 'd' || c == 'o' || c == 'x' || c == 'X') {
			format[n++] = 'l';
			format[n++] = 'l';
			format[n] = c;
			wrote = std::snprintf(room, sizeof room, format, static_cast<long long>(pop().number));
		}
		if (wrote > 0)
			_out.append(room, std::min(static_cast<std::size_t>(wrote), sizeof room - 1));
	}

	std::string_view _text;
	bool _raw;
	std::size_t _at = 0;
	tl::string _out;
	value _given[9];
	value _stack[20];
	std::size_t _depth = 0;
	value _variables[52];
};

} // namespace

tl::string terminal_string(std::string_view capability, std::span<const char* const> parameters,
                           bool raw) {
	return capability_text{capability, parameters, raw}.run();
}

} // namespace lesh::runtime
