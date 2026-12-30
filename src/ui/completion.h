#pragma once

// THE v1 COMPLETER (#139, #137, spec §6.9): three sources, synchronously, inside
// the loop's own dispatch.
//
// WHAT TAB DOES, in one paragraph. The line's one parse (`line_context`, #455)
// says what the cursor stands on: the word, its command, and what the grammar
// makes of it, half typed as the line is. The word is
// then classified into one of three sources: a word in command position
// completes to command names, a token whose tail is `$name` completes to
// variable names, and everything else completes to paths. The two name lists
// come from `shell_knowledge::enumerate`, called RIGHT HERE, inside the action -
// one copy per Tab per domain. The directory walk runs here too.
//
// READING THE SHELL'S TABLES FROM AN ACTION IS ADR-0009's OWN RULE (#151), not
// an exception to it: the loop reads shell state while nothing executes, and
// nothing can execute while the loop is inside an action, because `execute` and
// `port_call` are the only writers and the loop is what calls each of them (and
// blocked for the whole of each while they were messages, before #201). #139
// shipped this as a round trip through a fourth slot on `shell_actor` and a
// `name_source` interface in front of it; #151 deleted both, because the copy is
// the same copy either way and the protocol was the part that could be got
// wrong.
//
// SYNCHRONOUS, AND THAT IS THE OWNER-APPROVED DEVIATION FROM F-31. F-31 wants
// candidates streamed so a cold directory cannot block. §6.9 defers that to the
// index stage and says so in the spec rather than quietly: "a Tab on a huge cold
// directory briefly blocks, as fish's did for years". Nothing in the #94 contract
// changes when the work moves onto a fiber of its own, because #94's `Completer`
// is the shape below and not what drives it - and the completer is deliberately
// not a fiber in v1 (ADR-0011: an accept-or-insert decision cannot await).
//
// NOTHING FROM THE EXPANDER, AND A TEST IS WHAT ENFORCES IT NOW. `completion.cpp`
// includes `syntax/` and `substrate/` and no `runtime/` header. While this was
// `src/leshper/complete.cpp` the link graph said so for us - `lesh_leshper` does
// not link `lesh_runtime` (spec §4.4), so an include that reached for the
// expander would have failed to LINK rather than failing review. #168 Phase B
// moved the file into `lesh_ui`, which links both halves, and took that guarantee
// away with it. The RULE is unchanged - #11's `$VAR` in a completion prefix is
// never expanded in v1 - and `UiCompleteIncludeDiscipline` in the unit tests is
// what keeps it: it reads this file's include lines and fails on a `runtime/`
// among them. The one environment read is `$HOME` for a leading `~`, which §6.9
// asks for by name; see `expand_tilde_for_listing` in the .cpp for why that is
// not the same door.
//
// F-30 IS NOT HERE, AND THAT IS #138's DECISION HONOURED. `lesh_pager_commit`
// decides between inserting an unambiguous extension and opening the list, so
// that the completer, the history search and a plugin cannot disagree about what
// "unambiguous" means. This file finds candidates and stops; the `complete_word`
// action feeds them to the pager and commits.
//
// v2, RECORDED IN §6.9 AND DELIBERATELY ABSENT: per-command and option
// completion, user completers through A-13, and `$VAR`-in-prefix expansion by a
// safe path. The cached command list §6.9 also recorded arrived with #249 as
// `directory_cache` (`ui/directory_cache.h`): the `$PATH` directories and the
// directories Tab lists, kept until a file watch says their entries changed.

#include "ui/completion_provider.h"
#include "ui/line_context.h"
#include "ui/shell_knowledge.h"
#include "leshtl/heap.h"
#include "leshper/event.h"
#include "leshper/state.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace lesh::ui {

class completer_sink;
class completion_usage;
class directory_cache;
class function_completions;

// ---------------------------------------------------------------------------
// What a candidate is (#94's `Completer` contract, spoken in the pager's words)
// ---------------------------------------------------------------------------

