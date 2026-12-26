#pragma once

// THE COMMAND SPEC (#407 phase 1, ADR-0026): what a command accepts, in one
// compact form every completion source compiles into.
//
// A spec is a tree of NODES - the command, its subcommands, theirs - and each
// node has OPTIONS (every spelling, a description, the value it takes) and
// OPERANDS (a value per position, then one for the rest). A VALUE says where
// its candidates come from: a fixed list of choices with descriptions, a set
// of named SOURCES the completer knows how to list (files, signals, branches,
// ...), and an id the spec's owner answers at Tab - the function escape hatch.
//
// FLAT AND INTERNED. Every table is one `tl::vector` of fixed-size rows that
// name each other by index, and every string is a run of one text buffer,
// written once however many rows name it. A node's options, children and
// positionals are contiguous runs, its children sorted by name, so a lookup is
// a binary search or a short scan and the walk at Tab allocates nothing.
//
// BUILT ONCE, READ MANY. A `builder` takes rows in any order and lays them out
// in `finish()`; the spec it returns never changes. Who builds it decides when:
// the hand-written core on its command's first Tab, a Lua table on its first
// Tab too (#407: "compiled on first use, not at init.lua load").
//
// THE MODEL IS BELOW THE UI on purpose. `resolve` - which node, option or
// operand the cursor is in - is also what a Lua builtin's help and validation
// need (#422); the candidates themselves are the UI's (`ui/spec_completion.h`).

#include "leshtl/heap.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <span>
#include <string_view>

namespace lesh::spec {

using index = std::uint32_t;
inline constexpr index kNone = 0xFFFFFFFFu;

// A run of the spec's text.
struct text {
	std::uint32_t at = 0;
	std::uint32_t length = 0;
	[[nodiscard]] bool empty() const noexcept { return length == 0; }
};

// The named sources a value lists from, as bits: a value may union several
// (`git checkout` takes a branch or a file). What each one lists is the
// completer's business; the spec only names it.
enum source : std::uint32_t {
	file = 1u << 0,
	directory = 1u << 1,
	command = 1u << 2,
	signal = 1u << 3,
	job = 1u << 4,
	variable = 1u << 5,
	alias = 1u << 6,
	function = 1u << 7,
	shell_option = 1u << 8,
	host = 1u << 9,
	branch = 1u << 10,         // a local branch
	remote_branch = 1u << 11,  // a remote-tracking branch
	remote = 1u << 12,
	widget = 1u << 13,
	keymap = 1u << 14,
	tag = 1u << 15,
	stash = 1u << 16,          // `stash@{0}` (#407)
};
using sources = std::uint32_t;
inline constexpr sources kAllSources = (1u << 17) - 1;

// The name a source is spelled by (`"file"`, `"remote_branch"`), and back;
// 0 for a name that is none.
[[nodiscard]] std::string_view source_name(source one) noexcept;
[[nodiscard]] sources source_named(std::string_view name) noexcept;

struct choice {
	text label;
	text description;
};

// What an option's value or an operand is.
struct value {
	sources from = 0;
	index first_choice = 0;
	std::uint32_t choice_count = 0;
	// The owner's escape hatch: an id it answers at Tab, or kNone.
	std::uint32_t dynamic = kNone;
	// What the help calls it (`FILE`), for #422.
	text placeholder;
	// Which files stand first in the list (#407), for `suits_a`: words, one that
	// starts with a dot the end of a name (`.ts`), any other a whole one
	// (`Makefile`). The others are listed behind them.
	text suits;
};

// Whether the file `name` is one that `suits` names; `.JPG` ends as `.jpg` does.
[[nodiscard]] bool suits_a(std::string_view name, std::string_view suits) noexcept;

// Option flags.
enum : std::uint8_t {
	// Its value only ever joins the name (`--color[=WHEN]`, `-xVAL`): the next
	// word is not its value.
	option_value_optional = 1u << 0,
	// Offered again after it was used.
	option_repeatable = 1u << 1,
	// Valid in every subcommand below the node that declares it.
	option_persistent = 1u << 2,
	// Its long spellings are offered with the `=` its value follows (#464).
	option_joins_value = 1u << 3,
	// The `--no-` form of another option: offered once `--no` was typed, so that
	// a list of options is not twice as long as what there is to say (#464).
	option_no_form = 1u << 4,
};

struct option {
	// Into `names`: every spelling, whole (`-v`, `--verbose`, `-name`).
	index first_name = 0;
	std::uint32_t name_count = 0;
	text description;
	index value = kNone;  // the value it takes, or kNone for a flag
	// Into `exclusions`: the options it cannot be used with, then - the next
	// `requirement_count` entries of the same run - the options one of which
	// must have been used before it is offered (#407 phase 5: fish's
	// `__fish_contains_opt` as a condition).
	index first_exclusion = 0;
	std::uint32_t exclusion_count = 0;
	std::uint8_t flags = 0;
	std::uint8_t requirement_count = 0;
	// The padding, named so it is zero: a row is written to the spec cache
	// byte for byte (#407 phase 4), and no byte of it is left undefined.
	std::uint8_t spare[2] = {};

