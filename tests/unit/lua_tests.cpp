#include "lua/cache.h"
#include "lua/locations.h"
#include "lua/runtime.h"
#include "runtime/executor.h"
#include "runtime/shell_state.h"

#include "temp_path.h"

#include <gtest/gtest.h>

#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

// The extension runtime (#258, ADR-0012): the lazy `lua_State`, init.lua, the
// bytecode cache and the first `lesh` bindings. In-process, against a real
// `shell_state` and executor; what a real session does with them is UiPty's.

namespace {

using lesh::lua::locations;
namespace cache = lesh::lua::cache;

void write(const std::string& path, std::string_view text) {
	std::filesystem::create_directories(std::filesystem::path{path}.parent_path());
	std::ofstream out{path, std::ios::binary | std::ios::trunc};
	out << text;
}

// A config directory, a cache directory, and a shell to bind to.
class lua_fixture : public ::testing::Test {
protected:
	lesh::testing::temp_path dir;
	lesh::buffer_pool pool{1024 * 64};
	lesh::runtime::shell_state state;
	lesh::runtime::tree_walking_executor executor{pool, state};

	[[nodiscard]] locations where() const { return {dir.file("config/lesh"), dir.file("cache/luac")}; }
	[[nodiscard]] std::string init() const { return where().init_file(); }
	[[nodiscard]] std::string module(std::string_view relative) const {
		return where().module_root() + "/" + std::string{relative};
	}

	// One fresh runtime per call: what a fresh shell process would see.
	bool run_init(std::string* error = nullptr) {
		lesh::lua::runtime lua{state, executor, where()};
		lua.set_reporting(false);
		const bool ran = lua.run_init();
		if (error != nullptr)
			*error = lua.last_error();
		return ran && lua.last_error().empty();
	}

	[[nodiscard]] std::string var(std::string_view name) const {
		std::string_view value;
		return state.lookup(name, value) ? std::string{value} : std::string{"<unset>"};
	}

