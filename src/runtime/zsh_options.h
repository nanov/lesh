#pragma once

// EVERY OPTION ZSH 5.9 HAS, and which emulations each defaults on in (#286).
//
// zsh's own model (options.c): an option carries a mask of the emulations it
// is on in, OPT_ZSH, OPT_SH, OPT_KSH, OPT_CSH, and a flag saying whether
// `emulate` resets it at all (OPT_EMULATE) - every other settable option is
// reset only by `emulate -R`. A handful describe the shell's environment
// rather than a preference (OPT_SPECIAL) and no emulation touches them.
//
// The rows are what zsh says, not what its manual says: `zsh -f -c 'emulate
// -lR X'` for each X gives every settable option's value under that
// emulation, and `emulate -l X` gives the OPT_EMULATE set. The names are
// `zsh -f -c 'set -o'`'s, sorted. A name lesh's own option table answers to
// (`errexit`, `clobber` through `noclobber`, ...) is reached there and keeps
// its real behaviour; every other one is a RECORDED option, one bit in
// shell_state (ADR-0015). zsh's alternative spellings (`dotglob`, ...) are
// not rows: setopt resolves them first.
//
// Header-only for runtime/diagnostic.h's reason, and because both
// shell_state.cpp (emulation, LOCAL_OPTIONS) and builtin_typeset.cpp (setopt,
// emulate) read it.

#include <algorithm>
#include <array>
#include <cstdint>
#include <string_view>

