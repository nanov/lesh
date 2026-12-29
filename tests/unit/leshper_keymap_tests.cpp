#include "leshper/keymap.h"

#include "leshper/abi.h"
#include "leshper/editor.h"
#include "leshper/event.h"
#include "leshper/registry.h"
#include "leshper/state.h"

#include "leshtl_print.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// The keymap stack, in its own file (#118).
//
// Wave 3's rule, kept: every lane gets its own test file and leshper_tests.cpp
// no longer grows. What lives here is everything the stack owns - the notation,
// the encoding, the table, the registry, and dispatch through it.
//
// The `bind` builtin's reach across the link boundary was here and is
// `ui_bind_tests.cpp`'s: it needs `runtime/`, and nothing under `leshper/` -
// source or test - reaches outside the editor and the substrate.

using namespace lesh::leshper;

namespace {

// Helpers named for what a user does, so a test reads as a session.
effects press(state& s, char32_t codepoint, key_modifiers modifiers = {}) {
	return step(s, key_event::of(codepoint, modifiers));
}
effects press(state& s, named_key key, key_modifiers modifiers = {}) {
	return step(s, key_event::of(key, modifiers));
}

effects type(state& s, std::string_view text) {
	effects all;
	for (const char byte : text) {
		effects one = press(s, static_cast<char32_t>(static_cast<unsigned char>(byte)));
		all.append(one.begin(), one.end());
	}
	return all;
}

std::string text_of(const state& s) { return std::string(s.buffer.text()); }
size_t cursor_of(const state& s) { return s.cursor.byte_offset(); }

// The encoded form of one written key sequence. ASSERTs rather than returns a
// failure, because a test whose notation does not parse is a broken test.
std::string keys(std::string_view notation) {
	std::string encoded;
	EXPECT_TRUE(parse_key_notation(notation, encoded)) << notation;
	return encoded;
}

constexpr char32_t control_w = 0x17;
constexpr char32_t control_x = 0x18;
constexpr char32_t delete_character = 0x7F;

} // namespace

// ---------------------------------------------------------------------------
// The notation (#117 decision 1): vim's, because that is what the owner types.
// ---------------------------------------------------------------------------

TEST(LeshperKeyNotation, ControlNotationParsesToTheC0Codepoint) {
	// The decision the spec states twice: `<C-w>` is NOTATION for U+0017, not a
	// `w` with a bit set, because U+0017 is literally what the terminal sends at
	// the #97 floor. Binding the notation and binding the raw control character
	// must therefore produce the SAME table row, or a user who wrote one and a
	// terminal that sent the other would never meet.
	EXPECT_EQ(keys("<C-w>"), encode_key(key_event::of(control_w)));
	EXPECT_EQ(keys("<C-a>"), encode_key(key_event::of(static_cast<char32_t>(0x01))));
	EXPECT_EQ(keys("<C-_>"), encode_key(key_event::of(static_cast<char32_t>(0x1F))));
	EXPECT_EQ(keys("<C-@>"), encode_key(key_event::of(static_cast<char32_t>(0x00))));
	EXPECT_EQ(keys("<C-?>"), encode_key(key_event::of(delete_character)));
	// Upper and lower case fold to the same control character, as they do on the
	// wire: there is no U+0037 to tell `<C-W>` from `<C-w>` with.
	EXPECT_EQ(keys("<C-W>"), keys("<C-w>"));
}

TEST(LeshperKeyNotation, ControlOnANamedKeyIsTheModifierBitBecauseThereIsNoC0ForIt) {
	// event.h's asymmetry, and the reason it exists: `<C-Left>` has no control
	// character at all - a terminal spells it `ESC [ 1 ; 5 D`, which #111 decodes
	// into a named key with `ctrl` set. So the notation has to mean two different
	// things by `C-`, and it does, decided by what it is applied to.
	EXPECT_EQ(keys("<C-Left>"),
	          encode_key(key_event::of(named_key::left, key_modifiers{.ctrl = true})));
	// A codepoint with no C0 spelling is REFUSED rather than given a bit no
	// terminal at this floor will ever set.
	std::string unused;
	EXPECT_FALSE(parse_key_notation("<C-1>", unused));
	EXPECT_FALSE(parse_key_notation("<C-->", unused));
}

TEST(LeshperKeyNotation, AltIsABitAndBothSpellingsMeanIt) {
	// `A-` and `M-`, because vim accepts both and the owner's muscle memory may
	// hold either. The bit is the one #111's ESC-prefix rule sets.
	EXPECT_EQ(keys("<A-Left>"),
	          encode_key(key_event::of(named_key::left, key_modifiers{.alt = true})));
	EXPECT_EQ(keys("<M-a>"), keys("<A-a>"));
	EXPECT_EQ(keys("<A-a>"), encode_key(key_event::of(U'a', key_modifiers{.alt = true})));
	// And Alt-a is NOT `a`: a binding of one must not answer for the other.
	EXPECT_NE(keys("<A-a>"), keys("a"));
}

TEST(LeshperKeyNotation, ShiftUppercasesALetterAndIsABitOnEverythingElse) {
	// What the keyboard sends. There is no shifted `a` on the wire - there is
	// `A` - so `<S-a>` has to be `A` or a binding written that way would be
	// unreachable. `<S-Tab>` is the other case: a terminal that speaks CSI Z
	// sends a modifier, and the notation can express it even though #111's
	// decoder does not read that sequence yet.
	EXPECT_EQ(keys("<S-a>"), keys("A"));
	EXPECT_EQ(keys("<S-Tab>"), encode_key(key_event::of(U'\t', key_modifiers{.shift = true})));
	EXPECT_EQ(keys("<S-Left>"),
	          encode_key(key_event::of(named_key::left, key_modifiers{.shift = true})));
}

TEST(LeshperKeyNotation, LiteralPrintablesAreThemselvesAndSequencesConcatenate) {
	EXPECT_EQ(keys("x"), encode_key(key_event::of(U'x')));
	EXPECT_EQ(keys("gg"), keys("g") + keys("g"));
	EXPECT_EQ(keys("<C-x><C-e>"), keys("<C-x>") + keys("<C-e>"));
	// Multi-byte scalars survive: a keymap is over Unicode, not over bytes.
	EXPECT_EQ(keys("\xC3\xA9"), encode_key(key_event::of(static_cast<char32_t>(0xE9))));
	// Six bytes a key, fixed, which is what makes a byte prefix a key prefix.
	EXPECT_EQ(keys("gg").size(), 2 * encoded_key_size);
}

