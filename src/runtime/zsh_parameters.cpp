// The parameters zsh computes from the shell's own tables (#347): the Arrays
// `$argv` and `$dirstack`, and the hashes `$commands`, `$aliases` and the rest
// of zsh/parameter's a config asks about. Nothing here is stored. A read answers
// from the table itself; a write to an Array goes through an ordinary entry that
// lives for that one write, a write to a key is a write to the table.

#include "leshtl/decimal.h"
#include "leshtl/inline_vector.h"
#include "leshtl/insertion_map.h"
#include "runtime/builtins.h"
#include "runtime/command_hash.h"
#include "runtime/diagnostic.h"
#include "runtime/errno_names.h"
#include "runtime/expander.h"
#include "runtime/shell_state.h"
#include "runtime/terminfo.h"
#include "runtime/zle.h"
#include "substrate/collate.h"
#include "substrate/numeric.h"

#include <dirent.h>
#include <langinfo.h>
#include <locale.h>
#if defined(__APPLE__)
#include <xlocale.h>
#endif

#include <cstdint>
#include <span>
#include <string_view>

namespace lesh::runtime {

namespace {

using zsh_array = shell_state::zsh_array;

constexpr struct { std::string_view name; zsh_array what; } kArrays[] = {
	{"signals", zsh_array::signals},
	{"argv", zsh_array::argv},
	{"dirstack", zsh_array::dirstack},
	{"funcstack", zsh_array::funcstack},
	{"functrace", zsh_array::functrace},
	{"funcfiletrace", zsh_array::funcfiletrace},
	{"funcsourcetrace", zsh_array::funcsourcetrace},
	{"zsh_eval_context", zsh_array::eval_context},
	{"epochtime", zsh_array::epochtime}, {"errnos", zsh_array::errnos},
	{"zsh_scheduled_events", zsh_array::scheduled},
	{"historywords", zsh_array::history_words}, {"reswords", zsh_array::reserved_words},
	{"dis_reswords", zsh_array::dis_reserved_words},
};

using call_frame = shell_state::call_frame;

// The words of $ZSH_EVAL_CONTEXT, by call_frame::kind from `function` on.
constexpr std::string_view kContexts[] = {
	"shfunc", "file", "eval", "trap", "cmdsubst", "insubst", "outsubst", "equalsubst",
	"globqual", "globsort", "style",
};

// The next frame `$funcstack` shows, `f` itself or one around it.
const call_frame* shown_frame(const call_frame* f) noexcept {
	while (f != nullptr && (f->what < call_frame::kind::function || f->what > call_frame::kind::eval))
		f = f->outer;
	return f;
}

} // namespace

shell_state::zsh_array shell_state::find_zsh_array(std::string_view name) const {
	for (const auto& row : kArrays)
		if (row.name == name)
			return like_zsh() && (row.what < zsh_array::epochtime || module_parameter_on(name)) &&
			               // Nor behind a local that was unset.
			               !(row.what != zsh_array::argv && is_local(name)) &&
			               !(row.what == zsh_array::signals && _computed.signals_unset)
			           ? row.what
			           : zsh_array::none;
	return zsh_array::none;
}

// One element of `$functrace` (who called `f`, and its own line there),
// `$funcfiletrace` (the same as a line of a file) or `$funcsourcetrace` (where
// `f`'s own text starts), as zsh's modules/parameter.c works them out.
shell_state::traced_place shell_state::place_of(const call_frame& f, zsh_array which) const {
	using kind = call_frame::kind;
	if (which == zsh_array::funcsourcetrace) {
		if (f.what == kind::file)
			return {f.name, 0};
		if (f.what == kind::function) {
			const std::string_view file = function_file(*f.function);
			return {file.empty() ? _script_name.view() : file, f.line_base};
		}
		const call_frame* const p = shown_frame(f.outer);
		return {p == nullptr ? _script_name.view() : place_of(*p, which).name,
		        place_of(f, zsh_array::funcfiletrace).line};
	}
	const call_frame* const p = shown_frame(f.outer);
	// A trap ran at a line its caller's origin does not say, counted as $LINENO is.
	const bool trapped = f.caller != nullptr && called_from_trap(f);
	const uint32_t line = f.caller == nullptr ? 0 : line_of_call(f);
	if (p == nullptr)
		return {_script_name.view(), line};
	const uint32_t own = trapped ? line : p->relative(line);
	if (which == zsh_array::functrace || p->what == kind::file)
		return {p->name, own};
	const traced_place start = place_of(*p, zsh_array::funcsourcetrace);
	return {start.name, start.line + own - (p->what == kind::eval ? 1 : 0)};
}

array_view shell_state::zsh_array_view(zsh_array which) const {
	array_listing& l = _zsh_array_listings[static_cast<size_t>(which)];
	l.bytes.clear();
	l.ends.clear();
	const auto add = [&](std::string_view text) {
		l.bytes.append(text.data(), text.size());
		l.ends.push_back(static_cast<uint32_t>(l.bytes.size()));
	};
	switch (which) {
		case zsh_array::signals:
			for (int s = kExitTrap; s < kMaxSignal; ++s)
				if (const std::string_view name = signal_state::signal_name(s); !name.empty())
					add(name);
			add("ZERR");
			add("DEBUG");
			break;
		case zsh_array::argv:
			l.ends.reserve(_positional.size());
			for (size_t i = 0; i < _positional.size(); ++i)
				add(_positional[i]);
			break;
		case zsh_array::dirstack:
			for (const tl::string& dir : _dir_stack)
				add(dir);
			break;
		case zsh_array::eval_context: {
			tl::inline_vector<std::string_view, 16> words;
			const call_frame* f = _call_frame;
			for (; f->outer != nullptr; f = f->outer)
				words.push_back(kContexts[static_cast<size_t>(f->what) -
				                          static_cast<size_t>(call_frame::kind::function)]);
			if (f->what != call_frame::kind::startup)
				words.push_back(is_command_string() ? "cmdarg" : "toplevel");
			for (size_t i = words.size(); i-- > 0;)
				add(words[i]);
			break;
		}
		case zsh_array::epochtime: {
			timespec now{};
			::clock_gettime(CLOCK_REALTIME, &now);
			add(tl::decimal{now.tv_sec});
			add(tl::decimal{now.tv_nsec});
			break;
		}
		case zsh_array::scheduled:
			each_scheduled([](void* to, std::string_view entry) {
				(*static_cast<decltype(add)*>(to))(entry);
			}, const_cast<void*>(static_cast<const void*>(&add)));
			break;
		case zsh_array::errnos:
			each_errno_name([&](std::string_view name) {
				add(name);
				return true;
			});
			break;
		case zsh_array::funcstack:
			for (const call_frame* f = shown_frame(_call_frame); f != nullptr; f = shown_frame(f->outer))
				add(f->name);
			break;
		case zsh_array::functrace:
		case zsh_array::funcfiletrace:
		case zsh_array::funcsourcetrace:
			for (const call_frame* f = shown_frame(_call_frame); f != nullptr; f = shown_frame(f->outer)) {
				const traced_place at = place_of(*f, which);
				l.bytes.append(at.name.data(), at.name.size());
				l.bytes.push_back(':');
				add(tl::decimal{at.line});
			}
			break;
		case zsh_array::history_words:
			// Newest first, a line's words from its end.
			if (const history_console* const console = history(); console != nullptr) {
				tl::vector<std::string_view> words;
				console->for_each_record_newest_first([&](const history_console::record& one) {
					words.clear();
					each_line_word(one.text, [&](std::string_view word) { words.push_back(word); });
					for (size_t i = words.size(); i-- != 0;)
						add(words[i]);
					return true;
				});
			}
			break;
		case zsh_array::reserved_words:
		case zsh_array::dis_reserved_words:
			for (const tl::small_string& word :
			     names_disabled('r', which == zsh_array::dis_reserved_words))
				add(word.view());
			break;
		case zsh_array::none: break;
	}
	return {l.bytes.data(), l.ends.data(), static_cast<uint32_t>(l.ends.size())};
}

// The write's entry: made from the table now, moved back into it by
// take_zsh_array once the writer is done with it. $signals stays a variable.
shell_state::variable* shell_state::seed_zsh_array(std::string_view name) {
	const zsh_array which = zsh_array_named(name);
	if (which == zsh_array::none)
		return nullptr;
	variable* const v = _vars.try_emplace(name, std::string_view{}, false).first;
	array_storage& a = make_array(*v);
	const array_view now = zsh_array_view(which);
	if (now.count != 0) {
		a.bytes.append(now.bytes, now.ends[now.count - 1]);
		a.ends.append(now.ends, now.count);
	}
	v->assigned = true;
	if (which != zsh_array::signals)
		_seeded_array = which;
	return v;
}

void shell_state::take_zsh_array(std::string_view name) {
	const zsh_array which = std::exchange(_seeded_array, zsh_array::none);
	variable* const v = _vars.find(name);
	if (v == nullptr || v->array_slot == 0)
		return;
	const array_view now = view_of(*v);
	if (which == zsh_array::argv) {
		note_positional_write();
		_positional.replace(now.count, [&](size_t i) { return now[static_cast<uint32_t>(i)]; });
	} else if (which == zsh_array::dirstack) {
		auto& stack = directory_stack();
		stack.clear();
		for (uint32_t i = 0; i < now.count; ++i)
			stack.emplace_back(now[i]);
	}
	release_array(*v);
	erase_variable(v);
}

namespace {

using zsh_hash = shell_state::zsh_hash;

constexpr struct { std::string_view name; zsh_hash what; } kHashes[] = {
	{"functions", zsh_hash::functions}, {"options", zsh_hash::options},
	{"commands", zsh_hash::commands}, {"aliases", zsh_hash::aliases},
	{"galiases", zsh_hash::galiases}, {"saliases", zsh_hash::saliases}, {"builtins", zsh_hash::builtins},
	{"parameters", zsh_hash::parameters}, {"nameddirs", zsh_hash::nameddirs},
	{"modules", zsh_hash::modules}, {"sysparams", zsh_hash::sysparams},
	{"jobstates", zsh_hash::jobstates}, {"jobtexts", zsh_hash::jobtexts},
	{"jobdirs", zsh_hash::jobdirs},
	{"history", zsh_hash::history}, {"functions_source", zsh_hash::function_files},
	{"dis_functions", zsh_hash::dis_functions}, {"dis_functions_source", zsh_hash::dis_function_files},
	{"dis_aliases", zsh_hash::dis_aliases}, {"dis_galiases", zsh_hash::dis_galiases},
	{"dis_saliases", zsh_hash::dis_saliases}, {"dis_builtins", zsh_hash::dis_builtins},
	{"terminfo", zsh_hash::terminfo}, {"langinfo", zsh_hash::langinfo},
	{"widgets", zsh_hash::widgets}, {"termcap", zsh_hash::termcap},
};

// zsh/langinfo's $langinfo.
constexpr struct { std::string_view name; ::nl_item item; } kLanguageItems[] = {
	{"CODESET", CODESET}, {"D_T_FMT", D_T_FMT}, {"D_FMT", D_FMT}, {"T_FMT", T_FMT},
	{"RADIXCHAR", RADIXCHAR}, {"THOUSEP", THOUSEP}, {"YESEXPR", YESEXPR}, {"NOEXPR", NOEXPR},
	{"CRNCYSTR", CRNCYSTR}, {"ABDAY_1", ABDAY_1}, {"ABDAY_2", ABDAY_2}, {"ABDAY_3", ABDAY_3},
	{"ABDAY_4", ABDAY_4}, {"ABDAY_5", ABDAY_5}, {"ABDAY_6", ABDAY_6}, {"ABDAY_7", ABDAY_7},
	{"DAY_1", DAY_1}, {"DAY_2", DAY_2}, {"DAY_3", DAY_3}, {"DAY_4", DAY_4}, {"DAY_5", DAY_5},
	{"DAY_6", DAY_6}, {"DAY_7", DAY_7}, {"ABMON_1", ABMON_1}, {"ABMON_2", ABMON_2},
	{"ABMON_3", ABMON_3}, {"ABMON_4", ABMON_4}, {"ABMON_5", ABMON_5}, {"ABMON_6", ABMON_6},
	{"ABMON_7", ABMON_7}, {"ABMON_8", ABMON_8}, {"ABMON_9", ABMON_9}, {"ABMON_10", ABMON_10},
	{"ABMON_11", ABMON_11}, {"ABMON_12", ABMON_12}, {"MON_1", MON_1}, {"MON_2", MON_2},
	{"MON_3", MON_3}, {"MON_4", MON_4}, {"MON_5", MON_5}, {"MON_6", MON_6}, {"MON_7", MON_7},
	{"MON_8", MON_8}, {"MON_9", MON_9}, {"MON_10", MON_10}, {"MON_11", MON_11}, {"MON_12", MON_12},
	{"T_FMT_AMPM", T_FMT_AMPM}, {"AM_STR", AM_STR}, {"PM_STR", PM_STR}, {"ERA", ERA},
	{"ERA_D_FMT", ERA_D_FMT}, {"ERA_D_T_FMT", ERA_D_T_FMT}, {"ERA_T_FMT", ERA_T_FMT},
	{"ALT_DIGITS", ALT_DIGITS},
};

struct language_category { int mask; std::string_view variable; };

[[nodiscard]] language_category category_of(::nl_item item) noexcept {
	switch (item) {
		case CODESET: return {LC_CTYPE_MASK, "LC_CTYPE"};
		case RADIXCHAR:
		case THOUSEP: return {LC_NUMERIC_MASK, "LC_NUMERIC"};
		case YESEXPR:
		case NOEXPR: return {LC_MESSAGES_MASK, "LC_MESSAGES"};
		case CRNCYSTR: return {LC_MONETARY_MASK, "LC_MONETARY"};
		default: return {LC_TIME_MASK, "LC_TIME"};
	}
}

// `$jobstates`, `$jobtexts` and `$jobdirs` (#275), keyed by job number.
[[nodiscard]] std::string_view job_value(const shell_state::job_row& row, zsh_hash which) noexcept {
	return which == zsh_hash::jobstates  ? row.state.view()
	       : which == zsh_hash::jobtexts ? row.text.view()
	                                     : row.directory.view();
}

// `disable`'s letter for one of the `$dis_...` hashes.
[[nodiscard]] char disabled_table(zsh_hash which) noexcept {
	switch (which) {
		case zsh_hash::dis_aliases: return 'a';
		case zsh_hash::dis_galiases: return 'g';
		case zsh_hash::dis_saliases: return 's';
		case zsh_hash::dis_functions: return 'f';
		default: return 'F';
	}
}

// The longest `(t)` text: every attribute at once.
constexpr size_t kTypeRoom = 160;

} // namespace

struct shell_state::table_listings {
	LESH_TL_CLASS_HEAP
	function_listing of[static_cast<size_t>(zsh_hash::none)];
	terminal_description terminal;
};

const terminal_description& shell_state::terminal() const {
	if (_table_listings == nullptr)
		_table_listings = new table_listings;
	terminal_description::place from;
	(void)lookup("TERM", from.term);
	(void)lookup("TERMINFO", from.terminfo);
	(void)lookup("HOME", from.home);
	(void)lookup("TERMINFO_DIRS", from.directories);
	_table_listings->terminal.read(from);
	return _table_listings->terminal;
}

terminal_capability shell_state::terminal_capability_named(std::string_view name) const {
	terminal_capability found = terminal().find(name);
	if (!terminal())
		return found;
	std::string_view size;
	if (name == "lines" ? lookup("LINES", size) : name == "cols" && lookup("COLUMNS", size))
		if (const numeric_result n = parse_integer(size, numeric_site::module_number);
		    n.status == numeric_parse::ok && n.value > 0 && n.value <= INT32_MAX)
			found = {terminal_capability::kind::number, static_cast<int32_t>(n.value), {}};
	return found;
}

shell_state::zsh_hash shell_state::computed_hash_named(std::string_view name) const {
	for (const auto& row : kHashes)
		if (row.name == name)
			return computed_parameter_live(name) &&
			               (row.what < zsh_hash::sysparams ||
			                (row.what == zsh_hash::terminfo && _zsh_tables == nullptr) ||
			                module_parameter_on(name))
			           ? row.what
			           : zsh_hash::none;
	return zsh_hash::none;
}

bool shell_state::lookup_table_key(zsh_hash which, std::string_view key,
                                   std::string_view& out) const {
	switch (which) {
		case zsh_hash::commands: {
			const std::string_view path = search_path();
			if (const char* const known = _commands.find(key, path); known != nullptr) {
				out = known;
				return true;
			}
			if (key.empty() || key.find('/') != std::string_view::npos)
				return false;
			bool found = false;
			for_each_on_path(key, path, [&](const char* file) {
				// zsh hashes no command of a relative element.
				if (file[0] != '/')
					return true;
				_table_value.assign(file);
				found = true;
				return false;
			});
			out = _table_value.view();
			return found;
		}
		case zsh_hash::aliases:
		case zsh_hash::galiases:
			return alias_is_global(key) == (which == zsh_hash::galiases) && find_alias(key, out);
		case zsh_hash::saliases: return find_suffix_alias(key, out);
		case zsh_hash::builtins:
			if (classify_builtin(*this, key) == builtin_kind::none)
				return false;
			out = "defined";
			return true;
		case zsh_hash::parameters: {
			char type[kTypeRoom];
			const size_t n = describe_parameter(key, type, sizeof type);
			_table_value.assign({type, n});
			out = _table_value.view();
			return n != 0;
		}
		case zsh_hash::nameddirs:
			for (const named_directory& row : named_directories())
				if (row.name.view() == key) {
					out = row.path.view();
					return true;
				}
			return false;
		case zsh_hash::modules:
			if (const std::size_t m = find_zsh_module(key);
			    m != kNoZshModule && (module_loaded(m) || modules().autoloads[m] != 0)) {
				out = module_loaded(m) ? "loaded" : "autoloaded";
				return true;
			}
			return false;
		case zsh_hash::sysparams:
			if (key != "pid" && key != "ppid" && key != "procsubstpid")
				return false;
			_table_value.assign(tl::decimal{key == "pid"    ? ::getpid()
			                                : key == "ppid" ? ::getppid()
			                                                : _process_sub_pid});
			out = _table_value.view();
			return true;
		case zsh_hash::jobstates:
		case zsh_hash::jobtexts:
		case zsh_hash::jobdirs: {
			tl::vector<job_row> rows;
			list_jobs(rows);
			for (const job_row& row : rows)
				if (tl::decimal{row.number}.view() == key) {
					_table_value.assign(job_value(row, which));
					out = _table_value.view();
					return true;
				}
			return false;
		}
		case zsh_hash::terminfo: {
			const terminal_capability found = terminal_capability_named(key);
			if (!found)
				return false;
			tl::decimal room{0};
			_table_value.assign(found.shown(room));
			out = _table_value.view();
			return true;
		}
		case zsh_hash::termcap:
			return termcap_value(*this, key, _table_value) && (out = _table_value.view(), true);
		case zsh_hash::widgets: {
			// `user:` and the function, or `builtin`.
			binding_console* const editor = _binding_console;
			tl::small_string function;
			if (editor != nullptr && editor->widget_function(key, function) && !function.empty()) {
				_table_value.assign("user:");
				_table_value.append(function);
			} else if ((editor != nullptr && !editor->widget_alias(key).empty()) ||
			           zle::widget(key, zle::family::line).what != zle::widget_answer::kind::unknown) {
				_table_value.assign("builtin");
			} else {
				return false;
			}
			out = _table_value.view();
			return true;
		}
		case zsh_hash::langinfo:
			for (const auto& row : kLanguageItems)
				if (row.name == key) {
					// The shell's own variables, as zsh's setlocale follows them.
					// Kept: a prompt asks $langinfo[CODESET] each time (#417).
					const language_category of = category_of(row.item);
					const ::locale_t locale = collate::category(of.mask, collate::sorting_name(
						[this](std::string_view name, std::string_view& value) { return lookup(name, value); },
						of.variable));
					_table_value.assign(::nl_langinfo_l(row.item, locale));
					out = _table_value.view();
					return true;
				}
			return false;
		case zsh_hash::history: {
			const numeric_result wanted = parse_integer(key, numeric_site::fc_event);
			const history_console* const console = history();
			if (console == nullptr || wanted.status != numeric_parse::ok || wanted.value < 1)
				return false;
			int64_t number = 1;
			console->for_each_record_newest_first([&](const history_console::record&) {
				++number;
				return true;
			});
			if (number == wanted.value && !console->current().empty()) {
				_table_value.assign(console->current());
				out = _table_value.view();
				return true;
			}
			bool found = false;
			console->for_each_record_newest_first([&](const history_console::record& one) {
				found = --number == wanted.value;
				if (found)
					_table_value.assign(one.text);
				return !found && number > wanted.value;
			});
			out = _table_value.view();
			return found;
		}
		case zsh_hash::function_files:
			if (const function_definition* const def = _functions.find(key)) {
				out = function_file(*def);
				return true;
			}
			return false;
		case zsh_hash::dis_aliases:
		case zsh_hash::dis_galiases:
		case zsh_hash::dis_saliases:
		case zsh_hash::dis_functions:
		case zsh_hash::dis_function_files: {
			bool found = false;
			each_disabled(disabled_table(which), [&](std::string_view name, std::string_view value) {
				if (name != key)
					return;
				_table_value.assign(value);
				found = true;
			});
			out = _table_value.view();
			return found;
		}
		case zsh_hash::dis_builtins:
			for (const tl::small_string& name : names_disabled('b', true))
				if (name.view() == key) {
					out = "defined";
					return true;
				}
			return false;
		case zsh_hash::functions:
		case zsh_hash::options:
		case zsh_hash::none: break;
	}
	return false;
}

bool shell_state::set_table_key(zsh_hash which, std::string_view key, std::string_view value,
                                bool append) {
	tl::string whole;
	if (std::string_view was; append && lookup_table_key(which, key, was)) {
		whole.assign(was);
		whole.append(value);
		value = whole.view();
	}
	switch (which) {
		case zsh_hash::commands:
			note_command_hash_write();
			_commands.assign(key, value, search_path());
			return true;
		case zsh_hash::aliases:
		case zsh_hash::galiases:
			set_alias(key, value);
			set_alias_global(key, which == zsh_hash::galiases);
			return true;
		case zsh_hash::saliases:
			set_suffix_alias(key, value);
			return true;
		case zsh_hash::nameddirs:
			name_directory(key, value);
			return true;
		default: break;
	}
	return false;  // read-only, as zsh's are
}

void shell_state::unset_table_key(zsh_hash which, std::string_view key) {
	switch (which) {
		case zsh_hash::commands:
			note_command_hash_write();
			(void)_commands.forget(key, search_path());
			return;
		case zsh_hash::aliases:
		case zsh_hash::galiases:
			if (alias_is_global(key) == (which == zsh_hash::galiases))
				(void)unset_alias(key);
			return;
		case zsh_hash::saliases: (void)unset_suffix_alias(key); return;
		case zsh_hash::nameddirs: (void)unname_directory(key); return;
		default: return;
	}
}

const shell_state::function_listing& shell_state::computed_listing(std::string_view name,
                                                                 const char* beside) const {
	const zsh_hash which = computed_hash_named(name);
	if (which == zsh_hash::functions)
		return functions_listing();
	if (which == zsh_hash::options)
		return options_listing();
	if (_table_listings == nullptr)
		_table_listings = new table_listings;
	function_listing& l = _table_listings->of[static_cast<size_t>(which)];
	if (beside != nullptr && beside == l.values.data())
		return l;
	l.keys.clear();
	l.key_ends.clear();
	l.values.clear();
	l.value_ends.clear();
	const auto add = [&](std::string_view key, std::string_view value) {
		l.keys.append(key);
		l.key_ends.push_back(static_cast<uint32_t>(l.keys.size()));
		l.values.append(value);
		l.value_ends.push_back(static_cast<uint32_t>(l.values.size()));
	};
	switch (which) {
		case zsh_hash::commands: {
			// What `hash` was told, then each directory's files, the first of a
			// name winning, as zsh fills its table.
			tl::insertion_map seen;
			const std::string_view path = search_path();
			const auto once = [&](std::string_view key, std::string_view value) {
				if (seen.find(key) == nullptr) {
					(void)seen.try_emplace(key);
					add(key, value);
				}
			};
			_commands.for_each_now(path, [&](std::string_view key, const command_hash::entry& e) {
				once(key, e.path.view());
			});
			tl::string dir;
			tl::string file;
			for (size_t at = 0; at <= path.size();) {
				const size_t colon = std::min(path.find(':', at), path.size());
				dir.assign(path.substr(at, colon - at));
				at = colon + 1;
				DIR* const handle =
					dir.empty() || dir.view()[0] != '/' ? nullptr : ::opendir(dir.c_str());
				if (handle == nullptr)
					continue;
				while (const dirent* const entry = ::readdir(handle)) {
					const std::string_view one{entry->d_name};
					if (one == "." || one == ".." || entry->d_type == DT_DIR)
						continue;
					file.assign(dir.view());
					file.push_back('/');
					file.append(one);
					once(one, file.view());
				}
				::closedir(handle);
			}
			break;
		}
		case zsh_hash::aliases:
		case zsh_hash::galiases:
			for (const alias_row& row : aliases())
				if (alias_is_global(row.name) == (which == zsh_hash::galiases))
					add(row.name, row.value);
			break;
		case zsh_hash::saliases:
			for (const alias_row& row : aliases(alias_kind::suffix))
				add(row.name, row.value);
			break;
		case zsh_hash::builtins:
			for (const builtin_descriptor& row : kBuiltinRegistry)
				add(row.name, "defined");
			break;
		case zsh_hash::parameters: {
			char type[kTypeRoom];
			for (const variable_row& row : variables())
				if (const size_t n = describe_parameter(row.name, type, sizeof type); n != 0)
					add(row.name, {type, n});
			break;
		}
		case zsh_hash::nameddirs:
			for (const named_directory& row : named_directories())
				add(row.name.view(), row.path.view());
			break;
		case zsh_hash::modules:
			for (const zsh_module& row : kZshModules)
				if (std::string_view how; lookup_table_key(which, row.name, how))
					add(row.name, how);
			break;
		case zsh_hash::sysparams:
			for (const std::string_view key : {"pid", "ppid", "procsubstpid"})
				if (std::string_view value; lookup_table_key(which, key, value))
					add(key, value);
			break;
		case zsh_hash::jobstates:
		case zsh_hash::jobtexts:
		case zsh_hash::jobdirs: {
			tl::vector<job_row> rows;
			list_jobs(rows);
			for (const job_row& row : rows)
				add(tl::decimal{row.number}, job_value(row, which));
			break;
		}
		case zsh_hash::terminfo:
			terminal().for_each([&](std::string_view key, terminal_capability one) {
				if (key == "lines" || key == "cols")
					one = terminal_capability_named(key);
				tl::decimal room{0};
				add(key, one.shown(room));
			});
			break;
		case zsh_hash::termcap:
			for_each_termcap_name([&](std::string_view key) {
				if (std::string_view value; lookup_table_key(which, key, value))
					add(key, value);
			});
			break;
		case zsh_hash::widgets: {
			tl::vector<std::pair<tl::small_string, tl::small_string>> own;
			if (_binding_console != nullptr)
				_binding_console->widgets(own);
			for (const auto& [name, function] : own) {
				tl::small_string value{"user:"};
				value.append(function);
				add(name, value);
			}
			const auto shipped = [&](std::string_view name) {
				for (const auto& row : own)
					if (row.first == name)
						return;
				add(name, "builtin");
				tl::small_string plain{"."};
				plain.append(name);
				add(plain, "builtin");
			};
			const zle::widget_row* rows = nullptr;
			const std::size_t mapped = zle::widget_rows(zle::family::line, rows);
			for (std::size_t i = 0; i < mapped; ++i)
				shipped(rows[i].widget);
			const std::string_view* names = nullptr;
			const std::size_t known = zle::known_widgets(names);
			for (std::size_t i = 0; i < known; ++i)
				if (zle::widget(names[i], zle::family::line).what == zle::widget_answer::kind::unmapped)
					shipped(names[i]);
			break;
		}
		case zsh_hash::langinfo:
			for (const auto& row : kLanguageItems)
				if (std::string_view value; lookup_table_key(which, row.name, value))
					add(row.name, value);
			break;
		case zsh_hash::history: {
			const history_console* const console = history();
			if (console == nullptr)
				break;
			int64_t number = 1;
			console->for_each_record_newest_first([&](const history_console::record&) {
				++number;
				return true;
			});
			console->for_each_record_newest_first([&](const history_console::record& one) {
				add(tl::decimal{--number}, one.text);
				return true;
			});
			break;
		}
		case zsh_hash::function_files:
			for (const std::string_view name : function_names())
				add(name, function_file(*_functions.find(name)));
			break;
		case zsh_hash::dis_aliases:
		case zsh_hash::dis_galiases:
		case zsh_hash::dis_saliases:
		case zsh_hash::dis_functions:
		case zsh_hash::dis_function_files:
			each_disabled(disabled_table(which), add);
			break;
		case zsh_hash::dis_builtins:
			for (const tl::small_string& name : names_disabled('b', true))
				add(name.view(), "defined");
			break;
		default: break;
	}
	return l;
}

void shell_state::step_shell_level(int by) {
	variable* const v = _vars.find("SHLVL");
	long level = 0;
	if (v != nullptr && v->assigned && v->array_slot == 0) {
		const std::string_view text{v->value};
		const bool minus = text.starts_with('-');
		level = static_cast<long>(lesh::scan_digits(text.substr(minus), 10, INT32_MAX).value);
		if (minus)
			level = -level;
	}
	const tl::decimal text{level + by};
	if (v == nullptr)
		_vars.insert_or_assign("SHLVL", variable{text, true});
	else
		v->value.assign(text);
	++_export_gen;
}

void shell_state::drop_table_listings() noexcept { delete _table_listings; }

} // namespace lesh::runtime
