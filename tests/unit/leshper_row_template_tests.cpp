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

// The last picture fingerprinted, for a failure's message.
std::string g_last;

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
	g_last = grid_of(p.pool, p.made.screen);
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
	g_last = grid_of(pool, made.screen);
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
		EXPECT_EQ(popup_print(s, nullptr), 5881109231574996864u) << "the default popup\n" << g_last;
	}
	{
		state s = mixed_state();
		s.pager.selected = 3;
		EXPECT_EQ(popup_print(s, nullptr), 7010648309576448000u) << "the selection on git\n" << g_last;
	}
	{
		const state s = mixed_state();
		const popup_settings narrow = settings_with({{"popup.max_width", "16"}});
		EXPECT_EQ(popup_print(s, &narrow), 814514304945456153u) << "narrowed past the cap\n" << g_last;
	}
	{
		state s = mixed_state();
		s.pager.selected = 1;
		const popup_settings all =
			settings_with({{"popup.columns", "kind;label,description;source,origin:2"}, {"popup.max_width", "1"}});
		// #431 moved this one on purpose: a row that shows `origin` no longer
		// repeats it as the description (was 4296039258851641859).
		EXPECT_EQ(popup_print(s, &all), 16741690392987570088u) << "every column, regrouped\n" << g_last;
	}
	{
		const state s = mixed_state();
		const popup_settings reordered = settings_with({{"popup.columns", "label,source:3;kind"}});
		EXPECT_EQ(popup_print(s, &reordered), 6140809845127592027u) << "the label first, the kind last\n" << g_last;
	}
	{
		const state s = mixed_state();
		EXPECT_EQ(popup_print(s, nullptr, true), 16876621840546442054u) << "ascii\n" << g_last;
	}
}

TEST(LeshperRowTemplateGolden, TheHistoryPanelsBuiltInSets) {
	{
		facts_host door{five()};
		state s = attached(door);
		run(s, "history_search");
		type(s, "git");
		EXPECT_EQ(panel_print(s), 5101058319327925832u) << "Ctrl-R's plain list\n" << g_last;
	}
	{
		facts_host door{five()};
		state s = attached(door);
		run(s, "history_up");
		EXPECT_EQ(panel_print(s), 3677172198563667683u) << "history_up's atuin look\n" << g_last;
	}
	{
		facts_host door{five()};
		state s = attached(door, 80);
		ASSERT_EQ(set_option(s, LESH_PANEL_HISTORY, "history_up", "columns", "command,duration,exit,age,cwd"),
		          LESH_OK);
		run(s, "history_up");
		type(s, "s");
		EXPECT_EQ(panel_print(s), 4458408969408454215u) << "every column\n" << g_last;
	}
	{
		facts_host door{five()};
		state s = attached(door);
		ASSERT_EQ(set_option(s, LESH_PANEL_HISTORY, "history_search", "columns", "age,command"), LESH_OK);
		run(s, "history_search");
		EXPECT_EQ(panel_print(s), 2864148997524480652u) << "Ctrl-R with an age column\n" << g_last;
	}
}

TEST(LeshperRowTemplateGolden, TheDirectoriesPanel) {
	facts_host door{{{"/src/lesh"}, {"/src/lesh/build"}, {"/tmp"}}};
	state s = attached(door);
	ASSERT_EQ(context_of(s).loop().open_picker(s, LESH_PICKER_DIRECTORIES, "src"), LESH_OK);
	EXPECT_EQ(panel_print(s), 8274846909226003401u) << "zi's list\n" << g_last;
}

// ===========================================================================
// The language.
// ===========================================================================

namespace {

row_template compiled(std::string_view text, row_fields fields = row_fields::popup) {
	row_template made;
	const row_check answer = compile_row_template(text, fields, made);
	EXPECT_TRUE(answer.ok) << text << ": " << row_error_text(answer.error) << " at " << answer.at;
	return made;
}

struct spelled {
	std::string text;
	void put(std::string_view bytes) { text.append(bytes); }
};

std::string spell(const row_template& row, row_fields fields = row_fields::popup) {
	spelled out;
	spell_row_template(row, fields, out);
	return out.text;
}

row_check refused(std::string_view text, row_fields fields = row_fields::popup) {
	row_template made;
	const row_check answer = compile_row_template(text, fields, made);
	EXPECT_FALSE(answer.ok) << text;
	EXPECT_TRUE(made.empty()) << "a refusal writes nothing";
	return answer;
}

} // namespace

// The shipped presets compile at compile time, into the template their
// spelling is.
static_assert([] {
	row_template preset;
	row_template spelled_out;
	return compile_row_template("medium", row_fields::popup, preset).ok
	    && compile_row_template("{kind} {label:match} {description:extra}", row_fields::popup, spelled_out).ok
	    && preset == spelled_out && preset.count == 3;
}());
static_assert(plain_picker_row.count == 1 && plain_picker_row.items[0].match);

TEST(LeshperRowTemplateLanguage, EachPresetIsATemplateOfItsPanelsFields) {
	for (const row_fields fields : {row_fields::popup, row_fields::history, row_fields::directories})
		for (const std::string_view name : row_preset_names) {
			const std::string_view spelling = row_preset_spelling(fields, name);
			ASSERT_FALSE(spelling.empty()) << name;
			EXPECT_EQ(compiled(name, fields), compiled(spelling, fields)) << name;
			EXPECT_EQ(spell(compiled(name, fields), fields), spelling) << "presets are canonical";
		}
	EXPECT_EQ(row_preset_spelling(row_fields::popup, "long"),
	          "{kind} {label:match} {description:extra} {source:extra} {origin:extra}");
	EXPECT_EQ(row_preset_spelling(row_fields::history, "long"),
	          "{command:match} {duration} {exit:extra} {age:extra} {cwd:extra}");
	EXPECT_EQ(row_preset_spelling(row_fields::history, "short"), "{command:match}");
	EXPECT_TRUE(row_preset_spelling(row_fields::popup, "huge").empty());
}

