// `[[ ... ]]`, the conditional expression (#320, ADR-0017).
//
// The parser has already resolved every operator to a cond_op and every word to
// its role, so evaluation is a switch on numbers and one expansion per operand.
// Nothing here forks, and the common tests - a string compare, `-n`/`-z`,
// `-f`/`-d`, an integer compare and `==` against a pattern - allocate nothing
// beyond the pool blocks one expander takes.

#include "runtime/executor.h"
#include "leshtl/vector.h"
#include "substrate/unwind_canary.h"

#include "runtime/arithmetic.h"
#include "runtime/builtins.h"
#include "runtime/diagnostic.h"
#include "runtime/pattern.h"
#include "runtime/zpattern.h"
#include "runtime/zsh_options.h"
#include "substrate/collate.h"
#include "substrate/numeric.h"
#include "substrate/shell_name.h"
#include "substrate/stack_room.h"

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <sys/stat.h>
#include <unistd.h>

namespace lesh::runtime {

using syntax::cond_op;
using syntax::node;
using syntax::node_index;
using syntax::node_kind;
using syntax::tree;

// --- regex_cache ---------------------------------------------------------------

regex_cache::~regex_cache() { clear(); }

void regex_cache::clear() noexcept {
	for (entry& e : _entries) {
		if (e.live)
			regfree(&e.compiled);
		e.live = false;
	}
}

namespace {

// regcomp and regexec under the user's LC_CTYPE, and only they: the shell runs in
// the C locale (substrate/collate.h says why), and `.` must still match `é`.
class locale_scope : private unwind_canary::guard {
public:
	explicit locale_scope(::locale_t locale) noexcept
		: _previous(locale != nullptr ? ::uselocale(locale) : nullptr) {}
	~locale_scope() {
		if (_previous != nullptr)
			::uselocale(_previous);
	}
	locale_scope(const locale_scope&) = delete;
	locale_scope& operator=(const locale_scope&) = delete;

private:
	::locale_t _previous;
};

} // namespace

[[gnu::always_inline]] const regex_t* regex_cache::get(std::string_view pattern, int flags, ::locale_t locale,
                                char* error, size_t error_size) {
	if (locale != _locale) [[unlikely]] {
		clear();
		_locale = locale;
	}
	++_clock;
	entry* victim = &_entries[0];
	for (entry& e : _entries) {
		if (e.live && e.flags == flags && e.pattern == pattern) {
			e.used = _clock;
			return &e.compiled;
		}
		if (victim->live && (!e.live || e.used < victim->used))
			victim = &e;
	}
	if (victim->live) {
		regfree(&victim->compiled);
		victim->live = false;
	}
	victim->pattern.assign(pattern);
	++_compiles;
	int rc = 0;
	{
		const locale_scope scope{locale};
		rc = regcomp(&victim->compiled, victim->pattern.c_str(), flags);
	}
	if (rc != 0) {
		regerror(rc, &victim->compiled, error, error_size);
		return nullptr;
	}
	victim->flags = flags;
	victim->used = _clock;
	victim->live = true;
	return &victim->compiled;
}

// --- evaluation ----------------------------------------------------------------

namespace {

constexpr int kExpansionError = 2;

// `count` of something kept for each group of a regex: on the stack for the
// patterns people write, on the heap past 64 groups.
template <typename T>
class per_group {
public:
	explicit per_group(size_t count) {
		if (count > std::size(_few)) [[unlikely]] {
			_many.resize(count);
			_at = _many.data();
		}
	}
	per_group(const per_group&) = delete;
	per_group& operator=(const per_group&) = delete;
	[[nodiscard]] T* data() noexcept { return _at; }
	T& operator[](size_t i) noexcept { return _at[i]; }

private:
	T _few[65];
	tl::vector<T> _many;
	T* _at = _few;
};

// A path for the system, NUL-terminated on the stack. False when it cannot be
// one: longer than PATH_MAX, or holding a NUL - neither names a file.
bool as_path(std::string_view text, char (&out)[PATH_MAX + 1]) noexcept {
	if (text.size() > PATH_MAX || text.find('\0') != std::string_view::npos)
		return false;
	std::memcpy(out, text.data(), text.size());
	out[text.size()] = '\0';
	return true;
}

// Characters in `text`, counting UTF-8 lead bytes: what zsh's MBEGIN and MEND
// count in.
int64_t characters(std::string_view text) noexcept {
	int64_t n = 0;
	for (const char c : text)
		n += (static_cast<unsigned char>(c) & 0xC0) != 0x80;
	return n;
}

// A plain decimal integer, optionally signed and blank-padded - nearly every
// operand of `-lt` - read without the arithmetic evaluator.
bool plain_decimal(std::string_view text, int64_t& out) noexcept {
	while (!text.empty() && (text.front() == ' ' || text.front() == '\t'))
		text.remove_prefix(1);
	while (!text.empty() && (text.back() == ' ' || text.back() == '\t'))
		text.remove_suffix(1);
	bool negative = false;
	if (!text.empty() && (text[0] == '-' || text[0] == '+')) {
		negative = text[0] == '-';
		text.remove_prefix(1);
	}
	// A leading zero is octal to the evaluator in some readings; leave it there.
	if (text.empty() || text.size() > 18 || (text.size() > 1 && text[0] == '0'))
		return false;
	// 18 digits cannot overflow, so the run is whole or the text is not plain.
	const lesh::digit_run run = lesh::scan_digits(text, 10, UINT64_MAX);
	if (run.consumed != text.size())
		return false;
	const auto value = static_cast<int64_t>(run.value);
	out = negative ? -value : value;
	return true;
}

std::string_view digits(int64_t value, char* buffer, size_t size) noexcept {
	const int n = std::snprintf(buffer, size, "%lld", static_cast<long long>(value));
	return {buffer, n > 0 ? static_cast<size_t>(n) : 0};
}

} // namespace

// An operand's one value. False when its expansion failed fatally.
bool tree_walking_executor::condition_operand(const tree& t, node_index word, expander& ex,
                                              tl::arena_array<std::string_view>& scratch,
                                              std::string_view& out) {
	scratch.truncate(0);
	// zsh's `(#q...)` makes it a pattern of files, under extendedglob.
	if (const std::string_view text = t.text_of(t[word]);
	    !text.empty() && text.back() == ')' &&
	    static_cast<syntax::word_role>(t[word].aux) != syntax::word_role::cond_pattern &&
	    _state.opts().on(zsh_opt::opt::extendedglob) &&
	    text.find("(#q") != std::string_view::npos) [[unlikely]]
		(void)ex.expand_condition_glob(text, scratch);
	else
		(void)ex.expand_word(t, word, scratch);
	if (expansion_failed(ex)) {
		if (ex.refused_pattern() &&
		    static_cast<syntax::word_role>(t[word].aux) == syntax::word_role::cond_pattern)
			_expansion_error = false;  // the condition's 2, not 1
		return false;
	}
	out = scratch.empty() ? std::string_view{} : scratch[0];
	return true;
}

// `-eq` and its kind: each operand is an arithmetic expression, as in zsh and
// bash. 0 or 1 is the answer; anything else is the status to return.
int tree_walking_executor::condition_integer(std::string_view text, int64_t& out) {
	if (plain_decimal(text, out))
		return 0;
	arith_value value;
	const int status = condition_number(text, value);
	out = value.as_integer();
	return status;
}

// An operand that is not a plain integer.
int tree_walking_executor::condition_number(std::string_view text, arith_value& out) {
	// No text is 0, as in zsh and bash: `[[ $unset -eq 1 ]]` (#486).
	if (text.find_first_not_of(" \t\n") == std::string_view::npos) {
		out = {};
		return 0;
	}
	arithmetic_result r;
	arithmetic_format format;
	evaluate_into(text, _state, _state.arithmetic_mode(), r, &format);
	if (!r.ok) {
		if (r.assignment_refused)
			return 1;
		if (_state.opts().on(zsh_opt::opt::zshdiagnostics))
			report_zsh({}, "%s", r.zsh_error != nullptr ? r.zsh_error : "bad math expression");
		else
			report("bad math expression: %s: \"%.*s\"",
			       r.error != nullptr ? r.error : "invalid expression",
			       static_cast<int>(text.size()), text.data());
		if (_state.like_zsh())
			(void)abort_to_eval();
		return 1;
	}
	out = r.formatted && format.is_float ? arith_value::real(format.real) : arith_value{r.value};
	return 0;
}

// Whether `[[ -v text ]]` can be true at all: a name, a number, a sign that is a
// parameter, or a name, `@` or `*` with a subscript. `@` alone is not set in zsh, and
// in bash no sign is.
[[gnu::cold]] static bool may_be_set(std::string_view text, bool bash) noexcept {
	if (text.empty())
		return false;
	if (text[0] >= '0' && text[0] <= '9')
		return text.find_first_not_of("0123456789") == std::string_view::npos;
	size_t end = shell_name::take(text);
	if (end == 0) {
		if (bash)
			return false;
		if (text.size() == 1)
			return std::string_view{"*?$-!#"}.find(text[0]) != std::string_view::npos;
		if (text[0] != '@' && text[0] != '*')
			return false;
		end = 1;
	}
	if (end == text.size())
		return true;
	if (text[end] != '[')
		return false;
	// zsh's subscripts are condition_subscript_set's.
	return !bash || (text.size() > end + 2 &&
	                 syntax::subscript_end(text, static_cast<uint32_t>(end), false) == text.size());
}

// The digits of bash's `[[ -v ' +1 ' ]]`, which it reads as a number.
[[gnu::cold]] static std::string_view bash_number(std::string_view text) noexcept {
	constexpr std::string_view kSpace{" \t\n\v\f\r"};
	std::string_view digits = text;
	digits.remove_prefix(std::min(digits.find_first_not_of(kSpace), digits.size()));
	if (digits.starts_with('+'))
		digits.remove_prefix(1);
	digits = digits.substr(0, digits.find_last_not_of(kSpace) + 1);
	return !digits.empty() && digits.find_first_not_of("0123456789") == std::string_view::npos ? digits
	                                                                                           : text;
}

// `-v NAME[SUBSCRIPT]` as zsh's issetvar answers it where `${NAME[...]+1}`
// would not. Of an unset NAME nothing is set and nothing is an error. A subscript
// that is empty or does not end is one, and anything after it, a second one
// included, is false. `[*]` is set, `[@]` only of a scalar, whose characters
// never are. A range is set when its end is within the Array, an index found by
// `(i)` or `(I)` when it is below the count, and a hash's search when it finds a
// key. -1 when `${NAME[...]+1}` answers as zsh does.
[[gnu::cold]] int tree_walking_executor::condition_subscript_set(std::string_view operand,
                                                                 expander& ex) {
	const size_t open = operand.find('[');
	size_t depth = 0;
	size_t close = std::string_view::npos;
	for (size_t i = open; i < operand.size(); ++i) {
		if (operand[i] == '[') {
			++depth;
		} else if (operand[i] == ']' && --depth == 0) {
			close = i;
			break;
		}
	}
	const std::string_view name = operand.substr(0, open);
	// The common ones, `a[2]` and `h[key]`.
	if (close != std::string_view::npos && close > open + 1 && close == operand.size() - 1) {
		bool number = true;
		bool word = operand[open + 1] < '0' || operand[open + 1] > '9';
		for (size_t i = open + 1; i < close; ++i) {
			const char c = operand[i];
			const bool digit = c >= '0' && c <= '9';
			number = number && digit;
			word = word && (digit || c == '_' || ((c | 0x20) >= 'a' && (c | 0x20) <= 'z'));
		}
		if (number || word) {
			std::string_view scalar;
			return _state.lookup(name, scalar) && !_state.is_array(name) ? 1 : -1;
		}
	}
	const bool positional = name == "@" || name == "*";
	const auto value_of = [&](std::initializer_list<std::string_view> parts) {
		tl::string text;
		for (const std::string_view part : parts)
			text.append(part);
		return ex.expand_value(text, value_context::assignment);
	};
	const bool hash = !positional && _state.is_hash(name);
	const bool array = !positional && !hash && _state.is_array(name);
	const bool scalar = !positional && !hash && !array;
	if (std::string_view value;
	    scalar && !_state.lookup(name, value) && value_of({"${", name, "+1}"}).empty())
		return 1;
	if (close == std::string_view::npos || close == open + 1) {
		report_zsh({}, "invalid subscript");
		(void)abort_to_eval();
		return 1;
	}
	if (close != operand.size() - 1)
		return 1;
	const std::string_view subscript = operand.substr(open + 1, close - open - 1);
	if (subscript == "*")
		return name == "@" ? 1 : 0;
	if (subscript == "@")
		return scalar ? 0 : 1;
	if (scalar) {
		// Read for its errors, as an Array's.
		if (!subscript.starts_with('('))
			(void)value_of({"${@[", subscript, "]+1}"});
		return expansion_failed(ex) ? kExpansionError : 1;
	}
	const size_t flags_end = subscript.starts_with('(') ? subscript.find(')') : 0;
	if (flags_end == std::string_view::npos) {
		report_zsh({}, "invalid subscript");
		(void)abort_to_eval();
		return 1;
	}
	const std::string_view flags = subscript.substr(flags_end != 0 ? 1 : 0, flags_end != 0 ? flags_end - 1 : 0);
	if (hash) {
		if (flags_end == 0)
			return -1;
		// zsh looks for a word of the values and answers for a key.
		if (flags.find('w') != std::string_view::npos)
			return 1;
		const std::string_view key = value_of({"${(k)", operand, "}"});
		return expansion_failed(ex) ? kExpansionError : key.empty() ? 1 : 0;
	}
	const auto count = static_cast<int64_t>(positional ? _state.positional_count()
	                                                   : _state.array_length(name));
	if (const size_t comma = subscript.find(',');
	    comma != std::string_view::npos && comma != 0 && comma + 1 != subscript.size() &&
	    subscript.find_first_of("([") == std::string_view::npos) {
		// `a[1,2,3]` is no range.
		if (subscript.find(',', comma + 1) != std::string_view::npos)
			return 1;
		(void)value_of({"$((", subscript.substr(0, comma), "))"});
		if (expansion_failed(ex))
			return kExpansionError;
		std::string_view last = value_of({"$((", subscript.substr(comma + 1), "))"});
		if (expansion_failed(ex))
			return kExpansionError;
		const bool from_end = last.starts_with('-');
		last.remove_prefix(from_end ? 1 : 0);
		int64_t end = parse_integer(last, numeric_site::arithmetic_literal).value;
		if (name == "@")
			return end > 1 && !from_end ? 0 : 1;
		if (!from_end && _state.opts().on(zsh_opt::opt::ksharrays))
			++end;
		return end != 0 && end <= count ? 0 : 1;
	}
	if (flags.find_first_of("iI") == std::string_view::npos)
		return -1;
	const std::string_view index = value_of({"${", operand, "}"});
	if (expansion_failed(ex))
		return kExpansionError;
	// As in zsh, which counts from 0 here and from 1 there: `(I)` that finds
	// nothing is set, and `(i)` that finds the last element is not.
	const numeric_result n = parse_integer(index, numeric_site::arithmetic_literal);
	return n.status == numeric_parse::ok && count != 0 && n.value < count ? 0 : 1;
}

int tree_walking_executor::variable_set(std::string_view operand, bool bash, expander& ex) {
	// What names no parameter is not set, rather than a bad substitution.
	if (!may_be_set(operand, bash))
		return 1;
	if (operand == "_")
		return 0;  // from the start, as in zsh and bash
	// zsh's issetvar where it is stricter than `${NAME+1}` (C02cond).
	if (!bash && operand.find('[') != std::string_view::npos)
		if (const int answer = condition_subscript_set(operand, ex); answer >= 0)
			return answer;
	// `${NAME+1}`, which knows Arrays, elements and the special parameters.
	tl::string text;
	text.reserve(operand.size() + 5);
	text.append("${").append(operand).append("+1}");
	const std::string_view value = ex.expand_value(text, value_context::assignment);
	if (expansion_failed(ex))
		return kExpansionError;
	return value.empty() ? 1 : 0;
}

[[gnu::cold]] bool tree_walking_executor::is_variable_set(std::string_view operand, bool& aborted) {
	expander ex = make_expander(false);
	const int answer = variable_set(operand, false, ex);
	_expansion_error = false;
	aborted = answer == kExpansionError || _exit_requested;
	return answer == 0;
}

int tree_walking_executor::condition_unary(const tree& t, const node& self, expander& ex,
                                           tl::arena_array<std::string_view>& scratch) {
	const auto op = static_cast<cond_op>(self.aux);
	if (op == cond_op::unknown || self.children_count == 0) {
		const std::string_view name = t.text_of_token(t.token_at(self.first_token));
		// bash's `-R name`: a nameref that has a target.
		if (std::string_view word, target; name == "-R" && self.children_count != 0 &&
		                                   _state.current_emulation().shell == emulation::bash) {
			if (!condition_operand(t, t.child_of(self, 0), ex, scratch, word))
				return kExpansionError;
			return _state.reference_target(word, target) && !target.empty() ? 0 : 1;
		}
		// zsh/regex's `text -regex-match pattern`, and zsh/pcre's.
		if ((name == "-regex-match" || name == "-pcre-match") && self.children_count == 2 && _state.like_zsh() &&
		    _state.module_has('C', name.substr(1))) {
			std::string_view subject;
			std::string_view pattern;
			if (!condition_operand(t, t.child_of(self, 0), ex, scratch, subject) ||
			    !condition_operand(t, t.child_of(self, 1), ex, scratch, pattern))
				return kExpansionError;
			return name == "-pcre-match" ? match_pcre_condition(_state, subject, pattern)
			                             : condition_posix_regex(subject, pattern);
		}
		const bool zsh = _state.opts().on(zsh_opt::opt::zshdiagnostics);
		// The completion system's tests, which zsh knows and refuses elsewhere.
		if (zsh && (name == "-prefix" || name == "-suffix" || name == "-after" ||
		            name == "-between")) {
			report_zsh({}, "condition can only be used in completion function");
			if (_state.like_zsh())
				(void)abort_to_eval();
			return 1;
		}
		if (zsh)
			report_zsh({}, "unknown condition: %.*s", static_cast<int>(name.size()), name.data());
		else
			report("unknown condition: %.*s", static_cast<int>(name.size()), name.data());
		if (_state.like_zsh())
			(void)abort_to_eval();
		return 2;
	}
	std::string_view operand;
	if (!condition_operand(t, t.child_of(self, 0), ex, scratch, operand))
		return kExpansionError;
	if (_cond_trace != nullptr) [[unlikely]] {
		// A lone operand is `-n` in zsh's trace, as in its parse.
		const syntax::token& written = t.token_at(self.first_token);
		const std::string_view name = t.text_of_token(written);
		_cond_trace->append(name.starts_with('-') && t[t.child_of(self, 0)].first_token != self.first_token
		                        ? name
		                        : std::string_view{"-n"});
		_cond_trace->push_back(' ');
		put_trace_word(*_cond_trace, operand, _state.current_emulation().shell);
		_cond_trace->push_back(' ');
	}
	const auto truth = [](bool b) { return b ? 0 : 1; };
	// fd 1 was the capture pipe in a forked body; in a layered `$( )` it is
	// the shell's own. A question about it is where the body forks (#331
	// phase 4), and the child asks.
	if (lazy_layer() && _state.captured_output() != nullptr &&
	    ((op == cond_op::terminal && operand == "1") ||
	     (op != cond_op::terminal && op != cond_op::nonempty && op != cond_op::empty &&
	      op != cond_op::option && op != cond_op::variable && names_standard_output(operand))) &&
	    fork_out_of_layer(shell_state::unscoped::output)) [[unlikely]]
		return 0;

	switch (op) {
		case cond_op::nonempty: return truth(!operand.empty());
		case cond_op::empty:    return truth(operand.empty());
		case cond_op::option:
			switch (query_option(_state, operand)) {
				case option_query::on:  return 0;
				case option_query::off: return 1;
				case option_query::unknown:
					if (_state.opts().on(zsh_opt::opt::posixbuiltins) && _state.like_zsh())
						return 1;
					if (_state.opts().on(zsh_opt::opt::zshdiagnostics))
						report_zsh({}, "no such option: %.*s", static_cast<int>(operand.size()),
						           operand.data());
					else
						report("no such option: %.*s", static_cast<int>(operand.size()),
						       operand.data());
					return 3;  // zsh's status for it
			}
			return 1;
		case cond_op::variable: {
			const bool bash = _state.opts().on(zsh_opt::opt::basharrays);
			if (bash) {
				operand = bash_number(operand);
				// The key `@` or `*`, not every key.
				if (operand.ends_with("[@]") || operand.ends_with("[*]"))
					if (const std::string_view name = operand.substr(0, operand.size() - 3);
					    _state.is_hash(name)) {
						std::string_view value;
						return truth(_state.lookup_key(name, operand.substr(operand.size() - 2, 1), value));
					}
			}
			return variable_set(operand, bash, ex);
		}
		case cond_op::terminal: {
			int64_t fd = 0;
			if (const int s = condition_integer(operand, fd); s != 0)
				return s;
			return truth(fd >= 0 && fd <= INT32_MAX && isatty(static_cast<int>(fd)) == 1);
		}
		default:
			break;
	}

	char path[PATH_MAX + 1];
	if (!as_path(operand, path))
		return 1;
	switch (op) {
		case cond_op::readable:   return truth(access(path, R_OK) == 0);
		case cond_op::writable:   return truth(access(path, W_OK) == 0);
		case cond_op::executable: return truth(access(path, X_OK) == 0);
		default: break;
	}
	struct stat info {};
	if (op == cond_op::symlink)
		return truth(lstat(path, &info) == 0 && S_ISLNK(info.st_mode));
	if (!stat_operand(path, info))
		return 1;
	switch (op) {
		case cond_op::exists:         return 0;
		case cond_op::regular:        return truth(S_ISREG(info.st_mode));
		case cond_op::directory:      return truth(S_ISDIR(info.st_mode));
		case cond_op::non_empty_file: return truth(info.st_size > 0);
		case cond_op::block:          return truth(S_ISBLK(info.st_mode));
		case cond_op::character:      return truth(S_ISCHR(info.st_mode));
		case cond_op::fifo:           return truth(S_ISFIFO(info.st_mode));
		case cond_op::socket:         return truth(S_ISSOCK(info.st_mode));
		case cond_op::setgid:         return truth((info.st_mode & S_ISGID) != 0);
		case cond_op::setuid:         return truth((info.st_mode & S_ISUID) != 0);
		case cond_op::sticky:         return truth((info.st_mode & S_ISVTX) != 0);
		case cond_op::owned:          return truth(info.st_uid == geteuid());
		case cond_op::group_owned:    return truth(info.st_gid == getegid());
#if defined(__APPLE__)
		case cond_op::modified:
			return truth(info.st_atimespec.tv_sec < info.st_mtimespec.tv_sec ||
			             (info.st_atimespec.tv_sec == info.st_mtimespec.tv_sec &&
			              info.st_atimespec.tv_nsec <= info.st_mtimespec.tv_nsec));
#else
		case cond_op::modified:
			return truth(info.st_atim.tv_sec < info.st_mtim.tv_sec ||
			             (info.st_atim.tv_sec == info.st_mtim.tv_sec &&
			              info.st_atim.tv_nsec <= info.st_mtim.tv_nsec));
#endif
		default: return 1;
	}
}

int tree_walking_executor::condition_files(cond_op op, std::string_view left,
                                           std::string_view right) {
	char a[PATH_MAX + 1];
	char b[PATH_MAX + 1];
	struct stat first {};
	struct stat second {};
	const bool have_first = as_path(left, a) && stat_operand(a, first);
	const bool have_second = as_path(right, b) && stat_operand(b, second);
	const auto truth = [](bool v) { return v ? 0 : 1; };
	if (op == cond_op::same_file)
		return truth(have_first && have_second && first.st_dev == second.st_dev &&
		             first.st_ino == second.st_ino);
	// zsh asks both files to exist; under newerthanmissing (#329: bash's
	// answer, and `test`'s in the same preset) an existing file is newer than
	// a missing one.
	if (!have_first || !have_second) {
		if (!_state.opts().on(zsh_opt::opt::newerthanmissing) || (!have_first && !have_second))
			return 1;
		return truth(op == cond_op::newer ? have_first : have_second);
	}
#if defined(__APPLE__)
	const timespec& x = first.st_mtimespec;
	const timespec& y = second.st_mtimespec;
#else
	const timespec& x = first.st_mtim;
	const timespec& y = second.st_mtim;
#endif
	const bool newer = x.tv_sec > y.tv_sec || (x.tv_sec == y.tv_sec && x.tv_nsec > y.tv_nsec);
	const bool older = x.tv_sec < y.tv_sec || (x.tv_sec == y.tv_sec && x.tv_nsec < y.tv_nsec);
	return truth(op == cond_op::newer ? newer : older);
}

// `=~` (#320): POSIX ERE through the system's regcomp, compiled once per shell.
// zsh's $MATCH, $MBEGIN, $MEND and, with groups, $match, $mbegin, $mend; or
// bash's BASH_REMATCH with bashrematch set (the bash preset; #329 took away
// the sh and ksh emulations' own claim, which zsh 5.9 does not make).
[[gnu::always_inline]] inline int tree_walking_executor::condition_posix_regex(std::string_view subject,
                                                 std::string_view pattern) {
	int flags = REG_EXTENDED;
	if (!_state.opts().on(zsh_opt::opt::casematch))
		flags |= REG_ICASE;
	// The shell's variables, as they are now: a script may set LANG.
	const ::locale_t locale = collate::matching(collate::sorting_name(
		[this](std::string_view name, std::string_view& value) { return _state.lookup(name, value); },
		"LC_CTYPE"));
	char error[256];
	const regex_t* re = _regex_cache.get(pattern, flags, locale, error, sizeof error);
	if (re == nullptr) {
		if (_state.like_zsh())
			report_zsh({}, "failed to compile regex: %s", error);
		else
			report("failed to compile regex: %s", error);
		return _state.opts().on(zsh_opt::opt::rematcherrorstatus) ? 2 : 1;
	}

	const size_t wanted = re->re_nsub + 1;
	per_group<regmatch_t> m{wanted};
	int rc = 0;
	{
		const locale_scope scope{locale};
#ifdef REG_STARTEND
		m[0].rm_so = 0;
		m[0].rm_eo = static_cast<regoff_t>(subject.size());
		rc = regexec(re, subject.data(), wanted, m.data(), REG_STARTEND);
#else
		_regex_subject.assign(subject);
		rc = regexec(re, _regex_subject.c_str(), wanted, m.data(), 0);
#endif
	}

	const bool bash_style = _state.opts().on(zsh_opt::opt::bashrematch);
	if (rc != 0) {
		// bash empties BASH_REMATCH on a failed match; zsh leaves $MATCH alone.
		if (bash_style)
			(void)_state.set_array("BASH_REMATCH", {});
		return 1;
	}

	const auto part = [&](size_t i) -> std::string_view {
		if (m[i].rm_so < 0)
			return {};
		return subject.substr(static_cast<size_t>(m[i].rm_so),
		                      static_cast<size_t>(m[i].rm_eo - m[i].rm_so));
	};
	per_group<std::string_view> parts{wanted};
	for (size_t i = 0; i < wanted; ++i)
		parts[i] = part(i);

	if (bash_style) {
		(void)_state.set_array("BASH_REMATCH", std::span<const std::string_view>{parts.data(), wanted});
		return 0;
	}
	// Positions from 0 under ksharrays, as its subscripts are.
	const int64_t base = _state.opts().on(zsh_opt::opt::ksharrays) ? 0 : 1;
	const int64_t begin = characters(subject.substr(0, static_cast<size_t>(m[0].rm_so))) + base;
	const int64_t end = characters(subject.substr(0, static_cast<size_t>(m[0].rm_eo))) - 1 + base;
	(void)_state.set("MATCH", parts[0]);
	(void)_state.assign_integer("MBEGIN", begin);
	(void)_state.assign_integer("MEND", end);
	if (wanted > 1) {
		const size_t groups = wanted - 1;
		struct position {
			char begin[24];
			char end[24];
		};
		per_group<position> numbers{groups};
		per_group<std::string_view> begins{groups};
		per_group<std::string_view> ends{groups};
		for (size_t g = 0; g < groups; ++g) {
			const regmatch_t& r = m[g + 1];
			const int64_t b = r.rm_so < 0 ? -1
				: characters(subject.substr(0, static_cast<size_t>(r.rm_so))) + base;
			const int64_t e = r.rm_so < 0 ? -1
				: characters(subject.substr(0, static_cast<size_t>(r.rm_eo))) - 1 + base;
			begins[g] = digits(b, numbers[g].begin, sizeof numbers[g].begin);
			ends[g] = digits(e, numbers[g].end, sizeof numbers[g].end);
		}
		(void)_state.set_array("match", std::span<const std::string_view>{parts.data() + 1, groups});
		(void)_state.set_array("mbegin", std::span<const std::string_view>{begins.data(), groups});
		(void)_state.set_array("mend", std::span<const std::string_view>{ends.data(), groups});
	}
	return 0;
}

int tree_walking_executor::condition_regex(std::string_view subject, std::string_view pattern) {
	static constexpr auto perl = static_cast<size_t>(zsh_opt::row("rematchpcre"));
	if (_state.recorded_option_flipped(perl) && _state.like_zsh()) [[unlikely]] {
		_state.note_module_used('C', "pcre-match");
		return match_pcre_condition(_state, subject, pattern);
	}
	return condition_posix_regex(subject, pattern);
}

// `==`'s pattern, with zsh's numeric ranges outside shglob (#347) and the
// extended patterns under extendedglob. The range scan runs only when the
// pattern has a `<` at all, so a pattern without one costs one memchr; with
// neither option asking for more, the dialect is zero and this is the plain
// matcher. (#b) and (#m) publish what a successful match recorded.
//
// 0 matched, 1 not, 2 a bad pattern - reported, as zsh's "bad pattern: ...".
[[gnu::always_inline]] inline int tree_walking_executor::condition_match(expander& ex, std::string_view pattern, std::string_view text) {
	uint8_t dialect = zsh_opt::pattern_dialect(_state.opts().flags);
	if (!_state.opts().on(zsh_opt::opt::shglob)) {
		if (pattern.find('<') != std::string_view::npos)
			dialect |= pattern_numeric;
	} else if (_state.opts().on(zsh_opt::opt::basharrays) &&
	           pattern.find('(') != std::string_view::npos) {
		// bash reads this one pattern with extglob, whatever the option says.
		dialect |= pattern_ksh | pattern_bash;
	}
	if (dialect != 0) [[unlikely]]
		return condition_match_dialect(ex, pattern, text, dialect);
	return pattern_match(pattern, text) ? 0 : 1;
}

int tree_walking_executor::condition_match_dialect(expander& ex, std::string_view pattern, std::string_view text,
                                                   uint8_t dialect) {
	if (needs_extended(pattern, dialect)) {
		const extended_pattern* x = extended_cached(pattern, dialect);
		if (x == nullptr) {
			if (!_state.opts().on(zsh_opt::opt::zshdiagnostics)) {
				report("bad pattern: %.*s", static_cast<int>(pattern.size()), pattern.data());
				return 2;
			}
			ex.refuse_pattern(pattern);
			(void)expansion_failed(ex);
			_expansion_error = false;  // the status is the condition's 2, not 1
			return 2;
		}
		pattern_captures caps;
		const bool matched = x->match(text, 0, text.size(), false, &caps);
		if (matched && caps.wanted())
			publish_captures(_state, text, caps, _state.opts().on(zsh_opt::opt::ksharrays) ? 0 : 1);
		return matched ? 0 : 1;
	}
	return pattern_match(pattern, text) ? 0 : 1;
}

int tree_walking_executor::condition_binary(const tree& t, const node& self, expander& ex,
                                            tl::arena_array<std::string_view>& scratch) {
	const auto op = static_cast<cond_op>(self.aux);
	std::string_view left;
	std::string_view right;
	if (!condition_operand(t, t.child_of(self, 0), ex, scratch, left))
		return kExpansionError;
	if (!condition_operand(t, t.child_of(self, 1), ex, scratch, right))
		return kExpansionError;
	if (_cond_trace != nullptr) [[unlikely]]
		trace_condition_binary(t, self, left, right);
	const auto truth = [](bool b) { return b ? 0 : 1; };
	switch (op) {
		case cond_op::str_eq: return condition_match(ex, right, left);
		case cond_op::str_ne: {
			const int matched = condition_match(ex, right, left);
			return matched == 2 ? 2 : 1 - matched;
		}
		case cond_op::str_lt: return truth(left < right);
		case cond_op::str_gt: return truth(left > right);
		case cond_op::regex:  return condition_regex(left, right);
		case cond_op::newer:
		case cond_op::older:
		case cond_op::same_file:
			return condition_files(op, left, right);
		default: break;
	}
	const auto compare = [&](auto a, auto b) {
		switch (op) {
			case cond_op::int_eq: return truth(a == b);
			case cond_op::int_ne: return truth(a != b);
			case cond_op::int_lt: return truth(a < b);
			case cond_op::int_le: return truth(a <= b);
			case cond_op::int_gt: return truth(a > b);
			case cond_op::int_ge: return truth(a >= b);
			default: return 2;
		}
	};
	int64_t a = 0;
	int64_t b = 0;
	const bool plain_left = plain_decimal(left, a);
	const bool plain_right = plain_decimal(right, b);
	if (plain_left && plain_right) [[likely]]
		return compare(a, b);
	arith_value x{a};
	arith_value y{b};
	if (!plain_left)
		if (const int s = condition_number(left, x); s != 0)
			return s;
	if (!plain_right)
		if (const int s = condition_number(right, y); s != 0)
			return s;
	// zsh compares two floats, and a float with an integer, as floats.
	if (x.is_float || y.is_float) [[unlikely]]
		return compare(x.as_double(), y.as_double());
	return compare(x.i, y.i);
}

// 0 true, 1 false, anything else an error status that stops the evaluation.
// `&&` and `||` are flat runs of operands (see parse_cond_and), so the only
// recursion is through `!` and `( )`, which the parser bounds.
int tree_walking_executor::condition(const tree& t, node_index n, expander& ex,
                                     tl::arena_array<std::string_view>& scratch) {
	if (stack_room::low()) [[unlikely]]
		return out_of_stack(), 2;
	const node& self = t[n];
	switch (self.kind) {
		case node_kind::cond_unary:  return condition_unary(t, self, ex, scratch);
		case node_kind::cond_binary: return condition_binary(t, self, ex, scratch);
		case node_kind::cond_not: {
			if (_cond_trace != nullptr) [[unlikely]]
				_cond_trace->append("! ");
			const int s = condition(t, t.child_of(self, 0), ex, scratch);
			return s > 1 || _exit_requested ? s : 1 - s;
		}
		case node_kind::cond_and:
		case node_kind::cond_or: {
			// `&&` stops at the first operand that is not true, `||` at the first
			// that is not false.
			const int keep_going = self.kind == node_kind::cond_and ? 0 : 1;
			int s = keep_going;
			// An option zsh does not know, 3, is not the end of an `||`.
			for (uint32_t i = 0; i < self.children_count &&
			                     (s == keep_going || (s == 3 && keep_going == 1)); ++i) {
				if (i != 0 && _exit_requested) [[unlikely]]
					break;  // zsh's error abort
				if (i != 0 && _cond_trace != nullptr) [[unlikely]]
					_cond_trace->append(keep_going == 0 ? "&& " : "|| ");
				s = condition(t, t.child_of(self, i), ex, scratch);
			}
			return s;
		}
		default:
			return 2;
	}
}

int tree_walking_executor::run_conditional(const tree& t, node_index n) {
	const node& self = t[n];
	if (self.children_count == 0)
		return 2;
	expander ex = make_expander(false);
	tl::arena_array<std::string_view> scratch{_pool, 2};
	if (!_state.opts().trace) [[likely]]
		return condition(t, t.child_of(self, 0), ex, scratch);
	// `set -x`: what was evaluated, as zsh writes it - `[[ -n a ]]` for
	// `[[ -n a || -z b ]]`, the parentheses gone (#395).
	tl::string traced{"[[ "};
	tl::string* const outer = _cond_trace;
	_cond_trace = &traced;
	const int status = condition(t, t.child_of(self, 0), ex, scratch);
	_cond_trace = outer;
	tl::string line;
	trace_prefix(line);
	line.append(traced.view());
	line.append("]]\n");
	write_trace(line.view());
	return status;
}

// The pattern holds a quoted pattern character escaped already; a literal the
// shell would read otherwise - a space, a quote, `$` - is escaped as zsh shows
// it: `f\ x*` for `'f x'*`.
void append_traced_pattern(tl::string& to, std::string_view pattern, bool zsh) {
	if (zsh) {
		// A character that stands for itself: escaped where it would mean
		// something in a pattern.
		for (size_t i = 0; i < pattern.size(); ++i) {
			const bool literal = pattern[i] == '\\' && i + 1 < pattern.size();
			i += literal ? 1 : 0;
			const char c = pattern[i];
			if (c == '\t' || c == '\n' || c == '\r') {
				to.append(c == '\t' ? "$'\\t'" : c == '\n' ? "$'\\n'" : "$'\\r'");
				continue;
			}
			if (c == '$' || c == ' ' || (c == '=' && i == (literal ? 1u : 0u)) ||
			    (literal && c != '\0' && std::strchr("\\<>(|)^#~[]*?", c) != nullptr))
				to.push_back('\\');
			to.push_back(c);
		}
		return;
	}
	for (size_t i = 0; i < pattern.size(); ++i) {
		const char c = pattern[i];
		if (c == '\\' && i + 1 < pattern.size()) {
			to.push_back(c);
			to.push_back(pattern[++i]);
			continue;
		}
		if (std::strchr(" \t\n'\"$;&{}=`", c) != nullptr)
			to.push_back('\\');
		to.push_back(c);
	}
}

// One binary test of a traced `[[ ]]`: the left operand quoted, the operator as
// written, and a pattern as the matcher reads it.
void tree_walking_executor::trace_condition_binary(const tree& t, const node& self,
                                                   std::string_view left, std::string_view right) {
	const auto op = static_cast<cond_op>(self.aux);
	put_trace_word(*_cond_trace, left, _state.current_emulation().shell);
	_cond_trace->push_back(' ');
	if (op == cond_op::regex && _state.like_zsh()) {
		// zsh runs `=~` as its regex module's test, the pattern as written.
		_cond_trace->append("-regex-match ");
		_cond_trace->append(t.text_of_token(t.token_at(t[t.child_of(self, 1)].first_token)));
		_cond_trace->push_back(' ');
		return;
	}
	_cond_trace->append(t.text_of_token(t.token_at(t[t.child_of(self, 0)].last_token + 1)));
	_cond_trace->push_back(' ');
	if (op == cond_op::str_eq || op == cond_op::str_ne) {
		append_traced_pattern(*_cond_trace, right, _state.like_zsh());
	} else
		put_trace_word(*_cond_trace, right, _state.current_emulation().shell);
	_cond_trace->push_back(' ');
}

} // namespace lesh::runtime
