#include "spec/command_spec.h"
#include "spec/spec_image.h"
#include "ui/completion.h"
#include "ui/completion_provider.h"
#include "ui/editor_host.h"
#include "ui/fish_completion.h"
#include "ui/spec_cache.h"
#include "leshtl/hash.h"

#include "temp_path.h"

#include <gtest/gtest.h>

#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

// #407 phase 4: the persistent compiled spec cache. Every case writes into a
// directory of its own; none reads or writes `$XDG_CACHE_HOME` or `~/.cache`.

using namespace lesh;
using namespace lesh::ui;

namespace {

std::filesystem::path fixtures() {
	return std::filesystem::path{__FILE__}.parent_path().parent_path() / "fixtures" / "fish";
}

std::string slurp(const std::filesystem::path& path) {
	std::ifstream in{path, std::ios::binary};
	return std::string{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
}

void spit(const std::string& path, std::string_view bytes) {
	std::ofstream out{path, std::ios::binary | std::ios::trunc};
	out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

class no_directories final : public directory_reader {
public:
	bool read(std::string_view, tl::vector<entry>&) const override { return false; }
};

using strings = std::vector<std::string>;

// The lines every comparison asks: subcommands, options, values, two levels.
constexpr const char* kLines[] = {"subtool ",          "subtool -",           "subtool build -",
                                  "subtool build --jobs=", "subtool deploy --env ", "subtool remote ",
                                  "subtool remote add --",  "subtool build "};

// One session: a registry whose fish provider reads `sources` and caches in
// `cache` (none when empty).
struct session {
	no_directories directories;
	provider_registry providers;
	shell_completer completer{nullptr, directories};
	fish_completions* fish = nullptr;

	session(const std::string& sources, const std::string& cache) {
		tl::vector<tl::small_string> dirs;
		dirs.emplace_back(sources);
		auto made = tl::make_unique<fish_completions>(std::move(dirs), tl::small_string{cache});
		fish = made.get();
		providers.set_fish(std::move(made));
		completer.set_providers(&providers);
	}

	strings run(std::string_view buffer) {
		completion_result result;
		completer.complete(completion_query{buffer, buffer.size()}, result);
		strings out;
		for (const candidate& one : result.candidates)
			out.emplace_back(std::string{one.text} + "|"
			                 + std::string{result.descriptions.data() + one.description_at(),
			                               one.description_length()});
		return out;
	}

	std::vector<strings> all() {
		std::vector<strings> out;
		for (const char* line : kLines)
			out.push_back(run(line));
		return out;
	}
};

class UiCompleteSpecCache : public ::testing::Test {
protected:
	lesh::testing::temp_path sources;
	lesh::testing::temp_path cache_root;
	std::string cache;
	std::string source;

	void SetUp() override {
		cache = cache_root.file("lesh/specs");
		source = sources.file("subtool.fish");
		spit(source, slurp(fixtures() / "subtool.fish"));
	}

	[[nodiscard]] std::string entry() const { return cache + "/subtool.fish"; }

	// The answers with no cache at all: what every cached session must give.
	std::vector<strings> uncached() {
		session s{sources.dir(), {}};
		return s.all();
	}

	void set_mtime(const std::string& path, long seconds) {
		const struct timeval times[2] = {{seconds, 0}, {seconds, 0}};
		ASSERT_EQ(::utimes(path.c_str(), times), 0);
	}
};

} // namespace

TEST_F(UiCompleteSpecCache, AMissCompilesAndStoresAndTheNextSessionReadsTheImage) {
	const std::vector<strings> expected = uncached();
	ASSERT_FALSE(expected[0].empty());
	{
		session first{sources.dir(), cache};
		EXPECT_EQ(first.all(), expected);
		EXPECT_EQ(first.fish->parses(), 1u);
		EXPECT_EQ(first.fish->cache().stats().misses, 1u);
		EXPECT_EQ(first.fish->cache().stats().writes, 1u);
	}
	ASSERT_TRUE(std::filesystem::is_regular_file(entry()));
	session second{sources.dir(), cache};
	EXPECT_EQ(second.all(), expected);
	EXPECT_EQ(second.fish->parses(), 0u) << "a hit parsed the file anyway";
	EXPECT_EQ(second.fish->cache().stats().hits, 1u);
	EXPECT_EQ(second.fish->cache().stats().writes, 0u);
	// The coverage rides along with the image.
	session cold{sources.dir(), {}};
	(void)cold.run("subtool ");
	const fish_coverage* stored = second.fish->coverage("subtool");
	const fish_coverage* fresh = cold.fish->coverage("subtool");
	ASSERT_NE(stored, nullptr);
	ASSERT_NE(fresh, nullptr);
	EXPECT_EQ(std::memcmp(stored, fresh, sizeof *stored), 0);
	EXPECT_GT(stored->mapped, 0u);
}

TEST_F(UiCompleteSpecCache, AChangedMtimeSizeOrInodeIsStaleAndRecompiled) {
	{
		session s{sources.dir(), cache};
		(void)s.all();
	}
	const auto expect_recompiled = [&](const char* what) {
		session s{sources.dir(), cache};
		(void)s.all();
		EXPECT_EQ(s.fish->parses(), 1u) << what;
		EXPECT_EQ(s.fish->cache().stats().writes, 1u) << what;
		session again{sources.dir(), cache};
		(void)again.all();
		EXPECT_EQ(again.fish->parses(), 0u) << what << ": the rewritten entry missed";
	};
	// The mtime alone.
	set_mtime(source, 1000000000);
	expect_recompiled("mtime");
	// The size, with the mtime put back: a new option shows up.
	spit(source, slurp(fixtures() / "subtool.fish") + "complete -c subtool -l added -d Added\n");
	set_mtime(source, 1000000000);
	expect_recompiled("size");
	{
		session s{sources.dir(), cache};
		const strings options = s.run("subtool --ad");
		EXPECT_EQ(options, (strings{"--added|Added"}));
	}
	// The inode: the same bytes and mtime, a new file renamed over the old.
	const std::string beside = sources.file("subtool.fish.new");
	spit(beside, slurp(source));
	set_mtime(beside, 1000000000);
	ASSERT_EQ(::rename(beside.c_str(), source.c_str()), 0);
	expect_recompiled("inode");
}

TEST_F(UiCompleteSpecCache, AnotherProducerVersionOrKindOrSourceIsAMiss) {
	const tl::unique<spec::command_spec> compiled =
		compile_fish_completions("subtool", slurp(source));
	ASSERT_NE(compiled, nullptr);
	spec_cache c{tl::small_string{cache}};
	source_stamp stamp;
	ASSERT_TRUE(stamp_file(source.c_str(), stamp));
	c.store("fish", "subtool", 1, source, stamp, *compiled, {});
	EXPECT_NE(c.load("fish", "subtool", 1, source, stamp, {}), nullptr);
	EXPECT_EQ(c.load("fish", "subtool", 2, source, stamp, {}), nullptr) << "a compiler version bump";
	EXPECT_EQ(c.load("fish", "subtool", 1, sources.file("other.fish"), stamp, {}), nullptr);
	EXPECT_EQ(c.load("zsh", "subtool", 1, source, stamp, {}), nullptr);
	// Extra bytes of another size: a miss too.
	std::byte extra[4] = {};
	EXPECT_EQ(c.load("fish", "subtool", 1, source, stamp, extra), nullptr);
	// The image format's version, in the header: a lesh that bumped it misses.
	std::string bytes = slurp(entry());
	std::uint32_t format = 0;
	std::memcpy(&format, bytes.data() + 20, sizeof format);
	EXPECT_EQ(format, spec::kFormatVersion);
	++format;
	std::memcpy(bytes.data() + 20, &format, sizeof format);
	spit(entry(), bytes);
	EXPECT_EQ(c.load("fish", "subtool", 1, source, stamp, {}), nullptr) << "a format version bump";
}

TEST_F(UiCompleteSpecCache, ACorruptOrTruncatedEntryIsIgnoredAndRewritten) {
	const std::vector<strings> expected = uncached();
	{
		session s{sources.dir(), cache};
		(void)s.all();
	}
	const std::string good = slurp(entry());
	ASSERT_GT(good.size(), 200u);
	const auto expect_rewritten = [&](const std::string& damaged, const char* what) {
		spit(entry(), damaged);
		session s{sources.dir(), cache};
		EXPECT_EQ(s.all(), expected) << what;
		EXPECT_EQ(s.fish->parses(), 1u) << what << ": the damaged entry was used";
		EXPECT_EQ(s.fish->cache().stats().writes, 1u) << what;
		EXPECT_EQ(slurp(entry()), good) << what << ": not rewritten whole";
	};
	std::string flipped = good;
	flipped[flipped.size() / 2] = static_cast<char>(flipped[flipped.size() / 2] ^ 0x40);
	expect_rewritten(flipped, "a flipped byte");
	expect_rewritten(good.substr(0, good.size() / 2), "truncated to half");
	expect_rewritten(good.substr(0, 10), "truncated into the header");
	expect_rewritten({}, "empty");
	expect_rewritten(std::string(good.size(), 'x'), "garbage of the right size");
}

// A checksum that matches is not trust: an index past its table is a miss.
TEST_F(UiCompleteSpecCache, AnImageWhoseRowsPointOutsideTheirTablesIsRefused) {
	const tl::unique<spec::command_spec> compiled =
		compile_fish_completions("subtool", slurp(source));
	ASSERT_NE(compiled, nullptr);
	tl::vector<std::byte> image;
	spec::write_image(*compiled, "k", {}, image);
	std::span<const std::byte> extra;
	ASSERT_NE(spec::read_image(image.data(), image.size(), "k", extra, nullptr), nullptr);
	EXPECT_EQ(spec::read_image(image.data(), image.size(), "j", extra, nullptr), nullptr);
	EXPECT_EQ(spec::read_image(image.data(), image.size() - 8, "k", extra, nullptr), nullptr);

	// The first node's `parent`, at the start of the node table, made a
	// forward reference: the walk up the parents would never end.
	const spec::command_spec::rows& rows = compiled->table_rows();
	const auto* at = reinterpret_cast<const std::byte*>(
		spec::read_image(image.data(), image.size(), "k", extra, nullptr)->table_rows().nodes);
	const std::size_t node_table = static_cast<std::size_t>(at - image.data());
	ASSERT_GE(rows.counts[spec::command_spec::kNodes], 2u);
	const std::size_t second_parent = node_table + sizeof(spec::node) + offsetof(spec::node, parent);
	const spec::index forward = 1;
	std::memcpy(image.data() + second_parent, &forward, sizeof forward);
	const std::uint64_t checksum = tl::hash_bytes(
		std::string_view{reinterpret_cast<const char*>(image.data()) + 16, image.size() - 16});
	std::memcpy(image.data() + 8, &checksum, sizeof checksum);
	EXPECT_EQ(spec::read_image(image.data(), image.size(), "k", extra, nullptr), nullptr);
}

TEST_F(UiCompleteSpecCache, TwoProcessesWritingTheSameEntryLeaveAWholeOne) {
	const tl::unique<spec::command_spec> compiled =
		compile_fish_completions("subtool", slurp(source));
	ASSERT_NE(compiled, nullptr);
	source_stamp stamp;
	ASSERT_TRUE(stamp_file(source.c_str(), stamp));
	constexpr int kWriters = 3;
	constexpr int kRounds = 150;
	pid_t children[kWriters];
	for (pid_t& child : children) {
		child = ::fork();
		ASSERT_GE(child, 0);
		if (child == 0) {
			spec_cache c{tl::small_string{cache}};
			for (int i = 0; i < kRounds; ++i)
				c.store("fish", "subtool", 1, source, stamp, *compiled, {});
			::_exit(c.stats().writes == kRounds ? 0 : 1);
		}
	}
	// Reading while they write: every load is a whole entry or none yet.
	spec_cache reader{tl::small_string{cache}};
	std::size_t seen = 0;
	for (int i = 0; i < 300; ++i)
		seen += reader.load("fish", "subtool", 1, source, stamp, {}) != nullptr ? 1 : 0;
	for (const pid_t child : children) {
		int status = 0;
		ASSERT_EQ(::waitpid(child, &status, 0), child);
		EXPECT_TRUE(WIFEXITED(status) && WEXITSTATUS(status) == 0) << "a writer failed to store";
	}
	EXPECT_EQ(reader.stats().hits + reader.stats().misses, 300u);
	EXPECT_EQ(seen, reader.stats().hits);
	EXPECT_NE(reader.load("fish", "subtool", 1, source, stamp, {}), nullptr);
	// No temp file is left behind.
	std::size_t files = 0;
	for (const auto& one : std::filesystem::directory_iterator{cache}) {
		(void)one;
		++files;
	}
	EXPECT_EQ(files, 1u);
}

TEST_F(UiCompleteSpecCache, AnUnwritableCacheDirectoryFallsBackSilently) {
	const std::vector<strings> expected = uncached();
	// A directory nobody may write, and a cache path under a regular file.
	const std::string locked = cache_root.file("locked");
	ASSERT_EQ(::mkdir(locked.c_str(), 0500), 0);
	const std::string blocker = cache_root.file("file");
	spit(blocker, "not a directory");
	for (const std::string& where : {locked + "/lesh/specs", locked, blocker + "/lesh/specs"}) {
		for (int round = 0; round < 2; ++round) {
			session s{sources.dir(), where};
			EXPECT_EQ(s.all(), expected) << where;
			EXPECT_EQ(s.fish->parses(), 1u) << where;
			EXPECT_EQ(s.fish->cache().stats().writes, 0u) << where;
		}
	}
	(void)::chmod(locked.c_str(), 0700);
	EXPECT_TRUE(std::filesystem::is_empty(locked));
}

// The session defers the write past the Tab's frame: the Tab compiles and
// answers, the entry is owed, and the idle step writes it.
TEST_F(UiCompleteSpecCache, ADeferredStoreIsOwedUntilItsStep) {
	const std::vector<strings> expected = uncached();
	int owed = 0;
	{
		session s{sources.dir(), cache};
		s.providers.defer_cache_writes([](void* count) noexcept { ++*static_cast<int*>(count); }, &owed);
		EXPECT_EQ(s.all(), expected);
		EXPECT_EQ(owed, 1);
		EXPECT_FALSE(std::filesystem::exists(entry())) << "written on the Tab";
		EXPECT_TRUE(s.fish->stores_owed());
		EXPECT_TRUE(s.providers.cache_write_step());
		EXPECT_FALSE(s.providers.cache_write_step()) << "nothing more was owed";
		EXPECT_TRUE(std::filesystem::is_regular_file(entry()));
	}
	session next{sources.dir(), cache};
	EXPECT_EQ(next.all(), expected);
	EXPECT_EQ(next.fish->parses(), 0u);
	// A store owed by a provider replaced since writes nothing.
	{
		session s{sources.dir(), cache};
		std::filesystem::remove(entry());
		s.providers.defer_cache_writes([](void*) noexcept {}, nullptr);
		(void)s.all();
		ASSERT_TRUE(s.fish->stores_owed());
		s.providers.set_fish(nullptr);
		EXPECT_FALSE(s.providers.cache_write_step());
		EXPECT_FALSE(std::filesystem::exists(entry()));
	}
}

TEST(UiCompleteSpecCacheDirectory, IsXdgCacheHomeOrHomesDotCache) {
	EXPECT_EQ(std::string_view{spec_cache::directory_for("/x/cache", "/home/u")}, "/x/cache/lesh/specs");
	// Unset or empty: `~/.cache`. Only computed here; nothing is written.
	EXPECT_EQ(std::string_view{spec_cache::directory_for("", "/home/u")}, "/home/u/.cache/lesh/specs");
	// A relative value counts for nothing, as the XDG spec says.
	EXPECT_EQ(std::string_view{spec_cache::directory_for("rel/cache", "/home/u")},
	          "/home/u/.cache/lesh/specs");
	EXPECT_TRUE(spec_cache::directory_for("", "").empty());
	EXPECT_TRUE(spec_cache::directory_for("rel", "").empty());
}

TEST(UiCompleteSpecCacheDirectory, AnEntryIsTheCommandAndTheKind) {
	const spec_cache c{tl::small_string{"/c"}};
	EXPECT_EQ(std::string_view{c.entry_path("fish", "git")}, "/c/git.fish");
	// Nothing that leaves the directory or hides the file.
	EXPECT_EQ(std::string_view{c.entry_path("fish", "..")}, "/c/%2E..fish");
	EXPECT_EQ(std::string_view{c.entry_path("fish", "a b")}, "/c/a%20b.fish");
	EXPECT_TRUE(c.entry_path("fish", std::string(300, 'a')).empty());
	EXPECT_TRUE(spec_cache{}.entry_path("fish", "git").empty());
}
