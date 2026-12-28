#include "leshper/registry.h"

#include "leshper/editor.h"
#include "leshper/keymap.h"
#include "leshper/pager.h"
#include "leshper/theme.h"
#include "substrate/assert.h"
#include "substrate/char_utils.h"
#include "substrate/grapheme.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <string_view>
#include <limits>
#include <utility>

namespace {

using lesh::leshper::command_kind_memo;
using lesh::leshper::decoration_span;
using lesh::leshper::loop_outcome;
using lesh::leshper::position;
using lesh::leshper::proposal;
using lesh::leshper::virtual_text;

// THE COMMAND-KIND ENUM IS THE HOST'S (#168 Phase B). `command_kind` and the
// static_asserts that pinned it to LESH_COMMAND_* moved to `src/ui/` with the
// tables it names; what crosses this boundary is the ABI's own `std::uint32_t`,
// which is the space the C header already declared.

// The completer speaks the pager's kinds and nothing of its own (#139), so the
// only agreement left to keep is #138's - already asserted beside the pager
// doors below.

// THERE IS NO THREAD KEY (#211 §1.3). `current_thread_key` hashed
// `std::this_thread::get_id()` and every handle and token mint stamped it -
// unconditionally, in release - so that `handle_is_live` and `token_is_live`
// could refuse an accessor called from the wrong thread. There is no other
// thread: #201 put the loop on main and #202 turned the helper pool into fibers,
// which run on main too. What is left of the check is `call_token`, which is the
// half that catches the bug ADR-0008 is actually about - an action stashing the
// handle and using it after the call.

// ---------------------------------------------------------------------------
// Handle validity (ADR-0008: valid for the receiving call, loop thread only).
// ---------------------------------------------------------------------------

bool editor_ok(const lesh_editor* handle) noexcept {
	return lesh::leshper::handle_is_live(handle);
}

bool request_ok(const lesh_request* token) noexcept {
	return lesh::leshper::token_is_live(token);
}

// Every accessor opens with this. In release it costs nothing; in debug it
// turns "stashed the handle" from a stale read into an abort at the call that
// did it.
#define LESH_EDITOR_HANDLE(handle)                                             \
	do {                                                                       \
		LESH_ASSERT(editor_ok(handle));                                        \
		if (!editor_ok(handle))                                                \
			return LESH_ERR_INVAL;                                             \
	} while (0)

#define LESH_REQUEST_HANDLE(token)                                             \
	do {                                                                       \
		LESH_ASSERT(request_ok(token));                                        \
		if (!request_ok(token))                                                \
			return LESH_ERR_INVAL;                                             \
	} while (0)

// ---------------------------------------------------------------------------
// Text geometry, over the staged bytes.
//
// The editor owns this so no binding has to. #108's segmenter is the authority
// on cluster boundaries; the line and word helpers are byte scans, because
// lines and blank-separated words are byte questions and asking Unicode about
// them would be answering a question nobody posed.
// ---------------------------------------------------------------------------

std::size_t clamp_into(std::string_view text, std::size_t offset) noexcept {
	return offset < text.size() ? offset : text.size();
}

bool on_cluster_boundary(std::string_view text, std::size_t offset) noexcept {
	if (offset == 0 || offset >= text.size())
		return true;
	return lesh::grapheme::next_boundary(text, lesh::grapheme::prev_boundary(text, offset))
	    == offset;
}

// Back to the start of the cluster the offset falls inside. Where a cursor
// lands: the cursor rests ON a cluster, never in the middle of one (F-3).
std::size_t snap_back(std::string_view text, std::size_t offset) noexcept {
	offset = clamp_into(text, offset);
	if (on_cluster_boundary(text, offset))
		return offset;
	return lesh::grapheme::prev_boundary(text, offset);
}

// Forward to the end of the cluster the offset falls inside. Where the far end
// of a write range lands, so that a replacement swallows whole clusters and
// cannot leave half of one behind.
std::size_t snap_forward(std::string_view text, std::size_t offset) noexcept {
	offset = clamp_into(text, offset);
	if (on_cluster_boundary(text, offset))
		return offset;
	return lesh::grapheme::next_boundary(text, lesh::grapheme::prev_boundary(text, offset));
}

constexpr bool is_blank(char byte) noexcept {
	return byte == ' ' || byte == '\t' || byte == '\n';
}

std::size_t line_start_of(std::string_view text, std::size_t offset) noexcept {
	offset = clamp_into(text, offset);
	while (offset > 0 && text[offset - 1] != '\n')
		--offset;
	return offset;
}

std::size_t line_end_of(std::string_view text, std::size_t offset) noexcept {
	offset = clamp_into(text, offset);
	while (offset < text.size() && text[offset] != '\n')
		++offset;
	return offset;
}

// Skip trailing blanks, then take the run of non-blanks - readline's
// `unix-word-rubout`, which is also what C-w in the picker's query deletes. A
// placeholder: C-6 makes the lexer independently callable so this becomes
// token-wise, at which point it changes to a call into the syntax layer.
std::size_t prev_word_of(std::string_view text, std::size_t offset) noexcept {
	offset = clamp_into(text, offset);
	while (offset > 0 && is_blank(text[offset - 1]))
		--offset;
	while (offset > 0 && !is_blank(text[offset - 1]))
		--offset;
	return offset;
}

std::size_t next_word_of(std::string_view text, std::size_t offset) noexcept {
	offset = clamp_into(text, offset);
	while (offset < text.size() && is_blank(text[offset]))
		++offset;
	while (offset < text.size() && !is_blank(text[offset]))
		++offset;
	return offset;
}

// --- Word geometry, two families (#119) -------------------------------------
//
// One implementation, a flag apart, because the only difference between vi's
// `w` and vi's `W` is whether punctuation is its own class. Writing them twice
// would be writing the boundary rule twice, and the boundary rule is the part
// that is easy to get subtly wrong.
//
// Everything >= 0x80 is an identifier byte. That is deliberately coarse: it
// keeps a run of non-ASCII text one word, keeps a class run from ever splitting
// a cluster (so the cluster stepping below can be trusted), and asks Unicode no
// question about word breaking that UAX #29's word rules would answer
// differently on a shell prompt than a user expects.

enum class char_class : std::uint8_t { blank, ident, punct };

char_class class_of(char byte, bool blank_separated) noexcept {
	const unsigned char c = static_cast<unsigned char>(byte);
	if (c == ' ' || c == '\t' || c == '\n')
		return char_class::blank;
	if (blank_separated)
		return char_class::ident;   // `W B E`: two classes, blank and not
	if (c >= 0x80)
		return char_class::ident;
	const bool word = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
	               || (c >= '0' && c <= '9') || c == '_';
	return word ? char_class::ident : char_class::punct;
}

// Where the NEXT word begins (vi's `w` / `W`).
std::size_t word_start_next(std::string_view text, std::size_t at, bool big) noexcept {
	const std::size_t size = text.size();
	std::size_t p = snap_back(text, at);
	if (p >= size)
		return size;
	const char_class here = class_of(text[p], big);
	if (here != char_class::blank) {
		while (p < size && class_of(text[p], big) == here)
			p = lesh::grapheme::next_boundary(text, p);
	}
	while (p < size && class_of(text[p], big) == char_class::blank)
		p = lesh::grapheme::next_boundary(text, p);
	return p;
}

// Where the word at or before `at` begins (vi's `b` / `B`).
std::size_t word_start_prev(std::string_view text, std::size_t at, bool big) noexcept {
	std::size_t p = snap_back(text, at);
	if (p == 0)
		return 0;
	p = lesh::grapheme::prev_boundary(text, p);
	while (p > 0 && class_of(text[p], big) == char_class::blank)
		p = lesh::grapheme::prev_boundary(text, p);
	if (class_of(text[p], big) == char_class::blank)
		return 0;
	const char_class here = class_of(text[p], big);
	for (;;) {
		if (p == 0)
			return 0;
		const std::size_t back = lesh::grapheme::prev_boundary(text, p);
		if (class_of(text[back], big) != here)
			return p;
		p = back;
	}
}

// The LAST cluster of the next word (vi's `e` / `E`), which is a place the
// cursor rests on rather than one past it - vi's `e` is inclusive and this is
// where that inclusiveness comes from.
std::size_t word_end_next(std::string_view text, std::size_t at, bool big) noexcept {
	const std::size_t size = text.size();
	std::size_t p = snap_back(text, at);
	if (p >= size)
		return size;
	p = lesh::grapheme::next_boundary(text, p);
	while (p < size && class_of(text[p], big) == char_class::blank)
		p = lesh::grapheme::next_boundary(text, p);
	if (p >= size)
		return size;
	const char_class here = class_of(text[p], big);
	while (p < size && class_of(text[p], big) == here)
		p = lesh::grapheme::next_boundary(text, p);
	return lesh::grapheme::prev_boundary(text, p);
}

// --- zsh's words (#374) -------------------------------------------------------
//
// zsh's rule, not vi's: a word is a run of alphanumerics and `$WORDCHARS`, and
// everything else - punctuation outside the set, blanks, newlines - separates.
// Non-ASCII is a word character, the class rule above, where zsh would ask
// `iswalnum`: a run of Cyrillic or CJK stays one word, and a typographic symbol
// that zsh would split on does not split here.

using word_table = std::array<std::uint64_t, 4>;

constexpr word_table kDefaultWordTable =
	lesh::leshper::word_chars_table(lesh::leshper::kDefaultWordChars);

// The table `lesh_word_chars_set` last pushed - a field load, never a question
// to the host - and the default for an editor with no registry.
const word_table& word_chars_of(const lesh_editor& editor) noexcept {
	return editor.registry != nullptr ? editor.registry->word_chars : kDefaultWordTable;
}

// Whether the cluster starting at `at` is a word cluster. Its first byte
// decides: a cluster's lead code point is the base, and a combining mark after
// it never changes which side of a word boundary the cluster is on.
bool shell_word_at(std::string_view text, std::size_t at, const word_table& chars) noexcept {
	const unsigned char c = static_cast<unsigned char>(text[at]);
	return ((chars[c >> 6] >> (c & 63)) & 1) != 0;
}

// `backward-word`: back over separators, then back over the word.
std::size_t shell_word_prev(std::string_view text, std::size_t at,
                            const word_table& chars) noexcept {
	std::size_t p = snap_back(text, at);
	while (p > 0) {
		const std::size_t back = lesh::grapheme::prev_boundary(text, p);
		if (shell_word_at(text, back, chars))
			break;
		p = back;
	}
	while (p > 0) {
		const std::size_t back = lesh::grapheme::prev_boundary(text, p);
		if (!shell_word_at(text, back, chars))
			break;
		p = back;
	}
	return p;
}

// `emacs-forward-word`: forward over separators, then over the word.
std::size_t shell_word_end_next(std::string_view text, std::size_t at,
                                const word_table& chars) noexcept {
	const std::size_t size = text.size();
	std::size_t p = snap_back(text, at);
	while (p < size && !shell_word_at(text, p, chars))
		p = lesh::grapheme::next_boundary(text, p);
	while (p < size && shell_word_at(text, p, chars))
		p = lesh::grapheme::next_boundary(text, p);
	return p;
}

// --- Line geometry the 2D buffer makes real (F-2) ---------------------------

std::size_t first_nonblank_of(std::string_view text, std::size_t at) noexcept {
	std::size_t p = line_start_of(text, at);
	const std::size_t end = line_end_of(text, at);
	while (p < end && (text[p] == ' ' || text[p] == '\t'))
		++p;
	return p;
}

// The same byte column on the line above / below, clamped to that line's end.
//
// BYTE column, not display column, and that is the honest v1: #123's width
// tables know what a column is on screen and the editor does not consult them
// here. A `j` through a line of CJK lands somewhere defensible rather than
// somewhere correct, and the fix is a call into the layout, which is a ticket
// and not a line.
std::size_t line_up_of(std::string_view text, std::size_t at) noexcept {
	const std::size_t start = line_start_of(text, at);
	if (start == 0)
		return at;   // no line above: vi does nothing rather than going to 0
	const std::size_t above_end = start - 1;
	const std::size_t above_start = line_start_of(text, above_end);
	const std::size_t column = at - start;
	const std::size_t target = above_start + column;
	return snap_back(text, target > above_end ? above_end : target);
}

std::size_t line_down_of(std::string_view text, std::size_t at) noexcept {
	const std::size_t end = line_end_of(text, at);
	if (end >= text.size())
		return at;
	const std::size_t below_start = end + 1;
	const std::size_t below_end = line_end_of(text, below_start);
	const std::size_t column = at - line_start_of(text, at);
	const std::size_t target = below_start + column;
	return snap_back(text, target > below_end ? below_end : target);
}

// --- The one delimiter-matching helper (#99 answer 2) -----------------------
//
// In neither paradigm's idiom on purpose: vi's `i(`/`a(` is its first caller and
// helix's `mi(` is its second, and the difference between them is which slice of
// the answer they take, not how the answer is found.

bool match_pair_in(std::string_view text, std::size_t at, char open, char close,
                   std::size_t& start_out, std::size_t& end_out) noexcept {
	const std::size_t size = text.size();
	if (size == 0)
		return false;
	if (at > size)
		at = size;

	if (open == close) {
		// A quote does not nest, so depth counting finds the wrong pair. Pair the
		// run in order along the LINE - which is also what stops an unbalanced
		// quote three lines up from swallowing everything after it.
		const std::size_t line_begin = line_start_of(text, at);
		const std::size_t line_finish = line_end_of(text, at);
		std::size_t opener = std::string_view::npos;
		for (std::size_t i = line_begin; i < line_finish; ++i) {
			if (text[i] != open)
				continue;
			if (opener == std::string_view::npos) {
				opener = i;
				continue;
			}
			if (at >= opener && at <= i) {
				start_out = opener;
				end_out = i + 1;
				return true;
			}
			opener = std::string_view::npos;
		}
		return false;
	}

	std::size_t opener = 0;
	if (at < size && text[at] == open) {
		opener = at;   // the cursor ON the opener is inside its own pair
	} else {
		std::size_t depth = 0;
		bool found = false;
		for (std::size_t i = at; i-- > 0;) {
			if (text[i] == close) {
				++depth;
			} else if (text[i] == open) {
				if (depth == 0) {
					opener = i;
					found = true;
					break;
				}
				--depth;
			}
		}
		if (!found)
			return false;
	}

	std::size_t depth = 0;
	for (std::size_t i = opener + 1; i < size; ++i) {
		if (text[i] == open) {
			++depth;
		} else if (text[i] == close) {
			if (depth == 0) {
				start_out = opener;
				end_out = i + 1;
				return true;
			}
			--depth;
		}
	}
	return false;   // an opener with no closer is not a pair
}

// ---------------------------------------------------------------------------
// Copy-out, the one shape every reading accessor has.
//
// `*length_out` is the full length whether or not it fit, so a caller that
// asked with a zero capacity learns what to allocate, and a caller that guessed
// too small learns by how much. LESH_ERR_TOOSMALL is not a failure to answer -
// it is the answer, with the bytes withheld.
// ---------------------------------------------------------------------------

std::int32_t copy_out(std::string_view source, char* out, std::size_t capacity,
                      std::size_t* length_out) noexcept {
	if (length_out == nullptr)
		return LESH_ERR_INVAL;
	*length_out = source.size();
	if (source.size() > capacity)
		return LESH_ERR_TOOSMALL;
	if (source.empty())
		return LESH_OK;
	if (out == nullptr)
		return LESH_ERR_INVAL;
	for (std::size_t i = 0; i < source.size(); ++i)
		out[i] = source[i];
	return LESH_OK;
}

// ---------------------------------------------------------------------------
// Classifying a command name (#135; spec §6.7, ADR-0009; #168 Phase B).
//
// THE RESOLUTION IS THE HOST'S NOW, whole. The shell's tables always were, and
// the `$PATH` sweep - a `stat` per directory, off a `string_view` the shell
// lent us - used to be HERE, on leshper's side, because this file is where the
// memo is. Phase B moved the sweep out with everything else that touches the
// filesystem or knows what a shell is: `host::classify_command` answers, and
// `ui::editor_host` is what answers it.
//
// WHAT STAYED IS THE MEMO, and only because it can never change an answer. A
// line repeats command names - `git log | git shortlog` - and a repeat has to
// cost a comparison rather than a second sweep. Its life is one request's, it is
// a fixed inline array, and it caches whatever the host said.
// ---------------------------------------------------------------------------

// The memo. Linear, because `capacity` is small and the thing it is racing is a
// sweep of the filesystem.
bool memo_find(const command_kind_memo& memo, std::string_view name,
               std::uint32_t& out) noexcept {
	if (name.size() > command_kind_memo::name_capacity)
		return false;
	for (std::uint32_t i = 0; i < memo.used; ++i) {
		const command_kind_memo::entry& one = memo.entries[i];
		if (one.length == name.size() && std::memcmp(one.name, name.data(), name.size()) == 0) {
			out = one.kind;
			return true;
		}
	}
	return false;
}

void memo_store(command_kind_memo& memo, std::string_view name, std::uint32_t kind) noexcept {
	if (name.size() > command_kind_memo::name_capacity || memo.used >= command_kind_memo::capacity)
		return;
	command_kind_memo::entry& one = memo.entries[memo.used];
	one.kind = kind;
	one.length = static_cast<std::uint16_t>(name.size());
	if (!name.empty())
		std::memcpy(one.name, name.data(), name.size());
	++memo.used;
}

// --- The pager (#138), the parts that are not the doors themselves --------

using lesh::leshper::pager_candidate;
using lesh::leshper::pager_decision;
using lesh::leshper::pager_grid;
using lesh::leshper::pager_kind;
using lesh::leshper::pager_state;

// The C numbers and the C++ enumerators are one space, and this is what keeps
// them one - the same guard `ui::command_kind` gets in `editor_host.cpp`, for
// the same reason.
static_assert(static_cast<std::uint32_t>(pager_kind::plain) == LESH_PAGER_PLAIN);
static_assert(static_cast<std::uint32_t>(pager_kind::word) == LESH_PAGER_WORD);
static_assert(static_cast<std::uint32_t>(pager_kind::directory) == LESH_PAGER_DIRECTORY);
static_assert(static_cast<std::uint32_t>(pager_kind::executable) == LESH_PAGER_EXECUTABLE);
static_assert(static_cast<std::uint32_t>(pager_kind::symlink) == LESH_PAGER_SYMLINK);
static_assert(static_cast<std::uint32_t>(pager_kind::file) == LESH_PAGER_FILE);
static_assert(static_cast<std::uint32_t>(lesh::leshper::complete_menu::select) == LESH_PAGER_MENU_SELECT);
static_assert(static_cast<std::uint32_t>(lesh::leshper::complete_menu::cycle) == LESH_PAGER_MENU_CYCLE);
static_assert(static_cast<std::uint32_t>(lesh::leshper::complete_menu::list) == LESH_PAGER_MENU_LIST);
static_assert(static_cast<std::uint32_t>(lesh::leshper::complete_menu::popup) == LESH_PAGER_MENU_POPUP);
static_assert(static_cast<std::uint32_t>(lesh::leshper::pager_origin::command) == LESH_PAGER_ORIGIN_COMMAND);
static_assert(static_cast<std::uint32_t>(lesh::leshper::pager_origin::builtin) == LESH_PAGER_ORIGIN_BUILTIN);
static_assert(static_cast<std::uint32_t>(lesh::leshper::pager_origin::function) == LESH_PAGER_ORIGIN_FUNCTION);
static_assert(static_cast<std::uint32_t>(lesh::leshper::pager_origin::alias) == LESH_PAGER_ORIGIN_ALIAS);
static_assert(static_cast<std::uint32_t>(lesh::leshper::pager_origin::variable) == LESH_PAGER_ORIGIN_VARIABLE);
static_assert(static_cast<std::uint32_t>(lesh::leshper::pager_origin::option) == LESH_PAGER_ORIGIN_OPTION);
static_assert(static_cast<std::uint32_t>(lesh::leshper::pager_origin::branch) == LESH_PAGER_ORIGIN_BRANCH);
static_assert(static_cast<std::uint32_t>(lesh::leshper::pager_origin::danger) == LESH_PAGER_ORIGIN_DANGER);

// The keymap `commit` pushes and `close` pops, by the ONE name that is its
// identity (#117 decision 3). Reached through keymap.h rather than spelled again
// here: a name written in two places is a name that will be misspelled in one,
// and this is the pair where the misspelling would be a pager that opened
// without a keymap and could not be closed.
constexpr std::string_view pager_keymap_name = lesh::leshper::keymap_registry::pager;

// The low byte is the kind, bits 8-15 the group (#371), bits 16-23 the origin
// (#381), nothing above.
bool kind_is_known(std::uint32_t kind) noexcept {
	const std::uint32_t group = (kind >> LESH_PAGER_GROUP_SHIFT) & 0xFFu;
	return (kind & 0xFFu) <= LESH_PAGER_FILE
	       && (group <= LESH_PAGER_GROUP_FILES || group >= LESH_PAGER_GROUP_OWN)
	       && (kind >> LESH_PAGER_ORIGIN_SHIFT) <= LESH_PAGER_ORIGIN_DANGER;
}

// The grid the CURRENT terminal size implies. The row question a binding cannot
// answer for itself, which is why `lesh_pager_move` takes an axis rather than a
// candidate count.
//
// THE DEFAULT WIDTH POLICY, and the one place that is a compromise: #108's
// policy lives in the LOOP's options, not in `state`, so the ABI cannot reach
// the one the renderer will use. The two agree for every candidate that has no
// ambiguous-width character in it, which is every command name and every
// pathname on a POSIX system; where they could differ, the cost is a row step
// that moves by a column too many or too few, and the renderer still puts the
// selection on screen. Making them agree means putting the policy on `state`,
// which is a change to what a state IS and belongs with the ticket that gives
// the policy a configuration surface (#101).
pager_grid grid_of(const lesh_editor* editor) noexcept {
	const lesh::leshper::state& target = *editor->target;
	if (target.pager.menu == lesh::leshper::complete_menu::popup)
		return lesh::leshper::measure_popup(
			target.pager, target.rows,
			editor->registry != nullptr ? editor->registry->completion.popup.max_height
			                            : lesh::leshper::popup_rows_default);
	return lesh::leshper::measure_pager(target.pager, target.columns,
	                                    lesh::leshper::pager_row_budget(target.rows));
}

// The one place a candidate becomes buffer text. Staged, cursor after it.
void stage_insertion(lesh_editor* editor, std::string_view with) {
	const std::string_view text{editor->staged};
	const pager_state& pager = editor->target->pager;
	std::size_t begin = clamp_into(text, pager.replace_from.byte_offset());
	std::size_t end = clamp_into(text, pager.replace_to.byte_offset());
	if (end < begin)
		std::swap(begin, end);
	begin = snap_back(text, begin);
	end = snap_forward(text, end);
	editor->staged.replace(begin, end - begin, with);
	editor->buffer_written = true;
	editor->staged_cursor = begin + with.size();
	editor->cursor_written = true;
}

namespace {

// A catalogue role's id, its links interned first (ADR-0023 B11): a link's
// target always has the lower id. The perfect hash finds the row; a row's id
// is remembered, so a second intern is one load.
std::uint32_t intern_role(lesh_registry* registry, std::uint16_t row) {
	using lesh::leshper::role_rows;
	if (const std::uint32_t known = registry->role_style_ids[row]; known != 0)
		return known;
	if (role_rows[row].link != lesh::leshper::no_role_row)
		(void)intern_role(registry, role_rows[row].link);
	registry->styles.emplace_back(role_rows[row].name);
	const auto id = static_cast<std::uint32_t>(registry->styles.size() - 1);
	registry->role_style_ids[row] = id;
	return id;
}

} // namespace

// The panel role names, interned once, so a paint resolves the pens by id: the
// panel family's, and `component`'s when it is another. The first panel
// definition does it, the first completion popup, the first picker.
void intern_panel_roles(lesh_registry* registry,
                        lesh::leshper::ui_component component = lesh::leshper::ui_component::panel) {
	if (registry == nullptr)
		return;
	lesh::leshper::panel_registry& panels = registry->panels;
	for (const lesh::leshper::ui_component c : {lesh::leshper::ui_component::panel, component}) {
		const auto at = static_cast<std::size_t>(c);
		if (panels.roles_interned[at])
			continue;
		for (std::size_t r = 0; r < lesh::leshper::panel_role_count; ++r)
			panels.role_ids[at][r] =
				intern_role(registry, lesh::leshper::role_row_of(c, static_cast<lesh::leshper::panel_role>(r)));
		panels.roles_interned[at] = true;
	}
}

// Drops the pager AND the layer it pushed. Popping only when the top layer is
// the pager's is what keeps a client that closed the pager from popping a mode
// somebody else had pushed above it.
void close_pager(lesh_editor* editor) {
	lesh::leshper::state& target = *editor->target;
	if (target.pager.automatic)
		return lesh::leshper::close_automatic_popup(target);
	if (target.pager.open && !target.keymaps.layers.empty()
	    && target.keymaps.layers.back() == pager_keymap_name)
		target.keymaps.pop();
	target.pager.clear();
}

// The menu mode a pager filled in THIS action takes (#371): the completion
// settings' when the list came from `lesh_complete`, `select` for every other
// client - a history search or a suggestion list is never a cycle.
lesh::leshper::complete_menu menu_for(const lesh_editor* editor) noexcept {
	if (const std::uint8_t forced = editor->target->pager.forced_menu; forced != 0)
		return static_cast<lesh::leshper::complete_menu>(forced - 1);
	if (editor->completion_ran && editor->registry != nullptr)
		return editor->registry->completion.menu;
	return lesh::leshper::complete_menu::select;
}

// Whether a completion popup opens with its first row highlighted (#381).
bool preselects(const lesh_editor* editor) noexcept {
	return editor->completion_ran && !editor->no_row && editor->registry != nullptr
	       && editor->registry->completion.preselect;
}

// A name from a list and the byte its kind adds, over the pager's span. A space
// is not added in front of a blank: the cursor goes behind the one that is there.
// Answers where the name and what was added end.
std::size_t stage_name(lesh_editor* editor, const pager_candidate& one) {
	stage_insertion(editor, one.text);
	const std::string_view trailer = lesh::leshper::pager_trailer(one.kind);
	const std::size_t end = editor->staged_cursor;
	const char next = end < editor->staged.size() ? editor->staged[end] : '\0';
	editor->on_blank = trailer == " " && (next == ' ' || next == '\t');
	if (editor->on_blank) {
		editor->staged_cursor = end + 1;
		return end;
	}
	editor->staged.insert(end, trailer.data(), trailer.size());
	return editor->staged_cursor = end + trailer.size();
}

// The row the list is on, into the line: over the last one, or over what was
// typed. The span moves to cover it. Built in place, so a swap takes no memory.
void write_row(lesh_editor* editor) {
	pager_state& pager = editor->target->pager;
	const pager_candidate* const one = lesh::leshper::pager_selected(pager);
	if (!pager.writes || one == nullptr)
		return;
	pager.replace_to = position::from_byte_offset(stage_name(editor, *one));
	pager.written = true;
	pager.opening = pager.automatic;   // its own edit, not the word moving on
	editor->placed = true;
}

// Whether the row in the line is still the list's: nobody else wrote since.
bool row_stands(const lesh_editor* editor) noexcept {
	const pager_state& pager = editor->target->pager;
	return pager.written && (editor->placed || pager.line == editor->target->gen);
}

// The line without the row, staged for a question about what was typed.
void stage_as_typed(lesh_editor* editor) {
	lesh::leshper::undo_history::last_edit row;
	const pager_state& pager = editor->target->pager;
	if (editor->buffer_written || !row_stands(editor))
		return;
	if (!pager.stepped) {   // the row is what was typed: only the cursor may have moved
		editor->staged_cursor = pager.replace_to.byte_offset();
		editor->as_typed = true;
		return;
	}
	if (!editor->target->undo.peek(row))
		return;
	editor->staged.replace(row.at.byte_offset(), row.inserted_size, row.removed);
	editor->staged_cursor = row.cursor.byte_offset();
	editor->as_typed = true;
}

lesh::leshper::complete_enter enter_for(const lesh_editor* editor) noexcept {
	if (editor->completion_ran && editor->registry != nullptr)
		return editor->registry->completion.enter;
	return lesh::leshper::complete_enter::moved;
}

// An automatic popup nobody has moved into (#453): it holds the layer that lets
// the line's keys through.
bool waits_to_be_entered(const lesh::leshper::state& target) noexcept {
	return target.pager.automatic && target.pager.open && !target.keymaps.layers.empty()
	       && target.keymaps.layers.back() == lesh::leshper::keymap_registry::pager_auto;
}

// The word this automatic list was for had nothing to offer (#457): a Backspace
// may bring the list back.
void note_nothing_to_offer(lesh_editor* editor) noexcept {
	editor->registry->popup_returns =
		lesh::leshper::typed_word_start(editor->staged, editor->staged_cursor);
}

// A candidate is about to go in (#457): the next Backspace may bring its word's
// list back, which is how a wrong pick is corrected.
void note_accepted(lesh_editor* editor) noexcept {
	if (editor->registry == nullptr || !editor->registry->completion.auto_open)
		return;
	const std::string_view text{editor->staged};
	editor->registry->popup_accepted = lesh::leshper::typed_word_start(
		text, clamp_into(text, editor->target->pager.replace_from.byte_offset()));
}

// `lesh_pager_show` for the automatic popup (#453): a popup whatever `menu`
// says, on no row whatever `preselect` says, and nothing at all when the one
// name left is the word as typed. One that a completion key opens is entered at
// once instead, as `preselect` says.
int32_t show_automatically(lesh_editor* editor) {
	pager_state& pager = editor->target->pager;
	if (lesh::leshper::offers_nothing(pager, editor->staged)) {
		note_nothing_to_offer(editor);
		close_pager(editor);
		return LESH_OK;
	}
	// The keys that filter it move rows and take no memory (#457). A list that is
	// not row for row the host's answer is not one it can filter.
	if (pager.candidates.size() != editor->completion.count)
		pager.answer = 0;
	if (pager.answer != 0) {
		pager.held.reserve(pager.candidates.size());
		pager.rows.reserve(pager.candidates.size());
		pager.spans.reserve(pager.candidates.size() + 2 * pager.spans.size());
	}
	pager.open = true;
	pager.selected = 0;
	pager.scroll_row = 0;
	pager.menu = lesh::leshper::complete_menu::popup;
	pager.writes = true;
	pager.folder = editor->no_row;
	pager.unselected = true;
	pager.moved = false;
	pager.enter = enter_for(editor);
	intern_panel_roles(editor->registry, lesh::leshper::ui_component::popup);
	// A key opened it, so the next key is typed at it, painted or not (#457).
	if (pager.by_key) {
		pager.opening = !pager.stays;
		lesh::leshper::give_automatic_popup_its_keys(*editor->target);
		if (pager.opening && preselects(editor) && waits_to_be_entered(*editor->target)) {
			editor->target->keymaps.layers.back() = pager_keymap_name;
			pager.unselected = false;
			pager.moved = true;
			write_row(editor);
		}
	}
	return LESH_OK;
}

// THE POPUP TAKES A LATE ANSWER (#407): the new rows, with the user where he was.
// The row he is on stays on its line of the screen. Where it is not among the new
// rows, or they have nothing to offer, the popup stays as it was.
void show_late(lesh_editor* editor) {
	pager_state& pager = editor->target->pager;
	pager_state before = std::exchange(editor->registry->popup_before, pager_state{});
	std::size_t at = 0;
	if (!before.unselected) {
		const std::string_view on = before.selected < before.candidates.size()
		                                ? std::string_view{before.candidates[before.selected].text}
		                                : std::string_view{};
		while (at < pager.candidates.size() && std::string_view{pager.candidates[at].text} != on)
			++at;
	}
	if (at >= pager.candidates.size() || !(pager.replace_from == before.replace_from)
	    || (before.automatic && lesh::leshper::offers_nothing(pager, editor->staged))) {
		pager = std::move(before);
		return;
	}
	const std::size_t row = before.selected - std::min<std::size_t>(before.selected, before.scroll_row);
	pager.open = true;
	pager.selected = at;
	pager.scroll_row = static_cast<std::uint16_t>(
		std::min<std::size_t>(at - std::min(at, row), std::numeric_limits<std::uint16_t>::max()));
	pager.unselected = before.unselected;
	pager.moved = before.moved;
	pager.enter = before.enter;
	pager.automatic = before.automatic;
	pager.by_key = before.by_key;
	pager.menu = before.menu;
	pager.writes = before.writes;
	pager.written = before.written;
	pager.line = before.line;
	pager.stepped = before.stepped;
	pager.stays = true;
	if (pager.written)
		write_row(editor);
	if (!pager.automatic || pager.candidates.size() != editor->completion.count)
		pager.answer = 0;
	if (pager.answer != 0) {
		pager.held.reserve(pager.candidates.size());
		pager.rows.reserve(pager.candidates.size());
		pager.spans.reserve(pager.candidates.size() + 2 * pager.spans.size());
	}
}

// --- The picker's two helpers (#251) ----------------------------------------

constexpr std::string_view picker_keymap_name = lesh::leshper::keymap_registry::picker;

// What the rows must carry beside their text (ADR-0023 step 5): the numbers
// for a duration, age or exit column, the path for a cwd column, and all of
// it with the time's text for Inspect. Ctrl-R's plain list asks for nothing.
std::uint32_t picker_fact_mask(const lesh::leshper::picker_state& picker) noexcept {
	using lesh::leshper::panel_field;
	if (picker.view != 0)
		return lesh::leshper::picker_facts_numbers | lesh::leshper::picker_facts_path
		       | lesh::leshper::picker_facts_time_text;
	const lesh::leshper::panel_options& o = picker.options;
	std::uint32_t mask = 0;
	if (o.shows(panel_field::duration) || o.shows(panel_field::age) || o.shows(panel_field::status))
		mask |= lesh::leshper::picker_facts_numbers;
	if (o.shows(panel_field::path))
		mask |= lesh::leshper::picker_facts_path;
	return mask;
}

// Asks the host for the window the selection is in and copies it into the
// state. The window is the VISIBLE one - `picker_visible_rows` at the state's
// terminal height - and it scrolls the least it can to keep the selection in
// it, the pager's `pager_reveal` rule in one dimension.
//
// COPIES INTO WHAT IS THERE: `assign` into each row's string and `clear` plus
// `push_back` on the span vector keep every capacity, so a settled picker's
// keystroke allocates only when a row longer than any it has held arrives.
bool ask_picker(lesh_editor* editor, bool fresh) {
	lesh::leshper::state& target = *editor->target;
	lesh::leshper::picker_state& picker = target.picker;
	if (editor->registry == nullptr || editor->registry->host == nullptr)
		return false;
	lesh::leshper::host& door = *editor->registry->host;

	const std::size_t count = lesh::leshper::picker_list_rows(target.rows, picker.options);
	if (picker.selected < picker.first)
		picker.first = picker.selected;
	else if (picker.selected >= picker.first + count)
		picker.first = picker.selected - count + 1;

	const lesh::leshper::want_picker asked{
		.computed_against = target.gen,
		.source = picker.source,
		.filter = picker.filter,
		.query = picker.query.data(),
		.query_length = picker.query.size(),
		.first = picker.first,
		.count = count,
		.fresh = fresh,
		.closing = false,
		.facts = picker_fact_mask(picker),
	};
	lesh::leshper::picker_rows answer{};
	if (!door.carry_out(asked, answer))
		return false;
	const bool facts = asked.facts != 0;
	if (facts || !picker.options.plain()) {
		picker.mode.assign(answer.mode == nullptr ? std::string_view{}
		                                          : std::string_view{answer.mode, answer.mode_length});
		picker.now = answer.now;
	}

	picker.filter = answer.filter;
	picker.label.assign(answer.label == nullptr
	                        ? std::string_view{}
	                        : std::string_view{answer.label, answer.label_length});
	picker.total = answer.total;
	if (picker.rows.size() < answer.row_count)
		picker.rows.resize(answer.row_count);
	picker.spans.clear();
	for (std::size_t at = 0; at < answer.row_count; ++at) {
		const lesh::leshper::picker_row_view& from = answer.rows[at];
		lesh::leshper::picker_row& into = picker.rows[at];
		into.text.assign(from.text == nullptr ? std::string_view{}
		                                      : std::string_view{from.text, from.length});
		into.first_span = static_cast<std::uint32_t>(picker.spans.size());
		into.span_count = static_cast<std::uint32_t>(from.span_count);
		for (std::size_t s = 0; s < from.span_count; ++s)
			picker.spans.push_back(from.spans[s]);
		if (facts) {
			const lesh::leshper::picker_facts& known = from.facts;
			into.time = known.time;
			into.duration_ms = known.duration_ms;
			into.status = known.status;
			into.has_status = known.has_status;
			into.own = known.own;
			into.path.assign(known.path == nullptr ? std::string_view{}
			                                       : std::string_view{known.path, known.path_length});
			into.time_text.assign(known.time_text == nullptr
			                          ? std::string_view{}
			                          : std::string_view{known.time_text, known.time_text_length});
		}
	}
	picker.row_count = answer.row_count;
	// A list that shrank under the selection - it cannot, today, because every
	// question that changes the list also resets the selection; this is the
	// guard for the day one does not.
	if (picker.total == 0) {
		picker.selected = 0;
		picker.first = 0;
	} else if (picker.selected >= picker.total) {
		picker.selected = picker.total - 1;
	}
	// Unique across editors, so a layout that drew one state's answer never
	// takes another's for it.
	static std::atomic<std::uint64_t> answers{0};
	picker.answer = answers.fetch_add(1, std::memory_order_relaxed) + 1;
	++picker.revision;
	return true;
}

// The keymap an open picker pushed: its panel definition's, else `picker`.
std::string_view picker_keys(const lesh_editor* editor, std::uint32_t definition) noexcept {
	const lesh::leshper::panel_definition* def =
		editor->registry == nullptr ? nullptr : editor->registry->panels.find(definition);
	return def == nullptr || def->config.keys.empty() ? picker_keymap_name
	                                                  : std::string_view{def->config.keys};
}

// Closes the picker: the layer it pushed, the host's snapshot, the state.
// `accepted`: closed by an accept of the selected match, which the host is told.
void close_picker(lesh_editor* editor, bool accepted = false) {
	lesh::leshper::state& target = *editor->target;
	if (!target.picker.active)
		return;
	if (!target.keymaps.layers.empty()
	    && target.keymaps.layers.back() == picker_keys(editor, target.picker.definition))
		target.keymaps.pop();
	if (editor->registry->host != nullptr) {
		lesh::leshper::want_picker closing{};
		closing.computed_against = target.gen;
		closing.source = target.picker.source;
		closing.closing = true;
		closing.accepted = accepted;
		closing.first = accepted ? target.picker.selected : 0;
		lesh::leshper::picker_rows ignored{};
		(void)editor->registry->host->carry_out(closing, ignored);
	}
	target.picker.end();
}


// One LESH_PICKER_* edit of a query line and its cursor (#251; the panels'
// query since ADR-0023 generalised it). `changed` says the TEXT moved, which is
// what asks the host again; a cursor move alone does not. LESH_OK for an edit
// with nothing to do.
int32_t edit_query(lesh::tl::small_string& query, std::size_t& cursor, std::uint32_t op,
                   const char* bytes, std::size_t length, bool& changed) {
	changed = false;
	const std::size_t at = snap_back(query, cursor);
	switch (op) {
		case LESH_PICKER_INSERT:
			if (length == 0)
				return LESH_OK;
			query.insert(at, bytes, length);
			cursor = at + length;
			changed = true;
			return LESH_OK;
		case LESH_PICKER_DELETE_BACKWARD: {
			if (at == 0)
				return LESH_OK;
			const std::size_t from = lesh::grapheme::prev_boundary(query, at);
			query.erase(from, at - from);
			cursor = from;
			changed = true;
			return LESH_OK;
		}
		case LESH_PICKER_DELETE_FORWARD: {
			if (at >= query.size())
				return LESH_OK;
			const std::size_t to = lesh::grapheme::next_boundary(query, at);
			query.erase(at, to - at);
			cursor = at;
			changed = true;
			return LESH_OK;
		}
		case LESH_PICKER_KILL_WORD_BACKWARD: {
			const std::size_t from = prev_word_of(query, at);
			if (from == at)
				return LESH_OK;
			query.erase(from, at - from);
			cursor = from;
			changed = true;
			return LESH_OK;
		}
		case LESH_PICKER_KILL_TO_START:
			if (at == 0)
				return LESH_OK;
			query.erase(0, at);
			cursor = 0;
			changed = true;
			return LESH_OK;
		case LESH_PICKER_KILL_TO_END:
			if (at >= query.size())
				return LESH_OK;
			query.erase(at);
			cursor = at;
			changed = true;
			return LESH_OK;
		case LESH_PICKER_CURSOR_LEFT:
			cursor = at == 0 ? 0 : lesh::grapheme::prev_boundary(query, at);
			return LESH_OK;
		case LESH_PICKER_CURSOR_RIGHT:
			cursor = at >= query.size() ? at : lesh::grapheme::next_boundary(query, at);
			return LESH_OK;
		case LESH_PICKER_CURSOR_START:
			cursor = 0;
			return LESH_OK;
		case LESH_PICKER_CURSOR_END:
			cursor = query.size();
			return LESH_OK;
		default:
			return LESH_ERR_INVAL;
	}
}

// --- The panels' helpers (ADR-0023, #381) ------------------------------------

using lesh::leshper::panel_definition;
using lesh::leshper::panel_set;
using lesh::leshper::panel_slot_state;
using lesh::leshper::panel_window;

// The panel a per-keystroke verb acts on: the focused one, else the last
// opened. Null when none is open.
panel_slot_state* acting_panel(lesh::leshper::state& target) noexcept {
	panel_set& set = target.panels;
	if (panel_slot_state* focused = set.focused())
		return focused;
	return set.open.empty() ? nullptr : &set.open.back();
}

const panel_definition* definition_of(const lesh_editor* editor,
                                      const panel_slot_state& slot) noexcept {
	return editor->registry == nullptr ? nullptr : editor->registry->panels.find(slot.definition);
}

// The source a panel's ACTIVE view reads: the view's own, else the panel's.
std::uint32_t source_of(const panel_definition& def, const panel_slot_state& slot) noexcept {
	if (slot.view < def.views.size() && def.views[slot.view].source != 0)
		return def.views[slot.view].source;
	return def.config.source;
}

// The rows of list a panel shows at the state's terminal size: the window the
// host is asked for. Ten at an unknown size, the picker's answer.
std::size_t panel_window_rows(const lesh::leshper::state& target, const panel_definition& def) {
	if (target.rows == 0)
		return 10;
	const bool band = def.config.placement != lesh::leshper::panel_placement::floating;
	const std::uint16_t room = band ? static_cast<std::uint16_t>(target.rows - 1) : target.rows;
	const std::uint16_t most =
		lesh::leshper::resolve_axis(def.config.height, target.rows, room, 0xFFFFu, false);
	const std::uint16_t rows =
		lesh::leshper::panel_list_rows(def, lesh::leshper::default_panel_chrome, most);
	return rows == 0 ? 1 : rows;
}

// Asks the host for the window the selection is in and copies it into the
// panel's window, `ask_picker`'s rule: reused rows, the selection clamped.
bool ask_panel(lesh_editor* editor, panel_slot_state& slot, bool fresh) {
	lesh::leshper::state& target = *editor->target;
	const panel_definition* def = definition_of(editor, slot);
	if (def == nullptr || editor->registry->host == nullptr)
		return false;
	const std::size_t count = panel_window_rows(target, *def);
	if (slot.selected < slot.first)
		slot.first = slot.selected;
	else if (slot.selected >= slot.first + count)
		slot.first = slot.selected - count + 1;

	const lesh::leshper::want_panel asked{
		.computed_against = target.gen,
		.panel = slot.definition,
		.source = source_of(*def, slot),
		.view = slot.view,
		.filter = slot.filter,
		.query = slot.query.data(),
		.query_length = slot.query.size(),
		.first = slot.first,
		.count = count,
		.selected = slot.selected,
		.fresh = fresh,
		.closing = false,
		.accepted = false,
	};
	lesh::leshper::panel_rows answer{};
	if (!editor->registry->host->carry_out(asked, answer))
		return false;

	panel_window& window = target.panels.window_of(slot);
	window.begin();
	window.label.assign(answer.label == nullptr
	                        ? std::string_view{}
	                        : std::string_view{answer.label, answer.label_length});
	window.filter = answer.filter;
	window.first = slot.first;
	window.total = answer.total;
	slot.filter = answer.filter;
	for (std::size_t r = 0; r < answer.row_count; ++r) {
		const lesh::leshper::panel_row_view& row = answer.rows[r];
		window.add_row(row.group, row.kind, row.header);
		for (std::size_t c = 0; c < row.cell_count; ++c) {
			const lesh::leshper::panel_cell_view& cell = row.cells[c];
			(void)window.add_cell(cell.text == nullptr ? std::string_view{}
			                                           : std::string_view{cell.text, cell.length},
			                      cell.style_id);
			for (std::size_t s = 0; s < cell.span_count; ++s)
				window.add_span(cell.spans[s].start, cell.spans[s].end);
		}
	}
	if (window.total == 0) {
		slot.selected = 0;
		slot.first = 0;
		window.first = 0;
	} else if (slot.selected >= window.total) {
		slot.selected = window.total - 1;
	}
	++target.panels.revision;
	return true;
}

// Removes the last `name` layer from the keymap stack (never the base): a
// panel's layer may sit under a later panel's.
void drop_layer(lesh::leshper::keymap_stack& keymaps, std::string_view name) {
	if (name.empty())
		return;
	for (std::size_t i = keymaps.layers.size(); i > 1; --i) {
		if (std::string_view{keymaps.layers[i - 1]} == name) {
			keymaps.layers.erase(keymaps.layers.begin() + static_cast<std::ptrdiff_t>(i - 1));
			keymaps.clear_hold();
			return;
		}
	}
}

// Closes open panel `index`: its layer, the host's snapshot, its window, and
// focus back to the last focusable panel still open.
void close_panel_at(lesh_editor* editor, std::size_t index, bool accepted = false) {
	lesh::leshper::state& target = *editor->target;
	panel_set& set = target.panels;
	if (index >= set.open.size())
		return;
	panel_slot_state& slot = set.open[index];
	const panel_definition* def = definition_of(editor, slot);
	const bool was_focused = slot.focused;
	if (was_focused && def != nullptr)
		drop_layer(target.keymaps, def->config.keys);
	if (def != nullptr && source_of(*def, slot) != 0 && editor->registry->host != nullptr) {
		lesh::leshper::want_panel closing{};
		closing.computed_against = target.gen;
		closing.panel = slot.definition;
		closing.source = source_of(*def, slot);
		closing.view = slot.view;
		closing.closing = true;
		closing.accepted = accepted;
		closing.selected = slot.selected;
		lesh::leshper::panel_rows ignored{};
		(void)editor->registry->host->carry_out(closing, ignored);
	}
	set.windows[slot.window].begin();
	set.windows_used = static_cast<std::uint8_t>(set.windows_used & ~(1u << slot.window));
	set.open.erase(set.open.begin() + static_cast<std::ptrdiff_t>(index));
	if (was_focused) {
		for (std::size_t i = set.open.size(); i > 0; --i) {
			const panel_definition* other = definition_of(editor, set.open[i - 1]);
			if (other != nullptr && other->config.focusable) {
				set.open[i - 1].focused = true;
				break;
			}
		}
	}
	++set.revision;
}

// The index of `slot` in the open list.
std::size_t index_of(const panel_set& set, const panel_slot_state& slot) noexcept {
	return static_cast<std::size_t>(&slot - set.open.data());
}

// The column an accept takes: the first list node's `value_column`.
std::uint16_t value_column_of(const panel_definition& def, const panel_slot_state& slot) noexcept {
	if (slot.view >= def.views.size())
		return 0;
	for (const lesh::leshper::panel_node& node : def.views[slot.view].tree.nodes())
		if (node.kind == lesh::leshper::panel_component::list)
			return node.value_column;
	return 0;
}

// The selected row's cell `column`, or null.
const lesh::leshper::panel_cell* selected_cell(const lesh::leshper::state& target,
                                               const panel_slot_state& slot,
                                               std::size_t column) noexcept {
	const panel_window& window = target.panels.window_of(slot);
	if (slot.selected < window.first || slot.selected - window.first >= window.row_count())
		return nullptr;
	const lesh::leshper::panel_row& row = window.row(slot.selected - window.first);
	return row.header ? nullptr : window.cell(row, column);
}

// The query changed: back to the best row, and the window with it.
int32_t requery(lesh_editor* editor) {
	lesh::leshper::picker_state& picker = editor->target->picker;
	picker.selected = 0;
	picker.first = 0;
	if (!ask_picker(editor, false)) {
		close_picker(editor);
		return LESH_ERR_NOTFOUND;
	}
	return LESH_OK;
}

// --- The picker panels (ADR-0023 step 4, #381) -------------------------------
//
// `history` and `directories` are panels whose slot is `state::picker` and
// whose rows come through `want_picker`. While one is open it is modal and
// topmost, so every panel verb acts on it first, through these; the
// `lesh_picker_*` verbs are wrappers over the panel verbs.
//
// WRITTEN THROUGH TO THE STATE, the pager's reasoning: the picker is not in the
// undo history and dispatch reads the keymap stack back the instant the action
// returns. The one write that touches the buffer - the accept - stages, so it
// is one undo entry through the ordinary commit.

bool picker_open(const lesh_editor* editor) noexcept { return editor->target->picker.active; }

// Opens picker panel `definition` over `source` with its option set.
// `options` is the opening action's set; null is the definition's default.
int32_t open_picker_panel(lesh_editor* editor, std::uint32_t definition, std::uint32_t source,
                          const char* query, std::size_t length,
                          const lesh::leshper::panel_options* chosen = nullptr) {
	if (query == nullptr && length != 0)
		return LESH_ERR_INVAL;
	if (editor->registry == nullptr || editor->registry->host == nullptr)
		return LESH_ERR_NOTFOUND;
	panel_definition* def = editor->registry->panels.find(definition);
	const lesh::leshper::panel_options options =
		chosen != nullptr ? *chosen : def == nullptr ? lesh::leshper::panel_options{} : def->options;
	// THE HEADER'S HINTS, from the panel's keymap as it is now, so a key the
	// user rebound since is the key it names. Only for a set that draws them.
	if (def != nullptr && options.hints && editor->registry->keymaps != nullptr)
		if (const auto* map = editor->registry->keymaps->find(picker_keys(editor, definition)))
			lesh::leshper::derive_hints(*map, def->hints);
	close_picker(editor);
	// ONE MENU AT A TIME: a completion pager open under the picker would be a
	// second opaque layer the picker's Esc does not close.
	close_pager(editor);
	// The role names, so the loop draws the panel through the theme's pens.
	{
		const lesh::leshper::panel_definition* shown =
			editor->registry->panels.find(definition);
		intern_panel_roles(editor->registry,
		                   shown == nullptr ? lesh::leshper::ui_component::panel : shown->config.component);
	}

	lesh::leshper::picker_state& picker = editor->target->picker;
	picker.active = true;
	picker.definition = definition;
	picker.options = options;
	picker.source = source;
	picker.filter = options.filter;
	picker.query.assign(query == nullptr ? "" : query, length);
	picker.cursor = picker.query.size();
	picker.selected = 0;
	picker.first = 0;
	if (!ask_picker(editor, true)) {
		picker.end();
		return LESH_ERR_NOTFOUND;
	}
	editor->target->keymaps.push(picker_keys(editor, definition));
	return LESH_OK;
}

int32_t picker_edit(lesh_editor* editor, std::uint32_t op, const char* bytes, std::size_t length) {
	lesh::leshper::picker_state& picker = editor->target->picker;
	bool changed = false;
	const int32_t status = edit_query(picker.query, picker.cursor, op, bytes, length, changed);
	if (status != LESH_OK)
		return status;
	if (changed)
		return requery(editor);
	++picker.revision;
	return LESH_OK;
}

int32_t picker_move(lesh_editor* editor, std::int64_t by) {
	lesh::leshper::picker_state& picker = editor->target->picker;
	if (picker.total == 0 || by == 0)
		return LESH_OK;
	// A REVERSED LIST grows upward from the input (atuin's layout): Up - a
	// negative step - goes to an older row, which is up the screen.
	if (picker.options.reverse)
		by = by == INT64_MIN ? INT64_MAX : -by;
	// CLAMPED, not wrapped: the far end of a history is its oldest entry, and a
	// Down that wrapped to the top of a ten-thousand-line list would be a jump
	// nobody meant. atuin clamps too.
	const std::size_t last = picker.total - 1;
	std::size_t to = picker.selected;
	if (by > 0)
		to = static_cast<std::uint64_t>(by) >= last - to ? last : to + static_cast<std::size_t>(by);
	else
		to = static_cast<std::uint64_t>(-(by + 1)) + 1 >= to
		         ? 0
		         : to - (static_cast<std::size_t>(-(by + 1)) + 1);
	if (to == picker.selected)
		return LESH_OK;
	picker.selected = to;
	// INSIDE THE WINDOW IS A REPAINT, OUTSIDE IS A QUESTION: the host is asked
	// only when the selection scrolls the list.
	if (picker.selected_row() < picker.row_count) {
		++picker.revision;
		return LESH_OK;
	}
	if (!ask_picker(editor, false)) {
		close_picker(editor);
		return LESH_ERR_NOTFOUND;
	}
	return LESH_OK;
}

int32_t picker_cycle_filter(lesh_editor* editor) {
	++editor->target->picker.filter;   // the host wraps it into the source's range
	return requery(editor);
}

// THE WHOLE BUFFER, cursor at the end - where a recall lands (#253), and where
// atuin and fish leave it. The host is told WHICH match was taken as the
// picker closes, so a host that opened it for its own question (`zi`) has its
// answer.
int32_t picker_accept(lesh_editor* editor) {
	const lesh::leshper::picker_state& picker = editor->target->picker;
	const std::size_t row = picker.selected_row();
	if (row >= picker.row_count)
		return LESH_ERR_NOTFOUND;
	editor->staged.assign(picker.rows[row].text);
	editor->staged_cursor = editor->staged.size();
	editor->buffer_written = true;
	editor->cursor_written = true;
	close_picker(editor, true);
	return LESH_OK;
}

// --- The completion settings' two helpers (#371) ----------------------------

int32_t setting_answer(lesh::leshper::setting_status status) noexcept {
	switch (status) {
		case lesh::leshper::setting_status::ok: return LESH_OK;
		case lesh::leshper::setting_status::unknown_name: return LESH_ERR_NOTFOUND;
		case lesh::leshper::setting_status::bad_value: return LESH_ERR_INVAL;
	}
	return LESH_ERR_INVAL;
}

std::string_view view_of(const char* bytes, size_t length) noexcept {
	return bytes == nullptr ? std::string_view{} : std::string_view{bytes, length};
}
} // namespace

