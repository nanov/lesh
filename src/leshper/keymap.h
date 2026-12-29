#pragma once

// Keymaps as data (#117, #118, architecture spec §6.4).
//
// A keymap is a flat table from a SEQUENCE OF DECODED KEY EVENTS to an action
// NAME. Three words in that sentence are decisions:
//
//   SEQUENCE, because F-12 binds key sequences and not keys, and because the
//   prefix-hold that makes `<C-x><C-e>` possible needs the table to answer "is
//   anything longer than this bound" as cheaply as it answers "is this bound".
//
//   DECODED KEY EVENTS, never raw bytes. zle's model reversed deliberately: the
//   decoder (#111) owns escape sequences exactly once, so a binding is written
//   against `<Up>` rather than against whatever `ESC O A` your terminal happens
//   to send. `<C-w>` is NOTATION that parses to U+0017 - at the #97 floor that
//   is all the wire carries - and the `ctrl` modifier bit is set only where a
//   terminal says so in a CSI parameter (`<C-Left>`), exactly as event.h
//   describes.
//
//   ACTION NAME, never another key sequence. That is why vim's map/noremap
//   distinction has nothing to distinguish here: a binding cannot expand to keys
//   and so cannot recursively re-enter the map.
//
// THE KEY IS A CANONICAL ENCODING, and this is the one shape decision worth
// arguing. Each key event encodes to a fixed six bytes - kind, modifier bits,
// and a big-endian value - so a sequence is a byte string, ordered
// lexicographically exactly as it would be if compared key by key, and "is this
// a prefix of that" is `starts_with`. What that buys: the table is a sorted
// vector searched with `std::lower_bound` and no allocation, and `keymap_stack`
// can live in state.h holding nothing but bytes, which is what keeps state.h
// from having to include event.h (event.h includes state.h - the cycle is real).
//
// It is NOT a retreat to zle's byte strings. What is encoded is the symbolic
// event - a named-key enumerator or a Unicode scalar, plus modifier bits - after
// the decoder has resolved the terminal's escape sequence. Nothing here can see
// a terminal's bytes and nothing here would know what to do with them.

#include "leshper/event.h"
#include "leshper/registry.h"
#include "leshper/state.h"
#include "leshper/vi.h"
#include "leshtl/ordered_name_table.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <type_traits>
#include <utility>

