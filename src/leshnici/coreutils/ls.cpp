#include "leshnici/coreutils/builtins.h"

#include "leshnici/coreutils/filevercmp.h"
#include "leshnici/coreutils/quoting.h"
#include "runtime/diagnostic.h"
#include "substrate/args.h"
#include "substrate/collate.h"
#include "substrate/grapheme.h"
#include "substrate/numeric.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <dirent.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <grp.h>
#include <pwd.h>
#include <string>
#include <string_view>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <vector>

// The BSD layer's two questions (#225): what the extended attributes say and
// what the ACL says. Darwin has both APIs; Linux spells the first `llistxattr`
// in the same header and answers the second THROUGH it (an ACL there IS the
// `system.posix_acl_access` attribute), so no libacl dependency is taken.
#if defined(__APPLE__)
#include <sys/acl.h>
#include <sys/xattr.h>
#elif defined(__linux__)
#include <sys/xattr.h>
#endif

// POSIX XCU `ls`, WHOLE (#180), plus coreutils' long spellings, selection
// patterns and layout knobs (#219), its human sizes (#220), its sort words
// (#221), its quoting styles (#222), its time styles (#223) and its colours
// (#224) - #181's first six sub-tickets.
//
// #219 ADDED: every long name coreutils gives a letter this file already had,
// the long-only rows `--format=WORD`, `--time=WORD`, `--indicator-style=WORD`,
// `--file-type`, `--no-group`, `--hide=PAT`, `--zero` and
// `--dereference-command-line-symlink-to-dir`, the selection pair
// `-B`/`-I PAT`, and the layout pair `-w COLS`/`-T COLS`.
//
// #220 ADDED THE SIZES: `-h`, `--si`, `--block-size=SIZE`, the
// `LS_BLOCK_SIZE > BLOCK_SIZE > BLOCKSIZE` chain and `POSIXLY_CORRECT`, which is
// gnulib's `human.c` ported whole - see `human_size` and `read_block_size` below.
//
// #221 ADDED THE SORT WORDS: `--sort=WORD` over all seven of coreutils' words,
// the letters `-v` (gnulib's `filevercmp`, ported whole in filevercmp.h), `-X`
// and `-U`, `--group-directories-first`, and ls.c's explicit-time rule - a
// `-c`, `-u` or `--time=` with no long format and no sort of its own sorts by
// that time. See `sort_entries` and `resolve`.
//
// #222 ADDED THE QUOTING: `--quoting-style=WORD` over gnulib quotearg's styles
// (ported whole in quoting.h, with the flavour-selected tty default that put
// `LESH_LS_G_FLAVOR` into the tree - see flavor.h), the letters `-N -Q -b`,
// `--show-control-chars` against `-q`, `QUOTING_STYLE`, and coreutils'
// alignment pad on the unquoted names of a partly-quoted block.
//
// #223 ADDED THE TIME STYLES: `--time-style` over ls.c's four named styles and
// the two-line `+FORMAT`, the `posix-` prefix, the `TIME_STYLE` variable,
// `--full-time`, and the birth clock - `--time=birth`/`creation` through
// `st_birthtimespec` here and `statx` on Linux. See `time_formats` and
// `birth_time_of` below.
//
// #224 ADDED THE COLOURS: `--color[=WHEN]` and `--hyperlink[=WHEN]`, LS_COLORS
// parsed VERBATIM (ls.c's parse_ls_color and get_funky_string, ported whole),
// the built-in palette gated by COLORTERM/TERM exactly as ls.c gates it, the
// OSC 8 file:// wrap, CLICOLOR/CLICOLOR_FORCE in both flavours, and `-G`
// itself - the letter whose meaning is the build's `kGFlavor` (flavor.h), which
// ended the "-G is deliberately absent" era this comment used to document. See
// `make_ls_spec` and the colour section below.
//
// #225 ADDED THE BSD/macOS LAYER, and its reference is the OTHER ls - apple
// file_cmds' `ls.c`/`print.c`, read at main and measured against `/bin/ls` on
// this machine: `LSCOLORS` as `resolve_palette`'s second parser (parsecolors'
// 11 fg/bg letter pairs translated into the SAME `_color` slots LS_COLORS
// fills), the long format's 11th mode column (`@` for xattrs, `+` for an ACL,
// file_cmds' precedence), and `-@`/`-e` printing the attributes and the ACL
// under the row. The FACTS are flavour-independent - a gnu-flavoured build
// shows them the moment it is asked - and only the palette DEFAULTS ever
// follow `kGFlavor`. Where an absence is visible from here it is argued where
// it happens rather than left to be discovered.
//
// What #165 shipped was `-a -l -1`, a byte-order sort and a space-wrapped
// listing that was not anybody's column layout. That was the right first move
// and the wrong place to stop: `ls` is the builtin a person types most, and the
// three letters it had are not the three a person types. This file is the XCU
// option set - `-ikqrs -glno -A -C -F -H -L -R -S -a -c -d -f -m -p -t -u -x -1`
// - plus the GNU layer #181's tickets have added. The lsd layer is #183 and is
// not guessed at here.
//
// THE BEHAVIOURAL REFERENCE IS coreutils' `ls.c`, read at master and MEASURED
// against the GNU coreutils 9.11 on this machine's PATH, and the divergences are
// down to one, argued where it happens (#225 RETIRED the other: "the mode
// string stops at `S`/`s`/`T`/`t`" was #180 calling the trailing `@`/`+` a
// GNU-only nicety, which the owner's GNU-vs-BSD table found to be exactly
// backwards - it is the BSD/macOS convention, and it lives in `print_long` and
// `gobble_bsd_facts` now):
//
//   - a character or block special file prints its SIZE, not `major, minor`.
//     The device macros live in different headers on Linux and Darwin, and the
//     field is not one POSIX makes `ls` print.
//
// A THIRD DIVERGENCE WAS RETIRED BY #220 and is recorded because a reader who
// remembers it will look for it. #180 made `-s` count 512-byte blocks "so that
// `-k` means something", on the argument that POSIX and every BSD say 512 and
// that coreutils' own `-k` is then a no-op. That argument was answered by the
// thing it left out: coreutils' block size is not a constant but a CHAIN -
// `-h`/`--si`/`--block-size`, then `LS_BLOCK_SIZE`, `BLOCK_SIZE`, `BLOCKSIZE`,
// then `POSIXLY_CORRECT ? 512 : 1024` - and `-k` is what OVERRIDES that chain,
// which is a real job on any machine whose environment sets one of the three.
// So the default is now coreutils' 1024, `POSIXLY_CORRECT=1 ls -s` is the 512
// POSIX asks for, and `-k` means what POSIX says it means everywhere the
// environment or `POSIXLY_CORRECT` would have said otherwise. The BSD flavour
// this file will grow (#181's ticket 7/7) is where a 512 default belongs, if it
// belongs anywhere.
//
// THE SHAPE, top to bottom: the options and the one table that reads them; a
// `fileinfo` and the arena its name lives in; the stat rule; the sort; the five
// formats; and `lister`, which owns the buffers all of that reuses and the
// directory queue `-R` drains.
//
// WHAT MAKES IT FAST, and these are requirements rather than notes - a builtin
// that forked `/bin/ls` would already be correct, so being cheaper is the whole
// reason this exists:
//
//   - ONE `fileinfo` VECTOR for the whole invocation, cleared between
//     directories rather than rebuilt, so a `-R` over a thousand directories
//     allocates for the largest of them once.
//   - ONE NAME ARENA per directory, also cleared and not freed. Entries hold
//     OFFSETS into it, never pointers, because the arena moves while it fills;
//     sorting moves the offsets and never a byte of name.
//   - `stat` ONLY WHEN SOMETHING READS IT. Plain `ls dir` into a pipe is one
//     `getdents` walk and a write, with no `stat` at all - which is
//     `gobble_file`'s rule and most of the reason this beats the fork.
//   - THE COLUMN SOLVER ALLOCATES NOTHING PER ATTEMPT. coreutils tries every
//     column count from the widest down and keeps a running line length for
//     each; the two vectors that hold those live on the lister and are resized,
//     not reallocated, per directory.
//
// THE LONG FORMAT IS AN ORDERED COLUMN LIST, and that is #183's constraint
// rather than this ticket's taste: lsd's `--blocks`/`--header` select which
// columns appear and in what order, so a printer written as a `printf` with
// eight conversions would have to be rewritten to gain them. `kColumnCount`
// cells per row, a width per column measured over the block, and an `order`
// the options fill in - so #183 adds an enumerator and a push, not a rewrite.

namespace lesh::leshnici::coreutils {

namespace {

// ---------------------------------------------------------------------------
// The options
// ---------------------------------------------------------------------------

// WHAT `ls` WRITES, and it is one field because the letters that choose it are a
// mode group: `-C -x -m -l` each store here and the last one wins, for the same
// reason `cd`'s `-L`/`-P` do.
//
// `undecided` IS A REAL STATE and not a placeholder: POSIX says the default is
// the multi-column form on a terminal and one name per line otherwise, so the
// answer is not knowable until the parse is over and `isatty` has been asked.
enum class layout : std::uint8_t {
	undecided,
	one_per_line,   // -1
	many_per_line,  // -C, filled DOWN the columns
	horizontal,     // -x, filled ACROSS
	comma,          // -m
	long_form,      // -l, and -n -g -o which are it with a column dropped
};

// `-a` and `-A`, last one wins. `-f` writes `all` as its companion.
enum class dot_files : std::uint8_t {
	hidden,      // the default: nothing beginning with `.`
	almost_all,  // -A: everything but `.` and `..`
	all,         // -a
};

// `-t -S -v -X -U -f --sort=WORD`, last one wins - one mode group (#221).
//
// `sort_given` RIDES ALONG AS A COMPANION on every row that writes here,
// because the DEFAULT is not always `name`: ls.c resolves an unset sort to the
// selected time when `-c`, `-u` or `--time=` was given outside the long format
// (see `resolve`), and "unset" is not a state this enum can spare a value for -
// coreutils spells it `sort_opt = -1` for the same reason.
enum class ordering : std::uint8_t {
	name,       // the default, by `strcoll_l` in the environment's locale (#218)
	time,       // -t
	size,       // -S
	version,    // -v: gnulib's filevercmp, see filevercmp.h
	extension,  // -X: the text from the last `.`, collated, then the name
	width,      // --sort=width: the printed name's display width, narrowest first
	none,       // -U, and -f which is -aU
};

// Which of the four times `-l` prints and `-t` sorts by. Three are POSIX's;
// `birth` is GNU's `--time=birth` (#223) and the one of the four a `struct
// stat` is not guaranteed to carry - see `birth_time_of` for what happens on
// the platform where it does not.
enum class time_field : std::uint8_t {
	modified,  // the default
	changed,   // -c
	accessed,  // -u
	birth,     // --time=birth, --time=creation
};

// `--indicator-style=WORD`, in coreutils' own order, which is also an order of
// increasing appetite: each style marks everything the one before it does.
enum class indicator : std::uint8_t {
	none,
	slash,      // -p, --indicator-style=slash
	file_type,  // --file-type, --indicator-style=file-type: -F without the `*`
	classify,   // -F, --classify, --indicator-style=classify
};

// `-L`, `-H`, and the default that is neither.
//
// `undecided` resolves to `never` when a `-d`, a `-F` or a long format made the
// LINK ITSELF the subject, and to `operand_directories` otherwise - which is
// coreutils' DEREF_COMMAND_LINE_SYMLINK_TO_DIR: `ls somelink` where the link
// points at a directory lists the directory, because that is what the person
// meant, while `ls -l somelink` describes the link, because that is what they
// asked.
enum class follow : std::uint8_t {
	undecided,
	never,
	operand_directories,  // the default: an operand symlink TO A DIRECTORY only
	operands,             // -H
	always,               // -L
};

// `-q`, whose POSIX default is on when the output is a terminal.
//
// THIS IS NOT THE QUOTING STYLE, and keeping them apart is #222's first fact:
// coreutils' `qmark_funny_chars` and its quoting style are independent stores,
// so `ls --quoting-style=literal` at a terminal STILL writes `?` for a tab
// (measured) - the substitution runs over the QUOTED bytes, it just finds
// nothing left to replace under an escaping style. `raw` is written by
// `--show-control-chars` and by `--zero` - coreutils' ZERO_OPTION writes
// `hide_control_chars_opt = false` outright rather than leaving it undecided,
// so `ls --zero` at a terminal prints a control byte as itself while
// `ls --zero -q` - the `-q` LATER, an ordinary last-one-wins group - puts the
// `?` back.
enum class control_chars : std::uint8_t {
	undecided,
	question_marks,  // -q, --hide-control-chars
	raw,             // --show-control-chars, and --zero's companion
};

// HOW A SIZE IS SPELLED (#220), and the three of them are a mode group for
// coreutils' own reason: `-h`, `--si` and `--block-size=SIZE` each write BOTH of
// its size variables outright, so the last one wins and none is derivable from
// the others. `ls -h --si` is `--si` and `ls --si -h` is `-h`, measured.
//
// `-k` IS DELIBERATELY NOT IN THIS GROUP, which is the surprising half of
// ls.c's block-size region and is not an accident there: coreutils asks whether
// ANY of the three was given (`if (! output_block_size)`) before it looks at
// `-k` or at the environment at all. So `ls -k -h` and `ls -h -k` are BOTH `-h`,
// which is the one place in this table where the order of two letters does not
// decide - and `-k` beats the environment, which is the job it does have.
//
// `unset` IS A REAL STATE for the same reason `layout::undecided` is: the answer
// is not knowable until the parse is over and the environment has been asked.
enum class size_style : std::uint8_t {
	unset,
	human,  // -h, --human-readable: powers of 1024, one decimal under ten
	si,     // --si: powers of 1000, and a lower-case `k` at the first of them
	sized,  // --block-size=SIZE
};

// `--color[=WHEN]` AND `--hyperlink[=WHEN]` (#224), coreutils' `when_type`
// with one state added on the front. ls.c resolves `auto` against `isatty`
// INSIDE decode_switches and keeps only a bool; here the answer lands in
// `resolve_colors`, where the terminal is asked anyway, and the raw WHEN is
// what the parse stores - same final answer, one fewer place that asks.
//
// `unset` IS A REAL STATE for `layout::undecided`'s reason: coreutils' default
// is simply off, but the owner decision on #181 honours CLICOLOR and
// CLICOLOR_FORCE in both flavours, and the environment may only speak where no
// option did - `ls --color=never` with CLICOLOR set stays plain, which is what
// an explicit word is for. `--zero` writes `never` here as a companion
// (ZERO_OPTION's `print_with_color = false`), an ordinary store a later
// `--color` takes back - `ls --zero --color=always` colours and NUL-terminates,
// measured.
enum class when : std::uint8_t {
	unset,
	never,
	always,
	automatic,  // at a terminal - what a bare CLICOLOR also means
};

// WHO CHOSE THE TIME STYLE (#223), because two options write ONE fact and the
// last must win: coreutils' `--full-time` is `format = long_format` plus
// `time_style_option = "full-iso"` - the SAME variable `--time-style` stores
// into - so `--time-style=iso --full-time` is full-iso and the reverse is iso,
// both measured. A `string_view` companion cannot say that (a pointer cannot be
// baked into a row's bytes at compile time), so the two rows share this enum
// instead and the view rides along: `flag` says read `ls_opts::time_style`,
// `full_time` says the style is the literal `full-iso`, and `none` is what
// sends `resolve` to `TIME_STYLE` off the shell and then to `locale`.
enum class time_style_source : std::uint8_t {
	none,
	flag,       // --time-style=STYLE: the style is `ls_opts::time_style`
	full_time,  // --full-time: the style is full-iso, whatever the view holds
};

struct ls_opts {
	layout shape = layout::undecided;
	// THE `-1` RULE, and it is the one letter here that is not last-one-wins.
	// coreutils says `-1 has no effect after -l`, so `ls -l -1` and `ls -1 -l`
	// are both the long form - but `ls -C -1` really is one per line. The letter
	// therefore records only that it was the LAST format letter seen, and the
	// long letters clear it by writing the shape they want; `resolve` below turns
	// the pair back into coreutils' single variable.
	bool one_last = false;
	dot_files visibility = dot_files::hidden;
	ordering sort_by = ordering::name;
	// A SORT WAS ASKED FOR BY NAME - coreutils' `0 <= sort_opt` (#221). Written
	// as a companion by every sort row, read once in `resolve`, where an unasked
	// sort may become the time sort. See `ordering` above.
	bool sort_given = false;
	time_field clock = time_field::modified;
	// A TIME WAS ASKED FOR BY NAME - coreutils' `explicit_time` (#221), the other
	// half of the same rule. `-c`, `-u` and `--time=` set it; `-t` does not,
	// because `-t` names a SORT and leaves the clock alone.
	bool explicit_time = false;
	indicator marks = indicator::none;
	follow links = follow::undecided;
	// THE STYLE AND THE `?`s ARE TWO FIELDS because they are coreutils' two
	// stores - see `control_chars` above. `undecided` on the style is what sends
	// `resolve` to `QUOTING_STYLE` and then to the flavour's tty default.
	quote_style quotes = quote_style::undecided;
	control_chars controls = control_chars::undecided;
	bool reverse = false;         // -r
	bool group_dirs = false;      // --group-directories-first
	bool recursive = false;       // -R
	bool immediate_dirs = false;  // -d
	bool numeric_ids = false;     // -n
	bool no_owner = false;        // -g
	bool no_group = false;        // -o
	bool inode = false;           // -i
	bool blocks = false;          // -s
	bool kibibytes = false;       // -k
	bool backups = false;         // -B: skip the names ending in `~`
	// The BSD pair (#225), file_cmds' `f_xattr` and `f_acl`: each is read ONLY
	// by the long format, exactly as apple ls reads them only in printlong - a
	// bare `ls -@` changes nothing, measured against /bin/ls.
	bool list_xattrs = false;  // -@: each xattr's name and size under the row
	bool list_acl = false;     // -e: the ACL under the row

	// `-h`, `--si` and `--block-size=SIZE`. The SIZE is a VIEW into argv and is
	// read after the parse, in `read_block_size`, because what it means is two
	// facts - a unit AND how the number wearing it is printed - and `args` stores
	// one field per row by construction.
	size_style sizes = size_style::unset;
	std::string_view block_size{};

	// `--time-style=STYLE` and `--full-time` (#223). The STYLE is a view for
	// `block_size`'s reason - `+FORMAT` is an arbitrary strftime string only
	// `resolve` can judge, and only under the long format, where coreutils judges
	// it too: `ls --time-style=bogus` without `-l` exits 0, measured.
	std::string_view time_style{};
	time_style_source style_from = time_style_source::none;

	// `--color[=WHEN]` and `--hyperlink[=WHEN]` (#224) - and, in the bsd
	// flavour, `-G`, which writes `automatic` here. See `when` above for why
	// `unset` exists and `resolve_colors` for what it falls back to.
	when color = when::unset;
	when hyperlink = when::unset;

	// WHAT IS NOT LISTED, as views into argv. coreutils accumulates these into two
	// linked lists it mallocs a node per pattern for; the pattern text is argv's
	// either way, so a sink and a vector the lister already owns is the same
	// bookkeeping without the allocations. `--hide` is the one `-a` and `-A` turn
	// off, which is the whole reason the two lists are not one.
	args::view_sink ignores{};  // -I, --ignore=PAT
	args::view_sink hides{};    // --hide=PAT

	// `-w`/`-T`, each with the bool that says the flag was there at all. A
	// sentinel would not do for either: `-w 0` means NO LIMIT and `-T 0` means
	// SPACES ONLY, so zero is an answer rather than an absence.
	std::size_t line_width = 0;
	bool width_given = false;
	std::size_t tab_stop = 0;
	bool tab_given = false;

