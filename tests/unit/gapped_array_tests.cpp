#include "runtime/executor.h"
#include "runtime/shell_state.h"
#include "syntax/parser.h"

#include "temp_path.h"

#include <gtest/gtest.h>

#include <climits>
#include <cstdio>
#include <fstream>
#include <map>
#include <random>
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

// --- writes ---------------------------------------------------------------------

TEST_F(GappedArray, AWritePastTheEndOpensAGapAndFillingItClosesIt) {
	EXPECT_EQ(run("a=(p q); a[4]=t"), 0);
	EXPECT_EQ(held("a"), (entries{{0, "p"}, {1, "q"}, {4, "t"}}));
	EXPECT_EQ(run("a[3]=s; a[1]=QQ; a+=(u)"), 0);
	EXPECT_EQ(held("a"), (entries{{0, "p"}, {1, "QQ"}, {3, "s"}, {4, "t"}, {5, "u"}}));
	EXPECT_EQ(run("a[2]=r"), 0);
	EXPECT_EQ(held("a"), (entries{{0, "p"}, {1, "QQ"}, {2, "r"}, {3, "s"}, {4, "t"}, {5, "u"}}));
	EXPECT_EQ(run("a[-1]=U; a[-6]=P; a[6]=v"), 0);
	EXPECT_EQ(held("a"),
	          (entries{{0, "P"}, {1, "QQ"}, {2, "r"}, {3, "s"}, {4, "t"}, {5, "U"}, {6, "v"}}));
	EXPECT_EQ(run("b[3]=x; b[0]=w; (( b[2] = 7 )); b[1]=''"), 0);
	EXPECT_EQ(held("b"), (entries{{0, "w"}, {1, ""}, {2, "7"}, {3, "x"}}));
}

TEST_F(GappedArray, UnsetTakesTheElementAway) {
	EXPECT_EQ(run("a=(0 1 2 3 4); unset 'a[2]'"), 0);
	EXPECT_EQ(held("a"), (entries{{0, "0"}, {1, "1"}, {3, "3"}, {4, "4"}}));
	EXPECT_EQ(run("unset 'a[0]' 'a[2]' 'a[99]'"), 0);
	EXPECT_EQ(held("a"), (entries{{1, "1"}, {3, "3"}, {4, "4"}}));
	EXPECT_EQ(run("unset 'a[-1]' 'a[-1]'"), 0);
	EXPECT_EQ(held("a"), (entries{{1, "1"}}));
	EXPECT_EQ(run("unset 'a[1]'"), 0);
	EXPECT_EQ(held("a"), entries{});
	EXPECT_EQ(run("a+=(z)"), 0);
	EXPECT_EQ(held("a"), (entries{{0, "z"}}));
	// The last ones of a dense Array leave it dense, and so does closing up.
	EXPECT_EQ(run("a=(0 1 2 3); unset 'a[3]'; unset 'a[1]'; unset 'a[2]'"), 0);
	EXPECT_EQ(held("a"), (entries{{0, "0"}}));
}

TEST_F(GappedArray, AppendingToAnElement) {
	EXPECT_EQ(run("a=(p q); a[4]+=t; a[4]+=u; a[0]+=x; a+=y; a[-1]+=v"), 0);
	EXPECT_EQ(held("a"), (entries{{0, "pxy"}, {1, "q"}, {4, "tuv"}}));
	EXPECT_EQ(run("unset 'a[0]'; a+=w"), 0);
	EXPECT_EQ(held("a"), (entries{{0, "w"}, {1, "q"}, {4, "tuv"}}));
}

TEST_F(GappedArray, AValueReadFromTheArrayItGoesInto) {
	EXPECT_EQ(run("a=(one two); a[9]=${a[1]}; a[4]=${a[9]}; a[0]=${a[4]}; a[6]=\"${a[*]}\""), 0);
	EXPECT_EQ(held("a"), (entries{{0, "two"}, {1, "two"}, {4, "two"}, {6, "two two two two"}, {9, "two"}}));
}