namespace lesh::leshper {

// How many bytes one key event occupies in an encoded sequence. Fixed, so that
// a byte prefix is a key prefix and never half a key.
inline constexpr std::size_t encoded_key_size = 6;

// Appends the canonical encoding of one key event.
void encode_key(const key_event& key, tl::small_string& into);

// The same, onto any other string with `append(const char*, size_t)` - the
// console's, or a test's. Each `_into` overload below has this twin; the
// encoding is built in a `tl::small_string` first, in its own buffer.
template <typename Into>
	requires(!std::is_same_v<Into, tl::small_string>)
void encode_key(const key_event& key, Into& into) {
	tl::small_string encoded;
	encode_key(key, encoded);
	into.append(encoded.data(), encoded.size());
}

[[nodiscard]] tl::small_string encode_key(const key_event& key);

// Key classes (#259): one record standing for every digit or every letter,
// with the modifiers it carries. Bound as the LAST key of a sequence only, and
// matched after an exact lookup missed. Values are the low bits of abi.h's
// LESH_KEY_ANY_* codes.
inline constexpr std::uint32_t key_class_any_digit = 1;
inline constexpr std::uint32_t key_class_any_letter = 2;

void encode_key_class(std::uint32_t which, const key_modifiers& modifiers,
                      tl::small_string& into);

template <typename Into>
	requires(!std::is_same_v<Into, tl::small_string>)
void encode_key_class(std::uint32_t which, const key_modifiers& modifiers, Into& into) {
	tl::small_string encoded;
	encode_key_class(which, modifiers, encoded);
	into.append(encoded.data(), encoded.size());
}

// The class a key belongs to, or 0: digits and ASCII letters, either case.
[[nodiscard]] std::uint32_t key_class_of(const key_event& key) noexcept;

// Reads one key event out of an encoded sequence, advancing `at`. False when
// there are not `encoded_key_size` bytes left or the record is malformed - which
// only a corrupted table could produce, and is answered rather than asserted so
// that `bind`'s listing of a table it did not build cannot crash the shell.
[[nodiscard]] bool decode_key(std::string_view encoded, std::size_t& at, key_event& out);

// ---------------------------------------------------------------------------
// Vim notation (#117 decision 1): `<C-w>`, `<A-Left>`, `<Up>`, `<S-Tab>`, and
// literal printables. The neovim feel, because that is what the owner types.
// ---------------------------------------------------------------------------

// Parses notation into an encoded sequence. False - with `into` left untouched -
// when the text is not notation this vocabulary can express, so that a typo in
// an rc file is reported rather than silently bound to something else.
//
// THE RULES, in the order they surprise people:
//
//   `C-` on a codepoint folds to the C0 control: `<C-w>` IS U+0017, and binding
//   it is binding what the terminal sends. A codepoint with no C0 spelling
//   (`<C-1>`) is refused rather than given a modifier bit no terminal will ever
//   set at the #97 floor.
//
//   `C-` on a NAMED key sets the ctrl bit, because `<C-Left>` has no control
//   character at all and arrives as a CSI parameter (`ESC [ 1 ; 5 D`).
//
//   `S-` on an ASCII letter uppercases it - `<S-a>` is `A`, which is what the
//   keyboard sends - and on anything else sets the shift bit.
//
//   `A-` and `M-` both mean Alt, and set the alt bit the decoder's ESC-prefix
//   rule sets.
//
// `<S-Tab>` parses today and nothing produces it yet: the decoder does not read
// CSI Z. The notation is honest about what a keymap can hold, and the decoder
// grows into it additively.
[[nodiscard]] bool parse_key_notation(std::string_view text, tl::small_string& into);

template <typename Into>
	requires(!std::is_same_v<Into, tl::small_string>)
[[nodiscard]] bool parse_key_notation(std::string_view text, Into& into) {
	tl::small_string encoded;
	if (!parse_key_notation(text, encoded))
		return false;
	into.assign(encoded.data(), encoded.size());
	return true;
}

// The inverse, for `bind`'s listing. Round-trips through parse_key_notation.
[[nodiscard]] tl::small_string render_key_notation(std::string_view encoded);

// The bytes a key sequence would have typed, for `lesh_invocation::keys`.
//
// Codepoints only: a named key is not text and contributes nothing, which is
// what makes `self_insert` bound to `<Up>` insert nothing rather than garbage.
void encoded_keys_as_text(std::string_view encoded, tl::small_string& into);

template <typename Into>
	requires(!std::is_same_v<Into, tl::small_string>)
void encoded_keys_as_text(std::string_view encoded, Into& into) {
	tl::small_string text;
	encoded_keys_as_text(encoded, text);
	into.append(text.data(), text.size());
}

// The last key of an encoded sequence as an abi.h key code, for
// `lesh_invocation::key` (#259). 0 for an empty or malformed sequence.
[[nodiscard]] std::uint32_t last_key_code(std::string_view encoded) noexcept;

// Appends the record a key code is bound as, `lesh_keymap_bind`'s. False for a
// code that is no key.
[[nodiscard]] bool encode_key_code(std::uint32_t code, tl::small_string& into);

// True when EVERY key in the sequence contributes text - which is the same as
// saying that pushing `encoded_keys_as_text` of it back through F-7's input
// stack would re-type the sequence exactly.
//
// The question `.` asks (#119): a change made with `<Up>` or `<A-f>` in it
// cannot be replayed through a door that carries bytes, and is marked
// unreplayable rather than replayed with the untypable keys silently missing.
[[nodiscard]] bool encoded_keys_are_text(std::string_view encoded) noexcept;

// ---------------------------------------------------------------------------
// The keymap.
// ---------------------------------------------------------------------------

// A flat table, plus the three per-keymap knobs #117 decided.
//
// FIRST-CLASS DATA (F-11): copyable, assignable, and mutable through ordinary
// operations. `bind -N vi_visual vi_command` is a copy construction; there is no
// keymap-building DSL and no second dispatch system.
class keymap {
public:
	struct entry {
		tl::small_string keys;    // encoded, never notation
		tl::small_string action;
		// Where the binding came from (#277): the binder's own tag, opaque here,
		// 0 for none. What `lesh_keymap_entry` hands back.
		std::uint64_t origin = 0;

