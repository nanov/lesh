#include "lua/reload.h"
#include "leshtl/decimal.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"

#include "leshper/abi.h"
#include "runtime/abi.h"

#include <utility>

// See reload.h.

namespace lesh::lua {

void journal::commit() {
	_undo.clear();
	tl::vector<tl::function<void()>> steps = std::move(_done);
	_done.clear();
	for (tl::function<void()>& step : steps)
		step();
}

void journal::rollback() {
	_done.clear();
	tl::vector<tl::function<void()>> steps = std::move(_undo);
	_undo.clear();
	for (std::size_t at = steps.size(); at-- != 0;)
		steps[at]();
}

namespace {

// A copy-out read through a verb of `lesh_keymap_lookup`'s convention.
template <typename Read>
bool read_name(Read read, tl::small_string& out) {
	char buffer[128];
	size_t length = 0;
	const int32_t rc = read(buffer, sizeof buffer, &length);
	if (rc == LESH_OK) {
		out.assign(buffer, length);
		return true;
	}
	if (rc != LESH_ERR_TOOSMALL)
		return false;
	out.resize(length);
	return read(out.data(), out.size(), &length) == LESH_OK;
}

} // namespace

void remember_key(journal& j, lesh_registry* registry, std::uint32_t map,
                  const std::uint32_t* codes, std::size_t n) {
	if (registry == nullptr || n == 0)
		return;
	tl::vector<std::uint32_t> keys;
	keys.append(codes, n);
	tl::small_string action;
	std::uint64_t origin = 0;
	const bool had = read_name(
		[&](char* out, size_t capacity, size_t* length) {
			return lesh_keymap_lookup_from(registry, map, keys.data(), keys.size(), out, capacity,
			                               length, &origin);
		},
		action);
	j.undo([registry, map, keys = std::move(keys), had, action = std::move(action), origin] {
		const size_t count = keys.size();
		int32_t status = LESH_OK;
		std::uint32_t none = 0;
		(void)lesh_keymap_bind_from(registry, &map, keys.data(), &count, &none, 1, 0, &status);
		std::uint32_t id = 0;
		if (had && lesh_action_id(registry, action.data(), action.size(), &id) == LESH_OK)
			(void)lesh_keymap_bind_from(registry, &map, keys.data(), &count, &id, 1, origin, &status);
	});
}

void remember_action(journal& j, lesh_registry* registry, std::string_view name) {
	if (registry == nullptr)
		return;
	tl::small_string key{name};
	lesh_action_fn fn = nullptr;
	void* userdata = nullptr;
	const bool had = lesh_action_lookup(registry, key.c_str(), &fn, &userdata) == LESH_OK;
	j.undo([registry, key = std::move(key), had, fn, userdata] {
		if (had)
			(void)lesh_action_register(registry, key.c_str(), fn, userdata);
		else
			(void)lesh_action_unregister(registry, key.c_str());
	});
}

void remember_keymap(journal& j, lesh_registry* registry, std::string_view name) {
	if (registry == nullptr)
		return;
	std::uint32_t id = 0;
	if (lesh_keymap_id(registry, name.data(), name.size(), &id) != LESH_OK) {
		// A new keymap: the undo deletes it.
		tl::small_string key{name};
		j.undo([registry, key = std::move(key)] {
			std::uint32_t made = 0;
			if (lesh_keymap_id(registry, key.data(), key.size(), &made) == LESH_OK)
				(void)lesh_keymap_delete(registry, made);
		});
		return;
	}
	// An existing one is about to be emptied or replaced: a copy goes aside,
	// under a name no binder can spell (a dot, as the action originals).
	static std::uint64_t serial = 0;
	tl::small_string aside{".reload."};
	aside += tl::decimal{++serial};
	std::uint32_t saved = 0;
	if (lesh_keymap_create(registry, aside.data(), aside.size(), id, &saved) != LESH_OK)
		return;
	tl::small_string key{name};
	j.undo([registry, key, saved] {
		std::uint32_t back = 0;
		(void)lesh_keymap_create(registry, key.data(), key.size(), saved, &back);
		(void)lesh_keymap_delete(registry, saved);
	});
	j.done([registry, saved] { (void)lesh_keymap_delete(registry, saved); });
}

void remember_builtin(journal& j, lesh_shell* shell, std::string_view name) {
	tl::small_string key{name};
	lesh_builtin_fn fn = nullptr;
	void* userdata = nullptr;
	const bool had = lesh_builtin_lookup(shell, key.data(), key.size(), &fn, &userdata) == LESH_OK;
	j.undo([shell, key = std::move(key), had, fn, userdata] {
		if (had)
			(void)lesh_builtin_register(shell, key.data(), key.size(), fn, userdata);
		else
			(void)lesh_builtin_unregister(shell, key.data(), key.size());
	});
}

void remember_reactor(journal& j, lesh_registry* registry, std::string_view name) {
	if (registry == nullptr)
		return;
	tl::small_string key{name};
	lesh_reactor_fn fn = nullptr;
	void* userdata = nullptr;
	std::uint32_t mask = 0;
	std::uint64_t priority = 0;
	std::int32_t paint_priority = 0;
	const bool had = lesh_reactor_lookup(registry, key.c_str(), &fn, &userdata, &mask) == LESH_OK
	                 && lesh_reactor_priority(registry, key.c_str(), &priority) == LESH_OK
	                 && lesh_reactor_paint_priority(registry, key.c_str(), &paint_priority) == LESH_OK;
	// Put back at its old priority (#312), not as the newest registration, and
	// at its old paint priority (#424).
	j.undo([registry, key = std::move(key), had, fn, userdata, mask, priority, paint_priority] {
		if (had) {
			(void)lesh_reactor_restore(registry, key.c_str(), mask, fn, userdata, priority);
			(void)lesh_reactor_set_paint_priority(registry, key.c_str(), paint_priority);
		} else
			(void)lesh_reactor_unregister(registry, key.c_str());
	});
}

} // namespace lesh::lua
