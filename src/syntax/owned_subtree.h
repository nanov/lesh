#pragma once

#include "leshtl/arena.h"
#include "syntax/ast.h"
#include "syntax/source_map.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include "leshtl/string.h"

namespace lesh::syntax {

// ONE SUBTREE, COPIED OUT OF THE TREE IT WAS PARSED IN, OWNING EVERYTHING IT
// READS (#234). What a shell function's body is.
//
// A function used to be `{tree*, node_index}`: a pointer into whatever tree its
// definition was parsed in. That made the function's lifetime the TREE's, and
// trees are per command - so the read loop kept every tree it ever parsed, the
// interactive session kept every line's text, and a function defined by `eval` or
// `.`, whose trees die with the call, read freed memory when it was called later.
//
// THE SHAPE IS THE TREE'S OWN, not a second representation. The subtree's nodes,
// their child runs, their token range, their here-document records and the alias
// bodies their tokens were lexed from are copied into a `tree` of their own, with
// node, token and here-doc indices rebased and every byte offset moved into a
// text buffer this object holds. The executor runs it with the same
// `run_node(tree, node)` it runs everything else with, so a call costs exactly
// what it cost before: nothing is copied or allocated per call.
//
// COPIED, NOT RE-PARSED. Re-parsing the body's text was the other way to get an
// owned tree, and it gives a different answer: POSIX substitutes aliases when the
// definition is READ, so re-reading the text later would substitute whatever the
// aliases are by then, and a here-document body may sit outside the body's text
// altogether (`f() { cat <<E; }` then the body lines). The copy is the parse that
// already happened.
//
// WHAT THE TEXT HOLDS. The input bytes from the start of the line the subtree's
// first byte is on to the end of its last referenced byte - a here-document body
// past the closing brace included - then every alias body the command's tree
// registered, then their names. Starting at a LINE START is what keeps a column
// right without storing one, and `first_line` carries the line number, so
// `$LINENO` and a diagnostic inside the body name the place it was written.
//
// ONE ALLOCATION FOR THE ARRAYS: the counts are measured before anything is
// copied, and the arena is sized to hold every array exactly once, so no array
// grows and none falls back to the heap.
//
// SHARED, BECAUSE A BODY CAN OUTLIVE ITS TABLE ENTRY: `f() { f() { :; }; echo; }`
// replaces f while f's old body is running. The table holds one reference and a
// running call another; the body is freed by whichever lets go last. The count is
// NOT atomic - only the thread that runs shell code ever holds one.
class owned_subtree {
public:
	// `lines` must be a mapper over `from.source()`: the caller's, because its
	// memo is what keeps finding the definition's line from being a scan from byte
	// zero for every function a long rc file defines.
	[[nodiscard]] static owned_subtree* copy(const syntax::tree& from, node_index root,
	                                         const source_map& lines);

	owned_subtree(const owned_subtree&) = delete;
	owned_subtree& operator=(const owned_subtree&) = delete;
	~owned_subtree();

	[[nodiscard]] const syntax::tree& tree() const noexcept { return _tree; }
	[[nodiscard]] node_index root() const noexcept { return _root; }
	// Everything the body may read as text: its lines, the here-documents after
	// it and the aliases it was read with.
	[[nodiscard]] std::string_view text() const noexcept { return _text; }
	// What this body holds on the heap, for the tests that assert a shell's memory
	// is proportional to the functions it defined.
	[[nodiscard]] size_t bytes() const noexcept;

	// How many bodies exist in this process. Debug evidence that a redefinition or
	// `unset -f` frees the old body rather than parking it somewhere.
	[[nodiscard]] static size_t live() noexcept { return _live.load(std::memory_order_relaxed); }

	// Where it was defined, an index the shell gives meaning to (shell_state's
	// interned file names); 0 for nowhere.
	[[nodiscard]] uint32_t file() const noexcept { return _tree.file(); }
	void set_file(uint32_t file) noexcept { _tree.set_file(file); }
	void set_first_line(uint32_t line) noexcept { _tree.set_first_line(line); }
	// How many lines above the body a function's name was, for `declare -F`.
	[[nodiscard]] uint32_t name_above() const noexcept { return _name_above; }
	void set_name_above(uint32_t lines) noexcept { _name_above = lines; }

	void retain() noexcept { ++_refs; }
	// Deletes this object when the last reference goes.
	void release() noexcept {
		if (--_refs == 0)
			tl::destroy(this);
	}
	[[nodiscard]] bool shared() const noexcept { return _refs > 1; }

private:
	owned_subtree(tl::string text, size_t source_length, size_t arena_bytes,
	              const syntax::tree::capacities& sizes);

	// Declared in this order so they are destroyed in the reverse: the tree's
	// arrays live in the arena, and its views point into the text.
	tl::string _text;
	tl::buffer_pool _arena;
	syntax::tree _tree;
	node_index _root = no_node;
	uint32_t _refs = 1;
	uint32_t _name_above = 0;

	static inline std::atomic<size_t> _live{0};
};

} // namespace lesh::syntax