TEST(LeshperKeyNotation, NotationThatMeansNothingIsRefusedRatherThanGuessedAt) {
	// A typo in an rc file must be reported. The decoder's graceful degradation
	// is for what a TERMINAL sends; what a human wrote is either notation or a
	// mistake.
	std::string unused;
	EXPECT_FALSE(parse_key_notation("", unused));
	EXPECT_FALSE(parse_key_notation("<Nonesuch>", unused));
	EXPECT_FALSE(parse_key_notation("<>", unused));
	EXPECT_FALSE(parse_key_notation("<A->", unused));
	EXPECT_FALSE(parse_key_notation("<Ctrl-w>", unused));

	// A `<` with no `>` after it anywhere is a LITERAL, which is what lets `a<b`
	// be bound without escaping - and is why `<C-` is three literal keys rather
	// than a refusal. One rule, applied both times: an unclosed bracket was never
	// a group, and only a group that closed and did not resolve is a mistake.
	std::string angle;
	EXPECT_TRUE(parse_key_notation("a<b", angle));
	EXPECT_EQ(angle, keys("a") + keys("<lt>") + keys("b"));
	std::string unclosed;
	EXPECT_TRUE(parse_key_notation("<C-", unclosed));
	EXPECT_EQ(unclosed, keys("<lt>") + keys("C") + keys("-"));
}

TEST(LeshperKeyNotation, EveryRenderedSequenceParsesBackToItself) {
	// `bind`'s listing has to be re-inputtable, the same property `alias`'s
	// listing has: `bind -m emacs > f` then reading `f` back must rebuild the
	// same table. That is only true if rendering is the exact inverse of parsing.
	for (const char* written : {"<C-w>", "<C-a>", "<Up>", "<A-Left>", "<C-Left>",
	                            "<S-Tab>", "<BS>", "<Esc>", "<Tab>", "<CR>",
	                            "<Space>", "<lt>", "x", "gg", "<C-x><C-e>",
	                            "<F5>", "<PageUp>", "<Del>"}) {
		const std::string encoded = keys(written);
		const std::string rendered = render_key_notation(encoded);
		std::string again;
		ASSERT_TRUE(parse_key_notation(rendered, again)) << written << " -> " << rendered;
		EXPECT_EQ(again, encoded) << written << " -> " << rendered;
	}
}

TEST(LeshperKeyNotation, ADecodedRecordRoundTripsAndACorruptOneIsRefused) {
	const std::string encoded = keys("<A-Left>x");
	size_t at = 0;
	key_event first;
	ASSERT_TRUE(decode_key(encoded, at, first));
	EXPECT_EQ(first, key_event::of(named_key::left, key_modifiers{.alt = true}));
	key_event second;
	ASSERT_TRUE(decode_key(encoded, at, second));
	EXPECT_EQ(second, key_event::of(U'x'));
	EXPECT_FALSE(decode_key(encoded, at, second));

	// A table `bind` did not build - a truncated record, a kind byte from a
	// newer writer - is ANSWERED rather than cast into the enum and dispatched.
	std::string truncated = encoded.substr(0, 3);
	size_t nowhere = 0;
	EXPECT_FALSE(decode_key(truncated, nowhere, first));
	std::string wrong_kind = encoded;
	wrong_kind[0] = 9;
	nowhere = 0;
	EXPECT_FALSE(decode_key(wrong_kind, nowhere, first));
}

// ---------------------------------------------------------------------------
// The keymap: a flat table, and first-class data (F-11).
// ---------------------------------------------------------------------------

TEST(LeshperKeymap, BindingReplacesAndAnEmptyActionUnbinds) {
	// Registration replaces, the same rule #101 gives the action registry, so
	// re-sourcing an rc file is idempotent rather than an error or a duplicate.
	keymap map;
	map.bind(keys("<C-w>"), "delete_backward_word");
	map.bind(keys("<C-w>"), "kill_region");
	ASSERT_NE(map.action_for(keys("<C-w>")), nullptr);
	EXPECT_EQ(*map.action_for(keys("<C-w>")), "kill_region");
	EXPECT_EQ(map.entries().size(), 1u);

	map.bind(keys("<C-w>"), "");
	EXPECT_EQ(map.action_for(keys("<C-w>")), nullptr);
	EXPECT_TRUE(map.empty());
	EXPECT_FALSE(map.unbind(keys("<C-w>")));
}

TEST(LeshperKeymap, ThePrefixQuestionIsAnsweredWithoutAnExactMatchAnsweringIt) {
	// The whole of what makes `<C-x><C-e>` possible, and the trap in it: an exact
	// match is NOT its own prefix. If it were, every complete binding would hold
	// forever waiting for a longer one that does not exist.
	keymap map;
	map.bind(keys("<C-x><C-e>"), "edit_command_line");
	EXPECT_TRUE(map.has_longer(keys("<C-x>")));
	EXPECT_EQ(map.action_for(keys("<C-x>")), nullptr);
	EXPECT_FALSE(map.has_longer(keys("<C-x><C-e>")));
	ASSERT_NE(map.action_for(keys("<C-x><C-e>")), nullptr);

	map.bind(keys("<C-x>"), "something_shorter");
	EXPECT_TRUE(map.has_longer(keys("<C-x>")));   // still, and this is the hold
	EXPECT_NE(map.action_for(keys("<C-x>")), nullptr);
}

TEST(LeshperKeymap, TheTableStaysSortedSoLookupIsASearchAndNotAScan) {
	keymap map;
	for (const char* written : {"z", "a", "<C-x><C-e>", "<C-x>", "m"})
		map.bind(keys(written), "noop");
	ASSERT_EQ(map.entries().size(), 5u);
	for (size_t i = 1; i < map.entries().size(); ++i)
		EXPECT_LT(map.entries()[i - 1].keys, map.entries()[i].keys);
	// And a prefix sorts immediately before what extends it, which is why
	// lower_bound answers both questions.
	EXPECT_EQ(map.entries()[0].keys, keys("<C-x>"));
	EXPECT_EQ(map.entries()[1].keys, keys("<C-x><C-e>"));
}

TEST(LeshperKeymap, AKeymapIsDataAndACopyDivergesFromItsOriginal) {
	// F-11: created, copied and modified as data, with no keymap-building DSL and
	// no second dispatch system. `bind -N vi_visual vi_command` is this.
	keymap original;
	original.bind(keys("h"), "backward_char");
	original.indicator = "NORMAL";
	original.opaque = true;

	keymap copied = original;
	EXPECT_TRUE(copied == original);
	copied.bind(keys("h"), "select_backward_char");
	copied.indicator = "VISUAL";
	EXPECT_FALSE(copied == original);
	EXPECT_EQ(*original.action_for(keys("h")), "backward_char");
}

// ---------------------------------------------------------------------------
// The registry: the name is the identity (#117 decision 8).
// ---------------------------------------------------------------------------

TEST(LeshperKeymapRegistry, TheDefaultsAreTheModesPlusTheirSubModes) {
	// Three when #118 wrote this, seven since #119 filled the vi repertoire in,
	// eight since #138 added the pager's: the two vi MODES gained the four
	// sub-modes they push - operator-pending, visual, and the two one-shot maps
	// that catch the argument key of `f` and `r` - and the pager pushes a fifth.
	// Every one of them is an ordinary keymap, which is the point: nothing in
	// dispatch knows that five of these are pushed rather than swapped. The
	// picker's (#251) and, since ADR-0023 step 4, the `history` panel's copy
	// of it are two more. The popup that opens by itself (#453) has one that
	// is not opaque, for while nobody has moved into it.
	keymap_registry maps;
	maps.install_defaults();
	std::vector<std::string> names;
	maps.names(names);
	EXPECT_EQ(names, (std::vector<std::string>{"emacs", "history", "pager", "pager_auto", "picker", "vi_command",
	                                           "vi_find_char", "vi_insert",
	                                           "vi_operator_pending",
	                                           "vi_replace_char", "vi_visual"}));
}