// ONE VOCABULARY AND NOT TWO. #94 named a candidate as (text, description,
// trailing slash-vs-space, needs-quoting) and #138's pager answers three of
// those four with the pager's `leshper::pager_kind`: the `ls -F` marker IS the
// v1 description, and the marker decides the trailer. So a candidate here is a
// `leshper::pager_candidate` and nothing more, and `lesh_pager_add` takes it apart in the two arguments it
// already has. A second candidate type beside the pager's would be two
// spellings of one thing - exactly what pager.h refuses inside itself.
//
// NEEDS-QUOTING IS THE FOURTH, and it is spent rather than carried: `text` is
// the QUOTED form, escaped where the shell would not read the name back
// literally. It has to be, because the pager's rule is that what is shown is
// what is inserted, and the completer is the only side that knows shell
// quoting. The escaping covers the REPLACED COMPONENT only - the range below -
// so the `~`, the directory prefix and the `$` are never re-quoted (spec 6.9).
using candidate = leshper::pager_candidate;

// One Tab's whole answer.
//
// NO VERDICT AND NO INSERTION TEXT. F-30 lives in `lesh_pager_commit`, editor
// side, so that the completer, the history search and a plugin all get the same
// answer to "is this unambiguous" (abi.h's pager block gives the argument). What
// this type carries is what was FOUND, and nothing about what to do with it.
struct completion_result {
	// The half-open byte range of the buffer the candidates REPLACE - what
	// `lesh_pager_open` is given.
	//
	// It is the COMPONENT under the cursor and not the whole token: for `~/Doc`
	// it starts at the `D`, so the `~` stays in the buffer exactly as 6.9
	// requires, and for `$HOM` it starts at the `H`. `replace_to` is the cursor -
	// v1 completes what is behind the cursor and leaves what is in front of it
	// alone.
	std::size_t replace_from = 0;
	std::size_t replace_to = 0;

	// Sorted by text, de-duplicated by text.
	tl::vector<candidate> candidates;

	// THE MATCH SPANS (#381, ADR-0023 B14), each candidate's `first_span` /
	// `span_count` a run of this vector. Recorded only for the completion
	// popup, which draws the matched letters; every other menu leaves it empty
	// and `has_spans` false, and pays nothing.
	tl::vector<leshper::panel_span> spans;
	bool has_spans = false;

	// THE DESCRIPTIONS (#308), each candidate's packed `description` a run of
	// this arena. Empty when no provider
	// described anything - every Tab the registry does not answer.
	tl::small_string descriptions;

	// Which tier answered (#308); `none` for the trio.
	provider_source source = provider_source::none;

	// THE LINKS' DIRECTORY (OSC 8, #410): the absolute directory every path
	// candidate (a file, directory, symlink or executable kind with no origin)
	// is a name in, for the popup's links. Empty - no links - when the answer
	// is not the popup's, when the names came from more than one directory
	// (CDPATH, a provider's own paths) or when it cannot be known.
	tl::small_string link_directory;

	// The titles of the providers' own groups (#407), `pager_state::group_titles`.
	tl::small_string group_titles;

	// A source is still being asked, and there are no candidates until it has
	// answered (#475). Only for a query that `may_wait`.
	bool waiting = false;
	bool runs_function = false;  // and it is a shell function (#487)

	void clear() noexcept {
		replace_from = 0;
		replace_to = 0;
		candidates.clear();
		spans.clear();
		has_spans = false;
		descriptions.clear();
		source = provider_source::none;
		link_directory.clear();
		group_titles.clear();
		waiting = runs_function = false;
	}
};

// What the completer is asked. A view over the buffer, which the caller owns.
struct completion_query {
	std::string_view buffer;
	std::size_t cursor = 0;
	// The settings (#371), borrowed from the registry for this one call; null
	// is the defaults.
	const leshper::completion_settings* settings = nullptr;
	// The answer is for the completion popup (#381), which draws the matched
	// letters: the settings' `menu`, or an action that asked for the popup.
	bool popup = false;
	// A pause in the typing asked, and no key (#453). Nothing is answered inside
	// quotes, in a here-document's lines, or for a directory on a network
	// filesystem; a slow Lua function is not called.
	bool automatic = false;
	// A key in the open popup asked, after `refilter` said `at_once` (#457): the
	// providers are not asked again, what they said for this word stands.
	bool held = false;
	// The popup will filter the answer: keep what it was gathered for.
	bool follows = false;
	// The list of the answer before is still on the screen (#461).
	bool open = false;
	// What a source that is not done yet may do (#475).
	source_patience waits = source_patience::none;
	// It came after the list was made (#407): `waits` is `waited`, and the list on
	// the screen takes what the sources say now.
	bool late = false;
};

