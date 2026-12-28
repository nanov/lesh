#include "leshper/abi.h"
#include "leshper/editor.h"
#include "leshper/keymap.h"
#include "leshper/registry.h"
#include "ui/completion.h"
#include "ui/directory_cache.h"
#include "ui/editor_host.h"
#include "ui/fish_completion.h"
#include "ui/loop.h"

#include "temp_path.h"
#include "ui_fakes.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <ostream>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

// THE OPEN POPUP FOLLOWS EVERY KEY (#457): the real editor, host, completer,
// providers and directory cache, driven by keys. One property holds after each
// of them: what is on the screen is what a completer that has never seen the
// line before answers for it.

using namespace lesh::leshper;
using namespace lesh::ui;

namespace {

namespace fs = std::filesystem;

class tables final : public shell_knowledge {
public:
	struct alias_table final : lesh::syntax::alias_source {
		bool lookup_alias(std::string_view name, std::string_view& value) const override {
			value = name == "g" ? "git" : name == "gc" ? "sudo git checkout" : name == "p" ? "echo hi;" : "";
			return !value.empty();
		}
	};
	alias_table named;
	[[nodiscard]] const lesh::syntax::alias_source* aliases() const override { return &named; }
	std::map<int, std::vector<std::string>> names;
	std::map<std::string, std::string> variables;

