#pragma once

#include "runtime/zsh_tables.h"
#include "runtime/arithmetic.h"
#include "leshtl/function_ref.h"
#include "leshtl/heap.h"
#include "runtime/pattern.h"
#include "runtime/zpattern.h"
#include "runtime/zsh_options.h"

#include "leshtl/arena.h"
#include "leshtl/arena_array.h"
#include "leshtl/arena_blocks.h"
#include "leshtl/decimal.h"
#include "leshtl/small_string.h"
#include "leshtl/string.h"
#include "leshtl/vector.h"
#include "runtime/glob.h"
#include "syntax/ast.h"
#include "syntax/lexer.h"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <span>
#include <optional>
#include <string_view>

namespace lesh::runtime {

// The expander's memcpy. An empty run copies nothing and passes no pointer:
// an empty view's data() may be null - a default string_view, or an empty
// arena_array's extend(0) - and glibc declares memcpy's pointers nonnull even
// for a size of zero, so Linux's UBSan stops on it where macOS's libc does not.
// A run of up to sixteen bytes, which most are, is moved here, by two loads that
// may overlap: the call cost more than the copy (#334).
[[gnu::always_inline]] inline void copy_bytes(void* to, const void* from, size_t n) noexcept {
	auto* const out = static_cast<char*>(to);
	const auto* const in = static_cast<const char*>(from);
	const auto two = [&]<typename word>(word) {
		word first;
		word last;
		std::memcpy(&first, in, sizeof first);
		std::memcpy(&last, in + n - sizeof last, sizeof last);
		std::memcpy(out, &first, sizeof first);
		std::memcpy(out + n - sizeof last, &last, sizeof last);
	};
	if (n > 16)
		std::memcpy(to, from, n);
	else if (n >= 8)
		two(uint64_t{});
	else if (n >= 4)
		two(uint32_t{});
	else if (n != 0) {
		const char middle = in[n / 2];
		const char last = in[n - 1];
		out[0] = in[0];
		out[n / 2] = middle;
		out[n - 1] = last;
	}
}

// Which occurrences ${x/pat/rep} replaces (#240).
enum class replace_kind : uint8_t {
	first,   // ${x/pat/rep}
	all,     // ${x//pat/rep}
	prefix,  // ${x/#pat/rep}
	suffix,  // ${x/%pat/rep}
	whole,   // ${x/#%pat/rep}  ${x:/pat/rep}  - zsh only
};

// Word expansion. See issue #11.
//
// The expander is a pure function of (word node, shell state) producing zero or
// more FIELDS. It is called by the executor PER COMMAND at execution time, not
// as a stage that runs once: POSIX requires a loop body to re-expand on every
// iteration, and `$?` changes between commands.
//
// It depends on two ports rather than on the executor or on a concrete state
// type. That keeps it testable in isolation, and it breaks a cycle every shell
// surveyed in #14 has: command substitution must run a command, and running a
// command must expand words.

// An Array's elements as the state stores them (#283): every element's bytes
// packed into one buffer, and `ends[i]` one past element i's last byte. Reading
// element i is two loads and no scan.
//
// A VIEW, VALID UNTIL THE NEXT WRITE TO ANY VARIABLE. A subscript can assign
// (`$f[i++]`), so the expander evaluates every subscript first and looks the
// name up again afterwards; it never holds one of these across an expansion
// that could run code (#271 B-5's hazard, one level up).
struct array_view {
	const char* bytes = nullptr;
	const uint32_t* ends = nullptr;
	uint32_t count = 0;
	// 0-based; `i < count`.
	[[nodiscard]] std::string_view operator[](uint32_t i) const noexcept {
		const uint32_t begin = i == 0 ? 0 : ends[i - 1];
		return {bytes + begin, ends[i] - begin};
	}
};

// How an Array's `elements` are named. `dense`: element i is index i. `hash`
// (#365): they are its values, and `parameter_source::lookup_keys` lists the
// keys in the same order. `gapped` (#349): only the set elements are there, and
// `parameter_source::lookup_indices` lists their indices.
enum class array_shape : uint8_t { dense, hash, gapped };

// The indices of a gapped Array, 0-based and ascending, one per element.
struct array_indices {
	const int64_t* at = nullptr;
	uint32_t count = 0;
	// One past the highest, which a negative subscript counts back from.
	// Unsigned: the highest index there is, 2^63-1, has one past it too.
	[[nodiscard]] uint64_t end() const noexcept {
		return count == 0 ? 0 : static_cast<uint64_t>(at[count - 1]) + 1;
	}
	// Where the first index not below `index` is: `count` when there is none.
	[[nodiscard]] uint32_t position(int64_t index) const noexcept {
		uint32_t low = 0;
		for (uint32_t high = count; low < high;) {
			const uint32_t middle = low + (high - low) / 2;
			if (at[middle] < index)
				low = middle + 1;
			else
				high = middle;
		}
		return low;
	}
	[[nodiscard]] bool has(int64_t index) const noexcept {
		const uint32_t p = position(index);
		return p < count && at[p] == index;
	}
};

// One parameter's value: a scalar, or an Array's elements. Every reader of a
// whole Array reads `elements`, whatever its shape.
struct parameter_value {
	std::string_view scalar;
	array_view elements;
	bool is_array = false;
	array_shape shape = array_shape::dense;
	[[nodiscard]] bool is_hash() const noexcept { return shape == array_shape::hash; }
};

// What the expander needs from shell state, as a port - so it does not depend on
// the state's representation, which #12 has not designed yet, and so tests can
// supply a fake.
class parameter_source {
public:
	virtual ~parameter_source() = default;
	LESH_TL_CLASS_HEAP
	// False when the parameter is unset. An unset parameter expands to nothing;
	// whether that is an error under `set -u` is the caller's policy, not ours.
	//
	// An ARRAY is not a scalar and this reports it unset (#283): every reader of
	// `PATH`, `IFS` or `HOME` - and arithmetic - asks a scalar question.
	[[nodiscard]] virtual bool lookup(std::string_view name, std::string_view& value) const = 0;
	// The same lookup, answering an Array too. The default is a source with no
	// arrays, so a fake that predates them keeps compiling and keeps meaning
	// what it meant.
	[[nodiscard]] virtual bool lookup_value(std::string_view name, parameter_value& out) const {
		out.is_array = false;
		return lookup(name, out.scalar);
	}
	// lookup_value for who asks only whether it is an Array and reads `scalar`:
	// a hash's `elements` are left empty, since `$commands` would list every
	// directory of PATH for them (#334).
	[[nodiscard]] virtual bool peek_value(std::string_view name, parameter_value& out) const {
		return lookup_value(name, out);
	}
	// zsh's prompt expansion, for the `(%)` flag (#370): `full` is `(%%)`,
	// which honours PROMPT_SUBST, PROMPT_PERCENT and PROMPT_BANG. False when
	// this source has no shell behind it, and `%%` is then all the flag reads.
	[[nodiscard]] virtual bool expand_prompt(std::string_view text, bool full,
	                                         lesh::tl::string& out) const {
		(void)text;
		(void)full;
		(void)out;
		return false;
	}
	// Whether `name` holds a hash (#365), asked before a subscript is
	// evaluated - a hash's subscript is a key, an Array's arithmetic - and
	// only while g_hashes_alive says one exists.
	[[nodiscard]] virtual bool names_hash(std::string_view name) const {
		(void)name;
		return false;
	}
	// The keys of the hash whose `values` lookup_value listed, in their order
	// (#365): `$commands` lists PATH's directories for the two of them once (#334).
	// False when `name` is not a hash. Valid until the next write.
	[[nodiscard]] virtual bool lookup_keys(std::string_view name, const array_view& values,
	                                       array_view& out) const {
		(void)name;
		(void)values;
		(void)out;
		return false;
	}
	// A gapped Array's indices (#349), in the order lookup_value lists its
	// elements. None when `name` is not one. Valid until the next write.
	[[nodiscard]] virtual array_indices lookup_indices(std::string_view name) const {
		(void)name;
		return {};
	}
	// One key of a hash (#365). False when `name` is not a hash or has no
	// such key. The view lives until the next write to any variable.
	[[nodiscard]] virtual bool lookup_key(std::string_view name, std::string_view key,
	                                      std::string_view& out) const {
		(void)name;
		(void)key;
		(void)out;
		return false;
	}
	[[nodiscard]] virtual std::string_view home_directory() const = 0;
	// A NAMED user's home directory, for `~user`. False when there is no such user,
	// which POSIX leaves unspecified and dash answers by leaving the word alone -
	// `echo ~nosuchuser` prints `~nosuchuser` at status zero. On the port rather
	// than in the expander so the password database stays out of a pure function of
	// (word, shell state), and so a test can name a user that exists nowhere.
	[[nodiscard]] virtual bool home_directory_of(std::string_view user,
	                                             std::string_view& out) const = 0;
	// What `path` is shortened to under a `~`, given $HOME: $HOME itself, or one
	// of zsh's named directories (#444) when it saves more.
	[[nodiscard]] virtual directory_base directory_base_of(std::string_view path,
	                                                       std::string_view home) const {
		(void)path;
		return {home, {}};
	}
	// What bash's glob settings that are no option of zsh's say (#469), asked
	// only while zsh_opt::kBashGlobNote is set: globstar, globskipdots off, and
	// GLOBIGNORE's value.
	struct bash_glob {
		bool star = false;
		bool dot_dirs = false;
		std::string_view ignore;
	};
	[[nodiscard]] virtual bash_glob bash_glob_settings() const { return {}; }
	// bash's patsub_replacement (#469), asked for a replacement with a `&` in it.
	[[nodiscard]] virtual bool ampersand_is_match() const { return true; }
	// bash without posix mode: a `~` after the `=` of an argument that looks like
	// an assignment is expanded, `dd if=~/x`.
	[[nodiscard]] virtual bool tilde_in_arguments() const { return false; }
	// Field separators. POSIX defaults to space, tab, newline when IFS is unset.
	[[nodiscard]] virtual std::string_view ifs() const = 0;

