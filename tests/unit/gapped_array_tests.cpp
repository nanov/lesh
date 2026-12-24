#include "runtime/executor.h"
#include "runtime/shell_state.h"
#include "syntax/parser.h"

#include "temp_path.h"

#include <gtest/gtest.h>

#include <climits>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

using namespace lesh::runtime;
using namespace lesh::syntax;

// Arrays with gaps, bash's (#349): the bash preset makes them, every preset
// reads the ones there are.

namespace {

using entries = std::vector<std::pair<int64_t, std::string>>;

class GappedArray : public ::testing::Test {
protected:
	lesh::tl::buffer_pool pool{1024 * 64};
	shell_state state;
	lesh::testing::temp_path scratch;

	GappedArray() { state.install_emulation({emulation::bash, true}); }

	void place(std::string_view name, const entries& in) {
		shell_state::saved_value value;
		value.name.assign(name);
		value.was_set = value.was_array = true;
		for (const auto& [index, text] : in) {
			value.bytes.append(text.data(), text.size());
			value.ends.push_back(static_cast<uint32_t>(value.bytes.size()));
			value.indices.push_back(index);
		}
		state.restore_value(std::move(value));
	}

	entries held(std::string_view name) const {
		parameter_value v;
		if (!state.lookup_value(name, v) || !v.is_array)
			return {{-1, "<not an array>"}};
		const array_indices gapped = state.lookup_indices(name);
		EXPECT_EQ(v.shape == array_shape::gapped, gapped.count != 0);
		entries out;
		for (uint32_t i = 0; i < v.elements.count; ++i)
			out.emplace_back(gapped.count != 0 ? gapped.at[i] : i, v.elements[i]);
		return out;
	}

	int run(std::string_view src) {
		const std::string source{src};
		const tree t = parse(pool, source, &state);
		tree_walking_executor ex{pool, state};
		return ex.run(t);
	}

	std::string output(std::string_view src) {
		const std::string path = scratch.file("out");
		(void)run("{ " + std::string{src} + "\n} > " + path + " 2>&1");
		std::ifstream in{path};
		std::ostringstream text;
		text << in.rdbuf();
		return text.str();
	}
};

} // namespace

TEST(ArrayIndices, PositionAndEnd) {
	const int64_t at[] = {2, 5, INT64_MAX};
	const array_indices three{at, 3};
	EXPECT_EQ(three.position(0), 0u);
	EXPECT_EQ(three.position(2), 0u);
	EXPECT_EQ(three.position(3), 1u);
	EXPECT_EQ(three.position(6), 2u);
	EXPECT_TRUE(three.has(INT64_MAX));
	EXPECT_FALSE(three.has(4));
	EXPECT_EQ(three.end(), uint64_t{1} << 63);
	EXPECT_EQ((array_indices{at, 2}.position(6)), 2u);
	EXPECT_EQ((array_indices{at, 2}.end()), 6u);
	EXPECT_EQ(array_indices{}.end(), 0u);
}

TEST(ArrayIndices, ASubscriptNamesAnIndex) {
	using namespace zsh_opt;
	EXPECT_EQ(index_named(subscript_index(0, true), 3), 0);
	EXPECT_EQ(index_named(subscript_index(INT64_MAX - 1, true), 3), INT64_MAX - 1);
	EXPECT_EQ(index_named(subscript_index(INT64_MAX, true), 3), INT64_MAX);
	EXPECT_EQ(index_named(subscript_index(-1, true), 3), 2);
	EXPECT_EQ(index_named(subscript_index(-3, true), 3), 0);
	EXPECT_EQ(index_named(subscript_index(-4, true), 3), -1);
	EXPECT_EQ(index_named(subscript_index(INT64_MIN, true), 3), -1);
	EXPECT_EQ(index_named(subscript_index(-1, true), uint64_t{1} << 63), INT64_MAX);
	EXPECT_EQ(index_named(subscript_index(0, false), 3), -1);
	EXPECT_EQ(index_named(subscript_index(1, false), 3), 0);
	EXPECT_EQ(subscript_index(INT64_MAX, false), INT64_MAX);
}

