#include "substrate/stack_room.h"

#include <cstdint>
#include <sys/resource.h>

namespace lesh::stack_room {

constinit char* g_floor = nullptr;
constinit bool g_ended = false;

namespace {

constinit char* g_main_top = nullptr;
constinit char* g_main_floor = nullptr;

char* main_floor() noexcept {
	// No limit still ends somewhere. Linux keeps far more than this free below
	// an unlimited stack.
	constexpr std::size_t kUnlimited = std::size_t{1} << 30;
	struct rlimit limit{};
	if (::getrlimit(RLIMIT_STACK, &limit) != 0)
		return nullptr;
	const std::size_t size = limit.rlim_cur == RLIM_INFINITY || limit.rlim_cur > kUnlimited
	                             ? kUnlimited
	                             : static_cast<std::size_t>(limit.rlim_cur);
	return floor_of(g_main_top - size, size);
}

} // namespace

char* floor_of(const void* base, std::size_t size) noexcept {
	const std::size_t kept = size / 2 < kReserve ? size / 2 : kReserve;
	return static_cast<char*>(const_cast<void*>(base)) + kept;
}

void start_main(const char* highest) noexcept {
	// arm64's page. Where pages are smaller the top comes out up to three of
	// them too high, and so does the floor, which is the safe side.
	constexpr std::uintptr_t kPage = 16384;
	const auto at = reinterpret_cast<std::uintptr_t>(highest);
	g_main_top = const_cast<char*>(highest) + ((kPage - at % kPage) % kPage);
	g_main_floor = main_floor();
	g_floor = g_main_floor;
}

void limit_changed() noexcept {
	if (g_main_top == nullptr)
		return;
	char* now = main_floor();
#if defined(__APPLE__)
	// macOS takes no page back from a running process when the limit goes down:
	// the new one is for the programs it starts.
	if (now > g_main_floor)
		now = g_main_floor;
#endif
	if (g_floor == g_main_floor)
		g_floor = now;
	g_main_floor = now;
}

void leave() noexcept {
	g_floor = g_main_floor;
}

} // namespace lesh::stack_room