		friend bool operator==(const entry&, const entry&) noexcept = default;
	};

	// Two origins that are no file's: a key bound by hand without one (`bind`,
	// `bindkey`), and one that `lesh.plugins` bound (#539). 0 is a shipped one.
	static constexpr std::uint64_t by_hand = std::uint64_t{0xFFFFFFFF} << 32 | 1;
	static constexpr std::uint64_t by_plugin = std::uint64_t{0xFFFFFFFF} << 32 | 2;

	// Binds, replacing any existing binding of the same sequence - so re-sourcing
	// an rc file is idempotent, the same rule #101 gives action registration.
	// An empty action name UNBINDS, which is how `bind '<C-w>' ''` removes one.
	//
	// `origin` 0 - every `bind`, every default - leaves a replaced entry's origin
	// as it was, the rule shell_state's tables keep (#276): an origin reads "the
	// Lua statement that last wrote this". `by_hand` leaves a file's too.
	void bind(std::string_view keys, std::string_view action, std::uint64_t origin = 0);

	bool unbind(std::string_view keys);

	// The action bound to exactly this sequence, or null.
	[[nodiscard]] const tl::small_string* action_for(std::string_view keys) const noexcept;

	// The row of exactly this sequence, or null.
	[[nodiscard]] const entry* row_of(std::string_view keys) const noexcept;

	// True when some binding STRICTLY extends `keys` - the question that decides
	// whether dispatch holds. Strictly: an exact match is not its own prefix, or
	// every complete binding would hold forever.
	[[nodiscard]] bool has_longer(std::string_view keys) const noexcept;

	[[nodiscard]] const tl::vector<entry>& entries() const noexcept { return _entries; }

	// Room for `more` bindings in one step, for a batch that knows its size
	// (#259's `lesh_keymap_bind`).
	void reserve(std::size_t more) { _entries.reserve(_entries.size() + more); }
	[[nodiscard]] bool empty() const noexcept { return _entries.empty(); }

	// STOPS LOOKUP, and stops the `self_insert` floor with it. An opaque
	// keymap is the bottom of the stack for as long as it is pushed: nothing
	// below it is consulted, and neither is the global floor - which is the whole
	// of what the completion pager and vi command mode need. The pager routes
	// unbound printables through `default_action` (into the buffer, with a
	// completion re-run, since #230); vi command mode declares no default and so
	// swallows them, which is what vi does.
	bool opaque = false;

	// A LIST ON THE SCREEN (#492): a key this map does not bind ends it and does
	// what it does without one. The maps below are asked then, and dispatch closes
	// the list first. What is left for `default_action` is a printable nobody bound.
	bool yields = false;

	// What an unmatched SINGLE key runs, if anything. Topmost declaring keymap
	// wins. Deliberately not consulted for an unmatched multi-key sequence: a
	// held prefix that went nowhere is a mistake, and feeding its last key to
	// the pager's default would type the `<C-x>` the user was in the middle of.
	tl::small_string default_action;
	// The default is for a sequence too, and the prefix it began with waits as
	// long as it takes: under an operator `iz` is one unknown command and not `i`
	// and `z`.
	bool default_ends_sequences = false;