TEST(LeshperKeymapRegistry, TheEmacsDefaultsAreTheHardcodedTableMovedIn) {
	// #107's switch, key for key. Two spellings of Backspace, because terminals
	// disagree about which one they send and event.h binds both. Enter is
	// deliberately absent - F-35 makes it a decision the parser takes part in.
	//
	// THE FOUR FORWARD KEYS RUN A WRAPPER NOW (#140 decision 2, #147), and that
	// is the whole visible difference: `<Right>` is `forward_char` with nothing
	// suggested and an accept at the end of the buffer, under one name that says
	// both. The backward keys are untouched - a suggestion is forward of the
	// cursor - and so is `<C-a>`.
	keymap_registry maps;
	maps.install_defaults();
	const keymap* emacs = maps.find(keymap_registry::emacs);
	ASSERT_NE(emacs, nullptr);

	const std::pair<const char*, const char*> expected[] = {
		{"<BS>", "delete_backward_char"},   {"<C-h>", "delete_backward_char"},
		{"<BSKey>", "delete_backward_char"}, {"<C-w>", "delete_backward_word"},
		{"<C-u>", "unix_line_discard"},      {"<C-k>", "kill_line"},
		{"<C-a>", "beginning_of_line"},
		{"<C-e>", "accept_suggestion_or_end_of_line"},
		{"<C-b>", "backward_char"},
		{"<C-f>", "accept_suggestion_or_forward_char"},
		{"<C-_>", "undo"},                  {"<Left>", "backward_char"},
		{"<Right>", "accept_suggestion_or_forward_char"},
		{"<Home>", "beginning_of_line"},
		{"<End>", "accept_suggestion_or_end_of_line"},
		{"<A-f>", "accept_suggestion_or_forward_word"},
		{"<A-Right>", "accept_suggestion_or_forward_word"},
		// #270: a bare Escape dismisses an overlay box.
		{"<Esc>", "dismiss_overlay"},
	};
	for (const auto& [written, action] : expected) {
		const auto* bound = emacs->action_for(keys(written));
		ASSERT_NE(bound, nullptr) << written;
		EXPECT_EQ(*bound, action) << written;
	}
	EXPECT_EQ(emacs->action_for(keys("<CR>")), nullptr);
	EXPECT_FALSE(emacs->opaque);
	EXPECT_TRUE(emacs->indicator.empty());
}

TEST(LeshperKeymapRegistry, TheAcceptTableIsTheSameSixInEmacsAndViInsert) {
	// #140 decision 4's table, read off the tables themselves: "same four, same
	// two" for the two INSERTING keymaps, and neither a whole-line accept nor a
	// dismissal anywhere in vi_command.
	keymap_registry maps;
	maps.install_defaults();
	const keymap* emacs = maps.find(keymap_registry::emacs);
	const keymap* insert = maps.find(keymap_registry::vi_insert);
	ASSERT_NE(emacs, nullptr);
	ASSERT_NE(insert, nullptr);

	for (const char* written : {"<Right>", "<C-f>", "<End>", "<C-e>", "<A-f>", "<A-Right>"}) {
		const auto* in_emacs = emacs->action_for(keys(written));
		const auto* in_insert = insert->action_for(keys(written));
		ASSERT_NE(in_emacs, nullptr) << written;
		ASSERT_NE(in_insert, nullptr) << written;
		EXPECT_EQ(*in_emacs, *in_insert) << written << " differs between the two modes";
	}
}

TEST(LeshperKeymapRegistry, UnixLineDiscardIsSharedButKillLineAndYankAreEmacsOnly) {
	// #207: zsh's compiled-in `viins` keymap (verified against zsh 5.9's
	// `bindkey -v; bindkey -M viins`) binds `^U` to `vi-kill-line` but leaves
	// `^K` and `^Y` as `self-insert` - vi tradition reaches those two through
	// command mode's `D`/`dd` and `p` instead. So `<C-u>` joins `vi_insert`
	// the way `<C-w>` already does, and `<C-k>`/`<C-y>` stay emacs-only.
	keymap_registry maps;
	maps.install_defaults();
	const keymap* emacs = maps.find(keymap_registry::emacs);
	const keymap* insert = maps.find(keymap_registry::vi_insert);
	ASSERT_NE(emacs, nullptr);
	ASSERT_NE(insert, nullptr);

	ASSERT_NE(emacs->action_for(keys("<C-u>")), nullptr);
	ASSERT_NE(insert->action_for(keys("<C-u>")), nullptr);
	EXPECT_EQ(*emacs->action_for(keys("<C-u>")), "unix_line_discard");
	EXPECT_EQ(*insert->action_for(keys("<C-u>")), "unix_line_discard");

	ASSERT_NE(emacs->action_for(keys("<C-k>")), nullptr);
	EXPECT_EQ(*emacs->action_for(keys("<C-k>")), "kill_line");
	EXPECT_EQ(insert->action_for(keys("<C-k>")), nullptr);

	ASSERT_NE(emacs->action_for(keys("<C-y>")), nullptr);
	EXPECT_EQ(*emacs->action_for(keys("<C-y>")), "yank");
	EXPECT_EQ(insert->action_for(keys("<C-y>")), nullptr);
}

TEST(LeshperKeymapRegistry, ViCommandAcceptsWordsOnWAndEAndKeepsBPure) {
	// #140's vi row. `w` and `e` are the wrappers zsh-autosuggestions binds for
	// partial accept; `b` is a pure motion because a suggestion lives forward of
	// the cursor; `$` and `l` are pure because command mode has no whole-line
	// accept at all.
	keymap_registry maps;
	maps.install_defaults();
	const keymap* command = maps.find(keymap_registry::vi_command);
	ASSERT_NE(command, nullptr);

	ASSERT_NE(command->action_for(keys("w")), nullptr);
	EXPECT_EQ(*command->action_for(keys("w")), "accept_suggestion_or_word_start_next");
	ASSERT_NE(command->action_for(keys("e")), nullptr);
	EXPECT_EQ(*command->action_for(keys("e")), "accept_suggestion_or_word_end_next");
	ASSERT_NE(command->action_for(keys("b")), nullptr);
	EXPECT_EQ(*command->action_for(keys("b")), "vi_word_prev");
	EXPECT_EQ(*command->action_for(keys("$")), "end_of_line");
	EXPECT_EQ(*command->action_for(keys("l")), "vi_forward_char");
}