	// Special and positional parameters. Separate from lookup() because they are
	// not variables: they have no names in the variable table, `shift` renumbers
	// them, and a function replaces them for the duration of a call.
	[[nodiscard]] virtual int last_status_value() const = 0;
	[[nodiscard]] virtual int process_id_value() const = 0;
	[[nodiscard]] virtual size_t positional_count() const = 0;
	// 1-based, matching $1. Returns false past the end.
	[[nodiscard]] virtual bool positional_at(size_t index, std::string_view& out) const = 0;
	[[nodiscard]] virtual std::string_view script_name_value() const = 0;
	// `$-`: the letters of the shell options currently on. A parameter, not a
	// query about options, which is why it belongs on this port rather than
	// reaching into shell state - the expander must not know what an option is.
	[[nodiscard]] virtual std::string_view option_flags() const = 0;
	// zsh's `${(t)name}`: the words describing the parameter's type and
	// attributes, joined by `-` - `scalar`, `array-local`, `integer-export` -
	// written into `out`. Zero when `name` is not set, or when the port does
	// not say. Read only by the flag, so it costs nothing anywhere else.
	[[nodiscard]] virtual size_t describe_parameter(std::string_view name, char* out,
	                                                size_t capacity) const {
		(void)name;
		(void)out;
		(void)capacity;
		return 0;
	}
	// bash's `${x@a}` (#469): the letters `declare -p` shows for `name`, `Ar`
	// or `i`, appended to `out`. False when nothing declared the name.
	[[nodiscard]] virtual bool attribute_letters(std::string_view name, tl::string& out) const {
		(void)name;
		(void)out;
		return false;
	}
	// `${!r}` for a nameref r (#469): the name it holds. False when it is none.
	[[nodiscard]] virtual bool reference_target(std::string_view name,
	                                            std::string_view& target) const {
		(void)name;
		(void)target;
		return false;
	}
	// `${a[@]@A}`: the whole `declare -a a=(...)`, as `declare -p` prints it.
	virtual void declaration_of(std::string_view name, tl::string& out) const {
		(void)name;
		(void)out;
	}
	// `${!prefix*}`: every set parameter whose name starts with `prefix`,
	// sorted, appended to `names` with a space after each.
	virtual void names_starting(std::string_view prefix, tl::string& names) const {
		(void)prefix;
		(void)names;
	}
	// Whether reading what `text` names, found in a value, made the shell leave a
	// `$( )` that had no process (shell_state::leaves_to_read).
	[[nodiscard]] virtual bool leaves_to_read(std::string_view text) const {
		(void)text;
		return false;
	}
	// Whether the zsh option of `row` is away from its default, for the options
	// `_options` has no bit of.
	[[nodiscard]] virtual bool option_flipped(size_t) const { return false; }
	// A scalar's value as assigned, before `typeset -u`, `-l` and the like
	// made it what `$name` reads: what `${(P)name}` names. False when the
	// port keeps no such value, and the caller reads `$name`.
	[[nodiscard]] virtual bool assigned_value(std::string_view name, std::string_view& out) const {
		(void)name;
		(void)out;
		return false;
	}
};

// What a command substitution DID. Three answers, not two.
//
// It was a bool, and the bool could not say the thing that mattered: a body that
// will not PARSE is a different answer from one that ran and failed, and the
// difference is exactly what #57 lost. The child refused, `_exit(2)`, and its
// status was indistinguishable from a body that ran `exit 2` - so nothing could
// act on it and `echo $(if true)` reported success.
enum class substitution_result {
	ok,
	// The substitution could not be performed at all: no pipe, or no process.
	// The shell is out of resources rather than the input being wrong.
	unavailable,
	// The body is not shell input, and has already been reported. POSIX makes a
	// syntax error fatal to a non-interactive shell wherever it appears, and this
	// is one - dash refuses `$(if true)` at 2 without running the command around
	// it.
	malformed,
	// A keyboard interrupt arrived while the body ran, or before it could start,
	// and the interactive default is what answers it (#237): the command the
	// substitution belongs to must not run. Nothing is reported - the boundary
	// after the command abandons the rest of the line and sets `$?` to 130, as
	// zsh and bash do after a Ctrl-C in `$( )`.
	interrupted,
	// The output is more than the shell may hold (#493). Not reported yet.
	too_large,
};

// The port that breaks the cycle.
//
// Rather than the expander depending on the executor, the executor supplies
// this. Completion supplies NOTHING, and that is a supported mode: expanding
// without the power to execute is exactly what a line editor needs, and it is
// how Oils' CompletionWordEvaluator and fish's FAIL_ON_CMDSUBST both work.
// Running a destructive command substitution merely to offer a completion would
// be catastrophic, so the type system prevents it rather than a convention
// someone has to remember.
class command_runner {
public:
	virtual ~command_runner() = default;
	LESH_TL_CLASS_HEAP
	[[nodiscard]] virtual substitution_result run_and_capture(std::string_view code,
	                                                          tl::arena_array<char>& out) = 0;
	// zsh's `=cmd` (#342): the pathname `name` runs from, found on $PATH as
	// `whence -p` finds it - a builtin, alias or function does not count - or
	// `name` itself when it holds a `/` and names an executable. False for none.
	[[nodiscard]] virtual bool command_path(std::string_view, tl::string&) { return false; }
	// A process substitution (#400): `<(...)`, `>(...)` or `=(...)`, `whole` as
	// written with its opener and `)`. Started, and the pathname it expands to
	// written into `out` - `/dev/fd/N`, or the temporary file `=(...)` filled.
	// The port's owner keeps what it started until the command is over.
	[[nodiscard]] virtual substitution_result process_substitution(std::string_view,
	                                                               tl::string&) {
		return substitution_result::unavailable;
	}
	// The code of a glob qualifier (glob_qualifiers), for the pathname `name`.
	// `replies` gets what it left in `reply` or `REPLY`.
	virtual glob_reply run_glob_code(std::string_view code, std::string_view name,
	                                 std::string_view context,
	                                 tl::vector<tl::small_string>& replies) {
		(void)code;
		(void)name;
		(void)context;
		(void)replies;
		return glob_reply::drop;
	}
};

// Assigning to a parameter from ${x=default}. Separate from arithmetic's port
// because it writes strings rather than integers.
class parameter_assigner {
public:
	virtual ~parameter_assigner() = default;
	LESH_TL_CLASS_HEAP
	// False when the assignment was REFUSED - a readonly variable - having already
	// reported it. POSIX makes that a variable assignment error, which is fatal to
	// a non-interactive shell, so `readonly x; : ${x=1}; echo not reached` must
	// print nothing: the expander cannot decide that without a status back.
	[[nodiscard]] virtual bool assign_parameter(std::string_view name,
	                                            std::string_view value) = 0;
	// zsh's `${(A)name=word}`: `name` becomes an Array of `elements`. False
	// when refused, reported by the assigner as assign_parameter's are; the
	// default refuses quietly, for an assigner that has no Arrays.
	[[nodiscard]] virtual bool assign_array(std::string_view name,
	                                        std::span<const std::string_view> elements) {
		(void)name;
		(void)elements;
		return false;
	}
	// A number the shell sets itself, `$MBEGIN`: an integer where the table has
	// such, and never a failure of the expansion.
	virtual void assign_integer(std::string_view name, int64_t value) {
		(void)assign_parameter(name, tl::decimal{value});
	}
	// `${h[key]=word}`: the hash's key takes `value`; and `${a[i]=word}`,
	// `${s[i,j]::=word}`: the elements or characters `first` to `last`, 1-based.
	// Refused as assign_parameter's are; the defaults refuse quietly.
	[[nodiscard]] virtual bool assign_key(std::string_view name, std::string_view key,
	                                      std::string_view value) {
		(void)name;
		(void)key;
		(void)value;
		return false;
	}
	[[nodiscard]] virtual bool assign_element(std::string_view name, int64_t first, int64_t last,
	                                          std::string_view value) {
		(void)name;
		(void)first;
		(void)last;
		(void)value;
		return false;
	}
};

struct pattern_captures;
struct search_pattern;

// zsh's (#b) and (#m) after a successful match of `text`: the groups into
// `match`, `mbegin` and `mend`, the whole match into MATCH, MBEGIN and MEND -
// positions in characters, counted from `base`, `mend` the last character's. A group that
// took no part is empty, at -1. Nothing when the pattern recorded nothing.
// `known`, for a caller with many matches in one text, is how many characters stand
// before the last one: they are counted on from there.
struct character_count {
	size_t at = 0;
	int64_t characters = 0;
};
void publish_captures(parameter_assigner& to, std::string_view text,
                      const pattern_captures& caps, int64_t base = 1,
                      character_count* known = nullptr);

// What a caller wants expanded into a single VALUE rather than into a field list.
//
// All three suppress field splitting and pathname expansion, and all three differ
// in their QUOTING rules - which is exactly what one `quoted` flag could not say.
// It stood for "no field splitting" and "double-quoted backslash rules" at once,
// so a redirection operand kept the backslash in `cat <\i'n'"0"`, an assignment
// kept it in `x=\!`, and a here-document body had its quotes REMOVED because it
// was lexed as the interior of a word (#42).
enum class value_context {
	// `x=value`, and the value half of an `export`/`readonly`/prefix assignment.
	// Unquoted backslash rules, and a tilde is eligible after an unquoted colon.
	assignment,
	// The word after `<` or `>`. Unquoted backslash rules; a tilde is eligible only
	// at the start, because POSIX confines the after-colon rule to assignments.
	redirection_operand,
	// Between the delimiter lines of an unquoted here-document. POSIX 2.7.4 makes
	// it behave as if double-quoted EXCEPT that `"` is not special - so `'` and `"`
	// are ordinary bytes and a backslash escapes only `$`, `` ` ``, `\` and a
	// newline. dash prints `a\"b 'c' "d"` unchanged.
	here_document_body,
};

// POSIX 2.9.1's DECLARATION UTILITY, as a scan over one simple command's words.
//
// `export A=$a` and `readonly A=$a` are assignments wearing a command's clothes:
// POSIX expands their `NAME=value` operands the way it expands a plain `A=$a` -
// a tilde is eligible after an unquoted colon, and neither field splitting nor
// pathname expansion applies. Every such operand went through expand_word like
// an ordinary argument, so `a='x y'; export A=$a` exported `x` and handed `y` to
// export as a second operand, and `export A=~:~` exported the tildes verbatim.
// One wrong entry point, two wrong answers.
//
// It is a SCAN the caller drives rather than a word_role on the node the way a
// `case` pattern is (#54), because the parser cannot know: `v=export; $v A=~:~`
// is a declaration utility in dash, so the utility's name is only settled once
// the first word has been expanded. The executor is the one place that sees a
// command's words in order and their fields as they arrive.
class declaration_scan {
public:
	// True when `word` - the word's text AS WRITTEN - is one of the operands the
	// rule covers. The unexpanded text is what decides, and that is not an
	// approximation: declutil-p.tst asserts both halves of it, `export A=$a` not
	// splitting and `export $a` with a='A B' exporting two names. dash reads the
	// same text and answers the same way, which is why `export "A"=~` leaves the
	// tilde alone - the word does not OPEN with a name.
	[[nodiscard]] bool operand_is_assignment(std::string_view word) const noexcept {
		return _state == state::declaring && assigns(word);
	}

	// Offers the first field a word expanded to, for a word that was not taken as
	// an assignment operand. Only the words BEFORE the utility's name can change
	// the answer: once a declaration utility has been named nothing takes it back,
	// so `export B A=$a` still assigns `x y` as dash does.
	//
	// `literal`: the word was written out, unquoted, and is not a reserved word that
	// is disabled. True when the answer is the shell's: settle_as_zsh or
	// settle_as_others then. A declaration written out and first is one in all.
	[[nodiscard]] bool note_expanded_word(std::string_view field, bool literal) noexcept;
	// Whether the name has not been seen yet: past it a word changes nothing,
	// and the caller need not call.
	[[nodiscard]] bool searching() const noexcept { return _state == state::searching; }

	// zsh: only a reserved word declares, first and `literal`. As a builtin's name -
	// `builtin local x=$w`, `$m x=$w`, `\typeset x=$w` - its operands are ordinary
	// words, `alias`'s too, and true asks for the tildes of a value in them
	// (expander::read_values).
	[[nodiscard]] bool settle_as_zsh(bool literal) noexcept {
		if (_state != state::declaring)
			return _state == state::defining;
		if (literal && !_after_builtin && !_after_noglob)
			return false;
		_state = state::other;
		return true;
	}
	// The other shells: `builtin` names a utility like any other. In bash so do
	// `command` and a name that is not `literal`: `$m x=$w`, `\export x=$w` and
	// `command export x=$w` split.
	void settle_as_others(bool literal, bool bash) noexcept {
		if (_after_builtin || (bash && (_after_command || (_state == state::declaring && !literal))))
			_state = state::other;
	}

private:
	// Whether `word` is `name=...` or `name+=...`.
	[[nodiscard]] static bool assigns(std::string_view word) noexcept;

