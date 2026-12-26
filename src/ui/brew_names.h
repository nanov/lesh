#pragma once

// WHAT HOMEBREW HAS INSTALLED (#407), for `brew uninstall`, `upgrade`, `info`, `services
// start` and the others that take one: the folders in its Cellar and its Caskroom, each
// with the version, and the taps for `untap`. brew itself takes a third of a second to
// say that, so it is not run.

#include "leshtl/small_string.h"
#include "leshtl/vector.h"
#include "ui/background_names.h"

#include <cstdint>

namespace lesh::ui {

class brew_names final : public background_names {
public:
	bool complete(const provider_request& request, provider_sink& sink) const override;

private:
	enum class kind : std::uint8_t { formula, cask, tap };
	struct run {
		std::uint32_t at = 0;
		std::uint32_t length = 0;
	};
	struct row {
		run name;
		run version;
		kind is;
	};
	static constexpr std::size_t k_a_piece = 64;
	static constexpr std::size_t k_most = 20000;

	bool prepare(const provider_request& request) override;
	bool read(bool begins) override;
	void forget() noexcept override;
	void list(std::string_view directory, std::string_view before, kind is);
	void find_version(row& one);
	run keep(std::string_view text);
	[[nodiscard]] std::string_view view(const run& one) const noexcept {
		return std::string_view{_text}.substr(one.at, one.length);
	}

	tl::small_string _wanted;  // `$HOMEBREW_PREFIX`
	tl::small_string _prefix;
	slow_paths* _slow = nullptr;
	tl::small_string _text;
	tl::vector<row> _rows;
	std::size_t _looked_at = 0;
};

} // namespace lesh::ui
