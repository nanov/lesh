#pragma once

// BASH'S SHOPT OPTIONS (#469): every name bash 5.3's `shopt` lists, in its
// order, and what each is to lesh. The builtin exists in the bash preset
// alone (builtin_shopt.cpp).
//
//   option    an option lesh has already - zsh's name for the same thing, or
//             one of lesh's own - reached through its bit in options::flags or
//             its row, `inverted` when bash names the opposite
//   own       nothing else names it: a bit in options::shopts, set while the
//             value is NOT bash's default, so the word is zero until a script
//             changes one
//   inert     recorded in the same word and read by nothing: the line editor's,
//             the history's or the completion's, or a check lesh always makes.
//             Ignoring it cannot change what a script computes
//   fixed     lesh behaves as the default says and has no other behaviour. It
//             can be set to that value; the other is refused, because a script
//             that asked for it would go on with wrong answers
//   state     a fact about the shell, which bash does not let `shopt` change
//             either

#include "runtime/zsh_options.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace lesh::runtime::shopt {

enum class kind : uint8_t { option, own, inert, fixed, state };

struct descriptor {
	std::string_view name;
	kind what;
	bool on_by_default;
	std::string_view option = {};  // kind::option: the row that holds it
	bool inverted = false;
};

inline constexpr std::array kTable = {
	descriptor{"array_expand_once", kind::inert, false},
	descriptor{"assoc_expand_once", kind::inert, false},
	descriptor{"autocd", kind::option, false, "autocd"},
	descriptor{"bash_source_fullpath", kind::fixed, false},
	descriptor{"cdable_vars", kind::option, false, "cdablevars"},
	descriptor{"cdspell", kind::inert, false},
	descriptor{"checkhash", kind::inert, false},
	descriptor{"checkjobs", kind::option, false, "checkjobs"},
	descriptor{"checkwinsize", kind::inert, true},
	descriptor{"cmdhist", kind::own, true},
	descriptor{"compat31", kind::fixed, false},
	descriptor{"compat32", kind::fixed, false},
	descriptor{"compat40", kind::fixed, false},
	descriptor{"compat41", kind::fixed, false},
	descriptor{"compat42", kind::fixed, false},
	descriptor{"compat43", kind::fixed, false},
	descriptor{"compat44", kind::fixed, false},
	descriptor{"complete_fullquote", kind::inert, true},
	descriptor{"direxpand", kind::inert, false},
	descriptor{"dirspell", kind::inert, false},
	descriptor{"dotglob", kind::option, false, "globdots"},
	descriptor{"execfail", kind::own, false},
	descriptor{"expand_aliases", kind::option, false, "aliases"},
	descriptor{"extdebug", kind::own, false},
	descriptor{"extglob", kind::option, false, "kshglob"},
	descriptor{"extquote", kind::fixed, true},
	descriptor{"failglob", kind::option, false, "nomatch"},
	descriptor{"force_fignore", kind::inert, true},
	descriptor{"globasciiranges", kind::fixed, true},
	descriptor{"globskipdots", kind::own, true},
	descriptor{"globstar", kind::own, false},
	descriptor{"gnu_errfmt", kind::fixed, false},
	descriptor{"histappend", kind::option, false, "appendhistory"},
	descriptor{"histreedit", kind::inert, false},
	descriptor{"histverify", kind::option, false, "histverify"},
	descriptor{"hostcomplete", kind::inert, true},
	descriptor{"huponexit", kind::option, false, "hup"},
	descriptor{"inherit_errexit", kind::own, false},
	descriptor{"interactive_comments", kind::option, true, "interactivecomments"},
	descriptor{"lastpipe", kind::option, false, "lastpipe"},
	descriptor{"lithist", kind::own, false},
	descriptor{"localvar_inherit", kind::own, false},
	descriptor{"localvar_unset", kind::fixed, false},
	descriptor{"login_shell", kind::state, false},
	descriptor{"mailwarn", kind::option, false, "mailwarning"},
	descriptor{"no_empty_cmd_completion", kind::inert, false},
	descriptor{"nocaseglob", kind::option, false, "caseglob", true},
	descriptor{"nocasematch", kind::option, false, "casematch", true},
	descriptor{"noexpand_translation", kind::inert, false},
	descriptor{"nullglob", kind::option, false, "nullglob"},
	descriptor{"patsub_replacement", kind::own, true},
	descriptor{"progcomp", kind::inert, true},
	descriptor{"progcomp_alias", kind::inert, false},
	descriptor{"promptvars", kind::option, true, "promptsubst"},
	descriptor{"restricted_shell", kind::state, false},
	descriptor{"shift_verbose", kind::own, false},
	descriptor{"sourcepath", kind::own, true},
	descriptor{"varredir_close", kind::own, false},
	descriptor{"xpg_echo", kind::option, false, "bsdecho", true},
};
// Three bits past the rows: bash's `set -o` names that no option of zsh's says.
inline constexpr uint64_t kErrTrace = uint64_t{1} << 63;
inline constexpr uint64_t kFuncTrace = uint64_t{1} << 62;
inline constexpr uint64_t kPosix = uint64_t{1} << 61;
static_assert(kTable.size() <= 61);
static_assert(std::is_sorted(kTable.begin(), kTable.end(),
                             [](const descriptor& a, const descriptor& b) { return a.name < b.name; }));
static_assert(std::all_of(kTable.begin(), kTable.end(), [](const descriptor& d) {
	return (d.what == kind::option) == (zsh_opt::row(d.option) >= 0);
}));

[[nodiscard]] constexpr int row(std::string_view name) noexcept {
	const auto* it = std::lower_bound(
		kTable.begin(), kTable.end(), name,
		[](const descriptor& d, std::string_view n) { return d.name < n; });
	return it == kTable.end() || it->name != name ? -1 : static_cast<int>(it - kTable.begin());
}

void not_a_shopt_lesh_reads();  // never defined: calling it is the error below
// The bit of an `own` name in options::shopts: set while it is not at bash's
// default. A misspelt name does not compile.
[[nodiscard]] consteval uint64_t changed(std::string_view name) {
	const int r = row(name);
	if (r < 0 || kTable[static_cast<size_t>(r)].what != kind::own)
		not_a_shopt_lesh_reads();
	return uint64_t{1} << r;
}
inline constexpr uint64_t kExecFail = changed("execfail");
inline constexpr uint64_t kExtDebug = changed("extdebug");
inline constexpr uint64_t kInheritLocal = changed("localvar_inherit");
inline constexpr uint64_t kLitHist = changed("lithist");
inline constexpr uint64_t kNoCmdHist = changed("cmdhist");
inline constexpr uint64_t kShowDots = changed("globskipdots");
inline constexpr uint64_t kGlobStar = changed("globstar");
inline constexpr uint64_t kInheritErrexit = changed("inherit_errexit");
inline constexpr uint64_t kPlainReplacement = changed("patsub_replacement");
inline constexpr uint64_t kShiftVerbose = changed("shift_verbose");
inline constexpr uint64_t kNoSourcePath = changed("sourcepath");
inline constexpr uint64_t kCloseVariableFds = changed("varredir_close");

} // namespace lesh::runtime::shopt
