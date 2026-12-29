#include "leshper/abi.h"
#include "leshper/keymap.h"
#include "leshper/layout.h"
#include "leshper/registry.h"
#include "leshper/state.h"
#include "lua/locations.h"
#include "lua/runtime.h"
#include "runtime/builtins.h"
#include "runtime/executor.h"
#include "runtime/history_expand.h"
#include "runtime/shell_state.h"
#include "ui/completion.h"
#include "ui/completion_provider.h"
#include "ui/editor_host.h"
#include "ui/fish_completion.h"
#include "ui/lua_complete_verbs.h"
#include "ui/shell_knowledge.h"

#include "fish_reference.h"
#include "temp_path.h"
#include "leshtl_print.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// #308 phase 1: context-aware completion through the provider registry.
//
// The core providers, the fish reader over hand-written fixtures
// (tests/fixtures/fish), the tiers' priority, the descriptions reaching the
// pager and the popup's rows, and `lesh.complete.provider`. Each case runs the
// real `shell_completer` with a registry attached, over a fake knowledge and a
// fake filesystem, exactly as ui_completion_tests.cpp runs the trio.

using namespace lesh::leshper;
using namespace lesh::ui;

namespace {

std::filesystem::path repository_root() {
	std::filesystem::path here{__FILE__};
	return here.parent_path().parent_path().parent_path();
}

std::string fixtures() { return (repository_root() / "tests" / "fixtures" / "fish").string(); }

// The shell's tables as a map, with a description per name and the variables
// `variable` answers.
class fake_shell final : public shell_knowledge {
public:
	// Aliases, regular and `alias -g`. A null table is a shell without one.
	struct alias_table final : lesh::syntax::alias_source {
		bool lookup_alias(std::string_view name, std::string_view& value) const override {
			return find(regular, name, value);
		}
		bool lookup_global_alias(std::string_view name, std::string_view& value) const override {
			return find(global, name, value);
		}
		[[nodiscard]] bool has_global_aliases() const noexcept override { return !global.empty(); }
		std::map<std::string, std::string> regular;
		std::map<std::string, std::string> global;

	private:
		static bool find(const std::map<std::string, std::string>& in, std::string_view name,
		                 std::string_view& value) {
			const auto found = in.find(std::string{name});
			if (found == in.end())
				return false;
			value = found->second;
			return true;
		}
	};
	alias_table named;
	[[nodiscard]] const lesh::syntax::alias_source* aliases() const override { return &named; }

	void define(name_domain which, std::vector<std::pair<std::string, std::string>> rows) {
		_tables.insert_or_assign(static_cast<int>(which), std::move(rows));
	}
	void set(std::string name, std::string value) { _variables[std::move(name)] = std::move(value); }

	[[nodiscard]] command_kind classify(std::string_view) const override {
		return command_kind::unknown;
	}
	[[nodiscard]] bool path(std::string_view& out) const override { return variable("PATH", out); }
	[[nodiscard]] bool history_word(std::string_view word) const override {
		return expands_history && lesh::runtime::may_expand_history(word, {});
	}
	bool expands_history = false;
	[[nodiscard]] bool variable(std::string_view name, std::string_view& out) const override {
		const auto found = _variables.find(std::string{name});
		if (found == _variables.end())
			return false;
		out = found->second;
		return true;
	}
	void enumerate(name_domain which, lesh::tl::vector<lesh::tl::small_string>& into) const override {
		if (which == name_domain::path_directory) {
			std::string_view value;
			if (path(value) && !value.empty())
				into.emplace_back(value);
			return;
		}
		const auto found = _tables.find(static_cast<int>(which));
		if (found != _tables.end())
			for (const auto& row : found->second)
				into.emplace_back(row.first);
	}
	void enumerate_described(name_domain which, lesh::tl::vector<lesh::tl::small_string>& names,
	                         lesh::tl::vector<lesh::tl::small_string>& details) const override {
		const auto found = _tables.find(static_cast<int>(which));
		if (found == _tables.end())
			return;
		for (const auto& row : found->second) {
			names.emplace_back(row.first);
			details.emplace_back(row.second);
		}
	}

private:
	std::map<int, std::vector<std::pair<std::string, std::string>>> _tables;
	std::map<std::string, std::string> _variables;
};

class fake_directories final : public directory_reader {
public:
	void file(std::string where, std::string name, bool executable = false) {
		entry one;
		one.name.assign(name);
		one.executable = executable;
		_tree[std::move(where)].push_back(std::move(one));
	}
	void directory(std::string where, std::string name) {
		entry one;
		one.name.assign(name);
		one.directory = true;
		_tree[std::move(where)].push_back(std::move(one));
	}
	bool read(std::string_view path, lesh::tl::vector<entry>& into) const override {
		const auto found = _tree.find(std::string{path});
		if (found == _tree.end())
			return false;
		into.insert(into.end(), found->second.begin(), found->second.end());
		return true;
	}

private:
	std::map<std::string, std::vector<entry>> _tree;
};

struct row {
	std::string text;
	std::string description;
	pager_kind kind = pager_kind::word;
	pager_origin origin = pager_origin::none;
};

struct fixture {
	fake_shell shell;
	fake_directories directories;
	provider_registry providers;
	shell_completer completer{&shell, directories};

	explicit fixture(std::vector<std::string> fish_directories = {fixtures()}) {
		lesh::tl::vector<lesh::tl::small_string> dirs;
		for (const std::string& one : fish_directories)
			dirs.emplace_back(one);
		providers.set_fish(lesh::tl::make_unique<fish_completions>(std::move(dirs)));
		completer.set_providers(&providers);
		// The working directory's listing.
		directories.directory("", "alpha");
		directories.directory("", "beta");
		directories.file("", "alpha.txt");
		directories.file("", "notes.md");
	}

	// What a pause in the typing asks (#453).
	completion_result pause(std::string_view buffer) { return run(buffer, nullptr, true); }
	completion_result run(std::string_view buffer, const completion_settings* settings = nullptr,
	                      bool automatic = false) {
		completion_result result;
		completion_query query{buffer, buffer.size()};
		query.settings = settings;
		query.automatic = automatic;
		completer.complete(query, result);
		return result;
	}

	static std::vector<std::string> texts(const completion_result& result) {
		std::vector<std::string> out;
		for (const candidate& one : result.candidates)
			out.emplace_back(one.text);
		return out;
	}

	static std::vector<row> rows(const completion_result& result) {
		std::vector<row> out;
		for (const candidate& one : result.candidates) {
			row r;
			r.text = one.text;
			r.description.assign(result.descriptions.data() + one.description_at(),
			                     one.description_length());
			r.kind = one.kind;
			r.origin = static_cast<pager_origin>(one.origin);
			out.push_back(std::move(r));
		}
		return out;
	}

	static std::string description_of(const completion_result& result, std::string_view text) {
		for (const row& r : rows(result))
			if (r.text == text)
				return r.description;
		return "<absent>";
	}
};

bool contains(const std::vector<std::string>& list, std::string_view one) {
	return std::find(list.begin(), list.end(), one) != list.end();
}

} // namespace

// ---------------------------------------------------------------------------
// The words a provider is given
// ---------------------------------------------------------------------------