// THE HELD ANSWER, FOR THE WORD AS IT IS NOW (#457): what `completer::refilter`
// says about the last answer it gave a pause.
struct completion_refilter {
	enum class verdict : std::uint8_t {
		later,    // the sources must be asked, and that may cost: after the pause
		at_once,  // a query with `held` set answers from memory
		rows,     // `rows` is the whole answer; none is "nothing matches"
	};
	// The held candidates that match, in their order, each with its spans.
	tl::vector<leshper::refiltered_row> rows;
	tl::vector<leshper::panel_span> spans;
};

// ---------------------------------------------------------------------------
// Matching (#371)
// ---------------------------------------------------------------------------

// Which test a name is put to. A Tab asks `prefix` first and, with `fuzzy` on,
// the other two only while every earlier one found nothing.
enum class match_stage : std::uint8_t {
	prefix,       // the name starts with what was typed
	substring,    // it contains it
	subsequence,  // it contains its bytes in order (`gco` finds `git-checkout`)
};

// One name test, by value: a view of the typed text and two flags.
struct name_matcher {
	std::string_view typed;
	bool fold_case = false;  // ASCII letters compare without case
	match_stage stage = match_stage::prefix;

	[[nodiscard]] bool operator()(std::string_view name) const noexcept;

	// THE SECOND ENTRY POINT (#381, ADR-0023 B14): the same test, and where it
	// matched, appended to `out` as half-open byte spans of `name` - `[0, n)`
	// for a prefix, `[at, at + n)` for a substring, and for the subsequence
	// stage one span per matched byte, found by the same greedy leftmost walk,
	// with touching spans merged. False, and nothing appended, when `name`
	// does not match. The order the candidates are offered in is not touched.
	bool positions(std::string_view name, tl::vector<leshper::panel_span>& out) const;
};

// Whether `typed` matches without case under `mode`: always, never, or (smart)
// while it holds no uppercase ASCII letter.
[[nodiscard]] bool folds_case(leshper::complete_case mode, std::string_view typed) noexcept;

// ---------------------------------------------------------------------------
// The two doors the completer reaches through (A-5, both)
// ---------------------------------------------------------------------------

// THE FIRST DOOR IS `shell_knowledge` (shell_knowledge.h), unchanged and not
// wrapped. #139 put a second interface in front of it - `name_source`, one
// method, every implementation a cross-thread round trip - because the completer
// was the loop's and the tables were the shell thread's. #151 removed the round
// trip, and with it the only difference between the two shapes; a second
// interface whose implementation is now `return _knowledge->enumerate(...)` is
// one spelling too many for one idea. A null `shell_knowledge*` says what
// `name_source::names` returning false used to say: no shell attached.

// The filesystem, injectable - which is what makes every path rule below
// testable without a temporary directory per case.
class directory_reader {
public:
	directory_reader() = default;
	virtual ~directory_reader() = default;
	LESH_TL_CLASS_HEAP

	directory_reader(const directory_reader&) = delete;
	directory_reader& operator=(const directory_reader&) = delete;

	struct entry {
		tl::small_string name;
		bool directory = false;
		bool executable = false;
		bool symlink = false;
	};

	// Appends the entries of `path` (never `.` or `..`) to `into`. False when the
	// directory cannot be read, which a completer answers with no candidates
	// rather than with a diagnostic: half a path that does not exist yet is what
	// someone typing looks like.
	virtual bool read(std::string_view path, tl::vector<entry>& into) const = 0;
};

// The real one: `opendir`/`readdir`, `stat` only where `d_type` cannot answer.
[[nodiscard]] const directory_reader& posix_directory_reader() noexcept;

// ---------------------------------------------------------------------------
// #94's `Completer` override point
// ---------------------------------------------------------------------------

