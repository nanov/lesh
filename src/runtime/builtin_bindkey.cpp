// zsh's `bindkey` and `zle` (#369, absorbing #298), over lesh's keymaps.
//
// Both reach the editor through `binding_console` and by no other route, as
// `bind` does (builtins.h says why the indirection exists). Everything zsh-
// shaped is translated HERE, at bind time, by zle.h's tables: a key string
// becomes bytes, a keymap name becomes lesh's, a widget name becomes an action.
// The console decodes the bytes into key events and writes the same row `bind`
// writes, so a keypress costs what it always did.
//
// WHAT A NAME RESOLVES TO, in order:
//   1. a widget zle.h maps to a lesh action (`backward-kill-word`);
//   2. a widget `zle -N` defined, which runs its shell function;
//   3. a lesh action by its own name (`accept_suggestion_or_end_of_line`);
//   4. a zsh widget lesh has no equivalent for: refused, with the reason, and
//      the key keeps what it had;
//   5. anything else: bound to a user widget nothing has defined yet, as zsh
//      binds any name - `zle -N` may define it later, and until then the key
//      does nothing.
// (1) before (2) so that the keymap says which action the key is, whoever runs
// it: a widget of zsh's own that `zle -N` gives a function takes the action's
// keys from there (#488, `leshper_binding_console::take_keys`).

#include "runtime/builtins.h"
#include "runtime/diagnostic.h"
#include "runtime/output_sink.h"
#include "runtime/shell_state.h"
#include "runtime/zle.h"
#include "substrate/args.h"
#include "leshtl/decimal.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <string_view>
#include <utility>

namespace lesh::runtime {

namespace {

using outcome = binding_console::outcome;

struct bindkey_opts {
	bool emacs = false;          // -e
	bool vi = false;             // -v
	bool vicmd = false;          // -a
	std::string_view keymap{};   // -M KEYMAP
	bool list_keymaps = false;   // -l
	bool as_commands = false;    // -L
	bool remove = false;         // -r
	bool string = false;         // -s
	bool range = false;          // -R
	bool link = false;           // -A
	bool create = false;         // -N
	bool prefix = false;         // -p
};

constexpr auto kBindkey = args::spec<bindkey_opts>(
	args::option{'e', args::field<&bindkey_opts::emacs>},
	args::option{'v', args::field<&bindkey_opts::vi>},
	args::option{'a', args::field<&bindkey_opts::vicmd>},
	args::option{'M', args::field<&bindkey_opts::keymap>, args::value("KEYMAP")},
	args::option{'l', args::field<&bindkey_opts::list_keymaps>},
	args::option{'L', args::field<&bindkey_opts::as_commands>},
	args::option{'r', args::field<&bindkey_opts::remove>},
	args::option{'s', args::field<&bindkey_opts::string>},
	args::option{'R', args::field<&bindkey_opts::range>},
	args::option{'A', args::field<&bindkey_opts::link>},
	args::option{'N', args::field<&bindkey_opts::create>},
	args::option{'p', args::field<&bindkey_opts::prefix>});

builtin_result failed(int status = 1) {
	return {status, control_flow::normal, status, failure_kind::operational};
}

void flush(const shell_state& state, const tl::small_string& out) {
	if (!out.empty())
		output_sink{state.captured_output()}.put(out.view());
}

// `main` is whichever of emacs and viins `set -o vi` selects.
[[nodiscard]] std::string_view main_keymap(const shell_state& state) noexcept {
	return state.opts().vi ? std::string_view{"vi_insert"} : std::string_view{"emacs"};
}

// A keymap name as `-M` and `-N` take it - zsh's, `main`, or lesh's own - into
// lesh's. Empty when no such keymap exists.
[[nodiscard]] std::string_view resolve_keymap(const shell_state& state,
                                              const binding_console& console,
                                              std::string_view name) {
	if (name == "main")
		return main_keymap(state);
	if (const std::string_view lesh = zle::lesh_keymap_name(name); !lesh.empty())
		return lesh;
	// zsh's own names lesh lacks are zsh's error, even where lesh has a keymap
	// spelled the same.
	if (name == "command" || name == ".safe")
		return {};
	return console.has_keymap(name) ? name : std::string_view{};
}

// The name a listing gives a lesh keymap.
[[nodiscard]] std::string_view listed_keymap(std::string_view lesh) noexcept {
	const std::string_view zsh = zle::zsh_keymap_name(lesh);
	return zsh.empty() ? lesh : zsh;
}

// How a listing writes what an action is: a macro's string, a widget's name,
// a `bind -x` function's name, zsh's widget for the action, or lesh's name.
struct shown {
	bool macro = false;
	bool unbound = false;  // as zsh has it: undefined-key, and in no list
	tl::small_string text;
};

shown show_action(const binding_console& console, std::string_view action,
                  std::string_view keymap) {
	shown out;
	if (action.empty()) {
		out.unbound = true;
		out.text = "undefined-key";
		return out;
	}
	switch (console.made_by(action, out.text)) {
	case binding_console::maker::macro: out.macro = true; return out;
	case binding_console::maker::widget: return out;
	case binding_console::maker::none: break;
	}
	if (console.function_of(action, out.text))
		return out;
	const std::string_view widget = zle::listed_widget(action, zle::family_of(keymap));
	// A MOTION IS NOT IN zsh's viopp: it falls through to vicmd there. zsh-vi-mode
	// takes whatever stands in that map for a motion of the user's own (#488).
	if (keymap == "vi_operator_pending" && !widget.starts_with("select-") &&
	    widget != "up-line" && widget != "down-line" && widget != "vi-cmd-mode") {
		out.unbound = true;
		out.text = "undefined-key";
		return out;
	}
	out.text.assign(widget.empty() ? action : widget);
	return out;
}

// One line of a listing.
struct listing {
	bool as_commands = false;
	std::string_view flag;   // `-a` or `-M name`, printed by -L; empty for main

