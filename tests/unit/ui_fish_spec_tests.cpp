#include "spec/command_spec.h"
#include "ui/completion.h"
#include "ui/completion_provider.h"
#include "ui/editor_host.h"
#include "ui/fish_completion.h"
#include "ui/spec_completion.h"

#include "fish_reference.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <vector>

// #407 phase 3: fish's completion files compiled into the command spec model.
//
// The EQUIVALENCE cases run the #308 reader (tests/unit/fish_reference.*, kept
// verbatim) and the spec-model reader with its mapping off over the same file
// and the same lines, and compare every candidate each puts into a recording
// sink. The MAPPING cases run the real completer over tests/fixtures/fish.

using namespace lesh;
using namespace lesh::leshper;
using namespace lesh::ui;

namespace {

std::filesystem::path repository_root() {
	std::filesystem::path here{__FILE__};
	return here.parent_path().parent_path().parent_path();
}

std::string fixtures() { return (repository_root() / "tests" / "fixtures" / "fish").string(); }

std::string slurp(const std::filesystem::path& path) {
	std::ifstream in{path};
	return std::string{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
}

// Every call a provider makes, as lines, sorted: what it offered, not in which
// order.
class recording_sink final : public provider_sink {
public:
	void add(std::string_view label, pager_kind kind, std::string_view description,
	         pager_origin origin) override {
		_calls.push_back("add " + std::string{label} + "|" + std::string{description} + "|"
		                 + std::to_string(static_cast<int>(kind)) + "|"
		                 + std::to_string(static_cast<int>(origin)));
	}
	void add_replacement(std::string_view label, pager_kind, std::string_view) override {
		_calls.push_back("replacement " + std::string{label});
	}
	void narrow(std::size_t bytes) override { _calls.push_back("narrow " + std::to_string(bytes)); }
	void leave_to_key() override {}
	void answer_depends_on_word() override {}
	void files() override { _calls.push_back("files"); }
	void directories() override { _calls.push_back("directories"); }
	void directories_in(std::string_view base) override {
		_calls.push_back("directories_in " + std::string{base});
	}
	void commands() override { _calls.push_back("commands"); }
	void delegate(const provider_request&, std::size_t from) override {
		_calls.push_back("delegate " + std::to_string(from));
	}
	[[nodiscard]] lesh_registry* editor_registry() const noexcept override { return nullptr; }

	std::vector<std::string> sorted() const {
		std::vector<std::string> out = _calls;
		std::sort(out.begin(), out.end());
		return out;
	}

private:
	std::vector<std::string> _calls;
};

class null_sink final : public provider_sink {
public:
	void add(std::string_view, pager_kind, std::string_view, pager_origin) override { ++_n; }
	void add_replacement(std::string_view, pager_kind, std::string_view) override {}
	void narrow(std::size_t) override {}
	void leave_to_key() override {}
	void answer_depends_on_word() override {}
	void files() override {}
	void directories() override {}
	void directories_in(std::string_view) override {}
	void commands() override {}
	void delegate(const provider_request&, std::size_t) override {}
	[[nodiscard]] lesh_registry* editor_registry() const noexcept override { return nullptr; }

private:
	std::size_t _n = 0;
};

struct one_request {
	std::vector<std::string> owned;
	std::vector<std::string_view> words;
	provider_request request;

	explicit one_request(std::vector<std::string> line) : owned(std::move(line)) {
		for (const std::string& one : owned)
			words.emplace_back(one);
		request.words = std::span<const std::string_view>{words.data(), words.size()};
		request.current = words.size() - 1;
		request.prefix = words.back();
	}
};

// The lines a file's commands are asked about: the operand, the options, each
// option's value, each operand word followed by more.
std::vector<std::vector<std::string>> corpus_lines(const std::string& command, const fish_spec& old) {
	std::vector<std::vector<std::string>> lines{{command, ""}, {command, "-"}, {command, "--"}};
	std::vector<std::string> spellings;
	for (const fish_spec::option& one : old.options) {
		if (one.long_name.length != 0)
			spellings.push_back("--" + std::string{old.view(one.long_name)});
		if (one.short_name.length != 0)
			spellings.push_back("-" + std::string{old.view(one.short_name)});
		if (one.old_name.length != 0)
			spellings.push_back("-" + std::string{old.view(one.old_name)});
	}
	for (const std::string& one : spellings) {
		lines.push_back({command, one, ""});
		lines.push_back({command, one, "x", ""});
		lines.push_back({command, "operand", one, ""});
	}
	for (const fish_spec::argument& one : old.arguments)
		if (one.option < 0) {
			lines.push_back({command, std::string{old.view(one.label)}, ""});
			lines.push_back({command, std::string{old.view(one.label)}, "-"});
		}
	return lines;
}

// Compares the two readers over one file; returns how many lines were asked.
std::size_t expect_equivalent(const std::string& command, const std::string& source) {
	fish_spec old;
	parse_fish_completions(command, source, old);
	fish_coverage coverage;
	const tl::unique<spec::command_spec> now =
		compile_fish_completions(command, source, &coverage, /*features=*/0);
	EXPECT_EQ(old.empty(), now == nullptr) << command << ": the two disagree on whether it says anything";
	EXPECT_EQ(coverage.lines, old.lines) << command;
	// #308 counted the same lines as needing fish, and other commands' lines
	// with them (`-e` and `-p` lines it counted nowhere).
	const std::uint32_t needs_fish = coverage.condition + coverage.expansion + coverage.partial;
	EXPECT_LE(needs_fish, old.unsupported) << command;
	EXPECT_GE(needs_fish + coverage.other, old.unsupported) << command;
	if (now == nullptr)
		return 0;
	std::size_t asked = 0;
	for (const std::vector<std::string>& line : corpus_lines(command, old)) {
		one_request a{line};
		recording_sink before;
		recording_sink after;
		(void)complete_from_fish(old, a.request, before);
		(void)complete_from_spec(*now, a.request, after);
		std::string shown;
		for (const std::string& word : line)
			shown += word + " ";
		EXPECT_EQ(before.sorted(), after.sorted()) << command << ": `" << shown << "`";
		++asked;
	}
	return asked;
}

} // namespace

// ---------------------------------------------------------------------------
// Equivalence with #308's reader
// ---------------------------------------------------------------------------

TEST(UiCompleteFishSpec, TheSpecReaderOffersWhatThe308ReaderDidOverTheFixtures) {
	for (const char* name : {"mytool", "kill", "onlycond", "subtool"})
		(void)expect_equivalent(name, slurp(std::filesystem::path{fixtures()} / (std::string{name} + ".fish")));
	// An option's list, then a line with no list: the second offers nothing of
	// the first's.
	EXPECT_GT(expect_equivalent("order", "complete -c order -l color -xa 'red blue'\n"
	                                     "complete -c order -f\n"
	                                     "complete -c order -a 'one\\ttwo' -d shared\n"
	                                     "complete -c order -s q -a 'not values'\n"),
	          0u);
}

// Every fish file in `$LESH_FISH_CORPUS` (a directory - fish's own share/
// completions, say), when the variable is set: nothing is shipped from there.
TEST(UiCompleteFishSpec, TheSpecReaderOffersWhatThe308ReaderDidOverACorpus) {
	const char* const corpus = std::getenv("LESH_FISH_CORPUS");
	if (corpus == nullptr || *corpus == '\0')
		GTEST_SKIP() << "LESH_FISH_CORPUS is not set";
	std::size_t files = 0;
	std::size_t lines = 0;
	for (const auto& one : std::filesystem::directory_iterator{corpus}) {
		if (one.path().extension() != ".fish")
			continue;
		++files;
		lines += expect_equivalent(one.path().stem().string(), slurp(one.path()));
	}
	std::printf("%zu files, %zu lines compared\n", files, lines);
	EXPECT_GT(files, 0u);
}

// ---------------------------------------------------------------------------
// The conditions mapped onto subcommands
// ---------------------------------------------------------------------------

namespace {

class no_directories final : public directory_reader {
public:
	bool read(std::string_view path, tl::vector<entry>& into) const override {
		if (!path.empty())
			return false;
		entry one;
		one.name.assign("alpha.txt");
		into.push_back(std::move(one));
		return true;
	}
};

struct fish_fixture {
	no_directories directories;
	provider_registry providers;
	shell_completer completer{nullptr, directories};

