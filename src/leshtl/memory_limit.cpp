#include "leshtl/memory_limit.h"

#include "leshtl/heap.h"
#include "substrate/numeric.h"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>

#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#define LESH_MEMORY_LIMIT_ASAN 1
#include <sanitizer/allocator_interface.h>
#endif
#endif
#if defined(__APPLE__)
#include <libproc.h>
#include <malloc/malloc.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#elif defined(__GLIBC__)
#include <malloc.h>
#endif

namespace lesh::tl::memory_limit {

constinit bool g_passed = false;
constinit std::size_t g_mapped = 0;
constinit volatile std::sig_atomic_t* g_wake = nullptr;

namespace {

constinit std::size_t g_installed = 0;  // 0 until the first large block
constinit std::size_t g_given = 0;      // a test's limit
// What does not count: what was held when a test gave its limit, or when this
// process was forked. On Linux a child is charged for every page it shares.
constinit std::size_t g_base = 0;
constinit std::size_t g_base_in_use = 0;  // the same by malloc's own count
constinit bool g_forked = false;  // g_base is to be taken at the next question
// Asked for since the process was last measured, and how much of that may go by
// before it is again: a loop over values of 100 KB makes no call for each.
constinit std::size_t g_since = 0;
[[maybe_unused]] constinit std::size_t g_mapped_bytes = 0;
// The first batch goes by before the machine is asked anything: a prompt takes a
// few blocks of 100 KB for itself.
constexpr std::size_t kBatch = std::size_t{4} << 20;
constinit std::size_t g_batch = kBatch;

std::size_t leading_number(const char* text) noexcept {
	while (*text == ' ' || *text == '\t')
		++text;
	return static_cast<std::size_t>(scan_digits(text, 10, SIZE_MAX).value);
}

#if !defined(__APPLE__)
// The number after `label` in a small file of /proc or /sys, or at its start.
std::size_t number_in(const char* path, const char* label) noexcept {
	const int fd = ::open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return 0;
	char text[1024];
	ssize_t got = 0;
	while ((got = ::read(fd, text, sizeof text - 1)) < 0 && errno == EINTR) {
	}
	::close(fd);
	if (got <= 0)
		return 0;
	text[got] = '\0';
	const char* at = text;
	if (label != nullptr) {
		at = std::strstr(text, label);
		if (at == nullptr)
			return 0;
		at += std::strlen(label);
	}
	// `max`, a cgroup without a limit, is no number and comes out as 0.
	return leading_number(at);
}
#endif

std::size_t installed_memory() noexcept {
	const long pages = ::sysconf(_SC_PHYS_PAGES);
	const long page = ::sysconf(_SC_PAGESIZE);
	std::size_t bytes = pages > 0 && page > 0
	                        ? static_cast<std::size_t>(pages) * static_cast<std::size_t>(page)
	                        : std::size_t{4} << 30;
#if !defined(__APPLE__)
	// A container's own limit, which the kernel enforces by killing.
	if (const std::size_t most = number_in("/sys/fs/cgroup/memory.max", nullptr); most != 0)
		bytes = std::min(bytes, most);
#endif
	return bytes;
}

// What the process holds of the machine's memory, compressed and swapped pages
// included on macOS. Memory freed is not in it, which a peak would have.
std::size_t held() noexcept {
#if defined(LESH_MEMORY_LIMIT_ASAN)
	// The sanitizer keeps what is freed, and does not count a mapping.
	return __sanitizer_get_current_allocated_bytes() + g_mapped_bytes;
#elif defined(__APPLE__)
	struct rusage_info_v0 info {};
	if (::proc_pid_rusage(::getpid(), RUSAGE_INFO_V0, reinterpret_cast<rusage_info_t*>(&info)) != 0)
		return 0;
	return info.ri_phys_footprint;
#else
	return number_in("/proc/self/status", "RssAnon:") * 1024 +
	       number_in("/proc/self/status", "VmSwap:") * 1024;
#endif
}

bool memory_is_short() noexcept {
#if defined(__APPLE__)
	int level = 0;  // 1 normal, 2 warning, 4 critical
	std::size_t size = sizeof level;
	return ::sysctlbyname("kern.memorystatus_vm_pressure_level", &level, &size, nullptr, 0) == 0 &&
	       level > 1;
#else
	const std::size_t available = number_in("/proc/meminfo", "MemAvailable:") * 1024;
	return available != 0 && available < g_installed / 8;
#endif
}

#if defined(__APPLE__) && !defined(LESH_MEMORY_LIMIT_ASAN)
// Without the freed blocks malloc keeps, which the footprint has. It takes 70 us
// where the footprint takes one.
std::size_t in_use() noexcept {
	malloc_statistics_t all{};
	::malloc_zone_statistics(nullptr, &all);
	return all.size_in_use + g_mapped_bytes;
}
#else
std::size_t in_use() noexcept { return SIZE_MAX; }
#endif

// So much of what malloc keeps is not counted. Past it the freed blocks count as
// held, whatever malloc does with them.
constexpr std::size_t kKept = std::size_t{512} << 20;

// What is held now does not count.
void take_base() noexcept {
	const std::size_t use = in_use();
	const std::size_t now = held();
	g_base = std::max(std::min(now, use), now - std::min(now, kKept));
	g_base_in_use = use != SIZE_MAX ? use : 0;
}

// What was taken since take_base, without what malloc keeps. Each count has a
// base of its own: a forked child is not charged for the pages it shares, but
// malloc counts their blocks as in use, and one base for both charged the child
// for what its parent holds.
std::size_t taken(std::size_t now) noexcept {
	const std::size_t use = in_use();
	const std::size_t by_malloc = use > g_base_in_use ? use - g_base_in_use : 0;
	return std::max(std::min(now, by_malloc), now - std::min(now, kKept));
}

void set_up() noexcept {
	g_installed = installed_memory();
	if (g_given == 0) {
		if (const char* const text = std::getenv("LESH_MEMORY_LIMIT"); text != nullptr) {
			g_given = leading_number(text);
			take_base();
		}
	}
	g_batch = std::min(kBatch, (g_given != 0 ? g_given : g_installed / 4) / 16);
}

struct standing {
	std::size_t most;
	std::size_t held;
};
// Not `exactly`: what malloc keeps is counted too, which is one cheap call and
// enough for a yes.
standing measure(bool exactly) noexcept {
	const std::size_t now = held();
	const std::size_t more = now > g_base ? now - g_base : 0;
	const std::size_t own = exactly ? taken(more) : more;
	if (g_given != 0)
		return {g_given, own};
	// The system is asked only where its answer matters.
	return {share_of(g_installed, own >= share_of(g_installed, true) / 2 && memory_is_short()), own};
}

} // namespace

void count_mapping(std::ptrdiff_t bytes) noexcept {
	g_mapped_bytes += static_cast<std::size_t>(bytes);
}

bool ask(std::size_t more) noexcept {
	if (g_passed)
		return false;
	if (more < g_batch && (g_since += more) < g_batch)
		return true;
	g_since = 0;
	if (g_installed == 0)
		set_up();
	if (g_forked) {
		g_forked = false;
		take_base();
	}
	const auto fits = [more](bool exactly) {
		const standing s = measure(exactly);
		return s.held <= s.most && more <= s.most - s.held;
	};
	if (fits(false))
		return true;
#if defined(__GLIBC__) && !defined(LESH_MEMORY_LIMIT_ASAN)
	// What was freed and malloc still keeps.
	(void)::malloc_trim(0);
#endif
	return fits(true);
}

namespace {

// The shell takes `size` bytes more although they are past the limit.
[[gnu::cold, gnu::noinline]] void take_past(std::size_t size) noexcept {
	// Not of the share while memory is short: what was fine a moment ago must not
	// end the shell now.
	const std::size_t end = 3 * (g_given != 0 ? g_given : share_of(g_installed, false));
	const std::size_t now = measure(true).held;
	if (now > end || size > end - now)
		out_of_memory();
	pass();
}

#if defined(__APPLE__) && !defined(LESH_MEMORY_LIMIT_ASAN)

constexpr std::size_t kMapped = std::size_t{8} << 20;

struct mapping {
	void* at;
	std::size_t size;
};
constinit mapping g_mappings[32] = {};  // full: malloc's

[[gnu::noinline]] void* map(std::size_t size) noexcept {
	for (mapping& m : g_mappings) {
		if (m.at != nullptr)
			continue;
		void* const at =
			::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
		if (at == MAP_FAILED)
			return nullptr;
		m = {at, size};
		++g_mapped;
		g_mapped_bytes += size;
		return at;
	}
	return nullptr;
}

mapping* find(const void* block) noexcept {
	for (mapping& m : g_mappings)
		if (m.at == block)
			return &m;
	return nullptr;
}

void unmap(mapping& m) noexcept {
	(void)::munmap(m.at, m.size);
	g_mapped_bytes -= m.size;
	--g_mapped;
	m = {};
}

[[gnu::cold, gnu::noinline]] void large_free(void* block) noexcept;

[[gnu::cold, gnu::noinline]] void* large_alloc(std::size_t size) noexcept {
	if (!ask(size)) [[unlikely]]
		take_past(size);
	void* const at = size >= kMapped ? map(size) : nullptr;
	return at != nullptr ? at : std::malloc(size);
}

[[gnu::cold, gnu::noinline]] void* large_realloc(void* block, std::size_t size) noexcept {
	mapping* const m = g_mapped != 0 && block != nullptr ? find(block) : nullptr;
	const auto had = [&] { return m != nullptr ? m->size : ::malloc_size(block); };
	// A block that shrinks is none more.
	if (size >= kCounted && !ask(size) && size > had()) [[unlikely]]
		take_past(size);
	if (m == nullptr && size < kMapped)
		return std::realloc(block, size);
	void* at = size >= kMapped ? map(size) : nullptr;
	if (at == nullptr) {
		if (m == nullptr)
			return std::realloc(block, size);
		at = std::malloc(size);
		if (at == nullptr)
			return nullptr;
	}
	if (block != nullptr) {
		std::memcpy(at, block, std::min(had(), size));
		large_free(block);
	}
	return at;
}

[[gnu::cold, gnu::noinline]] void large_free(void* block) noexcept {
	if (mapping* const m = find(block); m != nullptr)
		unmap(*m);
	else
		std::free(block);
}

#else

// glibc's malloc maps large blocks itself; the sanitizer wants to see every one.
[[gnu::cold, gnu::noinline]] void* large_alloc(std::size_t size) noexcept {
	if (!ask(size)) [[unlikely]]
		take_past(size);
	return std::malloc(size);
}
[[gnu::cold, gnu::noinline]] void* large_realloc(void* block, std::size_t size) noexcept {
	const auto had = [block]() -> std::size_t {
#if defined(__GLIBC__)
		return ::malloc_usable_size(block);
#elif defined(__APPLE__)
		return ::malloc_size(block);
#else
		return 0;
#endif
	};
	if (!ask(size) && size > had()) [[unlikely]]
		take_past(size);
	return std::realloc(block, size);
}
[[gnu::cold, gnu::noinline]] void large_free(void* block) noexcept { std::free(block); }

#endif

} // namespace

void* take_block(std::size_t size) noexcept {
	if (size >= kCounted) [[unlikely]]
		return large_alloc(size);
	return std::malloc(size);
}

void* resize_block(void* block, std::size_t size) noexcept {
	if (size >= kCounted || g_mapped != 0) [[unlikely]]
		return large_realloc(block, size);
	return std::realloc(block, size);
}

void give_block(void* block) noexcept {
	if (g_mapped != 0) [[unlikely]]
		return large_free(block);
	std::free(block);
}

void pass() noexcept {
	g_passed = true;
	if (g_wake != nullptr)
		*g_wake = 1;
}

void forked() noexcept {
	g_passed = false;
	g_since = 0;
	g_forked = true;
}

void start_over() noexcept {
	forked();
	g_installed = 0;
	g_given = 0;
	g_batch = kBatch;
}

unsigned long long mebibytes() noexcept {
	return measure(true).most >> 20;
}

void set_for_test(std::size_t bytes) noexcept {
	g_given = bytes;
	g_base = g_base_in_use = 0;
	if (bytes != 0)
		take_base();
	g_since = 0;
	g_passed = false;
	g_forked = false;
	set_up();
}

} // namespace lesh::tl::memory_limit
