#pragma once

#include "leshtl/arena.h"
#include "leshtl/arena_array.h"

#include <cstddef>
#include <cstdlib>

namespace lesh::tl {

// THE HEAP FALLBACKS ONE SCOPE HAS TAKEN OUT OF AN ARENA, AND THE DESTRUCTOR
// THAT GIVES THEM BACK.
//
// `buffer_pool::allocate` returning false means the arena could not serve the
// request, the block came from `malloc`, and THE CALLER OWNS IT. Twelve sites in
// the runtime discarded that bool, copied into the block, and handed the pointer
// to something command-scoped that then went away - so every allocation past the
// 32 KB boundary was LOST WHILE THE SHELL RAN. Not freed late at exit: the block
// was unreachable the moment the command ended, which is why LeakSanitizer
// classed them as direct leaks, and why an ordinary `while` loop reached 134 MB
// of resident memory and kept climbing (#226).
//
// This is the shape the two sites that had it right already proved -
// `arena_array`'s own heap fallback, and the `arena_block` the highlighter's
// computes kept in reactors.cpp, which #226 promoted to this type - with the one
// thing neither needed: A SCOPE USUALLY TAKES MORE THAN ONE BLOCK. An argv takes one per word, a field list one per field, so a wrapper
// around a single pointer would have to be instantiated per word - inside the
// loop that produces them, where it cannot outlive the array the words are
// pushed into. Owning a RUN of blocks is what lets the owner sit where the
// CONSUMER sits: beside the `argv` in `run_simple_command`, in the `expander`
// that hands out the views, at the top of the function that returns one.
//
// WHY THE POOL DOES NOT OWN THEM INSTEAD. It was the cheaper change - one place
// against twelve - and it does not meet the requirement. A pool lives as long as
// the shell does, so a pool that kept its overflow blocks would turn a leak into
// reachable growth and the loop would climb exactly as before. The executor does
// rewind the pool after every command now (#323), but a rewind moves the bump
// pointer and nothing else: it reclaims pool storage and cannot see a heap
// block. The lifetime has to be the CONSUMER's, and only the consumer knows it.
//
// COSTS NOTHING WHEN THE ARENA SERVES THE REQUEST, which is the case this design
// exists to keep fast: `take` is `allocate` plus one branch on its return, the
// ledger below allocates only the first time a block actually overflows, and the
// destructor walks an empty array. No virtual, no shared ownership, no
// allocation on construction.
class arena_blocks {
public:
	explicit arena_blocks(buffer_pool& pool) noexcept
		// Capacity ZERO deliberately: an owner is declared at the top of every
		// expansion, and almost all of them never overflow. `arena_array`'s reserve
		// is a no-op at zero, so declaring one is two stores and the first push
		// pays for the rest.
		: _pool(pool), _owned(pool, 0) {}

	~arena_blocks() noexcept {
		for (char* block : _owned)
			std::free(block);
	}

	arena_blocks(const arena_blocks&) = delete;
	arena_blocks& operator=(const arena_blocks&) = delete;

	// Bump-allocates `bytes` and, when the arena could not serve them, remembers
	// the block so this scope's destructor releases it.
	//
	// The alignment default matches `buffer_pool::allocate`'s and for the same
	// reason: an allocator that hands back suitably-aligned memory by default is
	// the only kind that is safe to use generically. Callers that genuinely want
	// packed bytes ask for 1, which is what every string copy here does.
	//
	// The returned pointer is NOT the caller's to `free` or `realloc` - it may be
	// arena storage, and when it is not, this object is already holding it.
	[[nodiscard]] char* take(std::size_t bytes,
	                         std::size_t alignment = alignof(std::max_align_t)) noexcept {
		char* raw = nullptr;
		if (_pool.allocate(bytes, raw, alignment))
			return raw;
		// The ledger is itself arena-backed, and correct when the arena is full:
		// `arena_array` frees its own heap fallback. Pushed AFTER the block is
		// taken, so growing the ledger cannot move it.
		_owned.push(raw);
		return raw;
	}

	// Takes over every block `other` holds, which then holds none: what `other`
	// handed out now lives as long as this owner (#326). Both must take from the
	// same arena, or the pool blocks among the views would not be this scope's.
	void adopt(arena_blocks& other) noexcept {
		for (char* block : other._owned)
			_owned.push(block);
		other._owned.truncate(0);
	}

	// The arena this owner takes from, for scratch that lives as long as the
	// caller's scope and needs no ledger of its own: an `arena_array` frees its
	// own heap fallback, so it can be built on this pool directly (#292).
	[[nodiscard]] buffer_pool& pool() const noexcept { return _pool; }

private:
	buffer_pool& _pool;
	// The blocks that came from the arena's heap fallback, in the order taken.
	arena_array<char*> _owned;
};

} // namespace lesh::tl
