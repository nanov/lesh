#include "substrate/collate.h"

#include <cstdlib>
#include "leshtl/small_string.h"

namespace lesh::collate {

namespace {

// The four variables `newlocale("")` reads for LC_COLLATE and LC_CTYPE, and
// therefore exactly the cache key: nothing else can change the answer, and
// leaving one out would strand a session that set only that one.
//
// An unset variable reads as the empty string rather than as a null pointer so
// that "unset" and "set to nothing" compare equal here - which is what they are
// to `newlocale`, and comparing pointers would rebuild the locale on every call.
constexpr const char* kKeys[] = {"LC_ALL", "LC_COLLATE", "LC_CTYPE", "LANG"};
inline constexpr std::size_t kKeyCount = sizeof kKeys / sizeof kKeys[0];

[[nodiscard]] const char* value_of(const char* name) noexcept {
	const char* const value = std::getenv(name);
	return value != nullptr ? value : "";
}

// The one owner. A function-local static rather than a namespace-scope object so
// that nothing depends on static initialization order, and so the strings are
// built on the first `ls` rather than on every process that links the substrate.
struct cache {
	::locale_t resolved = nullptr;
	lesh::tl::small_string key[kKeyCount];
	bool filled = false;
};

[[nodiscard]] cache& held() noexcept {
	static cache one;
	return one;
}

} // namespace

::locale_t locale() noexcept {
	cache& c = held();
	const char* current[kKeyCount];
	bool same = c.filled;
	for (std::size_t i = 0; i < kKeyCount; ++i) {
		current[i] = value_of(kKeys[i]);
		same = same && c.key[i] == current[i];
	}
	if (same)
		return c.resolved;

	// FREE BEFORE REPLACING. A session that flips locale repeatedly would
	// otherwise hand a `locale_t` to the allocator per flip and never take it
	// back, and LeakSanitizer would report it under `ctest --preset debug` the
	// moment the second one was built.
	if (c.resolved != nullptr)
		::freelocale(c.resolved);
	// LC_CTYPE travels with LC_COLLATE because Darwin's `strcoll_l` decodes
	// through it; see the header. `(locale_t)0` as the base means "start from the
	// C locale", so every category this mask does NOT name stays C - which is the
	// containment the whole design rests on.
	c.resolved = ::newlocale(LC_COLLATE_MASK | LC_CTYPE_MASK, "",
	                         static_cast<::locale_t>(nullptr));
	for (std::size_t i = 0; i < kKeyCount; ++i)
		c.key[i].assign(current[i]);
	c.filled = true;
	// Null when the environment names a locale this system does not have. The
	// caller branches; see the header.
	return c.resolved;
}

::locale_t named(std::string_view name) noexcept {
	if (name.empty() || name == "C" || name == "POSIX" || name.starts_with("C."))
		return nullptr;
	static lesh::tl::small_string held_name;
	static ::locale_t resolved = nullptr;
	if (held_name == name)
		return resolved;
	if (resolved != nullptr)
		::freelocale(resolved);
	held_name.assign(name);
	resolved = ::newlocale(LC_COLLATE_MASK | LC_CTYPE_MASK, held_name.c_str(),
	                       static_cast<::locale_t>(nullptr));
	return resolved;
}

} // namespace lesh::collate
