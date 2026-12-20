#pragma once

// A STRING-TO-STRING MAP THAT ITERATES IN INSERTION ORDER (#365): the storage
// of one associative array, `typeset -A h`.
//
// Neither name table fits. `name_table` iterates in slot order, and a freed
// slot is taken back by the next insert, so `unset 'h[a]'; h[z]=1` would list
// z where a was; and every table costs a 64-slot chunk, too much for the
// three-key hash a script makes in a function. `ordered_name_table` sorts by
// name, an O(n) insert. This is the compact dict CPython has used since 3.6:
//
//   THE ENTRIES are a vector in insertion order: key, value and the key's hash.
//   An erase leaves a TOMBSTONE (an entry marked dead) so no later entry moves
//   and the order holds. When the dead outnumber the live, one pass packs them
//   out and rebuilds the index.
//
//   THE INDEX is an open-addressing array of 8-byte buckets, the hash in the
//   high half and the entry's position plus one in the low half (0 is empty),
//   linear probing over a power-of-two mask at or below half load, deletion by
//   backward shift - name_table's index, so a lookup touches one bucket line and
//   then the one entry it names.
//
// ITERATION SKIPS THE DEAD: `slots()` and `live(i)` walk the entries.
//
// A key's address is stable only until the next insert, like tl::vector's.
// ONE THREAD (ADR-0011).

#include "leshtl/hash.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"

#include <cstddef>
#include <cstdint>
#include <string_view>
#include <utility>

namespace lesh::tl {

class insertion_map {
public:
	struct entry {
		small_string key;
		small_string value;
		std::uint32_t hash = 0;
		bool live = true;
	};

	insertion_map() = default;
	insertion_map(const insertion_map&) = delete;
	insertion_map& operator=(const insertion_map&) = delete;
	LESH_TL_CLASS_HEAP

	[[nodiscard]] std::size_t size() const noexcept { return _live; }
	[[nodiscard]] bool empty() const noexcept { return _live == 0; }

	// Every entry ever inserted and not yet packed out, live or dead, in order.
	[[nodiscard]] std::size_t slots() const noexcept { return _entries.size(); }
	[[nodiscard]] const entry& at(std::size_t i) const noexcept { return _entries[i]; }

	[[nodiscard]] const small_string* find(std::string_view key) const noexcept {
		if (_live == 0)
			return nullptr;
		const std::uint32_t h = fold(hash_bytes(key));
		const std::size_t b = probe(key, h);
		return _index[b] == 0 ? nullptr : &_entries[position(_index[b])].value;
	}
	[[nodiscard]] small_string* find(std::string_view key) noexcept {
		return const_cast<small_string*>(std::as_const(*this).find(key));
	}

	// The value under `key`, created empty at the end of the order when there
	// was none; `.second` says whether it was created.
	std::pair<small_string*, bool> try_emplace(std::string_view key) {
		if (_index.size() < 2 * (_live + 1)) [[unlikely]]
			rehash(_index.empty() ? 8 : _index.size() * 2);
		const std::uint32_t h = fold(hash_bytes(key));
		const std::size_t b = probe(key, h);
		if (_index[b] != 0)
			return {&_entries[position(_index[b])].value, false};
		_index[b] = bucket(h, _entries.size());
		entry& e = _entries.emplace_back();
		e.key.assign(key);
		e.hash = h;
		++_live;
		return {&e.value, true};
	}

	bool erase(std::string_view key) noexcept {
		if (_live == 0)
			return false;
		const std::uint32_t h = fold(hash_bytes(key));
		std::size_t i = probe(key, h);
		if (_index[i] == 0)
			return false;
		entry& e = _entries[position(_index[i])];
		e.live = false;
		e.key.clear();
		e.value.clear();
		--_live;
		// Backward shift: each bucket after the hole that may move into it does.
		const std::size_t mask = _index.size() - 1;
		for (std::size_t j = (i + 1) & mask; _index[j] != 0; j = (j + 1) & mask) {
			const std::size_t home = (_index[j] >> 32) & mask;
			// The entry at j stays when its home lies cyclically in (i, j].
			const bool stays = i <= j ? (i < home && home <= j) : (i < home || home <= j);
			if (stays)
				continue;
			_index[i] = _index[j];
			i = j;
		}
		_index[i] = 0;
		const std::size_t dead = _entries.size() - _live;
		if (dead > 16 && dead > _live) [[unlikely]]
			pack();
		return true;
	}

	void clear() noexcept {
		_entries.clear();
		for (std::uint64_t& b : _index)
			b = 0;
		_live = 0;
	}

private:
	[[nodiscard]] static std::uint32_t fold(std::uint64_t h) noexcept {
		return static_cast<std::uint32_t>(h ^ (h >> 32));
	}
	[[nodiscard]] static std::uint64_t bucket(std::uint32_t h, std::size_t at) noexcept {
		return (static_cast<std::uint64_t>(h) << 32) | static_cast<std::uint32_t>(at + 1);
	}
	[[nodiscard]] static std::size_t position(std::uint64_t b) noexcept {
		return static_cast<std::uint32_t>(b) - 1;
	}

	// The bucket holding `key`, or the empty one where it would go. The index
	// is never full: it stays at or below half load.
	[[nodiscard]] std::size_t probe(std::string_view key, std::uint32_t h) const noexcept {
		const std::size_t mask = _index.size() - 1;
		for (std::size_t b = h & mask;; b = (b + 1) & mask) {
			const std::uint64_t at = _index[b];
			if (at == 0)
				return b;
			if (static_cast<std::uint32_t>(at >> 32) == h && _entries[position(at)].key.view() == key)
				return b;
		}
	}

	void rehash(std::size_t buckets) {
		_index.assign(buckets, 0);
		const std::size_t mask = buckets - 1;
		for (std::size_t at = 0; at < _entries.size(); ++at) {
			const entry& e = _entries[at];
			if (!e.live)
				continue;
			std::size_t b = e.hash & mask;
			while (_index[b] != 0)
				b = (b + 1) & mask;
			_index[b] = bucket(e.hash, at);
		}
	}

	// The dead packed out, order kept, and the index rebuilt for the new places.
	void pack() {
		std::size_t put = 0;
		for (std::size_t at = 0; at < _entries.size(); ++at) {
			if (!_entries[at].live)
				continue;
			if (put != at)
				_entries[put] = std::move(_entries[at]);
			++put;
		}
		_entries.truncate(put);
		rehash(_index.size());
	}

	vector<entry> _entries;
	vector<std::uint64_t> _index;
	std::size_t _live = 0;
};

} // namespace lesh::tl