TEST_F(GappedArray, AScalarBecomesElementZero) {
	EXPECT_EQ(run("s=hello; s[2]=y; t=hello; t[0]=x; u=hello; u[-1]+=z; v=hello; v[1]=$v"), 0);
	EXPECT_EQ(held("s"), (entries{{0, "hello"}, {2, "y"}}));
	EXPECT_EQ(held("t"), (entries{{0, "x"}}));
	EXPECT_EQ(held("u"), (entries{{0, "helloz"}}));
	EXPECT_EQ(held("v"), (entries{{0, "hello"}, {1, "hello"}}));
	EXPECT_NE(output("w=hello; w[-3]=x").find("w[-3]: bad array subscript"), std::string::npos);
	EXPECT_EQ(output("echo $w; declare -p w"), "hello\ndeclare -- w=\"hello\"\n");
	EXPECT_EQ(output("f() { local l; l[-1]=x 2>/dev/null; }; g() { local l; printf -v 'l[-1]' x 2>/dev/null;"
	                 " echo ${l+set}; declare -p l; }; g"),
	          "\ndeclare -- l\n");
}

TEST_F(GappedArray, TheHighestIndexIsWritable) {
	EXPECT_EQ(run("a=(x); a[9223372036854775807]=y"), 0);
	const entries both{{0, "x"}, {INT64_MAX, "y"}};
	EXPECT_EQ(held("a"), both);
	EXPECT_NE(run("a+=(z)"), 0);
	EXPECT_EQ(held("a"), both);
	EXPECT_NE(run("a[9223372036854775808]=z"), 0);
	EXPECT_EQ(held("a"), both);
	EXPECT_EQ(run("a[1099511627776]=t; unset 'a[-1]'"), 0);
	EXPECT_EQ(held("a"), (entries{{0, "x"}, {1099511627776, "t"}}));
}

TEST_F(GappedArray, ARefusedWriteChangesNothing) {
	const entries before{{2, "x"}, {5, "y"}};
	place("a", before);
	EXPECT_NE(output("a[-7]=q").find("a[-7]: bad array subscript"), std::string::npos);
	EXPECT_NE(output("unset 'a[-7]'").find(": bad array subscript"), std::string::npos);
	EXPECT_NE(output("a[1]=(p q)").find("a[1]: cannot assign list to array member"),
	          std::string::npos);
	EXPECT_NE(output("(( a[-7] = 1 )); echo $?").find("a[-7]: bad array subscript\n0"), std::string::npos);
	EXPECT_EQ(held("a"), before);
	EXPECT_NE(run("readonly a; a[3]=z"), 0);
	EXPECT_NE(run("unset 'a[2]'"), 0);
	EXPECT_NE(run("(( a[3] = 1 ))"), 0);
	EXPECT_NE(run("a+=(z)"), 0);
	EXPECT_EQ(held("a"), before);
	EXPECT_NE(run("n[-1]=q"), 0);
	EXPECT_EQ(output("echo ${n-unset}"), "unset\n");
}

TEST_F(GappedArray, OnlyTheBashPresetOpensGaps) {
	for (const char* preset : {"zsh", "sh", "ksh", "lesh"}) {
		EXPECT_EQ(output("emulate " + std::string{preset} +
		                 "; a=(p q r); a[7]=x; unset 'a[2]'; b=([4]=y); emulate bash;"
		                 " echo ${#a[@]} ${#b[@]}; unset a b"),
		          std::string{preset} == "ksh" || std::string{preset} == "sh" ? "8 5\n" : "7 4\n")
			<< preset;
	}
}

TEST_F(GappedArray, WhatTheZshPresetWritesIntoOne) {
	const entries in{{1, "x"}, {4, "y"}};
	const auto after = [&](const char* source) {
		state.install_emulation({emulation::bash, true});
		(void)run("unset a");
		place("a", in);
		state.install_emulation({emulation::zsh, true});
		(void)run(source);
		return held("a");
	};
	EXPECT_EQ(after("a[2]=X"), (entries{{1, "X"}, {4, "y"}}));
	EXPECT_EQ(after("a[3]=n"), (entries{{1, "x"}, {2, "n"}, {4, "y"}}));
	EXPECT_EQ(after("a[9]=n"), (entries{{1, "x"}, {4, "y"}, {8, "n"}}));
	EXPECT_EQ(after("a+=(n m)"), (entries{{1, "x"}, {4, "y"}, {5, "n"}, {6, "m"}}));
	EXPECT_EQ(after("a[2,3]=(n)"), (entries{{0, ""}, {1, "n"}, {2, ""}, {3, "y"}}));
	EXPECT_EQ(after("a[1]=()"), (entries{{0, "x"}, {1, ""}, {2, ""}, {3, "y"}}));
	EXPECT_EQ(after("a[2]+=(n)"), (entries{{0, ""}, {1, "x"}, {2, "n"}, {3, ""}, {4, ""}, {5, "y"}}));
	EXPECT_EQ(after("shift a"), (entries{{0, "x"}, {1, ""}, {2, ""}, {3, "y"}}));
	EXPECT_EQ(after("shift -p a"), (entries{{0, ""}, {1, "x"}, {2, ""}, {3, ""}}));
	EXPECT_EQ(after("unset 'a[2]'"), (entries{{1, ""}, {4, "y"}}));
	EXPECT_EQ(after("unset 'a[3]'"), in);
	EXPECT_EQ(after("typeset -U a"), (entries{{0, "x"}, {1, "y"}}));
	EXPECT_EQ(after("a=(n)"), (entries{{0, "n"}}));
	EXPECT_EQ(after("(( a[5] += 1 )); a[-1]=z"), (entries{{1, "x"}, {4, "z"}}));
}

