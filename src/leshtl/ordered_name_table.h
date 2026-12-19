#pragma once

// A NAME TABLE THAT ALSO ITERATES IN NAME ORDER (#350 stage 6b): what
// `std::map<std::string, T, std::less<>>` was in the line editor's registries.
//
// The editor's action, reactor and keymap tables are looked up by name on the
// keystroke path and LISTED in name order: `lesh_action_name(index)`, the
// keymap names a console prints, and the order the reactors run in, which a
// test can see. A `name_table` gives the lookup and stable addresses - a
// `keymap*` handed out by `find` stays good while other maps are created - and
// `_order` beside it keeps one pointer per entry sorted by name, so a listing
// is a walk and `at(index)` is one load.
//
// An insert or erase moves pointers in `_order` (O(n)); a lookup is the
// table's. These tables hold tens to a few hundred names and change when a
// user binds or registers something, not per key.
//
// Iteration yields `{first, second}` - the name and a reference to the value -
// so `for (const auto& [name, value] : table)` reads as it did over the map.

#include "leshtl/name_table.h"
#include "leshtl/vector.h"
#include "leshtl/vector_edit.h"

#include <algorithm>
#include <cstddef>
#include <string_view>
#include <utility>

namespace lesh::tl {

template <typename T>
class ordered_name_table {
public:
	template <typename V>
	struct entry_ref {
		std::string_view first;
		V& second;
	};

	template <typename V>
	class basic_iterator {
	public:
		explicit basic_iterator(T* const* at) noexcept : _at(at) {}
		entry_ref<V> operator*() const noexcept {
			return {name_table<T>::name_of(*_at), **_at};
		}
		basic_iterator& operator++() noexcept {
			++_at;
			return *this;
		}
		friend bool operator==(const basic_iterator&, const basic_iterator&) noexcept = default;

	private:
		T* const* _at;
	};

	using iterator = basic_iterator<T>;
	using const_iterator = basic_iterator<const T>;

	ordered_name_table() = default;
	ordered_name_table(const ordered_name_table&) = delete;
	ordered_name_table& operator=(const ordered_name_table&) = delete;

	[[nodiscard]] std::size_t size() const noexcept { return _order.size(); }
	[[nodiscard]] bool empty() const noexcept { return _order.empty(); }

	[[nodiscard]] T* find(std::string_view name) noexcept { return _table.find(name); }
	[[nodiscard]] const T* find(std::string_view name) const noexcept { return _table.find(name); }
	[[nodiscard]] bool contains(std::string_view name) const noexcept {
		return _table.find(name) != nullptr;
	}

	template <typename... Args>
	std::pair<T*, bool> try_emplace(std::string_view name, Args&&... args) {
		const auto placed = _table.try_emplace(name, std::forward<Args>(args)...);
		if (placed.second)
			tl::insert_at(_order, lower_bound(name), placed.first);
		return placed;
	}

	T& operator[](std::string_view name) { return *try_emplace(name).first; }

	template <typename U>
	T& insert_or_assign(std::string_view name, U&& value) {
		if (T* const found = _table.find(name)) {
			*found = std::forward<U>(value);
			return *found;
		}
		return *try_emplace(name, std::forward<U>(value)).first;
	}

	bool erase(std::string_view name) noexcept {
		T* const found = _table.find(name);
		if (found == nullptr)
			return false;
		tl::erase_at(_order, lower_bound(name));
		_table.erase(found);
		return true;
	}

	// The name the entry at `value` is filed under.
	[[nodiscard]] static std::string_view name_of(const T* value) noexcept {
		return name_table<T>::name_of(value);
	}

	// The `index`th entry in name order; `index` must be below `size()`.
	[[nodiscard]] entry_ref<T> at(std::size_t index) noexcept {
		return {name_of(_order[index]), *_order[index]};
	}
	[[nodiscard]] entry_ref<const T> at(std::size_t index) const noexcept {
		return {name_of(_order[index]), *_order[index]};
	}

	[[nodiscard]] iterator begin() noexcept { return iterator{_order.begin()}; }
	[[nodiscard]] iterator end() noexcept { return iterator{_order.end()}; }
	[[nodiscard]] const_iterator begin() const noexcept { return const_iterator{_order.begin()}; }
	[[nodiscard]] const_iterator end() const noexcept { return const_iterator{_order.end()}; }

	void clear() noexcept {
		_order.clear();
		_table.clear();
	}

private:
	[[nodiscard]] std::size_t lower_bound(std::string_view name) const noexcept {
		const auto at = std::lower_bound(_order.begin(), _order.end(), name,
		                                 [](const T* one, std::string_view want) {
			                                 return name_of(one) < want;
		                                 });
		return static_cast<std::size_t>(at - _order.begin());
	}

	name_table<T> _table;
	vector<T*> _order;
};

} // namespace lesh::tl
