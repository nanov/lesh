#include "leshtl/argument_stack.h"
#include "leshtl/clock.h"
#include "leshtl/decimal.h"
#include "leshtl/find_byte.h"
#include "leshtl/nul_terminated.h"
#include "leshtl/function.h"
#include "leshtl/function_ref.h"
#include "leshtl/heap.h"
#include "leshtl/hash.h"
#include "leshtl/merge_sort.h"
#include "leshtl/inline_vector.h"
#include "leshtl/name_table.h"
#include "leshtl/ordered_name_table.h"
#include "leshtl/small_string.h"
#include "leshtl/constexpr_string.h"
#include "leshtl/stable_bytes.h"
#include "leshtl/string.h"
#include "leshtl/vector.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// leshtl (#350, ADR-0019): the containers that replace the STL in src/, and the
// one allocation entry point behind them.

namespace {

using lesh::tl::inline_vector;

// A std::string past SSO owns a heap block, so ASan and LSan see every element
// the spill path forgets to destroy or destroys twice.
std::string long_text(int i) { return std::string(40, static_cast<char>('a' + i % 26)); }

TEST(LeshTl, MergeSortTakesAnOrderThatContradictsItself) {
	// 0 before 1 before 2 before 0. glibc's qsort gives these (#498).
	const auto round = [](int a, int b) { return a == b ? 0 : b == (a + 1) % 3 ? -1 : 1; };
	int spare[8];
	int up[] = {0, 1, 2};
	lesh::tl::merge_sort(up, 3, spare, round);
	EXPECT_EQ((std::vector<int>{up, up + 3}), (std::vector<int>{0, 1, 2}));
	int down[] = {2, 1, 0};
	lesh::tl::merge_sort(down, 3, spare, round);
	EXPECT_EQ((std::vector<int>{down, down + 3}), (std::vector<int>{2, 0, 1}));
	// And is stable: the tens decide.
	int many[] = {31, 12, 11, 30, 25, 10, 24, 32};
	lesh::tl::merge_sort(many, 8, spare, [](int a, int b) { return a / 10 - b / 10; });
	EXPECT_EQ((std::vector<int>{many, many + 8}), (std::vector<int>{12, 11, 10, 25, 24, 31, 30, 32}));
}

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

// tl::make and tl::destroy, and the owner over them (#350 stage 6d): the
// destructor runs once, and LSan sees the block if it is not handed back.
struct counted {
	explicit counted(int& live) : live(live) { ++live; }
	~counted() { --live; }
	int& live;
	std::string text = long_text(1);
};

TEST(LeshtlHeap, MakeAndDestroyRunTheConstructorAndDestructorOnce) {
	int live = 0;
	counted* const one = lesh::tl::make<counted>(live);
	EXPECT_EQ(live, 1);
	EXPECT_EQ(one->text, long_text(1));
	lesh::tl::destroy(one);
	EXPECT_EQ(live, 0);
	lesh::tl::destroy(static_cast<counted*>(nullptr));
}

TEST(LeshtlHeap, UniqueOwnsMovesAndResets) {
	int live = 0;
	{
		lesh::tl::unique<counted> a = lesh::tl::make_unique<counted>(live);
		EXPECT_TRUE(a);
		lesh::tl::unique<counted> b = std::move(a);
		EXPECT_FALSE(a);
		EXPECT_EQ(a, nullptr);
		EXPECT_EQ(live, 1);
		b.reset(lesh::tl::make<counted>(live));
		EXPECT_EQ(live, 1) << "the old object went when the new one came";
		lesh::tl::unique<counted> c;
		c = std::move(b);
		EXPECT_EQ(live, 1);
		counted* const raw = c.release();
		EXPECT_FALSE(c);
		lesh::tl::destroy(raw);
		EXPECT_EQ(live, 0);
		c = lesh::tl::make_unique<counted>(live);
	}
	EXPECT_EQ(live, 0) << "the owner destroyed what it held";
}

// A polymorphic root naming LESH_TL_CLASS_HEAP: a derived object is destroyed
// through the root, and `new`/`delete` of it (as a test might write) go to the
// same heap as tl::make/tl::destroy.
struct heap_root {
	virtual ~heap_root() = default;
	LESH_TL_CLASS_HEAP
	virtual int which() const = 0;
};

struct heap_leaf final : heap_root {
	explicit heap_leaf(int& live) : live(live) { ++live; }
	~heap_leaf() override { --live; }
	int which() const override { return 7; }
	int& live;
	std::string text = long_text(2);
};

TEST(LeshtlHeap, AClassHeapRootIsDestroyedThroughTheRoot) {
	int live = 0;
	{
		lesh::tl::unique<heap_root> owned{lesh::tl::make<heap_leaf>(live)};
		EXPECT_EQ(owned->which(), 7);
		EXPECT_EQ(live, 1);
	}
	EXPECT_EQ(live, 0);
	heap_root* const plain = new heap_leaf(live);
	EXPECT_EQ(live, 1);
	delete plain;
	EXPECT_EQ(live, 0);
}

// lesh's clock and libc++'s read the same source, so a deadline one side takes
// is a deadline the other understands (the tests hand lesh std::chrono's).
TEST(LeshtlClock, AgreesWithTheLibraryClock) {
	const auto before = std::chrono::steady_clock::now();
	const auto ours = lesh::tl::steady_clock::now();
	const auto after = std::chrono::steady_clock::now();
	EXPECT_LE(before, ours);
	EXPECT_LE(ours, after);
}

// `lesh --version` names the build and nothing else: since the allocator
// decision of #350 there is one heap per platform, so there is no allocator
// line left to print.
TEST(LeshtlBuildInfo, VersionNamesTheBuildOnly) {
	std::FILE* const out = ::popen(LESH_BINARY " --version", "r");
	ASSERT_NE(out, nullptr);
	std::string text;
	char chunk[256];
	while (const size_t n = std::fread(chunk, 1, sizeof chunk, out))
		text.append(chunk, n);
	EXPECT_EQ(::pclose(out), 0);
	EXPECT_EQ(text.rfind("lesh (", 0), 0u) << text;
	EXPECT_EQ(text.find("allocator"), std::string::npos) << text;
	EXPECT_EQ(std::count(text.begin(), text.end(), '\n'), 1) << text;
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

// --- name_table (#350 stage 2) ----------------------------------------------

using lesh::tl::name_table;

std::string name_number(int i) { return "name_" + std::to_string(i); }

TEST(LeshtlHash, EqualBytesHashEqualAndEveryLengthIsRead) {
	const std::string a = "PATH";
	const std::string b = "PATH";
	EXPECT_EQ(lesh::tl::hash_bytes(a), lesh::tl::hash_bytes(b));
	// One byte changed at every position of every length up to 40: the hash
	// must see it, across the 1-3, 4-7, 8-16 and looped branches.
	for (size_t n = 1; n <= 40; ++n) {
		std::string key(n, 'k');
		const uint64_t base = lesh::tl::hash_bytes(key);
		for (size_t at = 0; at < n; ++at) {
			std::string changed = key;
			changed[at] = 'K';
			EXPECT_NE(lesh::tl::hash_bytes(changed), base) << "length " << n << " byte " << at;
		}
	}
	EXPECT_NE(lesh::tl::hash_bytes(""), lesh::tl::hash_bytes(std::string_view{"\0", 1}));
}

TEST(LeshtlNameTable, FindsWhatItHoldsAndNothingElse) {
	name_table<std::string> t;
	EXPECT_EQ(t.find("x"), nullptr);
	const auto [x, built] = t.try_emplace("x", "1");
	EXPECT_TRUE(built);
	EXPECT_EQ(*x, "1");
	const auto [again, built_again] = t.try_emplace("x", "2");
	EXPECT_FALSE(built_again);
	EXPECT_EQ(again, x);
	EXPECT_EQ(*t.find("x"), "1");
	EXPECT_EQ(t.find("y"), nullptr);
	EXPECT_EQ(t.find(""), nullptr);
	t[""] = "empty name";
	EXPECT_EQ(*t.find(""), "empty name");
	EXPECT_EQ(name_table<std::string>::name_of(x), "x");
	EXPECT_EQ(t.size(), 2u);
}

// THE CONTRACT shell_state depends on: an entry's address, and the bytes of a
// value it owns, survive inserts, rehashes and erases of OTHER names.
TEST(LeshtlNameTable, AddressesSurviveGrowthAndOtherErases) {
	name_table<std::string> t;
	std::string* const first = t.try_emplace("IFS", long_text(1)).first;
	const char* const bytes = first->data();
	std::vector<std::string*> others;
	for (int i = 0; i < 5000; ++i)
		others.push_back(t.try_emplace(name_number(i), long_text(i)).first);
	for (int i = 0; i < 5000; i += 2)
		t.erase(others[i]);
	for (int i = 5000; i < 7000; ++i)
		t.try_emplace(name_number(i), long_text(i));
	EXPECT_EQ(t.find("IFS"), first);
	EXPECT_EQ(first->data(), bytes);
	for (int i = 1; i < 5000; i += 2)
		EXPECT_EQ(t.find(name_number(i)), others[i]);
	EXPECT_EQ(t.size(), 1u + 2500u + 2000u);
}

// A freed slot is the next one taken, with its name storage: `local x` in a
// loop reuses one slot.
TEST(LeshtlNameTable, AnErasedSlotIsTheNextOneTaken) {
	name_table<int> t;
	for (int i = 0; i < 100; ++i)
		t.try_emplace(name_number(i), i);
	const std::string long_name(60, 'L');
	int* const was = t.try_emplace(long_name, 1).first;
	const char* const name_bytes = name_table<int>::name_of(was).data();
	for (int round = 0; round < 10; ++round) {
		t.erase(long_name);
		EXPECT_EQ(t.find(long_name), nullptr);
		int* const back = t.try_emplace(long_name, round).first;
		EXPECT_EQ(back, was);
		EXPECT_EQ(name_table<int>::name_of(back).data(), name_bytes);
		EXPECT_EQ(*back, round);
	}
	// A shorter name in that slot still reads right.
	t.erase(was);
	int* const shorter = t.try_emplace("s", 7).first;
	EXPECT_EQ(shorter, was);
	EXPECT_EQ(name_table<int>::name_of(shorter), "s");
}

// Against a std::map, through a long random sequence of inserts and erases:
// backward-shift deletion must never strand an entry behind a gap.
TEST(LeshtlNameTable, AgreesWithAMapThroughRandomInsertsAndErases) {
	name_table<int> t;
	std::map<std::string, int> model;
	uint64_t state = 0x9E3779B97F4A7C15ull;
	const auto next = [&state] {
		state ^= state << 13;
		state ^= state >> 7;
		state ^= state << 17;
		return state;
	};
	for (int step = 0; step < 200000; ++step) {
		const std::string name = name_number(static_cast<int>(next() % 3000));
		if (next() % 3 == 0) {
			EXPECT_EQ(t.erase(name), model.erase(name) == 1);
		} else {
			const int value = static_cast<int>(next() % 1000);
			t.insert_or_assign(name, value);
			model[name] = value;
		}
	}
	ASSERT_EQ(t.size(), model.size());
	for (const auto& [name, value] : model) {
		const int* found = t.find(name);
		ASSERT_NE(found, nullptr) << name;
		EXPECT_EQ(*found, value);
	}
	size_t visited = 0;
	t.for_each([&](std::string_view name, int value) {
		++visited;
		const auto it = model.find(std::string(name));
		ASSERT_NE(it, model.end());
		EXPECT_EQ(it->second, value);
	});
	EXPECT_EQ(visited, model.size());
}

TEST(LeshtlNameTable, IteratesInInsertionOrderWithReuseInPlace) {
	name_table<int> t;
	t.try_emplace("c", 1);
	t.try_emplace("a", 2);
	t.try_emplace("b", 3);
	t.erase("a");
	t.try_emplace("z", 4);
	std::string order;
	t.for_each([&](std::string_view name, int) { order.append(name); });
	EXPECT_EQ(order, "czb");
}

// With inline chunks, the first ones are in the object and the rest on the
// heap; an address taken in the inline part survives the spill, and long names
// from the pool read back after it grows past a block.
TEST(LeshtlNameTable, InlineChunksSpillWithoutMovingAnything) {
	using inline_table = name_table<std::string, 1>;
	inline_table t;
	std::string* const first = t.try_emplace("first", long_text(0)).first;
	const char* const bytes = first->data();
	std::vector<std::string> names;
	for (int i = 0; i < 400; ++i)
		names.push_back(std::string(30 + i % 50, static_cast<char>('a' + i % 26)) +
		                std::to_string(i));
	std::vector<std::string*> at;
	for (const std::string& n : names)
		at.push_back(t.try_emplace(n, n).first);
	EXPECT_EQ(t.find("first"), first);
	EXPECT_EQ(first->data(), bytes);
	for (size_t i = 0; i < names.size(); ++i) {
		ASSERT_EQ(t.find(names[i]), at[i]) << names[i];
		EXPECT_EQ(inline_table::name_of(at[i]), names[i]);
		EXPECT_EQ(*at[i], names[i]);
	}
	for (size_t i = 0; i < names.size(); i += 3)
		t.erase(at[i]);
	for (size_t i = 1; i < names.size(); i += 3)
		EXPECT_EQ(t.find(names[i]), at[i]);
}

TEST(LeshtlNameTable, ClearDestroysEveryValueAndTheTableRefills) {
	name_table<std::string> t;
	for (int i = 0; i < 300; ++i)
		t.try_emplace(name_number(i), long_text(i));
	t.clear();
	EXPECT_EQ(t.size(), 0u);
	EXPECT_EQ(t.find(name_number(3)), nullptr);
	for (int i = 0; i < 300; ++i)
		t.try_emplace(name_number(i), long_text(i + 1));
	EXPECT_EQ(*t.find(name_number(7)), long_text(8));
}

// --- argument_stack (#350 stage 3) -------------------------------------------

using small_stack = lesh::tl::argument_stack<64, 4, 2>;

template <typename Stack>
std::vector<std::string> frame_of(const Stack& s) {
	std::vector<std::string> out;
	for (size_t i = 0; i < s.size(); ++i) {
		out.emplace_back(s[i]);
		EXPECT_EQ(std::strlen(s.c_str(i)), s[i].size());
		EXPECT_EQ(s.c_str(i), s[i].data());
	}
	return out;
}

template <typename Stack>
void push_list(Stack& s, const std::vector<std::string>& args) {
	s.push(args.size(), [&](size_t i) { return std::string_view{args[i]}; });
}
template <typename Stack>
void replace_list(Stack& s, const std::vector<std::string>& args) {
	s.replace(args.size(), [&](size_t i) { return std::string_view{args[i]}; });
}

TEST(LeshtlArgumentStack, PushPopShiftAndReplace) {
	small_stack s;
	EXPECT_EQ(s.depth(), 1u);
	EXPECT_EQ(s.size(), 0u);
	replace_list(s, {"a", "", "ccc"});
	EXPECT_EQ(frame_of(s), (std::vector<std::string>{"a", "", "ccc"}));
	push_list(s, {"x", "y"});
	EXPECT_EQ(s.depth(), 2u);
	EXPECT_EQ(frame_of(s), (std::vector<std::string>{"x", "y"}));
	EXPECT_TRUE(s.shift(1));
	EXPECT_FALSE(s.shift(2));
	EXPECT_EQ(frame_of(s), (std::vector<std::string>{"y"}));
	replace_list(s, {"q"});
	EXPECT_EQ(frame_of(s), (std::vector<std::string>{"q"}));
	s.pop();
	EXPECT_EQ(frame_of(s), (std::vector<std::string>{"a", "", "ccc"}));
	s.pop();  // the bottom frame stays
	EXPECT_EQ(s.depth(), 1u);
	EXPECT_EQ(s.heap_blocks(), 0u);
}

// The contract the shell leans on: a view into a frame survives pushes above
// it, however many blocks they take, and the pops that follow.
TEST(LeshtlArgumentStack, ViewsIntoAFrameSurvivePushesAbove) {
	small_stack s;
	replace_list(s, {"bottom", std::string(40, 'b')});
	const std::string_view held = s[1];
	const char* const at = held.data();
	std::vector<std::vector<std::string>> frames;
	for (int depth = 0; depth < 200; ++depth) {
		std::vector<std::string> args;
		for (int i = 0; i < depth % 7; ++i)
			args.push_back(std::string(static_cast<size_t>(depth * 3 + i),
			                           static_cast<char>('a' + i)));
		// The new frame's last argument is read out of the frame below it.
		if (s.size() > 0)
			args.push_back(std::string(s[0]));
		s.push(args.size(), [&](size_t i) {
			return i + 1 == args.size() && s.size() > 0 ? s[0] : std::string_view{args[i]};
		});
		frames.push_back(args);
		ASSERT_EQ(frame_of(s), args);
	}
	EXPECT_GT(s.heap_blocks(), 0u);
	for (int depth = 199; depth >= 0; --depth) {
		ASSERT_EQ(frame_of(s), frames[static_cast<size_t>(depth)]);
		s.pop();
	}
	EXPECT_EQ(held.data(), at);
	EXPECT_EQ(held, std::string(40, 'b'));
	EXPECT_EQ(frame_of(s), (std::vector<std::string>{"bottom", std::string(40, 'b')}));
}

// `set -- "$@" x` with the arguments pointing into the frame being replaced.
TEST(LeshtlArgumentStack, ReplaceReadsItsOwnFrame) {
	small_stack s;
	replace_list(s, {"one", "two"});
	for (int round = 0; round < 6; ++round) {
		const size_t n = s.size();
		std::vector<std::string> want = frame_of(s);
		want.push_back("tail" + std::to_string(round));
		const std::string extra = want.back();
		s.replace(n + 1, [&](size_t i) { return i < n ? s[i] : std::string_view{extra}; });
		ASSERT_EQ(frame_of(s), want);
	}
	// And from inside a pushed frame.
	push_list(s, {std::string(100, 'p'), "q"});
	s.replace(4, [&](size_t i) { return s[i % 2]; });
	EXPECT_EQ(frame_of(s), (std::vector<std::string>{std::string(100, 'p'), "q",
	                                                  std::string(100, 'p'), "q"}));
	s.pop();
	EXPECT_EQ(s.size(), 8u);
	EXPECT_EQ(s[7], "tail5");
}

// A warm push and pop reuse the same bytes: nothing new is allocated, and the
// frame starts where the last one did.
TEST(LeshtlArgumentStack, AWarmPushReusesTheSameBytes) {
	lesh::tl::argument_stack<> s;
	const std::vector<std::string> args{"a", std::string(300, 'x'), "c"};
	push_list(s, args);
	const char* const first = s[0].data();
	const size_t blocks = s.heap_blocks();
	s.pop();
	for (int i = 0; i < 100; ++i) {
		push_list(s, args);
		ASSERT_EQ(s[0].data(), first);
		s.pop();
	}
	EXPECT_EQ(s.heap_blocks(), blocks);
}

TEST(LeshtlArgumentStack, AHundredThousandArgumentsShiftedOneAtATime) {
	lesh::tl::argument_stack<> s;
	std::vector<std::string> args;
	for (int i = 1; i <= 100000; ++i)
		args.push_back(std::to_string(i));
	replace_list(s, args);
	EXPECT_EQ(s.heap_blocks(), 1u);
	for (size_t i = 0; i < args.size(); ++i) {
		ASSERT_EQ(s[0], args[i]);
		ASSERT_TRUE(s.shift(1));
	}
	EXPECT_EQ(s.size(), 0u);
	replace_list(s, {"small"});
	EXPECT_EQ(frame_of(s), (std::vector<std::string>{"small"}));
}

// --- Stage 5: vector, string, function_ref, stable_bytes ------------------

TEST(LeshtlVector, GrowsKeepsOrderAndDestroysEveryElement) {
	lesh::tl::vector<std::string> v;
	for (int i = 0; i < 100; ++i)
		v.push_back(long_text(i));
	ASSERT_EQ(v.size(), 100u);
	for (int i = 0; i < 100; ++i)
		EXPECT_EQ(v[static_cast<size_t>(i)], long_text(i));
	v.pop_back();
	EXPECT_EQ(v.back(), long_text(98));
	v.truncate(10);
	EXPECT_EQ(v.size(), 10u);
	v.resize(12);
	EXPECT_TRUE(v[11].empty());
	v.clear();
	EXPECT_TRUE(v.empty());
	EXPECT_GE(v.capacity(), 100u) << "clear keeps the block";
}

TEST(LeshtlVector, PushingAnElementOfItselfAcrossGrowthCopiesIt) {
	lesh::tl::vector<std::string> v;
	v.push_back(long_text(1));
	while (v.size() < v.capacity())
		v.push_back(long_text(2));
	v.push_back(v[0]);   // grows, and the argument lives in the old block
	EXPECT_EQ(v.back(), long_text(1));
	lesh::tl::vector<char> bytes;
	bytes.append("abcdefgh", 8);
	bytes.append(bytes.data(), bytes.size());   // self-append across growth
	EXPECT_EQ(std::string(bytes.data(), bytes.size()), "abcdefghabcdefgh");
}

TEST(LeshtlVector, CopyIsDeepAndMoveLeavesTheSourceEmpty) {
	lesh::tl::vector<std::string> a{long_text(1), long_text(2)};
	lesh::tl::vector<std::string> b{a};
	EXPECT_TRUE(a == b);
	b.push_back(long_text(3));
	EXPECT_EQ(a.size(), 2u);
	lesh::tl::vector<std::string> c{std::move(b)};
	EXPECT_EQ(c.size(), 3u);
	EXPECT_TRUE(b.empty());
	a = c;
	EXPECT_TRUE(a == c);
}

TEST(LeshtlString, AssignAppendAndTheNul) {
	lesh::tl::string s;
	EXPECT_TRUE(s.empty());
	EXPECT_STREQ(s.c_str(), "");
	s.assign("/home/someone");
	s.append("/.local/share/lesh");
	EXPECT_EQ(s, std::string_view{"/home/someone/.local/share/lesh"});
	EXPECT_EQ(std::strlen(s.c_str()), s.size());
	const std::string with_nul{"a\0b", 3};
	s.assign(with_nul);
	EXPECT_EQ(s.size(), 3u);
	EXPECT_EQ(s.view(), std::string_view(with_nul));
	s.assign(s.view().substr(1));   // a view of its own bytes
	EXPECT_EQ(s.view(), std::string_view("\0b", 2));
	EXPECT_EQ(lesh::tl::concat("dir", "/file"), std::string_view{"dir/file"});
}

TEST(LeshtlString, CopyAndMoveAreValues) {
	lesh::tl::string a{std::string_view{long_text(5)}};
	lesh::tl::string b{a};
	b.push_back('!');
	EXPECT_EQ(a, std::string_view{long_text(5)});
	lesh::tl::string c{std::move(b)};
	EXPECT_TRUE(b.empty());
	EXPECT_EQ(c.size(), long_text(5).size() + 1);
	const std::string_view self = c;
	c.append(self);   // appending its own bytes across growth
	EXPECT_EQ(c.size(), 2 * (long_text(5).size() + 1));
}

int doubled(int x) { return 2 * x; }

TEST(LeshtlFunctionRef, CallsLambdasFunctionsAndIsNullable) {
	int calls = 0;
	const auto count = [&calls](int x) {
		++calls;
		return x + 1;
	};
	lesh::tl::function_ref<int(int)> a{count};
	EXPECT_EQ(a(1), 2);
	EXPECT_EQ(calls, 1);
	lesh::tl::function_ref<int(int)> b{doubled};
	EXPECT_EQ(b(4), 8);
	lesh::tl::function_ref<int(int)> c{[](int x) { return x * 3; }};   // captureless
	EXPECT_EQ(c(2), 6);
	lesh::tl::function_ref<int(int)> none;
	EXPECT_FALSE(none);
	EXPECT_TRUE(a);
	none = nullptr;
	EXPECT_FALSE(none);
	// Mutable state through a borrowed reference, which is the point of it.
	int total = 0;
	auto sum = [&total](int x) { total += x; };
	lesh::tl::function_ref<void(int)> add{sum};
	for (int i = 1; i <= 4; ++i)
		add(i);
	EXPECT_EQ(total, 10);
}

TEST(LeshtlFunction, OwnsSmallAndLargeCallablesAndMovesThem) {
	lesh::tl::function<int(int)> none;
	EXPECT_FALSE(none);
	lesh::tl::function<int(int)> f{doubled};
	EXPECT_TRUE(f);
	EXPECT_EQ(f(4), 8);

	// Inline: a lambda with one small capture.
	int calls = 0;
	lesh::tl::function<int(int)> small{[&calls](int x) {
		++calls;
		return x + 1;
	}};
	EXPECT_EQ(small(1), 2);
	EXPECT_EQ(calls, 1);

	// On the heap: a capture larger than the inline buffer, whose bytes must
	// survive moves of the owner.
	std::string big(100, 'q');
	lesh::tl::function<std::size_t()> large{[big, pad = std::array<char, 64>{}] {
		return big.size() + pad.size();
	}};
	lesh::tl::function<std::size_t()> moved{std::move(large)};
	EXPECT_FALSE(large);
	EXPECT_EQ(moved(), 164u);
	large = std::move(moved);
	EXPECT_EQ(large(), 164u);
	large = nullptr;
	EXPECT_FALSE(large);

	// A list of them relocates on growth, as the reload journal's does, and each
	// captured string is destroyed exactly once (ASan/LSan would say otherwise).
	lesh::tl::vector<lesh::tl::function<std::size_t()>> list;
	for (int i = 0; i < 40; ++i) {
		std::string text(static_cast<std::size_t>(i), 'x');
		if (i % 2 == 0)
			list.emplace_back([text] { return text.size(); });
		else
			list.emplace_back([text, pad = std::array<char, 64>{}] { return text.size() + pad.size(); });
	}
	std::size_t total = 0;
	for (auto& one : list)
		total += one();
	EXPECT_EQ(total, (39u * 40u) / 2u + 20u * 64u);

	// A move-only capture.
	auto owned = std::make_unique<int>(7);
	lesh::tl::function<int()> unique{[p = std::move(owned)] { return *p; }};
	EXPECT_EQ(unique(), 7);
}

TEST(LeshtlStableBytes, AViewSurvivesEveryLaterKeep) {
	lesh::tl::stable_bytes bytes;
	EXPECT_TRUE(bytes.keep("").empty());
	const std::string_view first = bytes.keep("the first command");
	std::vector<std::string_view> later;
	for (int i = 0; i < 5000; ++i)
		later.push_back(bytes.keep(long_text(i)));
	const std::string huge(3 << 20, 'x');   // bigger than any block it would double to
	const std::string_view big = bytes.keep(huge);
	EXPECT_EQ(first, "the first command");
	for (int i = 0; i < 5000; ++i)
		ASSERT_EQ(later[static_cast<size_t>(i)], long_text(i));
	EXPECT_EQ(big.size(), huge.size());
	EXPECT_EQ(bytes.bytes_kept(), 17u + 5000u * 40u + huge.size());
}

TEST(LeshtlSmallString, UpTo23BytesStayInlineAndTheNulIsAlwaysThere) {
	lesh::tl::small_string s;
	EXPECT_TRUE(s.empty());
	EXPECT_FALSE(s.on_heap());
	EXPECT_STREQ(s.c_str(), "");
	for (size_t n = 0; n <= lesh::tl::small_string::inline_capacity; ++n) {
		const std::string text(n, 'q');
		s.assign(text);
		ASSERT_FALSE(s.on_heap()) << n;
		ASSERT_EQ(s.view(), text) << n;
		ASSERT_EQ(std::strlen(s.c_str()), n) << n;
	}
	s.assign(long_text(1));
	EXPECT_TRUE(s.on_heap());
	EXPECT_EQ(s.view(), long_text(1));
	EXPECT_EQ(std::strlen(s.c_str()), 40u);
}

TEST(LeshtlSmallString, AWriteThatFitsReusesTheBlockItHas) {
	// What `i=$((i+1))` and every re-set of a long value lean on (#276).
	lesh::tl::small_string s{std::string_view{long_text(2)}};
	const char* const block = s.data();
	s.assign("short");
	EXPECT_EQ(s.data(), block);
	EXPECT_EQ(s.view(), "short");
	s.assign(long_text(3));
	EXPECT_EQ(s.data(), block);
	EXPECT_EQ(s.view(), long_text(3));
	s.reset();
	EXPECT_FALSE(s.on_heap());
	EXPECT_TRUE(s.empty());
}

TEST(LeshtlSmallString, OwnBytesAcrossGrowthAndCopiesAreValues) {
	lesh::tl::small_string s{std::string_view{"abcdefghij"}};
	s.assign(s.view().substr(3));   // its own bytes, inline
	EXPECT_EQ(s.view(), "defghij");
	for (int i = 0; i < 6; ++i)
		s.append(s.view());          // its own bytes, across growth each time
	EXPECT_EQ(s.size(), 7u * 64u);
	const std::string_view grown = s;
	EXPECT_EQ(grown.substr(0, 14), "defghijdefghij");
	s.append(lesh::tl::decimal{-42});
	EXPECT_TRUE(s.view().ends_with("-42"));
	lesh::tl::small_string copy{s};
	copy.push_back('!');
	EXPECT_EQ(copy.size(), s.size() + 1);
	lesh::tl::small_string moved{std::move(copy)};
	EXPECT_TRUE(copy.empty());
	EXPECT_FALSE(copy.on_heap());
	EXPECT_EQ(moved.back(), '!');
	lesh::tl::small_string inline_moved{std::string_view{"tiny"}};
	const char* const block = moved.data();
	moved = std::move(inline_moved);   // an inline source is copied: the block stays
	EXPECT_EQ(moved.view(), "tiny");
	EXPECT_EQ(moved.data(), block);
	EXPECT_TRUE(inline_moved.empty());   // NOLINT(bugprone-use-after-move): defined empty
}

TEST(LeshtlDecimal, EverySixtyFourBitIntegerAndItsSign) {
	EXPECT_EQ(lesh::tl::decimal{0}.view(), "0");
	EXPECT_EQ(lesh::tl::decimal{-1}.view(), "-1");
	EXPECT_EQ(lesh::tl::decimal{INT64_MIN}.view(), "-9223372036854775808");
	EXPECT_EQ(lesh::tl::decimal{UINT64_MAX}.view(), "18446744073709551615");
	EXPECT_STREQ(lesh::tl::decimal{1234u}.c_str(), "1234");
}

TEST(LeshtlNulTerminated, ShortOnTheStackLongOnTheHeapBothTerminated) {
	const std::string_view path = std::string_view{"/etc/hosts and more"}.substr(0, 10);
	const lesh::tl::nul_terminated shortish{path};
	EXPECT_STREQ(shortish.c_str(), "/etc/hosts");
	const std::string huge(5000, 'z');
	const lesh::tl::nul_terminated big{huge};
	EXPECT_EQ(std::strlen(big.c_str()), 5000u);
}

TEST(LeshtlVector, EraseInsertAndEraseIfKeepTheOrder) {
	lesh::tl::vector<std::string> v;
	for (int i = 0; i < 6; ++i)
		v.push_back(long_text(i));
	v.erase(v.begin() + 1);
	v.insert(v.begin(), long_text(9));
	ASSERT_EQ(v.size(), 6u);
	EXPECT_EQ(v[0], long_text(9));
	EXPECT_EQ(v[1], long_text(0));
	EXPECT_EQ(v[2], long_text(2));
	EXPECT_EQ(lesh::tl::erase_if(v, [](const std::string& s) { return s == long_text(2); }), 1u);
	EXPECT_EQ(lesh::tl::erase(v, long_text(9)), 1u);
	ASSERT_EQ(v.size(), 4u);
	EXPECT_EQ(v[0], long_text(0));
	EXPECT_EQ(v[3], long_text(5));
	v.erase(v.begin() + 1, v.end());
	EXPECT_EQ(v.size(), 1u);
}

// --- Stage 6b's edits, on the one small_string -----------------------------

TEST(LeshtlSmallString, IsThe24BytesOfAStdStringAndClearKeepsTheBlock) {
	static_assert(sizeof(lesh::tl::small_string) == 24);
	lesh::tl::small_string text{"12345678901234567890123"};   // 23: inline, full
	const char* const inline_bytes = text.data();
	EXPECT_EQ(text.capacity(), 23u);
	EXPECT_FALSE(text.on_heap());
	EXPECT_EQ(text.c_str()[23], '\0');
	text.push_back('4');
	EXPECT_NE(text.data(), inline_bytes) << "24 bytes did not leave the object";
	EXPECT_EQ(text, "123456789012345678901234");
	EXPECT_EQ(text.c_str()[24], '\0');
	EXPECT_EQ(text.capacity(), 46u) << "growth did not double";
	const std::size_t grown = text.capacity();
	const char* const block = text.data();
	text.clear();
	EXPECT_EQ(text.capacity(), grown) << "clear gave the block back";
	text.append("ab");
	EXPECT_EQ(text.data(), block);
	EXPECT_EQ(std::string_view{text.c_str()}, "ab");
	text.pop_back();
	EXPECT_EQ(text, "a");
}

TEST(LeshtlSmallString, EditsInPlaceAndAgreesWithStdString) {
	lesh::tl::small_string mine{"echo hello world"};
	std::string theirs{"echo hello world"};
	const auto both = [&](auto edit) {
		edit(mine);
		edit(theirs);
		ASSERT_EQ(mine.view(), std::string_view{theirs});
		ASSERT_EQ(mine.c_str()[mine.size()], '\0');
	};
	both([](auto& t) { t.replace(5, 5, "there, a much longer word than before"); });
	both([](auto& t) { t.insert(0, "sudo "); });
	both([](auto& t) { t.erase(0, 5); });
	both([](auto& t) { t.insert(t.size(), 3, '!'); });
	both([](auto& t) { t.resize(4); });
	both([](auto& t) { t.resize(10, '-'); });
	both([](auto& t) { t.replace(0, t.size(), ""); });
	EXPECT_EQ(mine.find("x"), std::string_view::npos);
}

TEST(LeshtlSmallString, ReplacingWithItsOwnBytesReadsThemFirst) {
	// Inside the object, across growth out of it, and inside a block.
	lesh::tl::small_string text{"abcdef"};
	text.replace(0, 1, text.view());   // the source is the string being written
	EXPECT_EQ(text, "abcdefbcdef");
	text.insert(2, text.view().substr(0, 3));
	EXPECT_EQ(text, "ababccdefbcdef");
	text.insert(0, text.view());       // 28 bytes: out of the object mid-edit
	EXPECT_TRUE(text.on_heap());
	EXPECT_EQ(text, "ababccdefbcdefababccdefbcdef");
	text.reserve(200);
	text.replace(4, 2, text.view().substr(20));
	EXPECT_EQ(text, "ababdefbcdefdefbcdefababccdefbcdef");
}

TEST(LeshtlSmallString, CopyAndMoveCarryBothStates) {
	lesh::tl::small_string small{"short"};
	lesh::tl::small_string large{std::string(100, 'x')};
	lesh::tl::small_string copy_small = small;
	lesh::tl::small_string copy_large = large;
	EXPECT_EQ(copy_small, small);
	EXPECT_EQ(copy_large, large);
	EXPECT_NE(copy_large.data(), large.data());
	const char* const block = large.data();
	lesh::tl::small_string moved = std::move(large);
	EXPECT_EQ(moved.data(), block) << "a spilled move copied the bytes";
	EXPECT_TRUE(large.empty());   // NOLINT(bugprone-use-after-move): defined empty
	moved = std::move(small);
	EXPECT_EQ(moved, "short");
	EXPECT_EQ(std::string{moved} + "!", "short!");
}

TEST(LeshtlVector, InsertEraseAssignAndEraseIfByPosition) {
	lesh::tl::vector<int> v;
	for (int i = 0; i < 5; ++i)
		v.push_back(i);
	v.insert(v.begin() + 2, 9);
	v.insert(v.end(), 7);
	EXPECT_EQ((std::vector<int>(v.begin(), v.end())), (std::vector<int>{0, 1, 9, 2, 3, 4, 7}));
	v.erase(v.begin() + 1, v.begin() + 3);
	EXPECT_EQ((std::vector<int>(v.begin(), v.end())), (std::vector<int>{0, 2, 3, 4, 7}));
	lesh::tl::erase_if(v, [](int x) { return x % 2 == 0; });
	EXPECT_EQ((std::vector<int>(v.begin(), v.end())), (std::vector<int>{3, 7}));
	v.assign(40, 1);
	const std::size_t grown = v.capacity();
	v.assign(3, 2);
	v.assign(40, 3);
	EXPECT_EQ(v.capacity(), grown) << "a size already seen reallocated";
	EXPECT_EQ(v.size(), 40u);
	EXPECT_EQ(v[39], 3);
}

TEST(LeshtlOrderedNameTable, ListsInNameOrderWhateverTheInsertOrder) {
	lesh::tl::ordered_name_table<int> table;
	std::map<std::string, int, std::less<>> model;
	const char* const names[] = {"yank", "accept", "undo", "kill_line", "beginning", "zz", "a"};
	int value = 0;
	for (const char* name : names) {
		ASSERT_TRUE(table.try_emplace(name, value).second);
		model.emplace(name, value);
		++value;
	}
	EXPECT_FALSE(table.try_emplace("undo", 99).second);
	const int* const kept = table.find("undo");
	EXPECT_TRUE(table.erase("kill_line"));
	EXPECT_FALSE(table.erase("kill_line"));
	model.erase("kill_line");
	table.insert_or_assign("zz", 50);
	model["zz"] = 50;
	EXPECT_EQ(table.find("undo"), kept) << "an erase moved another entry";
	ASSERT_EQ(table.size(), model.size());
	std::size_t at = 0;
	for (const auto& [name, held] : table) {
		const auto& [want_name, want_value] = *std::next(model.begin(), static_cast<long>(at));
		EXPECT_EQ(name, want_name);
		EXPECT_EQ(held, want_value);
		EXPECT_EQ(table.at(at).first, want_name);
		++at;
	}
	EXPECT_EQ(at, model.size());
}

// --- Stage 6c's additions ----------------------------------------------------

TEST(LeshtlVector, SizedRangeAndReverseFormsAgreeWithStdVector) {
	const lesh::tl::vector<int> zeros(3);
	EXPECT_EQ((std::vector<int>(zeros.begin(), zeros.end())), (std::vector<int>{0, 0, 0}));
	const lesh::tl::vector<int> sevens(2, 7);
	EXPECT_EQ((std::vector<int>(sevens.begin(), sevens.end())), (std::vector<int>{7, 7}));
	const std::vector<std::string> source{"a", "bb", "ccc"};
	lesh::tl::vector<std::string> copied(source.begin(), source.end());
	ASSERT_EQ(copied.size(), 3u);
	EXPECT_EQ(copied[2], "ccc");
	copied.assign(source.begin() + 1, source.end());
	EXPECT_EQ((std::vector<std::string>(copied.begin(), copied.end())),
	          (std::vector<std::string>{"bb", "ccc"}));
	lesh::tl::vector<int> v{1, 2, 3};
	const int more[] = {8, 9};
	v.insert(v.begin() + 1, std::begin(more), std::end(more));
	EXPECT_EQ((std::vector<int>(v.begin(), v.end())), (std::vector<int>{1, 8, 9, 2, 3}));
	v.insert(v.end(), std::begin(more), std::end(more));
	v.insert(v.begin(), std::begin(more), std::begin(more));   // empty: nothing moves
	EXPECT_EQ((std::vector<int>(v.begin(), v.end())), (std::vector<int>{1, 8, 9, 2, 3, 8, 9}));
	EXPECT_EQ((std::vector<int>(v.rbegin(), v.rend())), (std::vector<int>{9, 8, 3, 2, 9, 8, 1}));
}

// The prompt's compile-time scanner runs on it, so the type is proved where it
// is used: inside a constant expression, growing past its first block.
constexpr bool constexpr_string_grows_in_a_constant_expression() {
	lesh::tl::constexpr_string text;
	for (int i = 0; i < 40; ++i)
		text.push_back(static_cast<char>('a' + i % 26));
	text.append(text.view().substr(0, 3));   // its own bytes, across growth
	lesh::tl::constexpr_string copy{text};
	copy.clear();
	copy.append("xyz");
	return text.size() == 43 && text.view().substr(40) == "abc" && copy == "xyz";
}
static_assert(constexpr_string_grows_in_a_constant_expression());

TEST(LeshtlConstexprString, AtRunTimeItKeepsItsBlockAcrossClear) {
	lesh::tl::constexpr_string text;
	text.reserve(100);
	const char* const block = text.data();
	text.append(std::string(80, 'q'));
	text.clear();
	text.append("again");
	EXPECT_EQ(text.data(), block);
	EXPECT_EQ(text.view(), "again");
	text.append(text.view());   // a source inside the string, no growth
	EXPECT_EQ(text.view(), "againagain");
	lesh::tl::constexpr_string moved{std::move(text)};
	EXPECT_EQ(moved.data(), block);
	EXPECT_TRUE(text.empty());   // NOLINT(bugprone-use-after-move): defined empty
}

} // namespace

// ---------------------------------------------------------------------------
// THE LESHTL GUARD (#350, ADR-0019): the STL ban, ratcheted per path.
//
// Two rules, two scopes:
//
//  1. In a MIGRATED path, no banned header and no banned name. A path joins
//     kMigrated the day it is clean and never leaves; each stage of #350 moves
//     paths in. A directory entry ends in '/' and covers everything under it.
//  2. Everywhere in src/, no raw malloc, calloc, realloc, free, strdup or
//     strndup: raw blocks come from lesh::tl::alloc (src/leshtl/heap.h), the
//     one file that may name them.
//
// The scan reads code, not comments, the same way NumericParserGuard does: the
// comments that explain a replacement name what was replaced. It is a text
// scan, so a banned type that reaches a migrated file through a header is the
// header's offence, not the file's.
//
// THE RATCHET ONLY TURNS ONE WAY. LeshtlGuard.RemainingPerDirectory prints what
// is left outside the migrated set, per directory, and fails on any file out
// there that is already clean: a clean file joins kMigrated in the commit that
// made it clean (or created it), and from then on rule 1 holds it.

namespace {

std::filesystem::path guard_root() {
	std::filesystem::path here{__FILE__};
	return here.parent_path().parent_path().parent_path(); // tests/unit/<this>
}

constexpr std::string_view kMigrated[] = {
	"src/leshtl/",
	// Whole directories since #350 stage 6a: every file under them is clean.
	"src/substrate/",
	"src/syntax/",
	// The fiber scheduler since #350 stage 6c; its five files that were already
	// clean on 2026-12-19 were listed here one by one.
	"src/fiber/",
	// The command spec model (#407), clean from its first commit.
	"src/spec/",
	// leshnici's builtins, prompt modules and jump as whole directories since
	// #350 stage 6c; their files that were clean on 2026-12-19 were listed here.
	"src/leshnici/coreutils/",
	// take and extract (#418), clean from its first commit.
	"src/leshnici/functions/",
	"src/leshnici/jump/",
	"src/leshnici/prompt/",
	// Clean on 2026-12-19, when stage 1 measured the tree file by file.
	"src/leshnici/leshnici.h",
	// The whole line editor since #350 stage 6b; its nine files that were already
	// clean on 2026-12-19 were listed here one by one.
	"src/leshper/",
	// src/lua since #350 stage 6c: every file but embed_bytecode.cpp, which is
	// exempt below.
	"src/lua/",
	// Whole directories since #350 stage 6c: the UI host (its history, prompt
	// and console implementations) and the runtime, builtins.{h,cpp}' console
	// interfaces included. The one generated file under src/ui/ is exempt below.
	"src/runtime/",
	"src/ui/",
	// lesh's sound (#416), clean from its first commit.
	"src/sound/",
	// Clean on 2026-12-19, #350 stage 6a.
	"src/main.cpp",
	// The three operators FlatBuffers names, over tl::alloc (#350 stage 6d).
	"src/flatbuffers_operators.cpp",
	"src/lazy_libsystem.c",
	// tools/order_file.py's list of the strings a start reads (#418).
	"src/start_strings.cpp",
};

// Files under a migrated directory that are not the shell's own code.
constexpr std::string_view kExempt[] = {
	// `flatc`'s output for history.fbs, which
	// UiHistoryBlobSchema.GeneratedHeaderIsCurrent diffs against a fresh `flatc`
	// run, so it is not edited by hand. Its `std::vector` is in the `...Direct`
	// builders, which nothing in src/ calls.
	"src/ui/history/history_generated.h",
	// A build-time tool that turns Lua into bytecode, on iostreams; it is not
	// linked into lesh.
	"src/lua/embed_bytecode.cpp",
};

// The one file that may call the C library's allocator by name.
constexpr std::string_view kEntryPoint = "src/leshtl/heap.h";
constexpr std::string_view kEntryPointLarge = "src/leshtl/memory_limit.cpp";

constexpr std::string_view kBannedHeaders[] = {
	"string", "vector", "unordered_map", "map", "deque", "functional",
	"iostream", "istream", "ostream", "fstream", "sstream", "iomanip",
};

// Matched as whole names: `std::string` does not match `std::string_view`.
constexpr std::string_view kBannedNames[] = {
	"std::string", "std::vector", "std::unordered_map", "std::map", "std::deque",
	"std::function", "std::shared_ptr", "std::make_shared", "std::to_string",
	"std::cout", "std::cerr", "std::clog", "std::cin", "std::ostream", "std::istream",
	"std::iostream", "std::ifstream", "std::ofstream", "std::fstream",
	"std::stringstream", "std::ostringstream", "std::istringstream",
	// They take a scratch buffer through `operator new(nothrow)`, which the
	// -nostdlib++ release link does not provide, while debug links them fine:
	// three agents met this only at the release build (#369, #371).
	"std::stable_sort", "std::stable_partition", "std::inplace_merge",
};

constexpr std::string_view kRawAllocators[] = {
	"malloc", "calloc", "realloc", "free", "strdup", "strndup",
	// A large tl:: block is a mapping on macOS (#493), which these do not know.
	"reallocf", "malloc_size", "malloc_usable_size", "aligned_alloc", "posix_memalign",
};

bool is_name_byte(char c) {
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

// Everything outside a comment (NumericParserGuard's reading).
std::string guard_code_only(const std::string& line, bool& in_block) {
	std::string out;
	for (size_t i = 0; i < line.size(); ++i) {
		if (in_block) {
			if (line.compare(i, 2, "*/") == 0) {
				in_block = false;
				++i;
			}
			continue;
		}
		if (line.compare(i, 2, "//") == 0)
			break;
		if (line.compare(i, 2, "/*") == 0) {
			in_block = true;
			++i;
			continue;
		}
		out.push_back(line[i]);
	}
	return out;
}

// The banned header an `#include <...>` line names, or an empty view.
std::string_view banned_include(std::string_view code) {
	const size_t hash = code.find_first_not_of(" \t");
	if (hash == std::string_view::npos || code[hash] != '#')
		return {};
	code.remove_prefix(hash + 1);
	code.remove_prefix(std::min(code.find_first_not_of(" \t"), code.size()));
	if (!code.starts_with("include"))
		return {};
	const size_t open = code.find('<');
	const size_t close = code.find('>');
	if (open == std::string_view::npos || close == std::string_view::npos || close < open)
		return {};
	const std::string_view header = code.substr(open + 1, close - open - 1);
	for (const std::string_view banned : kBannedHeaders)
		if (header == banned)
			return banned;
	return {};
}

size_t banned_names_in(std::string_view code, std::vector<std::string>* found) {
	size_t count = 0;
	for (const std::string_view name : kBannedNames) {
		for (size_t at = code.find(name); at != std::string_view::npos;
		     at = code.find(name, at + name.size())) {
			const size_t end = at + name.size();
			if (at > 0 && (is_name_byte(code[at - 1]) || code[at - 1] == ':'))
				continue;
			if (end < code.size() && is_name_byte(code[end]))
				continue;
			++count;
			if (found != nullptr)
				found->emplace_back(name);
		}
	}
	return count;
}

// A call to one of the C allocator's names: `free(`, `std::free (`, `::free(`,
// but not `tl::free(`, `pool.free(` or `p->free(`.
std::string_view raw_allocator_call(std::string_view code) {
	for (const std::string_view name : kRawAllocators) {
		for (size_t at = code.find(name); at != std::string_view::npos;
		     at = code.find(name, at + name.size())) {
			size_t end = at + name.size();
			if (end < code.size() && is_name_byte(code[end]))
				continue;
			while (end < code.size() && (code[end] == ' ' || code[end] == '\t'))
				++end;
			// `std::free` handed on as a deleter is a call as well.
			const bool named = (at >= 5 && code.substr(at - 5, 5) == "std::") ||
			                   (at >= 1 && code[at - 1] == '&');
			if ((end >= code.size() || code[end] != '(') && !named)
				continue;
			size_t before = at;
			if (before >= 5 && code.substr(before - 5, 5) == "std::")
				before -= 5;
			else if (before >= 2 && code.substr(before - 2, 2) == "::")
				before -= 2;
			if (before > 0) {
				const char c = code[before - 1];
				if (is_name_byte(c) || c == '.' || c == '>' || c == ':')
					continue;
			}
			return name;
		}
	}
	return {};
}

bool migrated(std::string_view relative) {
	for (const std::string_view path : kExempt)
		if (relative == path)
			return false;
	for (const std::string_view path : kMigrated) {
		if (path.ends_with('/') ? relative.starts_with(path) : relative == path)
			return true;
	}
	return false;
}

// Every .h, .cpp and .c under src/, as a root-relative path, line by line, with
// the comments taken out.
template <typename Visit>
void for_each_source_line(Visit&& visit) {
	const std::filesystem::path root = guard_root();
	for (const auto& entry : std::filesystem::recursive_directory_iterator(root / "src")) {
		if (!entry.is_regular_file())
			continue;
		const std::filesystem::path& path = entry.path();
		const std::string extension = path.extension().string();
		if (extension != ".h" && extension != ".cpp" && extension != ".c")
			continue;
		const std::string relative = std::filesystem::relative(path, root).generic_string();
		std::ifstream in{path};
		std::string line;
		bool in_block = false;
		for (int number = 1; std::getline(in, line); ++number)
			visit(relative, number, guard_code_only(line, in_block));
	}
}

std::string joined(const std::vector<std::string>& lines) {
	std::string out;
	for (const auto& one : lines)
		out += "  " + one + "\n";
	return out;
}

} // namespace

TEST(LeshtlGuard, EveryMigratedPathExists) {
	// A renamed file would otherwise drop out of the guard without a word.
	const std::filesystem::path root = guard_root();
	ASSERT_TRUE(std::filesystem::exists(root / kEntryPoint))
		<< "the guard could not find the source tree from __FILE__ (" << __FILE__ << ")";
	for (const std::string_view path : kMigrated)
		EXPECT_TRUE(std::filesystem::exists(root / path)) << path << " is migrated but gone";
}

TEST(LeshtlGuard, NoBannedHeaderOrNameInAMigratedPath) {
	std::vector<std::string> offences;
	for_each_source_line([&](const std::string& file, int number, const std::string& code) {
		if (!migrated(file))
			return;
		std::vector<std::string> names;
		if (const std::string_view header = banned_include(code); !header.empty())
			names.emplace_back("<" + std::string(header) + ">");
		banned_names_in(code, &names);
		for (const auto& name : names)
			offences.emplace_back(file + ":" + std::to_string(number) + ": " + name + " -- " + code);
	});
	EXPECT_TRUE(offences.empty())
		<< "a migrated path uses what leshtl replaces (ADR-0019). Use the leshtl type,\n"
		<< "or std::string_view / std::span / std::array, which stay.\n"
		<< joined(offences);
}

TEST(LeshtlGuard, NoRawAllocatorCallOutsideTheEntryPoint) {
	std::vector<std::string> offences;
	for_each_source_line([&](const std::string& file, int number, const std::string& code) {
		if (file == kEntryPoint || file == kEntryPointLarge)
			return;
		if (const std::string_view name = raw_allocator_call(code); !name.empty())
			offences.emplace_back(file + ":" + std::to_string(number) + ": " + std::string(name) +
			                      " -- " + code);
	});
	EXPECT_TRUE(offences.empty())
		<< "a raw block is taken or released outside src/leshtl/heap.h. Use\n"
		<< "lesh::tl::alloc / realloc / free: under the default build they are a\n"
		<< "different heap, and a block crossing between the two corrupts one of them.\n"
		<< joined(offences);
}

TEST(LeshtlGuard, RemainingPerDirectory) {
	struct remaining {
		size_t uses = 0;
		size_t files = 0;
	};
	std::map<std::string, size_t> by_file;
	for_each_source_line([&](const std::string& file, int, const std::string& code) {
		if (migrated(file))
			return;
		size_t& uses = by_file[file];
		if (!banned_include(code).empty())
			++uses;
		uses += banned_names_in(code, nullptr);
	});
	std::map<std::string, remaining> by_directory;
	for (const auto& [file, uses] : by_file) {
		remaining& dir = by_directory[std::filesystem::path(file).parent_path().generic_string()];
		dir.uses += uses;
		++dir.files;
	}
	std::printf("[ leshtl   ] left outside the %zu migrated paths:\n", std::size(kMigrated));
	for (const auto& [dir, left] : by_directory)
		std::printf("[ leshtl   ]   %-24s %5zu banned uses in %3zu files\n", dir.c_str(), left.uses,
		            left.files);
	for (const auto& [file, uses] : by_file)
		EXPECT_GT(uses, 0u) << file << " is clean: add it to kMigrated, where the guard holds it";
}

// The short scan and the memchr behind it answer as string_view::find does, on
// both sides of the sixteen bytes between them.
TEST(LeshtlFindByte, AnswersAsFindDoes) {
	for (size_t size = 0; size <= 40; ++size) {
		const std::string without(size, 'a');
		EXPECT_EQ(lesh::tl::find_byte(without, '='), std::string_view::npos) << size;
		for (size_t at = 0; at < size; ++at) {
			std::string text = without;
			text[at] = '=';
			text.back() = '=';
			EXPECT_EQ(lesh::tl::find_byte(text, '='), at) << size;
		}
	}
	EXPECT_EQ(lesh::tl::find_byte({}, 'a'), std::string_view::npos);
}
