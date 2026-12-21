#include "leshper/chrome_setting.h"

namespace lesh::leshper {

namespace {

constexpr std::size_t most_glyph_bytes = 16;

bool glyph_ok(std::string_view glyph) noexcept {
	if (glyph.size() > most_glyph_bytes)
		return false;
	for (const char c : glyph)
		if (static_cast<unsigned char>(c) <= 0x20 || c == 0x7F || c == ',')
			return false;
	return true;
}

bool ascii(std::string_view text) noexcept {
	for (const char c : text)
		if (static_cast<unsigned char>(c) >= 0x80)
			return false;
	return true;
}

bool border_named(std::string_view name, border_style& out) noexcept {
	if (name == "none") out = border_style::none;
	else if (name == "single") out = border_style::single;
	else if (name == "rounded") out = border_style::rounded;
	else if (name == "double") out = border_style::double_line;
	else if (name == "heavy") out = border_style::heavy;
	else return false;
	return true;
}

bool align_named(std::string_view name, panel_align& out) noexcept {
	if (name == "left") out = panel_align::left;
	else if (name == "center") out = panel_align::center;
	else if (name == "right") out = panel_align::right;
	else return false;
	return true;
}

// `text` split on `,` into at most `most` parts; the count, or `most + 1`
// when there are more.
std::size_t split_commas(std::string_view text, std::string_view* parts, std::size_t most) noexcept {
	std::size_t n = 0;
	std::size_t at = 0;
	for (;;) {
		const std::size_t comma = text.find(',', at);
		if (n == most)
			return most + 1;
		parts[n++] = text.substr(at, comma == std::string_view::npos ? text.size() - at : comma - at);
		if (comma == std::string_view::npos)
			return n;
		at = comma + 1;
	}
}

bool padding_of(std::string_view value, std::array<std::uint8_t, 4>& out) noexcept {
	std::array<std::string_view, 4> parts{};
	const std::size_t n = split_commas(value, parts.data(), 4);
	if (n != 1 && n != 4)
		return false;
	for (std::size_t i = 0; i < n; ++i)
		if (parts[i].size() != 1 || parts[i][0] < '0' || parts[i][0] > '9')
			return false;
	for (std::size_t i = 0; i < 4; ++i)
		out[i] = static_cast<std::uint8_t>(parts[n == 1 ? 0 : i][0] - '0');
	return true;
}

// One word, validated; `apply` writes it when non-null.
struct word_sink {
	panel_chrome_override* over = nullptr;
	std::array<std::array<char, most_glyph_bytes>, 11>* bytes = nullptr;

