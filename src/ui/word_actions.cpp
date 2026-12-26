#include "ui/word_actions.h"

#include "leshtl/vector.h"
#include "runtime/expander.h"

namespace lesh::ui {

namespace {

using word_views = tl::vector<std::string_view>;

void words_of(std::string_view text, word_views& into) {
	runtime::each_line_word(text, [&](std::string_view word) { into.push_back(word); });
}

[[nodiscard]] bool is_operator(std::string_view word) noexcept {
	return word.find_first_not_of(";&|<>!-") == std::string_view::npos
	       && word.find_first_of(";&|<>") != std::string_view::npos;
}

} // namespace

bool history_word(std::string_view entry, std::int64_t count, tl::small_string& out) {
	word_views words;
	words_of(entry, words);
	const auto size = static_cast<std::int64_t>(words.size());
	if (count > size || count <= -size)
		return false;
	const std::int64_t at = count > 0 ? size - count : -count;
	out.assign(words[static_cast<std::size_t>(at)]);
	return true;
}

bool previous_shell_word(std::string_view line, std::size_t cursor, std::int64_t count,
                         tl::small_string& out) {
	word_views all;
	word_views before;
	words_of(line, all);
	words_of(line.substr(0, cursor), before);
	if (all.empty() || count < 1)
		return false;
	// A word cut in two by the cursor is not before it.
	if (!before.empty() && before.size() <= all.size()
	    && before.back().size() < all[before.size() - 1].size())
		before.pop_back();
	while (!before.empty() && is_operator(before.back()))
		before.pop_back();
	if (before.empty())
		before.push_back(all.front());
	if (static_cast<std::uint64_t>(count) > before.size())
		return false;
	out.assign(before[before.size() - static_cast<std::size_t>(count)]);
	return true;
}

} // namespace lesh::ui
