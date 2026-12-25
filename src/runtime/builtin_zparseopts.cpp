// zsh/zutil's `zparseopts` and `zformat` (#347).

#include "runtime/builtins.h"
#include "runtime/diagnostic.h"
#include "runtime/shell_state.h"
#include "substrate/numeric.h"
#include "substrate/stack_room.h"
#include "substrate/measure.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string_view>

namespace lesh::runtime {

namespace {

constexpr std::string_view kParser{"zparseopts"};
constexpr size_t kNone = SIZE_MAX;

// One option as a spec describes it: `name[+][:|::|:-][=array]`.
struct option_spec {
	tl::small_string name;    // without the leading `-`, escapes removed
	bool repeats = false;     // `+`: every use is kept
	bool takes = false;       // `:`
	bool optional = false;    // `::`
	bool joined = false;      // `::` and `:-`: the argument in the option's own element
	bool mapped = false;      // -M and `=other`
	size_t array = kNone;
};

struct target_array {
	std::string_view name;
	bool used = false;
};

// One use of an option, in the order each was first seen.
struct option_use {
	size_t spec;   // the one it is stored under
	size_t written;  // the one the user wrote, for its name
	const char* argument;
};

class option_parser {
public:
	explicit option_parser(shell_state& state) noexcept : _state(state) {}

	builtin_result run(char** at) {
		if (const int status = own_options(at); status != 0)
			return {status};
		if (*at == nullptr)
			return refuse("missing option descriptions");
		if (read_specs(at) != 0)
			return {1};

		const std::size_t count = _state.positional_count();
		_words.reserve(count);
		for (std::size_t i = 1; i <= count; ++i) {
			std::string_view word;
			(void)_state.positional_at(i, word);
			_words.emplace_back(word);
		}
		if (const int status = parse(); status != 0)
			return {status};
		return store();
	}

private:
	template <class... Args>
	static builtin_result refuse(const char* fmt, Args... args) {
		if constexpr (sizeof...(args) == 0)
			report_zsh(kParser, "%s", fmt);
		else
			report_zsh(kParser, fmt, args...);
		return {1};
	}

	// zparseopts' own letters stand alone: `-DE` is a spec.
	int own_options(char**& at) {
		if (*at == nullptr)
			return refuse("not enough arguments").status;
		if (std::strcmp(*at, "--") == 0)
			++at;
		for (; *at != nullptr && (*at)[0] == '-'; ++at) {
			const char* const word = *at;
			if (word[1] == '\0' || std::strcmp(word, "--") == 0) {
				++at;
				break;
			}
			if (word[1] == 'a' || word[1] == 'A') {
				std::string_view& name = word[1] == 'a' ? _default : _hash;
				if (name.data() != nullptr)
					return refuse(word[1] == 'a' ? "default array given more than once"
					                             : "associative array given more than once")
						.status;
				if (word[2] != '\0')
					name = word + 2;
				else if (at[1] != nullptr)
					name = *++at;
				else
					return refuse("missing array name").status;
				continue;
			}
			if (word[2] != '\0')
				break;
			bool* const flag = word[1] == 'D'   ? &_remove
			                   : word[1] == 'E' ? &_extract
			                   : word[1] == 'F' ? &_fail
			                   : word[1] == 'K' ? &_keep
			                   : word[1] == 'M' ? &_map
			                                    : nullptr;
			if (flag == nullptr)
				break;
			*flag = true;
		}
		return 0;
	}

	std::size_t array_named(std::string_view name) {
		for (std::size_t i = 0; i < _arrays.size(); ++i)
			if (_arrays[i].name == name)
				return i;
		_arrays.push_back({name, false});
		return _arrays.size() - 1;
	}

	std::size_t spec_named(std::string_view name) const noexcept {
		for (std::size_t i = 0; i < _specs.size(); ++i)
			if (_specs[i].name.view() == name)
				return i;
		return kNone;
	}