	// F-40's mode indicator, empty when this keymap does not claim one.
	tl::small_string indicator;

	// Whether any entry ends in a key class (#259) - what lets a keymap that has
	// none skip the class lookup with one test. Set by `bind`, never cleared.
	bool has_classes = false;

	friend bool operator==(const keymap&, const keymap&) noexcept = default;

private:
	// Sorted by `keys`. Fixed-width key records make byte order key order, so
	// `lower_bound` answers both questions above.
	tl::vector<entry> _entries;
};

// ---------------------------------------------------------------------------
// The keymap registry: name -> keymap, beside the action registry (#117
// decision 8).
//
// The NAME is the identity. A keymap stack holds names rather than pointers, so
// re-creating `emacs` re-points every stack that names it, a state stays
// comparable for N-3's replay, and no stack can outlive the table it points
// into.
// ---------------------------------------------------------------------------
class keymap_registry {
public:
	// The four default keymaps' names, spelled once.
	static constexpr std::string_view emacs = "emacs";
	static constexpr std::string_view vi_insert = "vi_insert";
	static constexpr std::string_view vi_command = "vi_command";
	// The three sub-modes vi pushes above its base (#119). Named here for the
	// same reason the three above are: a keymap's identity is its name, and a
	// name spelled in two places is a name that will be misspelled in one.
	static constexpr std::string_view vi_operator_pending = "vi_operator_pending";
	static constexpr std::string_view vi_visual = "vi_visual";
	static constexpr std::string_view vi_find_char = "vi_find_char";
	static constexpr std::string_view vi_replace_char = "vi_replace_char";
	// The pager's sub-mode (#138). Named here for the same reason the seven
	// above are: registry.cpp's ABI doors push and pop it through THIS constant,
	// so the map the pager opens and the map that closes it cannot drift.
	static constexpr std::string_view pager = "pager";
	// The completion popup's while it is open by itself and nobody has moved
	// into it (#453). Not opaque: it binds the keys that enter or close the
	// popup, and every other key is the line's.
	static constexpr std::string_view pager_auto = "pager_auto";
	// The picker's (#251): `zi`'s directory list, and any picker the host opens
	// through `lesh_picker_open`. Opaque, so a key it does not bind never
	// reaches the buffer it is searching on behalf of.
	static constexpr std::string_view picker = "picker";
	// The `history` panel's (ADR-0023 step 4): Ctrl-R's, made as a copy of
	// `picker` so a key added to it does not reach `zi`.
	static constexpr std::string_view history = "history";

	// Creates (or replaces) `name`, optionally as a copy of `copy_from`. Null
	// `copy_from` makes an empty one; a non-null name that does not exist is a
	// failure and nothing is created.
	keymap* create(std::string_view name, std::string_view copy_from = {});

	[[nodiscard]] keymap* find(std::string_view name) noexcept;
	[[nodiscard]] const keymap* find(std::string_view name) const noexcept;

	bool erase(std::string_view name);

	// Sorted, because `bind -l` is read by a human.
	// Any list with `clear`, `reserve` and `emplace_back(std::string_view)`: the
	// console's, or a test's.
	template <typename Into>
	void names(Into& into) const {
		into.clear();
		into.reserve(_maps.size());
		for (const auto& [name, unused] : _maps)
			into.emplace_back(name);
	}

	// The `index`th name in that order, or empty past the last. A walk: for
	// config-time listing, never for a keypress.
	[[nodiscard]] std::string_view name_at(std::size_t index) const noexcept;

	[[nodiscard]] std::size_t size() const noexcept { return _maps.size(); }

	// The default tables, as data.
	//
	// The emacs table is the hardcoded switch that used to live in editor.cpp,
	// moved rather than rewritten. The vi tables carry #99's repertoire in full
	// (#119): `vi_command` and `vi_insert` as modes, and `vi_operator_pending`,
	// `vi_visual`, `vi_find_char` and `vi_replace_char` as the four sub-modes
	// pushed above them.
	//
	// Only the NAMES are made here (#354). A default keymap is filled the first
	// time `find` is asked for it: a start needs none of them, and most sessions
	// never use vi's.
	void install_defaults();