	[[nodiscard]] command_kind classify(std::string_view) const override { return command_kind::unknown; }
	[[nodiscard]] bool path(std::string_view& out) const override { return variable("PATH", out); }
	[[nodiscard]] bool variable(std::string_view name, std::string_view& out) const override {
		const auto found = variables.find(std::string{name});
		if (found == variables.end())
			return false;
		out = found->second;
		return true;
	}
	void enumerate(name_domain which, lesh::tl::vector<lesh::tl::small_string>& into) const override {
		if (const auto found = names.find(static_cast<int>(which)); found != names.end())
			for (const std::string& one : found->second)
				into.emplace_back(one);
	}
	void enumerate_described(name_domain which, lesh::tl::vector<lesh::tl::small_string>& into,
	                         lesh::tl::vector<lesh::tl::small_string>& details) const override {
		enumerate(which, into);
		for (std::size_t i = 0; i < into.size(); ++i)
			details.emplace_back("value " + std::to_string(i));
	}
};

// The first character of `text`, which is valid UTF-8.
struct letter {
	char32_t codepoint = 0;
	std::size_t length = 1;
};
letter first_letter(std::string_view text) {
	const auto lead = static_cast<unsigned char>(text.front());
	if (lead < 0x80)
		return {lead, 1};
	letter one{static_cast<char32_t>(lead < 0xE0 ? lead & 0x1F : lead < 0xF0 ? lead & 0x0F : lead & 0x07),
	           lead < 0xE0 ? 2u : lead < 0xF0 ? 3u : 4u};
	for (std::size_t i = 1; i < one.length; ++i)
		one.codepoint = one.codepoint << 6 | (static_cast<unsigned char>(text[i]) & 0x3F);
	return one;
}

struct shown_row {
	std::string text;
	std::string description;
	pager_kind kind{};
	std::uint8_t group = 0;
	std::uint8_t origin = 0;
	std::vector<std::pair<std::uint32_t, std::uint32_t>> spans;
	friend bool operator==(const shown_row&, const shown_row&) = default;
	friend std::ostream& operator<<(std::ostream& out, const shown_row& r) {
		out << r.text << '/' << static_cast<int>(r.group) << '[';
		for (const auto& [from, to] : r.spans)
			out << from << '-' << to << ' ';
		return out << ']';
	}
};

struct shown_list {
	bool open = false;
	std::size_t from = 0;
	std::size_t to = 0;
	std::string links;
	std::vector<shown_row> rows;
	friend bool operator==(const shown_list&, const shown_list&) = default;
};

template <typename Spans>
shown_row row_of(const pager_candidate& one, const Spans& spans, std::string_view descriptions) {
	shown_row r;
	r.text = std::string_view{one.text};
	if (one.description != 0)
		r.description = descriptions.substr(one.description_at(), one.description_length());
	r.kind = one.kind;
	r.group = one.group;
	r.origin = one.origin;
	for (std::size_t i = one.first_span; i < one.first_span + one.span_count; ++i)
		r.spans.emplace_back(spans[i].start, spans[i].end);
	return r;
}

// One completer over a temporary tree, and everything it answers from.
struct sources {
	explicit sources(const tables& of) : completer{&of, cache} {
		lesh::tl::vector<lesh::tl::small_string> none;
		providers.set_fish(lesh::tl::make_unique<fish_completions>(std::move(none)));
		completer.set_providers(&providers);
	}
	directory_cache cache;
	provider_registry providers;
	shell_completer completer;
};

class UiPopupRefilter : public ::testing::Test {
protected:
	UiPopupRefilter() {
		fs::create_directories(root() / "bin");
		fs::create_directories(root() / "repo/.git/refs/heads/feature");
		fs::create_directories(root() / "files/album art");
		fs::create_directories(root() / "files/Alpine/inner");
		fs::create_directories(root() / "files/alps");
		fs::create_directories(root() / "projects/alto");
		for (const char* name : {"album.txt", "alpha.txt", "Alphabet", "ALPHA-2", "beta.cc", "my file.txt",
		                         "my$file", "x-al.log", ".alias", ".alrc", "a'quote", "caf\xc3\xa9.md",
		                         "a_long_name_past_the_inline_bytes_of_a_small_string.txt", "zeta", "azb", "Alpine-2", "beta-1", "beta-2"})
			write(root() / "files" / name);
		write(root() / "files/Alpine/almond");
		for (const char* name : {"alacritty", "alc", "gitk", "git-lfs", "gimp", "Alter", "legit"}) {
			write(root() / "bin" / name);
			fs::permissions(root() / "bin" / name, fs::perms::owner_all);
		}
		for (const char* name : {"main", "master", "mail-fix", "feature/make", "feature/one"})
			write(root() / "repo/.git/refs/heads" / name);
		write(root() / "repo/.git/packed-refs");
		shell.names[static_cast<int>(name_domain::builtin)] = {"alias", "cd", "echo", "getopts"};
		shell.names[static_cast<int>(name_domain::function)] = {"alert", "gi_helper"};
		shell.names[static_cast<int>(name_domain::alias)] = {"alc", "gs"};
		shell.names[static_cast<int>(name_domain::variable)] = {"HOME", "HISTFILE", "PATH", "home_dir"};
		shell.variables["PATH"] = (root() / "bin").string();
		shell.variables["PWD"] = (root() / "repo").string();
		shell.variables["CDPATH"] = (root() / "projects").string();
		shell.variables["HOME"] = (root() / "files").string();
		s.columns = 80;
		s.rows = 24;
		registry& reg = context_of(s).actions();
		reg.host = &host;
		reg.completion.auto_open = true;
		// The session's binding, which a bare editor does not have.
		std::string tab;
		EXPECT_TRUE(parse_key_notation("<C-i>", tab));
		context_of(s).keymaps().find(keymap_registry::emacs)->bind(tab, "complete_word");
		// A relative word lists the current directory: an empty one, not whatever
		// the runner was started in.
		fs::create_directories(root() / "empty");
		fs::current_path(root() / "empty");
	}
	~UiPopupRefilter() override {
		std::error_code ignored;
		fs::current_path(started_in, ignored);
	}

	const fs::path started_in = fs::current_path();

	static void write(const fs::path& at) { std::ofstream{at} << "x"; }
	[[nodiscard]] fs::path root() const { return fs::path{tree.dir()}; }
	[[nodiscard]] std::string files() const { return (root() / "files").string() + "/"; }
	completion_settings& settings() { return context_of(s).actions().completion; }

	void take(const effects& out) {
		for (const effect& one : out)
			if (const auto* due = std::get_if<popup_pause>(&one))
				pause = *due;
	}
	void press(char32_t key) {
		pause.reset();
		const std::size_t reads = live.cache.reads();
		take(step(s, key_event::of(key)));
		EXPECT_EQ(live.cache.reads(), reads) << "a key read a directory, at: " << line();
	}
	void backspace() { press(0x7F); }
	void type(std::string_view text) {
		while (!text.empty()) {
			const letter one = first_letter(text);
			press(one.codepoint);
			text.remove_prefix(one.length);
		}
	}
	bool rest() {
		if (!pause.has_value())
			return false;
		const popup_pause due = *std::exchange(pause, std::nullopt);
		if (!(due.computed_against == s.gen) || !(due.cursor == s.cursor))
			return false;
		take(step(s, timer_fired{0, intern_timer_action(context_of(s).actions(),
		                                                "popup_open_automatically")}));
		give_automatic_popup_its_keys(s);
		return true;
	}
	void clear_line() {
		press(U'\x05');
		press(U'\x15');
		ASSERT_TRUE(s.buffer.empty());
		ASSERT_FALSE(s.pager.open);
	}
	[[nodiscard]] std::string line() const { return std::string{s.buffer.text()}; }