	[[nodiscard]] bool takes_value() const noexcept { return value != kNone; }
};

// Node flags.
enum : std::uint8_t {
	// The options declared here are only what parsing needs (which ones take a
	// value): an option word being completed is passed down a tier, to a
	// source that knows them all.
	node_options_incomplete = 1u << 0,
	// Never offered as a subcommand, though a word that names it descends into
	// it: a fish file's `__fish_seen_subcommand_from start` makes `start` a
	// node with options of its own, while the word itself is one of the
	// parent's operands (#407 phase 3).
	node_hidden = 1u << 1,
	// Only its name and description are built: the rest - options, operands,
	// children - is the owner's to build on the first descent into it
	// (`owner_hooks::expand`). A large Lua table compiles one subtree at a time
	// (#407 phase 3).
	node_deferred = 1u << 2,
};

struct node {
	text name;
	text description;
	index parent = kNone;
	index first_option = 0;
	std::uint32_t option_count = 0;
	index first_child = 0;  // sorted by name
	std::uint32_t child_count = 0;
	index first_positional = 0;  // into `positionals`: a value per operand
	std::uint32_t positional_count = 0;
	// Every operand past the positionals. kNone: undeclared - the operand is
	// passed down a tier, as a command with no spec is.
	index rest = kNone;
	std::uint8_t flags = 0;
	std::uint8_t spare[3] = {};  // as `option::spare`
};

class command_spec {
public:
	command_spec() = default;
	~command_spec();
	LESH_TL_CLASS_HEAP

	command_spec(const command_spec&) = delete;
	command_spec& operator=(const command_spec&) = delete;

	[[nodiscard]] std::string_view view(text t) const noexcept {
		return std::string_view{_rows.text + t.at, t.length};
	}

	[[nodiscard]] const node& at(index n) const noexcept { return _rows.nodes[n]; }
	[[nodiscard]] const option& option_at(index o) const noexcept { return _rows.options[o]; }
	[[nodiscard]] const value& value_at(index v) const noexcept { return _rows.values[v]; }
	[[nodiscard]] std::span<const text> names(const option& o) const noexcept {
		return {_rows.names + o.first_name, o.name_count};
	}
	[[nodiscard]] std::span<const choice> choices(const value& v) const noexcept {
		return {_rows.choices + v.first_choice, v.choice_count};
	}
	[[nodiscard]] std::span<const index> exclusions(const option& o) const noexcept {
		return {_rows.exclusions + o.first_exclusion, o.exclusion_count};
	}
	[[nodiscard]] std::span<const index> requirements(const option& o) const noexcept {
		return {_rows.exclusions + o.first_exclusion + o.exclusion_count, o.requirement_count};
	}
	// The value of operand `n` (0-based) of node `at`, or kNone.
	[[nodiscard]] index operand_value(index at, std::uint32_t n) const noexcept {
		const node& one = _rows.nodes[at];
		return n < one.positional_count ? _rows.positionals[one.first_positional + n] : one.rest;
	}

	// The child of `parent` named `name`, or kNone. A binary search.
	[[nodiscard]] index find_child(index parent, std::string_view name) const noexcept;

	// How `word` names an option valid at `at` (its own, then its ancestors'
	// persistent ones): exactly, or with its value joined - `--name=value`
	// (`joined` the offset of the value), `-xVALUE` for a two-byte name that
	// takes one. kNone when it names none.
	[[nodiscard]] index find_option(index at, std::string_view word, std::size_t& joined) const noexcept;

	[[nodiscard]] std::size_t node_count() const noexcept { return _rows.counts[kNodes]; }
	[[nodiscard]] std::size_t option_count() const noexcept { return _rows.counts[kOptions]; }
	// What the spec holds, in bytes: the measure ADR-0026 quotes.
	[[nodiscard]] std::size_t bytes() const noexcept;

	// THE ROWS, WHEREVER THEY ARE (#407 phase 4). A built spec's rows are its
	// own vectors; a spec read from a compiled image (`spec/spec_image.h`) -
	// the on-disk cache, later the bundled Fig specs - reads them in place,
	// from the image's bytes, and copies nothing. Every accessor above reads
	// through these pointers, so the two are one type to every reader.
	enum table : std::uint8_t {
		kText, kNodes, kOptions, kNames, kValues, kChoices, kPositionals, kExclusions, kTables
	};
	struct rows {
		const char* text = nullptr;
		const node* nodes = nullptr;
		const option* options = nullptr;
		const spec::text* names = nullptr;
		const value* values = nullptr;
		const choice* choices = nullptr;
		const index* positionals = nullptr;
		const index* exclusions = nullptr;
		// Rows per table; bytes for `kText`.
		std::uint32_t counts[kTables] = {};
	};
	[[nodiscard]] const rows& table_rows() const noexcept { return _rows; }