namespace {

std::vector<std::string> words_of(std::string_view buffer) {
	line_context lines;
	const line_context::place at = lines.at(buffer, buffer.size());
	word_list words;
	line_context::words_before(at.tree, at.facts, words);
	words.push(buffer.substr(at.facts.word.offset));
	std::vector<std::string> out;
	for (std::size_t i = 0; i < words.size(); ++i)
		out.emplace_back(words[i]);
	return out;
}

} // namespace

TEST(UiCompleteProviderWords, TheCommandsWordsUnquotedWithTheTypedWordLast) {
	EXPECT_EQ(words_of("git 'ch"), (std::vector<std::string>{"git", "ch"}));
	EXPECT_EQ(words_of("git checkout "), (std::vector<std::string>{"git", "checkout", ""}));
	EXPECT_EQ(words_of("ls | FOO=1 sudo -u x git ch"),
	          (std::vector<std::string>{"sudo", "-u", "x", "git", "ch"}));
	EXPECT_EQ(words_of("if true; then ls -l"), (std::vector<std::string>{"ls", "-l"}));
	EXPECT_EQ(words_of("cat <in fi"), (std::vector<std::string>{"cat", "fi"}));
}

TEST(UiCompleteProviderWords, TheContextComesFromTheWords) {
	const std::vector<std::string_view> words{"tool", "--color", "-v", ""};
	EXPECT_EQ(context_for(words, 0), completion_context::command);
	EXPECT_EQ(context_for(words, 2), completion_context::option);
	EXPECT_EQ(context_for(words, 3), completion_context::option_value);
	const std::vector<std::string_view> plain{"tool", "a", ""};
	EXPECT_EQ(context_for(plain, 2), completion_context::argument);
}

// ---------------------------------------------------------------------------
// The core providers
// ---------------------------------------------------------------------------

TEST(UiCompleteProviders, CdOffersOnlyDirectories) {
	fixture f;
	const completion_result result = f.run("cd al");
	EXPECT_EQ(fixture::texts(result), (std::vector<std::string>{"alpha"}));
	EXPECT_EQ(result.source, provider_source::core);
	ASSERT_FALSE(result.candidates.empty());
	EXPECT_EQ(result.candidates[0].kind, pager_kind::directory);
	// rmdir, pushd and zi too.
	for (const char* line : {"rmdir al", "pushd al", "zi al"})
		EXPECT_EQ(fixture::texts(f.run(line)), (std::vector<std::string>{"alpha"})) << line;
}

TEST(UiCompleteProviders, WithoutARegistryCdStillListsEverything) {
	fixture f;
	f.completer.set_providers(nullptr);
	EXPECT_EQ(fixture::texts(f.run("cd al")), (std::vector<std::string>{"alpha", "alpha.txt"}));
}

TEST(UiCompleteProviders, CdpathAddsItsDirectoriesSubdirectories) {
	fixture f;
	f.shell.set("CDPATH", "/projects:.");
	f.directories.directory("/projects/", "lesh");
	f.directories.file("/projects/", "lesson.txt");
	EXPECT_EQ(fixture::texts(f.run("cd le")), (std::vector<std::string>{"lesh"}));
	// An absolute word does not look under CDPATH.
	EXPECT_TRUE(fixture::texts(f.run("cd /le")).empty());
}

TEST(UiCompleteProviders, CdDashOffersTheDirectoryStack) {
	fixture f;
	f.shell.define(name_domain::directory_stack, {{"/src/lesh", ""}, {"/tmp", ""}});
	f.shell.set("OLDPWD", "/home/u");
	const completion_result result = f.run("cd -");
	EXPECT_EQ(fixture::texts(result), (std::vector<std::string>{"-", "/src/lesh", "/tmp"}));
	EXPECT_EQ(fixture::description_of(result, "/src/lesh"), "+1");
	EXPECT_EQ(fixture::description_of(result, "/tmp"), "+2");
	EXPECT_EQ(fixture::description_of(result, "-"), "/home/u");
	// pushd takes the positions themselves.
	const completion_result positions = f.run("pushd +");
	EXPECT_EQ(fixture::texts(positions), (std::vector<std::string>{"+1", "+2"}));
	EXPECT_EQ(fixture::description_of(positions, "+2"), "/tmp");
}

TEST(UiCompleteProviders, SourceOffersFiles) {
	fixture f;
	EXPECT_EQ(fixture::texts(f.run("source al")), (std::vector<std::string>{"alpha", "alpha.txt"}));
	EXPECT_EQ(fixture::texts(f.run(". no")), (std::vector<std::string>{"notes.md"}));
}

// #448: what the builtin runs is what is offered, each with its words. A verb
// added without them, or that the usage line does not name, fails here.
TEST(UiCompleteProviders, LeshperOffersEveryVerbItHas) {
	fixture f;
	std::map<std::string, std::vector<std::string>> expected;
	lesh::runtime::shell_state state;
	lesh::tl::buffer_pool pool{1024 * 64};
	lesh::runtime::tree_walking_executor executor{pool, state};
	std::string_view usage;
	for (const auto& one : lesh::runtime::kBuiltinRegistry)
		if (one.name == "leshper")
			usage = one.synopsis;
	for (const auto& one : lesh::runtime::leshper_commands()) {
		const std::string name{one.name};
		const std::string before = "leshper " + std::string{one.under} + (one.under.empty() ? "" : " ");
		EXPECT_FALSE(one.description.empty()) << before << name;
		EXPECT_NE(usage.find(name), std::string_view::npos) << before << name;
		EXPECT_EQ(fixture::description_of(f.run(before + name), name), one.description) << before << name;
		if (name.front() == '-')
			continue;
		expected[before].push_back(name);
		// The builtin knows it too: what it says is never that there is no such verb.
		::testing::internal::CaptureStderr();
		(void)executor.run_input(before + name);
		EXPECT_EQ(::testing::internal::GetCapturedStderr().find("no such"), std::string::npos)
			<< before << name;
	}
	for (auto& [before, names] : expected) {
		std::sort(names.begin(), names.end());
		EXPECT_EQ(fixture::texts(f.run(before)), names) << before;
	}
	EXPECT_EQ(fixture::texts(f.run("leshper ")),
	          (std::vector<std::string>{"accept-line", "convert", "import", "lua", "plugins", "prompt",
	                                    "reset-prompt"}));
}

// #502: the subcommands and options are the ones the builtin parses.
TEST(UiCompleteProviders, PathOffersItsSubcommandsAndTheirWords) {
	fixture f;
	f.shell.define(name_domain::variable, {{"MANPATH", ""}});
	std::vector<std::string> names;
	for (const auto& one : lesh::runtime::path_commands()) {
		names.emplace_back(one.name);
		EXPECT_EQ(fixture::description_of(f.run("path " + names.back()), names.back()), one.description);
	}
	std::sort(names.begin(), names.end());
	EXPECT_EQ(fixture::texts(f.run("path ")), names);
	EXPECT_EQ(fixture::texts(f.run("path prepend ")), (std::vector<std::string>{"alpha", "beta"}));
	EXPECT_EQ(fixture::texts(f.run("path prepend -")), (std::vector<std::string>{"-v"}));
	EXPECT_EQ(fixture::texts(f.run("path prepend -v MAN")), (std::vector<std::string>{"MANPATH"}));
	EXPECT_EQ(fixture::texts(f.run("path basename no")), (std::vector<std::string>{"notes.md"}));
	EXPECT_EQ(fixture::texts(f.run("path sort --key ")),
	          (std::vector<std::string>{"basename", "dirname", "path"}));
	EXPECT_EQ(fixture::texts(f.run("path is -t li")), (std::vector<std::string>{"link"}));
	EXPECT_TRUE(fixture::texts(f.run("path change-extension no")).empty()) << "an extension";
	EXPECT_EQ(fixture::texts(f.run("path change-extension mp3 no")),
	          (std::vector<std::string>{"notes.md"}));
}