namespace lesh::runtime {

// The four shells zsh emulates, in the order of the mask bits below.
enum class emulation : uint8_t { zsh, sh, ksh, csh };

namespace zsh_opt {
inline constexpr uint8_t Z = 1u << 0;  // on under `emulate zsh`
inline constexpr uint8_t S = 1u << 1;  // on under `emulate sh`
inline constexpr uint8_t K = 1u << 2;  // on under `emulate ksh`
inline constexpr uint8_t C = 1u << 3;  // on under `emulate csh`
inline constexpr uint8_t E = 1u << 4;  // OPT_EMULATE: `emulate` without -R resets it
inline constexpr uint8_t X = 1u << 5;  // OPT_SPECIAL: no emulation touches it

[[nodiscard]] constexpr uint8_t bit(emulation e) noexcept {
	return static_cast<uint8_t>(1u << static_cast<unsigned>(e));
}
} // namespace zsh_opt

struct zsh_option {
	std::string_view name;
	uint8_t mask;
	[[nodiscard]] constexpr bool on_in(emulation e) const noexcept {
		return (mask & zsh_opt::bit(e)) != 0;
	}
	// What a new `zsh -f` has, which is what a recorded bit is measured from.
	[[nodiscard]] constexpr bool on_by_default() const noexcept { return on_in(emulation::zsh); }
	// Whether `emulate X` (fully: `emulate -R X`) resets it.
	[[nodiscard]] constexpr bool emulated(bool fully) const noexcept {
		using namespace zsh_opt;
		return (mask & X) == 0 && (fully || (mask & E) != 0);
	}
};

namespace zsh_opt {
inline constexpr std::array<zsh_option, 185> kTable = {{
	{"aliases", Z|S|K|C|E}, {"aliasfuncdef", S|K|E}, {"allexport", E},
	{"alwayslastprompt", Z|S|K|C}, {"alwaystoend", 0}, {"appendcreate", S|K|E},
	{"appendhistory", Z|S|K|C}, {"autocd", E}, {"autocontinue", 0}, {"autolist", Z|S|K|C},
	{"automenu", Z|S|K|C}, {"autonamedirs", 0}, {"autoparamkeys", Z|S|K|C},
	{"autoparamslash", Z|S|K|C}, {"autopushd", 0}, {"autoremoveslash", Z|S|K|C},
	{"autoresume", 0}, {"badpattern", Z|C|E}, {"banghist", Z|C}, {"bareglobqual", Z|E},
	{"bashautolist", 0}, {"bashrematch", 0}, {"beep", Z|S|K|C}, {"bgnice", Z|C|E},
	{"braceccl", E}, {"bsdecho", S|E}, {"caseglob", Z|S|K|C}, {"casematch", Z|S|K|C},
	{"casepaths", 0}, {"cbases", 0}, {"cdablevars", E}, {"cdsilent", 0}, {"chasedots", E},
	{"chaselinks", E}, {"checkjobs", Z|E}, {"checkrunningjobs", Z|E},
	{"clobber", Z|S|K|C|E}, {"clobberempty", 0}, {"combiningchars", 0},
	{"completealiases", 0}, {"completeinword", 0}, {"continueonerror", 0}, {"correct", 0},
	{"correctall", 0}, {"cprecedences", S|K|C|E}, {"cshjunkiehistory", C|E},
	{"cshjunkieloops", C|E}, {"cshjunkiequotes", C|E}, {"cshnullcmd", C|E},
	{"cshnullglob", C|E}, {"debugbeforecmd", Z|S|K|C}, {"dvorak", 0}, {"emacs", 0},
	{"equals", Z|E}, {"errexit", E}, {"errreturn", E}, {"evallineno", Z|E},
	{"exec", Z|S|K|C}, {"extendedglob", E}, {"extendedhistory", C},
	{"flowcontrol", Z|S|K|C}, {"forcefloat", 0}, {"functionargzero", Z|C|E},
	{"glob", Z|S|K|C|E}, {"globalexport", Z|E}, {"globalrcs", Z|S|K|C},
	{"globassign", C|E}, {"globcomplete", 0}, {"globdots", E}, {"globstarshort", E},
	{"globsubst", S|K|C|E}, {"hashcmds", Z|S|K|C}, {"hashdirs", Z|S|K|C},
	{"hashexecutablesonly", 0}, {"hashlistall", Z|S|K|C}, {"histallowclobber", 0},
	{"histbeep", Z|S|K|C}, {"histexpiredupsfirst", 0}, {"histfcntllock", 0},
	{"histfindnodups", 0}, {"histignorealldups", 0}, {"histignoredups", 0},
	{"histignorespace", 0}, {"histlexwords", 0}, {"histnofunctions", 0},
	{"histnostore", 0}, {"histreduceblanks", 0}, {"histsavebycopy", Z|S|K|C},
	{"histsavenodups", 0}, {"histsubstpattern", E}, {"histverify", 0}, {"hup", Z|E},
	{"ignorebraces", S|E}, {"ignoreclosebraces", E}, {"ignoreeof", 0},
	{"incappendhistory", 0}, {"incappendhistorytime", 0}, {"interactive", X},
	{"interactivecomments", S|K}, {"ksharrays", S|K|E}, {"kshautoload", S|K|E},
	{"kshglob", K|E}, {"kshoptionprint", K|E}, {"kshtypeset", 0}, {"kshzerosubscript", 0},
	{"listambiguous", Z|S|K|C}, {"listbeep", Z|S|K|C}, {"listpacked", 0},
	{"listrowsfirst", 0}, {"listtypes", Z|S|K|C}, {"localloops", E}, {"localoptions", K|E},
	{"localpatterns", E}, {"localtraps", K|E}, {"login", X}, {"longlistjobs", 0},
	{"magicequalsubst", E}, {"mailwarning", 0}, {"markdirs", 0}, {"menucomplete", 0},
	{"monitor", X}, {"multibyte", Z|S|K|C}, {"multifuncdef", Z|E}, {"multios", Z|E},
	{"nomatch", Z|C|E}, {"notify", Z}, {"nullglob", E}, {"numericglobsort", E},
	{"octalzeroes", S|E}, {"overstrike", 0}, {"pathdirs", E}, {"pathscript", S|K|E},
	{"pipefail", E}, {"posixaliases", S|K|E}, {"posixargzero", E},
	{"posixbuiltins", S|K|E}, {"posixcd", S|K|E}, {"posixidentifiers", S|K|E},
	{"posixjobs", S|K|E}, {"posixstrings", S|K|E}, {"posixtraps", S|K|E},
	{"printeightbit", 0}, {"printexitvalue", 0}, {"privileged", X}, {"promptbang", K},
	{"promptcr", Z|S|K|C}, {"promptpercent", Z|C}, {"promptsp", Z|S|K|C},
	{"promptsubst", S|K}, {"pushdignoredups", E}, {"pushdminus", E}, {"pushdsilent", 0},
	{"pushdtohome", E}, {"rcexpandparam", E}, {"rcquotes", E}, {"rcs", Z|S|K|C},
	{"recexact", 0}, {"rematchpcre", 0}, {"restricted", X}, {"rmstarsilent", S|K},
	{"rmstarwait", 0}, {"sharehistory", K}, {"shfileexpansion", S|K|E}, {"shglob", S|K|E},
	{"shinstdin", X}, {"shnullcmd", S|K|E}, {"shoptionletters", S|K|E},
	{"shortloops", Z|C|E}, {"shortrepeat", E}, {"shwordsplit", S|K|E},
	{"singlecommand", X}, {"singlelinezle", K}, {"sourcetrace", 0}, {"sunkeyboardhack", 0},
	{"transientrprompt", 0}, {"trapsasync", 0}, {"typesetsilent", S|K|E},
	{"typesettounset", S|K|E}, {"unset", Z|S|K|E}, {"verbose", 0}, {"vi", 0},
	{"warncreateglobal", E}, {"warnnestedvar", E}, {"xtrace", 0}, {"zle", X},
}};
static_assert(std::is_sorted(kTable.begin(), kTable.end(),
                             [](const zsh_option& a, const zsh_option& b) { return a.name < b.name; }));

// The row spelled `name` (already lower case, no underscores), or -1.
[[nodiscard]] constexpr int row(std::string_view name) noexcept {
	const auto* it = std::lower_bound(
		kTable.begin(), kTable.end(), name,
		[](const zsh_option& r, std::string_view n) { return r.name < n; });
	if (it == kTable.end() || it->name != name)
		return -1;
	return static_cast<int>(it - kTable.begin());
}

inline constexpr int kLocalOptions = row("localoptions");
inline constexpr int kLocalTraps = row("localtraps");
inline constexpr int kLocalPatterns = row("localpatterns");
static_assert(kLocalOptions >= 0 && kLocalTraps >= 0 && kLocalPatterns >= 0);
// The rows `[[` reads (#320): `=~` is case-blind with casematch off and fills
// BASH_REMATCH with bashrematch on; a `==` pattern under `set -o zsh` takes an
// expansion's value as a pattern only with globsubst on.
inline constexpr int kCaseMatch = row("casematch");
inline constexpr int kBashRematch = row("bashrematch");
inline constexpr int kGlobSubst = row("globsubst");
static_assert(kCaseMatch >= 0 && kBashRematch >= 0 && kGlobSubst >= 0);

// zsh's reading of a shell's name, for `emulate NAME` and for argv[0]: a
// leading `r` (restricted) is skipped, then `c` is csh, `k` ksh, `s` or `b`
// sh, and anything else zsh.
[[nodiscard]] constexpr emulation emulation_named(std::string_view name) noexcept {
	if (!name.empty() && name[0] == 'r')
		name.remove_prefix(1);
	const char c = name.empty() ? '\0' : name[0];
	if (c == 'c')
		return emulation::csh;
	if (c == 'k')
		return emulation::ksh;
	if (c == 's' || c == 'b')
		return emulation::sh;
	return emulation::zsh;
}

[[nodiscard]] constexpr std::string_view emulation_name(emulation e) noexcept {
	switch (e) {
	case emulation::zsh: return "zsh";
	case emulation::sh: return "sh";
	case emulation::ksh: return "ksh";
	case emulation::csh: return "csh";
	}
	return "zsh";
}
} // namespace zsh_opt

} // namespace lesh::runtime