	enum class state : uint8_t {
		// Before the command name. `command` and its options may still precede it.
		searching,
		// A declaration utility has been named. Sticky.
		declaring,
		// `alias` has been named.
		defining,
		// Some other utility has been named.
		other,
	};
	state _state = state::searching;
	// A `command` has been seen, so a following `-p`/`-v`/`-V`/`--` belongs to it
	// rather than being the command name - `command -p export A=~:~` expands both
	// tildes in dash. Tracked rather than assumed of any leading `-`, because in
	// the command name's OWN position a word opening with `-` is the name.
	bool _after_command = false;
	bool _after_builtin = false;
	bool _after_noglob = false;
};

enum class expansion_status {
	ok,
	command_substitution_unavailable,  // no runner supplied - completion's mode
	unsupported_construct,             // a construct that is not implemented
	parameter_unset,                   // ${x?message} fired
	// An unterminated construct INSIDE an expansion, or expansion nested deeper
	// than the shell will follow. Separate from unsupported_construct because the
	// INPUT is at fault rather than the shell, and POSIX makes it fatal to a
	// non-interactive shell the way a syntax error is (#48).
	malformed_expansion,
	// POSIX 2.8.1's EXPANSION ERROR: the expansion was attempted and could not be
	// performed. Arithmetic that will not evaluate (`$((1/0))`, `$((--))`) and a
	// name that cannot be assigned (`${1=x}`) are the two.
	//
	// Its own value because unsupported_construct was standing for this AND for
	// "lesh has not built that", and a real error wearing an unimplemented
	// construct's value is precisely how `echo $((1/0))` reached the command line
	// as an empty field at status zero (#39). The two want opposite treatment:
	// this one is fatal to a non-interactive shell, and an unbuilt construct must
	// not be.
	expansion_error,
};

// The operator of a `${...}` form; defined beside the parser in expander.cpp.
enum class param_op;

class expander {
public:
	// The words are an Array's elements, not arguments; see tilde_in_arguments.
	void take_list_words() noexcept { _list_words = true; }
	// `vars` is optional and separate from `params`, because arithmetic ASSIGNS
	// (`$((i += 1))`) while parameter expansion only reads. Completion supplies
	// none, and arithmetic then evaluates against zeroes rather than mutating
	// state as a side effect of drawing a suggestion.
	expander(tl::buffer_pool& pool, const parameter_source& params,
	         command_runner* runner = nullptr, bool glob_enabled = true,
	         arithmetic_variables* vars = nullptr,
	         parameter_assigner* assign = nullptr,
	         bool unset_is_error = false,
	         zsh_opt::option_flags options = zsh_opt::option_flags{}) noexcept
		: _pool(pool), _blocks(pool), _params(params), _runner(runner),
		  _glob_enabled(glob_enabled), _vars(vars), _assign(assign),
		  _unset_is_error(unset_is_error), _options(options) {}

	// The interior of one `[...]` an element write names (#283): `i` or `a,b`,
	// each side expanded and then evaluated as arithmetic. A refusal is
	// reported here and makes fatal_error() true.
	[[nodiscard]] expansion_status evaluate_subscript(std::string_view interior, int64_t& first,
	                                                  int64_t& last, bool& range) noexcept;
	// The interior of one `[...]` on a HASH (#365): the key, never arithmetic.
	// zsh's reading keeps quotes as part of the key and takes a backslash off
	// only before a bracket or a backslash - `h['a b']` names the key `'a b'`;
	// under basharrays it is bash's, quotes removed. `double_quoted` is a
	// subscript inside double quotes, where `\"` is a quote. A refusal is
	// reported here and makes fatal_error() true.
	[[nodiscard]] std::string_view hash_key(std::string_view interior, bool double_quoted) noexcept;
	// `${name[sub]=word}` and its kin: the element, or the hash's key, takes
	// `value` through the assigner. False when refused or not a subscript
	// lesh writes, reported.
	[[nodiscard, gnu::noinline, gnu::cold]] bool assign_subscripted(std::string_view name,
	                                                               std::string_view subscripts,
	                                                               std::string_view value,
	                                                               bool double_quoted) noexcept;
	[[nodiscard, gnu::noinline]] expansion_status flagged_write_subscript(
		std::string_view name, std::string_view interior, int64_t& first, int64_t& last,
		bool& range) noexcept;
	// What `$name[...]` is, as one text appended to `out`.
	[[nodiscard, gnu::noinline, gnu::cold]] expansion_status selected_text(
		std::string_view name, std::string_view subscripts, tl::string& out) noexcept;

	// True when an expansion reported an error POSIX makes FATAL to a
	// non-interactive shell: `${x?message}` fired, or `set -u` met an unset
	// parameter.
	//
	// Sticky, and separate from the returned expansion_status, because
	// expand_value() returns a VALUE and has no status to give back -
	// so a redirection target or an assignment right-hand side would otherwise
	// swallow the error the caller has to act on.
	[[nodiscard]] bool fatal_error() const noexcept { return _fatal_error; }
	// The fatal error was a glob's (#338, #510): a pattern that matched nothing,
	// or one zsh calls bad, and it was reported. The executor answers it with
	// zsh's error abort, or with an external command's status 1.
	[[nodiscard]] bool glob_failed() const noexcept { return _glob_failed; }
	// A failure zsh makes its error abort, status 1: nomatch, or an `=cmd`
	// naming no command (#342).
	[[nodiscard]] bool zsh_error() const noexcept {
		// bash's expansion errors unwind as zsh's do, `errorabort` on (#469).
		return _zsh_error || (_fatal_error && _options.on(zsh_opt::opt::basharrays));
	}
	[[nodiscard]] bool zsh_exit() const noexcept { return _zsh_exit; }
	// The failure was arithmetic's, which bash's `set -e` does not end a script for.
	[[nodiscard]] bool arithmetic_error() const noexcept { return _arithmetic_error; }

	// build_argv's mode (#326): every field expand_word hands out is then a
	// NUL-terminated copy in this expander's blocks - a literal word included,
	// which is otherwise a view into the source - so an argv can point at the
	// fields themselves instead of copying each one a second time.
	void terminate_fields() noexcept { _terminate_fields = true; }
	// The words after a `noglob` that only expansion told.
	void stop_globbing() noexcept { _glob_enabled = false; }
	// Every word from here on has the tildes of `name=value`, as under
	// magicequalsubst: zsh's builtins that take assignments read theirs so.
	void read_values() noexcept {
		_values_read = true;
		_options.bits |= zsh_opt::kMagicEqualNote;
	}
	// Gives `owner` the blocks behind every view this expander handed out, so
	// the views outlive it: the argv's owner sits in the caller's scope.
	void hand_blocks_to(tl::arena_blocks& owner) noexcept { owner.adopt(_blocks); }

	// Expands one word node, appending its fields to `out`.
	//
	// Zero fields is a normal result: an unquoted unset parameter expands to
	// nothing at all, which is why `echo $unset` passes no arguments rather than
	// one empty one.
	expansion_status expand_word(const syntax::tree& t, syntax::node_index word,
	                             tl::arena_array<std::string_view>& out) noexcept;

	// A redirection target as zsh reads one under nomatch (#338): a command
	// word's expansion, so a pattern globs - and matching nothing is reported.
	expansion_status expand_globbed_target(std::string_view text,
	                                       tl::arena_array<std::string_view>& out) noexcept {
		if (text.size() > 1 && text[0] == '=' && _runner != nullptr &&
		    _options.on(zsh_opt::opt::equals) && expand_equals(text.substr(1), out)) [[unlikely]]
			return _fatal_error ? expansion_status::expansion_error : expansion_status::ok;
		return expand_one(text, expand_context{}, false, out);
	}
	// A function definition's name, expanded as a command's word is.
	expansion_status expand_name_word(const syntax::token& word, std::string_view text,
	                                  tl::arena_array<std::string_view>& out) noexcept;
	// zsh's cshnullglob (#338): when every pattern a command held matched
	// nothing, `no match`, as nomatch's failure.
	// Whether any word was globbed, which is when the checks above apply.
	[[nodiscard]] bool globbed() const noexcept { return _patterns != 0; }
	[[nodiscard]] bool every_pattern_failed() const noexcept {
		return _patterns != 0 && _patterns_matched == 0;
	}
	[[gnu::cold]] void report_csh_no_match() noexcept;

	// Expands raw text into a single VALUE with no field splitting and no pathname
	// expansion: `x=a b` assigns "a" and runs `b`, but `x="a b"` assigns "a b" as
	// one value, and neither is globbed. The context says which quoting rules
	// apply - see value_context, which exists because they are not all the same.
	[[nodiscard]] std::string_view expand_value(std::string_view text,
	                                            value_context context) noexcept;
	// An assignment's value that holds a process substitution (#400), zsh's
	// `x=<(ls)`: value_context::assignment's rules, with `<(...)` started.
	[[nodiscard]] std::string_view expand_assignment_with_process_subs(
		std::string_view text) noexcept;

	// The expression of a `(( ))` or `for (( ))` (#347), expanded and evaluated
	// as `$(( ))`'s interior is. A refusal is reported here.
	// `blank_is_zero`: an expression that EXPANDED to nothing is zero, as zsh
	// has it for a `for (( ))` clause: `for (( $(true); ; ))`.
	[[nodiscard]] expansion_status evaluate_arithmetic_command(std::string_view text,
	                                                           int64_t& value,
	                                                           bool blank_is_zero = false,
	                                                           arith_modes extra_mode = 0) noexcept {
		return evaluate_arithmetic(text, value, blank_is_zero,
		                           static_cast<arith_modes>(arith_blank_zero | extra_mode));
	}

private:
	// Which of POSIX's word-expansion treatments apply to a piece of text.
	//
	// One bool used to stand for all of these, and it has now gone wrong three
	// times: `echo "it's"` printed `it` until the LEXING mode became its own
	// parameter (#33), and then `cat <\i'n'"0"` kept its backslash and a
	// here-document body lost its quotes, because "no field splitting" and
	// "double-quoted backslash rules" were still one flag (#42). They are
	// independent properties of a context, not faces of one.
	struct expand_context {
		// Field splitting applies to the result of an unquoted expansion here, and
		// so does pathname expansion - POSIX applies the two to exactly the same
		// text.
		bool split = true;
		// A FIELD LIST is being produced rather than one value, so `"$@"` may yield
		// more than one field. Distinct from `split`: inside double quotes in a
		// command's argument splitting is off while `"$@"` still gives one field per
		// parameter, and in an assignment value neither holds - `x="$@"` joins.
		bool fields = true;
		// POSIX 2.2.3: inside double quotes a backslash escapes only `$`, `` ` ``,
		// `"`, `\` and a newline, and `$@` keeps one field per parameter.
		bool double_quoted = false;
		// The text IS the result of an expansion - the argument of a `${x-word}` or
		// `${x+word}` operator - so its own unquoted literal bytes are part of what
		// field splitting sees. In an ordinary word they are not: `echo a b` is two
		// words because the LEXER split them, and `echo "$x"` on `a b` is one field.
		// But `${a+ x}` really does substitute a leading blank that then separates,
		// which is why the two cannot share one flag. Set only under shwordsplit:
		// zsh's `${u:-a b}` is one field (#336).
		bool substituted = false;
		// The text is a PATTERN - the argument of `${x#word}` and friends. Quoting
		// inside it is TRANSLATED into backslash escapes rather than removed,
		// because a matcher's only channel for "this asterisk is data" is a
		// backslash: `${s#'*'}` trims one literal asterisk, while `${a#*1}` still
		// wildcards. Removing the quotes lost the distinction and made every quoted
		// metacharacter a metacharacter again.
		bool pattern = false;
		// The text is the interior of a `${...}`, where a `}` would END the expansion
		// - so a backslash escapes one even inside double quotes, which is the only
		// way to write a literal brace there. `"${a+a\}b}"` is `a}b` in dash and was
		// `a\}b` here, the whole of quote-p.tst's remaining three cases.
		bool in_braces = false;
		// An expansion's value is DATA even unquoted: zsh's `[[ x == $p ]]`,
		// `case` pattern and `${x#$p}` without globsubst (#320, #337). Only
		// meaningful with `pattern`.
		bool literal_values = false;
		// What a QUOTED byte becomes besides itself. `regex`: the text is a bash
		// `=~` operand, and the byte is escaped for regcomp (#320).
		// `replacement`: the text is what `${x/pat/text}` puts in bash (#469),
		// where a `&` is the match unless it was quoted, so a quoted `&` or `\\`
		// gets a backslash for expand_bash_replacement to read.
		enum class quoted_form : uint8_t { plain, regex, replacement };
		quoted_form quoted = quoted_form::plain;
		// The word holds a process substitution (#400), the lexer's flag_process_sub
		// on its token: only then is `<(...)` a segment rather than bytes, so the
		// inner text of `$(( a<(b) ))` and every other word read as they did.
		bool process_subs = false;
		// The text goes to an accumulator of its own, whose fields nothing looks at
		// again: see note_late_prefix.
		bool aside = false;
		// The text is an arithmetic expression: `$#-1` is a subtraction there.
		bool arithmetic = false;
		// How the text is LEXED, which is a third thing again: a single quote is an
		// ordinary byte inside double quotes and in a here-document body, and a
		// tilde is eligible only where a word begins.
		//
		// Last, so that a designated initialiser reads in the order POSIX applies
		// the rules; every construction site names its fields, because a positional
		// one silently reassigned the members the day `substituted` was added.
		syntax::lex_mode mode = syntax::lex_mode::word_interior;

