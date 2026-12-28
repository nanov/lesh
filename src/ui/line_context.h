#pragma once

// ONE PARSE OF THE LINE BEING TYPED, FOR EVERYBODY WHO READS IT (#455).
//
// The highlighter parsed the line and completion lexed it, twice a Tab, each
// with rules of its own about what a command is. Both read this now: the line
// as typed, the shell's grammar options and NO ALIAS, so that every span is
// where the user sees it. What a command stands for through its aliases is a
// second question, `stands_for`, asked by who wants to know.
//
// WHEN IT IS PARSED. Once per edit, by whoever asks first - the highlighter's
// fiber, a Tab in the key's own turn - and the rest find it done: `follow` and
// `read` compare the text, which is the whole question, and hand out the tree
// there is. Nobody waits for anybody, and with no reader typing parses nothing.
//
// Who has no reactor to read it from SUBSCRIBES, and is called with every line
// by one that is registered for the purpose, `buffer_parse`, for as long as
// there is a subscriber. The highlighter is not one: its own fiber would only
// have a second one to wait behind, at 1,300 instructions a key.
//
// WHO MAY HOLD IT, AND HOW LONG. A tree belongs to one of two slots, each with
// an arena of its own.
//
//   `follow` is for reactors: the line has moved on to this text. Its tree
//   stays put until the line moves on again, so a reader may yield in the
//   middle of it, and asks `get` with its handle afterwards: null, "stale",
//   once the line has moved on.
//
//   `read` is for the length of a call that does not yield: any text at all,
//   the one an action is still staging too. It never touches the line's slot,
//   so an action that is refused leaves the readers of the line their tree.
//
// A rewind therefore happens under nobody: the slot that is rewound is the one
// the line left, and its readers were superseded when it did.
//
// ONE THREAD (ADR-0011). Nothing here is copied or locked for another; what a
// handle guards against is a fiber resumed after the line changed.

#include "leshtl/arena.h"
#include "leshtl/arena_blocks.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"
#include "syntax/ast.h"
#include "syntax/cursor.h"
#include "syntax/parser.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

extern "C" {
typedef struct lesh_registry lesh_registry;
typedef struct lesh_request lesh_request;
}

namespace lesh::ui {

// The grammar a line is parsed with while it is typed: the shell's options
// (#452) and no alias. #95's finding: with a table, `alias e='echo '` puts the
// substituted tokens in a text region and the `e` the user typed is covered by
// no token at all.
class typed_grammar final : public syntax::alias_source {
public:
	bool lookup_alias(std::string_view, std::string_view&) const override { return false; }
	[[nodiscard]] std::uint16_t grammar_options() const noexcept override { return options; }
	[[nodiscard]] bool reserved_word_disabled(std::string_view word) const noexcept override {
		return words != nullptr && words->reserved_word_disabled(word);
	}

	// The lesh preset's, for a context with no session.
	std::uint16_t options = close_brace_ends_command | brace_words | groups_in_words | zsh_loop_forms
	                        | short_loops | short_repeat | syntax::alias_source::zsh_grammar
	                        | amp_redirects | process_substitution | equals_substitution
	                        | posix_declarations_take_lists | timed_stages;
	// Whom to ask about a word `disable -r` switched off, only while the options
	// say there is one.
	const syntax::alias_source* words = nullptr;
};

// The words of one command, unquoted: `arena` holds them end to end, `bounds`
// an (offset, length) pair for each.
struct word_list {
	tl::small_string arena;
	tl::vector<std::uint32_t> bounds;

	void clear() noexcept {
		arena.clear();
		bounds.clear();
	}
	void push(std::string_view raw);
	[[nodiscard]] std::size_t size() const noexcept { return bounds.size() / 2; }
	[[nodiscard]] std::string_view operator[](std::size_t i) const noexcept {
		return std::string_view{arena}.substr(bounds[2 * i], bounds[2 * i + 1]);
	}
};

class line_context {
public:
	line_context() = default;
	line_context(const line_context&) = delete;
	line_context& operator=(const line_context&) = delete;
	LESH_TL_CLASS_HEAP

	// One text's tree, by name. Null-initialized it is stale from the start.
	class handle {
	public:
		handle() = default;
		// The buffer's generation the line was followed at, for a reader that
		// keeps something per generation.
		[[nodiscard]] std::uint64_t generation() const noexcept { return _generation; }

	private:
		friend class line_context;
		std::uint64_t _serial = 0;
		std::uint64_t _generation = 0;
	};

