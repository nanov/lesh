#include "leshnici/coreutils/builtins.h"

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
#include <cstring>
#include <ctime>
#include <deque>
#include <dirent.h>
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

// POSIX XCU `ls`, WHOLE (#180), plus coreutils' long spellings, selection
// patterns and layout knobs (#219 - #181's first sub-ticket).
//
// #219 ADDED: every long name coreutils gives a letter this file already had,
// the long-only rows `--format=WORD`, `--time=WORD`, `--indicator-style=WORD`,
// `--file-type`, `--no-group`, `--hide=PAT`, `--zero` and
// `--dereference-command-line-symlink-to-dir`, the selection pair
// `-B`/`-I PAT`, and the layout pair `-w COLS`/`-T COLS`. What it did NOT add is
// the rest of #181's table - `--sort=WORD` (3/7), the size flags (2/7), the
// quoting styles (4/7), `--time=birth` and `--time-style` (5/7) and the colour
// (6/7) - and where an absence is visible from here it is argued where it
// happens rather than left to be discovered.
//
// What #165 shipped was `-a -l -1`, a byte-order sort and a space-wrapped
// listing that was not anybody's column layout. That was the right first move
// and the wrong place to stop: `ls` is the builtin a person types most, and the
// three letters it had are not the three a person types. This file is the XCU
// option set - `-ikqrs -glno -A -C -F -H -L -R -S -a -c -d -f -m -p -t -u -x -1`
// - and nothing else. The GNU long-option layer is #181 and the lsd layer is
// #183; neither is guessed at here, and `-G` in particular is DELIBERATELY
// ABSENT because GNU and BSD disagree about what letter it is, which makes it a
// build-flavour decision #181 owns rather than a row this table gets to invent.
//
// THE BEHAVIOURAL REFERENCE IS coreutils' `ls.c`, read at master (2026-08-27),
// and the divergences are three, each argued where it happens:
//
//   - `-s` counts 512-byte blocks, so that `-k` means something. coreutils
//     answers kibibytes unless POSIXLY_CORRECT is set, which makes its own `-k`
//     a no-op; POSIX and every BSD say 512, and so does this.
//   - the mode string stops at `S`/`s`/`T`/`t`. The trailing `+`/`@` for an ACL
//     or an xattr is a GNU/Darwin extension, needs a second syscall per entry,
//     and says nothing POSIX defines.
//   - a character or block special file prints its SIZE, not `major, minor`.
//     The device macros live in different headers on Linux and Darwin, and the
//     field is not one POSIX makes `ls` print.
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

enum class ordering : std::uint8_t {
	name,  // the default, by `strcoll_l` in the environment's locale (#218)
	time,  // -t
	size,  // -S
	none,  // -f, which is -aU
};

