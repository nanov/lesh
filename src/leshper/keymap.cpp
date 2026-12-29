#include "leshper/keymap.h"

#include "substrate/assert.h"
#include "leshtl/decimal.h"
#include "leshtl/heap.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <new>
#include <string_view>
#include <utility>

namespace lesh::leshper {
namespace {

// The two record kinds. Values rather than an enum class because they are
// serialized bytes: changing one changes what a saved table means, and a name
// in a switch would hide that.
constexpr char kind_codepoint = 1;
constexpr char kind_named = 2;
// A key CLASS (#259): `any_digit`, `any_letter`. Only ever the LAST record of a
// bound sequence, and never a key a terminal sends - a candidate is matched
// against it by rewriting its last record, after the exact lookup missed.
constexpr char kind_class = 3;

constexpr unsigned char modifier_shift = 1u;
constexpr unsigned char modifier_alt = 2u;
constexpr unsigned char modifier_ctrl = 4u;

constexpr char32_t delete_character = 0x7F;

[[nodiscard]] unsigned char modifier_bits(const key_modifiers& of) noexcept {
	unsigned char bits = 0;
	if (of.shift)
		bits |= modifier_shift;
	if (of.alt)
		bits |= modifier_alt;
	if (of.ctrl)
		bits |= modifier_ctrl;
	return bits;
}

[[nodiscard]] key_modifiers modifiers_of(unsigned char bits) noexcept {
	return key_modifiers{.shift = (bits & modifier_shift) != 0,
	                     .alt = (bits & modifier_alt) != 0,
	                     .ctrl = (bits & modifier_ctrl) != 0};
}

// The last named_key enumerator, so decode_key can refuse a record from a
// corrupted table rather than cast a wild number into the enum.
constexpr auto last_named_key = static_cast<std::uint32_t>(named_key::f12);

[[nodiscard]] bool is_ascii_letter(char32_t codepoint) noexcept {
	return (codepoint >= U'a' && codepoint <= U'z') || (codepoint >= U'A' && codepoint <= U'Z');
}

// ASCII case folding, and ASCII only: a keymap NAME like `<C-W>` is matched
// case-insensitively, and doing that with the C locale's towlower would make
// the answer depend on the user's locale.
[[nodiscard]] char lowered(char byte) noexcept {
	return byte >= 'A' && byte <= 'Z' ? static_cast<char>(byte - 'A' + 'a') : byte;
}

[[nodiscard]] bool same_name(std::string_view a, std::string_view b) noexcept {
	if (a.size() != b.size())
		return false;
	for (std::size_t i = 0; i < a.size(); ++i)
		if (lowered(a[i]) != lowered(b[i]))
			return false;
	return true;
}

// --- The notation vocabulary ----------------------------------------------

struct named_spelling {
	std::string_view text;
	named_key key;
};

// The first spelling of each key is the one `render_key_notation` writes back.
constexpr std::array<named_spelling, 24> named_spellings{{
	{"Up", named_key::up},
	{"Down", named_key::down},
	{"Left", named_key::left},
	{"Right", named_key::right},
	{"Home", named_key::home},
	{"End", named_key::end},
	{"PageUp", named_key::page_up},
	{"PageDown", named_key::page_down},
	{"Insert", named_key::insert},
	{"Del", named_key::delete_forward},
	{"Delete", named_key::delete_forward},
	{"F1", named_key::f1},
	{"F2", named_key::f2},
	{"F3", named_key::f3},
	{"F4", named_key::f4},
	{"F5", named_key::f5},
	{"F6", named_key::f6},
	{"F7", named_key::f7},
	{"F8", named_key::f8},
	{"F9", named_key::f9},
	{"F10", named_key::f10},
	{"F11", named_key::f11},
	{"F12", named_key::f12},
	// event.h's `backspace` is the named key a terminal that sends BS rather
	// than DEL produces. The DEL spelling below is the ordinary one.
	{"BSKey", named_key::backspace},
}};

// The two key classes (#259), as notation: `<AnyDigit>`, `<A-AnyLetter>`.
struct class_spelling {
	std::string_view text;
	std::uint32_t value;
};
constexpr std::array<class_spelling, 2> class_spellings{{
	{"AnyDigit", key_class_any_digit},
	{"AnyLetter", key_class_any_letter},
}};

struct codepoint_spelling {
	std::string_view text;
	char32_t codepoint;
};

// Codepoints with a name, so that a binding can be written without embedding a
// control character in an rc file. `BS` is DEL because that is what terminals
// actually send for the Backspace key (event.h says so, and binds both).
constexpr std::array<codepoint_spelling, 13> codepoint_spellings{{
	{"Space", U' '},
	{"Tab", U'\t'},
	{"CR", U'\r'},
	{"Enter", U'\r'},
	{"Return", U'\r'},
	{"NL", U'\n'},
	{"LF", U'\n'},
	{"Esc", 0x1B},
	{"BS", delete_character},
	{"Backspace", delete_character},
	{"lt", U'<'},
	{"gt", U'>'},
	{"Bslash", U'\\'},
}};

// `C-` folded onto a codepoint (#117 decision 2). Answers false for a codepoint
// with no C0 spelling, which is refused rather than given a bit no terminal at
// the #97 floor will ever set.
[[nodiscard]] bool control_of(char32_t codepoint, char32_t& out) noexcept {
	if (is_ascii_letter(codepoint)) {
		out = codepoint & 0x1F;
		return true;
	}
	switch (codepoint) {
	case U'@':
	case U' ':
		out = 0;
		return true;
	case U'[':
		out = 0x1B;
		return true;
	case U'\\':
		out = 0x1C;
		return true;
	case U']':
		out = 0x1D;
		return true;
	case U'^':
		out = 0x1E;
		return true;
	case U'_':
		out = 0x1F;
		return true;
	case U'?':
		out = delete_character;
		return true;
	default:
		return false;
	}
}

// One UTF-8 scalar out of notation text. Notation is written by a human in a
// file, so a malformed byte is a refusal rather than a U+FFFD - the decoder's
// graceful degradation is for what a terminal sends, not for what an rc file
// says.
[[nodiscard]] bool next_scalar(std::string_view text, std::size_t& at, char32_t& out) noexcept {
	if (at >= text.size())
		return false;
	const auto byte = [&](std::size_t i) { return static_cast<unsigned char>(text[i]); };
	const auto continues = [&](std::size_t i) {
		return i < text.size() && (byte(i) & 0xC0) == 0x80;
	};
	const unsigned char lead = byte(at);
	if (lead < 0x80) {
		out = lead;
		at += 1;
		return true;
	}
	if ((lead & 0xE0) == 0xC0 && continues(at + 1)) {
		out = static_cast<char32_t>(((lead & 0x1F) << 6) | (byte(at + 1) & 0x3F));
		at += 2;
		return true;
	}
	if ((lead & 0xF0) == 0xE0 && continues(at + 1) && continues(at + 2)) {
		out = static_cast<char32_t>(((lead & 0x0F) << 12) | ((byte(at + 1) & 0x3F) << 6)
		                            | (byte(at + 2) & 0x3F));
		at += 3;
		return true;
	}
	if ((lead & 0xF8) == 0xF0 && continues(at + 1) && continues(at + 2) && continues(at + 3)) {
		out = static_cast<char32_t>(((lead & 0x07) << 18) | ((byte(at + 1) & 0x3F) << 12)
		                            | ((byte(at + 2) & 0x3F) << 6) | (byte(at + 3) & 0x3F));
		at += 4;
		return true;
	}
	return false;
}

void encode_utf8(char32_t codepoint, tl::small_string& out) {
	if (codepoint < 0x80) {
		out.push_back(static_cast<char>(codepoint));
	} else if (codepoint < 0x800) {
		out.push_back(static_cast<char>(0xC0 | (codepoint >> 6)));
		out.push_back(static_cast<char>(0x80 | (codepoint & 0x3F)));
	} else if (codepoint < 0x10000) {
		out.push_back(static_cast<char>(0xE0 | (codepoint >> 12)));
		out.push_back(static_cast<char>(0x80 | ((codepoint >> 6) & 0x3F)));
		out.push_back(static_cast<char>(0x80 | (codepoint & 0x3F)));
	} else {
		out.push_back(static_cast<char>(0xF0 | (codepoint >> 18)));
		out.push_back(static_cast<char>(0x80 | ((codepoint >> 12) & 0x3F)));
		out.push_back(static_cast<char>(0x80 | ((codepoint >> 6) & 0x3F)));
		out.push_back(static_cast<char>(0x80 | (codepoint & 0x3F)));
	}
}

// One `<...>` group. `at` points past the `<` and lands past the `>`.
[[nodiscard]] bool parse_angle_group(std::string_view text, std::size_t& at,
                                     tl::small_string& into) {
	const std::size_t close = text.find('>', at);
	if (close == std::string_view::npos || close == at)
		return false;
	std::string_view body = text.substr(at, close - at);
	at = close + 1;

	key_modifiers modifiers;
	// Modifier prefixes, in any order, each two bytes and a dash. Stopped as
	// soon as what is left is not a prefix, so `<C-->` binds Ctrl-minus and
	// `<S-Left>` does not read `S-L` as a modifier on `eft`.
	for (;;) {
		if (body.size() < 3 || body[1] != '-')
			break;
		const char which = lowered(body[0]);
		if (which == 'c')
			modifiers.ctrl = true;
		else if (which == 'a' || which == 'm')
			modifiers.alt = true;
		else if (which == 's')
			modifiers.shift = true;
		else
			break;
		body.remove_prefix(2);
	}
	if (body.empty())
		return false;

	for (const class_spelling& one : class_spellings) {
		if (!same_name(one.text, body))
			continue;
		if (modifiers.ctrl || modifiers.shift)
			return false;
		encode_key_class(one.value, modifiers, into);
		return true;
	}

	for (const named_spelling& one : named_spellings) {
		if (!same_name(one.text, body))
			continue;
		// Ctrl on a named key is the CSI-parameter bit: `<C-Left>` has no
		// control-character spelling at all.
		encode_key(key_event::of(one.key, modifiers), into);
		return true;
	}

	char32_t codepoint = 0;
	bool found = false;
	for (const codepoint_spelling& one : codepoint_spellings) {
		if (same_name(one.text, body)) {
			codepoint = one.codepoint;
			found = true;
			break;
		}
	}
	if (!found) {
		std::size_t scan = 0;
		if (!next_scalar(body, scan, codepoint) || scan != body.size())
			return false;   // more than one character, and none of the names
	}

	if (modifiers.shift && is_ascii_letter(codepoint)) {
		// What the keyboard sends: `<S-a>` is `A`, with no bit set.
		codepoint = codepoint & ~char32_t{0x20};
		modifiers.shift = false;
	}
	if (modifiers.ctrl) {
		char32_t folded = 0;
		if (!control_of(codepoint, folded))
			return false;
		codepoint = folded;
		modifiers.ctrl = false;
	}
	encode_key(key_event::of(codepoint, modifiers), into);
	return true;
}

// --- Table search ----------------------------------------------------------

struct by_keys {
	bool operator()(const keymap::entry& a, std::string_view b) const noexcept {
		return std::string_view{a.keys} < b;
	}
	bool operator()(std::string_view a, const keymap::entry& b) const noexcept {
		return a < std::string_view{b.keys};
	}
};

} // namespace

// ---------------------------------------------------------------------------
// Encoding.
// ---------------------------------------------------------------------------

void encode_key(const key_event& key, tl::small_string& into) {
	const auto value = key.named ? static_cast<std::uint32_t>(key.key)
	                             : static_cast<std::uint32_t>(key.codepoint);
	into.push_back(key.named ? kind_named : kind_codepoint);
	into.push_back(static_cast<char>(modifier_bits(key.modifiers)));
	// Big-endian, so byte order is numeric order and `lower_bound` over the
	// encoded table sorts the way a key-by-key comparison would.
	into.push_back(static_cast<char>((value >> 24) & 0xFF));
	into.push_back(static_cast<char>((value >> 16) & 0xFF));
	into.push_back(static_cast<char>((value >> 8) & 0xFF));
	into.push_back(static_cast<char>(value & 0xFF));
}

void encode_key_class(std::uint32_t which, const key_modifiers& modifiers,
                      tl::small_string& into) {
	into.push_back(kind_class);
	into.push_back(static_cast<char>(modifier_bits(modifiers)));
	into.push_back(0);
	into.push_back(0);
	into.push_back(static_cast<char>((which >> 8) & 0xFF));
	into.push_back(static_cast<char>(which & 0xFF));
}

std::uint32_t key_class_of(const key_event& key) noexcept {
	if (key.named)
		return 0;
	if (key.codepoint >= U'0' && key.codepoint <= U'9')
		return key_class_any_digit;
	if (is_ascii_letter(key.codepoint))
		return key_class_any_letter;
	return 0;
}

tl::small_string encode_key(const key_event& key) {
	tl::small_string out;
	encode_key(key, out);
	return out;
}

bool decode_key(std::string_view encoded, std::size_t& at, key_event& out) {
	if (at + encoded_key_size > encoded.size())
		return false;
	const auto byte = [&](std::size_t i) { return static_cast<unsigned char>(encoded[at + i]); };
	const char kind = encoded[at];
	if (kind != kind_codepoint && kind != kind_named)
		return false;
	const auto value = static_cast<std::uint32_t>((byte(2) << 24) | (byte(3) << 16)
	                                              | (byte(4) << 8) | byte(5));
	if (kind == kind_named && value > last_named_key)
		return false;
	out = kind == kind_named
	          ? key_event::of(static_cast<named_key>(value), modifiers_of(byte(1)))
	          : key_event::of(static_cast<char32_t>(value), modifiers_of(byte(1)));
	at += encoded_key_size;
	return true;
}

bool parse_key_notation(std::string_view text, tl::small_string& into) {
	if (text.empty())
		return false;
	tl::small_string built;
	std::size_t at = 0;
	while (at < text.size()) {
		if (text[at] == '<') {
			const std::size_t opened = at;
			++at;
			if (parse_angle_group(text, at, built))
				continue;
			// Not a group this vocabulary knows. A bare `<` is a literal, which
			// is what makes `a<b` bindable without `<lt>`; anything that looked
			// like a group and was not one is the caller's typo.
			at = opened;
			if (text.find('>', at) != std::string_view::npos)
				return false;
		}
		char32_t codepoint = 0;
		if (!next_scalar(text, at, codepoint))
			return false;
		encode_key(key_event::of(codepoint), built);
	}
	if (built.empty())
		return false;
	into = std::move(built);
	return true;
}

tl::small_string render_key_notation(std::string_view encoded) {
	tl::small_string out;
	std::size_t at = 0;
	key_event key;
	for (;;) {
		if (at + encoded_key_size <= encoded.size() && encoded[at] == kind_class) {
			const auto which = static_cast<std::uint32_t>(
				(static_cast<unsigned char>(encoded[at + 4]) << 8)
				| static_cast<unsigned char>(encoded[at + 5]));
			const key_modifiers mods = modifiers_of(static_cast<unsigned char>(encoded[at + 1]));
			out += mods.alt ? "<A-" : "<";
			out += which == key_class_any_digit ? "AnyDigit" : "AnyLetter";
			out.push_back('>');
			at += encoded_key_size;
			continue;
		}
		if (!decode_key(encoded, at, key))
			break;
		tl::small_string body;
		if (key.named) {
			for (const named_spelling& one : named_spellings) {
				if (one.key == key.key) {
					body = tl::small_string(one.text);
					break;
				}
			}
		} else if (key.codepoint == U'<') {
			body = "lt";
		} else if (key.codepoint == U' ') {
			// Written as a name rather than as a literal space, or a listing of
			// two bindings would be indistinguishable from one binding of two keys.
			body = "Space";
		} else if (key.codepoint < 0x20 || key.codepoint == delete_character) {
			// Written back as the C0 name a human reads, which is the spelling
			// that parses to exactly these bytes again.
			bool named_it = false;
			for (const codepoint_spelling& one : codepoint_spellings) {
				if (one.codepoint == key.codepoint) {
					body = tl::small_string(one.text);
					named_it = true;
					break;
				}
			}
			if (!named_it) {
				// The inverse of `control_of`: a letter comes back lowercase, and
				// everything else comes back as the ASCII character 0x40 above it -
				// `@ [ \\ ] ^ _`, which is exactly the set that folds to a control.
				body = "C-";
				body.push_back(key.codepoint >= 0x01 && key.codepoint <= 0x1A
				                   ? static_cast<char>(key.codepoint + 0x60)
				                   : static_cast<char>(key.codepoint + 0x40));
			}
		} else if (!key.modifiers.any()) {
			encode_utf8(key.codepoint, out);   // a literal printable, written literally
			continue;
		} else {
			encode_utf8(key.codepoint, body);
		}
		if (body.empty())
			body = "?";

		tl::small_string prefix;
		if (key.modifiers.ctrl)
			prefix += "C-";
		if (key.modifiers.alt)
			prefix += "A-";
		if (key.modifiers.shift)
			prefix += "S-";
		out.push_back('<');
		out += prefix;
		out += body;
		out.push_back('>');
	}
	return out;
}

void encoded_keys_as_text(std::string_view encoded, tl::small_string& into) {
	std::size_t at = 0;
	key_event key;
	while (decode_key(encoded, at, key)) {
		if (!key.named && !key.modifiers.alt && !key.modifiers.ctrl)
			encode_utf8(key.codepoint, into);
	}
}

bool encoded_keys_are_text(std::string_view encoded) noexcept {
	std::size_t at = 0;
	key_event key;
	bool any = false;
	while (decode_key(encoded, at, key)) {
		if (key.named || key.modifiers.alt || key.modifiers.ctrl)
			return false;
		any = true;
	}
	return any;
}

// ---------------------------------------------------------------------------
// keymap
// ---------------------------------------------------------------------------

void keymap::bind(std::string_view keys, std::string_view action, std::uint64_t origin) {
	if (keys.empty())
		return;
	const auto at = std::lower_bound(_entries.begin(), _entries.end(), keys, by_keys{});
	if (at != _entries.end() && std::string_view{at->keys} == keys) {
		if (action.empty()) {
			_entries.erase(at);
		} else {
			at->action.assign(action);
			const bool of_a_file = at->origin != 0 && at->origin != by_hand && at->origin != by_plugin;
			if (origin != 0 && !(origin == by_hand && of_a_file))
				at->origin = origin;
		}
		return;
	}
	if (action.empty())
		return;
	if (keys.size() >= encoded_key_size && keys[keys.size() - encoded_key_size] == kind_class)
		has_classes = true;
	_entries.insert(at, entry{tl::small_string(keys), tl::small_string(action), origin});
}

bool keymap::unbind(std::string_view keys) {
	const auto at = std::lower_bound(_entries.begin(), _entries.end(), keys, by_keys{});
	if (at == _entries.end() || std::string_view{at->keys} != keys)
		return false;
	_entries.erase(at);
	return true;
}

const keymap::entry* keymap::row_of(std::string_view keys) const noexcept {
	const auto at = std::lower_bound(_entries.begin(), _entries.end(), keys, by_keys{});
	return at == _entries.end() || std::string_view{at->keys} != keys ? nullptr : &*at;
}

const tl::small_string* keymap::action_for(std::string_view keys) const noexcept {
	const entry* const row = row_of(keys);
	return row == nullptr ? nullptr : &row->action;
}

bool keymap::has_longer(std::string_view keys) const noexcept {
	auto at = std::lower_bound(_entries.begin(), _entries.end(), keys, by_keys{});
	// An exact match is not its own prefix: if it were, a complete binding would
	// hold forever waiting for a longer one that does not exist.
	if (at != _entries.end() && std::string_view{at->keys} == keys)
		++at;
	return at != _entries.end() && std::string_view{at->keys}.starts_with(keys);
}

// ---------------------------------------------------------------------------
// keymap_registry
// ---------------------------------------------------------------------------

keymap* keymap_registry::create(std::string_view name, std::string_view copy_from) {
	if (name.empty())
		return nullptr;
	if (!copy_from.empty()) {
		const keymap* source = find(copy_from);
		if (source == nullptr)
			return nullptr;
		// Copied by value, because a keymap is data (F-11): `bind -N vi_visual
		// vi_command` produces a second table that then diverges freely.
		keymap copied = *source;
		return &_maps.insert_or_assign(name, slot{std::move(copied)}).map;
	}
	return &_maps.insert_or_assign(name, slot{}).map;
}

const keymap* keymap_registry::find(std::string_view name) const noexcept {
	slot* const found = _maps.find(name);
	if (found == nullptr)
		return nullptr;
	if (found->fill != nullptr) [[unlikely]] {
		std::exchange(found->fill, nullptr)(found->map);
		if (_host_keys != nullptr)
			_host_keys(_host, name, found->map);
	}
	return &found->map;
}

keymap* keymap_registry::find(std::string_view name) noexcept {
	return const_cast<keymap*>(std::as_const(*this).find(name));
}

keymap* keymap_registry::filled(std::string_view name) noexcept {
	slot* const found = _maps.find(name);
	return found == nullptr || found->fill != nullptr ? nullptr : &found->map;
}

void keymap_registry::set_host_keys(host_keys keys, void* host) {
	_host_keys = keys;
	_host = host;
	for (const auto& [name, one] : _maps)
		if (one.is_default && one.fill == nullptr)
			keys(host, name, one.map);
}

bool keymap_registry::erase(std::string_view name) {
	return _maps.erase(name);
}

std::string_view keymap_registry::name_at(std::size_t index) const noexcept {
	return index < _maps.size() ? _maps.at(index).first : std::string_view{};
}

namespace {

// A binding, written the way a user would write it, so the default tables read
// as tables rather than as encoding calls.
void bind_notation(keymap& into, std::string_view notation, std::string_view action) {
	tl::small_string keys;
	const bool parsed = parse_key_notation(notation, keys);
	LESH_ASSERT(parsed);   // a default table with a typo in it is a build defect
	if (parsed)
		into.bind(keys, action);
}

// The motions, in one place because three keymaps want the same ones (#119).
//
// vi_command has them because a user moves; vi_operator_pending has them because
// `dw` is a motion after a verb and the map is opaque; writing them twice would
// be the kind of duplication that drifts by one binding and is then a bug
// nobody can see.
void bind_vi_motions(keymap& into) {
	bind_notation(into, "h", "vi_backward_char");
	bind_notation(into, "l", "vi_forward_char");
	bind_notation(into, " ", "vi_forward_char");
	bind_notation(into, "j", "vi_line_down");
	bind_notation(into, "k", "vi_line_up");
	bind_notation(into, "^", "vi_first_nonblank");
	bind_notation(into, "$", "end_of_line");
	bind_notation(into, "w", "vi_word_next");
	bind_notation(into, "b", "vi_word_prev");
	bind_notation(into, "e", "vi_word_end");
	bind_notation(into, "W", "vi_blank_word_next");
	bind_notation(into, "B", "vi_blank_word_prev");
	bind_notation(into, "E", "vi_blank_word_end");
	bind_notation(into, "f", "vi_find_forward");
	bind_notation(into, "F", "vi_find_backward");
	bind_notation(into, "t", "vi_till_forward");
	bind_notation(into, "T", "vi_till_backward");
	bind_notation(into, ";", "vi_find_repeat");
	bind_notation(into, ",", "vi_find_repeat_reverse");
	bind_notation(into, "<Left>", "vi_backward_char");
	bind_notation(into, "<Right>", "vi_forward_char");
	bind_notation(into, "<Up>", "vi_line_up");
	bind_notation(into, "<Down>", "vi_line_down");
}

// #140's accept table, in one place because emacs and vi_insert get the same
// six keys - "same four, same two" is the resolution's own wording, and one
// call is what keeps it from drifting into two tables that disagree.
//
// EVERY ONE OF THESE IS THE KEY IT ALWAYS WAS. `<Right>` is still forward-char
// when nothing is suggested, `<End>` still end-of-line; what the wrapper adds
// is a meaning at the end of the buffer with a suggestion showing, and the
// action name a listing prints says so. The motion actions themselves are
// untouched, which is what makes `d$` in command mode safe by construction.
//
// `<A-f>` and `<A-Right>` had NO emacs binding before this - emacs's
// `forward-word` was a name nothing reached - so the word keys arrive bound to
// the wrapper rather than being taken over from a motion.
void bind_accept_by_fallthrough(keymap& into) {
	bind_notation(into, "<Right>", "accept_suggestion_or_forward_char");
	bind_notation(into, "<C-f>", "accept_suggestion_or_forward_char");
	bind_notation(into, "<End>", "accept_suggestion_or_end_of_line");
	bind_notation(into, "<C-e>", "accept_suggestion_or_end_of_line");
	bind_notation(into, "<A-f>", "accept_suggestion_or_forward_word");
	bind_notation(into, "<A-Right>", "accept_suggestion_or_forward_word");
}

// The keys of the terminal's own that zsh leaves alone and oh-my-zsh binds
// (#418): the word keys with Ctrl, and PageUp and PageDown as `^P` and `^N`.
void bind_terminal_keys(keymap& into) {
	bind_notation(into, "<C-Right>", "accept_suggestion_or_forward_word");
	bind_notation(into, "<C-Left>", "backward_word");
	bind_notation(into, "<C-Del>", "kill_word");
	bind_notation(into, "<PageUp>", "up_line_or_history");
	bind_notation(into, "<PageDown>", "down_line_or_history");
}

// The text objects (#99 answer 2), in one place because operator-pending and
// visual both want them: `diw` and `viw` are the same action reached from two
// stacks, which is exactly what "an object is one action that sets the
// selection" bought.
void bind_vi_objects(keymap& into) {
	bind_notation(into, "iw", "vi_object_inner_word");
	bind_notation(into, "aw", "vi_object_a_word");
	bind_notation(into, "iW", "vi_object_inner_blank_word");
	bind_notation(into, "aW", "vi_object_a_blank_word");
	static constexpr std::string_view delimiters[] = {"(", ")", "b", "[", "]",
	                                                  "{", "}", "B", "\"", "'", "`"};
	tl::small_string inner;
	tl::small_string around;
	for (const std::string_view one : delimiters) {
		inner.assign("i").append(one);
		around.assign("a").append(one);
		bind_notation(into, inner, "vi_object_inner_pair");
		bind_notation(into, around, "vi_object_a_pair");
	}
}

} // namespace

namespace {

// --- emacs: #107's hardcoded switch, moved in and not rewritten ---------
//
// The bindings are the same ones editor.cpp's `binding_for` returned, key for
// key. Two spellings of Backspace, because terminals disagree about which one
// they send and event.h binds both. Enter is deliberately absent: F-35 makes
// it a decision the parser takes part in, and binding it to self_insert here
// would answer that question wrongly and quietly. `redo` is deliberately
// unbound - emacs has no second key for it and inventing one is not this
// ticket's call.
void fill_emacs(keymap& into) {
	bind_notation(into, "<BS>", "delete_backward_char");
	bind_notation(into, "<C-h>", "delete_backward_char");
	bind_notation(into, "<BSKey>", "delete_backward_char");
	bind_notation(into, "<C-w>", "delete_backward_word");
	bind_notation(into, "<A-BS>", "delete_backward_word");
	bind_notation(into, "<A-C-h>", "delete_backward_word");
	bind_notation(into, "<A-BSKey>", "delete_backward_word");
	// #207: readline/zsh's `unix-line-discard` and `kill-line`, into the same
	// store `C-w` feeds. `C-y` below reads either back.
	bind_notation(into, "<C-u>", "unix_line_discard");
	bind_notation(into, "<C-k>", "kill_line");
	bind_notation(into, "<C-a>", "beginning_of_line");
	bind_notation(into, "<C-b>", "backward_char");
	bind_notation(into, "<C-_>", "undo");
	bind_notation(into, "<Left>", "backward_char");
	bind_notation(into, "<Home>", "beginning_of_line");
	// The four forward keys and the two word keys are #140's, and they are the
	// same six in vi_insert: see `bind_accept_by_fallthrough`.
	bind_accept_by_fallthrough(into);
	bind_terminal_keys(into);
	bind_notation(into, "<A-Left>", "backward_word");  // zsh's, `<A-Right>`'s other half

	// The emacs side of the ONE kill store (#99 answer 3): `C-y` reads what a
	// kill wrote, which is the same table vi's `p` reads.
	bind_notation(into, "<C-y>", "yank");

	// #253: zsh's emacs keymap binds the arrows AND `^P`/`^N` to
	// `up-line-or-history` / `down-line-or-history` (verified against zsh 5.9's
	// `bindkey -M emacs`); fish binds `ctrl-p`/`ctrl-n` to the same pair.
	// The ARROWS are lesh's own since #374 (owner, 2026-12-20): with text
	// typed they search for it, prefix matches first, then substring ones.
	bind_notation(into, "<Up>", "up_line_or_search");
	bind_notation(into, "<Down>", "down_line_or_search");
	bind_notation(into, "<C-p>", "up_line_or_history");
	bind_notation(into, "<C-n>", "down_line_or_history");
	// #251: Ctrl-R opens the history picker - zsh 5.9's emacs `^R` is
	// `history-incremental-search-backward`, fish 4.9's `ctrl-r` is
	// `history-pager`. EMACS ONLY: zsh's `viins` `^R` is `redisplay` and fish's
	// vi insert mode leaves `ctrl-r` unbound (both checked over a pty), and vi
	// command mode's `<C-r>` is `redo` in all three.
	bind_notation(into, "<C-r>", "history_search");
	// #270: Escape dismisses an overlay box. A bare Escape had no emacs binding;
	// Alt-x arrives from the decoder as a modified key, not as Escape then x, so
	// the meta prefix is untouched.
	bind_notation(into, "<Esc>", "dismiss_overlay");
	// #374: the keys zsh 5.9's emacs keymap and fish 4 both give these, none of
	// which had a lesh binding. `<A-f>` stays #140's accept-or-forward-word;
	// `<A-b>` is its backward half. `<C-x><C-e>` and `<A-e>` reach
	// `edit_command_line`, which needs a shell and is bound by the session.
	bind_notation(into, "<Del>", "delete_char");
	bind_notation(into, "<A-b>", "backward_word");
	bind_notation(into, "<A-d>", "kill_word");
	bind_notation(into, "<C-l>", "clear_screen");
	bind_notation(into, "<C-t>", "transpose_chars");
	bind_notation(into, "<A-c>", "capitalize_word");
	bind_notation(into, "<A-u>", "up_case_word");
	bind_notation(into, "<A-l>", "down_case_word");
	bind_notation(into, "<A-q>", "push_line");
	// zsh's `digit-argument`: a count for the next key (#488).
	static constexpr std::string_view counts[] = {"<A-0>", "<A-1>", "<A-2>", "<A-3>", "<A-4>",
	                                              "<A-5>", "<A-6>", "<A-7>", "<A-8>", "<A-9>"};
	for (const std::string_view one : counts)
		bind_notation(into, one, "vi_digit_argument");
}

// --- vi_insert ---------------------------------------------------------
//
// The editing keys that work the same in every mode, plus F-40's indicator,
// plus the one key that makes it a mode: Escape back to command.
void fill_vi_insert(keymap& into) {
	into.indicator = "INSERT";
	bind_notation(into, "<BS>", "delete_backward_char");
	bind_notation(into, "<C-h>", "delete_backward_char");
	bind_notation(into, "<BSKey>", "delete_backward_char");
	bind_notation(into, "<C-w>", "delete_backward_word");
	// #207: zsh's compiled-in `viins` keymap binds `^U` to `vi-kill-line`
	// (verified against zsh 5.9's `bindkey -v; bindkey -M viins`) - the same
	// unix-line-discard `C-w`'s neighbour is in emacs. `^K` and `^Y` are
	// `self-insert` there, so neither joins this map: vi tradition reaches
	// them through command mode's `D`/`dd` and `p`, not through insert-mode
	// keys of their own.
	bind_notation(into, "<C-u>", "unix_line_discard");
	bind_notation(into, "<Left>", "backward_char");
	bind_notation(into, "<Home>", "beginning_of_line");
	bind_notation(into, "<Esc>", "vi_command_mode");
	// #253: zsh's `viins` binds the arrows to `up-line-or-history` too.
	bind_notation(into, "<Up>", "up_line_or_search");
	bind_notation(into, "<Down>", "down_line_or_search");
	// #374: Delete deletes forward, and zsh's `viins` binds `^L` to
	// `clear-screen` as its emacs map does. The Alt keys stay emacs's: in
	// insert mode a quick Escape-then-letter is a vi command.
	bind_notation(into, "<Del>", "delete_char");
	bind_notation(into, "<C-l>", "clear_screen");
	// The same six as emacs (#140: "same four, same two"). Insert mode is where
	// a suggestion is being typed into, so it is the mode the table matters most
	// in - and the four emacs keys are what a vi user's fingers reach for there
	// anyway, which is why zsh's `viins` carries them too.
	bind_accept_by_fallthrough(into);
	bind_terminal_keys(into);
}

// --- vi_command: the repertoire (#99, #119, spec §6.5) ------------------
//
// Opaque is what makes command mode command mode. The `self_insert` floor is
// the bottom of the stack, and a mode where an unbound `z` types a `z` is not
// vi - so the map that must swallow unbound printables says exactly that,
// through the same flag the completion pager uses, with no default action to
// catch them.
void fill_vi_command(keymap& into) {
	into.indicator = "NORMAL";
	into.opaque = true;
	bind_vi_motions(into);
	bind_notation(into, "0", "vi_digit_or_line_start");
	bind_notation(into, "1", "vi_digit_argument");
	bind_notation(into, "2", "vi_digit_argument");
	bind_notation(into, "3", "vi_digit_argument");
	bind_notation(into, "4", "vi_digit_argument");
	bind_notation(into, "5", "vi_digit_argument");
	bind_notation(into, "6", "vi_digit_argument");
	bind_notation(into, "7", "vi_digit_argument");
	bind_notation(into, "8", "vi_digit_argument");
	bind_notation(into, "9", "vi_digit_argument");
	bind_notation(into, "d", "vi_delete_operator");
	bind_notation(into, "c", "vi_change_operator");
	bind_notation(into, "y", "vi_yank_operator");
	bind_notation(into, "x", "vi_delete_char");
	bind_notation(into, "X", "vi_backward_delete_char");
	bind_notation(into, "s", "vi_substitute_char");
	bind_notation(into, "r", "vi_replace_char");
	bind_notation(into, "~", "vi_toggle_case");
	bind_notation(into, "D", "vi_delete_to_line_end");
	bind_notation(into, "C", "vi_change_to_line_end");
	bind_notation(into, "Y", "vi_yank_line");
	bind_notation(into, "p", "vi_put_after");
	bind_notation(into, "P", "vi_put_before");
	bind_notation(into, "i", "vi_insert_mode");
	bind_notation(into, "I", "vi_insert_at_line_start");
	bind_notation(into, "a", "vi_append");
	bind_notation(into, "A", "vi_append_at_line_end");
	bind_notation(into, "o", "vi_open_below");
	bind_notation(into, "O", "vi_open_above");
	bind_notation(into, "v", "vi_visual_mode");
	bind_notation(into, ".", "vi_repeat");
	bind_notation(into, "<Esc>", "vi_normal_reset");
	bind_notation(into, "u", "undo");
	bind_notation(into, "<C-r>", "redo");
	bind_notation(into, "<Home>", "beginning_of_line");
	bind_notation(into, "<End>", "end_of_line");
	// #374: zsh's `vicmd` `^L` is `clear-screen` too.
	bind_notation(into, "<C-l>", "clear_screen");

	// #140's vi row, and it is deliberately the SHORT one: the two partial
	// accepts zsh-autosuggestions binds, and no whole-line accept at all.
	// Command mode is where you go to edit what is already there, not to take
	// more of a suggestion; `$` and `l` stay pure motions for that reason and
	// because vi's own `d$` must keep meaning what it means.
	//
	// AFTER `bind_vi_motions`, which bound these two to their motions a moment
	// ago - binding replaces, so this is the one keymap where `w` and `e` mean
	// the wrapper. `vi_operator_pending` calls the same `bind_vi_motions` and
	// nothing else, so the `w` in `dw` is still `vi_word_next` and cannot
	// accept. That is #140 decision 2's safety, and it is here as a fact about
	// two lines of table rather than as a condition inside an action.
	//
	// `b` is untouched: a suggestion is forward of the cursor, so backward has
	// nothing to accept.
	bind_notation(into, "w", "accept_suggestion_or_word_start_next");
	bind_notation(into, "e", "accept_suggestion_or_word_end_next");

	// #253, the same AFTER-the-motions rebinding: in command mode `k`/`j` and
	// the arrows are zsh's `up-line-or-history` (`bindkey -M vicmd k` in zsh
	// 5.9), so a single-line buffer recalls history. Operator-pending keeps the
	// motions - `dk` deletes two lines, it does not recall one - and visual mode
	// binds them back below, as zsh's `visual` keymap does (`k` is `up-line`).
	// `<C-r>` above stays `redo`: Ctrl-R as history search is #251's, and in
	// zsh's `vicmd` it is `redo` too.
	bind_notation(into, "k", "vi_up_line_or_history");
	bind_notation(into, "j", "vi_down_line_or_history");
	bind_notation(into, "<Up>", "vi_up_line_or_history");
	bind_notation(into, "<Down>", "vi_down_line_or_history");
}

// --- vi_operator_pending: zle's `viopp` ---------------------------------
//
// OPAQUE, and that is the decision worth naming. Non-opaque would have let
// the motions fall through to vi_command for free - and would have let `p`
// and `i` fall through with them, so `dp` would paste and `di` would enter
// insert mode with a delete still pending. A map that is the whole vocabulary
// of what may follow an operator is what vi means by operator-pending, and it
// costs one call to the shared motion table.
void fill_vi_operator_pending(keymap& into) {
	into.indicator = "PENDING";
	into.opaque = true;
	// What is no motion ends the operator, as in zle, and the keys behind it are
	// commands again.
	into.default_action = "vi_operator_abort";
	into.default_ends_sequences = true;
	bind_vi_motions(into);
	bind_vi_objects(into);
	bind_notation(into, "0", "vi_digit_or_line_start");
	bind_notation(into, "1", "vi_digit_argument");
	bind_notation(into, "2", "vi_digit_argument");
	bind_notation(into, "3", "vi_digit_argument");
	bind_notation(into, "4", "vi_digit_argument");
	bind_notation(into, "5", "vi_digit_argument");
	bind_notation(into, "6", "vi_digit_argument");
	bind_notation(into, "7", "vi_digit_argument");
	bind_notation(into, "8", "vi_digit_argument");
	bind_notation(into, "9", "vi_digit_argument");
	// The doubled forms. All three name one action, which refuses a mismatched
	// pair - `dc` is not `dd`, and vi says so.
	bind_notation(into, "d", "vi_line_object");
	bind_notation(into, "c", "vi_line_object");
	bind_notation(into, "y", "vi_line_object");
	bind_notation(into, "<Esc>", "vi_operator_abort");
}

// --- vi_visual ----------------------------------------------------------
//
// NOT opaque: the motions below it in vi_command move the head, and a
// selection whose head is the cursor follows for free (#96). What is bound
// here is only what visual mode means DIFFERENTLY - the verbs, which act on
// the region instead of starting an operator, and `o`, which flips it.
void fill_vi_visual(keymap& into) {
	into.indicator = "VISUAL";
	into.default_action = "vi_operator_abort";  // nothing, with no operator
	into.default_ends_sequences = true;
	bind_vi_objects(into);
	bind_notation(into, "d", "vi_visual_delete");
	bind_notation(into, "x", "vi_visual_delete");
	bind_notation(into, "c", "vi_visual_change");
	bind_notation(into, "s", "vi_visual_change");
	bind_notation(into, "y", "vi_visual_yank");
	bind_notation(into, "o", "vi_visual_swap_ends");
	bind_notation(into, "v", "vi_visual_exit");
	bind_notation(into, "<Esc>", "vi_visual_exit");
	// #253: command mode's `k`/`j` recall history now, and a selection is not a
	// thing to recall over - zsh's `visual` keymap binds all four to
	// `up-line`/`down-line`.
	bind_notation(into, "k", "vi_line_up");
	bind_notation(into, "j", "vi_line_down");
	bind_notation(into, "<Up>", "vi_line_up");
	bind_notation(into, "<Down>", "vi_line_down");
}

// --- The two one-shot maps ----------------------------------------------
//
// `f`, `F`, `t`, `T` and `r` all need the NEXT key as an argument rather than
// as a binding, and #117 already built the shape for it: an opaque keymap
// whose default action catches whatever arrives. No second input mode, no
// "read a character" call anywhere - the same machinery the completion pager
// uses to route unbound printables into the buffer (#230).
void fill_vi_find_char(keymap& into) {
	into.opaque = true;
	into.default_action = "vi_find_char_target";
}

void fill_vi_replace_char(keymap& into) {
	into.opaque = true;
	into.default_action = "vi_replace_char_with";
}

// --- pager: the map #117 was shaped for (#138; #230 retired F-29) --------
//
// OPAQUE WITH A DEFAULT ACTION, which is the whole of the pager's dispatch -
// #117 decision 4 promised "the pager needs zero special dispatch" and this
// still cashes it. What the default DOES reversed in #230: F-29 routed a
// printable to an invisible side-channel filter, so the menu narrowed while
// the input line and the buffer silently read something else until an
// accept. Now `pager_self_insert` puts the character IN THE BUFFER through
// the ordinary `self_insert` and re-runs completion, so the menu narrows
// because the token grew - what you type is in your buffer, which both
// reference shells agree on (fish inserts and re-runs; zsh's `menu-select`
// ends menu selection on a self-insert). Opaque STAYS: the floor would type
// the character but nothing would re-run the completer.
// Behind a name that stands in the line (`pager_state::written`) a character
// keeps it and closes the list, as in both.
//
// EVERY OTHER KEY ENDS THE LIST (#492, `yields`) and does what it does without
// one, as in zsh and fish: Ctrl-U clears the line, Ctrl-X Ctrl-E edits it, and a
// printable the user bound runs what it is bound to.
//
// NO INDICATOR, deliberately. F-40's indicator reads the topmost keymap that
// declares one, and a pager is a thing you can SEE - it is on the screen
// under the line. Declaring one would blank VISUAL while a pager was open
// over visual mode, which is the case keymap.h's note about this map names.
void fill_pager(keymap& into) {
	into.opaque = true;
	into.yields = true;
	into.default_action = "pager_self_insert";
	// Tab cycles, which is what Tab has meant in a menu since tcsh. `<S-Tab>`
	// parses today and the decoder does not read CSI Z yet (keymap.h says so);
	// binding it is the notation and the decoder growing into each other.
	bind_notation(into, "<Tab>", "pager_next");
	bind_notation(into, "<S-Tab>", "pager_previous");
	// Left and Right walk the row, Up and Down walk the column. The grid is
	// row-major - candidates fill across then down - so a row step is the grid's
	// width, which is a question about the terminal that `lesh_pager_move`'s
	// axis argument asks the editor rather than guessing here.
	bind_notation(into, "<Right>", "pager_next");
	bind_notation(into, "<Left>", "pager_previous");
	bind_notation(into, "<Down>", "pager_next_row");
	bind_notation(into, "<Up>", "pager_previous_row");
	// Enter accepts, and BOTH spellings of it, for the reason `ui/session.cpp`'s
	// `bind_line_keys` gives: the key sends U+000D and a raw-mode terminal may
	// hand back either. This is not F-35's question - there is no line to decide
	// about, only a candidate to take - so binding it here answers nothing
	// quietly.
	bind_notation(into, "<C-m>", "pager_accept");
	bind_notation(into, "<C-j>", "pager_accept");
	bind_notation(into, "<Esc>", "pager_close");
	bind_notation(into, "<C-g>", "pager_close");
	// nvim-cmp's confirm (#381): Ctrl-Y takes the highlighted row whatever Enter
	// would do. Its abort, Ctrl-E, is not here: that key ends the list like any
	// other and goes to the end of the line, as in zsh and fish (#492).
	bind_notation(into, "<C-y>", "pager_confirm");
	// Three spellings of Backspace, the same three every other default table
	// carries. An ordinary buffer backspace plus the re-run since #230 - the
	// filter-drop it used to mean went with the filter.
	bind_notation(into, "<BS>", "pager_backspace");
	bind_notation(into, "<C-h>", "pager_backspace");
	bind_notation(into, "<BSKey>", "pager_backspace");
}

// --- pager_auto: the popup that opened by itself (#453) -------------------
//
// NOT OPAQUE, which is the whole difference. The user is typing a line and
// has asked for nothing, so Enter, Up, Right and every printable must mean
// what they mean with no popup on the screen. The first four enter it or close
// it; entering swaps this layer for `pager` above. The slash is typed as ever,
// but for one behind a folder whose slash lesh has just written.
void fill_pager_auto(keymap& into) {
	bind_notation(into, "<Tab>", "pager_next");
	bind_notation(into, "<S-Tab>", "pager_previous");
	bind_notation(into, "<Down>", "pager_next_row");
	bind_notation(into, "<Esc>", "popup_dismiss");
	bind_notation(into, "/", "pager_self_insert");
}

// --- picker: Ctrl-R's list (#251) -----------------------------------------
//
// THE PAGER'S SHAPE: opaque, with a default action that types. What it types
// INTO is the difference - the picker's own query line, never the buffer, so
// a key this map does not bind is swallowed here and the line the picker
// opened over is exactly as it was when Esc closes it.
//
// The owner's keys: Enter RUNS the selection (atuin's `enter_accept`), Tab
// and Right put it on the line to edit, Esc and Ctrl-G cancel, Ctrl-R again
// cycles the filter. Up/Down and Ctrl-P/Ctrl-N move the selection. The rest
// is the editing a one-line query wants, emacs-spelled.
void fill_picker(keymap& into) {
	into.opaque = true;
	into.default_action = "picker_self_insert";
	bind_notation(into, "<C-m>", "picker_accept_line");
	bind_notation(into, "<C-j>", "picker_accept_line");
	bind_notation(into, "<Tab>", "picker_accept");
	bind_notation(into, "<Right>", "picker_accept");
	bind_notation(into, "<Esc>", "picker_cancel");
	bind_notation(into, "<C-g>", "picker_cancel");
	bind_notation(into, "<C-r>", "picker_cycle_filter");
	bind_notation(into, "<Up>", "picker_previous");
	bind_notation(into, "<C-p>", "picker_previous");
	bind_notation(into, "<Down>", "picker_next");
	bind_notation(into, "<C-n>", "picker_next");
	bind_notation(into, "<PageUp>", "picker_previous_page");
	bind_notation(into, "<PageDown>", "picker_next_page");
	bind_notation(into, "<BS>", "picker_backward_delete_char");
	bind_notation(into, "<C-h>", "picker_backward_delete_char");
	bind_notation(into, "<BSKey>", "picker_backward_delete_char");
	bind_notation(into, "<Del>", "picker_delete_char");
	bind_notation(into, "<C-d>", "picker_delete_char");
	bind_notation(into, "<C-w>", "picker_backward_kill_word");
	bind_notation(into, "<C-u>", "picker_kill_to_start");
	bind_notation(into, "<C-k>", "picker_kill_to_end");
	bind_notation(into, "<Left>", "picker_backward_char");
	bind_notation(into, "<C-b>", "picker_backward_char");
	bind_notation(into, "<C-f>", "picker_forward_char");
	bind_notation(into, "<Home>", "picker_beginning_of_line");
	bind_notation(into, "<C-a>", "picker_beginning_of_line");
	bind_notation(into, "<End>", "picker_end_of_line");
	bind_notation(into, "<C-e>", "picker_end_of_line");
}

// --- history: Ctrl-R's panel (ADR-0023 step 4, #381) ----------------------
//
// A COPY of `picker`, made here, so the history panel starts with every
// key Ctrl-R had and a binding added to it later does not reach `zi`,
// which keeps `picker`.
void fill_history(keymap& into) {
	fill_picker(into);
	// ADR-0023 step 5: Ctrl-O shows the next view (Search, Inspect), and
	// Alt-1..9 take the numbered row (B12) - only in this layer, so only
	// while the panel is focused, and a set without numbers refuses them.
	bind_notation(into, "<C-o>", "panel_view_next");
	constexpr std::string_view digits[] = {"<M-1>", "<M-2>", "<M-3>", "<M-4>", "<M-5>",
	                                       "<M-6>", "<M-7>", "<M-8>", "<M-9>"};
	for (const std::string_view one : digits)
		bind_notation(into, one, "panel_pick");
}

} // namespace

void keymap_registry::install_defaults() {
	struct one {
		std::string_view name;
		void (*fill)(keymap& into);
	};
	static constexpr one defaults[] = {
		{emacs, fill_emacs},
		{vi_insert, fill_vi_insert},
		{vi_command, fill_vi_command},
		{vi_operator_pending, fill_vi_operator_pending},
		{vi_visual, fill_vi_visual},
		{vi_find_char, fill_vi_find_char},
		{vi_replace_char, fill_vi_replace_char},
		{pager, fill_pager},
		{pager_auto, fill_pager_auto},
		{picker, fill_picker},
		{history, fill_history},
	};
	for (const one& map : defaults)
		_maps.insert_or_assign(map.name, slot{{}, map.fill, true});
}

// ---------------------------------------------------------------------------
// editing_context
// ---------------------------------------------------------------------------

editing_context::editing_context() {
	_actions.keymaps = &_keymaps;
	register_builtin_actions(_actions);
	// The vi repertoire, registered through the same ABI and by the same rule
	// (#119). Its context is a member above, which is what gives the userdata
	// pointer in every one of those registrations an owner (ADR-0007).
	register_vi_actions(_actions, _vi.get());
	// The pager's actions (#138), through the same ABI and by the same rule.
	// Registered with a null context because they have none to need: everything
	// the pager remembers is editor state, which the handle reaches.
	register_pager_actions(_actions);
	// The panel actions (ADR-0023), the same rule.
	register_panel_actions(_actions);
	_keymaps.install_defaults();
	// The built-in picker panels (ADR-0023 step 4), after the keymaps they name.
	install_builtin_panels(_actions);
}

editing_context& context_handle::make() {
	release();
	_context = tl::make<editing_context>();
	_owned = true;
	return *_context;
}

void context_handle::release() noexcept {
	if (_owned) {
		tl::destroy(_context);
	}
	_context = nullptr;
	_owned = false;
}

editing_context& context_of(state& current) {
	if (!current.context)
		return current.context.make();
	return *current.context;
}

// ---------------------------------------------------------------------------
// Resolution
// ---------------------------------------------------------------------------

bool is_self_inserting(const key_event& key) noexcept {
	if (key.named)
		return false;
	// Alt-a is not the character `a`, and Ctrl-A already IS a character - U+0001 -
	// which is below the floor rather than on it.
	if (key.modifiers.alt || key.modifiers.ctrl)
		return false;
	return key.codepoint >= 0x20 && key.codepoint != delete_character;
}

key_event legacy_spelling(const key_event& key) noexcept {
	if (key.named)
		return key;
	return key_event::of(key.codepoint, key_modifiers{.alt = key.modifiers.alt});
}

namespace {

// `CSI` + the key's number, or nothing for the vestigial 1 of an unmodified
// letter form, + `; m` when modified + the final byte.
void append_csi_key(unsigned number, unsigned modifier, char final_byte, tl::small_string& out) {
	out.append("\x1b[");
	if (number != 1 || modifier > 1 || final_byte == '~')
		out += tl::decimal{number};
	if (modifier > 1) {
		out.push_back(';');
		out += tl::decimal{modifier};
	}
	out.push_back(final_byte);
}

} // namespace

bool append_legacy_bytes(const key_event& key, tl::small_string& out) {
	const key_modifiers mods = key.modifiers;
	if (key.named) {
		if (key.key == named_key::backspace) {
			// The BS key: one byte, Alt as its ESC prefix, the rest unspellable.
			if (mods.alt)
				out.push_back('\x1b');
			out.push_back('\x08');
			return true;
		}
		// xterm's parameter, one more than the bit-set the decoder reads.
		const unsigned modifier = 1 + (mods.shift ? 1u : 0u) + (mods.alt ? 2u : 0u)
		                          + (mods.ctrl ? 4u : 0u);
		char final_byte = '~';
		unsigned number = 1;
		switch (key.key) {
		case named_key::backspace: break;   // answered above
		case named_key::up: final_byte = 'A'; break;
		case named_key::down: final_byte = 'B'; break;
		case named_key::right: final_byte = 'C'; break;
		case named_key::left: final_byte = 'D'; break;
		case named_key::home: final_byte = 'H'; break;
		case named_key::end: final_byte = 'F'; break;
		case named_key::f1: final_byte = 'P'; break;
		case named_key::f2: final_byte = 'Q'; break;
		case named_key::f3: final_byte = 'R'; break;
		case named_key::f4: final_byte = 'S'; break;
		case named_key::insert: number = 2; break;
		case named_key::delete_forward: number = 3; break;
		case named_key::page_up: number = 5; break;
		case named_key::page_down: number = 6; break;
		case named_key::f5: number = 15; break;
		case named_key::f6: number = 17; break;
		case named_key::f7: number = 18; break;
		case named_key::f8: number = 19; break;
		case named_key::f9: number = 20; break;
		case named_key::f10: number = 21; break;
		case named_key::f11: number = 23; break;
		case named_key::f12: number = 24; break;
		}
		if (modifier == 1 && final_byte >= 'P' && final_byte <= 'S') {
			out.append("\x1bO");
			out.push_back(final_byte);
		} else {
			append_csi_key(number, modifier, final_byte, out);
		}
		return true;
	}

	if (key.codepoint > 0x10FFFF || (key.codepoint >= 0xD800 && key.codepoint <= 0xDFFF))
		return false;
	if (key.codepoint == 0x09 && mods.shift && !mods.ctrl) {
		if (mods.alt)
			out.push_back('\x1b');
		out.append("\x1b[Z");
		return true;
	}
	const key_event folded = legacy_spelling(key);
	if (folded.modifiers.alt)
		out.push_back('\x1b');
	encode_utf8(folded.codepoint, out);
	return true;
}

namespace {

// What one walk of the stack found. Shared by the two resolutions below, which
// differ in exactly one thing: whether a longer binding may still arrive.
struct found {
	const tl::small_string* exact = nullptr;
	const tl::small_string* by_class = nullptr;
	const tl::small_string* fallback = nullptr;
	bool ends_sequences = false;  // the fallback's keymap says so
	bool prefix = false;
	bool floored = true;
	bool leaves = false;          // found below a map that yields, or nowhere
};

// The candidate with its last key rewritten as that key's class, into `room`;
// empty when the last key has no class or the candidate is too long to copy.
// On the stack, so a keystroke builds it without the heap.
constexpr std::size_t class_room = encoded_key_size * 8;

std::string_view class_candidate(std::string_view candidate, char (&room)[class_room]) {
	if (candidate.size() < encoded_key_size || candidate.size() > class_room)
		return {};
	std::size_t at = candidate.size() - encoded_key_size;
	key_event last;
	if (!decode_key(candidate, at, last))
		return {};
	const std::uint32_t which = key_class_of(last);
	if (which == 0 || last.modifiers.ctrl || last.modifiers.shift)
		return {};
	const std::size_t head = candidate.size() - encoded_key_size;
	std::copy(candidate.begin(), candidate.begin() + static_cast<std::ptrdiff_t>(head), room);
	char* const tail = room + head;
	tail[0] = kind_class;
	tail[1] = static_cast<char>(modifier_bits(last.modifiers));
	tail[2] = 0;
	tail[3] = 0;
	tail[4] = static_cast<char>((which >> 8) & 0xFF);
	tail[5] = static_cast<char>(which & 0xFF);
	return {room, candidate.size()};
}

found walk_stack(const keymap_registry& maps, const keymap_stack& stack,
                 std::string_view candidate) {
	found seen;
	char room[class_room];
	std::string_view classed;
	bool classed_built = false;
	for (std::size_t depth = stack.layers.size(); depth-- > 0;) {
		const keymap* map = maps.find(stack.layers[depth]);
		if (map == nullptr)
			continue;   // a stack naming a keymap `bind` deleted: skipped, not fatal
		if (seen.exact == nullptr)
			seen.exact = map->action_for(candidate);
		// A CLASS ENTRY (#259) answers only where no exact one did, and costs a
		// keymap that has none one flag test.
		if (seen.exact == nullptr && seen.by_class == nullptr && map->has_classes) {
			if (!classed_built) {
				classed = class_candidate(candidate, room);
				classed_built = true;
			}
			if (!classed.empty())
				seen.by_class = map->action_for(classed);
		}
		if (!seen.prefix)
			seen.prefix = map->has_longer(candidate);
		if (seen.fallback == nullptr && !map->default_action.empty()) {
			seen.fallback = &map->default_action;
			seen.ends_sequences = map->default_ends_sequences;
		}
		// What a sequence of this map begins with is not a key of a map below.
		if (map->default_ends_sequences && seen.exact == nullptr && seen.prefix)
			break;
		// What a list binds, or begins, is the list's alone: a user's `<Esc><Esc>`
		// must not make its Escape wait.
		if (map->yields && seen.exact == nullptr && seen.by_class == nullptr && !seen.prefix) {
			seen.leaves = true;
			seen.floored = false;
			continue;
		}
		if (map->opaque) {
			// Nothing below is consulted, and that includes the floor: the floor
			// is conceptually the bottom of the stack, and a keymap that stops
			// lookup stops it too. This is what lets vi command mode swallow an
			// unbound printable and the pager route one through its own default.
			seen.floored = false;
			break;
		}
	}
	return seen;
}

// What to do once no longer binding can arrive.
//
// The default action and the floor both apply to a LONE key and deliberately
// not to a sequence. An abandoned `<C-x>q` is a mistake, and typing the `q` out
// of it - into the buffer, over a pager or not - is the wrong recovery from one.
// zle's answer, not vim's: vim replays an unmatched prefix as literal input,
// which needs dispatch to re-enter itself, and zsh is the lineage F-11 names.
resolution settle(const found& seen, std::string_view candidate, bool printable) {
	if (seen.leaves) [[unlikely]] {
		const tl::small_string* const bound = seen.exact != nullptr ? seen.exact : seen.by_class;
		if (printable && seen.fallback != nullptr && candidate.size() == encoded_key_size
		    && (bound == nullptr || *bound == "self_insert"))
			return resolution{resolution::kind::dispatch, *seen.fallback, true};
		if (bound == nullptr)
			return resolution{resolution::kind::unbound, {}, false, true};
		return resolution{resolution::kind::dispatch, *bound, false, true};
	}
	if (seen.exact != nullptr)
		return resolution{resolution::kind::dispatch, *seen.exact};
	if (seen.by_class != nullptr)
		return resolution{resolution::kind::dispatch, *seen.by_class};
	if (seen.ends_sequences)
		return seen.prefix ? resolution{} : resolution{resolution::kind::dispatch, *seen.fallback, true};
	if (candidate.size() != encoded_key_size)
		return resolution{};
	if (seen.fallback != nullptr)
		return resolution{resolution::kind::dispatch, *seen.fallback, true};
	if (seen.floored && printable)
		return resolution{resolution::kind::dispatch, tl::small_string("self_insert")};
	return resolution{};
}

} // namespace

resolution resolve_keys(const keymap_registry& maps, const keymap_stack& stack,
                        std::string_view candidate, bool printable) {
	const found seen = walk_stack(maps, stack, candidate);
	// A prefix beats an exact match, which is what "resolves to the LONGEST exact
	// match" means: `<C-x>` bound and `<C-x><C-e>` bound too must wait to find out
	// which the user meant.
	if (seen.prefix)
		return resolution{resolution::kind::hold, {}};
	return settle(seen, candidate, printable);
}

resolution resolve_expired_keys(const keymap_registry& maps, const keymap_stack& stack,
                                std::string_view held) {
	// The same settlement, with the prefix question answered by the clock instead
	// of by the table: nothing longer can arrive now. So a lone printable held
	// only because something longer WAS bound types itself after the timeout,
	// which is what zle does and what makes `bind gg ...` survivable for anyone
	// who wanted to type a single `g`.
	bool printable = false;
	if (held.size() == encoded_key_size) {
		std::size_t at = 0;
		key_event key;
		if (decode_key(held, at, key))
			printable = is_self_inserting(key);
	}
	return settle(walk_stack(maps, stack, held), held, printable);
}

std::string_view indicator_of(const keymap_registry& maps, const keymap_stack& stack) noexcept {
	for (std::size_t depth = stack.layers.size(); depth-- > 0;) {
		const keymap* map = maps.find(stack.layers[depth]);
		if (map != nullptr && !map->indicator.empty())
			return map->indicator;
	}
	return {};
}

} // namespace lesh::leshper