TEST(UiCompleteProviders, LeshperOffersFilesOnlyWhereItTakesOne) {
	fixture f;
	EXPECT_EQ(fixture::texts(f.run("leshper lua check no")), (std::vector<std::string>{"notes.md"}));
	EXPECT_EQ(fixture::texts(f.run("leshper import atuin no")), (std::vector<std::string>{"notes.md"}));
	EXPECT_EQ(fixture::texts(f.run("leshper convert no")), (std::vector<std::string>{"notes.md"}));
	EXPECT_EQ(fixture::texts(f.run("leshper convert -")), (std::vector<std::string>{"--stdout", "-o"}));
	EXPECT_TRUE(fixture::texts(f.run("leshper convert -o no")).empty()) << "a directory";
	EXPECT_EQ(fixture::texts(f.run("leshper lua types -")), (std::vector<std::string>{"--luarc"}));
	for (const char* line : {"leshper lua check notes.md ", "leshper lua reload ", "leshper lua types ",
	                         "leshper accept-line ", "leshper nosuch "})
		EXPECT_TRUE(fixture::texts(f.run(line)).empty()) << line;
}

// #519: the alias packs, each with what it is for, and one of them.
TEST(UiCompleteProviders, LeshperPluginsOffersThePacks) {
	fixture f;
	EXPECT_EQ(fixture::texts(f.run("leshper plugins ")),
	          (std::vector<std::string>{"brew", "colored-man-pages", "copybuffer", "dirhistory", "docker",
	                                    "docker-compose", "git", "kubectl", "npm", "sudo"}));
	EXPECT_EQ(fixture::texts(f.run("leshper plugins docker-")), (std::vector<std::string>{"docker-compose"}));
	EXPECT_NE(fixture::description_of(f.run("leshper plugins g"), "git").find("gst"), std::string::npos);
	EXPECT_TRUE(fixture::texts(f.run("leshper plugins git ")).empty());
}

// #514: the shipped themes and the user's files, from the folder the shell's
// variables name.
TEST(UiCompleteProviders, LeshperPromptOffersTheThemes) {
	fixture f;
	const std::vector<std::string> shipped{"avit", "bira", "candy", "lesh", "robbyrussell", "ys"};
	EXPECT_EQ(fixture::texts(f.run("leshper prompt ")), shipped);
	EXPECT_EQ(fixture::texts(f.run("leshper prompt ro")), (std::vector<std::string>{"robbyrussell"}));
	EXPECT_TRUE(fixture::texts(f.run("leshper prompt lesh ")).empty());

	const lesh::testing::temp_path home;
	for (const char* folder : {".config/lesh/prompts", "xdg/lesh/prompts"})
		std::filesystem::create_directories(home.file(folder));
	std::ofstream{home.file(".config/lesh/prompts/mine.lua")} << "return ''";
	std::ofstream{home.file(".config/lesh/prompts/ys.lua")} << "return ''";
	std::ofstream{home.file("xdg/lesh/prompts/other.lua")} << "return ''";
	f.shell.set("HOME", home.dir());
	const completion_result own = f.run("leshper prompt ");
	EXPECT_EQ(fixture::texts(own),
	          (std::vector<std::string>{"avit", "bira", "candy", "lesh", "mine", "robbyrussell", "ys"}));
	EXPECT_EQ(fixture::description_of(own, "ys"), "your own");
	f.shell.set("XDG_CONFIG_HOME", home.file("xdg"));
	EXPECT_EQ(fixture::texts(f.run("leshper prompt o")), (std::vector<std::string>{"other"}));
	f.shell.set("XDG_CONFIG_HOME", "relative");
	EXPECT_EQ(fixture::texts(f.run("leshper prompt m")), (std::vector<std::string>{"mine"}));
}

TEST(UiCompleteProviders, KillOffersSignalsWithDescriptionsAndJobs) {
	fixture f;
	const completion_result signals = f.run("kill -TE");
	EXPECT_EQ(fixture::texts(signals), (std::vector<std::string>{"-TERM"}));
	EXPECT_EQ(fixture::description_of(signals, "-TERM"), "terminate");
	ASSERT_FALSE(signals.candidates.empty());
	EXPECT_EQ(signals.candidates[0].origin, static_cast<std::uint8_t>(pager_origin::option));
	EXPECT_EQ(fixture::texts(f.run("kill -s HU")), (std::vector<std::string>{"HUP"}));

	f.shell.define(name_domain::job, {{"4242", "background job"}});
	const completion_result jobs = f.run("kill ");
	EXPECT_EQ(fixture::texts(jobs), (std::vector<std::string>{"4242"}));
	EXPECT_EQ(fixture::description_of(jobs, "4242"), "background job");
	for (const char* line : {"fg ", "bg ", "wait ", "disown ", "jobs "})
		EXPECT_EQ(fixture::texts(f.run(line)), (std::vector<std::string>{"4242"})) << line;
}

TEST(UiCompleteProviders, TheShellsTablesWithTheirValues) {
	fixture f;
	f.shell.define(name_domain::variable, {{"HOME", "/home/u"}, {"HISTFILE", "/h"}, {"PATH", "/bin"}});
	f.shell.define(name_domain::alias, {{"ll", "ls -l"}});
	f.shell.define(name_domain::function, {{"greet", ""}});
	f.shell.define(name_domain::option, {{"autocd", "off"}, {"autopushd", "on"}});

	const completion_result variables = f.run("unset H");
	EXPECT_EQ(fixture::texts(variables), (std::vector<std::string>{"HISTFILE", "HOME"}));
	EXPECT_EQ(fixture::description_of(variables, "HOME"), "/home/u");
	ASSERT_FALSE(variables.candidates.empty());
	EXPECT_EQ(variables.candidates[0].origin, static_cast<std::uint8_t>(pager_origin::variable));
	for (const char* line : {"export H", "typeset H", "local H", "readonly H"})
		EXPECT_EQ(fixture::texts(f.run(line)).size(), 2u) << line;
	// `export NAME=va<Tab>` is a value, which the table passes on: no names.
	EXPECT_EQ(f.run("export HOME=/h").source, provider_source::none);

	const completion_result aliases = f.run("unalias l");
	EXPECT_EQ(fixture::texts(aliases), (std::vector<std::string>{"ll"}));
	EXPECT_EQ(fixture::description_of(aliases, "ll"), "ls -l");
	EXPECT_EQ(fixture::texts(f.run("unfunction g")), (std::vector<std::string>{"greet"}));
	EXPECT_EQ(fixture::texts(f.run("functions g")), (std::vector<std::string>{"greet"}));
	const completion_result options = f.run("setopt autop");
	EXPECT_EQ(fixture::texts(options), (std::vector<std::string>{"autopushd"}));
	EXPECT_EQ(fixture::description_of(options, "autopushd"), "on");
	EXPECT_EQ(fixture::texts(f.run("unsetopt autoc")), (std::vector<std::string>{"autocd"}));
}