	// The host's own keys for the default keymaps: called with each one's name
	// when it is filled, after its table, and at once for those that already are.
	using host_keys = void (*)(void* host, std::string_view name, keymap& into);
	void set_host_keys(host_keys keys, void* host);
	// `name` when it is filled already, else null: its keys are not there yet.
	[[nodiscard]] keymap* filled(std::string_view name) noexcept;

private:
	struct slot {
		keymap map;
		void (*fill)(keymap& into) = nullptr;   // null once it ran, and for a user's
		bool is_default = false;
	};
	// Mutable for the fill alone: what `find` answers is the same before and after.
	mutable tl::ordered_name_table<slot> _maps;
	host_keys _host_keys = nullptr;
	void* _host = nullptr;
};

// ---------------------------------------------------------------------------
// The dispatch environment.
//
// WHO OWNS THE REGISTRIES (#110 left this open, #118 answers it). Not a global,
// and not `state`'s by value: a registry is the ENVIRONMENT - what the user has
// bound and registered - where `state` is what a turn of the machine mutates.
// Copying a state must not fork the user's bindings, and N-3's equality must not
// compare them, so they cannot be members. So `state` holds a shared pointer to
// one of these and the last state referring to it frees it (ADR-0007), which
// keeps "one loop, one registry" a fact about the object graph rather than a
// comment on a file-scope variable.
// ---------------------------------------------------------------------------

// How long a prefix-hold waits, when the loop arms one (F-5).
//
// 400 ms, zsh's KEYTIMEOUT. Longer than the decoder's 25 ms ESC window on
// purpose: that one is a race with the terminal's own bytes, this one is a race
// with a human's second keystroke.
inline constexpr std::chrono::milliseconds default_key_timeout{400};

class editing_context {
public:
	editing_context();

	editing_context(const editing_context&) = delete;
	editing_context& operator=(const editing_context&) = delete;

	[[nodiscard]] registry& actions() noexcept { return _actions; }
	[[nodiscard]] keymap_registry& keymaps() noexcept { return _keymaps; }
	[[nodiscard]] loop_harness& loop() noexcept { return _loop; }

	// The hold timeout the LOOP reads to arm its poll deadline. leshper never
	// asks a clock (F-5); it is told when.
	std::chrono::milliseconds key_timeout{default_key_timeout};

private:
	registry _actions;
	// The vi mode's registration-time context (#119): what `;` repeats and which
	// one-shot key is armed. Owned here, so ADR-0007's "everything has an owner
	// that frees it" holds with no wiring - the context outlives the registry
	// entries that point at it because it is declared before them.
	owned_vi_context _vi;
	keymap_registry _keymaps;
	loop_harness _loop{_actions};
};

// The context a state dispatches through, created on first use.
//
// Lazy so that `state s;` in a test still edits - the default environment is the
// nine built-ins and the three default keymaps, which is what every test that
// pre-dates this ticket already assumed. The real loop constructs one explicitly
// and shares it across the states it owns.
editing_context& context_of(state& current);

// ---------------------------------------------------------------------------
// Resolution: what the stack says about one candidate sequence.
// ---------------------------------------------------------------------------

struct resolution {
	enum class kind : std::uint8_t {
		unbound,   // nothing matches and nothing longer could
		dispatch,  // run `action`
		hold,      // something longer is bound: wait for it (F-5)
	};