		// True when a backslash before `c` escapes it. The here-document body is the
		// case that forced this out of the double_quoted flag: it has double-quote
		// rules minus `"`, so `\"` stays `\"` there and becomes `"` inside quotes.
		[[nodiscard]] constexpr bool escapes(char c) const noexcept {
			// Outside quotes a backslash escapes anything, except in what an
			// unquoted `${(e)x}` reads: that is a here-document's body.
			if (!double_quoted && mode != syntax::lex_mode::here_doc_body)
				return true;
			if (c == '$' || c == '`' || c == '\\' || c == '\n')
				return true;
			if (c == '}' && in_braces)
				return true;
			return c == '"' && mode != syntax::lex_mode::here_doc_body;
		}
	};

	expansion_status expand_text(std::string_view text, expand_context ctx,
	                             tl::arena_array<std::string_view>& out) noexcept;
	// Expands `text` into one value with the quoting rules of `outer`, which is what
	// the argument of `${x=word}` and `${x?word}` needs: the value assigned or the
	// message printed is one string, but its backslashes and quotes read the same
	// way as the text around the expansion.
	[[nodiscard]] std::string_view expand_to_value(std::string_view text,
	                                               expand_context outer) noexcept;
	void append(std::string_view bytes) noexcept;
	// `Literal`: the bytes are not a pattern (globsubst off, #337), so a
	// metacharacter among them is escaped in the pattern form, as a quoted one is.
	template <bool Literal = false>
	void append_split(std::string_view bytes, tl::arena_array<std::string_view>& out) noexcept;
	// The end of a value append_split split. zsh, unlike POSIX, owes an empty
	// field after a separator that ends the value: `a:` split at `:` is two.
	void end_split() noexcept {
		if (_run == split_run::delimited && zsh_expansion()) {
			_run = split_run::none;
			_run_closed_a_field = false;
			_field_started = true;
		}
	}
	// Between two elements of an unquoted Array or `$@` that shwordsplit
	// splits. zsh joins them with IFS's first character and splits that, so an
	// empty element is a field unless that character is white space.
	void next_split_element(tl::arena_array<std::string_view>& out) noexcept;
	// The interior of one `$((...))`, evaluated: `value`, and in `shown` the text
	// of an answer zsh prints its own way - a float, `[#16]` - which stays
	// valid until the next call. `shown` is untouched for a plain integer.
	[[gnu::noinline]] expansion_status evaluate_arithmetic_segment(std::string_view inner,
	                                                              int64_t& value,
	                                                              std::string_view& shown) noexcept;
	// The value of an unquoted expansion in a field list (#336, #337): split on
	// IFS when `split`, a pattern under globsubst and data without it. Unsplit, an
	// empty value is no content, so a word that is only `$empty` is no field.
	// `ends` false: more of the same value follows, and the caller ends the split.
	void append_unquoted(std::string_view value, expand_context ctx, bool split,
	                     tl::arena_array<std::string_view>& out, bool ends = true) noexcept;
	[[nodiscard]] bool refuses_tilde(std::string_view name) noexcept;
	[[nodiscard]] std::string_view with_pattern_operand(std::string_view rest) noexcept;
	[[nodiscard]] expansion_status append_named_by_function(std::string_view body,
	                                                        expand_context ctx) noexcept;
	void append_length(size_t length, expand_context ctx,
	                   tl::arena_array<std::string_view>& out) noexcept;
	void note_alternatives(std::string_view value, expand_context ctx) noexcept;
	[[nodiscard]] bool has_alternatives(std::string_view pattern) const noexcept;
	void group_alternatives(tl::arena_array<char>& pattern) noexcept;
	// What an unquoted value brought into a pattern, for settle_pattern.
	static constexpr uint8_t value_alternatives = 1, value_brackets = 2, value_late_prefix = 4;
	void note_pattern_value(std::string_view value) noexcept;
	void settle_pattern(tl::arena_array<char>& pattern) noexcept;
	void note_pattern_text(std::string_view text) noexcept;
	[[nodiscard]] bool is_unbalanced(std::string_view pattern) const noexcept;
	[[nodiscard]] std::string_view append_value_tilde(std::string_view value,
	                                                  expand_context ctx) noexcept;
	void push_byte(char c) noexcept;
	// The lexer of a word's text, with this preset's rule for a brace in
	// `${...}` - the one the parser read the word by.
	[[nodiscard]] syntax::lexer word_lexer(std::string_view text) const noexcept {
		syntax::lexer lx{text};
		if (!_options.on(zsh_opt::opt::zsharithmetic)) [[unlikely]]
			lx.nest_braces(false);  // the sh and bash presets
		return lx;
	}
	[[nodiscard]] syntax::ansi_c_step decode_escape(std::string_view body, size_t at) const noexcept;
	// The same context, marked as the interior of a `${...}`.
	[[nodiscard]] static expand_context brace_ctx(expand_context ctx) noexcept;
	// A segment body with its line continuations removed. See the definition.
	[[nodiscard]] std::string_view without_continuations(std::string_view body) noexcept;
	// The code inside backquotes, with the escapes POSIX 2.6.3 removes.
	[[nodiscard]] std::string_view unescape_backquotes(std::string_view code,
	                                                   bool in_double_quotes) noexcept;
	// Bytes that arrived QUOTED: escaped in a pattern context; verbatim in the
	// field otherwise, and escaped in the PATTERN FORM beside it when one is being
	// built - see _pattern.
	void append_quoted(std::string_view bytes, expand_context ctx) noexcept;
	// Marks the next byte appended to the field as DATA in the pattern form.
	void escape_in_pattern() noexcept;
	// Bytes that came out of an EXPANSION: escaped only when the expansion itself
	// was inside double quotes, because an unquoted `${a}` in a pattern is a
	// pattern - `w='ab\bc' a='*'; ${w#${a}b}` matches while `${w#"${a}b"}` does not.
	void append_value(std::string_view bytes, expand_context ctx) noexcept;
	bool finish_field(tl::arena_array<std::string_view>& out, bool even_if_empty = false) noexcept;

	// Where a run of IFS separators stands. Held across segments because ONE
	// separator can be split between them: `$a$b` with a='1 ' and b=' 2' is two
	// fields, not three, and the two spaces belong to one separator.
	enum class split_run : uint8_t {
		none,       // in a field, or before the word's first byte
		white,      // inside a separator that has seen only IFS white space
		delimited,  // inside a separator whose one non-white-space slot is used
	};
	split_run _run = split_run::none;
	// Whether the separator in progress has already ended a field. A separator owes
	// exactly one field boundary, and which byte of it pays depends on whether
	// there was a field to close when the run began.
	bool _run_closed_a_field = false;

	tl::buffer_pool& _pool;
	// EVERY BLOCK THIS EXPANDER HANDS OUT A VIEW OF, and the reason the views are
	// safe to return at all. A field, a `$@` join, an unescaped backquote body, a
	// formatted `$?` and a globbed pathname are all copies into arena storage, and
	// the arena's answer past 32 KB is a `malloc` block nobody else will free
	// (#226). One expander is built per construct - `make_expander` in the executor
	// - and it outlives the fields it produced in every case: build_argv copies
	// them into the argv, run_for iterates them, apply_here_doc assigns them into a
	// std::string, and shell_state owns the values it is given (ADR-0007). So the
	// expander is the CONSUMER's scope, and this is where the blocks go back.
	tl::arena_blocks _blocks;
	const parameter_source& _params;
	command_runner* _runner;
	// `set -f` disables pathname expansion entirely.
	bool _glob_enabled = true;
	arithmetic_variables* _vars = nullptr;
	parameter_assigner* _assign = nullptr;
	// `set -u`: expanding an unset parameter is an error rather than an empty
	// string. Held as state rather than asked of the parameter_source, because
	// POSIX makes it the CALLER's policy - completion expands the same words
	// without wanting the shell to die over an unset variable.
	bool _unset_is_error = false;
	// The shell's option word (#329), snapshotted at construction: shwordsplit
	// and globsubst for an unquoted Array element, ksharrays and
	// posixidentifiers for an unbraced `$f[i]` and `$#f`, globsubst for a `[[`
	// pattern, rematchquoteliteral for `=~`, ignorebraces for brace expansion.
	zsh_opt::option_flags _options;
	bool _fatal_error = false;
	bool _glob_failed = false;
	void glob_fails() noexcept { _glob_failed = _zsh_error = _fatal_error = true; }
	bool _zsh_error = false;
	// The zsh error was `${x?}`'s, which exits a script rather than abort to
	// the nearest `eval`.
	bool _zsh_exit = false;
	bool _arithmetic_error = false;
	// Patterns walked and patterns that matched, for cshnullglob.
	uint32_t _patterns = 0;
	uint32_t _patterns_matched = 0;
	// See terminate_fields.
	bool _terminate_fields = false;

	// Reports an unset parameter under `set -u` and records the fatal error.
	// Returns true when it fired, so a caller can skip substituting nothing.
	bool report_unset(std::string_view name, bool arithmetic = false) noexcept;

	// Reports an unterminated construct found inside an expansion and records the
	// fatal error. Worded exactly as the parser words it, because which layer
	// caught it is lesh's business and not the user's.
	void report_malformed(syntax::token_error error) noexcept;
	[[gnu::cold]] void refuse_assignment() noexcept;

	// zsh's `=cmd` (#342). See expander.cpp.
	[[gnu::cold]] bool expand_equals(std::string_view rest,
	                                 tl::arena_array<std::string_view>& out) noexcept;
	[[gnu::cold]] std::string_view equals_value(std::string_view text) noexcept;
	// The command's pathname as a field; without one, _fatal_error.
	[[gnu::cold, gnu::noinline]] std::string_view command_field(std::string_view name) noexcept;
	void note_late_prefix(char first, expand_context ctx, size_t field) noexcept;
	void settle_late_values(tl::arena_array<char>& value) noexcept;
	expansion_status settle_word(std::string_view text, tl::arena_array<char>& accumulator,
	                             bool one_value, tl::arena_array<std::string_view>& out,
	                             tl::arena_array<std::string_view>& patterns, size_t first) noexcept;
	// zsh's nomatch: see expander.cpp.
	[[gnu::cold]] void report_no_match(std::string_view pattern) noexcept;
	// Reports arithmetic that would not evaluate and records the fatal error.
	// `expression` is the text as the evaluator received it, which dash prints
	// too - `$((1/0))` and `$((x/0))` are the same complaint about different
	// input, and the message that names neither is the one nobody can act on.
	void report_arithmetic(const arithmetic_result& r, std::string_view expression) noexcept;

