#include "spec/command_spec.h"

#include "leshtl/hash.h"

#include <algorithm>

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
	{tag, "tag"},           {stash, "stash"},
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

command_spec::~command_spec() {
	if (_release != nullptr)
		_release(_image, _image_size);
}

void command_spec::seal() noexcept {
	_rows.text = _text.data();
	_rows.nodes = _nodes.data();
	_rows.options = _options.data();
	_rows.names = _names.data();
	_rows.values = _values.data();
	_rows.choices = _choices.data();
	_rows.positionals = _positionals.data();
	_rows.exclusions = _exclusions.data();
	_rows.counts[kText] = static_cast<std::uint32_t>(_text.size());
	_rows.counts[kNodes] = static_cast<std::uint32_t>(_nodes.size());
	_rows.counts[kOptions] = static_cast<std::uint32_t>(_options.size());
	_rows.counts[kNames] = static_cast<std::uint32_t>(_names.size());
	_rows.counts[kValues] = static_cast<std::uint32_t>(_values.size());
	_rows.counts[kChoices] = static_cast<std::uint32_t>(_choices.size());
	_rows.counts[kPositionals] = static_cast<std::uint32_t>(_positionals.size());
	_rows.counts[kExclusions] = static_cast<std::uint32_t>(_exclusions.size());
}

tl::unique<command_spec> adopt_rows(const command_spec::rows& rows, const void* image,
                                    std::size_t size, command_spec::image_release release) {
	tl::unique<command_spec> out = tl::make_unique<command_spec>();
	out->_rows = rows;
	out->_image = image;
	out->_image_size = size;
	out->_release = release;
	return out;
}

