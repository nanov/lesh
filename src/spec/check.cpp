#include "spec/check.h"

#include <cstring>

namespace lesh::spec {
namespace {

[[nodiscard]] std::string_view argv_at(const void* data, std::size_t i) noexcept {
	return std::string_view{static_cast<const char* const*>(data)[i]};
}

// A value whose candidates are a closed list: no source, no escape hatch.
[[nodiscard]] bool closed(const command_spec& spec, index v) noexcept {
	if (v == kNone)
		return false;
	const value& one = spec.value_at(v);
	return one.from == 0 && one.dynamic == kNone && one.choice_count != 0;
}

[[nodiscard]] bool chosen(const command_spec& spec, index v, std::string_view word) noexcept {
	for (const choice& one : spec.choices(spec.value_at(v)))
		if (spec.view(one.label) == word)
			return true;
	return false;
}

// `-5`, `-1.5`: a number, not an option, when nothing declares it.
[[nodiscard]] bool negative_number(std::string_view word) noexcept {
	if (word.size() < 2 || word[0] != '-')
		return false;
	for (std::size_t i = 1; i < word.size(); ++i)
		if ((word[i] < '0' || word[i] > '9') && word[i] != '.')
			return false;
	return true;
}

// The options already used, for `excludes`: the first 1024, as `position`.
struct used_set {
	static constexpr std::size_t kTracked = position::kTracked;
	std::uint64_t bits[kTracked / 64] = {};
	[[nodiscard]] bool has(index o) const noexcept {
		return o < kTracked && (bits[o / 64] >> (o % 64) & 1u) != 0;
	}
	void add(index o) noexcept {
		if (o < kTracked)
			bits[o / 64] |= std::uint64_t{1} << (o % 64);
	}
};

class walker {
public:
	walker(const command_spec& spec, const word_list& words, check_visitor* visitor,
	       std::uint32_t flags) noexcept
		: _spec(spec), _words(words), _visitor(visitor), _flags(flags) {}

	check_result run() noexcept {
		bool ended = false;
		std::uint32_t operands = 0;
		for (std::size_t i = 1; i < _words.count; ++i) {
			const std::string_view word = _words[i];
			if (!ended && word.size() > 1 && word[0] == '-') {
				if (word == "--") {
					ended = true;
					continue;
				}
				std::size_t next = i;
				if (!option_word(i, next))
					return _result;
				if (next != i || _consumed) {
					i = next;
					continue;
				}
			}
			// An operand: the node's first may name a subcommand.
			const node& here = _spec.at(_result.node);
			if (operands == 0 && here.child_count != 0) {
				const index child = _spec.find_child(_result.node, word);
				if (child != kNone) {
					_result.node = child;
					if ((_spec.at(child).flags & node_deferred) != 0)
						return fail(check_result::problem::deferred, i);
					if (_visitor != nullptr)
						_visitor->subcommand(child);
					continue;
				}
				if (here.positional_count == 0 && here.rest == kNone)
					return fail(check_result::problem::unknown_command, i);
			}
			const index v = _spec.operand_value(_result.node, operands);
			if (closed(_spec, v) && !chosen(_spec, v, word))
				return fail(check_result::problem::bad_choice, i);
			if (_visitor != nullptr)
				_visitor->operand(word, _result.node, operands);
			++operands;
		}
		return _result;
	}

private:
	check_result fail(check_result::problem what, std::size_t word, index option = kNone,
	                  std::size_t value_at = 0) noexcept {
		_result.what = what;
		_result.word = word;
		_result.option = option;
		_result.value_at = value_at;
		return _result;
	}

	// Option `o` used: its exclusions checked, then it is marked.
	bool use(index o, std::size_t word) noexcept {
		for (const index other : _spec.exclusions(_spec.option_at(o)))
			if (_used.has(other)) {
				fail(check_result::problem::excluded, word, o);
				_result.other = other;
				return false;
			}
		_used.add(o);
		return true;
	}

