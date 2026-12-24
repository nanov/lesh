#include "runtime/url_quote.h"

#include "leshtl/string.h"
#include "runtime/builtins.h"
#include "runtime/output_sink.h"
#include "runtime/shell_state.h"
#include "runtime/zsh_tables.h"

#include <algorithm>
#include <span>
#include <utility>

namespace lesh::runtime {

namespace {

constexpr std::string_view kMetas{"*?[]^()|~#{}="};
constexpr std::string_view kSeparators{";&<>!"};
constexpr std::string_view kLocalSchemes[] = {"ftp", "file"};
constexpr std::string_view kOtherSchemes[] = {"http", "https", "ftp"};
constexpr std::string_view kGlobbers[] = {"noglob", "globurl", "urlglobber"};
constexpr std::string_view kWholeSchemes[] = {"http://", "https://", "ftp://",  "ftps://",
                                              "file://", "ssh://",   "sftp://", "magnet:"};

// The style's values for `context`, or null. An `-e` style's code does not run
// between two keys: such a style counts as not set.
const tl::vector<tl::small_string>* style(const shell_state& state, std::string_view context,
                                          std::string_view name) noexcept {
	const style_values* const row = style_row(state, context, name);
	return row == nullptr || row->eval ? nullptr : &row->values;
}

bool listed(const shell_state& state, std::string_view context, std::string_view name,
            std::span<const std::string_view> standard, std::string_view wanted) noexcept {
	const auto* const set = style(state, context, name);
	return set == nullptr
	           ? std::find(standard.begin(), standard.end(), wanted) != standard.end()
	           : std::find_if(set->begin(), set->end(), [&](const tl::small_string& one) {
		             return one.view() == wanted;
	             }) != set->end();
}

constexpr bool is_blank(char c) noexcept { return c == ' ' || c == '\t' || c == '\n'; }

constexpr bool ends_word(char c) noexcept {
	return is_blank(c) || std::string_view{";&|<>()"}.find(c) != std::string_view::npos;
}

// Reads a line from its start, one character at a time, and knows where the
// word it is in begins.
class word_reader {
public:
	void read(char c) noexcept {
		++_at;
		const char before = std::exchange(_before, '\0');
		if (_escaped) {
			_escaped = false;
		} else if (c == '\\' && _quote != '\'') {
			_escaped = true;
		} else if (_quote != '\0') {
			if (c == _quote)
				_quote = '\0';
		} else if (c == '\'' || c == '"' || c == '`') {
			_quote = c;
		} else if (_depth > 0) {
			_depth += c == '(' ? 1 : c == ')' ? -1 : 0;
		} else if (c == '(' && before == '$') {
			_depth = 1;
		} else if (ends_word(c) || (c == '{' && _start + 1 == _at)) {
			_start = _at;
		} else {
			_before = c;
		}
	}
	// Inside a quote or a `$( )`, or right after a backslash.
	[[nodiscard]] bool quoted() const noexcept { return _escaped || _quote != '\0' || _depth > 0; }
	[[nodiscard]] std::size_t word_start() const noexcept { return _start; }

private:
	std::size_t _at = 0;
	std::size_t _start = 0;
	int _depth = 0;
	char _quote = '\0';
	char _before = '\0';
	bool _escaped = false;
};

std::string_view first_word(std::string_view text) noexcept {
	std::size_t begin = 0;
	while (begin < text.size() && is_blank(text[begin]))
		++begin;
	std::size_t end = begin;
	while (end < text.size() && !ends_word(text[end]))
		++end;
	return text.substr(begin, end - begin);
}

// Whether the line's first command expands a pattern in a URL itself, by name
// or as an alias of one that does.
bool globs_urls(const shell_state& state, std::string_view line) noexcept {
	const std::string_view command = first_word(line);
	std::string_view value;
	return listed(state, ":url-quote-magic", "url-globbers", kGlobbers, command) ||
	       (state.find_alias(command, value) &&
	        listed(state, ":url-quote-magic", "url-globbers", kGlobbers, first_word(value)));
}

// No style makes a letter or a digit a pattern character, and those are most keys.
constexpr bool may_need_one(char c) noexcept {
	return static_cast<unsigned char>(c) < 0x80 && !is_blank(c) && c != '\\' &&
	       !(c >= 'a' && c <= 'z') && !(c >= 'A' && c <= 'Z') && !(c >= '0' && c <= '9');
}

// `typed` at the end of `line`, in its word `word`.
bool wanted_in(const shell_state& state, std::string_view line, std::string_view word, char typed) {
	if (word.starts_with('\\'))
		word.remove_prefix(1);
	const std::size_t colon = word.find(':');
	if (colon == 0 || colon == std::string_view::npos)
		return false;
	const std::string_view scheme = word.substr(0, colon);
	const bool other = listed(state, ":urlglobber", "url-other-schema", kOtherSchemes, scheme);
	const bool local = listed(state, ":urlglobber", "url-local-schema", kLocalSchemes, scheme);
	if (!other && !local)
		return false;
	const bool globber = local && globs_urls(state, line);
	if (!other && !globber)
		return false;
	tl::small_string context{":url-quote-magic:"};
	context.append(scheme);
	const auto among = [&](std::string_view name, std::string_view standard) {
		const auto* const set = style(state, context.view(), name);
		const std::string_view all =
			set == nullptr ? standard : set->empty() ? std::string_view{} : (*set)[0].view();
		return all.find(typed) != std::string_view::npos;
	};
	return among("url-seps", kSeparators) || (!globber && among("url-metas", kMetas));
}

} // namespace

bool url_quote_wants(const shell_state& state, std::string_view left, char typed) {
	if (!may_need_one(typed) || left.find(':') == std::string_view::npos)
		return false;
	word_reader reader;
	for (const char c : left)
		reader.read(c);
	return !reader.quoted() && wanted_in(state, left, left.substr(reader.word_start()), typed);
}

bool rewrite_paste(const shell_state& state, paste_magic how, std::string_view pasted,
                   tl::small_string& into) {
	if (how == paste_magic::whole_url) {
		if (std::none_of(std::begin(kWholeSchemes), std::end(kWholeSchemes),
		                 [&](std::string_view scheme) { return pasted.starts_with(scheme); }))
			return false;
		tl::string quoted;
		output_sink out{&quoted};
		put_zsh_quoted(out, pasted);
		into.assign(quoted.view());
		return true;
	}
	// No scheme, no URL: most pastes stop here.
	if (how == paste_magic::none || pasted.find(':') == std::string_view::npos)
		return false;
	tl::small_string made;
	word_reader reader;
	const auto put = [&](char c) {
		made += c;
		reader.read(c);
	};
	for (const char c : pasted) {
		if (may_need_one(c) && !reader.quoted() &&
		    wanted_in(state, made.view(), made.view().substr(reader.word_start()), c))
			put('\\');
		put(c);
	}
	if (made.size() == pasted.size())
		return false;
	into = std::move(made);
	return true;
}

} // namespace lesh::runtime