TEST(UiCompleteProviders, BindkeyAndZleOfferWidgetsAndKeymaps) {
	fixture f;
	// A state's own registry: its actions, and the keymaps it owns.
	state s;
	registry& editor = context_of(s).actions();
	f.providers.set_editor_registry(&editor);
	const std::vector<std::string> widgets = fixture::texts(f.run("zle complete_w"));
	EXPECT_TRUE(contains(widgets, "complete_word")) << widgets.size();
	// `bindkey KEY WIDGET`: nothing for the key, widgets after it.
	EXPECT_TRUE(fixture::texts(f.run("bindkey ")).empty());
	EXPECT_TRUE(contains(fixture::texts(f.run("bindkey '^I' complete_w")), "complete_word"));
	EXPECT_TRUE(contains(fixture::texts(f.run("bindkey -M ema")), "emacs"));
}

TEST(UiCompleteProviders, WrappersCompleteACommandThenDelegate) {
	fixture f;
	f.shell.set("PATH", "/bin");
	f.directories.file("/bin", "git", true);
	f.directories.file("/bin", "gzip", true);
	EXPECT_EQ(fixture::texts(f.run("sudo g")), (std::vector<std::string>{"git", "gzip"}));
	EXPECT_EQ(fixture::texts(f.run("sudo -u root g")), (std::vector<std::string>{"git", "gzip"}));
	// Only what they can run (#407): a builtin, a function and an alias are the
	// shell's own.
	f.shell.define(name_domain::builtin, {{"getopts", ""}});
	f.shell.define(name_domain::function, {{"greet", ""}});
	f.shell.define(name_domain::alias, {{"gst", ""}});
	for (const char* line : {"sudo g", "doas g", "env A=1 g", "sudo A=1 g", "nohup g", "xargs g"})
		EXPECT_EQ(fixture::texts(f.run(line)), (std::vector<std::string>{"git", "gzip"})) << line;
	EXPECT_EQ(fixture::texts(f.run("time g")).size(), 5u);
	for (const name_domain table : {name_domain::builtin, name_domain::function, name_domain::alias})
		f.shell.define(table, {});
	// An alias behind `sudo` stands for itself, as in zsh; in front of it it does not.
	f.shell.named.regular = {{"root", "sudo -u root"}, {"g", "git"}};
	EXPECT_EQ(fixture::texts(f.run("root git chec")), (std::vector<std::string>{"checkout"}));
	EXPECT_EQ(fixture::texts(f.run("g chec")), (std::vector<std::string>{"checkout"}));
	f.shell.named.regular.clear();
	const completion_result delegated = f.run("sudo -u root git chec");
	EXPECT_EQ(fixture::texts(delegated), (std::vector<std::string>{"checkout"}));
	EXPECT_EQ(fixture::description_of(delegated, "checkout"), "switch branches or restore files");
	EXPECT_EQ(fixture::texts(f.run("env FOO=1 kill -TE")), (std::vector<std::string>{"-TERM"}));
	EXPECT_EQ(fixture::texts(f.run("nice -n 5 cd al")), (std::vector<std::string>{"alpha"}));
	EXPECT_EQ(fixture::texts(f.run("time cd al")), (std::vector<std::string>{"alpha"}));
	// A command nobody provides for, wrapped: its files.
	EXPECT_EQ(fixture::texts(f.run("sudo gzip no")), (std::vector<std::string>{"notes.md"}));
	for (const char* line : {"which g", "man g", "command g", "exec g"})
		EXPECT_EQ(fixture::texts(f.run(line)), (std::vector<std::string>{"git", "gzip"})) << line;
}

TEST(UiCompleteProviders, SshAndScpOfferHostsFromTheConfigAndKnownHosts) {
	lesh::testing::temp_path home;
	std::filesystem::create_directories(home.file(".ssh"));
	{
		std::ofstream config{home.file(".ssh/config")};
		config << "Host alpha beta\n  HostName 10.0.0.9\nhost *.internal\nHost=gamma\n";
		std::ofstream known{home.file(".ssh/known_hosts")};
		known << "delta,10.0.0.1 ssh-ed25519 AAAA\n[epsilon]:2222 ssh-rsa BBBB\n"
		         "|1|hashed= ssh-rsa CCCC\n@cert-authority zeta ssh-rsa DDDD\n";
	}
	fixture f;
	f.shell.set("HOME", home.dir());
	const completion_result hosts = f.run("ssh ");
	EXPECT_EQ(fixture::texts(hosts), (std::vector<std::string>{"10.0.0.1", "alpha", "beta", "delta",
	                                                           "epsilon", "gamma", "zeta"}));
	EXPECT_EQ(fixture::description_of(hosts, "alpha"), "10.0.0.9");
	EXPECT_EQ(fixture::description_of(hosts, "gamma"), "host");
	EXPECT_EQ(fixture::texts(f.run("ssh me@al")), (std::vector<std::string>{"me@alpha"}));
	// scp: `host:` and the local files beside it.
	const std::vector<std::string> copies = fixture::texts(f.run("scp al"));
	EXPECT_EQ(copies, (std::vector<std::string>{"alpha", "alpha.txt", "alpha:"}));
	EXPECT_TRUE(fixture::texts(f.run("scp alpha:/e")).empty()) << "a remote path is the remote's";
	EXPECT_EQ(fixture::texts(f.run("scp notes.md me@al")), (std::vector<std::string>{"me@alpha:"}));
	EXPECT_EQ(fixture::texts(f.run("sudo ssh -p 22 me@")).size(), 7u);
}