TEST(LeshperRowTemplateLanguage, TheColumnsAreSugarForTheMediumAndBuiltInTemplates) {
	// The popup's default columns spell `medium`; history_up's built-in
	// `duration,age,command` is history's `medium`, Ctrl-R's `command` its
	// `short`.
	EXPECT_EQ(spell(row_from_columns(popup_settings{})), row_preset_spelling(row_fields::popup, "medium"));
	panel_options atuin;
	ASSERT_NE(parse_panel_option(atuin, "columns", "duration,age,command", nullptr), 0u);
	EXPECT_EQ(atuin.effective_row(), compiled("medium", row_fields::history));
	EXPECT_EQ(panel_options{}.effective_row(), compiled("short", row_fields::history));
	EXPECT_EQ(panel_options{}.effective_row(), plain_picker_row);
	// Groups and gaps: `kind;label,description:2;source`.
	completion_settings set;
	ASSERT_EQ(set_completion_setting(set, "popup.columns", "kind;label,description:2;source"),
	          setting_status::ok);
	EXPECT_EQ(spell(row_from_columns(set.popup)),
	          "{kind} {label:match}  {description:extra} {source:extra}");
}

TEST(LeshperRowTemplateLanguage, TheStyleSlotIsARoleOrAnInlineStyle) {
	const row_template row = compiled(
		"{kind:ui.menu.kind} {label:text} {description:ui.menu.extra} {source:popup.scale.3} "
		"{origin:cyan.bold}");
	ASSERT_EQ(row.count, 5u);
	EXPECT_EQ(row.items[0].role, row_role_kind);
	EXPECT_EQ(row.items[1].role, static_cast<std::uint8_t>(panel_role::panel));
	EXPECT_FALSE(row.items[1].match) << "`text` is the label without its matched letters";
	EXPECT_EQ(row.items[2].role, static_cast<std::uint8_t>(panel_role::detail));
	EXPECT_EQ(row.items[3].role, static_cast<std::uint8_t>(panel_role::scale_3));
	EXPECT_TRUE(row.items[4].styled);
	EXPECT_EQ(row.items[4].pen, parse_style("cyan.bold").value);
	EXPECT_EQ(compiled("{label:number}").items[0].role, static_cast<std::uint8_t>(panel_role::number));
	EXPECT_EQ(compiled("{label:extra}").items[0].role, static_cast<std::uint8_t>(panel_role::detail));
	EXPECT_TRUE(compiled("{label:ui.menu.match}").items[0].match);
	EXPECT_TRUE(compiled("{label:panel.match}").items[0].match);
	EXPECT_EQ(compiled("{label:history.kind.directory}").items[0].role,
	          static_cast<std::uint8_t>(panel_role::kind_directory));
}

TEST(LeshperRowTemplateLanguage, SpacesAreGapsAndOtherTextIsAColumn) {
	const row_template row = compiled("{kind}  │ {label:match}{source}");
	ASSERT_EQ(row.count, 4u);
	EXPECT_EQ(row.items[0].gap, 2u);
	EXPECT_TRUE(row.items[1].literal());
	EXPECT_EQ(row.text(row.items[1]), "│");
	EXPECT_EQ(row.items[1].gap, 1u);
	EXPECT_EQ(row.items[2].gap, 0u) << "adjacent placements touch";
	const row_template lead = compiled("  {label}");
	ASSERT_EQ(lead.count, 2u);
	EXPECT_EQ(lead.text(lead.items[0]), "  ") << "blanks first in the row are a column of blanks";
	const row_template styled = compiled("{literal:extra::» }{label}");
	EXPECT_EQ(styled.text(styled.items[0]), "» ");
	EXPECT_EQ(styled.items[0].role, static_cast<std::uint8_t>(panel_role::detail));
	EXPECT_EQ(compiled("{label:}").items[0], compiled("{label}").items[0]) << "a trailing colon is legal";
}

TEST(LeshperRowTemplateLanguage, ASpelledTemplateCompilesBackToItself) {
	for (const std::string_view text : {
	         "{kind} {label:match} {description:extra}",
	         "  {kind:kind} \\{x\\} {label:match::‹:›}   {source:cyan.italic::(:)} {origin:::: !}",
	         "{label}{literal:red::a\\:b}\\n{description}",
	     }) {
		const row_template once = compiled(text);
		const std::string back = spell(once);
		EXPECT_EQ(compiled(back), once) << text << " -> " << back;
	}
	EXPECT_EQ(spell(compiled("{label:match::<:>}")), "{label:match::<:>}");
	EXPECT_EQ(spell(compiled("{label::::!}")), "{label::::!}") << "a postfix alone keeps its empty slots";
}