	// `text` expanded and then evaluated as arithmetic: the interior of `$((...))`
	// and each operand of `${x:offset:length}`. Every refusal is reported and
	// recorded here; `value` is set only when the result is ok. `blank_is_zero`
	// is the operands': one that expands to nothing is zero there.
	[[nodiscard]] expansion_status evaluate_arithmetic(std::string_view text,
	                                                   int64_t& value,
	                                                   bool blank_is_zero = false,
	                                                   arith_modes extra_mode = 0) noexcept;
	// The same with the whole result, for `$((...))`, which prints a float or a
	// `[#16]` answer. Inlined into its two callers.
	[[nodiscard, gnu::always_inline]] expansion_status
	evaluate_arithmetic(std::string_view text, arithmetic_result& out,
	                    bool blank_is_zero = false, arith_modes extra_mode = 0,
	                    arithmetic_format* format = nullptr) noexcept;

	// `${x:offset:length}` (#239), its operands evaluated.
	struct substring_bounds {
		int64_t offset = 0;
		int64_t length = 0;
		bool has_length = false;
	};
	[[nodiscard]] expansion_status evaluate_substring(std::string_view offset,
	                                                  std::string_view length,
	                                                  bool has_length, std::string_view name,
	                                                  std::string_view subscripts,
	                                                  substring_bounds& out) noexcept;
	[[nodiscard, gnu::cold, gnu::noinline]] expansion_status bash_substring(
		std::string_view offset, std::string_view length, std::string_view name,
		std::string_view subscripts, substring_bounds& out) noexcept;
	// The characters of `value` the bounds select. False, reported, when a negative
	// length ends before the offset.
	[[nodiscard]] bool slice_characters(std::string_view value, const substring_bounds& b,
	                                    std::string_view& out) noexcept;
	// The same for `${@:offset:length}`: the half-open run of argument indices the
	// bounds select, where index 0 is `$0`.
	[[nodiscard]] bool slice_arguments(const substring_bounds& b, size_t& first,
	                                   size_t& last) noexcept;
	// The same for an Array's elements (#348): [first, last) of `n`, 0-based.
	[[nodiscard]] bool slice_by_index(const array_indices& gapped, uint32_t n,
	                                  const substring_bounds& b, uint32_t& first,
	                                  uint32_t& last) noexcept;
	[[nodiscard]] bool slice_elements(uint32_t n, const substring_bounds& b, uint32_t& first,
	                                  uint32_t& last) noexcept;
	void report_substring_order(int64_t end, int64_t start) noexcept;

	// `${x/pat/rep}` and its forms (#240), on one parameter - `found` and `value`
	// are its lookup - or on each positional one. `nothing` is set for a
	// "${@/a/b}" with no parameters, which is zero fields rather than an empty one.
	[[nodiscard]] expansion_status expand_replacement(std::string_view name, bool found,
	                                                  std::string_view value,
	                                                  std::string_view pattern,
	                                                  std::string_view replacement,
	                                                  replace_kind kind, expand_context ctx,
	                                                  tl::arena_array<std::string_view>& out,
	                                                  bool& nothing) noexcept;
	// The text bash puts for a match (#469): expanded as an unquoted word, also
	// inside double quotes. `active` when it has a `&` standing for the match;
	// such a text is still escaped, and put_replacement writes it.
	struct bash_replacement {
		std::string_view text;
		bool active = false;
	};
	[[nodiscard, gnu::noinline]] bash_replacement expand_bash_replacement(
		std::string_view text) noexcept;
	// ${x/pat/rep} whose pattern records (#b) or (#m): the replacement is
	// expanded once per match, after the match is published, as zsh does - so
	// `${x//(#m)?/<$MATCH>}` sees each match. Built whole and pinned.
	[[nodiscard]] std::string_view substitute_captured(std::string_view value,
	                                                   const search_pattern& pattern,
	                                                   replace_kind kind,
	                                                   std::string_view replacement,
	                                                   expand_context ctx,
	                                                   bool ampersand) noexcept;
	// `${@#pat}` and the other trims on each positional parameter (#244): `#`/`##`
	// trim a prefix, `##`/`%%` the longest match. "${*#pat}" is not one of these:
	// it trims the joined value, as zsh does.
	[[nodiscard]] expansion_status expand_trim_arguments(char name, param_op op,
	                                                     std::string_view pattern,
	                                                     expand_context ctx,
	                                                     tl::arena_array<std::string_view>& out,
	                                                     bool& nothing) noexcept;
	// Lays the positional parameters out one at a time, exactly as `$@` and `$*`
	// are: `each(arg, sink)` puts what the operator makes of `arg` into `sink`.
	// Shared by the replacement and the trims.
	template <class Each>
	void each_argument(std::optional<char> joiner, expand_context ctx, tl::arena_array<std::string_view>& out,
	                   bool& nothing, Each&& each) noexcept;
	// What goes between arguments or elements that become one value: $IFS's
	// first character, or in bash a space for `$@` and `${a[@]}` (`at`), but
	// not for one with an operator inside double quotes.
	// '\0' for nothing.
	[[nodiscard]] std::optional<char> value_joiner(bool at) const noexcept;
	void settle_arguments_operator(std::string_view name, param_op& op, bool& colon,
	                               expand_context ctx) noexcept;
	[[nodiscard]] std::optional<char> arguments_joiner(std::string_view name, param_op op,
	                                    expand_context ctx) const noexcept;
	[[nodiscard]] size_t square_arithmetic(std::string_view text, size_t at, expand_context ctx,
	                                       tl::arena_array<std::string_view>& out,
	                                       expansion_status& status) noexcept;
	[[nodiscard]] size_t argument_value(std::string_view text) const noexcept;

	// How deep expansion may nest.
	//
	// The expander is re-entrant BY DESIGN - a parameter default, an assignment
	// value and arithmetic's inner text all re-enter expand_text - so nesting in
	// the input is nesting on the C++ stack, and refusing malformed input bounds
	// the recursion only by the LENGTH of the input, which is not a bound. Measured
	// on the perfectly well-formed `${x-${x-...hi...}}`: 1500 levels expanded,
	// 2000 overflowed the stack on the debug build. dash is not a counterexample,
	// only a bigger frame budget - it prints `hi` at 16000 and takes SIGSEGV at
	// 18000, so the reference implementation has this bug too and answers it with
	// a crash.
	//
	// 256, for the same reason as the executor's function nesting limit and with
	// the same shape of answer: a diagnostic and a non-zero status, never a silent
	// empty result. Human-written expansion nests less than ten deep.
	static constexpr int kMaxExpansionDepth = 256;
	int _depth = 0;

