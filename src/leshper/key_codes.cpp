// Key codes, keymap ids and action ids (#259; abi.h "Key codes").
//
// The integer a binding names a key by, turned into the keymap's own encoded
// record - the bytes `bind` stores and `handle_key` looks up - ONCE, at bind
// time. Nothing here runs at a keypress: a key bound through these verbs is an
// entry in the same table as a default binding and costs what one costs.
//
// THE FOLDING IS THE DECODER'S. A Ctrl chord becomes what `input_decoder`
// produces for it (`control_spelling`, `is_key_control` in decode.h), so a code
// bound here and the key a terminal sends encode to the same six bytes.

#include "leshper/abi.h"
#include "leshper/decode.h"
#include "leshper/event.h"
#include "leshper/keymap.h"
#include "leshper/registry.h"
#include "leshper/style_grammar.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

namespace {

using lesh::leshper::key_event;
using lesh::leshper::key_modifiers;
using lesh::leshper::named_key;

struct key_spelling {
	std::string_view name;
	std::uint32_t code;
};

constexpr std::uint32_t named(named_key key) noexcept {
	return LESH_KEY_NAMED_BASE + static_cast<std::uint32_t>(key);
}

// Every name beyond a single character. THE ONE TABLE: `lesh.keys` is built from
// it through `lesh_key_name` and `lesh_key_lookup`, so there is no second copy to
// drift - `LuaKeys.EveryKeyNameTheEditorKnowsIsAConstant` walks it.
constexpr std::array<key_spelling, 35> kNames{{
	{"enter", U'\r'},
	{"tab", U'\t'},
	{"escape", 0x1B},
	{"backspace", 0x7F},
	{"space", U' '},
	{"delete", named(named_key::delete_forward)},
	{"insert", named(named_key::insert)},
	{"up", named(named_key::up)},
	{"down", named(named_key::down)},
	{"left", named(named_key::left)},
	{"right", named(named_key::right)},
	{"home", named(named_key::home)},
	{"end", named(named_key::end)},
	{"pageup", named(named_key::page_up)},
	{"pagedown", named(named_key::page_down)},
	{"f1", named(named_key::f1)},
	{"f2", named(named_key::f2)},
	{"f3", named(named_key::f3)},
	{"f4", named(named_key::f4)},
	{"f5", named(named_key::f5)},
	{"f6", named(named_key::f6)},
	{"f7", named(named_key::f7)},
	{"f8", named(named_key::f8)},
	{"f9", named(named_key::f9)},
	{"f10", named(named_key::f10)},
	{"f11", named(named_key::f11)},
	{"f12", named(named_key::f12)},
	{"ctrl", LESH_KEY_CTRL},
	{"alt", LESH_KEY_ALT},
	{"shift", LESH_KEY_SHIFT},
	{"super", LESH_KEY_SUPER},
	{"any_digit", LESH_KEY_ANY_DIGIT},
	{"any_letter", LESH_KEY_ANY_LETTER},
	// The named key a terminal that sends BS rather than DEL produces.
	{"bs_key", named(named_key::backspace)},
	{"del", 0x7F},
}};

static_assert(LESH_KEY_ANY_DIGIT - LESH_KEY_CLASS_BASE == lesh::leshper::key_class_any_digit);
static_assert(LESH_KEY_ANY_LETTER - LESH_KEY_CLASS_BASE == lesh::leshper::key_class_any_letter);
static_assert(LESH_KEY_NAMED_BASE > 0x10FFFFu && LESH_KEY_CLASS_BASE <= LESH_KEY_VALUE_MASK);
static_assert((LESH_KEY_GUARDS & (LESH_KEY_SHIFT | LESH_KEY_ALT | LESH_KEY_CTRL | LESH_KEY_SUPER)) == 0);

// One UTF-8 scalar spanning all of `text`, or nothing.
bool single_scalar(std::string_view text, char32_t& out) noexcept {
	if (text.empty())
		return false;
	const auto b = [&](std::size_t i) { return static_cast<unsigned char>(text[i]); };
	const unsigned char lead = b(0);
	std::size_t n = lead < 0x80 ? 1 : (lead & 0xE0) == 0xC0 ? 2 : (lead & 0xF0) == 0xE0 ? 3
	                                : (lead & 0xF8) == 0xF0 ? 4 : 0;
	if (n == 0 || n != text.size())
		return false;
	char32_t cp = n == 1 ? lead : n == 2 ? (lead & 0x1F) : n == 3 ? (lead & 0x0F) : (lead & 0x07);
	for (std::size_t i = 1; i < n; ++i) {
		if ((b(i) & 0xC0) != 0x80)
			return false;
		cp = (cp << 6) | (b(i) & 0x3F);
	}
	if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))
		return false;
	out = cp;
	return true;
}