	// `--zero`'s terminator. A `char` rather than a bool because it is what the
	// printers write, and coreutils calls it `eolbyte` for the same reason.
	char eol = '\n';
};

// ---------------------------------------------------------------------------
// The words the long options spell their arguments with
// ---------------------------------------------------------------------------
//
// coreutils' parallel arrays, as `args::word_choice` sets. The duplicates are
// its own and are not redundancy: `verbose` and `long` are two spellings of one
// format, and argmatch's ambiguity rule reads the VALUES, so `--format=l` is
// `long` and `--time=a` is fine while `--time=c` is not. See args.h.

constexpr std::array<args::word_choice, 7> kFormatWords{{
	args::word("verbose", layout::long_form),
	args::word("long", layout::long_form),
	args::word("commas", layout::comma),
	args::word("horizontal", layout::horizontal),
	args::word("across", layout::horizontal),
	args::word("vertical", layout::many_per_line),
	args::word("single-column", layout::one_per_line),
}};

// BIRTH ARRIVED WITH #223 and made `--time=c` AMBIGUOUS, exactly as the note
// that stood here predicted: `creation` is the other word beginning with a `c`
// and it names a different time, so argmatch's value rule refuses the prefix
// where it used to accept it - coreutils' own answer, and the right shape of
// change: a spelling that was accepted and is now refused, never one that
// quietly started meaning the wrong time. `--time=ct` is still one word.
constexpr std::array<args::word_choice, 9> kTimeWords{{
	args::word("atime", time_field::accessed),
	args::word("access", time_field::accessed),
	args::word("use", time_field::accessed),
	args::word("ctime", time_field::changed),
	args::word("status", time_field::changed),
	args::word("mtime", time_field::modified),
	args::word("modification", time_field::modified),
	args::word("birth", time_field::birth),
	args::word("creation", time_field::birth),
}};

constexpr std::array<args::word_choice, 4> kIndicatorWords{{
	args::word("none", indicator::none),
	args::word("slash", indicator::slash),
	args::word("file-type", indicator::file_type),
	args::word("classify", indicator::classify),
}};

// coreutils' `when_args`, in its order: three spellings per answer, the extra
// six kept "for compatibility with another color-ls version" (its own comment).
// Argmatch's value rule earns its keep here - `--color=n` is three matches with
// ONE value and is accepted, where a count rule would call it ambiguous;
// `--color=f` is `force`, measured.
constexpr std::array<args::word_choice, 9> kWhenWords{{
	args::word("always", when::always),
	args::word("yes", when::always),
	args::word("force", when::always),
	args::word("never", when::never),
	args::word("no", when::never),
	args::word("none", when::never),
	args::word("auto", when::automatic),
	args::word("tty", when::automatic),
	args::word("if-tty", when::automatic),
}};

// coreutils' `quoting_style_args`, in its order, minus `c-maybe` (#222) - see
// quoting.h for why that word is refused rather than guessed at. The prefix
// grammar is argmatch's again: `--quoting-style=shell` is exact, `shell-e` and
// `l` are ambiguous, `cl` is `clocale` - and losing `c-maybe` makes `c-` an
// unknown word here where coreutils accepts it, the refused-now shape.
//
// kQuotingEnvWords BELOW IS THE SAME LIST AGAIN, as pairs, because
// `QUOTING_STYLE` is matched AFTER the parse (resolve reads it off the shell)
// and `word_choice` bakes its value into bytes only `args` can apply. The two
// tables must stay in step, which is what the adjacent declaration is for.
constexpr std::array<args::word_choice, 9> kQuotingWords{{
	args::word("literal", quote_style::literal),
	args::word("shell", quote_style::shell),
	args::word("shell-always", quote_style::shell_always),
	args::word("shell-escape", quote_style::shell_escape),
	args::word("shell-escape-always", quote_style::shell_escape_always),
	args::word("c", quote_style::c),
	args::word("escape", quote_style::escape),
	args::word("locale", quote_style::locale),
	args::word("clocale", quote_style::clocale),
}};

struct quoting_env_word {
	std::string_view text;
	quote_style value;
};
constexpr std::array<quoting_env_word, 9> kQuotingEnvWords{{
	{"literal", quote_style::literal},
	{"shell", quote_style::shell},
	{"shell-always", quote_style::shell_always},
	{"shell-escape", quote_style::shell_escape},
	{"shell-escape-always", quote_style::shell_escape_always},
	{"c", quote_style::c},
	{"escape", quote_style::escape},
	{"locale", quote_style::locale},
	{"clocale", quote_style::clocale},
}};

// argmatch over the environment's word: exact match first, then a prefix that
// is unique BY VALUE - `shell-escape-a` names one style even though it prefixes
// nothing else, and `use`-style value collapses do not arise in this list but
// the rule is the parser's and the two must agree. An unmatched or ambiguous
// word answers `undecided`, and QUIETLY: coreutils warns about a bogus
// QUOTING_STYLE where this shell says nothing, for `terminal_width`'s reason
// about COLUMNS - a diagnostic on every `ls` of a session whose environment is
// junk is worse than the default it falls back to, and the three environment
// readers in this file have to answer the same way or the set reads as an
// accident. (The same quiet swallows `QUOTING_STYLE=c-maybe`, which coreutils
// would honour; the word is refused wherever it is spelled.)
[[nodiscard]] quote_style match_quoting_word(std::string_view text) noexcept {
	if (text.empty())
		return quote_style::undecided;
	quote_style found = quote_style::undecided;
	for (const quoting_env_word& word : kQuotingEnvWords) {
		if (word.text == text)
			return word.value;
		if (word.text.size() > text.size() && word.text.substr(0, text.size()) == text) {
			if (found != quote_style::undecided && found != word.value)
				return quote_style::undecided;  // ambiguous
			found = word.value;
		}
	}
	return found;
}

// coreutils' `sort_args`, in its order (#221). Every word here is also a
// letter's meaning except `width`, which has no letter anywhere. Argmatch's
// value rule does the interesting work again: `--sort=n` is refused because
// `none` and `name` disagree, while `--sort=na` and `--sort=no` are each one
// word exactly - the same shape `--time=a` versus `--time=c` has above.
constexpr std::array<args::word_choice, 7> kSortWords{{
	args::word("none", ordering::none),
	args::word("size", ordering::size),
	args::word("time", ordering::time),
	args::word("version", ordering::version),
	args::word("extension", ordering::extension),
	args::word("name", ordering::name),
	args::word("width", ordering::width),
}};

// THE TABLE, in POSIX's own order so it can be read against XCU `ls` line by
// line. Three shapes appear in it and they are worth naming:
//
//   - a plain bool (`-r`, `-R`, `-d`, ...): the letter is the fact.
//   - a mode group (`-a`/`-A`, `-p`/`-F`, `-t`/`-S`, `-c`/`-u`, `-L`/`-H`, and
//     the format letters): several rows, one field, last one wins for free.
//   - a letter that is TWO facts, spelled with `.also(...)`: `-n` is the long
//     format AND numeric ids, `-f` is unsorted AND `-a`. See args.h's `also`
//     for why that is a field of the row rather than a second row.
//
// The format letters other than `-1` clear `one_last` as their companion, which
// is the whole of the `-1` rule; `-n`, `-g` and `-o` spend their companion on
// their own modifier instead, and do not need to clear it - a `-1` after one of
// them leaves the shape long, and `resolve` looks at the shape first.
//
// THE ROW CHOSEN AT BUILD TIME (#224), the shape the note here always promised:
// `-G` has to be GNU's `--no-group` or BSD's colour switch and cannot be both,
// so the table is now `make_ls_spec<F>()` - one variadic call with the `-G` row
// selected by `g_row<F>()` - and `kLs` is the build flavour's instantiation.
// BOTH flavours compile and are asserted in one test binary (flavor.h's rule;
// `probe_ls_g` at the bottom of this file is the tests' way in), which is what
// keeps the un-shipped flavour from rotting on a machine that only builds one.
//
// THE LONG NAMES ARE COREUTILS' OWN (#219), taken from its `long_options[]` and
// not invented: a letter gets the name coreutils gives it or no name at all, so
// `-p` has none (coreutils spells it `--indicator-style=slash`) and neither do
// `-C -S -c -f -g -l -m -o -t -u -x -1`. Some rows are LONG-ONLY, exactly as
// coreutils declares them - `--format`, `--full-time`, `--time`, `--time-style`,
// `--indicator-style`, `--hide`, `--color`, `--hyperlink`,
// `--file-type`, `--no-group`, `--quoting-style`, `--show-control-chars`,
// `--zero` and
// `--dereference-command-line-symlink-to-dir` have no short spelling, and
// inventing one would be a letter `ls` could never take back. `--no-group`
// stays long-only in BOTH flavours - it is the gnu `-G`'s long name, and the
// bsd build still needs the column droppable by SOME spelling.

// THE `-G` ROW (#224; owner decision on #181, 2026-08-27, refined 2026-09-01).
// One letter, two systems, two meanings: GNU coreutils' case 'G' is
// `print_group = false`, and BSD ls's case 'G' is "colour when the output is a
// terminal" (apple file_cmds sets CLICOLOR and COLORFLAG_AUTO - the owner
// decision spells it "--color=auto", and `when::automatic` is exactly that
// store, so `-G --color=never` and `--color=never -G` are an ordinary mode
// group). The HELP TEXT names the flavour, which is what makes
// `write_usage` say which binary this is - the ticket's `--help` requirement.
template <g_flavor F>
[[nodiscard]] consteval auto g_row() {
	if constexpr (F == g_flavor::gnu) {
		return args::option{'G', args::field<&ls_opts::no_group>}
			.help("leave the group column out of the long format "
			      "(this build's -G is the GNU flavour)");
	} else {
		return args::option{'G', args::field<&ls_opts::color>, when::automatic}
			.help("colour the listing when the output is a terminal "
			      "(this build's -G is the BSD flavour)");
	}
}

template <g_flavor F>
[[nodiscard]] consteval auto make_ls_spec() {
	return args::spec<ls_opts>(
	args::option{'A', "almost-all", args::field<&ls_opts::visibility>, dot_files::almost_all}
		.help("list all entries except `.` and `..`"),
	args::option{'B', "ignore-backups", args::field<&ls_opts::backups>}
		.help("do not list the names ending in `~`"),
	args::option{'C', args::field<&ls_opts::shape>, layout::many_per_line}
		.also(args::field<&ls_opts::one_last>, false)
		.help("write multi-column output, filling the columns downwards"),
	args::option{'F', "classify", args::field<&ls_opts::marks>, indicator::classify}
		.help("append `/`, `*`, `@`, `|` or `=` to name a file's type"),
	// The flavour-selected letter - see g_row above.
	g_row<F>(),
	args::option{'H', "dereference-command-line", args::field<&ls_opts::links>, follow::operands}
		.help("follow a symbolic link named as an operand"),
	args::option{'I', "ignore", args::field<&ls_opts::ignores>, args::value("PATTERN")}
		.help("do not list any name matching the shell pattern"),
	args::option{'L', "dereference", args::field<&ls_opts::links>, follow::always}
		.help("follow every symbolic link"),
	args::option{'N', "literal", args::field<&ls_opts::quotes>, quote_style::literal}
		.help("write names without quoting"),
	args::option{'Q', "quote-name", args::field<&ls_opts::quotes>, quote_style::c}
		.help("write names in double quotes, with C escapes"),
	args::option{'R', "recursive", args::field<&ls_opts::recursive>}
		.help("list every subdirectory encountered, recursively"),
	args::option{'S', args::field<&ls_opts::sort_by>, ordering::size}
		.also(args::field<&ls_opts::sort_given>)
		.help("sort by size, largest first"),
	args::option{'T', "tabsize", args::field<&ls_opts::tab_stop>, args::value("COLS")}
		.also(args::field<&ls_opts::tab_given>)
		.help("assume a tab stop every COLS columns rather than every 8"),
	// `-U` IS `-f` WITHOUT THE `-a` (#221): coreutils' case 'U' writes
	// `sort_opt = sort_none` and nothing else, so the dot files stay governed by
	// whatever `-a`/`-A` said. The letter is GNU's and BSD's alike, and it is the
	// short spelling `--sort=none` names.
	args::option{'U', args::field<&ls_opts::sort_by>, ordering::none}
		.also(args::field<&ls_opts::sort_given>)
		.help("do not sort; list the entries in the directory's own order"),
	args::option{'X', args::field<&ls_opts::sort_by>, ordering::extension}
		.also(args::field<&ls_opts::sort_given>)
		.help("sort by extension - the text from the last dot - then by name"),
	args::option{'a', "all", args::field<&ls_opts::visibility>, dot_files::all}
		.help("list entries whose names begin with a dot"),
	args::option{'b', "escape", args::field<&ls_opts::quotes>, quote_style::escape}
		.help("write C escapes for spaces and nongraphic characters"),
	args::option{'c', args::field<&ls_opts::clock>, time_field::changed}
		.also(args::field<&ls_opts::explicit_time>)
		.help("use the status change time for sorting and for the long format"),
	args::option{'d', "directory", args::field<&ls_opts::immediate_dirs>}
		.help("list a directory operand itself rather than its contents"),
	// `-e` and `-@` (#225) are apple file_cmds' letters, short-only exactly as
	// it declares them - inventing long names for another system's letters would
	// be names `ls` could never take back. Both flavours carry them: the facts
	// they print are the filesystem's, not a flavour's.
	args::option{'e', args::field<&ls_opts::list_acl>}
		.help("with -l, write each file's ACL on the lines under its row"),
	args::option{'f', args::field<&ls_opts::sort_by>, ordering::none}
		.also(args::field<&ls_opts::visibility>, dot_files::all)
		.also(args::field<&ls_opts::sort_given>)
		.help("do not sort, and list the dot files; the same as -a -U"),
	args::option{'g', args::field<&ls_opts::shape>, layout::long_form}
		.also(args::field<&ls_opts::no_owner>)
		.help("the long format without the owner column"),
	args::option{'h', "human-readable", args::field<&ls_opts::sizes>, size_style::human}
		.help("write sizes in powers of 1024, as 1.0K, 234M or 2.1G"),
	args::option{'i', "inode", args::field<&ls_opts::inode>}
		.help("write each file's serial number"),
	args::option{'k', "kibibytes", args::field<&ls_opts::kibibytes>}
		.help("count blocks in 1024 bytes rather than 512"),
	args::option{'l', args::field<&ls_opts::shape>, layout::long_form}
		.also(args::field<&ls_opts::one_last>, false)
		.help("write the long form: mode, links, owner, group, size and time"),
	args::option{'m', args::field<&ls_opts::shape>, layout::comma}
		.also(args::field<&ls_opts::one_last>, false)
		.help("write the names as a comma-separated list"),
	args::option{'n', "numeric-uid-gid", args::field<&ls_opts::shape>, layout::long_form}
		.also(args::field<&ls_opts::numeric_ids>)
		.help("the long format with numeric user and group ids"),
	args::option{'o', args::field<&ls_opts::shape>, layout::long_form}
		.also(args::field<&ls_opts::no_group>)
		.help("the long format without the group column"),
	args::option{'p', args::field<&ls_opts::marks>, indicator::slash}
		.help("append `/` to a directory's name"),
	args::option{'q', "hide-control-chars", args::field<&ls_opts::controls>,
	             control_chars::question_marks}
		.help("write a `?` for each control character in a name"),
	args::option{'r', "reverse", args::field<&ls_opts::reverse>}
		.help("reverse whichever order is in force"),
	args::option{'s', "size", args::field<&ls_opts::blocks>}
		.help("write the number of blocks each file uses"),
	args::option{'t', args::field<&ls_opts::sort_by>, ordering::time}
		.also(args::field<&ls_opts::sort_given>)
		.help("sort by time, newest first"),
	args::option{'u', args::field<&ls_opts::clock>, time_field::accessed}
		.also(args::field<&ls_opts::explicit_time>)
		.help("use the access time for sorting and for the long format"),
	args::option{'v', args::field<&ls_opts::sort_by>, ordering::version}
		.also(args::field<&ls_opts::sort_given>)
		.help("sort by version: digit runs numerically, so a2 comes before a10"),
	args::option{'w', "width", args::field<&ls_opts::line_width>, args::value("COLS")}
		.also(args::field<&ls_opts::width_given>)
		.help("assume the output is COLS columns wide; 0 is no limit"),
	args::option{'x', args::field<&ls_opts::shape>, layout::horizontal}
		.also(args::field<&ls_opts::one_last>, false)
		.help("write multi-column output, filling the rows across"),
	args::option{'1', args::field<&ls_opts::one_last>}
		.help("write one name per line"),
	// The letter that made args' validator learn one exception to XBD Guideline
	// 3 - see `option_letter` in args.h. `-e`'s comment above says why it is
	// short-only and in both flavours.
	args::option{'@', args::field<&ls_opts::list_xattrs>}
		.help("with -l, write each extended attribute's name and size under its row"),
	// --- the long-only rows -------------------------------------------------
	// `--block-size` IS TWO FACTS IN ONE WORD, and the second is a companion:
	// the SIZE lands in a view for `read_block_size` to read after the parse, and
	// the row's presence lands in the mode group so that `-h` and `--si` can take
	// it back. coreutils gets both from one store because its `human_options`
	// writes two C globals; here the parse writes one field per row and the
	// resolution happens in `lister::resolve`, which is where the environment is
	// asked anyway.
	args::option{'\0', "block-size", args::field<&ls_opts::block_size>, args::value("SIZE")}
		.also(args::field<&ls_opts::sizes>, size_style::sized)
		.help("write sizes in units of SIZE: a number, a suffix, human-readable or si"),
	// `--color[=WHEN]` (#224). The argument is OPTIONAL and a bare `--color` is
	// `--color=always`, coreutils' own reading - which is what put
	// `arg::optional` into args: `ls --color x` must list `x`, never eat it.
	args::option{'\0', "color", args::field<&ls_opts::color>,
	             args::from_words(kWhenWords, "WHEN"), when::always}
		.help("colour the listing: always, never, or auto - only at a terminal"),
	args::option{'\0', "dereference-command-line-symlink-to-dir",
	             args::field<&ls_opts::links>, follow::operand_directories}
		.help("follow an operand symlink only where it names a directory"),
	args::option{'\0', "file-type", args::field<&ls_opts::marks>, indicator::file_type}
		.help("append an indicator, but never the `*` that -F puts on an executable"),
	args::option{'\0', "format", args::field<&ls_opts::shape>, args::from_words(kFormatWords)}
		.also(args::field<&ls_opts::one_last>, false)
		.help("across, commas, horizontal, long, single-column, verbose or vertical"),
	// `--full-time` IS TWO STORES, coreutils' own: the long format, and the
	// full-iso style written into the SAME fact `--time-style` writes - which is
	// `time_style_source` above, and why the second companion is the enum and
	// not a view.
	args::option{'\0', "full-time", args::field<&ls_opts::shape>, layout::long_form}
		.also(args::field<&ls_opts::one_last>, false)
		.also(args::field<&ls_opts::style_from>, time_style_source::full_time)
		.help("the long format with full-iso dates; -l --time-style=full-iso"),
	args::option{'\0', "group-directories-first", args::field<&ls_opts::group_dirs>}
		.help("list the directories ahead of the files, inside whichever sort is on"),
	args::option{'\0', "hide", args::field<&ls_opts::hides>, args::value("PATTERN")}
		.help("like --ignore, except that -a or -A turns it off again"),
	// `--hyperlink[=WHEN]` (#224): OSC 8, `file://` and the host's name, so a
	// terminal that understands the sequence makes every name clickable. The
	// same optional-WHEN grammar as --color, and independent of it.
	args::option{'\0', "hyperlink", args::field<&ls_opts::hyperlink>,
	             args::from_words(kWhenWords, "WHEN"), when::always}
		.help("wrap each name in a file:// hyperlink: always, never or auto"),
	args::option{'\0', "indicator-style", args::field<&ls_opts::marks>,
	             args::from_words(kIndicatorWords)}
		.help("none, slash, file-type or classify"),
	args::option{'\0', "no-group", args::field<&ls_opts::no_group>}
		.help("leave the group column out of the long format"),
	args::option{'\0', "quoting-style", args::field<&ls_opts::quotes>,
	             args::from_words(kQuotingWords)}
		.help("literal, shell, shell-always, shell-escape, shell-escape-always, "
		      "c, escape, locale or clocale"),
	args::option{'\0', "show-control-chars", args::field<&ls_opts::controls>,
	             control_chars::raw}
		.help("write control characters in names as themselves"),
	args::option{'\0', "si", args::field<&ls_opts::sizes>, size_style::si}
		.help("like -h, but in powers of 1000 rather than 1024"),
	args::option{'\0', "sort", args::field<&ls_opts::sort_by>, args::from_words(kSortWords)}
		.also(args::field<&ls_opts::sort_given>)
		.help("none, size, time, version, extension, name or width"),
	args::option{'\0', "time", args::field<&ls_opts::clock>, args::from_words(kTimeWords)}
		.also(args::field<&ls_opts::explicit_time>)
		.help("access, atime, birth, creation, ctime, modification, mtime, status or use"),
	args::option{'\0', "time-style", args::field<&ls_opts::time_style>, args::value("STYLE")}
		.also(args::field<&ls_opts::style_from>, time_style_source::flag)
		.help("full-iso, long-iso, iso, locale or +FORMAT, for the long format's dates"),
	// `--zero` IS FIVE FACTS, which is why args grew a fourth companion (#224,
	// after #219 earned the second and #222 the third). coreutils' ZERO_OPTION
	// sets the terminator, applies `-1`'s rule verbatim - "one per line unless
	// the format is already long" - turns the `?` substitution off, writes the
	// quoting style to literal AND writes `print_with_color = false`, the last
	// of which was owed to this ticket. Each is an ordinary store, so a later
	// `-C`, `-q`, `--quoting-style` or `--color` takes its own fact back and
	// leaves the others - `ls --zero --color=always` colours between the NULs
	// and `ls --color=always --zero` is plain, both measured.
	args::option{'\0', "zero", args::field<&ls_opts::eol>, '\0'}
		.also(args::field<&ls_opts::one_last>, true)
		.also(args::field<&ls_opts::controls>, control_chars::raw)
		.also(args::field<&ls_opts::quotes>, quote_style::literal)
		.also(args::field<&ls_opts::color>, when::never)
		.help("end each output line with NUL rather than a newline"));
}

// The build's own table. Everything below parses with THIS one; the other
// flavour's instantiation lives in `probe_ls_g` at the bottom of the file,
// where the tests assert both meanings of `-G` in one binary.
inline constexpr auto kLs = make_ls_spec<kGFlavor>();

// ---------------------------------------------------------------------------
// An entry
// ---------------------------------------------------------------------------

// coreutils' `fileinfo`. The name is an OFFSET rather than a pointer because the
// arena that holds it reallocates while the directory fills, and a vector of
// these gets sorted afterwards - so the offsets travel and the bytes do not.
//
// `struct stat` is stored BY VALUE and not by pointer. It is 144 bytes on both
// platforms and that makes the vector big, which is the trade: a directory of
// ten thousand entries costs about two megabytes of one contiguous block that is
// reused for the next directory, against ten thousand allocations that are not.
struct fileinfo {
	std::size_t name_at = 0;  // into the arena; NUL-terminated there, for strcoll_l
	std::size_t name_size = 0;
	std::size_t link_at = 0;  // the symlink's target, when the long format wants it
	std::size_t link_size = 0;
	bool has_link = false;
	struct stat st {};
	// `st` WAS ASKED FOR AND ANSWERED. False covers both "nobody asked" and "the
	// filesystem refused", and one flag is enough because every reader of `st` is
	// in a format that asked: `needs_stat` is what makes the two cases the same.
	bool stat_ok = false;
	bool is_dir = false;  // per whichever stat was taken
	mode_t link_mode = 0;      // the TARGET's mode, for `-l -F`
	bool link_mode_ok = false;
	std::size_t width = 0;  // the printed name's display width, indicator included
	// THE QUOTE PASS REWROTE THIS NAME (#222) - outer quotes or escapes. Read by
	// the alignment pad: in a block where SOME name got quotes, the ones that did
	// not are printed one space later so the first columns of the names line up,
	// which is coreutils' align_variable_outer_quotes. Recorded at `measure` time
	// because that is the one place the quote pass has already run per entry.
	bool quoted = false;
	// The `-i` and `-s` cells' widths, measured once at gobble time. The column
	// solver reads them once per entry PER CANDIDATE column count, so anything
	// that formatted a number in there would be the one allocation in this file
	// that scales with the square of the terminal's width.
	std::size_t inode_digits = 0;
	std::size_t block_digits = 0;
	// `--hyperlink`'s canonical absolute path (#224), in the arena like the name
	// and the link target. RAW bytes - the %-escaping happens as the URI is
	// written, so the arena holds the path once and no escaped copy.
	std::size_t hyper_at = 0;
	std::size_t hyper_size = 0;
	bool has_hyper = false;
	// THE BSD FACTS (#225), gathered in `gobble_bsd_facts` only under the long
	// format. `mode_marker` is the 11th mode column - `'@'` for extended
	// attributes, `'+'` for an ACL that says more than the mode, `'\0'` for
	// neither, with file_cmds' precedence: `@` wins when a file has both. The
	// offsets follow the arena rule above: `-@`'s name list (NUL-separated, as
	// `listxattr` hands it over) and `-e`'s `acl_to_text` bytes live in the
	// arena, and the per-name sizes in the lister's `_xattr_sizes` - a member
	// vector for the same reason the arena is one, so a sorted entry carries
	// offsets and no pointers.
	char mode_marker = '\0';
	std::size_t xattr_at = 0;
	std::size_t xattr_bytes = 0;
	std::size_t xattr_sizes_at = 0;
	std::size_t xattr_count = 0;
	std::size_t acl_at = 0;
	std::size_t acl_size = 0;
};

// The long format's columns, named and ordered. #183 selects a subset of these
// and reorders them; today the options choose which are present and the order is
// POSIX's, which is why the printer walks a list instead of holding a format
// string.
enum class column : std::uint8_t {
	inode,
	blocks,
	permissions,
	links,
	owner,
	group,
	size,
	date,
	name,
};
inline constexpr std::size_t kColumnCount = 9;

// Which way a column pads. Fixed per column and not per utility, because it is a
// property of what the column HOLDS: a number reads right-aligned and a name
// reads left-aligned, in every `ls` anyone has written.
constexpr bool kRightAligned[kColumnCount] = {
	true,   // inode
	true,   // blocks
	false,  // permissions
	true,   // links
	false,  // owner
	false,  // group
	true,   // size
	false,  // date
	false,  // name
};

// One row's rendered cells, as offsets into the block's text arena for the same
// reason the names are.
struct long_row {
	std::array<std::size_t, kColumnCount> at{};
	std::array<std::size_t, kColumnCount> size{};
};

// ---------------------------------------------------------------------------
// Small formatting pieces
// ---------------------------------------------------------------------------

// A number into a caller's buffer, because every one of these is written per
// entry and a `std::string` per cell is the allocation this file exists to not
// make. 24 bytes holds any 64-bit value with its sign and its terminator.
using number_buffer = char[24];

[[nodiscard]] std::string_view unsigned_text(std::uintmax_t value, number_buffer& buffer) noexcept {
	const int written = std::snprintf(buffer, sizeof(number_buffer), "%llu",
	                                  static_cast<unsigned long long>(value));
	return written < 0 ? std::string_view{}
	                   : std::string_view{buffer, static_cast<std::size_t>(written)};
}

// The signed twin, for the one signed number the long format can print: a
// timestamp no format will render falls back to its raw seconds (#223, ls.c's
// `timetostr` path), and seconds before the epoch are negative.
[[nodiscard]] std::string_view signed_text(std::intmax_t value, number_buffer& buffer) noexcept {
	const int written =
		std::snprintf(buffer, sizeof(number_buffer), "%lld", static_cast<long long>(value));
	return written < 0 ? std::string_view{}
	                   : std::string_view{buffer, static_cast<std::size_t>(written)};
}

// `drwxr-xr-x`. Written into a caller's buffer because it is called once per
// entry and a returned `std::string` per row is the allocation this file can
// most easily avoid.
void mode_string(mode_t mode, char out[11]) noexcept {
	out[0] = S_ISDIR(mode)  ? 'd'
	       : S_ISLNK(mode)  ? 'l'
	       : S_ISCHR(mode)  ? 'c'
	       : S_ISBLK(mode)  ? 'b'
	       : S_ISFIFO(mode) ? 'p'
	       : S_ISSOCK(mode) ? 's'
	                        : '-';
	static constexpr mode_t bits[9] = {S_IRUSR, S_IWUSR, S_IXUSR,
	                                   S_IRGRP, S_IWGRP, S_IXGRP,
	                                   S_IROTH, S_IWOTH, S_IXOTH};
	static constexpr char letters[9] = {'r', 'w', 'x', 'r', 'w', 'x', 'r', 'w', 'x'};
	for (int i = 0; i < 9; ++i)
		out[i + 1] = (mode & bits[i]) != 0 ? letters[i] : '-';
	// setuid, setgid and the sticky bit overwrite the execute column they modify,
	// which is what every `ls` does and what makes `rws` readable at a glance.
	if ((mode & S_ISUID) != 0)
		out[3] = (mode & S_IXUSR) != 0 ? 's' : 'S';
	if ((mode & S_ISGID) != 0)
		out[6] = (mode & S_IXGRP) != 0 ? 's' : 'S';
	if ((mode & S_ISVTX) != 0)
		out[9] = (mode & S_IXOTH) != 0 ? 't' : 'T';
	out[10] = '\0';
}

// The owner's name, or the number when there is none. The passwd and group
// databases are looked up per entry and not cached: a directory listing is
// bounded by what a person will read, and `getpwuid` is already cached by libc.
void owner_name(uid_t uid, std::string& into) {
	number_buffer buffer;
	if (const struct passwd* pw = ::getpwuid(uid); pw != nullptr && pw->pw_name != nullptr)
		into.assign(pw->pw_name);
	else
		into.assign(unsigned_text(uid, buffer));
}

void group_name(gid_t gid, std::string& into) {
	number_buffer buffer;
	if (const struct group* gr = ::getgrgid(gid); gr != nullptr && gr->gr_name != nullptr)
		into.assign(gr->gr_name);
	else
		into.assign(unsigned_text(gid, buffer));
}

// WHAT `st_blocks` COUNTS. POSIX leaves the unit implementation-defined and both
// platforms this builds for answer 512, which is also what coreutils compiles in
// as `ST_NBLOCKSIZE`. Naming it here is what makes `-k` a division rather than a
// magic number two places have to agree on.
inline constexpr std::uintmax_t kStatBlockSize = 512;

// ---------------------------------------------------------------------------
// Sizes, as gnulib's `human.c` writes them (#220)
// ---------------------------------------------------------------------------

// WHAT A SIZE CELL IS: a count, a unit to divide it by, and whether the quotient
// carries a letter naming the power it is in. coreutils spells this as an `int`
// of `human_readable` option bits plus a `uintmax_t` block size, and passes the
// PAIR everywhere; the bits `ls` can actually set are these four, so they are
// four bools rather than a mask nobody can read at a call site.
//
// THERE ARE TWO OF THESE PER LISTING and that is not redundancy - see
// `lister::resolve`. The `-s` column, the `total` line and the `-l` SIZE column
// do not always agree, because `BLOCKSIZE` reaches the first two and not the
// third, and `-k` reaches the first two and never the third.
struct size_format {
	std::uintmax_t unit = 1;   // human.c's to_block_size
	bool autoscale = false;    // human_autoscale: the power is picked from the value
	bool letter = false;       // human_SI: append the power's letter
	bool base_1024 = false;    // human_base_1024: powers of 1024 rather than 1000
	bool byte_suffix = false;  // human_B: a trailing `B`, or `iB` at base 1024
};

// coreutils' `power_letter`, index = exponent. Index 0 is never read: an exponent
// of zero prints no letter at all. `K` and not `k` for the 1024 family, and the
// lower-case `k` at base 1000 is written at the one call site that knows.
constexpr char kPowerLetters[] = {'\0', 'K', 'M', 'G', 'T', 'P', 'E', 'Z', 'Y', 'R', 'Q'};
inline constexpr int kMaxExponent = static_cast<int>(sizeof(kPowerLetters)) - 1;

// A size cell's scratch, on the caller's stack for the reason `number_buffer` is:
// this is written once per entry per listing and a `std::string` per cell is the
// allocation this file exists to not make. The bound is the widest thing
// `human_size` can produce - the digits of a 128-bit intermediate (39), a decimal
// point, a tenth, the three bytes of `KiB` and a terminator - which is 45, so 48.
using size_buffer = char[48];

// gnulib's `human_readable`, ported to the one rounding mode `ls` asks for.
//
// `count` IS IN UNITS OF `from` BYTES and the answer is in units of `how.unit`:
// the blocks column passes `st_blocks` with a `from` of 512, and the size column
// passes `st_size` with a `from` of 1. Those two are coreutils' two call shapes
// and there is no third.
//
// CEILING, ALWAYS. `human_readable`'s rounding is a mode and `ls` never passes
// one, and `human_ceiling` is the enumerator whose value is ZERO - so the mode
// `ls` gets is the ceiling, and "a block half used is a block used" is a
// consequence of a default rather than a choice anyone wrote down. Everything
// here that reads `rounding` is that ceiling; the round-to-nearest arms of
// human.c's conditionals are simply not ported, which is why the examples in
// human.c's own header comment (8500 -> 8.3) do NOT describe `ls`, which answers
// 8.4K for the same file.
//
// ONE DECIMAL UNDER TEN, and the ".0" is kept: `human_suppress_point_zero` is
// another bit `ls` never sets, so a file of exactly 1024 bytes is `1.0K` and not
// `1K`. The decimal point is `.` because the shell never calls `setlocale`;
// coreutils takes it from `localeconv`, which under `LC_ALL=C` is the same byte.
//
// THE ARITHMETIC IS EXACT, in 128 bits, where coreutils has three paths. Its two
// integer paths cover `to <= from` with `from % to == 0` and `to > from` with
// `to % from == 0`, and everything else - `--block-size=KB` against a 512-byte
// block, say - falls back to `long double`, which its own comment admits "can
// yield answers that are slightly off" and which on this machine is a 53-bit
// double. Multiplying `count` by `from` first and dividing once covers all three
// with one expression: on both of coreutils' integer paths it is algebraically
// the same computation (substitute `to = from * divisor` and the tenths and the
// rounding fall out identically), and on the third it is the answer the floating
// point was approximating.
[[nodiscard]] std::string_view human_size(std::uintmax_t count, std::uintmax_t from,
                                          const size_format& how, size_buffer& out) noexcept {
	using wide = unsigned __int128;
	const unsigned base = how.base_1024 ? 1024u : 1000u;
	const wide unit = how.unit != 0 ? how.unit : 1;

	// `amt.tenths`, plus `rounding`, which is human.c's four-valued record of what
	// the division threw away: 0 means exact, 1 means below the half-tenth, 2 means
	// exactly the half-tenth and 3 means above it. The ceiling reads only "is it
	// non-zero", but the autoscale loop below CARRIES it through each division, so
	// it has to be as precise as coreutils' is or a repeated division would round
	// twice.
	wide amt = static_cast<wide>(count) * from / unit;
	const wide remainder = static_cast<wide>(count) * from % unit;
	const wide tenths_over = remainder * 10;
	int tenths = static_cast<int>(tenths_over / unit);
	const wide twice = (tenths_over % unit) * 2;
	int rounding = twice < unit ? (twice != 0 ? 1 : 0) : 2 + static_cast<int>(unit < twice);

	// The digits grow BACKWARDS from here and the suffix forwards, which is
	// human.c's own layout and what lets the whole cell be one buffer.
	char* const suffix_at = out + sizeof(size_buffer) - 4;
	char* p = suffix_at;

	int exponent = -1;
	if (how.autoscale) {
		exponent = 0;
		if (amt >= base) {
			do {
				// THE TENTHS, CARRIED THROUGH ONE MORE DIVISION. This is human.c's
				// `r10`/`r2` pair and it is NOT a digit accumulation, however much
				// the arithmetic rhymes with one: the `10` scales a REMAINDER into
				// tenths and the `2` takes the half of one, where an accumulator
				// would be shifting a place value. Written in two steps because the
				// one-line shape is what the tree's source-wide numeric guard reads
				// as a hand-rolled parser - and it is right to be suspicious of it.
				const unsigned remainder_tenths = static_cast<unsigned>(amt % base) * 10;
				const unsigned r10 = remainder_tenths + static_cast<unsigned>(tenths);
				const unsigned r2 = (r10 % base) * 2 + static_cast<unsigned>(rounding >> 1);
				amt /= base;
				tenths = static_cast<int>(r10 / base);
				const unsigned carried = r2 + static_cast<unsigned>(rounding);
				rounding = r2 < base ? static_cast<int>(carried != 0)
				                     : 2 + static_cast<int>(base < carried);
				++exponent;
			} while (amt >= base && exponent < kMaxExponent);

			if (amt < 10) {
				if (rounding > 0) {
					++tenths;
					rounding = 0;
					if (tenths == 10) {
						++amt;
						tenths = 0;
					}
				}
				// A CARRY CAN TAKE THE VALUE OUT OF THE DECIMAL RANGE, which is why
				// this asks again: 10239 bytes is 9.99 kibibytes, the ceiling carries
				// it to 10, and `10K` is right where `10.0K` would be a cell one wider
				// than every other listing of the same file.
				if (amt < 10) {
					*--p = static_cast<char>('0' + tenths);
					*--p = '.';
					tenths = 0;
					rounding = 0;
				}
			}
		}
	}

	if (tenths + rounding > 0) {
		++amt;
		// The carry that crosses a power: 1023.5 kibibytes rounded up is 1024 of
		// them, which is one mebibyte and not `1024K`.
		if (how.autoscale && amt == base && exponent < kMaxExponent) {
			++exponent;
			*--p = '0';
			*--p = '.';
			amt = 1;
		}
	}

	do {
		*--p = static_cast<char>('0' + static_cast<int>(amt % 10));
		amt /= 10;
	} while (amt != 0);

	char* end = suffix_at;
	if (how.letter) {
		// WITHOUT AUTOSCALE THE POWER COMES FROM THE UNIT, not from the value, which
		// is what makes `--block-size=K` write `130329K` where `-h` writes `128M`:
		// the letter names the unit the person asked for and the number is however
		// many of them it takes.
		if (exponent < 0) {
			exponent = 0;
			for (std::uintmax_t power = 1; power < how.unit; power *= base)
				if (++exponent == kMaxExponent)
					break;
		}
		if (exponent != 0)
			*end++ = !how.base_1024 && exponent == 1 ? 'k' : kPowerLetters[exponent];
		if (how.byte_suffix) {
			if (how.base_1024 && exponent != 0)
				*end++ = 'i';
			*end++ = 'B';
		}
	}
	*end = '\0';
	return std::string_view{p, static_cast<std::size_t>(end - p)};
}

// `--block-size=SIZE`, and the SIZE's grammar is gnulib's `humblock` over
// `xstrtoumax`, which is three grammars in a trench coat:
//
//   - THE TWO WORDS `human-readable` and `si`, matched by argmatch's
//     unambiguous-prefix rule (see args.cpp, which ports the whole of it). Two
//     words with two values, so `h` and `hum` are `human-readable`, `s` is `si`,
//     and the empty string is ambiguous and therefore not a word at all.
//   - A NUMBER IN BASE ZERO. `strtoumax`'s own grammar: leading blanks, an
//     optional `+`, and then decimal, `0x` hexadecimal or leading-zero octal - so
//     `--block-size=010` is EIGHT bytes and `--block-size=0x100` is 256. A `-` is
//     refused before the digits rather than handed over, because the conversion
//     is unsigned and would negate it into an enormous unit.
//   - AN OPTIONAL SUFFIX, and A BARE SUFFIX IS THE INTERESTING ONE. `1K` is 1024
//     and prints a plain number; `K` is also 1024 and prints `2K`, because
//     `humblock` reads "no digits before the suffix" as a request for the letter
//     as well as the unit. That is the whole difference between the two spellings
//     and it is not written down anywhere but the source.
//
// WHY NOT `args::read_count`, which reads coreutils' count suffixes already. Two
// reasons, and the first is decisive: that grammar is decimal, and this one is
// base zero, so `--block-size=010` would come back as ten - a wrong answer
// wearing a right one's clothes, which is the failure mode this tree refuses
// hardest. The second is that a `counted` has nowhere to put the letter a bare
// suffix turns on. The multiplier table is not duplicated for it: the exponent a
// suffix NAMES is its index in `kPowerLetters`, the same alphabet the printer
// writes from, read the other way.
//
// LS'S SUFFIX SET IS NOT THE WHOLE ALPHABET. `humblock` passes
// `"eEgGkKmMpPtTyYzZ0"`, so `R` and `Q` are refused as SPELLINGS while a value
// big enough still PRINTS one; and `e p y z` are in that set and have no case in
// `xstrtoumax`'s switch, so they are admitted by the set and refused by the
// conversion. Both come out as the same refusal here.
[[nodiscard]] constexpr int size_exponent(char letter) noexcept {
	switch (letter) {
	case 'k': case 'K': return 1;
	case 'm': case 'M': return 2;  // the lower-case four are coreutils'
	case 'g': case 'G': return 3;  // undocumented compatibility spellings
	case 't': case 'T': return 4;
	case 'P': return 5;
	case 'E': return 6;
	case 'Z': return 7;
	case 'Y': return 8;
	default: return 0;  // not a suffix `ls` admits
	}
}

// False means the SIZE is not one coreutils would take, and `into` is then
// untouched. The text is COPIED into a fixed buffer first, because `strtoumax`
// needs a terminator and the two callers hand over a view - one into argv, which
// has one, and one into a shell variable, which is a `std::string` and also has
// one, but a function that quietly required that of every future caller is a
// function waiting to read past a buffer. Nothing valid is anywhere near this
// long: the longest spelling anyone means is `human-readable`.
[[nodiscard]] bool read_block_size(std::string_view text, size_format& into) noexcept {
	char spec[64];
	if (text.size() >= sizeof(spec))
		return false;
	// An empty view's `data()` may be null, and `memcpy` from a null pointer is
	// undefined even for zero bytes - which UBSan says out loud.
	if (!text.empty())
		std::memcpy(spec, text.data(), text.size());
	spec[text.size()] = '\0';

	const char* start = spec;
	// coreutils' leading `'`: group the quotient's digits by the locale's rule.
	// ACCEPTED AND INERT, because the shell never calls `setlocale` and the "C"
	// locale's grouping is empty - which is also what `ls` on this machine does
	// under `LC_ALL=C`, so the two agree byte for byte rather than by luck.
	if (*start == '\'')
		++start;

	// The two words, by argmatch's rule.
	constexpr std::string_view kWords[2] = {"human-readable", "si"};
	const std::string_view given{start};
	int chosen = -1;
	for (int i = 0; i < 2; ++i) {
		if (kWords[i] == given) {
			chosen = i;  // an exact match wins outright, ambiguity or not
			break;
		}
		if (kWords[i].starts_with(given) && !given.empty()) {
			if (chosen >= 0)
				return false;  // two words, two values: ambiguous
			chosen = i;
		}
	}
	if (chosen >= 0) {
		into = size_format{1, /*autoscale=*/true, /*letter=*/true,
		                   /*base_1024=*/chosen == 0, /*byte_suffix=*/false};
		return true;
	}
	if (given.empty())
		return false;

	// THE BLANKS AND THE SIGN, which are `strtoumax`'s and not this grammar's, and
	// a `-` REFUSED BEFORE THE DIGITS. `xstrtoumax` makes the same check first and
	// for the same reason: the conversion is unsigned, so a negation would wrap
	// into a block size of eighteen quintillion rather than fail.
	const char* look = start;
	while (*look == ' ' || *look == '\t' || *look == '\n' || *look == '\v' || *look == '\f' ||
	       *look == '\r')
		++look;
	if (*look == '-')
		return false;
	if (*look == '+')
		++look;

	// BASE ZERO, SPELLED OUT, and read through `substrate/numeric.h`'s one digit
	// scanner rather than through the C library - which is the tree's rule and is
	// enforced over the source (see NumericParserGuard). `parse_integer` is the
	// wrong half of that header for this: it is decimal and answers an `int64_t`,
	// where a block size is base-zero and is a `uintmax_t`. `scan_digits` is the
	// half written for callers that are scanners, and a suffix is exactly what
	// makes this one.
	std::uint64_t number_base = 10;
	if (look[0] == '0') {
		if ((look[1] == 'x' || look[1] == 'X') && digit_value(look[2], 16) >= 0) {
			number_base = 16;
			look += 2;
		} else {
			number_base = 8;  // and a lone `0` is zero, which is refused below
		}
	}
	const digit_run number = scan_digits(std::string_view{look}, number_base, UINT64_MAX);
	if (number.overflowed)
		return false;
	std::uintmax_t value = number.value;

	// "NO NUMBER BUT A VALID SUFFIX MEANS ONE", and the test is made against the
	// string's FIRST byte rather than against wherever the digits would have
	// begun - so `--block-size=" K"` is refused even though the scan would have
	// skipped the blank. That is `xstrtol`'s own `strchr (valid_suffixes, *nptr)`,
	// measured. `stop` therefore rewinds to the start when there were no digits,
	// exactly as `strtoumax` leaves its end pointer.
	const bool bare = number.consumed == 0;
	const char* const stop = bare ? start : look + number.consumed;
	if (bare) {
		if (size_exponent(*start) == 0)
			return false;
		value = 1;
	}

	std::size_t consumed = 0;
	unsigned suffix_base = 1024;
	if (*stop != '\0') {
		const int exponent = size_exponent(*stop);
		if (exponent == 0)
			return false;
		consumed = 1;
		// The SECOND suffix, which is what tells `kB` from `KiB`. `D` is
		// coreutils' obsolescent spelling of `B` and is accepted only there - a
		// bare `1D` is not a size, which is measured.
		if (stop[1] == 'i' && stop[2] == 'B') {
			consumed = 3;
		} else if (stop[1] == 'B' || stop[1] == 'D') {
			suffix_base = 1000;
			consumed = 2;
		}
		if (stop[consumed] != '\0')
			return false;
		for (int i = 0; i < exponent; ++i) {
			if (value != 0 && value > UINT64_MAX / suffix_base)
				return false;  // coreutils' LONGINT_OVERFLOW, and it refuses too
			value *= suffix_base;
		}
	}
	if (value == 0)
		return false;  // `human_options`' own `if (*block_size == 0)`

	into = size_format{};
	into.unit = value;
	if (bare) {
		// THE BARE SUFFIX'S THREE FLAGS, read off the LAST bytes of the spelling
		// exactly as `humblock` reads them off `ptr[-1]` and `ptr[-2]`: a trailing
		// `B` asks for the `B`, and the base is 1024 unless that `B` stands alone
		// after the letter. `KD` therefore divides by 1000 and prints a `K`, which
		// is coreutils' own inconsistency and is reproduced rather than tidied.
		const char last = stop[consumed - 1];
		into.letter = true;
		into.byte_suffix = last == 'B';
		into.base_1024 = last != 'B' || stop[consumed - 2] == 'i';
	}
	return true;
}


// ---------------------------------------------------------------------------
// The colours (#224)
// ---------------------------------------------------------------------------
//
// ls.c's colour region, ported whole and MEASURED against the GNU coreutils
// 9.11 on this machine's PATH, byte for byte over `od -c` differentials: the
// default palette, the COLORTERM/TERM gate, `ln=target`, the orphan rules, the
// extension case rules, the escape grammar, the first-use reset, `ec`/`rs`/
// `lc`/`rc` overrides, and the clear-to-eol on a wrapping name.
//
// THE DEFAULT PALETTE IS INDICES, NOT COLOURS (owner instruction on #181): the
// SGR numbers below name slots in the USER'S terminal palette - 34 is "your
// fourth colour", whatever the terminal maps it to - and that relativity is
// the feature. Nothing here is a hex value, nothing consults leshper's theme,
// and the sequences are coreutils' own `color_indicator[]` defaults verbatim,
// which are also what dircolors' internal database names for the same slots.
// A user who wants different colours sets LS_COLORS, which is honoured
// VERBATIM - it is their environment, not a style grammar of ours.

// coreutils' `enum indicator_no`, in its order - the order matters because
// `kColorNames` and `kDefaultColors` below are parallel to it, exactly as
// ls.c's `indicator_name` and `color_indicator` are.
enum class color_kind : std::uint8_t {
	left,        // lc: left of every sequence, "\033["
	right,       // rc: right of every sequence, "m"
	end,         // ec: end colour - REPLACES lc+rs+rc when set
	reset,       // rs: reset to ordinary colours
	normal,      // no: normal (non-name) text
	file,        // fi
	dir,         // di
	link,        // ln - the one whose sequence may be the word `target`
	fifo,        // pi
	sock,        // so
	block,       // bd
	character,   // cd
	missing,     // mi: the target of a dangling symlink, long format
	orphan,      // or: the dangling symlink itself
	exec,        // ex
	door,        // do: Solaris; the mode never arises here, the key still parses
	setuid,      // su
	setgid,      // sg
	sticky,      // st
	other_writable,         // ow
	sticky_other_writable,  // tw
	capability,  // ca: needs a per-entry xattr read; dircolors disables it by
	             // default and this lister never classifies it - see color_of
	multi_hardlink,  // mh
	clear_line,      // cl: clear to end of line, after a name that may wrap
};
inline constexpr std::size_t kColorKinds = 24;

constexpr char kColorNames[kColorKinds][2] = {
	{'l', 'c'}, {'r', 'c'}, {'e', 'c'}, {'r', 's'}, {'n', 'o'}, {'f', 'i'},
	{'d', 'i'}, {'l', 'n'}, {'p', 'i'}, {'s', 'o'}, {'b', 'd'}, {'c', 'd'},
	{'m', 'i'}, {'o', 'r'}, {'e', 'x'}, {'d', 'o'}, {'s', 'u'}, {'s', 'g'},
	{'s', 't'}, {'o', 'w'}, {'t', 'w'}, {'c', 'a'}, {'m', 'h'}, {'c', 'l'},
};

// A DEFAULT VIEW WITH NULL DATA MEANS UNSET, and the distinction is
// load-bearing rather than pedantic: `ec` unset falls back to lc+rs+rc while
// `ec=` set-empty writes nothing at all, and an `ln=` set-empty still wraps the
// name in `\033[m` where unset `mi` wraps nothing - all coreutils' own
// `string != NULL` tests, reproduced through `data() != nullptr`.
inline constexpr std::array<std::string_view, kColorKinds> kDefaultColors{{
	"\033[",   // lc
	"m",       // rc
	{},        // ec
	"0",       // rs
	{},        // no
	{},        // fi
	"01;34",   // di
	"01;36",   // ln
	"33",      // pi
	"01;35",   // so
	"01;33",   // bd
	"01;33",   // cd
	{},        // mi
	{},        // or
	"01;32",   // ex
	"01;35",   // do
	"37;41",   // su
	"30;43",   // sg
	"37;44",   // st
	"34;42",   // ow
	"30;42",   // tw
	{},        // ca
	{},        // mh
	"\033[K",  // cl
}};

// One `*.ext=seq` entry, views over the lister's processed-byte buffer. The
// flags are ls.c's postprocess: `exact` when two same-length extensions differ
// only by case AND name different sequences (then each matches its own case
// only), `ignore` when precedence makes an entry unreachable.
struct color_ext {
	std::string_view ext{};
	std::string_view seq{};
	bool exact = false;
	bool ignore = false;
};

// ls.c's `is_colored`: unset and empty are no colour, and so are `0` and `00` -
// the SGR reset spelled out - which is what lets `ex=00` hand executables back
// to the extension entries, measured.
[[nodiscard]] constexpr bool sequence_colors(std::string_view s) noexcept {
	if (s.empty())
		return false;
	if (s.size() <= 2) {
		bool all_zero = true;
		for (const char c : s)
			all_zero = all_zero && c == '0';
		if (all_zero)
			return false;
	}
	return true;
}

[[nodiscard]] constexpr char ascii_lower(char c) noexcept {
	return c >= 'A' && c <= 'Z' ? static_cast<char>(c + ('a' - 'A')) : c;
}

// gnulib's `c_strncasecmp` as the equality the extension match needs: ASCII
// case only, byte for byte, whatever the bytes are - a multibyte extension
// folds nothing, which is coreutils' behaviour too.
[[nodiscard]] inline bool ascii_case_equal(std::string_view a, std::string_view b) noexcept {
	if (a.size() != b.size())
		return false;
	for (std::size_t i = 0; i < a.size(); ++i)
		if (ascii_lower(a[i]) != ascii_lower(b[i]))
			return false;
	return true;
}

// ls.c's `get_funky_string`: one token of LS_COLORS, with the escape grammar -
// `\ooo` octal, `\xHH` hex, the seven C mnemonics plus `\e` (escape), `\?`
// (delete) and `\_` (space), any other escaped byte itself, and `^X` caret
// controls (`^?` is delete). `equals_end` is the extension-name mode, where an
// unescaped `=` ends the token as `:` always does. The PROCESSED bytes are
// appended to `buf`; false is coreutils' ST_ERROR - a `\` or `^` the grammar
// cannot finish - after which the whole variable is unusable (see the caller).
[[nodiscard]] bool funky_string(std::string_view src, std::size_t& i, bool equals_end,
                                std::string& buf, std::size_t& count) {
	const std::size_t start = buf.size();
	for (;;) {
		const char c = i < src.size() ? src[i] : '\0';
		if (c == '\0' || c == ':' || (c == '=' && equals_end))
			break;
		if (c == '^') {
			++i;
			const char n = i < src.size() ? src[i] : '\0';
			if (n >= '@' && n <= '~') {
				buf.push_back(static_cast<char>(n & 037));
				++i;
			} else if (n == '?') {
				buf.push_back('\177');
				++i;
			} else {
				return false;
			}
			continue;
		}
		if (c != '\\') {
			buf.push_back(c);
			++i;
			continue;
		}
		++i;
		const char n = i < src.size() ? src[i] : '\0';
		if (n == '\0')
			return false;
		if (n >= '0' && n <= '7') {
			// Octal, as many digits as follow - the accumulator wraps into a byte
			// exactly as ls.c's `char num` does, but in unsigned arithmetic the
			// sanitizers have nothing to say about.
			unsigned value = static_cast<unsigned>(n - '0');
			++i;
			while (i < src.size() && src[i] >= '0' && src[i] <= '7') {
				value = (value << 3) + static_cast<unsigned>(src[i] - '0');
				++i;
			}
			buf.push_back(static_cast<char>(value & 0xFF));
			continue;
		}
		if (n == 'x' || n == 'X') {
			// Hex; no digits at all still writes the zero byte, ls.c's own shape.
			unsigned value = 0;
			++i;
			while (i < src.size()) {
				const int digit = digit_value(src[i], 16);
				if (digit < 0)
					break;
				value = (value << 4) + static_cast<unsigned>(digit);
				++i;
			}
			buf.push_back(static_cast<char>(value & 0xFF));
			continue;
		}
		char translated;
		switch (n) {
		case 'a': translated = '\a'; break;
		case 'b': translated = '\b'; break;
		case 'e': translated = '\033'; break;
		case 'f': translated = '\f'; break;
		case 'n': translated = '\n'; break;
		case 'r': translated = '\r'; break;
		case 't': translated = '\t'; break;
		case 'v': translated = '\v'; break;
		case '?': translated = '\177'; break;
		case '_': translated = ' '; break;
		default: translated = n; break;  // `\\`, `\:`, `\=`, `\^`, anything
		}
		buf.push_back(translated);
		++i;
	}
	count = buf.size() - start;
	return true;
}

// dircolors' TERM database (dircolors.hin, coreutils 9.11), the patterns
// `known_term_type` fnmatches TERM against. This is the GATE on the DEFAULT
// palette only: with LS_COLORS unset, colour survives only where COLORTERM is
// set non-empty or TERM names a terminal this list believes in - so
// `TERM=dumb ls --color=always` prints plain bytes, measured, while the same
// command with LS_COLORS set colours unconditionally.
inline constexpr std::string_view kColorTerms[] = {
	"Eterm", "ansi", "*color*", "con[0-9]*x[0-9]*", "cons25", "console",
	"cygwin", "*direct*", "dtterm", "gnome", "hurd", "jfbterm", "konsole",
	"kterm", "linux", "linux-c", "mlterm", "putty", "rxvt*", "screen*", "st",
	"terminator", "tmux*", "vt100", "vt220", "xterm*",
};

// Whether a byte has to become a `?` under `-q`.
//
// ASCII CONTROL CHARACTERS ONLY, and bytes over 0x7F are left alone. coreutils
// decides this per multibyte CHARACTER against the locale, and in the "C" locale
// - which is the locale this shell has, because it never calls `setlocale` -
// that would blank out every UTF-8 name on the machine. The rest of the tree
// already treats a name as UTF-8 (#108's grapheme tables are what measure it
// two functions down), so this does too, and what `-q` removes is what a
// terminal would actually act on.
[[nodiscard]] constexpr bool is_control_byte(unsigned char c) noexcept {
	return c < 0x20 || c == 0x7F;
}

[[nodiscard]] bool has_control_bytes(std::string_view name) noexcept {
	for (const char c : name)
		if (is_control_byte(static_cast<unsigned char>(c)))
			return true;
	return false;
}

// WHAT WAS `printable` IS NOW `lister::shown` (#222): the quote pass first,
// then this substitution over the QUOTED bytes - ls.c's own order, which is why
// `--quoting-style=c -q` changes nothing (the escapes already removed every
// control) while `--quoting-style=shell -q` writes `'a?b'` (plain shell leaves
// a control raw inside its quotes, and the `?` then lands on it).

// `/ * @ | =`, or nothing. coreutils' `get_type_indicator`, with the Solaris door
// dropped and with the stat always present - a format that asks for an indicator
// is a format that made `stat` necessary, which `needs_stat` below guarantees.
//
// THE FOUR STYLES FALL OUT OF TWO TESTS and not out of a switch: the `*` is
// `classify`'s alone, which is the whole of what `--file-type` takes away, and
// everything past the `/` is what `slash` stops at. So `file_type` needed no case
// of its own - it is the path neither test diverts.
[[nodiscard]] char type_indicator(indicator style, bool stat_ok, mode_t mode) noexcept {
	if (style == indicator::none || !stat_ok)
		return '\0';
	if (S_ISREG(mode))
		return style == indicator::classify && (mode & (S_IXUSR | S_IXGRP | S_IXOTH)) != 0 ? '*'
		                                                                                   : '\0';
	if (S_ISDIR(mode))
		return '/';
	if (style == indicator::slash)
		return '\0';  // `-p` marks directories and says nothing about anything else
	if (S_ISLNK(mode))
		return '@';
	if (S_ISFIFO(mode))
		return '|';
	if (S_ISSOCK(mode))
		return '=';
	return '\0';
}

// coreutils' recent-versus-old rule, and the seconds in it are its constant: a
// Gregorian year averages 31,556,952 seconds, so half a year is 15,778,476 and
// anything outside [now - half a year, now] prints its YEAR instead of its clock.
// A file dated in the future is therefore old, which looks odd and is right - a
// timestamp ahead of the clock is exactly the thing a person needs to see.
//
// `now` IS TAKEN ONCE PER INVOCATION, so a long listing cannot straddle the
// boundary halfway down and print two different shapes for one second. coreutils
// compares nanoseconds where this compares seconds, which moves exactly one case:
// a file written in the very second `ls` runs is recent here and old there.
inline constexpr std::time_t kHalfYear = 31556952 / 2;

// THE TWO FORMATS A LONG LISTING RUNS ON (#223), coreutils' `long_time_format`
// pair: one for the old rows, one for the recent, chosen per row by the rule
// above. The defaults are its compiled-in defaults - what `ls -l` has printed
// since #180 - and every style `--time-style` names is just a different pair.
struct time_formats {
	std::string_view old;     // strftime, for rows older than half a year
	std::string_view recent;  // strftime, for rows within it
};

// The `locale` style AND the default. coreutils asks `dcgettext` for the
// locale's own pair and gets these very strings back everywhere LC_TIME is C or
// POSIX - and for this shell that is EVERYWHERE, deliberately: the shell never
// calls `setlocale` (see `sort_entries` on why a global locale is refused), no
// message catalog is loaded, and a translated date in a listing whose every
// diagnostic is English would be the odd cell out. So `locale` here IS the
// traditional format, which is also what gls prints under `LC_ALL=C`, measured.
inline constexpr time_formats kTraditionalTime{"%b %e  %Y", "%b %e %H:%M"};

// ls.c's four named styles, `time_style_args`, in its order. Matched with
// argmatch's grammar - exact word, else a prefix unique BY VALUE - so `full`
// is full-iso, `i` is iso, and `l` is refused because long-iso and locale
// disagree; all measured against gls 9.11.
enum class named_time_style : std::uint8_t {
	invalid,
	full_iso,  // %Y-%m-%d %H:%M:%S.%N %z, both rows: the one style with NANOSECONDS
	long_iso,  // %Y-%m-%d %H:%M, both rows
	iso,       // the pair that DIFFERS: %Y-%m-%d (and a pad) old, %m-%d %H:%M recent
	locale,    // the traditional pair above
};
struct time_style_word {
	std::string_view text;
	named_time_style value;
};
constexpr std::array<time_style_word, 4> kTimeStyleWords{{
	{"full-iso", named_time_style::full_iso},
	{"long-iso", named_time_style::long_iso},
	{"iso", named_time_style::iso},
	{"locale", named_time_style::locale},
}};

[[nodiscard]] named_time_style match_time_style_word(std::string_view text) noexcept {
	if (text.empty())
		return named_time_style::invalid;  // "" prefixes all four: ambiguous
	named_time_style found = named_time_style::invalid;
	for (const time_style_word& word : kTimeStyleWords) {
		if (word.text == text)
			return word.value;
		if (word.text.size() > text.size() && word.text.substr(0, text.size()) == text) {
			if (found != named_time_style::invalid && found != word.value)
				return named_time_style::invalid;  // ambiguous
			found = word.value;
		}
	}
	return found;
}

// THE TIMESTAMP BUFFER, one size for every style. 32 bytes held the two
// traditional shapes; full-iso's nanoseconds and zone need 35, and a `+FORMAT`
// is as long as the person made it - coreutils caps the rendered stamp at 1000
// bytes (`TIME_STAMP_LEN_MAXIMUM`, its own DoS note) and a format that will not
// fit falls to the numeric path below, which is also what its `nstrftime`
// returning 0 does. The buffers are the printer's stack frame, once per block
// and never per row.
inline constexpr std::size_t kTimeBufferSize = 1024;

// strftime PLUS `%N`, which is the one conversion full-iso needs that libc does
// not have - it is gnulib nstrftime's. The format is rewritten into a stack
// buffer with every `%N` already digits (digits are no one's conversion
// specifier, so the rewrite cannot change what strftime sees), then handed to
// the libc whole - `%z` and the rest stay the platform's. `%3N` truncates to
// milliseconds and `%12N` zero-pads on the right, nstrftime's own widths,
// measured against gls; `%%N` stays a literal because the rewrite copies `%%`
// as the pair it is.
//
// Returns the stamp's length, or -1 when it cannot be rendered - a format that
// outgrew the buffer, or strftime answering 0. An EMPTY format is length 0 and
// SUCCESS, which `--time-style=+` needs: gls prints an empty cell there, not a
// fallback number, measured.
[[nodiscard]] std::ptrdiff_t format_time(std::string_view format, const std::tm& tm, long nsec,
                                         char out[kTimeBufferSize]) noexcept {
	char expanded[kTimeBufferSize];
	std::size_t at = 0;
	std::size_t i = 0;
	while (i < format.size()) {
		if (format[i] != '%') {
			if (at + 1 >= sizeof expanded)
				return -1;
			expanded[at++] = format[i++];
			continue;
		}
		// `%`, maybe digits, `N` is ours; `%%` is copied as the pair so a later
		// pass cannot see the second `%` as a prefix; anything else is strftime's.
		// The width digits go through `scan_digits` - substrate/numeric.h is the
		// tree's ONE reader of digits, guard-tested - clamped at the buffer, past
		// which the stamp could not fit anyway.
		const digit_run run = scan_digits(format.substr(i + 1), 10, kTimeBufferSize);
		const std::size_t j = i + 1 + run.consumed;
		if (j < format.size() && format[j] == 'N' && !(run.consumed > 0 && run.value == 0)) {
			const std::size_t width = run.consumed == 0 ? 9 : static_cast<std::size_t>(run.value);
			if (run.overflowed || at + width >= sizeof expanded)
				return -1;
			char digits[10];
			std::snprintf(digits, sizeof digits, "%09ld", nsec < 0 ? 0L : nsec);
			for (std::size_t d = 0; d < width; ++d)
				expanded[at++] = d < 9 ? digits[d] : '0';
			i = j + 1;
			continue;
		}
		if (at + 2 >= sizeof expanded)
			return -1;
		expanded[at++] = '%';
		++i;
		if (i < format.size() && format[i] == '%') {
			expanded[at++] = '%';
			++i;
		}
	}
	expanded[at] = '\0';
	if (at == 0) {
		out[0] = '\0';
		return 0;
	}
	const std::size_t written = std::strftime(out, kTimeBufferSize, expanded, &tm);
	if (written == 0) {
		// Zero is strftime's overflow AND a genuinely empty rendering; a nonempty
		// format that prints nothing is exotic enough that both fall to the
		// numeric path, which is where coreutils' nstrftime failure goes too.
		out[0] = '\0';
		return -1;
	}
	return static_cast<std::ptrdiff_t>(written);
}

// One row's date cell, or -1 for the numeric fallback - a time `localtime_r`
// will not break down, or a format that will not render. The recent/old choice
// compares SECONDS where coreutils compares whole timespecs, which moves
// exactly one case (see `kHalfYear` above) and moves it identically for every
// style.
[[nodiscard]] std::ptrdiff_t write_time(std::time_t when, long nsec, std::time_t now,
                                        const time_formats& formats,
                                        char out[kTimeBufferSize]) noexcept {
	std::tm tm{};
	if (::localtime_r(&when, &tm) == nullptr)
		return -1;
	const bool recent = when >= now - kHalfYear && when <= now;
	return format_time(recent ? formats.recent : formats.old, tm, nsec, out);
}

// THE BIRTH TIME, OR THE SENTINEL. gnulib's `get_stat_birthtime` whole: `{-1,
// -1}` is "this platform or this filesystem cannot say", and the readers - the
// date column and the sort - treat it as coreutils does (a `?` cell; an order
// one second before the epoch). Darwin spells the member `st_birthtimespec`,
// FreeBSD and NetBSD `st_birthtim`, and both families sometimes signal absence
// with a ZERO or junk timestamp, so the value is validated the way gnulib
// validates it - which can call a file genuinely born at the epoch unknowable,
// gnulib's own documented trade. On Linux `struct stat` has no member at all
// and the answer came from `statx` at gobble time, parked in `st_mtim` -
// coreutils' own trick ("since we only need one timestamp type, store birth
// time in st_mtim"), safe because nothing reads the modified clock while the
// selected clock is birth.
[[nodiscard]] struct timespec birth_time_of(const struct stat& st) noexcept {
#if defined(__APPLE__)
	struct timespec t = st.st_birthtimespec;
#elif defined(__FreeBSD__) || defined(__NetBSD__)
	struct timespec t = st.st_birthtim;
#elif defined(__linux__)
	return st.st_mtim;  // `gobble` already validated statx's answer
#else
	struct timespec t;
	t.tv_sec = -1;
	t.tv_nsec = -1;
	return t;
#endif
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__)
	if (!(t.tv_sec != 0 && 0 <= t.tv_nsec && t.tv_nsec < 1000000000)) {
		t.tv_sec = -1;
		t.tv_nsec = -1;
	}
	return t;
#endif
}

// The time `-c`, `-u` and `--time=` select. POSIX's three through the
// `st_atime` / `st_mtime` / `st_ctime` names - the macros are POSIX and
// identical on both platforms - and birth through `birth_time_of`, whose
// nanoseconds `time_ns_of` below reads so the pair stays one timespec.
[[nodiscard]] std::time_t time_of(const struct stat& st, time_field which) noexcept {
	switch (which) {
	case time_field::changed: return st.st_ctime;
	case time_field::accessed: return st.st_atime;
	case time_field::birth: return birth_time_of(st).tv_sec;
	case time_field::modified: break;
	}
	return st.st_mtime;
}

// The same clock's NANOSECONDS, for the SORT (#221) and, since #223, for the
// one style that prints them - full-iso's `%N`.
//
// `-t` compares whole timespecs in coreutils (`cmp_mtime` goes through
// `timespec_cmp`), and the difference is not academic: every file `touch`ed in
// one shell loop lands in the same second, so a second-resolution `-t` answers
// the collated-name order for exactly the listings a person sorts by time -
// measured, and it is where the first run of #221's differential harness
// diverged. This is the one place the timespec members' two spellings are worth
// their `#ifdef`: Darwin says `st_mtimespec`, POSIX.1-2008 (and Linux) says
// `st_mtim`, and the portability rule (#181) is to guard both rather than
// assume either.
[[nodiscard]] long time_ns_of(const struct stat& st, time_field which) noexcept {
#if defined(__APPLE__)
	switch (which) {
	case time_field::changed: return st.st_ctimespec.tv_nsec;
	case time_field::accessed: return st.st_atimespec.tv_nsec;
	case time_field::birth: return birth_time_of(st).tv_nsec;
	case time_field::modified: break;
	}
	return st.st_mtimespec.tv_nsec;
#else
	switch (which) {
	case time_field::changed: return st.st_ctim.tv_nsec;
	case time_field::accessed: return st.st_atim.tv_nsec;
	case time_field::birth: return birth_time_of(st).tv_nsec;
	case time_field::modified: break;
	}
	return st.st_mtim.tv_nsec;
#endif
}

// ---------------------------------------------------------------------------
// The lister
// ---------------------------------------------------------------------------

// One `-R` step: a directory still to list, or the marker that pops the active
// set when its subtree is done. coreutils spells the marker as a queue entry
// with a null name and this does the same, because a chain that popped on
// RETURN would need the recursion this file deliberately does not have - a
// builtin runs on the shell's stack, or on an execution fiber's, and neither is
// a place to spend a frame per directory level.
struct pending_directory {
	std::string path;
	bool is_marker = false;
	bool command_line = false;
};

// THE TWO PATTERN LISTS, owned by the caller so the sinks in `ls_opts` have
// somewhere to point while `args::parse_into` runs - the parse happens before
// there is a lister, and a sink into a member of an object that does not exist
// yet is not a sink.
//
// THE PATTERNS ARE ARGV, never copies. Every one of them is either a word of the
// command line (NUL-terminated by the kernel, which is what lets `fnmatch` take
// `.data()` straight) or one of `-B`'s two literals.
struct pattern_lists {
	std::vector<std::string_view> ignores;
	std::vector<std::string_view> hides;