TEST_F(GappedArray, ARangeWriteNeedsAnArrayThatCanBeFilled) {
	const entries in{{1, "x"}, {int64_t{1} << 40, "y"}};
	place("a", in);
	state.install_emulation({emulation::zsh, true});
	EXPECT_NE(output("a[1,2]=(q)").find("array too large"), std::string::npos);
	EXPECT_EQ(held("a"), in);
}

TEST_F(GappedArray, LayersAndLocalsBringTheGapsBack) {
	const entries in{{1, "x"}, {4, "y"}};
	place("a", in);
	EXPECT_EQ(output("x=$(a[2]=n; unset 'a[1]'; echo ${!a[@]}); echo $x; ( a[9]=q; echo ${!a[@]} );"
	                 " y=$(a=(1); echo ${#a[@]}; :); echo $y"),
	          "2 4\n1 4 9\n1\n");
	EXPECT_EQ(held("a"), in);
	EXPECT_EQ(output("f() { local a; a[3]=in; echo ${!a[@]}; g; }; g() { unset 'a[3]'; echo ${#a[@]}; };"
	                 " f; echo ${!a[@]}; h() { echo ${#a[@]}; }; a=t h"),
	          "3\n0\n1 4\n1\n");
	EXPECT_EQ(held("a"), in);
	EXPECT_EQ(output("f() { emulate -L zsh; a[3]=n; print $#a; }; f; echo ${!a[@]}"), "3\n1 2 4\n");
}

// --- lists and declarations -----------------------------------------------------

TEST_F(GappedArray, AListMaySayWhichIndicesItSets) {
	EXPECT_EQ(run("a=(p [4]=q r [2]=s t)"), 0);
	EXPECT_EQ(held("a"), (entries{{0, "p"}, {2, "s"}, {3, "t"}, {4, "q"}, {5, "r"}}));
	EXPECT_EQ(run("a+=([1]=x y [9]=z w [0]+=P [-1]=W)"), 0);
	EXPECT_EQ(held("a"), (entries{{0, "pP"}, {1, "x"}, {2, "y"}, {3, "t"}, {4, "q"}, {5, "r"},
	                              {9, "z"}, {10, "W"}}));
	EXPECT_EQ(run("b=(1 2 3); b=([1]=${b[2]} [5]=\"${b[*]}\" [b[1]]=t)"), 0);
	EXPECT_EQ(held("b"), (entries{{1, "3"}, {3, "t"}, {5, "1 2 3"}}));
	EXPECT_EQ(run("s=q; s+=([3]=x)"), 0);
	EXPECT_EQ(held("s"), (entries{{0, "q"}, {3, "x"}}));
}

TEST_F(GappedArray, ARefusedSubscriptEndsTheList) {
	EXPECT_NE(output("a=(q [-5]=x y)").find("[-5]=x: bad array subscript"), std::string::npos);
	EXPECT_EQ(held("a"), (entries{{0, "q"}}));
	EXPECT_NE(run("a=(p [9223372036854775807]=x y)"), 0);
	EXPECT_EQ(held("a"), (entries{{0, "p"}, {INT64_MAX, "x"}}));
	EXPECT_NE(run("readonly r=(1); r=([3]=x)"), 0);
	EXPECT_EQ(held("r"), (entries{{0, "1"}}));
}

