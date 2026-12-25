#include "leshtl/insertion_map.h"
#include "runtime/executor.h"
#include "runtime/shell_state.h"
#include "syntax/parser.h"

#include "interactive_signal_guard.h"
#include "temp_path.h"

#include <gtest/gtest.h>

#include <cstdio>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

using namespace lesh::runtime;
using namespace lesh::syntax;

// Associative arrays (#365): the map that stores one, the state's hash
// writers and readers, and what the executor and `typeset` do with them. The
// differential cases are tests/spec_zsh_native/assoc.spec and
// tests/spec_bash/assoc.spec.

namespace {

using strings = std::vector<std::string>;

strings keys_of(const lesh::tl::insertion_map& map) {
	strings out;
	for (size_t i = 0; i < map.slots(); ++i)
		if (map.at(i).live)
			out.emplace_back(map.at(i).key.view());
	return out;
}

} // namespace

// --- the map ------------------------------------------------------------------

TEST(LeshtlInsertionMap, IteratesInInsertionOrderAndFinds) {
	lesh::tl::insertion_map map;
	for (const char* k : {"z", "a", "m"})
		map.try_emplace(k).first->assign(std::string_view{k});
	EXPECT_EQ(keys_of(map), (strings{"z", "a", "m"}));
	ASSERT_NE(map.find("a"), nullptr);
	EXPECT_EQ(map.find("a")->view(), "a");
	EXPECT_EQ(map.find("q"), nullptr);
	EXPECT_FALSE(map.try_emplace("a").second);
	EXPECT_EQ(map.size(), 3u);
}

TEST(LeshtlInsertionMap, AnEraseKeepsTheOrderAndAReinsertGoesLast) {
	lesh::tl::insertion_map map;
	for (const char* k : {"a", "b", "c"})
		(void)map.try_emplace(k);
	EXPECT_TRUE(map.erase("a"));
	EXPECT_FALSE(map.erase("a"));
	(void)map.try_emplace("a");
	EXPECT_EQ(keys_of(map), (strings{"b", "c", "a"}));
}

TEST(LeshtlInsertionMap, MatchesAModelThroughGrowthErasesAndPacking) {
	// Inserts and erases in a pattern that rehashes, leaves long probe runs to
	// shift back, and packs the tombstones out more than once.
	lesh::tl::insertion_map map;
	std::map<std::string, std::string> model;
	strings order;
	uint32_t seed = 12345;
	for (int step = 0; step < 20000; ++step) {
		seed = seed * 1103515245u + 12345u;
		const std::string key = "k" + std::to_string((seed >> 8) % 600);
		if ((seed >> 4) % 3 == 0) {
			const bool had = model.erase(key) != 0;
			EXPECT_EQ(map.erase(key), had);
			if (had)
				order.erase(std::find(order.begin(), order.end(), key));
		} else {
			const auto [value, created] = map.try_emplace(key);
			EXPECT_EQ(created, model.find(key) == model.end());
			if (created)
				order.push_back(key);
			value->assign(std::to_string(step));
			model[key] = std::to_string(step);
		}
	}
	EXPECT_EQ(map.size(), model.size());
	EXPECT_EQ(keys_of(map), order);
	for (const auto& [k, v] : model) {
		ASSERT_NE(map.find(k), nullptr) << k;
		EXPECT_EQ(map.find(k)->view(), v);
	}
}

// --- the state ----------------------------------------------------------------

namespace {

strings values_of(const shell_state& state, std::string_view name) {
	parameter_value v;
	array_view keys;
	if (!state.lookup_value(name, v) || !v.is_hash() || !state.lookup_keys(name, v.elements, keys))
		return {"<not a hash>"};
	strings out;
	for (uint32_t i = 0; i < v.elements.count; ++i)
		out.emplace_back(std::string{keys[i]} + "=" + std::string{v.elements[i]});
	return out;
}

} // namespace