	[[nodiscard]] shown_list shown() const {
		shown_list out;
		out.open = s.pager.showing();
		if (!out.open)
			return out;
		out.from = s.pager.replace_from.byte_offset();
		out.to = s.pager.replace_to.byte_offset();
		out.links = std::string_view{s.pager.link_directory};
		for (const pager_candidate& one : s.pager.candidates)
			out.rows.push_back(row_of(one, s.pager.spans, s.pager.descriptions));
		return out;
	}
	// What someone who opens the popup here for the first time sees.
	[[nodiscard]] shown_list fresh() {
		completion_result answer;
		const std::string text = line();
		completion_query query{text, s.cursor.byte_offset()};
		query.settings = &settings();
		query.popup = true;
		query.automatic = true;
		untouched.completer.complete(query, answer);
		shown_list out;
		if (answer.candidates.empty()
		    || (answer.candidates.size() == 1
		        && answer.candidates[0].text
		               == std::string_view{text}.substr(answer.replace_from,
		                                                answer.replace_to - answer.replace_from)))
			return out;
		out.open = true;
		out.from = answer.replace_from;
		out.to = answer.replace_to;
		out.links = std::string_view{answer.link_directory};
		for (const candidate& one : answer.candidates)
			out.rows.push_back(row_of(one, answer.spans, answer.descriptions));
		return out;
	}
	// Brings the popup up at the end of `word`, whatever it takes.
	bool open_at(std::string_view head, std::string_view word) {
		clear_line();
		type(head);
		type(word);
		(void)rest();
		return s.pager.showing();
	}

	lesh::testing::temp_path tree;
	tables shell;
	sources live{shell};
	sources untouched{shell};
	editor_host host{&shell, &live.completer, &live.cache};
	state s;
	std::optional<popup_pause> pause;
};

struct place {
	std::string head;
	std::vector<std::string> words;
};

} // namespace