	fish_fixture() {
		tl::vector<tl::small_string> dirs;
		dirs.emplace_back(fixtures());
		providers.set_fish(tl::make_unique<fish_completions>(std::move(dirs)));
		completer.set_providers(&providers);
	}

	completion_result run(std::string_view buffer) {
		completion_result result;
		completer.complete(completion_query{buffer, buffer.size()}, result);
		return result;
	}

	static std::vector<std::string> texts(const completion_result& result) {
		std::vector<std::string> out;
		for (const candidate& one : result.candidates)
			out.emplace_back(one.text);
		return out;
	}
	static std::string description_of(const completion_result& result, std::string_view text) {
		for (const candidate& one : result.candidates)
			if (std::string_view{one.text} == text)
				return std::string{result.descriptions.data() + one.description_at(),
				                   one.description_length()};
		return "<absent>";
	}
};

using strings = std::vector<std::string>;

} // namespace

TEST(UiCompleteFishSpec, TheMappedConditionsMakeSubcommands) {
	fish_fixture f;
	const completion_result subs = f.run("subtool ");
	EXPECT_EQ(fish_fixture::texts(subs), (strings{"build", "deploy", "remote"}));
	EXPECT_EQ(subs.source, provider_source::fish);
	EXPECT_EQ(fish_fixture::description_of(subs, "build"), "Build it");
	EXPECT_EQ(fish_fixture::description_of(subs, "deploy"), "Ship it");
	// Before a subcommand: the command's own, and the unconditional ones.
	EXPECT_EQ(fish_fixture::texts(f.run("subtool -")), (strings{"--verbose", "--version", "-v"}));
	// A subcommand's own, two subcommands sharing one, and the unconditional
	// ones held below; not the command's own.
	EXPECT_EQ(fish_fixture::texts(f.run("subtool build -")),
	          (strings{"--dry-run", "--jobs", "--verbose", "-j", "-v"}));
	EXPECT_EQ(fish_fixture::texts(f.run("subtool deploy --")), (strings{"--dry-run", "--env", "--verbose"}));
	EXPECT_EQ(fish_fixture::texts(f.run("subtool build --jobs ")), (strings{"1", "2", "4"}));
	EXPECT_EQ(fish_fixture::texts(f.run("subtool build -j ")), (strings{"1", "2", "4"}));
	EXPECT_EQ(fish_fixture::texts(f.run("subtool build --jobs=")), (strings{"1", "2", "4"}));
	EXPECT_EQ(fish_fixture::texts(f.run("subtool deploy --env ")), (strings{"production", "staging"}));
	// The operands of a subcommand, and no files: the command said `-f`.
	EXPECT_EQ(fish_fixture::texts(f.run("subtool build ")), (strings{"all", "lib"}));
	// Two levels.
	EXPECT_EQ(fish_fixture::texts(f.run("subtool remote ")), (strings{"add", "rm"}));
	EXPECT_EQ(fish_fixture::texts(f.run("subtool remote add --")), (strings{"--name", "--verbose"}));
	// A condition only fish can answer: dropped, as before.
	EXPECT_TRUE(fish_fixture::texts(f.run("subtool --ne")).empty());
}

TEST(UiCompleteFishSpec, AWordAConditionNamesButNoLineOffersIsAHiddenSubcommand) {
	fish_fixture f;
	// `mytool.fish`'s `--now` holds after `start`, one of its operands; the
	// operands are offered as they were, `start` once.
	const completion_result operands = f.run("mytool st");
	EXPECT_EQ(fish_fixture::texts(operands), (strings{"start", "status", "stop"}));
	EXPECT_EQ(fish_fixture::description_of(operands, "start"), "Start the service");
	EXPECT_EQ(fish_fixture::texts(f.run("mytool start --no")), (strings{"--now"}));
	EXPECT_TRUE(fish_fixture::texts(f.run("mytool stop --no")).empty());
	// After it, the operands still: a line for no condition holds everywhere.
	EXPECT_EQ(fish_fixture::texts(f.run("mytool start st")), (strings{"start", "status", "stop"}));
}

TEST(UiCompleteFishSpec, CoverageIsCountedPerLine) {
	fish_coverage coverage;
	const auto spec = compile_fish_completions(
		"subtool", slurp(std::filesystem::path{fixtures()} / "subtool.fish"), &coverage);
	ASSERT_NE(spec, nullptr);
	EXPECT_EQ(coverage.lines, 13u);
	EXPECT_EQ(coverage.mapped, 12u);
	EXPECT_EQ(coverage.with_condition, 10u);
	EXPECT_EQ(coverage.condition, 1u);
	EXPECT_EQ(coverage.partial + coverage.expansion + coverage.other, 0u);

	const auto mytool = compile_fish_completions(
		"mytool", slurp(std::filesystem::path{fixtures()} / "mytool.fish"), &coverage);
	ASSERT_NE(mytool, nullptr);
	EXPECT_EQ(coverage.lines, 13u);
	EXPECT_EQ(coverage.mapped, 10u) << "seven options, two operand lines, the condition";
	EXPECT_EQ(coverage.with_condition, 1u);
	EXPECT_EQ(coverage.partial, 1u) << "--profile's `(__mytool_profiles)`";
	EXPECT_EQ(coverage.expansion, 1u) << "`$extra`";
	EXPECT_EQ(coverage.other, 1u) << "othertool";
	EXPECT_EQ(coverage.nodes, 1u) << "`start`, hidden";
}

TEST(UiCompleteFishSpec, AVariableOfLiteralWordsIsItsWordsAndAnyOtherNeedsFish) {
	const std::string source = R"(
set -l verbs get put "del drop"
set -l dynamic (vtool --list)
function __vtool_helper
    set -l verbs never
end
complete -c vtool -n "not __fish_seen_subcommand_from $verbs" -a "$verbs"
complete -c vtool -n "__fish_seen_subcommand_from $verbs" -l key -r
complete -c vtool -a "$dynamic"
complete -c vtool -a "$unset"
)";
	fish_coverage coverage;
	const auto spec = compile_fish_completions("vtool", source, &coverage);
	ASSERT_NE(spec, nullptr);
	EXPECT_EQ(coverage.mapped, 2u);
	EXPECT_EQ(coverage.expansion, 2u);
	std::vector<std::string> children;
	const spec::node& root = spec->at(0);
	for (spec::index c = root.first_child; c < root.first_child + root.child_count; ++c)
		children.emplace_back(spec->view(spec->at(c).name));
	EXPECT_EQ(children, (strings{"del", "drop", "get", "put"}))
		<< "a set inside a function is not the file's";
	// The mapping off: every variable needs fish, as it did.
	(void)compile_fish_completions("vtool", source, &coverage, 0);
	EXPECT_EQ(coverage.mapped, 0u);
}

