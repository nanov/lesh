#pragma once

// What git says of the repository (#515), as four marks and two numbers. See
// `module.h` for the vocabulary and `modules.h` for the table these sit in.
//
//   {git_dirty:red:✗}     something is not committed, a file git does not know included
//   {git_changed:red:✗}   the same without such files
//   {git_clean:green:✔}   nothing is
//   {git_ahead:cyan::↑}   how many commits the upstream does not have
//   {git_behind:cyan::↓}  how many it has more
//
// The first three show the type slot's text. All are BUILT-INS, for they read the
// facts and nothing else: asking git is the session's (ui/prompt_git.h), and it is
// asked only what the modules on the prompt `needs` to know. Until it has answered
// none of them shows. The branch, `{git}`, reads files and is leshnici's.

#include "ui/prompt/module.h"

#include <cstdint>
#include <string_view>

namespace lesh::ui::prompt {

struct git_mark_params {
	fixed_text<16> mark{};
};

enum class git_question : std::uint8_t { dirty, changed, clean };

template <git_question Question>
class module_git_mark final : public typed_module<git_mark_params> {
public:
	[[nodiscard]] constexpr std::string_view name() const noexcept override {
		return Question == git_question::dirty     ? "git_dirty"
		       : Question == git_question::changed ? "git_changed"
		                                           : "git_clean";
	}
	[[nodiscard]] constexpr std::uint8_t needs() const noexcept override {
		return Question == git_question::changed ? need_git : need_git | need_git_untracked;
	}

protected:
	constexpr bool parse(std::string_view type, git_mark_params& out,
	                     parse_error& err) const override {
		if (type.empty())
			type = Question == git_question::clean ? "\xE2\x9C\x94" : "*";  // ✔
		return take_mark(type, out.mark, err);
	}

	constexpr int render(const state& facts, const git_mark_params& params,
	                     sink& out) const override {
		const git_facts& git = facts.git;
		const bool dirty = git.changed || (Question != git_question::changed && git.untracked);
		if (!git.known || dirty == (Question == git_question::clean))
			return code(element_status::omitted);
		out.append(params.mark.view());
		return code(element_status::ready);
	}
};

template <bool Ahead>
class module_git_distance final : public typed_module<no_params> {
public:
	[[nodiscard]] constexpr std::string_view name() const noexcept override {
		return Ahead ? "git_ahead" : "git_behind";
	}
	[[nodiscard]] constexpr std::uint8_t needs() const noexcept override {
		return need_git | need_git_upstream;
	}

protected:
	constexpr bool parse(std::string_view type, no_params&, parse_error& err) const override {
		return refuse_any_type(type, err);
	}

	constexpr int render(const state& facts, const no_params&, sink& out) const override {
		const std::uint32_t commits = Ahead ? facts.git.ahead : facts.git.behind;
		if (commits == 0)
			return code(element_status::omitted);
		out.append(decimal{commits}.view());
		return code(element_status::ready);
	}
};

// One object each, for the whole process - see `modules.h`.
inline constexpr module_git_mark<git_question::dirty> kModuleGitDirty{};
inline constexpr module_git_mark<git_question::changed> kModuleGitChanged{};
inline constexpr module_git_mark<git_question::clean> kModuleGitClean{};
inline constexpr module_git_distance<true> kModuleGitAhead{};
inline constexpr module_git_distance<false> kModuleGitBehind{};

} // namespace lesh::ui::prompt