TEST(LeshperKeymapRegistry, TheOperatorPendingMapBindsPureMotionsAndNothingThatAccepts) {
	// #140 decision 2's safety argument, as a fact about the table: the `w` in
	// `dw` and the `$` in `d$` dispatch HERE, inside an opaque keymap that got
	// its bindings from `bind_vi_motions` and from nowhere else. There is no
	// condition inside an action to get wrong, so this is where the property
	// lives and where it is asserted. The end-to-end proof is in the vi suite.
	keymap_registry maps;
	maps.install_defaults();
	const keymap* pending = maps.find("vi_operator_pending");
	ASSERT_NE(pending, nullptr);

	for (const keymap::entry& one : pending->entries())
		EXPECT_EQ(one.action.find("accept_suggestion"), std::string::npos)
			<< render_key_notation(one.keys) << " can accept a suggestion mid-operator";

	ASSERT_NE(pending->action_for(keys("w")), nullptr);
	EXPECT_EQ(*pending->action_for(keys("w")), "vi_word_next");
	ASSERT_NE(pending->action_for(keys("e")), nullptr);
	EXPECT_EQ(*pending->action_for(keys("e")), "vi_word_end");
	EXPECT_EQ(*pending->action_for(keys("$")), "end_of_line");
}

TEST(LeshperKeymapRegistry, DismissAndThePerCharacterAcceptAreBoundInNoDefaultKeymapAtAll) {
	// #140 decision 4, and it is a decision rather than an omission: a
	// suggestion changes as you type and Ctrl-C clears the line, so the key is
	// not spent. The action is registered and one `bind` away, which is what the
	// note beside it in builtin_actions.cpp says.
	//
	// #149 adds two more names on the same footing - the per-character accept and
	// its fallthrough wrapper, fish's `forward-single-char`, which fish itself
	// ships unbound because `<Right>` is spent on the whole accept. Registered,
	// reachable by `bind`, in no default table.
	keymap_registry maps;
	maps.install_defaults();
	std::vector<std::string> names;
	maps.names(names);
	for (const std::string& name : names) {
		const keymap* map = maps.find(name);
		ASSERT_NE(map, nullptr);
		for (const keymap::entry& one : map->entries()) {
			for (const char* unbound : {"dismiss_autosuggestion", "accept_autosuggestion_char",
			                            "accept_suggestion_char_or_forward_char"})
				EXPECT_NE(one.action, unbound)
					<< name << " bound " << render_key_notation(one.keys) << " to " << unbound;
		}
	}
}

TEST(LeshperKeymapRegistry, ViCommandIsOpaqueAndViInsertIsNot) {
	// The skeleton's one load-bearing property. Command mode must swallow an
	// unbound printable, and the flag that does it is the same one the completion
	// pager sets - not a mode-specific rule in dispatch.
	keymap_registry maps;
	maps.install_defaults();
	ASSERT_NE(maps.find(keymap_registry::vi_command), nullptr);
	EXPECT_TRUE(maps.find(keymap_registry::vi_command)->opaque);
	EXPECT_EQ(maps.find(keymap_registry::vi_command)->indicator, "NORMAL");
	EXPECT_FALSE(maps.find(keymap_registry::vi_insert)->opaque);
	EXPECT_EQ(maps.find(keymap_registry::vi_insert)->indicator, "INSERT");
}

TEST(LeshperKeymapRegistry, CreatingCopiesWhenAskedAndRefusesASourceThatIsNotThere) {
	keymap_registry maps;
	maps.install_defaults();
	ASSERT_NE(maps.create("vi_visual", keymap_registry::vi_command), nullptr);
	EXPECT_TRUE(*maps.find("vi_visual") == *maps.find(keymap_registry::vi_command));
	maps.find("vi_visual")->indicator = "VISUAL";
	EXPECT_EQ(maps.find(keymap_registry::vi_command)->indicator, "NORMAL");

	EXPECT_EQ(maps.create("hopeless", "nonesuch"), nullptr);
	EXPECT_EQ(maps.find("hopeless"), nullptr);
	EXPECT_TRUE(maps.erase("vi_visual"));
	EXPECT_FALSE(maps.erase("vi_visual"));
}

// ---------------------------------------------------------------------------
// The stack: the mode is the base, sub-modes are pushes (#117 decision 5).
// ---------------------------------------------------------------------------

TEST(LeshperKeymapStack, EveryStateStartsInEmacsWithNothingPushed) {
	const state s;
	EXPECT_EQ(s.keymaps.mode(), "emacs");
	EXPECT_EQ(s.keymaps.layers.size(), 1u);
	EXPECT_FALSE(s.keymaps.holding());
	EXPECT_TRUE(s.keymaps.pending_operator.empty());
}

TEST(LeshperKeymapStack, SetModeSwapsTheBaseAndTakesThePushesWithIt) {
	// The decision, and it is a decision: a sub-mode is a modifier ON a mode, so
	// leaving one stranded over a base it was never pushed onto would shadow the
	// new mode with bindings that no longer mean anything. `i` out of visual mode
	// lands in insert mode, not in visual-over-insert.
	keymap_stack stack;
	stack.push("vi_visual");
	stack.pending_operator = "delete_region";
	ASSERT_EQ(stack.layers.size(), 2u);

	stack.set_mode(keymap_registry::vi_insert);
	EXPECT_EQ(stack.layers.size(), 1u);
	EXPECT_EQ(stack.mode(), "vi_insert");
	EXPECT_TRUE(stack.pending_operator.empty());
}

TEST(LeshperKeymapStack, PushAndPopAreSymmetricAndTheBaseCannotBePoppedAway) {
	keymap_stack stack;
	stack.push("vi_visual");
	stack.push("vi_operator_pending");
	EXPECT_EQ(stack.layers.size(), 3u);
	EXPECT_TRUE(stack.pop());
	EXPECT_TRUE(stack.pop());
	// A mode is not something one pops out of, only something one swaps.
	EXPECT_FALSE(stack.pop());
	EXPECT_EQ(stack.mode(), "emacs");
}

TEST(LeshperKeymapStack, TheIndicatorIsTheTopmostKeymapThatClaimsOne) {
	// F-40: VISUAL shows while pushed, and the pager - declaring none - hides
	// nothing that was showing beneath it.
	keymap_registry maps;
	maps.install_defaults();
	maps.create("vi_visual");
	maps.find("vi_visual")->indicator = "VISUAL";
	maps.create("pager");   // declares none on purpose

	keymap_stack stack;
	stack.set_mode(keymap_registry::vi_command);
	EXPECT_EQ(indicator_of(maps, stack), "NORMAL");
	stack.push("vi_visual");
	EXPECT_EQ(indicator_of(maps, stack), "VISUAL");
	stack.push("pager");
	EXPECT_EQ(indicator_of(maps, stack), "VISUAL");
	stack.pop();
	stack.pop();
	EXPECT_EQ(indicator_of(maps, stack), "NORMAL");

	stack.set_mode(keymap_registry::emacs);
	EXPECT_TRUE(indicator_of(maps, stack).empty());
}

TEST(LeshperKeymapStack, ThePendingOperatorIsASlotWithPushPopAndClearAroundIt) {
	// zle's `viopp` written down (#117 decision 6). This ticket owns the
	// MECHANICS - the slot, and the push and pop around it - and #119 owns the vi
	// verbs that use them. Written as the sequence a `d` then a motion makes, so
	// that the ticket that adds `d` has the shape to fill in.
	keymap_stack stack;
	stack.set_mode(keymap_registry::vi_command);

	// The verb stores itself and pushes.
	stack.pending_operator = "vi_delete";
	stack.push("vi_operator_pending");
	EXPECT_EQ(stack.layers.size(), 2u);

	// Dispatch pops, invokes, and clears.
	EXPECT_TRUE(stack.pop());
	stack.pending_operator.clear();
	EXPECT_TRUE(stack.pending_operator.empty());
	EXPECT_EQ(stack.mode(), "vi_command");

	// And Escape pops AND clears, which is why the two are separate operations
	// rather than one that always does both.
	stack.pending_operator = "vi_change";
	stack.push("vi_operator_pending");
	stack.set_mode(keymap_registry::vi_command);
	EXPECT_TRUE(stack.pending_operator.empty());
	EXPECT_EQ(stack.layers.size(), 1u);
}

