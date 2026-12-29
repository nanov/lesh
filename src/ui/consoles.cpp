#include "ui/consoles.h"
#include "ui/shell_side.h"
#include "runtime/shell_state.h"
#include "runtime/url_quote.h"
#include "runtime/zle.h"

#include "leshper/abi.h"
#include "leshper/decode.h"
#include "leshper/event.h"
#include "leshper/keymap.h"
#include "leshper/registry.h"
#include "leshper/state.h"
#include "substrate/grapheme.h"
#include "leshtl/decimal.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <limits>
#include <system_error>

namespace lesh::ui {

// ---------------------------------------------------------------------------
// `bind`
// ---------------------------------------------------------------------------

// The runtime declares `binding_console` because `lesh_runtime` cannot call a
// keymap function - `lesh_runtime` links `lesh_syntax` and nothing above it,
// and the editor must not be reachable from a builtin or every `lesh -c` would
// link it. `lesh_ui` links both halves; this is the implementation.

namespace {

[[nodiscard]] leshper::keymap* keymap_named(leshper::editing_context& context,
                                            std::string_view name) {
	return context.keymaps().find(name.empty() ? leshper::keymap_registry::emacs : name);
}

[[nodiscard]] bool action_exists(leshper::editing_context& context, std::string_view action) {
	std::int32_t exists = 0;
	const tl::small_string name{action};
	return lesh_action_exists(&context.actions(), name.c_str(), &exists) == LESH_OK
	       && exists != 0;
}

// An action name for a function: `function_` and the function's name folded
// into snake_case, the only spelling `lesh_action_register` takes. Folding is
// lossy (`a-b` and `a_b` meet), which is why the caller checks for a collision
// and why `function_of` answers from a table rather than by unfolding.
void action_name_for(std::string_view function, tl::small_string& into,
                     std::string_view prefix = "function_") {
	into.assign(prefix);
	for (const char c : function) {
		if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_')
			into.push_back(c);
		else if (c >= 'A' && c <= 'Z')
			into.push_back(static_cast<char>(c - 'A' + 'a'));
		else
			into.push_back('_');
	}
}

std::int32_t nothing(lesh_editor*, const lesh_invocation*, void*) { return LESH_OK; }

// A zsh key sequence's bytes, made ready for the decoder (#369). zsh's `\M-x`
// sets a byte's high bit, which no terminal lesh reads sends: lesh reads
// UTF-8, and a high byte that starts no valid UTF-8 sequence would decode to
// nothing. Such a byte is read as the META it was written as - ESC and the
// byte without its high bit, which is Alt, the way every terminal sends Meta
// today. Valid UTF-8 (`\M-C\M-)` is `é`, the way zsh's listing writes it) is
// left alone.
void meta_as_escape(std::string_view bytes, tl::small_string& out) {
	for (std::size_t i = 0; i < bytes.size();) {
		const auto b = static_cast<unsigned char>(bytes[i]);
		std::size_t length = 0;
		if (b < 0x80)
			length = 1;
		else if (b >= 0xC2 && b <= 0xDF)
			length = 2;
		else if (b >= 0xE0 && b <= 0xEF)
			length = 3;
		else if (b >= 0xF0 && b <= 0xF4)
			length = 4;
		bool valid = length != 0 && i + length <= bytes.size();
		for (std::size_t k = 1; valid && k < length; ++k)
			valid = (static_cast<unsigned char>(bytes[i + k]) & 0xC0) == 0x80;
		if (valid) {
			out.append(bytes.substr(i, length));
			i += length;
		} else {
			out.push_back('\x1b');
			out.push_back(static_cast<char>(b & 0x7F));
			++i;
		}
	}
}

// Bytes a terminal sends, as the editor's decoder reads them, into the keymap's
// encoding. False when they are not keys: nothing, or a paste.
[[nodiscard]] bool decode_bytes(std::string_view bytes, tl::small_string& encoded) {
	tl::small_string ready;
	meta_as_escape(bytes, ready);
	leshper::input_decoder decoder;
	const leshper::input_instant now{};
	bool keys_only = true;
	std::size_t keys = 0;
	const auto sink = [&](leshper::event&& one) {
		if (const auto* key = std::get_if<leshper::key_event>(&one)) {
			leshper::encode_key(*key, encoded);
			++keys;
		} else {
			keys_only = false;
		}
	};
	decoder.feed_to(ready, now, sink);
	// Nothing more is coming: a held ESC is the Escape key.
	decoder.expire_to(now + std::chrono::hours{1}, sink);
	return keys_only && keys != 0;
}

} // namespace

bool encode_key_bytes(std::string_view bytes, tl::small_string& encoded) {
	return decode_bytes(bytes, encoded);
}

leshper_binding_console::leshper_binding_console(leshper::editing_context& context) noexcept
	: _context(&context) {}

leshper_binding_console::leshper_binding_console() noexcept : _context(nullptr) {}

leshper_binding_console::~leshper_binding_console() = default;

leshper::editing_context& leshper_binding_console::context() const {
	if (_context == nullptr) {
		_own = tl::make_unique<leshper::state>();
		_context = &leshper::context_of(*_own);
		for (const char* const action : session_action_names)
			(void)lesh_action_register(&_context->actions(), action, &nothing, nullptr);
	}
	return *_context;
}

void leshper_binding_console::keymap_names(tl::vector<tl::small_string>& into) const {
	context().keymaps().names(into);
}

void leshper_binding_console::action_names(tl::vector<tl::small_string>& into) const {
	const tl::vector<std::string_view>& names = context().actions().actions.names();
	into.clear();
	into.reserve(names.size());
	for (const std::string_view one : names)
		into.emplace_back(one);
}

runtime::binding_console::outcome
leshper_binding_console::create_keymap(std::string_view name, std::string_view from) {
	return context().keymaps().create(name, from) != nullptr ? outcome::ok
	                                                         : outcome::no_such_keymap;
}

runtime::binding_console::outcome leshper_binding_console::bind_key(
	std::string_view name, std::string_view notation, std::string_view action) {
	leshper::keymap* map = keymap_named(context(), name);
	if (map == nullptr)
		return outcome::no_such_keymap;
	tl::small_string encoded;
	if (!leshper::parse_key_notation(notation, encoded))
		return outcome::bad_notation;
	// Bound to something that exists, or the binding is a typo that only shows
	// up as a dead key months later.
	if (!action.empty() && !action_exists(context(), action))
		return outcome::no_such_action;
	map->bind(encoded, action, leshper::keymap::by_hand);
	return outcome::ok;
}

runtime::binding_console::outcome leshper_binding_console::lookup_key(
	std::string_view name, std::string_view notation, tl::small_string& action_out) const {
	const leshper::keymap* map = keymap_named(context(), name);
	if (map == nullptr)
		return outcome::no_such_keymap;
	tl::small_string encoded;
	if (!leshper::parse_key_notation(notation, encoded))
		return outcome::bad_notation;
	const auto* bound = map->action_for(encoded);
	action_out.assign(bound != nullptr ? bound->view() : std::string_view{});
	return outcome::ok;
}

runtime::binding_console::outcome leshper_binding_console::list_bindings(
	std::string_view name, tl::vector<std::pair<tl::small_string, tl::small_string>>& into) const {
	const leshper::keymap* map = keymap_named(context(), name);
	if (map == nullptr)
		return outcome::no_such_keymap;
	into.clear();
	for (const leshper::keymap::entry& one : map->entries())
		into.emplace_back(leshper::render_key_notation(one.keys), one.action);
	return outcome::ok;
}

runtime::binding_console::outcome leshper_binding_console::bind_function(
	std::string_view name, std::string_view notation, std::string_view function) {
	// The keymap and the notation are checked BEFORE anything is registered, so
	// a refused `bind -x` leaves no action behind.
	leshper::keymap* map = keymap_named(context(), name);
	if (map == nullptr)
		return outcome::no_such_keymap;
	tl::small_string encoded;
	if (!leshper::parse_key_notation(notation, encoded))
		return outcome::bad_notation;
	const bound_function* record = record_for_function(function);
	if (record == nullptr)
		return outcome::no_such_action;
	map->bind(encoded, record->action, leshper::keymap::by_hand);
	return outcome::ok;
}

bool leshper_binding_console::function_of(std::string_view action,
                                          tl::small_string& function_out) const {
	const bound_function* record = record_for_action(action);
	if (record == nullptr)
		return false;
	function_out = record->function;
	return true;
}

const leshper_binding_console::bound_function*
leshper_binding_console::record_for_action(std::string_view action) const {
	for (const auto& one : _functions)
		if (one->action == action)
			return one.get();
	return nullptr;
}

const leshper_binding_console::bound_function*
leshper_binding_console::record_for_function(std::string_view function) {
	// One action per function for the life of the session: binding the same
	// function to a second key reuses it, and so does re-sourcing an rc file.
	for (const auto& one : _functions)
		if (one->function == function)
			return one.get();

	// A fresh name, then - suffixed past anything already registered, whether
	// that is another function whose name folded the same way or an action a
	// binding happened to call `function_something`.
	tl::small_string action;
	action_name_for(function, action);
	const std::size_t stem = action.size();
	for (unsigned suffix = 2; action_exists(context(), action); ++suffix) {
		action.resize(stem);
		action += '_';
		action.append(tl::decimal{suffix});
	}

	bound_function& added =
		*_functions.emplace_back(tl::make_unique<bound_function>(bound_function{function, action}));
	if (lesh_action_register(&context().actions(), added.action.c_str(),
	                         &leshper_binding_console::run_bound, &added)
	    != LESH_OK) {
		_functions.pop_back();
		return nullptr;
	}
	return &added;
}

std::int32_t leshper_binding_console::run_bound(lesh_editor* editor, const lesh_invocation*,
                                                void* record) {
	// THE WHOLE BODY: ask the host. Running a shell function is not something an
	// action can do - it is inside a keystroke's dispatch, with the editor's
	// writes still staged and the terminal in raw mode - so it leaves as an
	// effect, after the commit, and the loop performs it (#186).
	return lesh_run_shell_function(editor,
	                               static_cast<const bound_function*>(record)->function.c_str());
}

// ---------------------------------------------------------------------------
// `bindkey` and `zle` (#369)
// ---------------------------------------------------------------------------

bool leshper_binding_console::has_keymap(std::string_view keymap) const {
	return context().keymaps().find(keymap) != nullptr;
}

runtime::binding_console::outcome leshper_binding_console::bind_bytes(
	std::string_view name, std::string_view bytes, std::string_view action) {
	leshper::keymap* map = keymap_named(context(), name);
	if (map == nullptr)
		return outcome::no_such_keymap;
	tl::small_string encoded;
	if (!decode_bytes(bytes, encoded))
		return outcome::bad_notation;
	if (!action.empty() && !action_exists(context(), action))
		return outcome::no_such_action;
	map->bind(encoded, action, leshper::keymap::by_hand);
	return outcome::ok;
}

runtime::binding_console::outcome leshper_binding_console::lookup_bytes(
	std::string_view name, std::string_view bytes, tl::small_string& action_out) const {
	const leshper::keymap* map = keymap_named(context(), name);
	if (map == nullptr)
		return outcome::no_such_keymap;
	tl::small_string encoded;
	if (!decode_bytes(bytes, encoded))
		return outcome::bad_notation;
	action_out.clear();
	if (const auto* bound = map->action_for(encoded)) {
		action_out.assign(bound->view());
		return outcome::ok;
	}
	// One key nothing binds: what this keymap alone does with it.
	std::size_t at = 0;
	leshper::key_event key;
	if (encoded.size() != leshper::encoded_key_size || !leshper::decode_key(encoded, at, key))
		return outcome::ok;
	if (!map->default_action.empty())
		action_out.assign(map->default_action.view());
	else if (!map->opaque && leshper::is_self_inserting(key))
		action_out.assign("self_insert");
	return outcome::ok;
}

runtime::binding_console::outcome leshper_binding_console::list_bytes(
	std::string_view name,
	tl::vector<std::pair<tl::small_string, tl::small_string>>& into) const {
	const leshper::keymap* map = keymap_named(context(), name);
	if (map == nullptr)
		return outcome::no_such_keymap;
	into.clear();
	// Two passes, so a sequence two keys share is listed as the key made of
	// codepoints (`<C-h>`), the one a zsh key string binds, and not as the
	// named key (the Backspace key) that sends the same bytes.
	for (const bool named_pass : {false, true})
		for (const leshper::keymap::entry& one : map->entries()) {
			tl::small_string bytes;
			bool spelled = true;
			bool named = false;
			std::size_t at = 0;
			while (spelled && at < one.keys.size()) {
				leshper::key_event key;
				// A key class, or a chord only the kitty protocol reports, has
				// no bytes of its own; zsh could not have bound it.
				spelled = leshper::decode_key(one.keys, at, key)
				          && (leshper::legacy_spelling(key) == key
				              || (!key.named && key.codepoint == U'\t' && !key.modifiers.ctrl))
				          && leshper::append_legacy_bytes(key, bytes);
				named = named || key.named;
			}
			if (!spelled || bytes.empty() || named != named_pass)
				continue;
			const bool listed = std::any_of(into.begin(), into.end(),
			                                [&](const auto& row) { return row.first == bytes; });
			if (!listed)
				into.emplace_back(std::move(bytes), one.action);
		}
	// Not `stable_sort`: no two rows share bytes now, and its scratch buffer
	// would reach for a `std::nothrow` the release link does not have.
	std::sort(into.begin(), into.end(),
	          [](const auto& a, const auto& b) { return a.first.view() < b.first.view(); });
	return outcome::ok;
}

void leshper_binding_console::fresh_action(std::string_view prefix, std::string_view stem,
                                           tl::small_string& into) {
	action_name_for(stem, into, prefix);
	const std::size_t base = into.size();
	for (unsigned suffix = 2; action_exists(context(), into); ++suffix) {
		into.resize(base);
		into += '_';
		into.append(tl::decimal{suffix});
	}
}

bool leshper_binding_console::widget_action(std::string_view name,
                                            tl::small_string& action_out) {
	for (const auto& one : _widgets)
		if (one->name == name) {
			action_out = one->action;
			return true;
		}
	tl::small_string action;
	fresh_action("widget_", name, action);
	user_widget& added = *_widgets.emplace_back(
		tl::make_unique<user_widget>(user_widget{tl::small_string{name}, {}, action, {}, {}, this}));
	added.native = runtime::zle::widget(name, runtime::zle::family::line).action;
	if (lesh_action_register(&context().actions(), added.action.c_str(),
	                         &leshper_binding_console::run_widget, &added)
	    != LESH_OK) {
		_widgets.pop_back();
		return false;
	}
	action_out = added.action;
	return true;
}

void leshper_binding_console::take_magic(std::string_view widget, std::string_view function) {
	lesh_registry* const registry = &context().actions();
	if (widget == "self-insert") {
		const bool on = function == "url-quote-magic";
		// A function of the user's wraps it: `zle -A`'s name for it is still magic.
		if (on == _typed_magic || (!on && !function.empty()))
			return;
		_typed_magic = on;
		// `self_insert` is what a printable key runs, by name. `.self_insert`
		// is the editor's own, which nothing can take away.
		lesh_action_fn plain = nullptr;
		void* plain_data = nullptr;
		if (lesh_action_lookup(registry, ".self_insert", &plain, &plain_data) != LESH_OK)
			return;
		(void)lesh_action_register(registry, "self_insert", on ? &run_url_insert : plain,
		                           on ? this : plain_data);
	} else {
		if (!function.empty() && !function.starts_with("bracketed-paste-"))
			return;
		_paste_magic = function == "bracketed-paste-magic";
		_paste_url_magic = function == "bracketed-paste-url-magic";
	}
	// bracketed-paste-magic puts a paste through what `self-insert` is.
	const bool rewrites = _paste_url_magic || (_paste_magic && _typed_magic);
	registry->rewrite_paste = nullptr;
	registry->rewrite_paste_data = this;
	if (rewrites)
		registry->rewrite_paste = [](void* self, std::string_view pasted, tl::small_string& into) {
			const auto& console = *static_cast<const leshper_binding_console*>(self);
			return runtime::rewrite_paste(*console._shell,
			                              console._paste_url_magic ? runtime::paste_magic::whole_url
			                                                       : runtime::paste_magic::as_typed,
			                              pasted, into);
		};
}

std::int32_t leshper_binding_console::run_url_insert(lesh_editor* editor,
                                                     const lesh_invocation* how, void* record) {
	const auto& console = *static_cast<const leshper_binding_console*>(record);
	std::size_t cursor = 0;
	if (how == nullptr || how->keys_length != 1 || lesh_cursor_get(editor, &cursor) != LESH_OK)
		return lesh_action_invoke(editor, ".self_insert", how);
	tl::small_string left;
	left.resize(cursor);
	std::size_t length = 0;
	if (lesh_buffer_read(editor, 0, cursor, left.data(), left.size(), &length) != LESH_OK ||
	    !runtime::url_quote_wants(*console._shell, left.view(), how->keys[0]))
		return lesh_action_invoke(editor, ".self_insert", how);
	const char escaped[2] = {'\\', how->keys[0]};
	return lesh_buffer_replace(editor, cursor, cursor, escaped, sizeof escaped);
}

bool leshper_binding_console::define_widget(std::string_view name, std::string_view function) {
	tl::small_string action;
	if (!widget_action(name, action))
		return false;
	if (_shell != nullptr && (name == "self-insert" || name == "bracketed-paste"))
		take_magic(name, function);
	for (const auto& one : _widgets)
		if (one->name == name) {
			one->function.assign(function);
			one->alias.clear();
		}
	for (const auto& one : _widgets)
		if (one->name == name)
			take_keys(*one);
	for (std::size_t i = 0; i < std::size(kLineHooks); ++i)
		if (name == kLineHooks[i])
			_hooks = static_cast<std::uint8_t>(function.empty() ? _hooks & ~(1u << i)
			                                                    : _hooks | 1u << i);
	return true;
}

bool leshper_binding_console::widget_defined(std::string_view name) const {
	for (const auto& one : _widgets)
		if (one->name == name)
			return !one->function.empty() || !one->alias.empty();
	return false;
}

bool leshper_binding_console::widget_function(std::string_view name,
                                              tl::small_string& function_out) const {
	for (const auto& one : _widgets)
		if (one->name == name && (!one->function.empty() || !one->alias.empty())) {
			function_out = one->function;
			return true;
		}
	return false;
}

bool leshper_binding_console::alias_widget(std::string_view name, std::string_view action) {
	tl::small_string own;
	if (!define_widget(name, {}) || !widget_action(name, own))
		return false;
	for (const auto& one : _widgets)
		if (one->name == name) {
			one->alias.assign(action);
			take_keys(*one);
		}
	return true;
}

// ---------------------------------------------------------------------------
// Whose key it is (#488)
// ---------------------------------------------------------------------------

namespace {

// zsh's three url functions and the functions zsh ships for widgets lesh has
// in its own code: an autoloaded one of these takes no key away.
[[nodiscard]] bool is_magic_function(std::string_view function) noexcept {
	return function == "url-quote-magic" || function == "bracketed-paste-magic"
	       || function == "bracketed-paste-url-magic";
}

[[nodiscard]] bool shipped_with_zsh(std::string_view function) noexcept {
	return function == "up-line-or-beginning-search" || function == "down-line-or-beginning-search"
	       || function == "edit-command-line";
}

// What reads the rest of its command: a motion, or a character.
constexpr std::string_view kReadsMore[] = {
	"vi_change_operator", "vi_delete_operator", "vi_find_backward", "vi_find_forward",
	"vi_replace_char", "vi_till_backward", "vi_till_forward", "vi_yank_operator",
};

constexpr std::string_view kPaste{"bracketed_paste"};

} // namespace

// The keys whose default in lesh is another widget than in zsh: the action they
// run, and zsh's widget.
constexpr struct {
	std::string_view action;
	std::string_view widget;
} kStanding[] = {
	{"up_line_or_search", "up-line-or-history"},
	{"down_line_or_search", "down-line-or-history"},
	{"vi_up_line_or_history", "up-line-or-history"},
	{"vi_down_line_or_history", "down-line-or-history"},
};

[[nodiscard]] bool stands_elsewhere(std::string_view action) noexcept {
	return std::any_of(std::begin(kStanding), std::end(kStanding),
	                   [&](const auto& one) { return one.action == action; });
}

bool reads_more(std::string_view action) noexcept {
	return std::binary_search(std::begin(kReadsMore), std::end(kReadsMore), action);
}

bool leshper_binding_console::is_own_code(const user_widget& widget) const {
	const std::string_view function = widget.function;
	if (is_magic_function(function))
		return true;
	if (!shipped_with_zsh(function) || function != widget.name.view() || _shell == nullptr)
		return false;
	const runtime::shell_state::function_definition* const body = _shell->lookup_function(function);
	return body == nullptr
	       || (body->flags & runtime::shell_state::function_undefined) != 0;
}

void leshper_binding_console::take_keys(const user_widget& widget) {
	if (_line == nullptr)
		return;
	lesh_registry& registry = context().actions();
	registry.on_binding = &on_binding;
	registry.on_binding_data = this;

	const bool gives = (!widget.function.empty() && !is_magic_function(widget.function))
	                   || !widget.alias.empty();
	std::string_view actions[8];
	std::size_t count = runtime::zle::actions_of(widget.name, actions);
	if (widget.name == "bracketed-paste")
		actions[count++] = kPaste;
	for (const auto& one : kStanding)
		if (one.widget == widget.name)
			actions[count++] = one.action;
	for (const std::string_view action : std::span{actions}.first(count)) {
		runtime::zle::key_widget names = runtime::zle::key_widget_of(action);
		if (action == kPaste)
			names = {widget.name, widget.name};
		auto row = std::find_if(_taken.begin(), _taken.end(),
		                        [&](const taken_action& one) { return one.action == action; });
		if (row == _taken.end()) {
			if (!gives)
				continue;
			_taken.push_back({action, nullptr, nullptr, nullptr});
			row = _taken.end() - 1;
		}
		const user_widget* const whose = gives ? &widget : nullptr;
		if (names.plain == widget.name.view())
			row->plain = whose;
		if (names.vi == widget.name.view())
			row->vi = whose;
		if (std::any_of(std::begin(kStanding), std::end(kStanding), [&](const auto& one) {
			    return one.action == action && one.widget == widget.name;
		    }))
			row->standing = whose;
		if (row->plain == nullptr && row->vi == nullptr && row->standing == nullptr)
			_taken.erase(row);
	}
	if (gives)
		for (const named_key& one : _named_keys)
			if (one.name == widget.name)
				bind_to_widget(one);
}

bool widget_is_its_action(std::string_view keymap, std::string_view widget,
                          std::string_view action) noexcept {
	const runtime::zle::key_widget names = runtime::zle::key_widget_of(action);
	return widget == (keymap.starts_with("vi_") ? names.vi : names.plain) &&
	       !stands_elsewhere(action);
}

void leshper_binding_console::bound_by_name(std::string_view keymap, std::string_view bytes,
                                            std::string_view name) {
	const auto was = std::find_if(_named_keys.begin(), _named_keys.end(), [&](const named_key& one) {
		return one.keymap == keymap && one.bytes == bytes;
	});
	if (was != _named_keys.end())
		_named_keys.erase(was);
	const std::string_view action = runtime::zle::widget(name, runtime::zle::family::line).action;
	if (action.empty() || name.starts_with('.') || widget_is_its_action(keymap, name, action))
		return;
	named_key& added = _named_keys.emplace_back(
		named_key{tl::small_string{keymap}, tl::small_string{bytes}, tl::small_string{name}});
	if (widget_defined(name))
		bind_to_widget(added);
}

bool leshper_binding_console::bound_by_user(std::string_view keymap, std::string_view keys) const {
	tl::small_string encoded;
	for (const named_key& one : _named_keys) {
		encoded.clear();
		if (one.keymap == keymap && decode_bytes(one.bytes, encoded) && encoded == keys)
			return true;
	}
	return false;
}

// The key runs the widget itself, if nobody has bound it to something else.
void leshper_binding_console::bind_to_widget(const named_key& one) {
	tl::small_string bound;
	tl::small_string action;
	if (lookup_bytes(one.keymap, one.bytes, bound) == outcome::ok
	    && bound == runtime::zle::widget(one.name, runtime::zle::family::line).action
	    && widget_action(one.name, action))
		(void)bind_bytes(one.keymap, one.bytes, action);
}

std::string_view leshper_binding_console::on_binding(void* self, const leshper::state& current,
                                                     std::string_view action) {
	auto& me = *static_cast<leshper_binding_console*>(self);
	std::string_view runs = action;
	const std::string_view mode = current.keymaps.mode();
	const bool vi = mode.starts_with("vi_");
	// What a running function reads, and what follows an operator, is lesh's own:
	// the motion has to be done before the operator is.
	const bool reading = me._line->editing();
	std::string_view stands_for;
	if (!reading && !current.picker.active && current.keymaps.pending_operator.empty())
		for (const taken_action& one : me._taken) {
			if (one.action != action)
				continue;
			const user_widget* widget = vi && one.vi != nullptr ? one.vi : one.plain;
			if (one.standing != nullptr
			    && !me.bound_by_user(mode, me.context().actions().running_keys)) {
				widget = one.standing;
				stands_for = std::find_if(std::begin(kStanding), std::end(kStanding), [&](const auto& row) {
					             return row.action == action;
				             })->action;
			}
			if (widget == nullptr || me.is_own_code(*widget)
			    || (me._line->commands_stay && reads_more(action)))
				break;
			// As in zsh, the key is what it was until there is such a function.
			if (widget->alias.empty() && me._shell != nullptr
			    && !me._shell->has_function(widget->function)) {
				tl::small_string complaint{"No such shell function `"};
				complaint.append(widget->function).push_back('\'');
				me._line->show_message(complaint);
				break;
			}
			runs = widget->action;
			break;
		}
	if (reading) {
		me._read.assign(action);
		return action;
	}
	me._stands_for = runs == action ? std::string_view{} : stands_for;
	std::swap(me._before, me._now);
	me._now.vi = vi;
	me._now.action.assign(runs);
	return runs;
}

std::string_view leshper_binding_console::name_of(const ran_action& one,
                                                  tl::small_string& scratch) const {
	if (one.action.empty() || made_by(one.action, scratch) == maker::widget)
		return scratch;
	const runtime::zle::key_widget names = runtime::zle::key_widget_of(one.action);
	if (!names.plain.empty())
		return one.vi ? names.vi : names.plain;
	scratch.clear();
	for (const char c : one.action)
		scratch.push_back(c == '_' ? '-' : c);
	return scratch;
}

std::string_view leshper_binding_console::widget_before(tl::small_string& scratch) const {
	return name_of(_before, scratch);
}

std::string_view leshper_binding_console::widget_now(tl::small_string& scratch) const {
	return name_of(_now, scratch);
}

std::string_view leshper_binding_console::widget_alias(std::string_view name) const {
	for (const auto& one : _widgets)
		if (one->name == name)
			return one->alias;
	return {};
}

void leshper_binding_console::widgets(
	tl::vector<std::pair<tl::small_string, tl::small_string>>& into) const {
	into.clear();
	for (const auto& one : _widgets)
		if (!one->function.empty())
			into.emplace_back(one->name, one->function);
	std::sort(into.begin(), into.end(),
	          [](const auto& a, const auto& b) { return a.first.view() < b.first.view(); });
}

bool leshper_binding_console::macro_action(std::string_view bytes,
                                           tl::small_string& action_out) {
	for (const auto& one : _macros)
		if (one->bytes == bytes) {
			action_out = one->action;
			return true;
		}
	tl::small_string action;
	fresh_action("string_", "macro", action);
	macro& added =
		*_macros.emplace_back(tl::make_unique<macro>(macro{tl::small_string{bytes}, action}));
	if (lesh_action_register(&context().actions(), added.action.c_str(),
	                         &leshper_binding_console::run_macro, &added)
	    != LESH_OK) {
		_macros.pop_back();
		return false;
	}
	action_out = added.action;
	return true;
}

runtime::binding_console::maker leshper_binding_console::made_by(
	std::string_view action, tl::small_string& text_out) const {
	for (const auto& one : _widgets)
		if (one->action == action) {
			text_out = one->name;
			return maker::widget;
		}
	for (const auto& one : _macros)
		if (one->action == action) {
			text_out = one->bytes;
			return maker::macro;
		}
	return maker::none;
}

std::int32_t leshper_binding_console::run_widget(lesh_editor* editor, const lesh_invocation* how,
                                                 void* record) {
	// `bind -x`'s door: the function runs after the commit, with the terminal,
	// and what it leaves in `$BUFFER` and friends lands as one edit. A widget
	// nothing defined yet is a key that does nothing - zsh's beeps.
	const auto& widget = *static_cast<const user_widget*>(record);
	if (!widget.alias.empty())
		return lesh_action_invoke(editor, widget.alias.c_str(), how);
	if (widget.function.empty())
		return widget.native.empty() ? LESH_OK : lesh_action_invoke(editor, widget.native.data(), how);
	if (buffer_console* const line = widget.console->_line; line != nullptr) {
		runtime::editor_console::widget_call& call = line->call;
		call.widget = widget.name;
		call.function = widget.function;
		call.has_argument = false;
		call.keys.clear();
		const std::string_view keys = widget.console->context().actions().running_keys;
		std::size_t at = 0;
		for (leshper::key_event key; leshper::decode_key(keys, at, key);)
			append_key(key, call.keys);
		// These two give the terminal away for a whole program.
		call.in_place = !widget.native.empty() && widget.native != "history_search"
		                && widget.native != "edit_command_line";
		call.stands_for = std::exchange(widget.console->_stands_for, {});
		call.numeric.reset();
		if (how != nullptr && how->has_numeric_argument && how->numeric_argument >= 0)
			call.numeric = static_cast<std::uint32_t>(how->numeric_argument);
		return lesh_run_shell_function(editor, kWidgetCall.data());
	}
	return lesh_run_shell_function(editor, widget.function.c_str());
}

std::int32_t leshper_binding_console::run_macro(lesh_editor* editor, const lesh_invocation*,
                                                void* record) {
	// Through the keymap, as typed: zsh's `bindkey -s`.
	const auto& text = static_cast<const macro*>(record)->bytes;
	return lesh_push_input(editor, text.data(), text.size());
}

// ---------------------------------------------------------------------------
// `$BUFFER` and friends
// ---------------------------------------------------------------------------

namespace {

// Characters - code points - before byte `end` of `text`, by
// grapheme::character_length's rule: the one `${#BUFFER}` and the pattern
// matcher count with, so `$'\x80\x80a'` is three characters to all of them, as
// it is to zsh's CURSOR and ${#BUFFER} (#238). Walked over the WHOLE text and
// stopped at `end`, rather than counted in a prefix view: the view's end would
// make two invalid bytes before the cursor an unfinished sequence, one character
// where the line has two.
//
// `end` may fall inside a character - a cursor written in bytes is snapped to a
// CLUSTER, which a run of malformed bytes need not share boundaries with - and a
// character that straddles it counts, as the one the cursor sits on.
[[nodiscard]] std::size_t characters_in(std::string_view text, std::size_t end) noexcept {
	std::size_t at = grapheme::ascii_prefix(text.substr(0, end));
	std::size_t count = at;
	for (; at < end; at += grapheme::character_length(text, at))
		++count;
	return count;
}

// The byte offset of character `n`, or the end when there are fewer.
[[nodiscard]] std::size_t byte_of_character(std::string_view text, std::size_t n) noexcept {
	std::size_t at = 0;
	for (std::size_t seen = 0; at < text.size() && seen < n; ++seen)
		at += grapheme::character_length(text, at);
	return at;
}

} // namespace

void buffer_console::begin(std::string_view text, std::size_t cursor) {
	_text.assign(text);
	_editing = true;
	_written = false;
	_actions.clear();
	set_cursor_bytes(cursor);
}

void append_key(const leshper::key_event& key, tl::small_string& keys) {
	const std::size_t from = keys.size();
	(void)leshper::append_legacy_bytes(key, keys);
	// Enter is read as a newline here and is a carriage return on the wire.
	if (key.codepoint == U'\n' && !key.named && keys.size() > from && keys.back() == '\n')
		keys.back() = '\r';
}

bool buffer_console::end(tl::small_string& text_out, std::size_t& cursor_out) {
	_editing = false;
	if (!_written)
		return false;
	_written = false;
	text_out.assign(_text);
	cursor_out = _cursor;
	return true;
}

bool buffer_console::take_writes(tl::small_string& text_out, std::size_t& cursor_out) {
	const bool wrote = end(text_out, cursor_out);
	_editing = true;
	return wrote;
}

void buffer_console::refresh(std::string_view text, std::size_t cursor) {
	_text.assign(text);
	set_cursor_bytes(cursor);
}

std::size_t buffer_console::characters(std::string_view text, std::size_t bytes) noexcept {
	return characters_in(text, std::min(bytes, text.size()));
}

std::size_t buffer_console::bytes_of(std::string_view text, std::size_t characters) noexcept {
	return byte_of_character(text, characters);
}

runtime::editor_console::outcome buffer_console::queue_action(std::string_view action) {
	if (!_editing)
		return outcome::not_editing;
	// ONCE, in the order first asked: zsh's accept-line is a flag, and a widget
	// that calls it twice runs its line once (measured, zsh 5.9).
	if (std::find(_actions.begin(), _actions.end(), action) == _actions.end())
		_actions.emplace_back(action);
	return outcome::ok;
}

void buffer_console::push_line(std::string_view text) {
	if (_stack != nullptr)
		_stack->push_back({tl::small_string{text}, text.size()});
}

bool buffer_console::pop_line(tl::string& out) {
	if (_stack == nullptr || _stack->empty())
		return false;
	out.assign(_stack->back().text.view());
	_stack->pop_back();
	return true;
}

void buffer_console::watch(descriptor_watch&& one) {
	(void)unwatch(one.fd);
	_watches.push_back(std::move(one));
}

bool buffer_console::unwatch(int fd) {
	for (auto it = _watches.begin(); it != _watches.end(); ++it)
		if (it->fd == fd) {
			_watches.erase(it);
			return true;
		}
	return false;
}

void buffer_console::take_actions(tl::vector<tl::small_string>& out) {
	out.clear();
	out.swap(_actions);
}

void buffer_console::set_cursor_bytes(std::size_t at) noexcept {
	const std::string_view text{_text};
	if (at > text.size())
		at = text.size();
	// Onto a cluster boundary, backwards - the editor's F-3, kept here too so a
	// read after a write already tells the truth about where the cursor will be.
	if (at != 0 && at < text.size()
	    && grapheme::next_boundary(text, grapheme::prev_boundary(text, at)) != at)
		at = grapheme::prev_boundary(text, at);
	_cursor = at;
}

bool buffer_console::read(variable which, std::string_view& out) {
	if (!_editing)
		return false;
	const std::string_view text{_text};
	switch (which) {
		case variable::buffer:
			out = text;
			return true;
		case variable::lbuffer:
			out = text.substr(0, _cursor);
			return true;
		case variable::rbuffer:
			out = text.substr(_cursor);
			return true;
		case variable::cursor:
			_digits.assign(tl::decimal{characters_in(text, _cursor)});
			out = _digits;
			return true;
	}
	return false;
}

runtime::editor_console::outcome buffer_console::write(variable which, std::string_view value) {
	if (!_editing)
		return outcome::not_editing;

	// Every new text is built in `_scratch` and swapped in, never assigned over
	// `_text` in place: the value may be a view INTO `_text` (`BUFFER=$LBUFFER`),
	// and the old text is what the cursor arithmetic below is measured against.
	switch (which) {
		case variable::buffer: {
			const std::size_t keep = characters_in(_text, _cursor);
			_scratch.assign(value);
			_text.swap(_scratch);
			set_cursor_bytes(byte_of_character(_text, keep));
			break;
		}
		case variable::lbuffer: {
			_scratch.assign(value);
			_scratch.append(std::string_view{_text}.substr(_cursor));
			_text.swap(_scratch);
			set_cursor_bytes(value.size());
			break;
		}
		case variable::rbuffer: {
			_scratch.assign(std::string_view{_text}.substr(0, _cursor));
			_scratch.append(value);
			_text.swap(_scratch);
			set_cursor_bytes(_cursor);
			break;
		}
		case variable::cursor: {
			// An integer, optionally signed; zsh's own clamp does the rest. zsh
			// would evaluate `abc` arithmetically, and `CURSOR=$((...))` is how
			// arithmetic is spelled here.
			const char* const first = value.data();
			const char* const last = value.data() + value.size();
			long long n = 0;
			const auto [end, ec] = std::from_chars(first, last, n);
			if (value.empty() || ec != std::errc{} || end != last)
				return outcome::not_a_number;
			const std::size_t characters =
				n <= 0 ? 0 : static_cast<std::size_t>(n);
			set_cursor_bytes(byte_of_character(_text, characters));
			break;
		}
	}
	_written = true;
	return outcome::ok;
}

} // namespace lesh::ui