	// A value given to `o` (word `word`, from byte `at`).
	bool give(index o, std::size_t word, std::size_t at, std::string_view value) noexcept {
		const index v = _spec.option_at(o).value;
		if (closed(_spec, v) && !chosen(_spec, v, value)) {
			fail(check_result::problem::bad_choice, word, o, at);
			return false;
		}
		if (_visitor != nullptr)
			_visitor->option(o, value, true);
		return true;
	}

	// The option word at `i`. False with `_result` set when it is refused;
	// `next` the last word it took (its value's). `_consumed` false when the
	// word turned out to be an operand (`-5`).
	bool option_word(std::size_t i, std::size_t& next) noexcept {
		_consumed = true;
		const std::string_view word = _words[i];
		std::size_t joined = 0;
		const index found = _spec.find_option(_result.node, word, joined);
		if (found != kNone) {
			if (!use(found, i))
				return false;
			const option& one = _spec.option_at(found);
			if (!one.takes_value()) {
				if (_visitor != nullptr)
					_visitor->option(found, {}, false);
				return true;
			}
			if (joined != 0)
				return give(found, i, joined, word.substr(joined));
			if ((one.flags & option_value_optional) != 0) {
				if (_visitor != nullptr)
					_visitor->option(found, {}, false);
				return true;
			}
			if (i + 1 >= _words.count) {
				fail(check_result::problem::missing_value, i, found);
				return false;
			}
			next = i + 1;
			return give(found, next, 0, _words[next]);
		}
		if (word == "--help" && (_flags & check_no_help) == 0) {
			fail(check_result::problem::help, i);
			return false;
		}
		// A cluster of short flags, `-abc`: each must be one, and the first
		// that takes a value takes the rest of the word, or the next one.
		if (word[1] != '-' && cluster(i, next))
			return true;
		if (_result.what != check_result::problem::none)
			return false;
		if (negative_number(word)) {
			_consumed = false;
			return true;
		}
		// A spec that declares no option on the way here says nothing about
		// them: the word is the command's, a flag as far as we know.
		if (!declares_options())
			return true;
		fail(check_result::problem::unknown_option, i);
		return false;
	}

	[[nodiscard]] bool declares_options() const noexcept {
		for (index n = _result.node; n != kNone; n = _spec.at(n).parent) {
			const node& one = _spec.at(n);
			if (one.option_count != 0 && (one.flags & node_options_incomplete) == 0)
				return true;
		}
		return false;
	}

	bool cluster(std::size_t i, std::size_t& next) noexcept {
		const std::string_view word = _words[i];
		// Every letter first, so a refused word is refused whole.
		char spelled[2] = {'-', 0};
		for (std::size_t at = 1; at < word.size(); ++at) {
			spelled[1] = word[at];
			std::size_t unused = 0;
			const index one = _spec.find_option(_result.node, std::string_view{spelled, 2}, unused);
			if (one == kNone)
				return false;
			if (_spec.option_at(one).takes_value())
				break;
		}
		for (std::size_t at = 1; at < word.size(); ++at) {
			spelled[1] = word[at];
			std::size_t unused = 0;
			const index one = _spec.find_option(_result.node, std::string_view{spelled, 2}, unused);
			if (!use(one, i))
				return false;
			const option& o = _spec.option_at(one);
			if (!o.takes_value()) {
				if (_visitor != nullptr)
					_visitor->option(one, {}, false);
				continue;
			}
			if (at + 1 < word.size())
				return give(one, i, at + 1, word.substr(at + 1));
			if ((o.flags & option_value_optional) != 0) {
				if (_visitor != nullptr)
					_visitor->option(one, {}, false);
				return true;
			}
			if (i + 1 >= _words.count) {
				fail(check_result::problem::missing_value, i, one);
				return false;
			}
			next = i + 1;
			return give(one, next, 0, _words[next]);
		}
		return true;
	}