	void line(tl::small_string& out, std::string_view from, std::string_view to,
	          const shown& what) const {
		if (as_commands) {
			out += "bindkey ";
			if (!to.empty())
				out += "-R ";
			if (!flag.empty()) {
				out += flag;
				out += ' ';
			}
			if (what.macro)
				out += "-s ";
		}
		tl::small_string keys;
		zle::render_keys(from, keys);
		zle::quote(keys, out);
		if (!to.empty()) {
			keys.clear();
			zle::render_keys(to, keys);
			out += '-';
			zle::quote(keys, out);
		}
		out += ' ';
		if (what.macro) {
			keys.clear();
			zle::render_keys(what.text, keys);
			zle::quote(keys, out);
		} else {
			out += what.text;
		}
		out += '\n';
	}
};

// Every binding of `keymap`, zsh's way: sorted by the bytes, and a run of
// single keys one after another bound alike written as a range. With `under`,
// `-p`'s: only what begins with it and is longer.
void list_keymap(const binding_console& console, std::string_view keymap,
                 const listing& how, tl::small_string& out, std::string_view under = {}) {
	tl::vector<std::pair<tl::small_string, tl::small_string>> rows;
	(void)console.list_bytes(keymap, rows);
	if (!under.empty()) {
		std::size_t kept = 0;
		for (std::size_t i = 0; i < rows.size(); ++i)
			if (rows[i].first.size() > under.size() && rows[i].first.view().starts_with(under)) {
				if (kept != i)
					rows[kept] = std::move(rows[i]);
				++kept;
			}
		rows.resize(kept);
	}
	for (std::size_t i = 0; i < rows.size();) {
		std::size_t last = i;
		if (rows[i].first.size() == 1)
			while (last + 1 < rows.size() && rows[last + 1].first.size() == 1
			       && static_cast<unsigned char>(rows[last + 1].first[0])
			              == static_cast<unsigned char>(rows[last].first[0]) + 1
			       && rows[last + 1].second == rows[i].second)
				++last;
		if (const shown what = show_action(console, rows[i].second, keymap); !what.unbound)
			how.line(out, rows[i].first, last == i ? std::string_view{} : rows[last].first.view(),
			         what);
		i = last + 1;
	}
}

// What `name` binds to in a keymap of family `in` (the order at the top of
// this file). False when the name is a zsh widget lesh lacks, having said so
// unless `quiet`.
[[nodiscard]] bool resolve_widget(binding_console& console, std::string_view name,
                                  zle::family in, bool quiet, tl::small_string& action) {
	const zle::widget_answer answer = zle::widget(name, in);
	switch (answer.what) {
	case zle::widget_answer::kind::mapped:
		action.assign(answer.action);
		return true;
	case zle::widget_answer::kind::unbind:
		action.clear();
		return true;
	case zle::widget_answer::kind::unmapped:
	case zle::widget_answer::kind::unknown:
		break;
	}
	if (console.widget_defined(name))
		return console.widget_action(name, action);
	if (answer.what == zle::widget_answer::kind::unmapped) {
		if (quiet)
			return false;
		report("bindkey: %.*s: no lesh equivalent for this zsh widget",
		       static_cast<int>(name.size()), name.data());
		return false;
	}
	// A lesh action by its own name; else a widget nothing defined yet.
	tl::vector<tl::small_string> actions;
	console.action_names(actions);
	if (std::binary_search(actions.begin(), actions.end(), tl::small_string{name}))
		action.assign(name);
	else if (!console.widget_action(name, action)) {
		report("bindkey: %.*s: cannot make the widget", static_cast<int>(name.size()),
		       name.data());
		return false;
	}
	return true;
}

// `-R`'s operand: two keys and a `-` between them, as bytes.
[[nodiscard]] bool parse_range(std::string_view text, unsigned char& first,
                               unsigned char& last) {
	tl::small_string bytes;
	zle::parse_keys(text, bytes);
	if (bytes.size() != 3 || bytes[1] != '-') {
		report("bindkey: malformed key range `%.*s'", static_cast<int>(text.size()),
		       text.data());
		return false;
	}
	first = static_cast<unsigned char>(bytes[0]);
	last = static_cast<unsigned char>(bytes[2]);
	return true;
}

// Binds one KEY operand (a range under -R) to `action`. The status.
int bind_operand(binding_console& console, std::string_view keymap, std::string_view key,
                 bool range, std::string_view action) {
	tl::small_string bytes;
	if (range) {
		unsigned char first = 0;
		unsigned char last = 0;
		if (!parse_range(key, first, last))
			return 1;
		for (unsigned c = first; c <= last; ++c) {
			bytes.assign(1, static_cast<char>(c));
			(void)console.bind_bytes(keymap, bytes, action);
		}
		return 0;
	}
	zle::parse_keys(key, bytes);
	if (bytes.empty()) {
		report("bindkey: cannot bind to an empty key sequence");
		return 1;
	}
	switch (console.bind_bytes(keymap, bytes, action)) {
	case outcome::ok: return 0;
	case outcome::bad_notation:
		report("bindkey: %.*s: not a key lesh can read", static_cast<int>(key.size()),
		       key.data());
		return 1;
	case outcome::no_such_action:
		report("bindkey: %.*s: no such action", static_cast<int>(action.size()),
		       action.data());
		return 1;
	case outcome::no_such_keymap: return 1;
	}
	return 1;
}

builtin_result bindkey_keymaps(shell_state& state, const binding_console& console,
                               bool as_commands, char** names) {
	tl::small_string out;
	const auto line = [&](std::string_view lesh) {
		const std::string_view name = listed_keymap(lesh);
		if (as_commands)
			out.append("bindkey -N ").append(name).push_back('\n');
		else
			out.append(name).push_back('\n');
	};
	const auto main_line = [&] {
		if (as_commands)
			out.append("bindkey -A ").append(listed_keymap(main_keymap(state))).append(" main\n");
		else
			out += "main\n";
	};
	int status = 0;
	if (*names != nullptr) {
		for (; *names != nullptr; ++names) {
			const std::string_view name{*names};
			const std::string_view lesh = resolve_keymap(state, console, name);
			if (lesh.empty()) {
				report("bindkey: no such keymap `%.*s'", static_cast<int>(name.size()),
				       name.data());
				status = 1;
			} else if (name == "main") {
				main_line();
			} else {
				line(lesh);
			}
		}
		flush(state, out);
		return status == 0 ? builtin_result{0} : failed();
	}
	tl::vector<tl::small_string> lesh_names;
	console.keymap_names(lesh_names);
	tl::vector<tl::small_string> listed;
	for (const tl::small_string& one : lesh_names)
		listed.emplace_back(listed_keymap(one));
	listed.emplace_back("main");
	std::sort(listed.begin(), listed.end());
	for (const tl::small_string& one : listed) {
		if (one == "main")
			main_line();
		else if (as_commands)
			out.append("bindkey -N ").append(one).push_back('\n');
		else
			out.append(one).push_back('\n');
	}
	flush(state, out);
	return {0};
}

} // namespace

builtin_result builtin_bindkey(shell_state& state, char** argv) {
	const auto parsed = args::parse(kBindkey, argv, state.like_zsh());
	if (parsed.err)
		return {report_option_error("bindkey", parsed.err)};
	const bindkey_opts& o = parsed.opts;
	char** operands = parsed.rest;
	std::size_t count = 0;
	while (operands[count] != nullptr)
		++count;

	const int selections = int{o.emacs} + int{o.vi} + int{o.vicmd} + int{!o.keymap.empty()};
	if (selections > 1) {
		report("bindkey: incompatible keymap selection options");
		return failed();
	}
	const int operations = int{o.list_keymaps} + int{o.remove} + int{o.string} + int{o.link}
	                       + int{o.create};
	if (operations > 1) {
		report("bindkey: incompatible operation selection options");
		return failed();
	}

	// `-e` and `-v` select the keymap AND make it main, which is lesh's
	// `set -o emacs` / `set -o vi` - one option, whichever door set it.
	if (o.emacs)
		(void)state.set_option("emacs", true, {});
	if (o.vi)
		(void)state.set_option("vi", true, {});
	// That alone is all `bindkey -e` does: it lists nothing, `-L` or not.
	if ((o.emacs || o.vi) && count == 0 && operations == 0)
		return {0};

	binding_console* const console = state.console();
	if (console == nullptr) {
		report("bindkey: no line editor in this shell");
		return failed();
	}

	if (o.list_keymaps)
		return bindkey_keymaps(state, *console, o.as_commands, operands);

	if (o.link) {
		// zsh links any keymap to any name. lesh's mode is the one link it
		// has: `-A emacs main` and `-A viins main` are `-e` and `-v`.
		if (count != 2) {
			report("bindkey: -A takes two keymaps");
			return failed();
		}
		const std::string_view from = resolve_keymap(state, *console, operands[0]);
		if (from.empty()) {
			report("bindkey: no such keymap `%s'", operands[0]);
			return failed();
		}
		if (std::string_view{operands[1]} != "main"
		    || (from != "emacs" && from != "vi_insert")) {
			report("bindkey: -A: lesh links only emacs or viins to main");
			return failed();
		}
		(void)state.set_option(from == "emacs" ? "emacs" : "vi", true, {});
		return {0};
	}

	if (o.create) {
		if (count < 1 || count > 2) {
			report("bindkey: -N takes a keymap and at most one to copy");
			return failed();
		}
		const std::string_view name{operands[0]};
		if (name == "main" || !zle::lesh_keymap_name(name).empty()) {
			report("bindkey: keymap `%.*s' is protected", static_cast<int>(name.size()),
			       name.data());
			return failed();
		}
		std::string_view from;
		if (count == 2) {
			from = resolve_keymap(state, *console, operands[1]);
			if (from.empty()) {
				report("bindkey: no such keymap `%s'", operands[1]);
				return failed();
			}
		}
		(void)console->create_keymap(name, from);
		return {0};
	}

	// The keymap the rest acts on.
	std::string_view keymap = main_keymap(state);
	tl::small_string flag;   // what -L prints for it
	if (o.emacs)
		keymap = "emacs";
	else if (o.vi)
		keymap = "vi_insert";
	else if (o.vicmd) {
		keymap = "vi_command";
		flag = "-a";
	} else if (!o.keymap.empty()) {
		keymap = resolve_keymap(state, *console, o.keymap);
		if (keymap.empty()) {
			report("bindkey: no such keymap `%.*s'", static_cast<int>(o.keymap.size()),
			       o.keymap.data());
			return failed();
		}
		if (o.keymap != "main") {
			const std::string_view name = listed_keymap(keymap);
			if (name == "vicmd")
				flag = "-a";
			else
				flag.append("-M ").append(name);
		}
	}
	const zle::family in = zle::family_of(keymap);

	// `-p PREFIX`: the bindings that begin with it; `-rp` removes them.
	if (o.prefix) {
		if (count == 0) {
			report_zsh("bindkey", "option -p requires a prefix string");
			return failed();
		}
		const listing how{o.as_commands, flag.view()};
		tl::small_string out;
		for (std::size_t i = 0; i < count; ++i) {
			tl::small_string under;
			zle::parse_keys(operands[i], under);
			if (!o.remove) {
				list_keymap(*console, keymap, how, out, under);
				continue;
			}
			tl::vector<std::pair<tl::small_string, tl::small_string>> rows;
			(void)console->list_bytes(keymap, rows);
			for (const auto& [bytes, action] : rows)
				if (bytes.size() > under.size() && bytes.view().starts_with(under))
					(void)console->bind_bytes(keymap, bytes, {});
		}
		flush(state, out);
		return {0};
	}

	if (o.remove) {
		if (count == 0) {
			report("bindkey: not enough arguments for -r");
			return failed();
		}
		int status = 0;
		for (std::size_t i = 0; i < count; ++i)
			status |= bind_operand(*console, keymap, operands[i], o.range, {});
		return status == 0 ? builtin_result{0} : failed();
	}

	if (o.string) {
		if (count < 2 || count % 2 != 0) {
			report(count < 2 ? "bindkey: not enough arguments for -s"
			                  : "bindkey: even number of arguments required");
			return failed();
		}
		int status = 0;
		for (std::size_t i = 0; i < count; i += 2) {
			tl::small_string text;
			zle::parse_keys(operands[i + 1], text);
			tl::small_string action;
			if (!console->macro_action(text, action)) {
				status = 1;
				continue;
			}
			status |= bind_operand(*console, keymap, operands[i], o.range, action);
		}
		return status == 0 ? builtin_result{0} : failed();
	}

	const listing how{o.as_commands, flag.view()};

	// No operands: the keymap's bindings.
	if (count == 0) {
		tl::small_string out;
		list_keymap(*console, keymap, how, out);
		flush(state, out);
		return {0};
	}

	// One operand: what it is bound to.
	if (count == 1) {
		tl::small_string bytes;
		zle::parse_keys(operands[0], bytes);
		tl::small_string action;
		if (bytes.empty() || console->lookup_bytes(keymap, bytes, action) != outcome::ok) {
			report("bindkey: %s: not a key lesh can read", operands[0]);
			return failed();
		}
		tl::small_string out;
		how.line(out, bytes, {}, show_action(*console, action, keymap));
		flush(state, out);
		return {0};
	}

	if (count % 2 != 0) {
		report("bindkey: even number of arguments required");
		return failed();
	}
	// A zsh widget lesh has no equivalent for leaves the key as it is. A file
	// written for zsh is not told so at every start (#486); a typed line is.
	const bool quiet = state.in_sourced_file();
	int status = 0;
	for (std::size_t i = 0; i < count; i += 2) {
		tl::small_string action;
		if (!resolve_widget(*console, operands[i + 1], in, quiet, action)) {
			status |= quiet && zle::widget(operands[i + 1], in).what == zle::widget_answer::kind::unmapped ? 0 : 1;
			continue;
		}
		const int bound = bind_operand(*console, keymap, operands[i], o.range, action);
		status |= bound;
		if (bound == 0 && in == zle::family::line && !o.range) {
			tl::small_string bytes;
			zle::parse_keys(operands[i], bytes);
			console->bound_by_name(keymap, bytes, operands[i + 1]);
		}
	}
	return status == 0 ? builtin_result{0} : failed();
}

// `zle -F [-L] [-w] [FD [HANDLER]]` (#486): a function to run while the line is
// edited and FD can be read; without HANDLER, no more of it. A shell with no
// line editor takes it and never runs one.
builtin_result zle_descriptors(shell_state& state, binding_console* console,
                               std::string_view flags, char** at) {
	bool list = flags.find('L') != std::string_view::npos;
	bool widget = flags.find('w') != std::string_view::npos;
	for (; *at != nullptr && (*at)[0] == '-' && ((*at)[1] == 'L' || (*at)[1] == 'w'); ++at)
		((*at)[1] == 'L' ? list : widget) = true;
	editor_console* const editor = state.editor();
	int fd = -1;
	if (*at != nullptr) {
		const std::string_view text{*at};
		const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), fd);
		if (error != std::errc{} || end != text.data() + text.size() || fd < 0) {
			report("zle: Bad file descriptor number for -F: %s", *at);
			return failed();
		}
		if (at[1] != nullptr && at[2] != nullptr) {
			report("zle: too many arguments for -F");
			return failed();
		}
	}
	if (list || *at == nullptr) {
		tl::small_string out;
		bool found = false;
		if (editor != nullptr)
			for (const editor_console::descriptor_watch& one : editor->watches()) {
				if (fd >= 0 && one.fd != fd)
					continue;
				found = true;
				out.append(one.widget ? "zle -F -w " : "zle -F ").append(tl::decimal{one.fd});
				out.append(" ").append(one.name).push_back('\n');
			}
		flush(state, out);
		return {fd < 0 || found ? 0 : 1};
	}
	if (at[1] == nullptr) {
		if (editor == nullptr || editor->unwatch(fd))
			return {0};
		report("zle: No handler installed for fd %d", fd);
		return failed();
	}
	if (editor == nullptr)
		return {0};
	editor_console::descriptor_watch one{
		.fd = fd, .widget = widget, .name = tl::small_string{at[1]}, .function = tl::small_string{at[1]}};
	if (widget && console != nullptr) {
		tl::vector<std::pair<tl::small_string, tl::small_string>> rows;
		console->widgets(rows);
		for (const auto& [name, function] : rows)
			if (name == one.name)
				one.function = function;
	}
	editor->watch(std::move(one));
	return {0};
}