	int read_specs(char** at) {
		if (_default.data() != nullptr)
			(void)array_named(_default);
		for (; *at != nullptr; ++at) {
			option_spec spec;
			const char* p = *at;
			// The first character is a name's whatever it is.
			for (; *p != '\0'; ++p) {
				if (*p == '\\' && p[1] != '\0')
					++p;
				else if (p > *at && (*p == '+' || *p == ':' || *p == '='))
					break;
				spec.name.push_back(*p);
			}
			if (*p == '+') {
				spec.repeats = true;
				++p;
			}
			if (*p == ':') {
				spec.takes = true;
				if (*++p == ':') {
					spec.optional = spec.joined = true;
					++p;
				}
				if (*p == '-') {
					spec.joined = true;
					++p;
				}
			}
			if (*p == '=') {
				spec.mapped = _map;
				spec.array = array_named(p + 1);
			} else if (*p != '\0' || spec.name.empty()) {
				return refuse("invalid option description: %s", *at).status;
			} else if (_default.data() == nullptr && _hash.data() == nullptr) {
				return refuse("no default array defined: %s", *at).status;
			} else if (_default.data() != nullptr) {
				spec.array = 0;
			}
			if (spec_named(spec.name.view()) != kNone)
				return refuse("option defined more than once: %s", spec.name.c_str()).status;
			_specs.push_back(std::move(spec));
			if (_specs.back().mapped && mapped_to(_specs.size() - 1) == kNone)
				return refuse("cyclic option mapping: %s", *at).status;
		}
		return 0;
	}

	// -M: where `i`'s values go, through every `=other` that names a spec. kNone
	// when the names go round.
	std::size_t mapped_to(std::size_t i) const noexcept {
		for (std::size_t steps = 0; steps <= _specs.size(); ++steps) {
			if (!_specs[i].mapped)
				return i;
			const std::size_t next = spec_named(_arrays[_specs[i].array].name);
			if (next == kNone || next == i)
				return i;
			i = next;
		}
		return kNone;
	}

	// The spec a whole word names. One with an argument matches the word's
	// start, and the last of the specs that fit is the one.
	std::size_t spec_for(std::string_view word) const noexcept {
		for (std::size_t i = _specs.size(); i-- > 0;) {
			const std::string_view name = _specs[i].name.view();
			if (_specs[i].takes ? word.starts_with(name) : word == name)
				return i;
		}
		return kNone;
	}

	void use(std::size_t written, const char* argument) {
		const std::size_t to = _specs[written].mapped ? mapped_to(written) : written;
		if (!_specs[to].repeats)
			for (option_use& old : _uses)
				if (old.spec == to) {
					old.argument = argument;
					return;
				}
		_uses.push_back({to, written, argument});
		if (_specs[to].array != kNone)
			_arrays[_specs[to].array].used = true;
	}

	// The option in `rest` with its argument there or in the word after `at`.
	// False when the argument is missing.
	bool take(std::size_t spec, const char* rest, std::size_t& at) {
		if (!_specs[spec].takes) {
			use(spec, nullptr);
			return true;
		}
		if (*rest != '\0') {
			use(spec, rest);
			return true;
		}
		const char* const next = at + 1 < _words.size() ? _words[at + 1].c_str() : nullptr;
		if (_specs[spec].optional && (next == nullptr || next[0] == '-')) {
			use(spec, nullptr);
			return true;
		}
		if (next == nullptr)
			return false;
		use(spec, next);
		++at;
		return true;
	}

	int parse() {
		std::size_t at = 0;
		const auto missing = [this](std::size_t spec) {
			return refuse("missing argument for option: -%s", _specs[spec].name.c_str()).status;
		};
		for (; at < _words.size(); ++at) {
			const std::size_t word = at;
			const char* const text = _words[at].c_str();
			if (text[0] != '-') {
				if (!_extract)
					break;
				_left.push_back(word);
				continue;
			}
			if (text[1] == '\0' || (text[1] == '-' && text[2] == '\0')) {
				if (!_extract)
					++at;
				break;
			}
			if (const std::size_t whole = spec_for(text + 1); whole != kNone) {
				if (!take(whole, text + 1 + _specs[whole].name.size(), at))
					return missing(whole);
				continue;
			}
			// Letters together, the last one's argument with them or after them.
			bool known = true;
			for (const char* c = text + 1; *c != '\0'; ++c) {
				const std::size_t one = spec_named({c, 1});
				if (one == kNone) {
					if (_fail)
						return *c == '-' ? refuse("bad option: -%s", c).status
						                 : refuse("bad option: -%c", *c).status;
					known = false;
					break;
				}
				if (!take(one, _specs[one].takes ? c + 1 : "", at))
					return missing(one);
				if (_specs[one].takes)
					break;
			}
			if (!known) {
				if (!_extract)
					break;
				_left.push_back(word);
			}
		}
		for (; at < _words.size(); ++at)
			_left.push_back(at);
		return 0;
	}