	static void push(void* context, std::string_view text) {
		static_cast<std::vector<std::string_view>*>(context)->push_back(text);
	}

	[[nodiscard]] args::view_sink ignore_sink() { return {&push, &ignores}; }
	[[nodiscard]] args::view_sink hide_sink() { return {&push, &hides}; }
};

class lister {
public:
	lister(runtime::shell_state& state, const ls_opts& opts, pattern_lists& patterns)
		: _opts{opts}, _patterns{patterns} {
		resolve(state);
	}

	[[nodiscard]] int run(char** operands);

private:
	// --- resolution ---------------------------------------------------------
	void resolve(runtime::shell_state& state);
	void resolve_sizes(runtime::shell_state& state);
	void resolve_time_style(runtime::shell_state& state);
	void resolve_colors(runtime::shell_state& state, bool a_terminal);
	void resolve_palette(runtime::shell_state& state);
	[[nodiscard]] bool parse_ls_colors(std::string_view text);
	void parse_lscolors(std::string_view text);
	[[nodiscard]] std::size_t terminal_width(runtime::shell_state& state) const;
	[[nodiscard]] std::size_t tab_stop(runtime::shell_state& state) const;

	// --- gathering ----------------------------------------------------------
	[[nodiscard]] bool needs_stat() const noexcept;
	[[nodiscard]] bool ignored(const char* name) const noexcept;
	void gobble(std::string_view name, const char* full_path, bool command_line);
	void gobble_bsd_facts(fileinfo& f, const char* full_path);
	void measure(fileinfo& f);
	[[nodiscard]] std::string_view shown(std::string_view raw, std::string_view force,
	                                     std::string& scratch, bool* quoted = nullptr) const;
	[[nodiscard]] std::string_view name_of(const fileinfo& f) const noexcept {
		return std::string_view{_arena.data() + f.name_at, f.name_size};
	}
	[[nodiscard]] std::string_view link_of(const fileinfo& f) const noexcept {
		return std::string_view{_arena.data() + f.link_at, f.link_size};
	}

