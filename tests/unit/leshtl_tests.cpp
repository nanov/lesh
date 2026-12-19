#include "leshtl/heap.h"
#include "leshtl/inline_vector.h"

#include <gtest/gtest.h>

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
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
	// Clean on 2026-12-19, when stage 1 measured the tree file by file.
	"src/fiber/minicoro.cpp",
	"src/fiber/scheduler.cpp",
	"src/fiber/slot.h",
	"src/fiber/stack.cpp",
	"src/fiber/stack.h",
	"src/leshnici/coreutils/builtins.cpp",
	"src/leshnici/coreutils/byte_stream.h",
	"src/leshnici/coreutils/cat.cpp",
	"src/leshnici/coreutils/filevercmp.h",
	"src/leshnici/coreutils/flavor.h",
	"src/leshnici/coreutils/head_tail.h",
	"src/leshnici/jump/z.h",
	"src/leshnici/leshnici.h",
	"src/leshnici/prompt/git.h",
	"src/leshnici/prompt/modules.cpp",
	"src/leshnici/prompt/modules.h",
	"src/leshper/abi.h",
	"src/leshper/builtin_actions.cpp",
	"src/leshper/editor.h",
	"src/leshper/host.h",
	"src/leshper/layout.h",
	"src/leshper/pager_actions.cpp",
	"src/leshper/sgr.h",
	"src/leshper/style_grammar.h",
	"src/leshper/vi.h",
	"src/lua/api.h",
	"src/lua/bindings.h",
	"src/lua/prelude.h",
	"src/lua/timers.h",
	"src/runtime/abi.cpp",
	"src/runtime/abi.h",
	"src/runtime/arithmetic.cpp",
	"src/runtime/arithmetic.h",
	"src/runtime/builtin_print.cpp",
	"src/runtime/cooperation.cpp",
	"src/runtime/cooperation.h",
	"src/runtime/diagnostic.h",
	"src/runtime/escape.h",
	"src/runtime/expander.cpp",
	"src/runtime/expander.h",
	"src/runtime/glob.cpp",
	"src/runtime/glob.h",
	"src/runtime/invocation.cpp",
	"src/runtime/option_word.h",
	"src/runtime/pattern.cpp",
	"src/runtime/pattern.h",
	"src/runtime/zsh_options.h",
	"src/substrate/abi_status.h",
	"src/substrate/args.cpp",
	"src/substrate/args.h",
	"src/substrate/assert.h",
	"src/substrate/char_utils.h",
	"src/substrate/collate.h",
	"src/substrate/file_watch.cpp",
	"src/substrate/fork_guard.h",
	"src/substrate/grapheme.h",
	"src/substrate/measure.h",
	"src/substrate/numeric.h",
	"src/substrate/unicode_tables.h",
	"src/syntax/ast.h",
	"src/syntax/lexer.cpp",
	"src/syntax/lexer.h",
	"src/syntax/parser.h",
	"src/syntax/source_map.h",
	"src/syntax/token.h",
	"src/ui/lua_host.cpp",
	"src/ui/prompt/abi.h",
	"src/ui/prompt/module_char.h",
	"src/ui/prompt/module_duration.h",
	"src/ui/prompt/module_env.h",
	"src/ui/prompt/module_jobs.h",
	"src/ui/prompt/module_mode.h",
	"src/ui/prompt/module_path.h",
	"src/ui/prompt/module_status.h",
	"src/ui/prompt/module_time.h",
	"src/ui/prompt/modules.h",
	"src/ui/reactor_call.cpp",
	"src/ui/reactors.cpp",
	"src/ui/reactors.h",
	"src/ui/shell_side.h",
	"src/ui/tty.cpp",
	"src/ui/tty.h",
};

// The one file that may call the C library's allocator by name.
constexpr std::string_view kEntryPoint = "src/leshtl/heap.h";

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
};

constexpr std::string_view kRawAllocators[] = {
	"malloc", "calloc", "realloc", "free", "strdup", "strndup",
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
// but not `tl::free(`, `mi_free(`, `pool.free(` or `p->free(`.
std::string_view raw_allocator_call(std::string_view code) {
	for (const std::string_view name : kRawAllocators) {
		for (size_t at = code.find(name); at != std::string_view::npos;
		     at = code.find(name, at + name.size())) {
			size_t end = at + name.size();
			if (end < code.size() && is_name_byte(code[end]))
				continue;
			while (end < code.size() && (code[end] == ' ' || code[end] == '\t'))
				++end;
			if (end >= code.size() || code[end] != '(')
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
		if (file == kEntryPoint)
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
