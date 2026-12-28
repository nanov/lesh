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
// its real behaviour; a row lesh READS is one bit of `options::flags` (enum
// `opt` below, #329); every other one is a RECORDED option, one bit in
// shell_state (ADR-0015). zsh's alternative spellings (`dotglob`, ...) are
// not rows: setopt resolves them first.
//
// lesh adds two presets to zsh's four, bash and lesh, and nine options of its
// own (kLeshTable): every behavioural difference between the presets is an
// option, and a preset only sets options (ADR-0018).
//
// Header-only for runtime/diagnostic.h's reason, and because both
// shell_state.cpp (emulation, LOCAL_OPTIONS) and builtin_typeset.cpp (setopt,
// emulate) read it.

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <string_view>
#include <utility>

namespace lesh::runtime {

// The presets (#329): zsh's four emulations, then lesh's two, in the order of
// the mask bits below. `lesh` is what a plain lesh starts in - prompt, script
// and `-c` alike - and equals zsh on every row until the owner wants a
// difference; `bash` is sh with bash's own answers where bash has them.
enum class emulation : uint8_t { zsh, sh, ksh, csh, bash, lesh };

namespace zsh_opt {
inline constexpr uint8_t Z = 1u << 0;  // on under `emulate zsh`
inline constexpr uint8_t S = 1u << 1;  // on under `emulate sh`
inline constexpr uint8_t K = 1u << 2;  // on under `emulate ksh`
inline constexpr uint8_t C = 1u << 3;  // on under `emulate csh`
inline constexpr uint8_t B = 1u << 4;  // on under `emulate bash` (lesh's preset)
inline constexpr uint8_t L = 1u << 5;  // on under `emulate lesh` (lesh's preset)
inline constexpr uint8_t E = 1u << 6;  // OPT_EMULATE: `emulate` without -R resets it
inline constexpr uint8_t X = 1u << 7;  // OPT_SPECIAL: no emulation touches it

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
// zsh's own columns, Z S K C plus E and X, as `zsh -f` reports them. kTable
// below is these rows with lesh's two columns added.
inline constexpr std::array<zsh_option, 185> kZshRows = {{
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

// THE TWO LESH COLUMNS, derived rather than written out so each is one rule a
// reader can check against docs/adr/0018-emulation-presets.md:
//   lesh = zsh on every row (decision D13); the static_assert below keeps it
//          so until a row is meant to differ.
//   bash = sh, except that bash expands braces, takes `!` history at a prompt
//          and fills BASH_REMATCH, where zsh's sh emulation does none of the
//          three (D1): ignorebraces off, banghist and bashrematch on - and
//          ignoreclosebraces on, so a sole `}` is still a word (#347).
//          aliases is off, as bash has it in a script (`expand_aliases`,
//          #469); at a prompt install_emulation turns it on. posixbuiltins is
//          off: only bash's posix mode ends a script for a special builtin.
[[nodiscard]] constexpr uint8_t with_lesh_columns(const zsh_option& o) noexcept {
	uint8_t m = o.mask;
	if ((m & Z) != 0)
		m |= L;
	bool bash = (m & S) != 0;
	if (o.name == "banghist" || o.name == "bashrematch")
		bash = true;
	else if (o.name == "ignorebraces" || o.name == "aliases" || o.name == "posixbuiltins" ||
	         o.name == "appendhistory")
		bash = false;
	// bash reads a sole `}` as a word, so with braces expanding it needs the
	// other half off too (#347).
	else if (o.name == "ignoreclosebraces")
		bash = true;
	if (bash)
		m |= B;
	return m;
}

inline constexpr std::array<zsh_option, 185> kTable = [] {
	std::array<zsh_option, 185> out{};
	for (size_t i = 0; i < kZshRows.size(); ++i)
		out[i] = {kZshRows[i].name, with_lesh_columns(kZshRows[i])};
	return out;
}();
static_assert(std::is_sorted(kTable.begin(), kTable.end(),
                             [](const zsh_option& a, const zsh_option& b) { return a.name < b.name; }));
static_assert(std::all_of(kTable.begin(), kTable.end(), [](const zsh_option& o) {
	return o.on_in(emulation::lesh) == o.on_in(emulation::zsh);
}));

// LESH'S OWN OPTIONS (#329): a behaviour where the shells differ and zsh has
// no option to name it. Same shape and same columns as kTable, so `setopt`,
// `emulate`, `[[ -o ]]` and the listing read them as they read zsh's; kept
// apart so kTable stays "zsh 5.9's 185". Each is on under `emulate X` without
// -R, as the behaviour-defining zsh rows are. Sorted.
//   errorabort           a refused readonly write is zsh's error abort: status
//                        1, contained by the nearest `eval`, `.` or subshell;
//                        an external command's prefix fails that command only
//   lastpipe             a pipeline's last stage runs in the shell (#399); not
//                        while the shell hands its jobs a terminal
//   newerthanmissing     `-nt`/`-ot`: an existing file is newer than a missing
//                        one, in `[[` and in `test` alike (D7)
//   rematcherrorstatus   a `=~` regex that does not compile is status 2, not 1
//   rematchquoteliteral  a quoted byte in a `=~` operand matches itself
//   zsharithmetic        floating point, `#c` and `[#16]`: zsh's arithmetic
//   zshdiagnostics       diagnostics in zsh's form, `(eval):1: ...`
//   zshexpansion         zsh's expansion: `${x:t}`, `$=x`, `$~x`, `$+x`, `$[1+1]`,
//                        a NUL kept in `$( )`, an empty last field when a value
//                        ends at a separator, `[]` a set of nothing, and a
//                        pipeline's stage placed past `noglob` and `-` (#510)
inline constexpr std::array<zsh_option, 9> kLeshTable = {{
	{"basharrays", B|E}, {"errorabort", Z|K|C|B|L|E}, {"lastpipe", Z|K|C|L|E},
	{"newerthanmissing", S|K|B|E}, {"rematcherrorstatus", B|E},
	{"rematchquoteliteral", B|E}, {"zsharithmetic", Z|K|C|L|E},
	{"zshdiagnostics", Z|K|C|L|E}, {"zshexpansion", Z|C|L|E},
}};
static_assert(std::is_sorted(kLeshTable.begin(), kLeshTable.end(),
                             [](const zsh_option& a, const zsh_option& b) { return a.name < b.name; }));
static_assert(std::all_of(kLeshTable.begin(), kLeshTable.end(), [](const zsh_option& o) {
	return o.on_in(emulation::lesh) == o.on_in(emulation::zsh);
}));

// ONE ROW SPACE over both tables: zsh's 185 first, lesh's after them.
inline constexpr size_t kRowCount = kTable.size() + kLeshTable.size();

[[nodiscard]] constexpr const zsh_option& at(size_t row) noexcept {
	return row < kTable.size() ? kTable[row] : kLeshTable[row - kTable.size()];
}

// ZSH'S OPTION LETTERS that are not `set`'s own or mean another thing there
// (`-f` is norcs, `-h` histignoredups), a `!` in front of an option the letter
// turns off. `-b` and `-r` are not here: lesh's `-b` stays notify, and there is
// no restricted shell to promise.
struct option_letter {
	char letter;
	char name[21];  // the text itself: a pointer is a relocation at startup
};
inline constexpr option_letter kLetters[] = {
	{'0', "correct"}, {'1', "printexitvalue"}, {'2', "!badpattern"}, {'3', "!nomatch"},
	{'4', "globdots"}, {'5', "notify"}, {'6', "bgnice"}, {'7', "ignoreeof"}, {'8', "markdirs"},
	{'9', "autolist"}, {'B', "!beep"}, {'D', "pushdtohome"}, {'E', "pushdsilent"}, {'F', "!glob"},
	{'G', "nullglob"}, {'H', "rmstarsilent"}, {'I', "ignorebraces"}, {'J', "autocd"},
	{'K', "!banghist"}, {'L', "sunkeyboardhack"}, {'M', "singlelinezle"}, {'N', "autopushd"},
	{'O', "correctall"}, {'P', "rcexpandparam"}, {'Q', "pathdirs"}, {'R', "longlistjobs"},
	{'S', "recexact"}, {'T', "cdablevars"}, {'U', "mailwarning"}, {'V', "!promptcr"},
	{'W', "autoresume"}, {'X', "listtypes"}, {'Y', "menucomplete"}, {'Z', "zle"},
	{'d', "!globalrcs"}, {'f', "!rcs"}, {'g', "histignorespace"}, {'h', "histignoredups"},
	{'k', "interactivecomments"}, {'l', "login"}, {'p', "privileged"}, {'w', "chaselinks"},
	{'y', "shwordsplit"}};

// The option `letter` names, and `on` turned around where it turns one off.
// Empty for a letter that is not in the table.
[[nodiscard]] constexpr std::string_view option_of_letter(char letter, bool& on) noexcept {
	for (const option_letter& row : kLetters)
		if (row.letter == letter) {
			if (row.name[0] != '!')
				return row.name;
			on = !on;
			return row.name + 1;
		}
	return {};
}

// Whether an option word has one of them before an `o`, which takes the rest.
[[nodiscard]] inline bool has_zsh_letter(
	const char* word,
	const char* letters = "o0123456789BDEFGHIJKLMNOPQRSTUVWXYZdfghklpwy") noexcept {
	if (word == nullptr || (word[0] != '-' && word[0] != '+') || word[1] == '-')
		return false;
	const char* const at = std::strpbrk(word + 1, letters);
	return at != nullptr && *at != 'o';
}

// The row spelled `name` (already lower case, no underscores), or -1.
[[nodiscard]] constexpr int row(std::string_view name) noexcept {
	const auto find = [name](const auto& table) {
		const auto* it = std::lower_bound(
			table.begin(), table.end(), name,
			[](const zsh_option& r, std::string_view n) { return r.name < n; });
		return it == table.end() || it->name != name ? -1 : static_cast<int>(it - table.begin());
	};
	if (const int r = find(kTable); r >= 0)
		return r;
	if (const int r = find(kLeshTable); r >= 0)
		return static_cast<int>(kTable.size()) + r;
	return -1;
}
static_assert(std::none_of(kLeshTable.begin(), kLeshTable.end(), [](const zsh_option& o) {
	return std::binary_search(kTable.begin(), kTable.end(), o, [](const zsh_option& a,
	                                                              const zsh_option& b) {
		return a.name < b.name;
	});
}));

inline constexpr int kLocalOptions = row("localoptions");
inline constexpr int kLocalTraps = row("localtraps");
inline constexpr int kLocalPatterns = row("localpatterns");
static_assert(kLocalOptions >= 0 && kLocalTraps >= 0 && kLocalPatterns >= 0);

// THE OPTIONS LESH READS (#329), one bit each in shell_state::options::flags,
// so every read is one AND on a word the reader already holds. A row here is
// homed in the word, never in a recorded bit; `options{}` starts at the lesh
// preset's values. Order is the bit number, nothing more.
enum class opt : uint8_t {
	shwordsplit,          // an unquoted expansion splits on IFS (#336)
	globsubst,            // an expansion's value is a pattern (#337)
	ksharrays,            // 0-based subscripts, `$f` is `${f[0]}`, `$f[1]` is `$f` then `[1]`
	posixidentifiers,     // names are ASCII, and `$#f` is `$#` then `f`
	posixbuiltins,        // `readonly` is the POSIX special builtin
	bashrematch,          // `=~` fills BASH_REMATCH, not MATCH/match
	casematch,            // `=~` is case-sensitive
	ignorebraces,         // no brace expansion
	ignoreclosebraces,    // a sole `}` is an ordinary word (#347)
	shglob,               // no `<N-M>` numeric ranges in `[[ == ]]` (#347)
	// A redirection target that brace-expands to several words opens each
	// (#347). PARTIAL: the output goes to the last, as for `>a >b` - there is
	// no tee yet. Off, several words are an ambiguous redirect, as in bash.
	multios,
	localoptions,
	localtraps,
	localpatterns,
	lastpipe,
	rematchquoteliteral,
	newerthanmissing,
	rematcherrorstatus,
	errorabort,
	zshdiagnostics,
	functionargzero,      // `$0` in a function or dot script is its name (#343)
	bsdecho,              // `echo` reads escapes only after -e (#341); dash's in the sh preset
	octalzeroes,          // a leading `0` makes an arithmetic constant octal (#339)
	cprecedences,         // arithmetic binds as C does (#340)
	nomatch,              // an unmatched glob is an error (#338)
	nullglob,             // an unmatched glob is removed (#338)
	cshnullglob,          // removed, and a command none of whose globs matched fails
	equals,               // `=cmd` is the command's pathname (#342)
	shortloops,           // a loop's or an if's body may be one sublist (#344)
	shortrepeat,          // `repeat N command`, without the rest (#344)
	// bash's associative arrays (#365): a hash subscript's quotes are removed,
	// an odd `(k v ...)` list gives its last key an empty value, a conversion
	// between an indexed and an associative array is refused, and `typeset -p`
	// prints bash's `declare` form. Also bash's case modification, `${x^^}`
	// and its kin (#429), which zsh refuses as a bad substitution.
	basharrays,
	zsharithmetic,        // floating point, `#c`, `[#16]`: zsh's arithmetic
	// The directory options, read by `cd`, `pushd` and `popd` and, for
	// autocd, by the executor once a one-word command has found no command.
	autocd,               // an interactive one-word command naming a directory is `cd` to it
	autopushd,            // `cd` pushes the directory it leaves, as pushd does
	cdablevars,           // `cd name` failing tries `cd $name` when that is absolute
	chasedots,            // a `..` in cd's operand is resolved physically
	chaselinks,           // `cd` is `cd -P` unless -L is given
	pushdignoredups,      // pushing a directory removes an older copy of it
	pushdminus,           // pushd's and popd's `+N` and `-N` trade meanings
	pushdtohome,          // `pushd` without an operand is `pushd $HOME`
	posixcd,              // `cd +N` and `cd -N` are not stack entries (#415)
	// Pathname expansion's, read once a word has proved to be a pattern.
	globdots,             // `*` matches a leading `.`
	markdirs,             // a matched directory gets a trailing `/`
	numericglobsort,      // runs of digits in matches sort by value
	errreturn,            // a failing command returns from its function
	printexitvalue,       // a failing pipeline at the top of stdin input says `zsh: exit N`
	appendcreate,         // under noclobber, `>>` may still create its file
	braceccl,             // `{abc}` is a brace expansion of its characters
	rcexpandparam,        // `a${arr}b` is a word per element
	rcquotes,             // `''` inside single quotes is one quote
	aliases,              // aliases are expanded; bash's expand_aliases
	localloops,           // a `break` in a function cannot reach its caller's loop
	posixtraps,           // an EXIT trap set in a function is the shell's, not the call's
	// Patterns (zpattern.h): zsh's `#` `^` `~` and (#flags), ksh's `@(...)`
	// family, a trailing `(...)` on a glob read as qualifiers, and an
	// unterminated `[` or `(` in a glob being an error rather than literal.
	extendedglob,
	kshglob,
	bareglobqual,
	badpattern,
	clobberempty,         // under noclobber, `>` may still truncate an empty file
	shnullcmd,            // a command of only redirections is `:`, not $NULLCMD
	kshzerosubscript,     // subscript 0 is the first element, not nothing
	globassign,           // an assignment's value is globbed (#395)
	caseglob,             // pathname expansion is case-sensitive (#469)
	zshexpansion,         // `${x:t}`, `$=x`, `$~x`, `$+x`, `$[1+1]` (#499)
	count_,
};
inline constexpr std::array<std::string_view, static_cast<size_t>(opt::count_)> kOptNames = {
	"shwordsplit", "globsubst", "ksharrays", "posixidentifiers", "posixbuiltins",
	"bashrematch", "casematch", "ignorebraces", "ignoreclosebraces", "shglob", "multios", "localoptions", "localtraps",
	"localpatterns", "lastpipe", "rematchquoteliteral", "newerthanmissing",
	"rematcherrorstatus", "errorabort", "zshdiagnostics", "functionargzero",
	"bsdecho", "octalzeroes", "cprecedences", "nomatch", "nullglob",
	"cshnullglob", "equals", "shortloops", "shortrepeat", "basharrays", "zsharithmetic",
	"autocd", "autopushd", "cdablevars", "chasedots", "chaselinks", "pushdignoredups",
	"pushdminus", "pushdtohome", "posixcd", "globdots", "markdirs", "numericglobsort",
	"errreturn", "printexitvalue", "appendcreate", "braceccl", "rcexpandparam", "rcquotes",
	"aliases", "localloops", "posixtraps", "extendedglob", "kshglob", "bareglobqual",
	"badpattern", "clobberempty", "shnullcmd", "kshzerosubscript", "globassign",
	"caseglob", "zshexpansion",
};
static_assert(kOptNames.size() <= 63);
static_assert(std::all_of(kOptNames.begin(), kOptNames.end(),
                          [](std::string_view n) { return row(n) >= 0; }));

[[nodiscard]] constexpr uint64_t flag(opt o) noexcept {
	return uint64_t{1} << static_cast<unsigned>(o);
}

// A subscript as written, as the 1-based index every array reader takes
// (#345). Under ksharrays one counts from 0, as zsh's getarg does it: a
// non-negative subscript moves up by one, a negative one still counts back
// from the end. Both ends of a range move.
//
// Index 2^63-1, which bash has, moves up to one past what fits: INT64_MIN
// stands for it, and the subscript written INT64_MIN gives that place up. It is
// before the start of any Array either way.
inline constexpr int64_t kHighestIndex = INT64_MIN;
[[nodiscard]] constexpr int64_t subscript_index(int64_t written, bool ksharrays) noexcept {
	if (written >= 0)
		return static_cast<int64_t>(static_cast<uint64_t>(written) + (ksharrays ? 1 : 0));
	return written == INT64_MIN ? INT64_MIN + 1 : written;
}

// One side of a range, which clamps: past every element is as good as there.
[[nodiscard]] constexpr int64_t range_side(int64_t subscript) noexcept {
	return subscript == kHighestIndex ? INT64_MAX : subscript;
}

// A subscript_index as the 0-based index it names in an Array whose indices end
// before `end`; -1 for one before the start.
[[nodiscard]] constexpr int64_t index_named(int64_t subscript, uint64_t end) noexcept {
	if (subscript > 0)
		return subscript - 1;
	if (subscript == kHighestIndex)
		return INT64_MAX;
	const uint64_t back = uint64_t{0} - static_cast<uint64_t>(subscript);
	return back != 0 && back <= end && back != INT64_MAX ? static_cast<int64_t>(end - back) : -1;
}

// The word a preset gives the options lesh reads.
[[nodiscard]] constexpr uint64_t preset_flags(emulation e) noexcept {
	uint64_t out = 0;
	for (size_t i = 0; i < kOptNames.size(); ++i)
		if (at(static_cast<size_t>(row(kOptNames[i]))).on_in(e))
			out |= uint64_t{1} << i;
	return out;
}
// What `options{}` starts with. A constant, because each of preset_flags'
// lookups is a string search and three `options` are made at every start (#435).
inline constexpr uint64_t kLeshPresetFlags = preset_flags(emulation::lesh);

// zsh's `disable -p`: a bit per row of kPatternNames, for a pattern character
// that is off. While one is, the word below carries the note at its top bit and
// every pattern goes to the engine that reads this (zpattern.h).
inline uint16_t patterns_off = 0;

// The option bits of this process's shell, for the plain matcher: a `(` that
// came from a value is no group under shglob. Null without a shell.
inline constinit const uint64_t* shell_flags = nullptr;
// Whether the shell writes a `'` in single quotes as `''`, for what it lists.
[[nodiscard]] inline bool rc_quotes() noexcept {
	return shell_flags != nullptr && (*shell_flags & flag(opt::rcquotes)) != 0;
}
// Whether `!` starts a history expansion here, so that what is quoted for
// the shell to read again quotes it: at a prompt with banghist.
[[nodiscard]] bool bang_is_special() noexcept;
inline constexpr char kPatternNames[][4] = {
	"|", "~", "(", "?", "*", "[", "<", "^", "#", "?(", "*(", "+(", "!(", "\\!(", "@("};

// The options pattern_dialect reads, as a mask of the word, and their values
// when a pattern is POSIX's: casematch on, the others off.
inline constexpr uint64_t kPatternOptions =
	flag(opt::extendedglob) | flag(opt::kshglob) | flag(opt::casematch);
inline constexpr uint64_t kPatternOff = flag(opt::casematch);

// The pattern dialect (zpattern.h's bits) these options read patterns in:
// extendedglob is 1, kshglob 2, and under basharrays - bash's reading (#469) -
// 16 without casematch (bash's nocasematch; zsh's casematch is `=~`'s alone)
// and 32 with kshglob, for a `(` or a top-level `|` that is only itself. Zero
// in every preset's defaults but ksh's.
[[nodiscard]] constexpr uint8_t pattern_dialect(uint64_t bits) noexcept {
	if (((bits ^ kPatternOff) & (kPatternOptions | uint64_t{1} << 63)) == 0) [[likely]]
		return 0;
	const bool ksh = (bits & flag(opt::kshglob)) != 0;
	const bool bash = (bits & flag(opt::basharrays)) != 0;
	const bool fold = bash && (bits & flag(opt::casematch)) == 0;
	const bool off = static_cast<int64_t>(bits) < 0 && patterns_off != 0;
	return static_cast<uint8_t>(((bits & flag(opt::extendedglob)) != 0 ? 1u : 0u) |
	                            (ksh ? 2u : 0u) | (fold ? 16u : 0u) |
	                            (bash && (ksh || fold) ? 32u : 0u) | (off ? 64u : 0u));
}
// The same for a glob, where caseglob decides the case and casematch nothing.
[[nodiscard]] constexpr uint8_t glob_dialect(uint64_t bits) noexcept {
	const bool ksh = (bits & flag(opt::kshglob)) != 0;
	const bool bash = (bits & flag(opt::basharrays)) != 0;
	const bool fold = (bits & flag(opt::caseglob)) == 0;
	return static_cast<uint8_t>(((bits & flag(opt::extendedglob)) != 0 ? 1u : 0u) |
	                            (ksh ? 2u : 0u) | (fold ? 16u : 0u) |
	                            (bash && (ksh || fold) ? 32u : 0u));
}

// No option but a note beside them (#469): the bash preset's globs have a
// setting that is not one - globstar on, globskipdots off or GLOBIGNORE set.
// shell_state::note_bash_glob keeps it.
inline constexpr uint64_t kBashGlobNote = uint64_t{1} << 63;
// Without basharrays the same bit says magicequalsubst is on or a pattern
// character is off (#347): the word has no other left. note_zsh_glob keeps it.
inline constexpr uint64_t kMagicEqualNote = kBashGlobNote;
static_assert(static_cast<size_t>(opt::count_) <= 63);

// The options under which a glob is zsh's or bash's rather than POSIX's, and
// their values when it is POSIX's: shglob and caseglob on, the others off.
inline constexpr uint64_t kZshGlobOptions =
	flag(opt::extendedglob) | flag(opt::kshglob) | flag(opt::shglob) | flag(opt::bareglobqual) |
	flag(opt::caseglob) | kBashGlobNote;
inline constexpr uint64_t kZshGlobOff = flag(opt::shglob) | flag(opt::caseglob);

// The word as a value a reader keeps beside it - the expander snapshots it
// once per construction. Explicit, so a `bool` cannot pass for one.
struct option_flags {
	uint64_t bits = kLeshPresetFlags;
	constexpr option_flags() noexcept = default;
	explicit constexpr option_flags(uint64_t b) noexcept : bits(b) {}
	[[nodiscard]] constexpr bool on(opt o) const noexcept { return (bits & flag(o)) != 0; }
	[[nodiscard]] constexpr uint8_t pattern_dialect() const noexcept {
		return zsh_opt::pattern_dialect(bits);
	}
};

// A shell's name, for `emulate NAME`, `--emulate NAME` and argv[0] (D3): the
// exact names first, `dash` as sh, a leading `r` (restricted) skipped and the
// exact names again; then zsh's first-letter rule, `c` csh, `k` ksh, `s` sh,
// with `b` bash where zsh says sh, and `z` zsh. Anything else is lesh.
[[nodiscard]] constexpr emulation emulation_named(std::string_view name) noexcept {
	constexpr std::pair<std::string_view, emulation> kExact[] = {
		{"lesh", emulation::lesh}, {"zsh", emulation::zsh}, {"bash", emulation::bash},
		{"sh", emulation::sh},     {"ksh", emulation::ksh}, {"csh", emulation::csh},
		{"dash", emulation::sh},
	};
	for (int pass = 0; pass < 2; ++pass) {
		for (const auto& [n, e] : kExact)
			if (n == name)
				return e;
		if (pass == 0 && !name.empty() && name[0] == 'r')
			name.remove_prefix(1);
	}
	switch (name.empty() ? '\0' : name[0]) {
	case 'c': return emulation::csh;
	case 'k': return emulation::ksh;
	case 's': return emulation::sh;
	case 'b': return emulation::bash;
	case 'z': return emulation::zsh;
	default: return emulation::lesh;
	}
}

[[nodiscard]] constexpr std::string_view emulation_name(emulation e) noexcept {
	switch (e) {
	case emulation::zsh: return "zsh";
	case emulation::sh: return "sh";
	case emulation::ksh: return "ksh";
	case emulation::csh: return "csh";
	case emulation::bash: return "bash";
	case emulation::lesh: return "lesh";
	}
	return "lesh";
}
} // namespace zsh_opt

} // namespace lesh::runtime
