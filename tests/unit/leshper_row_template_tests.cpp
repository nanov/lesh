// Row templates (#414): what a row of the completion popup, the history panel
// and the directories panel shows, written in the prompt's template language.
//
// THE DEFAULTS ARE BYTE-IDENTICAL. `LeshperRowTemplateGolden` paints each
// look - the popup's default, its narrowed and regrouped columns, the history
// panel's two built-in sets and two `columns` sets, the directories panel -
// and fingerprints every cell (glyph, width, pen) and the cursor. The
// fingerprints were recorded from the tree BEFORE row templates existed, so a
// default that drifts by one pen is a red test, not a judgement call.

#include "leshper/abi.h"
#include "leshper/completion_settings.h"
#include "leshper/editor.h"
#include "leshper/event.h"
#include "leshper/host.h"
#include "leshper/keymap.h"
#include "leshper/layout.h"
#include "leshper/panel.h"
#include "leshper/registry.h"
#include "leshper/state.h"
#include "leshper/surface.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

using namespace lesh::leshper;

namespace {

// ---------------------------------------------------------------------------
// A picture's fingerprint: every cell's glyph, width and pen, and the cursor.
// ---------------------------------------------------------------------------

struct fnv {
	std::uint64_t h = 1469598103934665603ull;
	void bytes(std::string_view b) {
		for (const char c : b) {
			h ^= static_cast<unsigned char>(c);
			h *= 1099511628211ull;
		}
	}
	void number(std::uint64_t v) {
		for (int i = 0; i < 8; ++i) {
			h ^= (v >> (i * 8)) & 0xFF;
			h *= 1099511628211ull;
		}
	}
	void colour(const color& c) {
		number(static_cast<std::uint64_t>(c.kind));
		number(c.index);
		number(c.r);
		number(c.g);
		number(c.b);
	}
};

std::uint64_t fingerprint(const cluster_pool& pool, const surface& screen) {
	fnv f;
	f.number(screen.rows());
	f.number(screen.columns());
	for (std::uint16_t row = 0; row < screen.rows(); ++row)
		for (std::uint16_t column = 0; column < screen.columns(); ++column) {
			const cell& one = screen.at(row, column);
			if (!one.glyph.is_continuation())
				f.bytes(pool.cluster_of(one.glyph));
			f.number(one.width);
			f.colour(one.pen.fg);
			f.colour(one.pen.bg);
			f.number(static_cast<std::uint64_t>(one.pen.attrs));
		}
	f.number(screen.cursor().row);
	f.number(screen.cursor().column);
	return f.h;
}

std::string grid_of(const cluster_pool& pool, const surface& screen) {
	std::string out;
	for (std::uint16_t row = 0; row < screen.rows(); ++row) {
		out += "|";
		for (std::uint16_t column = 0; column < screen.columns(); ++column) {
			const cell& one = screen.at(row, column);
			if (!one.glyph.is_continuation())
				out.append(pool.cluster_of(one.glyph));
		}
		out += "|\n";
	}
	return out;
}

// ---------------------------------------------------------------------------
// The popup.
// ---------------------------------------------------------------------------

struct offered {
	std::string_view text;
	pager_kind kind = pager_kind::word;
	pager_origin origin = pager_origin::none;
	std::vector<panel_span> spans;
};

state popup_state(std::string_view buffer, std::size_t from, const std::vector<offered>& list,
                  std::uint16_t columns = 60, std::uint16_t rows = 20) {
	state s;
	s.buffer.replace(s.buffer.begin_position(), s.buffer.begin_position(), buffer);
	s.cursor = s.buffer.end_position();
	s.columns = columns;
	s.rows = rows;
	for (const offered& one : list) {
		pager_candidate made;
		made.text.assign(one.text);
		made.kind = one.kind;
		made.origin = static_cast<std::uint8_t>(one.origin);
		made.first_span = static_cast<std::uint32_t>(s.pager.spans.size());
		for (const panel_span& span : one.spans)
			s.pager.spans.push_back(span);
		made.span_count = static_cast<std::uint16_t>(one.spans.size());
		s.pager.candidates.push_back(made);
	}
	s.pager.open = true;
	s.pager.menu = complete_menu::popup;
	s.pager.replace_from = position::from_byte_offset(from);
	s.pager.replace_to = s.buffer.end_position();
	return s;
}

// Commands, a directory, files and a variable: every kind and origin the
// fields read, `git` with a description of its own.
state mixed_state(std::uint16_t columns = 60) {
	const std::vector<offered> list{
		{"gawk", pager_kind::executable, pager_origin::command, {{0, 1}}},
		{"gbuiltin", pager_kind::word, pager_origin::builtin, {{0, 1}}},
		{"gfunc", pager_kind::word, pager_origin::function, {{0, 2}}},
		{"git", pager_kind::executable, pager_origin::command, {{0, 1}, {2, 3}}},
		{"galias", pager_kind::word, pager_origin::alias, {{0, 1}}},
		{"gdir", pager_kind::directory, pager_origin::none, {{0, 1}}},
		{"gfile.txt", pager_kind::file, pager_origin::none, {{0, 1}}},
		{"glink", pager_kind::symlink, pager_origin::none, {{0, 1}}},
		{"GOPATH", pager_kind::word, pager_origin::variable, {{0, 1}}},
	};
	state s = popup_state("echo g", 5, list, columns);
	pager_candidate& git = s.pager.candidates[3];
	const std::string_view text = "the stupid content tracker";
	std::size_t length = text.size();
	(void)git.set_description(s.pager.descriptions.size(), length);
	s.pager.descriptions.append(text);
	return s;
}

struct popup_picture {
	cluster_pool pool;
	layout made;
};

void draw_popup(popup_picture& into, const state& s, const popup_settings* look,
                bool ascii = false) {
	layout_input in = input_for(s, "$ ");
	in.frame_top = 2;
	in.popup_look = look;
	in.ascii = ascii;
	lay_out(into.pool, in, into.made);
}

std::uint64_t popup_print(const state& s, const popup_settings* look, bool ascii = false) {
	popup_picture p;
	draw_popup(p, s, look, ascii);
	std::printf("%s", grid_of(p.pool, p.made.screen).c_str());
	return fingerprint(p.pool, p.made.screen);
}

popup_settings settings_with(std::initializer_list<std::pair<std::string_view, std::string_view>> set) {
	completion_settings made;
	for (const auto& [name, value] : set)
		EXPECT_EQ(set_completion_setting(made, name, value), setting_status::ok) << name << "=" << value;
	return made.popup;
}

// ---------------------------------------------------------------------------
// The history and directories panels.
// ---------------------------------------------------------------------------

constexpr std::int64_t k_now = 1'700'000'000;

struct fact_entry {
	std::string text;
	std::int64_t ago = 0;
	std::int64_t duration_ms = -1;
	std::int32_t status = 0;
	std::string path = "/src/lesh";
};

class facts_host final : public host {
public:
	explicit facts_host(std::vector<fact_entry> best_first) : entries(std::move(best_first)) {}