TEST(UiCompleteProviders, GitOffersSubcommandsBranchesAndRemotes) {
	lesh::testing::temp_path repo;
	std::filesystem::create_directories(repo.file(".git/refs/heads/feature"));
	std::filesystem::create_directories(repo.file(".git/refs/remotes/origin"));
	std::filesystem::create_directories(repo.file("sub/dir"));
	std::ofstream{repo.file(".git/refs/heads/main")} << "0\n";
	std::ofstream{repo.file(".git/refs/heads/feature/x")} << "0\n";
	std::ofstream{repo.file(".git/refs/remotes/origin/main")} << "0\n";
	std::ofstream{repo.file(".git/refs/remotes/origin/HEAD")} << "ref: x\n";
	std::ofstream{repo.file(".git/packed-refs")}
		<< "# pack-refs with: peeled\n1111 refs/heads/old\n2222 refs/tags/v1\n^3333\n";
	std::ofstream{repo.file(".git/config")}
		<< "[core]\n\tbare = false\n[remote \"origin\"]\n\turl = x\n[remote \"fork\"]\n";

	fixture f;
	f.shell.set("PWD", repo.file("sub/dir"));
	const completion_result subcommands = f.run("git ch");
	EXPECT_EQ(fixture::texts(subcommands), (std::vector<std::string>{"checkout", "cherry-pick"}));
	EXPECT_EQ(fixture::description_of(subcommands, "cherry-pick"),
	          "apply commits from elsewhere");
	const completion_result branches = f.run("git switch ");
	EXPECT_EQ(fixture::texts(branches),
	          (std::vector<std::string>{"feature/x", "main", "old"}))
		<< "`origin/main` is there already, as `main`";
	EXPECT_EQ(fixture::texts(f.run("git merge ")),
	          (std::vector<std::string>{"feature/x", "main", "old", "origin/main", "v1"}));
	ASSERT_FALSE(branches.candidates.empty());
	EXPECT_EQ(branches.candidates[0].origin, static_cast<std::uint8_t>(pager_origin::branch));
	// A branch with a slash replaces only what follows the slash.
	EXPECT_EQ(fixture::texts(f.run("git switch feature/")), (std::vector<std::string>{"x"}));
	EXPECT_EQ(fixture::texts(f.run("git push ")), (std::vector<std::string>{"fork", "origin"}));
	EXPECT_EQ(fixture::texts(f.run("git push origin ma")), (std::vector<std::string>{"main"}));
	EXPECT_EQ(fixture::texts(f.run("git push origin v")), (std::vector<std::string>{"v1"})) << "a tag";
	EXPECT_EQ(fixture::texts(f.run("git merge v")), (std::vector<std::string>{"v1"}));
	EXPECT_EQ(fixture::texts(f.run("git -C . sw")), (std::vector<std::string>{"switch"}));
	// Outside a repository: the subcommands still, and no branches.
	f.shell.set("PWD", "/");
	EXPECT_TRUE(fixture::texts(f.run("git branch ")).empty());
}

// ---------------------------------------------------------------------------
// fish's files
// ---------------------------------------------------------------------------