// ---------------------------------------------------------------------------
// What a file costs, printed: #308's reader against the spec compile, and a
// warm Tab through the real completer. Disabled: run it on the release
// binary with --gtest_also_run_disabled_tests and `$LESH_FISH_CORPUS` set.
// ---------------------------------------------------------------------------

TEST(UiCompleteFishSpec, DISABLED_CompileAndTabCost) {
	const char* const corpus = std::getenv("LESH_FISH_CORPUS");
	if (corpus == nullptr || *corpus == '\0')
		GTEST_SKIP() << "LESH_FISH_CORPUS is not set";
	struct one_case {
		const char* command;
		const char* line;
	};
	const one_case cases[] = {
		{"git", "git add --"},       {"uv", "uv pip install --"}, {"cargo", "cargo build --"},
		{"npm", "npm install --"},   {"tmux", "tmux new-session -"}, {"ssh", "ssh -"},
		{"tar", "tar --"},           {"rg", "rg --"},              {"ghostty", "ghostty +"},
	};
	std::printf("%-8s %8s %10s %10s %10s %9s %9s %10s %10s\n", "command", "bytes", "#308 parse", "compile",
	            "first Tab", "warm Tab", "candidates", "#308 walk", "spec walk");
	for (const one_case& one : cases) {
		const std::filesystem::path path = std::filesystem::path{corpus} / (std::string{one.command} + ".fish");
		if (!std::filesystem::exists(path))
			continue;
		const std::string source = slurp(path);
		constexpr int kRounds = 20;
		const auto timed = [](auto&& body, int rounds) {
			const auto start = std::chrono::steady_clock::now();
			for (int i = 0; i < rounds; ++i)
				body();
			return std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count()
			       / rounds;
		};
		const double parse_us = timed([&] {
			fish_spec old;
			parse_fish_completions(one.command, source, old);
		}, kRounds);
		const double compile_us = timed([&] { (void)compile_fish_completions(one.command, source); }, kRounds);
		// The first Tab through the completer: the file read, compiled, walked.
		double first_us = 0;
		for (int round = 0; round < kRounds; ++round) {
			no_directories directories;
			provider_registry providers;
			tl::vector<tl::small_string> dirs;
			dirs.emplace_back(corpus);
			providers.set_fish(tl::make_unique<fish_completions>(std::move(dirs)));
			shell_completer completer{nullptr, directories};
			completer.set_providers(&providers);
			completion_result result;
			const completion_query query{one.line, std::string_view{one.line}.size()};
			first_us += timed([&] { completer.complete(query, result); }, 1);
		}
		no_directories directories;
		provider_registry providers;
		tl::vector<tl::small_string> dirs;
		dirs.emplace_back(corpus);
		providers.set_fish(tl::make_unique<fish_completions>(std::move(dirs)));
		shell_completer completer{nullptr, directories};
		completer.set_providers(&providers);
		completion_result result;
		const completion_query query{one.line, std::string_view{one.line}.size()};
		for (int i = 0; i < 100; ++i)
			completer.complete(query, result);
		const double warm_us = timed([&] { completer.complete(query, result); }, 2000);
		// The two walks alone, into a sink that keeps nothing.
		fish_spec old;
		parse_fish_completions(one.command, source, old);
		const auto now = compile_fish_completions(one.command, source);
		std::vector<std::string> split;
		std::string word;
		for (const char c : std::string_view{one.line}) {
			if (c == ' ') {
				split.push_back(word);
				word.clear();
			} else {
				word.push_back(c);
			}
		}
		split.push_back(word);
		one_request a{split};
		null_sink sink;
		const double old_walk = timed([&] { (void)complete_from_fish(old, a.request, sink); }, 2000);
		const double new_walk = timed([&] { (void)complete_from_spec(*now, a.request, sink); }, 2000);
		std::printf("%-8s %8zu %8.0fus %8.0fus %8.0fus %7.0fns %9zu %8.0fns %8.0fns\n", one.command,
		            source.size(), parse_us, compile_us, first_us / kRounds, warm_us * 1000.0,
		            result.candidates.size(), old_walk * 1000.0, new_walk * 1000.0);
	}
}