// ---------------------------------------------------------------------------
// Dispatch (#117 decision 4).
// ---------------------------------------------------------------------------

TEST(LeshperKeymapDispatch, TheEmacsDefaultsEditTheLineTheWayTheHardcodedTableDid) {
	// The behavioural half of "the table moved in rather than being rewritten".
	state s;
	type(s, "echo hi");
	EXPECT_EQ(text_of(s), "echo hi");
	press(s, named_key::home);
	EXPECT_EQ(cursor_of(s), 0u);
	press(s, named_key::end);
	EXPECT_EQ(cursor_of(s), 7u);
	press(s, control_w);
	EXPECT_EQ(text_of(s), "echo ");
	press(s, static_cast<char32_t>(0x01));   // Ctrl-A
	EXPECT_EQ(cursor_of(s), 0u);
	press(s, static_cast<char32_t>(0x1F));   // Ctrl-_, undo
	EXPECT_EQ(text_of(s), "echo hi");
}

TEST(LeshperKeymapDispatch, MotionOverACombiningMarkMovesByTheWholeCluster) {
	// What `MotionIsGraphemeWiseWhereTheEnumPathIsStillScalarWise` used to pin as
	// a DISAGREEMENT, asserted here as the single answer. The enum switch stepped
	// scalar values and stopped between the `e` and its accent; dispatch now runs
	// the registered `backward_char`, which asks the editor, which asks #108's
	// segmenter. F-3, finally, on the path a user's arrow key takes.
	state s;
	type(s, "x");
	press(s, U'e');
	press(s, static_cast<char32_t>(0x0301));   // COMBINING ACUTE ACCENT
	ASSERT_EQ(text_of(s), "xe\xCC\x81");
	ASSERT_EQ(cursor_of(s), 4u);

	press(s, named_key::left);
	EXPECT_EQ(cursor_of(s), 1u);   // over the whole cluster, not into it
	press(s, named_key::right);
	EXPECT_EQ(cursor_of(s), 4u);
	press(s, delete_character);
	EXPECT_EQ(text_of(s), "x");    // and one backspace takes the whole cluster
}

TEST(LeshperKeymapDispatch, ThePrintableFloorIsSelfInsertAndNothingElseIs) {
	// #117's floor: the one binding that is a rule rather than a table row. Alt-a
	// is not the character `a`, and Ctrl-A already IS a character - U+0001 - which
	// is below the floor rather than on it.
	EXPECT_TRUE(is_self_inserting(key_event::of(U'x')));
	EXPECT_TRUE(is_self_inserting(key_event::of(static_cast<char32_t>(0xE9))));
	EXPECT_FALSE(is_self_inserting(key_event::of(U'a', key_modifiers{.alt = true})));
	EXPECT_FALSE(is_self_inserting(key_event::of(named_key::up)));
	EXPECT_FALSE(is_self_inserting(key_event::of(U'\n')));
	EXPECT_FALSE(is_self_inserting(key_event::of(delete_character)));

	state s;
	press(s, U'a', key_modifiers{.alt = true});
	EXPECT_TRUE(s.buffer.empty());   // and an unbound Alt-a types nothing
	press(s, U'a');
	EXPECT_EQ(text_of(s), "a");
}

TEST(LeshperKeymapDispatch, TheTopmostKeymapWinsAndTheOneBelowStillAnswersForTheRest) {
	// Top-down, first exact match. The push shadows one binding and leaves the
	// rest of the base reachable, which is what makes a sub-mode a sub-mode rather
	// than a replacement.
	state s;
	editing_context& context = context_of(s);
	keymap* over = context.keymaps().create("shouty");
	over->bind(keys("<C-a>"), "end_of_line");

	type(s, "echo hi");
	s.keymaps.push("shouty");
	press(s, static_cast<char32_t>(0x01));   // Ctrl-A, rebound above
	EXPECT_EQ(cursor_of(s), 7u);
	press(s, static_cast<char32_t>(0x02));   // Ctrl-B, only the base binds it
	EXPECT_EQ(cursor_of(s), 6u);
}

TEST(LeshperKeymapDispatch, AnOpaqueKeymapStopsLookupAndTakesTheFloorWithIt) {
	// #117's hatch, and the rule that makes vi command mode possible without a
	// mode-specific branch anywhere in dispatch: an opaque keymap is the bottom of
	// the stack while it is pushed, and the `self_insert` floor is conceptually
	// beneath the bottom - so it goes too. The real pager map catches printables
	// with a default action (#230 made that default TYPE, then re-list); what is
	// pinned here is the bare flag with no default, which must swallow.
	state s;
	editing_context& context = context_of(s);
	keymap* pager = context.keymaps().create("pager");
	pager->opaque = true;
	pager->bind(keys("<C-b>"), "backward_char");

	type(s, "echo");
	s.keymaps.push("pager");
	const effects nothing = press(s, U'z');
	EXPECT_EQ(text_of(s), "echo");   // swallowed, not typed
	EXPECT_TRUE(nothing.empty());
	press(s, static_cast<char32_t>(0x01));   // Ctrl-A: the base is unreachable
	EXPECT_EQ(cursor_of(s), 4u);
	press(s, static_cast<char32_t>(0x02));   // but the pager's own binding runs
	EXPECT_EQ(cursor_of(s), 3u);
}

TEST(LeshperKeymapDispatch, AnOpaqueKeymapsDefaultActionCatchesWhatItSwallowed) {
	// The other half of the hatch: the pager routes unbound printables to its
	// default action. Nothing in dispatch knows what a pager is.
	state s;
	editing_context& context = context_of(s);
	keymap* pager = context.keymaps().create("pager");
	pager->opaque = true;
	pager->default_action = "self_insert";   // stands in for `pager_self_insert`

	s.keymaps.push("pager");
	type(s, "zq");
	EXPECT_EQ(text_of(s), "zq");
}

TEST(LeshperKeymapDispatch, ViCommandModeSwallowsAnUnboundPrintableAndStillMoves) {
	state s;
	type(s, "echo hi");
	s.keymaps.set_mode(keymap_registry::vi_command);
	type(s, "zqx");
	EXPECT_EQ(text_of(s), "echo hi");   // nothing typed itself
	press(s, U'0');
	EXPECT_EQ(cursor_of(s), 0u);
	press(s, U'l');
	EXPECT_EQ(cursor_of(s), 1u);
	press(s, U'$');
	EXPECT_EQ(cursor_of(s), 6u);   // on the last character
}