	// Releases an image a spec reads in place: called once, with the image,
	// when the spec is destroyed.
	using image_release = void (*)(const void* image, std::size_t size) noexcept;

private:
	friend class builder;
	friend tl::unique<command_spec> adopt_rows(const rows& rows, const void* image,
	                                           std::size_t size, image_release release);

	// The text being built: `view` reads `_rows`, which `seal` points here.
	[[nodiscard]] std::string_view built_view(text t) const noexcept {
		return std::string_view{_text.data() + t.at, t.length};
	}
	// Points `_rows` at the owned vectors, once they hold the finished spec.
	void seal() noexcept;

	rows _rows;
	tl::small_string _text;
	tl::vector<node> _nodes;
	tl::vector<option> _options;
	tl::vector<text> _names;
	tl::vector<value> _values;
	tl::vector<choice> _choices;
	tl::vector<index> _positionals;
	tl::vector<index> _exclusions;
	// The image `_rows` reads, when it is not the vectors above.
	const void* _image = nullptr;
	std::size_t _image_size = 0;
	image_release _release = nullptr;
};

// A spec that reads `rows` in place, and releases `image` with `release` when
// it is destroyed (null: nothing to release). The rows are taken as they are:
// `spec/spec_image.h` checks them before it calls this.
[[nodiscard]] tl::unique<command_spec> adopt_rows(const command_spec::rows& rows,
                                                  const void* image, std::size_t size,
                                                  command_spec::image_release release);

// Builds a spec. Rows go in in any order; `finish` lays them out. Ids are the
// builder's and mean nothing in the finished spec except `root`.
//
// FLAT ROWS (#407 phase 2). Every pending row is a fixed-size entry of one
// `tl::vector` per kind, and what a row owns - an option's spellings, a value's
// choices, a node's children - is found in `finish` by counting, not kept in a
// vector of its own: a build costs a handful of allocations however many rows
// it has, and the finished spec's vectors are exactly the size they hold. The
// strings are interned through an index into the spec's own text, so none is
// copied twice.
class builder {
public:
	using node_id = index;
	using option_id = index;
	using value_id = index;
	static constexpr node_id root = 0;

	explicit builder(std::string_view command, std::string_view description = {});
	~builder();
	builder(const builder&) = delete;
	builder& operator=(const builder&) = delete;

	// Room for this many rows of each kind and bytes of text, so a source that
	// knows its size grows nothing while it builds. A hint: going past it costs
	// a regrowth, nothing else.
	void reserve(std::size_t nodes, std::size_t options, std::size_t values,
	             std::size_t text_bytes);

	node_id subcommand(node_id parent, std::string_view name, std::string_view description = {});
	void set_node_flags(node_id at, std::uint8_t flags);
	// A node's description, given after the node was made.
	void describe(node_id at, std::string_view description);

	// An option of `at`, spelled every way in `names`.
	option_id option(node_id at, std::span<const std::string_view> names,
	                 std::string_view description = {}, value_id takes = kNone,
	                 std::uint8_t flags = 0);
	option_id option(node_id at, std::initializer_list<std::string_view> names,
	                 std::string_view description = {}, value_id takes = kNone,
	                 std::uint8_t flags = 0) {
		return option(at, std::span<const std::string_view>{names.begin(), names.size()},
		              description, takes, flags);
	}
	// `a` and `b` exclude each other.
	void exclusive(option_id a, option_id b);
	// `a` is not offered once `b` was used; `b` is not affected. `a` may be `b`.
	void excluded_by(option_id a, option_id b);
	// `a` is offered only once `b` - or another of its requirements - was
	// used. At most 255 per option; past them the rest are dropped.
	void needs(option_id a, option_id b);
	// Whether `o` is spelled `name`; and its flags. For a source that names
	// options by spelling (a Lua table's `excludes`).
	[[nodiscard]] bool spelled(option_id o, std::string_view name) const noexcept;
	[[nodiscard]] std::uint8_t option_flags(option_id o) const noexcept { return _options[o].flags; }
	void set_option_flags(option_id o, std::uint8_t flags) noexcept { _options[o].flags = flags; }
	[[nodiscard]] std::size_t option_count() const noexcept { return _options.size(); }

