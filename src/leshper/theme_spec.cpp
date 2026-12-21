#include "leshper/theme_spec.h"

#include "leshper/blit.h"
#include "leshper/style_grammar.h"
#include "substrate/numeric.h"

namespace lesh::leshper {

namespace {

// The first byte of `text` at paren depth 0 equal to `want`, or npos.
std::size_t find_top(std::string_view text, char want, std::size_t from = 0) noexcept {
	int depth = 0;
	for (std::size_t i = from; i < text.size(); ++i) {
		const char c = text[i];
		if (c == '(')
			++depth;
		else if (c == ')')
			--depth;
		else if (c == want && depth == 0)
			return i;
	}
	return std::string_view::npos;
}

enum class call_op : std::uint8_t { none, darken, lighten, elevate, saturate, desaturate, mix, alpha };

call_op op_named(std::string_view name) noexcept {
	if (name == "darken") return call_op::darken;
	if (name == "lighten") return call_op::lighten;
	if (name == "elevate") return call_op::elevate;
	if (name == "saturate") return call_op::saturate;
	if (name == "desaturate") return call_op::desaturate;
	if (name == "mix") return call_op::mix;
	if (name == "alpha") return call_op::alpha;
	return call_op::none;
}

// `N`, `N.D`, `.D`, each with an optional `%`: the digits through the one
// numeric parser (substrate/numeric.h), the point and the scale here. A
// leading `-` only where `negative` allows it (`elevate`'s sink).
bool parse_amount(std::string_view text, double& out, bool negative = false) noexcept {
	bool minus = false;
	if (negative && !text.empty() && text.front() == '-') {
		minus = true;
		text.remove_prefix(1);
	}
	bool percent = false;
	if (!text.empty() && text.back() == '%') {
		percent = true;
		text.remove_suffix(1);
	}
	if (text.empty() || text.size() > 12)
		return false;
	const auto limit = static_cast<std::uint64_t>(policy_for(numeric_site::theme_amount).high);
	const std::size_t dot = text.find('.');
	const std::string_view whole_text = text.substr(0, dot);
	const std::string_view fraction_text =
		dot == std::string_view::npos ? std::string_view{} : text.substr(dot + 1);
	const digit_run whole = scan_digits(whole_text, 10, limit);
	const digit_run fraction = scan_digits(fraction_text, 10, limit);
	if (whole.consumed != whole_text.size() || fraction.consumed != fraction_text.size()
	    || whole.consumed + fraction.consumed == 0)
		return false;
	double scale = 1;
	for (std::size_t i = 0; i < fraction.consumed; ++i)
		scale *= 10;
	out = static_cast<double>(whole.value) + static_cast<double>(fraction.value) / scale;
	if (percent)
		out /= 100;
	if (out > 1.0)
		return false;
	if (minus)
		out = -out;
	return true;
}

bool is_role_char(char c) noexcept {
	return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
}

// `<role>.fg` / `<role>.bg`: the role and which side, or false.
bool split_reference(std::string_view src, std::string_view& role, bool& background) noexcept {
	if (src.size() < 4 || src.find('(') != std::string_view::npos)
		return false;
	const std::string_view tail = src.substr(src.size() - 3);
	if (tail != ".fg" && tail != ".bg")
		return false;
	role = src.substr(0, src.size() - 3);
	for (const char c : role)
		if (!is_role_char(c))
			return false;
	background = tail == ".bg";
	return !role.empty() && role.front() != '.' && role.back() != '.';
}

// A call's name and its arguments at depth 0, or false.
struct call_parts {
	call_op op = call_op::none;
	std::array<std::string_view, 3> args{};
	std::size_t count = 0;
};

bool split_call(std::string_view text, call_parts& out) noexcept {
	const std::size_t open = text.find('(');
	if (open == std::string_view::npos || text.empty() || text.back() != ')')
		return false;
	out.op = op_named(text.substr(0, open));
	if (out.op == call_op::none)
		return false;
	const std::string_view inner = text.substr(open + 1, text.size() - open - 2);
	// The parens must balance inside, and close only at the end.
	int depth = 0;
	for (const char c : inner) {
		depth += c == '(' ? 1 : (c == ')' ? -1 : 0);
		if (depth < 0)
			return false;
	}
	if (depth != 0)
		return false;
	std::size_t at = 0;
	out.count = 0;
	for (;;) {
		const std::size_t comma = find_top(inner, ',', at);
		if (out.count == out.args.size())
			return false;
		out.args[out.count++] = inner.substr(at, comma == std::string_view::npos ? inner.size() - at : comma - at);
		if (comma == std::string_view::npos)
			break;
		at = comma + 1;
	}
	const std::size_t want = out.op == call_op::mix || out.op == call_op::alpha ? 3 : 2;
	return out.count == want;
}

bool check_source(std::string_view src, int depth) noexcept;

bool check_call(std::string_view text, int depth) noexcept {
	if (depth > 8)
		return false;
	call_parts call;
	if (!split_call(text, call))
		return false;
	double amount = 0;
	if (!parse_amount(call.args[call.count - 1], amount, call.op == call_op::elevate))
		return false;
	for (std::size_t i = 0; i + 1 < call.count; ++i)
		if (!check_source(call.args[i], depth + 1))
			return false;
	return true;
}

bool check_source(std::string_view src, int depth) noexcept {
	if (src == "fg" || src == "bg")
		return true;
	if (src.find('(') != std::string_view::npos)
		return check_call(src, depth);
	std::string_view role;
	bool background = false;
	if (split_reference(src, role, background))
		return true;
	color ignored;
	return style_grammar_detail::parse_color(src, ignored);
}

// One colour half of an item: a plain colour into `out`, or a call into
// `expr`.
bool parse_half(std::string_view half, color& out, std::string_view& expr) noexcept {
	if (half.find('(') != std::string_view::npos) {
		if (!check_call(half, 0))
			return false;
		expr = half;
		return true;
	}
	if (!style_grammar_detail::parse_color(half, out))
		return false;
	expr = {};
	return true;
}

bool eval_source(std::string_view src, const terminal_colors& term, color_lookup lookup, rgb& out,
                 int depth);

bool eval_call(std::string_view text, const terminal_colors& term, color_lookup lookup, rgb& out,
               int depth) {
	if (depth > 8)
		return false;
	call_parts call;
	if (!split_call(text, call))
		return false;
	double amount = 0;
	if (!parse_amount(call.args[call.count - 1], amount, call.op == call_op::elevate))
		return false;
	rgb a;
	if (!eval_source(call.args[0], term, lookup, a, depth + 1))
		return false;
	switch (call.op) {
	case call_op::darken: out = darken(a, amount); return true;
	case call_op::lighten: out = lighten(a, amount); return true;
	case call_op::elevate: out = elevate(a, amount); return true;
	case call_op::saturate: out = saturate(a, amount); return true;
	case call_op::desaturate: out = desaturate(a, amount); return true;
	case call_op::mix:
	case call_op::alpha: {
		rgb b;
		if (!eval_source(call.args[1], term, lookup, b, depth + 1))
			return false;
		out = call.op == call_op::mix ? mix(a, b, amount) : alpha_over(a, b, amount);
		return true;
	}
	case call_op::none: break;
	}
	return false;
}

bool eval_source(std::string_view src, const terminal_colors& term, color_lookup lookup, rgb& out,
                 int depth) {
	if (src == "fg" || src == "bg")
		return rgb_of(color::of_default(), src == "bg", term, out);
	if (src.find('(') != std::string_view::npos)
		return eval_call(src, term, lookup, out, depth);
	std::string_view role;
	bool background = false;
	if (split_reference(src, role, background)) {
		color c;
		return lookup(role, background, c) && rgb_of(c, background, term, out);
	}
	color c;
	return style_grammar_detail::parse_color(src, c) && rgb_of(c, false, term, out);
}

bool source_reads_palette(std::string_view src, color_lookup lookup, int depth) {
	if (depth > 8 || src == "fg" || src == "bg")
		return false;
	std::string_view role;
	bool background = false;
	if (split_reference(src, role, background)) {
		color c;
		return lookup(role, background, c) && c.kind == color_kind::indexed && c.index < 16;
	}
	call_parts call;
	if (split_call(src, call)) {
		for (std::size_t i = 0; i + 1 < call.count; ++i)
			if (source_reads_palette(call.args[i], lookup, depth + 1))
				return true;
		return false;
	}
	color c;
	return style_grammar_detail::parse_color(src, c) && c.kind == color_kind::indexed && c.index < 16;
}

void visit_references(std::string_view src, tl::function_ref<void(std::string_view)> visit, int depth) {
	if (depth > 8)
		return;
	std::string_view role;
	bool background = false;
	if (split_reference(src, role, background)) {
		visit(role);
		return;
	}
	call_parts call;
	if (!split_call(src, call))
		return;
	for (std::size_t i = 0; i + 1 < call.count; ++i)
		visit_references(call.args[i], visit, depth + 1);
}

} // namespace

theme_spec_parse parse_theme_spec(std::string_view spec) noexcept {
	theme_spec_parse result;
	if (spec.empty()) {
		result.ok = true;
		return result;
	}
	std::size_t pos = 0;
	for (;;) {
		const std::size_t dot = find_top(spec, '.', pos);
		const std::size_t end = dot == std::string_view::npos ? spec.size() : dot;
		const std::string_view item = spec.substr(pos, end - pos);
		bool good = !item.empty();
		if (good && item.find('(') == std::string_view::npos) {
			// A plain item: the style grammar's own, and a plain colour on a
			// side ends that side's derivation (last colour item wins).
			good = style_grammar_detail::parse_item(item, result.value);
			const std::size_t plus = item.find('+');
			color probe;
			if (good && plus != std::string_view::npos) {
				result.bg_expr = {};
				if (plus != 0)
					result.fg_expr = {};
			} else if (good && style_grammar_detail::parse_color(item, probe)) {
				result.fg_expr = {};
			}
		} else if (good) {
			const std::size_t plus = find_top(item, '+');
			if (plus == std::string_view::npos) {
				good = parse_half(item, result.value.fg, result.fg_expr);
			} else {
				const std::string_view fg = item.substr(0, plus);
				const std::string_view bg = item.substr(plus + 1);
				good = !bg.empty() && (fg.empty() || parse_half(fg, result.value.fg, result.fg_expr))
				       && parse_half(bg, result.value.bg, result.bg_expr);
			}
		}
		if (!good) {
			result = theme_spec_parse{};
			result.error_at = pos;
			return result;
		}
		if (dot == std::string_view::npos)
			break;
		pos = dot + 1;
	}
	result.ok = true;
	return result;
}

void for_each_color_reference(std::string_view expr, tl::function_ref<void(std::string_view)> visit) {
	visit_references(expr, visit, 0);
}

bool rgb_of(const color& c, bool background, const terminal_colors& term, rgb& out) noexcept {
	switch (c.kind) {
	case color_kind::truecolor:
		out = {c.r, c.g, c.b};
		return true;
	case color_kind::indexed:
		if (c.index >= 16) {
			out = xterm_cube(c.index);
			return true;
		}
		if ((term.ansi_known & (1u << c.index)) == 0)
			return false;
		out = term.ansi[c.index];
		return true;
	case color_kind::terminal_default:
		if (background ? !term.bg_known : !term.fg_known)
			return false;
		out = background ? term.bg : term.fg;
		return true;
	}
	return false;
}

bool reads_palette(std::string_view expr, color_lookup lookup) {
	return !expr.empty() && source_reads_palette(expr, lookup, 0);
}

bool eval_color_expr(std::string_view expr, const terminal_colors& term, color_lookup lookup, rgb& out) {
	return eval_source(expr, term, lookup, out, 0);
}

color stored_color(rgb value, const terminal_colors& term) noexcept {
	if (term.truecolor)
		return color::of_rgb(value.r, value.g, value.b);
	return color::of_index(quantize_to_256(value.r, value.g, value.b));
}

} // namespace lesh::leshper