TEST(LeshperRowTemplateLanguage, AMistakeIsRefusedWithWhereItIs) {
	EXPECT_EQ(refused("{kind} {lable}").error, row_error::unknown_field);
	EXPECT_EQ(refused("{kind} {lable}").at, 8u);
	EXPECT_EQ(refused("{label:blod}").error, row_error::bad_style);
	EXPECT_EQ(refused("{label:red.blod}").at, 11u) << "the failing style item";
	EXPECT_EQ(refused("{label::short}").error, row_error::bad_type);
	EXPECT_EQ(refused("{label::short}").at, 8u);
	EXPECT_EQ(refused("({label}").error, row_error::unclosed_group);
	EXPECT_EQ(refused("{label} {label}").error, row_error::field_twice);
	EXPECT_EQ(refused("words only").error, row_error::no_field);
	EXPECT_EQ(refused("{kind} {description}").error, row_error::needs_label);
	EXPECT_EQ(refused("{label} \\q").error, row_error::bad_escape);
	EXPECT_EQ(refused("{label:a:b:c:d:e}").error, row_error::too_many_fields);
	EXPECT_EQ(refused("{label").error, row_error::unclosed_placement);
	EXPECT_EQ(refused("{literal:red}").error, row_error::literal_needs_text);
	EXPECT_EQ(refused("{literal:red:x:y}").error, row_error::literal_takes_no_type);
	EXPECT_EQ(refused("{:red}").error, row_error::empty_name);
	EXPECT_EQ(refused("{label}a{literal:::b}c{literal:::d}e{literal:::f}g{literal:::h}i").error,
	          row_error::too_many_items);
	EXPECT_EQ(refused(std::string(70, 'x') + "{label}").error, row_error::too_long);
	// Each panel its own fields.
	EXPECT_EQ(refused("{path}", row_fields::history).error, row_error::unknown_field);
	EXPECT_EQ(refused("{cwd}", row_fields::directories).error, row_error::unknown_field);
}

TEST(LeshperRowTemplateLanguage, ThePopupSettingReadsBackAndColumnsEmptyIt) {
	completion_settings set;
	setting_scratch scratch;
	EXPECT_EQ(completion_setting(set, "popup.row", scratch), "{kind} {label:match} {description:extra}");
	ASSERT_EQ(set_completion_setting(set, "popup.row", "short"), setting_status::ok);
	EXPECT_EQ(completion_setting(set, "popup.row", scratch), "{kind} {label:match}");
	EXPECT_EQ(completion_setting(set, "popup.columns", scratch), "kind;label")
		<< "a template's fields read back as columns";
	ASSERT_EQ(set_completion_setting(set, "popup.columns", "kind;label,description"), setting_status::ok);
	EXPECT_TRUE(set.popup.row.empty()) << "columns are the row again";
	// The columns' own template keeps the columns, so `popup.columns` reads as written.
	ASSERT_EQ(set_completion_setting(set, "popup.row", "medium"), setting_status::ok);
	EXPECT_TRUE(set.popup.row.empty());
	EXPECT_EQ(completion_setting(set, "popup.columns", scratch), "kind;label,description");
	EXPECT_EQ(set_completion_setting(set, "popup.row", "{kind}"), setting_status::bad_value);
	EXPECT_TRUE(set.popup.row.empty()) << "a refused value writes nothing";
}

// ===========================================================================
// The completion popup.
// ===========================================================================

namespace {

std::vector<std::string> lines_of(const cluster_pool& pool, const surface& screen) {
	std::vector<std::string> out;
	for (std::uint16_t row = 0; row < screen.rows(); ++row) {
		std::string one;
		for (std::uint16_t column = 0; column < screen.columns(); ++column) {
			const cell& c = screen.at(row, column);
			if (!c.glyph.is_continuation())
				one.append(pool.cluster_of(c.glyph));
		}
		while (!one.empty() && one.back() == ' ')
			one.pop_back();
		out.push_back(one);
	}
	return out;
}

std::vector<std::string> popup_rows(const state& s, const popup_settings& look, popup_picture& p) {
	draw_popup(p, s, &look);
	g_last = grid_of(p.pool, p.made.screen);
	return lines_of(p.pool, p.made.screen);
}

} // namespace

TEST(LeshperRowTemplatePopup, TheMediumPresetIsTheDefaultCellForCell) {
	const state s = mixed_state();
	const popup_settings medium = settings_with({{"popup.row", "medium"}});
	EXPECT_EQ(popup_print(s, &medium), 5881109231574996864u) << g_last;
	// Spelled with a second blank it is a template of its own, drawn by the
	// same program: only the gap moves.
	const popup_settings wider = settings_with({{"popup.row", "{kind} {label:match}  {description:extra}"}});
	ASSERT_FALSE(wider.row.empty());
	popup_picture before;
	const std::vector<std::string> plain = popup_rows(s, medium, before);
	popup_picture p;
	const std::vector<std::string> rows = popup_rows(s, wider, p);
	// The popup is at its width cap, so the wider gap comes out of the
	// narrowed description: git's loses one more cell.
	EXPECT_EQ(rows[2], plain[2]) << g_last;
	EXPECT_EQ(plain[4], "     c git       the stupid content tr…");
	EXPECT_EQ(rows[4], "     c git        the stupid content t…") << g_last;
}

