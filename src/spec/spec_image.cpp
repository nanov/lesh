#include "spec/spec_image.h"

#include "leshtl/hash.h"

#include <cstddef>
#include <cstring>
#include <type_traits>

namespace lesh::spec {

namespace {

constexpr char kMagic[8] = {'l', 'e', 's', 'h', '-', 's', 'p', 'c'};
constexpr std::uint32_t kByteOrder = 0x01020304u;

static_assert(sizeof(text) == 8 && sizeof(index) == 4);
// No row has a byte that is not a field: an image is deterministic, and no
// undefined byte reaches the disk.
static_assert(std::has_unique_object_representations_v<node>
              && std::has_unique_object_representations_v<option>
              && std::has_unique_object_representations_v<value>
              && std::has_unique_object_representations_v<choice>
              && std::has_unique_object_representations_v<text>);
static_assert(sizeof(node) < 256 && sizeof(option) < 256 && sizeof(value) < 256
              && sizeof(choice) < 256);
constexpr std::uint32_t kRowSizes = static_cast<std::uint32_t>(sizeof(node))
                                    | static_cast<std::uint32_t>(sizeof(option)) << 8
                                    | static_cast<std::uint32_t>(sizeof(value)) << 16
                                    | static_cast<std::uint32_t>(sizeof(choice)) << 24;

struct header {
	char magic[8];
	std::uint64_t checksum;  // of every byte after it
	std::uint32_t byte_order;
	std::uint32_t format;
	std::uint32_t row_sizes;
	std::uint32_t total;
	std::uint32_t key_size;
	std::uint32_t extra_size;
	std::uint32_t counts[command_spec::kTables];
};
static_assert(sizeof(header) % 8 == 0);
constexpr std::size_t kChecked = offsetof(header, byte_order);

constexpr std::size_t kRowSize[command_spec::kTables] = {
	1, sizeof(node), sizeof(option), sizeof(text), sizeof(value), sizeof(choice), sizeof(index),
	sizeof(index),
};

[[nodiscard]] constexpr std::uint64_t align8(std::uint64_t n) noexcept { return (n + 7) & ~std::uint64_t{7}; }

// Where each section starts, from the header's sizes; the end in `end`.
struct layout {
	std::uint64_t key = 0;
	std::uint64_t extra = 0;
	std::uint64_t table[command_spec::kTables] = {};
	std::uint64_t end = 0;
};

[[nodiscard]] layout lay_out(std::uint32_t key_size, std::uint32_t extra_size,
                             const std::uint32_t (&counts)[command_spec::kTables]) noexcept {
	layout out;
	std::uint64_t at = sizeof(header);
	out.key = at;
	at = align8(at + key_size);
	out.extra = at;
	at = align8(at + extra_size);
	for (std::size_t t = 0; t < command_spec::kTables; ++t) {
		out.table[t] = at;
		at = align8(at + std::uint64_t{counts[t]} * kRowSize[t]);
	}
	out.end = at;
	return out;
}

// Every index and text run inside its table; every parent before its child.
[[nodiscard]] bool rows_hold(const command_spec::rows& r) noexcept {
	const std::uint64_t text_size = r.counts[command_spec::kText];
	const auto text_ok = [&](text t) { return std::uint64_t{t.at} + t.length <= text_size; };
	const auto run_ok = [&](index first, std::uint32_t count, command_spec::table in) {
		return std::uint64_t{first} + count <= r.counts[in];
	};
	const auto index_ok = [&](index i, command_spec::table in, bool none_ok) {
		return i < r.counts[in] || (none_ok && i == kNone);
	};
	const std::uint32_t nodes = r.counts[command_spec::kNodes];
	if (nodes == 0 || r.nodes[0].parent != kNone)
		return false;
	for (std::uint32_t n = 0; n < nodes; ++n) {
		const node& one = r.nodes[n];
		if (!text_ok(one.name) || !text_ok(one.description)
		    || (n != 0 && one.parent >= n)
		    || !run_ok(one.first_option, one.option_count, command_spec::kOptions)
		    || (one.child_count != 0
		        && (one.first_child <= n || !run_ok(one.first_child, one.child_count, command_spec::kNodes)))
		    || !run_ok(one.first_positional, one.positional_count, command_spec::kPositionals)
		    || !index_ok(one.rest, command_spec::kValues, true))
			return false;
	}
	for (std::uint32_t o = 0; o < r.counts[command_spec::kOptions]; ++o) {
		const option& one = r.options[o];
		if (!run_ok(one.first_name, one.name_count, command_spec::kNames) || !text_ok(one.description)
		    || !index_ok(one.value, command_spec::kValues, true)
		    || !run_ok(one.first_exclusion, one.exclusion_count + one.requirement_count,
		               command_spec::kExclusions))
			return false;
	}
	for (std::uint32_t i = 0; i < r.counts[command_spec::kNames]; ++i)
		if (!text_ok(r.names[i]))
			return false;
	for (std::uint32_t v = 0; v < r.counts[command_spec::kValues]; ++v) {
		const value& one = r.values[v];
		if (!run_ok(one.first_choice, one.choice_count, command_spec::kChoices) || !text_ok(one.placeholder)
		    || !text_ok(one.suits))
			return false;
	}
	for (std::uint32_t c = 0; c < r.counts[command_spec::kChoices]; ++c)
		if (!text_ok(r.choices[c].label) || !text_ok(r.choices[c].description))
			return false;
	for (std::uint32_t p = 0; p < r.counts[command_spec::kPositionals]; ++p)
		if (!index_ok(r.positionals[p], command_spec::kValues, false))
			return false;
	for (std::uint32_t e = 0; e < r.counts[command_spec::kExclusions]; ++e)
		if (!index_ok(r.exclusions[e], command_spec::kOptions, false))
			return false;
	return true;
}

} // namespace

void write_image(const command_spec& spec, std::string_view key, std::span<const std::byte> extra,
                 tl::vector<std::byte>& out) {
	const command_spec::rows& r = spec.table_rows();
	header h{};
	std::memcpy(h.magic, kMagic, sizeof kMagic);
	h.byte_order = kByteOrder;
	h.format = kFormatVersion;
	h.row_sizes = kRowSizes;
	h.key_size = static_cast<std::uint32_t>(key.size());
	h.extra_size = static_cast<std::uint32_t>(extra.size());
	std::memcpy(h.counts, r.counts, sizeof h.counts);
	const layout at = lay_out(h.key_size, h.extra_size, h.counts);
	h.total = static_cast<std::uint32_t>(at.end);

	const std::size_t base = out.size();
	out.resize(base + at.end);
	std::byte* const image = out.data() + base;
	std::memset(image, 0, at.end);  // the padding between sections
	const auto put = [&](std::uint64_t offset, const void* from, std::size_t bytes) {
		if (bytes != 0)
			std::memcpy(image + offset, from, bytes);
	};
	put(at.key, key.data(), key.size());
	put(at.extra, extra.data(), extra.size());
	const void* const tables[command_spec::kTables] = {r.text,   r.nodes,   r.options,     r.names,
	                                                   r.values, r.choices, r.positionals, r.exclusions};
	for (std::size_t t = 0; t < command_spec::kTables; ++t)
		put(at.table[t], tables[t], std::size_t{r.counts[t]} * kRowSize[t]);
	// The checksum covers the header after it, so the header goes in first.
	std::memcpy(image, &h, sizeof h);
	h.checksum = tl::hash_bytes(std::string_view{reinterpret_cast<const char*>(image) + kChecked,
	                                             static_cast<std::size_t>(at.end) - kChecked});
	std::memcpy(image + offsetof(header, checksum), &h.checksum, sizeof h.checksum);
}

tl::unique<command_spec> read_image(const void* image, std::size_t size, std::string_view key,
                                    std::span<const std::byte>& extra,
                                    command_spec::image_release release) {
	if (size < sizeof(header) || (reinterpret_cast<std::uintptr_t>(image) & 7) != 0)
		return nullptr;
	const auto* bytes = static_cast<const std::byte*>(image);
	header h;
	std::memcpy(&h, image, sizeof h);
	if (std::memcmp(h.magic, kMagic, sizeof kMagic) != 0 || h.byte_order != kByteOrder
	    || h.format != kFormatVersion || h.row_sizes != kRowSizes || h.total != size
	    || h.key_size != key.size())
		return nullptr;
	const layout at = lay_out(h.key_size, h.extra_size, h.counts);
	if (at.end != size)
		return nullptr;
	if (key.size() != 0 && std::memcmp(bytes + at.key, key.data(), key.size()) != 0)
		return nullptr;
	if (tl::hash_bytes(std::string_view{reinterpret_cast<const char*>(bytes) + kChecked, size - kChecked})
	    != h.checksum)
		return nullptr;
	command_spec::rows r;
	std::memcpy(r.counts, h.counts, sizeof r.counts);
	r.text = reinterpret_cast<const char*>(bytes + at.table[command_spec::kText]);
	r.nodes = reinterpret_cast<const node*>(bytes + at.table[command_spec::kNodes]);
	r.options = reinterpret_cast<const option*>(bytes + at.table[command_spec::kOptions]);
	r.names = reinterpret_cast<const text*>(bytes + at.table[command_spec::kNames]);
	r.values = reinterpret_cast<const value*>(bytes + at.table[command_spec::kValues]);
	r.choices = reinterpret_cast<const choice*>(bytes + at.table[command_spec::kChoices]);
	r.positionals = reinterpret_cast<const index*>(bytes + at.table[command_spec::kPositionals]);
	r.exclusions = reinterpret_cast<const index*>(bytes + at.table[command_spec::kExclusions]);
	if (!rows_hold(r))
		return nullptr;
	extra = std::span<const std::byte>{bytes + at.extra, h.extra_size};
	return adopt_rows(r, image, size, release);
}

} // namespace lesh::spec