// THE PROPERTY, over every way of matching. From each prefix of each word the
// popup is opened, the rest typed a letter at a time, and all of it erased again:
// after every key the list is what a fresh query shows, and the pause was never
// needed for it.
TEST_F(UiPopupRefilter, AfterEveryKeyTheListIsWhatAFreshQueryShows) {
	const std::vector<place> places{
		{"cat " + files(), {"alpha.txt", "ALPHA-2", "Alphab", "aLp", "alq", "lph", "azt", "atx", "my\\ fi",
		                    ".alr", "caf\xc3\xa9.", "a_long_name_past_the_inline_bytes_of_x", "beta", "zz"}},
		{"cd " + files(), {"alps", "Alp", "album\\ a", "lpi", "zz"}},
		{"cd " + files() + "Alpine/", {"inner"}},
		{"", {"alacr", "ALA", "gitk", "git-lfs", "get", "gtk", "egi", "zz"}},
		{"echo $", {"HOME", "hom", "HISTF", "ME", "zz"}},
		{"git ", {"checkout", "chk", "status", "rebase", "Sta"}},
		{"git checkout ", {"main", "mas", "make", "feature", "zz"}},
		{"unset ", {"HOME", "home_", "PA", "zz"}},
		{"sudo git ", {"commit", "cm"}},
		{"g ", {"checkout", "chk"}},
		{"gc ", {"main", "make"}},
		{"p ", {"alacr", "gtk"}},
		{"if ", {"alacr", "gtk"}},
		{"echo $(git ", {"checkout"}},
		{"case x in ", {"FOO"}},
		{"", {"FOO"}},
	};
	std::size_t keys = 0;
	std::size_t kept = 0;
	std::set<std::string> opened_at;
	for (const complete_case match_case : {complete_case::smart, complete_case::sensitive,
	                                       complete_case::insensitive}) {
		for (const int bits : {0, 1, 3, 5}) {
			settings().match_case = match_case;
			settings().fuzzy = (bits & 1) != 0;
			settings().groups = (bits & 2) != 0;
			settings().dirs_first = (bits & 4) != 0;
			for (const place& at : places) {
				for (const std::string& word : at.words) {
					for (std::size_t opened = 1; opened < word.size(); ++opened) {
						if ((word[opened] & 0xC0) == 0x80 || word[opened - 1] == '\\')
							continue;
						if (!open_at(at.head, std::string_view{word}.substr(0, opened)))
							continue;
						opened_at.insert(at.head + "|" + at.words.front());
						ASSERT_EQ(shown(), fresh()) << "opened at: " << line();
						const auto follows = [&] {
							++keys;
							if (s.pager.stale) {
								// The one letter that is not plain: a quoted space.
								EXPECT_NE(word.find('\\'), std::string::npos) << "waits at: " << line();
								EXPECT_TRUE(rest()) << line();
							} else {
								++kept;
								EXPECT_FALSE(pause.has_value() && s.pager.open) << line();
							}
							return shown() == fresh();
						};
						// On to the end of the word, or to where nothing matches.
						std::string_view left = std::string_view{word}.substr(opened);
						while (!left.empty() && s.pager.showing()) {
							const letter one = first_letter(left);
							press(one.codepoint);
							left.remove_prefix(one.length);
							ASSERT_TRUE(follows())
								<< line() << " case " << static_cast<int>(match_case) << " bits " << bits
								<< "\nshown " << ::testing::PrintToString(shown().rows)
								<< "\nfresh " << ::testing::PrintToString(fresh().rows);
						}
						// And back to its first letter, past where it was opened.
						while (s.cursor.byte_offset() > at.head.size() + 1) {
							const bool was_open = s.pager.showing();
							backspace();
							if (!was_open) {
								ASSERT_TRUE(rest()) << "the letter that closed it was taken back: " << line();
							} else {
								(void)follows();
							}
							ASSERT_EQ(shown(), fresh())
								<< line() << " case " << static_cast<int>(match_case) << " bits " << bits;
						}
					}
				}
			}
		}
	}
	for (const place& at : places)
		if (at.words.front() != "FOO")
			EXPECT_TRUE(opened_at.contains(at.head + "|" + at.words.front())) << "never opened: " << at.head;
	EXPECT_GT(kept, 10000u);
	EXPECT_GT(static_cast<double>(kept), 0.95 * static_cast<double>(keys)) << keys;
}

TEST_F(UiPopupRefilter, WhatChangesTheQuestionWaitsForThePauseWithItsRowsUp) {
	// A `/` that enters a directory.
	ASSERT_TRUE(open_at("cat " + files(), "Al"));
	const shown_list before = shown();
	type("pine/");
	EXPECT_TRUE(s.pager.stale);
	ASSERT_TRUE(s.pager.showing()) << "the rows went away";
	ASSERT_TRUE(rest());
	EXPECT_FALSE(s.pager.stale);
	EXPECT_EQ(shown(), fresh());
	ASSERT_EQ(shown().rows.size(), 2u);
	// And back out of it.
	backspace();
	EXPECT_TRUE(s.pager.stale);
	EXPECT_EQ(shown().rows.size(), 2u);
	ASSERT_TRUE(rest());
	EXPECT_EQ(shown(), fresh());
	backspace();
	backspace();
	backspace();
	backspace();
	EXPECT_FALSE(s.pager.stale);
	EXPECT_EQ(shown(), before);
	// Erased to the slash: still the word, so still open, on all of it.
	ASSERT_TRUE(open_at("cat " + files() + "Alpine/", "a"));
	backspace();
	EXPECT_FALSE(s.pager.stale);
	ASSERT_TRUE(s.pager.showing());
	EXPECT_EQ(shown(), fresh());

	// A single dash: `-C` is a name and `-Cx` is its value.
	ASSERT_TRUE(open_at("kill ", "-T"));
	type("E");
	EXPECT_TRUE(s.pager.stale);
	ASSERT_TRUE(rest());
	EXPECT_EQ(shown(), fresh());
}