TEST(LeshperKeymapDispatch, AMultiKeySequenceRunsOnItsLastKey) {
	state s;
	editing_context& context = context_of(s);
	context.keymaps().find(keymap_registry::emacs)
		->bind(keys("<C-x><C-e>"), "beginning_of_line");

	type(s, "echo hi");
	const effects held = press(s, control_x);
	EXPECT_TRUE(held.empty());              // nothing ran, and nothing redrew
	EXPECT_TRUE(s.keymaps.holding());
	EXPECT_EQ(cursor_of(s), 7u);

	press(s, static_cast<char32_t>(0x05));  // Ctrl-E completes the sequence
	EXPECT_FALSE(s.keymaps.holding());
	EXPECT_EQ(cursor_of(s), 0u);            // beginning_of_line, not end_of_line
}

TEST(LeshperKeymapDispatch, APrefixHoldsEvenWhenTheShorterSequenceIsBoundToo) {
	// "resolves to the LONGEST exact match": with both `<C-x>` and `<C-x><C-e>`
	// bound, the short one must WAIT rather than fire, or the long one could
	// never be reached.
	state s;
	editing_context& context = context_of(s);
	keymap* emacs = context.keymaps().find(keymap_registry::emacs);
	emacs->bind(keys("<C-x>"), "end_of_line");
	emacs->bind(keys("<C-x><C-e>"), "beginning_of_line");

	type(s, "echo hi");
	press(s, named_key::home);
	press(s, control_x);
	EXPECT_TRUE(s.keymaps.holding());
	EXPECT_EQ(cursor_of(s), 0u);   // the short binding did NOT fire
}

TEST(LeshperKeymapDispatch, TheHoldResolvesToTheShorterBindingWhenTheDeadlinePasses) {
	// F-5, and the deadline is a PARAMETER: leshper never reads a clock. The loop
	// hands `now` in with the key, asks when to wake, and calls back at that
	// instant - the same three-call shape input_decoder has, for the same reason.
	using clock = std::chrono::steady_clock;
	state s;
	editing_context& context = context_of(s);
	keymap* emacs = context.keymaps().find(keymap_registry::emacs);
	emacs->bind(keys("<C-x>"), "end_of_line");
	emacs->bind(keys("<C-x><C-e>"), "beginning_of_line");

	type(s, "echo hi");
	press(s, named_key::home);

	const clock::time_point pressed_at = clock::now();
	EXPECT_TRUE(step(s, key_event::of(control_x), pressed_at).empty());
	const auto deadline = keymap_deadline(s);
	ASSERT_TRUE(deadline.has_value());
	EXPECT_EQ(*deadline, pressed_at + context.key_timeout);

	// An early wake - poll(2) returning on a signal - must not resolve a hold
	// that is still legitimately in flight.
	EXPECT_TRUE(keymap_expire(s, pressed_at).empty());
	EXPECT_TRUE(s.keymaps.holding());
	EXPECT_EQ(cursor_of(s), 0u);

	const effects resolved = keymap_expire(s, *deadline);
	EXPECT_FALSE(resolved.empty());
	EXPECT_FALSE(s.keymaps.holding());
	EXPECT_EQ(cursor_of(s), 7u);          // end_of_line, the longest exact match
	EXPECT_FALSE(keymap_deadline(s).has_value());
}

TEST(LeshperKeymapDispatch, ALonePrintableHeldOnlyByALongerBindingTypesItselfOnTheTimeout) {
	// The other half of the timeout, and the one that keeps a multi-key binding
	// from stealing a letter. `gg` bound means `g` holds; waiting must then type
	// the `g` the user asked for, because nothing longer can arrive and the floor
	// is the shorter match. zle's rule; the alternative - swallowing it - would
	// make binding any sequence over a printable unusable.
	state s;
	editing_context& context = context_of(s);
	context.keymaps().find(keymap_registry::emacs)->bind(keys("gg"), "beginning_of_line");

	type(s, "echo");
	press(s, U'g');
	EXPECT_TRUE(s.keymaps.holding());
	EXPECT_EQ(text_of(s), "echo");

	const effects typed = keymap_expire(s, std::chrono::steady_clock::now());
	EXPECT_FALSE(typed.empty());
	EXPECT_EQ(text_of(s), "echog");
	EXPECT_FALSE(s.keymaps.holding());

	// And the sequence itself still wins when it is completed in time.
	press(s, U'g');
	press(s, U'g');
	EXPECT_EQ(cursor_of(s), 0u);
	EXPECT_EQ(text_of(s), "echog");
}

TEST(LeshperKeymapDispatch, OnlyAPrefixWithABindingOfItsOwnGetsATime) {
	// zsh waits for ever after `^X`, and KEYTIMEOUT after an Esc that is bound
	// while `^[^[[D` is too (#486: vi mode with oh-my-zsh's dirhistory).
	using clock = std::chrono::steady_clock;
	state s;
	keymap* emacs = context_of(s).keymaps().find(keymap_registry::emacs);
	emacs->bind(keys("<C-x><C-e>"), "beginning_of_line");
	emacs->bind(keys("<Esc>"), "beginning_of_line");
	emacs->bind(keys("<Esc><Left>"), "end_of_line");
	type(s, "echo");

	const clock::time_point at = clock::now();
	step(s, key_event::of(control_x), at);
	EXPECT_TRUE(s.keymaps.holding());
	EXPECT_FALSE(keymap_deadline(s).has_value());
	step(s, key_event::of(U'q'), at);
	ASSERT_FALSE(s.keymaps.holding());

	step(s, key_event::of(char32_t{0x1B}), at);
	ASSERT_TRUE(keymap_deadline(s).has_value());
	step(s, timer_fired{k_keys_waited, 0}, at);
	EXPECT_TRUE(s.keymaps.holding());  // too early
	step(s, timer_fired{k_keys_waited, 0}, *keymap_deadline(s));
	EXPECT_FALSE(s.keymaps.holding());
	EXPECT_EQ(cursor_of(s), 0u);
}

// #539: with `<Esc><Esc>` bound and nothing else behind Esc, Esc acts at once and the
// second one still counts. Any other binding behind it, or another action on it, waits.
TEST(LeshperKeymapDispatch, AnEscActsAtOnceWhereOnlyASecondOneIsBoundBehindIt) {
	constexpr char32_t escape = U'\x1b';
	state s;
	editing_context& context = context_of(s);
	for (const std::string_view map : {keymap_registry::vi_insert, keymap_registry::vi_command})
		context.keymaps().find(map)->bind(keys("<Esc><Esc>"), "unix_line_discard");
	s.keymaps.set_mode(keymap_registry::vi_insert);
	type(s, "echo hi");
	const auto now = std::chrono::steady_clock::now();

	(void)step(s, key_event::of(escape), now);
	EXPECT_EQ(s.keymaps.mode(), keymap_registry::vi_command);
	EXPECT_EQ(cursor_of(s), 6u);
	EXPECT_TRUE(s.keymaps.holding());
	// The key behind it is a command, and Esc is not run again.
	(void)step(s, key_event::of(U'x'), now);
	EXPECT_EQ(text_of(s), "echo h");
	EXPECT_FALSE(s.keymaps.holding());

	// Nothing more when the time is over.
	s.keymaps.set_mode(keymap_registry::vi_insert);
	(void)step(s, key_event::of(escape), now);
	const std::size_t at = cursor_of(s);
	EXPECT_TRUE(keymap_expire(s, now + context.key_timeout).empty());
	EXPECT_FALSE(s.keymaps.holding());
	EXPECT_EQ(s.keymaps.mode(), keymap_registry::vi_command);
	EXPECT_EQ(cursor_of(s), at);

	// The second runs in insert mode, from where the cursor was: all of the line goes.
	s.keymaps.set_mode(keymap_registry::vi_insert);
	press(s, named_key::end);
	(void)step(s, key_event::of(escape), now);
	(void)step(s, key_event::of(escape), now);
	EXPECT_EQ(text_of(s), "");
	EXPECT_EQ(s.keymaps.mode(), keymap_registry::vi_insert);
	EXPECT_FALSE(s.keymaps.holding());

	context.keymaps().find(keymap_registry::vi_insert)->bind(keys("<Esc><Left>"), "end_of_line");
	(void)step(s, key_event::of(escape), now);
	EXPECT_EQ(s.keymaps.mode(), keymap_registry::vi_insert) << "it waits, as before";
	(void)keymap_expire(s, now + context.key_timeout);
	EXPECT_EQ(s.keymaps.mode(), keymap_registry::vi_command);
}