	const command_spec& _spec;
	const word_list& _words;
	check_visitor* _visitor;
	std::uint32_t _flags;
	check_result _result;
	used_set _used;
	bool _consumed = true;
};

// --- text ---------------------------------------------------------------------

// Levenshtein distance, two rows, capped: only on a failure's path.
[[nodiscard]] std::size_t distance(std::string_view a, std::string_view b) noexcept {
	constexpr std::size_t kLongest = 63;
	if (a.size() > kLongest || b.size() > kLongest)
		return kLongest + 1;
	std::size_t row[kLongest + 1];
	for (std::size_t j = 0; j <= b.size(); ++j)
		row[j] = j;
	for (std::size_t i = 1; i <= a.size(); ++i) {
		std::size_t diagonal = row[0];
		row[0] = i;
		for (std::size_t j = 1; j <= b.size(); ++j) {
			const std::size_t above = row[j];
			const std::size_t cost = a[i - 1] == b[j - 1] ? 0 : 1;
			std::size_t best = diagonal + cost;
			if (above + 1 < best)
				best = above + 1;
			if (row[j - 1] + 1 < best)
				best = row[j - 1] + 1;
			row[j] = best;
			diagonal = above;
		}
	}
	return row[b.size()];
}

// The nearest name seen, when it is near enough to be a typo.
struct nearest {
	std::string_view word;
	std::string_view best;
	std::size_t score = ~std::size_t{0};