int32_t copy_name(std::string_view source, char* out, std::size_t capacity, std::size_t* length) {
	if (length == nullptr || (out == nullptr && capacity != 0))
		return LESH_ERR_INVAL;
	*length = source.size();
	if (source.size() > capacity)
		return LESH_ERR_TOOSMALL;
	if (!source.empty())
		std::memcpy(out, source.data(), source.size());
	return LESH_OK;
}

// The id for `name` in `ids`, interning it on first ask.
std::uint32_t intern(lesh::tl::vector<lesh::tl::small_string>& ids, std::string_view name) {
	for (std::size_t i = 0; i < ids.size(); ++i)
		if (ids[i] == name)
			return static_cast<std::uint32_t>(i + 1);
	ids.emplace_back(name);
	return static_cast<std::uint32_t>(ids.size());
}

const lesh::tl::small_string* name_of(const lesh::tl::vector<lesh::tl::small_string>& ids,
                                        std::uint32_t id) noexcept {
	return id == 0 || id > ids.size() ? nullptr : &ids[id - 1];
}

// One code, appended to `into` as the keymap's record. False for a code that
// is no key, or a class anywhere but `last`.
bool encode_code(std::uint32_t code, bool last, lesh::tl::small_string& into) {
	if ((code & LESH_KEY_GUARDS) != 0 || (code & LESH_KEY_SUPER) != 0
	    || (code & ~(LESH_KEY_VALUE_MASK | LESH_KEY_SHIFT | LESH_KEY_ALT | LESH_KEY_CTRL)) != 0)
		return false;
	bool shift = (code & LESH_KEY_SHIFT) != 0;
	const bool alt = (code & LESH_KEY_ALT) != 0;
	const bool ctrl = (code & LESH_KEY_CTRL) != 0;
	const std::uint32_t value = code & LESH_KEY_VALUE_MASK;

	if (value >= LESH_KEY_CLASS_BASE) {
		const std::uint32_t which = value - LESH_KEY_CLASS_BASE;
		if (!last || shift || ctrl
		    || (which != lesh::leshper::key_class_any_digit
		        && which != lesh::leshper::key_class_any_letter))
			return false;
		lesh::leshper::encode_key_class(which, key_modifiers{.alt = alt}, into);
		return true;
	}
	if (value >= LESH_KEY_NAMED_BASE) {
		const std::uint32_t index = value - LESH_KEY_NAMED_BASE;
		if (index > static_cast<std::uint32_t>(named_key::f12))
			return false;
		lesh::leshper::encode_key(key_event::of(static_cast<named_key>(index),
		                                        {.shift = shift, .alt = alt, .ctrl = ctrl}),
		                          into);
		return true;
	}
	if (value == 0 || (value >= 0xD800 && value <= 0xDFFF))
		return false;
	auto cp = static_cast<char32_t>(value);
	if (ctrl) {
		if (cp >= U'A' && cp <= U'Z') {
			cp += 0x20;
			shift = true;
		}
		if (const auto control = lesh::leshper::control_spelling(cp)) {
			lesh::leshper::encode_key(
				key_event::of(*control, {.shift = shift, .alt = alt,
				                         .ctrl = lesh::leshper::is_key_control(*control)}),
				into);
			return true;
		}
		lesh::leshper::encode_key(key_event::of(cp, {.shift = shift, .alt = alt, .ctrl = true}),
		                          into);
		return true;
	}
	// What the keyboard sends for Shift and a letter: the capital, no bit.
	if (shift && cp >= U'a' && cp <= U'z') {
		cp -= 0x20;
		shift = false;
	}
	lesh::leshper::encode_key(key_event::of(cp, {.shift = shift, .alt = alt}), into);
	return true;
}

} // namespace