	[[nodiscard]] std::uint32_t classify_command(std::string_view) const override {
		return LESH_COMMAND_UNKNOWN;
	}
	[[nodiscard]] bool carry_out(const want_completion&, completion_candidates&) override {
		return false;
	}
	[[nodiscard]] bool carry_out(const want_picker& what, picker_rows& answer) override {
		if (what.closing)
			return true;
		const std::string query{what.query == nullptr ? "" : what.query, what.query_length};
		matched.clear();
		for (const fact_entry& one : entries)
			if (one.text.find(query) != std::string::npos)
				matched.push_back(&one);
		views.clear();
		spans.clear();
		spans.reserve(matched.size());
		for (std::size_t at = what.first; at < matched.size() && at < what.first + what.count; ++at) {
			const fact_entry& one = *matched[at];
			picker_row_view row{one.text.data(), one.text.size(), nullptr, 0};
			const std::size_t hit = query.empty() ? std::string::npos : one.text.find(query);
			if (hit != std::string::npos) {
				spans.push_back(picker_span{static_cast<std::uint32_t>(hit),
				                            static_cast<std::uint32_t>(hit + query.size())});
				row.spans = &spans.back();
				row.span_count = 1;
			}
			if (what.facts != 0) {
				row.facts.time = k_now - one.ago;
				row.facts.duration_ms = one.duration_ms;
				row.facts.status = one.status;
				row.facts.has_status = true;
				if ((what.facts & picker_facts_path) != 0) {
					row.facts.path = one.path.data();
					row.facts.path_length = one.path.size();
				}
			}
			views.push_back(row);
		}
		static constexpr std::string_view label = "history · global";
		static constexpr std::string_view mode = "GLOBAL";
		answer.filter = 0;
		answer.label = label.data();
		answer.label_length = label.size();
		answer.mode = mode.data();
		answer.mode_length = mode.size();
		answer.now = what.facts != 0 ? k_now : 0;
		answer.total = matched.size();
		answer.rows = views.data();
		answer.row_count = views.size();
		return true;
	}