	// A glyph into slot `slot`, as a pair whose ASCII half is itself when it
	// is ASCII and `fallback` otherwise.
	glyph_pair keep(std::size_t slot, std::string_view glyph, std::string_view fallback) const noexcept {
		std::array<char, most_glyph_bytes>& into = (*bytes)[slot];
		for (std::size_t i = 0; i < glyph.size(); ++i)
			into[i] = glyph[i];
		const std::string_view kept{into.data(), glyph.size()};
		return {kept, ascii(kept) ? kept : fallback};
	}
};

std::string_view check_word(std::string_view word, const word_sink& sink) noexcept {
	const std::size_t eq = word.find('=');
	if (eq == std::string_view::npos)
		return "expected key=value";
	const std::string_view key = word.substr(0, eq);
	const std::string_view value = word.substr(eq + 1);
	panel_chrome_override* const over = sink.over;
	if (key == "border") {
		border_style named;
		if (border_named(value, named)) {
			if (over != nullptr) {
				over->set |= panel_chrome_override::border;
				over->values.border = named;
			}
			return {};
		}
		std::array<std::string_view, 8> glyphs{};
		if (split_commas(value, glyphs.data(), 8) != 8)
			return "border: a style name or eight glyphs";
		for (const std::string_view one : glyphs)
			if (one.empty() || !glyph_ok(one))
				return "border: a glyph is empty, too long or has a space";
		if (over != nullptr) {
			const border_glyphs& base = border_glyphs_of(border_style::single);
			border_glyphs made = base;
			glyph_pair* const slots[8] = {&made.top_left, &made.top, &made.top_right, &made.left,
			                              &made.right, &made.bottom_left, &made.bottom, &made.bottom_right};
			for (std::size_t i = 0; i < 8; ++i)
				*slots[i] = sink.keep(i, glyphs[i], slots[i]->ascii);
			over->set |= panel_chrome_override::border;
			over->values.border = border_style::custom;
			over->values.custom = made;
		}
		return {};
	}
	if (key == "padding") {
		std::array<std::uint8_t, 4> padding{};
		if (!padding_of(value, padding))
			return "padding: one digit, or four separated by commas";
		if (over != nullptr) {
			over->set |= panel_chrome_override::padding;
			over->values.padding = padding;
		}
		return {};
	}
	if (key == "shadow") {
		if (value != "on" && value != "off")
			return "shadow: on or off";
		if (over != nullptr) {
			over->set |= panel_chrome_override::shadow;
			over->values.shadow = value == "on";
		}
		return {};
	}
	if (key == "marker" || key == "track" || key == "thumb") {
		if (!glyph_ok(value) || (key != "marker" && value.empty()))
			return "a glyph is at most 16 bytes with no space, comma or control byte";
		if (over != nullptr) {
			if (key == "marker") {
				over->set |= panel_chrome_override::marker;
				over->values.marker = value.empty() ? glyph_pair{} : sink.keep(8, value, ">");
			} else if (key == "track") {
				over->set |= panel_chrome_override::scrollbar_glyphs;
				over->values.track = sink.keep(9, value, "|");
			} else {
				over->set |= panel_chrome_override::scrollbar_glyphs;
				over->values.thumb = sink.keep(10, value, "#");
			}
		}
		return {};
	}
	if (key == "title_align" || key == "footer_align") {
		panel_align align;
		if (!align_named(value, align))
			return "an alignment is left, center or right";
		if (over != nullptr) {
			if (key == "title_align") {
				over->set |= panel_chrome_override::title_align;
				over->values.title_align = align;
			} else {
				over->set |= panel_chrome_override::footer_align;
				over->values.footer_align = align;
			}
		}
		return {};
	}
	return "unknown key (border, padding, shadow, marker, track, thumb, title_align, footer_align)";
}

template <typename F>
bool each_word(std::string_view text, F&& visit) noexcept {
	std::size_t at = 0;
	while (at < text.size()) {
		if (text[at] == ' ') {
			++at;
			continue;
		}
		const std::size_t end = std::min(text.find(' ', at), text.size());
		if (!visit(text.substr(at, end - at), at))
			return false;
		at = end;
	}
	return true;
}

} // namespace

bool check_chrome_setting(std::string_view text, chrome_parse_error* error) noexcept {
	return each_word(text, [&](std::string_view word, std::size_t at) {
		const std::string_view why = check_word(word, word_sink{});
		if (why.empty())
			return true;
		if (error != nullptr)
			*error = {at, why};
		return false;
	});
}

bool chrome_setting::assign(std::string_view text) noexcept {
	if (!check_chrome_setting(text))
		return false;
	_over = {};
	const word_sink sink{&_over, &_bytes};
	(void)each_word(text, [&](std::string_view word, std::size_t) {
		(void)check_word(word, sink);
		return true;
	});
	return true;
}

const panel_chrome_override& default_component_chrome(ui_component component) noexcept {
	static const panel_chrome_override none{};
	static const panel_chrome_override popup = [] {
		panel_chrome_override made;
		made.set = panel_chrome_override::border | panel_chrome_override::padding;
		made.values.border = border_style::rounded;
		made.values.padding = {0, 1, 0, 1};
		return made;
	}();
	return component == ui_component::popup ? popup : none;
}

panel_chrome component_chrome(const panel_chrome& base, ui_component component,
                              const panel_chrome_override& global,
                              const panel_chrome_override& user) noexcept {
	return resolve_chrome(resolve_chrome(resolve_chrome(base, default_component_chrome(component)), global),
	                      user);
}

} // namespace lesh::leshper