TEST_F(GappedArray, DeclareTakesTheSameLists) {
	EXPECT_EQ(run("declare -a a=([2]=x y [2]+=z); declare a+=([9]=q r); i=1; declare b=([i+1]=x)"), 0);
	EXPECT_EQ(held("a"), (entries{{2, "xz"}, {3, "y"}, {9, "q"}, {10, "r"}}));
	EXPECT_EQ(held("b"), (entries{{2, "x"}}));
	EXPECT_EQ(run("declare a+=(s); declare a[20]=t; declare -a c[7]; declare \"d[i+2]=w\";"
	              " s=str; declare s[2]=x; declare -a s=y"),
	          0);
	EXPECT_EQ(held("a"), (entries{{2, "xz"}, {3, "y"}, {9, "q"}, {10, "r"}, {11, "s"}, {20, "t"}}));
	EXPECT_EQ(held("c"), entries{});
	EXPECT_EQ(held("d"), (entries{{3, "w"}}));
	EXPECT_EQ(held("s"), (entries{{0, "y"}, {2, "x"}}));
	EXPECT_EQ(output("f() { local a[3]=4 e; e[2]=5; declare -p a e; }; f; echo ${!a[@]}"),
	          "declare -a a=([3]=\"4\")\ndeclare -a e=([2]=\"5\")\n2 3 9 10 11 20\n");
}

TEST_F(GappedArray, DeclarePrintsWhatMakesItAgain) {
	EXPECT_EQ(run("a=([1]='a b' [4]='$x' [7]=$'n\\nl' [9]='q\"uote'); t=$(declare -p a); b=(\"${a[@]}\");"
	              " unset a; eval \"$t\""),
	          0);
	EXPECT_EQ(held("a"), (entries{{1, "a b"}, {4, "$x"}, {7, "n\nl"}, {9, "q\"uote"}}));
	EXPECT_EQ(held("b"), (entries{{0, "a b"}, {1, "$x"}, {2, "n\nl"}, {3, "q\"uote"}}));
}

TEST_F(GappedArray, UnsetOfAllAndOfAScalar) {
	EXPECT_EQ(run("a=([1]=x [3]=y); unset 'a[@]'; b=(1 2); unset 'b[*]'; s=t; unset 's[0]'"), 0);
	EXPECT_EQ(held("a"), entries{});
	EXPECT_EQ(held("b"), entries{});
	EXPECT_EQ(output("echo ${s-gone}; s=t; unset 's[1]'; echo $? $s"),
	          "gone\nlesh:1:24: unset: s: not an array variable\n1 t\n");
}

TEST_F(GappedArray, BuiltinsThatWriteElements) {
	EXPECT_EQ(run("m=(0 1); mapfile -t -O 4 m <<< $'x\ny'; mapfile -t -O 3 n <<< z;"
	              " printf -v 'p[3]' x; read 'p[5]' <<< hi; mapfile -t -O 1073741824 q <<< w"),
	          0);
	EXPECT_EQ(held("m"), (entries{{0, "0"}, {1, "1"}, {4, "x"}, {5, "y"}}));
	EXPECT_EQ(held("n"), (entries{{3, "z"}}));
	EXPECT_EQ(held("p"), (entries{{3, "x"}, {5, "hi"}}));
	EXPECT_EQ(held("q"), (entries{{1073741824, "w"}}));
	EXPECT_EQ(run("read -a m <<< 'a b'; set +A p"), 0);
	EXPECT_EQ(held("m"), (entries{{0, "a"}, {1, "b"}}));
}

// --- the scalar and the comma ---------------------------------------------------

TEST_F(GappedArray, AScalarIsItsOwnElementZero) {
	EXPECT_EQ(output("s=hello; echo \"[${s[0]}] [${s[1]}] [${s[1]-un}] ${#s[0]} ${#s[1]} ${#s[@]} ${!s[@]}\";"
	                 " echo ${s[0]:1:2} ${s[0]/l/L} ${s[0]^^} $((n[0])); n=5; echo $((n[0]+1)) $((n[1]))"),
	          "[hello] [] [un] 5 0 1 0\nel heLlo HELLO 0\n6 0\n");
	EXPECT_EQ(output("s=hello; for i in 0 1 @; do [[ -v s[$i] ]]; echo -n $?; done; r='s[0]'; echo ${!r};"
	                 " declare -n q='s[0]'; echo $q"),
	          "010hello\nhello\n");
	const std::string wrong = output("s=hello; echo \"[${s[-1]}]\" $((s[-1]))");
	EXPECT_NE(wrong.find("s: bad array subscript"), std::string::npos) << wrong;
	EXPECT_NE(wrong.find("[] 0\n"), std::string::npos) << wrong;
	EXPECT_NE(output("(set -u; s=x; echo ${s[1]}; echo on)").find("s[1]: unbound variable"),
	          std::string::npos);
	EXPECT_EQ(output("(set -u; a=(1); echo ${#a[3]} $((a[3])); echo on)"), "0 0\non\n");
}