	[[nodiscard]] std::vector<std::string> cache_files() const {
		std::vector<std::string> out;
		std::error_code ec;
		for (const auto& e : std::filesystem::directory_iterator(where().cache, ec))
			out.push_back(e.path().filename().string());
		return out;
	}
};

// --- the runtime ------------------------------------------------------------

using LuaRuntime = lua_fixture;

TEST_F(LuaRuntime, NoInitLuaCreatesNoState) {
	lesh::lua::runtime lua{state, executor, where()};
	EXPECT_FALSE(lua.run_init());
	EXPECT_FALSE(lua.started());
}

TEST_F(LuaRuntime, NoConfigDirectoryMeansNoInitLua) {
	lesh::lua::runtime lua{state, executor, locations{}};
	EXPECT_FALSE(lua.run_init());
	EXPECT_FALSE(lua.started());
}

TEST_F(LuaRuntime, InitLuaRuns) {
	write(init(), "lesh.var.from_init = 'yes'\n");
	ASSERT_TRUE(run_init());
	EXPECT_EQ(var("from_init"), "yes");
}

TEST_F(LuaRuntime, ASyntaxErrorIsOneDiagnosticNamingTheFileAndLine) {
	write(init(), "lesh.var.a = 'one'\nlocal x = = 2\n");
	std::string error;
	EXPECT_FALSE(run_init(&error));
	EXPECT_EQ(error.rfind("init.lua:2:", 0), 0u) << error;
	EXPECT_EQ(error.find('\n'), std::string::npos) << error;
	// Nothing ran: a chunk that does not parse is not half-executed.
	EXPECT_EQ(var("a"), "<unset>");
}

TEST_F(LuaRuntime, ARuntimeErrorIsReportedAndTheStateLivesOn) {
	write(init(), "lesh.var.before = '1'\nerror('boom')\n");
	std::string error;
	EXPECT_FALSE(run_init(&error));
	EXPECT_EQ(error, "init.lua:2: boom");
	EXPECT_EQ(var("before"), "1");

	lesh::lua::runtime lua{state, executor, where()};
	lua.set_reporting(false);
	EXPECT_FALSE(lua.run_string("error('again')", "t"));
	EXPECT_TRUE(lua.run_string("lesh.var.after = '2'", "t"));
	EXPECT_EQ(var("after"), "2");
}

TEST_F(LuaRuntime, ARuntimeErrorFromCachedBytecodeKeepsItsLineNumber) {
	// The cache keeps debug info (#258 decision 2), so the second start - a hit -
	// reports the same line as the first, which parsed. A module's too.
	write(module("m.lua"), "local t = {}\n\nreturn t.missing.field\n");
	write(init(), "local x = 1\nerror('boom')\n");
	std::string error;
	EXPECT_FALSE(run_init(&error));
	EXPECT_EQ(error, "init.lua:2: boom");
	const uint64_t parses = cache::stats().parses;
	EXPECT_FALSE(run_init(&error));
	EXPECT_EQ(cache::stats().parses, parses) << "the second start was not a hit";
	EXPECT_EQ(error, "init.lua:2: boom");

	write(init(), "require('m')\n");
	EXPECT_FALSE(run_init(&error));
	EXPECT_EQ(error.rfind("lua/m.lua:3:", 0), 0u) << error;
	const uint64_t warm = cache::stats().parses;
	EXPECT_FALSE(run_init(&error));
	EXPECT_EQ(cache::stats().parses, warm);
	EXPECT_EQ(error.rfind("lua/m.lua:3:", 0), 0u) << error;
}

TEST_F(LuaRuntime, ANonStringErrorStillReportsSomething) {
	lesh::lua::runtime lua{state, executor, where()};
	lua.set_reporting(false);
	EXPECT_FALSE(lua.run_string("error({})", "t"));
	EXPECT_EQ(lua.last_error(), "t: (error object is a table value)");
}

TEST_F(LuaRuntime, TheJitIsOffByDefault) {
	lesh::lua::runtime lua{state, executor, where()};
	lua.set_reporting(false);
	EXPECT_TRUE(lua.run_string("assert(jit.status() == false)", "t")) << lua.last_error();
}

TEST_F(LuaRuntime, RequireFindsAModuleFileAndAPackageDirectory) {
	write(module("alpha.lua"), "return { name = 'alpha' }\n");
	write(module("beta/init.lua"), "return { name = 'beta' }\n");
	write(module("beta/gamma.lua"), "return { name = 'beta.gamma' }\n");
	write(init(),
	      "lesh.var.a = require('alpha').name\n"
	      "lesh.var.b = require('beta').name\n"
	      "lesh.var.c = require('beta.gamma').name\n");
	std::string error;
	ASSERT_TRUE(run_init(&error)) << error;
	EXPECT_EQ(var("a"), "alpha");
	EXPECT_EQ(var("b"), "beta");
	EXPECT_EQ(var("c"), "beta.gamma");
}

TEST_F(LuaRuntime, RequireSearchesOnlyTheConfigDirectory) {
	lesh::lua::runtime lua{state, executor, where()};
	lua.set_reporting(false);
	EXPECT_TRUE(lua.run_string(
		"assert(package.path == '" + where().module_root() + "/?.lua;" + where().module_root()
			+ "/?/init.lua')\nassert(package.cpath == '')",
		"t"))
		<< lua.last_error();
	EXPECT_FALSE(lua.run_string("require('nowhere')", "t"));
	EXPECT_NE(lua.last_error().find("module 'nowhere' not found"), std::string::npos)
		<< lua.last_error();
}

TEST_F(LuaRuntime, AModuleSyntaxErrorNamesTheModuleFile) {
	write(module("broken.lua"), "return (\n");
	write(init(), "require('broken')\n");
	std::string error;
	EXPECT_FALSE(run_init(&error));
	EXPECT_NE(error.find("lua/broken.lua:"), std::string::npos) << error;
}

// --- the bytecode cache -----------------------------------------------------

using LuaCache = lua_fixture;

TEST_F(LuaCache, TheSecondStartIsAHitAndSkipsTheParser) {
	write(init(), "lesh.var.n = tostring((tonumber(lesh.var.n) or 0) + 1)\n");
	const cache::counters before = cache::stats();
	ASSERT_TRUE(run_init());
	EXPECT_EQ(cache::stats().parses, before.parses + 1);
	EXPECT_EQ(cache::stats().writes, before.writes + 1);
	ASSERT_TRUE(run_init());
	EXPECT_EQ(cache::stats().parses, before.parses + 1) << "a hit went through the parser";
	EXPECT_EQ(cache::stats().hits, before.hits + 1);
	EXPECT_EQ(var("n"), "2");
	EXPECT_EQ(cache_files().size(), 1u);
}

TEST_F(LuaCache, AChangedMtimeIsAMiss) {
	write(init(), "lesh.var.v = 'a'\n");
	ASSERT_TRUE(run_init());
	// Same bytes, same size; only the nanoseconds move.
	struct stat st{};
	ASSERT_EQ(::stat(init().c_str(), &st), 0);
	struct timespec times[2];
	times[0].tv_sec = 0;
	times[0].tv_nsec = UTIME_OMIT;
	times[1].tv_sec = 1'000'000'000;
	times[1].tv_nsec = 123;
	ASSERT_EQ(::utimensat(AT_FDCWD, init().c_str(), times, 0), 0);
	const uint64_t parses = cache::stats().parses;
	ASSERT_TRUE(run_init());
	EXPECT_EQ(cache::stats().parses, parses + 1);
	// And the rewritten entry is a hit again.
	ASSERT_TRUE(run_init());
	EXPECT_EQ(cache::stats().parses, parses + 1);
}

TEST_F(LuaCache, AChangedSizeIsAMiss) {
	write(init(), "lesh.var.v = 'a'\n");
	ASSERT_TRUE(run_init());
	struct stat st{};
	ASSERT_EQ(::stat(init().c_str(), &st), 0);
	write(init(), "lesh.var.v = 'bb'\n");
	// Back to the old mtime, so only the size can tell them apart.
#if defined(__APPLE__)
	const struct timespec times[2] = {st.st_atimespec, st.st_mtimespec};
#else
	const struct timespec times[2] = {st.st_atim, st.st_mtim};
#endif
	ASSERT_EQ(::utimensat(AT_FDCWD, init().c_str(), times, 0), 0);
	const uint64_t parses = cache::stats().parses;
	ASSERT_TRUE(run_init());
	EXPECT_EQ(cache::stats().parses, parses + 1);
	EXPECT_EQ(var("v"), "bb");
}

TEST_F(LuaCache, AnotherBuildIdIsAMiss) {
	write(init(), "lesh.var.v = 'a'\n");
	ASSERT_TRUE(run_init());
	const std::string entry = cache::entry_path(where().cache, init());
	ASSERT_FALSE(entry.empty());
	std::string bytes;
	{
		std::ifstream in{entry, std::ios::binary};
		bytes.assign(std::istreambuf_iterator<char>{in}, {});
	}
	const size_t id = bytes.find(cache::build_id());
	ASSERT_NE(id, std::string::npos);
	bytes[id + 1] = bytes[id + 1] == 'X' ? 'Y' : 'X';
	write(entry, bytes);
	const uint64_t parses = cache::stats().parses;
	ASSERT_TRUE(run_init());
	EXPECT_EQ(cache::stats().parses, parses + 1);
	EXPECT_EQ(var("v"), "a");
}

TEST_F(LuaCache, ACorruptEntryIsAMissNotAnError) {
	write(init(), "lesh.var.v = 'a'\n");
	ASSERT_TRUE(run_init());
	const std::string entry = cache::entry_path(where().cache, init());
	std::string bytes;
	{
		std::ifstream in{entry, std::ios::binary};
		bytes.assign(std::istreambuf_iterator<char>{in}, {});
	}
	// The header intact, the bytecode cut in half.
	write(entry, bytes.substr(0, bytes.size() - (bytes.size() - bytes.find("\x1bLJ")) / 2));
	std::string error;
	EXPECT_TRUE(run_init(&error)) << error;
	EXPECT_EQ(var("v"), "a");
}

TEST_F(LuaCache, AnUnwritableCacheRunsUncachedAndSilently) {
	if (::geteuid() == 0)
		GTEST_SKIP() << "root ignores directory permissions";
	write(init(), "lesh.var.v = 'a'\n");
	std::filesystem::create_directories(where().cache);
	ASSERT_EQ(::chmod(where().cache.c_str(), 0500), 0);
	const cache::counters before = cache::stats();
	std::string error;
	EXPECT_TRUE(run_init(&error)) << error;
	EXPECT_TRUE(run_init(&error)) << error;
	EXPECT_EQ(cache::stats().parses, before.parses + 2);
	EXPECT_EQ(cache::stats().writes, before.writes);
	EXPECT_TRUE(cache_files().empty());
	EXPECT_EQ(var("v"), "a");
	(void)::chmod(where().cache.c_str(), 0700);
}

TEST_F(LuaCache, NoCacheDirectoryRunsUncached) {
	write(init(), "lesh.var.v = 'a'\n");
	lesh::lua::runtime lua{state, executor, locations{where().config, ""}};
	lua.set_reporting(false);
	const uint64_t parses = cache::stats().parses;
	EXPECT_TRUE(lua.run_init());
	EXPECT_TRUE(lua.last_error().empty()) << lua.last_error();
	EXPECT_EQ(cache::stats().parses, parses + 1);
}

TEST_F(LuaCache, TheWriteIsAtomicTempAndRename) {
	write(init(), "lesh.var.v = 'a'\n");
	ASSERT_TRUE(run_init());
	const std::string entry = cache::entry_path(where().cache, init());
	// A reader holding the old entry open...
	const int held = ::open(entry.c_str(), O_RDONLY);
	ASSERT_GE(held, 0);
	struct stat old_st{};
	ASSERT_EQ(::fstat(held, &old_st), 0);
	write(init(), "lesh.var.v = 'changed'\n");
	ASSERT_TRUE(run_init());
	// ...still holds the old, whole file: the new one was renamed over the name,
	// never written into it.
	struct stat held_st{};
	ASSERT_EQ(::fstat(held, &held_st), 0);
	EXPECT_EQ(held_st.st_size, old_st.st_size);
	struct stat new_st{};
	ASSERT_EQ(::stat(entry.c_str(), &new_st), 0);
	EXPECT_NE(new_st.st_ino, old_st.st_ino);
	::close(held);
	// And no temp file is left beside it.
	EXPECT_EQ(cache_files().size(), 1u);
}

TEST_F(LuaCache, ASyntaxErrorIsNeverCached) {
	write(init(), "local = 1\n");
	EXPECT_FALSE(run_init());
	EXPECT_TRUE(cache_files().empty());
}

TEST_F(LuaCache, RequireIsCachedResolutionAndAll) {
	write(module("pkg/init.lua"), "return 'from-init'\n");
	write(init(), "lesh.var.m = require('pkg')\n");
	ASSERT_TRUE(run_init());
	const cache::counters warm = cache::stats();
	ASSERT_TRUE(run_init());
	EXPECT_EQ(cache::stats().parses, warm.parses);
	EXPECT_EQ(cache::stats().hits, warm.hits + 2);  // init.lua and the module
	EXPECT_EQ(var("m"), "from-init");
}

TEST_F(LuaCache, ACachedResolutionYieldsToAHigherPrecedenceFile) {
	write(module("pkg/init.lua"), "return 'from-init'\n");
	write(init(), "lesh.var.m = require('pkg')\n");
	ASSERT_TRUE(run_init());
	// `pkg.lua` comes before `pkg/init.lua`, and a fresh search would find it.
	write(module("pkg.lua"), "return 'from-file'\n");
	ASSERT_TRUE(run_init());
	EXPECT_EQ(var("m"), "from-file");
}

TEST_F(LuaCache, EntryNamesAreOneEncodedFileName) {
	const std::string entry = cache::entry_path("/c", "/home/u/.config/lesh/init.lua");
	EXPECT_EQ(entry, "/c/%2Fhome%2Fu%2F.config%2Flesh%2Finit.lua");
	EXPECT_TRUE(cache::entry_path("", "/x").empty());
	EXPECT_TRUE(cache::entry_path("/c", std::string(300, 'a')).empty());
}

// --- the bindings -----------------------------------------------------------

class LuaBindings : public lua_fixture {
protected:
	lesh::lua::runtime lua{state, executor, where()};
	void SetUp() override { lua.set_reporting(false); }
	bool run(std::string_view code) { return lua.run_string(code, "t"); }
};

TEST_F(LuaBindings, SubmodulesAreBuiltOnFirstTouch) {
	EXPECT_TRUE(run("assert(rawget(lesh, 'opt') == nil)\n"
	                "local o = lesh.opt\n"
	                "assert(rawget(lesh, 'opt') == o)\n"
	                "assert(rawget(lesh, 'var') == nil)\n"
	                "assert(lesh.nonsense == nil)"))
		<< lua.last_error();
}

TEST_F(LuaBindings, CmdRunsShellCodeHereAndReturnsItsStatus) {
	EXPECT_TRUE(run("assert(lesh.cmd('x=from_shell') == 0)\n"
	                "assert(lesh.cmd('false') == 1)\n"
	                "assert(lesh.cmd('f() { return 7; }; f') == 7)"))
		<< lua.last_error();
	EXPECT_EQ(var("x"), "from_shell");
	EXPECT_EQ(state.last_status(), 7);
	// A function defined from Lua belongs to the shell.
	EXPECT_TRUE(run("assert(lesh.cmd('f') == 7)")) << lua.last_error();
}

TEST_F(LuaBindings, CmdCountsAgainstTheEvalNestingLimit) {
	// `eval` that evals itself stops at the limit with status 1, as it does
	// typed; through `lesh.cmd` it is the same nesting.
	EXPECT_TRUE(run("local s = lesh.cmd([[e='eval \"$e\"'; eval \"$e\"]])\n"
	                "assert(s ~= 0, 'status ' .. s)"))
		<< lua.last_error();
}

TEST_F(LuaBindings, CmdWantsAString) {
	EXPECT_FALSE(run("lesh.cmd({})"));
	EXPECT_NE(lua.last_error().find("bad argument #1"), std::string::npos) << lua.last_error();
}

TEST_F(LuaBindings, VarReadsAndWritesShellVariablesWithoutExporting) {
	ASSERT_TRUE(state.set("existing", "value"));
	EXPECT_TRUE(run("assert(lesh.var.existing == 'value')\n"
	                "assert(lesh.var.never_set == nil)\n"
	                "lesh.var.fresh = 'new'\n"
	                "lesh.var.number = 42"))
		<< lua.last_error();
	EXPECT_EQ(var("fresh"), "new");
	EXPECT_EQ(var("number"), "42");
	EXPECT_FALSE(state.is_exported("fresh"));
}

TEST_F(LuaBindings, VarKeepsAnExportedNameExported) {
	ASSERT_TRUE(state.set_exported("SHARED", "old"));
	EXPECT_TRUE(run("lesh.var.SHARED = 'new'")) << lua.last_error();
	EXPECT_EQ(var("SHARED"), "new");
	EXPECT_TRUE(state.is_exported("SHARED"));
}

TEST_F(LuaBindings, EnvSeesOnlyExportedNamesAndWritesExported) {
	ASSERT_TRUE(state.set("local_only", "x"));
	ASSERT_TRUE(state.set_exported("EXPORTED", "y"));
	EXPECT_TRUE(run("assert(lesh.env.local_only == nil)\n"
	                "assert(lesh.var.local_only == 'x')\n"
	                "assert(lesh.env.EXPORTED == 'y')\n"
	                "lesh.env.NEW_ONE = 'z'"))
		<< lua.last_error();
	EXPECT_EQ(var("NEW_ONE"), "z");
	EXPECT_TRUE(state.is_exported("NEW_ONE"));
}

TEST_F(LuaBindings, NilUnsets) {
	ASSERT_TRUE(state.set_exported("GONE", "y"));
	ASSERT_TRUE(state.set("gone_too", "y"));
	EXPECT_TRUE(run("lesh.env.GONE = nil\nlesh.var.gone_too = nil")) << lua.last_error();
	EXPECT_EQ(var("GONE"), "<unset>");
	EXPECT_EQ(var("gone_too"), "<unset>");
}

TEST_F(LuaBindings, AReadonlyVariableRefusesWithALuaError) {
	ASSERT_TRUE(state.set("fixed", "1"));
	state.mark_readonly("fixed");
	EXPECT_FALSE(run("lesh.var.fixed = '2'"));
	EXPECT_EQ(lua.last_error(), "t:1: lesh.var: fixed: is read only");
	EXPECT_EQ(var("fixed"), "1");
	EXPECT_FALSE(run("lesh.env.fixed = nil"));
	EXPECT_EQ(var("fixed"), "1");
}

TEST_F(LuaBindings, ABadNameOrValueIsALuaError) {
	EXPECT_FALSE(run("lesh.var['not a name'] = 'x'"));
	EXPECT_NE(lua.last_error().find("bad variable name"), std::string::npos) << lua.last_error();
	EXPECT_FALSE(run("lesh.var.ok = true"));
	EXPECT_NE(lua.last_error().find("must be a string"), std::string::npos) << lua.last_error();
}

TEST_F(LuaBindings, OptReadsAndWritesSetOptionsByName) {
	EXPECT_TRUE(run("assert(lesh.opt.errexit == false)\n"
	                "lesh.opt.errexit = true\n"
	                "lesh.opt.pipefail = true\n"
	                "assert(lesh.opt.errexit == true)"))
		<< lua.last_error();
	EXPECT_TRUE(state.opts().exit_on_error);
	EXPECT_TRUE(state.opts().pipefail);
	EXPECT_TRUE(run("lesh.opt.errexit = false")) << lua.last_error();
	EXPECT_FALSE(state.opts().exit_on_error);
}

TEST_F(LuaBindings, OptRefusesUnknownNamesAndNonBooleans) {
	EXPECT_FALSE(run("local _ = lesh.opt.bogus"));
	EXPECT_EQ(lua.last_error(), "t:1: lesh.opt: bogus: no such option");
	EXPECT_FALSE(run("lesh.opt.bogus = true"));
	EXPECT_FALSE(run("lesh.opt.errexit = 1"));
	EXPECT_NE(lua.last_error().find("must be a boolean"), std::string::npos) << lua.last_error();
	EXPECT_FALSE(state.opts().exit_on_error);
}

TEST_F(LuaBindings, VersionNamesLeshLuaJitAndTheApiLevel) {
	EXPECT_TRUE(run("assert(type(lesh.version.lesh) == 'string')\n"
	                "assert(lesh.version.luajit:match('^LuaJIT 2%.1%.'))\n"
	                "assert(lesh.version.api == 1)"))
		<< lua.last_error();
}

TEST(LuaLocations, XdgWinsWhenAbsoluteAndHomeOtherwise) {
	const char* const saved[] = {std::getenv("HOME"), std::getenv("XDG_CONFIG_HOME"),
	                             std::getenv("XDG_CACHE_HOME")};
	const std::string keep[] = {saved[0] ? saved[0] : "", saved[1] ? saved[1] : "",
	                            saved[2] ? saved[2] : ""};
	::setenv("HOME", "/h", 1);
	::setenv("XDG_CONFIG_HOME", "/cfg", 1);
	::setenv("XDG_CACHE_HOME", "relative", 1);
	const locations a = locations::from_environment();
	EXPECT_EQ(a.config, "/cfg/lesh");
	EXPECT_EQ(a.init_file(), "/cfg/lesh/init.lua");
	EXPECT_EQ(a.module_root(), "/cfg/lesh/lua");
	EXPECT_EQ(a.cache, "/h/.cache/lesh/luac");
	::unsetenv("XDG_CONFIG_HOME");
	::unsetenv("XDG_CACHE_HOME");
	const locations b = locations::from_environment();
	EXPECT_EQ(b.config, "/h/.config/lesh");
	const char* names[] = {"HOME", "XDG_CONFIG_HOME", "XDG_CACHE_HOME"};
	for (int i = 0; i < 3; ++i) {
		if (saved[i] != nullptr)
			::setenv(names[i], keep[i].c_str(), 1);
		else
			::unsetenv(names[i]);
	}
}

} // namespace
