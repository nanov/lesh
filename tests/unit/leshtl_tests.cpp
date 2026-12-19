#include "leshtl/heap.h"
#include "leshtl/inline_vector.h"

#include <gtest/gtest.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <utility>

// leshtl (#350, ADR-0019): the containers that replace the STL in src/, and the
// one allocation entry point behind them.

namespace {

using lesh::tl::inline_vector;

// A std::string past SSO owns a heap block, so ASan and LSan see every element
// the spill path forgets to destroy or destroys twice.
std::string long_text(int i) { return std::string(40, static_cast<char>('a' + i % 26)); }

TEST(LeshtlHeap, AllocReallocFreeRoundTrip) {
	char* const block = static_cast<char*>(lesh::tl::alloc(16));
	ASSERT_NE(block, nullptr);
	std::memcpy(block, "0123456789abcdef", 16);
	char* const grown = static_cast<char*>(lesh::tl::realloc(block, 4096));
	ASSERT_NE(grown, nullptr);
	EXPECT_EQ(std::memcmp(grown, "0123456789abcdef", 16), 0);
	lesh::tl::free(grown);
	lesh::tl::free(nullptr);
}

// `lesh --version` names both heaps, so a bug report says which ran. Debug
// forces system and luajit; the other builds say what CMake chose.
TEST(LeshtlBuildInfo, VersionNamesBothAllocators) {
	std::FILE* const out = ::popen(LESH_BINARY " --version", "r");
	ASSERT_NE(out, nullptr);
	std::string text;
	char chunk[256];
	while (const size_t n = std::fread(chunk, 1, sizeof chunk, out))
		text.append(chunk, n);
	EXPECT_EQ(::pclose(out), 0);
	EXPECT_NE(text.find("allocator: "), std::string::npos) << text;
	EXPECT_NE(text.find("lua allocator: "), std::string::npos) << text;
	EXPECT_TRUE(text.find("allocator: mimalloc") != std::string::npos ||
	            text.find("allocator: system") != std::string::npos)
		<< text;
#if defined(LESH_ENABLE_ASSERTS) && defined(__has_feature)
#if __has_feature(address_sanitizer)
	EXPECT_NE(text.find("allocator: system\nlua allocator: luajit"), std::string::npos) << text;
#endif
#endif
}

TEST(LeshtlInlineVector, SpillsPastNAndKeepsOrder) {
	inline_vector<std::string, 2> v;
	for (int i = 0; i < 40; ++i)
		v.push_back(long_text(i));
	ASSERT_EQ(v.size(), 40u);
	for (int i = 0; i < 40; ++i)
		EXPECT_EQ(v[i], long_text(i));
	EXPECT_EQ(v.front(), long_text(0));
	EXPECT_EQ(v.back(), long_text(39));
}

TEST(LeshtlInlineVector, ClearKeepsTheSpillAndRefills) {
	inline_vector<std::string, 2> v;
	for (int i = 0; i < 5; ++i)
		v.push_back(long_text(i));
	v.clear();
	EXPECT_TRUE(v.empty());
	v.push_back(long_text(7));
	ASSERT_EQ(v.size(), 1u);
	EXPECT_EQ(v[0], long_text(7));
}

TEST(LeshtlInlineVector, CopyAndMoveCarryBothStates) {
	inline_vector<std::string, 2> small{long_text(1)};
	inline_vector<std::string, 2> big;
	for (int i = 0; i < 9; ++i)
		big.push_back(long_text(i));

	const inline_vector<std::string, 2> small_copy = small;
	const inline_vector<std::string, 2> big_copy = big;
	EXPECT_TRUE(small_copy == small);
	EXPECT_TRUE(big_copy == big);

	inline_vector<std::string, 2> moved = std::move(big);
	EXPECT_TRUE(moved == big_copy);
	EXPECT_TRUE(big.empty());
	big.push_back(long_text(3));
	EXPECT_EQ(big.size(), 1u);

	moved = small_copy;
	EXPECT_TRUE(moved == small_copy);
	moved = std::move(big);
	ASSERT_EQ(moved.size(), 1u);
	EXPECT_EQ(moved[0], long_text(3));
}

TEST(LeshtlInlineVector, SwapExchangesInlineAndSpilled) {
	inline_vector<std::string, 2> a{long_text(0)};
	inline_vector<std::string, 2> b;
	for (int i = 0; i < 6; ++i)
		b.push_back(long_text(i));
	a.swap(b);
	EXPECT_EQ(a.size(), 6u);
	EXPECT_EQ(b.size(), 1u);
	EXPECT_EQ(b[0], long_text(0));
	EXPECT_EQ(a[5], long_text(5));
}

} // namespace