TEST(LeshperRowTemplatePopup, MinimalShortAndLong) {
	const state s = mixed_state();
	popup_picture a;
	const std::vector<std::string> minimal = popup_rows(s, settings_with({{"popup.row", "minimal"}}), a);
	EXPECT_EQ(minimal[1], "       gawk") << "the label still starts under the word\n" << g_last;
	EXPECT_EQ(minimal[2], "       gbuiltin") << g_last;
	popup_picture b;
	const std::vector<std::string> shorter = popup_rows(s, settings_with({{"popup.row", "short"}}), b);
	EXPECT_EQ(shorter[2], "     c gbuiltin") << g_last;
	popup_picture c;
	const std::vector<std::string> longer =
		popup_rows(s, settings_with({{"popup.row", "long"}, {"popup.max_width", "1"}}), c);
	const std::string& builtin = longer[2];
	EXPECT_NE(builtin.find("command"), std::string::npos) << g_last;
	std::size_t times = 0;
	for (std::size_t at = builtin.find("builtin"); at != std::string::npos; at = builtin.find("builtin", at + 1))
		++times;
	EXPECT_EQ(times, 2u) << "#431: the label `gbuiltin` and the origin, not the origin again as the "
	                        "description\n"
	                     << g_last;
	EXPECT_NE(longer[6].find("directory"), std::string::npos) << g_last;
	EXPECT_EQ(longer[6].find("builtin"), std::string::npos) << g_last;
}

TEST(LeshperRowTemplatePopup, AffixesShowOnlyWithTheirFieldAndLiteralsAreColumns) {
	const state s = mixed_state();
	popup_picture p;
	const std::vector<std::string> rows =
		popup_rows(s, settings_with({{"popup.row", "{kind} │ {label:match::‹:›} {origin:extra::(:)}"}}), p);
	// The label's column - its prefix first - starts under the word, column 7.
	EXPECT_EQ(rows[1], "   c │ ‹gawk›") << "no origin, no parentheses\n" << g_last;
	EXPECT_EQ(rows[2], "   c │ ‹gbuiltin›   (builtin)") << g_last;
	EXPECT_EQ(rows[6], "   d │ ‹gdir›") << g_last;
	// The matched letter moved past the prefix: `g` is at column 8.
	const panel_pens& pens = default_panel_pens();
	const style band = layer_pen(pens[panel_role::selection], pens[panel_role::panel]);
	EXPECT_EQ(p.made.screen.at(1, 8).pen, layer_pen(pens[panel_role::match], layer_pen(pens[panel_role::selection_text], band)))
		<< "row 1 is selected\n" << g_last;
	EXPECT_EQ(p.made.screen.at(2, 8).pen, layer_pen(pens[panel_role::match], pens[panel_role::panel])) << g_last;
	EXPECT_EQ(p.made.screen.at(2, 7).pen, pens[panel_role::panel]) << "the prefix is not matched";
}

TEST(LeshperRowTemplatePopup, RolesStylesAndTheSelectionsOwnRolesStillApply) {
	panel_pens pens = default_panel_pens();
	pens[panel_role::panel] = style{color::of_default(), color::of_rgb(0x2c, 0x2c, 0x3d)};
	pens[panel_role::selection] = style{color::of_default(), color::of_rgb(0x39, 0x43, 0x69), attribute::bold};
	pens[panel_role::selection_text] = style{color::of_rgb(0xff, 0xff, 0xff)};
	pens[panel_role::selection_extra] = style{color::of_rgb(0xa5, 0xaf, 0xd0)};
	pens[panel_role::detail] = style{color::of_rgb(0x88, 0x8d, 0xa6)};
	state s = mixed_state();
	s.pager.selected = 1;
	const popup_settings look =
		settings_with({{"popup.row", "{kind} {label}  {origin:extra} {source:green}"}, {"popup.max_width", "1"}});
	popup_picture p;
	layout_input in = input_for(s, "$ ");
	in.frame_top = 2;
	in.popup_look = &look;
	in.component_pen[static_cast<std::size_t>(ui_component::popup)] = &pens;
	lay_out(p.pool, in, p.made);
	const surface& screen = p.made.screen;
	const std::string grid = grid_of(p.pool, screen);
	const style band = layer_pen(pens[panel_role::selection], pens[panel_role::panel]);
	// Row 2 is selected: `c gbuiltin   builtin   command`, the label from
	// column 7, the origin right-aligned in 18-25, the source in 27-35.
	EXPECT_EQ(screen.at(2, 7).pen, layer_pen(pens[panel_role::selection_text], band))
		<< "`{label}` without `match`: the `g` is plain text\n" << grid;
	EXPECT_EQ(screen.at(2, 19).pen, layer_pen(pens[panel_role::selection_extra], band)) << grid;
	const style green = parse_style("green").value;
	EXPECT_EQ(screen.at(2, 34).pen, layer_pen(green, layer_pen(pens[panel_role::selection_text], band)))
		<< "an inline style over the selected row's text\n" << grid;
	EXPECT_EQ(screen.at(3, 34).pen, layer_pen(green, pens[panel_role::panel])) << grid;
	EXPECT_EQ(screen.at(3, 19).pen, layer_pen(pens[panel_role::detail], pens[panel_role::panel])) << grid;
}

// ===========================================================================
// The history and directories panels.
// ===========================================================================

namespace {

std::vector<std::string> history_lines(state& s) {
	cluster_pool pool;
	layout made;
	layout_input in = input_for(s, "$ ");
	attach_panels(in, s, context_of(s).actions().panels);
	lay_out(pool, in, made);
	g_last = grid_of(pool, made.screen);
	return lines_of(pool, made.screen);
}

std::string option(state& s, std::uint32_t panel, std::string_view action, std::string_view name) {
	char value[512];
	std::size_t length = 0;
	EXPECT_EQ(lesh_panel_option_get(&context_of(s).actions(), panel, action.data(), action.size(),
	                                name.data(), name.size(), value, sizeof value, &length),
	          LESH_OK);
	return std::string{value, length};
}

bool starts(const std::string& row, std::string_view with) { return row.rfind(with, 0) == 0; }
bool ends(const std::string& row, std::string_view with) {
	return row.size() >= with.size() && row.compare(row.size() - with.size(), with.size(), with) == 0;
}

} // namespace

