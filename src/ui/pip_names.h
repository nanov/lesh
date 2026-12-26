#pragma once

// THE PYTHON PACKAGES THAT ARE INSTALLED (#407), for `pip uninstall`, `show` and
// `install -U`: the names of the `*.dist-info` folders in the `site-packages` of the
// `pip` that the command would run. No package's file is opened, and no Python started.

#include "leshtl/small_string.h"
#include "leshtl/vector.h"
#include "ui/background_names.h"

#include <cstdint>

namespace lesh::ui {

// `pip`, `pip3`, `pip3.14`.
[[nodiscard]] bool is_pip(std::string_view command) noexcept;

class pip_names final : public background_names {
public:
	bool complete(const provider_request& request, provider_sink& sink) const override;

private:
	struct row {
		tl::small_string name;
		tl::small_string version;
	};
	static constexpr std::size_t k_most = 20000;

	bool prepare(const provider_request& request) override;
	bool read(bool begins) override;
	void forget() noexcept override;
	void find_folders();
	void add_prefix(std::string_view prefix, std::string_view version);
	void take(std::string_view folder);

	tl::small_string _wanted;  // the program, `$HOME` and `$PATH`, one a line
	tl::small_string _asked;   // `prepare`'s, kept for its capacity
	slow_paths* _slow = nullptr;
	tl::vector<tl::small_string> _folders;
	std::size_t _next = 0;
	tl::vector<row> _rows;
};

} // namespace lesh::ui