TEST_F(GappedArray, ElementsAreReadByIndex) {
	place("a", {{2, "x"}, {5, "y"}, {9, "z"}});
	EXPECT_EQ(output("echo \"[${a[2]}] [${a[3]}] [${a[3]-un}] [${a[-1]}] [${a[-5]}] [${a[-2]-un}]\""),
	          "[x] [] [un] [z] [y] [un]\n");
	EXPECT_EQ(output("echo \"[$a] [${a-un}] [${#a}] ${#a[@]} ${#a[5]} [${a[@]}]\""),
	          "[] [un] [0] 3 1 [x y z]\n");
	EXPECT_EQ(output("echo \"${!a[@]}\"; echo \"${a[@]@K}\"; declare -p a"),
	          "2 5 9\n2 \"x\" 5 \"y\" 9 \"z\"\ndeclare -a a=([2]=\"x\" [5]=\"y\" [9]=\"z\")\n");
	place("n", {{1, "4"}, {4, "6"}});
	EXPECT_EQ(output("echo $((n[1]+n[4])) $((n[2])) $((n[-1])) $((n))"), "10 0 6 0\n");
}

TEST_F(GappedArray, ANegativeSubscriptBeforeTheStartIsReported) {
	place("a", {{2, "x"}, {5, "y"}});
	const std::string wrong = output("echo \"[${a[-7]}]\" $?");
	EXPECT_NE(wrong.find("a: bad array subscript"), std::string::npos) << wrong;
	EXPECT_NE(wrong.find("[] 0\n"), std::string::npos) << wrong;
	const std::string sum = output("echo $((a[-7]))");
	EXPECT_NE(sum.find("a: bad array subscript"), std::string::npos) << sum;
	EXPECT_NE(sum.find("\n0\n"), std::string::npos) << sum;
}

TEST_F(GappedArray, SlicesCountFromAnIndex) {
	place("a", {{1, "a"}, {3, "b"}, {5, "c"}, {9, "d"}});
	EXPECT_EQ(output("echo \"[${a[@]:0}] [${a[@]:2}] [${a[@]:2:2}] [${a[@]:3:1}] [${a[@]: -1}]"
	                 " [${a[@]: -4}] [${a[@]: -5:1}] [${a[@]: -20}] [${a[@]:10}] [${a[@]:1:0}]\""),
	          "[a b c d] [b c d] [b c] [b] [d] [d] [c] [] [] []\n");
	const std::string wrong = output("echo \"${a[@]:1:-1}\"");
	EXPECT_NE(wrong.find("-1: substring expression < 0"), std::string::npos) << wrong;
}

TEST_F(GappedArray, TheTestsAskForTheIndex) {
	place("a", {{2, "x"}, {5, ""}});
	EXPECT_EQ(output("for i in 0 2 3 5 -1 -4 @; do [[ -v a[$i] ]]; printf %s $?; test -v \"a[$i]\";"
	                 " printf '%s ' $?; done; [[ -v a ]]; printf %s $?; test -v a; echo $?"),
	          "11 00 11 00 00 00 00 11\n");
}

TEST_F(GappedArray, ANamerefMayNameAnElement) {
	place("a", {{2, "x"}, {5, "y"}});
	EXPECT_EQ(output("declare -n r='a[5]'; echo $r; declare -n s='a[3]'; echo ${s-un};"
	                 " declare -n t='a[-4]'; echo $t"),
	          "y\nun\nx\n");
}

TEST_F(GappedArray, TheHighestIndexIsReadable) {
	place("a", {{0, "x"}, {INT64_MAX, "y"}});
	EXPECT_EQ(output("echo ${a[9223372036854775807]} ${a[-1]} $((a[-1])) ${!a[@]}"),
	          "y y 0 0 9223372036854775807\n");
}

TEST_F(GappedArray, ZshReadsAGappedArrayByIndex) {
	place("a", {{1, "x"}, {4, "y"}, {5, "z"}});
	state.install_emulation({emulation::zsh, true});
	EXPECT_EQ(output("echo \"[$a[2]] [${a[1]-un}] [$a[-1]] $#a [$a] [$a[2,5]] [$a[3,4]] $a[(i)y] $a[(i)q]\""),
	          "[x] [un] [z] 3 [x y z] [x y] [] 5 7\n");
}

TEST_F(GappedArray, ASavedValueKeepsItsIndices) {
	const entries in{{2, "x"}, {5, "y"}};
	place("a", in);
	auto saved = state.save_value("a");
	ASSERT_TRUE(state.set("a", "scalar"));
	ASSERT_TRUE(state.unset("a"));
	state.restore_value(std::move(saved));
	EXPECT_EQ(held("a"), in);
	EXPECT_EQ(output("x=$(unset a; echo \"[$a]\"); echo \"$x ${!a[@]}\""), "[] 2 5\n");
	const std::string_view dense[] = {"p", "q"};
	ASSERT_TRUE(state.set_array("a", dense));
	EXPECT_EQ(held("a"), (entries{{0, "p"}, {1, "q"}}));
}