// `zle -A OLD NEW`: NEW is what OLD is now. False, and said, when OLD is nothing.
bool copy_widget(binding_console& console, std::string_view old, std::string_view name) {
	tl::small_string function;
	const bool own = old.starts_with('.');
	if (!own && console.widget_function(old, function)) {
		if (function.empty()) {
			const tl::small_string action{console.widget_alias(old)};
			return console.alias_widget(name, action);
		}
		return console.define_widget(name, function);
	}
	const zle::widget_answer answer = zle::widget(old, zle::family::line);
	if (answer.what == zle::widget_answer::kind::unknown) {
		report_zsh("zle", "no such widget `%.*s'", static_cast<int>(old.size()), old.data());
		return false;
	}
	// Its own name back: `zle -A .accept-line accept-line`.
	const std::string_view bare = own ? old.substr(1) : old;
	// One that is no action of lesh's goes by its name, `.kill-region`.
	const tl::small_string by_name{tl::concat(".", bare).view()};
	return console.alias_widget(name, bare == name             ? std::string_view{}
	                                  : answer.action.empty() ? by_name.view()
	                                                          : answer.action);
}

// --- `zle` -------------------------------------------------------------------
//
// `zle -N NAME [FUNCTION]` makes a widget, `-A` another name for one, `-l`
// lists them and `-F` watches a descriptor. Inside a widget's function the rest
// is builtin_zle_call.cpp's.
builtin_result builtin_zle(shell_state& state, char** argv) {
	char** at = argv + 1;
	const std::string_view first = *at != nullptr ? std::string_view{*at} : std::string_view{};
	binding_console* const console = state.console();
	// `zle - WIDGET` calls it.
	if (first == "-" && at[1] != nullptr && ends_options(state, *at))
		return zle_in_widget(state, at + 1);
	if (first.size() == 2 && std::strchr("NADl", first[1]) != nullptr && first[0] == '-' &&
	    at[1] != nullptr && ends_options(state, at[1]))
		++at;

	if (first == "-N") {
		if (at[1] == nullptr) {
			report("zle: not enough arguments for -N");
			return failed();
		}
		if (at[2] != nullptr && at[3] != nullptr) {
			report("zle: too many arguments for -N");
			return failed();
		}
		if (console == nullptr)
			return {0};
		const std::string_view name{at[1]};
		const std::string_view function = at[2] != nullptr ? std::string_view{at[2]} : name;
		if (!console->define_widget(name, function)) {
			report("zle: %.*s: cannot make the widget", static_cast<int>(name.size()),
			       name.data());
			return failed();
		}
		return {0};
	}
	if (first == "-A") {
		if (at[1] == nullptr || at[2] == nullptr || at[3] != nullptr) {
			report_zsh("zle", at[1] == nullptr || at[2] == nullptr ? "not enough arguments for -A"
			                                                       : "too many arguments for -A");
			return failed();
		}
		if (console == nullptr)
			return {0};
		return copy_widget(*console, at[1], at[2]) ? builtin_result{0} : failed();
	}
	if (first == "-D") {
		if (console != nullptr)
			for (char** name = at + 1; *name != nullptr; ++name)
				if (console->widget_defined(*name))
					(void)console->define_widget(*name, {});
		return {0};
	}
	if (first.size() > 1 && first[0] == '-' && first.find('l') != std::string_view::npos &&
	    first.find_first_not_of("lLa", 1) == std::string_view::npos && at[1] != nullptr) {
		// Asked by name: whether there are such widgets, and with -L their lines.
		const bool as_commands = first.find('L') != std::string_view::npos;
		const bool all = first.find('a') != std::string_view::npos;
		tl::small_string out;
		tl::vector<std::pair<tl::small_string, tl::small_string>> rows;
		if (console != nullptr)
			console->widgets(rows);
		int status = 0;
		for (char** name = at + 1; *name != nullptr; ++name) {
			const auto* const row = std::find_if(
				rows.begin(), rows.end(), [&](const auto& r) { return r.first == *name; });
			if (row == rows.end()) {
				if (!all || zle::widget(*name, zle::family::line).what ==
				                zle::widget_answer::kind::unknown)
					status = 1;
			} else if (as_commands) {
				out.append("zle -N ").append(row->first);
				if (row->second != row->first)
					out.append(" ").append(row->second);
				out += '\n';
			}
		}
		flush(state, out);
		return {status};
	}
	if (first == "-l" || first == "-lL" || first == "-L" || first == "-la" || first == "-al") {
		tl::vector<std::pair<tl::small_string, tl::small_string>> rows;
		if (console != nullptr)
			console->widgets(rows);
		const bool as_commands = first.find('L') != std::string_view::npos;
		const bool names_only = first.find('a') != std::string_view::npos;
		tl::small_string out;
		for (const auto& [name, function] : rows) {
			if (as_commands)
				out += "zle -N ";
			out += name;
			if (function != name && !names_only) {
				out += as_commands ? " " : " (";
				out += function;
				if (!as_commands)
					out += ')';
			}
			out += '\n';
		}
		flush(state, out);
		return {0};
	}

	if (first.starts_with("-F") && first.find_first_not_of("FLw", 1) == std::string_view::npos)
		return zle_descriptors(state, console, first, at + 1);

	return zle_in_widget(state, at);
}

// zsh's completion rules from before `compdef`. lesh does not use them; a
// plugin's file may still give some, and only a typed one is told (#486).
builtin_result builtin_compctl(shell_state& state, char**) {
	if (state.in_sourced_file())
		return {0};
	report("compctl: lesh does not use zsh's old completion rules");
	return failed();
}

} // namespace lesh::runtime