// Which of the three times `-l` prints and `-t` sorts by.
enum class time_field : std::uint8_t {
	modified,  // the default
	changed,   // -c
	accessed,  // -u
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
// `literal` IS `--zero`'s, and today only `--zero`'s: coreutils' ZERO_OPTION
// writes `hide_control_chars_opt = false` outright rather than leaving it
// undecided, so `ls --zero` at a terminal prints a control byte as itself while
// `ls --zero -q` - the `-q` LATER, and this is an ordinary last-one-wins group -
// puts the `?` back. #181's ticket 4/7 owns `-N`/`--literal` and the rest of
// `--quoting-style`, which land in this same field.
enum class quoting : std::uint8_t {
	undecided,
	question_marks,  // -q
	literal,         // --zero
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
	time_field clock = time_field::modified;
	indicator marks = indicator::none;
	follow links = follow::undecided;
	quoting quotes = quoting::undecided;
	bool reverse = false;         // -r
	bool recursive = false;       // -R
	bool immediate_dirs = false;  // -d
	bool numeric_ids = false;     // -n
	bool no_owner = false;        // -g
	bool no_group = false;        // -o
	bool inode = false;           // -i
	bool blocks = false;          // -s
	bool kibibytes = false;       // -k
	bool backups = false;         // -B: skip the names ending in `~`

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

// BIRTH IS NOT HERE, and its absence is #181 ticket 5/7's to fill: coreutils
// offers `birth` and `creation` for `st_birthtime`, which no field of `ls_opts`
// can name yet. One visible consequence until then - `--time=c` is UNAMBIGUOUS
// here and ambiguous in coreutils, because `creation` is the other word that
// begins with a `c`. It becomes ambiguous the moment the two words arrive, which
// is the right shape of divergence: a spelling that is accepted now and refused
// later, never a spelling that quietly means the wrong time.
constexpr std::array<args::word_choice, 7> kTimeWords{{
	args::word("atime", time_field::accessed),
	args::word("access", time_field::accessed),
	args::word("use", time_field::accessed),
	args::word("ctime", time_field::changed),
	args::word("status", time_field::changed),
	args::word("mtime", time_field::modified),
	args::word("modification", time_field::modified),
}};

constexpr std::array<args::word_choice, 4> kIndicatorWords{{
	args::word("none", indicator::none),
	args::word("slash", indicator::slash),
	args::word("file-type", indicator::file_type),
	args::word("classify", indicator::classify),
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
// A ROW CHOSEN AT BUILD TIME COSTS NOTHING TO ADD LATER. Every row here is an
// independent value and `args::spec` is variadic over them, so #181's `-G` -
// which has to be GNU's colour switch or BSD's, and cannot be both - arrives as
// a `template <bool> consteval auto make_ls_spec()` wrapped around this call,
// not as a rearrangement of it. It is deliberately ABSENT today: `-G` is not in
// XCU, and guessing which flavour it is would be the one decision this file has
// no standard to appeal to.
//
// THE LONG NAMES ARE COREUTILS' OWN (#219), taken from its `long_options[]` and
// not invented: a letter gets the name coreutils gives it or no name at all, so
// `-p` has none (coreutils spells it `--indicator-style=slash`) and neither do
// `-C -S -c -f -g -l -m -o -t -u -x -1`. Four rows are LONG-ONLY, exactly as
// coreutils declares them - `--format`, `--time`, `--indicator-style`, `--hide`,
// `--file-type`, `--no-group`, `--zero` and
// `--dereference-command-line-symlink-to-dir` have no short spelling, and
// inventing one would be a letter `ls` could never take back. `--no-group` is
// coreutils' `-G`, which is DELIBERATELY ABSENT here for the reason above, so
// the behaviour arrives under its name and the letter waits for #181's flavour
// decision.
constexpr auto kLs = args::spec<ls_opts>(
	args::option{'A', "almost-all", args::field<&ls_opts::visibility>, dot_files::almost_all}
		.help("list all entries except `.` and `..`"),
	args::option{'B', "ignore-backups", args::field<&ls_opts::backups>}
		.help("do not list the names ending in `~`"),
	args::option{'C', args::field<&ls_opts::shape>, layout::many_per_line}
		.also(args::field<&ls_opts::one_last>, false)
		.help("write multi-column output, filling the columns downwards"),
	args::option{'F', "classify", args::field<&ls_opts::marks>, indicator::classify}
		.help("append `/`, `*`, `@`, `|` or `=` to name a file's type"),
	args::option{'H', "dereference-command-line", args::field<&ls_opts::links>, follow::operands}
		.help("follow a symbolic link named as an operand"),
	args::option{'I', "ignore", args::field<&ls_opts::ignores>, args::value("PATTERN")}
		.help("do not list any name matching the shell pattern"),
	args::option{'L', "dereference", args::field<&ls_opts::links>, follow::always}
		.help("follow every symbolic link"),
	args::option{'R', "recursive", args::field<&ls_opts::recursive>}
		.help("list every subdirectory encountered, recursively"),
	args::option{'S', args::field<&ls_opts::sort_by>, ordering::size}
		.help("sort by size, largest first"),
	args::option{'T', "tabsize", args::field<&ls_opts::tab_stop>, args::value("COLS")}
		.also(args::field<&ls_opts::tab_given>)
		.help("assume a tab stop every COLS columns rather than every 8"),
	args::option{'a', "all", args::field<&ls_opts::visibility>, dot_files::all}
		.help("list entries whose names begin with a dot"),
	args::option{'c', args::field<&ls_opts::clock>, time_field::changed}
		.help("use the status change time for sorting and for the long format"),
	args::option{'d', "directory", args::field<&ls_opts::immediate_dirs>}
		.help("list a directory operand itself rather than its contents"),
	args::option{'f', args::field<&ls_opts::sort_by>, ordering::none}
		.also(args::field<&ls_opts::visibility>, dot_files::all)
		.help("do not sort, and list the dot files; the same as -a -U"),
	args::option{'g', args::field<&ls_opts::shape>, layout::long_form}
		.also(args::field<&ls_opts::no_owner>)
		.help("the long format without the owner column"),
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
	args::option{'q', "hide-control-chars", args::field<&ls_opts::quotes>,
	             quoting::question_marks}
		.help("write a `?` for each control character in a name"),
	args::option{'r', "reverse", args::field<&ls_opts::reverse>}
		.help("reverse whichever order is in force"),
	args::option{'s', "size", args::field<&ls_opts::blocks>}
		.help("write the number of blocks each file uses"),
	args::option{'t', args::field<&ls_opts::sort_by>, ordering::time}
		.help("sort by time, newest first"),
	args::option{'u', args::field<&ls_opts::clock>, time_field::accessed}
		.help("use the access time for sorting and for the long format"),
	args::option{'w', "width", args::field<&ls_opts::line_width>, args::value("COLS")}
		.also(args::field<&ls_opts::width_given>)
		.help("assume the output is COLS columns wide; 0 is no limit"),
	args::option{'x', args::field<&ls_opts::shape>, layout::horizontal}
		.also(args::field<&ls_opts::one_last>, false)
		.help("write multi-column output, filling the rows across"),
	args::option{'1', args::field<&ls_opts::one_last>}
		.help("write one name per line"),
	// --- the long-only rows -------------------------------------------------
	args::option{'\0', "dereference-command-line-symlink-to-dir",
	             args::field<&ls_opts::links>, follow::operand_directories}
		.help("follow an operand symlink only where it names a directory"),
	args::option{'\0', "file-type", args::field<&ls_opts::marks>, indicator::file_type}
		.help("append an indicator, but never the `*` that -F puts on an executable"),
	args::option{'\0', "format", args::field<&ls_opts::shape>, args::from_words(kFormatWords)}
		.also(args::field<&ls_opts::one_last>, false)
		.help("across, commas, horizontal, long, single-column, verbose or vertical"),
	args::option{'\0', "hide", args::field<&ls_opts::hides>, args::value("PATTERN")}
		.help("like --ignore, except that -a or -A turns it off again"),
	args::option{'\0', "indicator-style", args::field<&ls_opts::marks>,
	             args::from_words(kIndicatorWords)}
		.help("none, slash, file-type or classify"),
	args::option{'\0', "no-group", args::field<&ls_opts::no_group>}
		.help("leave the group column out of the long format"),
	args::option{'\0', "time", args::field<&ls_opts::clock>, args::from_words(kTimeWords)}
		.help("access, atime, ctime, modification, mtime, status or use"),
	// `--zero` IS THREE FACTS, which is why args grew a second companion (#219).
	// coreutils' ZERO_OPTION sets the terminator, applies `-1`'s rule verbatim -
	// "one per line unless the format is already long" - and turns the `?`
	// substitution off; the two it does not do here are the colour and the
	// quoting style #181's tickets 6/7 and 4/7 own. Each is an ordinary store, so
	// a later `-C`, `-l` or `-q` takes its own fact back and leaves the others.
	args::option{'\0', "zero", args::field<&ls_opts::eol>, '\0'}
		.also(args::field<&ls_opts::one_last>, true)
		.also(args::field<&ls_opts::quotes>, quoting::literal)
		.help("end each output line with NUL rather than a newline"));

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
	// The `-i` and `-s` cells' widths, measured once at gobble time. The column
	// solver reads them once per entry PER CANDIDATE column count, so anything
	// that formatted a number in there would be the one allocation in this file
	// that scales with the square of the terminal's width.
	std::size_t inode_digits = 0;
	std::size_t block_digits = 0;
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

// `-s` counts in 512-byte blocks and `-k` in kibibytes; the conversion rounds UP,
// because a block half used is a block used.
[[nodiscard]] std::uintmax_t in_block_units(std::uintmax_t raw_blocks, std::uintmax_t unit) noexcept {
	const std::uintmax_t bytes = raw_blocks * kStatBlockSize;
	return (bytes + unit - 1) / unit;
}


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

// The name as it will be printed. Returns the argument untouched when there is
// nothing to replace, which is every name on a normal filesystem, so the scratch
// string is written to only for the names that need it.
[[nodiscard]] std::string_view printable(std::string_view name, bool hide_control,
                                         std::string& scratch) {
	if (!hide_control || !has_control_bytes(name))
		return name;
	scratch.assign(name);
	for (char& c : scratch)
		if (is_control_byte(static_cast<unsigned char>(c)))
			c = '?';
	return scratch;
}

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

void write_time(std::time_t when, std::time_t now, char out[32]) {
	std::tm tm{};
	if (::localtime_r(&when, &tm) == nullptr) {
		out[0] = '\0';
		return;
	}
	const bool recent = when >= now - kHalfYear && when <= now;
	const char* const shape = recent ? "%b %e %H:%M" : "%b %e  %Y";
	if (std::strftime(out, 32, shape, &tm) == 0)
		out[0] = '\0';
}

// The time `-c` and `-u` select. POSIX's three, through the `st_atime` /
// `st_mtime` / `st_ctime` names rather than through `st_mtim` or `st_mtimespec`:
// the macros are POSIX and identical on both platforms, while the timespec
// members are spelled differently on Linux and Darwin and would need an `#ifdef`
// to buy a nanosecond nothing here prints.
[[nodiscard]] std::time_t time_of(const struct stat& st, time_field which) noexcept {
	switch (which) {
	case time_field::changed: return st.st_ctime;
	case time_field::accessed: return st.st_atime;
	case time_field::modified: break;
	}
	return st.st_mtime;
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
	[[nodiscard]] std::size_t terminal_width(runtime::shell_state& state) const;
	[[nodiscard]] std::size_t tab_stop(runtime::shell_state& state) const;

	// --- gathering ----------------------------------------------------------
	[[nodiscard]] bool needs_stat() const noexcept;
	[[nodiscard]] bool ignored(const char* name) const noexcept;
	void gobble(std::string_view name, const char* full_path, bool command_line);
	void measure(fileinfo& f);
	[[nodiscard]] std::string_view name_of(const fileinfo& f) const noexcept {
		return std::string_view{_arena.data() + f.name_at, f.name_size};
	}
	[[nodiscard]] std::string_view link_of(const fileinfo& f) const noexcept {
		return std::string_view{_arena.data() + f.link_at, f.link_size};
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
	void print_name(const fileinfo& f, bool padded_frills);
	void indent_to(std::size_t from, std::size_t to) const;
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
	bool _headers = false;
	bool _wrote_a_block = false;
	// ZERO IS NO LIMIT, which is coreutils' own sentinel rather than a saving on a
	// second field: `-w 0` says the output line has no length to fit inside, and
	// every reader of this - the column solver and the separator printer - has a
	// branch for it already.
	std::size_t _line_width = 80;
	std::size_t _tab_stop = 8;
	char _eol = '\n';
	std::uintmax_t _block_unit = kStatBlockSize;
	std::time_t _now = 0;
	int _status = 0;

	// Reused for the whole invocation. `clear()` keeps the capacity, which is the
	// point: a `-R` over a deep tree pays the largest directory's allocation once.
	std::vector<fileinfo> _files;
	std::string _arena;
	std::string _path;     // the stat path being built, reused per entry
	std::string _scratch;  // `-q`'s rewrite, reused per name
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

	// `-q` is on by default at a terminal, per POSIX, and off into a pipe - where
	// a `?` would corrupt the very name a script is about to act on. `--zero`
	// writes the third state and turns it off at a terminal too.
	_hide_control = _opts.quotes == quoting::question_marks ||
	                (_opts.quotes == quoting::undecided && a_terminal);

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
	_block_unit = _opts.kibibytes ? 1024 : kStatBlockSize;
	_now = std::time(nullptr);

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
bool lister::needs_stat() const noexcept {
	return _shape == layout::long_form || _opts.inode || _opts.blocks ||
	       _opts.marks != indicator::none || _opts.recursive || _opts.immediate_dirs ||
	       _opts.sort_by == ordering::time || _opts.sort_by == ordering::size;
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
			break;
		}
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

	measure(f);
	_files.push_back(f);
}

// The display width of what will be printed, computed ONCE per entry. coreutils
// recomputes it inside the column solver's inner loop, which is O(entries x
// candidate column counts) calls into the width tables; caching it here makes the
// solver arithmetic and nothing else.
void lister::measure(fileinfo& f) {
	const std::string_view shown = printable(name_of(f), _hide_control, _scratch);
	// The CLUSTER width and not the byte count (#108): a name with a combining
	// mark in it occupies fewer cells than it has bytes, and a column layout that
	// counted bytes would leave the terminal's cursor somewhere else than the
	// listing thinks.
	f.width = static_cast<std::size_t>(grapheme::string_width(shown));
	if (type_indicator(_opts.marks, f.stat_ok, f.st.st_mode) != '\0')
		++f.width;

	number_buffer buffer;
	if (_opts.inode)
		f.inode_digits = f.stat_ok ? unsigned_text(f.st.st_ino, buffer).size() : 1;
	if (_opts.blocks)
		f.block_digits =
			f.stat_ok ? unsigned_text(in_block_units(static_cast<std::uintmax_t>(f.st.st_blocks),
			                                         _block_unit),
			                          buffer)
			                .size()
			          : 1;
}

// ---------------------------------------------------------------------------
// The order
// ---------------------------------------------------------------------------

void lister::sort_entries() {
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
	// comparison is not - and now that tie-break collates too, so `-t` and `-S`
	// fall back to the same order a plain `ls` gives, on the names they cannot
	// separate.
	const char* const base = _arena.data();
	const ::locale_t collation = collate::locale();
	const auto by_name = [base, collation](const fileinfo& a, const fileinfo& b) {
		const char* const left = base + a.name_at;
		const char* const right = base + b.name_at;
		return (collation != nullptr ? ::strcoll_l(left, right, collation)
		                             : std::strcmp(left, right)) < 0;
	};
	const auto compare = [&](const fileinfo& a, const fileinfo& b) {
		switch (_opts.sort_by) {
		case ordering::time: {
			const std::time_t ta = time_of(a.st, _opts.clock);
			const std::time_t tb = time_of(b.st, _opts.clock);
			if (ta != tb)
				return ta > tb;  // newest first
			break;
		}
		case ordering::size:
			if (a.st.st_size != b.st.st_size)
				return a.st.st_size > b.st.st_size;  // largest first
			break;
		case ordering::name:
		case ordering::none:
			break;
		}
		return by_name(a, b);
	};
	// `-r` REVERSES THE WHOLE COMPARISON, tie-break included, which is what
	// coreutils' `rev_cmp_*` do by swapping their arguments. Reversing only the
	// primary key would leave `ls -rt` grouping equal times forwards inside a
	// backwards listing.
	if (_opts.reverse)
		std::sort(_files.begin(), _files.end(),
		          [&](const fileinfo& a, const fileinfo& b) { return compare(b, a); });
	else
		std::sort(_files.begin(), _files.end(), compare);
}

// ---------------------------------------------------------------------------
// The formats
// ---------------------------------------------------------------------------

void lister::measure_frills() {
	_inode_width = 0;
	_block_width = 0;
	for (const fileinfo& f : _files) {
		_inode_width = std::max(_inode_width, f.inode_digits);
		_block_width = std::max(_block_width, f.block_digits);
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
	return width;
}

void lister::print_name(const fileinfo& f, bool padded_frills) {
	number_buffer buffer;
	if (_opts.inode) {
		const std::string_view text = f.stat_ok ? unsigned_text(f.st.st_ino, buffer) : "?";
		std::printf("%*.*s ", static_cast<int>(padded_frills ? _inode_width : 0),
		            static_cast<int>(text.size()), text.data());
	}
	if (_opts.blocks) {
		const std::string_view text =
			f.stat_ok ? unsigned_text(in_block_units(static_cast<std::uintmax_t>(f.st.st_blocks),
			                                         _block_unit),
			                          buffer)
			          : "?";
		std::printf("%*.*s ", static_cast<int>(padded_frills ? _block_width : 0),
		            static_cast<int>(text.size()), text.data());
	}
	const std::string_view shown = printable(name_of(f), _hide_control, _scratch);
	std::fwrite(shown.data(), 1, shown.size(), stdout);
	if (const char mark = type_indicator(_opts.marks, f.stat_ok, f.st.st_mode); mark != '\0')
		std::fputc(mark, stdout);
}

void lister::print_one_per_line() {
	for (const fileinfo& f : _files) {
		print_name(f, /*padded_frills=*/true);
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
			print_name(f, /*padded_frills=*/true);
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
		print_name(_files[index], /*padded_frills=*/true);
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
		print_name(f, padded);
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
	char mode[11];
	char when[32];
	number_buffer buffer;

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
				cell(row, column::blocks,
				     ok ? unsigned_text(in_block_units(static_cast<std::uintmax_t>(f.st.st_blocks),
				                                       _block_unit),
				                        buffer)
				        : "?");
				break;
			case column::permissions:
				if (ok) {
					mode_string(f.st.st_mode, mode);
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
				cell(row, column::size, ok ? signed_text(f.st.st_size, buffer) : "?");
				break;
			case column::date:
				if (ok) {
					write_time(time_of(f.st, _opts.clock), _now, when);
					cell(row, column::date, when);
				} else {
					cell(row, column::date, "?");
				}
				break;
			case column::name: {
				// The name cell carries everything that trails the name: the type
				// indicator, and a symlink's ` -> target` with the TARGET's own
				// indicator after it. Keeping them in the cell is what lets #183
				// move the column without moving the arrow.
				std::string text{printable(name_of(f), _hide_control, _scratch)};
				if (const char mark = type_indicator(_opts.marks, ok, f.st.st_mode); mark != '\0')
					text.push_back(mark);
				if (f.has_link) {
					text += " -> ";
					// `_scratch` is free again: the name it may have held was copied
					// into `text` a line ago.
					text += printable(link_of(f), _hide_control, _scratch);
					if (const char mark =
					        type_indicator(_opts.marks, f.link_mode_ok, f.link_mode);
					    mark != '\0')
						text.push_back(mark);
				}
				cell(row, column::name, text);
				break;
			}
			}
		}
		_rows.push_back(row);
	}

	for (const long_row& row : _rows) {
		for (std::size_t i = 0; i < _order_size; ++i) {
			const std::size_t index = static_cast<std::size_t>(_order[i]);
			const std::string_view text{_text.data() + row.at[index], row.size[index]};
			const std::size_t width =
				_order[i] == column::name
					? static_cast<std::size_t>(grapheme::string_width(text))
					: text.size();
			if (i != 0)
				std::fputc(' ', stdout);
			if (kRightAligned[index])
				for (std::size_t pad = width; pad < _widths[index]; ++pad)
					std::fputc(' ', stdout);
			std::fwrite(text.data(), 1, text.size(), stdout);
			// The LAST column is never padded on the right; a listing whose lines
			// end in invisible spaces is a listing a `diff` disagrees with.
			if (!kRightAligned[index] && i + 1 != _order_size)
				for (std::size_t pad = width; pad < _widths[index]; ++pad)
					std::fputc(' ', stdout);
		}
		std::fputc(_eol, stdout);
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
	if (is_directory_listing && (_shape == layout::long_form || _opts.blocks))
		std::printf("total %llu%c",
		            static_cast<unsigned long long>(in_block_units(_total_blocks, _block_unit)),
		            _eol);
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
		std::printf(_wrote_a_block ? "\n%s:\n" : "%s:\n", path.c_str());
		_wrote_a_block = true;
	}
	print_block(/*is_directory_listing=*/true);
	_wrote_a_block = true;
}

// ---------------------------------------------------------------------------
// The invocation
// ---------------------------------------------------------------------------

int lister::run(char** operands) {
	std::size_t count = 0;
	for (char** a = operands; *a != nullptr; ++a)
		++count;

	_files.clear();
	_arena.clear();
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
	return _status;
}

} // namespace

// `ls [-1AaBCcdFfgHiIklLmnopqRrSstTwx] [--long-name...] [file...]`.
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

} // namespace lesh::leshnici::coreutils
