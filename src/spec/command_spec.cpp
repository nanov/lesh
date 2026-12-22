#include "spec/command_spec.h"

namespace lesh::spec {

// ---------------------------------------------------------------------------
// Sources
// ---------------------------------------------------------------------------

namespace {

struct source_row {
	source bit;
	std::string_view name;
};

constexpr source_row kSources[] = {
	{file, "file"},         {directory, "directory"},   {command, "command"},
	{signal, "signal"},     {job, "job"},               {variable, "variable"},
	{alias, "alias"},       {function, "function"},     {shell_option, "shell_option"},
	{host, "host"},         {branch, "branch"},         {remote_branch, "remote_branch"},
	{remote, "remote"},     {widget, "widget"},         {keymap, "keymap"},
};

[[nodiscard]] bool starts_with(std::string_view text, std::string_view head) noexcept {
	return text.size() >= head.size() && text.substr(0, head.size()) == head;
}

} // namespace

std::string_view source_name(source one) noexcept {
	for (const source_row& row : kSources)
		if (row.bit == one)
			return row.name;
	return {};
}

sources source_named(std::string_view name) noexcept {
	for (const source_row& row : kSources)
		if (row.name == name)
			return row.bit;
	return 0;
}

// ---------------------------------------------------------------------------
// The spec
// ---------------------------------------------------------------------------

index command_spec::find_child(index parent, std::string_view name) const noexcept {
	const node& one = _nodes[parent];
	std::uint32_t low = 0;
	std::uint32_t high = one.child_count;
	while (low < high) {
		const std::uint32_t middle = low + (high - low) / 2;
		const index at = one.first_child + middle;
		const std::string_view here = view(_nodes[at].name);
		if (here == name)
			return at;
		if (here < name)
			low = middle + 1;
		else
			high = middle;
	}
	return kNone;
}

index command_spec::find_option(index at, std::string_view word, std::size_t& joined) const noexcept {
	joined = 0;
	for (index n = at; n != kNone; n = _nodes[n].parent) {
		const node& one = _nodes[n];
		for (index o = one.first_option; o < one.first_option + one.option_count; ++o) {
			const option& candidate = _options[o];
			if (n != at && (candidate.flags & option_persistent) == 0)
				continue;
			for (const text& spelled : names(candidate)) {
				const std::string_view name = view(spelled);
				if (word == name)
					return o;
				if (!candidate.takes_value() || word.size() <= name.size() || !starts_with(word, name))
					continue;
				// `--name=value`: any name that is not a lone `-x`.
				if (name.size() > 2 && word[name.size()] == '=') {
					joined = name.size() + 1;
					return o;
				}
				// `-xVALUE`.
				if (name.size() == 2 && name[0] == '-' && name[1] != '-') {
					joined = 2;
					return o;
				}
			}
		}
	}
	return kNone;
}

std::size_t command_spec::bytes() const noexcept {
	return sizeof *this + _text.capacity() + _nodes.capacity() * sizeof(node)
	       + _options.capacity() * sizeof(option) + _names.capacity() * sizeof(text)
	       + _values.capacity() * sizeof(value) + _choices.capacity() * sizeof(choice)
	       + (_positionals.capacity() + _exclusions.capacity()) * sizeof(index);
}

// ---------------------------------------------------------------------------
// The builder
// ---------------------------------------------------------------------------

struct builder::pending_node {
	LESH_TL_CLASS_HEAP
	text name;
	text description;
	node_id parent = kNone;
	tl::vector<node_id> children;
	tl::vector<option_id> options;
	tl::vector<value_id> positionals;
	value_id rest = kNone;
	std::uint8_t flags = 0;
	index laid = kNone;  // its index in the finished spec
};

struct builder::pending_option {
	LESH_TL_CLASS_HEAP
	tl::vector<text> names;
	text description;
	value_id value = kNone;
	tl::vector<option_id> exclusions;
	std::uint8_t flags = 0;
	index laid = kNone;
};

struct builder::pending_value {
	LESH_TL_CLASS_HEAP
	sources from = 0;
	tl::vector<spec::choice> choices;
	std::uint32_t dynamic = kNone;
	text placeholder;
};

builder::builder(std::string_view command, std::string_view description)
	: _spec(tl::make_unique<command_spec>()) {
	auto& root_node = *_nodes.emplace_back(tl::make_unique<pending_node>());
	root_node.name = intern(command);
	root_node.description = intern(description);
}

builder::~builder() = default;

text builder::intern(std::string_view s) {
	if (s.empty())
		return {};
	const auto [found, fresh] = _interned.try_emplace(s);
	if (fresh) {
		found->at = static_cast<std::uint32_t>(_spec->_text.size());
		found->length = static_cast<std::uint32_t>(s.size());
		_spec->_text.append(s);
	}
	return *found;
}

builder::node_id builder::subcommand(node_id parent, std::string_view name,
                                     std::string_view description) {
	const auto id = static_cast<node_id>(_nodes.size());
	auto& made = *_nodes.emplace_back(tl::make_unique<pending_node>());
	made.name = intern(name);
	made.description = intern(description);
	made.parent = parent;
	_nodes[parent]->children.push_back(id);
	return id;
}

void builder::set_node_flags(node_id at, std::uint8_t flags) { _nodes[at]->flags = flags; }

builder::option_id builder::option(node_id at, std::span<const std::string_view> names,
                                   std::string_view description, value_id takes,
                                   std::uint8_t flags) {
	const auto id = static_cast<option_id>(_options.size());
	auto& made = *_options.emplace_back(tl::make_unique<pending_option>());
	for (const std::string_view name : names)
		if (!name.empty())
			made.names.push_back(intern(name));
	made.description = intern(description);
	made.value = takes;
	made.flags = flags;
	_nodes[at]->options.push_back(id);
	return id;
}

void builder::exclusive(option_id a, option_id b) {
	if (a == b)
		return;
	_options[a]->exclusions.push_back(b);
	_options[b]->exclusions.push_back(a);
}

builder::value_id builder::value(sources from, std::string_view placeholder) {
	const auto id = static_cast<value_id>(_values.size());
	auto& made = *_values.emplace_back(tl::make_unique<pending_value>());
	made.from = from;
	made.placeholder = intern(placeholder);
	return id;
}

void builder::choice(value_id to, std::string_view label, std::string_view description) {
	if (label.empty())
		return;
	_values[to]->choices.push_back(spec::choice{intern(label), intern(description)});
}

void builder::dynamic(value_id to, std::uint32_t id) { _values[to]->dynamic = id; }

void builder::positional(node_id at, value_id v) { _nodes[at]->positionals.push_back(v); }

void builder::rest(node_id at, value_id v) { _nodes[at]->rest = v; }

tl::unique<command_spec> builder::finish() {
	command_spec& out = *_spec;

	// THE NODES, BREADTH FIRST, so a node's children are one run. Each run is
	// sorted by name for `find_child`'s binary search.
	tl::vector<node_id> order;
	order.reserve(_nodes.size());
	order.push_back(root);
	_nodes[root]->laid = 0;
	for (std::size_t at = 0; at < order.size(); ++at) {
		pending_node& parent = *_nodes[order[at]];
		tl::vector<node_id>& kids = parent.children;
		for (std::size_t i = 1; i < kids.size(); ++i)
			for (std::size_t j = i; j > 0; --j) {
				const std::string_view a = out.view(_nodes[kids[j - 1]]->name);
				const std::string_view b = out.view(_nodes[kids[j]]->name);
				if (a <= b)
					break;
				const node_id swap = kids[j - 1];
				kids[j - 1] = kids[j];
				kids[j] = swap;
			}
		for (const node_id kid : kids) {
			_nodes[kid]->laid = static_cast<index>(order.size());
			order.push_back(kid);
		}
	}

	// The options, node by node, so each node's are one run.
	for (const node_id id : order)
		for (const option_id o : _nodes[id]->options) {
			_options[o]->laid = static_cast<index>(out._options.size());
			out._options.emplace_back();
		}
	// The options were appended as empty rows; fill them.
	for (const tl::unique<pending_option>& from : _options) {
		if (from->laid == kNone)
			continue;
		spec::option& made = out._options[from->laid];
		made.first_name = static_cast<index>(out._names.size());
		made.name_count = static_cast<std::uint32_t>(from->names.size());
		for (const text& name : from->names)
			out._names.push_back(name);
		made.description = from->description;
		made.value = from->value;
		made.flags = from->flags;
		made.first_exclusion = static_cast<index>(out._exclusions.size());
		for (const option_id other : from->exclusions)
			if (_options[other]->laid != kNone) {
				out._exclusions.push_back(_options[other]->laid);
				++made.exclusion_count;
			}
	}

	// The values, in id order, so an option's and a node's value ids stand.
	for (const tl::unique<pending_value>& from : _values) {
		spec::value& made = out._values.emplace_back();
		made.from = from->from;
		made.first_choice = static_cast<index>(out._choices.size());
		made.choice_count = static_cast<std::uint32_t>(from->choices.size());
		for (const spec::choice& one : from->choices)
			out._choices.push_back(one);
		made.dynamic = from->dynamic;
		made.placeholder = from->placeholder;
	}

	index next_option = 0;
	for (const node_id id : order) {
		const pending_node& from = *_nodes[id];
		node& made = out._nodes.emplace_back();
		made.name = from.name;
		made.description = from.description;
		made.parent = from.parent == kNone ? kNone : _nodes[from.parent]->laid;
		made.first_option = next_option;
		made.option_count = static_cast<std::uint32_t>(from.options.size());
		next_option += made.option_count;
		made.first_child = from.children.empty() ? 0 : _nodes[from.children.front()]->laid;
		made.child_count = static_cast<std::uint32_t>(from.children.size());
		made.first_positional = static_cast<index>(out._positionals.size());
		made.positional_count = static_cast<std::uint32_t>(from.positionals.size());
		for (const value_id v : from.positionals)
			out._positionals.push_back(v);
		made.rest = from.rest;
		made.flags = from.flags;
	}

	_nodes.clear();
	_options.clear();
	_values.clear();
	return std::move(_spec);
}

// ---------------------------------------------------------------------------
// The walk
// ---------------------------------------------------------------------------

namespace {

[[nodiscard]] bool is_option_word(std::string_view word) noexcept {
	return word.size() > 1 && word.front() == '-';
}

// Whether any spelling valid at `at` is longer than two bytes and starts with
// `prefix`: `-fa` may be on its way to `-fast` rather than `-f` with `a`.
[[nodiscard]] bool names_longer(const command_spec& spec, index at, std::string_view prefix) noexcept {
	for (index n = at; n != kNone; n = spec.at(n).parent) {
		const node& one = spec.at(n);
		for (index o = one.first_option; o < one.first_option + one.option_count; ++o) {
			const option& candidate = spec.option_at(o);
			if (n != at && (candidate.flags & option_persistent) == 0)
				continue;
			for (const text& spelled : spec.names(candidate)) {
				const std::string_view name = spec.view(spelled);
				if (name.size() > 2 && starts_with(name, prefix))
					return true;
			}
		}
	}
	return false;
}

} // namespace

void resolve(const command_spec& spec, std::span<const std::string_view> words, std::size_t current,
             position& out) noexcept {
	out = position{};
	index pending = kNone;  // an option whose value is the next word
	std::uint32_t operands = 0;
	if (current >= words.size())
		current = words.empty() ? 0 : words.size() - 1;

	for (std::size_t i = 1; i < current; ++i) {
		const std::string_view word = words[i];
		if (pending != kNone) {
			pending = kNone;
			continue;
		}
		if (!out.options_ended && is_option_word(word)) {
			if (word == "--") {
				out.options_ended = true;
				continue;
			}
			std::size_t joined = 0;
			const index found = spec.find_option(out.node, word, joined);
			if (found != kNone) {
				out.mark(found);
				const option& one = spec.option_at(found);
				if (one.takes_value() && joined == 0 && (one.flags & option_value_optional) == 0)
					pending = found;
				continue;
			}
			// A cluster of short flags, `-abc`: each marked, and the first that
			// takes a value takes the rest of the word, or the next one.
			if (word[1] != '-') {
				char spelled[2] = {'-', 0};
				for (std::size_t at = 1; at < word.size(); ++at) {
					spelled[1] = word[at];
					std::size_t unused = 0;
					const index one = spec.find_option(out.node, std::string_view{spelled, 2}, unused);
					if (one == kNone)
						break;
					out.mark(one);
					const option& o = spec.option_at(one);
					if (o.takes_value()) {
						if (at + 1 == word.size() && (o.flags & option_value_optional) == 0)
							pending = one;
						break;
					}
				}
			}
			continue;  // an option nobody declared: a flag, as far as we know
		}
		if (operands == 0) {
			const index child = spec.find_child(out.node, word);
			if (child != kNone) {
				out.node = child;
				continue;
			}
		}
		++operands;
	}

	const std::string_view prefix = current < words.size() ? words[current] : std::string_view{};
	if (pending != kNone) {
		out.what = position::kind::option_value;
		out.option = pending;
		return;
	}
	if (!out.options_ended && !prefix.empty() && prefix.front() == '-') {
		// `--name=va`: the value of a long option.
		if (const std::size_t equals = prefix.find('='); equals != std::string_view::npos
		                                                  && starts_with(prefix, "--")) {
			std::size_t joined = 0;
			const index found = spec.find_option(out.node, prefix, joined);
			if (found != kNone && joined != 0) {
				out.what = position::kind::option_value;
				out.option = found;
				out.value_at = joined;
				return;
			}
			out.what = position::kind::unknown;
			return;
		}
		// `-oVA`: the value of a short option, unless a longer name is being typed.
		if (prefix.size() > 2 && prefix[1] != '-' && !names_longer(spec, out.node, prefix)) {
			std::size_t joined = 0;
			const index found = spec.find_option(out.node, prefix.substr(0, 2), joined);
			if (found != kNone && spec.option_at(found).takes_value()) {
				out.what = position::kind::option_value;
				out.option = found;
				out.value_at = 2;
				return;
			}
		}
		out.what = position::kind::option_name;
		return;
	}
	out.what = position::kind::operand;
	out.operand = operands;
	out.subcommand = operands == 0 && spec.at(out.node).child_count != 0;
}

} // namespace lesh::spec
