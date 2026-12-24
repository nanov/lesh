// The parameters zsh computes from the shell's own tables: `$argv`, `$dirstack`
// (#347). Nothing here is stored. A read answers from the table itself; a write
// goes through an ordinary Array entry that lives for that one write.

#include "runtime/shell_state.h"

#include <cstdint>
#include <span>
#include <string_view>

namespace lesh::runtime {

namespace {

using zsh_array = shell_state::zsh_array;

constexpr struct { std::string_view name; zsh_array what; } kArrays[] = {
	{"argv", zsh_array::argv},
	{"dirstack", zsh_array::dirstack},
};

} // namespace

shell_state::zsh_array shell_state::find_zsh_array(std::string_view name) const {
	for (const auto& row : kArrays)
		if (row.name == name)
			return like_zsh() ? row.what : zsh_array::none;
	return zsh_array::none;
}

array_view shell_state::zsh_array_view(zsh_array which) const {
	array_listing& l = _zsh_array_listings[static_cast<size_t>(which)];
	l.bytes.clear();
	l.ends.clear();
	const auto add = [&](std::string_view text) {
		l.bytes.append(text.data(), text.size());
		l.ends.push_back(static_cast<uint32_t>(l.bytes.size()));
	};
	switch (which) {
		case zsh_array::argv:
			l.ends.reserve(_positional.size());
			for (size_t i = 0; i < _positional.size(); ++i)
				add(_positional[i]);
			break;
		case zsh_array::dirstack:
			for (const tl::string& dir : _dir_stack)
				add(dir);
			break;
		case zsh_array::none: break;
	}
	return {l.bytes.data(), l.ends.data(), static_cast<uint32_t>(l.ends.size())};
}

// The write's entry: made from the table now, moved back into it by
// take_zsh_array once the writer is done with it.
shell_state::variable* shell_state::seed_zsh_array(std::string_view name) {
	const zsh_array which = zsh_array_named(name);
	if (which == zsh_array::none)
		return nullptr;
	variable* const v = _vars.try_emplace(name, std::string_view{}, false).first;
	array_storage& a = make_array(*v);
	const array_view now = zsh_array_view(which);
	if (now.count != 0) {
		a.bytes.append(now.bytes, now.ends[now.count - 1]);
		a.ends.append(now.ends, now.count);
	}
	v->assigned = true;
	_seeded_array = which;
	return v;
}

void shell_state::take_zsh_array(std::string_view name) {
	const zsh_array which = std::exchange(_seeded_array, zsh_array::none);
	variable* const v = _vars.find(name);
	if (v == nullptr || v->array_slot == 0)
		return;
	const array_view now = view_of(*v);
	if (which == zsh_array::argv) {
		note_positional_write();
		_positional.replace(now.count, [&](size_t i) { return now[static_cast<uint32_t>(i)]; });
	} else if (which == zsh_array::dirstack) {
		auto& stack = directory_stack();
		stack.clear();
		for (uint32_t i = 0; i < now.count; ++i)
			stack.emplace_back(now[i]);
	}
	release_array(*v);
	erase_variable(v);
}

} // namespace lesh::runtime