// ===========================================================================
// The ABI, implemented.
// ===========================================================================

extern "C" {

// --- Registration ----------------------------------------------------------

int32_t lesh_action_register(lesh_registry* registry, const char* name,
                             lesh_action_fn fn, void* userdata) {
	if (registry == nullptr || name == nullptr || fn == nullptr)
		return LESH_ERR_INVAL;
	const std::string_view given{name};
	// A dot name is minted by the registry and by nobody else: it is the
	// original, and an original you can overwrite is not one.
	if (!given.empty() && given[0] == '.')
		return LESH_ERR_REFUSED;
	if (!lesh::is_snake_case(given))
		return LESH_ERR_INVAL;

	// #101: re-sourcing an rc file replaces, idempotently.
	registry->actions.define(given, fn, userdata);
	return LESH_OK;
}

int32_t lesh_action_exists(lesh_registry* registry, const char* name, int32_t* out) {
	if (registry == nullptr || name == nullptr || out == nullptr)
		return LESH_ERR_INVAL;
	*out = registry->actions.find(std::string_view{name}) ? 1 : 0;
	return LESH_OK;
}

int32_t lesh_action_lookup(lesh_registry* registry, const char* name, lesh_action_fn* fn_out,
                           void** userdata_out) {
	if (registry == nullptr || name == nullptr || fn_out == nullptr || userdata_out == nullptr)
		return LESH_ERR_INVAL;
	const auto found = registry->actions.find(std::string_view{name});
	if (!found)
		return LESH_ERR_NOTFOUND;
	*fn_out = found->fn;
	*userdata_out = found->userdata;
	return LESH_OK;
}

int32_t lesh_action_unregister(lesh_registry* registry, const char* name) {
	if (registry == nullptr || name == nullptr)
		return LESH_ERR_INVAL;
	const std::string_view given{name};
	if (!given.empty() && given[0] == '.')
		return LESH_ERR_REFUSED;
	return registry->actions.remove(given) ? LESH_OK : LESH_ERR_NOTFOUND;
}

int32_t lesh_action_invoke(lesh_editor* editor, const char* name,
                           const lesh_invocation* invocation) {
	LESH_EDITOR_HANDLE(editor);
	if (name == nullptr || invocation == nullptr || editor->registry == nullptr)
		return LESH_ERR_INVAL;
	// #92's ceiling. A wrapper that delegates to the thing it wrapped is one
	// frame; a wrapper that delegates to itself is the bug this catches.
	constexpr int ceiling = 64;
	if (editor->depth >= ceiling)
		return LESH_ERR_RECURSION;

	const auto found = editor->registry->actions.find(std::string_view{name});
	if (!found)
		return LESH_ERR_NOTFOUND;

	// The SAME handle, so the callee stages into the caller's staging area: a
	// wrapper delegating to `.accept_line` is one undo entry and one generation
	// bump, not two.
	++editor->depth;
	const std::int32_t status = found->fn(editor, invocation, found->userdata);
	--editor->depth;
	return status;
}

int32_t lesh_reactor_register(lesh_registry* registry, const char* name,
                              uint32_t event_mask, lesh_reactor_fn fn, void* userdata) {
	if (registry == nullptr || name == nullptr || fn == nullptr)
		return LESH_ERR_INVAL;
	constexpr std::uint32_t known = LESH_EVENT_BUFFER_CHANGED | LESH_EVENT_CURSOR_MOVED
	                              | LESH_EVENT_SELECTION_CHANGED;
	if (event_mask == 0 || (event_mask & ~known) != 0)
		return LESH_ERR_INVAL;
	const std::string_view given{name};
	if (!given.empty() && given[0] == '.')
		return LESH_ERR_REFUSED;
	if (!lesh::is_snake_case(given))
		return LESH_ERR_INVAL;

	registry->reactors[given] = lesh_registry::reactor_entry{
		fn, userdata, event_mask, ++registry->reactor_registrations};
	++registry->reactors_generation;
	return LESH_OK;
}

int32_t lesh_reactor_priority(lesh_registry* registry, const char* name, uint64_t* out) {
	if (registry == nullptr || name == nullptr || out == nullptr)
		return LESH_ERR_INVAL;
	const auto found = registry->reactors.find(std::string_view{name});
	if (found == nullptr)
		return LESH_ERR_NOTFOUND;
	*out = found->priority;
	return LESH_OK;
}

int32_t lesh_reactor_restore(lesh_registry* registry, const char* name, uint32_t event_mask,
                             lesh_reactor_fn fn, void* userdata, uint64_t priority) {
	const int32_t rc = lesh_reactor_register(registry, name, event_mask, fn, userdata);
	if (rc != LESH_OK || priority == 0 || priority > registry->reactor_registrations)
		return rc;
	registry->reactors.find(std::string_view{name})->priority = priority;
	return LESH_OK;
}

int32_t lesh_reactor_unregister(lesh_registry* registry, const char* name) {
	if (registry == nullptr || name == nullptr)
		return LESH_ERR_INVAL;
	const auto found = registry->reactors.find(std::string_view{name});
	if (found == nullptr)
		return LESH_ERR_NOTFOUND;
	registry->reactors.erase(std::string_view{name});
	++registry->reactors_generation;
	return LESH_OK;
}

int32_t lesh_reactor_set_paint_priority(lesh_registry* registry, const char* name,
                                        int32_t paint_priority) {
	if (registry == nullptr || name == nullptr)
		return LESH_ERR_INVAL;
	const auto found = registry->reactors.find(std::string_view{name});
	if (found == nullptr)
		return LESH_ERR_NOTFOUND;
	if (found->paint_priority != paint_priority) {
		found->paint_priority = paint_priority;
		// A HOST'S CACHED TABLE carries the rank on to every batch, so the
		// change is news to it exactly as a registration is.
		++registry->reactors_generation;
	}
	return LESH_OK;
}

int32_t lesh_reactor_paint_priority(lesh_registry* registry, const char* name, int32_t* out) {
	if (registry == nullptr || name == nullptr || out == nullptr)
		return LESH_ERR_INVAL;
	const auto found = registry->reactors.find(std::string_view{name});
	if (found == nullptr)
		return LESH_ERR_NOTFOUND;
	*out = found->paint_priority;
	return LESH_OK;
}

int32_t lesh_reactor_wake(lesh_registry* registry, const char* name) {
	if (registry == nullptr || name == nullptr)
		return LESH_ERR_INVAL;
	const auto found = registry->reactors.find(std::string_view{name});
	if (found == nullptr)
		return LESH_ERR_NOTFOUND;
	// A FLAG AND A COUNTER, NOT A QUEUE (#424). Waking twice before the host
	// looks is one rerun, as two keystrokes before a compute are one compute.
	found->wake = true;
	++registry->reactor_wakes;
	return LESH_OK;
}

int32_t lesh_reactor_lookup(lesh_registry* registry, const char* name, lesh_reactor_fn* fn_out,
                            void** userdata_out, uint32_t* event_mask_out) {
	if (registry == nullptr || name == nullptr || fn_out == nullptr || userdata_out == nullptr
	    || event_mask_out == nullptr)
		return LESH_ERR_INVAL;
	const auto found = registry->reactors.find(std::string_view{name});
	if (found == nullptr)
		return LESH_ERR_NOTFOUND;
	*fn_out = found->fn;
	*userdata_out = found->userdata;
	*event_mask_out = found->event_mask;
	return LESH_OK;
}

int32_t lesh_reactor_exists(lesh_registry* registry, const char* name, int32_t* out) {
	if (registry == nullptr || name == nullptr || out == nullptr)
		return LESH_ERR_INVAL;
	*out = registry->reactors.find(std::string_view{name}) != nullptr ? 1 : 0;
	return LESH_OK;
}

// --- Styles ----------------------------------------------------------------


int32_t lesh_style_intern(lesh_registry* registry, const char* name, uint32_t* out) {
	if (registry == nullptr || name == nullptr || out == nullptr)
		return LESH_ERR_INVAL;
	const std::string_view given{name};
	if (given.empty())
		return LESH_ERR_INVAL;
	if (const std::uint16_t row = lesh::leshper::find_role(given); row != lesh::leshper::no_role_row) {
		*out = intern_role(registry, row);
		return LESH_OK;
	}
	// A name outside the catalogue (a plugin's): the table, scanned.
	for (std::size_t i = 1; i < registry->styles.size(); ++i) {
		if (registry->styles[i] == given) {
			*out = static_cast<std::uint32_t>(i);
			return LESH_OK;
		}
	}
	registry->styles.emplace_back(given);
	*out = static_cast<std::uint32_t>(registry->styles.size() - 1);
	return LESH_OK;
}

// A `LESH_COLOR_*` value as a colour, or false for a value outside the three
// ranges: the encoding is canonical, so one pen has one spelling and interning
// it twice finds the first.
static bool decode_pen_color(uint32_t value, lesh::leshper::color& out) noexcept {
	using lesh::leshper::color;
	if (value == LESH_COLOR_DEFAULT) {
		out = color::of_default();
		return true;
	}
	if ((value & ~0xFFu) == LESH_COLOR_INDEXED) {
		out = color::of_index(static_cast<std::uint8_t>(value));
		return true;
	}
	if ((value & ~0xFFFFFFu) == LESH_COLOR_RGB) {
		out = color::of_rgb(static_cast<std::uint8_t>(value >> 16), static_cast<std::uint8_t>(value >> 8),
		                    static_cast<std::uint8_t>(value));
		return true;
	}
	return false;
}

int32_t lesh_style_intern_pen(lesh_registry* registry, uint32_t fg, uint32_t bg, uint32_t attrs,
                              uint32_t* out) {
	using lesh::leshper::literal_pen;
	if (registry == nullptr || out == nullptr || attrs > 0x7Fu)
		return LESH_ERR_INVAL;
	lesh::leshper::style pen;
	if (!decode_pen_color(fg, pen.fg) || !decode_pen_color(bg, pen.bg))
		return LESH_ERR_INVAL;
	pen.attrs = static_cast<lesh::leshper::attribute>(attrs);
	for (const literal_pen& one : registry->literal_pens) {
		if (one.pen == pen) {
			*out = one.id;
			return LESH_OK;
		}
	}
	if (registry->literal_pens.size() >= lesh::leshper::kMaxLiteralPens)
		return LESH_ERR_REFUSED;
	const auto id = static_cast<std::uint32_t>(registry->styles.size());
	registry->styles.emplace_back();
	registry->literal_pens.push_back(literal_pen{id, pen});
	*out = id;
	return LESH_OK;
}

int32_t lesh_style_name(lesh_registry* registry, uint32_t style_id, char* out,
                        size_t capacity, size_t* length_out) {
	if (registry == nullptr)
		return LESH_ERR_INVAL;
	if (style_id == LESH_STYLE_NONE || style_id >= registry->styles.size()
	    || registry->styles[style_id].empty())
		return LESH_ERR_NOTFOUND;
	return copy_out(registry->styles[style_id], out, capacity, length_out);
}

// --- Timers (#128 decision 3, #129's `timer` topic) -------------------------

int32_t lesh_timer_start(lesh_registry* registry, uint64_t interval_ms, const char* action,
                         uint64_t* id_out) {
	if (registry == nullptr || action == nullptr || id_out == nullptr)
		return LESH_ERR_INVAL;
	// A zero interval is a busy loop with a name, and there is no reading of
	// "every zero milliseconds" that a caller wants and cannot get from the
	// ordinary turn.
	if (interval_ms == 0)
		return LESH_ERR_INVAL;

	const std::string_view given{action};
	if (!lesh::is_snake_case(given))
		return LESH_ERR_INVAL;

	// The name is NOT resolved here. A timer armed before its action is
	// registered is legal, and re-registering the action replaces what the timer
	// runs - the same late-binding rule a key follows.
	//
	// AND THE SCHEDULE IS NOT KEPT HERE EITHER (#168). What leaves is one
	// `arm_timer` effect carrying the whole declaration; the host puts a due
	// instant beside it and owns the table from then on. All this side keeps is
	// the id, so that stopping the same timer twice can still be told apart from
	// stopping a live one.
	const uint64_t id = ++registry->next_timer_id;
	registry->armed_timers.push_back(id);
	registry->pending.push_back(lesh::leshper::arm_timer{
		id, interval_ms, lesh::leshper::intern_timer_action(*registry, given)});
	*id_out = id;
	return LESH_OK;
}

int32_t lesh_timer_stop(lesh_registry* registry, uint64_t id) {
	if (registry == nullptr)
		return LESH_ERR_INVAL;
	for (auto it = registry->armed_timers.begin(); it != registry->armed_timers.end(); ++it) {
		if (*it != id)
			continue;
		registry->armed_timers.erase(it);
		registry->pending.push_back(lesh::leshper::disarm_timer{id});
		return LESH_OK;
	}
	// Reported rather than silently accepted: stopping a timer twice means the
	// caller has lost track of an id, and an id it has lost track of may now
	// belong to somebody else's timer.
	return LESH_ERR_NOTFOUND;
}

// --- Editor state ----------------------------------------------------------

int32_t lesh_buffer_length(lesh_editor* editor, size_t* out) {
	LESH_EDITOR_HANDLE(editor);
	if (out == nullptr)
		return LESH_ERR_INVAL;
	*out = editor->staged.size();
	return LESH_OK;
}

int32_t lesh_buffer_get(lesh_editor* editor, char* out, size_t capacity, size_t* length_out) {
	LESH_EDITOR_HANDLE(editor);
	return copy_out(editor->staged, out, capacity, length_out);
}

int32_t lesh_buffer_read(lesh_editor* editor, size_t from, size_t to, char* out,
                         size_t capacity, size_t* length_out) {
	LESH_EDITOR_HANDLE(editor);
	const std::string_view text{editor->staged};
	const std::size_t begin = clamp_into(text, from);
	const std::size_t end = clamp_into(text, to);
	if (end <= begin)
		return copy_out({}, out, capacity, length_out);
	return copy_out(text.substr(begin, end - begin), out, capacity, length_out);
}

int32_t lesh_buffer_replace(lesh_editor* editor, size_t from, size_t to,
                            const char* bytes, size_t length) {
	LESH_EDITOR_HANDLE(editor);
	if (bytes == nullptr && length != 0)
		return LESH_ERR_INVAL;

	// Clamp, then snap outward. A binding hands us byte offsets it got from
	// somewhere - a regex match, a variable a user typed into - and the ABI's
	// promise is that no such offset can leave a grapheme cluster in halves.
	const std::string_view text{editor->staged};
	std::size_t begin = clamp_into(text, from);
	std::size_t end = clamp_into(text, to);
	if (end < begin)
		std::swap(begin, end);
	begin = snap_back(text, begin);
	end = snap_forward(text, end);

	// Text put in at the cursor, whichever action does it (#507).
	if (begin == end && length != 0 && begin == editor->staged_cursor)
		(void)lesh_name_blank(editor);
	editor->staged.replace(begin, end - begin, bytes == nullptr ? "" : bytes, length);
	editor->buffer_written = true;
	// The cursor follows the edit to where the replacement ends, which is what
	// every one of the ten built-ins wants and what `apply_edit` already does on
	// the enum path. An action that wants it elsewhere says so afterwards.
	editor->staged_cursor = begin + length;
	editor->cursor_written = true;
	return LESH_OK;
}

int32_t lesh_buffer_set(lesh_editor* editor, const char* bytes, size_t length) {
	LESH_EDITOR_HANDLE(editor);
	if (bytes == nullptr && length != 0)
		return LESH_ERR_INVAL;
	editor->staged.assign(bytes == nullptr ? "" : bytes, length);
	editor->buffer_written = true;
	// Deliberately NOT moved: `$BUFFER=...` in the lesh binding replaces the
	// text and leaves `$CURSOR` where the user put it. It clamps and snaps at
	// commit like every other position.
	return LESH_OK;
}

int32_t lesh_cursor_get(lesh_editor* editor, size_t* out) {
	LESH_EDITOR_HANDLE(editor);
	if (out == nullptr)
		return LESH_ERR_INVAL;
	*out = editor->staged_cursor;
	return LESH_OK;
}

int32_t lesh_cursor_set(lesh_editor* editor, size_t offset) {
	LESH_EDITOR_HANDLE(editor);
	editor->staged_cursor = offset;
	editor->cursor_written = true;
	return LESH_OK;
}

// The selection, backed for real (#96, spec §6.3).
//
// Singular, and staying singular until multi-cursor arrives as ADDITIVE plural
// functions - #96 decision 5 and #93's growth rule, in the same breath.
//
// The region the getter reports is the derived one, `[min(anchor, head),
// max(anchor, head))`, over the STAGED anchor and the STAGED cursor: an action
// that has moved the cursor is looking at the selection its own motion made,
// which is the whole of what a helix-mode motion needs to see.
int32_t lesh_selection_get(lesh_editor* editor, size_t* start_out, size_t* end_out,
                           int32_t* active_out) {
	LESH_EDITOR_HANDLE(editor);
	if (start_out == nullptr || end_out == nullptr || active_out == nullptr)
		return LESH_ERR_INVAL;
	const std::string_view text{editor->staged};
	const std::size_t anchor = snap_back(text, editor->staged_anchor);
	const std::size_t head = snap_back(text, editor->staged_cursor);
	// Reported whether or not the region is live, because the anchor outlives
	// deactivation (emacs's mark) and a binding asking where the mark is deserves
	// an answer. The flag is the separate question, and it is the one that says
	// whether the range means anything.
	*start_out = anchor < head ? anchor : head;
	*end_out = anchor < head ? head : anchor;
	*active_out = editor->staged_selection_active ? 1 : 0;
	return LESH_OK;
}

// Sets the region to `[start, end)` and activates it. The head lands on `end`,
// because the head IS the cursor - there is nowhere else for it to go, and a
// setter that left the cursor behind would leave the state describing a
// different region than the one it was just handed.
//
// `start > end` is not an error and is not swapped: the pair is a direction, and
// a backward selection (helix's, vi's `o`-flipped one) is the reason the model
// stores an anchor and a head rather than a sorted pair. The derived range comes
// out sorted either way.
//
// Both endpoints clamp and snap BACK to a cluster start, not outward the way
// lesh_buffer_replace snaps: a selection endpoint is a cursor-like position that
// rests on a cluster, where a replacement's range must swallow whole clusters.
int32_t lesh_selection_set(lesh_editor* editor, size_t start, size_t end) {
	LESH_EDITOR_HANDLE(editor);
	const std::string_view text{editor->staged};
	editor->staged_anchor = snap_back(text, start);
	editor->staged_cursor = snap_back(text, end);
	editor->staged_selection_active = true;
	editor->selection_written = true;
	editor->cursor_written = true;
	return LESH_OK;
}

// Deactivates the region and KEEPS the anchor, which is what state::
// drop_selection does and for the reason it gives: emacs's mark survives
// `deactivate-mark`. A binding that wants the mark moved says where.
int32_t lesh_selection_clear(lesh_editor* editor) {
	LESH_EDITOR_HANDLE(editor);
	editor->staged_selection_active = false;
	editor->selection_written = true;
	return LESH_OK;
}

int32_t lesh_generation(lesh_editor* editor, uint64_t* out) {
	LESH_EDITOR_HANDLE(editor);
	if (out == nullptr)
		return LESH_ERR_INVAL;
	*out = editor->target->gen.value();
	return LESH_OK;
}

int32_t lesh_position_move(lesh_editor* editor, size_t from, lesh_motion motion, size_t* out) {
	LESH_EDITOR_HANDLE(editor);
	if (out == nullptr)
		return LESH_ERR_INVAL;
	const std::string_view text{editor->staged};
	const std::size_t at = clamp_into(text, from);
	switch (motion) {
	case LESH_MOTION_PREV_CLUSTER:
		*out = lesh::grapheme::prev_boundary(text, at);
		return LESH_OK;
	case LESH_MOTION_NEXT_CLUSTER:
		*out = lesh::grapheme::next_boundary(text, at);
		return LESH_OK;
	case LESH_MOTION_LINE_START:
		*out = line_start_of(text, at);
		return LESH_OK;
	case LESH_MOTION_LINE_END:
		*out = line_end_of(text, at);
		return LESH_OK;
	case LESH_MOTION_PREV_WORD:
		*out = prev_word_of(text, at);
		return LESH_OK;
	case LESH_MOTION_NEXT_WORD:
		*out = next_word_of(text, at);
		return LESH_OK;
	case LESH_MOTION_BUFFER_START:
		*out = 0;
		return LESH_OK;
	case LESH_MOTION_BUFFER_END:
		*out = text.size();
		return LESH_OK;
	case LESH_MOTION_LINE_FIRST_NONBLANK:
		*out = first_nonblank_of(text, at);
		return LESH_OK;
	case LESH_MOTION_LINE_UP:
		*out = line_up_of(text, at);
		return LESH_OK;
	case LESH_MOTION_LINE_DOWN:
		*out = line_down_of(text, at);
		return LESH_OK;
	case LESH_MOTION_WORD_START_NEXT:
		*out = word_start_next(text, at, false);
		return LESH_OK;
	case LESH_MOTION_WORD_START_PREV:
		*out = word_start_prev(text, at, false);
		return LESH_OK;
	case LESH_MOTION_WORD_END_NEXT:
		*out = word_end_next(text, at, false);
		return LESH_OK;
	case LESH_MOTION_BLANK_WORD_START_NEXT:
		*out = word_start_next(text, at, true);
		return LESH_OK;
	case LESH_MOTION_BLANK_WORD_START_PREV:
		*out = word_start_prev(text, at, true);
		return LESH_OK;
	case LESH_MOTION_BLANK_WORD_END_NEXT:
		*out = word_end_next(text, at, true);
		return LESH_OK;
	case LESH_MOTION_SHELL_WORD_PREV:
		*out = shell_word_prev(text, at, word_chars_of(*editor));
		return LESH_OK;
	case LESH_MOTION_SHELL_WORD_END_NEXT:
		*out = shell_word_end_next(text, at, word_chars_of(*editor));
		return LESH_OK;
	}
	return LESH_ERR_INVAL;  // an enumerator from a newer header than this build
}

// --- The delimiter pair (#99 answer 2), over the staged text ----------------

int32_t lesh_match_pair(lesh_editor* editor, size_t at, uint32_t open, uint32_t close,
                        size_t* start_out, size_t* end_out) {
	LESH_EDITOR_HANDLE(editor);
	if (start_out == nullptr || end_out == nullptr)
		return LESH_ERR_INVAL;
	// ASCII only, and refused rather than guessed at: a multi-byte pair - the
	// typographic quotes, the CJK brackets - is a question no consumer has asked,
	// and answering it wrongly now would fix the wrong answer in place.
	if (open == 0 || open > 0x7F || close == 0 || close > 0x7F)
		return LESH_ERR_INVAL;
	std::size_t begin = 0;
	std::size_t end = 0;
	if (!match_pair_in(editor->staged, at, static_cast<char>(open), static_cast<char>(close),
	                   begin, end))
		return LESH_ERR_NOTFOUND;
	*start_out = begin;
	*end_out = end;
	return LESH_OK;
}

int32_t lesh_span_at(lesh_editor* editor, size_t at, lesh_span which,
                     size_t* start_out, size_t* end_out) {
	LESH_EDITOR_HANDLE(editor);
	if (start_out == nullptr || end_out == nullptr)
		return LESH_ERR_INVAL;
	bool big = false;
	switch (which) {
	case LESH_SPAN_WORD:
		big = false;
		break;
	case LESH_SPAN_BLANK_WORD:
		big = true;
		break;
	case LESH_SPAN_SHELL_WORD: {
		const std::string_view text{editor->staged};
		const word_table& chars = word_chars_of(*editor);
		const std::size_t p = snap_back(text, at);
		*start_out = p;
		*end_out = p;
		if (p >= text.size() || !shell_word_at(text, p, chars))
			return LESH_OK;
		*start_out = shell_word_prev(text, lesh::grapheme::next_boundary(text, p), chars);
		*end_out = shell_word_end_next(text, p, chars);
		return LESH_OK;
	}
	default:
		return LESH_ERR_INVAL;   // an enumerator from a newer header than this build
	}
	const std::string_view text{editor->staged};
	std::size_t p = snap_back(text, at);
	if (p >= text.size()) {
		*start_out = text.size();
		*end_out = text.size();
		return LESH_OK;
	}
	const char_class here = class_of(text[p], big);
	std::size_t begin = p;
	while (begin > 0) {
		const std::size_t back = lesh::grapheme::prev_boundary(text, begin);
		if (class_of(text[back], big) != here)
			break;
		begin = back;
	}
	std::size_t end = p;
	while (end < text.size() && class_of(text[end], big) == here)
		end = lesh::grapheme::next_boundary(text, end);
	*start_out = begin;
	*end_out = end;
	return LESH_OK;
}

// --- Loop outcomes ---------------------------------------------------------

namespace {

std::int32_t request_outcome(lesh_editor* editor, loop_outcome which, std::int32_t status) {
	editor->outcome = static_cast<std::uint8_t>(which);
	editor->exit_status = status;
	return LESH_OK;
}

} // namespace

int32_t lesh_accept_line(lesh_editor* editor) {
	LESH_EDITOR_HANDLE(editor);
	return request_outcome(editor, loop_outcome::accept_line, 0);
}

int32_t lesh_cancel_line(lesh_editor* editor) {
	LESH_EDITOR_HANDLE(editor);
	return request_outcome(editor, loop_outcome::cancel_line, 0);
}

int32_t lesh_exit(lesh_editor* editor, int32_t status) {
	LESH_EDITOR_HANDLE(editor);
	return request_outcome(editor, loop_outcome::exit, status);
}

int32_t lesh_recursive_edit(lesh_editor* editor) {
	LESH_EDITOR_HANDLE(editor);
	return request_outcome(editor, loop_outcome::recursive_edit, 0);
}

int32_t lesh_run_shell_function(lesh_editor* editor, const char* name) {
	LESH_EDITOR_HANDLE(editor);
	if (name == nullptr || name[0] == '\0')
		return LESH_ERR_INVAL;
	editor->shell_function.assign(name);
	return request_outcome(editor, loop_outcome::run_shell_function, 0);
}

int32_t lesh_undo(lesh_editor* editor) {
	LESH_EDITOR_HANDLE(editor);
	// History movement is not a staged write, and mixing the two in one call is
	// not a thing the history can mean: undo restores the buffer to a state the
	// staged edits were never applied to.
	if (editor->buffer_written)
		return LESH_ERR_REFUSED;
	lesh::leshper::state& target = *editor->target;
	if (target.undo_one()) {
		target.gen.bump();
		editor->staged.assign(target.buffer.text());
		editor->staged_cursor = target.cursor.byte_offset();
		editor->cursor_written = false;
		// The staging area is re-synced from the state history just restored,
		// selection included: an action that undoes and then reads the selection
		// must see the one that came back, not the one it started the call with.
		editor->staged_anchor = target.selection_anchor().byte_offset();
		editor->staged_selection_active = target.selection_active();
		editor->selection_written = false;
	}
	return LESH_OK;  // nothing to undo is not an error
}

int32_t lesh_redo(lesh_editor* editor) {
	LESH_EDITOR_HANDLE(editor);
	if (editor->buffer_written)
		return LESH_ERR_REFUSED;
	lesh::leshper::state& target = *editor->target;
	if (target.redo_one()) {
		target.gen.bump();
		editor->staged.assign(target.buffer.text());
		editor->staged_cursor = target.cursor.byte_offset();
		editor->cursor_written = false;
		editor->staged_anchor = target.selection_anchor().byte_offset();
		editor->staged_selection_active = target.selection_active();
		editor->selection_written = false;
	}
	return LESH_OK;
}

int32_t lesh_push_input(lesh_editor* editor, const char* bytes, size_t length) {
	LESH_EDITOR_HANDLE(editor);
	if (bytes == nullptr && length != 0)
		return LESH_ERR_INVAL;
	editor->pushed_input.append(bytes == nullptr ? "" : bytes, length);
	return LESH_OK;
}

int32_t lesh_push_running_keys(lesh_editor* editor) {
	LESH_EDITOR_HANDLE(editor);
	lesh_registry* const registry = editor->registry;
	if (registry == nullptr || registry->running_keys.empty())
		return LESH_ERR_NOTFOUND;
	registry->pending.push_back(
		lesh::leshper::type_again{lesh::tl::small_string{registry->running_keys}});
	return LESH_OK;
}

// --- Modes, the keymap stack, and the operator slot (#119) ------------------
//
// WRITTEN THROUGH TO THE STATE, not staged. See the note in abi.h: a mode is
// not in the undo history, and dispatch has to be able to read the stack back
// the instant the action returns to decide whether an operator is now pending.

int32_t lesh_mode_get(lesh_editor* editor, char* out, size_t capacity, size_t* length_out) {
	LESH_EDITOR_HANDLE(editor);
	return copy_out(editor->target->keymaps.mode(), out, capacity, length_out);
}

int32_t lesh_mode_set(lesh_editor* editor, const char* name) {
	LESH_EDITOR_HANDLE(editor);
	if (name == nullptr || *name == '\0')
		return LESH_ERR_INVAL;
	// A name no keymap has is ACCEPTED. `bind` may create it later, and a mode
	// naming a table that does not exist dispatches to nothing - which
	// resolve_keys already survives, skipping the layer rather than failing.
	editor->target->keymaps.set_mode(std::string_view{name});
	return LESH_OK;
}

int32_t lesh_keymap_push(lesh_editor* editor, const char* name) {
	LESH_EDITOR_HANDLE(editor);
	if (name == nullptr || *name == '\0')
		return LESH_ERR_INVAL;
	editor->target->keymaps.push(std::string_view{name});
	return LESH_OK;
}

int32_t lesh_keymap_pop(lesh_editor* editor) {
	LESH_EDITOR_HANDLE(editor);
	// Refused rather than silently ignored at the base: a mode is not something
	// one can pop out of, and an action that thinks it popped one has lost track
	// of its own pushes.
	return editor->target->keymaps.pop() ? LESH_OK : LESH_ERR_REFUSED;
}

int32_t lesh_pending_operator_get(lesh_editor* editor, char* out, size_t capacity,
                                  size_t* length_out) {
	LESH_EDITOR_HANDLE(editor);
	return copy_out(editor->target->keymaps.pending_operator, out, capacity, length_out);
}

int32_t lesh_pending_operator_set(lesh_editor* editor, const char* action) {
	LESH_EDITOR_HANDLE(editor);
	if (action == nullptr || *action == '\0') {
		editor->target->keymaps.pending_operator.clear();
		return LESH_OK;
	}
	if (!lesh::is_snake_case(std::string_view{action}))
		return LESH_ERR_INVAL;
	editor->target->keymaps.pending_operator.assign(action);
	return LESH_OK;
}

// --- The pending numeric argument (#119) ------------------------------------

int32_t lesh_numeric_argument_set(lesh_editor* editor, int64_t value) {
	LESH_EDITOR_HANDLE(editor);
	editor->target->keymaps.pending_count = value;
	editor->target->keymaps.has_pending_count = true;
	return LESH_OK;
}

int32_t lesh_numeric_argument_clear(lesh_editor* editor) {
	LESH_EDITOR_HANDLE(editor);
	editor->target->keymaps.clear_count();
	return LESH_OK;
}

// --- The kill store (#99 answer 3) ------------------------------------------
//
// Straight to the state, like the mode and for a related reason: a kill is not
// a buffer write and has no diff to commit. The DELETION that accompanies it is
// an ordinary staged write and commits with everything else, so `dw` is still
// one undo entry - undoing it puts the text back in the buffer and deliberately
// leaves the register holding it, which is what every editor with a register
// does and what makes `u` then `p` a way to duplicate a word.

int32_t lesh_kill_set(lesh_editor* editor, const char* key, const char* bytes,
                      size_t length, uint32_t flags) {
	LESH_EDITOR_HANDLE(editor);
	if (bytes == nullptr && length != 0)
		return LESH_ERR_INVAL;
	constexpr std::uint32_t known = LESH_KILL_LINEWISE;
	if ((flags & ~known) != 0)
		return LESH_ERR_INVAL;
	editor->target->kills.put(key == nullptr ? lesh::leshper::kill_store::unnamed
	                                         : std::string_view{key},
	                          std::string_view{bytes == nullptr ? "" : bytes, length}, flags);
	return LESH_OK;
}

int32_t lesh_kill_get(lesh_editor* editor, const char* key, char* out, size_t capacity,
                      size_t* length_out, uint32_t* flags_out) {
	LESH_EDITOR_HANDLE(editor);
	const auto* entry = editor->target->kills.get(
		key == nullptr ? lesh::leshper::kill_store::unnamed : std::string_view{key});
	if (entry == nullptr)
		return LESH_ERR_NOTFOUND;
	if (flags_out != nullptr)
		*flags_out = entry->flags;
	return copy_out(entry->text, out, capacity, length_out);
}

// --- The last change, for `.` (#99 answer 4) --------------------------------

int32_t lesh_last_change_keys(lesh_editor* editor, char* out, size_t capacity,
                              size_t* length_out) {
	LESH_EDITOR_HANDLE(editor);
	const lesh::leshper::change_replay& record = editor->target->repeat;
	if (!record.recorded())
		return LESH_ERR_NOTFOUND;
	return copy_out(record.keys, out, capacity, length_out);
}

int32_t lesh_last_change_replayable(lesh_editor* editor, int32_t* out) {
	LESH_EDITOR_HANDLE(editor);
	if (out == nullptr)
		return LESH_ERR_INVAL;
	const lesh::leshper::state& target = *editor->target;
	*out = target.repeat.replayable(target.keymaps.mode()) ? 1 : 0;
	return LESH_OK;
}

// --- The request token -----------------------------------------------------

int32_t lesh_request_buffer_length(const lesh_request* request, size_t* out) {
	LESH_REQUEST_HANDLE(request);
	if (out == nullptr)
		return LESH_ERR_INVAL;
	*out = request->buffer.size();
	return LESH_OK;
}

int32_t lesh_request_buffer(const lesh_request* request, char* out, size_t capacity,
                            size_t* length_out) {
	LESH_REQUEST_HANDLE(request);
	return copy_out(request->buffer, out, capacity, length_out);
}

int32_t lesh_request_cursor(const lesh_request* request, size_t* out) {
	LESH_REQUEST_HANDLE(request);
	if (out == nullptr)
		return LESH_ERR_INVAL;
	*out = request->cursor;
	return LESH_OK;
}

int32_t lesh_request_selection(const lesh_request* request, size_t* start_out,
                               size_t* end_out, int32_t* active_out) {
	LESH_REQUEST_HANDLE(request);
	if (start_out == nullptr || end_out == nullptr || active_out == nullptr)
		return LESH_ERR_INVAL;
	*start_out = request->selection_start;
	*end_out = request->selection_end;
	*active_out = request->selection_active ? 1 : 0;
	return LESH_OK;
}

int32_t lesh_request_generation(const lesh_request* request, uint64_t* out) {
	LESH_REQUEST_HANDLE(request);
	if (out == nullptr)
		return LESH_ERR_INVAL;
	*out = request->computed_against.value();
	return LESH_OK;
}

int32_t lesh_request_event_kind(const lesh_request* request, uint32_t* out) {
	LESH_REQUEST_HANDLE(request);
	if (out == nullptr)
		return LESH_ERR_INVAL;
	*out = request->event_kind;
	return LESH_OK;
}

int32_t lesh_request_tick(const lesh_request* request, uint64_t* out) {
	LESH_REQUEST_HANDLE(request);
	if (out == nullptr)
		return LESH_ERR_INVAL;
	*out = request->tick;
	return LESH_OK;
}

int32_t lesh_request_wake_in(lesh_request* request, uint64_t ticks) {
	LESH_REQUEST_HANDLE(request);
	// ZERO IS THE NEXT TICK (`lesh_prompt_wake_in`'s rule), so the stored value
	// is never zero for a request that was made, and zero stays "none".
	const std::uint64_t asked = ticks == 0 ? 1 : ticks;
	if (request->wake_in != nullptr && (*request->wake_in == 0 || asked < *request->wake_in))
		*request->wake_in = asked;
	return LESH_OK;
}

int32_t lesh_request_superseded(const lesh_request* request, int32_t* out) {
	LESH_REQUEST_HANDLE(request);
	if (out == nullptr)
		return LESH_ERR_INVAL;
	// THE POLL IS ALSO THE YIELD (#202). See `lesh_request::cooperate` for why
	// this hangs off the cancellation poll rather than off a verb of its own, and
	// why it runs BEFORE the flag is read: the host may dispatch a keystroke while
	// this call is suspended, and that keystroke is what sets the flag. Null - a
	// reactor running on the host's own stack - and the load below is the whole
	// function, exactly as it was.
	if (request->cooperate != nullptr)
		request->cooperate(request->cooperate_userdata);
	*out = request->superseded != nullptr
	       && request->superseded->load(std::memory_order_relaxed) ? 1 : 0;
	return LESH_OK;
}

int32_t lesh_request_command_kind(const lesh_request* request, const char* name,
                                  size_t length, uint32_t* out) {
	LESH_REQUEST_HANDLE(request);
	if (out == nullptr || (name == nullptr && length != 0))
		return LESH_ERR_INVAL;
	*out = LESH_COMMAND_UNKNOWN;
	if (length == 0)
		return LESH_OK;

	const std::string_view given{name, length};
	// A NUL inside the name would truncate the candidate the host hands to
	// stat(2), and a truncated name is a different name. The buffer is bytes and
	// may contain one, so this is a real input and not a theoretical one; refusing
	// it here rather than at the door means every host is spared the check.
	if (given.find('\0') != std::string_view::npos)
		return LESH_OK;

	if (memo_find(request->command_kinds, given, *out))
		return LESH_OK;

	// No host attached: LESH_COMMAND_UNKNOWN, already in `*out`, and memoized so
	// a line full of names costs one miss each rather than one miss each twice.
	// The documented fallback that used to live here - empty tables and the
	// process environment's `$PATH` - is `ui::environment_knowledge`'s, behind
	// `host::classify_command`, where the `$PATH` sweep it needs now lives too.
	if (request->host != nullptr) {
		bool known = true;
		if (request->at_once) {
			known = request->host->classify_command_at_once(given, *out);
		} else {
			*out = request->host->classify_command(given);
			known = *out != lesh::leshper::host::k_not_known;
		}
		if (!known) {
			*out = LESH_COMMAND_UNKNOWN;
			return LESH_ERR_REFUSED;
		}
	}
	memo_store(request->command_kinds, given, *out);
	return LESH_OK;
}

int32_t lesh_emit_span(lesh_request* request, size_t start, size_t end, uint32_t style_id) {
	LESH_REQUEST_HANDLE(request);
	if (request->spans == nullptr)
		return LESH_ERR_INVAL;
	const std::string_view text{request->buffer};
	std::size_t begin = clamp_into(text, start);
	std::size_t stop = clamp_into(text, end);
	if (stop < begin)
		std::swap(begin, stop);
	// Copied at the call site, into storage the loop owns: the worker's arena
	// dies with the request (#90) and nothing it allocated is retained.
	request->spans->push_back(decoration_span{begin, stop, style_id});
	return LESH_OK;
}

int32_t lesh_emit_virtual_text(lesh_request* request, size_t at, const char* bytes,
                               size_t length) {
	LESH_REQUEST_HANDLE(request);
	if (request->texts == nullptr)
		return LESH_ERR_INVAL;
	if (bytes == nullptr && length != 0)
		return LESH_ERR_INVAL;
	request->texts->push_back(
		virtual_text{clamp_into(request->buffer, at),
		             lesh::tl::small_string(bytes == nullptr ? "" : bytes, length)});
	return LESH_OK;
}

int32_t lesh_emit_virtual_text_styled(lesh_request* request, size_t at, const char* bytes,
                                      size_t length, uint32_t style_id) {
	LESH_REQUEST_HANDLE(request);
	if (request->texts == nullptr)
		return LESH_ERR_INVAL;
	if (bytes == nullptr && length != 0)
		return LESH_ERR_INVAL;
	// An id nobody interned is not refused. The registry is the loop's and this
	// runs on a worker, which has no business looking it up; a batch carrying a
	// nonsense id renders unstyled, which is the same failure an unthemed name
	// already has.
	request->texts->push_back(
		virtual_text{clamp_into(request->buffer, at),
	                 lesh::tl::small_string(bytes == nullptr ? "" : bytes, length), style_id});
	return LESH_OK;
}

int32_t lesh_emit_overlay(lesh_request* request, size_t anchor_byte, const char* text,
                          size_t length, uint32_t style_id) {
	LESH_REQUEST_HANDLE(request);
	if (request->overlay == nullptr)
		return LESH_ERR_INVAL;
	if (text == nullptr && length != 0)
		return LESH_ERR_INVAL;
	// ONE PER REQUEST, the last call winning: `assign` over what an earlier
	// call wrote, which also reuses the capacity the batch's string came with -
	// the string the previous keystroke's overlay grew.
	lesh::leshper::overlay_decoration& into = *request->overlay;
	into.anchor = clamp_into(request->buffer, anchor_byte);
	into.text.assign(text == nullptr ? "" : text, length);
	into.style_id = style_id;
	// What the request was computed against, so the state can tell a current
	// box from one the buffer or the cursor has moved past (`visible_overlay`).
	into.generation = request->computed_against.value();
	into.cursor = request->cursor;
	return LESH_OK;
}

int32_t lesh_propose(lesh_request* request, uint32_t kind, const char* bytes, size_t length) {
	LESH_REQUEST_HANDLE(request);
	if (request->proposals == nullptr)
		return LESH_ERR_INVAL;
	if (bytes == nullptr && length != 0)
		return LESH_ERR_INVAL;
	if (kind != LESH_PROPOSAL_AUTOSUGGESTION && kind != LESH_PROPOSAL_COMPLETION &&
	    kind != LESH_PROPOSAL_HISTORY_MATCH)
		return LESH_ERR_INVAL;
	request->proposals->push_back(
		proposal{kind, lesh::tl::small_string(bytes == nullptr ? "" : bytes, length)});
	return LESH_OK;
}

// --- Proposals, from the action side (#133, F-25) --------------------------

int32_t lesh_proposal_read(lesh_editor* editor, uint32_t kind, size_t index, char* out,
                           size_t capacity, size_t* length_out) {
	LESH_EDITOR_HANDLE(editor);
	if (length_out == nullptr)
		return LESH_ERR_INVAL;
	*length_out = 0;
	// WHAT IS ON SCREEN, reached through the handle's own `target` (#144). The
	// walk - emission order across the applied batches, and within one batch the
	// order the reactor proposed in - is `applied_proposals::find`, so the rule
	// abi.h documents has one implementation and the pager's 0, 1, 2 and the
	// autosuggester's single candidate at 0 come out of the same code.
	// A suggestion an open list hides is not on it (#492), until the next frame.
	if (kind == LESH_PROPOSAL_AUTOSUGGESTION && editor->target->suggestion_hidden)
		return LESH_ERR_NOTFOUND;
	const proposal* const found = editor->target->proposals.find(kind, index);
	if (found == nullptr)
		return LESH_ERR_NOTFOUND;
	return copy_out(found->bytes, out, capacity, length_out);
}

// --- Completion, from the action side (#139, F-28/F-30) --------------------

namespace {

int32_t ask_for_completion(lesh_editor* editor, size_t* count_out,
                           lesh::leshper::want_completion::patience waits) {
	*count_out = 0;
	editor->completion = lesh::leshper::completion_candidates{};
	editor->completion_ran = false;
	if (editor->registry == nullptr || editor->registry->host == nullptr)
		return LESH_ERR_NOTFOUND;

	// THE STAGED BUFFER, not the target's. An action may have edited before it
	// asked - a `complete_word` bound after an `end_of_line`, or a vi operator
	// that pushed a key - and completing text the user can no longer see would be
	// the class of bug staging exists to prevent. The staging area is what
	// `lesh_position_move` reads too, for exactly this reason (#133).
	//
	// BORROWED INTO THE EFFECT and not copied: `staged` is alive for the whole of
	// this call, which is the whole of the round trip (#168 Phase B, effect.h).
	lesh::leshper::want_completion asked;
	asked.computed_against =
		editor->target != nullptr ? editor->target->gen : lesh::leshper::generation{};
	asked.buffer = editor->staged.data();
	asked.length = editor->staged.size();
	asked.cursor = editor->staged_cursor;
	asked.settings = &editor->registry->completion;
	asked.automatic = editor->automatic && !editor->by_key;
	asked.follows = editor->automatic;
	asked.held = editor->automatic && editor->registry->popup_from_held;
	asked.open = editor->target != nullptr && editor->target->pager.open;
	asked.waits = waits;
	asked.popup = editor->automatic ? true
	              : editor->target != nullptr && editor->target->pager.forced_menu != 0
	                  ? editor->target->pager.forced_menu - 1
	                        == static_cast<std::uint8_t>(lesh::leshper::complete_menu::popup)
	                  : editor->registry->completion.menu == lesh::leshper::complete_menu::popup;

	// CARRIED OUT WHERE IT IS RAISED. Every other effect leaves on the vector
	// `step` returns and is performed by the driver afterwards; this one cannot
	// be, because the count below is read back inside the same ABI call. So the
	// host performs it through the door it is holding - which is the same object,
	// the same value types and the same generation as the deferred path would
	// use, and is why moving completion to a worker later is a change to
	// `editor_host` rather than to `complete_word`.
	if (!editor->registry->host->carry_out(asked, editor->completion))
		return LESH_ERR_NOTFOUND;
	editor->completion_ran = true;
	*count_out = editor->completion.count;
	return LESH_OK;
}

} // namespace

int32_t lesh_complete(lesh_editor* editor, size_t* count_out) {
	LESH_EDITOR_HANDLE(editor);
	if (count_out == nullptr)
		return LESH_ERR_INVAL;
	return ask_for_completion(editor, count_out, lesh::leshper::want_completion::patience::none);
}

int32_t lesh_complete_or_wait(lesh_editor* editor, size_t* count_out, const char* action,
                              int32_t* waiting_out) {
	LESH_EDITOR_HANDLE(editor);
	if (count_out == nullptr || action == nullptr || waiting_out == nullptr)
		return LESH_ERR_INVAL;
	*waiting_out = 0;
	using patience = lesh::leshper::want_completion::patience;
	lesh_registry* const reg = editor->registry;
	const int32_t status = ask_for_completion(
		editor, count_out,
		reg != nullptr && reg->completion_late     ? patience::late
		: reg != nullptr && reg->completion_waited ? patience::waited
		                                           : patience::may_wait);
	if (status != LESH_OK || !editor->completion.waiting || editor->target == nullptr)
		return status;
	*waiting_out = 1;
	reg->pending.push_back(lesh::leshper::completion_wait{
		editor->target->gen, editor->target->cursor,
		lesh::leshper::intern_timer_action(*reg, action), editor->automatic && !editor->by_key,
		editor->completion.runs_function});
	return LESH_OK;
}

int32_t lesh_completion_range(lesh_editor* editor, size_t* from_out, size_t* to_out) {
	LESH_EDITOR_HANDLE(editor);
	if (!editor->completion_ran)
		return LESH_ERR_NOTFOUND;
	if (from_out != nullptr)
		*from_out = editor->completion.replace_from;
	if (to_out != nullptr)
		*to_out = editor->completion.replace_to;
	return LESH_OK;
}

int32_t lesh_completion_candidate(lesh_editor* editor, size_t index, char* out,
                                  size_t capacity, size_t* length_out, uint32_t* kind_out) {
	LESH_EDITOR_HANDLE(editor);
	if (length_out == nullptr)
		return LESH_ERR_INVAL;
	*length_out = 0;
	if (!editor->completion_ran || index >= editor->completion.count
	    || editor->completion.items == nullptr)
		return LESH_ERR_NOTFOUND;
	// The host's storage, borrowed - see `completion_candidates` for how long.
	const lesh::leshper::pager_candidate& one = editor->completion.items[index];
	// The KIND FIRST, so a caller that got LESH_ERR_TOOSMALL still knows what it
	// was about to add and can ask again with a bigger buffer.
	if (kind_out != nullptr)
		*kind_out = static_cast<std::uint32_t>(one.kind)
		            | (static_cast<std::uint32_t>(one.group) << LESH_PAGER_GROUP_SHIFT)
		            | (static_cast<std::uint32_t>(one.origin) << LESH_PAGER_ORIGIN_SHIFT);
	return copy_out(one.text, out, capacity, length_out);
}

int32_t lesh_completion_spans(lesh_editor* editor, size_t index, uint32_t* pairs_out,
                              size_t capacity, size_t* count_out) {
	LESH_EDITOR_HANDLE(editor);
	if (count_out == nullptr || (pairs_out == nullptr && capacity != 0))
		return LESH_ERR_INVAL;
	*count_out = 0;
	if (!editor->completion_ran || editor->completion.spans == nullptr
	    || index >= editor->completion.count || editor->completion.items == nullptr)
		return LESH_ERR_NOTFOUND;
	const lesh::leshper::pager_candidate& one = editor->completion.items[index];
	*count_out = one.span_count;
	const std::size_t copied = std::min<std::size_t>(one.span_count, capacity);
	for (std::size_t i = 0; i < copied; ++i) {
		const lesh::leshper::panel_span& span = editor->completion.spans[one.first_span + i];
		pairs_out[2 * i] = span.start;
		pairs_out[2 * i + 1] = span.end;
	}
	return LESH_OK;
}

int32_t lesh_completion_description(lesh_editor* editor, size_t index, char* out,
                                    size_t capacity, size_t* length_out) {
	LESH_EDITOR_HANDLE(editor);
	if (length_out == nullptr || (out == nullptr && capacity != 0))
		return LESH_ERR_INVAL;
	*length_out = 0;
	const lesh::leshper::completion_candidates& answer = editor->completion;
	if (!editor->completion_ran || answer.descriptions == nullptr || index >= answer.count
	    || answer.items == nullptr)
		return LESH_ERR_NOTFOUND;
	const lesh::leshper::pager_candidate& one = answer.items[index];
	if (one.description == 0 || one.description_at() >= answer.descriptions_size)
		return LESH_OK;
	const std::size_t length = std::min<std::size_t>(one.description_length(),
	                                                 answer.descriptions_size - one.description_at());
	return copy_out(std::string_view{answer.descriptions + one.description_at(), length}, out,
	                capacity, length_out);
}

// --- The completion settings (#371) -----------------------------------------

int32_t lesh_complete_setting_check(const char* name, size_t name_len, const char* value,
                                    size_t value_len) {
	if ((name == nullptr && name_len != 0) || (value == nullptr && value_len != 0))
		return LESH_ERR_INVAL;
	lesh::leshper::completion_settings scratch;
	return setting_answer(lesh::leshper::set_completion_setting(
		scratch, view_of(name, name_len), view_of(value, value_len)));
}

int32_t lesh_complete_setting_set(lesh_registry* registry, const char* name, size_t name_len,
                                  const char* value, size_t value_len) {
	if (registry == nullptr || (name == nullptr && name_len != 0)
	    || (value == nullptr && value_len != 0))
		return LESH_ERR_INVAL;
	return setting_answer(lesh::leshper::set_completion_setting(
		registry->completion, view_of(name, name_len), view_of(value, value_len)));
}

int32_t lesh_word_chars_set(lesh_registry* registry, const char* chars, size_t length) {
	if (registry == nullptr || (chars == nullptr && length != 0))
		return LESH_ERR_INVAL;
	registry->word_chars = chars == nullptr
		? lesh::leshper::word_chars_table(lesh::leshper::kDefaultWordChars)
		: lesh::leshper::word_chars_table(std::string_view{chars, length});
	return LESH_OK;
}

int32_t lesh_word_chars_get(lesh_registry* registry, char* out, size_t capacity,
                            size_t* length_out) {
	if (length_out == nullptr || (out == nullptr && capacity != 0))
		return LESH_ERR_INVAL;
	const std::array<std::uint64_t, 4>& bits =
		registry != nullptr ? registry->word_chars : kDefaultWordTable;
	static constexpr std::array<std::uint64_t, 4> always = lesh::leshper::word_chars_table({});
	size_t length = 0;
	for (unsigned c = 0; c < 0x80; ++c) {
		const std::uint64_t bit = std::uint64_t{1} << (c & 63);
		if ((bits[c >> 6] & bit) == 0 || (always[c >> 6] & bit) != 0)
			continue;
		if (length < capacity)
			out[length] = static_cast<char>(c);
		++length;
	}
	*length_out = length;
	return length > capacity ? LESH_ERR_TOOSMALL : LESH_OK;
}

int32_t lesh_complete_setting_get(lesh_registry* registry, const char* name, size_t name_len,
                                  char* out, size_t capacity, size_t* length_out) {
	if (registry == nullptr || length_out == nullptr || (name == nullptr && name_len != 0))
		return LESH_ERR_INVAL;
	*length_out = 0;
	lesh::leshper::setting_scratch scratch;
	const std::string_view value =
		lesh::leshper::completion_setting(registry->completion, view_of(name, name_len), scratch);
	if (value.empty())
		return LESH_ERR_NOTFOUND;
	return copy_out(value, out, capacity, length_out);
}

int32_t lesh_complete_setting_default(const char* name, size_t name_len, char* out,
                                      size_t capacity, size_t* length_out) {
	if (length_out == nullptr || (name == nullptr && name_len != 0))
		return LESH_ERR_INVAL;
	*length_out = 0;
	const lesh::leshper::completion_settings defaults;
	lesh::leshper::setting_scratch scratch;
	const std::string_view value =
		lesh::leshper::completion_setting(defaults, view_of(name, name_len), scratch);
	if (value.empty())
		return LESH_ERR_NOTFOUND;
	return copy_out(value, out, capacity, length_out);
}

// --- The theme's kind glyphs (#381, owner 2026-12-21) -----------------------

namespace {

// `preset` and a kind's name (`dir`, `exec` and `link` too), or nothing.
bool kind_entry(std::string_view name, lesh::leshper::item_kind& kind) noexcept {
	kind = lesh::leshper::item_kind_named(name);
	return kind != lesh::leshper::item_kind::none;
}

} // namespace

int32_t lesh_theme_kind_check(const char* name, size_t name_len, const char* glyph,
                              size_t glyph_len) {
	if ((name == nullptr && name_len != 0) || (glyph == nullptr && glyph_len != 0))
		return LESH_ERR_INVAL;
	const std::string_view key = view_of(name, name_len);
	const std::string_view value = view_of(glyph, glyph_len);
	if (key == "preset")
		return value == "letters" || value == "nerd" ? LESH_OK : LESH_ERR_INVAL;
	lesh::leshper::item_kind kind{};
	if (!kind_entry(key, kind))
		return LESH_ERR_NOTFOUND;
	return lesh::leshper::kind_glyph_ok(value) ? LESH_OK : LESH_ERR_INVAL;
}

int32_t lesh_theme_kind_set(lesh_registry* registry, const char* name, size_t name_len,
                            const char* glyph, size_t glyph_len) {
	if (registry == nullptr)
		return LESH_ERR_INVAL;
	const int32_t checked = lesh_theme_kind_check(name, name_len, glyph, glyph_len);
	if (checked != LESH_OK)
		return checked;
	const std::string_view key = view_of(name, name_len);
	const std::string_view value = view_of(glyph, glyph_len);
	if (key == "preset") {
		registry->kinds.preset =
			value == "nerd" ? lesh::leshper::kind_preset::nerd : lesh::leshper::kind_preset::letters;
		return LESH_OK;
	}
	lesh::leshper::item_kind kind{};
	(void)kind_entry(key, kind);
	registry->kinds.own[static_cast<std::size_t>(kind)].assign(value);
	return LESH_OK;
}

int32_t lesh_theme_kind_get(lesh_registry* registry, const char* name, size_t name_len,
                            uint32_t which, char* out, size_t capacity, size_t* length_out) {
	if (length_out == nullptr || (name == nullptr && name_len != 0) || which > 2)
		return LESH_ERR_INVAL;
	*length_out = 0;
	const lesh::leshper::kind_glyphs& table =
		registry != nullptr ? registry->kinds : lesh::leshper::default_kind_glyphs();
	const std::string_view key = view_of(name, name_len);
	if (key == "preset")
		return copy_out(table.preset == lesh::leshper::kind_preset::nerd ? "nerd" : "letters", out,
		                capacity, length_out);
	lesh::leshper::item_kind kind{};
	if (!kind_entry(key, kind))
		return LESH_ERR_NOTFOUND;
	const lesh::leshper::glyph_pair drawn = table.glyph(kind);
	const std::string_view value = which == LESH_THEME_KIND_OWN
	                                   ? std::string_view{table.own[static_cast<std::size_t>(kind)]}
	                               : which == LESH_THEME_KIND_ASCII ? drawn.ascii
	                                                                : drawn.unicode;
	return copy_out(value, out, capacity, length_out);
}

// --- History navigation, from the action side (#253) -----------------------

namespace {

// Both Ups. `query_mode` is whether a walk this call STARTS takes the typed
// line as its query; a walk in progress keeps whatever it started as.
int32_t history_step(lesh_editor* editor, int64_t by, int64_t* moved_out, bool query_mode) {
	if (moved_out != nullptr)
		*moved_out = 0;
	if (editor->registry == nullptr || editor->registry->host == nullptr)
		return LESH_ERR_NOTFOUND;
	if (by == 0)
		return LESH_OK;

	lesh::leshper::state& target = *editor->target;
	lesh::leshper::history_walk& walk = target.walk;
	lesh_registry& reg = *editor->registry;
	lesh::leshper::host& door = *reg.host;

	// STILL WALKING, or the line was edited since the last move. An edit is any
	// generation other than the one the last move left - an undo included - and
	// any write this action staged before asking; a move earlier in THIS call is
	// the one staged write that does not count.
	const bool live = walk.active
	                  && (editor->history_landed
	                      || (walk.landed == target.gen && !editor->buffer_written));
	if (!live) {
		// Newer than the line being typed is nothing, in zsh and fish alike.
		if (by < 0)
			return LESH_OK;
		walk.active = false;
		walk.index = 0;
		reg.walk_searching = false;
		reg.walk_querying = query_mode && !editor->staged.empty();
	}
	// THE QUERY GOES ONCE, with the question that starts the walk: the host
	// keeps it beside the match cursor it opens for it, and every later
	// question is "match N" over that cursor, as a plain walk's is "entry N".
	const std::string_view query = !live && reg.walk_querying ? std::string_view{editor->staged}
	                                                          : std::string_view{};

	std::size_t index = walk.index;
	lesh::leshper::history_entry found{};
	bool have = false;
	if (by > 0) {
		// ONE QUESTION PER STEP, and each is an index into the walk the host
		// holds - the first of a new walk is `fresh`, which is where the host
		// takes its snapshot. A step past the oldest entry stops the count.
		bool fresh = !live;
		for (int64_t step = 0; step < by; ++step) {
			const lesh::leshper::want_history asked{target.gen, index + 1, fresh, query};
			lesh::leshper::history_entry answer{};
			if (!door.carry_out(asked, answer))
				break;
			fresh = false;
			++index;
			found = answer;
			have = true;
		}
		if (!have)
			return LESH_OK;
		if (!live) {
			// THE DRAFT IS WHAT WAS STAGED, so a wrapper that edited first and
			// then recalled gets its edit back on the way down.
			walk.draft.assign(editor->staged);
			walk.active = true;
		}
	} else {
		const std::size_t back = static_cast<std::size_t>(-(by + 1)) + 1;
		if (index == 0)
			return LESH_OK;
		index = back >= index ? 0 : index - back;
		if (index > 0) {
			if (!door.carry_out(lesh::leshper::want_history{target.gen, index, false, query}, found))
				return LESH_ERR_NOTFOUND;
			have = true;
		}
	}

	// THE CURSOR GOES TO THE END, for an entry and for the draft alike: zsh 5.9
	// and fish 4 both land there, and zsh puts a draft typed with the cursor in
	// its middle back with the cursor at its end too.
	const std::string_view text = have ? std::string_view{found.text, found.length}
	                                   : std::string_view{walk.draft};
	editor->staged.assign(text.data(), text.size());
	editor->staged_cursor = editor->staged.size();
	editor->buffer_written = true;
	editor->cursor_written = true;
	editor->history_landed = true;

	if (moved_out != nullptr)
		*moved_out = static_cast<int64_t>(index) - static_cast<int64_t>(walk.index);
	walk.index = index;
	reg.walk_searching = false;
	return LESH_OK;
}

} // namespace

int32_t lesh_history_move(lesh_editor* editor, int64_t by, int64_t* moved_out) {
	LESH_EDITOR_HANDLE(editor);
	return history_step(editor, by, moved_out, false);
}

int32_t lesh_history_query_move(lesh_editor* editor, int64_t by, int64_t* moved_out) {
	LESH_EDITOR_HANDLE(editor);
	return history_step(editor, by, moved_out, true);
}

int32_t lesh_history_search(lesh_editor* editor, const char* prefix, size_t length, int64_t by,
                            uint32_t flags, int64_t* moved_out) {
	LESH_EDITOR_HANDLE(editor);
	if (moved_out != nullptr)
		*moved_out = 0;
	if (prefix == nullptr && length != 0)
		return LESH_ERR_INVAL;
	if (editor->registry == nullptr || editor->registry->host == nullptr)
		return LESH_ERR_NOTFOUND;
	if (by == 0)
		return LESH_OK;

	lesh::leshper::state& target = *editor->target;
	lesh::leshper::history_walk& walk = target.walk;
	lesh_registry& reg = *editor->registry;
	lesh::leshper::host& door = *reg.host;

	// `lesh_history_move`'s rule for a walk still in progress, word for word -
	// except that a query walk's indices count matches, not entries, so a
	// search after one starts a plain walk of its own.
	const bool live = walk.active && !reg.walk_querying
	                  && (editor->history_landed
	                      || (walk.landed == target.gen && !editor->buffer_written));
	if (!live) {
		if (by < 0)
			return LESH_OK;
		walk.active = false;
		walk.index = 0;
		reg.walk_searching = false;
		reg.walk_querying = false;
	}
	// The prefix this search is for. Copied before the walk moves: with
	// CONTINUE it is the walk's own, and a caller's may be a view of the
	// buffer the hit is about to replace.
	if ((flags & LESH_HISTORY_SEARCH_CONTINUE) == 0 || !live || !reg.walk_searching)
		reg.search_prefix.assign(prefix == nullptr ? "" : prefix, length);
	const std::string_view wanted{reg.search_prefix};
	const std::string_view current{editor->staged};
	// zsh's `zlinecmp(entry, prefix) < 0`: an entry must be LONGER than the
	// prefix it begins with. The draft may equal it - zsh's own test for the
	// line being edited is `<= 0`. Neither may be the line already shown.
	const auto matches = [&](std::string_view text) {
		return text.size() > wanted.size() && text.starts_with(wanted) && text != current;
	};
	const auto draft_matches = [&](std::string_view text) {
		return text.starts_with(wanted) && text != current;
	};

	std::size_t index = walk.index;
	lesh::leshper::history_entry found{};
	bool have = false;
	bool to_draft = false;
	if (by > 0) {
		// ONE QUESTION PER ENTRY, as Up asks: the host's walk is amortised O(1)
		// a step, and a miss over the whole history is one pass over it.
		bool fresh = !live;
		for (;;) {
			lesh::leshper::history_entry answer{};
			if (!door.carry_out(lesh::leshper::want_history{target.gen, index + 1, fresh, {}}, answer))
				break;
			fresh = false;
			++index;
			if (matches(std::string_view{answer.text, answer.length})) {
				found = answer;
				have = true;
				break;
			}
		}
		if (!have)
			return LESH_OK;
		if (!live) {
			walk.draft.assign(editor->staged);
			walk.active = true;
		}
	} else {
		while (index > 1) {
			--index;
			if (!door.carry_out(lesh::leshper::want_history{target.gen, index, false, {}}, found))
				return LESH_ERR_NOTFOUND;
			if (matches(std::string_view{found.text, found.length})) {
				have = true;
				break;
			}
		}
		// Past the newest match: the draft, when it is one.
		if (!have) {
			if (walk.index == 0 || !draft_matches(std::string_view{walk.draft}))
				return LESH_OK;
			index = 0;
			to_draft = true;
		}
	}

	const std::string_view text = to_draft ? std::string_view{walk.draft}
	                                       : std::string_view{found.text, found.length};
	editor->staged.assign(text.data(), text.size());
	editor->staged_cursor = editor->staged.size();
	editor->buffer_written = true;
	editor->cursor_written = true;
	editor->history_landed = true;
	walk.index = index;
	reg.walk_searching = true;
	if (moved_out != nullptr)
		*moved_out = 1;
	return LESH_OK;
}

int32_t lesh_proposal_dismiss(lesh_editor* editor, uint32_t kind) {
	LESH_EDITOR_HANDLE(editor);
	// Requested, never performed - see the header. The loop reads this once the
	// action's writes have been committed, so an action that dismisses and then
	// changes its mind leaves the screen as it found it.
	editor->dismissed_kind = kind;
	editor->dismiss_requested = true;
	return LESH_OK;
}

int32_t lesh_overlay_dismiss(lesh_editor* editor) {
	LESH_EDITOR_HANDLE(editor);
	editor->overlay_dismiss_requested = true;
	return LESH_OK;
}

int32_t lesh_clear_screen(lesh_editor* editor) {
	LESH_EDITOR_HANDLE(editor);
	if (editor->registry == nullptr)
		return LESH_ERR_NOTFOUND;
	editor->registry->clear_screen_pending = true;
	return LESH_OK;
}

int32_t lesh_buffer_push(lesh_editor* editor) {
	LESH_EDITOR_HANDLE(editor);
	if (editor->registry == nullptr)
		return LESH_ERR_NOTFOUND;
	const std::string_view text{editor->staged};
	editor->registry->pushed.push_back(lesh::leshper::pushed_line{
		lesh::tl::small_string{text}, snap_back(text, editor->staged_cursor)});
	editor->staged.clear();
	editor->staged_cursor = 0;
	editor->buffer_written = true;
	editor->cursor_written = true;
	return LESH_OK;
}

// --- The pager (#138, F-28 to F-30, spec §6.9) ------------------------------
//
// WRITTEN THROUGH TO THE STATE, like the mode and the keymap stack, and for the
// same two reasons: the pager is not in the undo history, and dispatch reads the
// keymap stack back the instant the action returns. The one exception is the one
// thing that touches the buffer - the insertion below - which stages exactly as
// `lesh_buffer_replace` stages, so A-12's "through the accepting action, as one
// undo entry" holds without the pager being privileged.

int32_t lesh_pager_open(lesh_editor* editor, size_t from, size_t to) {
	LESH_EDITOR_HANDLE(editor);
	// A menu an action asked for (`complete_popup`) outlives the re-list a
	// typed key makes, and is set before the first open by the action itself.
	const std::uint8_t forced = editor->target->pager.forced_menu;
	const bool late = editor->registry != nullptr && editor->registry->completion_late
	                  && editor->target->pager.open;
	// An automatic popup already on the screen keeps its keys while it is filled
	// again (#453); `show` drops them if nothing is left to show.
	const bool stays = editor->automatic && editor->target->pager.automatic
	                   && editor->target->pager.showing();
	if (late)
		// It stays open under its keymap; `show` puts it back or goes on from it.
		editor->registry->popup_before = std::exchange(editor->target->pager, pager_state{});
	else if (editor->automatic && waits_to_be_entered(*editor->target))
		editor->target->pager.clear();
	else
		close_pager(editor);
	editor->target->pager.stays = stays;
	editor->target->pager.forced_menu = forced;
	editor->target->pager.automatic = editor->automatic;
	editor->target->pager.by_key = editor->automatic && editor->by_key;

	const std::string_view text{editor->staged};
	std::size_t begin = clamp_into(text, from);
	std::size_t end = clamp_into(text, to);
	if (end < begin)
		std::swap(begin, end);
	pager_state& pager = editor->target->pager;
	pager.replace_from = position::from_byte_offset(snap_back(text, begin));
	pager.replace_to = position::from_byte_offset(snap_forward(text, end));
	return LESH_OK;
}

int32_t lesh_pager_add(lesh_editor* editor, const char* bytes, size_t length,
                       uint32_t kind) {
	LESH_EDITOR_HANDLE(editor);
	if (bytes == nullptr && length != 0)
		return LESH_ERR_INVAL;
	if (!kind_is_known(kind))
		return LESH_ERR_INVAL;
	pager_candidate one;
	one.text.assign(bytes == nullptr ? "" : bytes, length);
	one.kind = static_cast<pager_kind>(kind & 0xFFu);
	one.group = static_cast<std::uint8_t>(kind >> LESH_PAGER_GROUP_SHIFT);
	one.origin = static_cast<std::uint8_t>(kind >> LESH_PAGER_ORIGIN_SHIFT);
	pager_state& pager = editor->target->pager;
	one.first_span = static_cast<std::uint32_t>(pager.spans.size());
	pager.candidates.push_back(std::move(one));
	return LESH_OK;
}

int32_t lesh_pager_describe(lesh_editor* editor, const char* bytes, size_t length) {
	LESH_EDITOR_HANDLE(editor);
	if (bytes == nullptr && length != 0)
		return LESH_ERR_INVAL;
	pager_state& pager = editor->target->pager;
	if (pager.candidates.empty())
		return LESH_ERR_NOTFOUND;
	if (length == 0)
		return LESH_OK;
	// A description is one paragraph; one longer than a candidate holds (1023
	// bytes) is cut, never refused, so the name is still offered - and cut
	// before a character, never inside one.
	std::size_t kept = length;
	if (kept > pager_candidate::kDescriptionMaxLength) {
		kept = pager_candidate::kDescriptionMaxLength;
		while (kept > 0 && (static_cast<unsigned char>(bytes[kept]) & 0xC0u) == 0x80u)
			--kept;
	}
	pager_candidate& last = pager.candidates.back();
	if (last.set_description(pager.descriptions.size(), kept))
		pager.descriptions.append(std::string_view{bytes, kept});
	return LESH_OK;
}

int32_t lesh_pager_link_completion(lesh_editor* editor) {
	LESH_EDITOR_HANDLE(editor);
	const lesh::leshper::completion_candidates& answer = editor->completion;
	pager_state& pager = editor->target->pager;
	pager.link_directory.clear();
	pager.answer = editor->completion_ran ? answer.serial : 0;
	if (editor->completion_ran && answer.link_directory != nullptr)
		pager.link_directory.assign(std::string_view{answer.link_directory, answer.link_directory_size});
	pager.group_titles.clear();
	if (editor->completion_ran && answer.group_titles != nullptr)
		pager.group_titles.assign(std::string_view{answer.group_titles, answer.group_titles_size});
	return LESH_OK;
}

int32_t lesh_pager_force_menu(lesh_editor* editor, uint32_t menu) {
	LESH_EDITOR_HANDLE(editor);
	if (menu > LESH_PAGER_MENU_POPUP)
		return LESH_ERR_INVAL;
	editor->target->pager.forced_menu = static_cast<std::uint8_t>(menu + 1);
	return LESH_OK;
}

int32_t lesh_pager_span(lesh_editor* editor, size_t start, size_t end) {
	LESH_EDITOR_HANDLE(editor);
	pager_state& pager = editor->target->pager;
	if (pager.candidates.empty())
		return LESH_ERR_NOTFOUND;
	if (end <= start)
		return LESH_ERR_INVAL;
	pager_candidate& last = pager.candidates.back();
	const std::size_t length = last.text.size();
	if (start >= length)
		return LESH_OK;
	const auto to = static_cast<std::uint32_t>(std::min(end, length));
	// Touching or overlapping the span before it on the SAME candidate: one
	// run, so the renderer draws one stretch in the match pen.
	if (last.span_count > 0 && start <= pager.spans.back().end) {
		pager.spans.back().end = std::max(pager.spans.back().end, to);
		return LESH_OK;
	}
	if (last.span_count == 0xFFFFu)
		return LESH_OK;
	pager.spans.push_back(lesh::leshper::panel_span{static_cast<std::uint32_t>(start), to});
	++last.span_count;
	return LESH_OK;
}

int32_t lesh_pager_moved(lesh_editor* editor, int32_t* moved_out) {
	LESH_EDITOR_HANDLE(editor);
	const pager_state& pager = editor->target->pager;
	if (!pager.showing())
		return LESH_ERR_NOTFOUND;
	if (moved_out != nullptr)
		*moved_out = pager.moved ? 1 : 0;
	return LESH_OK;
}

int32_t lesh_pager_enter(lesh_editor* editor, uint32_t* enter_out) {
	LESH_EDITOR_HANDLE(editor);
	const pager_state& pager = editor->target->pager;
	if (!pager.showing())
		return LESH_ERR_NOTFOUND;
	if (enter_out != nullptr)
		*enter_out = static_cast<uint32_t>(pager.enter);
	return LESH_OK;
}

int32_t lesh_pager_menu(lesh_editor* editor, uint32_t* menu_out) {
	LESH_EDITOR_HANDLE(editor);
	const pager_state& pager = editor->target->pager;
	if (!pager.showing())
		return LESH_ERR_NOTFOUND;
	if (menu_out != nullptr)
		*menu_out = static_cast<std::uint32_t>(pager.menu);
	return LESH_OK;
}

int32_t lesh_pager_commit(lesh_editor* editor, uint32_t* outcome_out) {
	LESH_EDITOR_HANDLE(editor);
	pager_state& pager = editor->target->pager;

	// What the user has typed of the span, read from the STAGED bytes: an action
	// that edited before committing is completing what it wrote.
	const std::string_view text{editor->staged};
	const std::size_t begin = clamp_into(text, pager.replace_from.byte_offset());
	const std::size_t end = clamp_into(text, pager.replace_to.byte_offset());
	const std::string_view typed =
		end > begin ? text.substr(begin, end - begin) : std::string_view{};

	// Folded when a completion matched without case (#371); never for any
	// other client, whose candidates are not names matched against the span.
	const bool fold_case = editor->completion_ran && editor->registry != nullptr
	                       && editor->registry->completion.match_case
	                              != lesh::leshper::complete_case::sensitive;
	const pager_decision decided = lesh::leshper::decide_pager(pager, typed, fold_case);
	std::uint32_t outcome = LESH_PAGER_NOTHING;
	switch (decided.what) {
		case pager_decision::kind::nothing:
			close_pager(editor);
			break;
		case pager_decision::kind::insert:
			// F-30: the pager never opens. The insertion is staged, so the
			// common prefix and the accepted candidate reach the buffer down the
			// identical path.
			if (pager.candidates.size() == 1) {
				note_accepted(editor);
				(void)stage_name(editor, pager.candidates.front());
			} else {
				stage_insertion(editor, decided.text);
			}
			close_pager(editor);
			outcome = LESH_PAGER_INSERTED;
			break;
		case pager_decision::kind::open:
			pager.open = true;
			pager.selected = 0;
			pager.scroll_row = 0;
			// THE MENU MODE (#371): `list` opens on no entry, the others on the
			// first, which a completion's list writes into the line.
			pager.menu = menu_for(editor);
			pager.folder = editor->no_row;
			pager.writes = editor->completion_ran
			               && pager.menu != lesh::leshper::complete_menu::list;
			pager.unselected = pager.menu == lesh::leshper::complete_menu::list || editor->no_row
			                   || (pager.menu == lesh::leshper::complete_menu::popup
			                       && !preselects(editor));
			// The key that opened the popup is the first move into it, so Enter
			// takes the row it is on. A re-list after typing starts over.
			pager.moved = pager.menu == lesh::leshper::complete_menu::popup && !pager.unselected;
			pager.enter = enter_for(editor);
			if (pager.menu == lesh::leshper::complete_menu::popup)
				intern_panel_roles(editor->registry, lesh::leshper::ui_component::popup);
			write_row(editor);
			editor->target->keymaps.push(pager_keymap_name);
			outcome = LESH_PAGER_OPENED;
			break;
	}
	if (outcome_out != nullptr)
		*outcome_out = outcome;
	return LESH_OK;
}

int32_t lesh_pager_accept(lesh_editor* editor) {
	LESH_EDITOR_HANDLE(editor);
	const pager_candidate* one = lesh::leshper::pager_selected(editor->target->pager);
	if (one == nullptr)
		return LESH_ERR_NOTFOUND;
	note_accepted(editor);
	if (!editor->target->pager.written)
		(void)stage_name(editor, *one);
	close_pager(editor);
	return LESH_OK;
}

int32_t lesh_pager_written(lesh_editor* editor, uint32_t* trailer_out) {
	LESH_EDITOR_HANDLE(editor);
	const pager_candidate* const one = lesh::leshper::pager_selected(editor->target->pager);
	if (one == nullptr || !row_stands(editor))
		return LESH_ERR_NOTFOUND;
	const std::string_view trailer = lesh::leshper::pager_trailer(one->kind);
	if (trailer_out != nullptr)
		*trailer_out = trailer.empty() ? 0u : static_cast<unsigned char>(trailer[0]);
	return LESH_OK;
}

int32_t lesh_pager_cancel(lesh_editor* editor) {
	LESH_EDITOR_HANDLE(editor);
	if (row_stands(editor)) {
		if (editor->target->pager.stepped)
			(void)lesh_undo(editor);
		else
			(void)lesh_cursor_set(editor, editor->target->pager.replace_to.byte_offset());
	}
	if (lesh_pager_auto_dismiss(editor) != LESH_OK)
		close_pager(editor);
	return LESH_OK;
}

int32_t lesh_name_blank(lesh_editor* editor) {
	LESH_EDITOR_HANDLE(editor);
	const std::size_t at = editor->staged_cursor;
	if (editor->buffer_written
	    || !editor->target->wants_blank_behind(position::from_byte_offset(at))) [[likely]]
		return LESH_ERR_NOTFOUND;
	editor->staged.insert(at, " ", 1);
	editor->buffer_written = true;
	editor->cursor_written = true;
	return LESH_OK;
}

int32_t lesh_pager_slash(lesh_editor* editor) {
	LESH_EDITOR_HANDLE(editor);
	pager_state& pager = editor->target->pager;
	const std::size_t at = editor->staged_cursor;
	if (!pager.open || !pager.folder || !pager.unselected || at == 0 || editor->staged[at - 1] != '/'
	    || pager.replace_from.byte_offset() != at)
		return LESH_ERR_NOTFOUND;
	pager.opening = pager.automatic;   // a key that changes nothing would close it
	return LESH_OK;
}

int32_t lesh_pager_preselect(lesh_editor* editor, int32_t on) {
	LESH_EDITOR_HANDLE(editor);
	editor->no_row = on == 0;
	return LESH_OK;
}

int32_t lesh_pager_close(lesh_editor* editor) {
	LESH_EDITOR_HANDLE(editor);
	close_pager(editor);
	return LESH_OK;
}

int32_t lesh_pager_status(lesh_editor* editor, int32_t* open_out, size_t* count_out,
                          size_t* selected_out) {
	LESH_EDITOR_HANDLE(editor);
	const pager_state& pager = editor->target->pager;
	if (open_out != nullptr)
		*open_out = pager.showing() ? 1 : 0;
	if (count_out != nullptr)
		*count_out = pager.candidates.size();
	// SIZE_MAX while open with nothing selected (#371): a `list` menu.
	if (selected_out != nullptr)
		*selected_out = pager.unselected ? SIZE_MAX : pager.selected;
	return LESH_OK;
}

int32_t lesh_pager_range(lesh_editor* editor, size_t* from_out, size_t* to_out) {
	LESH_EDITOR_HANDLE(editor);
	const pager_state& pager = editor->target->pager;
	if (!pager.open)
		return LESH_ERR_NOTFOUND;
	if (from_out != nullptr)
		*from_out = pager.replace_from.byte_offset();
	if (to_out != nullptr)
		*to_out = pager.replace_to.byte_offset();
	return LESH_OK;
}

int32_t lesh_pager_selected(lesh_editor* editor, char* out, size_t capacity,
                            size_t* length_out, uint32_t* kind_out) {
	LESH_EDITOR_HANDLE(editor);
	const pager_candidate* one = lesh::leshper::pager_selected(editor->target->pager);
	if (one == nullptr) {
		if (length_out != nullptr)
			*length_out = 0;
		return LESH_ERR_NOTFOUND;
	}
	if (kind_out != nullptr)
		*kind_out = static_cast<std::uint32_t>(one->kind);
	return copy_out(one->text, out, capacity, length_out);
}

int32_t lesh_pager_move(lesh_editor* editor, int64_t by, uint32_t axis) {
	LESH_EDITOR_HANDLE(editor);
	pager_state& pager = editor->target->pager;
	if (!pager.showing())
		return LESH_ERR_NOTFOUND;
	if (axis != LESH_PAGER_BY_CANDIDATE && axis != LESH_PAGER_BY_ROW)
		return LESH_ERR_INVAL;
	// A LIST IS NOT A MENU (#371): nothing to walk. The binding closes it and
	// hands the key back to the line.
	if (pager.menu == lesh::leshper::complete_menu::list)
		return LESH_ERR_REFUSED;
	// SOMEBODY ELSE WROTE THE LINE under the list: its span is not a name any more.
	if (pager.written && !row_stands(editor)) {
		close_pager(editor);
		return LESH_OK;
	}
	// THE FIRST MOVE ENTERS AN AUTOMATIC POPUP (#453): from here its keys are
	// the ones a popup Tab opened has.
	if (waits_to_be_entered(*editor->target))
		editor->target->keymaps.layers.back() = pager_keymap_name;

	const pager_grid grid = grid_of(editor);
	// THE FIRST MOVE OF A MENU OPEN ON NOTHING picks an end: forward the first
	// entry, backward the last.
	if (pager.unselected) {
		pager.unselected = false;
		pager.moved = true;
		pager.selected = by >= 0 ? 0 : pager.candidates.size() - 1;
		lesh::leshper::pager_reveal(pager, grid);
		write_row(editor);
		return LESH_OK;
	}
	// A row is as wide as the grid is, which is a question about the terminal
	// the binding is not holding. One column - the answer at an unknown size -
	// makes a row move a candidate move, which is the honest degradation.
	const std::int64_t step = axis == LESH_PAGER_BY_ROW
	                              ? static_cast<std::int64_t>(std::max<std::uint16_t>(1, grid.columns))
	                              : 1;
	// Folded to one lap before the multiply: the wrap makes every lap the same
	// answer, and `by` is an extension's int64 that a product can overflow.
	const auto lap = static_cast<std::int64_t>(pager.candidates.size());
	lesh::leshper::pager_move(pager, (by % lap) * step);
	pager.moved = true;
	lesh::leshper::pager_reveal(pager, grid);
	write_row(editor);
	return LESH_OK;
}

int32_t lesh_pager_show(lesh_editor* editor) {
	LESH_EDITOR_HANDLE(editor);
	lesh::leshper::state& target = *editor->target;
	pager_state& pager = target.pager;
	if (editor->registry != nullptr && editor->registry->popup_before.open) {
		show_late(editor);
		return LESH_OK;
	}
	// An empty set is a close, exactly as an empty commit is: a menu with
	// nothing in it is `showing() == false` anyway, so "open but empty" would
	// be an invisible pager whose opaque keymap still swallowed every key -
	// the same invisible-state shape #230 retired the filter for.
	if (pager.candidates.empty()) {
		if (editor->automatic)
			note_nothing_to_offer(editor);
		close_pager(editor);
		return LESH_OK;
	}
	if (editor->automatic)
		return show_automatically(editor);
	pager.open = true;
	pager.selected = 0;
	pager.scroll_row = 0;
	pager.menu = menu_for(editor);
	// A COMPLETION RE-LISTED IS ON NO ROW: the row it is on stands in the line,
	// and writing one over what was just typed would undo the typing.
	pager.folder = editor->no_row;
	pager.writes = editor->completion_ran && pager.menu != lesh::leshper::complete_menu::list;
	pager.unselected = editor->completion_ran;
	pager.moved = false;
	pager.enter = enter_for(editor);
	if (pager.menu == lesh::leshper::complete_menu::popup)
		intern_panel_roles(editor->registry, lesh::leshper::ui_component::popup);
	// Guarded where `commit`'s push is not, because `show` is the verb a
	// refresh calls: `lesh_pager_open` popped the layer if this pager held it,
	// but a caller that showed twice without reopening must not stack two.
	if (target.keymaps.layers.empty()
	    || target.keymaps.layers.back() != pager_keymap_name)
		target.keymaps.push(pager_keymap_name);
	return LESH_OK;
}

// --- The popup that opens by itself (#453) ----------------------------------

int32_t lesh_pager_auto_begin(lesh_editor* editor) {
	LESH_EDITOR_HANDLE(editor);
	const lesh::leshper::state& target = *editor->target;
	const pager_state& pager = target.pager;
	const bool by_key = pager.by_key && waits_to_be_entered(target);
	if (editor->registry != nullptr && editor->registry->completion_late
	    && !target.picker.active && target.panels.focused() == nullptr) {
		// A LATE ANSWER (#407) is for the popup that is open, entered or not, or for
		// the word that waits for one. One that Escape closed stays closed.
		if (pager.open) {
			if (pager.menu != lesh::leshper::complete_menu::popup
			    || (!waits_to_be_entered(target)
			        && target.keymaps.layers.back() != pager_keymap_name))
				return LESH_ERR_REFUSED;
			editor->automatic = pager.automatic;
			editor->by_key = pager.by_key;
			// Asked about what was typed, not about the name in its place.
			stage_as_typed(editor);
			return LESH_OK;
		}
		if (editor->registry->popup_dismissed
		    == lesh::leshper::typed_word_start(editor->staged, editor->staged_cursor))
			return LESH_ERR_REFUSED;
	}
	if (editor->registry == nullptr || (!editor->registry->completion.auto_open && !by_key)
	    || target.picker.active || target.panels.focused() != nullptr
	    || target.keymaps.mode() == lesh::leshper::keymap_registry::vi_command)
		return LESH_ERR_REFUSED;
	// Over nothing, or over itself with nobody in it. A menu a key opened, a
	// popup being walked and any other sub-mode are the user's.
	if (!waits_to_be_entered(target)
	    && (target.keymaps.layers.size() != 1 || (pager.open && !pager.automatic)))
		return LESH_ERR_REFUSED;
	editor->automatic = true;
	editor->by_key = by_key;
	return LESH_OK;
}

int32_t lesh_pager_auto_ask(lesh_editor* editor) {
	LESH_EDITOR_HANDLE(editor);
	const lesh::leshper::state& target = *editor->target;
	if (editor->registry == nullptr || target.picker.active || target.panels.focused() != nullptr
	    || target.keymaps.layers.size() != 1
	    || (!editor->registry->completion.auto_open
	        && menu_for(editor) != lesh::leshper::complete_menu::popup))
		return LESH_ERR_REFUSED;
	// Escape's "closed for this word" was about a popup nobody asked for.
	editor->registry->popup_dismissed = lesh_registry::no_word;
	editor->automatic = true;
	editor->by_key = true;
	return LESH_OK;
}

int32_t lesh_pager_auto_state(lesh_editor* editor, int32_t* stale_out) {
	LESH_EDITOR_HANDLE(editor);
	if (!waits_to_be_entered(*editor->target))
		return LESH_ERR_NOTFOUND;
	if (stale_out != nullptr)
		*stale_out = editor->target->pager.stale ? 1 : 0;
	return LESH_OK;
}

int32_t lesh_pager_auto_leave(lesh_editor* editor) {
	LESH_EDITOR_HANDLE(editor);
	lesh::leshper::state& target = *editor->target;
	pager_state& pager = target.pager;
	if (!pager.automatic || !pager.open || target.keymaps.layers.back() != pager_keymap_name)
		return LESH_ERR_NOTFOUND;
	target.keymaps.layers.back() = lesh::leshper::keymap_registry::pager_auto;
	pager.unselected = true;
	pager.moved = false;
	pager.selected = 0;
	pager.scroll_row = 0;
	return LESH_OK;
}

int32_t lesh_pager_auto_dismiss(lesh_editor* editor) {
	LESH_EDITOR_HANDLE(editor);
	const pager_state& pager = editor->target->pager;
	if (editor->registry != nullptr
	    && (pager.automatic || pager.menu == lesh::leshper::complete_menu::popup))
		editor->registry->popup_dismissed =
			lesh::leshper::typed_word_start(editor->staged, editor->staged_cursor);
	if (!pager.automatic)
		return LESH_ERR_NOTFOUND;
	close_pager(editor);
	return LESH_OK;
}

/* The two retired F-29 verbs (#230). No-ops by design - abi.h argues why the
 * symbols stay - and LESH_ERR_NOTFOUND is the status each already answered
 * for an empty filter, which every caller these verbs ever had treated as the
 * ordinary nothing. */
int32_t lesh_pager_filter_push(lesh_editor* editor, const char* bytes, size_t length) {
	LESH_EDITOR_HANDLE(editor);
	if (bytes == nullptr && length != 0)
		return LESH_ERR_INVAL;
	return LESH_ERR_NOTFOUND;
}

int32_t lesh_pager_filter_pop(lesh_editor* editor) {
	LESH_EDITOR_HANDLE(editor);
	return LESH_ERR_NOTFOUND;
}

// --- The picker (#251) -------------------------------------------------------
//
// THIN WRAPPERS OVER THE PANEL VERBS since ADR-0023 step 4 (#381): a picker is
// the `directories` or `history` panel, and the panel verbs act on it. Each
// keeps its own answer for "no picker open", LESH_ERR_NOTFOUND, so a panel
// open beside no picker is never what one of these moves.

int32_t lesh_picker_open(lesh_editor* editor, uint32_t source, const char* query,
                         size_t length) {
	LESH_EDITOR_HANDLE(editor);
	return open_picker_panel(editor, LESH_PANEL_DIRECTORIES, source, query, length);
}

int32_t lesh_picker_edit(lesh_editor* editor, uint32_t op, const char* bytes, size_t length) {
	LESH_EDITOR_HANDLE(editor);
	if (bytes == nullptr && length != 0)
		return LESH_ERR_INVAL;
	if (!picker_open(editor))
		return LESH_ERR_NOTFOUND;
	return lesh_panel_edit(editor, op, bytes, length);
}

int32_t lesh_picker_move(lesh_editor* editor, int64_t by) {
	LESH_EDITOR_HANDLE(editor);
	if (!picker_open(editor))
		return LESH_ERR_NOTFOUND;
	return lesh_panel_move(editor, by, LESH_PANEL_BY_ROW);
}

int32_t lesh_picker_cycle_filter(lesh_editor* editor) {
	LESH_EDITOR_HANDLE(editor);
	if (!picker_open(editor))
		return LESH_ERR_NOTFOUND;
	return lesh_panel_cycle_filter(editor);
}

int32_t lesh_picker_accept(lesh_editor* editor) {
	LESH_EDITOR_HANDLE(editor);
	if (!picker_open(editor))
		return LESH_ERR_NOTFOUND;
	return lesh_panel_accept(editor, LESH_PANEL_ACCEPT_EDIT);
}

int32_t lesh_picker_close(lesh_editor* editor) {
	LESH_EDITOR_HANDLE(editor);
	if (!picker_open(editor))
		return LESH_OK;
	return lesh_panel_close(editor);
}

int32_t lesh_picker_status(lesh_editor* editor, int32_t* open_out, uint32_t* source_out,
                           uint32_t* filter_out, size_t* total_out, size_t* selected_out) {
	LESH_EDITOR_HANDLE(editor);
	const lesh::leshper::picker_state& picker = editor->target->picker;
	if (open_out != nullptr)
		*open_out = picker.active ? 1 : 0;
	if (source_out != nullptr)
		*source_out = picker.source;
	if (filter_out != nullptr)
		*filter_out = picker.filter;
	if (total_out != nullptr)
		*total_out = picker.total;
	if (selected_out != nullptr)
		*selected_out = picker.selected;
	return LESH_OK;
}

int32_t lesh_picker_query(lesh_editor* editor, char* out, size_t capacity, size_t* length_out) {
	LESH_EDITOR_HANDLE(editor);
	return copy_out(editor->target->picker.query, out, capacity, length_out);
}

// --- Panels (ADR-0023, #381) -------------------------------------------------
//
// THE PICKER'S SHAPE, GENERALISED: written through to the state, the host asked
// inside the call, the one buffer write (the accept) staged.

int32_t lesh_panel_define(lesh_registry* registry, const char* name, size_t name_length,
                          const lesh_panel_config* config, uint32_t* id_out) {
	if (registry == nullptr || name == nullptr || name_length == 0 || config == nullptr)
		return LESH_ERR_INVAL;
	// Fields past `size` read as zero: the struct grows at the end.
	lesh_panel_config given{};
	std::memcpy(&given, config, std::min<std::size_t>(config->size, sizeof(given)));
	if (given.placement > LESH_PANEL_FLOAT || given.relative > LESH_PANEL_RELATIVE_PROMPT
	    || given.anchor > LESH_PANEL_ANCHOR_SE || given.border > LESH_PANEL_BORDER_HEAVY
	    || (given.keys == nullptr && given.keys_length != 0))
		return LESH_ERR_INVAL;
	// THE BUILT-INS ARE NOT REDEFINED (owner, ADR-0023): they are configured
	// through their option sets, and a definition from here would drop the
	// picker's look and lane.
	{
		const std::string_view wanted{name, name_length};
		const std::uint32_t existing = registry->panels.id_of(wanted);
		if (existing != 0 && registry->panels.find(existing)->picker_lane)
			return LESH_ERR_REFUSED;
	}

	using namespace lesh::leshper;
	const auto extent =[](lesh_panel_extent e) { return panel_extent{e.cells, e.permille}; };
	panel_config made;
	made.placement = static_cast<panel_placement>(given.placement);
	made.relative = static_cast<panel_relative>(given.relative);
	made.anchor = static_cast<panel_anchor>(given.anchor);
	made.row = static_cast<std::int16_t>(std::clamp<std::int32_t>(given.row, INT16_MIN, INT16_MAX));
	made.column = static_cast<std::int16_t>(std::clamp<std::int32_t>(given.col, INT16_MIN, INT16_MAX));
	made.height = panel_axis{extent(given.height), extent(given.min_height), extent(given.max_height)};
	made.width = panel_axis{extent(given.width), extent(given.min_width), extent(given.max_width)};
	made.shrink = (given.flags & LESH_PANEL_SHRINK) != 0;
	made.focusable = (given.flags & LESH_PANEL_FOCUSABLE) != 0;
	made.modal = (given.flags & LESH_PANEL_MODAL) != 0;
	made.transient = (given.flags & LESH_PANEL_TRANSIENT) != 0;
	made.zindex = static_cast<std::int16_t>(std::clamp<std::int32_t>(given.zindex, INT16_MIN, INT16_MAX));
	if (given.border != LESH_PANEL_BORDER_THEME) {
		made.chrome.set |= panel_chrome_override::border;
		made.chrome.values.border = static_cast<border_style>(given.border - LESH_PANEL_BORDER_NONE);
	}
	made.source = given.source;
	if (given.keys != nullptr)
		made.keys.assign(given.keys, given.keys_length);

	// The role names, interned once, so a paint resolves the pens by id.
	panel_registry& panels = registry->panels;
	intern_panel_roles(registry);

	const std::uint32_t id = panels.define(std::string_view{name, name_length}, made);
	panel_definition& def = *panels.find(id);
	// FALL-THROUGH IS THE KEYMAP'S `opaque` (ADR-0023 section 4): a modal panel
	// swallows unbound keys. Only ever SET here - a shared map (the pager's)
	// keeps the opacity its own table gave it.
	if (registry->keymaps != nullptr && !def.config.keys.empty()) {
		if (keymap* map = registry->keymaps->find(def.config.keys)) {
			if (def.config.modal)
				map->opaque = true;
			derive_hints(*map, def.hints);
		}
	}
	if (id_out != nullptr)
		*id_out = id;
	return LESH_OK;
}

int32_t lesh_panel_open(lesh_editor* editor, uint32_t panel, const char* query, size_t length) {
	LESH_EDITOR_HANDLE(editor);
	if (query == nullptr && length != 0)
		return LESH_ERR_INVAL;
	if (editor->registry == nullptr)
		return LESH_ERR_NOTFOUND;
	const panel_definition* def = editor->registry->panels.find(panel);
	if (def == nullptr)
		return LESH_ERR_INVAL;
	if (def->picker_lane)
		return open_picker_panel(editor, panel, def->config.source, query, length);
	lesh::leshper::state& target = *editor->target;
	panel_set& set = target.panels;
	// RE-OPENING closes the open one first, so a definition is open once.
	for (std::size_t i = 0; i < set.open.size(); ++i) {
		if (set.open[i].definition == panel) {
			close_panel_at(editor, i);
			break;
		}
	}
	if (set.open.size() >= panel_set::most)
		return LESH_ERR_REFUSED;
	if (set.windows.size() < panel_set::most)
		set.windows.resize(panel_set::most);
	std::uint8_t window = 0;
	while ((set.windows_used & (1u << window)) != 0)
		++window;

	panel_slot_state& slot = set.open.emplace_back();
	slot.definition = panel;
	slot.query.assign(query == nullptr ? "" : query, length);
	slot.query_cursor = slot.query.size();
	slot.replace_from = position{};
	slot.replace_to = position::from_byte_offset(editor->staged.size());
	slot.window = window;
	set.windows_used = static_cast<std::uint8_t>(set.windows_used | (1u << window));
	set.windows[window].begin();
	if (def->config.focusable) {
		for (panel_slot_state& other : set.open)
			other.focused = false;
		slot.focused = true;
		if (!def->config.keys.empty())
			target.keymaps.push(def->config.keys);
	}
	++set.revision;
	if (source_of(*def, slot) != 0 && !ask_panel(editor, slot, true)) {
		close_panel_at(editor, set.open.size() - 1);
		return LESH_ERR_NOTFOUND;
	}
	return LESH_OK;
}

int32_t lesh_panel_close(lesh_editor* editor) {
	LESH_EDITOR_HANDLE(editor);
	if (picker_open(editor)) {
		close_picker(editor);
		return LESH_OK;
	}
	lesh::leshper::state& target = *editor->target;
	if (panel_slot_state* slot = acting_panel(target))
		close_panel_at(editor, index_of(target.panels, *slot));
	return LESH_OK;
}

int32_t lesh_panel_move(lesh_editor* editor, int64_t by, uint32_t axis) {
	LESH_EDITOR_HANDLE(editor);
	if (axis != LESH_PANEL_BY_ROW && axis != LESH_PANEL_BY_PAGE)
		return LESH_ERR_INVAL;
	lesh::leshper::state& target = *editor->target;
	if (picker_open(editor)) {
		if (axis == LESH_PANEL_BY_PAGE) {
			const auto page = static_cast<std::int64_t>(
				lesh::leshper::picker_list_rows(target.rows, target.picker.options));
			by = by > INT64_MAX / page ? INT64_MAX : by < INT64_MIN / page ? INT64_MIN : by * page;
		}
		return picker_move(editor, by);
	}
	panel_slot_state* slot = acting_panel(target);
	if (slot == nullptr)
		return LESH_ERR_NOTFOUND;
	const panel_definition* def = definition_of(editor, *slot);
	const panel_window& window = target.panels.window_of(*slot);
	if (def == nullptr || window.total == 0 || by == 0)
		return LESH_OK;
	if (axis == LESH_PANEL_BY_PAGE) {
		const auto page = static_cast<std::int64_t>(panel_window_rows(target, *def));
		by = by > INT64_MAX / page ? INT64_MAX : by < INT64_MIN / page ? INT64_MIN : by * page;
	}
	// CLAMPED, the picker's rule: the far end of a list is not the near one.
	const std::size_t last = window.total - 1;
	std::size_t to = slot->selected;
	if (by > 0)
		to = static_cast<std::uint64_t>(by) >= last - to ? last : to + static_cast<std::size_t>(by);
	else
		to = static_cast<std::uint64_t>(-(by + 1)) + 1 >= to
		         ? 0
		         : to - (static_cast<std::size_t>(-(by + 1)) + 1);
	if (to == slot->selected)
		return LESH_OK;
	slot->selected = to;
	++target.panels.revision;
	// Inside the window is a repaint; outside it is a question.
	if (to >= window.first && to - window.first < window.row_count())
		return LESH_OK;
	if (source_of(*def, *slot) == 0)
		return LESH_OK;
	if (!ask_panel(editor, *slot, false)) {
		close_panel_at(editor, index_of(target.panels, *slot));
		return LESH_ERR_NOTFOUND;
	}
	return LESH_OK;
}

int32_t lesh_panel_edit(lesh_editor* editor, uint32_t op, const char* bytes, size_t length) {
	LESH_EDITOR_HANDLE(editor);
	if (bytes == nullptr && length != 0)
		return LESH_ERR_INVAL;
	if (picker_open(editor))
		return picker_edit(editor, op, bytes, length);
	lesh::leshper::state& target = *editor->target;
	panel_slot_state* slot = acting_panel(target);
	if (slot == nullptr)
		return LESH_ERR_NOTFOUND;
	bool changed = false;
	const int32_t status = edit_query(slot->query, slot->query_cursor, op, bytes, length, changed);
	if (status != LESH_OK)
		return status;
	++target.panels.revision;
	if (!changed)
		return LESH_OK;
	slot->selected = 0;
	slot->first = 0;
	const panel_definition* def = definition_of(editor, *slot);
	if (def == nullptr || source_of(*def, *slot) == 0)
		return LESH_OK;
	if (!ask_panel(editor, *slot, false)) {
		close_panel_at(editor, index_of(target.panels, *slot));
		return LESH_ERR_NOTFOUND;
	}
	return LESH_OK;
}

int32_t lesh_panel_view(lesh_editor* editor, uint32_t index) {
	LESH_EDITOR_HANDLE(editor);
	// A picker panel has the one view, but history: Search and Inspect
	// (ADR-0023 step 5). Inspect asks again, for the facts it shows.
	if (picker_open(editor)) {
		lesh::leshper::picker_state& picker = editor->target->picker;
		const std::uint32_t views = picker.definition == LESH_PANEL_HISTORY ? 2u : 1u;
		if (index == LESH_PANEL_VIEW_NEXT)
			index = (picker.view + 1u) % views;
		else if (index >= views)
			return LESH_ERR_INVAL;
		if (index == picker.view)
			return LESH_OK;
		picker.view = static_cast<std::uint16_t>(index);
		if (!ask_picker(editor, false)) {
			close_picker(editor);
			return LESH_ERR_NOTFOUND;
		}
		return LESH_OK;
	}
	lesh::leshper::state& target = *editor->target;
	panel_slot_state* slot = acting_panel(target);
	if (slot == nullptr)
		return LESH_ERR_NOTFOUND;
	const panel_definition* def = definition_of(editor, *slot);
	if (def == nullptr || def->views.empty())
		return LESH_ERR_NOTFOUND;
	const std::size_t views = def->views.size();
	if (index == LESH_PANEL_VIEW_NEXT)
		index = static_cast<uint32_t>((slot->view + 1u) % views);
	else if (index >= views)
		return LESH_ERR_INVAL;
	slot->view = static_cast<std::uint16_t>(index);
	++target.panels.revision;
	if (source_of(*def, *slot) == 0)
		return LESH_OK;
	if (!ask_panel(editor, *slot, false)) {
		close_panel_at(editor, index_of(target.panels, *slot));
		return LESH_ERR_NOTFOUND;
	}
	return LESH_OK;
}

int32_t lesh_panel_cycle_filter(lesh_editor* editor) {
	LESH_EDITOR_HANDLE(editor);
	if (picker_open(editor))
		return picker_cycle_filter(editor);
	lesh::leshper::state& target = *editor->target;
	panel_slot_state* slot = acting_panel(target);
	if (slot == nullptr)
		return LESH_ERR_NOTFOUND;
	const panel_definition* def = definition_of(editor, *slot);
	if (def == nullptr || source_of(*def, *slot) == 0)
		return LESH_OK;
	++slot->filter;   // the host wraps it into the source's range
	slot->selected = 0;
	slot->first = 0;
	if (!ask_panel(editor, *slot, false)) {
		close_panel_at(editor, index_of(target.panels, *slot));
		return LESH_ERR_NOTFOUND;
	}
	return LESH_OK;
}

int32_t lesh_panel_accept(lesh_editor* editor, uint32_t how) {
	LESH_EDITOR_HANDLE(editor);
	if (how != LESH_PANEL_ACCEPT_EDIT && how != LESH_PANEL_ACCEPT_RUN)
		return LESH_ERR_INVAL;
	if (picker_open(editor)) {
		const int32_t status = picker_accept(editor);
		if (status != LESH_OK || how != LESH_PANEL_ACCEPT_RUN)
			return status;
		lesh_invocation none{};
		return lesh_action_invoke(editor, "accept_line", &none);
	}
	lesh::leshper::state& target = *editor->target;
	panel_slot_state* slot = acting_panel(target);
	if (slot == nullptr)
		return LESH_ERR_NOTFOUND;
	const panel_definition* def = definition_of(editor, *slot);
	if (def == nullptr)
		return LESH_ERR_NOTFOUND;
	const lesh::leshper::panel_cell* cell = selected_cell(target, *slot, value_column_of(*def, *slot));
	if (cell == nullptr)
		return LESH_ERR_NOTFOUND;
	// THE SPAN THE OPEN NAMED (the whole line), cursor after the value.
	const std::string_view text{editor->staged};
	std::size_t begin = snap_back(text, slot->replace_from.byte_offset());
	std::size_t end = snap_forward(text, slot->replace_to.byte_offset());
	if (end < begin)
		std::swap(begin, end);
	editor->staged.replace(begin, end - begin, cell->text);
	editor->staged_cursor = begin + cell->text.size();
	editor->buffer_written = true;
	editor->cursor_written = true;
	close_panel_at(editor, index_of(target.panels, *slot), true);
	if (how == LESH_PANEL_ACCEPT_RUN) {
		lesh_invocation none{};
		return lesh_action_invoke(editor, "accept_line", &none);
	}
	return LESH_OK;
}

int32_t lesh_panel_pick(lesh_editor* editor, uint32_t n) {
	LESH_EDITOR_HANDLE(editor);
	if (n < 1 || n > 9)
		return LESH_ERR_INVAL;
	lesh::leshper::state& target = *editor->target;
	if (picker_open(editor)) {
		lesh::leshper::picker_state& picker = target.picker;
		// B12: a quick pick takes a number the panel DRAWS.
		if (!picker.options.numbers)
			return LESH_ERR_NOTFOUND;
		const std::size_t row = picker.first + (n - 1);
		if (row >= picker.total || n - 1 >= picker.row_count)
			return LESH_ERR_NOTFOUND;
		picker.selected = row;
		return lesh_panel_accept(editor, LESH_PANEL_ACCEPT_EDIT);
	}
	panel_slot_state* slot = acting_panel(target);
	if (slot == nullptr)
		return LESH_ERR_NOTFOUND;
	const panel_window& window = target.panels.window_of(*slot);
	const std::size_t row = window.first + (n - 1);
	if (row >= window.total || n - 1 >= window.row_count())
		return LESH_ERR_NOTFOUND;
	slot->selected = row;
	return lesh_panel_accept(editor, LESH_PANEL_ACCEPT_EDIT);
}

int32_t lesh_panel_status(lesh_editor* editor, int32_t* open_out, uint32_t* panel_out,
                          uint32_t* view_out, uint32_t* filter_out, size_t* total_out,
                          size_t* selected_out) {
	LESH_EDITOR_HANDLE(editor);
	lesh::leshper::state& target = *editor->target;
	if (picker_open(editor)) {
		const lesh::leshper::picker_state& picker = target.picker;
		if (open_out != nullptr)
			*open_out = 1;
		if (panel_out != nullptr)
			*panel_out = picker.definition;
		if (view_out != nullptr)
			*view_out = picker.view;
		if (filter_out != nullptr)
			*filter_out = picker.filter;
		if (total_out != nullptr)
			*total_out = picker.total;
		if (selected_out != nullptr)
			*selected_out = picker.selected;
		return LESH_OK;
	}
	const panel_slot_state* slot = acting_panel(target);
	if (open_out != nullptr)
		*open_out = slot == nullptr ? 0 : 1;
	if (panel_out != nullptr)
		*panel_out = slot == nullptr ? 0 : slot->definition;
	if (view_out != nullptr)
		*view_out = slot == nullptr ? 0 : slot->view;
	if (filter_out != nullptr)
		*filter_out = slot == nullptr ? 0 : slot->filter;
	if (total_out != nullptr)
		*total_out = slot == nullptr ? 0 : target.panels.window_of(*slot).total;
	if (selected_out != nullptr)
		*selected_out = slot == nullptr ? 0 : slot->selected;
	return LESH_OK;
}

int32_t lesh_panel_selected(lesh_editor* editor, uint32_t column, char* out, size_t capacity,
                            size_t* length_out) {
	LESH_EDITOR_HANDLE(editor);
	lesh::leshper::state& target = *editor->target;
	if (picker_open(editor)) {
		const lesh::leshper::picker_state& picker = target.picker;
		const std::size_t row = picker.selected_row();
		if (column != 0 || row >= picker.row_count) {
			if (length_out != nullptr)
				*length_out = 0;
			return LESH_ERR_NOTFOUND;
		}
		return copy_out(picker.rows[row].text, out, capacity, length_out);
	}
	const panel_slot_state* slot = acting_panel(target);
	const lesh::leshper::panel_cell* cell =
		slot == nullptr ? nullptr : selected_cell(target, *slot, column);
	if (cell == nullptr) {
		if (length_out != nullptr)
			*length_out = 0;
		return LESH_ERR_NOTFOUND;
	}
	return copy_out(cell->text, out, capacity, length_out);
}

// --- Option sets (ADR-0023 section 6, step 5) -------------------------------

int32_t lesh_panel_id(lesh_registry* registry, const char* name, size_t name_length,
                      uint32_t* id_out) {
	if (registry == nullptr || (name == nullptr && name_length != 0))
		return LESH_ERR_INVAL;
	const std::uint32_t id = registry->panels.id_of(std::string_view{name, name_length});
	if (id_out != nullptr)
		*id_out = id;
	return id == 0 ? LESH_ERR_NOTFOUND : LESH_OK;
}

int32_t lesh_panel_open_as(lesh_editor* editor, uint32_t panel, const char* action,
                           size_t action_length) {
	LESH_EDITOR_HANDLE(editor);
	if (action == nullptr && action_length != 0)
		return LESH_ERR_INVAL;
	if (editor->registry == nullptr)
		return LESH_ERR_NOTFOUND;
	const panel_definition* def = editor->registry->panels.find(panel);
	if (def == nullptr)
		return LESH_ERR_INVAL;
	const lesh::leshper::panel_options options =
		def->options_for(std::string_view{action, action_length});
	const std::string_view line{editor->staged};
	std::size_t length = 0;
	switch (options.query) {
		case lesh::leshper::panel_query::empty: break;
		case lesh::leshper::panel_query::line: length = line.size(); break;
		case lesh::leshper::panel_query::prefix:
			length = snap_back(line, std::min(editor->staged_cursor, line.size()));
			break;
	}
	// The query is a copy: the open stages nothing, but it is the line's bytes.
	const lesh::tl::small_string query{line.substr(0, length)};
	if (def->picker_lane)
		return open_picker_panel(editor, panel, def->config.source, query.data(), query.size(),
		                         &options);
	return lesh_panel_open(editor, panel, query.data(), query.size());
}

namespace {

// Checks `action` against `panel`'s sets: "" always, else one it has.
bool panel_has_action(const panel_definition& def, std::string_view action) noexcept {
	if (action.empty())
		return true;
	for (const lesh::leshper::panel_action_options& one : def.actions)
		if (std::string_view{one.action} == action)
			return true;
	return false;
}

// Whose fields a `row` template of `panel` names (#414).
lesh::leshper::row_fields panel_row_fields(uint32_t panel) noexcept {
	return panel == LESH_PANEL_DIRECTORIES ? lesh::leshper::row_fields::directories
	                                       : lesh::leshper::row_fields::history;
}

} // namespace

int32_t lesh_panel_option_check(lesh_registry* registry, uint32_t panel, const char* action,
                                size_t action_length, const char* name, size_t name_length,
                                const char* value, size_t value_length, uint32_t* which_out) {
	if (which_out != nullptr)
		*which_out = 0;
	if ((action == nullptr && action_length != 0) || (name == nullptr && name_length != 0)
	    || (value == nullptr && value_length != 0))
		return LESH_ERR_INVAL;
	if (registry != nullptr) {
		const panel_definition* def = registry->panels.find(panel);
		if (def == nullptr)
			return LESH_ERR_INVAL;
		if (!panel_has_action(*def, std::string_view{action, action_length})) {
			if (which_out != nullptr)
				*which_out = 1;
			return LESH_ERR_NOTFOUND;
		}
	}
	lesh::leshper::panel_options scratch;
	bool known = false;
	const std::uint32_t bit = lesh::leshper::parse_panel_option(
		scratch, std::string_view{name, name_length}, std::string_view{value, value_length}, &known,
		panel_row_fields(panel));
	if (!known)
		return LESH_ERR_NOTFOUND;
	return bit == 0 ? LESH_ERR_INVAL : LESH_OK;
}

int32_t lesh_panel_option_set(lesh_registry* registry, uint32_t panel, const char* action,
                              size_t action_length, const char* name, size_t name_length,
                              const char* value, size_t value_length) {
	if (registry == nullptr)
		return LESH_ERR_INVAL;
	const int32_t checked = lesh_panel_option_check(registry, panel, action, action_length, name,
	                                                name_length, value, value_length, nullptr);
	if (checked != LESH_OK)
		return checked;
	panel_definition& def = *registry->panels.find(panel);
	const std::string_view which{action, action_length};
	lesh::leshper::panel_options* into = &def.user;
	std::uint32_t* bits = &def.user_set;
	if (!which.empty()) {
		lesh::leshper::panel_action_options* entry = def.action_entry(which);
		into = &entry->own;
		bits = &entry->own_set;
	}
	*bits |= lesh::leshper::parse_panel_option(*into, std::string_view{name, name_length},
	                                           std::string_view{value, value_length}, nullptr,
	                                           panel_row_fields(panel));
	def.resolve_options();
	return LESH_OK;
}

int32_t lesh_panel_option_get(lesh_registry* registry, uint32_t panel, const char* action,
                              size_t action_length, const char* name, size_t name_length,
                              char* out, size_t capacity, size_t* length_out) {
	if (registry == nullptr || (action == nullptr && action_length != 0)
	    || (name == nullptr && name_length != 0))
		return LESH_ERR_INVAL;
	const panel_definition* def = registry->panels.find(panel);
	if (def == nullptr)
		return LESH_ERR_INVAL;
	const std::string_view which{action, action_length};
	if (!panel_has_action(*def, which))
		return LESH_ERR_NOTFOUND;
	lesh::tl::small_string text;
	if (!lesh::leshper::format_panel_option(def->options_for(which),
	                                        std::string_view{name, name_length}, text,
	                                        panel_row_fields(panel)))
		return LESH_ERR_NOTFOUND;
	return copy_out(text, out, capacity, length_out);
}

namespace {

std::size_t panel_role_index(std::string_view name) noexcept {
	for (std::size_t r = 0; r < lesh::leshper::panel_role_count; ++r)
		if (lesh::leshper::panel_roles[r].name == name)
			return r;
	return lesh::leshper::panel_role_count;
}

} // namespace

int32_t lesh_panel_style_check(const char* role, size_t role_length, const char* spec,
                               size_t spec_length) {
	if ((role == nullptr && role_length != 0) || (spec == nullptr && spec_length != 0))
		return LESH_ERR_INVAL;
	if (panel_role_index(std::string_view{role, role_length}) == lesh::leshper::panel_role_count)
		return LESH_ERR_NOTFOUND;
	if (spec_length == 0)
		return LESH_OK;
	return lesh_style_check(spec, spec_length) == LESH_OK ? LESH_OK : LESH_ERR_INVAL;
}

int32_t lesh_panel_style_set(lesh_registry* registry, uint32_t panel, const char* role,
                             size_t role_length, const char* spec, size_t spec_length) {
	if (registry == nullptr)
		return LESH_ERR_INVAL;
	panel_definition* def = registry->panels.find(panel);
	if (def == nullptr)
		return LESH_ERR_INVAL;
	const int32_t checked = lesh_panel_style_check(role, role_length, spec, spec_length);
	if (checked != LESH_OK)
		return checked;
	const std::size_t at = panel_role_index(std::string_view{role, role_length});
	if (spec_length == 0) {
		def->config.styles[at] = 0;
		return LESH_OK;
	}
	uint32_t fg = 0;
	uint32_t bg = 0;
	uint32_t attrs = 0;
	if (lesh_style_parse(spec, spec_length, &fg, &bg, &attrs) != LESH_OK)
		return LESH_ERR_INVAL;
	uint32_t id = 0;
	const int32_t interned = lesh_style_intern_pen(registry, fg, bg, attrs, &id);
	if (interned != LESH_OK)
		return interned;
	def->config.styles[at] = id;
	return LESH_OK;
}

int32_t lesh_panel_save(lesh_registry* registry, uint32_t panel, uint64_t* token_out) {
	if (registry == nullptr || token_out == nullptr)
		return LESH_ERR_INVAL;
	const panel_definition* def = registry->panels.find(panel);
	if (def == nullptr)
		return LESH_ERR_INVAL;
	lesh_registry::panel_saved& saved = registry->panel_saves.emplace_back();
	saved.token = registry->next_panel_save++;
	saved.panel = panel;
	saved.user = def->user;
	saved.user_set = def->user_set;
	saved.actions = def->actions;
	saved.styles = def->config.styles;
	*token_out = saved.token;
	return LESH_OK;
}

namespace {

std::size_t saved_at(const lesh_registry& registry, std::uint64_t token) noexcept {
	for (std::size_t i = 0; i < registry.panel_saves.size(); ++i)
		if (registry.panel_saves[i].token == token)
			return i;
	return registry.panel_saves.size();
}

} // namespace

int32_t lesh_panel_restore(lesh_registry* registry, uint64_t token) {
	if (registry == nullptr)
		return LESH_ERR_INVAL;
	const std::size_t at = saved_at(*registry, token);
	if (at == registry->panel_saves.size())
		return LESH_ERR_NOTFOUND;
	lesh_registry::panel_saved& saved = registry->panel_saves[at];
	if (panel_definition* def = registry->panels.find(saved.panel)) {
		def->user = saved.user;
		def->user_set = saved.user_set;
		def->actions = saved.actions;
		def->config.styles = saved.styles;
		def->resolve_options();
	}
	registry->panel_saves.erase(registry->panel_saves.begin() + static_cast<std::ptrdiff_t>(at));
	return LESH_OK;
}

int32_t lesh_panel_discard(lesh_registry* registry, uint64_t token) {
	if (registry == nullptr)
		return LESH_ERR_INVAL;
	const std::size_t at = saved_at(*registry, token);
	if (at == registry->panel_saves.size())
		return LESH_ERR_NOTFOUND;
	registry->panel_saves.erase(registry->panel_saves.begin() + static_cast<std::ptrdiff_t>(at));
	return LESH_OK;
}

} // extern "C"