	// The two size cells, each named once so that the four places that write one
	// cannot disagree about which format or which `from` unit it takes. `-s`
	// counts 512-byte blocks into `_blocks`; the long format's SIZE is already
	// bytes, so its `from` is one and its format is `_sizes`.
	[[nodiscard]] std::string_view blocks_text(const fileinfo& f, size_buffer& into) const noexcept {
		return human_size(static_cast<std::uintmax_t>(f.st.st_blocks), kStatBlockSize, _blocks,
		                  into);
	}
	[[nodiscard]] std::string_view size_text(const fileinfo& f, size_buffer& into) const noexcept {
		return human_size(static_cast<std::uintmax_t>(f.st.st_size), 1, _sizes, into);
	}

	// --- ordering -----------------------------------------------------------
	void sort_entries();

	// --- printing -----------------------------------------------------------
	void print_block(bool is_directory_listing);
	void print_one_per_line();
	void print_many_per_line();
	void print_horizontal();
	void print_with_separator(char separator);
	void print_long();
	void print_xattrs(const fileinfo& f);
	void print_acl(const fileinfo& f) const;
	void print_name(const fileinfo& f, bool padded_frills, std::size_t start_col);
	void print_long_name(const fileinfo& f, std::size_t start_col);
	void indent_to(std::size_t from, std::size_t to) const;

	// --- the colours and the hyperlinks (#224) ------------------------------
	[[nodiscard]] std::string_view seq_of(color_kind k) const noexcept {
		return _color[static_cast<std::size_t>(k)];
	}
	[[nodiscard]] bool colored(color_kind k) const noexcept {
		return sequence_colors(seq_of(k));
	}
	[[nodiscard]] std::string_view hyper_of(const fileinfo& f) const noexcept {
		return std::string_view{_arena.data() + f.hyper_at, f.hyper_size};
	}
	[[nodiscard]] std::string_view color_of(const fileinfo& f, bool symlink_target) const;
	void put_indicator(std::string_view s);
	void prep_plain();
	void set_normal();
	void start_color(std::string_view seq);
	void write_decorated(const fileinfo& f, bool symlink_target, std::string_view text,
	                     bool quoted, std::size_t start_col, std::size_t padded);
	void write_uri_escaped(std::string_view text, bool is_path) const;
	void hyperlink_open(const fileinfo& f);
	void canonical_path(const char* full_path, std::string& out);
	[[nodiscard]] std::size_t entry_width(const fileinfo& f, bool padded_frills) const;
	[[nodiscard]] std::size_t calculate_columns(bool by_columns);
	void measure_frills();

	// --- recursion ----------------------------------------------------------
	void extract_directories(const char* parent, bool command_line);
	void list_directory(const std::string& path, bool command_line);
	void queue(std::string path, bool command_line);

	// --- diagnostics --------------------------------------------------------
	void failure(bool command_line, const char* what, const char* path, int error_number);

	ls_opts _opts;
	pattern_lists& _patterns;
	layout _shape = layout::one_per_line;
	bool _hide_control = false;
	// THE RESOLVED QUOTING (#222): the style after the flags, `QUOTING_STYLE` and
	// the flavour default have all spoken; whether this listing pads unquoted
	// names (ls.c's align_variable_outer_quotes - a per-invocation fact of the
	// style and the format); whether the CURRENT BLOCK has a quoted name (a
	// per-block fact, refreshed in `measure_frills`); and the characters whose
	// mere presence forces or joins the quoting (gnulib's quote_these_too - a
	// space under `-b`, the indicator characters under `-F`/`--file-type`).
	quote_style _quotes = quote_style::literal;
	bool _align_quotes = false;
	bool _some_quoted = false;
	std::string _filename_force;
	bool _headers = false;
	bool _wrote_a_block = false;
	// ZERO IS NO LIMIT, which is coreutils' own sentinel rather than a saving on a
	// second field: `-w 0` says the output line has no length to fit inside, and
	// every reader of this - the column solver and the separator printer - has a
	// branch for it already.
	std::size_t _line_width = 80;
	std::size_t _tab_stop = 8;
	char _eol = '\n';
	// THE TWO SIZE FORMATS, which are coreutils' two pairs of globals under one
	// name each. `_blocks` is `human_output_opts`/`output_block_size` and drives
	// the `-s` column and the `total` line; `_sizes` is the `file_*` pair and
	// drives the long format's SIZE column. See `resolve` for the four rules that
	// make them differ.
	size_format _blocks{};
	size_format _sizes{};
	std::time_t _now = 0;
	// THE RESOLVED TIME STYLE (#223): the format pair after the flags,
	// `TIME_STYLE` and the `posix-` rule have all spoken, and the width the
	// NUMERIC fallback pads to - coreutils' `long_time_expected_width`, the
	// epoch rendered through the old-row format ONCE per invocation, so a cell
	// that cannot be a date (`--time=birth` where the filesystem cannot say) is
	// still as wide as the dates it sits among.
	time_formats _time = kTraditionalTime;
	std::size_t _time_width = 0;
	int _status = 0;
	// A `--block-size` this will not take. The parse accepted the WORD - it is a
	// well-formed option with an argument - and only the argument's grammar can
	// refuse it, which happens in `resolve` and is reported by `run` rather than
	// from a constructor half way through a listing.
	bool _bad_block_size = false;
	// And a time style this will not take, on the same route. Unlike the block
	// size the WORD may be the environment's rather than an option's - a junk
	// `TIME_STYLE` under `-l` is refused too, coreutils' behaviour and NOT the
	// quiet fallback `QUOTING_STYLE` gets: gls warns about the one and refuses to
	// run under the other, both measured, so the two variables genuinely differ
	// and copying the quiet answer here would invent leniency gls does not have.
	bool _bad_time_style = false;

	// THE RESOLVED COLOURS (#224). `_color` starts as the built-in palette and
	// LS_COLORS overwrites the keys it names; the views point into `.rodata` or
	// into `_color_buf`, which holds every processed sequence of the variable in
	// ONE allocation reserved up front - coreutils' own bound ("any possible
	// LS_COLORS string will not generate a color_buf longer than itself") is
	// what guarantees the buffer never moves under the views. `_link_as_target`
	// is `ln=target`; `_check_symlink_color` is ls.c's check_symlink_mode, the
	// colour half - the sort's `--group-directories-first` half stays where it
	// was in `gobble`. `_used_color` is what owes the terminal a reset.
	bool _color_live = false;
	bool _hyperlink_live = false;
	bool _link_as_target = false;
	bool _check_symlink_color = false;
	bool _used_color = false;
	std::array<std::string_view, kColorKinds> _color = kDefaultColors;
	std::vector<color_ext> _color_exts;
	std::string _color_buf;
	std::string _hostname;
	std::string _cwd;           // --hyperlink's base for relative operands
	std::string _hyper_work;    // canonical_path's scratch, reused per entry
	std::string _hyper_leaf;
	std::string _hyper_out;

	// Reused for the whole invocation. `clear()` keeps the capacity, which is the
	// point: a `-R` over a deep tree pays the largest directory's allocation once.
	std::vector<fileinfo> _files;
	std::string _arena;
	std::string _path;     // the stat path being built, reused per entry
	std::string _scratch;  // `-q`'s rewrite, reused per name
	// The BSD facts' two buffers (#225): `listxattr`'s name list lands in the
	// scratch (reused per entry, so the largest list of the walk is paid once)
	// and the per-name sizes `-@` prints go here, offset-addressed like the
	// arena because the entries above them get sorted. Cleared with `_files`.
	std::string _xattr_scratch;
	std::vector<long long> _xattr_sizes;
	std::deque<pending_directory> _pending;
	std::vector<std::pair<dev_t, ino_t>> _active;  // the `-R` chain, for cycles

	// The column solver's two arrays, sized to `max_cols` and reused.
	std::vector<std::size_t> _column_widths;  // max_cols x max_cols, row-major
	std::vector<std::size_t> _line_lengths;
	std::vector<bool> _fits;
	std::size_t _max_cols = 0;  // the stride of `_column_widths`

	// The long format's rendered cells and the arena they point into.
	std::vector<long_row> _rows;
	std::string _text;
	std::array<std::size_t, kColumnCount> _widths{};
	std::array<column, kColumnCount> _order{};
	std::size_t _order_size = 0;