	kind what = kind::unbound;
	tl::small_string action;   // set for `dispatch`, and for `unbound` never
	bool by_default = false;   // a keymap's `default_action`, not a binding of the keys
	bool leaves = false;       // no key of the list on top (`keymap::yields`)
};

// Walks the stack top-down against `candidate` (an encoded sequence).
//
// #117 decision 4, in one function: first exact match wins, any prefix match
// anywhere holds, an opaque keymap ends the walk, the topmost `default_action`
// catches an unmatched single key, and `self_insert` is the floor beneath all of
// it for a printable - unless an opaque keymap took the floor away.
//
// `printable` is the caller's answer to "would this single key type itself",
// asked here rather than derived, because the floor is about the LAST key and
// this function only sees bytes.
[[nodiscard]] resolution resolve_keys(const keymap_registry& maps, const keymap_stack& stack,
                                      std::string_view candidate, bool printable);

// The same walk, with the prefix question answered by the clock rather than by
// the table: nothing longer can arrive, so a held sequence resolves to its own
// exact match if it has one, and a lone printable held only because something
// longer was bound falls to the floor and types itself. Called by
// `keymap_expire` and by nothing else.
[[nodiscard]] resolution resolve_expired_keys(const keymap_registry& maps,
                                              const keymap_stack& stack,
                                              std::string_view held);

// True when a lone key event should fall through to `self_insert` (#117's
// floor): a printable scalar, not a named key, and not modified. Alt-a is not a
// character, and Ctrl-A already IS one - U+0001 - which is below the floor.
[[nodiscard]] bool is_self_inserting(const key_event& key) noexcept;

// The key as a LEGACY terminal would have reported it (#278): Alt kept, because
// the ESC prefix spells it, and every modifier the legacy encoding had no room
// for dropped. Ctrl-Shift-G (U+0007 with `shift`) is Ctrl-G; Ctrl-I (U+0009
// with `ctrl`) is Tab; Shift-Enter is Enter; Ctrl-1 is `1`. A named key is
// itself - its CSI form already carried modifiers.
//
// Under the kitty keyboard protocol the decoder hands the editor a chord the
// legacy encoding would have folded; when nothing is bound to the chord itself,
// `handle_key` resolves this instead, so every binding written against legacy
// bytes keeps working and a binding for the chord - #259's - wins when there is
// one. For every key a legacy terminal can produce this is the identity.
[[nodiscard]] key_event legacy_spelling(const key_event& key) noexcept;

// The BYTES a legacy terminal sends for `key`, appended to `out` (#264): the
// inverse of the decoder's legacy half, for the keys a line accept left behind.
// They were typed for the command, which reads a cooked terminal with the kitty
// protocol popped and was written for legacy bytes, so a key decoded from the
// protocol goes back the way a legacy terminal would have sent it - folded by
// `legacy_spelling` first, so Ctrl-I is Tab and Ctrl-1 is `1`.
//
//   text          its UTF-8, behind an ESC when `alt` (the decoder's Alt rule)
//   C0 controls   the byte itself: Enter is CR, Ctrl-A is U+0001
//   Shift-Tab     `CSI Z`, xterm's back-tab - the one chord the fold would lose
//                 that a legacy terminal does send
//   named keys    xterm's normal-cursor-mode spelling: `CSI X` and `CSI n ~`,
//                 `CSI 1 ; m X` and `CSI n ; m ~` when modified, F1-F4 as SS3
//                 when not. An SS3 arrow read in application mode goes back as
//                 its CSI form, which is the mode a command starts in.
//
// FALSE, AND NOTHING APPENDED, for a key with no legacy form: a codepoint that
// is not a Unicode scalar value. The protocol's keys a legacy terminal cannot
// send at all - F13 and up, media keys, Super and Hyper chords, releases - never
// become events (`input_decoder`), so they are already gone by here.
[[nodiscard]] bool append_legacy_bytes(const key_event& key, tl::small_string& out);

// F-40: the indicator the topmost keymap declaring one asks for, empty when
// none does. VISUAL shows while pushed; the pager, declaring none, hides
// nothing.
[[nodiscard]] std::string_view indicator_of(const keymap_registry& maps,
                                            const keymap_stack& stack) noexcept;

} // namespace lesh::leshper