	// `is_array` is set when the name holds an Array (#283); `out` is then
	// empty, and the caller reads the elements on its out-of-line path.
	[[gnu::always_inline]] bool lookup_parameter(std::string_view name, std::string_view& out,
	                                             bool& is_array) noexcept;
	// What an Array or a subscripted parameter leaves for the scalar path:
	// see expand_array_parameter.
	struct array_step {
		std::string_view value;
		std::string_view name;
		expansion_status status = expansion_status::ok;
		uint32_t resume = 0;  // where lexing goes on after an unbraced subscript, or 0
		param_op op;
		bool handled = false;
		bool no_content = false;
		bool found = false;
	};
	// A nameref to `a[@]`, which is joined but in bash's `"$r"`: a field an element (#471).
	[[gnu::cold, gnu::noinline]] bool expand_listed_reference(array_step& step, std::string_view body,
	                                                          expand_context ctx,
	                                                          tl::arena_array<std::string_view>& out) noexcept;
	// `end` is where the parameter's segment ends in `text`, which an unbraced
	// `$f[...]` or `$#f` reads past.
	[[nodiscard, gnu::noinline]] array_step expand_array_parameter(
		std::string_view name, param_op op, bool colon, std::string_view argument,
		std::string_view subscripts, std::string_view text, size_t end, std::string_view body,
		const substring_bounds& bounds, expand_context ctx,
		tl::arena_array<std::string_view>& out, std::string_view replacement = {}) noexcept;
	// What a hash's subscript selected (#365): the entries' keys and values,
	// parallel to the selection's `elements`, or the one entry's key and
	// value beside its `scalar`. The selection's own values are the hash's
	// values, or its keys for `(i)` and `(I)`. Taken from the expander's
	// blocks and pointed at, so neither `selection` nor the expander - made
	// for every command - grows by its size.
	struct hash_pick {
		array_view keys;
		array_view values;
		std::string_view key;
		std::string_view value;
		bool looked_up = false;  // `h[key]`: `(kv)` is the value alone, as in zsh
	};
	// Elements [first, last) of an Array, laid out as the context asks (#283):
	// `as_fields` is the `[@]` reading, a field each inside double quotes, and
	// otherwise they are joined by IFS's first character wherever one value is
	// being made. Unquoted, a field each with the empty ones dropped, split
	// under shwordsplit and a pattern under globsubst (#329).
	// Returns false for "$f[@]" with no elements, which is no content at all.
	//
	// What a run of subscripts selects (#283): nothing (`found` false), one
	// scalar, or elements [first, last) of an Array. `from_array` says the value
	// came out of an Array, which is one field unquoted without shwordsplit.
	struct selection {
		std::string_view scalar;
		array_view elements;
		uint32_t first = 0;
		uint32_t last = 0;
		bool found = false;
		bool is_array = false;
		bool as_fields = false;
		bool from_array = false;
		bool gapped = false;  // `elements` have indices of their own (#349)
		// `a[0,0]`, unset in zsh and still a range: of no element, or of the one
		// empty element where the Array has none (`one_empty`).
		bool no_range = false;
		bool one_empty = false;
		// What a HASH's subscript selected (#365), for the `(k)` and `(v)`
		// flags; null for anything else.
		hash_pick* picked = nullptr;
	};
	// `subscripts` is one or more `[...]` groups after `name`. Every group is
	// evaluated before the name is read, since a subscript may assign to it.
	// What an unbraced `$name` takes from the text after it: `resume` is where
	// lexing goes on, zero when it takes nothing; `counted` is the name `$#name`
	// counts, empty when what it took is a subscript, `text[end, resume)`.
	struct unbraced_tail {
		std::string_view counted;
		uint32_t resume = 0;
	};
	[[nodiscard, gnu::noinline]] unbraced_tail take_unbraced_tail(std::string_view text, size_t end,
	                                                              std::string_view name,
	                                                              bool double_quoted,
	                                                              bool arithmetic) const noexcept;
	// A word that is one variable and nothing else - `$x`, `${x}`, `"$x"`,
	// `"${x}"` - expanded without the lexer or the accumulators (#326). False
	// when the value needs the general path: an Array, an unset name under
	// `set -u`, or an unquoted value that splits (an IFS byte under shwordsplit)
	// or globs (a pattern byte under globsubst).
	[[nodiscard]] bool expand_bare_variable(std::string_view text, bool one_value,
	                                        tl::arena_array<std::string_view>& out) noexcept;
	// A pattern word that is its own expansion, `*.gz`, or one variable and nothing
	// else. False, with nothing pushed, when it needs the general path.
	[[nodiscard, gnu::noinline]] bool expand_bare_pattern(
		std::string_view text, tl::arena_array<std::string_view>& out) noexcept;
	// A copy of `bytes` this expander owns, NUL-terminated when the caller asked
	// for an argv's fields (see terminate_fields).
	[[nodiscard]] std::string_view own_field(std::string_view bytes) noexcept;
	// One word's expansion after brace expansion has made it: the split, the
	// glob and the field list (#283 factored it out of expand_word).
	[[nodiscard]] expansion_status expand_one(std::string_view text, expand_context ctx,
	                                          bool one_value,
	                                          tl::arena_array<std::string_view>& out) noexcept;
	// Brace expansion of a word as written (#283), then expand_one on each word
	// it makes. `depth` is how many groups have been taken out above this call.
	[[nodiscard]] expansion_status expand_braces(std::string_view text, expand_context ctx,
	                                             tl::arena_array<std::string_view>& out,
	                                             uint32_t depth) noexcept;
	// zsh's order for a word whose braces stand beside an array or a command
	// substitution (#347): the expansions once, then the braces of each field.
	struct brace_mark {
		uint32_t at;
		char c;  // `{`, `,`, `}`, or `.` for the first byte of a `..`
	};
	[[nodiscard]] bool braces_after_values(syntax::token_kind kind, std::string_view segment) const noexcept;
	[[nodiscard, gnu::cold, gnu::noinline]] expansion_status expand_fields_then_braces(
		std::string_view text, const tl::arena_array<brace_mark>& marks, expand_context ctx,
		tl::arena_array<std::string_view>& out) noexcept;
	// One generated word: counted against the cap, then expanded on; `last` when
	// no other group is in the word it came from.
	[[nodiscard]] expansion_status brace_word(std::string_view prefix, std::string_view middle,
	                                          std::string_view suffix, expand_context ctx,
	                                          tl::arena_array<std::string_view>& out,
	                                          uint32_t depth, bool last) noexcept;
	// Words brace expansion has made for the current word; capped (#283).
	size_t _brace_words = 0;
	// The word of `${x:-{a,b}}` in zsh: braces in it make words of their own.
	// True when it had some and has been expanded.
	[[gnu::cold]] bool operand_brace_words(std::string_view word, expand_context ctx,
	                                       tl::arena_array<std::string_view>& texts) noexcept;
	[[gnu::cold]] std::string_view value_with_braces(std::string_view word, expand_context ctx) noexcept;
	[[gnu::cold]] bool expand_operand_braces(std::string_view word, expand_context ctx,
	                                         tl::arena_array<std::string_view>& out,
	                                         expansion_status& status) noexcept;
	// Two high bits of _brace_words, which cost an expander no member of their
	// own: set while it runs, expand_braces then collects the words as text;
	// and its answer to a word without a group.
	static constexpr size_t kOperandBraces = size_t{1} << 63;
	static constexpr size_t kNoBraceGroup = size_t{1} << 62;
	// Where the value of a word like `if=~/x` starts, for expand_one; see
	// tilde_in_arguments.
	uint32_t _value_at = 0;
	bool _list_words = false;
	// A hash's subscript inside double quotes is being expanded: a nested
	// subscript's `\"` is a quote (hash_key).
	bool _quoted_subscript = false;
	// `given`, when not null, is the value subscripted instead of `name`'s:
	// a nested expansion's words (`${${(@)a}[2]}`).
	[[nodiscard]] expansion_status select_subscripts(std::string_view name,
	                                                 std::string_view subscripts,
	                                                 bool inside_double_quotes,
	                                                 selection& out,
	                                                 const parameter_value* given = nullptr) noexcept;
	// select_subscripts' question while some hash exists (#365): true, with
	// `status`, when `name` is a hash and select_hash has answered.
	// preserve_most: the call keeps the caller's registers, so the indexed
	// path around it is allocated as if it were not there.
	[[nodiscard, gnu::noinline, clang::preserve_most]] bool select_if_hash(
		std::string_view name, std::string_view subscripts, bool inside_double_quotes,
		selection& out, expansion_status& status) noexcept;
	// select_subscripts on a hash (#365): the first group is a key, `@` or
	// `*`, or a search; any after it read the result as an Array's would.
	[[nodiscard, gnu::noinline]] expansion_status select_hash(std::string_view name,
	                                                          std::string_view subscripts,
	                                                          bool inside_double_quotes,
	                                                          selection& out) noexcept;
	// The keys of the hash `name`, whose values `v` was just read: as many
	// as its elements, or none.
	[[nodiscard]] array_view keys_of(std::string_view name, const parameter_value& v) const noexcept;
	// `count` views packed into this expander's blocks, as an Array's are.
	[[nodiscard]] array_view pack_views(const std::string_view* views, size_t count) noexcept;
	bool emit_elements(array_view elements, uint32_t first, uint32_t last, bool as_fields,
	                   expand_context ctx, tl::arena_array<std::string_view>& out) noexcept;
	// zsh's per-expansion switches (#351): `${=x}` and `$=x` split as under
	// shwordsplit, `${~x}` and `$~x` are patterns as under globsubst, and the
	// doubled `==` and `~~` turn each off. `spec` is the body from the first
	// switch on - `=~x[1]:-d` - and `braced` says which form it came from. The
	// rest is expanded as `${...}` or `$...` with the two options, and the
	// context's pattern reading, set for that one expansion.
	[[nodiscard, gnu::noinline]] expansion_status expand_switched(
		std::string_view spec, bool braced, expand_context ctx,
		tl::arena_array<std::string_view>& out) noexcept;
	// An unbraced `$=x` or `$~x` at `text[at]`, the first switch, expanded:
	// where lexing goes on, or zero when the bytes are text - without
	// zshexpansion, or with no parameter after the switches.
	[[nodiscard, gnu::noinline, gnu::cold]] size_t expand_unbraced_switch(
		std::string_view text, size_t at, expand_context ctx,
		tl::arena_array<std::string_view>& out, expansion_status& status) noexcept;
	// Where an unbraced `$=x` or `$~x` ends in `text`, its subscript or the
	// name `$=#x` counts included; `at` is the first switch. Zero when what
	// follows the switches is not a parameter, and the bytes stay text.
	[[nodiscard, gnu::noinline, gnu::cold]] std::string_view through_nested_hash(
		std::string_view rest) noexcept;
	[[nodiscard, gnu::noinline, gnu::cold]] bool expand_argv_slice(
		std::string_view subscripts, std::string_view body, bool as_fields, expand_context ctx,
		tl::arena_array<std::string_view>& out, expansion_status& status) noexcept;
	// What a refused body left: content or not, or a word each that took the
	// rest of the text with it.
	enum class refused_step : uint8_t { content, no_content, took_the_rest };
	[[nodiscard, gnu::noinline]] refused_step expand_refused_body(
		std::string_view text, size_t end, std::string_view body, std::string_view pbody,
		expand_context ctx, tl::arena_array<std::string_view>& out,
		expansion_status& status) noexcept;
	[[nodiscard, gnu::noinline, gnu::cold]] bool expand_flagged_rc(
		std::string_view text, size_t end, std::string_view pbody, expand_context ctx,
		tl::arena_array<std::string_view>& out, expansion_status& status) noexcept;
	bool _values_read = false;  // read_values was asked for
	bool _evaluating = false;   // inside `${(e)x}`
	[[nodiscard, gnu::noinline, gnu::cold]] expansion_status expand_magic_equal(
		std::string_view text, expand_context ctx,
		tl::arena_array<std::string_view>& out) noexcept;
	[[nodiscard]] size_t modifiers_end(std::string_view text, size_t at) const noexcept;
	[[nodiscard]] size_t switched_unbraced_end(std::string_view text, size_t at,
	                                           bool double_quoted) const noexcept;
	// `"${=x}"`: zsh splits inside double quotes too, keeping an empty field at
	// either end that a separator leaves - `"${=x}"` on ` a ` is three fields.
	void split_quoted(std::string_view value, expand_context ctx,
	                  tl::arena_array<std::string_view>& out) noexcept;
	// zsh's `${^name}` and rcexpandparam: each element of the parameter's
	// value, in a word of its own with the text around it. `elements` is the
	// parameter's spec (`name`, `name[sub]`, `(flags)name`), `end` where the
	// segment stops in `text`; the rest of `text` is consumed. Out of line.
	[[gnu::cold, gnu::noinline]] void join_after_quotes(std::string_view rest, expand_context ctx,
	                                                    tl::arena_array<std::string_view>& out,
	                                                    expansion_status& status) noexcept;
	[[gnu::noinline, gnu::cold]] void expand_rc(std::string_view text, size_t end,
	                                            std::string_view elements, expand_context ctx,
	                                            tl::arena_array<std::string_view>& out,
	                                            expansion_status& status) noexcept;
	[[nodiscard, gnu::noinline, gnu::cold]] bool expand_rc_option(
		std::string_view text, size_t at, size_t length, std::string_view body,
		std::string_view pbody, expand_context ctx, tl::arena_array<std::string_view>& out,
		expansion_status& status) noexcept;
	// Expands `text` to finished fields in `out` with the caller's field put
	// aside, as expand_to_value does for one value. `patterns` takes their
	// pattern forms, or nothing when every field is its own.
	void expand_isolated(std::string_view text, expand_context ctx,
	                     tl::arena_array<std::string_view>& out,
	                     tl::arena_array<std::string_view>& patterns,
	                     expansion_status& status) noexcept;
	// A `${...}` body the parse refused that is one of the forms not opening
	// with a name: the switches (#351) and the index list (#348). False when
	// it is none of them, and the caller reports a bad substitution.
	[[nodiscard, gnu::noinline]] bool expand_unnamed(std::string_view pbody, expand_context ctx,
	                                                 tl::arena_array<std::string_view>& out,
	                                                 expansion_status& status,
	                                                 bool& no_content) noexcept;
	// bash's `${!a[@]}` and `${!a[*]}` (#348); `spec` is the body after `!`.
	// False when it is not that shape.
	// bash's own (#469): `${!name}` and `${!prefix*}`, `spec` past the `!`; and
	// `${name@Q}` with its other letters. False is a bad substitution.
	[[nodiscard, gnu::noinline, gnu::cold]] bool expand_indirect(
		std::string_view spec, expand_context ctx, tl::arena_array<std::string_view>& out,
		expansion_status& status, bool& no_content) noexcept;
	[[nodiscard, gnu::noinline, gnu::cold]] bool expand_transformed(
		std::string_view pbody, expand_context ctx, tl::arena_array<std::string_view>& out,
		expansion_status& status, bool& no_content) noexcept;
	[[nodiscard]] std::string_view transformed(char letter, std::string_view value) noexcept;
	[[nodiscard, gnu::noinline]] bool expand_indices(std::string_view spec, expand_context ctx,
	                                                 tl::arena_array<std::string_view>& out,
	                                                 bool& no_content) noexcept;
	// One side of a subscript that opens with flags (#368, #394). No member
	// initialisers: select_subscripts keeps them in raw storage, so a
	// subscript without flags constructs none.
	struct subscript_flags {
		std::string_view pattern;    // a search's, expanded
		std::string_view separator;  // `(s:x:)`, `(f)`'s newline; empty is blanks
		int64_t nth;                 // `(n:N:)`, 1 for the first match
		int64_t begin;               // `(b:N:)`, 0 for none
		char how;                    // r R i I k K, or 0: no search
		bool present;                // the parenthesis held flags
		bool exact;                  // `(e)`
		bool word;                   // `(w)` or `(f)`
	};
	enum class subscript_state : uint8_t { unset, scalar, list };
	[[nodiscard]] expansion_status parse_subscript_flags(std::string_view inner,
	                                                     subscript_flags& f,
	                                                     std::string_view& rest) noexcept;
	enum class search_text : uint8_t { pattern, string, key };
	[[nodiscard]] expansion_status subscript_pattern(std::string_view text, search_text kind,
	                                                 bool double_quoted,
	                                                 std::string_view& out) noexcept;
	void subscript_words(std::string_view value, std::string_view separator,
	                     tl::arena_array<std::string_view>& out) noexcept;
	[[nodiscard]] int64_t subscript_search(const subscript_flags& f, bool list,
	                                       array_view elements, uint32_t first, int64_t n,
	                                       std::string_view value, int64_t* length) noexcept;
	[[nodiscard]] expansion_status read_subscript_side(std::string_view text,
	                                                   subscript_flags* f, int64_t& value,
	                                                   size_t& end) noexcept;
	[[nodiscard]] int64_t flagged_position(const subscript_flags& f, int64_t plain, bool end,
	                                       bool list, array_view elements, uint32_t first,
	                                       int64_t n, std::string_view value) noexcept;
	[[nodiscard]] int64_t word_search(const subscript_flags& f,
	                                  const tl::arena_array<std::string_view>& words) noexcept;
	[[nodiscard, gnu::cold, gnu::noinline]] bool starts_no_range(const subscript_flags& f) noexcept;
	[[gnu::noinline]] void apply_flagged_group(const subscript_flags* fa,
	                                           const subscript_flags* fb, bool range, int64_t a,
	                                           int64_t b, array_view& elements,
	                                           subscript_state& now, std::string_view& value,
	                                           uint32_t& first, uint32_t& last,
	                                           const array_indices& gapped) noexcept;
	// kshzerosubscript: subscript 0 is the first element, unless ksharrays
	// already counts from it.
	[[nodiscard]] bool zero_is_first() const noexcept {
		return _options.on(zsh_opt::opt::kshzerosubscript) &&
		       !_options.on(zsh_opt::opt::ksharrays);
	}
	// What `(k)`, `(v)` and `(kv)` ask of a hash (#365): its keys, its
	// values, or both, a key before its value. `natural` is neither flag:
	// the values, or the keys a `(i)` or `(I)` found.
	enum class hash_half : uint8_t { natural, keys, values, both };
	// `${x:#pat}` (#368): its pattern, and the scalar and Array halves.
	[[nodiscard]] std::string_view filter_pattern(std::string_view argument) noexcept;
	[[gnu::noinline]] void expand_filter(std::string_view value, std::string_view argument,
	                                     expand_context ctx,
	                                     tl::arena_array<std::string_view>& out) noexcept;
	[[nodiscard]] bool filter_elements(const selection& sel, std::string_view argument,
	                                   expand_context ctx,
	                                   tl::arena_array<std::string_view>& out) noexcept;
	// zsh's forms that open with something other than a name (#368):
	// `${(flags)...}`, `${+name}`, and `${${name}...}` with a name inside.
	[[nodiscard]] bool expand_flagged(std::string_view pbody, expand_context ctx,
	                                  tl::arena_array<std::string_view>& out,
	                                  expansion_status& status, bool& no_content) noexcept;
	[[nodiscard]] bool expand_is_set(std::string_view spec) noexcept;