// DECLARED SINCE #134 in what is now `ui/session.h`, as a forward declaration
// with the note "completion and its pager are not this ticket's"; this is that
// type arriving.
// The bundle field keeps its meaning: null means the session builds the default
// one below, and a caller that supplies its own replaces the whole source trio -
// which is the override point #94 asked for, one indirect call at Tab frequency.
class completer {
public:
	completer() = default;
	virtual ~completer() = default;
	LESH_TL_CLASS_HEAP

	completer(const completer&) = delete;
	completer& operator=(const completer&) = delete;

	// `into` is CLEARED first; a caller may reuse one across Tabs and keep its
	// capacity.
	virtual void complete(const completion_query& query, completion_result& into) const = 0;

	// A blank was typed in front of `cursor` (#475): the start of a word whose
	// candidates may take a program to find, which can begin now. No waiting here.
	virtual void word_begins(std::string_view line, std::size_t cursor) const {
		(void)line;
		(void)cursor;
	}

	// THE KEY PATH OF THE OPEN POPUP (#457). `held` is what the last `complete`
	// filled, for a query with `automatic` set; `query` is the word with a
	// letter more or less. No allocation, no directory read and no Lua.
	virtual completion_refilter::verdict refilter(const completion_query& query,
	                                              const completion_result& held,
	                                              completion_refilter& into) const {
		(void)query;
		(void)held;
		(void)into;
		return completion_refilter::verdict::later;
	}
};

// Which of the trio a token belongs to.
enum class completion_source : std::uint8_t {
	none = 0,      // nothing here can be completed
	command = 1,   // a word in command position
	variable = 2,  // the tail after a `$` or `${`
	path = 3,      // everything else
};

// What stands under the cursor, for the completer.
struct token_under_cursor {
	completion_source source = completion_source::none;
	// The component being completed: [from, cursor). For a path this excludes
	// the directory prefix; for a variable it excludes the `$`.
	std::size_t from = 0;
	// The directory part of a path token, AS TYPED - `~/`, `../`, `/usr/`, or
	// empty. Empty for the other two sources.
	std::string_view directory;
	// A path that is a REDIRECTION's target (#308): files, whatever the
	// command, so the provider registry is not asked.
	bool redirect_target = false;
	// The cursor is inside quotes the word opened, or in a here-document's body
	// (#453): text, which nobody wants completed unasked.
	bool in_text = false;
};

// The v1 trio.
//
// Both doors are BORROWED and must outlive it. A null `knowledge` is legal and
// means "no shell attached" - path completion still works, which is what a
// leshper embedded in something that is not this shell would want.
//
// INSIDE THE LOOP'S DISPATCH, and the pointer is only safe there because the loop
// is not turning while the shell writes; see the file header and ADR-0009.
class shell_completer final : public completer {
public:
	explicit shell_completer(const shell_knowledge* knowledge,
	                         const directory_reader& directories
	                         = posix_directory_reader()) noexcept
		: _knowledge(knowledge), _directories(&directories) {}

	// THE CACHED ONE (#249): every directory walk - the `$PATH` sweep and the
	// path listing - goes through `cache` instead of a `directory_reader`, which
	// is the real filesystem by definition (a watch needs one). BORROWED, and
	// mutated from a const `complete`: the cache is the session's, on the loop's
	// one thread, and what it changes is what it remembers, never an answer.
	shell_completer(const shell_knowledge* knowledge, directory_cache& cache) noexcept
		: _knowledge(knowledge), _directories(&posix_directory_reader()), _cache(&cache) {}

	void complete(const completion_query& query, completion_result& into) const override;
	void word_begins(std::string_view line, std::size_t cursor) const override;
	completion_refilter::verdict refilter(const completion_query& query,
	                                      const completion_result& held,
	                                      completion_refilter& into) const override;

	// THE PROVIDER REGISTRY (#308), borrowed; null - every completer a test or
	// the bench builds without one - is the v1 trio exactly, at exactly its
	// cost. With one, an argument's command is looked up once per Tab.
	void set_providers(provider_registry* providers) noexcept { _providers = providers; }

	// THE LINE'S ONE PARSE (#455), borrowed. Null, and the completer keeps one of
	// its own from the first question on.
	void set_lines(line_context* lines) noexcept { _lines = lines; }

	// WHAT MAY NOT ANSWER (#474), borrowed; null, and every file is asked.
	void set_slow(slow_paths* slow) noexcept { _slow = slow; }