namespace lesh::leshper {

std::uint32_t last_key_code(std::string_view encoded) noexcept {
	if (encoded.size() < encoded_key_size)
		return 0;
	std::size_t at = (encoded.size() / encoded_key_size - 1) * encoded_key_size;
	key_event key;
	if (!decode_key(encoded, at, key))
		return 0;
	std::uint32_t code = key.named ? named(key.key) : static_cast<std::uint32_t>(key.codepoint);
	// A legacy control character back to the letter it is Ctrl of, so the
	// code compares equal to what K(K.ctrl, K.g) spells. Tab and Enter stay.
	if (!key.named && code >= 0x01 && code <= 0x1A && !is_key_control(code))
		code = (code + 0x60) | LESH_KEY_CTRL;
	if (key.modifiers.ctrl)
		code |= LESH_KEY_CTRL;
	if (key.modifiers.alt)
		code |= LESH_KEY_ALT;
	if (key.modifiers.shift)
		code |= LESH_KEY_SHIFT;
	return code;
}

bool encode_key_code(std::uint32_t code, tl::small_string& into) {
	return encode_code(code, true, into);
}

} // namespace lesh::leshper

extern "C" {

int32_t lesh_key_lookup(const char* name, size_t name_len, uint32_t* out) {
	if ((name == nullptr && name_len != 0) || out == nullptr)
		return LESH_ERR_INVAL;
	const std::string_view given{name, name_len};
	char32_t cp = 0;
	if (single_scalar(given, cp)) {
		*out = cp >= U'A' && cp <= U'Z' ? LESH_KEY_SHIFT | (cp + 0x20) : cp;
		return LESH_OK;
	}
	for (const key_spelling& one : kNames)
		if (one.name == given) {
			*out = one.code;
			return LESH_OK;
		}
	return LESH_ERR_NOTFOUND;
}

int32_t lesh_key_name(size_t index, char* out, size_t capacity, size_t* length_out) {
	if (index >= kNames.size())
		return LESH_ERR_NOTFOUND;
	return copy_name(kNames[index].name, out, capacity, length_out);
}

int32_t lesh_action_id(lesh_registry* registry, const char* name, size_t name_len, uint32_t* out) {
	if (registry == nullptr || (name == nullptr && name_len != 0) || out == nullptr)
		return LESH_ERR_INVAL;
	const std::string_view given{name, name_len};
	if (!registry->actions.find(given))
		return LESH_ERR_NOTFOUND;
	*out = intern(registry->action_ids, given);
	return LESH_OK;
}

int32_t lesh_action_name(lesh_registry* registry, size_t index, char* out, size_t capacity,
                         size_t* length_out) {
	if (registry == nullptr)
		return LESH_ERR_INVAL;
	if (index >= registry->actions.size())
		return LESH_ERR_NOTFOUND;
	return copy_name(registry->actions.names()[index], out, capacity, length_out);
}

int32_t lesh_keymap_id(lesh_registry* registry, const char* name, size_t name_len, uint32_t* out) {
	if (registry == nullptr || (name == nullptr && name_len != 0) || out == nullptr)
		return LESH_ERR_INVAL;
	const std::string_view given{name, name_len};
	if (registry->keymaps == nullptr || registry->keymaps->find(given) == nullptr)
		return LESH_ERR_NOTFOUND;
	*out = intern(registry->keymap_ids, given);
	return LESH_OK;
}

int32_t lesh_keymap_name(lesh_registry* registry, size_t index, char* out, size_t capacity,
                         size_t* length_out) {
	if (registry == nullptr)
		return LESH_ERR_INVAL;
	if (registry->keymaps == nullptr)
		return LESH_ERR_NOTFOUND;
	const std::string_view name = registry->keymaps->name_at(index);
	if (name.empty())
		return LESH_ERR_NOTFOUND;
	return copy_name(name, out, capacity, length_out);
}

int32_t lesh_keymap_create(lesh_registry* registry, const char* name, size_t name_len,
                           uint32_t copy_of, uint32_t* out) {
	if (registry == nullptr || name == nullptr || name_len == 0 || out == nullptr)
		return LESH_ERR_INVAL;
	if (registry->keymaps == nullptr)
		return LESH_ERR_NOTFOUND;
	std::string_view from;
	if (copy_of != 0) {
		const lesh::tl::small_string* source = name_of(registry->keymap_ids, copy_of);
		if (source == nullptr || registry->keymaps->find(*source) == nullptr)
			return LESH_ERR_NOTFOUND;
		from = *source;
	}
	const std::string_view given{name, name_len};
	if (registry->keymaps->create(given, from) == nullptr)
		return LESH_ERR_INVAL;
	*out = intern(registry->keymap_ids, given);
	return LESH_OK;
}

int32_t lesh_keymap_bind(lesh_registry* registry, const uint32_t* keymaps, const uint32_t* keys,
                         const size_t* key_counts, const uint32_t* actions, size_t count,
                         int32_t* status) {
	return lesh_keymap_bind_from(registry, keymaps, keys, key_counts, actions, count, 0, status);
}

int32_t lesh_keymap_entry(lesh_registry* registry, uint32_t keymap, size_t index, char* keys_out,
                          size_t keys_capacity, size_t* keys_length_out, char* action_out,
                          size_t action_capacity, size_t* action_length_out, uint64_t* origin_out) {
	if (registry == nullptr || keys_length_out == nullptr || action_length_out == nullptr
	    || origin_out == nullptr)
		return LESH_ERR_INVAL;
	const lesh::tl::small_string* map_name = name_of(registry->keymap_ids, keymap);
	const lesh::leshper::keymap* map = map_name == nullptr || registry->keymaps == nullptr
	                                       ? nullptr
	                                       : registry->keymaps->find(*map_name);
	if (map == nullptr || index >= map->entries().size())
		return LESH_ERR_NOTFOUND;
	const lesh::leshper::keymap::entry& one = map->entries()[index];
	*origin_out = one.origin;
	const int32_t keys_rc =
		copy_name(lesh::leshper::render_key_notation(one.keys), keys_out, keys_capacity, keys_length_out);
	const int32_t action_rc = copy_name(one.action, action_out, action_capacity, action_length_out);
	if (keys_rc == LESH_ERR_INVAL || action_rc == LESH_ERR_INVAL)
		return LESH_ERR_INVAL;
	return keys_rc != LESH_OK ? keys_rc : action_rc;
}

int32_t lesh_keymap_lookup(lesh_registry* registry, uint32_t keymap, const uint32_t* keys, size_t n,
                           char* action_out, size_t action_capacity, size_t* action_length_out) {
	if (registry == nullptr || action_length_out == nullptr || (keys == nullptr && n != 0))
		return LESH_ERR_INVAL;
	const lesh::tl::small_string* map_name = name_of(registry->keymap_ids, keymap);
	const lesh::leshper::keymap* map = map_name == nullptr || registry->keymaps == nullptr
	                                       ? nullptr
	                                       : registry->keymaps->find(*map_name);
	if (map == nullptr)
		return LESH_ERR_NOTFOUND;
	lesh::tl::small_string& encoded = registry->key_scratch;
	encoded.clear();
	for (std::size_t j = 0; j < n; ++j)
		if (!encode_code(keys[j], j + 1 == n, encoded))
			return LESH_ERR_INVAL;
	if (n == 0)
		return LESH_ERR_INVAL;
	const lesh::tl::small_string* action = map->action_for(encoded);
	if (action == nullptr)
		return LESH_ERR_NOTFOUND;
	return copy_name(*action, action_out, action_capacity, action_length_out);
}

int32_t lesh_keymap_lookup_from(lesh_registry* registry, uint32_t keymap, const uint32_t* keys,
                                size_t n, char* action_out, size_t action_capacity,
                                size_t* action_length_out, uint64_t* origin_out) {
	if (registry == nullptr || action_length_out == nullptr || origin_out == nullptr
	    || (keys == nullptr && n != 0))
		return LESH_ERR_INVAL;
	const lesh::tl::small_string* map_name = name_of(registry->keymap_ids, keymap);
	const lesh::leshper::keymap* map = map_name == nullptr || registry->keymaps == nullptr
	                                       ? nullptr
	                                       : registry->keymaps->find(*map_name);
	if (map == nullptr)
		return LESH_ERR_NOTFOUND;
	lesh::tl::small_string& encoded = registry->key_scratch;
	encoded.clear();
	for (std::size_t j = 0; j < n; ++j)
		if (!encode_code(keys[j], j + 1 == n, encoded))
			return LESH_ERR_INVAL;
	if (n == 0)
		return LESH_ERR_INVAL;
	for (const lesh::leshper::keymap::entry& one : map->entries())
		if (one.keys == encoded) {
			*origin_out = one.origin;
			return copy_name(one.action, action_out, action_capacity, action_length_out);
		}
	return LESH_ERR_NOTFOUND;
}

int32_t lesh_keymap_delete(lesh_registry* registry, uint32_t keymap) {
	if (registry == nullptr)
		return LESH_ERR_INVAL;
	const lesh::tl::small_string* map_name = name_of(registry->keymap_ids, keymap);
	if (map_name == nullptr || registry->keymaps == nullptr || !registry->keymaps->erase(*map_name))
		return LESH_ERR_NOTFOUND;
	return LESH_OK;
}

static_assert(lesh::leshper::keymap::by_hand == LESH_ORIGIN_BY_HAND);

int32_t lesh_keymap_bind_from(lesh_registry* registry, const uint32_t* keymaps,
                              const uint32_t* keys, const size_t* key_counts,
                              const uint32_t* actions, size_t count, uint64_t origin,
                              int32_t* status) {
	if (registry == nullptr)
		return LESH_ERR_INVAL;
	if (count == 0)
		return 0;
	if (keymaps == nullptr || key_counts == nullptr || actions == nullptr || status == nullptr)
		return LESH_ERR_INVAL;
	std::size_t total = 0;
	for (std::size_t i = 0; i < count; ++i)
		total += key_counts[i];
	if (total != 0 && keys == nullptr)
		return LESH_ERR_INVAL;

	int32_t failed = 0;
	std::size_t at = 0;
	lesh::leshper::keymap* reserved = nullptr;
	for (std::size_t i = 0; i < count; ++i) {
		const std::size_t n = key_counts[i];
		const uint32_t* const codes = keys + at;
		at += n;
		const lesh::tl::small_string* map_name = name_of(registry->keymap_ids, keymaps[i]);
		lesh::leshper::keymap* map = map_name == nullptr || registry->keymaps == nullptr
		                                 ? nullptr
		                                 : registry->keymaps->find(*map_name);
		const lesh::tl::small_string* action =
			actions[i] == 0 ? nullptr : name_of(registry->action_ids, actions[i]);
		if (map == nullptr || (actions[i] != 0 && action == nullptr)) {
			status[i] = LESH_ERR_NOTFOUND;
			++failed;
			continue;
		}
		lesh::tl::small_string& encoded = registry->key_scratch;
		encoded.clear();
		bool ok = n != 0;
		for (std::size_t j = 0; ok && j < n; ++j)
			ok = encode_code(codes[j], j + 1 == n, encoded);
		if (!ok) {
			status[i] = LESH_ERR_INVAL;
			++failed;
			continue;
		}
		// THE BATCH IS SIZED ONCE PER MAP IT TOUCHES: room for every entry left,
		// which over-reserves a batch spread over two maps and never grows twice.
		if (map != reserved) {
			map->reserve(count - i);
			reserved = map;
		}
		map->bind(encoded, action == nullptr ? std::string_view{} : std::string_view{*action},
		          origin);
		status[i] = LESH_OK;
	}
	return failed;
}

int32_t lesh_style_check(const char* spec, size_t spec_len) {
	if (spec == nullptr && spec_len != 0)
		return LESH_ERR_INVAL;
	return lesh::leshper::parse_style(std::string_view{spec == nullptr ? "" : spec, spec_len}).ok
	           ? LESH_OK
	           : LESH_ERR_INVAL;
}

namespace {

uint32_t encode_color(const lesh::leshper::color& c) noexcept {
	using lesh::leshper::color_kind;
	switch (c.kind) {
	case color_kind::indexed:
		return LESH_COLOR_INDEXED | c.index;
	case color_kind::truecolor:
		return LESH_COLOR_RGB | (uint32_t{c.r} << 16) | (uint32_t{c.g} << 8) | c.b;
	default:
		return LESH_COLOR_DEFAULT;
	}
}

} // namespace

int32_t lesh_style_parse(const char* spec, size_t spec_len, uint32_t* fg_out, uint32_t* bg_out,
                         uint32_t* attrs_out) {
	if ((spec == nullptr && spec_len != 0) || fg_out == nullptr || bg_out == nullptr
	    || attrs_out == nullptr)
		return LESH_ERR_INVAL;
	const auto parsed =
		lesh::leshper::parse_style(std::string_view{spec == nullptr ? "" : spec, spec_len});
	if (!parsed.ok)
		return LESH_ERR_INVAL;
	*fg_out = encode_color(parsed.value.fg);
	*bg_out = encode_color(parsed.value.bg);
	*attrs_out = static_cast<uint32_t>(parsed.value.attrs);
	return LESH_OK;
}

} // extern "C"