	// THE SHELL'S OPTION BITS, by value (`alias_source::grammar_option`). The
	// session hands them over at every command boundary, where they change, so
	// no keystroke reads shell state for them.
	// `words` is asked while the options hold words_disabled, and so has to
	// outlive them.
	void set_grammar(std::uint16_t options,
	                 const syntax::alias_source* words = nullptr) noexcept {
		_grammar.options = options;
		_grammar.words = words;
		// The bit is not which words, so a tree parsed under it is not kept.
		if ((options & syntax::alias_source::words_disabled) != 0) [[unlikely]]
			_slots[0].serial = _slots[1].serial = 0;
	}

	// The line is `text` now. Parses it unless that has been done.
	handle follow(std::string_view text, std::uint64_t generation);

	// The line's tree, or null when it is no longer the line `of` was given for.
	// Ask again after every yield.
	[[nodiscard]] const syntax::tree* get(handle of) const noexcept {
		const slot& now = _slots[_line];
		return of._serial != 0 && now.serial == of._serial ? &*now.parsed : nullptr;
	}

	// `text`, parsed, until the next call of anything here but `at`. Not for a
	// caller that yields.
	[[nodiscard]] const syntax::tree& read(std::string_view text);

	// Where `cursor` stands in `text`: worked out once per text and cursor.
	struct place {
		const syntax::tree& tree;
		syntax::cursor_facts facts;
	};
	[[nodiscard]] place at(std::string_view text, std::size_t cursor);

	// --- What the command stands for ------------------------------------------

	// The words of the command `at` belongs to, up to the word under the cursor
	// and without it. Assignments and redirections are none of its words.
	static void words_before(const syntax::tree& t, const syntax::cursor_facts& at,
	                         word_list& into);

	// All the words of `command`, by the same rule (#461).
	static void words_of(const syntax::tree& t, const syntax::node& command, word_list& into);

	// THE SAME QUESTION WITH THE ALIASES SUBSTITUTED (#456), by the parser and so
	// by the shell's own rules: chains, an alias that names itself, one that ends
	// in a blank, a global one, one with several commands in it. What is parsed is
	// the command up to the word under the cursor, never that word.
	//
	// False when no alias takes part, after one lookup. Otherwise `role` says what
	// the word under the cursor is (an alias may end in `; ` or `| sudo `) and
	// `words` what comes before it when it is an argument. Not kept from one
	// question to the next: a hook may define an alias with the line unchanged.
	bool stands_for(const place& from, const syntax::alias_source& aliases,
	                syntax::cursor_role& role, word_list& words);

	// The command's name as typed, or empty when it has none yet.
	[[nodiscard]] static std::string_view typed_command(const syntax::tree& t,
	                                                    const syntax::cursor_facts& at) noexcept;

	// --- Subscribers ------------------------------------------------------------

	// Called with every line, parsed, from the `buffer_parse` reactor's fiber. It
	// must not yield, and a slow one belongs in a reactor of its own that calls
	// `follow`: here it delays the subscribers behind it.
	using ready_fn = void (*)(void* userdata, line_context& lines, handle line);
	void subscribe(void* userdata, ready_fn ready);
	void unsubscribe(void* userdata) noexcept;

	// Where the reactor is registered while there is a subscriber. This object
	// outlives the registry, as every reactor's context does.
	void attach(::lesh_registry* registry);

	// How many parses there have been, for the tests.
	[[nodiscard]] std::size_t parses() const noexcept { return _parses; }

private:
	struct slot {
		// Room for a 4 KiB line's tree (~120 KB, #95) several times over. Longer
		// ones fall back to the heap block by block, which the tree gives back.
		tl::buffer_pool pool{512u * 1024u};
		char* mark = pool.at();
		std::optional<tl::arena_blocks> text;
		std::optional<syntax::tree> parsed;
		std::uint64_t serial = 0;
		std::uint16_t options = 0;
		// `at`'s last answer.
		std::size_t cursor = 0;
		bool located = false;
		syntax::cursor_facts facts;

		slot() = default;
		slot(const slot&) = delete;
		slot& operator=(const slot&) = delete;
	};

	[[nodiscard]] bool holds(const slot& s, std::string_view text) const noexcept;
	void parse_into(slot& s, std::string_view text);
	slot& slot_for(std::string_view text);
	void settle();
	static std::int32_t react(::lesh_request* request, void* self);

	typed_grammar _grammar;
	slot _slots[2];
	std::size_t _line = 0;  // which of them is the line's
	std::uint64_t _next_serial = 1;
	std::size_t _parses = 0;

	// `stands_for`'s own arena, and the reactor's copy of the buffer.
	std::optional<tl::buffer_pool> _aside;
	tl::small_string _arriving;

	struct subscriber {
		void* userdata = nullptr;
		ready_fn ready = nullptr;
	};
	tl::vector<subscriber> _subscribers;
	::lesh_registry* _registry = nullptr;
	bool _registered = false;
};

} // namespace lesh::ui