TEST(LeshperRowTemplateHistory, ThePresetsAreTheBuiltInLooksCellForCell) {
	{
		facts_host door{five()};
		state s = attached(door);
		ASSERT_EQ(set_option(s, LESH_PANEL_HISTORY, "history_search", "row", "short"), LESH_OK);
		run(s, "history_search");
		EXPECT_TRUE(s.picker.options.plain()) << "short is Ctrl-R's plain list";
		type(s, "git");
		EXPECT_EQ(panel_print(s), 5101058319327925832u) << g_last;
	}
	{
		facts_host door{five()};
		state s = attached(door);
		ASSERT_EQ(set_option(s, LESH_PANEL_HISTORY, "history_up", "row", "medium"), LESH_OK);
		run(s, "history_up");
		EXPECT_EQ(panel_print(s), 3677172198563667683u) << g_last;
	}
	{
		facts_host door{five()};
		state s = attached(door, 80);
		ASSERT_EQ(set_option(s, LESH_PANEL_HISTORY, "history_up", "row", "long"), LESH_OK);
		run(s, "history_up");
		type(s, "s");
		EXPECT_EQ(panel_print(s), 4458408969408454215u) << "long is every column\n" << g_last;
	}
}

TEST(LeshperRowTemplateHistory, TheAtuinLookWithAffixesLiteralsAndTheDurationScale) {
	facts_host door{five()};
	state s = attached(door);
	ASSERT_EQ(set_option(s, LESH_PANEL_HISTORY, "history_up", "row",
	                     "{duration} {age:extra::(:)} · {command:match} {exit:extra::exit }"),
	          LESH_OK);
	run(s, "history_up");
	const std::vector<std::string> rows = history_lines(s);
	EXPECT_TRUE(starts(rows[14], "> 1  2.4s (5m ago) · git push")) << g_last;
	EXPECT_TRUE(ends(rows[14], " exit 0")) << g_last;
	EXPECT_TRUE(starts(rows[13], "  2 1m01s (1h ago) · make test")) << g_last;
	EXPECT_TRUE(ends(rows[13], " exit 2")) << g_last;
	EXPECT_TRUE(starts(rows[10], "  5       (2d ago) · git status")) << "an unknown duration is blank\n" << g_last;
	// Read back: the template as compiled, and its fields as `columns`.
	EXPECT_EQ(option(s, LESH_PANEL_HISTORY, "history_up", "row"),
	          "{duration} {age:extra::(:)} · {command:match} {exit:extra::exit }");
	EXPECT_EQ(option(s, LESH_PANEL_HISTORY, "history_up", "columns"), "duration,age,command,exit");
	EXPECT_EQ(option(s, LESH_PANEL_HISTORY, "history_search", "row"), "{command:match}")
		<< "Ctrl-R's own set is untouched";
}

namespace {

// The pen on `row`, `column` of history_up drawn with `row_text` (empty: its
// built-in look).
style history_pen(std::string_view row_text, std::uint16_t row, std::uint16_t column) {
	facts_host door{five()};
	state s = attached(door);
	if (!row_text.empty())
		EXPECT_EQ(set_option(s, LESH_PANEL_HISTORY, "history_up", "row", row_text), LESH_OK);
	run(s, "history_up");
	cluster_pool pool;
	layout made;
	layout_input in = input_for(s, "$ ");
	attach_panels(in, s, context_of(s).actions().panels);
	lay_out(pool, in, made);
	g_last = grid_of(pool, made.screen);
	return made.screen.at(row, column).pen;
}

} // namespace

TEST(LeshperRowTemplateHistory, TheDurationKeepsItsScaleUnlessARoleIsNamed) {
	// Row 13 is `  2 1m01s ...`, not selected; column 4 is the duration's.
	const style built_in = history_pen("", 13, 4);
	const style age = history_pen("", 13, 10);
	EXPECT_EQ(history_pen("{duration::::s} {command:match}", 13, 4), built_in)
		<< "1m01s on the scale, affixed or not\n" << g_last;
	EXPECT_EQ(history_pen("{duration:extra} {age:extra} {command:match}", 13, 4), age)
		<< "a named role replaces the scale: the duration wears the age's pen\n" << g_last;
	EXPECT_NE(age, built_in);
}

TEST(LeshperRowTemplateHistory, ColumnsAndRowAreOneOptionLayeredAsOne) {
	facts_host door{five()};
	state s = attached(door);
	// The panel's defaults say a template; history_up's own set says columns,
	// and wins whole.
	ASSERT_EQ(set_option(s, LESH_PANEL_HISTORY, "", "row", "long"), LESH_OK);
	ASSERT_EQ(set_option(s, LESH_PANEL_HISTORY, "history_up", "columns", "age,command"), LESH_OK);
	EXPECT_EQ(option(s, LESH_PANEL_HISTORY, "history_up", "row"), "{age:extra} {command:match}");
	EXPECT_EQ(option(s, LESH_PANEL_HISTORY, "history_search", "row"),
	          row_preset_spelling(row_fields::history, "long"));
	EXPECT_EQ(set_option(s, LESH_PANEL_HISTORY, "history_up", "row", "{path}"), LESH_ERR_INVAL)
		<< "the history panel has no `path` field";
}