// ---------------------------------------------------------------------------
// #407 phase 5: fish's helpers, loops, condition functions and option presence
// ---------------------------------------------------------------------------

namespace {

// What `spec` offers for `line` - split at its spaces, the last word the one
// completed - as `recording_sink` records it.
std::vector<std::string> offered(const spec::command_spec& spec, std::string_view line) {
	std::vector<std::string> split;
	std::string word;
	for (const char c : line) {
		if (c == ' ') {
			split.push_back(word);
			word.clear();
		} else {
			word.push_back(c);
		}
	}
	split.push_back(word);
	one_request a{split};
	recording_sink sink;
	(void)complete_from_spec(spec, a.request, sink);
	return sink.sorted();
}

tl::unique<spec::command_spec> fixture_spec(const char* command, fish_coverage* coverage = nullptr,
                                            fish_features features = kFishEverything) {
	return compile_fish_completions(
		command, slurp(std::filesystem::path{fixtures()} / (std::string{command} + ".fish")), coverage,
		features);
}

} // namespace

TEST(UiCompleteFishSpec, FishHelpersInAnArgumentListAreNamedSources) {
	fish_coverage coverage;
	const auto spec = fixture_spec("helped", &coverage);
	ASSERT_NE(spec, nullptr);
	EXPECT_EQ(offered(*spec, "helped --dir "), (strings{"directories"}));
	// The suffix is not kept: every file.
	EXPECT_EQ(offered(*spec, "helped --config "), (strings{"files"}));
	EXPECT_EQ(offered(*spec, "helped --mixed "), (strings{"add none||1|0", "directories"}));
	const auto value_of = [&](std::string_view option) {
		std::size_t joined = 0;
		const spec::index o = spec->find_option(0, option, joined);
		return o == spec::kNone || !spec->option_at(o).takes_value()
		           ? spec::sources{0xFFFFFFFFu}
		           : spec->value_at(spec->option_at(o).value).from;
	};
	EXPECT_EQ(value_of("--host"), spec::sources{spec::host});
	EXPECT_EQ(value_of("--branch"), spec::sources{spec::branch | spec::remote});
	// No source, the file's own, a pipe, part of a word: the option without
	// its values, as before - and no files, as the line said `-x`.
	for (const char* kept_bare : {"--user", "--profile", "--piped", "--glued"})
		EXPECT_EQ(value_of(kept_bare), spec::sources{0}) << kept_bare;
	// `(__fish_complete_subcommand)`: the command a wrapper runs, without
	// files as its line said; the words after it are the wrapped command's.
	EXPECT_EQ(offered(*spec, "helped run "), (strings{"commands"}));
	EXPECT_EQ(offered(*spec, "helped run ls "), (strings{"files"}));
	EXPECT_EQ(coverage.lines, 12u);
	EXPECT_EQ(coverage.mapped, 8u);
	EXPECT_EQ(coverage.partial, 4u);
	EXPECT_EQ(coverage.helpers, 6u);
	// Without the helpers: phase 3's reading, every one of them needing fish.
	(void)fixture_spec("helped", &coverage, kFishPhase3);
	EXPECT_EQ(coverage.mapped, 2u);
	EXPECT_EQ(coverage.helpers, 0u);
}

