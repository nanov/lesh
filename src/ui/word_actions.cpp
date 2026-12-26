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

constexpr std::string_view kBlanks = " \t";

[[nodiscard]] std::string_view without_blanks(std::string_view text) noexcept {
	const std::size_t start = text.find_first_not_of(kBlanks);
	return start == std::string_view::npos ? std::string_view{} : text.substr(start);
}

// `vim` and `/usr/bin/vim` are one program; two paths are one when they are equal.
[[nodiscard]] bool same_program(std::string_view a, std::string_view b) noexcept {
	const auto name = [](std::string_view path) { return path.substr(path.rfind('/') + 1); };
	const bool paths = a.find('/') != std::string_view::npos && b.find('/') != std::string_view::npos;
	return !a.empty() && (paths ? a == b : name(a) == name(b));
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

std::string_view first_word(std::string_view line) noexcept {
	line = without_blanks(line);
	return line.substr(0, line.find_first_of(" \t\n"));
}

void toggle_sudo(std::string_view line, std::string_view editor, std::string_view alias,
                 tl::small_string& out, std::size_t& cursor) {
	const std::string_view command = without_blanks(line);
	const std::size_t start = line.size() - command.size();
	const std::string_view word = first_word(line);
	const std::string_view after = without_blanks(command.substr(word.size()));

	std::string_view put = "sudo ";
	std::string_view rest = command;
	tl::small_string back;
	if (word == "sudo") {
		const bool edits = first_word(after) == "-e";
		put = {};
		rest = edits ? without_blanks(after.substr(2)) : after;
		if (edits && !without_blanks(editor).empty()) {
			back.assign(editor);
			back += ' ';
			put = back;
		}
	} else if (!after.empty()
	           && (word == "$EDITOR" || word == "$VISUAL" || same_program(word, first_word(editor))
	               || same_program(first_word(alias), first_word(editor)))) {
		put = "sudo -e ";
		rest = after;
	}

	const std::size_t kept = line.size() - rest.size();
	out.assign(line.substr(0, start));
	out.append(put);
	out.append(rest);
	cursor = cursor >= kept ? start + put.size() + (cursor - kept) : start + put.size();
}

} // namespace lesh::ui