TEST(LeshperRowTemplateDirectories, PathIsTheRowsTextAndItsPresetIsThePlainList) {
	{
		facts_host door{{{"/src/lesh"}, {"/src/lesh/build"}, {"/tmp"}}};
		state s = attached(door);
		ASSERT_EQ(set_option(s, LESH_PANEL_DIRECTORIES, "", "row", "{path:match}"), LESH_OK);
		ASSERT_EQ(context_of(s).loop().open_picker(s, LESH_PICKER_DIRECTORIES, "src"), LESH_OK);
		EXPECT_TRUE(s.picker.options.plain());
		EXPECT_EQ(panel_print(s), 8274846909226003401u) << g_last;
	}
	{
		facts_host door{{{"/src/lesh"}, {"/src/lesh/build"}, {"/tmp"}}};
		state s = attached(door);
		ASSERT_EQ(set_option(s, LESH_PANEL_DIRECTORIES, "", "row", "{literal:extra::cd} {path:match::‹:›}"),
		          LESH_OK);
		EXPECT_EQ(option(s, LESH_PANEL_DIRECTORIES, "", "row"), "{literal:extra::cd} {path:match::‹:›}");
		ASSERT_EQ(context_of(s).loop().open_picker(s, LESH_PICKER_DIRECTORIES, "src"), LESH_OK);
		const std::vector<std::string> rows = history_lines(s);
		EXPECT_EQ(rows[2], "> cd ‹/src/lesh›") << g_last;
		EXPECT_EQ(rows[3], "  cd ‹/src/lesh/build›") << g_last;
	}
	facts_host door{std::vector<fact_entry>{}};
	state s = attached(door);
	EXPECT_EQ(set_option(s, LESH_PANEL_DIRECTORIES, "", "row", "{cwd}"), LESH_ERR_INVAL);
	EXPECT_EQ(set_option(s, LESH_PANEL_DIRECTORIES, "", "row", "medium"), LESH_OK);
	EXPECT_EQ(option(s, LESH_PANEL_DIRECTORIES, "", "row"), "{path:match}");
}

// ===========================================================================
// Part 2 (#431): width rules in the type slot, the truncation order, groups.
// ===========================================================================

TEST(LeshperRowTemplateLanguage, TheTypeSlotIsAWidthRule) {
	const row_template row =
		compiled("{kind::3} {label:match:min=4 max=40% shrink=2} {description:extra:fill cut} {source::ellipsis}");
	ASSERT_EQ(row.count, 4u);
	EXPECT_EQ(row.items[0].width.cells, 3u);
	EXPECT_EQ(row.items[1].min.cells, 4u);
	EXPECT_EQ(row.items[1].max.permille, 400u);
	EXPECT_EQ(row.items[1].shrink, 2u);
	EXPECT_TRUE(row.items[2].fill);
	EXPECT_EQ(row.items[2].cut, row_cut::cut);
	EXPECT_EQ(row.items[3].cut, row_cut::ellipsis);
	EXPECT_EQ(compiled("{label::25%}").items[0].width.permille, 250u);
	EXPECT_FALSE(compiled("{label}").items[0].typed());
	// Spelled canonically: width, min, max, fill, the ending, shrink.
	EXPECT_EQ(spell(compiled("{label:match:shrink=3   max=9 min=2}")), "{label:match:min=2 max=9 shrink=3}");
	EXPECT_EQ(spell(compiled("{label:::<}")), "{label:::<}");
	EXPECT_EQ(spell(compiled("{label::cut:<:>}")), "{label::cut:<:>}");
	for (const std::string_view text : {
	         "{kind::3} {label:match:min=4 max=40% shrink=2} {description:extra:fill cut}",
	         "{label::100%:‹:›}",
	     }) {
		const row_template once = compiled(text);
		EXPECT_EQ(compiled(spell(once)), once) << text << " -> " << spell(once);
		EXPECT_EQ(spell(once), text) << "canonical already";
	}
	// Refused, at the failing word.
	EXPECT_EQ(refused("{label::12 fill}").error, row_error::bad_type) << "a fixed width does not fill";
	EXPECT_EQ(refused("{label::max=3 wide}").at, 14u);
	EXPECT_EQ(refused("{label::shrink=0}").error, row_error::bad_type);
	EXPECT_EQ(refused("{label::shrink=10}").error, row_error::bad_type);
	EXPECT_EQ(refused("{label::101%}").error, row_error::bad_type);
	EXPECT_EQ(refused("{label::0}").error, row_error::bad_type);
	EXPECT_EQ(refused("{label::1000}").error, row_error::bad_type);
	EXPECT_EQ(refused("{label::min=3 min=4}").error, row_error::bad_type);
	EXPECT_EQ(refused("{label::cut ellipsis}").error, row_error::bad_type);
	EXPECT_EQ(refused("{label::max=}").error, row_error::bad_type);
	EXPECT_EQ(refused("{literal:red:5:x}").error, row_error::literal_takes_no_type);
}