TEST(UiCompleteFishSpec, ATopLevelLoopOverLiteralWordsIsItsBodyOncePerWord) {
	fish_coverage coverage;
	const auto spec = fixture_spec("looped", &coverage);
	ASSERT_NE(spec, nullptr);
	fish_fixture f;
	const completion_result verbs = f.run("looped ");
	EXPECT_EQ(fish_fixture::texts(verbs), (strings{"drop", "get", "put"}));
	EXPECT_EQ(fish_fixture::description_of(verbs, "put"), "Verb put");
	EXPECT_EQ(fish_fixture::texts(f.run("looped get --")), (strings{"--alpha", "--beta", "--get-all"}));
	EXPECT_EQ(fish_fixture::texts(f.run("looped drop --")), (strings{"--drop-all"}));
	// A `set` in the body is the body's, per word.
	EXPECT_EQ(fish_fixture::texts(f.run("looped get --beta ")), (strings{"beta-high", "beta-low"}));
	// A line in a loop is one line, however many words.
	EXPECT_EQ(coverage.lines, 5u);
	EXPECT_EQ(coverage.mapped, 4u);
	EXPECT_EQ(coverage.condition, 1u) << "the loop over `(looped --list)`";
	EXPECT_EQ(coverage.looped, 3u);
	// Without the loops: phase 3's reading, the `$v` lines needing fish.
	(void)fixture_spec("looped", &coverage, kFishPhase3);
	EXPECT_EQ(coverage.looped, 0u);
	EXPECT_LT(coverage.mapped, 4u);
}