// ===========================================================================
// The loop side.
// ===========================================================================

namespace lesh::leshper {
namespace {

// Diffs the staged bytes against the buffer and answers the ONE replacement
// that explains the difference: common prefix off the front, common suffix off
// the back, whatever is left in the middle.
//
// One replacement is the whole point. An action that edited six times, or set
// the buffer wholesale, or edited and changed its mind, all arrive here as one
// record - which is what makes "one undo entry, one generation bump" (#92,
// A-12) a property of the commit rather than of the action's manners.
struct difference {
	std::size_t from = 0;
	std::size_t to = 0;
	std::string_view inserted;
	bool any = false;
};

difference diff_of(std::string_view was, std::string_view now) noexcept {
	if (was == now)
		return difference{};
	std::size_t prefix = 0;
	const std::size_t shortest = was.size() < now.size() ? was.size() : now.size();
	while (prefix < shortest && was[prefix] == now[prefix])
		++prefix;
	std::size_t suffix = 0;
	while (suffix < shortest - prefix && was[was.size() - 1 - suffix] == now[now.size() - 1 - suffix])
		++suffix;
	difference d;
	d.from = prefix;
	d.to = was.size() - suffix;
	d.inserted = now.substr(prefix, now.size() - suffix - prefix);
	d.any = true;
	return d;
}

} // namespace

bool handle_is_live(const editor_handle* handle) noexcept {
	return handle != nullptr && handle->live() && handle->target != nullptr;
}

bool token_is_live(const request_token* token) noexcept {
	return token != nullptr && token->live();
}

int32_t loop_harness::open_picker(state& target, std::uint32_t source, std::string_view query) {
	// The handle is live for exactly this call, as an action's is. The picker
	// verbs write `target.picker` and the keymap stack directly and stage
	// nothing, so no commit follows.
	_handle.target = &target;
	_handle.registry = _registry;
	_handle.call_token = ++_registry->calls;
	const int32_t status = lesh_picker_open(&_handle, source, query.data(), query.size());
	_handle.call_token = 0;
	return status;
}

void loop_harness::close_picker(state& target) {
	if (!target.picker.active)
		return;
	_handle.target = &target;
	_handle.registry = _registry;
	_handle.call_token = ++_registry->calls;
	(void)lesh_picker_close(&_handle);
	_handle.call_token = 0;
}

action_result loop_harness::invoke(state& target, std::string_view name,
                                   const invocation& how) {
	action_result result;

	const auto found = _registry->actions.find(name);
	if (!found) {
		result.status = LESH_ERR_NOTFOUND;
		return result;
	}

	const generation before = target.gen;
	const position cursor_before = target.cursor;
	// The last undo step is the open list's own (`pager_state::stepped`).
	const bool row_step = target.pager.stepped && target.pager.line == target.gen;
	const bool row_as_typed = target.pager.written && !row_step && target.pager.line == target.gen;
	const position typed_end = target.pager.replace_to;
	// THE PAGER'S IDENTITY, for the repaint rule at the bottom (#214). A pager
	// open, cycle, re-list or close changes neither the generation nor the
	// cursor - the two things that rule compares - so without this snapshot the
	// menu waited, invisible, for the next unrelated repaint, and Tab read as a
	// hang. Sizes rather than contents: every mutation the pager can undergo
	// moves at least one of these four. (The filter's size was the fifth until
	// #230 retired it; a typed character now edits the buffer, which the
	// generation half of the rule already sees.)
	const bool pager_open_before = target.pager.open;
	const std::size_t pager_selected_before = target.pager.selected;
	const std::uint16_t pager_scroll_before = target.pager.scroll_row;
	const std::size_t pager_count_before = target.pager.candidates.size();
	// The picker's, the same rule with one integer (#251): its query is not the
	// buffer, so a typed character moves neither half of the rule below.
	const std::uint64_t picker_revision_before = target.picker.revision;
	// And the panels' (ADR-0023), the same one integer.
	const std::uint64_t panels_revision_before = target.panels.revision;

	// The handle is a member, reused: dispatch happens once per keystroke and
	// N-2 wants the hot path free of allocation the loop did not have to do.
	_handle.target = &target;
	_handle.registry = _registry;
	_handle.staged.assign(target.buffer.text());
	_handle.staged_cursor = target.cursor.byte_offset();
	_handle.buffer_written = false;
	_handle.cursor_written = false;
	_handle.staged_anchor = target.selection_anchor().byte_offset();
	_handle.staged_selection_active = target.selection_active();
	_handle.selection_written = false;
	_handle.pushed_input.clear();
	// What is on screen, for an accepting action to read (#133), needs no field
	// here: it is `target.proposals`, and `target` is set above (#144).
	_handle.dismissed_kind = 0;
	_handle.dismiss_requested = false;
	_handle.overlay_dismiss_requested = false;
	// Cleared per call and not per Tab: an action that did not ask for a
	// completion must not read the last one's candidates back (#139). It is a
	// view since #168 Phase B, so clearing it costs nothing and the CAPACITY that
	// used to be the reason this is a member lives in the host's own storage.
	_handle.completion = lesh::leshper::completion_candidates{};
	_handle.completion_ran = false;
	_handle.automatic = false;
	_handle.by_key = false;
	_handle.no_row = false;
	_handle.placed = false;
	_handle.as_typed = false;
	_handle.on_blank = false;
	_handle.history_landed = false;
	_handle.outcome = static_cast<std::uint8_t>(loop_outcome::none);
	_handle.exit_status = 0;
	_handle.depth = 0;
	_handle.call_token = ++_registry->calls;

	lesh_invocation crossing{};
	// The registry's own key: already NUL-terminated, stable for the call, and
	// not a copy that could disagree with the name dispatch actually matched.
	crossing.action_name = found->name;
	crossing.keys = how.keys.empty() ? nullptr : how.keys.data();
	crossing.keys_length = how.keys.size();
	crossing.numeric_argument = how.numeric_argument;
	crossing.has_numeric_argument = how.has_numeric_argument ? 1 : 0;
	crossing.key = how.key;

	result.status = found->fn(&_handle, &crossing, found->userdata);

	// The action is done, so the handle is dead from here: an accessor called on
	// it now fires the debug assertion, which is the half of "valid only for the
	// receiving call" that a check can catch. What follows is the loop reading
	// its own staging area, which it owns and which no handle guards.
	_handle.call_token = 0;

	if (_handle.as_typed && !_handle.placed) [[unlikely]] {
		_handle.staged.assign(target.buffer.text());
		_handle.staged_cursor = target.cursor.byte_offset();
	}
	// ONE UNDO STEP FOR EVERY ROW PASSED THROUGH: a swap is written over the line
	// as it was typed, not over the row before it.
	const bool swaps = _handle.placed && row_step && _handle.staged != target.buffer.text();
	if (swaps)
		(void)target.undo_one();
	// Where the row was what was typed, undo goes back to behind it, and not to
	// behind the blank after it.
	else if (_handle.placed && row_as_typed)
		target.cursor = typed_end;

	const difference change = diff_of(target.buffer.text(), _handle.staged);

	// F-4's coalescing rule, decided from what the action DID rather than from
	// which action it was. The loop has no names to go by and does not need any:
	// a typing run is a run of KEYSTROKES, and the commit can recognise one
	// without being told which action produced it.
	//
	// A keystroke leaves three marks together, and all three are checked here
	// because a block write can wear any two of them:
	//
	//   it is a plain insertion at one point - nothing removed;
	//   it is ONE grapheme cluster - a key produces one, F-3's unit;
	//   the bytes ARE the key that dispatched the action (`how.keys`) - which is
	//   `self_insert`'s whole definition, and is what a candidate cannot fake.
	//
	// The third is the one #146 turns on. An accepted autosuggestion is shaped
	// exactly like a plain insertion at the cursor - #121 said the same of a
	// paste - so length was the only thing separating them, and length fails at
	// the case that matters: accepting `gitk` over `git` writes a single `k`.
	// What never coincides is the text: an accept arrives under `<Right>` or
	// `<Tab>`, which contribute no bytes at all (`encoded_keys_as_text`), and an
	// accept bound to a printable would still have to suggest exactly that
	// character to be mistaken for it.
	//
	// AND THE RUN IS BROKEN ON BOTH SIDES, #121's ruling applied here. Breaking
	// only before stops a block write from extending the preceding run;
	// apply_edit's record() would then re-arm coalescing behind it - a plain
	// insertion is a plain insertion to the history - and the next typed
	// character would fold into the acceptance. Accepting is its own undo step,
	// full stop.
	const bool typed_keystroke =
		change.any && change.from == change.to && !change.inserted.empty()
		&& change.inserted == how.keys
		&& lesh::grapheme::next_boundary(change.inserted, 0) == change.inserted.size();
	if (!typed_keystroke)
		target.undo.break_coalescing();

	if (change.any) {
		// Where the cursor ends up, recorded on the undo entry so F-4's "undo
		// restores text AND cursor" survives the trip. `staged_cursor` is the
		// cursor the action left behind - moved by every write to the end of the
		// replacement, which is where every built-in wants it, and moved again by
		// any explicit lesh_cursor_set. An action that only replaced the whole
		// buffer moved it nowhere, and it stays where the user had it, clamped.
		const position landing =
			position::from_byte_offset(snap_back(_handle.staged, _handle.staged_cursor));
		apply_edit(target, position::from_byte_offset(change.from),
		           position::from_byte_offset(change.to), change.inserted, &landing);
		// The second half of the both-sides break. See above.
		if (!typed_keystroke)
			target.undo.break_coalescing();
		result.buffer_changed = true;
	} else if (_handle.cursor_written) {
		target.cursor = position::from_byte_offset(snap_back(target.buffer.text(),
		                                                     _handle.staged_cursor));
	}
	if (_handle.placed) {
		// A row that is just what was typed leaves no step, and the line changed.
		if (swaps && !change.any) {
			target.gen.bump();
			result.buffer_changed = true;
		}
		if (target.pager.written) {
			target.pager.stepped = change.any || (row_step && !swaps);
			target.pager.line = target.gen;
		}
	}

	if (_handle.on_blank || result.buffer_changed) {
		target.on_blank = _handle.on_blank;
		target.on_blank_line = target.gen;
		target.on_blank_at = target.cursor;
	}

	// The selection, committed AFTER the edit, and only when the action wrote
	// one. An action that did not touch it has had its anchor carried across the
	// edit by apply_edit's marker rules already; an action that did wrote offsets
	// against the staged text, which is the text the buffer now holds, so the
	// staged anchor is the one that means what the action meant.
	if (_handle.selection_written) {
		target.set_selection(
			position::from_byte_offset(snap_back(target.buffer.text(), _handle.staged_anchor)),
			_handle.staged_selection_active);
	}

	// THE WALK'S STAMP (#253), after the commit so it is the generation the
	// recall produced. A recall of the text already in the buffer changed
	// nothing and bumped nothing, and the stamp is still right.
	if (_handle.history_landed)
		target.walk.landed = target.gen;

	if (!_handle.pushed_input.empty())
		target.pending.injected += _handle.pushed_input;

	// The dismissal, honoured after the commit (#133). The WHOLE batch goes, not
	// the proposal alone: the drawn half of a suggestion is its virtual text, and
	// a dismissal that left that on screen would have dismissed nothing the user
	// can see - so `dismiss` takes the decorations too, in one call rather than
	// in two a caller has to remember to pair.
	//
	// AND IT ASKS FOR A REPAINT (#144). A dismissal that dropped something
	// changed what is on screen while changing neither the buffer nor the cursor,
	// so the rule below - which asks by comparing those two - would have left the
	// suggestion painted until something else happened to redraw.
	if (_handle.dismiss_requested
	    && target.proposals.dismiss(_handle.dismissed_kind, target.marks))
		result.produced.push_back(render_request{});

	// Escape over an overlay (#270), after the commit for the same reason: the
	// generation it is dismissed at is the one the action's writes produced.
	// Only a box that is SHOWING is dismissed, so Escape on a bare line marks
	// nothing and repaints nothing.
	if (_handle.overlay_dismiss_requested && visible_overlay(target) != nullptr) {
		target.marks.dismiss_overlay(target.gen.value());
		result.produced.push_back(render_request{});
	}

	result.outcome = static_cast<loop_outcome>(_handle.outcome);
	result.exit_status = _handle.exit_status;
	// EMITTED, NOT LATCHED (#168). The outcome an action requested leaves as an
	// effect, which is the one channel out of a turn: `invoke_action` folds
	// `produced` into what `step` returns, so a bound `accept_line` reaches the
	// host down the same path a repaint does, and the host is spared reaching
	// back into the editor for it. `result.outcome` stays as the answer to "what
	// did this call ask for", which is what a direct caller of `invoke` reads.
	switch (result.outcome) {
		case loop_outcome::none:
			break;
		case loop_outcome::accept_line:
			result.produced.push_back(line_accepted{});
			break;
		case loop_outcome::cancel_line:
			result.produced.push_back(line_cancelled{});
			break;
		case loop_outcome::exit:
			result.produced.push_back(end_of_file{result.exit_status});
			break;
		case loop_outcome::recursive_edit:
			result.produced.push_back(recursive_edit_request{});
			break;
		case loop_outcome::run_shell_function:
			// AFTER THE COMMIT ABOVE, so the generation is the one the committed
			// writes produced and the function reads the buffer the user sees.
			result.produced.push_back(run_shell_function{_handle.shell_function, target.gen});
			break;
	}
	result.cursor_moved = target.cursor != cursor_before;
	_handle.target = nullptr;
	// The handle is dead, and so is what it was pointing an ABI reader at. The
	// candidates went to the pager while the action was running; what is cleared
	// here is the flag that would let a stashed handle read them back. (The
	// borrowed `applied` pointer this also used to null is gone - #144 moved the
	// proposal view onto `state`, where every dispatch path already points.)
	_handle.completion_ran = false;

	// The same rule the enum path follows: an action that changed nothing asks
	// for nothing, a mutation asks the reactors to recompute, and a bare cursor
	// move asks only for a redraw (A-10). The pager is the third thing on screen
	// that an action can move (#214), and it asks ONLY for the redraw: a menu is
	// not a buffer mutation, so the reactors have nothing to recompute.
	const bool pager_changed = target.pager.open != pager_open_before
	                           || target.pager.selected != pager_selected_before
	                           || target.pager.scroll_row != pager_scroll_before
	                           || target.pager.candidates.size() != pager_count_before
	                           || _handle.automatic
	                           || target.picker.revision != picker_revision_before
	                           || target.panels.revision != panels_revision_before;
	if (target.gen != before || result.cursor_moved || pager_changed) {
		result.produced.push_back(render_request{});
		if (target.gen != before)
			result.produced.push_back(worker_request{target.gen});
	}
	return result;
}

tl::vector<reactor_batch> loop_harness::react(const state& target, std::uint32_t kinds) {
	lesh::tl::vector<reactor_batch> batches;
	_superseded.store(false, std::memory_order_relaxed);

	for (const auto& [name, entry] : _registry->reactors) {
		if ((entry.event_mask & kinds) == 0)
			continue;

		reactor_batch batch;
		batch.reactor = name;
		batch.computed_against = target.gen;
		batch.event_kind = kinds;

		request_token token;
		token.buffer.assign(target.buffer.text());
		token.cursor = target.cursor.byte_offset();
		// The derived region, snapshotted with everything else (#96). Reported
		// even when inactive, on the same reasoning lesh_selection_get gives: the
		// anchor outlives deactivation and the flag is the separate question.
		{
			const std::size_t anchor = target.selection_anchor().byte_offset();
			const std::size_t head = token.cursor;
			token.selection_start = anchor < head ? anchor : head;
			token.selection_end = anchor < head ? head : anchor;
			token.selection_active = target.selection_active();
		}
		token.computed_against = target.gen;
		token.event_kind = kinds;
		token.superseded = &_superseded;
		token.host = _registry->host;
		token.spans = &batch.spans;
		token.texts = &batch.texts;
		token.proposals = &batch.proposals;
		token.overlay = &batch.overlay;
		token.wake_in = &batch.wake_in;
		batch.priority = entry.rank();
		token.call_token = ++_registry->calls;

		batch.status = entry.fn(&token, entry.userdata);

		token.call_token = 0;
		batches.push_back(std::move(batch));
	}
	return batches;
}

// The one applier (#144). See the argument in registry.h.
std::uint32_t intern_timer_action(registry& reg, std::string_view name) {
	for (std::size_t i = 0; i < reg.timer_actions.size(); ++i) {
		if (reg.timer_actions[i] == name)
			return static_cast<std::uint32_t>(i);
	}
	reg.timer_actions.emplace_back(name);
	return static_cast<std::uint32_t>(reg.timer_actions.size() - 1);
}

std::string_view timer_action_name(const registry& reg, std::uint32_t handle) noexcept {
	if (handle >= reg.timer_actions.size())
		return {};
	return reg.timer_actions[handle];
}

bool apply_batch(state& target, reactor_batch& batch) {
	bool changed = false;
	return apply_batch(target, batch, changed);
}

bool apply_batch(state& target, reactor_batch& batch, bool& changed) {
	changed = false;
	// N-4, and the only place it is decided. There is no other applier and no
	// other way in, so a stale batch is not rejected here so much as it has
	// nowhere else to go.
	if (!(batch.computed_against == target.gen))
		return false;
	// THE EMITTING REACTOR IS THE NAMESPACE, on both halves (ADR-0008): a new
	// batch from a reactor replaces that reactor's decorations and that reactor's
	// offers, and touches nobody else's. Both stores swap rather than copy, so
	// the batch goes back to the pool carrying the storage the layer had.
	const bool marked = target.marks.apply(batch.reactor, batch.spans, batch.texts,
	                                       batch.overlay, batch.priority);
	// Swapped as well, so what comes back is what the layer held: non-empty on
	// either side is an offer that appeared or went.
	const bool offered = !batch.proposals.empty();
	target.proposals.apply(batch.reactor, batch.proposals);
	changed = marked || offered || !batch.proposals.empty();
	return true;
}

void install_builtin_panels(registry& reg) {
	struct builtin {
		std::string_view name;
		std::uint32_t id;
		std::uint32_t source;
		std::string_view keys;
	};
	static constexpr builtin panels[] = {
		{"history", LESH_PANEL_HISTORY, LESH_PICKER_HISTORY, keymap_registry::history},
		{"directories", LESH_PANEL_DIRECTORIES, LESH_PICKER_DIRECTORIES, keymap_registry::picker},
	};
	for (const builtin& one : panels) {
		// TODAY'S OPTION SET (#251) is the definition's default: ten rows below
		// the line, at most half the screen, the query on the edit line, the
		// source's first filter.
		panel_config config;
		config.placement = panel_placement::below;
		config.focusable = true;
		config.modal = true;
		config.source = one.source;
		config.keys.assign(one.keys);
		config.component =
			one.id == LESH_PANEL_HISTORY ? ui_component::history : ui_component::dirs;
		const std::uint32_t id = reg.panels.define(one.name, config);
		LESH_ASSERT(id == one.id);
		panel_definition& def = *reg.panels.find(id);
		make_picker_panel(def);
		def.builtin_options = panel_options{};
		def.picker_lane = true;
		if (id == LESH_PANEL_HISTORY) {
			// TWO ACTIONS, TWO SETS (B9). Ctrl-R's is today's list. `history_up`'s
			// is the owner's atuin-like panel: 35 rows clamped to the screen,
			// newest at the bottom over a query row typed from the line's prefix,
			// numbered for Alt-1..9, with the duration and age columns, the key
			// hints and the Search | Inspect strip.
			panel_action_options& search = def.actions.emplace_back();
			search.action.assign("history_search");
			search.builtin = panel_options{};
			panel_action_options& up = def.actions.emplace_back();
			up.action.assign("history_up");
			panel_options& b9 = up.builtin;
			b9.height = 35;
			b9.max_permille = 1000;
			b9.input_on_line = false;
			b9.reverse = true;
			b9.numbers = true;
			b9.hints = true;
			b9.tabs = true;
			b9.query = panel_query::prefix;
			b9.column_count = 3;
			b9.columns = {panel_field::duration, panel_field::age, panel_field::command,
			              panel_field::command, panel_field::command};
		}
		def.resolve_options();
	}
}

// ---------------------------------------------------------------------------
// action_table
// ---------------------------------------------------------------------------

std::optional<action_table::action> action_table::find_default(std::string_view name) const noexcept {
	const bool original = name.starts_with('.');
	if (original)
		name.remove_prefix(1);
	const std::uint32_t hash = default_action_hash(name);
	for (std::size_t i = 0; i < _default_sets; ++i)
		if (const default_action* const row = _defaults[i].set.find(name, hash))
			return action{row->fn, row->userdata != nullptr ? row->userdata : _defaults[i].userdata,
			              original ? row->dotted : row->name()};
	return std::nullopt;
}

std::optional<action_table::action> action_table::find(std::string_view name) const noexcept {
	if (_own.size() != 0)
		if (const entry* const own = _own.find(name))
			return own->fn != nullptr ? std::optional{action{own->fn, own->userdata, own->name.c_str()}}
			                          : std::nullopt;
	return find_default(name);
}

void action_table::define(std::string_view name, lesh_action_fn fn, void* userdata) {
	const auto put = [&](std::string_view as) {
		entry& own = *_own.try_emplace(as).first;
		own.fn = fn;
		own.userdata = userdata;
		own.name.assign(as);
	};
	if (!find(name)) {
		// First definition: it is also the unshadowable original.
		tl::small_string original{"."};
		original.append(name);
		put(original);
		_listed = false;
	}
	put(name);
}

bool action_table::remove(std::string_view name) {
	if (!find(name))
		return false;
	tl::small_string original{"."};
	original.append(name);
	for (const std::string_view one : {name, std::string_view{original}}) {
		if (find_default(one))
			_own.insert_or_assign(one, entry{});
		else if (entry* const own = _own.find(one))
			_own.erase(own);
	}
	_listed = false;
	return true;
}

void action_table::add_defaults(const default_action_set& set, void* userdata) {
	LESH_ASSERT(_default_sets < _defaults.size());
	_defaults[_default_sets++] = {set, userdata};
	_listed = false;
}

const tl::vector<std::string_view>& action_table::names() const {
	if (_listed)
		return _names;
	_names.clear();
	for (std::size_t i = 0; i < _default_sets; ++i)
		for (std::size_t row = 0; row < _defaults[i].set.count; ++row) {
			const default_action& one = _defaults[i].set.rows[row];
			for (const std::string_view name : {std::string_view{one.dotted}, std::string_view{one.name()}})
				if (_own.find(name) == nullptr)
					_names.push_back(name);
		}
	_own.for_each([&](std::string_view name, const entry& own) {
		if (own.fn != nullptr)
			_names.push_back(name);
	});
	std::sort(_names.begin(), _names.end());
	_listed = true;
	return _names;
}

std::size_t add_default_actions(lesh_registry& reg, const default_action_set& set, void* userdata) {
	reg.actions.add_defaults(set, userdata);
	return set.count;
}

} // namespace lesh::leshper