	std::vector<fact_entry> entries;

private:
	std::vector<const fact_entry*> matched;
	std::vector<picker_row_view> views;
	std::vector<picker_span> spans;
};

std::vector<fact_entry> five() {
	return {
		{"git push", 300, 2'400, 0},
		{"make test", 3'600, 61'000, 2, "/src/lesh/build"},
		{"ls", 7'200, 12, 0, "/"},
		{"cargo build --release", 86'400, 400'000, 0},
		{"git status", 172'800, -1, 0},
	};
}

state attached(facts_host& door, std::uint16_t columns = 60, std::uint16_t rows = 16) {
	state s;
	context_of(s).actions().host = &door;
	s.columns = columns;
	s.rows = rows;
	return s;
}

void run(state& s, std::string_view action) {
	ASSERT_EQ(context_of(s).loop().invoke(s, action, invocation{}).status, LESH_OK) << action;
}

int32_t set_option(state& s, std::uint32_t panel, std::string_view action, std::string_view name,
                   std::string_view value) {
	return lesh_panel_option_set(&context_of(s).actions(), panel, action.data(), action.size(),
	                             name.data(), name.size(), value.data(), value.size());
}

std::uint64_t panel_print(state& s) {
	cluster_pool pool;
	layout made;
	layout_input in = input_for(s, "$ ");
	attach_panels(in, s, context_of(s).actions().panels);
	lay_out(pool, in, made);
	std::printf("%s", grid_of(pool, made.screen).c_str());
	return fingerprint(pool, made.screen);
}

effects press(state& s, char32_t codepoint) { return step(s, key_event::of(codepoint, {})); }
void type(state& s, std::string_view text) {
	for (const char byte : text)
		(void)press(s, static_cast<char32_t>(static_cast<unsigned char>(byte)));
}

} // namespace

// ===========================================================================
// The defaults, fingerprinted before row templates existed.
// ===========================================================================

TEST(LeshperRowTemplateGolden, ThePopupsDefaultLooks) {
	{
		const state s = mixed_state();
		EXPECT_EQ(popup_print(s, nullptr), 5881109231574996864u) << "the default popup";
	}
	{
		state s = mixed_state();
		s.pager.selected = 3;
		EXPECT_EQ(popup_print(s, nullptr), 7010648309576448000u) << "the selection on git";
	}
	{
		const state s = mixed_state();
		const popup_settings narrow = settings_with({{"popup.max_width", "16"}});
		EXPECT_EQ(popup_print(s, &narrow), 814514304945456153u) << "narrowed past the cap";
	}
	{
		state s = mixed_state();
		s.pager.selected = 1;
		const popup_settings all =
			settings_with({{"popup.columns", "kind;label,description;source,origin:2"}, {"popup.max_width", "1"}});
		EXPECT_EQ(popup_print(s, &all), 4296039258851641859u) << "every column, regrouped";
	}
	{
		const state s = mixed_state();
		const popup_settings reordered = settings_with({{"popup.columns", "label,source:3;kind"}});
		EXPECT_EQ(popup_print(s, &reordered), 6140809845127592027u) << "the label first, the kind last";
	}
	{
		const state s = mixed_state();
		EXPECT_EQ(popup_print(s, nullptr, true), 16876621840546442054u) << "ascii";
	}
}

TEST(LeshperRowTemplateGolden, TheHistoryPanelsBuiltInSets) {
	{
		facts_host door{five()};
		state s = attached(door);
		run(s, "history_search");
		type(s, "git");
		EXPECT_EQ(panel_print(s), 5101058319327925832u) << "Ctrl-R's plain list";
	}
	{
		facts_host door{five()};
		state s = attached(door);
		run(s, "history_up");
		EXPECT_EQ(panel_print(s), 3677172198563667683u) << "history_up's atuin look";
	}
	{
		facts_host door{five()};
		state s = attached(door, 80);
		ASSERT_EQ(set_option(s, LESH_PANEL_HISTORY, "history_up", "columns", "command,duration,exit,age,cwd"),
		          LESH_OK);
		run(s, "history_up");
		type(s, "s");
		EXPECT_EQ(panel_print(s), 4458408969408454215u) << "every column";
	}
	{
		facts_host door{five()};
		state s = attached(door);
		ASSERT_EQ(set_option(s, LESH_PANEL_HISTORY, "history_search", "columns", "age,command"), LESH_OK);
		run(s, "history_search");
		EXPECT_EQ(panel_print(s), 2864148997524480652u) << "Ctrl-R with an age column";
	}
}

TEST(LeshperRowTemplateGolden, TheDirectoriesPanel) {
	facts_host door{{{"/src/lesh"}, {"/src/lesh/build"}, {"/tmp"}}};
	state s = attached(door);
	ASSERT_EQ(context_of(s).loop().open_picker(s, LESH_PICKER_DIRECTORIES, "src"), LESH_OK);
	EXPECT_EQ(panel_print(s), 8274846909226003401u) << "zi's list";
}