TEST_F(GappedArray, TheCommaIsArithmetics) {
	EXPECT_EQ(output("a=(a b c d e); i=1; echo ${a[1,3]} ${a[0,1,2]} ${#a[1,3]} ${a[i++,i]} ${a[(i)]}"
	                 " ${a[1,3]:0:1} ${a[i=0,i+=2]} ${a[a[9],1]}"),
	          "d c 1 c c d c b\n");
	EXPECT_EQ(run("a=(a b c d e); a[1,3]=X; a[4,0]+=Y; (( a[0,2] = 7 )); unset 'a[0,1]'; read 'a[9,5]' <<< r"), 0);
	EXPECT_EQ(held("a"), (entries{{0, "aY"}, {2, "7"}, {3, "X"}, {4, "e"}, {5, "r"}}));
	EXPECT_EQ(output("[[ -v a[0,1] ]]; echo $?; [[ -v a[1,0] ]]; echo $?; echo $(( a[4,2] + 1 ));"
	                 " declare -n r='a[1,3]'; echo $r; declare -A h; h[1,2]=k; echo ${h[1,2]} ${!h[@]}"),
	          "1\n0\n8\nX\nk 1,2\n");
	EXPECT_EQ(output("emulate zsh; b=(a b c d); s=hello; echo $b[2,3] $s[2,3] ${s[-1]}"), "b c el o\n");
}

// Random writes to an array, a map kept beside it.
TEST_F(GappedArray, RandomWritesAgreeWithAMap) {
	std::minstd_rand random{349};
	const auto pick = [&](int n) { return static_cast<int>(random() % static_cast<unsigned>(n)); };
	std::map<int64_t, std::string> model;
	const auto next = [&] { return model.empty() ? int64_t{0} : model.rbegin()->first + 1; };
	for (int step = 0; step < 4000; ++step) {
		const std::string value(static_cast<size_t>(pick(12)), static_cast<char>('a' + pick(26)));
		int64_t index = pick(40) == 0 ? (int64_t{1} << 33) + pick(5) : pick(14);
		if (pick(3) == 0)
			index -= next();
		const int64_t at = index < 0 ? next() + index : index;
		const std::string subscript = "a[" + std::to_string(index) + "]";
		switch (pick(12)) {
			case 0: case 1: case 2: case 3:
				if (at >= 0) {
					ASSERT_EQ(run(subscript + "='" + value + "'"), 0);
					model[at] = value;
				}
				break;
			case 4:  // and the refused ones
				(void)run("printf -v '" + subscript + "' %s '" + value + "' 2>/dev/null");
				if (at >= 0)
					model[at] = value;
				break;
			case 5:
				if (at >= 0) {
					ASSERT_EQ(run(subscript + "+='" + value + "'"), 0);
					model[at] += value;
				}
				break;
			case 6: case 7: case 8:
				(void)run("unset '" + subscript + "' 2>/dev/null");
				model.erase(at);
				break;
			case 9: {
				const int keyed = pick(12);
				ASSERT_EQ(run("a+=(p '" + value + "' [" + std::to_string(keyed) + "]=k)"), 0) << step;
				const int64_t end = next();
				model[end] = "p";
				model[end + 1] = value;
				model[keyed] = "k";
				break;
			}
			case 10:
				if (pick(8) == 0) {
					ASSERT_EQ(run("a=(\"${a[@]}\")"), 0);
					std::map<int64_t, std::string> packed;
					for (auto& [ignored, text] : model)
						packed.emplace(static_cast<int64_t>(packed.size()), std::move(text));
					model = std::move(packed);
				}
				break;
			default:
				if (at < 0)
					break;
				ASSERT_EQ(run("x=$(" + subscript + "=layer; unset 'a[1]'; a+=(z))"), 0);
				break;
		}
		if (const entries now = held("a"); now.size() == 1 && now[0].first == -1)
			ASSERT_TRUE(model.empty()) << step;
		else {
			ASSERT_EQ(now, entries(model.begin(), model.end())) << step;
		}
	}
}