TEST_F(UiPopupRefilter, AFunctionOfTheUsersIsAskedForEveryWord) {
	int asked = 0;
	live.providers.set_user("mytool",
	                        [](void* call, void* count) {
		                        ++*static_cast<int*>(count);
		                        auto& one = *static_cast<provider_call*>(call);
		                        const std::string typed{one.request->prefix};
		                        one.sink->add(typed + "-one");
		                        one.sink->add(typed + "-two");
		                        return true;
	                        },
	                        &asked);
	ASSERT_TRUE(open_at("mytool ", "a"));
	EXPECT_EQ(asked, 1);
	type("b");
	EXPECT_EQ(asked, 1) << "a key ran it";
	EXPECT_TRUE(s.pager.stale);
	EXPECT_EQ(shown().rows.at(0).text, "a-one") << "the rows stay until the answer";
	ASSERT_TRUE(rest());
	EXPECT_EQ(asked, 2);
	EXPECT_EQ(shown().rows.at(0).text, "ab-one");
	// One that passes was asked all the same, and may not pass on the next word.
	live.providers.set_user("cat", [](void*, void*) { return false; }, nullptr);
	ASSERT_TRUE(open_at("cat " + files(), "al"));
	type("p");
	EXPECT_TRUE(s.pager.stale);
}

TEST_F(UiPopupRefilter, ADirectoryThatChangedIsReadOnThePauseAndNotOnTheKey) {
	ASSERT_TRUE(open_at("cat " + files(), "alp"));
	write(root() / "files" / "alamo");
	backspace();   // wider than it was gathered for: the listing is asked, and is old
	EXPECT_TRUE(s.pager.stale);
	ASSERT_TRUE(rest());
	EXPECT_EQ(shown(), fresh());
	bool found = false;
	for (const shown_row& one : shown().rows)
		found = found || one.text == "alamo";
	EXPECT_TRUE(found);
}

TEST_F(UiPopupRefilter, AnotherAnswerInBetweenIsNotFilteredByMistake) {
	ASSERT_TRUE(open_at("cat " + files(), "al"));
	// Another question to the same host, as a plugin's `lesh_complete` is.
	completion_candidates other;
	want_completion what;
	const std::string text = "cat " + files() + "be";
	what.buffer = text.data();
	what.length = what.cursor = text.size();
	what.automatic = true;
	what.follows = true;
	what.popup = true;
	ASSERT_TRUE(host.carry_out(what, other));
	type("p");
	EXPECT_TRUE(s.pager.stale);
	ASSERT_TRUE(rest());
	EXPECT_EQ(shown(), fresh());
}

TEST_F(UiPopupRefilter, ASettingChangedUnderTheOpenListIsAskedAbout) {
	ASSERT_TRUE(open_at("cat " + files(), "al"));
	settings().match_case = complete_case::sensitive;
	type("p");
	EXPECT_TRUE(s.pager.stale);
	ASSERT_TRUE(rest());
	EXPECT_EQ(shown(), fresh());
}

TEST_F(UiPopupRefilter, AQuoteOpenedInTheWordClosesNothingAtOnceAndEverythingOnThePause) {
	ASSERT_TRUE(open_at("cat " + files(), "al"));
	type("'");
	EXPECT_TRUE(s.pager.stale);
	(void)rest();
	EXPECT_FALSE(s.pager.open);
}