TEST(ShellStateHash, KeysAreWrittenReadAndListedInOrder) {
	shell_state state;
	ASSERT_TRUE(state.make_hash("h"));
	EXPECT_TRUE(state.is_hash("h"));
	EXPECT_TRUE(state.is_array("h"));
	ASSERT_TRUE(state.set_key("h", "b", "2"));
	ASSERT_TRUE(state.set_key("h", "a", "1"));
	ASSERT_TRUE(state.set_key("h", "b", "two"));
	std::string_view value;
	ASSERT_TRUE(state.lookup_key("h", "b", value));
	EXPECT_EQ(value, "two");
	EXPECT_FALSE(state.lookup_key("h", "c", value));
	EXPECT_EQ(values_of(state, "h"), (strings{"b=two", "a=1"}));
	EXPECT_EQ(state.array_length("h"), 2u);
	EXPECT_FALSE(state.lookup("h", value)) << "a hash is no scalar";
}

TEST(ShellStateHash, APeekLeavesTheListingAlone) {
	shell_state state;
	ASSERT_TRUE(state.make_hash("h"));
	ASSERT_TRUE(state.set_key("h", "a", "1"));
	parameter_value v;
	ASSERT_TRUE(state.peek_value("h", v));
	EXPECT_TRUE(v.is_hash());
	EXPECT_EQ(v.elements.count, 0u) << "a peek does not list";
	ASSERT_TRUE(state.lookup_value("h", v));
	EXPECT_EQ(v.elements.count, 1u);
}

TEST(ShellStateHash, AListIsPairsAndAnOddOneIsRefusedUnlessBash) {
	shell_state state;
	ASSERT_TRUE(state.make_hash("h"));
	const std::string_view pairs[] = {"x", "1", "y", "2"};
	ASSERT_TRUE(state.set_array("h", pairs));
	EXPECT_EQ(values_of(state, "h"), (strings{"x=1", "y=2"}));
	const std::string_view more[] = {"z", "3", "x", "9"};
	ASSERT_TRUE(state.append_array("h", more));
	EXPECT_EQ(values_of(state, "h"), (strings{"x=9", "y=2", "z=3"}));
	const std::string_view odd[] = {"a", "1", "b"};
	EXPECT_FALSE(state.set_array("h", odd));
	EXPECT_EQ(values_of(state, "h"), (strings{"x=9", "y=2", "z=3"})) << "a refusal writes nothing";
	state.install_emulation({emulation::bash, true});
	ASSERT_TRUE(state.set_array("h", odd));
	EXPECT_EQ(values_of(state, "h"), (strings{"a=1", "b="}));
}

TEST(ShellStateHash, AListMayReadTheHashItReplaces) {
	shell_state state;
	ASSERT_TRUE(state.make_hash("h"));
	ASSERT_TRUE(state.set_key("h", "a", "1"));
	ASSERT_TRUE(state.set_key("h", "b", "2"));
	parameter_value v;
	array_view keys;
	ASSERT_TRUE(state.lookup_value("h", v));
	ASSERT_TRUE(state.lookup_keys("h", {}, keys));
	// h=(b ${h[a]} c ${h[b]}): the pairs view the listing being replaced.
	const std::string_view pairs[] = {keys[1], v.elements[0], "c", v.elements[1]};
	ASSERT_TRUE(state.set_array("h", pairs));
	EXPECT_EQ(values_of(state, "h"), (strings{"b=1", "c=2"}));
}

TEST(ShellStateHash, UnsetKeyAndAppend) {
	shell_state state;
	ASSERT_TRUE(state.make_hash("h"));
	ASSERT_TRUE(state.set_key("h", "a", "x"));
	ASSERT_TRUE(state.set_key("h", "a", "y", true));
	ASSERT_TRUE(state.set_key("h", "b", "z", true));
	EXPECT_EQ(values_of(state, "h"), (strings{"a=xy", "b=z"}));
	ASSERT_TRUE(state.unset_key("h", "a"));
	ASSERT_TRUE(state.unset_key("h", "nokey"));
	EXPECT_EQ(values_of(state, "h"), (strings{"b=z"}));
}

TEST(ShellStateHash, AReadonlyHashRefusesEveryWrite) {
	shell_state state;
	ASSERT_TRUE(state.make_hash("h"));
	ASSERT_TRUE(state.set_key("h", "a", "1"));
	state.mark_readonly("h");
	EXPECT_FALSE(state.set_key("h", "a", "2"));
	EXPECT_FALSE(state.unset_key("h", "a"));
	const std::string_view pairs[] = {"x", "1"};
	EXPECT_FALSE(state.set_array("h", pairs));
	EXPECT_FALSE(state.make_hash("h"));
	EXPECT_EQ(values_of(state, "h"), (strings{"a=1"}));
}