index command_spec::find_child(index parent, std::string_view name) const noexcept {
	const node& one = _rows.nodes[parent];
	std::uint32_t low = 0;
	std::uint32_t high = one.child_count;
	while (low < high) {
		const std::uint32_t middle = low + (high - low) / 2;
		const index at = one.first_child + middle;
		const std::string_view here = view(_rows.nodes[at].name);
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
	for (index n = at; n != kNone; n = _rows.nodes[n].parent) {
		const node& one = _rows.nodes[n];
		for (index o = one.first_option; o < one.first_option + one.option_count; ++o) {
			const option& candidate = _rows.options[o];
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
	if (_image != nullptr)
		return sizeof *this + _image_size;
	return sizeof *this + _text.capacity() + _nodes.capacity() * sizeof(node)
	       + _options.capacity() * sizeof(option) + _names.capacity() * sizeof(text)
	       + _values.capacity() * sizeof(value) + _choices.capacity() * sizeof(choice)
	       + (_positionals.capacity() + _exclusions.capacity()) * sizeof(index);
}

// ---------------------------------------------------------------------------
// The builder
// ---------------------------------------------------------------------------

builder::builder(std::string_view command, std::string_view description)
	: _spec(tl::make_unique<command_spec>()) {
	pending_node& top = _nodes.emplace_back();
	top.name = intern(command);
	top.description = intern(description);
}

builder::~builder() = default;

void builder::reserve(std::size_t nodes, std::size_t options, std::size_t values,
                      std::size_t text_bytes) {
	_nodes.reserve(nodes);
	_options.reserve(options);
	_names.reserve(options * 2);
	_values.reserve(values);
	_spec->_text.reserve(text_bytes);
	std::size_t buckets = 64;
	while (buckets < (nodes + options * 2) * 2)
		buckets *= 2;
	if (buckets > _index.size())
		rehash(buckets);
}

void builder::rehash(std::size_t buckets) {
	_index.assign(buckets, 0);
	const std::size_t mask = buckets - 1;
	for (std::size_t at = 0; at < _interned.size(); ++at) {
		const std::uint64_t hash = tl::hash_bytes(_spec->built_view(_interned[at]));
		const auto folded = static_cast<std::uint32_t>(hash ^ (hash >> 32));
		std::size_t i = folded & mask;
		while (_index[i] != 0)
			i = (i + 1) & mask;
		_index[i] = (std::uint64_t{folded} << 32) | (at + 1);
	}
}

text builder::intern(std::string_view s) {
	if (s.empty())
		return {};
	// THE SAME BYTES AT THE SAME ADDRESS, again: a literal, a Lua string, a
	// name the caller keeps. Checked against the text, so a buffer reused for
	// other bytes only misses.
	recent& seen = _recent[(reinterpret_cast<std::uintptr_t>(s.data()) >> 3) % kRecent];
	if (seen.data == s.data() && seen.made.length == s.size()
	    && _spec->built_view(seen.made) == s)
		return seen.made;
	const text made = intern_hashed(s);
	seen = recent{s.data(), made};
	return made;
}

text builder::intern_hashed(std::string_view s) {
	if ((_interned.size() + 1) * 2 > _index.size())
		rehash(_index.empty() ? 64 : _index.size() * 2);
	const std::uint64_t hash = tl::hash_bytes(s);
	const auto folded = static_cast<std::uint32_t>(hash ^ (hash >> 32));
	const std::size_t mask = _index.size() - 1;
	std::size_t i = folded & mask;
	for (; _index[i] != 0; i = (i + 1) & mask) {
		if (static_cast<std::uint32_t>(_index[i] >> 32) != folded)
			continue;
		const text seen = _interned[static_cast<std::uint32_t>(_index[i]) - 1];
		if (_spec->built_view(seen) == s)
			return seen;
	}
	const text made{static_cast<std::uint32_t>(_spec->_text.size()),
	                static_cast<std::uint32_t>(s.size())};
	_spec->_text.append(s);
	_interned.push_back(made);
	_index[i] = (std::uint64_t{folded} << 32) | _interned.size();
	return made;
}

builder::node_id builder::subcommand(node_id parent, std::string_view name,
                                     std::string_view description) {
	const auto id = static_cast<node_id>(_nodes.size());
	pending_node& made = _nodes.emplace_back();
	made.name = intern(name);
	made.description = intern(description);
	made.parent = parent;
	return id;
}

void builder::set_node_flags(node_id at, std::uint8_t flags) { _nodes[at].flags = flags; }

void builder::describe(node_id at, std::string_view description) {
	_nodes[at].description = intern(description);
}

builder::option_id builder::option(node_id at, std::span<const std::string_view> names,
                                   std::string_view description, value_id takes,
                                   std::uint8_t flags) {
	const auto id = static_cast<option_id>(_options.size());
	pending_option& made = _options.emplace_back();
	made.node = at;
	made.first_name = static_cast<index>(_names.size());
	for (const std::string_view name : names)
		if (!name.empty())
			_names.push_back(intern(name));
	made.name_count = static_cast<std::uint32_t>(_names.size() - made.first_name);
	made.description = intern(description);
	made.value = takes;
	made.flags = flags;
	return id;
}

void builder::exclusive(option_id a, option_id b) {
	if (a != b)
		_exclusions.push_back(pending_link{a, b, pending_link::kind::both_ways});
}

void builder::excluded_by(option_id a, option_id b) {
	_exclusions.push_back(pending_link{a, b, pending_link::kind::excluded_by});
}

void builder::needs(option_id a, option_id b) {
	_exclusions.push_back(pending_link{a, b, pending_link::kind::needs});
}

bool builder::spelled(option_id o, std::string_view name) const noexcept {
	const pending_option& one = _options[o];
	for (index n = one.first_name; n < one.first_name + one.name_count; ++n)
		if (_spec->built_view(_names[n]) == name)
			return true;
	return false;
}

builder::value_id builder::value(sources from, std::string_view placeholder) {
	const auto id = static_cast<value_id>(_values.size());
	spec::value& made = _values.emplace_back();
	made.from = from;
	made.placeholder = intern(placeholder);
	return id;
}

void builder::suits(value_id to, std::string_view names) {
	_values[to].suits = intern(names);
}

void builder::choice(value_id to, std::string_view label, std::string_view description) {
	if (!label.empty())
		_choices.push_back(pending_choice{to, spec::choice{intern(label), intern(description)}});
}

void builder::dynamic(value_id to, std::uint32_t id) { _values[to].dynamic = id; }

void builder::positional(node_id at, value_id v) { _positionals.push_back(pending_pair{at, v}); }

void builder::rest(node_id at, value_id v) { _nodes[at].rest = v; }

namespace {

// Each count becomes where its key's run starts: a counting sort's prefix sum.
void runs_from_counts(tl::vector<index>& counts) noexcept {
	index sum = 0;
	for (index& at : counts) {
		const index here = at;
		at = sum;
		sum += here;
	}
}

// An exact-sized copy, for a vector that grew while building and is only read
// from now on.
template <typename T>
void fit(tl::vector<T>& v) {
	if (v.capacity() == v.size())
		return;
	tl::vector<T> exact;
	exact.reserve(v.size());
	exact.append(v.data(), v.size());
	v = std::move(exact);
}

} // namespace

tl::unique<command_spec> builder::finish() {
	command_spec& out = *_spec;
	const std::size_t node_total = _nodes.size();
	const std::size_t option_total = _options.size();

	// THE CHILDREN of each node as one run, by a counting sort on the parent;
	// each run then sorted by name for `find_child`'s binary search.
	tl::vector<index> child_first(node_total + 1, 0);
	for (std::size_t n = 1; n < node_total; ++n)
		++child_first[_nodes[n].parent];
	runs_from_counts(child_first);
	tl::vector<node_id> children(node_total, 0);
	tl::vector<index> fill{child_first};
	for (std::size_t n = 1; n < node_total; ++n)
		children[fill[_nodes[n].parent]++] = static_cast<node_id>(n);
	for (std::size_t n = 0; n < node_total; ++n)
		if (child_first[n + 1] - child_first[n] > 1)
			std::sort(children.data() + child_first[n], children.data() + child_first[n + 1],
			          [&](node_id a, node_id b) {
				          return out.built_view(_nodes[a].name) < out.built_view(_nodes[b].name);
			          });

	// THE NODES, BREADTH FIRST, so a node's children are one run of the spec.
	tl::vector<node_id> order;
	order.reserve(node_total);
	tl::vector<index> laid(node_total, kNone);
	order.push_back(root);
	laid[root] = 0;
	for (std::size_t at = 0; at < order.size(); ++at) {
		const node_id parent = order[at];
		for (index c = child_first[parent]; c < child_first[parent + 1]; ++c) {
			laid[children[c]] = static_cast<index>(order.size());
			order.push_back(children[c]);
		}
	}

	// THE OPTIONS, node by node in laid order, each node's in the order given.
	tl::vector<index> option_first(node_total + 1, 0);
	for (const pending_option& one : _options)
		++option_first[laid[one.node]];
	runs_from_counts(option_first);
	tl::vector<index> option_laid(option_total, 0);
	fill = option_first;
	for (std::size_t o = 0; o < option_total; ++o)
		option_laid[o] = fill[laid[_options[o].node]]++;

	// Their exclusions - both ways, or one - and their requirements, each
	// option's run without repeats: room for every link at both ends, the
	// exclusions filled from the front and the requirements kept apart.
	using link = pending_link::kind;
	tl::vector<index> exclusion_first(option_total + 1, 0);
	for (const pending_link& pair : _exclusions) {
		++exclusion_first[option_laid[pair.a]];
		if (pair.what == link::both_ways)
			++exclusion_first[option_laid[pair.b]];
	}
	runs_from_counts(exclusion_first);
	tl::vector<std::uint32_t> exclusion_count(option_total, 0);
	tl::vector<std::uint32_t> requirement_count(option_total, 0);
	tl::vector<index> excluded(exclusion_first[option_total], 0);
	tl::vector<index> required(exclusion_first[option_total], 0);
	const auto exclude = [&](index from, index other) {
		index* const run = excluded.data() + exclusion_first[from];
		for (std::uint32_t i = 0; i < exclusion_count[from]; ++i)
			if (run[i] == other)
				return;
		run[exclusion_count[from]++] = other;
	};
	const auto require = [&](index from, index other) {
		index* const run = required.data() + exclusion_first[from];
		for (std::uint32_t i = 0; i < requirement_count[from]; ++i)
			if (run[i] == other)
				return;
		if (requirement_count[from] < 0xFFu)
			run[requirement_count[from]++] = other;
	};
	for (const pending_link& pair : _exclusions) {
		switch (pair.what) {
			case link::both_ways:
				exclude(option_laid[pair.a], option_laid[pair.b]);
				exclude(option_laid[pair.b], option_laid[pair.a]);
				break;
			case link::excluded_by:
				exclude(option_laid[pair.a], option_laid[pair.b]);
				break;
			case link::needs:
				require(option_laid[pair.a], option_laid[pair.b]);
				break;
		}
	}

	out._options.resize(option_total);
	for (std::size_t o = 0; o < option_total; ++o) {
		const pending_option& from = _options[o];
		spec::option& made = out._options[option_laid[o]];
		made.first_name = from.first_name;
		made.name_count = from.name_count;
		made.description = from.description;
		made.value = from.value;
		made.flags = from.flags;
	}
	std::size_t exclusion_total = 0;
	for (std::size_t o = 0; o < option_total; ++o)
		exclusion_total += exclusion_count[o] + requirement_count[o];
	out._exclusions.reserve(exclusion_total);
	for (std::size_t o = 0; o < option_total; ++o) {
		spec::option& made = out._options[o];
		made.first_exclusion = static_cast<index>(out._exclusions.size());
		made.exclusion_count = exclusion_count[o];
		made.requirement_count = static_cast<std::uint8_t>(requirement_count[o]);
		out._exclusions.append(excluded.data() + exclusion_first[o], exclusion_count[o]);
		out._exclusions.append(required.data() + exclusion_first[o], requirement_count[o]);
	}
	// The spellings stay where they were given: a run per option already.
	out._names = std::move(_names);
	fit(out._names);

	// THE VALUES, in id order, so an option's and a node's value ids stand;
	// their choices by a counting sort on the value.
	tl::vector<index> choice_first(_values.size() + 1, 0);
	for (const pending_choice& one : _choices)
		++choice_first[one.to];
	runs_from_counts(choice_first);
	out._choices.resize(_choices.size());
	fill = choice_first;
	for (const pending_choice& one : _choices)
		out._choices[fill[one.to]++] = one.one;
	for (std::size_t v = 0; v < _values.size(); ++v) {
		_values[v].first_choice = choice_first[v];
		_values[v].choice_count = choice_first[v + 1] - choice_first[v];
	}
	out._values = std::move(_values);
	fit(out._values);

	// THE POSITIONALS, node by node, each node's in the order given.
	tl::vector<index> positional_first(node_total + 1, 0);
	for (const pending_pair& pair : _positionals)
		++positional_first[laid[pair.a]];
	runs_from_counts(positional_first);
	out._positionals.resize(_positionals.size());
	fill = positional_first;
	for (const pending_pair& pair : _positionals)
		out._positionals[fill[laid[pair.a]]++] = pair.b;

	out._nodes.reserve(node_total);
	for (std::size_t at = 0; at < node_total; ++at) {
		const node_id id = order[at];
		const pending_node& from = _nodes[id];
		node& made = out._nodes.emplace_back();
		made.name = from.name;
		made.description = from.description;
		made.parent = from.parent == kNone ? kNone : laid[from.parent];
		made.first_option = option_first[at];
		made.option_count = option_first[at + 1] - option_first[at];
		made.child_count = child_first[id + 1] - child_first[id];
		made.first_child = made.child_count == 0 ? 0 : laid[children[child_first[id]]];
		made.first_positional = positional_first[at];
		made.positional_count = positional_first[at + 1] - positional_first[at];
		made.rest = from.rest;
		made.flags = from.flags;
	}

	if (out._text.capacity() > out._text.size()) {
		tl::small_string exact;
		exact.reserve(out._text.size());
		exact.append(std::string_view{out._text});
		out._text = std::move(exact);
	}
	out.seal();
	return std::move(_spec);
}

bool suits_a(std::string_view name, std::string_view suits) noexcept {
	const auto fold = [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + ('a' - 'A')) : c; };
	while (!suits.empty()) {
		const std::string_view one = suits.substr(0, suits.find(' '));
		suits.remove_prefix(std::min(one.size() + 1, suits.size()));
		if (one.empty())
			continue;
		if (one.front() != '.') {
			if (name == one)
				return true;
			continue;
		}
		if (name.size() <= one.size())
			continue;
		std::size_t at = 0;
		while (at < one.size() && fold(name[name.size() - one.size() + at]) == fold(one[at]))
			++at;
		if (at == one.size())
			return true;
	}
	return false;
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
				if ((spec.at(child).flags & node_deferred) != 0) {
					out.deferred = child;
					return;
				}
				continue;
			}
		}
		++operands;
	}

	out.operand = operands;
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
	out.subcommand = operands == 0 && spec.at(out.node).child_count != 0;
}

} // namespace lesh::spec
