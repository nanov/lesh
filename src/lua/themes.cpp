#include "lua/themes.h"

#include <algorithm>
#include <dirent.h>

namespace lesh::lua {

namespace {

constexpr std::string_view kFolder = "/prompts";
constexpr std::string_view kEnding = ".lua";

} // namespace

bool theme_name_ok(std::string_view name) noexcept {
	return !name.empty() && name.front() != '.' && name.find("..") == std::string_view::npos
	    && std::ranges::none_of(name, [](unsigned char c) { return c == '/' || c < 0x20 || c == 0x7F; });
}

tl::small_string theme_path(std::string_view config, std::string_view name) {
	tl::small_string path;
	if (config.empty())
		return path;
	path.reserve(config.size() + kFolder.size() + 1 + name.size() + kEnding.size());
	path.append(config).append(kFolder).append("/").append(name).append(kEnding);
	return path;
}

void own_themes(std::string_view config, tl::vector<tl::small_string>& into) {
	if (config.empty())
		return;
	const std::size_t first = into.size();
	const tl::small_string folder = tl::small_string{config} + kFolder;
	DIR* const all = ::opendir(folder.c_str());
	if (all == nullptr)
		return;
	while (const struct ::dirent* const one = ::readdir(all)) {
		std::string_view name{one->d_name};
		if (!name.ends_with(kEnding))
			continue;
		name.remove_suffix(kEnding.size());
		if (theme_name_ok(name))
			into.emplace_back(name);
	}
	::closedir(all);
	std::sort(into.begin() + first, into.end(), [](const tl::small_string& a, const tl::small_string& b) {
		return std::string_view{a} < std::string_view{b};
	});
}

} // namespace lesh::lua