	builtin_result store() {
		builtin_result result{0};
		for (std::size_t a = 0; a < _arrays.size(); ++a) {
			if (!_arrays[a].used && (_keep || (_map && spec_named(_arrays[a].name) != kNone)))
				continue;
			tl::vector<tl::small_string> elements;
			for (const option_use& one : _uses) {
				const option_spec& spec = _specs[one.spec];
				if (spec.array != a)
					continue;
				tl::small_string text{"-"};
				text.append(_specs[one.written].name.view());
				if (one.argument != nullptr && spec.joined)
					text.append(std::string_view{one.argument});
				elements.push_back(std::move(text));
				if (one.argument != nullptr && !spec.joined)
					elements.emplace_back(std::string_view{one.argument});
			}
			result = give_array(_state, _arrays[a].name, elements);
			if (result.status != 0)
				return result;
		}
		if (_hash.data() != nullptr && (!_keep || !_uses.empty()))
			if (result = store_hash(); result.status != 0)
				return result;
		if (_remove) {
			tl::vector<std::string_view> left;
			for (const std::size_t i : _left)
				left.push_back(_words[i].view());
			_state.set_positional(std::span<const std::string_view>{left.data(), left.size()});
		}
		return result;
	}

	builtin_result store_hash() {
		if (!_keep || !_state.is_hash(_hash)) {
			if (!_state.unset(_hash) || !_state.make_hash(_hash)) {
				shell_state::report_readonly({}, _hash);
				return {1};
			}
		}
		for (std::size_t s = 0; s < _specs.size(); ++s) {
			tl::string value;
			bool any = false;
			for (const option_use& one : _uses)
				if (one.spec == s) {
					any = true;
					if (one.argument != nullptr)
						value.append(std::string_view{one.argument});
				}
			if (!any)
				continue;
			tl::small_string key{"-"};
			key.append(_specs[s].name.view());
			if (!_state.set_key(_hash, key.view(), value.view())) {
				shell_state::report_readonly({}, _hash);
				return {1};
			}
		}
		return {0};
	}