TEST(UiCompleteFishSpec, ALoopWritesItsWordOnlyWhereFishWouldExpandIt) {
	// Unquoted and in double quotes, yes; in single quotes, escaped, or as a
	// longer name, no.
	const std::string source = "for v in a b\n"
	                           "    complete -c q -n __fish_use_subcommand -f -a $v -d 'Keeps $v'\n"
	                           "    complete -c q -n \"__fish_seen_subcommand_from $v\" -l \"$v-x\" -d \"Takes \\$v $vv\"\n"
	                           "end\n";
	const auto spec = compile_fish_completions("q", source);
	ASSERT_NE(spec, nullptr);
	EXPECT_EQ(offered(*spec, "q "), (strings{"add a|Keeps $v|1|0", "add b|Keeps $v|1|0"}));
	EXPECT_EQ(offered(*spec, "q b --"), (strings{"add --b-x|Takes $v $vv|1|6"}));
}

TEST(UiCompleteFishSpec, OptionPresenceConditionsAreExclusionsAndRequirements) {
	fish_fixture f;
	EXPECT_EQ(fish_fixture::texts(f.run("pres --")),
	          (strings{"--binary", "--color", "--decrypt", "--encrypt", "--help"}));
	// rg's `__rg_contains_opt binary`: offered once `--binary` was given.
	EXPECT_EQ(fish_fixture::texts(f.run("pres --binary --")),
	          (strings{"--binary", "--color", "--decrypt", "--encrypt", "--help", "--no-binary"}));
	// `not __fish_contains_opt -s d decrypt`: one way only, by any spelling.
	EXPECT_EQ(fish_fixture::texts(f.run("pres -e --")), (strings{"--binary", "--color", "--encrypt", "--help"}));
	EXPECT_EQ(fish_fixture::texts(f.run("pres --decrypt --")),
	          (strings{"--binary", "--color", "--decrypt", "--help"}));
	// bat's `__bat_no_excl_args`, inlined: before a subcommand, without -h.
	EXPECT_EQ(fish_fixture::texts(f.run("pres -h --")), (strings{"--binary", "--decrypt", "--encrypt", "--help"}));
	EXPECT_EQ(fish_fixture::texts(f.run("pres cache --")),
	          (strings{"--binary", "--clear", "--decrypt", "--encrypt", "--help"}));

	fish_coverage coverage;
	ASSERT_NE(fixture_spec("pres", &coverage), nullptr);
	EXPECT_EQ(coverage.lines, 10u);
	EXPECT_EQ(coverage.mapped, 9u);
	EXPECT_EQ(coverage.condition, 1u) << "the operand that depends on an option";
	EXPECT_EQ(coverage.presence, 5u);
	EXPECT_EQ(coverage.inlined, 2u);
}