	// zsh's parameter expansion flags. Everything below is reached only from
	// expand_flagged and from the two forms that share its evaluation - an
	// operator on a whole Array, and `${:-word}` with no name - so a plain
	// `$x` pays for none of it. See the comment on expand_flagged.
	struct flag_spec;
	using word_list = tl::arena_array<std::string_view>;
	[[nodiscard, gnu::noinline]] bool expand_with_flags(const flag_spec& f, std::string_view rest,
	                                                    expand_context ctx,
	                                                    tl::arena_array<std::string_view>& out,
	                                                    expansion_status& status,
	                                                    bool& no_content) noexcept;
	[[nodiscard]] bool parse_parameter_flags(std::string_view body, flag_spec& f,
	                                         size_t& at) noexcept;
	// zsh's `${a:|b}`, `${a:*b}`, `${a:^b}` and `${a:^^b}` on the words of
	// `a`; `spec` is what follows the colon. False when it failed, reported.
	[[nodiscard, gnu::cold]] bool combine_arrays(std::string_view spec, std::string_view name,
	                                             bool found, word_list& words, bool& is_array,
	                                             expansion_status& status) noexcept;
	// An expansion error, worded and handled as the emulation's shell does:
	// zsh's prefix and its error abort, status 1, under zshdiagnostics, else
	// POSIX's fatal expansion error. Either way fatal_error() is true after.
	[[gnu::cold]] void fail(const char* fmt, ...) noexcept __attribute__((format(printf, 2, 3)));
	[[gnu::cold]] void bad_substitution(std::string_view body) noexcept;
	// `what` would take the shell past its memory limit (#493).
	[[gnu::cold, gnu::noinline]] void too_large(const char* what) noexcept;
	[[gnu::cold, gnu::noinline]] void append_large(std::string_view bytes) noexcept;
	void put_replaced(tl::arena_array<char>& built, std::string_view piece) noexcept;
	template <bool Literal>
	[[gnu::cold, gnu::noinline]] void split_large(std::string_view bytes,
	                                              tl::arena_array<std::string_view>& out) noexcept;
	[[gnu::cold]] void report_unset_message(std::string_view name, std::string_view message) noexcept;
	[[nodiscard]] bool flag_argument(std::string_view body, size_t& at, bool dollar_name, bool escapes,
	                                 std::string_view& arg) noexcept;
	[[nodiscard]] expansion_status expand_to_list(std::string_view text, expand_context ctx,
	                                              word_list& words, bool& is_array) noexcept;
	[[nodiscard]] bool fetch_parameter(std::string_view name, std::string_view subscripts,
	                                   bool double_quoted, word_list& words, bool& is_array,
	                                   bool& found, bool& as_fields,
	                                   expansion_status& status,
	                                   hash_half half = hash_half::natural) noexcept;
	[[nodiscard]] std::string_view pin(std::string_view bytes) noexcept;
	[[nodiscard]] std::string_view join_words(const word_list& words, std::string_view sep) noexcept;
	[[nodiscard]] std::string_view match_operator(std::string_view word, std::string_view pattern,
	                                              bool prefix, bool longest,
	                                              const flag_spec& f) noexcept;
	// The matcher under this expander's options (extendedglob, kshglob), with
	// what a successful match's (#b) and (#m) recorded published. A pattern
	// matches all of `text`; a trim returns the length it takes, or no_match;
	// a span matches text[s, e) and sees the rest for (#s) and (#e).
	//
	// Inline, with the dialect's work out of line and cold: a call site in a
	// hot expansion keeps the plain matcher's cost and frame.
	[[nodiscard]] bool pmatch(std::string_view pattern, std::string_view text) noexcept {
		return pmatch(pattern, text, dialect_of(pattern));
	}
	// The same for a loop over many texts, with the pattern's dialect_of.
	[[nodiscard]] bool pmatch(std::string_view pattern, std::string_view text,
	                          uint8_t dialect) noexcept {
		if (dialect != 0) [[unlikely]]
			return pmatch_dialect(pattern, text, dialect);
		return pattern_match(pattern, text);
	}
	[[nodiscard]] size_t trim_match(std::string_view pattern, std::string_view text, bool prefix,
	                                bool longest) noexcept {
		const uint8_t dialect = dialect_of(pattern);
		if (dialect != 0) [[unlikely]]
			return trim_match_dialect(pattern, text, prefix, longest, dialect);
		return prefix ? match_prefix(pattern, text, longest) : match_suffix(pattern, text, longest);
	}
	// How the options read `pattern`, zsh's `<N-M>` counted only where the
	// pattern has a `<`: without one the plain matcher keeps the match.
	[[nodiscard]] uint8_t dialect_of(std::string_view pattern) const noexcept {
		uint8_t dialect = _options.pattern_dialect();
		if (pattern.size() < 3)  // `<->` is the shortest
			return dialect;
		for (const char c : pattern)
			if (c == '<') [[unlikely]] {
				if (!_options.on(zsh_opt::opt::shglob))
					dialect |= pattern_numeric;
				break;
			}
		return dialect;
	}
	// `${1:=x}`, which zsh assigns and POSIX refuses.
	[[nodiscard]] bool assigns_positional(std::string_view name) const noexcept {
		return _options.on(zsh_opt::opt::zshdiagnostics) && !name.empty() &&
		       name.find_first_not_of("0123456789") == std::string_view::npos;
	}
	// The pattern_syntax classes an unquoted literal, or a value under globsubst,
	// globs on: POSIX's three,
	// zsh's `(` and `<` outside shglob - `(` under bash's extglob too - and
	// extendedglob's `^ ~ #`.
	[[nodiscard]] uint8_t glob_characters() const noexcept {
		return static_cast<uint8_t>(
			1u |
			(_options.on(zsh_opt::opt::shglob) && !_options.on(zsh_opt::opt::kshglob) ? 0u : 2u) |
			(_options.on(zsh_opt::opt::extendedglob) ? 4u : 0u));
	}
	[[gnu::noinline, gnu::cold]] void drop_ignored(
		std::string_view ignore, uint8_t dialect, size_t mark,
		tl::arena_array<std::string_view>& globbed) noexcept;
	// A literal word the lexer marked with flag_open_bracket or flag_extended:
	// 0 to keep it as it is, 1 to expand it (extendedglob globs it), -1 for
	// badpattern's error, reported.
	[[gnu::noinline, gnu::cold]] int literal_word_globs(const syntax::node& n,
	                                                    std::string_view text,
	                                                    uint8_t flags) noexcept;
public:
	// parameter_source::leaves_to_read, with the word given up.
	[[nodiscard, gnu::noinline]] bool left_to_read(std::string_view name,
	                                               expansion_status& status) noexcept;
	// zsh's `bad pattern: X`, an error abort; `check_pattern` asks first.
	[[gnu::noinline, gnu::cold]] void refuse_pattern(std::string_view pattern) noexcept;
	[[nodiscard]] bool refused_pattern() const noexcept { return _refused; }
	[[gnu::noinline, gnu::cold]] void check_pattern(std::string_view pattern,
	                                                uint8_t dialect) noexcept;
	// `[[ -n *.zwc(#qN) ]]`: a condition's operand that ends in `(#q...)` is the
	// pathnames it matches, joined.
	[[nodiscard, gnu::noinline, gnu::cold]] expansion_status expand_condition_glob(
		std::string_view text, tl::arena_array<std::string_view>& out);

private:
	[[gnu::noinline, gnu::cold]] int glob_zsh(std::string_view pattern, std::string_view field,
	                                          tl::arena_array<std::string_view>& globbed,
	                                          bool null_glob, bool report_unmatched,
	                                          uint8_t walk);
	[[gnu::noinline, gnu::cold]] bool pmatch_dialect(std::string_view pattern,
	                                                 std::string_view text,
	                                                 uint8_t dialect) noexcept;
	[[gnu::noinline, gnu::cold]] size_t trim_match_dialect(std::string_view pattern,
	                                                       std::string_view text, bool prefix,
	                                                       bool longest, uint8_t dialect) noexcept;
	[[nodiscard]] bool span_match(std::string_view pattern, std::string_view text, size_t s,
	                              size_t e, bool publish) noexcept;
	// The engine for `pattern` when it can look for every start in one pass, or
	// null; `long_end` is then what the longest match is with it.
	[[nodiscard]] const extended_pattern* searching(std::string_view pattern,
	                                                extended_pattern::taking& long_end) noexcept;
	struct lazy_replacement {
		std::string_view text;
		expand_context ctx;
		bool ampersand = false;  // `text` is bash's, expanded already
	};
	[[nodiscard]] std::string_view replace_flagged(std::string_view word,
	                                               std::string_view pattern,
	                                               replace_kind kind, std::string_view with,
	                                               const flag_spec& f,
	                                               const lazy_replacement* lazy = nullptr) noexcept;
	void emit_flag_words(const word_list& words, bool is_array, bool separate, bool glob,
	                     expand_context ctx, tl::arena_array<std::string_view>& out,
	                     bool& no_content) noexcept;
	void emit_positional_elements(size_t first, size_t last, expand_context ctx,
	                              tl::arena_array<std::string_view>& out) noexcept;
	// Set while expand_to_list collects a nested level's words: every Array
	// is laid out one word per element, as `"${(@)a}"` is, whatever the
	// quoting - the level above decides what to join. And whether what was
	// collected was an Array.
	bool _keep_elements = false;
	bool _list_is_array = false;
	// `${(P)name}`'s target: the name `name`'s value names, or false when the
	// value is not one a parameter expansion can name.
	[[nodiscard]] bool indirect_target(std::string_view name, std::string_view& target) noexcept;
	// Expands `${` prefix target rest `}` as if it had been written so.
	[[nodiscard]] expansion_status expand_rebuilt(std::string_view prefix, std::string_view target,
	                                              std::string_view rest, expand_context ctx,
	                                              tl::arena_array<std::string_view>& out) noexcept;
	std::string_view int_to_scratch(int value) noexcept;
	// A value held still while its operator word is expanded (#271 B-5).
	std::string_view pin_value(std::string_view value, std::string_view word) noexcept;