TEST(UiCompleteFish, TheReaderKeepsWhatNeedsNoFishAndCountsTheRest) {
	std::ifstream in{fixtures() + "/mytool.fish"};
	const std::string source{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
	fish_spec spec;
	parse_fish_completions("mytool", source, spec);
	EXPECT_EQ(spec.lines, 13u);
	EXPECT_EQ(spec.unsupported, 4u) << "the condition, two expansions, another command";
	std::vector<std::string> longs;
	for (const fish_spec::option& one : spec.options)
		longs.emplace_back(spec.view(one.long_name));
	EXPECT_EQ(longs, (std::vector<std::string>{"help", "verbose", "", "color", "output", "level",
	                                           "dry-run", "profile"}));
	EXPECT_EQ(spec.view(spec.options[0].short_name), "h");
	EXPECT_EQ(spec.view(spec.options[0].description), "Print help");
	EXPECT_EQ(spec.view(spec.options[2].old_name), "fast");
	EXPECT_TRUE(spec.options[3].takes_value);
	EXPECT_TRUE(spec.options[3].no_files);
	EXPECT_TRUE(spec.options[4].takes_value);
	EXPECT_FALSE(spec.options[4].no_files);
	EXPECT_TRUE(spec.no_files);
	std::vector<std::string> operands;
	for (const fish_spec::argument& one : spec.arguments)
		if (one.option < 0)
			operands.push_back(std::string{spec.view(one.label)} + "=" + std::string{spec.view(one.description)});
	EXPECT_EQ(operands, (std::vector<std::string>{"start=Start the service", "stop=Stop it",
	                                              "status=Show the state"}));
}

TEST(UiCompleteFish, OptionsValuesAndOperandsWithDescriptions) {
	fixture f;
	const completion_result longs = f.run("mytool --co");
	EXPECT_EQ(fixture::texts(longs), (std::vector<std::string>{"--color"}));
	EXPECT_EQ(fixture::description_of(longs, "--color"), "When to colour");
	EXPECT_EQ(longs.source, provider_source::fish);
	EXPECT_EQ(fixture::texts(f.run("mytool -")).size(), 11u)
		<< "7 long, 3 short, 1 old";
	EXPECT_EQ(fixture::texts(f.run("mytool -fa")), (std::vector<std::string>{"-fast"}));
	EXPECT_EQ(fixture::texts(f.run("mytool --color ")),
	          (std::vector<std::string>{"always", "auto", "never"}));
	EXPECT_EQ(fixture::texts(f.run("mytool --level ")), (std::vector<std::string>{"1", "2", "3"}));
	// `-r` without `-x`: the option's value is a file.
	EXPECT_EQ(fixture::texts(f.run("mytool -o no")), (std::vector<std::string>{"notes.md"}));
	// The operands, and no files: the spec said `-f`.
	const completion_result operands = f.run("mytool st");
	EXPECT_EQ(fixture::texts(operands), (std::vector<std::string>{"start", "status", "stop"}));
	EXPECT_EQ(fixture::description_of(operands, "stop"), "Stop it");
}

TEST(UiCompleteFish, AFileWhoseEveryLineNeedsFishPassesTheQuestionOn) {
	fixture f;
	EXPECT_EQ(fixture::texts(f.run("onlycond al")), (std::vector<std::string>{"alpha", "alpha.txt"}));
	EXPECT_EQ(f.run("onlycond al").source, provider_source::none);
}

TEST(UiCompleteFish, ASpecIsParsedOncePerCommandAndAMissIsRemembered) {
	fixture f;
	fish_completions& fish = *f.providers.fish();
	(void)f.run("mytool --co");
	(void)f.run("mytool --he");
	(void)f.run("mytool ");
	EXPECT_EQ(fish.parses(), 1u);
	(void)f.run("nosuchtool a");
	(void)f.run("nosuchtool b");
	EXPECT_EQ(fish.parses(), 1u);
}

TEST(UiCompleteFish, AChangedDirectoryIsSeenAtTheNextCommandBoundary) {
	lesh::testing::temp_path dir;
	fixture f{{dir.dir()}};
	EXPECT_EQ(f.run("latecomer x").source, provider_source::none);
	// The watch is opened on the first look; the directory changes after it.
	std::ofstream{dir.file("latecomer.fish")} << "complete -c latecomer -f -a 'xray'\n";
	EXPECT_EQ(f.run("latecomer x").source, provider_source::none) << "a miss is remembered";
	f.providers.command_boundary();
	EXPECT_EQ(fixture::texts(f.run("latecomer x")), (std::vector<std::string>{"xray"}));
}

// ---------------------------------------------------------------------------
// Priority
// ---------------------------------------------------------------------------

namespace {

// A user provider that offers one fixed word, or passes.
struct fixed_user {
	std::string word;
	bool answer = true;
	int calls = 0;

	static bool call(void* call, void* self_) {
		auto& self = *static_cast<fixed_user*>(self_);
		++self.calls;
		if (!self.answer)
			return false;
		static_cast<provider_call*>(call)->sink->add(self.word, pager_kind::word, "from the user");
		return true;
	}
};

} // namespace

TEST(UiCompleteProviderPriority, UserThenCoreThenFishThenTheFallback) {
	fixture f;
	// The core answers `kill`, though a fish file exists for it.
	EXPECT_FALSE(contains(fixture::texts(f.run("kill --fr")), "--from-fish"));
	EXPECT_EQ(f.run("kill -TE").source, provider_source::core);

	// A user provider outranks the core...
	fixed_user mine{"alphabet"};
	f.providers.set_user("cd", &fixed_user::call, &mine);
	const completion_result user = f.run("cd al");
	EXPECT_EQ(fixture::texts(user), (std::vector<std::string>{"alphabet"}));
	EXPECT_EQ(user.source, provider_source::user);
	EXPECT_EQ(fixture::description_of(user, "alphabet"), "from the user");
	// ...and passing hands the question back to it.
	mine.answer = false;
	EXPECT_EQ(fixture::texts(f.run("cd al")), (std::vector<std::string>{"alpha"}));
	f.providers.set_user("cd", nullptr, nullptr);
	EXPECT_FALSE(f.providers.has_user("cd"));

	// The fallback answers a command nobody else does, and never one fish does.
	fixed_user fallback{"anything"};
	f.providers.set_user("*", &fixed_user::call, &fallback);
	const completion_result last = f.run("unknowntool a");
	EXPECT_EQ(fixture::texts(last), (std::vector<std::string>{"anything"}));
	EXPECT_EQ(last.source, provider_source::fallback);
	EXPECT_EQ(f.run("mytool st").source, provider_source::fish);
	EXPECT_EQ(fallback.calls, 1);
}

TEST(UiCompleteProviderPriority, ACommandWithNoProviderGetsThePathsItAlwaysGot) {
	fixture f{{}};
	const completion_result result = f.run("ls al");
	EXPECT_EQ(fixture::texts(result), (std::vector<std::string>{"alpha", "alpha.txt"}));
	EXPECT_EQ(result.source, provider_source::none);
	EXPECT_TRUE(result.descriptions.empty());
	// And a redirection's target is a file whatever the command.
	EXPECT_EQ(fixture::texts(f.run("cd > al")), (std::vector<std::string>{"alpha", "alpha.txt"}));
}

// ---------------------------------------------------------------------------
// A command that is an alias (#456)
// ---------------------------------------------------------------------------

// What each line offers is what the line it stands for offers, for Tab and for
// the popup that opens on its own; the span replaced is the one that was typed.
TEST(UiCompleteAlias, OffersWhatTheLineItStandsForWould) {
	fixture f;
	f.shell.named.regular = {
		{"g", "git"}, {"gg", "g"}, {"gc", "git checkout"}, {"kill", "kill -9"}, {"l", "ls -G"},
		{"both", "cd / && git"}, {"loop", "while true; do"}, {"plus", "sudo "}, {"k", "kill"},
		{"tool", "mytool"}, {"quoted", "'git'"}, {"env1", "A=1 git"}, {"c", "cd"}, {"to", "ls >"},
	};
	const std::pair<const char*, const char*> kSame[] = {
		{"g checko", "git checko"},
		{"gg checko", "git checko"},
		{"g remote re", "git remote re"},
		{"both checko", "git checko"},
		{"A=1 g checko", "A=1 git checko"},
		{"plus g checko", "sudo git checko"},
		{"loop g checko", "while true; do git checko"},
		{"quoted checko", "git checko"},
		{"env1 checko", "git checko"},
		{"echo $(g checko", "echo $(git checko"},
		{"if g checko", "if git checko"},
		{"k -S", "kill -S"},
		{"kill -S", "command kill -9 -S"},
		{"tool st", "mytool st"},
		{"c al", "cd al"},
		{"l al", "ls al"},
		{"to al", "ls > al"},
	};
	for (const auto& [typed, meant] : kSame) {
		const completion_result want = f.run(meant);
		ASSERT_FALSE(want.candidates.empty()) << meant;
		for (const bool pause : {false, true}) {
			const completion_result got = f.run(typed, nullptr, pause);
			EXPECT_EQ(fixture::texts(got), fixture::texts(want)) << typed;
			EXPECT_EQ(got.replace_to, std::string_view{typed}.size());
			EXPECT_EQ(got.replace_to - got.replace_from, want.replace_to - want.replace_from) << typed;
		}
	}
	// A word that is not the alias: quoted, or an argument.
	EXPECT_EQ(f.run("\\g checko").source, provider_source::none);
	EXPECT_EQ(f.run("sudo g checko").candidates.size(), 0u);
}

TEST(UiCompleteAlias, OneThatEndsInASeparatorLeavesACommandToType) {
	fixture f{{}};
	f.shell.named.regular = {{"p", "echo hi;"}, {"q", "ls |"}};
	f.shell.define(name_domain::builtin, {{"alpaca", ""}, {"echo", ""}});
	EXPECT_EQ(fixture::texts(f.run("p al")), (std::vector<std::string>{"alpaca"}));
	EXPECT_EQ(fixture::texts(f.run("q al")), (std::vector<std::string>{"alpaca"}));
	EXPECT_EQ(fixture::texts(f.run("p x al")), (std::vector<std::string>{"alpha", "alpha.txt"}));
}

TEST(UiCompleteAlias, AGlobalOneCountsAnywhere) {
	fixture f;
	f.shell.named.global = {{"G", "| git"}};
	EXPECT_EQ(fixture::texts(f.run("echo G checko")), fixture::texts(f.run("git checko")));
	EXPECT_EQ(fixture::texts(f.run("git checko")), (std::vector<std::string>{"checkout"}));
}

TEST(UiCompleteAlias, AProviderRegisteredForItsOwnNameWins) {
	fixture f;
	f.shell.named.regular = {{"g", "git"}};
	f.providers.set_user("g",
	                     [](void* call, void*) {
		                     static_cast<provider_call*>(call)->sink->add("own");
		                     return true;
	                     },
	                     nullptr);
	EXPECT_EQ(fixture::texts(f.run("g o")), (std::vector<std::string>{"own"}));
	f.providers.set_user("g", nullptr, nullptr);
	EXPECT_EQ(fixture::texts(f.run("g checko")), (std::vector<std::string>{"checkout"}));
}

// ---------------------------------------------------------------------------
// Descriptions reach the pager and the popup's rows
// ---------------------------------------------------------------------------

namespace {

struct editor_fixture {
	fixture f;
	registry reg;
	loop_harness loop{reg};
	editor_host host{&f.shell, &f.completer};

	editor_fixture() {
		register_builtin_actions(reg);
		register_pager_actions(reg);
		reg.host = &host;
		reg.completion.menu = complete_menu::popup;
	}

	state tab(std::string_view text) {
		state s;
		s.buffer.replace(s.buffer.begin_position(), s.buffer.begin_position(), text);
		s.cursor = s.buffer.end_position();
		s.gen.bump();
		s.columns = 60;
		s.rows = 20;
		EXPECT_EQ(loop.invoke(s, "complete_word", invocation{}).status, LESH_OK);
		return s;
	}
};

std::string screen_text(const state& s) {
	cluster_pool pool;
	layout made;
	layout_input in = input_for(s, "$ ");
	lay_out(pool, in, made);
	std::string out;
	for (std::uint16_t row = 0; row < made.screen.rows(); ++row) {
		for (std::uint16_t column = 0; column < made.screen.columns(); ++column) {
			const cell& one = made.screen.at(row, column);
			if (!one.glyph.is_continuation())
				out.append(pool.cluster_of(one.glyph));
		}
		out.push_back('\n');
	}
	return out;
}

} // namespace

TEST(UiCompleteProviderDescriptions, TheyReachThePagerAndThePopupsDetailColumn) {
	editor_fixture e;
	const state s = e.tab("kill -S");
	ASSERT_TRUE(s.pager.open);
	ASSERT_EQ(s.pager.candidates.size(), 3u);
	const pager_candidate& segv = s.pager.candidates[0];
	EXPECT_EQ(std::string_view(segv.text), "-SEGV");
	EXPECT_EQ(std::string_view(s.pager.descriptions).substr(segv.description_at(), segv.description_length()),
	          "segmentation fault");
	const std::string screen = screen_text(s);
	EXPECT_NE(screen.find("segmentation fault"), std::string::npos) << screen;
	EXPECT_NE(screen.find("stop, cannot be caught"), std::string::npos) << screen;
}

TEST(UiCompleteProviderDescriptions, ATrioAnswerCarriesNone) {
	editor_fixture e;
	const state s = e.tab("ls ");
	ASSERT_TRUE(s.pager.open);
	EXPECT_TRUE(s.pager.descriptions.empty());
	for (const pager_candidate& one : s.pager.candidates)
		EXPECT_EQ(one.description, 0u);
}

TEST(UiCompleteOnAPause, TextIsNotCompletedAndEverythingElseIs) {
	fixture f;
	EXPECT_EQ(fixture::texts(f.pause("ls al")), fixture::texts(f.run("ls al")));
	EXPECT_FALSE(f.pause("ls al").candidates.empty());
	for (const std::string_view line : {"ls \"al", "ls 'al", "ls \"$HO", "ls # al", "cat <<E\nls al"}) {
		EXPECT_TRUE(f.pause(line).candidates.empty()) << line;
	}
	EXPECT_FALSE(f.run("ls \"al").candidates.empty()) << "Tab still does";
	EXPECT_FALSE(f.pause("echo \"a\"; ls al").candidates.empty());
}

TEST(UiCompletionProviders, APauseOnAnEventOfTheHistorysOpensNothing) {
	// #512: Enter replaces the `!`, and files whose name holds one are no answer to it.
	fixture f;
	f.directories.file("", "alpha!x");
	EXPECT_FALSE(f.pause("ls alpha!").candidates.empty());
	f.shell.expands_history = true;
	for (const char* line : {"ls alpha!", "ls !", "ls !$", "!", "!!"})
		EXPECT_TRUE(f.pause(line).candidates.empty()) << line;
	EXPECT_FALSE(f.run("ls alpha!").candidates.empty()) << "Tab still asks";
	EXPECT_FALSE(f.pause("ls alpha\\!").candidates.empty()) << "that one is a character";
	EXPECT_FALSE(f.pause("ls !$ al").candidates.empty()) << "another word";
	EXPECT_FALSE(f.pause("ls $(kill $!) al").candidates.empty()) << "a parameter";
}

TEST(HistoryExpansion, TheMarkOfADollarBangIsNoEvent) {
	// #513: what one line may hold, asked by the shell, the highlighter and the popup.
	const auto may = [](std::string_view line) { return lesh::runtime::may_expand_history(line, {}); };
	for (const char* line : {"kill $!", "(kill $!)", "x $!|cat", "x $!&", "x $!<f", "x $!>f", "x $!.", "[ $!]",
	                         "{ $!}", "x $!; y", "\"$!\"", "x $!-", "x $!-a", "x $!/a", "$!) $!|"})
		EXPECT_FALSE(may(line)) << line;
	for (const char* line : {"$!!", "$!foo", "$!2", "$!$", "$!?a?", "$!#", "$!{a}", "$!-2", "$!*", "$!^", "$!:1",
	                         "$!%", "$!_", "\\$!)", "$!) !!", "!)"})
		EXPECT_TRUE(may(line)) << line;
	EXPECT_FALSE(lesh::runtime::may_expand_history("x $!)", {.bang = '@'}));
	EXPECT_FALSE(lesh::runtime::may_expand_history("x $@)", {.bang = '@'}));
}

// ---------------------------------------------------------------------------
// lesh.complete.provider
// ---------------------------------------------------------------------------

namespace {

class lua_providers : public ::testing::Test {
protected:
	lesh::testing::temp_path dir;
	lesh::tl::buffer_pool pool{1024 * 64};
	lesh::runtime::shell_state shell;
	lesh::runtime::tree_walking_executor executor{pool, shell};
	fixture f;
	lesh::lua::complete_abi abi = make_complete_abi(f.providers);
	lesh::lua::runtime lua{shell, executor,
	                       lesh::lua::locations{dir.file("config/lesh"), dir.file("cache/luac")}};

	void SetUp() override {
		lua.set_reporting(false);
		lua.attach_completion(&abi);
	}

	bool run(std::string_view code) { return lua.run_string(code, "t"); }
};

} // namespace

using LuaCompleteProvider = lua_providers;

TEST_F(LuaCompleteProvider, AFunctionAnswersWithLabelsDescriptionsAndKinds) {
	ASSERT_TRUE(run(R"(
		lesh.complete.provider("deploy", function(ctx)
			seen = ctx.command .. ":" .. ctx.current .. ":" .. ctx.prefix .. ":" .. ctx.context
				.. ":" .. #ctx.words
			return { "staging", { "production", "the real one" }, { label = "--dry", kind = "option" } }
		end)
	)")) << lua.last_error();
	const completion_result result = f.run("deploy pr");
	EXPECT_EQ(fixture::texts(result), (std::vector<std::string>{"production"}));
	EXPECT_EQ(fixture::description_of(result, "production"), "the real one");
	EXPECT_EQ(result.source, provider_source::user);
	ASSERT_TRUE(run("assert(seen == 'deploy:2:pr:argument:2', seen)")) << lua.last_error();
	const completion_result option = f.run("deploy --d");
	ASSERT_EQ(option.candidates.size(), 1u);
	EXPECT_EQ(option.candidates[0].origin, static_cast<std::uint8_t>(pager_origin::option));
}

TEST_F(LuaCompleteProvider, ATableIsTheDeclarativeForm) {
	ASSERT_TRUE(run(R"(
		lesh.complete.provider("mytask", {
			options = { ["--force"] = "overwrite", { "-v", "verbose" }, "--quiet" },
			args = { "build", { "test", "run the tests" } },
		})
		lesh.complete.provider("mydirs", { args = "dirs" })
	)")) << lua.last_error();
	const completion_result options = f.run("mytask --");
	EXPECT_EQ(fixture::texts(options), (std::vector<std::string>{"--force", "--quiet"}));
	EXPECT_EQ(fixture::description_of(options, "--force"), "overwrite");
	EXPECT_EQ(fixture::texts(f.run("mytask -v")), (std::vector<std::string>{"-v"}));
	EXPECT_EQ(fixture::description_of(f.run("mytask t"), "test"), "run the tests");
	EXPECT_EQ(fixture::texts(f.run("mydirs al")), (std::vector<std::string>{"alpha"}));
}

TEST_F(LuaCompleteProvider, AnAliasAsksTheProviderOfWhatItStandsFor) {
	f.shell.named.regular = {{"d", "deploy --to prod"}};
	ASSERT_TRUE(run(R"(lesh.complete.provider("deploy", function(ctx)
		return { table.concat(ctx.words, "+") }
	end))")) << lua.last_error();
	EXPECT_EQ(fixture::texts(f.run("d ")), (std::vector<std::string>{"deploy+--to+prod+"}));
	EXPECT_EQ(fixture::texts(f.run("d ")), fixture::texts(f.run("deploy --to prod ")));
}

TEST_F(LuaCompleteProvider, NilPassesAndTheHandleClosesIt) {
	ASSERT_TRUE(run(R"(
		h = lesh.complete.provider("cd", function(ctx)
			if ctx.prefix == "x" then return { "xylophone", files = true } end
			return nil
		end)
	)")) << lua.last_error();
	EXPECT_EQ(fixture::texts(f.run("cd al")), (std::vector<std::string>{"alpha"})) << "the core's";
	EXPECT_EQ(fixture::texts(f.run("cd x")), (std::vector<std::string>{"xylophone"}));
	ASSERT_TRUE(run("assert(h:alive()); h:close(); assert(not h:alive())")) << lua.last_error();
	EXPECT_FALSE(f.providers.has_user("cd"));
	EXPECT_TRUE(fixture::texts(f.run("cd x")).empty());
}

TEST_F(LuaCompleteProvider, ARegistrationAgainReplacesTheFirstAndItsHandle) {
	ASSERT_TRUE(run(R"(
		a = lesh.complete.provider("tool", { args = { "one" } })
		b = lesh.complete.provider("tool", { args = { "two" } })
		assert(not a:alive() and b:alive())
		a:close()
	)")) << lua.last_error();
	EXPECT_EQ(fixture::texts(f.run("tool ")), (std::vector<std::string>{"two"}));
}

TEST_F(LuaCompleteProvider, AProviderMayNotForkAndAnErrorPasses) {
	ASSERT_TRUE(run(R"(
		lesh.complete.provider("forky", function() lesh.run({ "true" }) return { "never" } end)
		lesh.complete.provider("*", function(ctx) return { "fallback-" .. ctx.command } end)
	)")) << lua.last_error();
	::testing::internal::CaptureStderr();
	const completion_result result = f.run("forky ");
	const std::string said = ::testing::internal::GetCapturedStderr();
	EXPECT_NE(said.find("not available"), std::string::npos) << said;
	EXPECT_EQ(fixture::texts(result), (std::vector<std::string>{"fallback-forky"}));
	EXPECT_EQ(result.source, provider_source::fallback);
	// Reported once.
	::testing::internal::CaptureStderr();
	(void)f.run("forky ");
	EXPECT_TRUE(::testing::internal::GetCapturedStderr().empty());
}

TEST_F(LuaCompleteProvider, APauseStopsASlowFunctionAndLeavesItsWordsToTab) {
	ASSERT_TRUE(run(R"(
		spin, calls, finished = true, 0, 0
		lesh.complete.provider("slow", function()
			calls = calls + 1
			local until_ = os.clock() + (spin and 0.2 or 0)
			while os.clock() < until_ do end
			finished = finished + 1
			return { "alone" }
		end)
		lesh.complete.provider("quick", function() return { "alone" } end)
	)")) << lua.last_error();
	EXPECT_EQ(fixture::texts(f.pause("quick al")), (std::vector<std::string>{"alone"}));

	::testing::internal::CaptureStderr();
	const completion_result stopped = f.pause("slow al");
	EXPECT_TRUE(::testing::internal::GetCapturedStderr().empty()) << "a budget is not an error";
	EXPECT_TRUE(stopped.candidates.empty()) << "and not the files either";
	ASSERT_TRUE(run("assert(finished == 0, finished)")) << "it ran to its end";
	EXPECT_TRUE(f.pause("slow al").candidates.empty());
	ASSERT_TRUE(run("assert(calls == 1, calls)")) << "asked again on the next pause";

	// Tab runs it to its end, and once it is quick the pause may ask again.
	EXPECT_EQ(fixture::texts(f.run("slow al")), (std::vector<std::string>{"alone"}));
	EXPECT_TRUE(f.pause("slow al").candidates.empty());
	ASSERT_TRUE(run("spin = false"));
	EXPECT_EQ(fixture::texts(f.run("slow al")), (std::vector<std::string>{"alone"}));
	EXPECT_EQ(fixture::texts(f.pause("slow al")), (std::vector<std::string>{"alone"}));
}

TEST_F(LuaCompleteProvider, MistakesRaiseAtTheUsersLine) {
	EXPECT_FALSE(run("lesh.complete.provider('a/b', function() end)"));
	EXPECT_NE(lua.last_error().find("not a command name"), std::string::npos) << lua.last_error();
	EXPECT_FALSE(run("lesh.complete.provider('t', 42)"));
	EXPECT_NE(lua.last_error().find("expected a function or a table"), std::string::npos);
	EXPECT_FALSE(run("lesh.complete.provider('t', { argz = {} })"));
	EXPECT_NE(lua.last_error().find("unknown field 'argz'"), std::string::npos) << lua.last_error();
	EXPECT_FALSE(run("lesh.complete.provider('t', { args = 'filez' })"));
}

TEST(LuaCompleteProviderDetached, WithNoRegistryItAnswersNoLineEditor) {
	lesh::testing::temp_path dir;
	lesh::tl::buffer_pool pool{1024 * 64};
	lesh::runtime::shell_state shell;
	lesh::runtime::tree_walking_executor executor{pool, shell};
	lesh::lua::runtime lua{shell, executor,
	                       lesh::lua::locations{dir.file("config/lesh"), dir.file("cache/luac")}};
	lua.set_reporting(false);
	ASSERT_TRUE(lua.run_string(R"(
		local h, err = lesh.complete.provider("x", { args = { "y" } })
		assert(h == nil and err == "no line editor", tostring(err))
	)", "t")) << lua.last_error();
}

// ---------------------------------------------------------------------------
// The warm Tab's cost, printed (#407). Disabled: a timing is not an assertion.
// Run on the release binary with
//   ./build/release/lesh_tests --gtest_also_run_disabled_tests \
//       --gtest_filter='*CompletionLatency*'
// ---------------------------------------------------------------------------

TEST_F(LuaCompleteProvider, DISABLED_CompletionLatencyOfAWarmTab) {
	ASSERT_TRUE(run(R"(
		lesh.complete.provider("mytask", {
			options = { ["--force"] = "overwrite", { "-v", "verbose" }, "--quiet" },
			args = { "build", { "test", "run the tests" } },
		})
	)")) << lua.last_error();
	f.shell.set("PWD", "/");
	const char* const lines[] = {"kill -TE", "kill -s HU", "kill ", "git sw", "git push origin ma",
	                             "git -C . sw", "mytask --", "mytask t", "ls al", "cd al"};
	constexpr int kIterations = 20000;
	for (const char* line : lines) {
		completion_result result;
		completion_query query{line, std::string_view{line}.size()};
		for (int i = 0; i < 100; ++i)
			f.completer.complete(query, result);
		const auto start = std::chrono::steady_clock::now();
		for (int i = 0; i < kIterations; ++i)
			f.completer.complete(query, result);
		const auto took = std::chrono::steady_clock::now() - start;
		std::printf("%-22s %8.0f ns/Tab  (%zu candidates)\n", line,
		            std::chrono::duration<double, std::nano>(took).count() / kIterations,
		            result.candidates.size());
	}
}