	value_id value(sources from = 0, std::string_view placeholder = {});
	// The files that suit it (`value::suits`).
	void suits(value_id to, std::string_view names);
	void choice(value_id to, std::string_view label, std::string_view description = {});
	void dynamic(value_id to, std::uint32_t id);

	// The next operand of `at` is `v`; every operand past them is `rest`'s.
	void positional(node_id at, value_id v);
	void rest(node_id at, value_id v);

	// Lays the rows out. The builder is spent.
	[[nodiscard]] tl::unique<command_spec> finish();

private:
	struct pending_node {
		text name;
		text description;
		node_id parent = kNone;
		value_id rest = kNone;
		std::uint8_t flags = 0;
	};
	struct pending_option {
		node_id node = 0;
		index first_name = 0;  // into `_names`, a run per option
		std::uint32_t name_count = 0;
		text description;
		value_id value = kNone;
		std::uint8_t flags = 0;
	};
	struct pending_choice {
		value_id to = 0;
		spec::choice one;
	};
	// An exclusion (two options) or a positional (a node and its value).
	struct pending_pair {
		index a = 0;
		index b = 0;
	};
	// Between two options: what `exclusive`, `excluded_by` and `needs` say.
	struct pending_link {
		enum class kind : std::uint8_t { both_ways, excluded_by, needs };
		index a = 0;
		index b = 0;
		kind what = kind::both_ways;
	};

	[[nodiscard]] text intern(std::string_view s);
	[[nodiscard]] text intern_hashed(std::string_view s);
	void rehash(std::size_t buckets);

	// The strings interned last, by address: most of a spec's are the same
	// few given again and again (a description every option shares).
	struct recent {
		const char* data = nullptr;
		text made;
	};
	static constexpr std::size_t kRecent = 64;
	recent _recent[kRecent];

	tl::unique<command_spec> _spec;
	// The interned strings: open addressing over `_interned`, each bucket the
	// string's 32-bit hash and its position there plus one (0: empty).
	tl::vector<std::uint64_t> _index;
	tl::vector<text> _interned;
	tl::vector<pending_node> _nodes;
	tl::vector<pending_option> _options;
	tl::vector<text> _names;
	tl::vector<spec::value> _values;
	tl::vector<pending_choice> _choices;
	tl::vector<pending_link> _exclusions;
	tl::vector<pending_pair> _positionals;
};

// WHERE THE CURSOR IS, in a spec's terms: the deepest subcommand the words
// before it named, and what the word being completed is there.
struct position {
	enum class kind : std::uint8_t {
		option_name,   // a word that starts with `-`
		option_value,  // the value of `option`
		operand,       // operand number `operand` of `node`
		unknown,       // `--nosuch=`: an option this spec does not know
	};
	kind what = kind::operand;
	index node = 0;
	index option = kNone;
	// The bytes of the word before the value: 8 in `--color=al`, 2 in `-oFI`,
	// 0 when the value is a word of its own.
	std::size_t value_at = 0;
	std::uint32_t operand = 0;  // or the operands before an option
	// The operand may still name a subcommand: it is the node's first.
	bool subcommand = false;
	// `--` was seen.
	bool options_ended = false;
	// The words descended into a `node_deferred` node, and the walk stopped
	// there: the owner builds it, and the walk is done again.
	index deferred = kNone;

	// The options already used, by index (the first 1024; past them nothing is
	// remembered, and so nothing is hidden).
	static constexpr std::size_t kTracked = 1024;
	std::uint64_t used[kTracked / 64] = {};
	[[nodiscard]] bool was_used(index o) const noexcept {
		return o < kTracked && (used[o / 64] >> (o % 64) & 1u) != 0;
	}
	void mark(index o) noexcept {
		if (o < kTracked)
			used[o / 64] |= std::uint64_t{1} << (o % 64);
	}
};

// Walks `words[1..current)` - the command name first, the word being
// completed last, as a provider is given them - through `spec`.
void resolve(const command_spec& spec, std::span<const std::string_view> words, std::size_t current,
             position& out) noexcept;

// What a spec's owner answers for it, through the registry (#407): `resolve`
// the spec - building it on the first call, null when it cannot be built -
// and `dynamic` a value's escape hatch, `call` the registry's request.
// `at` is where the cursor was found: the hatch may ask which subcommand and
// which option the value is for (#407 phase 2). `expand` builds the deferred
// node `node` of `spec` and returns the spec that holds it - `spec` itself is
// then gone - or null when it cannot be built (#407 phase 3).
struct owner_hooks {
	const command_spec* (*resolve)(void* userdata) = nullptr;
	bool (*dynamic)(void* call, void* userdata, std::uint32_t id, const position& at) = nullptr;
	const command_spec* (*expand)(void* userdata, const command_spec& spec, index node) = nullptr;
};

} // namespace lesh::spec