	// Accumulates the field under construction. Completed fields are copied into
	// exact-size arena blocks, because this buffer relocates as it grows and a
	// string_view into it would dangle.
	tl::arena_array<char>* _current = nullptr;
	bool _field_started = false;
	// Set when a glob metacharacter arrived from unquoted text. Quoted ones are
	// literal, so `echo "*.txt"` must not touch the filesystem.
	bool _field_globbable = false;

	// The PATTERN FORM of the field under construction: the same bytes as
	// _current, except that one which arrived QUOTED is preceded by a backslash.
	//
	// A SECOND form rather than escaping _current itself, because POSIX 2.6 gives
	// pathname expansion and quote removal different text and the field is what
	// quote removal produced. Escaping in place and unescaping at the end cannot
	// be right: `\Q` arriving in a VARIABLE'S VALUE is a live pattern escape that
	// quote removal must LEAVE (`x='\Q'; echo *$x` prints `*\Q`) while the `\Q` a
	// user typed must go (`echo *\Q` prints `*Q`), and one backslash cannot say
	// which it was. So the field stays exactly what it was before #210 and the
	// walk gets its own copy - non-null only in expand_word, and only where
	// pathname expansion could read it.
	//
	// Written only from the first quoted metacharacter of a field onwards: until
	// then the two forms are the same bytes, which _field_escaped records and
	// which is every field in almost every script. escape_in_pattern catches it up.
	tl::arena_array<char>* _pattern = nullptr;
	// One pattern form per completed field, in the order finish_field emitted them,
	// so pattern_fields[k] belongs to the field at out[before_fields + k].
	tl::arena_array<std::string_view>* _pattern_fields = nullptr;
	// Where this word's fields begin in `out`: _pattern_fields[k] is the
	// pattern of out[_pattern_first_field + k], once it holds any.
	size_t _pattern_first_field = 0;
	// The text of the last subscript search's pattern.
	const char* _search_text = nullptr;
	// Whether _pattern holds this field. False means "the field IS its pattern".
	bool _field_escaped = false;
	// What the values of the pattern being built brought: the two bits above.
	uint8_t _value_notes = 0;
	// A `~` or `=` that note_late_prefix found, the last one first.
	struct late_prefix {
		LESH_TL_CLASS_HEAP
		const tl::arena_array<char>* into;
		size_t at;  // in the assignment's value, or the field it is first in
		late_prefix* before;
		char word;  // which it is, for a word's; NUL for an assignment's
	};
	late_prefix* _late = nullptr;
	// How many fields a `${^a}` in the first field of the text just expanded made:
	// each belongs to every element of a `${^b}` before it. kNoRc without one.
	static constexpr size_t kNoRc = ~size_t{0};
	size_t _rc_heads = kNoRc;
	// How many of the last fields a `"...${^a[@]}..."` made, for the text after the
	// quotes; its segment takes it back to kNoRc.
	size_t _rc_quoted = kNoRc;
	// Set while what follows a `${^b}` is expanded.
	bool _rc_inside = false;
	// Set while a `${^^a}` expands its parameter, which rcexpandparam leaves alone.
	bool _rc_off = false;
	// The next flagged expansion is `${(flags)^x}`'s: empty words stay.
	bool _rc_elements = false;

	// Whether the text just expanded held a `"$@"` with no positional parameters,
	// and whether it held anything else. POSIX: `"$@"` with nothing to expand
	// yields ZERO fields even inside double quotes, so the quotes do not start one
	// either - `set --; bracket "$@"` prints nothing while `bracket "$null$@"`
	// prints one empty field, because the empty VARIABLE is content and the `$@` is
	// not. Two flags rather than one, because `""` must still start a field.
	bool _saw_empty_at = false;
	// Whether `(i)` and `(I)` on an Array give the element, as under `(v)`.
	bool _index_is_value = false;
	// kContent, with kContentLast's second bit while no empty `"$@"` came after it.
	uint8_t _saw_other_content = 0;
	static constexpr uint8_t kContent = 1;
	static constexpr uint8_t kContentLast = 3;
	static constexpr uint8_t kElement = 4;  // an element of `"${a[@]}"`, a field in bash if empty too
	void saw_empty_at() noexcept {
		_saw_empty_at = true;
		_saw_other_content &= kContent | kElement;
	}
	// Whether quotes that hold an empty `"$@"` and expansions that gave no text are
	// no field: in bash always, in zsh when the `"$@"` comes last - after a command
	// substitution they are one - and in sh never, as in dash. `body` is the quotes'.
	[[nodiscard, gnu::cold, gnu::noinline]] bool at_drops_empty_text(std::string_view body) const noexcept;
	// A pattern here was given the group, which a message leaves out.
	bool _grouped = false;
	bool _refused = false;  // refuse_pattern spoke

	// --- zsh's modifiers (#372) ---------------------------------------------
	// expander_modifiers.cpp. All of it is out of line: a plain `$x`, `${x}`,
	// `${x#y}` or `${x:-y}` reaches none of it.

	// One modifier of a chain - `h2`, `gs/l/r/`, `F:2:h`, `wq` - as read.
	struct modifier_step {
		std::string_view left;       // `s`: the operands as written
		std::string_view right;
		std::string_view separator;  // `W:sep:`
		std::string_view repeat;     // `F:expr:`
		int64_t count = 0;           // `h2`, `t2`
		char letter = 0;
		bool global = false;         // `g`
		bool words = false;          // `w`, `W`
		bool fixed_point = false;    // `f`
		bool has_separator = false;
		bool has_repeat = false;
	};
	// Reads the modifier at `text[at]` (past its colon). One past it, or 0 when
	// it is not a modifier; `braced` reads `h2`'s digits, and `bad` is then the
	// letter zsh names as unrecognized (0 for none).
	[[nodiscard]] size_t read_modifier(std::string_view text, size_t at, bool braced,
	                                   modifier_step& step, char& bad) const noexcept;
	// Applies `chain` - the text after a `${x:` - to every value, in place.
	[[nodiscard]] expansion_status apply_modifiers(std::string_view chain,
	                                               tl::arena_array<std::string_view>& values) noexcept;
	[[nodiscard]] expansion_status modify_values(const modifier_step& step,
	                                             tl::arena_array<std::string_view>& values) noexcept;
	[[nodiscard, gnu::noinline]] expansion_status modify_repeatedly(
		const modifier_step& step, int64_t rounds, std::string_view left, std::string_view right,
		tl::arena_array<std::string_view>& values) noexcept;
	[[nodiscard]] std::string_view modify_one(const modifier_step& step, std::string_view value,
	                                          std::string_view left, std::string_view right) noexcept;
	[[nodiscard]] std::string_view modify_word(const modifier_step& step, std::string_view value,
	                                           std::string_view left, std::string_view right) noexcept;
	// An operand of `:s`, expanded: `left` a literal string, `right` a template
	// whose `\c` is a literal `c` and whose bare `&` is the match.
	// `:s` under zsh's histsubstpattern: `${value/left/right}`.
	[[nodiscard]] std::string_view replace_pattern(std::string_view value, std::string_view left,
	                                               std::string_view right, bool global) noexcept;
	[[nodiscard]] std::string_view substitution_operand(std::string_view raw, char delimiter,
	                                                    bool right) noexcept;
	// The `modify` operator - or a slice followed by modifiers - as expand_text
	// meets it on a scalar or `$@`/`$*`: refused under the presets that read
	// `${x:h}` otherwise, `set -u` on an unset name, and otherwise evaluated
	// by expand_with_flags, the one evaluation of a word list there is, which
	// applies the chain to each word. `body` is the segment, `${...}`.
	[[gnu::noinline]] expansion_status expand_modifier_operator(
		std::string_view name, bool found, std::string_view body, expand_context ctx,
		tl::arena_array<std::string_view>& out, bool& nothing) noexcept;
	// bash's case modification (#429): `${x^pat}` and `${x,pat}` the first
	// character upper- or lower-cased when it matches, `${x~pat}` its case
	// toggled, and doubled every character that matches. `spelling` is the
	// operator, `argument` the pattern as written: none matches everything.
	// Refused, as zsh and dash refuse it, outside the bash preset. On a scalar
	// or `$@`/`$*`; case_elements on an Array's elements, each on its own
	// before any join, which is bash's order.
	[[gnu::noinline]] expansion_status expand_case_operator(
		std::string_view name, bool found, std::string_view value, std::string_view spelling,
		std::string_view argument, std::string_view body, expand_context ctx,
		tl::arena_array<std::string_view>& out, bool& nothing) noexcept;
	[[gnu::noinline]] expansion_status case_elements(const selection& sel, std::string_view spelling,
	                                                 std::string_view argument, std::string_view body,
	                                                 expand_context ctx,
	                                                 tl::arena_array<std::string_view>& out,
	                                                 bool& nothing) noexcept;
	// One value with its case changed; `pattern` expanded, empty for every
	// character. Pinned.
	[[nodiscard]] std::string_view case_changed(std::string_view value, std::string_view spelling,
	                                            std::string_view pattern) noexcept;
	// zsh's unbraced `$x:h`, `$a[1]:t:u`, `$x:s/l/r/` (not under ksharrays):
	// `end` is where the name's segment ends. Where lexing goes on, or 0 when no
	// modifier follows and the bytes stay text.
	// zsh's subscripts on a positional parameter: `$@[2]`, `${1[1,3]}`,
	// `${#1[2]}`. `body` is what braces hold, or would. False when it is none
	// of these, or the shell's arrays are ksh's.
	[[gnu::cold, gnu::noinline]] bool expand_special_subscript(
		std::string_view body, expand_context ctx, tl::arena_array<std::string_view>& out,
		expansion_status& status) noexcept;
	// The same for an unbraced one, whose subscript or `:h` is at `text[end]`:
	// where the word goes on, or 0.
	[[gnu::cold, gnu::noinline]] size_t expand_unbraced_special(
		std::string_view text, size_t end, std::string_view name, expand_context ctx,
		tl::arena_array<std::string_view>& out, expansion_status& status) noexcept;
	// The positional parameters under their other name: `head`, `rest` and
	// `tail` put together and expanded.
	[[gnu::cold, gnu::noinline]] expansion_status expand_arguments_as(
		std::string_view head, std::string_view rest, expand_context ctx,
		tl::arena_array<std::string_view>& out, std::string_view tail = {}) noexcept;
	// The same body with the parameter in a form that takes a subscript, for
	// one that comes after flags; `body` itself when it has none.
	[[gnu::cold, gnu::noinline]] std::string_view subscripted_special(std::string_view body,
	                                                                  bool& fields) noexcept;
	[[gnu::noinline]] size_t expand_unbraced_modified(std::string_view text, size_t end,
	                                                  std::string_view name, expand_context ctx,
	                                                  tl::arena_array<std::string_view>& out,
	                                                  expansion_status& status) noexcept;
	// zsh's own bodies of `${...}` - `${(t)x}`, `${^a}`, `${:-w}` - which the ksh
	// preset has too.
	[[nodiscard]] bool zsh_bodies() const noexcept {
		return zsh_expansion() || _options.on(zsh_opt::opt::zshdiagnostics);
	}
	// zsh's expansion rather than the sh, ksh and bash presets': `${x:letter}` is a
	// modifier, where bash reads arithmetic and dash a bad substitution.
	[[nodiscard]] bool zsh_expansion() const noexcept {
		return _options.on(zsh_opt::opt::zshexpansion);
	}
	// `:s`'s last operands, for `:&` and an empty left side; null until the
	// first `:s`. Every expander is built for every command, so this state is
	// one pointer, taken from the blocks when it is needed, rather than four
	// members each construction has to clear (#372 measured ~20 instructions
	// a command for the four).
	struct substitution_memory {
		std::string_view left;
		std::string_view right;
	};
	substitution_memory* _subst = nullptr;
};

// `text`'s words as `(z)` splits it, for $historywords.
void each_line_word(std::string_view text, tl::function_ref<void(std::string_view)> fn);

} // namespace lesh::runtime