	// THE SHELL'S COMPLETION FUNCTIONS (#487), borrowed; null, and none is asked.
	void set_functions(function_completions* functions) noexcept { _functions = functions; }

	// WHAT IS USED MOST (#461), borrowed; null, and nothing is moved.
	void set_usage(completion_usage* usage) noexcept { _usage = usage; }

private:
	friend class completer_sink;
	// What one pass over the sources asks: the name test, and whether the
	// candidates carry their group.
	struct gather_pass {
		name_matcher match;
		bool groups = false;
		bool automatic = false;  // `completion_query::automatic`
		bool braceccl = false;   // see needs_quoting
	};

	// One domain, one call into the shell's tables, filtered by `pass`.
	// `scratch` is the caller's, reused across the domains of one Tab.
	void gather_names(name_domain which, leshper::pager_kind kind, const gather_pass& pass,
	                  tl::vector<candidate>& out, tl::vector<tl::small_string>& scratch) const;
	// The three tables plus the `$PATH` walk.
	// `programs` leaves the tables out.
	void gather_commands(const gather_pass& pass, tl::vector<candidate>& out,
	                     tl::vector<tl::small_string>& scratch, bool programs = false) const;
	// The abbreviations (#383) that are commands.
	void gather_abbreviations(const gather_pass& pass, completion_result& into) const;
	// `dirs_only` keeps the directories (#308's `cd`); a non-empty `base` is
	// where a relative `directory` is read from instead of the working
	// directory (CDPATH).
	void gather_paths(std::string_view directory, const gather_pass& pass,
	                  tl::vector<candidate>& out, bool dirs_only = false,
	                  std::string_view base = {}) const;
	// The directory `gather_paths` reads for these two, unquoted and with `~`
	// expanded. False when there is none to read.
	[[nodiscard]] bool directory_to_read(std::string_view directory, std::string_view base,
	                                     tl::small_string& into) const;
	// `directory`, as the word spells it, made absolute for the popup's links
	// (#410); `into` left empty when it cannot be (`~user/`, no `$PWD`).
	void link_directory_of(std::string_view directory, tl::small_string& into) const;

	void gather_cached_commands(const gather_pass& pass, tl::vector<candidate>& out) const;
	void gather_cached_paths(std::string_view where, const gather_pass& pass,
	                         tl::vector<candidate>& out, bool dirs_only) const;

	const shell_knowledge* _knowledge;
	const directory_reader* _directories;
	directory_cache* _cache = nullptr;
	provider_registry* _providers = nullptr;
	line_context* _lines = nullptr;
	completion_usage* _usage = nullptr;
	slow_paths* _slow = nullptr;
	function_completions* _functions = nullptr;
	// The last question waited for a disk: what it finds there may wait again.
	mutable bool _waited_for_disk = false;
	mutable tl::unique<line_context> _own_lines;
	[[nodiscard]] line_context& lines() const;

	// THE PROVIDERS' SCRATCH (#308), kept across Tabs at its high-water mark:
	// the words of the command (an arena and its bounds), and what a provider
	// put into the sink before the matcher ran (an arena and its rows). Mutable
	// for `const complete`'s reason above - one thread, and what changes is
	// capacity, never an answer.
	struct staged_candidate {
		std::uint32_t label_at = 0;
		std::uint32_t label_length = 0;
		std::uint32_t description_at = 0;
		std::uint16_t description_length = 0;
		leshper::pager_kind kind = leshper::pager_kind::word;
		std::uint8_t origin = 0;
		bool replacement = false;
		std::uint8_t group = 0;   // `section`'s
		std::uint32_t order = 0;  // its place, for a provider that has one (#407)
	};
	// The words of the command `at` belongs to with its aliases in place, `word`
	// last, into `_words`. `command`: `word` names one, after an alias that ends
	// in `;` or `|`.
	enum class meant : std::uint8_t { nothing, argument, command };
	[[nodiscard]] meant words_meant(line_context& lines, const line_context::place& at,
	                                std::string_view word) const;
	mutable word_list _typed_words;
	mutable word_list _meant_words;  // with the aliases in place (#456)
	mutable tl::vector<std::string_view> _words;
	mutable tl::small_string _staged_text;
	mutable tl::small_string _sections;  // their titles, a line each
	mutable tl::vector<staged_candidate> _staged;
	mutable bool _left_to_key = false;  // a provider's answer to a pause (#453)
	mutable tl::small_string _cdpath;
	mutable tl::vector<std::uint32_t> _cdpath_bounds;