	// The `-i` and `-s` columns, measured over the block being printed.
	std::size_t _inode_width = 0;
	std::size_t _block_width = 0;
	std::uintmax_t _total_blocks = 0;
};

// WHAT THE TERMINAL IS WORTH, in coreutils' own order: 80, then `$COLUMNS`, then
// `TIOCGWINSZ` when there is a terminal to ask - the ioctl LAST, so it wins.
//
// `$COLUMNS` IS READ OFF THE SHELL and not off the environment, which is the one
// place a builtin can do better than the command it replaces: the variable is
// the shell's own, `/bin/ls` sees it only when it has been exported, and this
// runs inside the shell that owns it. A value that is not a number is ignored -
// coreutils says so out loud and this stays quiet, because a diagnostic on every
// `ls` in a session whose COLUMNS is junk is worse than the 80 it falls back to.
std::size_t lister::terminal_width(runtime::shell_state& state) const {
	std::size_t width = 80;
	std::string_view value;
	if (state.lookup("COLUMNS", value)) {
		const numeric_result read = parse_integer(value, numeric_site::terminal_columns);
		if (read.status == numeric_parse::ok && read.value > 0)
			width = static_cast<std::size_t>(read.value);
	}
	struct winsize ws {};
	if (::isatty(STDOUT_FILENO) != 0 && ::ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 &&
	    ws.ws_col > 0)
		width = ws.ws_col;
	return width;
}

// WHAT A TAB IS WORTH: `-T`, then `$TABSIZE`, then 8. coreutils' order, and the
// variable is read off the SHELL for the same reason `$COLUMNS` is one function
// up - it is the shell's own, and this runs inside the shell that owns it.
//
// A VALUE THAT IS NOT A NUMBER IS IGNORED, quietly. coreutils diagnoses it; this
// does not, for the reason `terminal_width` gives about COLUMNS, and the two
// have to answer the same way or the pair reads as an accident.
std::size_t lister::tab_stop(runtime::shell_state& state) const {
	if (_opts.tab_given)
		return _opts.tab_stop;
	std::string_view value;
	if (state.lookup("TABSIZE", value)) {
		const numeric_result read = parse_integer(value, numeric_site::terminal_columns);
		if (read.status == numeric_parse::ok && read.value >= 0)
			return static_cast<std::size_t>(read.value);
	}
	return 8;
}

// WHAT A BLOCK AND A SIZE ARE WORTH (#220), in ls.c's own order, and it is a
// CHAIN with four links rather than a variable with a default:
//
//   1. `-h`, `--si` or `--block-size=SIZE`. Any of them settles BOTH formats and
//      stops the chain dead - the environment is not consulted, and neither is
//      `-k`. That is coreutils' `if (! output_block_size)` guard, and it is why
//      `ls -k -h` and `ls -h -k` are both `-h`.
//   2. `LS_BLOCK_SIZE`, then `BLOCK_SIZE`, then `BLOCKSIZE`. FIRST ONE SET, not
//      first one valid: an `LS_BLOCK_SIZE=bogus` falls to the DEFAULT and never
//      tries `BLOCK_SIZE`, and it does so silently, which is measured.
//   3. `POSIXLY_CORRECT ? 512 : 1024`, on PRESENCE and not on value - an empty
//      `POSIXLY_CORRECT=` is set, and coreutils' `getenv` says so.
//   4. `-k`, which overwrites whatever 2 and 3 decided with a flat 1024. This is
//      the whole job the letter has, and it is a real one: it is what a script
//      writes to get kibibytes out of a session whose environment says otherwise.
//
// AND `BLOCKSIZE` DOES NOT REACH THE SIZE COLUMN, nor does `-k`, nor does
// `POSIXLY_CORRECT`. coreutils copies the resolved pair into its `file_*` pair
// only when `LS_BLOCK_SIZE` or `BLOCK_SIZE` was SET - either of them, even when
// the other is the one that answered - so `BLOCKSIZE=1M ls -ls` writes megabytes
// in the blocks column and bytes in the size column, in one row, and that is not
// a bug here. It is the reason this function fills two formats.
//
// THE VARIABLES ARE READ OFF THE SHELL, through `lookup`, for the reason
// `terminal_width` gives about `$COLUMNS`: they are the shell's own, `/bin/ls`
// would see them only if exported, and this runs inside the shell that owns
// them.
void lister::resolve_sizes(runtime::shell_state& state) {
	_blocks = size_format{};
	_sizes = size_format{};  // unit 1, no letter: the long format's raw bytes

	switch (_opts.sizes) {
	case size_style::human:
		_blocks = size_format{1, /*autoscale=*/true, /*letter=*/true, /*base_1024=*/true, false};
		_sizes = _blocks;
		return;
	case size_style::si:
		_blocks = size_format{1, /*autoscale=*/true, /*letter=*/true, /*base_1024=*/false, false};
		_sizes = _blocks;
		return;
	case size_style::sized:
		if (!read_block_size(_opts.block_size, _blocks)) {
			_bad_block_size = true;
			return;
		}
		_sizes = _blocks;
		return;
	case size_style::unset:
		break;
	}

	std::string_view text;
	const bool ls_set = state.lookup("LS_BLOCK_SIZE", text);
	std::string_view generic;
	const bool generic_set = state.lookup("BLOCK_SIZE", generic);
	std::string_view bsd;
	const bool bsd_set = state.lookup("BLOCKSIZE", bsd);
	if (!ls_set)
		text = generic_set ? generic : bsd;

	size_format chain{};
	if (!((ls_set || generic_set || bsd_set) && read_block_size(text, chain))) {
		std::string_view ignored;
		chain.unit = state.lookup("POSIXLY_CORRECT", ignored) ? 512 : 1024;
	}
	_blocks = chain;
	if (ls_set || generic_set)
		_sizes = chain;
	if (_opts.kibibytes)
		_blocks = size_format{1024, false, false, false, false};
}

// WHAT THE DATE COLUMN LOOKS LIKE (#223), ls.c's time-style region whole, and
// like it this runs ONLY under the long format - `ls --time-style=bogus` into
// a pipe exits 0 because nothing would have read the style, measured.
//
// The chain: `--time-style` or `--full-time` (one store between them, see
// `time_style_source`), else `TIME_STYLE` off the shell (the shell's own
// variable, for `terminal_width`'s reason about COLUMNS), else `locale`. Then
// the `posix-` rule, then a `+FORMAT` or one of the four words.
//
// `posix-` IS MAPPED ONTO `POSIXLY_CORRECT`, and this is the one deliberate
// translation in the region: coreutils' rule is "a posix- style takes effect
// only outside the POSIX locale" - `hard_locale (LC_TIME)` - and this shell
// HAS no LC_TIME, by the standing decision that it never calls `setlocale`
// (see `sort_entries`). The knob a lesh user has for "be POSIX about it" is
// `POSIXLY_CORRECT`, already honoured three functions up in the block-size
// chain, so a posix- style defers to THAT: set, the style is ignored and the
// traditional pair stands; unset, the prefix is stripped - repeatedly, as
// ls.c's `while` strips it - and the style takes effect. The visible
// divergence is one-sided and only under `LC_TIME=C`-like environments, where
// gls ignores the style unconditionally and this shell needs the variable to
// say so.
void lister::resolve_time_style(runtime::shell_state& state) {
	if (_shape != layout::long_form)
		return;

	std::string_view style;
	bool have = true;
	switch (_opts.style_from) {
	case time_style_source::flag: style = _opts.time_style; break;
	case time_style_source::full_time: style = "full-iso"; break;
	case time_style_source::none: have = state.lookup("TIME_STYLE", style); break;
	}

	bool posix_silenced = false;
	if (have) {
		while (style.size() >= 6 && style.substr(0, 6) == "posix-") {
			std::string_view ignored;
			if (state.lookup("POSIXLY_CORRECT", ignored)) {
				posix_silenced = true;  // the traditional pair stands
				break;
			}
			style.remove_prefix(6);
		}
	}

	if (have && !posix_silenced) {
		if (!style.empty() && style.front() == '+') {
			// `+FORMAT`, with ls.c's newline grammar: none and both rows share the
			// format, one and it SPLITS - old above, recent below - and a second
			// newline in the recent half is refused outright. The halves are views
			// into the argument (or the variable), never copies, which is also why
			// the environment's format needs no `xmemdup0` here.
			const std::string_view format = style.substr(1);
			const std::size_t split = format.find('\n');
			if (split == std::string_view::npos) {
				_time.old = format;
				_time.recent = format;
			} else {
				_time.old = format.substr(0, split);
				_time.recent = format.substr(split + 1);
				if (_time.recent.find('\n') != std::string_view::npos)
					_bad_time_style = true;
			}
		} else {
			switch (match_time_style_word(style)) {
			case named_time_style::full_iso:
				_time.old = "%Y-%m-%d %H:%M:%S.%N %z";
				_time.recent = _time.old;
				break;
			case named_time_style::long_iso:
				_time.old = "%Y-%m-%d %H:%M";
				_time.recent = _time.old;
				break;
			case named_time_style::iso:
				// THE ONE NAMED PAIR THAT DIFFERS, ls.c's own strings: the old row
				// is the date and a trailing space - its eleventh column, so both
				// rows are eleven wide and the block still lines up.
				_time.old = "%Y-%m-%d ";
				_time.recent = "%m-%d %H:%M";
				break;
			case named_time_style::locale:
				break;  // the traditional pair, argued at `kTraditionalTime`
			case named_time_style::invalid:
				_bad_time_style = true;
				break;
			}
		}
	}

	// `long_time_expected_width`, measured ONCE: the epoch through the old-row
	// format is what the numeric fallback pads to, so a `?` sits where a date
	// would. Zero when even the epoch will not render, exactly as in ls.c.
	_time_width = 0;
	std::tm tm{};
	std::time_t epoch = 0;
	char stamp[kTimeBufferSize];
	if (::localtime_r(&epoch, &tm) != nullptr) {
		const std::ptrdiff_t width = format_time(_time.old, tm, 0, stamp);
		if (width > 0)
			_time_width = static_cast<std::size_t>(width);
	}
}

// LS_COLORS, VERBATIM (#224): ls.c's parse_ls_color as one pass over the
// shell's variable. Two-letter keys against `kColorNames`, `*ext=seq` entries,
// the escape grammar in `funky_string` - and false is coreutils' "unparsable
// value for LS_COLORS environment variable": an unknown prefix or a broken
// escape poisons the WHOLE variable and colour is turned off, not the one
// entry skipped. That refusal is behavioural and is kept; the stderr warning
// beside it is not, for `terminal_width`'s reason about COLUMNS - a diagnostic
// on every `ls` of a session whose environment is junk is worse than the plain
// listing it falls back to, and the environment readers in this file answer
// junk the same way or the set reads as an accident.
bool lister::parse_ls_colors(std::string_view text) {
	_color_buf.clear();
	_color_buf.reserve(text.size());
	_color_exts.clear();

	std::size_t i = 0;
	while (i < text.size()) {
		if (text[i] == ':') {
			++i;
			continue;
		}
		std::size_t count = 0;
		if (text[i] == '*') {
			++i;
			color_ext entry;
			const std::size_t ext_at = _color_buf.size();
			if (!funky_string(text, i, /*equals_end=*/true, _color_buf, count))
				return false;
			entry.ext = std::string_view{_color_buf}.substr(ext_at, count);
			if (i >= text.size() || text[i] != '=')
				return false;
			++i;
			const std::size_t seq_at = _color_buf.size();
			if (!funky_string(text, i, /*equals_end=*/false, _color_buf, count))
				return false;
			entry.seq = std::string_view{_color_buf}.substr(seq_at, count);
			_color_exts.push_back(entry);
			continue;
		}
		// A two-letter key. Anything else - one letter, a third before the `=`,
		// a name not in the table - is the unrecognized prefix that poisons the
		// variable.
		if (i + 2 >= text.size() || text[i + 2] != '=')
			return false;
		std::size_t which = kColorKinds;
		for (std::size_t k = 0; k < kColorKinds; ++k)
			if (kColorNames[k][0] == text[i] && kColorNames[k][1] == text[i + 1]) {
				which = k;
				break;
			}
		if (which == kColorKinds)
			return false;
		i += 3;
		const std::size_t at = _color_buf.size();
		if (!funky_string(text, i, /*equals_end=*/false, _color_buf, count))
			return false;
		_color[which] = std::string_view{_color_buf}.substr(at, count);
	}

	// LATER DEFINITIONS WIN. ls.c gets this by PREPENDING each `*.ext` to its
	// linked list and matching head-first; a reversed vector is the same list.
	std::reverse(_color_exts.begin(), _color_exts.end());

	// ls.c's postprocess, ported whole: a duplicate spelling later in the walk
	// (= earlier in the variable) is unreachable and marked `ignore`; two CASES
	// of one extension naming DIFFERENT sequences make both exact-match, so
	// `*.tar=01;31:*.TAR=01;33` colours `x.tar` and `X.TAR` and leaves `x.TaR`
	// alone - all measured.
	for (std::size_t a = 0; a < _color_exts.size(); ++a) {
		color_ext& one = _color_exts[a];
		if (one.ignore)
			continue;
		bool case_ignored = false;
		for (std::size_t b = a + 1; b < _color_exts.size(); ++b) {
			color_ext& two = _color_exts[b];
			if (two.ignore || one.ext.size() != two.ext.size())
				continue;
			if (one.ext == two.ext) {
				two.ignore = true;
			} else if (ascii_case_equal(one.ext, two.ext)) {
				if (case_ignored) {
					two.ignore = true;
				} else if (one.seq == two.seq) {
					two.ignore = true;
					case_ignored = true;
				} else {
					one.exact = true;
					two.exact = true;
				}
			}
		}
	}

	// `ln=target`: the one sequence that is a WORD. The symlink takes its
	// TARGET's colour, which `color_of` reads through `file_or_link_mode`'s
	// rule, and a dangling link falls to `or` - or to nothing, when `or` is
	// unset, which is measured and looks odd on purpose.
	if (seq_of(color_kind::link) == "target")
		_link_as_target = true;
	return true;
}

// The DEFAULT palette's gate, ls.c's known_term_type: with LS_COLORS unset the
// built-in colours apply only where COLORTERM says anything at all or TERM
// matches dircolors' database. The variable is read off the SHELL for
// `terminal_width`'s reason, and copied out because fnmatch wants terminators.
[[nodiscard]] bool known_color_term(runtime::shell_state& state) {
	std::string_view term;
	if (!state.lookup("TERM", term) || term.empty())
		return false;
	char name[64];
	if (term.size() >= sizeof name)
		return false;
	std::memcpy(name, term.data(), term.size());
	name[term.size()] = '\0';
	for (const std::string_view pattern : kColorTerms)
		if (::fnmatch(pattern.data(), name, 0) == 0)
			return true;
	return false;
}

// LSCOLORS (#225): apple/FreeBSD ls's `parsecolors` (file_cmds print.c), the
// SEAM's second parser. The variable is 11 positions of fg/bg letter pairs -
// `a`-`h` name palette indices 0-7, `A`-`H` the same bold, `x` the terminal's
// default - and the parser is FORGIVING where LS_COLORS' is poisonous, because
// parsecolors is: a string shorter than 22 characters falls back to the
// BUILT-IN pair per missing position (so `LSCOLORS=Ex` recolours directories
// and leaves the other ten slots BSD's), a legacy digit `0`-`7` still names its
// index, and any other byte reads as `x`. The warnx beside each of those in
// print.c is dropped for `terminal_width`'s reason about COLUMNS; the RECOVERY
// is what is behavioural, and it is kept.
//
// Each position is translated to the equivalent SGR sequence and stored in the
// SAME `_color` slot LS_COLORS would fill, so everything downstream - the
// emission machinery, `color_of`'s classification - never asks where the
// palette came from. INDICES, NEVER RGB (the owner instruction kDefaultColors
// argues): bold is `1`, foreground `f` is `3f`, background `b` is `4b`, joined
// with `;` - the one SGR /bin/ls's termcap route writes as three sequences and
// its --color=always route as one, semantically identical either way.
//
// The 11 positions, in ls(1)'s documented order, named by the slot each fills.
// Position 10 is "writable+sticky" and 11 "writable, no sticky", which are
// GNU's `tw` and `ow` in that order. file_cmds' 12th pair (Darwin's dataless
// files) has no slot here because nothing in this lister classifies dataless -
// the pair parses by falling off the end of this table, exactly as a too-long
// LS_COLORS entry list would not.
inline constexpr std::size_t kLscolorsSlots = 11;
constexpr color_kind kLscolorsSlot[kLscolorsSlots] = {
	color_kind::dir,        // 1. directory
	color_kind::link,       // 2. symbolic link
	color_kind::sock,       // 3. socket
	color_kind::fifo,       // 4. pipe
	color_kind::exec,       // 5. executable
	color_kind::block,      // 6. block special
	color_kind::character,  // 7. character special
	color_kind::setuid,     // 8. setuid executable
	color_kind::setgid,     // 9. setgid executable
	color_kind::sticky_other_writable,  // 10. dir writable to others, sticky
	color_kind::other_writable,         // 11. dir writable to others, no sticky
};
// print.c's `defcolors`, first 11 pairs (the 12th, dataless `ah`, argued away
// above).
inline constexpr std::string_view kLscolorsDefaults = "exfxcxdxbxegedabagacad";

void lister::parse_lscolors(std::string_view text) {
	// BSD's model has no slot for plain files, orphans, missing targets, doors,
	// sticky-only directories, capabilities or hard links, and no extension
	// entries - so the GNU defaults for those go dark rather than leak into a
	// palette the user wrote in another grammar. A sticky-only directory
	// therefore wears the DIRECTORY colour, which is colortype's own answer,
	// and a dangling symlink wears `ln` (`or` unset keeps it there in
	// `color_of`, and keeps `_check_symlink_color` from paying target stats
	// nothing would read). The machinery slots - lc/rc/ec/rs/no/cl - keep their
	// defaults: they are how this renderer writes ANY palette.
	for (const color_kind k : {color_kind::file, color_kind::missing, color_kind::orphan,
	                           color_kind::door, color_kind::sticky, color_kind::capability,
	                           color_kind::multi_hardlink})
		_color[static_cast<std::size_t>(k)] = {};
	_color_exts.clear();
	_link_as_target = false;

	// The sequences live in `_color_buf` like LS_COLORS' would; the bound is
	// eleven of the widest sequence a pair can make (`1;3f;4b`, seven bytes),
	// reserved up front so the buffer never moves under the views.
	_color_buf.clear();
	_color_buf.reserve(kLscolorsSlots * 7);
	for (std::size_t i = 0; i < kLscolorsSlots; ++i) {
		// The slot answers to THIS grammar now, whatever GNU default it held.
		_color[static_cast<std::size_t>(kLscolorsSlot[i])] = {};
		// parsecolors' per-position fallback: a short string keeps the built-in
		// pair from this position on; an ODD length leaves a lone byte whose
		// partner reads as junk, which is print.c's own out-of-bounds NUL
		// answered the same way (`x`).
		char pair[2];
		if (text.size() <= 2 * i) {
			pair[0] = kLscolorsDefaults[2 * i];
			pair[1] = kLscolorsDefaults[2 * i + 1];
		} else {
			pair[0] = text[2 * i];
			pair[1] = 2 * i + 1 < text.size() ? text[2 * i + 1] : '\0';
		}
		bool bold = false;
		int index[2];
		for (int j = 0; j < 2; ++j) {
			const char c = pair[j];
			if (c >= 'a' && c <= 'h') {
				index[j] = c - 'a';
			} else if (c >= 'A' && c <= 'H') {
				index[j] = c - 'A';
				bold = true;
			} else if (c >= '0' && c <= '7') {
				index[j] = c - '0';  // the legacy spelling, honoured quietly
			} else {
				index[j] = -1;  // `x`, `X`, and parsecolors' answer to junk
			}
		}
		const std::size_t at = _color_buf.size();
		if (bold)
			_color_buf.push_back('1');
		for (int j = 0; j < 2; ++j) {
			if (index[j] < 0)
				continue;
			if (_color_buf.size() != at)
				_color_buf.push_back(';');
			_color_buf.push_back(j == 0 ? '3' : '4');
			_color_buf.push_back(static_cast<char>('0' + index[j]));
		}
		// A fully-default pair leaves the slot UNSET rather than set-empty:
		// /bin/ls still wraps such a name in a bare reset, and this renderer
		// deliberately writes nothing at all - `colored()` saying no is also
		// what keeps an `xx` setuid slot from eating the exec classification.
		if (_color_buf.size() != at)
			_color[static_cast<std::size_t>(kLscolorsSlot[i])] =
				std::string_view{_color_buf}.substr(at);
	}
}

// THE PALETTE SEAM (#224, for #225). This function is the ONE place the
// palette's SOURCE is chosen, and the owner decision on #181 (2026-08-31) is
// its spec: colour INPUT is source-based and flavour-independent - LS_COLORS
// honoured verbatim when set non-empty, else BSD's LSCOLORS (the 22-character
// fg/bg pairs), else the built-in table behind the COLORTERM/TERM gate. The
// LSCOLORS half arrived with #225 exactly as this seam promised: a second
// parser filling the same `_color` array this function already owns, and
// nothing else moved. Everything downstream reads `_color`/`_color_exts` and
// never asks where they came from.
void lister::resolve_palette(runtime::shell_state& state) {
	std::string_view text;
	if (state.lookup("LS_COLORS", text) && !text.empty()) {
		if (!parse_ls_colors(text)) {
			_color = kDefaultColors;  // half-written keys must not leak through
			_color_exts.clear();
			_link_as_target = false;
			_color_live = false;
		}
		return;
	}
	// LSCOLORS (#225), exactly where the seam said it would slot in. The same
	// set-non-empty test LS_COLORS gets above - the two sources answer the one
	// question the same way or the pair reads as an accident - and the same
	// return past the gate below: a user who SET the variable said what they
	// want, on a dumb TERM as anywhere. Set-empty falls through, like
	// LS_COLORS=''. LSCOLORS has no failure mode to handle: parsecolors
	// recovers per position (see parse_lscolors), never poisons.
	if (state.lookup("LSCOLORS", text) && !text.empty()) {
		parse_lscolors(text);
		return;
	}
	std::string_view colorterm;
	const bool believable = (state.lookup("COLORTERM", colorterm) && !colorterm.empty()) ||
	                        known_color_term(state);
	if (!believable)
		_color_live = false;
}

// WHEN THE COLOURS ARE ON (#224). An explicit WHEN - `--color`, `--zero`'s
// companion, the bsd flavour's `-G` - answers alone, ls.c's decode_switches
// resolution with `auto` asked here instead of there. UNSET is where the owner
// decision adds what GNU never had: CLICOLOR set (any value, presence is the
// fact) enables colour at a terminal, and CLICOLOR_FORCE set lifts the
// terminal requirement - which is apple file_cmds' do_color_from_env exactly
// (`getenv("CLICOLOR") && (isatty || getenv("CLICOLOR_FORCE"))`, measured
// against /bin/ls: CLICOLOR_FORCE ALONE does nothing there and does nothing
// here). Both flavours run this same chain; only `-G`'s row differs.
void lister::resolve_colors(runtime::shell_state& state, bool a_terminal) {
	std::string_view ignored_value;
	const bool clicolor = state.lookup("CLICOLOR", ignored_value);
	const bool clicolor_force = state.lookup("CLICOLOR_FORCE", ignored_value);
	const auto live = [&](when w, bool from_environment) {
		switch (w) {
		case when::never: return false;
		case when::always: return true;
		case when::automatic: return a_terminal;
		case when::unset: break;
		}
		return from_environment;
	};
	_color_live = live(_opts.color, clicolor && (a_terminal || clicolor_force));
	// No environment variable turns hyperlinks on; unset is off, as in ls.c.
	_hyperlink_live = live(_opts.hyperlink, false);

	if (_color_live)
		resolve_palette(state);
	if (_color_live) {
		// No tabs among the colour codes (ls.c: some terminal emulators cannot
		// take both on one line), and only while colour SURVIVED the palette
		// resolution - a gate-refused listing keeps its tabs, measured.
		_tab_stop = 0;
		// ls.c's check_symlink_mode, the colour half: the target stat is worth
		// taking exactly where a colour would read the answer. Note `ex` counts
		// only under ln=target - a plain `ex` never looks through a link.
		_check_symlink_color = colored(color_kind::orphan) ||
		                       (colored(color_kind::exec) && _link_as_target) ||
		                       (colored(color_kind::missing) && _shape == layout::long_form);
	}
	if (_hyperlink_live) {
		// The host's name goes in the URI so a remote terminal can tell local
		// files from its own; a machine that will not say leaves it empty, which
		// coreutils also treats as fine.
		char host[256] = {};
		if (::gethostname(host, sizeof host - 1) != 0)
			host[0] = '\0';
		_hostname.assign(host);
		char cwd[4096];
		_cwd.assign(::getcwd(cwd, sizeof cwd) != nullptr ? cwd : "");
	}
}

// Everything the parse could not decide on its own.
void lister::resolve(runtime::shell_state& state) {
	const bool a_terminal = ::isatty(STDOUT_FILENO) != 0;

	// THE `-1` RULE, undone. See `ls_opts::one_last`.
	_shape = _opts.shape;
	if (_opts.one_last && _shape != layout::long_form)
		_shape = layout::one_per_line;
	if (_shape == layout::undecided) {
		// POSIX'S DEFAULT, and the reason a shell script that pipes `ls` works:
		// `ls | while read f` is only correct because a pipe gets one name per
		// line, and a person at a terminal only ever wanted the columns.
		_shape = a_terminal ? layout::many_per_line : layout::one_per_line;
	}

	// THE EXPLICIT-TIME SORT (#221, inherited from #219's reading). ls.c: "if a
	// time type is explicitly specified (with -c, -u, or --time=) and we're not
	// showing a time (-l not specified), then sort by that time, rather than by
	// name" - so a bare `ls -u` is an atime SORT, and `ls -lu` is an atime
	// COLUMN in name order. ls.c's own comment says the behaviour is unspecified
	// by POSIX, and it is GNU's answer that is reproduced here. Any
	// sort asked for by name wins over it - that is `sort_given`, coreutils'
	// `0 <= sort_opt` - and the test reads the RESOLVED shape because coreutils
	// tests `format` after its own tty defaulting, so `ls -u` into a pipe sorts
	// by atime exactly as it does on a terminal.
	if (!_opts.sort_given && _opts.explicit_time && _shape != layout::long_form)
		_opts.sort_by = ordering::time;

	// `-q` is on by default at a terminal, per POSIX, and off into a pipe - where
	// a `?` would corrupt the very name a script is about to act on.
	// `--show-control-chars` and `--zero` write the third state and turn it off
	// at a terminal too.
	_hide_control = _opts.controls == control_chars::question_marks ||
	                (_opts.controls == control_chars::undecided && a_terminal);

	// THE QUOTING STYLE, in ls.c's order: an explicit flag - `--quoting-style`,
	// `-N`, `-Q`, `-b`, or `--zero`'s companion - then `QUOTING_STYLE` off the
	// shell (the shell's own variable, for `terminal_width`'s reason about
	// COLUMNS), then the FLAVOUR's tty default (quoting.h): gnu answers
	// shell-escape at a terminal the way coreutils has since 8.25, bsd keeps
	// #180's raw bytes with `-q` doing the protecting, and into a pipe both are
	// literal. The `?` substitution above is a separate store and stays on its
	// own default - `ls --quoting-style=literal` at a terminal still writes `?`
	// for a tab, measured.
	_quotes = _opts.quotes;
	if (_quotes == quote_style::undecided) {
		std::string_view style_word;
		if (state.lookup("QUOTING_STYLE", style_word))
			_quotes = match_quoting_word(style_word);
	}
	if (_quotes == quote_style::undecided)
		_quotes = default_quote_style<kGFlavor>(a_terminal);

	if (_opts.links == follow::undecided) {
		// coreutils' rule: a listing that describes the LINK does not follow it.
		_opts.links = (_opts.immediate_dirs || _opts.marks == indicator::classify ||
		               _shape == layout::long_form)
		                  ? follow::never
		                  : follow::operand_directories;
	}

	// `-w` BEATS BOTH THE TERMINAL AND THE VARIABLE, which is coreutils' order:
	// `width_opt` is consulted first and the environment is only asked when the
	// flag was absent. Zero is a real answer here and means no limit.
	_line_width = _opts.width_given ? _opts.line_width : terminal_width(state);
	_tab_stop = tab_stop(state);
	_eol = _opts.eol;
	resolve_sizes(state);
	resolve_time_style(state);
	// AFTER the tab stop and the follow rule, deliberately: colour zeroes the
	// tab stop (ls.c: "some terminal emulators can't handle the combination of
	// tabs and color codes on the same line"), and it does NOT touch
	// `dereference` - ls.c resolves DEREF_UNDEFINED without consulting
	// print_with_color, so `--color` changes nothing about which stat `-F` or
	// `-l` takes; what it adds is the TARGET stat `_check_symlink_color` asks
	// for in `gobble`, ls.c's check_symlink_mode.
	resolve_colors(state, a_terminal);
	_now = std::time(nullptr);

	// THE ALIGNMENT PAD IS A FACT OF THE STYLE AND THE FORMAT, ls.c's
	// align_variable_outer_quotes: only the ELIDE styles quote some names and not
	// others, so only they have anything to line up, and only the formats whose
	// columns a reader scans down - long, and the two column layouts while a line
	// length exists - pay the space. `-1`, `-m` and `-w 0` never pad, measured.
	_align_quotes = (_shape == layout::long_form ||
	                 ((_shape == layout::many_per_line || _shape == layout::horizontal) &&
	                  _line_width != 0)) &&
	                (_quotes == quote_style::shell || _quotes == quote_style::shell_escape);

	// gnulib's quote_these_too, as ls.c fills it: `-b` (and any spelling of the
	// escape style) escapes the space, and an indicator style that can hang a
	// mark on a name makes the mark's characters a reason to quote - so `x@y`
	// under `-F --quoting-style=shell` is `'x@y'` and a real symlink's `y@` is
	// not, distinguishable again. classify SKIPS the `*` - ls.c indexes
	// `"*=>@|"[indicator_style - file_type]` and classify is one past file-type -
	// which reads backwards and is measured: `-F` leaves `a*b` alone where
	// `--file-type` escapes it.
	_filename_force.clear();
	if (_quotes == quote_style::escape)
		_filename_force.push_back(' ');
	if (_opts.marks == indicator::file_type)
		_filename_force.append("*=>@|");
	else if (_opts.marks == indicator::classify)
		_filename_force.append("=>@|");

	// `-B` IS TWO PATTERNS AND NOT A FLAG, which is coreutils' own implementation
	// (`add_ignore_pattern ("*~"); add_ignore_pattern (".*~");`) and matters for
	// one visible reason: they go on the IGNORE list, which `-a` does not turn
	// off, so `ls -aB` shows `.hidden` and still hides `.hidden~`.
	if (_opts.backups) {
		_patterns.ignores.emplace_back("*~");
		_patterns.ignores.emplace_back(".*~");
	}

	// The long format's columns, in POSIX's order. #183 replaces this function
	// body with its own selection and nothing else in the printer moves.
	_order_size = 0;
	const auto push = [this](column c) { _order[_order_size++] = c; };
	if (_opts.inode)
		push(column::inode);
	if (_opts.blocks)
		push(column::blocks);
	push(column::permissions);
	push(column::links);
	if (!_opts.no_owner)
		push(column::owner);
	if (!_opts.no_group)
		push(column::group);
	push(column::size);
	push(column::date);
	push(column::name);
}

// coreutils' `gobble_file` decision, which is most of why a builtin `ls` is worth
// having: a plain `ls dir` reads the directory and writes the names, and never
// asks the filesystem a second question about any of them.
//
// THE NEW SORTS COST NOTHING HERE (#221): version, extension and width are all
// functions of the NAME, which is ls.c's `format_needs_stat` saying `sort_time`
// and `sort_size` and no other sort. `--group-directories-first` is the one
// addition, and only while a sort is on - under `--sort=none` the partition is
// inert (see `sort_entries`), so nothing reads the type and nothing pays for
// it. coreutils answers the same question with `d_type`, which `readdir` gives
// away free; this file's type oracle is the stat it already knows how to take,
// and grouping is an explicit, rare request where the extra syscall per entry
// buys the exact partition ls.c's `is_linked_directory` defines.
bool lister::needs_stat() const noexcept {
	// COLOUR STATS EVERYTHING (#224), and that is this port's one deliberate
	// widening of gobble_file's rule: ls.c dodges the stat wherever readdir's
	// `d_type` already answers, and pays it only for the classifications a type
	// cannot settle (ex/su/sg on regular files, ow/st/tw on directories - which
	// the DEFAULT palette colours, so a plain `ls --color` stats everything
	// there too). This lister's type oracle is the stat it already knows how to
	// take, and colour is a fact of the mode - one syscall per entry, where the
	// format demands it. `--hyperlink` follows ls.c's format_needs_stat.
	return _shape == layout::long_form || _opts.inode || _opts.blocks ||
	       _opts.marks != indicator::none || _opts.recursive || _opts.immediate_dirs ||
	       _opts.sort_by == ordering::time || _opts.sort_by == ordering::size ||
	       (_opts.group_dirs && _opts.sort_by != ordering::none) || _color_live ||
	       _hyperlink_live;
}

// coreutils' `file_ignored`, and the three tests are three different rules that
// only look like one (#219).
//
// IT IS ASKED ONLY OF A NAME `readdir` HANDED OVER. An OPERAND is never ignored -
// `ls -I '*' foo` lists `foo`, because the person named it - which is why this is
// called from the directory loop and not from `gobble`.
//
// THE DOT RULE FIRST, and `name[1 + (name[1] == '.')]` is coreutils' own trick
// for "is this exactly `.` or `..`": look one past the dot, and one further when
// that is another dot, and the name is one of the two iff what is there is the
// terminator. It is safe on a one-byte name because the terminator stops the
// second index from ever being read past.
//
// `--hide` IS THE ONE `-a` AND `-A` TURN OFF, and `--ignore` is the one they do
// not. That is the whole difference between the two lists and the reason there
// are two.
//
// `fnmatch` PER ENTRY IS PAID ONLY WHERE A PATTERN WAS GIVEN: both vectors are
// empty on an ordinary `ls`, so this costs the two `empty()` loops that do not
// run. FNM_PERIOD is coreutils' flag and matters - it stops `*` from matching a
// leading dot, so `--ignore='*'` still leaves `.` and `..` to the dot rule.
bool lister::ignored(const char* name) const noexcept {
	const auto matches = [name](const std::vector<std::string_view>& patterns) {
		for (const std::string_view pattern : patterns)
			if (::fnmatch(pattern.data(), name, FNM_PERIOD) == 0)
				return true;
		return false;
	};
	if (_opts.visibility != dot_files::all && name[0] == '.' &&
	    (_opts.visibility == dot_files::hidden || name[1 + (name[1] == '.')] == '\0'))
		return true;
	if (_opts.visibility == dot_files::hidden && matches(_patterns.hides))
		return true;
	return matches(_patterns.ignores);
}

void lister::failure(bool command_line, const char* what, const char* path, int error_number) {
	runtime::report("ls: %s %s: %s", what, path, std::strerror(error_number));
	// coreutils' two statuses, and the line between them is WHERE the name came
	// from: an operand the script named and could not reach is the script being
	// wrong (2), while an entry that appeared inside a directory and could not be
	// stat'd is the filesystem moving underneath a correct command (1).
	if (command_line)
		_status = 2;
	else if (_status == 0)
		_status = 1;
}

// One entry into `_files`, with the stat the format asks for and no other.
//
// `full_path` is what gets stat'd and `name` is what gets printed; they differ
// for an operand (`ls /tmp/x` prints `/tmp/x` and stats it) and agree inside a
// directory (`ls /tmp` prints `x` and stats `/tmp/x`).
void lister::gobble(std::string_view name, const char* full_path, bool command_line) {
	fileinfo f;
	f.name_at = _arena.size();
	f.name_size = name.size();
	_arena.append(name);
	_arena.push_back('\0');  // so `strcoll_l` can be handed the arena directly

	// AN OPERAND IS ALWAYS STAT'D, whatever the format wants, because the split
	// between the loose block and the directories is itself a question about the
	// operand's type - `ls foo` cannot know which half `foo` belongs to without
	// asking. Inside a directory the format decides, which is `gobble_file`'s
	// rule and the reason a plain `ls dir` asks nothing.
	if (command_line || needs_stat()) {
		int err = 0;
		bool via_lstat = false;
		switch (_opts.links) {
		case follow::always:
			err = ::stat(full_path, &f.st);
			break;
		case follow::operands:
		case follow::operand_directories:
			if (command_line) {
				err = ::stat(full_path, &f.st);
				// `-H` is done here. The DEFAULT follows a command-line symlink only
				// when it turned out to be a directory, and otherwise falls back to
				// the link itself - so `ls linktodir` lists the directory while
				// `ls linktofile` describes the file the link names.
				if (_opts.links == follow::operands)
					break;
				const bool needs_lstat = err != 0 ? errno == ENOENT : !S_ISDIR(f.st.st_mode);
				if (!needs_lstat)
					break;
			}
			[[fallthrough]];
		case follow::never:
		case follow::undecided:
			// `lstat`, not `stat`: a symlink is listed as the link it is, which is
			// what makes the `l` in the mode column mean anything.
			err = ::lstat(full_path, &f.st);
			via_lstat = true;
			break;
		}
#if defined(__linux__)
		// THE BIRTH TIME NEEDS A SECOND QUESTION HERE (#223): Linux's `struct
		// stat` has no birth member, only `statx` answers, and the answer is
		// parked in `st_mtim` - coreutils' own trick, safe while the selected
		// clock is birth because nothing then reads the modified clock (see
		// `birth_time_of`). coreutils replaces the stat with statx wholesale;
		// this asks TWICE, deliberately - porting `statx_to_stat` is a hundred
		// untestable lines on a macOS-only test machine, the extra syscall is
		// paid only under `--time=birth`, and the performance rule's "one
		// syscall per entry only where the format demands it" is exactly this:
		// birth is a fact one syscall cannot carry. A kernel or filesystem that
		// cannot say (statx failing, or the BTIME bit unanswered) leaves the
		// sentinel, so the row prints `?` rather than a fictitious date - and a
		// glibc too old to declare statx compiles the sentinel alone, the same
		// degradation at build time. `via_lstat` keeps the follow decision the
		// stat above already made.
		if (_opts.clock == time_field::birth && err == 0) {
			f.st.st_mtim.tv_sec = -1;
			f.st.st_mtim.tv_nsec = -1;
#ifdef STATX_BTIME
			struct statx stx {};
			if (::statx(AT_FDCWD, full_path, via_lstat ? AT_SYMLINK_NOFOLLOW : 0, STATX_BTIME,
			            &stx) == 0 &&
			    (stx.stx_mask & STATX_BTIME) != 0) {
				f.st.st_mtim.tv_sec = static_cast<std::time_t>(stx.stx_btime.tv_sec);
				f.st.st_mtim.tv_nsec = static_cast<long>(stx.stx_btime.tv_nsec);
			}
#endif
		}
#else
		(void)via_lstat;
#endif
		if (err != 0) {
			failure(command_line, "cannot access", full_path, errno);
			// AN OPERAND THAT COULD NOT BE REACHED IS NOT LISTED AT ALL, and the
			// two halves of that sentence are different cases.
			//
			// coreutils' `gobble_file` returns before the entry ever joins
			// `cwd_file`, so the diagnostic goes to standard error and standard
			// output says NOTHING about the name - which is what lets `ls a b >
			// names` leave a file the next command can read, and what stops a
			// listing from naming a path that is not there.
			//
			// An entry found INSIDE a directory is the other case and keeps its
			// row of `?`s: `readdir` already proved the name exists, so dropping it
			// would make the listing lie about what the directory holds. That is
			// the same line the exit status is drawn on, one function up.
			if (command_line) {
				_arena.resize(f.name_at);  // the name never joined the listing
				return;
			}
			f.stat_ok = false;
		} else {
			f.stat_ok = true;
			f.is_dir = S_ISDIR(f.st.st_mode);
			_total_blocks += static_cast<std::uintmax_t>(f.st.st_blocks);
		}
	}

	// The symlink's target, which only the long format writes. A `readlink` per
	// symlink and none per anything else.
	if (f.stat_ok && S_ISLNK(f.st.st_mode) && _shape == layout::long_form) {
		std::string target;
		target.resize(256);
		for (;;) {
			const ssize_t got = ::readlink(full_path, target.data(), target.size());
			if (got < 0) {
				failure(command_line, "cannot read symbolic link", full_path, errno);
				break;
			}
			if (static_cast<std::size_t>(got) < target.size()) {
				f.link_at = _arena.size();
				f.link_size = static_cast<std::size_t>(got);
				f.has_link = true;
				_arena.append(target.data(), static_cast<std::size_t>(got));
				_arena.push_back('\0');
				break;
			}
			// It filled the buffer, so it may have been truncated: ask again with
			// room to prove it was not.
			target.resize(target.size() * 2);
		}
		// `ls -l -F` marks the TARGET's type after the arrow, which is the one
		// place the long format looks past the link.
		if (f.has_link && _opts.marks != indicator::none) {
			struct stat target_stat {};
			if (::stat(full_path, &target_stat) == 0) {
				f.link_mode = target_stat.st_mode;
				f.link_mode_ok = true;
			}
		}
	}

	// `--group-directories-first` GROUPS A SYMLINK BY ITS TARGET (#221):
	// coreutils' `directories_first` sets `check_symlink_mode`, and
	// `is_linked_directory` then reads `S_ISDIR (f->linkmode)` - so a link to a
	// directory sits with the directories even under `-l`, where the entry
	// itself was lstat'd. That costs one `stat` per SYMLINK, only while grouping
	// is live (a sort is on - the same gate `needs_stat` uses), and only where
	// the long-format branch above did not already take it. #224 added the
	// COLOUR half of the same check_symlink_mode: a palette whose `or`, `mi` or
	// target-read `ex` would be consulted needs to know whether the target is
	// there, and `link_mode_ok` is ls.c's `linkok` - false is what sends a
	// symlink to the orphan colour.
	if (f.stat_ok && S_ISLNK(f.st.st_mode) && !f.link_mode_ok &&
	    ((_opts.group_dirs && _opts.sort_by != ordering::none) || _check_symlink_color)) {
		struct stat target_stat {};
		if (::stat(full_path, &target_stat) == 0) {
			f.link_mode = target_stat.st_mode;
			f.link_mode_ok = true;
		}
	}

	// THE BSD FACTS (#225), and ONLY the long format pays for them - the one
	// place the 11th mode column, `-@` and `-e` are ever read, which is apple
	// ls's own line (f_xattr/f_acl live inside printlong). The plain path never
	// reaches this, `command_line || needs_stat()` notwithstanding: a stat'd
	// operand in a column listing still asks the filesystem nothing here.
	if (f.stat_ok && _shape == layout::long_form)
		gobble_bsd_facts(f, full_path);

	// `--hyperlink`'s URI wants the file's one true name (#224): canonical,
	// absolute, symlinks resolved - so two terminals looking at two spellings
	// of a path open the same file. The path goes to the arena RAW; the
	// %-escape runs where the URI is written.
	if (_hyperlink_live) {
		canonical_path(full_path, _hyper_out);
		f.hyper_at = _arena.size();
		f.hyper_size = _hyper_out.size();
		f.has_hyper = true;
		_arena.append(_hyper_out);
	}

	measure(f);
	_files.push_back(f);
}

// THE BSD FACTS OF ONE ENTRY (#225), apple ls.c's xattr/ACL region in
// display(), called only under the long format (see the call site's comment).
// The budget is the ticket's and the file's: ONE extra syscall pair per entry -
// `listxattr` and the ACL question - plus, only where `-@` asked, a `getxattr`
// per attribute NAME, which is apple ls's own bill for the sizes it prints.
//
// The mode marker's precedence is display()'s, read off the source: xattrs
// beat the ACL (`xattr_size > 0` answers `@` before `np->acl` answers `+`),
// and a file with both wears `@` - measured against /bin/ls, whose every
// sandbox-provenance-stamped file demonstrates it. The NOFOLLOW spelling is
// unconditional exactly as ls.c's is: the long format lstat'd the entry, so
// the attributes described are the entry's own, symlink or not.
void lister::gobble_bsd_facts(fileinfo& f, const char* full_path) {
#if defined(__APPLE__)
	ssize_t xattr_size = ::listxattr(full_path, nullptr, 0, XATTR_NOFOLLOW);
	if (xattr_size < 0)
		xattr_size = 0;  // ls.c zeroes every failure; a refused list is no list
	if (xattr_size > 0 && _opts.list_xattrs) {
		// The names for `-@`, into the arena; the size of each via `getxattr`
		// with a null buffer, into `_xattr_sizes` - a failed size is the -1
		// apple ls stores and prints, reproduced rather than prettied.
		_xattr_scratch.resize(static_cast<std::size_t>(xattr_size));
		const ssize_t got =
			::listxattr(full_path, _xattr_scratch.data(), _xattr_scratch.size(), XATTR_NOFOLLOW);
		if (got > 0) {
			f.xattr_at = _arena.size();
			f.xattr_bytes = static_cast<std::size_t>(got);
			_arena.append(_xattr_scratch.data(), f.xattr_bytes);
			f.xattr_sizes_at = _xattr_sizes.size();
			const char* name = _xattr_scratch.data();
			const char* const end = name + got;
			while (name < end) {
				_xattr_sizes.push_back(::getxattr(full_path, name, nullptr, 0, 0, XATTR_NOFOLLOW));
				++f.xattr_count;
				name += std::strlen(name) + 1;
			}
		}
	}
	// "symlinks can not have ACLs" - ls.c's comment on this very call, and why
	// the `_link_np` spelling asks about the entry itself. An ACL with no
	// entries reads as no ACL, its test too.
	acl_t acl = ::acl_get_link_np(full_path, ACL_TYPE_EXTENDED);
	if (acl != nullptr) {
		acl_entry_t first = nullptr;
		if (::acl_get_entry(acl, ACL_FIRST_ENTRY, &first) != 0) {
			::acl_free(acl);
			acl = nullptr;
		}
	}
	if (xattr_size > 0)
		f.mode_marker = '@';
	else if (acl != nullptr)
		f.mode_marker = '+';
	if (acl != nullptr) {
		if (_opts.list_acl) {
			// `acl_to_text` is the ONE allocation this file's print paths
			// permit, because it is the platform API's own and it is freed
			// before this function returns; the bytes live on in the arena.
			ssize_t length = 0;
			if (char* text = ::acl_to_text(acl, &length); text != nullptr) {
				if (length > 0) {
					f.acl_at = _arena.size();
					f.acl_size = static_cast<std::size_t>(length);
					_arena.append(text, f.acl_size);
				}
				::acl_free(text);
			}
		}
		::acl_free(acl);
	}
#elif defined(__linux__)
	// Linux, correct by inspection (#181's portability rule): ONE `llistxattr`
	// answers both columns, because a POSIX ACL there IS the
	// `system.posix_acl_access` attribute (`system.posix_acl_default` for a
	// directory's inherited half) - so `@` is any OTHER name in the list, `+`
	// is either ACL name, and the precedence is file_cmds' as above. `-@`
	// prints the list verbatim, ACL attributes included - they are attributes,
	// and hiding them would make the listing lie about what `llistxattr` says.
	// `-e` prints nothing here: rendering the ACL means libacl's acl_to_text,
	// a dependency this builtin does not take.
	ssize_t list_size = ::llistxattr(full_path, nullptr, 0);
	if (list_size > 0) {
		_xattr_scratch.resize(static_cast<std::size_t>(list_size));
		const ssize_t got =
			::llistxattr(full_path, _xattr_scratch.data(), _xattr_scratch.size());
		if (got > 0) {
			bool plain_xattr = false;
			bool posix_acl = false;
			if (_opts.list_xattrs) {
				f.xattr_at = _arena.size();
				f.xattr_bytes = static_cast<std::size_t>(got);
				_arena.append(_xattr_scratch.data(), f.xattr_bytes);
				f.xattr_sizes_at = _xattr_sizes.size();
			}
			const char* name = _xattr_scratch.data();
			const char* const end = name + got;
			while (name < end) {
				const std::string_view one{name};
				if (one == "system.posix_acl_access" || one == "system.posix_acl_default")
					posix_acl = true;
				else
					plain_xattr = true;
				if (_opts.list_xattrs) {
					_xattr_sizes.push_back(::lgetxattr(full_path, name, nullptr, 0));
					++f.xattr_count;
				}
				name += one.size() + 1;
			}
			if (plain_xattr)
				f.mode_marker = '@';
			else if (posix_acl)
				f.mode_marker = '+';
		}
	}
#else
	(void)f;
	(void)full_path;
#endif
}

// The display width of what will be printed, computed ONCE per entry. coreutils
// recomputes it inside the column solver's inner loop, which is O(entries x
// candidate column counts) calls into the width tables; caching it here makes the
// solver arithmetic and nothing else.
void lister::measure(fileinfo& f) {
	// THE QUOTED NAME IS WHAT IS MEASURED (#222), or the columns drift: `'a b'`
	// is two cells wider than `a b`, and a solver fed the raw width would wrap a
	// line the printer then overflows.
	const std::string_view text = shown(name_of(f), _filename_force, _scratch, &f.quoted);
	// The CLUSTER width and not the byte count (#108): a name with a combining
	// mark in it occupies fewer cells than it has bytes, and a column layout that
	// counted bytes would leave the terminal's cursor somewhere else than the
	// listing thinks.
	f.width = static_cast<std::size_t>(grapheme::string_width(text));
	if (type_indicator(_opts.marks, f.stat_ok, f.st.st_mode) != '\0')
		++f.width;

	number_buffer buffer;
	if (_opts.inode)
		f.inode_digits = f.stat_ok ? unsigned_text(f.st.st_ino, buffer).size() : 1;
	if (_opts.blocks) {
		size_buffer sized;
		f.block_digits = f.stat_ok ? blocks_text(f, sized).size() : 1;
	}
}

// The name as it will be printed: the quote pass (#222), then `-q`'s
// substitution over the QUOTED bytes - ls.c's order, see the comment above
// `is_control_byte`'s readers. Returns the argument untouched when neither pass
// changed anything, which is every name on a normal filesystem under the
// default styles, so `scratch` is written only for the names that need it - the
// same no-per-name-allocation shape `printable` had, with the quote pass now
// inside it.
std::string_view lister::shown(std::string_view raw, std::string_view force,
                               std::string& scratch, bool* quoted) const {
	const bool rewritten = quote_name(raw, _quotes, force, scratch);
	if (quoted != nullptr)
		*quoted = rewritten;
	if (_hide_control) {
		if (!rewritten) {
			if (!has_control_bytes(raw))
				return raw;
			scratch.assign(raw);
		}
		for (char& c : scratch)
			if (is_control_byte(static_cast<unsigned char>(c)))
				c = '?';
		return scratch;
	}
	return rewritten ? std::string_view{scratch} : raw;
}

// WHICH SEQUENCE A FILE WEARS, ls.c's get_color_indicator whole. Null data
// means "no colour" and empty-but-set means "an empty sequence, still wrapped
// in lc/rc" - the two ARE different, see kDefaultColors. `symlink_target` is
// the long format's second call, for the name after the arrow: there the mode
// is the TARGET's and a target that could not be statted is what `mi` paints.
std::string_view lister::color_of(const fileinfo& f, bool symlink_target) const {
	std::string_view name;
	mode_t mode;
	// ls.c's `linkok`, three-valued at exactly one call site: for the file
	// itself it is a bool (did the target stat succeed - false covers "nobody
	// asked", which check_symlink_mode makes the same thing); for the target
	// print it is 0 or -1, and -1 is the nonexistent file `mi` names.
	int linkok;
	if (symlink_target) {
		name = link_of(f);
		mode = f.link_mode;
		linkok = f.link_mode_ok ? 0 : -1;
	} else {
		name = name_of(f);
		// file_or_link_mode: under `ln=target` a healthy symlink is judged - and
		// coloured - as the thing it points at.
		mode = _link_as_target && f.link_mode_ok ? f.link_mode : f.st.st_mode;
		linkok = f.link_mode_ok ? 1 : 0;
	}

	color_kind type;
	if (linkok == -1 && colored(color_kind::missing)) {
		type = color_kind::missing;
	} else if (!f.stat_ok) {
		// ls.c falls back to readdir's d_type here; this lister stats every
		// entry while colour is live (see needs_stat), so no stat means the
		// filesystem refused - filetype `unknown`, whose slot in ls.c's
		// filetype_indicator table is C_ORPHAN.
		type = color_kind::orphan;
	} else if (S_ISREG(mode)) {
		type = color_kind::file;
		if ((mode & S_ISUID) != 0 && colored(color_kind::setuid))
			type = color_kind::setuid;
		else if ((mode & S_ISGID) != 0 && colored(color_kind::setgid))
			type = color_kind::setgid;
		// ls.c tests has_capability here; reading it is a per-entry xattr call
		// for a key dircolors DISABLES by default, so `ca` parses and never
		// classifies - the divergence is visible only to someone who set `ca=`
		// on a file with a capability, on Linux, by hand.
		else if ((mode & (S_IXUSR | S_IXGRP | S_IXOTH)) != 0 && colored(color_kind::exec))
			type = color_kind::exec;
		else if (f.st.st_nlink > 1 && colored(color_kind::multi_hardlink))
			type = color_kind::multi_hardlink;
	} else if (S_ISDIR(mode)) {
		type = color_kind::dir;
		if ((mode & S_ISVTX) != 0 && (mode & S_IWOTH) != 0 &&
		    colored(color_kind::sticky_other_writable))
			type = color_kind::sticky_other_writable;
		else if ((mode & S_IWOTH) != 0 && colored(color_kind::other_writable))
			type = color_kind::other_writable;
		else if ((mode & S_ISVTX) != 0 && colored(color_kind::sticky))
			type = color_kind::sticky;
	} else if (S_ISLNK(mode)) {
		type = color_kind::link;
	} else if (S_ISFIFO(mode)) {
		type = color_kind::fifo;
	} else if (S_ISSOCK(mode)) {
		type = color_kind::sock;
	} else if (S_ISBLK(mode)) {
		type = color_kind::block;
	} else if (S_ISCHR(mode)) {
		type = color_kind::character;
	} else {
		type = color_kind::orphan;  // "a file of some other type", ls.c's words
	}

	// The suffix, only while still a plain C_FILE - which is why `ex=00` hands
	// an executable BACK to its extension entry (is_colored said no) while
	// `ex=01;32` keeps it, both measured. The list is already head-first (later
	// definitions win); `exact` and `ignore` are the postprocess's.
	if (type == color_kind::file) {
		for (const color_ext& entry : _color_exts) {
			if (entry.ignore || entry.ext.size() > name.size())
				continue;
			const std::string_view tail = name.substr(name.size() - entry.ext.size());
			if (entry.exact ? tail == entry.ext : ascii_case_equal(tail, entry.ext))
				return entry.seq;
		}
	}

	// The orphan adjustment: a symlink whose target is not there - or was never
	// asked after, which check_symlink_mode makes the same - falls to `or`
	// exactly when something would read the answer. With `or` unset AND
	// `ln=target`, that is a dangling link wearing NO colour at all, measured.
	if (type == color_kind::link && linkok != 1 &&
	    (_link_as_target || colored(color_kind::orphan)))
		type = color_kind::orphan;

	return seq_of(type);
}

// ---------------------------------------------------------------------------
// Writing the colours and the hyperlinks (#224)
// ---------------------------------------------------------------------------

// ls.c's put_indicator: the FIRST sequence of the invocation is preceded by a
// reset (`prep_non_filename_text`), so whatever colour the prompt left behind
// does not bleed into the listing. ls.c also installs signal handlers here to
// restore the terminal if `ls` is stopped mid-listing; a BUILTIN does not own
// the process's signal dispositions - the shell does - so that half stays out.
void lister::put_indicator(std::string_view s) {
	if (!_used_color) {
		_used_color = true;
		prep_plain();
	}
	if (!s.empty())
		std::fwrite(s.data(), 1, s.size(), stdout);
}

// prep_non_filename_text: `ec` when the user defined one, else lc+rs+rc.
void lister::prep_plain() {
	if (seq_of(color_kind::end).data() != nullptr) {
		put_indicator(seq_of(color_kind::end));
	} else {
		put_indicator(seq_of(color_kind::left));
		put_indicator(seq_of(color_kind::reset));
		put_indicator(seq_of(color_kind::right));
	}
}

// set_normal_color: what the NON-name text wears when `no` is set - the frills
// before a name, the whole leading half of a long row.
void lister::set_normal() {
	if (_color_live && colored(color_kind::normal)) {
		put_indicator(seq_of(color_kind::left));
		put_indicator(seq_of(color_kind::normal));
		put_indicator(seq_of(color_kind::right));
	}
}

// print_color_indicator: an active `no` colour is reset first (lc+rc alone,
// `\033[m`, measured), "so not dealing with attribute combinations" - ls.c's
// own words - then lc+seq+rc.
void lister::start_color(std::string_view seq) {
	if (colored(color_kind::normal)) {
		put_indicator(seq_of(color_kind::left));
		put_indicator(seq_of(color_kind::right));
	}
	put_indicator(seq_of(color_kind::left));
	put_indicator(seq);
	put_indicator(seq_of(color_kind::right));
}

// RFC 3986's unreserved set and nothing else - alnum, `~ - . _`, plus the `/`
// of a path - everything else `%xx`, lower-case, byte by byte. ls.c's
// file_escape, emitted straight to stdout instead of through a malloc'd copy.
void lister::write_uri_escaped(std::string_view text, bool is_path) const {
	for (const char c : text) {
		const unsigned char u = static_cast<unsigned char>(c);
		const bool safe = (u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') ||
		                  (u >= '0' && u <= '9') || u == '~' || u == '-' || u == '.' ||
		                  u == '_' || (is_path && c == '/');
		if (safe)
			std::fputc(c, stdout);
		else
			std::printf("%%%02x", u);
	}
}

void lister::hyperlink_open(const fileinfo& f) {
	std::fwrite("\033]8;;file://", 1, 12, stdout);
	write_uri_escaped(_hostname, /*is_path=*/false);
	const std::string_view path = hyper_of(f);
	if (path.empty() || path.front() != '/')
		std::fputc('/', stdout);
	write_uri_escaped(path, /*is_path=*/true);
	std::fwrite("\033\\", 1, 2, stdout);
}

// THE NAME, DRESSED (#224): the core of ls.c's quote_name +
// print_name_with_quoting, shared by every format. `text` is the QUOTED name
// (`shown` already ran - colour wraps AFTER quoting and after measurement, so
// the widths the column solver used cannot see an escape by construction), and
// `padded` is whether the caller wrote the alignment space, which ls.c counts
// into the wrap test's length.
void lister::write_decorated(const fileinfo& f, bool symlink_target, std::string_view text,
                             bool quoted, std::size_t start_col, std::size_t padded) {
	const std::string_view seq =
		_color_live ? color_of(f, symlink_target) : std::string_view{};
	const bool coloring =
		_color_live && (seq.data() != nullptr || colored(color_kind::normal));
	if (_color_live && seq.data() != nullptr)
		start_color(seq);

	const bool hyper = _hyperlink_live && f.has_hyper;
	// ls.c keeps a quoted name's OUTER QUOTES outside the URI while the block
	// is aligning quotes, so the underlined link text starts where the padded
	// names' first letters do.
	const bool skip_quotes =
		hyper && _align_quotes && _some_quoted && quoted && text.size() >= 2;
	if (hyper) {
		if (skip_quotes)
			std::fputc(text.front(), stdout);
		hyperlink_open(f);
	}
	const std::string_view body =
		skip_quotes ? text.substr(1, text.size() - 2) : text;
	std::fwrite(body.data(), 1, body.size(), stdout);
	if (hyper) {
		std::fwrite("\033]8;;\033\\", 1, 7, stdout);
		if (skip_quotes)
			std::fputc(text.back(), stdout);
	}

	if (coloring) {
		prep_plain();
		// The clear-to-eol, with ls.c's own approximation kept: BYTE length,
		// "because we only output the sequence if the name _might_ wrap".
		const std::size_t length = text.size() + padded;
		if (_line_width != 0 && length != 0 &&
		    start_col / _line_width != (start_col + length - 1) / _line_width)
			put_indicator(seq_of(color_kind::clear_line));
	}
}

// canonicalize_filename_mode (CAN_MISSING), the slice `--hyperlink` needs:
// resolve every symlink that exists, keep the leaf that does not - so `link ->
// plain` links to `.../plain` and a dangling `link -> nosuch` links to
// `.../nosuch`, both measured against gls. realpath answers whole paths whose
// every component exists; a missing or dangling LEAF is resolved by hand -
// parent through realpath, the leaf's own symlink chain followed step by step,
// bounded the way every symlink walk must be.
void lister::canonical_path(const char* full_path, std::string& out) {
	std::string& work = _hyper_work;
	if (full_path[0] == '/') {
		work.assign(full_path);
	} else {
		work.assign(_cwd);
		if (work.empty() || work.back() != '/')
			work.push_back('/');
		work.append(full_path);
	}
	char resolved[4096];
	for (int hops = 0; hops < 32; ++hops) {
		if (::realpath(work.c_str(), resolved) != nullptr) {
			out.assign(resolved);
			return;
		}
		const std::size_t slash = work.find_last_of('/');
		_hyper_leaf.assign(work, slash + 1, std::string::npos);
		work.resize(slash == 0 ? 1 : slash);  // the parent; "/" survives whole
		if (::realpath(work.c_str(), resolved) != nullptr)
			work.assign(resolved);
		if (work.back() != '/')
			work.push_back('/');
		work.append(_hyper_leaf);  // parent canonical, leaf reattached
		struct stat leaf_stat {};
		if (::lstat(work.c_str(), &leaf_stat) == 0 && S_ISLNK(leaf_stat.st_mode)) {
			char target[4096];
			const ssize_t got = ::readlink(work.c_str(), target, sizeof target - 1);
			if (got > 0) {
				target[got] = '\0';
				work.resize(work.size() - _hyper_leaf.size());  // back to parent/
				if (target[0] == '/')
					work.assign(target);
				else
					work.append(target);
				continue;  // and resolve what the link named
			}
		}
		out.assign(work);
		return;
	}
	out.assign(work);  // a symlink loop; the last spelling is the honest answer
}

// ---------------------------------------------------------------------------
// The order
// ---------------------------------------------------------------------------

void lister::sort_entries() {
	// `--sort=none` LEAVES `readdir`'S ORDER ALONE - AND SO DOES EVERYTHING
	// ELSE: `-r` has nothing to reverse, and `--group-directories-first` does
	// not partition either, which is measured and is ls.c's own shape rather
	// than a judgment call - `sort_files` returns before the `_df_` comparator
	// variants are ever consulted, and coreutils' `--help` says it out loud:
	// "any use of --sort=none (-U) disables grouping".
	if (_opts.sort_by == ordering::none)
		return;

	// LOCALE COLLATION, through `strcoll_l` on a locale resolved from the
	// environment (#218). #180 routed this through plain `strcoll` and said it was
	// byte order "until the shell calls `setlocale`" - and the shell still does
	// not, deliberately: a global `setlocale` would move regex ranges, ctype and
	// pattern matching everywhere at once. `collate::locale()` is the other
	// answer, an object rather than a mode, and it reaches this one comparison and
	// nothing else in the shell. See `substrate/collate.h` for why it lives there
	// and why its mask names LC_CTYPE as well as LC_COLLATE.
	//
	// RESOLVED ONCE PER SORT, not once per comparison: the helper reads four
	// environment variables to decide whether its cache is still good, which is
	// free next to the `opendir` that produced these names and would not be free
	// inside an O(n log n) comparator.
	//
	// A NULL LOCALE IS BYTE ORDER, because `strcoll_l` with one is undefined.
	// `newlocale` fails when the environment names a locale the system does not
	// have, and byte order is what `/bin/ls` gives under `LC_ALL=C` - so the
	// degradation is a locale a user can recognise rather than a second sort.
	//
	// The NAME TIE-BREAK on every other key is #180's and stands: `ls -t` over
	// files written in the same second must be reproducible, which a bare time
	// comparison is not - and that tie-break collates too, so `-t`, `-S`, `-X`
	// and `--sort=width` all fall back to the same order a plain `ls` gives, on
	// the entries their own key cannot separate. THE ONE EXCEPTION IS `-v`,
	// coreutils' own: `cmp_version` pairs `filevercmp` with `strcmp` and never
	// `strcoll`, because a version order that moved with the locale would not be
	// a version order - so its tie-break is bytes, and this file grows no second
	// `strcoll` path for it (#218's comparator stays the only one).
	const char* const base = _arena.data();
	const ::locale_t collation = collate::locale();
	const auto collate_names = [collation](const char* left, const char* right) {
		return collation != nullptr ? ::strcoll_l(left, right, collation)
		                            : std::strcmp(left, right);
	};
	// THE SORT KEY, THREE-WAY, coreutils' `cmp_*` family under one switch. Each
	// case answers only where its key separates the two entries; falling off the
	// switch is the collated name tie-break they share.
	const auto keyed = [&, base](const fileinfo& a, const fileinfo& b) -> int {
		const char* const left = base + a.name_at;
		const char* const right = base + b.name_at;
		switch (_opts.sort_by) {
		case ordering::time: {
			// Whole timespecs, as `timespec_cmp` compares them - see `time_ns_of`.
			const std::time_t ta = time_of(a.st, _opts.clock);
			const std::time_t tb = time_of(b.st, _opts.clock);
			if (ta != tb)
				return ta > tb ? -1 : 1;  // newest first
			const long na = time_ns_of(a.st, _opts.clock);
			const long nb = time_ns_of(b.st, _opts.clock);
			if (na != nb)
				return na > nb ? -1 : 1;
			break;
		}
		case ordering::size:
			if (a.st.st_size != b.st.st_size)
				return a.st.st_size > b.st.st_size ? -1 : 1;  // largest first
			break;
		case ordering::version: {
			// `cmp_version`, whole: filevercmp, then BYTES - see the collation
			// comment above for why this one key never collates.
			const int diff = filevercmp(name_of(a), name_of(b));
			return diff != 0 ? diff : std::strcmp(left, right);
		}
		case ordering::extension: {
			// `cmp_extension`: the extension IS the last `.` and everything after
			// it - `strrchr`, so `.bashrc` is all extension and `a.tar.gz` is
			// `.gz` - and a name without one carries the empty extension, which
			// collates before every non-empty one. The extensions are collated
			// exactly as the names are: same comparator, no second path.
			const char* const ea = std::strrchr(left, '.');
			const char* const eb = std::strrchr(right, '.');
			if (const int diff = collate_names(ea != nullptr ? ea : "", eb != nullptr ? eb : "");
			    diff != 0)
				return diff;
			break;
		}
		case ordering::width: {
			// `cmp_width` reads the width ls.c CACHES, `fileinfo_name_width` -
			// the printed name alone, before `length_of_file_name_and_frills`
			// adds the indicator - so `-F --sort=width` ranks `b/` with the
			// one-column names, measured. `f.width` here includes the mark
			// (`measure` adds it for the column solver, which does want it), so
			// the key subtracts what `measure` added.
			//
			// THE WIDTH IS ALWAYS THE UTF-8 WIDTH, which is `measure`'s standing
			// decision (#108, and `-q`'s comment above) and diverges from GNU in
			// exactly one locale: under `LC_ALL=C` gls counts a byte it cannot
			// decode as ZERO columns, so `日本` sorts ahead of `ab` there. The
			// shell never calls `setlocale` and treats every name as UTF-8
			// everywhere else - the column solver, `-q`, the editor - and a sort
			// key that disagreed with the solver's own cells would misalign the
			// very listing it ordered. Under a UTF-8 locale the two agree byte
			// for byte, measured.
			const auto name_cells = [this](const fileinfo& f) {
				return f.width -
				       (type_indicator(_opts.marks, f.stat_ok, f.st.st_mode) != '\0' ? 1 : 0);
			};
			const std::size_t wa = name_cells(a);
			const std::size_t wb = name_cells(b);
			if (wa != wb)
				return wa < wb ? -1 : 1;  // narrowest first
			break;
		}
		case ordering::name:
		case ordering::none:
			break;
		}
		return collate_names(left, right);
	};
	// `-r` REVERSES THE WHOLE KEY, tie-break included, which is what coreutils'
	// `rev_*` variants do by swapping their arguments - reversing only the
	// primary key would leave `ls -rt` grouping equal times forwards inside a
	// backwards listing. THE PARTITION IS OUTSIDE THE REVERSAL: ls.c's
	// `rev_..._df_` wrappers put `dirfirst_check` around the already-reversed
	// comparator, so `ls -r --group-directories-first` keeps the directories on
	// top and reverses each half in place, measured. A directory is anything
	// whose OWN stat said so plus a symlink whose TARGET did - coreutils'
	// `is_linked_directory`, whose `linkmode` is the target stat `gobble` took
	// exactly when grouping was live.
	const auto linked_directory = [](const fileinfo& f) {
		return f.is_dir || (f.link_mode_ok && S_ISDIR(f.link_mode));
	};
	const bool group = _opts.group_dirs;
	const bool reverse = _opts.reverse;
	std::sort(_files.begin(), _files.end(), [&](const fileinfo& a, const fileinfo& b) {
		if (group) {
			const bool a_dir = linked_directory(a);
			if (a_dir != linked_directory(b))
				return a_dir;  // directories first, whatever `-r` says
		}
		return (reverse ? keyed(b, a) : keyed(a, b)) < 0;
	});
}

// ---------------------------------------------------------------------------
// The formats
// ---------------------------------------------------------------------------

void lister::measure_frills() {
	_inode_width = 0;
	_block_width = 0;
	// A PER-BLOCK FACT, like the frill widths around it: `ls -l a_dir b_dir` pads
	// each directory's unquoted names only when that directory has a quoted one,
	// which is why this is not resolved once per invocation.
	_some_quoted = false;
	for (const fileinfo& f : _files) {
		_inode_width = std::max(_inode_width, f.inode_digits);
		_block_width = std::max(_block_width, f.block_digits);
		_some_quoted = _some_quoted || f.quoted;
	}
}

// coreutils' `length_of_file_name_and_frills`. The `-i` and `-s` columns are
// padded to the block's width in every format but `-m`, where there are no
// columns to line up.
std::size_t lister::entry_width(const fileinfo& f, bool padded_frills) const {
	std::size_t width = f.width;
	if (_opts.inode)
		width += 1 + (padded_frills ? _inode_width : f.inode_digits);
	if (_opts.blocks)
		width += 1 + (padded_frills ? _block_width : f.block_digits);
	// The alignment pad is part of the entry's width or the column solver would
	// hand out cells one narrower than the printer fills. `_align_quotes` is
	// false for every format that reaches here without printing the pad (`-m`,
	// and the `-w 0` separator form), so no caller needs to know which it got.
	if (_align_quotes && _some_quoted && !f.quoted)
		++width;
	return width;
}

void lister::print_name(const fileinfo& f, bool padded_frills, std::size_t start_col) {
	// print_file_name_and_frills opens with set_normal_color, so under a `no`
	// key the frills wear the normal colour too - measured, `-is` included.
	set_normal();
	number_buffer buffer;
	if (_opts.inode) {
		const std::string_view text = f.stat_ok ? unsigned_text(f.st.st_ino, buffer) : "?";
		std::printf("%*.*s ", static_cast<int>(padded_frills ? _inode_width : 0),
		            static_cast<int>(text.size()), text.data());
	}
	size_buffer sized;
	if (_opts.blocks) {
		const std::string_view text = f.stat_ok ? blocks_text(f, sized) : "?";
		std::printf("%*.*s ", static_cast<int>(padded_frills ? _block_width : 0),
		            static_cast<int>(text.size()), text.data());
	}
	// The pad lands immediately before the name - AFTER the frills, and BEFORE
	// the colour - so a mixed block reads `'a b'` over ` zz` with the opening
	// characters aligned, which is the whole point of the space (see
	// fileinfo::quoted), and the space itself stays uncoloured.
	std::size_t padded = 0;
	if (_align_quotes && _some_quoted && !f.quoted) {
		std::fputc(' ', stdout);
		padded = 1;
	}
	const std::string_view text = shown(name_of(f), _filename_force, _scratch);
	write_decorated(f, /*symlink_target=*/false, text, f.quoted, start_col, padded);
	// The indicator comes AFTER the colour ends: `sub/` is a blue `sub` and a
	// plain `/`, measured - the mark is punctuation, not part of the name.
	if (const char mark = type_indicator(_opts.marks, f.stat_ok, f.st.st_mode); mark != '\0')
		std::fputc(mark, stdout);
}

void lister::print_one_per_line() {
	for (const fileinfo& f : _files) {
		print_name(f, /*padded_frills=*/true, /*start_col=*/0);
		std::fputc(_eol, stdout);
	}
}

// coreutils' `indent`, and the whole of what `-T` buys (#219).
//
// A TAB IS EMITTED WHERE IT LANDS NO FURTHER THAN THE TARGET, which is what
// `to / tabsize > (from + 1) / tabsize` says: there is a tab stop strictly after
// the current column and no later than `to`, so jumping to it is both shorter
// than the spaces and lands where the spaces would have. Everything else is a
// space, one at a time, and a `tabsize` of 0 - `-T 0` - is all spaces by
// construction rather than by a second branch.
//
// WHY THE POSITIONS ARE ABSOLUTE. A tab goes to the next multiple of the tab
// size counted from the START OF THE LINE, so a padder that knew only "eight
// more columns" could not decide anything; every caller therefore carries the
// running `pos` that coreutils' printers carry, and passes `pos + width` and
// `pos + slot_width`.
//
// IT ALLOCATES NOTHING, which is not an accident of this being small: the
// alternative shape - build the padding into a string and write it - is the one
// thing the print path may not do.
void lister::indent_to(std::size_t from, std::size_t to) const {
	while (from < to) {
		if (_tab_stop != 0 && to / _tab_stop > (from + 1) / _tab_stop) {
			std::fputc('\t', stdout);
			from += _tab_stop - from % _tab_stop;
		} else {
			std::fputc(' ', stdout);
			++from;
		}
	}
}

// coreutils' column solver, unchanged in shape and allocating nothing per
// attempt.
//
// THE IDEA: try every column count from the widest that could possibly fit down
// to one, keeping for each candidate a per-column maximum and a running line
// length, and walk the entries ONCE while updating all of them. A candidate dies
// the moment its running length passes the terminal's width, and the answer is
// the largest candidate still alive. It is O(entries x candidates) arithmetic
// over two flat arrays, which is why the arrays are members and are resized
// rather than rebuilt.
//
// `by_columns` picks which entry lands in which column: `-C` fills DOWN, so the
// column an entry belongs to depends on how many rows there will be, and `-x`
// fills ACROSS, where it is just the index modulo the count.
std::size_t lister::calculate_columns(bool by_columns) {
	// coreutils' MIN_COLUMN_WIDTH: a column narrower than three cells could not
	// hold a one-character name and its two-space gutter.
	constexpr std::size_t kMinColumnWidth = 3;
	const std::size_t entries = _files.size();

	// THE CANDIDATE CEILING IS coreutils' `max_idx`, ROUNDING UP, and the rounding
	// is load-bearing rather than tidy: the LAST column carries no gutter, so a
	// width of 4 really does hold two one-character names (`a  c`) even though
	// 4 / 3 is 1. #180 truncated here and answered one column where `/bin/ls`
	// answers two, and one column fewer than `ls -x -w 8` gives - both measured
	// against the GNU coreutils 9.11 on this machine, which is what `-w` has to
	// reproduce (#219).
	//
	// A CEILING OF ZERO IS NO CEILING. `-w 0` says the line has no length to fit
	// inside, and `print_block` sends `-C` and `-x` to the separator printer
	// before they ever reach here - but the `0 <` guard is coreutils' and is kept,
	// so this function is correct on its own terms.
	const std::size_t max_idx = _line_width / kMinColumnWidth +
	                            (_line_width % kMinColumnWidth != 0 ? 1 : 0);
	const std::size_t max_cols =
		(max_idx != 0 && max_idx < entries) ? max_idx : std::max<std::size_t>(entries, 1);
	_max_cols = max_cols;

	// EVERY COLUMN STARTS AT THE MINIMUM, which is coreutils' `init_column_info`
	// and not an optimisation: a candidate's line length has to include the
	// gutters of the columns no entry has widened yet, or a layout that only just
	// fits would be accepted and then overflow.
	//
	// THE LAST COLUMN IS COUNTED AT THE MINIMUM TOO, gutter and all, even though
	// nothing is ever written in that gutter. It looks like an off-by-two and it
	// is 9.11's; coreutils' master has since changed the pair to `i * 3 + 1` with
	// a final column of 1, which moves the width at which a layout is accepted by
	// two. The shipped `ls` is what a person here can hold this against, so this
	// is 9.11's arithmetic - the same choice the comma printer's wrap makes.
	_column_widths.assign(max_cols * max_cols, kMinColumnWidth);
	_line_lengths.assign(max_cols, 0);
	_fits.assign(max_cols, true);
	for (std::size_t i = 0; i < max_cols; ++i)
		_line_lengths[i] = (i + 1) * kMinColumnWidth;

	for (std::size_t index = 0; index < entries; ++index) {
		const std::size_t width = entry_width(_files[index], /*padded_frills=*/true);
		for (std::size_t i = 0; i < max_cols; ++i) {
			if (!_fits[i])
				continue;
			const std::size_t columns = i + 1;
			const std::size_t slot =
				by_columns ? index / ((entries + i) / columns) : index % columns;
			// Every column but the last carries a two-space gutter.
			const std::size_t needed = width + (slot == i ? 0 : 2);
			std::size_t& held = _column_widths[i * max_cols + slot];
			if (held < needed) {
				_line_lengths[i] += needed - held;
				held = needed;
				// STRICTLY LESS, which is 9.11's `line_len < line_length` and not
				// the `<=` #180 wrote: the running length already counts the last
				// column's unused gutter, so the comparison that goes with it is the
				// strict one. The pair moves the switch-over width by two and is the
				// difference between reproducing `/bin/ls -w N` and nearly doing so.
				_fits[i] = _line_lengths[i] < _line_width;
			}
		}
	}

	std::size_t cols = max_cols;
	while (cols > 1 && !_fits[cols - 1])
		--cols;
	return cols;
}

void lister::print_many_per_line() {
	const std::size_t entries = _files.size();
	const std::size_t cols = calculate_columns(/*by_columns=*/true);
	const std::size_t base = (cols - 1) * _max_cols;
	const std::size_t rows = entries / cols + (entries % cols != 0);

	for (std::size_t row = 0; row < rows; ++row) {
		std::size_t col = 0;
		std::size_t index = row;
		// THE RUNNING COLUMN, which `-T` is the whole reason for: a tab jumps to
		// the next stop counted from the start of the LINE, so the padder has to be
		// told where on the line it is and not just how far it has to go.
		std::size_t pos = 0;
		for (;;) {
			const fileinfo& f = _files[index];
			const std::size_t width = entry_width(f, /*padded_frills=*/true);
			const std::size_t slot_width = _column_widths[base + col];
			++col;
			print_name(f, /*padded_frills=*/true, pos);
			// FILLED DOWN, so the next name on this line is `rows` further along
			// the sorted listing - which is what makes `a b c d` read `a c` over
			// `b d` rather than across.
			index += rows;
			if (index >= entries)
				break;
			indent_to(pos + width, pos + slot_width);
			pos += slot_width;
		}
		std::fputc(_eol, stdout);
	}
}

void lister::print_horizontal() {
	const std::size_t entries = _files.size();
	const std::size_t cols = calculate_columns(/*by_columns=*/false);
	const std::size_t base = (cols - 1) * _max_cols;

	std::size_t pos = 0;
	for (std::size_t index = 0; index < entries; ++index) {
		const std::size_t col = index % cols;
		if (col == 0) {
			if (index != 0)
				std::fputc(_eol, stdout);
			pos = 0;
		} else {
			const std::size_t previous = entry_width(_files[index - 1], /*padded_frills=*/true);
			const std::size_t slot_width = _column_widths[base + col - 1];
			indent_to(pos + previous, pos + slot_width);
			pos += slot_width;
		}
		print_name(_files[index], /*padded_frills=*/true, pos);
	}
	std::fputc(_eol, stdout);
}

// coreutils' `print_with_separator`, which is TWO formats rather than one.
//
// `-m` reaches it with a comma, and `-C`/`-x` reach it with a space when the
// line has NO LENGTH - `ls -w 0 -C` is one row of everything, which is what the
// unlimited width means and which no column solver could express. That is the
// whole of what `line_length == 0` does to a listing, and it is why the two
// callers share a printer instead of the comma one being special.
//
// THE WRAP IS DECIDED BEFORE THE SEPARATOR IS WRITTEN, so a line never ends in a
// bare comma-space - and the entry is measured WITH the comma that would follow
// it, which is where the third column in `pos + width + 2 <` comes from.
//
// THAT IS 9.11's ARITHMETIC AND NOT master's, MEASURED. coreutils' git master
// spends the comma's column only on an entry that is not the last
// (`sep == ',' && filesno < cwd_n_used - 1`), which changes exactly one case -
// the final name on a line, at a width where it just fits. The `ls` this machine
// ships is 9.11 and answers `ls -m -w 10 a b c d` as `a, b, c,` then `d`; the
// refined rule would keep the `d`. #180 shipped 9.11's and it stays, because the
// reference a person here can run is the one on their PATH.
void lister::print_with_separator(char separator) {
	const std::size_t entries = _files.size();
	const bool padded = _shape != layout::comma;
	std::size_t pos = 0;
	for (std::size_t index = 0; index < entries; ++index) {
		const fileinfo& f = _files[index];
		// An unlimited line never wraps, so the width is never asked for - which
		// is coreutils' own short-circuit and not an optimisation for its own sake.
		const std::size_t width = _line_width != 0 ? entry_width(f, padded) : 0;
		if (index != 0) {
			if (_line_width == 0 || pos + width + 2 < _line_width) {
				pos += 2;
				std::fputc(separator, stdout);
				std::fputc(' ', stdout);
			} else {
				pos = 0;
				std::fputc(separator, stdout);
				std::fputc(_eol, stdout);
			}
		}
		print_name(f, padded, pos);
		pos += width;
	}
	std::fputc(_eol, stdout);
}

// The long format, driven by `_order`.
//
// TWO PASSES, because a column's width is a property of the BLOCK: every cell is
// rendered into `_text` first and the widths taken as they go, then the rows are
// written. Widths are measured over THIS block and not over the whole
// invocation, which is what `ls -l a_dir b_dir` does - each directory's columns
// line up with each other and neither is padded to fit the other's longest name.
void lister::print_long() {
	_rows.clear();
	_text.clear();
	_widths.fill(0);

	std::string owner;
	std::string group;
	char mode[12];  // 10 mode characters, the BSD marker (#225), the terminator
	char when[kTimeBufferSize];
	number_buffer buffer;
	size_buffer sized;

	const auto cell = [this](long_row& row, column which, std::string_view text) {
		const std::size_t index = static_cast<std::size_t>(which);
		row.at[index] = _text.size();
		row.size[index] = text.size();
		_text.append(text);
		// The name is the only cell that can hold anything but ASCII, so it is the
		// only one whose width is not its byte count.
		const std::size_t width = which == column::name
		                              ? static_cast<std::size_t>(grapheme::string_width(text))
		                              : text.size();
		_widths[index] = std::max(_widths[index], width);
	};

	for (const fileinfo& f : _files) {
		long_row row;
		const bool ok = f.stat_ok;
		for (std::size_t i = 0; i < _order_size; ++i) {
			switch (_order[i]) {
			case column::inode:
				cell(row, column::inode, ok ? unsigned_text(f.st.st_ino, buffer) : "?");
				break;
			case column::blocks:
				cell(row, column::blocks, ok ? blocks_text(f, sized) : "?");
				break;
			case column::permissions:
				if (ok) {
					mode_string(f.st.st_mode, mode);
					// THE 11TH COLUMN (#225): `@` for xattrs, `+` for an ACL,
					// file_cmds' precedence, gathered in `gobble_bsd_facts`. The
					// LAYOUT is the block's, not file_cmds': apple ls widens every
					// long row by a space-or-marker unconditionally, GNU grows the
					// column only when SOME row in the block has a marker
					// (`any_has_acl`) - and this printer's per-block width pass IS
					// that rule, for free: an 11-byte cell here pads its unmarked
					// neighbours' 10-byte cells with the trailing space /bin/ls
					// prints, and a block with no markers stays 10 wide, which is
					// the one place the two references disagree and GNU's block
					// shape is this file's.
					if (f.mode_marker != '\0') {
						mode[10] = f.mode_marker;
						mode[11] = '\0';
					}
					cell(row, column::permissions, mode);
				} else {
					cell(row, column::permissions, "??????????");
				}
				break;
			case column::links:
				cell(row, column::links, ok ? unsigned_text(f.st.st_nlink, buffer) : "?");
				break;
			case column::owner:
				if (!ok)
					cell(row, column::owner, "?");
				else if (_opts.numeric_ids)
					cell(row, column::owner, unsigned_text(f.st.st_uid, buffer));
				else {
					owner_name(f.st.st_uid, owner);
					cell(row, column::owner, owner);
				}
				break;
			case column::group:
				if (!ok)
					cell(row, column::group, "?");
				else if (_opts.numeric_ids)
					cell(row, column::group, unsigned_text(f.st.st_gid, buffer));
				else {
					group_name(f.st.st_gid, group);
					cell(row, column::group, group);
				}
				break;
			case column::size:
				cell(row, column::size, ok ? size_text(f, sized) : "?");
				break;
			case column::date:
				if (ok) {
					// The date, or ls.c's two fallbacks: a time whose format will not
					// render prints its raw SECONDS, and a birth the filesystem
					// cannot say prints `?` - both right-aligned to the width a date
					// would have taken (`_time_width`, measured once in resolve), so
					// the column holds its shape around them.
					const std::time_t seconds = time_of(f.st, _opts.clock);
					const long nanoseconds = time_ns_of(f.st, _opts.clock);
					const bool known = _opts.clock != time_field::birth || seconds != -1 ||
					                   nanoseconds != -1;
					std::ptrdiff_t length =
						known ? write_time(seconds, nanoseconds, _now, _time, when) : -1;
					if (length < 0) {
						const std::string_view text =
							known ? signed_text(static_cast<std::intmax_t>(seconds), buffer)
							      : std::string_view{"?"};
						std::size_t at = 0;
						for (std::size_t pad = text.size();
						     pad < _time_width && at + 1 < sizeof when; ++pad)
							when[at++] = ' ';
						for (const char c : text)
							if (at + 1 < sizeof when)
								when[at++] = c;
						when[at] = '\0';
						length = static_cast<std::ptrdiff_t>(at);
					}
					cell(row, column::date,
					     std::string_view{when, static_cast<std::size_t>(length)});
				} else {
					// A row `stat` refused takes the same padded `?` the unknowable
					// birth does - ls.c's one `%*s` serves both.
					std::size_t at = 0;
					for (std::size_t pad = 1; pad < _time_width && at + 1 < sizeof when; ++pad)
						when[at++] = ' ';
					when[at++] = '?';
					when[at] = '\0';
					cell(row, column::date, std::string_view{when, at});
				}
				break;
			case column::name:
				// THE NAME IS NOT PRE-RENDERED (#224). It was, until the colours:
				// a symlink row wraps the name and the target in two separate
				// sequences with a bare ` -> ` between them, and a cell that
				// held one rendered blob could not say where one ended - so the
				// name cell is emitted directly in the second pass
				// (`print_long_name`), which also retired the one per-row
				// std::string this printer used to build. Nothing is lost to the
				// widths: the name is the LAST column, never padded on the
				// right, so its measured width was read by no one.
				break;
			}
		}
		_rows.push_back(row);
	}

	for (std::size_t r = 0; r < _rows.size(); ++r) {
		const long_row& row = _rows[r];
		// print_long_format opens with set_normal_color, so under a `no` key the
		// whole leading half of the row - mode, links, owner, date - wears the
		// normal colour, and the name's own sequence resets it first. Measured.
		set_normal();
		// The running BYTE position, for the name's clear-to-eol test - ls.c
		// compares byte offsets into its row buffer, its own approximation, and
		// this is the same number.
		std::size_t pos = 0;
		for (std::size_t i = 0; i < _order_size; ++i) {
			const std::size_t index = static_cast<std::size_t>(_order[i]);
			if (i != 0) {
				std::fputc(' ', stdout);
				++pos;
			}
			if (_order[i] == column::name) {
				print_long_name(_files[r], pos);
				continue;
			}
			const std::string_view text{_text.data() + row.at[index], row.size[index]};
			const std::size_t width = text.size();
			// THE DATE COLUMN IS NEVER PADDED HERE (#223): ls.c writes the stamp
			// and one space, full stop, so a ragged `+FORMAT` - one line for the
			// old rows, a different width for the recent - misaligns the names in
			// gls and misaligns them identically here, measured byte for byte.
			// Every alignment the column does have is baked into the CELL: the
			// named styles render equal widths by construction (iso's old row
			// carries its trailing space for exactly this), and the two fallbacks
			// - the raw seconds, the `?` - pad themselves to `_time_width` where
			// they are rendered.
			const bool pad_free = _order[i] == column::date;
			if (kRightAligned[index])
				for (std::size_t pad = width; pad < _widths[index]; ++pad) {
					std::fputc(' ', stdout);
					++pos;
				}
			std::fwrite(text.data(), 1, text.size(), stdout);
			pos += text.size();
			// The LAST column is never padded on the right; a listing whose lines
			// end in invisible spaces is a listing a `diff` disagrees with.
			if (!kRightAligned[index] && !pad_free && i + 1 != _order_size)
				for (std::size_t pad = width; pad < _widths[index]; ++pad) {
					std::fputc(' ', stdout);
					++pos;
				}
		}
		std::fputc(_eol, stdout);
		// The BSD sub-lines (#225), in printlong's own order: the attributes,
		// then the ACL, each under the row they describe.
		if (_opts.list_xattrs && _files[r].xattr_count != 0)
			print_xattrs(_files[r]);
		if (_opts.list_acl && _files[r].acl_size != 0)
			print_acl(_files[r]);
	}
}

// `-@`'s lines (#225), file_cmds' printxattr byte for byte: TAB, the name,
// TAB, the size right-aligned to the block's SIZE column, ONE trailing space
// (printsize's own, it ends every size it writes), the terminator. The size
// cell takes `_sizes` like the row's does, so `-lh@` humanizes here too and
// `BLOCKSIZE` still reaches neither; a size `getxattr` refused prints the -1
// apple ls stores. The name goes through `-q`'s substitution exactly as
// printname sends it through prn_printable - the quote pass does NOT run,
// because printname's octal-escape mode is BSD quoting this lister does not
// wear and an attribute name is not a filename cell to align.
void lister::print_xattrs(const fileinfo& f) {
	const char* name = _arena.data() + f.xattr_at;
	const char* const end = name + f.xattr_bytes;
	for (std::size_t i = 0; i < f.xattr_count && name < end; ++i) {
		const std::string_view text{name};
		std::fputc('\t', stdout);
		if (_hide_control && has_control_bytes(text)) {
			for (const char c : text)
				std::fputc(is_control_byte(static_cast<unsigned char>(c)) ? '?' : c, stdout);
		} else {
			std::fwrite(text.data(), 1, text.size(), stdout);
		}
		std::fputc('\t', stdout);
		const long long size = _xattr_sizes[f.xattr_sizes_at + i];
		size_buffer sized;
		number_buffer digits;
		const std::string_view rendered =
			size < 0 ? signed_text(size, digits)
			         : human_size(static_cast<std::uintmax_t>(size), 1, _sizes, sized);
		for (std::size_t pad = rendered.size();
		     pad < _widths[static_cast<std::size_t>(column::size)]; ++pad)
			std::fputc(' ', stdout);
		std::fwrite(rendered.data(), 1, rendered.size(), stdout);
		std::fputc(' ', stdout);
		std::fputc(_eol, stdout);
		name += text.size() + 1;
	}
}

// `-e`'s lines (#225): the ACL under the row, one ` index: entry` line per
// entry - printacl's frame, whose ` %d: ` prefix is what a reader of /bin/ls
// -le expects to scan down. The entry TEXT is `acl_to_text`'s colon form
// (user:UUID:name:id:allow:perms), not printacl's resolved rendering - that
// trade is the ticket's, made where the alternative is porting uuid_to_name
// and two permission tables for a cell the colon form already states. The
// `!#acl <version>` header line is the FILE FORMAT's, not the ACL's, and is
// skipped.
void lister::print_acl(const fileinfo& f) const {
	const std::string_view text{_arena.data() + f.acl_at, f.acl_size};
	std::size_t line_start = 0;
	std::uintmax_t index = 0;
	while (line_start < text.size()) {
		std::size_t line_end = text.find('\n', line_start);
		if (line_end == std::string_view::npos)
			line_end = text.size();
		const bool leads = line_start == 0;
		const std::string_view line = text.substr(line_start, line_end - line_start);
		line_start = line_end + 1;
		if (line.empty() || (leads && line.substr(0, 2) == "!#"))
			continue;
		number_buffer digits;
		const std::string_view number = unsigned_text(index++, digits);
		std::fputc(' ', stdout);
		std::fwrite(number.data(), 1, number.size(), stdout);
		std::fputc(':', stdout);
		std::fputc(' ', stdout);
		std::fwrite(line.data(), 1, line.size(), stdout);
		std::fputc(_eol, stdout);
	}
}

// The long format's name cell, emitted rather than pre-rendered (#224 - see
// the first pass's note). Everything the old cell carried is here in the same
// order, with the colour boundaries ls.c draws:
//
//   - A SYMLINK'S OWN NAME CARRIES NO INDICATOR IN THE LONG FORMAT (#221,
//     measured): the arrow and the TARGET's indicator follow instead, and only
//     every other kind of entry prints its own mark.
//   - THE PAD IS THE CELL'S FIRST BYTE and the TARGET NEVER GETS ONE: ls.c
//     pads only the file's own name, so `-> plain` after a quoted link keeps
//     its single space, measured.
//   - The name and the target wear their own sequences and the ` -> ` between
//     them wears none; a dangling target is what `mi` paints. Both measured.
void lister::print_long_name(const fileinfo& f, std::size_t start_col) {
	std::size_t padded = 0;
	if (_align_quotes && _some_quoted && !f.quoted) {
		std::fputc(' ', stdout);
		padded = 1;
	}
	const std::string_view text = shown(name_of(f), _filename_force, _scratch);
	write_decorated(f, /*symlink_target=*/false, text, f.quoted, start_col, padded);
	if (f.stat_ok && S_ISLNK(f.st.st_mode)) {
		if (f.has_link) {
			std::fwrite(" -> ", 1, 4, stdout);
			// `_scratch` is free again: the name it held was written a line ago.
			// The target takes the same style and force set the name does -
			// `'link' -> 'a b'` - and ls.c hands the target print the FILE's own
			// URI, so the arrow's two halves link to one place.
			const std::string_view target = shown(link_of(f), _filename_force, _scratch);
			write_decorated(f, /*symlink_target=*/true, target, /*quoted=*/false,
			                start_col + padded + text.size() + 4, /*padded=*/0);
			if (const char mark = type_indicator(_opts.marks, f.link_mode_ok, f.link_mode);
			    mark != '\0')
				std::fputc(mark, stdout);
		}
	} else if (const char mark = type_indicator(_opts.marks, f.stat_ok, f.st.st_mode);
	           mark != '\0') {
		std::fputc(mark, stdout);
	}
}

void lister::print_block(bool is_directory_listing) {
	measure_frills();
	// POSIX'S `total` LINE, owed by a DIRECTORY listing in the long format or
	// under `-s`, and never by the block of loose operands - which is coreutils'
	// division too, and the reason `ls -l file` has no total to be wrong about.
	//
	// IT ENDS WITH THE LINE TERMINATOR and not with a newline: `ls --zero -s`
	// writes `total 0\0`, because the total is a record of the listing like every
	// other. The directory HEADER above is the one that keeps its newline, which
	// is coreutils' `dired_outbyte ('\n')` and not an oversight - a header is not
	// a record, and a `--zero` consumer splits on NULs to get names.
	if (is_directory_listing && (_shape == layout::long_form || _opts.blocks)) {
		// THE TOTAL IS A BLOCK COUNT and takes `_blocks`, never `_sizes`: it is the
		// sum of the `-s` column whether or not that column is being printed, which
		// is why `ls -lh` says `total 129M` over rows whose sizes add to rather less.
		size_buffer sized;
		const std::string_view text = human_size(_total_blocks, kStatBlockSize, _blocks, sized);
		std::printf("total %.*s%c", static_cast<int>(text.size()), text.data(), _eol);
	}
	if (_files.empty())
		return;
	switch (_shape) {
	case layout::long_form: print_long(); break;
	// A LINE WITH NO LENGTH HAS NO COLUMNS. `-w 0` turns `-C` and `-x` into one
	// space-separated row, which is coreutils' `print_current_files` branching on
	// `! line_length` and the only place the two formats stop disagreeing.
	case layout::many_per_line:
		if (_line_width == 0)
			print_with_separator(' ');
		else
			print_many_per_line();
		break;
	case layout::horizontal:
		if (_line_width == 0)
			print_with_separator(' ');
		else
			print_horizontal();
		break;
	case layout::comma: print_with_separator(','); break;
	case layout::one_per_line:
	case layout::undecided: print_one_per_line(); break;
	}
}

// ---------------------------------------------------------------------------
// Directories, and the queue `-R` drains
// ---------------------------------------------------------------------------

void lister::queue(std::string path, bool command_line) {
	_pending.push_front(pending_directory{std::move(path), false, command_line});
}

// The directories among `_files`, onto the queue.
//
// `parent` is null for the COMMAND LINE, where a directory operand is removed
// from the listing entirely because its CONTENTS are what was asked for; inside
// a directory it stays in the listing and is queued as well, which is what makes
// `ls -R` show `sub` in `.`'s listing and then list `./sub`.
//
// PUSHED IN REVERSE so the front of the queue comes out in sorted order, and the
// marker pushed FIRST so it ends up behind them all - it is what pops the active
// set once this directory's whole subtree is done.
void lister::extract_directories(const char* parent, bool command_line) {
	if (parent != nullptr && _opts.recursive)
		_pending.push_front(pending_directory{std::string{}, true, false});

	for (std::size_t i = _files.size(); i-- != 0;) {
		const fileinfo& f = _files[i];
		if (!f.is_dir)
			continue;
		const std::string_view name = name_of(f);
		// `.` and `..` are entries of every directory and following them is the
		// infinite recursion; they are queueable only from the command line, where
		// `ls -R .` is a thing a person means.
		if (parent != nullptr && (name == "." || name == ".."))
			continue;
		if (parent == nullptr || name.front() == '/') {
			queue(std::string{name}, command_line);
		} else {
			std::string path{parent};
			if (!path.empty() && path.back() != '/')
				path.push_back('/');
			path.append(name);
			queue(std::move(path), command_line);
		}
	}

	if (parent == nullptr) {
		// A directory named on the command line is listed by its CONTENTS, so it
		// leaves the block of loose operands.
		_files.erase(std::remove_if(_files.begin(), _files.end(),
		                            [](const fileinfo& f) { return f.is_dir; }),
		             _files.end());
	}
}

void lister::list_directory(const std::string& path, bool command_line) {
	DIR* const dir = ::opendir(path.c_str());
	if (dir == nullptr) {
		failure(command_line, "cannot open directory", path.c_str(), errno);
		return;
	}

	if (_opts.recursive) {
		// CYCLE DETECTION, by device and inode over the ACTIVE CHAIN rather than
		// over everything visited: two names for one directory are only a loop when
		// one of them is inside the other, and `ls -RL` over a tree with two
		// symlinks to the same real directory should list it twice, not once.
		struct stat here {};
		if (::fstat(::dirfd(dir), &here) != 0) {
			failure(command_line, "cannot access", path.c_str(), errno);
			::closedir(dir);
			return;
		}
		for (const auto& [device, inode] : _active) {
			if (device == here.st_dev && inode == here.st_ino) {
				runtime::report("ls: %s: not listing already-listed directory", path.c_str());
				// SERIOUS, not minor: a loop is a tree the command cannot finish
				// walking, which is coreutils' `set_exit_status (true)`.
				_status = 2;
				::closedir(dir);
				return;
			}
		}
		_active.emplace_back(here.st_dev, here.st_ino);
	}

	_files.clear();
	_arena.clear();
	_xattr_sizes.clear();
	_total_blocks = 0;

	const bool needs_slash = !path.empty() && path.back() != '/';
	for (;;) {
		errno = 0;
		const struct dirent* entry = ::readdir(dir);
		if (entry == nullptr)
			break;
		const std::string_view name{entry->d_name};
		// `d_name` IS THE NUL-TERMINATED STRING the kernel handed over, so it goes
		// to `fnmatch` as it stands and nothing is copied to ask the question.
		if (ignored(entry->d_name))
			continue;
		_path.assign(path);
		if (needs_slash)
			_path.push_back('/');
		_path.append(name);
		gobble(name, _path.c_str(), /*command_line=*/false);
	}
	const int failed = errno;
	const bool closed = ::closedir(dir) == 0;
	if (failed != 0)
		failure(command_line, "reading directory", path.c_str(), failed);
	else if (!closed)
		failure(command_line, "closing directory", path.c_str(), errno);

	sort_entries();
	if (_opts.recursive)
		extract_directories(path.c_str(), false);

	if (_headers) {
		// THE HEADER QUOTES WITH ITS OWN FORCE SET, ls.c's dirname_quoting_options:
		// a colon and nothing else, so a directory named `c:d` is quoted where the
		// entry `c:d` inside a listing is not - the colon is this line's own
		// delimiter, and only here is it worth quoting against. The indicator
		// characters and `-b`'s space stay out, also measured: `ls -Rb 'h d'`
		// writes `h d:` raw.
		const std::string_view label = shown(path, /*force=*/":", _scratch);
		std::printf(_wrote_a_block ? "\n%.*s:\n" : "%.*s:\n",
		            static_cast<int>(label.size()), label.data());
		_wrote_a_block = true;
	}
	print_block(/*is_directory_listing=*/true);
	_wrote_a_block = true;
}

// ---------------------------------------------------------------------------
// The invocation
// ---------------------------------------------------------------------------

int lister::run(char** operands) {
	// A `--block-size` NOBODY CAN READ IS A USAGE ERROR, and it is reported before
	// anything is listed - coreutils diagnoses it inside `decode_switches`, so no
	// row of a listing ever appears above the complaint. The wording is the tree's
	// one option diagnostic (see runtime/diagnostic.h): coreutils writes `invalid
	// --block-size argument 'X'` and `invalid suffix in ...`, two sentences for
	// one mistake, where this writes the sentence every other builtin writes for
	// a bad option-argument. The STATUS is the same 2 either way, which is what a
	// script can act on.
	if (_bad_block_size)
		return runtime::report_option_error(
			"ls", args::error{args::error_kind::invalid_argument, '\0', "block-size"});

	// A TIME STYLE NOBODY CAN READ, on the same route (#223): an unknown or
	// ambiguous word, or a `+FORMAT` with a newline in its recent half. The word
	// may have been `TIME_STYLE`'s rather than the option's - coreutils refuses
	// that one too, with a wording of its own; here both go through the tree's
	// one option diagnostic, named for the option the variable stands in for.
	// The status is coreutils' 2 either way.
	if (_bad_time_style)
		return runtime::report_option_error(
			"ls", args::error{args::error_kind::invalid_argument, '\0', "time-style"});

	std::size_t count = 0;
	for (char** a = operands; *a != nullptr; ++a)
		++count;

	_files.clear();
	_arena.clear();
	_xattr_sizes.clear();
	_total_blocks = 0;
	if (count == 0) {
		// A bare `ls` is `ls .`, and coreutils QUEUES the dot rather than gobbling
		// it - which is what leaves one pending directory and therefore no header.
		// Under `-d` the dot is the thing being listed, so it goes in the block.
		if (_opts.immediate_dirs)
			gobble(".", ".", /*command_line=*/true);
		else
			queue(".", true);
	} else {
		for (char** a = operands; *a != nullptr; ++a)
			gobble(std::string_view{*a}, *a, /*command_line=*/true);
	}
	sort_entries();
	if (!_opts.immediate_dirs)
		extract_directories(nullptr, true);

	// THE HEADER IS OWED when the command line named more than one thing, counting
	// the loose operands as one block - which is what makes `ls file dir` label the
	// directory and `ls dir` not - and always under `-R`, where the tree needs its
	// levels named. The counts are of what SURVIVED: `ls nosuchfile dir` reports
	// the first and then lists the second unlabelled, exactly as coreutils does.
	_headers = _opts.recursive || _pending.size() > 1 ||
	           (!_files.empty() && !_pending.empty());

	if (!_files.empty()) {
		print_block(/*is_directory_listing=*/false);
		_wrote_a_block = true;
	}

	while (!_pending.empty()) {
		pending_directory next = std::move(_pending.front());
		_pending.pop_front();
		if (next.is_marker) {
			if (!_active.empty())
				_active.pop_back();
			continue;
		}
		list_directory(next.path, next.command_line);
	}

	// ls.c's exit restore: a listing that coloured anything leaves the terminal
	// with one last lc+rc - UNLESS the pair is the default `\033[`/`m`, where
	// every name already ended in a full reset and the restore "would be a
	// no-op" (its own comment). So only a palette that redefined `lc` or `rc`
	// sees this, measured: `LS_COLORS='di=34:lc=\e[XX'` ends in `\033[XXm`.
	if (_color_live && _used_color &&
	    !(seq_of(color_kind::left) == "\033[" && seq_of(color_kind::right) == "m")) {
		put_indicator(seq_of(color_kind::left));
		put_indicator(seq_of(color_kind::right));
	}
	return _status;
}

} // namespace

// `ls [-1@AaBbCcdeFfgHiIklLmNnopQqRrSstTUuvwXx] [--long-name...] [file...]`.
//
// THE OPERAND SPLIT IS POSIX'S: everything that is not a directory is listed
// first as a block of its own, then each directory's contents, and a `name:`
// header appears before a directory only when more than one thing was named - so
// `ls dir` gives bytes and `ls dir1 dir2` says which is which.
//
// EXIT STATUS FOLLOWS coreutils: 2 for a command line this will not take or an
// OPERAND it could not reach, 1 for an entry inside a directory it could not
// stat, 0 otherwise. The distinction matters to a script: a 2 means the script
// named something that is not there, and a 1 means the filesystem moved
// underneath a command that was right.
runtime::builtin_result builtin_ls(runtime::shell_state& state, char** argv) {
	// `parse_into` RATHER THAN `parse`, because two of the rows write through a
	// SINK and a sink has to point at something that already exists (#219).
	// `--ignore` and `--hide` may each be given any number of times, so the
	// patterns land in vectors this frame owns and the lister borrows; everything
	// else about the parse is unchanged, including that nothing is copied.
	pattern_lists patterns;
	ls_opts opts;
	opts.ignores = patterns.ignore_sink();
	opts.hides = patterns.hide_sink();

	const args::scan_result parsed = args::parse_into(kLs, argv, opts);
	if (parsed.err)
		return {runtime::report_option_error("ls", parsed.err)};
	lister one{state, opts, patterns};
	return {one.run(parsed.rest)};
}

// THE FLAVOUR PROBE (#224): both `-G` tables, parsed for real, in one binary -
// flavor.h's rule made checkable. The tests cannot reach `make_ls_spec` (the
// table is this file's own), so the parse comes to them: each instantiation
// runs the REAL spec of its flavour over the caller's argv and reports the two
// facts `-G` can mean plus the usage text, whose `-G` line names the flavour.
// Both are instantiated HERE, explicitly, so the un-shipped flavour's table is
// compiled - and its consteval validation run - on every build of this file.
template <g_flavor F>
ls_flavor_probe probe_ls_g(char** argv) {
	static constexpr auto kSpec = make_ls_spec<F>();
	ls_flavor_probe out;
	ls_opts opts;
	const args::scan_result parsed = args::parse_into(kSpec, argv, opts);
	out.ok = !parsed.err;
	out.no_group = opts.no_group;
	out.color_auto = opts.color == when::automatic;
	const args::sink usage{
		[](void* context, std::string_view text) {
			static_cast<std::string*>(context)->append(text);
		},
		&out.usage};
	args::write_usage(usage, "ls", kSpec);
	return out;
}

template ls_flavor_probe probe_ls_g<g_flavor::gnu>(char** argv);
template ls_flavor_probe probe_ls_g<g_flavor::bsd>(char** argv);

} // namespace lesh::leshnici::coreutils