	shell_state& _state;
	std::string_view _default{};
	std::string_view _hash{};
	bool _remove = false, _extract = false, _fail = false, _keep = false, _map = false;
	tl::vector<option_spec> _specs;
	tl::vector<target_array> _arrays;  // -a's first
	tl::vector<tl::small_string> _words;
	tl::vector<option_use> _uses;
	tl::vector<std::size_t> _left;  // the words -D keeps
};

// --- zformat -------------------------------------------------------------------

constexpr std::string_view kFormatter{"zformat"};

struct format_values {
	const char* of[256] = {};
	bool presence = false;  // -F: `%(x...)` asks whether there is a value
};

// `at` up to `end` or the end of the text, into `out` unless `skip`. Null when
// a `%(x.yes.no)` does not close.
const char* put_format(shell_state& state, const char* at, char end, const format_values& values,
                       bool skip, tl::string& out) {
	if (stack_room::low()) [[unlikely]] {
		report_zsh(kFormatter, "format nested too deeply");
		return nullptr;
	}
	const auto number = [&at] {
		const digit_run run = scan_digits(
			at, 10, numeric_limit(policy_for(numeric_site::format_width), false));
		at += run.consumed;
		return static_cast<int>(run.value);
	};
	const auto digit = [](char c) { return c >= '0' && c <= '9'; };
	for (; *at != '\0' && *at != end; ++at) {
		if (*at != '%') {
			if (!skip)
				out.push_back(*at);
			continue;
		}
		const char* const start = at++;
		bool right = *at == '-';
		at += right ? 1 : 0;
		int least = digit(*at) ? number() : -1;
		int most = -1;
		const bool test = *at == '(';
		if (test && at[1] == '-') {
			right = true;
			++at;
		}
		if (*at == '.' || test) {
			++at;
			if (digit(*at))
				most = number();
		}
		if (*at == '\0') {
			if (!skip)
				out.append(std::string_view{start, static_cast<std::size_t>(at - start)});
			return at;
		}
		const char* const value = values.of[static_cast<unsigned char>(*at)];
		if (test) {
			const int wanted = least >= 0 ? least : most >= 0 ? most : 0;
			const std::string_view text = value == nullptr ? std::string_view{} : value;
			bool yes = false;
			if (values.presence) {
				yes = !text.empty() && (wanted == 0 || grapheme::display_width(text) > wanted);
				yes = yes != right;
			} else {
				const int64_t now = text.empty() ? 0 : evaluate(text, state).value;
				yes = now == (right ? -wanted : wanted);
			}
			const char divider = *++at;
			if (divider == '\0')
				return nullptr;
			at = put_format(state, at + 1, divider, values, skip || !yes, out);
			if (at == nullptr || *at == '\0')
				return nullptr;
			at = put_format(state, at + 1, ')', values, skip || yes, out);
			if (at == nullptr || *at == '\0')
				return nullptr;
			continue;
		}
		if (skip)
			continue;
		if (value == nullptr) {
			out.append(std::string_view{start, static_cast<std::size_t>(at - start + 1)});
			continue;
		}
		std::string_view text{value};
		if (most >= 0)
			text = text.substr(0, static_cast<std::size_t>(most));
		const std::size_t pad = least > 0 && static_cast<std::size_t>(least) > text.size()
		                            ? static_cast<std::size_t>(least) - text.size()
		                            : 0;
		for (std::size_t i = 0; right && i < pad; ++i)
			out.push_back(' ');
		out.append(text);
		for (std::size_t i = 0; !right && i < pad; ++i)
			out.push_back(' ');
	}
	return at;
}

// `zformat -a array separator name:text...`: the names in a column.
builtin_result format_columns(shell_state& state, char** at) {
	struct row {
		tl::small_string name;
		const char* text;  // null for a word without one
	};
	tl::vector<row> rows;
	std::size_t widest = 0;
	for (char** word = at + 2; *word != nullptr; ++word) {
		row one{{}, nullptr};
		const char* c = *word;
		for (; *c != '\0' && *c != ':'; ++c) {
			if (*c == '\\' && c[1] != '\0')
				++c;
			one.name.push_back(*c);
		}
		if (*c == ':' && c[1] != '\0') {
			one.text = c + 1;
			widest = std::max(widest, one.name.size());
		}
		rows.push_back(std::move(one));
	}
	tl::vector<tl::small_string> elements;
	for (row& one : rows) {
		if (one.text != nullptr) {
			while (one.name.size() < widest)
				one.name.push_back(' ');
			one.name.append(std::string_view{at[1]});
			one.name.append(std::string_view{one.text});
		}
		elements.push_back(std::move(one.name));
	}
	return give_array(state, at[0], elements);
}

} // namespace

builtin_result builtin_zparseopts(shell_state& state, char** argv) {
	state.note_module_used('b', kParser);
	return option_parser{state}.run(argv + 1);
}

builtin_result builtin_zformat(shell_state& state, char** argv) {
	state.note_module_used('b', kFormatter);
	char** at = argv + 1;
	for (int i = 0; i < 3; ++i)
		if (at[i] == nullptr) {
			report_zsh(kFormatter, "not enough arguments");
			return {1};
		}
	const std::string_view word{*at++};
	if (word.size() != 2 || word[0] != '-') {
		report_zsh(kFormatter, "invalid argument: %s", word.data());
		return {1};
	}
	if (word[1] == 'a')
		return format_columns(state, at);
	if (word[1] != 'f' && word[1] != 'F') {
		report_zsh(kFormatter, "invalid option: -%c", word[1]);
		return {1};
	}
	format_values values;
	values.presence = word[1] == 'F';
	values.of[static_cast<unsigned char>('%')] = "%";
	values.of[static_cast<unsigned char>(')')] = ")";
	for (char** spec = at + 2; *spec != nullptr; ++spec) {
		const char c = (*spec)[0];
		if (c == '\0' || c == '-' || c == '.' || (c >= '0' && c <= '9') || (*spec)[1] != ':') {
			report_zsh(kFormatter, "invalid argument: %s", *spec);
			return {1};
		}
		values.of[static_cast<unsigned char>(c)] = *spec + 2;
	}
	tl::string out;
	(void)put_format(state, at[1], '\0', values, false, out);
	return give_scalar(state, at[0], out.view());
}

} // namespace lesh::runtime