// #539: an Esc that closes something is not the first of two. `pager_auto` and vi's
// visual map are not opaque, so the pair below them made their Esc wait.
TEST(LeshperKeymapDispatch, AnEscThatClosesSomethingIsNotTheFirstOfTwo) {
	constexpr char32_t escape = U'\x1b';
	const auto now = std::chrono::steady_clock::now();
	const auto pair_in = [](state& s, std::string_view map) {
		context_of(s).keymaps().find(map)->bind(keys("<Esc><Esc>"), "unix_line_discard");
		s.keymaps.set_mode(map);
		type(s, "echo hi");
	};
	{
		state s;
		pair_in(s, keymap_registry::emacs);
		s.keymaps.push(keymap_registry::pager_auto);
		(void)step(s, key_event::of(escape), now);
		EXPECT_FALSE(s.keymaps.holding()) << "a popup's Esc waited";
		(void)step(s, key_event::of(escape), now);
		EXPECT_EQ(text_of(s), "echo hi");
	}
	{
		state s;
		pair_in(s, keymap_registry::emacs);
		s.keymaps.set_mode(keymap_registry::vi_command);
		context_of(s).keymaps().find(keymap_registry::vi_command)->bind(keys("<Esc><Esc>"), "unix_line_discard");
		(void)step(s, key_event::of(U'v'), now);
		ASSERT_EQ(s.keymaps.layers.size(), 2u);
		(void)step(s, key_event::of(escape), now);
		EXPECT_EQ(s.keymaps.layers.size(), 1u) << "visual mode is over at once";
		EXPECT_FALSE(s.keymaps.holding());
		EXPECT_EQ(text_of(s), "echo hi");
	}
	{
		state s;
		pair_in(s, keymap_registry::emacs);
		lesh::tl::vector<decoration_span> spans;
		lesh::tl::vector<virtual_text> texts;
		overlay_decoration box{0, "logo", 0, s.gen.value(), s.cursor.byte_offset()};
		s.marks.apply("logo", spans, texts, box, 1);
		ASSERT_NE(visible_overlay(s), nullptr);
		(void)step(s, key_event::of(escape), now);
		EXPECT_EQ(visible_overlay(s), nullptr);
		(void)step(s, key_event::of(escape), now);
		EXPECT_EQ(text_of(s), "echo hi");
		(void)step(s, key_event::of(escape), now);
		EXPECT_EQ(text_of(s), "") << "the two behind it are a pair";
	}
}

TEST(LeshperKeymapDispatch, AHoldThatMatchesNothingIsDroppedRatherThanTyped) {
	// The recovery from a mistake. Typing the `q` out of an abandoned `<C-x>q`
	// would put a character in the line the user never asked for, so an unmatched
	// SEQUENCE runs nothing - the floor and the default action both apply to a
	// lone key and deliberately not to this.
	state s;
	editing_context& context = context_of(s);
	context.keymaps().find(keymap_registry::emacs)
		->bind(keys("<C-x><C-e>"), "beginning_of_line");

	type(s, "echo");
	press(s, control_x);
	ASSERT_TRUE(s.keymaps.holding());
	const effects nothing = press(s, U'q');
	EXPECT_TRUE(nothing.empty());
	EXPECT_EQ(text_of(s), "echo");
	EXPECT_FALSE(s.keymaps.holding());

	// And an expiry with nothing bound at the held sequence drops it too.
	press(s, control_x);
	ASSERT_TRUE(s.keymaps.holding());
	EXPECT_TRUE(keymap_expire(s, std::chrono::steady_clock::now()).empty());
	EXPECT_FALSE(s.keymaps.holding());
	EXPECT_EQ(text_of(s), "echo");
}

TEST(LeshperKeymapDispatch, AKeymapNamingAnActionNobodyRegisteredIsAMissAndNotACrash) {
	// The same rule dispatch through an unregistered name follows on the ABI side
	// (ADR-0008): a miss leaves the state alone. An rc file that binds a typo must
	// not take the shell down with it.
	state s;
	editing_context& context = context_of(s);
	context.keymaps().find(keymap_registry::emacs)->bind(keys("<C-b>"), "backwrad_char");

	type(s, "echo");
	const state before = s;
	const effects nothing = press(s, static_cast<char32_t>(0x02));
	EXPECT_TRUE(nothing.empty());
	EXPECT_TRUE(s == before);
}

TEST(LeshperKeymapDispatch, ARebindingTakesEffectOnTheVeryNextKeystroke) {
	// F-13's point: every built-in behaviour is a named action, and naming it is
	// what makes it rebindable. There is no enum between the key and the action
	// any more, so this is a table edit and nothing else.
	state s;
	editing_context& context = context_of(s);
	type(s, "echo hi");
	press(s, static_cast<char32_t>(0x01));
	ASSERT_EQ(cursor_of(s), 0u);

	context.keymaps().find(keymap_registry::emacs)->bind(keys("<C-a>"), "end_of_line");
	press(s, static_cast<char32_t>(0x01));
	EXPECT_EQ(cursor_of(s), 7u);
}

TEST(LeshperKeymapDispatch, InjectedInputRunsThroughTheKeymapAndNotAroundIt) {
	// F-7, zle's `zle -U`: text pushed onto the input stack is read back AS THOUGH
	// TYPED, so a control character in it invokes its binding. Splicing it into
	// the buffer would be quicker and would break A-12.
	state s;
	type(s, "echo hi");
	step(s, injected_input{std::string("\x01") + "X"});
	EXPECT_EQ(text_of(s), "Xecho hi");   // Ctrl-A moved home, then X typed there
}

