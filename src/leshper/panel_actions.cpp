// The panel actions (ADR-0023 section 2, #381): what a key in a panel's keymap
// layer does to the focused panel.
//
// AGAINST abi.h AND NOTHING ELSE, pager_actions.cpp's rule: a binding could
// write every one of these, so the built-in panels have no capability a Lua
// panel will not have (#93, ADR-0008). Each answers LESH_OK when no panel is
// open - a key bound in a layer that outlived its panel does nothing, which is
// not an error.

#include "leshper/abi.h"
#include "leshper/default_actions.h"

#include <cstddef>
#include <cstdint>

namespace {

int32_t quiet(int32_t status) { return status == LESH_ERR_NOTFOUND ? LESH_OK : status; }

int32_t step(lesh_editor* editor, const lesh_invocation* how, int64_t by, uint32_t axis) {
	// A count multiplies the step, as it does for every motion.
	if (how != nullptr && how->has_numeric_argument != 0)
		by *= how->numeric_argument;
	return quiet(lesh_panel_move(editor, by, axis));
}

int32_t panel_next(lesh_editor* e, const lesh_invocation* how, void*) {
	return step(e, how, 1, LESH_PANEL_BY_ROW);
}
int32_t panel_previous(lesh_editor* e, const lesh_invocation* how, void*) {
	return step(e, how, -1, LESH_PANEL_BY_ROW);
}
int32_t panel_next_page(lesh_editor* e, const lesh_invocation* how, void*) {
	return step(e, how, 1, LESH_PANEL_BY_PAGE);
}
int32_t panel_previous_page(lesh_editor* e, const lesh_invocation* how, void*) {
	return step(e, how, -1, LESH_PANEL_BY_PAGE);
}

// The selection onto the line, to be edited (hint `edit`).
int32_t panel_accept(lesh_editor* e, const lesh_invocation*, void*) {
	return quiet(lesh_panel_accept(e, LESH_PANEL_ACCEPT_EDIT));
}

// The selection onto the line, and run (hint `run`): `accept_line` by name, so
// a user who rebound it gets theirs - `picker_accept_line`'s reasoning.
int32_t panel_accept_line(lesh_editor* e, const lesh_invocation*, void*) {
	return quiet(lesh_panel_accept(e, LESH_PANEL_ACCEPT_RUN));
}

// Quick pick (B12): row N from the input, N the digit of Alt-N, or the count.
int32_t panel_pick(lesh_editor* e, const lesh_invocation* how, void*) {
	int64_t n = 0;
	if (how != nullptr && how->has_numeric_argument != 0) {
		n = how->numeric_argument;
	} else if (how != nullptr) {
		const uint32_t key = how->key & LESH_KEY_VALUE_MASK;
		if (key >= '1' && key <= '9')
			n = static_cast<int64_t>(key - '0');
	}
	if (n < 1 || n > 9)
		return LESH_OK;
	return quiet(lesh_panel_pick(e, static_cast<uint32_t>(n)));
}

int32_t panel_close(lesh_editor* e, const lesh_invocation*, void*) { return lesh_panel_close(e); }

int32_t panel_view_next(lesh_editor* e, const lesh_invocation*, void*) {
	return quiet(lesh_panel_view(e, LESH_PANEL_VIEW_NEXT));
}

int32_t panel_cycle_filter(lesh_editor* e, const lesh_invocation*, void*) {
	return quiet(lesh_panel_cycle_filter(e));
}

int32_t panel_edit(lesh_editor* e, uint32_t op) { return quiet(lesh_panel_edit(e, op, nullptr, 0)); }

// A modal panel's default: a printable types into the panel's QUERY. A lone
// control byte is swallowed, `picker_self_insert`'s rule.
int32_t panel_self_insert(lesh_editor* e, const lesh_invocation* how, void*) {
	if (how == nullptr || how->keys == nullptr || how->keys_length == 0)
		return LESH_OK;
	const unsigned char first = static_cast<unsigned char>(how->keys[0]);
	if (how->keys_length == 1 && (first < 0x20 || first == 0x7F))
		return LESH_OK;
	return quiet(lesh_panel_edit(e, LESH_PICKER_INSERT, how->keys, how->keys_length));
}
int32_t panel_backward_delete_char(lesh_editor* e, const lesh_invocation*, void*) {
	return panel_edit(e, LESH_PICKER_DELETE_BACKWARD);
}
int32_t panel_backward_char(lesh_editor* e, const lesh_invocation*, void*) {
	return panel_edit(e, LESH_PICKER_CURSOR_LEFT);
}
int32_t panel_forward_char(lesh_editor* e, const lesh_invocation*, void*) {
	return panel_edit(e, LESH_PICKER_CURSOR_RIGHT);
}

// Unbound outside a panel's own layer: a built-in panel's keymap binds them
// (from step 4 on, ADR-0023 section 7); nothing in a mode's keymap does.
constexpr lesh::leshper::default_action builtins[] = {
	{".panel_next", panel_next},
	{".panel_previous", panel_previous},
	{".panel_next_page", panel_next_page},
	{".panel_previous_page", panel_previous_page},
	{".panel_accept", panel_accept},
	{".panel_accept_line", panel_accept_line},
	{".panel_pick", panel_pick},
	{".panel_close", panel_close},
	{".panel_view_next", panel_view_next},
	{".panel_cycle_filter", panel_cycle_filter},
	{".panel_self_insert", panel_self_insert},
	{".panel_backward_delete_char", panel_backward_delete_char},
	{".panel_backward_char", panel_backward_char},
	{".panel_forward_char", panel_forward_char},
};
constexpr auto builtins_index = lesh::leshper::index_default_actions(builtins);
constexpr lesh::leshper::default_action_set builtins_set =
	lesh::leshper::default_actions_of(builtins, builtins_index);

} // namespace

namespace lesh::leshper {

std::size_t register_panel_actions(lesh_registry& reg) {
	return add_default_actions(reg, builtins_set);
}

} // namespace lesh::leshper