	void offer(std::string_view name) noexcept {
		const std::size_t d = distance(word, name);
		if (d < score) {
			score = d;
			best = name;
		}
	}
	[[nodiscard]] std::string_view found() const noexcept {
		// `-x` is near every other short option: too short to guess at.
		std::size_t dashes = word.find_first_not_of('-');
		if (dashes == std::string_view::npos)
			dashes = word.size();
		if (word.size() - dashes < 2)
			return {};
		const std::size_t limit = word.size() / 3 > 2 ? word.size() / 3 : 2;
		return score <= limit ? best : std::string_view{};
	}
};

// The command and the subcommands down to `at`, joined by spaces.
void append_path(const command_spec& spec, index at, tl::small_string& out) {
	index chain[64];
	std::size_t depth = 0;
	for (index n = at; n != kNone && depth < 64; n = spec.at(n).parent)
		chain[depth++] = n;
	for (std::size_t i = depth; i-- > 0;) {
		out.append(spec.view(spec.at(chain[i]).name));
		if (i != 0)
			out.push_back(' ');
	}
}

void append_quoted(tl::small_string& out, std::string_view text) {
	out.push_back('\'');
	out.append(text);
	out.push_back('\'');
}

// Every option valid at `at`: its own, then the persistent ones above it.
template <typename F>
void each_option(const command_spec& spec, index at, F&& f) {
	for (index n = at; n != kNone; n = spec.at(n).parent) {
		const node& one = spec.at(n);
		for (index o = one.first_option; o < one.first_option + one.option_count; ++o)
			if (n == at || (spec.option_at(o).flags & option_persistent) != 0)
				f(o);
	}
}

[[nodiscard]] std::string_view first_name(const command_spec& spec, index o) noexcept {
	const auto names = spec.names(spec.option_at(o));
	return names.empty() ? std::string_view{} : spec.view(names[0]);
}

void append_choices(const command_spec& spec, index v, tl::small_string& out) {
	bool first = true;
	for (const choice& one : spec.choices(spec.value_at(v))) {
		if (!first)
			out.append(", ");
		first = false;
		out.append(spec.view(one.label));
	}
}

// What the help calls a value: its placeholder, `{a|b}` for a closed list,
// else `VALUE`.
void append_placeholder(const command_spec& spec, index v, std::string_view otherwise,
                        tl::small_string& out) {
	if (v != kNone) {
		const value& one = spec.value_at(v);
		if (!one.placeholder.empty()) {
			out.append(spec.view(one.placeholder));
			return;
		}
		if (closed(spec, v)) {
			out.push_back('{');
			bool first = true;
			for (const choice& c : spec.choices(one)) {
				if (!first)
					out.push_back('|');
				first = false;
				out.append(spec.view(c.label));
			}
			out.push_back('}');
			return;
		}
	}
	out.append(otherwise);
}

constexpr std::size_t kWidest = 28;

void append_row(tl::small_string& out, std::string_view left, std::string_view right,
                std::size_t width) {
	out.append("  ");
	out.append(left);
	if (!right.empty()) {
		if (left.size() > width) {
			out.push_back('\n');
			for (std::size_t i = 0; i < width + 4; ++i)
				out.push_back(' ');
		} else {
			for (std::size_t i = left.size(); i < width + 2; ++i)
				out.push_back(' ');
		}
		out.append(right);
	}
	out.push_back('\n');
}

void option_left(const command_spec& spec, index o, tl::small_string& left) {
	left.clear();
	const option& one = spec.option_at(o);
	const auto names = spec.names(one);
	// A lone long name is indented past where a short one would stand.
	if (!names.empty() && spec.view(names[0]).size() > 2)
		left.append("    ");
	bool first = true;
	for (const text& name : names) {
		if (!first)
			left.append(", ");
		first = false;
		left.append(spec.view(name));
	}
	if (one.takes_value()) {
		const bool optional = (one.flags & option_value_optional) != 0;
		left.append(optional ? "[=" : " ");
		append_placeholder(spec, one.value, "VALUE", left);
		if (optional)
			left.push_back(']');
	}
}

} // namespace

word_list argv_words(const char* const* argv) noexcept {
	std::size_t n = 0;
	while (argv[n] != nullptr)
		++n;
	return word_list{argv, n, &argv_at};
}

check_result check(const command_spec& spec, const word_list& words, check_visitor* visitor,
                   std::uint32_t flags) noexcept {
	walker walk{spec, words, visitor, flags};
	return walk.run();
}

std::string_view option_key(const command_spec& spec, index o) noexcept {
	const auto names = spec.names(spec.option_at(o));
	for (const text& name : names) {
		const std::string_view one = spec.view(name);
		if (one.size() > 2 && one[0] == '-' && one[1] == '-')
			return one.substr(2);
	}
	std::string_view one = names.empty() ? std::string_view{} : spec.view(names[0]);
	while (!one.empty() && (one.front() == '-' || one.front() == '+'))
		one.remove_prefix(1);
	return one;
}

void describe(const command_spec& spec, const word_list& words, const check_result& result,
              tl::small_string& out) {
	append_path(spec, result.node, out);
	out.append(": ");
	const std::string_view word = result.word < words.count ? words[result.word] : std::string_view{};
	using problem = check_result::problem;
	switch (result.what) {
	case problem::unknown_option: {
		const std::string_view name = word.substr(0, word.find('='));
		out.append("unknown option ");
		append_quoted(out, name);
		nearest near{name, {}, ~std::size_t{0}};
		each_option(spec, result.node, [&](index o) {
			for (const text& spelled : spec.names(spec.option_at(o)))
				near.offer(spec.view(spelled));
		});
		if (const std::string_view best = near.found(); !best.empty()) {
			out.append(" (did you mean ");
			append_quoted(out, best);
			out.append("?)");
		}
		break;
	}
	case problem::missing_value:
		out.append("option ");
		append_quoted(out, first_name(spec, result.option));
		out.append(" needs a value");
		break;
	case problem::bad_choice: {
		out.append("invalid value ");
		append_quoted(out, word.substr(result.value_at));
		index v = kNone;
		if (result.option != kNone) {
			out.append(" for ");
			append_quoted(out, first_name(spec, result.option));
			v = spec.option_at(result.option).value;
		} else {
			// The operand's value: the operand count is not kept, so find the
			// closed value the word missed among the node's.
			const node& here = spec.at(result.node);
			for (std::uint32_t n = 0; n <= here.positional_count && v == kNone; ++n) {
				const index one = spec.operand_value(result.node, n);
				if (closed(spec, one) && !chosen(spec, one, word))
					v = one;
			}
		}
		if (v != kNone) {
			out.append(" (expected ");
			append_choices(spec, v, out);
			out.push_back(')');
		}
		break;
	}
	case problem::unknown_command: {
		out.append("unknown command ");
		append_quoted(out, word);
		nearest near{word, {}, ~std::size_t{0}};
		const node& here = spec.at(result.node);
		for (index c = here.first_child; c < here.first_child + here.child_count; ++c)
			if ((spec.at(c).flags & node_hidden) == 0)
				near.offer(spec.view(spec.at(c).name));
		if (const std::string_view best = near.found(); !best.empty()) {
			out.append(" (did you mean ");
			append_quoted(out, best);
			out.append("?)");
		}
		break;
	}
	case problem::excluded:
		append_quoted(out, first_name(spec, result.option));
		out.append(" cannot be used with ");
		append_quoted(out, first_name(spec, result.other));
		break;
	case problem::none:
	case problem::help:
	case problem::deferred:
		out.append("ok");
		break;
	}
}

void write_help(const command_spec& spec, index at, std::string_view usage, tl::small_string& out) {
	const node& here = spec.at(at);
	bool any_option = false;
	bool declares_help = false;
	each_option(spec, at, [&](index o) {
		any_option = true;
		for (const text& name : spec.names(spec.option_at(o)))
			declares_help = declares_help || spec.view(name) == "--help";
	});
	std::size_t visible_children = 0;
	for (index c = here.first_child; c < here.first_child + here.child_count; ++c)
		if ((spec.at(c).flags & node_hidden) == 0)
			++visible_children;

	out.append("Usage: ");
	if (at == 0 && !usage.empty()) {
		out.append(usage);
	} else {
		append_path(spec, at, out);
		out.append(" [OPTIONS]");
		if (visible_children != 0)
			out.append(here.positional_count == 0 && here.rest == kNone ? " COMMAND" : " [COMMAND]");
		for (std::uint32_t n = 0; n < here.positional_count; ++n) {
			out.push_back(' ');
			append_placeholder(spec, spec.operand_value(at, n), "ARG", out);
		}
		if (here.rest != kNone) {
			out.append(" [");
			append_placeholder(spec, here.rest, "ARG", out);
			out.append("...]");
		}
	}
	out.push_back('\n');
	if (!here.description.empty()) {
		out.push_back('\n');
		out.append(spec.view(here.description));
		out.push_back('\n');
	}

	if (visible_children != 0) {
		std::size_t width = 0;
		for (index c = here.first_child; c < here.first_child + here.child_count; ++c)
			if ((spec.at(c).flags & node_hidden) == 0 && spec.at(c).name.length > width)
				width = spec.at(c).name.length;
		if (width > kWidest)
			width = kWidest;
		out.append("\nCommands:\n");
		for (index c = here.first_child; c < here.first_child + here.child_count; ++c)
			if ((spec.at(c).flags & node_hidden) == 0)
				append_row(out, spec.view(spec.at(c).name), spec.view(spec.at(c).description), width);
	}

	tl::small_string left;
	std::size_t width = declares_help ? 0 : std::strlen("    --help");
	each_option(spec, at, [&](index o) {
		option_left(spec, o, left);
		if (left.size() > width)
			width = left.size();
	});
	if (width > kWidest)
		width = kWidest;
	if (any_option || !declares_help)
		out.append("\nOptions:\n");
	each_option(spec, at, [&](index o) {
		option_left(spec, o, left);
		append_row(out, left, spec.view(spec.option_at(o).description), width);
	});
	if (!declares_help)
		append_row(out, "    --help", "show this help", width);
}

} // namespace lesh::spec