TEST(LeshperRowTemplateLanguage, GroupsNestHoldAFieldAndSpellBack) {
	const row_template row = compiled("{kind} {label:match}( · {description:extra}( [{source}]))");
	ASSERT_EQ(row.count, 7u);
	EXPECT_EQ(row.groups, 2u);
	EXPECT_EQ(row.items[1].gap, 1u) << "the blank before the group is the label's gap";
	EXPECT_EQ(row.items[0].within, row_no_group);
	EXPECT_EQ(row.items[1].within, row_no_group);
	EXPECT_EQ(row.items[2].within, 0u);   // ·
	EXPECT_EQ(row.items[3].within, 0u);   // description
	EXPECT_EQ(row.items[4].within, 1u);   // [
	EXPECT_EQ(row.items[5].within, 1u);   // source
	EXPECT_EQ(row.outer[0], row_no_group);
	EXPECT_EQ(row.outer[1], 0u);
	// Which groups a row shows: a field with a value shows its groups and the
	// ones around them.
	const auto has = [](std::initializer_list<popup_field> valued) {
		return [valued](std::uint8_t field) {
			for (const popup_field one : valued)
				if (static_cast<std::uint8_t>(one) == field)
					return true;
			return false;
		};
	};
	EXPECT_EQ(row.shown_groups(has({popup_field::label})), 0u);
	EXPECT_EQ(row.shown_groups(has({popup_field::description})), 1u);
	EXPECT_EQ(row.shown_groups(has({popup_field::source})), 3u) << "the inner group shows the outer one";
	EXPECT_TRUE(row_template::hidden(row.items[4], 1u));
	EXPECT_FALSE(row_template::hidden(row.items[1], 0u));
	for (const std::string_view text : {
	         "{kind} {label:match}( · {description:extra}( [{source}]))",
	         "({kind}) {label}",
	         "{label}({source})({origin})",
	         "{label} (\\( {source} \\))",
	     }) {
		const row_template once = compiled(text);
		EXPECT_EQ(compiled(spell(once)), once) << text << " -> " << spell(once);
	}
	EXPECT_EQ(spell(compiled("{label}( · {description:extra})")), "{label} (· {description:extra})")
		<< "canonical: a group opens after the gap before it";
	EXPECT_EQ(refused("{label})").error, row_error::unbalanced_group);
	EXPECT_EQ(refused("{label} ( · )").error, row_error::empty_group);
	EXPECT_EQ(refused("{label} ( · )").at, 8u);
	EXPECT_EQ(refused("{label} (({source}) x").error, row_error::unclosed_group);
	EXPECT_EQ(refused("{label} (({source}) x").at, 8u);
}

TEST(LeshperRowTemplatePopup, AGroupGoesBlankOnARowWhereItsFieldsAreEmpty) {
	const state s = mixed_state();
	popup_picture p;
	const std::vector<std::string> rows =
		popup_rows(s, settings_with({{"popup.row", "{kind} {label:match}( · {origin:extra})"}}), p);
	EXPECT_EQ(rows[1], "     c gawk") << "no origin: no `·` either\n" << g_last;
	// The origin right-aligned, as ever; the `·` a column of its own.
	EXPECT_EQ(rows[2], "     c gbuiltin  ·  builtin") << g_last;
	EXPECT_EQ(rows[3], "     c gfunc     · function") << g_last;
	EXPECT_EQ(rows[6], "     d gdir") << g_last;
	// Shown on no row, the group takes its literal column out: files only.
	const std::vector<offered> files{
		{"gfile.txt", pager_kind::file, pager_origin::none, {{0, 1}}},
		{"glob.c", pager_kind::file, pager_origin::none, {{0, 1}}},
	};
	const state plain = popup_state("echo g", 5, files);
	popup_picture with;
	const std::vector<std::string> grouped =
		popup_rows(plain, settings_with({{"popup.row", "{kind} {label:match}( · {origin:extra})"}}), with);
	popup_picture without;
	const std::vector<std::string> bare = popup_rows(plain, settings_with({{"popup.row", "short"}}), without);
	EXPECT_EQ(grouped, bare) << g_last;
}

TEST(LeshperRowTemplatePopup, WidthRulesFixCapRaiseAndFill) {
	const state s = mixed_state();
	// `max`: the label is cut at four cells, with `…` by default.
	popup_picture a;
	const std::vector<std::string> capped =
		popup_rows(s, settings_with({{"popup.row", "{kind} {label:match:max=4} {origin:extra}"}}), a);
	EXPECT_EQ(capped[2], "     c gbu…  builtin") << g_last;
	EXPECT_EQ(capped[1], "     c gawk") << g_last;
	// `cut` ends it without one.
	popup_picture b;
	const std::vector<std::string> cut =
		popup_rows(s, settings_with({{"popup.row", "{kind} {label:match:max=4 cut} {origin:extra}"}}), b);
	EXPECT_EQ(cut[2], "     c gbui  builtin") << g_last;
	// A fixed width pads a short column too; `min` raises one.
	popup_picture c;
	const std::vector<std::string> fixed =
		popup_rows(s, settings_with({{"popup.row", "{kind} {label:match:12} {origin:extra:min=10}"}}), c);
	EXPECT_EQ(fixed[2], "     c gbuiltin        builtin") << g_last;
	// `fill`: the popup reaches its cap, and the fill column takes the room.
	popup_picture d;
	const std::vector<std::string> filled =
		popup_rows(s, settings_with({{"popup.row", "{kind} {label:match:fill} {origin:extra}"},
		                             {"popup.max_width", "40"}}),
		           d);
	popup_picture e;
	const std::vector<std::string> natural =
		popup_rows(s, settings_with({{"popup.row", "{kind} {label:match} {origin:extra}"},
		                             {"popup.max_width", "40"}}),
		           e);
	EXPECT_GT(filled[2].size(), natural[2].size()) << g_last;
	EXPECT_TRUE(ends(filled[2], " builtin")) << g_last;
}

