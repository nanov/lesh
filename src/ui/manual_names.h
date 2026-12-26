#pragma once

// THE MANUAL'S PAGES (#407), for `man`: the names of the files in the folders `man`
// itself would look in, each with its sections. `man 3 pr` offers those of section 3.
// No page is opened, so a compressed one counts as well.

#include "leshtl/heap.h"
#include "leshtl/name_table.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"
#include "ui/background_names.h"

#include <cstdint>
#include <dirent.h>

namespace lesh::ui {

class manual_names final : public background_names {
public:
	manual_names() noexcept = default;
	~manual_names() override { close(); }
	bool complete(const provider_request& request, provider_sink& sink) const override;

private:
	struct run {
		std::uint32_t at = 0;
		std::uint32_t length = 0;
	};
	struct row {
		run name;
		run sections;  // `1, 3`
	};
	static constexpr std::size_t k_a_piece = 256;
	static constexpr std::size_t k_most = 100000;

	bool prepare(const provider_request& request) override;
	bool read(bool begins) override;
	void forget() noexcept override;
	void close() noexcept;
	void find_folders();
	void add_manual(std::string_view directory);
	void take(std::string_view file);
	run keep(std::string_view text);
	[[nodiscard]] std::string_view view(const run& one) const noexcept {
		return std::string_view{_text}.substr(one.at, one.length);
	}

	tl::small_string _wanted;  // `$MANPATH`, a line feed and `$PATH`
	tl::small_string _asked;   // `prepare`'s, kept for its capacity
	slow_paths* _slow = nullptr;
	tl::vector<tl::small_string> _manuals;
	std::size_t _next_manual = 0;
	tl::vector<tl::small_string> _folders;
	std::size_t _next_folder = 0;
	DIR* _open = nullptr;
	tl::small_string _text;
	tl::vector<row> _rows;
	struct places : tl::name_table<std::uint32_t> {
		LESH_TL_CLASS_HEAP
	};
	tl::unique<places> _places;  // one more than the row; while the folders are read
};

} // namespace lesh::ui
