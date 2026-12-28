// zsh's modifiers on a parameter (`${x:h}`, `$x:t`, `${a:gs/l/r/}`), #372:
// reading a chain and applying it to a list of words. Members of the
// expander, kept out of expander.cpp because none of it is on the path a
// plain `$x` takes. The chain is applied in expand_with_flags, at the step
// zsh's operators take - the one evaluation of a word list, which is also
// what nests (`${${x:h}:t}`, `${(@)${a}:t}`); the unbraced `$x:h` here is
// rewritten as the braced form.
//
// WHAT A MODIFIER CHAIN IS, as zsh 5.9's modify() reads it: a `:`, then
// prefixes - `f` (repeat until nothing changes), `F:N:` (N times), `w` (each
// blank-separated word), `W:sep:` (each word between `sep`s), `g` (every
// match, for `s` and `&`) - then one letter, and for `h`/`t` in braces a count.
// Inside braces a letter zsh does not know is an error; after an unbraced name
// the chain simply ends there and the rest is text, so `$x:port` is `$x` then
// `:port`.

#include "runtime/expander.h"

#include "runtime/diagnostic.h"
#include "runtime/modifiers.h"
#include "runtime/signals.h"

#include "substrate/grapheme.h"
#include "substrate/numeric.h"
#include "substrate/shell_name.h"

#include "syntax/lexer.h"

#include "leshtl/string.h"

#include <climits>
#include <cstring>
#include <new>
#include <unistd.h>