// The popup one Tab opens on what it filled in follows the keys as well, in
// quotes too, where no popup opens by itself (#457).
TEST_F(UiPopupRefilter, ThePopupTabOpenedFollowsTheKeysToo) {
	settings().preselect = false;   // behind a name in the line a key is the next word's
	// Tab may read a directory, which `press` forbids a key.
	const auto tab = [&] {
		pause.reset();
		take(step(s, key_event::of(U'\t')));
	};
	for (const bool automatic : {true, false}) {
		settings().auto_open = automatic;
		settings().menu = automatic ? complete_menu::select : complete_menu::popup;
		for (const auto& [typed, filled, then] :
		     {std::tuple{"git checkout f", "git checkout feature/", "m"},
		      std::tuple{"cat bet", "cat beta", ".c"}}) {
			const std::string head = std::string_view{typed}.starts_with("cat") ? "cat " + files() : "";
			clear_line();
			type(head.empty() ? typed : head + "bet");
			tab();
			ASSERT_EQ(line(), head.empty() ? filled : head + "beta") << ::testing::PrintToString(shown().rows);
			ASSERT_TRUE(s.pager.showing()) << line() << automatic;
			EXPECT_TRUE(s.pager.unselected);
			ASSERT_EQ(shown(), fresh()) << line();
			type(then);
			EXPECT_FALSE(s.pager.stale) << line();
			EXPECT_EQ(shown(), fresh()) << line();
			backspace();
			EXPECT_FALSE(s.pager.stale) << line();
			EXPECT_EQ(shown(), fresh()) << line();
		}
		// In quotes nothing opens by itself, but Tab was asked.
		clear_line();
		type("cat \"" + files() + "bet");
		tab();
		ASSERT_EQ(line(), "cat \"" + files() + "beta");
		ASSERT_TRUE(s.pager.showing());
		const std::size_t all = shown().rows.size();
		type("-");
		EXPECT_TRUE(s.pager.stale);
		ASSERT_TRUE(rest());
		ASSERT_TRUE(s.pager.showing()) << "the pause asked as an automatic popup";
		EXPECT_LT(shown().rows.size(), all);
	}
}

TEST_F(UiPopupRefilter, TabAfterFilteringTakesTheRowOnTheScreen) {
	ASSERT_TRUE(open_at("cat " + files(), "a"));
	type("lb");
	const std::string first = shown().rows.at(0).text;
	const std::string typed = line();
	press(U'\t');
	press(U'\t');
	press(U'\x1b');   // the line as it was typed, and the list from the start
	EXPECT_EQ(line(), typed);
	EXPECT_FALSE(s.pager.open);
	clear_line();
	ASSERT_TRUE(open_at("cat " + files(), "a"));
	type("lb");
	give_automatic_popup_its_keys(s);
	take(step(s, key_event::of(named_key::down)));
	ASSERT_FALSE(s.pager.unselected);
	press(U'\x19');   // Ctrl-Y
	EXPECT_TRUE(line().starts_with("cat " + files() + first)) << line();
}

// ONE FRAME A KEY, at the loop: the write that carries the letter carries the
// shorter list, and the popup stands where it stood, as wide as it was.
TEST_F(UiPopupRefilter, TheLetterAndItsListAreOneWrite) {
	lesh::testing::fake_tty tty;
	loop_options options;
	options.manage_terminal = false;
	options.prompt = "> ";
	event_loop loop{tty.fds(), options};
	registry& reg = context_of(loop.editor()).actions();
	reg.host = &host;
	reg.completion.auto_open = true;
	loop.attach_registry(reg);
	loop.enter_read();
	loop.editor().columns = 200;
	loop.editor().rows = 24;
	const pager_state& pager = loop.editor().pager;
	tty.type("cat " + files() + "al");
	for (int i = 0; i < 2000 && !pager.showing(); ++i)
		loop.turn(5);
	ASSERT_TRUE(pager.showing());
	const std::string opened = tty.painted();
	ASSERT_NE(opened.find("bum.txt"), std::string::npos);
	const auto one_key = [&](std::string_view key) {
		tty.type(key);
		EXPECT_TRUE(loop.turn(1000).rendered);
		EXPECT_FALSE(pager.stale);
		EXPECT_EQ(loop.poll_timeout_ms(), -1) << "something is still owed after " << key;
		const std::string wire = tty.painted();
		EXPECT_FALSE(loop.turn(0).rendered) << "a second frame after " << key;
		return wire;
	};
	const std::size_t all = pager.candidates.size();
	const std::string longer = one_key("p");
	EXPECT_LT(pager.candidates.size(), all);
	EXPECT_TRUE(longer.find('p') != std::string::npos);
	EXPECT_EQ(longer.find("bum.txt"), std::string::npos) << ::testing::PrintToString(longer);
	const std::string back = one_key("\x7f");
	EXPECT_EQ(pager.candidates.size(), all);
	EXPECT_NE(back.find("bum.txt"), std::string::npos) << ::testing::PrintToString(back);
	// Nothing matches: gone in the same write, and no pause runs.
	one_key("q");
	EXPECT_FALSE(pager.open);
}
