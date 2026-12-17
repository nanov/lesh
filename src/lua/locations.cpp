#include "lua/locations.h"

#include <cstdlib>

namespace lesh::lua {

namespace {

std::string xdg_home(const char* variable, const char* home_default) {
	if (const char* xdg = std::getenv(variable); xdg != nullptr && xdg[0] == '/')
		return xdg;
	if (const char* home = std::getenv("HOME"); home != nullptr && home[0] != '\0')
		return std::string{home} + home_default;
	return {};
}

} // namespace

locations locations::from_environment() {
	locations out;
	if (std::string config = xdg_home("XDG_CONFIG_HOME", "/.config"); !config.empty())
		out.config = std::move(config) + "/lesh";
	if (std::string cache = xdg_home("XDG_CACHE_HOME", "/.cache"); !cache.empty())
		out.cache = std::move(cache) + "/lesh/luac";
	return out;
}

} // namespace lesh::lua