namespace lesh::runtime {

using syntax::lex_mode;
using syntax::lexer;
using syntax::token;
using syntax::token_error;
using syntax::token_kind;

namespace {

// The delimiter that closes `F` and `W`'s argument: a bracket's partner, or
// the opening byte itself.
constexpr char closing_delimiter(char open) noexcept {
	switch (open) {
		case '(': return ')';
		case '[': return ']';
		case '{': return '}';
		case '<': return '>';
		default: return open;
	}
}

// One past the operand of `s` that starts at `at` and ends at `delimiter`, or
// npos when nothing ends it. A backslash takes the byte after it, so `\/` is
// part of the operand, and a nested `${...}` or `$(...)` is skipped whole.
size_t operand_end(std::string_view text, size_t at, std::string_view delimiter) noexcept {
	size_t depth = 0;
	for (size_t i = at; i < text.size(); ++i) {
		const char c = text[i];
		if (c == '\\') {
			++i;
		} else if (c == '$' && i + 1 < text.size() && (text[i + 1] == '{' || text[i + 1] == '(')) {
			++depth;
			++i;
		} else if (depth > 0 && (c == '{' || c == '(')) {
			++depth;
		} else if (depth > 0 && (c == '}' || c == ')')) {
			--depth;
		} else if (depth == 0 && c == delimiter[0] && text.substr(i, delimiter.size()) == delimiter) {
			return i;
		}
	}
	return std::string_view::npos;
}

constexpr bool is_blank(char c) noexcept { return c == ' ' || c == '\t' || c == '\n'; }

constexpr bool is_ascii_alnum(char c) noexcept {
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}

// A modifier's error, worded as zsh words it - `unrecognized modifier `x'`
// when `bad` names the byte - with zsh's prefix under zshdiagnostics.
void complain(zsh_opt::option_flags options, const char* message, char bad) noexcept {
	const bool zsh = options.on(zsh_opt::opt::zshdiagnostics);
	if (bad != '\0') {
		if (zsh)
			report_zsh({}, "%s `%c'", message, bad);
		else
			report("%s `%c'", message, bad);
	} else if (zsh) {
		report_zsh({}, "%s", message);
	} else {
		report("%s", message);
	}
}

} // namespace

size_t expander::read_modifier(std::string_view text, size_t at, bool braced, modifier_step& step,
                               char& bad) const noexcept {
	step = modifier_step{};
	bad = 0;
	// The prefixes. One that nothing follows is what zsh names: `${x:w}`.
	char prefix = 0;
	for (;;) {
		if (at >= text.size() || text[at] == ':') {
			bad = prefix;
			return 0;
		}
		const char c = text[at];
		prefix = c;
		if (c == 'f') {
			step.fixed_point = true;
			++at;
		} else if (c == 'g') {
			step.global = true;
			++at;
		} else if (c == 'w') {
			step.words = true;
			++at;
		} else if (c == 'F' || c == 'W') {
			if (at + 1 >= text.size())
				return 0;
			const char close = closing_delimiter(text[at + 1]);
			const size_t end = text.find(close, at + 2);
			if (end == std::string_view::npos)
				return 0;
			const std::string_view arg = text.substr(at + 2, end - at - 2);
			if (c == 'F') {
				step.repeat = arg;
				step.has_repeat = true;
			} else {
				step.separator = arg;
				step.has_separator = true;
				step.words = true;
			}
			at = end + 1;
		} else {
			break;
		}
	}
	const char letter = text[at];
	switch (letter) {
		case 'h': case 't': {
			step.letter = letter;
			++at;
			if (braced) {
				size_t digits = at;
				while (digits < text.size() && text[digits] >= '0' && text[digits] <= '9')
					++digits;
				if (digits > at) {
					const numeric_result n =
						parse_integer(text.substr(at, digits - at), numeric_site::modifier_count);
					step.count = n.value;
					at = digits;
				}
			}
			return at;
		}
		case 'r': case 'e': case 'l': case 'u': case 'q': case 'Q':
		case 'a': case 'A': case 'c': case 'P': case '&':
			step.letter = letter;
			return at + 1;
		case 's': {
			if (at + 1 >= text.size())
				return 0;
			// The delimiter is one character, several bytes for `:s£a£b£`.
			const std::string_view delimiter =
				text.substr(at + 1, grapheme::character_length(text, at + 1));
			const size_t d = delimiter.size();
			const size_t left_end = operand_end(text, at + 1 + d, delimiter);
			if (left_end == std::string_view::npos)
				return 0;
			size_t right_end = operand_end(text, left_end + d, delimiter);
			step.letter = 's';
			step.left = text.substr(at + 1 + d, left_end - at - 1 - d);
			if (right_end == std::string_view::npos) {
				step.right = text.substr(left_end + d);
				return text.size();
			}
			step.right = text.substr(left_end + d, right_end - left_end - d);
			return right_end + d;
		}
		default:
			bad = letter;
			return 0;
	}
}

// `left` comes back a literal string; `right` a template for
// modifier::substitute, where `\c` is a literal `c` and a bare `&` the match.
// Each piece of the operand as written: an escape there is the shell's
// quoting, an expansion is data, and `\` + the delimiter is the delimiter.
std::string_view expander::substitution_operand(std::string_view raw, char delimiter,
                                                bool right) noexcept {
	if (raw.find_first_of("\\$'\"`") == std::string_view::npos)
		return raw;
	tl::arena_array<char> built{_pool, 32};
	const auto literal = [&built, right](char c) {
		if (right && (c == '\\' || c == '&'))
			built.push('\\');
		built.push(c);
	};
	lexer lx = word_lexer(raw);
	for (;;) {
		const token seg = lx.next(lex_mode::word_interior);
		if (seg.kind == token_kind::end)
			break;
		const std::string_view piece = raw.substr(seg.offset, seg.length);
		if (seg.kind == token_kind::seg_literal) {
			for (size_t i = 0; i < piece.size(); ++i) {
				if (piece[i] == '\\' && i + 1 < piece.size()) {
					const char next = piece[++i];
					if (right && next != delimiter) {
						built.push('\\');
						built.push(next);
					} else {
						literal(next);
					}
				} else {
					built.push(piece[i]);
				}
			}
			continue;
		}
		const std::string_view value =
			expand_to_value(piece, expand_context{.split = false,
			                                      .fields = false,
			                                      .double_quoted = false,
			                                      .mode = lex_mode::word_interior});
		for (const char c : value)
			literal(c);
	}
	return own_field({built.data(), built.size()});
}

expansion_status expander::apply_modifiers(std::string_view chain,
                                           tl::arena_array<std::string_view>& values) noexcept {
	size_t at = 0;
	for (;;) {
		modifier_step step;
		char bad = 0;
		const size_t next = read_modifier(chain, at, true, step, bad);
		if (next == 0) {
			complain(_options, "unrecognized modifier",
			         is_ascii_alnum(bad) || bad == '$' || bad == '&' ? bad : '\0');
			_fatal_error = true;
			_zsh_error = true;
			return expansion_status::expansion_error;
		}
		const expansion_status s = modify_values(step, values);
		if (s != expansion_status::ok)
			return s;
		if (next >= chain.size())
			return expansion_status::ok;
		if (chain[next] != ':') {
			complain(_options, "unrecognized modifier", '\0');
			_fatal_error = true;
			_zsh_error = true;
			return expansion_status::expansion_error;
		}
		at = next + 1;
	}
}

expansion_status expander::modify_values(const modifier_step& step,
                                         tl::arena_array<std::string_view>& values) noexcept {
	// The operands of `s`, and `&`'s, once for every value.
	std::string_view left;
	std::string_view right;
	static constexpr auto patterns = static_cast<size_t>(zsh_opt::row("histsubstpattern"));
	const bool as_pattern = step.letter == 's' && _params.option_flipped(patterns);
	if (step.letter == 's') {
		const char delimiter = step.left.data()[-1];
		left = as_pattern ? step.left : substitution_operand(step.left, delimiter, false);
		right = as_pattern ? step.right : substitution_operand(step.right, delimiter, true);
		if (left.empty()) {
			if (_subst == nullptr) {
				complain(_options, "no previous substitution", '\0');
				_fatal_error = true;
				_zsh_error = true;
				return expansion_status::expansion_error;
			}
			left = _subst->left;
		}
		if (_subst == nullptr)
			_subst = new (_blocks.take(sizeof(substitution_memory), alignof(substitution_memory)))
				substitution_memory{};
		_subst->left = left;
		_subst->right = right;
	} else if (step.letter == '&') {
		// With nothing to repeat zsh leaves the value as it was.
		if (_subst == nullptr)
			return expansion_status::ok;
		left = _subst->left;
		right = _subst->right;
	}
	int64_t rounds = 1;
	if (step.has_repeat) {
		const expansion_status s = evaluate_arithmetic(step.repeat, rounds, true);
		if (s != expansion_status::ok)
			return s;
	}
	if (step.fixed_point || step.has_repeat)
		return modify_repeatedly(step, step.fixed_point ? -1 : rounds, left, right, values);
	for (auto& value : values)
		value = modify_word(step, value, left, right);
	if (tl::memory_limit::passed()) [[unlikely]] {
		too_large("expansion");
		return expansion_status::expansion_error;
	}
	return expansion_status::ok;
}

// `:f` and `:F:n:`. -1 rounds is until nothing changes, which `:fs/a/aa/` never
// comes to: a Ctrl-C ends it, and so does the memory limit (#505). zsh has only
// the second, the kernel's.
[[gnu::noinline]] expansion_status expander::modify_repeatedly(
	const modifier_step& step, int64_t rounds, std::string_view left, std::string_view right,
	tl::arena_array<std::string_view>& values) noexcept {
	const bool replaces =
		(step.letter == 's' || step.letter == '&') && !step.words &&
		!_params.option_flipped(static_cast<size_t>(zsh_opt::row("histsubstpattern")));
	// Two buffers in turn: `:fs/aa/a/` has as many rounds as the value has bytes,
	// and a field for each round would be the square of that.
	tl::arena_array<char> buffers[2] = {tl::arena_array<char>{_pool, 0}, tl::arena_array<char>{_pool, 0}};
	constexpr size_t kAsk = size_t{1} << 20;
	size_t taken = 0;  // by the other letters
	for (auto& value : values) {
		int into = 0;
		bool in_buffer = false;
		for (int64_t i = 0; i != rounds; ++i) {
			if (g_pending[SIGINT] != 0) [[unlikely]] {
				fail("expansion: interrupted");
				return expansion_status::expansion_error;
			}
			std::string_view next = value;
			if (replaces) {
				buffers[into].truncate(0);
				if (modifier::substitute(value, left, right, step.global, buffers[into])) {
					next = {buffers[into].data(), buffers[into].size()};
					into ^= 1;
					in_buffer = true;
				}
			} else {
				next = modify_word(step, value, left, right);
				// Short blocks never ask about the limit themselves. This is more
				// than a round takes; only how often it is asked hangs on it.
				taken += 512 + 32 * next.size();
				if (taken >= kAsk) {
					taken = 0;
					if (!tl::memory_limit::has_room(kAsk))
						tl::memory_limit::pass();
				}
			}
			if (tl::memory_limit::passed()) [[unlikely]] {
				too_large("expansion");
				return expansion_status::expansion_error;
			}
			const bool same = next == value;
			value = next;
			if (same)
				break;
		}
		if (in_buffer)
			value = own_field(value);
	}
	return expansion_status::ok;
}

// `w` and `W:sep:` apply the letter to each word and join them again.
std::string_view expander::modify_word(const modifier_step& step, std::string_view value,
                                       std::string_view left, std::string_view right) noexcept {
	if (!step.words)
		return modify_one(step, value, left, right);
	tl::arena_array<char> built{_pool, value.size() + 16};
	const auto put = [&built](std::string_view bytes) {
		if (!bytes.empty())
			copy_bytes(built.extend(bytes.size()), bytes.data(), bytes.size());
	};
	if (step.has_separator && !step.separator.empty()) {
		size_t at = 0;
		for (;;) {
			const size_t end = value.find(step.separator, at);
			put(modify_one(step, value.substr(at, end == std::string_view::npos ? end : end - at),
			               left, right));
			if (end == std::string_view::npos)
				break;
			put(step.separator);
			at = end + step.separator.size();
		}
	} else {
		bool first = true;
		size_t at = 0;
		while (at < value.size()) {
			while (at < value.size() && is_blank(value[at]))
				++at;
			if (at >= value.size())
				break;
			size_t end = at;
			while (end < value.size() && !is_blank(value[end]))
				++end;
			if (!first)
				built.push(' ');
			first = false;
			put(modify_one(step, value.substr(at, end - at), left, right));
			at = end;
		}
	}
	return own_field({built.data(), built.size()});
}

std::string_view expander::modify_one(const modifier_step& step, std::string_view value,
                                      std::string_view left, std::string_view right) noexcept {
	switch (step.letter) {
		case 'h': return modifier::head(value, step.count);
		case 't': return modifier::tail(value, step.count);
		case 'r': return modifier::root(value);
		case 'e': return modifier::extension(value);
		default: break;
	}
	tl::arena_array<char> built{_pool, value.size() + 16};
	switch (step.letter) {
		case 'l':
		case 'u':
			modifier::change_case(value, step.letter == 'u', built);
			break;
		case 'q':
			modifier::quote(value, built);
			break;
		case 'Q':
			modifier::unquote(value, built);
			break;
		case 's':
		case '&':
			if (_params.option_flipped(static_cast<size_t>(zsh_opt::row("histsubstpattern"))))
				return replace_pattern(value, left, right, step.global);
			if (!modifier::substitute(value, left, right, step.global, built))
				return value;
			break;
		case 'c': {
			// A command name's pathname, found as `whence -p` finds it; not a
			// name with a directory part, and a name nothing runs is itself.
			tl::string path;
			if (_runner == nullptr || value.empty() ||
			    value.find('/') != std::string_view::npos || !_runner->command_path(value, path))
				return value;
			return own_field(path.view());
		}
		case 'a':
		case 'A':
		case 'P': {
			if (value.empty())
				return value;  // zsh's: nothing names no file
			std::string_view pwd;
			char cwd[PATH_MAX];
			parameter_value v;
			if (_params.lookup_value("PWD", v) && !v.is_array && v.scalar.starts_with('/'))
				pwd = v.scalar;
			else if (::getcwd(cwd, sizeof cwd) != nullptr)
				pwd = {cwd, std::strlen(cwd)};
			if (step.letter == 'P') {
				// Physical: `..` is the file system's, so the path is only
				// made absolute before the links are resolved.
				tl::arena_array<char> whole{_pool, pwd.size() + value.size() + 2};
				if (!value.starts_with('/')) {
					copy_bytes(whole.extend(pwd.size()), pwd.data(), pwd.size());
					whole.push('/');
				}
				if (!value.empty())
					copy_bytes(whole.extend(value.size()), value.data(), value.size());
				modifier::resolve_links({whole.data(), whole.size()}, built);
				break;
			}
			modifier::absolute(value, pwd, built);
			if (step.letter == 'A') {
				tl::arena_array<char> resolved{_pool, built.size() + 16};
				modifier::resolve_links({built.data(), built.size()}, resolved);
				return own_field({resolved.data(), resolved.size()});
			}
			break;
		}
		default:
			return value;
	}
	return own_field({built.data(), built.size()});
}

// Where the `:t:r...` at `text[at]` ends; `at` when nothing there is one.
size_t expander::modifiers_end(std::string_view text, size_t at) const noexcept {
	while (at < text.size() && text[at] == ':') {
		modifier_step step;
		char bad = 0;
		const size_t next = read_modifier(text, at + 1, false, step, bad);
		if (next == 0)
			break;
		at = next;
	}
	return at;
}

[[gnu::noinline]] size_t expander::expand_unbraced_modified(
	std::string_view text, size_t end, std::string_view name, expand_context ctx,
	tl::arena_array<std::string_view>& out, expansion_status& status) noexcept {
	if (_options.on(zsh_opt::opt::ksharrays) || !zsh_expansion())
		return 0;
	size_t at = end;
	if (text[at] == '[') {
		if (!shell_name::is(name))
			return 0;
		const uint32_t close =
			syntax::subscript_end(text, static_cast<uint32_t>(at), ctx.double_quoted);
		if (close <= at)
			return 0;
		at = close;
	}
	if (at >= text.size() || text[at] != ':')
		return 0;
	const size_t chain_end = modifiers_end(text, at);
	if (chain_end == at)
		return 0;
	// As if written in braces, which is how zsh reads it: `$a[1]:h` is
	// `${a[1]:h}`.
	const std::string_view tail = text.substr(end, chain_end - end);
	const size_t n = 3 + name.size() + tail.size();
	char* const block = _blocks.take(n, 1);
	block[0] = '$';
	block[1] = '{';
	copy_bytes(block + 2, name.data(), name.size());
	copy_bytes(block + 2 + name.size(), tail.data(), tail.size());
	block[n - 1] = '}';
	const expansion_status s = expand_text({block, n}, ctx, out);
	if (s != expansion_status::ok)
		status = s;
	return chain_end;
}

// `@[2]` is `argv[2]`, and `1[2]`, whose value is a scalar, `${1}[2]`.
std::string_view expander::subscripted_special(std::string_view body, bool& fields) noexcept {
	fields = false;
	// Not in sh and bash, where it is a bad substitution.
	if (_options.on(zsh_opt::opt::ksharrays) && !_options.on(zsh_opt::opt::zshdiagnostics))
		return body;
	size_t n = 0;
	while (n < body.size() && body[n] >= '0' && body[n] <= '9')
		++n;
	const bool list = n == 0 && !body.empty() && (body[0] == '@' || body[0] == '*');
	n += list ? 1 : 0;
	if (n == 0 || n >= body.size() || body[n] != '[')
		return body;
	fields = body[0] == '@';
	const std::string_view head = list ? "argv" : "${";
	const std::string_view name = list ? std::string_view{} : body.substr(0, n);
	const std::string_view close = list ? std::string_view{} : "}";
	const std::string_view rest = body.substr(n);
	tl::string made{head};
	made.append(name);
	made.append(close);
	made.append(rest);
	char* const kept = _blocks.take(made.size(), 1);
	copy_bytes(kept, made.data(), made.size());
	return {kept, made.size()};
}

bool expander::expand_special_subscript(std::string_view body, expand_context ctx,
                                        tl::arena_array<std::string_view>& out,
                                        expansion_status& status) noexcept {
	const bool length = body.size() > 1 && body[0] == '#';
	const std::string_view asked = body.substr(length ? 1 : 0);
	bool fields = false;
	const std::string_view made = subscripted_special(asked, fields);
	if (made.data() == asked.data())
		return false;
	tl::string text{length ? "${#" : fields && ctx.double_quoted ? "${(@)" : "${"};
	text.append(made);
	text.push_back('}');
	char* const kept = _blocks.take(text.size(), 1);
	copy_bytes(kept, text.data(), text.size());
	const expansion_status s = expand_text({kept, text.size()}, ctx, out);
	if (s != expansion_status::ok)
		status = s;
	return true;
}

size_t expander::expand_unbraced_special(std::string_view text, size_t end,
                                         std::string_view name, expand_context ctx,
                                         tl::arena_array<std::string_view>& out,
                                         expansion_status& status) noexcept {
	if (_options.on(zsh_opt::opt::ksharrays))
		return 0;  // only braces bind a subscript there
	if (text[end] == ':')
		return expand_unbraced_modified(text, end, name, ctx, out, status);
	const uint32_t close =
		syntax::subscript_end(text, static_cast<uint32_t>(end), ctx.double_quoted);
	if (close <= end)
		return 0;
	tl::string body{name};
	body.append(text.substr(end, close - end));
	char* const kept = _blocks.take(body.size(), 1);
	copy_bytes(kept, body.data(), body.size());
	return expand_special_subscript({kept, body.size()}, ctx, out, status) ? close : 0;
}

expansion_status expander::expand_arguments_as(std::string_view head, std::string_view rest,
                                               expand_context ctx,
                                               tl::arena_array<std::string_view>& out,
                                               std::string_view tail) noexcept {
	const size_t n = head.size() + rest.size() + tail.size();
	char* const text = _blocks.take(n, 1);
	copy_bytes(text, head.data(), head.size());
	copy_bytes(text + head.size(), rest.data(), rest.size());
	copy_bytes(text + head.size() + rest.size(), tail.data(), tail.size());
	return expand_text({text, n}, ctx, out);
}

} // namespace lesh::runtime
