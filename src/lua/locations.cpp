#include "lua/locations.h"
#include "leshtl/small_string.h"

#include <cstdlib>

namespace lesh::lua {

namespace {

tl::small_string xdg_home(const char* variable, const char* home_default) {
	if (const char* xdg = std::getenv(variable); xdg != nullptr && xdg[0] == '/')
		return xdg;
	if (const char* home = std::getenv("HOME"); home != nullptr && home[0] != '\0')
		return tl::small_string{home} + home_default;
	return {};
}

} // namespace

locations locations::from_environment() {
	locations out;
	if (tl::small_string config = xdg_home("XDG_CONFIG_HOME", "/.config"); !config.empty())
		out.config = std::move(config) + "/lesh";
	if (tl::small_string cache = xdg_home("XDG_CACHE_HOME", "/.cache"); !cache.empty())
		out.cache = std::move(cache) + "/lesh/luac";
	return out;
}

} // namespace lesh::lua