TEST(ShellStateHash, AKeyWriteToANonHashIsRefused) {
	shell_state state;
	ASSERT_TRUE(state.set("s", "v"));
	EXPECT_FALSE(state.set_key("s", "a", "1"));
	EXPECT_FALSE(state.set_key("nosuch", "a", "1"));
	EXPECT_FALSE(state.is_hash("s"));
}

TEST(ShellStateHash, AScalarWriteMakesAScalarAndKsharraysWritesKeyZero) {
	shell_state state;
	ASSERT_TRUE(state.make_hash("h"));
	ASSERT_TRUE(state.set_key("h", "a", "1"));
	ASSERT_TRUE(state.set("h", "s"));
	EXPECT_FALSE(state.is_hash("h"));
	ASSERT_TRUE(state.make_hash("g"));
	state.install_emulation({emulation::bash, true});
	ASSERT_TRUE(state.set("g", "z"));
	EXPECT_EQ(values_of(state, "g"), (strings{"0=z"}));
}

TEST(ShellStateHash, ALocalHashHidesTheGlobalAndComesBack) {
	shell_state state;
	ASSERT_TRUE(state.make_hash("h"));
	ASSERT_TRUE(state.set_key("h", "g", "1"));
	state.enter_function_scope();
	ASSERT_TRUE(state.make_local("h"));
	ASSERT_TRUE(state.make_hash("h"));
	ASSERT_TRUE(state.set_key("h", "l", "2"));
	EXPECT_EQ(values_of(state, "h"), (strings{"l=2"}));
	state.leave_function_scope();
	EXPECT_EQ(values_of(state, "h"), (strings{"g=1"}));
}

TEST(ShellStateHash, ASavedValueRoundTripsAHash) {
	shell_state state;
	ASSERT_TRUE(state.make_hash("h"));
	ASSERT_TRUE(state.set_key("h", "a", "1"));
	ASSERT_TRUE(state.set_key("h", "b", ""));
	shell_state::saved_value saved = state.save_value("h");
	ASSERT_TRUE(state.set("h", "x"));
	state.restore_value(std::move(saved));
	EXPECT_EQ(values_of(state, "h"), (strings{"a=1", "b="}));
}

TEST(ShellStateHash, TheListingRowsCarryKeysAndValues) {
	shell_state state;
	ASSERT_TRUE(state.make_hash("h"));
	ASSERT_TRUE(state.set_key("h", "k", "v"));
	for (const auto& row : state.variables()) {
		if (row.name != "h")
			continue;
		EXPECT_TRUE(row.is_array);
		EXPECT_TRUE(row.is_hash);
		ASSERT_EQ(row.keys.count, 1u);
		EXPECT_EQ(row.keys[0], "k");
		EXPECT_EQ(row.elements[0], "v");
		return;
	}
	FAIL() << "no row for h";
}

TEST(ShellStateHash, TheProcessCountsItsHashesInAndOut) {
	const uint32_t before = g_hashes_alive.load();
	{
		shell_state state;
		ASSERT_TRUE(state.make_hash("h"));
		ASSERT_TRUE(state.make_hash("g"));
		EXPECT_EQ(g_hashes_alive.load(), before + 2);
		const std::string_view pairs[] = {"k", "v"};
		ASSERT_TRUE(state.set_array("h", pairs));  // a list's scratch map comes and goes
		EXPECT_EQ(g_hashes_alive.load(), before + 2);
		ASSERT_TRUE(state.set("g", "scalar"));
		EXPECT_EQ(g_hashes_alive.load(), before + 1);
		ASSERT_TRUE(state.unset("h"));
		EXPECT_EQ(g_hashes_alive.load(), before);
		ASSERT_TRUE(state.make_hash("h"));
	}
	EXPECT_EQ(g_hashes_alive.load(), before) << "the shell's end lets its hashes go";
}