	// WHAT THE LAST PAUSE WAS ANSWERED FOR (#457), beside the providers' rows
	// above, which stay as they were staged: enough to say which of the answer's
	// rows a longer word keeps, and to answer a shorter one with the providers
	// left alone. Dead (`live` false) after any other query.
	struct held_answer {
		bool live = false;
		tl::small_string before;  // the line up to the word
		tl::small_string word;    // the word as typed, its directory included
		tl::small_string typed;   // what the names were matched against
		std::size_t replace_from = 0;
		match_stage stage = match_stage::prefix;
		completion_source source{};
		bool redirect_target = false;
		// The settings the answer was made under.
		leshper::complete_case match_case{};
		bool fuzzy = false;
		bool groups = false;
		bool dirs_first = false;
		// The providers' part.
		bool answered = false;
		bool depends_on_word = false;
		std::string_view changes_at;  // `answer_changes_at`'s literal
		bool want_files = false;
		bool want_directories = false;
		bool want_commands = false;
		bool only_programs = false;
		bool files_if_nothing = false;
		// A shell function made the rows for the word it was asked on, and has none
		// for a shorter one.
		bool from_function = false;
		std::string_view first;  // `put_first`'s literal
		bool subcommands = false;
		tl::small_string suits;  // `suitable`'s, when `want_files`
		std::size_t narrowed_by = 0;
		provider_source tier = provider_source::none;
	};
	// Fills `_held` from the answer just given to a pause.
	void hold(const completion_query& query, const token_under_cursor& word,
	          const name_matcher& match, bool answered, const completer_sink* sink,
	          std::size_t replace_from) const;
	void rank_by_use(const token_under_cursor& found, const completer_sink* sink, bool groups,
	                 tl::vector<candidate>& candidates) const;
	// Whether the held answer still speaks for `query`'s word, by everything but
	// the letters: the rest of the line, the settings, and the providers. `found`
	// is what stands under the cursor then.
	[[nodiscard]] bool speaks_for(const completion_query& query, token_under_cursor& found) const;
	// Whether every directory a `held` query lists is in the cache.
	[[nodiscard]] bool listings_held(const token_under_cursor& found) const;
	mutable held_answer _held;
	mutable tl::small_string _typed;     // `refilter`'s scratch, at its capacity
	mutable tl::small_string _unquoted;
};

// ---------------------------------------------------------------------------
// The pieces, exposed so the rules can be tested one at a time
// ---------------------------------------------------------------------------

// What the completer makes of the place the cursor stands at (#139, §6.9):
// which source, which part of the word is replaced, which directory it names.
// `at` is `line_context`'s, for this buffer and this cursor.
[[nodiscard]] token_under_cursor classify_token(std::string_view buffer, std::size_t cursor,
                                                const syntax::cursor_facts& at);

// The context a provider is told (#308), from the words alone.
[[nodiscard]] completion_context context_for(std::span<const std::string_view> words,
                                             std::size_t current) noexcept;

// True when `text` contains a byte the shell would not read back literally, or
// a control byte.
//
// `a{b}` IS PLAIN TEXT: a pair of braces behind some other byte, with no comma,
// no `..` and no brace in it, is no expansion in lesh, zsh or bash, so
// `stash@{0}` stays as it is. `braceccl` says that zsh's option of that name is
// on, which makes such a pair the characters in it.
[[nodiscard]] bool needs_quoting(std::string_view text, bool braceccl = false) noexcept;

// `text` with every such byte backslash-escaped and every run of control bytes
// in `$'...'` (zsh's spelling, #267), appended to `into`.
void quote_into(std::string_view text, tl::small_string& into, bool braceccl = false);

// The reverse, for matching what the user typed against real names: backslash
// escapes removed, quotes taken literally-as-delimiters, `$'...'` escapes
// decoded. Appended to `into`.
void unquote_into(std::string_view text, tl::small_string& into);

} // namespace lesh::ui