TEST(LeshperKeymapDispatch, ACandidateSequenceIsBuiltInsideTheStringsSmallBuffer) {
	// N-2's constraint, as the property that satisfies it rather than as a timing.
	// Dispatch builds `pending + this key` on every keystroke, and that string
	// must not reach the heap. Six bytes a key is what buys it: the small-string
	// buffer holds three keys, and no default keymap binds a sequence longer than
	// two - so a held prefix costs an allocation only where a user has bound one
	// deliberately, and never on the ordinary keystroke.
	std::string probe;
	const size_t small = probe.capacity();
	EXPECT_GE(small, 3 * encoded_key_size);

	encode_key(key_event::of(control_x), probe);
	encode_key(key_event::of(U'e'), probe);
	encode_key(key_event::of(named_key::left), probe);
	EXPECT_EQ(probe.capacity(), small) << "building a three-key candidate reached the heap";

	// And the longest action name a default table names still fits, so the
	// resolution that carries it back does not allocate either.
	EXPECT_LE(std::string_view("delete_backward_word").size(), small);
}

TEST(LeshperKeymapDispatch, TwoStatesShareNothingAndAContextIsSharedByCopy) {
	// The ownership decision, asserted. A registry is ENVIRONMENT: copying a state
	// must not fork the user's bindings, and N-3's equality must not compare them.
	state first;
	context_of(first).keymaps().find(keymap_registry::emacs)
		->bind(keys("<C-b>"), "end_of_line");

	state second;
	type(second, "echo hi");
	press(second, static_cast<char32_t>(0x02));
	EXPECT_EQ(cursor_of(second), 6u);   // its own default table, unaffected

	// A copy shares the context and stays EQUAL to its original, because the
	// context is not part of what a state is.
	const state copied = first;
	EXPECT_TRUE(copied == first);
	EXPECT_EQ(copied.context, first.context);
}

// --- the default keymaps are filled when they are first asked for (#354) ---------

namespace {
std::string_view action_on(const keymap* map, std::string_view notation) {
	for (const keymap::entry& one : map->entries())
		if (std::string_view{one.keys} == keys(notation))
			return one.action;
	return {};
}

int g_host_calls = 0;
void host_keys_for_test(void*, std::string_view name, keymap& into) {
	++g_host_calls;
	if (name == keymap_registry::vi_insert)
		into.bind(keys("<C-m>"), "accept_line");
	if (name == keymap_registry::picker)
		into.bind(keys("<C-m>"), "accept_line");
}
} // namespace

TEST(LeshperKeymapDefaults, TheHostsKeysJoinADefaultMapAtItsFirstUseAndNoOther) {
	g_host_calls = 0;
	keymap_registry maps;
	maps.install_defaults();
	ASSERT_NE(maps.find(keymap_registry::vi_insert), nullptr);   // filled before the host came
	maps.set_host_keys(&host_keys_for_test, nullptr);
	EXPECT_EQ(g_host_calls, 1);
	EXPECT_EQ(action_on(maps.find(keymap_registry::vi_insert), "<C-m>"), "accept_line");

	// Listing the names fills nothing.
	std::vector<std::string> names;
	maps.names(names);
	EXPECT_EQ(names.size(), 11u);
	EXPECT_EQ(g_host_calls, 1);

	// A first use fills once; a user's own map gets no host keys.
	ASSERT_NE(maps.find(keymap_registry::emacs), nullptr);
	ASSERT_NE(maps.find(keymap_registry::emacs), nullptr);
	ASSERT_NE(maps.create("mine"), nullptr);
	ASSERT_NE(maps.find("mine"), nullptr);
	EXPECT_EQ(g_host_calls, 2);
	EXPECT_TRUE(maps.find("mine")->empty());
}

TEST(LeshperKeymapDefaults, AMapMadeFromAnotherDoesNotSeeKeysBoundThereLater) {
	keymap_registry maps;
	maps.install_defaults();
	// `history` has the picker's table as lesh ships it, not a user's changes.
	maps.find(keymap_registry::picker)->bind(keys("<C-x>"), "undo");
	EXPECT_EQ(action_on(maps.find(keymap_registry::history), "<C-x>"), "");
	EXPECT_EQ(action_on(maps.find(keymap_registry::history), "<C-o>"), "panel_view_next");
	// A copy of a map nobody used yet is a copy of its full table.
	const keymap* const copy = maps.create("mine", keymap_registry::vi_command);
	ASSERT_NE(copy, nullptr);
	EXPECT_EQ(copy->entries().size(), maps.find(keymap_registry::vi_command)->entries().size());
	EXPECT_FALSE(copy->empty());
}

// --- lesh's own actions are constant tables (#354) ----------------------------------

namespace {
int32_t replaced_action(lesh_editor*, const lesh_invocation*, void*) { return LESH_OK; }
} // namespace

TEST(LeshperActionTable, AReplacedDefaultKeepsItsOriginalBehindTheDot) {
	registry reg;
	register_builtin_actions(reg);
	const auto kill = reg.actions.find("kill_line");
	ASSERT_TRUE(kill);
	EXPECT_STREQ(kill->name, "kill_line");
	const std::size_t all = reg.actions.size();

	int own = 0;
	ASSERT_EQ(lesh_action_register(&reg, "kill_line", &replaced_action, &own), LESH_OK);
	EXPECT_EQ(reg.actions.find("kill_line")->fn, &replaced_action);
	EXPECT_EQ(reg.actions.find("kill_line")->userdata, &own);
	EXPECT_EQ(reg.actions.find(".kill_line")->fn, kill->fn);
	EXPECT_STREQ(reg.actions.find(".kill_line")->name, ".kill_line");
	EXPECT_EQ(reg.actions.size(), all);   // one name, listed once
}

TEST(LeshperActionTable, ARemovedDefaultIsGoneWithItsOriginalUntilItIsMadeAgain) {
	registry reg;
	register_builtin_actions(reg);
	const std::size_t all = reg.actions.size();
	ASSERT_EQ(lesh_action_unregister(&reg, "undo"), LESH_OK);
	EXPECT_FALSE(reg.actions.find("undo"));
	EXPECT_FALSE(reg.actions.find(".undo"));
	EXPECT_EQ(reg.actions.size(), all - 2);
	EXPECT_EQ(lesh_action_unregister(&reg, "undo"), LESH_ERR_NOTFOUND);

	// The first definition after that is the original again.
	ASSERT_EQ(lesh_action_register(&reg, "undo", &replaced_action, nullptr), LESH_OK);
	EXPECT_EQ(reg.actions.find(".undo")->fn, &replaced_action);
	EXPECT_EQ(reg.actions.size(), all);
}

TEST(LeshperActionTable, EveryShippedActionIsFoundAndListedInNameOrder) {
	state s;
	const action_table& actions = context_of(s).actions().actions;
	const auto& names = actions.names();
	EXPECT_EQ(names.size(), 328u);   // 164 and their originals
	EXPECT_TRUE(std::is_sorted(names.begin(), names.end()));
	EXPECT_EQ(std::adjacent_find(names.begin(), names.end()), names.end());
	for (const std::string_view name : names) {
		const auto found = actions.find(name);
		ASSERT_TRUE(found) << std::string{name};
		EXPECT_EQ(std::string_view{found->name}, name);
		EXPECT_NE(found->fn, nullptr);
	}
	for (const std::string_view none : {"", ".", "..undo", "und", "undoo"})
		EXPECT_FALSE(actions.find(none)) << std::string{none};
}