TEST(LeshperRowTemplatePopup, TheTruncationOrderIsTheShrinkRanks) {
	// 30 columns: the description has to give, and by default it does.
	const state s = mixed_state(30);
	popup_picture a;
	const std::vector<std::string> by_default =
		popup_rows(s, settings_with({{"popup.row", "{kind} {label:match} {description:extra}"}}), a);
	EXPECT_NE(by_default[4].find("git "), std::string::npos) << g_last;
	EXPECT_NE(by_default[4].find("…"), std::string::npos) << "the description is narrowed\n" << g_last;
	// The label first: it narrows to one cell before the description gives.
	popup_picture b;
	const std::vector<std::string> label_first =
		popup_rows(s, settings_with({{"popup.row", "{kind} {label:match:shrink=1} {description:extra}"}}), b);
	EXPECT_EQ(label_first[4], "     c g the stupid …") << g_last;
	EXPECT_EQ(by_default[4].find("the stupid"), std::string::npos) << "the label kept, the description gave";
	// `min` holds a column: the label keeps five cells and the description,
	// ranked after it, is what gives.
	popup_picture c;
	const std::vector<std::string> held = popup_rows(
		s, settings_with({{"popup.row", "{kind} {label:match:shrink=1 min=5} {description:extra:shrink=2}"}}), c);
	EXPECT_NE(held[2].find("gbui…"), std::string::npos) << g_last;
}

TEST(LeshperRowTemplatePopup, WideCharactersNarrowByCellsNotBytes) {
	const std::vector<offered> list{
		{"日本語のファイル", pager_kind::file, pager_origin::none, {{0, 3}}},
		{"🎉party", pager_kind::file, pager_origin::none, {}},
		{"ascii", pager_kind::file, pager_origin::none, {}},
	};
	const state s = popup_state("echo ", 5, list);
	popup_picture p;
	const std::vector<std::string> rows =
		popup_rows(s, settings_with({{"popup.row", "{kind} {label:match:max=6} {source:extra}"}}), p);
	// Six cells: two wide letters, a blank and `…` (a third letter would be
	// seven); the emoji, three letters and `…`.
	EXPECT_NE(rows[1].find("日本 … file"), std::string::npos) << "the `…` takes the column's last cell\n" << g_last;
	EXPECT_NE(rows[2].find("🎉par… file"), std::string::npos) << g_last;
	EXPECT_NE(rows[3].find("ascii  file"), std::string::npos) << g_last;
	// Every row's source starts on the same cell.
	const surface& screen = p.made.screen;
	std::vector<int> at;
	for (std::uint16_t row = 1; row <= 3; ++row)
		for (std::uint16_t column = 0; column + 1 < screen.columns(); ++column)
			if (p.pool.cluster_of(screen.at(row, column).glyph) == "f"
			    && p.pool.cluster_of(screen.at(row, column + 1).glyph) == "i") {
				at.push_back(column);
				break;
			}
	ASSERT_EQ(at.size(), 3u) << g_last;
	EXPECT_EQ(at[0], at[1]) << g_last;
	EXPECT_EQ(at[1], at[2]) << g_last;
}

TEST(LeshperRowTemplateHistory, GroupsWidthRulesAndShrinkInThePanel) {
	{
		facts_host door{five()};
		state s = attached(door);
		ASSERT_EQ(set_option(s, LESH_PANEL_HISTORY, "history_up", "row", "{command:match}( · {duration})"),
		          LESH_OK);
		run(s, "history_up");
		const std::vector<std::string> rows = history_lines(s);
		EXPECT_NE(rows[14].find("git push"), std::string::npos) << g_last;
		EXPECT_NE(rows[14].find(" · "), std::string::npos) << g_last;
		EXPECT_NE(rows[10].find("git status"), std::string::npos) << g_last;
		EXPECT_EQ(rows[10].find("·"), std::string::npos) << "an unknown duration hides its group\n" << g_last;
		EXPECT_EQ(option(s, LESH_PANEL_HISTORY, "history_up", "row"), "{command:match} (· {duration})");
	}
	{
		// A fixed width with `…`.
		facts_host door{five()};
		state s = attached(door);
		ASSERT_EQ(set_option(s, LESH_PANEL_HISTORY, "history_up", "row", "{command:match:6 ellipsis} {exit:extra}"),
		          LESH_OK);
		run(s, "history_up");
		const std::vector<std::string> rows = history_lines(s);
		EXPECT_TRUE(starts(rows[11], "  4 cargo… ")) << g_last;
		EXPECT_TRUE(starts(rows[13], "  2 make … ")) << g_last;
	}
	// Which column gives: the last by default, a ranked one first.
	const auto widths = [](std::string_view row_text) {
		facts_host door{{{"0123456789abcdefghij", 300, 2'400, 0, "/0123456789/abcdefghij"}}};
		state s = attached(door, 36);
		EXPECT_EQ(set_option(s, LESH_PANEL_HISTORY, "history_up", "row", row_text), LESH_OK);
		run(s, "history_up");
		const std::vector<std::string> rows = history_lines(s);
		return rows[14];
	};
	const std::string last_gives = widths("{cwd:extra:min=22} {command:match:min=22}");
	EXPECT_NE(last_gives.find("/0123456789/abcdefghij"), std::string::npos) << last_gives;
	const std::string cwd_gives = widths("{cwd:extra:min=22 shrink=1} {command:match:min=22}");
	EXPECT_NE(cwd_gives.find("0123456789abcdefghij"), std::string::npos) << cwd_gives;
	EXPECT_EQ(cwd_gives.find("/0123456789/abcdefghij"), std::string::npos) << cwd_gives;
}
