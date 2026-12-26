#pragma once

// WHAT A CARGO PROJECT HAS (#407): the packages of the workspace, and of each its
// programs, examples, tests, benches, features and dependencies.
//
// CARGO IS NOT ASKED. `cargo metadata` takes long and may want the network. The
// `Cargo.toml` files are read, and beside them the names in the folders where Cargo
// finds a target that no file names (`src/bin`, `examples`, `tests`, `benches`).

#include "leshtl/small_string.h"
#include "leshtl/vector.h"
#include "ui/background_names.h"

#include <cstdint>

namespace lesh::ui {

class cargo_names final : public background_names {
public:
	bool complete(const provider_request& request, provider_sink& sink) const override;

	enum class kind : std::uint8_t { bin, example, test, bench, feature, normal, dev, build };

private:
	struct run {
		std::uint32_t at = 0;
		std::uint32_t length = 0;
	};
	struct package {
		run name;
		run about;
	};
	struct row {
		run name;
		run about;
		std::uint32_t of = 0;  // its package
		kind is = kind::bin;
	};
	static constexpr std::uint32_t k_none = UINT32_MAX;
	static constexpr std::size_t k_most_text = std::size_t{1} << 20;
	static constexpr std::size_t k_most_packages = 2000;

	bool prepare(const provider_request& request) override;
	bool read(bool begins) override;
	void forget() noexcept override;

	// Reads the manifest in `directory`. False when it has none, or when it is no
	// workspace and `only_workspace` asks for one.
	bool take_manifest(std::string_view directory, bool only_workspace);
	void find_targets(std::string_view directory, std::uint32_t of, std::string_view claimed, std::string_view off);
	void expand(const tl::small_string& base, std::string_view pattern, int depth);
	[[nodiscard]] bool excluded(std::string_view directory) const;
	void add(kind is, std::string_view name, std::string_view about, std::uint32_t of);
	run keep(std::string_view text);
	[[nodiscard]] std::string_view view(const run& one) const noexcept {
		return std::string_view{_text}.substr(one.at, one.length);
	}

	tl::small_string _wanted;  // where to look; behind a `!` there and not above it
	tl::small_string _asked;   // `prepare`'s, kept for its capacity
	slow_paths* _slow = nullptr;
	enum class stage : std::uint8_t { nearest, above, patterns, members } _at = stage::nearest;
	tl::small_string _folder;     // of the nearest manifest
	tl::small_string _above;      // the folder looked at for the workspace
	tl::small_string _root;       // the workspace's
	tl::small_string _members;    // its patterns, one a line
	tl::small_string _exclude;    // folders, one a line
	tl::vector<tl::small_string> _folders;
	std::size_t _next = 0;
	std::uint32_t _current = k_none;  // the package the command is in
	tl::small_string _text;
	tl::vector<package> _packages;
	tl::vector<row> _rows;
};

} // namespace lesh::ui