TEST(ShellStateHash, TheTypeIsAssociation) {
	shell_state state;
	ASSERT_TRUE(state.make_hash("h"));
	char out[64];
	const size_t n = state.describe_parameter("h", out, sizeof out);
	EXPECT_EQ(std::string_view(out, n), "association");
}

// --- the executor and typeset --------------------------------------------------

namespace {

class ExecutorHash : public ::testing::Test {
protected:
	lesh::tl::buffer_pool pool{1024 * 64};
	shell_state state;
	lesh::testing::temp_path scratch;

	int run(std::string_view src) {
		const tree t = parse(pool, src);
		tree_walking_executor ex{pool, state};
		return ex.run(t);
	}
	std::string capture(std::string_view src, std::string_view fd = "1") {
		const std::string path = scratch.file("hash_capture.txt");
		std::remove(path.c_str());
		std::string wrapped{"{ "};
		wrapped.append(src);
		wrapped += "; } ";
		wrapped.append(fd);
		wrapped += "> ";
		wrapped += path;
		(void)run(wrapped);
		std::ifstream in{path};
		std::ostringstream text;
		text << in.rdbuf();
		std::remove(path.c_str());
		return text.str();
	}
};

} // namespace

TEST_F(ExecutorHash, ASubscriptOnAHashIsAKeyNeverArithmetic) {
	EXPECT_EQ(run("typeset -A h; i=5; h[i+1]=x; h[$i]=y"), 0);
	EXPECT_EQ(values_of(state, "h"), (strings{"i+1=x", "5=y"}));
	EXPECT_EQ(capture("echo ${h[i+1]} $h[5] ${h[6]-unset}"), "x y unset\n");
}

TEST_F(ExecutorHash, TheKeyedListAndThePairsList) {
	EXPECT_EQ(run("typeset -A h=([a]=1 [b]='x y'); typeset -A g=(p 1 q 2)"), 0);
	EXPECT_EQ(values_of(state, "h"), (strings{"a=1", "b=x y"}));
	EXPECT_EQ(values_of(state, "g"), (strings{"p=1", "q=2"}));
	EXPECT_EQ(run("g+=([r]=3)"), 0);
	EXPECT_EQ(values_of(state, "g"), (strings{"p=1", "q=2", "r=3"}));
}

TEST_F(ExecutorHash, AMixedListIsRefused) {
	const lesh::testing::interactive_disposition_guard signals;
	state.set_interactive(true);  // report and carry on
	EXPECT_EQ(run("typeset -A h; h=([a]=1 b 2) 2>/dev/null"), 1) << "zsh's error abort";
	EXPECT_EQ(state.array_length("h"), 0u);
}

TEST_F(ExecutorHash, TheFlagsChooseKeysValuesOrBoth) {
	ASSERT_EQ(run("typeset -A h=(b 2 a 1)"), 0);
	EXPECT_EQ(capture("echo ${(k)h}; echo ${(v)h}; echo ${(kv)h}; echo ${(ok)h}"),
	          "b a\n2 1\nb 2 a 1\na b\n");
}

TEST_F(ExecutorHash, ATraceSpellsTheKeyAsItLanded) {
	EXPECT_EQ(capture("PS4='+ '; typeset -A h; k=x; set -x; h[$k]=v; set +x", "2"),
	          "+ h[x]=v \n+ set +x\n");
}

TEST_F(ExecutorHash, UnsetTakesOneKeyAsWritten) {
	ASSERT_EQ(run("typeset -A h; h[a]=1; h['a b']=2; unset \"h[a]\""), 0);
	EXPECT_EQ(values_of(state, "h"), (strings{"'a b'=2"})) << "zsh's key keeps its quotes";
}

TEST_F(ExecutorHash, TypesetPrintsZshsFormAndBashsUnderTheBashPreset) {
	ASSERT_EQ(run("typeset -A h=(k 'a b')"), 0);
	EXPECT_EQ(capture("typeset -p h"), "typeset -A h=( [k]='a b' )\n");
	state.install_emulation({emulation::bash, true});
	EXPECT_EQ(capture("declare -p h"), "declare -A h=([k]=\"a b\" )\n");
	EXPECT_EQ(capture("declare -A e; declare -p e"), "declare -A e\n");
}
