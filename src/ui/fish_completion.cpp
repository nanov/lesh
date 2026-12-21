#include "ui/fish_completion.h"

#include "substrate/read_file.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"

#include <cstdlib>
#include <string_view>

namespace lesh::ui {
namespace {

// --- fish's word grammar, as much of it as a `complete` line uses -----------
//
// One pass over the source, words appended to `arena` as (at, length) pairs in
// `bounds`, and a callback at the end of every command (a newline or a `;`
// outside quotes). Quotes are removed; outside quotes a backslash escapes the
// next byte, and `\n`, `\t` and friends decode as fish decodes them. A `#` that
// begins a word runs to the end of the line. Nothing is expanded.

[[nodiscard]] char decode_escape(char c) noexcept {
	switch (c) {
		case 'n': return '\n';
		case 't': return '\t';
		case 'r': return '\r';
		case 'a': return '\a';
		case 'b': return '\b';
		case 'f': return '\f';
		case 'v': return '\v';
		case 'e': return '\x1b';
		default: return c;
	}
}

template <typename EachCommand>
void tokenize(std::string_view source, tl::small_string& arena, tl::vector<std::uint32_t>& bounds,
              bool split_commands, EachCommand&& each_command) {
	enum class quoting : std::uint8_t { none, single, dbl };
	quoting q = quoting::none;
	bool in_word = false;
	std::uint32_t word_at = 0;
	const auto end_word = [&] {
		if (!in_word)
			return;
		bounds.push_back(word_at);
		bounds.push_back(static_cast<std::uint32_t>(arena.size()) - word_at);
		in_word = false;
	};
	const auto begin_word = [&] {
		if (in_word)
			return;
		in_word = true;
		word_at = static_cast<std::uint32_t>(arena.size());
	};
	const auto end_command = [&] {
		end_word();
		if (!bounds.empty())
			each_command();
		arena.clear();
		bounds.clear();
	};
	for (std::size_t i = 0; i < source.size(); ++i) {
		const char c = source[i];
		const bool more = i + 1 < source.size();
		if (q == quoting::single) {
			if (c == '\\' && more && (source[i + 1] == '\\' || source[i + 1] == '\''))
				arena.push_back(source[++i]);
			else if (c == '\'')
				q = quoting::none;
			else
				arena.push_back(c);
			continue;
		}
		if (q == quoting::dbl) {
			if (c == '\\' && more) {
				const char next = source[i + 1];
				if (next == '\n') {
					++i;
					continue;
				}
				if (next == '"' || next == '\\' || next == '$') {
					arena.push_back(next);
					++i;
					continue;
				}
				arena.push_back(c);
			} else if (c == '"') {
				q = quoting::none;
			} else {
				arena.push_back(c);
			}
			continue;
		}
		switch (c) {
			case '\\':
				if (!more)
					break;
				if (source[i + 1] == '\n') {  // a continuation
					++i;
					break;
				}
				begin_word();
				arena.push_back(decode_escape(source[++i]));
				break;
			case '\'':
				begin_word();
				q = quoting::single;
				break;
			case '"':
				begin_word();
				q = quoting::dbl;
				break;
			case ' ':
			case '\t':
			case '\r':
				end_word();
				break;
			case '\n':
			case ';':
				if (split_commands)
					end_command();
				else
					end_word();
				break;
			case '#':
				if (!in_word) {
					while (i + 1 < source.size() && source[i + 1] != '\n')
						++i;
					break;
				}
				arena.push_back(c);
				break;
			default:
				begin_word();
				arena.push_back(c);
				break;
		}
	}
	end_command();
}

// The flags of `complete` that take a value, short and long.
[[nodiscard]] bool short_takes_value(char c) noexcept {
	switch (c) {
		case 'c': case 's': case 'l': case 'o': case 'a': case 'd': case 'n': case 'w': case 'p':
			return true;
		default:
			return false;
	}
}

[[nodiscard]] char long_flag(std::string_view name) noexcept {
	if (name == "command") return 'c';
	if (name == "short-option") return 's';
	if (name == "long-option") return 'l';
	if (name == "old-option") return 'o';
	if (name == "arguments") return 'a';
	if (name == "description") return 'd';
	if (name == "condition") return 'n';
	if (name == "wraps") return 'w';
	if (name == "path") return 'p';
	if (name == "no-files") return 'f';
	if (name == "force-files") return 'F';
	if (name == "require-parameter") return 'r';
	if (name == "exclusive") return 'x';
	if (name == "keep-order") return 'k';
	if (name == "erase") return 'e';
	return '\0';
}

// One `complete` invocation, its flags gathered.
struct invocation {
	tl::vector<std::string_view> commands;
	std::string_view short_name, long_name, old_name, description, arguments;
	bool has_arguments = false;
	bool condition = false;
	bool erase = false;
	bool path = false;
	bool no_files = false;
	bool require = false;
	bool exclusive = false;
};

void read_invocation(std::span<const std::string_view> words, invocation& out) {
	const auto take = [&](char flag, std::string_view value) {
		switch (flag) {
			case 'c': out.commands.push_back(value); break;
			case 's': if (out.short_name.empty()) out.short_name = value; break;
			case 'l': if (out.long_name.empty()) out.long_name = value; break;
			case 'o': if (out.old_name.empty()) out.old_name = value; break;
			case 'a': out.arguments = value; out.has_arguments = true; break;
			case 'd': out.description = value; break;
			case 'n': out.condition = true; break;
			case 'p': out.path = true; break;
			default: break;
		}
	};
	const auto set = [&](char flag) {
		switch (flag) {
			case 'f': out.no_files = true; break;
			case 'r': out.require = true; break;
			case 'x': out.exclusive = true; break;
			case 'e': out.erase = true; break;
			default: break;
		}
	};
	for (std::size_t i = 1; i < words.size(); ++i) {
		const std::string_view w = words[i];
		const bool next = i + 1 < words.size();
		if (w.size() > 2 && w[0] == '-' && w[1] == '-') {
			std::string_view name = w.substr(2);
			std::string_view value;
			bool inline_value = false;
			if (const std::size_t eq = name.find('='); eq != std::string_view::npos) {
				value = name.substr(eq + 1);
				name = name.substr(0, eq);
				inline_value = true;
			}
			const char flag = long_flag(name);
			if (short_takes_value(flag)) {
				if (!inline_value && next)
					value = words[++i];
				take(flag, value);
			} else {
				set(flag);
			}
			continue;
		}
		if (w.size() > 1 && w[0] == '-') {
			for (std::size_t j = 1; j < w.size(); ++j) {
				const char flag = w[j];
				if (short_takes_value(flag)) {
					if (j + 1 < w.size())
						take(flag, w.substr(j + 1));
					else if (next)
						take(flag, words[++i]);
					break;
				}
				set(flag);
			}
			continue;
		}
		// fish's positional form: `complete CMD ...`.
		out.commands.push_back(w);
	}
}

[[nodiscard]] fish_text keep(fish_spec& spec, std::string_view text) {
	fish_text t;
	t.at = static_cast<std::uint32_t>(spec.text.size());
	t.length = static_cast<std::uint32_t>(text.size());
	spec.text.append(text);
	return t;
}

// An `-a` list's items, by fish's word rules a second time: `-a 'start stop'`
// is two, `-a "foo\tA foo"` one with its own description. False - and nothing
// kept - when any item needs fish to evaluate it.
bool keep_arguments(fish_spec& spec, std::string_view list, std::string_view description,
                    std::int32_t option, tl::small_string& arena, tl::vector<std::uint32_t>& bounds) {
	arena.clear();
	bounds.clear();
	bool kept = true;
	// One "command": no `;` or newline splits an `-a` list.
	tokenize(list, arena, bounds, false, [&] {
		for (std::size_t i = 0; i + 1 < bounds.size(); i += 2) {
			const std::string_view item{arena.data() + bounds[i], bounds[i + 1]};
			if (item.find_first_of("($") != std::string_view::npos) {
				kept = false;
				return;
			}
		}
		for (std::size_t i = 0; i + 1 < bounds.size(); i += 2) {
			std::string_view item{arena.data() + bounds[i], bounds[i + 1]};
			std::string_view own = description;
			if (const std::size_t tab = item.find('\t'); tab != std::string_view::npos) {
				own = item.substr(tab + 1);
				item = item.substr(0, tab);
			}
			if (item.empty())
				continue;
			fish_spec::argument one;
			one.label = keep(spec, item);
			one.description = keep(spec, own);
			one.option = option;
			spec.arguments.push_back(one);
		}
	});
	return kept;
}

} // namespace

void parse_fish_completions(std::string_view command, std::string_view source, fish_spec& into) {
	into.clear();
	tl::small_string arena;
	tl::vector<std::uint32_t> bounds;
	tl::vector<std::string_view> words;
	tl::small_string list_arena;
	tl::vector<std::uint32_t> list_bounds;
	tokenize(source, arena, bounds, true, [&] {
		words.clear();
		for (std::size_t i = 0; i + 1 < bounds.size(); i += 2)
			words.push_back(std::string_view{arena.data() + bounds[i], bounds[i + 1]});
		if (words.empty() || words[0] != "complete")
			return;
		++into.lines;
		invocation line;
		read_invocation(std::span<const std::string_view>{words.data(), words.size()}, line);
		if (line.erase || line.path)
			return;
		bool ours = false;
		for (const std::string_view one : line.commands)
			ours = ours || one == command;
		// A CONDITION NEEDS FISH, and so does a line for another command: both
		// counted, neither guessed at.
		if (!ours || line.condition) {
			++into.unsupported;
			return;
		}
		const bool is_option =
			!line.short_name.empty() || !line.long_name.empty() || !line.old_name.empty();
		if (is_option) {
			fish_spec::option one;
			if (!line.short_name.empty())
				one.short_name = keep(into, line.short_name.substr(0, 1));
			one.long_name = keep(into, line.long_name);
			one.old_name = keep(into, line.old_name);
			one.description = keep(into, line.description);
			one.takes_value = line.require || line.exclusive;
			one.no_files = line.no_files || line.exclusive;
			const auto index = static_cast<std::int32_t>(into.options.size());
			into.options.push_back(one);
			if (line.has_arguments
			    && !keep_arguments(into, line.arguments, {}, index, list_arena, list_bounds))
				++into.unsupported;
			return;
		}
		if (line.has_arguments) {
			if (!keep_arguments(into, line.arguments, line.description, -1, list_arena, list_bounds)) {
				++into.unsupported;
				return;
			}
		}
		if (line.no_files || line.exclusive)
			into.no_files = true;
	});
}

bool complete_from_fish(const fish_spec& spec, const provider_request& request,
                        provider_sink& sink) {
	if (spec.empty())
		return false;
	const std::string_view prefix = request.prefix;

	// THE VALUE OF AN OPTION THAT TAKES ONE: `--color <Tab>`.
	const std::string_view before = request.previous();
	if (before.size() > 1 && before.front() == '-' && (prefix.empty() || prefix.front() != '-')) {
		for (std::size_t i = 0; i < spec.options.size(); ++i) {
			const fish_spec::option& one = spec.options[i];
			const bool named = (before.size() > 2 && before[1] == '-'
			                    && before.substr(2) == spec.view(one.long_name))
			                   || (before.size() == 2 && one.short_name.length != 0
			                       && before.substr(1) == spec.view(one.short_name))
			                   || (one.old_name.length != 0 && before.substr(1) == spec.view(one.old_name));
			if (!named || !one.takes_value)
				continue;
			bool any = false;
			for (const fish_spec::argument& value : spec.arguments) {
				if (value.option != static_cast<std::int32_t>(i))
					continue;
				any = true;
				sink.add(spec.view(value.label), leshper::pager_kind::word,
				         spec.view(value.description));
			}
			if (!any && !one.no_files)
				sink.files();
			return true;
		}
	}

	if (!prefix.empty() && prefix.front() == '-') {
		tl::small_string spelled;
		for (const fish_spec::option& one : spec.options) {
			const std::string_view description = spec.view(one.description);
			if (one.long_name.length != 0) {
				spelled.assign("--");
				spelled.append(spec.view(one.long_name));
				sink.add(spelled, leshper::pager_kind::word, description,
				         leshper::pager_origin::option);
			}
			if (one.short_name.length != 0) {
				spelled.assign("-");
				spelled.append(spec.view(one.short_name));
				sink.add(spelled, leshper::pager_kind::word, description,
				         leshper::pager_origin::option);
			}
			if (one.old_name.length != 0) {
				spelled.assign("-");
				spelled.append(spec.view(one.old_name));
				sink.add(spelled, leshper::pager_kind::word, description,
				         leshper::pager_origin::option);
			}
		}
		return true;
	}

	for (const fish_spec::argument& operand : spec.arguments)
		if (operand.option < 0)
			sink.add(spec.view(operand.label), leshper::pager_kind::word,
			         spec.view(operand.description));
	if (!spec.no_files)
		sink.files();
	return true;
}

// ---------------------------------------------------------------------------
// The cache
// ---------------------------------------------------------------------------

fish_completions::fish_completions(tl::vector<tl::small_string> directories)
	: _directories(std::move(directories)), _resolved(true) {
	watch_directories();
}

void fish_completions::watch_directories() noexcept {
	// Every directory that exists. One that does not is not watched, so a fish
	// installed mid-session is seen by the next session.
	if (_watch.open())
		for (const tl::small_string& one : _directories)
			(void)_watch.add_directory(one.c_str());
}

void fish_completions::resolve(const shell_knowledge* knowledge) {
	_resolved = true;
	const auto variable = [&](std::string_view name) -> std::string_view {
		std::string_view value;
		if (knowledge != nullptr && knowledge->variable(name, value))
			return value;
		tl::small_string key{name};
		const char* from = std::getenv(key.c_str());
		return from == nullptr ? std::string_view{} : std::string_view{from};
	};
	const auto under = [&](std::string_view root, std::string_view rest) {
		if (root.empty())
			return;
		tl::small_string one{root};
		one.append(rest);
		_directories.push_back(std::move(one));
	};
	// fish's `$fish_complete_path`, in its order: the user's own, the system
	// configuration, the vendors', fish's shipped set.
	const std::string_view home = variable("HOME");
	const std::string_view config = variable("XDG_CONFIG_HOME");
	if (!config.empty())
		under(config, "/fish/completions");
	else
		under(home, "/.config/fish/completions");
	under("/etc", "/fish/completions");
	under(home, "/.local/share/fish/vendor_completions.d");
	under("/opt/homebrew", "/share/fish/vendor_completions.d");
	under("/usr/local", "/share/fish/vendor_completions.d");
	under("/usr", "/share/fish/vendor_completions.d");
	under(variable("__fish_data_dir"), "/completions");
	under("/opt/homebrew", "/share/fish/completions");
	under("/usr/local", "/share/fish/completions");
	under("/usr", "/share/fish/completions");
	watch_directories();
}

const fish_spec* fish_completions::spec(std::string_view command,
                                        const shell_knowledge* knowledge) {
	if (command.empty() || command.find('/') != std::string_view::npos)
		return nullptr;
	if (const slot* known = _specs.find(command); known != nullptr)
		return known->found ? &known->spec : nullptr;
	if (!_resolved)
		resolve(knowledge);
	slot& fresh = *_specs.try_emplace(command).first;
	for (const tl::small_string& directory : _directories) {
		_path.assign(directory);
		_path.push_back('/');
		_path.append(command);
		_path.append(".fish");
		_source.clear();
		if (!read_file(_path, _source))
			continue;
		parse_fish_completions(command, _source, fresh.spec);
		++_parses;
		fresh.found = true;
		break;
	}
	return fresh.found ? &fresh.spec : nullptr;
}

void fish_completions::command_boundary() noexcept {
	if (_watch.is_open() && _watch.drain() != 0)
		_specs.clear();
}

} // namespace lesh::ui