// ---------------------------------------------------------------------------
// Phase 5 changes nothing phase 3 made: over the fixtures, and every file of
// `$LESH_FISH_CORPUS` when it is set, a spec compiled with everything holds
// every row phase 3's features alone made - the same, or widened only as a
// phase-5 line widens it - and a file where no phase-5 reading fired compiles
// to the very same spec.
// ---------------------------------------------------------------------------

namespace {

// A spec as rows keyed by where they are: every node by its path, every
// option by its node and spellings, every operand value by its node and slot.
using spec_rows = std::multimap<std::string, std::string>;

struct dumped_value {
	spec::sources from = 0;
	std::multiset<std::string> choices;
};

std::string value_text(const spec::command_spec& spec, spec::index v) {
	if (v == spec::kNone)
		return "none";
	const spec::value& one = spec.value_at(v);
	std::vector<std::string> choices;
	for (const spec::choice& c : spec.choices(one))
		choices.push_back(std::string{spec.view(c.label)} + "\t" + std::string{spec.view(c.description)});
	std::sort(choices.begin(), choices.end());
	std::string out = "from=" + std::to_string(one.from) + " dynamic=" + std::to_string(one.dynamic);
	for (const std::string& c : choices)
		out += "\n" + c;
	return out;
}

std::string spellings(const spec::command_spec& spec, const spec::option& one) {
	std::vector<std::string> names;
	for (const spec::text& t : spec.names(one))
		names.emplace_back(spec.view(t));
	std::sort(names.begin(), names.end());
	std::string out;
	for (const std::string& n : names)
		out += n + " ";
	return out;
}

spec_rows dump(const spec::command_spec& spec) {
	spec_rows rows;
	std::vector<std::string> paths(spec.node_count());
	for (spec::index n = 0; n < spec.node_count(); ++n) {
		const spec::node& one = spec.at(n);
		if (n != 0)
			paths[n] = paths[one.parent] + "/" + std::string{spec.view(one.name)};
		rows.emplace("node " + paths[n], "hidden=" + std::to_string((one.flags & spec::node_hidden) != 0)
		                                     + " desc=" + std::string{spec.view(one.description)});
		for (spec::index o = one.first_option; o < one.first_option + one.option_count; ++o) {
			const spec::option& option = spec.option_at(o);
			std::string text = "desc=" + std::string{spec.view(option.description)}
			                   + " flags=" + std::to_string(option.flags) + " excl=";
			for (const spec::index e : spec.exclusions(option))
				text += spellings(spec, spec.option_at(e)) + ",";
			text += " needs=";
			for (const spec::index r : spec.requirements(option))
				text += spellings(spec, spec.option_at(r)) + ",";
			rows.emplace("option " + paths[n] + " " + spellings(spec, option), text);
			rows.emplace("value " + paths[n] + " " + spellings(spec, option), value_text(spec, option.value));
		}
		for (std::uint32_t p = 0; p < one.positional_count; ++p)
			rows.emplace("positional " + paths[n] + " " + std::to_string(p),
			             value_text(spec, spec.operand_value(n, p)));
		rows.emplace("rest " + paths[n], value_text(spec, one.rest));
	}
	return rows;
}

dumped_value parse_value(const std::string& text) {
	dumped_value out;
	std::size_t at = text.find('\n');
	const std::string head = text.substr(0, at);
	out.from = static_cast<spec::sources>(std::stoul(head.substr(5, head.find(' ') - 5)));
	while (at != std::string::npos) {
		const std::size_t next = text.find('\n', at + 1);
		out.choices.insert(text.substr(at + 1, next == std::string::npos ? std::string::npos : next - at - 1));
		at = next;
	}
	return out;
}

// Whether `now` is `before` widened as phase 5 widens a row: more choices (a
// loop's words), more sources - a helper's -, the default file given up for
// either by a newly mapped line's `-f`, a hidden node declared (a loop's
// `-a $v`) with its description.
bool widens(const std::string& key, const std::string& before, const std::string& now) {
	if (before == now)
		return true;
	if (key.rfind("value ", 0) == 0 || key.rfind("rest ", 0) == 0 || key.rfind("positional ", 0) == 0) {
		if (before == "none" || now == "none")
			return false;
		const dumped_value b = parse_value(before);
		const dumped_value n = parse_value(now);
		if (!std::includes(n.choices.begin(), n.choices.end(), b.choices.begin(), b.choices.end()))
			return false;
		// A line phase 5 maps brings its `-f` with what it offers.
		const spec::sources added = n.from & ~b.from;
		const spec::sources lost = b.from & ~n.from;
		return lost == 0 || (lost == spec::file && (added != 0 || n.choices.size() > b.choices.size()));
	}
	if (key.rfind("node ", 0) == 0)
		return before.rfind("hidden=1 desc=", 0) == 0 && now.rfind("hidden=0 desc=", 0) == 0
		       && (before == "hidden=1 desc=" || before.substr(8) == now.substr(8));
	return false;
}

// Compares one file's two compiles; returns how many rows were compared.
std::size_t expect_phase5_widens(const std::string& command, const std::string& source) {
	fish_coverage before_coverage;
	fish_coverage now_coverage;
	const auto before = compile_fish_completions(command, source, &before_coverage, kFishPhase3);
	const auto now = compile_fish_completions(command, source, &now_coverage, kFishEverything);
	if (before == nullptr)
		return 0;
	EXPECT_NE(now, nullptr) << command;
	if (now == nullptr)
		return 0;
	EXPECT_GE(now_coverage.mapped, before_coverage.mapped) << command;
	EXPECT_EQ(now_coverage.lines, before_coverage.lines) << command;
	const spec_rows old_rows = dump(*before);
	const spec_rows new_rows = dump(*now);
	const bool fired =
		now_coverage.helpers + now_coverage.looped + now_coverage.presence + now_coverage.inlined != 0;
	if (!fired) {
		EXPECT_TRUE(old_rows == new_rows) << command << ": no phase-5 reading fired, yet the spec changed";
		return old_rows.size();
	}
	std::size_t compared = 0;
	for (auto it = old_rows.begin(); it != old_rows.end();) {
		const auto [old_first, old_last] = old_rows.equal_range(it->first);
		const auto [new_first, new_last] = new_rows.equal_range(it->first);
		std::vector<std::string> unmatched;
		for (auto o = old_first; o != old_last; ++o)
			unmatched.push_back(o->second);
		// Every row phase 3 made has one now that is it, or widens it. An
		// option a loop's `$x` spelled literally (`--$x-all`) is the one row
		// phase 5 may drop: the loop now spells it.
		for (auto n = new_first; n != new_last && !unmatched.empty(); ++n)
			for (auto u = unmatched.begin(); u != unmatched.end(); ++u)
				if (widens(it->first, *u, n->second)) {
					unmatched.erase(u);
					break;
				}
		if (it->first.find('$') == std::string::npos)
			EXPECT_TRUE(unmatched.empty()) << command << ": `" << it->first << "` lost or changed: "
			                               << (unmatched.empty() ? "" : unmatched.front());
		compared += static_cast<std::size_t>(std::distance(old_first, old_last));
		it = old_last;
	}
	return compared;
}

} // namespace

TEST(UiCompleteFishSpec, PhaseFiveOnlyWidensWhatPhaseThreeMadeOverTheFixtures) {
	std::size_t rows = 0;
	for (const char* name : {"mytool", "kill", "onlycond", "subtool", "helped", "looped", "pres"})
		rows += expect_phase5_widens(name, slurp(std::filesystem::path{fixtures()} / (std::string{name} + ".fish")));
	EXPECT_GT(rows, 0u);
}

TEST(UiCompleteFishSpec, PhaseFiveOnlyWidensWhatPhaseThreeMadeOverACorpus) {
	const char* const corpus = std::getenv("LESH_FISH_CORPUS");
	if (corpus == nullptr || *corpus == '\0')
		GTEST_SKIP() << "LESH_FISH_CORPUS is not set";
	std::size_t files = 0;
	std::size_t rows = 0;
	for (const auto& one : std::filesystem::directory_iterator{corpus}) {
		if (one.path().extension() != ".fish")
			continue;
		++files;
		rows += expect_phase5_widens(one.path().stem().string(), slurp(one.path()));
	}
	std::printf("%zu files, %zu rows compared\n", files, rows);
	EXPECT_GT(files, 0u);
}
