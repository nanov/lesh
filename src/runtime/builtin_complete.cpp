// bash's `complete`, `compgen` and `compopt` (#469): the specifications a
// script or a completion file gives, and the matches `compgen` makes from one.
// And what Tab makes from one (#487, shell_completion.h): the same generator, told
// the line.
//
// `compgen` is written so that the call completion files make for every key,
// `COMPREPLY=($(compgen -W "$words" -- "$cur"))`, runs in the shell: it is a
// builtin a layered `$( )` takes, its words are only handed to the parser when
// one of them has something to expand, and it reads no table it was not asked
// for.

#include "runtime/bash_tables.h"
#include "runtime/builtins.h"
#include "runtime/diagnostic.h"
#include "runtime/executor.h"
#include "runtime/glob.h"
#include "runtime/output_sink.h"
#include "runtime/pattern.h"
#include "runtime/shell_completion.h"
#include "runtime/shell_state.h"
#include "runtime/shopt.h"
#include "substrate/grapheme.h"
#include "substrate/shell_name.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <grp.h>
#include <netdb.h>
#include <pwd.h>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>

namespace lesh::runtime {

bash_tables& shell_state::writable_bash_tables() {
	if (_bash_tables == nullptr)
		_bash_tables = new bash_tables;
	return *_bash_tables;
}

void shell_state::drop_bash_tables() noexcept {
	delete _bash_tables;
	_bash_tables = nullptr;
}

namespace {

constexpr std::string_view kCompletionOptions[] = {
	"bashdefault", "default", "dirnames", "filenames", "fullquote", "noquote", "nosort", "nospace",
	"plusdirs"};
enum completion_option : uint16_t {
	opt_bashdefault = 1u << 0, opt_default = 1u << 1, opt_dirnames = 1u << 2,
	opt_filenames = 1u << 3, opt_fullquote = 1u << 4, opt_noquote = 1u << 5, opt_nosort = 1u << 6,
	opt_nospace = 1u << 7, opt_plusdirs = 1u << 8,
};

// `-A`'s names, and the letter some have. In the order a listing writes them,
// which is not the order `compgen` makes their matches in: see kOrder.
struct action_name {
	std::string_view name;
	char letter = '\0';
};
constexpr action_name kCompletionActions[] = {
	{"alias", 'a'}, {"builtin", 'b'}, {"command", 'c'}, {"directory", 'd'}, {"export", 'e'},
	{"file", 'f'}, {"group", 'g'}, {"job", 'j'}, {"keyword", 'k'}, {"service", 's'}, {"user", 'u'},
	{"variable", 'v'}, {"arrayvar"}, {"binding"}, {"disabled"}, {"enabled"}, {"function"},
	{"helptopic"}, {"hostname"}, {"running"}, {"setopt"}, {"shopt"}, {"signal"}, {"stopped"}};

constexpr uint32_t action(std::string_view name) {
	for (size_t i = 0; i < std::size(kCompletionActions); ++i)
		if (kCompletionActions[i].name == name)
			return 1u << i;
	return 0;
}

constexpr char kCompleteUsage[] =
	"complete: usage: complete [-abcdefgjksuv] [-pr] [-DEI] [-o option] [-A action] [-G globpat] "
	"[-W wordlist] [-F function] [-C command] [-X filterpat] [-P prefix] [-S suffix] [name ...]\n";
constexpr char kCompgenUsage[] =
	"compgen: usage: compgen [-V varname] [-abcdefgjksuv] [-o option] [-A action] [-G globpat] "
	"[-W wordlist] [-F function] [-C command] [-X filterpat] [-P prefix] [-S suffix] [word]\n";
constexpr char kCompoptUsage[] = "compopt: usage: compopt [-o|+o option] [-DEI] [name ...]\n";

builtin_result usage(const char* text) {
	std::fputs(text, stderr);
	return {2};
}

builtin_result failed() { return {1, control_flow::normal, 1, failure_kind::operational}; }

// --- the options the two share -------------------------------------------------

struct request {
	completion_spec spec;
	bool print = false;
	bool remove = false;
	bool by_default = false, empty_line = false, first_word = false;
	std::string_view variable{};  // -V
	bool has_variable = false;
	char** operands = nullptr;
};

[[nodiscard]] bool one_command_word(std::string_view name) noexcept {
	return name.find_first_of(" \t\n;&|<>()") == std::string_view::npos;
}

// 0, or the status of the refusal it reported.
int read_request(const shell_state&, char** argv, bool generates, request& out) {
	const char* const who = argv[0];
	const char* const how = generates ? kCompgenUsage : kCompleteUsage;
	char** at = argv + 1;
	for (; *at != nullptr && (*at)[0] == '-' && (*at)[1] != '\0'; ++at) {
		if (std::strcmp(*at, "--") == 0) {
			++at;
			break;
		}
		for (const char* c = *at + 1; *c != '\0'; ++c) {
			const auto* const simple = std::find_if(
				std::begin(kCompletionActions), std::end(kCompletionActions),
				[c](const action_name& one) { return one.letter == *c; });
			if (simple != std::end(kCompletionActions)) {
				out.spec.actions |= 1u << (simple - std::begin(kCompletionActions));
				continue;
			}
			if (!generates) {
				bool taken = true;
				switch (*c) {
					case 'p': out.print = true; break;
					case 'r': out.remove = true; break;
					case 'D': out.by_default = true; break;
					case 'E': out.empty_line = true; break;
					case 'I': out.first_word = true; break;
					default: taken = false; break;
				}
				if (taken)
					continue;
			}
			if (std::strchr("oAGWFCXPS", *c) == nullptr && !(generates && *c == 'V')) {
				report("%s: -%c: invalid option", who, *c);
				return usage(how).status;
			}
			const char letter = *c;
			const char* text = c + 1;
			if (*text == '\0') {
				text = *++at;
				if (text == nullptr) {
					report("%s: -%c: option requires an argument", who, letter);
					return usage(how).status;
				}
			}
			const auto keep = [&out, text](tl::small_string& to, completion_spec::part part) {
				to = text;
				out.spec.given |= part;
			};
			switch (letter) {
				case 'o': {
					const auto* const row = std::find(std::begin(kCompletionOptions),
					                                  std::end(kCompletionOptions), std::string_view{text});
					if (row == std::end(kCompletionOptions)) {
						report("%s: %s: invalid option name", who, text);
						return 2;
					}
					out.spec.options |= static_cast<uint16_t>(1u << (row - std::begin(kCompletionOptions)));
					break;
				}
				case 'A': {
					const uint32_t bit = action(text);
					if (bit == 0) {
						report("%s: %s: invalid action name", who, text);
						return 2;
					}
					out.spec.actions |= bit;
					break;
				}
				case 'G': keep(out.spec.glob, completion_spec::has_glob); break;
				case 'W': keep(out.spec.words, completion_spec::has_words); break;
				case 'X': keep(out.spec.filter, completion_spec::has_filter); break;
				case 'P': keep(out.spec.prefix, completion_spec::has_prefix); break;
				case 'S': keep(out.spec.suffix, completion_spec::has_suffix); break;
				case 'C': keep(out.spec.command, completion_spec::has_command); break;
				case 'F':
					keep(out.spec.function, completion_spec::has_function);
					if (!one_command_word(text)) {
						report("%s: `%s': not a valid identifier", who, text);
						return 2;
					}
					break;
				case 'V':
					out.variable = text;
					out.has_variable = true;
					break;
				default: break;
			}
			break;
		}
	}
	out.operands = at;
	return 0;
}

// --- the table -------------------------------------------------------------------

constexpr struct {
	completion_spec::subject of;
	char letter;
	const char* name;  // bash's own for it, in a complaint
} kSubjects[] = {
	{completion_spec::subject::by_default, 'D', "_DefaultCmD_"},
	{completion_spec::subject::empty_line, 'E', "_EmptycmD_"},
	{completion_spec::subject::first_word, 'I', "_InitialWorD_"},
};

completion_spec* find_spec(const shell_state& state, completion_spec::subject of,
                           std::string_view name) {
	bash_tables* const tables = state.bash_tables_or_null();
	if (tables == nullptr)
		return nullptr;
	for (completion_spec& one : tables->completions)
		if (one.of == of && one.name == name)
			return &one;
	return nullptr;
}

// Single quotes always, as bash writes the texts of a specification.
void put_quoted(tl::string& out, std::string_view text) {
	out.push_back('\'');
	for (const char c : text) {
		if (c == '\'')
			out.append("'\\''");
		else
			out.push_back(c);
	}
	out.push_back('\'');
}

// And only where a word needs them.
void put_word(tl::string& out, std::string_view text) {
	if (text.find_first_of("\n\t") != std::string_view::npos)
		put_quoted(out, text);
	else
		put_trace_word(out, text, emulation::bash);
}

void put_spec(output_sink& to, const completion_spec& spec) {
	tl::string out;
	out.append("complete");
	for (size_t i = 0; i < std::size(kCompletionOptions); ++i)
		if ((spec.options >> i & 1u) != 0) {
			out.append(" -o ");
			out.append(kCompletionOptions[i]);
		}
	for (size_t i = 0; i < std::size(kCompletionActions); ++i)
		if ((spec.actions >> i & 1u) != 0) {
			if (kCompletionActions[i].letter != '\0') {
				out.append(" -");
				out.push_back(kCompletionActions[i].letter);
			} else {
				out.append(" -A ");
				out.append(kCompletionActions[i].name);
			}
		}
	const auto text = [&](completion_spec::part part, char letter, const tl::small_string& what) {
		if ((spec.given & part) == 0)
			return;
		out.append(" -");
		out.push_back(letter);
		out.push_back(' ');
		if (part == completion_spec::has_function)
			put_word(out, what.view());
		else
			put_quoted(out, what.view());
	};
	text(completion_spec::has_glob, 'G', spec.glob);
	text(completion_spec::has_words, 'W', spec.words);
	text(completion_spec::has_prefix, 'P', spec.prefix);
	text(completion_spec::has_suffix, 'S', spec.suffix);
	text(completion_spec::has_filter, 'X', spec.filter);
	text(completion_spec::has_command, 'C', spec.command);
	text(completion_spec::has_function, 'F', spec.function);
	out.push_back(' ');
	if (spec.of == completion_spec::subject::command) {
		put_word(out, spec.name.view());
	} else {
		for (const auto& one : kSubjects)
			if (one.of == spec.of) {
				out.push_back('-');
				out.push_back(one.letter);
			}
	}
	out.push_back('\n');
	to.put(out.view());
}

// Each thing the command line names: the first of -D, -E and -I, or the names.
// `visit(subject, name)` answers whether it went well.
template <typename Visit>
builtin_result for_each_subject(const request& asked, Visit visit) {
	int status = 0;
	const bool named[] = {asked.by_default, asked.empty_line, asked.first_word};
	for (size_t i = 0; i < std::size(kSubjects); ++i)
		if (named[i])
			return visit(kSubjects[i].of, std::string_view{}, kSubjects[i].name) ? builtin_result{0}
			                                                                     : failed();
	for (char** name = asked.operands; *name != nullptr; ++name)
		if (!visit(completion_spec::subject::command, std::string_view{*name}, *name))
			status = 1;
	return {status, control_flow::normal, 1, failure_kind::operational};
}

bool no_spec(const char* who, const char* name) {
	report("%s: %s: no completion specification", who, name);
	return false;
}

} // namespace

builtin_result builtin_complete(shell_state& state, char** argv) {
	request asked;
	if (const int status = read_request(state, argv, false, asked); status != 0)
		return {status};
	const bool any = *asked.operands != nullptr || asked.by_default || asked.empty_line ||
	                 asked.first_word;
	bash_tables* const tables = state.bash_tables_or_null();
	output_sink out{state.captured_output()};

	if (asked.remove && !asked.print) {
		if (!any) {
			if (tables != nullptr)
				tables->completions.clear();
			return {0};
		}
		const bool had_none = tables == nullptr || tables->completions.empty();
		return for_each_subject(asked, [&](completion_spec::subject of, std::string_view name,
		                                   const char* shown) {
			completion_spec* const found = find_spec(state, of, name);
			// bash says nothing when there are no specifications at all.
			if (found == nullptr)
				return had_none || no_spec("complete", shown);
			tables->completions.erase(found);
			return true;
		});
	}
	if (asked.print || argv[1] == nullptr) {
		if (!any) {
			if (tables != nullptr)
				for (const completion_spec& one : tables->completions)
					put_spec(out, one);
			return {0};
		}
		return for_each_subject(asked, [&](completion_spec::subject of, std::string_view name,
		                                   const char* shown) {
			const completion_spec* const found = find_spec(state, of, name);
			if (found == nullptr)
				return no_spec("complete", shown);
			put_spec(out, *found);
			return true;
		});
	}
	if (!any)
		return usage(kCompleteUsage);
	bash_tables& to = state.writable_bash_tables();
	return for_each_subject(asked, [&](completion_spec::subject of, std::string_view name, const char*) {
		completion_spec one = asked.spec;
		one.of = of;
		one.name = name;
		if (completion_spec* const found = find_spec(state, of, name))
			*found = std::move(one);
		else
			to.completions.push_back(std::move(one));
		return true;
	});
}

// Without a name it speaks of the completion that Tab runs now, and for this once.
builtin_result builtin_compopt(shell_state& state, char** argv) {
	request asked;
	uint16_t on = 0, off = 0;
	char** at = argv + 1;
	for (; *at != nullptr && ((*at)[0] == '-' || (*at)[0] == '+') && (*at)[1] != '\0'; ++at) {
		if (std::strcmp(*at, "--") == 0) {
			++at;
			break;
		}
		const char sign = (*at)[0];
		for (const char* c = *at + 1; *c != '\0'; ++c) {
			if (*c == 'D' || *c == 'E' || *c == 'I') {
				(*c == 'D' ? asked.by_default : *c == 'E' ? asked.empty_line : asked.first_word) = true;
				continue;
			}
			if (*c != 'o') {
				report("compopt: %c%c: invalid option", sign, *c);
				return usage(kCompoptUsage);
			}
			const char* text = c + 1;
			if (*text == '\0' && (text = *++at) == nullptr) {
				report("compopt: %co: option requires an argument", sign);
				return usage(kCompoptUsage);
			}
			const auto* const row = std::find(std::begin(kCompletionOptions), std::end(kCompletionOptions),
			                                  std::string_view{text});
			if (row == std::end(kCompletionOptions)) {
				report("compopt: %s: invalid option name", text);
				return {2};
			}
			const auto bit = static_cast<uint16_t>(1u << (row - std::begin(kCompletionOptions)));
			(sign == '-' ? on : off) |= bit;
			break;
		}
	}
	asked.operands = at;
	output_sink out{state.captured_output()};
	const auto change = [&](completion_spec* found) {
		const completion_spec::subject of = found->of;
		const std::string_view name = found->name.view();
		if ((on | off) != 0) {
			found->options = static_cast<uint16_t>((found->options | on) & ~off);
			return true;
		}
		tl::string line;
		line.append("compopt");
		for (size_t i = 0; i < std::size(kCompletionOptions); ++i) {
			line.append((found->options >> i & 1u) != 0 ? " -o " : " +o ");
			line.append(kCompletionOptions[i]);
		}
		line.push_back(' ');
		if (of == completion_spec::subject::command)
			put_word(line, name);
		else
			for (const auto& one : kSubjects)
				if (one.of == of) {
					line.push_back('-');
					line.push_back(one.letter);
				}
		line.push_back('\n');
		out.put(line.view());
		return true;
	};
	if (*at == nullptr && !asked.by_default && !asked.empty_line && !asked.first_word) {
		const bash_tables* const tables = state.bash_tables_or_null();
		if (tables == nullptr || tables->running == nullptr) {
			report("compopt: not currently executing completion function");
			return failed();
		}
		(void)change(tables->running);
		return {0};
	}
	return for_each_subject(asked, [&](completion_spec::subject of, std::string_view name,
	                                   const char* shown) {
		completion_spec* const found = find_spec(state, of, name);
		return found == nullptr ? no_spec("compopt", shown) : change(found);
	});
}

// --- compgen -----------------------------------------------------------------------

namespace {

// The matches, in one buffer: a word list of thousands is one allocation that
// grows.
class match_list {
public:
	void add(std::string_view text) {
		_bytes.insert(_bytes.end(), text.data(), text.data() + text.size());
		_ends.push_back(static_cast<uint32_t>(_bytes.size()));
	}
	void add_if(std::string_view text, std::string_view word) {
		if (text.starts_with(word))
			add(text);
	}
	[[nodiscard]] size_t size() const noexcept { return _ends.size(); }
	[[nodiscard]] std::string_view operator[](size_t i) const noexcept {
		const uint32_t from = i == 0 ? 0 : _ends[i - 1];
		return {_bytes.data() + from, _ends[i] - from};
	}

private:
	tl::vector<char> _bytes;
	tl::vector<uint32_t> _ends;
};

// `text` without the backslashes that quote.
tl::small_string without_backslashes(std::string_view text) {
	tl::small_string out;
	for (size_t i = 0; i < text.size(); ++i) {
		if (text[i] == '\\' && i + 1 < text.size())
			++i;
		out.push_back(text[i]);
	}
	return out;
}

// The end of the quoted or `$( )` piece that starts at `i`, one past it;
// npos when it is never closed.
size_t end_of_quoted(std::string_view text, size_t i) {
	const char open = text[i];
	if (open == '\\')
		return i + 1 < text.size() ? i + 2 : i + 1;
	if (open == '\'') {
		const size_t close = text.find('\'', i + 1);
		return close == std::string_view::npos ? close : close + 1;
	}
	if (open == '"' || open == '`') {
		for (size_t at = i + 1; at < text.size();) {
			if (text[at] == open)
				return at + 1;
			if (text[at] == '\\' || (open == '"' && (text[at] == '$' || text[at] == '`')))
				at = end_of_quoted(text, at);
			else
				++at;
			if (at == std::string_view::npos)
				return at;
		}
		return std::string_view::npos;
	}
	// `$`
	if (i + 1 >= text.size() || (text[i + 1] != '(' && text[i + 1] != '{'))
		return i + 1;
	const char deeper = text[i + 1];
	const char close = deeper == '(' ? ')' : '}';
	int depth = 1;
	for (size_t at = i + 2; at < text.size();) {
		const char c = text[at];
		if (c == close && --depth == 0)
			return at + 1;
		if (c == deeper)
			++depth;
		at = c == '\\' || c == '\'' || c == '"' || c == '`' || c == '$' ? end_of_quoted(text, at)
		                                                                : at + 1;
		if (at == std::string_view::npos)
			return at;
	}
	return std::string_view::npos;
}

// -W: the words of `text`, which $IFS separates outside quotes, each expanded
// as a word of a command but for pathnames. `taken` gets them. False when an
// expansion failed.
//
// A LIST WITH NOTHING TO EXPAND IS SPLIT AND NO MORE. Otherwise it is written
// as the list of an array assignment, every character that would end a word
// there quoted, so the one expander reads it.
template <typename Take>
bool expand_word_list(shell_state& state, std::string_view text, Take take) {
	std::string_view ifs;
	if (!state.lookup("IFS", ifs))
		ifs = " \t\n";
	const bool plain = text.find_first_of("\\'\"$`~{") == std::string_view::npos;
	tl::string list;
	list.push_back('(');
	for (size_t i = 0; i < text.size();) {
		if (ifs.find(text[i]) != std::string_view::npos) {
			++i;
			continue;
		}
		const size_t begin = i;
		list.push_back(' ');
		for (; i < text.size() && ifs.find(text[i]) == std::string_view::npos;) {
			const char c = text[i];
			if (plain) {
				++i;
				continue;
			}
			if (c == '\\' || c == '\'' || c == '"' || c == '`' || c == '$') {
				const size_t end = end_of_quoted(text, i);
				if (end == std::string_view::npos) {
					report("compgen: %.*s: bad substitution", static_cast<int>(text.size() - i),
					       text.data() + i);
					return false;
				}
				list.append(text.substr(i, end - i));
				i = end;
				continue;
			}
			if (c == '\n') {
				list.append("$'\\n'");
			} else {
				if (std::strchr(" \t;&|<>()#[", c) != nullptr)
					list.push_back('\\');
				list.push_back(c);
			}
			++i;
		}
		if (plain)
			take(text.substr(begin, i - begin));
	}
	if (plain)
		return true;
	list.push_back(')');
	static constexpr std::string_view kScratch = "__lesh_compgen_words";
	const bool globs = state.opts().no_glob, traces = state.opts().trace;
	state.mutable_opts().no_glob = true;
	state.mutable_opts().trace = false;
	const bool ok = state.assign_list_text(kScratch, list.view(), false) == shell_state::list_text::assigned;
	state.mutable_opts().no_glob = globs;
	state.mutable_opts().trace = traces;
	parameter_value made;
	if (ok && state.lookup_value(kScratch, made) && made.is_array)
		for (uint32_t i = 0; i < made.elements.count; ++i)
			take(made.elements[i]);
	(void)state.unset(kScratch);
	return ok;
}

// The directory a word being completed names: `~`, `~user`, a leading `$NAME`
// and backslashes are read, nothing else is.
tl::string directory_of(const shell_state& state, std::string_view text) {
	tl::string out;
	const std::string_view first = text.substr(0, text.find('/'));
	std::string_view rest = text;
	if (first == "~") {
		std::string_view home;
		if (state.lookup("HOME", home)) {
			out.append(home);
			rest = text.substr(1);
		}
	} else if (first.starts_with('~')) {
		const tl::small_string user{first.substr(1)};
		if (const passwd* const row = ::getpwnam(user.c_str()); row != nullptr) {
			out.append(row->pw_dir);
			rest = text.substr(first.size());
		}
	} else if (first.starts_with('$')) {
		std::string_view name = first.substr(1);
		if (name.starts_with('{') && name.ends_with('}'))
			name = name.substr(1, name.size() - 2);
		if (std::string_view value; state.lookup(name, value)) {
			out.append(value);
			rest = text.substr(first.size());
		}
	}
	out.append(without_backslashes(rest).view());
	return out;
}

[[nodiscard]] bool is_directory(const char* path) noexcept {
	struct stat st{};
	return ::stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

// The files `word` begins, or the directories alone, or what can run. Bash
// reads backslashes in the directory and none in the name.
enum class wanted : uint8_t { files, directories, commands };
template <typename Take>
void files_starting(const shell_state& state, std::string_view word, wanted what, Take take) {
	const size_t slash = word.rfind('/');
	const std::string_view typed = slash == std::string_view::npos ? std::string_view{}
	                                                               : word.substr(0, slash + 1);
	const std::string_view base = word.substr(typed.size());
	tl::string path = typed.empty() ? tl::string{std::string_view{"."}} : directory_of(state, typed);
	DIR* const dir = ::opendir(path.c_str());
	if (dir == nullptr)
		return;
	if (path.empty() || path.back() != '/')
		path.push_back('/');
	const size_t root = path.size();
	tl::string match;
	while (const dirent* const one = ::readdir(dir)) {
		const std::string_view name{one->d_name};
		if (!name.starts_with(base) || (base.empty() && (name == "." || name == "..")))
			continue;
		if (what != wanted::files) {
			path.resize(root);
			path.append(name);
			const bool directory = one->d_type == DT_DIR ||
			                       ((one->d_type == DT_LNK || one->d_type == DT_UNKNOWN) &&
			                        is_directory(path.c_str()));
			if (what == wanted::directories ? !directory
			                                : !directory && ::access(path.c_str(), X_OK) != 0)
				continue;
		}
		match.assign(typed);
		match.append(name);
		take(match.view());
	}
	::closedir(dir);
}

// bash's reserved words, in its order.
constexpr std::string_view kKeywords[] = {
	"if", "then", "else", "elif", "fi", "case", "esac", "for", "select", "while", "until", "do",
	"done", "in", "function", "time", "{", "}", "!", "[[", "]]", "coproc"};

template <typename Take>
void commands_starting(const shell_state& state, std::string_view word, Take take) {
	if (word.find('/') != std::string_view::npos) {
		files_starting(state, word, wanted::commands, take);
		return;
	}
	for (const auto& row : state.aliases())
		if (row.name.starts_with(word))
			take(row.name);
	for (const std::string_view one : kKeywords)
		if (one.starts_with(word))
			take(one);
	for (const std::string_view one : state.function_names())
		if (one.starts_with(word))
			take(one);
	tl::vector<std::string_view> builtins;
	list_bash_builtins(state, builtin_choice::enabled, builtins);
	for (const std::string_view one : builtins)
		if (one.starts_with(word))
			take(one);
	std::string_view path = state.search_path();
	tl::string file;
	for (bool more = true; more;) {
		const size_t colon = path.find(':');
		more = colon != std::string_view::npos;
		file.assign(path.substr(0, colon));
		path.remove_prefix(more ? colon + 1 : path.size());
		if (file.empty())
			file.push_back('.');
		DIR* const dir = ::opendir(file.c_str());
		if (dir == nullptr)
			continue;
		file.push_back('/');
		const size_t root = file.size();
		while (const dirent* const one = ::readdir(dir)) {
			const std::string_view name{one->d_name};
			if (!name.starts_with(word) || one->d_type == DT_DIR || (name[0] == '.' && word.empty()))
				continue;
			file.resize(root);
			file.append(name);
			if (::access(file.c_str(), X_OK) == 0 &&
			    (one->d_type == DT_REG || !is_directory(file.c_str())))
				take(name);
		}
		::closedir(dir);
	}
}

// $HOSTFILE's names, or /etc/hosts's.
template <typename Take>
void hosts_starting(const shell_state& state, std::string_view word, Take take) {
	std::string_view named;
	if (!state.lookup("HOSTFILE", named) || named.empty())
		named = "/etc/hosts";
	std::FILE* const in = std::fopen(tl::string{named}.c_str(), "r");
	if (in == nullptr)
		return;
	char buffer[1024];
	while (std::fgets(buffer, sizeof buffer, in) != nullptr) {
		std::string_view line{buffer};
		line = line.substr(0, line.find('#'));
		for (bool address = true; !line.empty(); address = false) {
			const size_t start = line.find_first_not_of(" \t\r\n");
			if (start == std::string_view::npos)
				break;
			line.remove_prefix(start);
			const std::string_view one = line.substr(0, line.find_first_of(" \t\r\n"));
			line.remove_prefix(one.size());
			if (!address && one.starts_with(word))
				take(one);
		}
	}
	std::fclose(in);
}

template <typename Take>
void signals_starting(std::string_view word, Take take) {
	tl::small_string name;
	const auto offer = [&](std::string_view one) {
		if (one.starts_with(word))
			take(one);
	};
	offer("EXIT");
	for (int signo = 1; signo < NSIG; ++signo) {
		const std::string_view one = signal_state::signal_name(signo);
		if (one.empty())
			continue;
		name = "SIG";
		name.append(one);
		offer(name.view());
	}
	for (const std::string_view one : {"DEBUG", "ERR", "RETURN"})
		offer(one);
}

template <typename Take>
void variables_starting(const shell_state& state, std::string_view word, uint32_t actions, Take take) {
	const auto offer = [&](bool wanted, std::string_view name) {
		if (wanted && name.starts_with(word))
			take(name);
	};
	// The arrays the shell answers itself, which are in no table.
	const auto answered = [&](auto visit) {
		for (const std::string_view one : {"BASH_ARGC", "BASH_ARGV", "BASH_LINENO", "BASH_SOURCE",
		                                   "BASH_VERSINFO", "DIRSTACK", "FUNCNAME", "GROUPS"})
			if (parameter_value made; one.starts_with(word) && state.lookup_value(one, made))
				visit(one);
	};
	const auto rows = state.variables();
	if ((actions & action("arrayvar")) != 0) {
		answered(take);
		for (const auto& row : rows)
			offer((row.is_array || row.is_hash) && row.assigned, row.name);
	}
	if ((actions & action("export")) != 0)
		for (const auto& row : rows)
			offer(row.exported && row.assigned, row.name);
	if ((actions & action("variable")) != 0) {
		tl::string listed;
		state.names_starting(word, listed);
		answered([&](std::string_view one) {
			listed.append(one);
			listed.push_back(' ');
		});
		tl::vector<std::string_view> names;
		for (std::string_view rest = listed.view(); !rest.empty();) {
			const size_t end = rest.find(' ');
			names.push_back(rest.substr(0, end));
			rest.remove_prefix(end + 1);
		}
		std::sort(names.begin(), names.end());
		names.erase(std::unique(names.begin(), names.end()), names.end());
		for (const std::string_view one : names)
			take(one);
	}
}

// The matches of every action asked for, in the order bash makes them.
void run_actions(const shell_state& state, uint32_t actions, std::string_view word, match_list& to) {
	const auto take = [&to](std::string_view one) { to.add(one); };
	const auto asked = [actions](std::string_view name) { return (actions & action(name)) != 0; };
	const auto builtins = [&](builtin_choice which) {
		tl::vector<std::string_view> names;
		list_bash_builtins(state, which, names);
		for (const std::string_view one : names)
			to.add_if(one, word);
	};
	const auto jobs = [&](uint8_t states) {
		tl::vector<shell_state::job_row> rows;
		state.list_jobs(rows);
		for (const auto& row : rows)
			if ((states & (row.stopped ? 2 : 1)) != 0)
				to.add_if(row.text.view().substr(0, row.text.view().find_first_of(" \t")), word);
	};
	if (asked("alias"))
		for (const auto& row : state.aliases())
			to.add_if(row.name, word);
	variables_starting(state, word, actions & action("arrayvar"), take);
	if (asked("binding"))
		for (const std::string_view one : line_editor_functions())
			to.add_if(one, word);
	if (asked("builtin"))
		builtins(builtin_choice::all);
	if (asked("disabled"))
		builtins(builtin_choice::disabled);
	if (asked("enabled"))
		builtins(builtin_choice::enabled);
	variables_starting(state, word, actions & action("export"), take);
	if (asked("function"))
		for (const std::string_view one : state.function_names())
			to.add_if(one, word);
	if (asked("helptopic"))
		builtins(builtin_choice::all);
	if (asked("hostname"))
		hosts_starting(state, word, take);
	if (asked("job"))
		jobs(3);
	if (asked("keyword"))
		for (const std::string_view one : kKeywords)
			to.add_if(one, word);
	if (asked("running"))
		jobs(1);
	if (asked("setopt"))
		for (size_t i = 0; !bash_option_name_at(i).empty(); ++i)
			to.add_if(bash_option_name_at(i), word);
	if (asked("shopt"))
		for (const shopt::descriptor& one : shopt::kTable)
			to.add_if(one.name, word);
	if (asked("signal"))
		signals_starting(word, take);
	if (asked("stopped"))
		jobs(2);
	variables_starting(state, word, actions & action("variable"), take);
	if (asked("command"))
		commands_starting(state, word, take);
	if (asked("file"))
		files_starting(state, word, wanted::files, take);
	if (asked("user")) {
		::setpwent();
		while (const passwd* const row = ::getpwent())
			to.add_if(row->pw_name, word);
		::endpwent();
	}
	if (asked("group")) {
		::setgrent();
		while (const group* const row = ::getgrent())
			to.add_if(row->gr_name, word);
		::endgrent();
	}
	if (asked("service")) {
		::setservent(0);
		while (const servent* const row = ::getservent()) {
			to.add_if(row->s_name, word);
			for (char** alias = row->s_aliases; alias != nullptr && *alias != nullptr; ++alias)
				to.add_if(*alias, word);
		}
		::endservent();
	}
	if (asked("directory"))
		files_starting(state, word, wanted::directories, take);
}

// A shell word that is `text` and nothing else.
void append_quoted(tl::string& out, std::string_view text) {
	out.push_back(' ');
	put_quoted(out, text);
}

// What a completion function or command is told. `compgen` has no line, and
// neither have its words a number.
struct told {
	std::string_view command = "compgen", word, previous;
	bool line_edited = false;
	std::string_view line;
	size_t cursor = 0;
	std::span<const std::string_view> words;
	size_t current = 0;
};

// The names it is told by, which bash takes away afterwards.
class completion_variables {
public:
	completion_variables(shell_state& state, const told& what, bool exported) : _state(state) {
		const auto say = [&](std::string_view name, std::string_view value) {
			(void)state.set(name, value);
			if (exported)
				state.mark_exported(name);
		};
		say(kNames[0], what.line);
		say(kNames[1], tl::decimal{grapheme::characters(what.line.substr(0, what.cursor))});
		// A chosen match goes into the line as it is, which is what readline's
		// `menu-complete` does, `%`: functions that would write a description
		// behind each match for Tab's list leave it out for this one.
		say(kNames[2], what.line_edited ? "37" : "0");
		say(kNames[3], what.line_edited ? "9" : "0");
	}
	~completion_variables() {
		for (const std::string_view one : kNames)
			(void)_state.unset(one);
	}
	completion_variables(const completion_variables&) = delete;
	completion_variables& operator=(const completion_variables&) = delete;

private:
	static constexpr std::string_view kNames[] = {"COMP_LINE", "COMP_POINT", "COMP_TYPE", "COMP_KEY"};
	shell_state& _state;
};

// `name command word previous`, as a function and a command are called.
void append_call(tl::string& line, const told& what) {
	append_quoted(line, what.command);
	append_quoted(line, what.word);
	append_quoted(line, what.previous);
}

// -F: the function's $COMPREPLY. False when the shell is leaving. `again`: it said
// 124, which asks Tab to start again with a new specification.
bool run_function(shell_state& state, std::string_view function, const told& what, match_list& to,
                  bool& again) {
	int status = 0;
	if (!state.has_function(function)) {
		report("completion: function `%.*s' not found", static_cast<int>(function.size()),
		       function.data());
		return true;
	}
	{
		const completion_variables names{state, what, false};
		(void)state.set("COMP_CWORD", what.words.empty() ? std::string_view{"-1"}
		                                                 : std::string_view{tl::decimal{what.current}});
		if (what.line_edited || !state.is_array("COMP_WORDS"))
			(void)state.set_array("COMP_WORDS", what.words);
		tl::string line;
		put_quoted(line, function);
		append_call(line, what);
		if (!state.run_in_builtin(line.view(), &status))
			return false;
	}
	(void)state.unset("COMP_CWORD");
	(void)state.unset("COMP_WORDS");
	parameter_value made;
	again = status == 124;
	if (!state.lookup_value("COMPREPLY", made))
		return true;
	if (again)
		;  // no answer yet
	else if (!made.is_array)
		to.add(made.scalar);
	else if (!state.is_hash("COMPREPLY"))
		for (uint32_t i = 0; i < made.elements.count; ++i)
			to.add(made.elements[i]);
	(void)state.unset("COMPREPLY");
	return true;
}

// -C: a match per line the command writes. A backslash keeps a newline.
void run_command(shell_state& state, std::string_view command, const told& what, match_list& to) {
	const completion_variables names{state, what, true};
	tl::string line;
	line.append("$(");
	line.append(command);
	append_call(line, what);
	line.append("\n)");
	tl::string said;
	if (!state.substitute_prompt(line.view(), said))
		return;
	tl::string one;
	for (size_t i = 0; i <= said.size(); ++i) {
		if (i < said.size() && said[i] == '\\' && i + 1 < said.size() && said[i + 1] == '\n') {
			one.append("\\\n");
			++i;
		} else if (i < said.size() && said[i] != '\n') {
			one.push_back(said[i]);
		} else {
			if (!one.empty())
				to.add(one.view());
			one.clear();
		}
	}
}

// -G: a glob, in the options' dialect.
void run_glob(const shell_state& state, std::string_view pattern, match_list& to) {
	tl::buffer_pool pool{1 << 14};
	tl::arena_blocks blocks{pool};
	tl::arena_array<std::string_view> found{pool, 16};
	const auto& opts = state.opts();
	const uint8_t flags = opts.on(zsh_opt::opt::globdots) ? glob_dots : 0;
	if (expand_pathnames(blocks, pattern, pattern, found, /*keep_unmatched=*/false, flags,
	                     zsh_opt::pattern_dialect(opts.flags))) {
		for (const std::string_view one : found)
			to.add(one);
		return;
	}
	if (const tl::small_string plain = without_backslashes(pattern);
	    !plain.empty() && ::access(plain.c_str(), F_OK) == 0)
		to.add(plain.view());
}

// -X: `&` is the word, `\&` an ampersand, and `!` in front keeps what matches.
class match_filter {
public:
	match_filter(const shell_state& state, const completion_spec& spec, std::string_view word)
		: _dialect(zsh_opt::pattern_dialect(state.opts().flags)) {
		std::string_view text = spec.filter.view();
		if ((spec.given & completion_spec::has_filter) == 0 || text.empty())
			return;
		_on = true;
		if (text.front() == '!') {
			_keeps = true;
			text.remove_prefix(1);
		}
		for (size_t i = 0; i < text.size(); ++i) {
			if (text[i] == '&') {
				_pattern.append(word);
			} else {
				if (text[i] == '\\' && i + 1 < text.size() && text[i + 1] != '&')
					_pattern.push_back(text[i++]);
				else if (text[i] == '\\' && i + 1 < text.size())
					++i;
				_pattern.push_back(text[i]);
			}
		}
	}
	[[nodiscard]] bool drops(std::string_view match) const {
		return _on && pattern_match(_pattern.view(), match, false, _dialect) != _keeps;
	}

private:
	uint8_t _dialect;
	bool _on = false;
	bool _keeps = false;
	tl::small_string _pattern;
};

enum class generated : uint8_t { done, failed, leaving, again };

// Every match `spec` makes for the word, in bash's order. The options are read
// last: a function may have changed them.
generated generate(shell_state& state, const completion_spec& spec, const told& what, match_list& out) {
	const std::string_view word = what.word;
	match_list found;
	bool again = false;
	if (spec.actions != 0)
		run_actions(state, spec.actions, word, found);
	if ((spec.given & completion_spec::has_glob) != 0)
		run_glob(state, spec.glob.view(), found);
	if ((spec.given & completion_spec::has_words) != 0) {
		const tl::small_string plain = without_backslashes(word);
		if (!expand_word_list(state, spec.words.view(),
		                      [&](std::string_view one) { found.add_if(one, plain.view()); }))
			return generated::failed;
	}
	if ((spec.given & completion_spec::has_function) != 0 &&
	    !run_function(state, spec.function.view(), what, found, again))
		return generated::leaving;
	if (again && what.line_edited)
		return generated::again;
	if ((spec.given & completion_spec::has_command) != 0)
		run_command(state, spec.command.view(), what, found);

	tl::string whole;
	const match_filter filter{state, spec, word};
	for (size_t i = 0; i < found.size(); ++i) {
		if (filter.drops(found[i]))
			continue;
		if ((spec.given & (completion_spec::has_prefix | completion_spec::has_suffix)) == 0) {
			out.add(found[i]);
			continue;
		}
		whole.assign(spec.prefix.view());
		whole.append(found[i]);
		whole.append(spec.suffix.view());
		out.add(whole.view());
	}
	if ((spec.options & opt_plusdirs) != 0 || (out.size() == 0 && (spec.options & opt_dirnames) != 0))
		files_starting(state, word, wanted::directories, [&out](std::string_view one) { out.add(one); });
	return generated::done;
}

// --- the line, as bash cuts it ------------------------------------------------------

[[nodiscard]] constexpr bool blank(char c) noexcept { return c == ' ' || c == '\t' || c == '\n'; }

// The end of the word at `i`: the first of `breaks` outside quotes.
size_t end_of_word(std::string_view line, size_t i, std::string_view breaks) {
	while (i < line.size()) {
		const char c = line[i];
		if (c == '\\' || c == '\'' || c == '"' || c == '`' || c == '$') {
			const size_t end = end_of_quoted(line, i);
			if (end == std::string_view::npos)
				return line.size();
			i = end;
		} else if (breaks.find(c) != std::string_view::npos) {
			return i;
		} else {
			++i;
		}
	}
	return i;
}

// $COMP_WORDS and $COMP_CWORD: a run of break characters that are no blanks is a
// word of its own, and a cursor between two words stands in an empty one.
size_t split_line(std::string_view line, size_t cursor, std::string_view breaks,
                  tl::vector<std::string_view>& words) {
	constexpr size_t none = static_cast<size_t>(-1);
	size_t current = none;
	size_t i = 0;
	while (i < line.size() && blank(line[i]))
		++i;
	size_t end = i;
	while (i < line.size()) {
		end = end_of_word(line, i, breaks);
		if (end == i)
			for (++end; end < line.size() && !blank(line[end]) && breaks.find(line[end]) != std::string_view::npos;)
				++end;
		if (current == none && cursor < i) {
			words.push_back(line.substr(cursor, 0));
			current = words.size() - 1;
		} else if (cursor >= i && cursor <= end) {
			current = words.size();  // of two that touch there, the second
		}
		words.push_back(line.substr(i, end - i));
		for (i = end; i < line.size() && blank(line[i]) && breaks.find(line[i]) != std::string_view::npos;)
			++i;
	}
	if (current == none) {
		words.push_back(line.substr(line.size()));
		current = words.size() - 1;
	}
	return current;
}

// Where the word begins that readline completes, and the quote open in front of it.
size_t begin_of_word(std::string_view line, size_t cursor, std::string_view breaks, char& quote) {
	size_t begin = 0, behind_quote = 0;
	char open = '\0';
	for (size_t i = 0; i < cursor; ++i) {
		const char c = line[i];
		if (c == '\\' && open != '\'') {
			++i;
			continue;
		}
		if (open != '\0') {
			if (c == open)
				open = '\0';
			continue;
		}
		if (c == '\'' || c == '"') {
			open = c;
			behind_quote = i + 1;
		}
		// `@` begins a host's name.
		if (breaks.find(c) != std::string_view::npos)
			begin = c == '@' ? i : i + 1;
	}
	quote = open;
	return open != '\0' ? behind_quote : begin;
}

struct found_spec {
	completion_spec* spec = nullptr;
	std::string_view name;
};

// The specification for the question: the command's as it is written, then by its
// last part, then -D's; -I's for a name, -E's for an empty line.
found_spec spec_for(const shell_state& state, const completion_question& asked) noexcept {
	using subject = completion_spec::subject;
	if (asked.at == completion_question::place::empty_line)
		return {find_spec(state, subject::empty_line, {}), kSubjects[1].name};
	if (asked.at == completion_question::place::command_name)
		return {find_spec(state, subject::first_word, {}), kSubjects[2].name};
	const std::string_view name = asked.line.substr(0, asked.line.find_first_of(" \t\n"));
	completion_spec* spec = find_spec(state, subject::command, name);
	if (const size_t slash = name.rfind('/'); spec == nullptr && slash != std::string_view::npos)
		spec = find_spec(state, subject::command, name.substr(slash + 1));
	if (spec == nullptr)
		spec = find_spec(state, subject::by_default, {});
	return {spec, name};
}

} // namespace

bool finds_completion(const shell_state& state, const completion_question& asked) noexcept {
	return spec_for(state, asked).spec != nullptr;
}

void run_completion(shell_state& state, const completion_question& asked, completion_reply& into) {
	into.clear();
	std::string_view breaks;
	if (!state.lookup("COMP_WORDBREAKS", breaks))
		breaks = kWordBreaks;
	const tl::small_string own_breaks{breaks};  // the function may set it
	tl::vector<std::string_view> words;
	told what;
	what.line_edited = true;
	what.line = asked.line;
	what.cursor = std::min(asked.cursor, asked.line.size());
	what.current = split_line(asked.line, what.cursor, own_breaks.view(), words);
	what.words = {words.data(), words.size()};
	into.from = begin_of_word(asked.line, what.cursor, own_breaks.view(), into.quote);
	const std::string_view word = asked.line.substr(into.from, what.cursor - into.from);
	what.word = word;
	switch (asked.at) {
		case completion_question::place::argument:
			what.previous = what.current != 0 ? words[what.current - 1] : std::string_view{};
			break;
		case completion_question::place::command_name: what.previous = word; break;
		case completion_question::place::empty_line:
			words.clear();
			what.words = {};
			break;
	}

	match_list out;
	uint16_t options = 0;
	completion_spec last;
	// 124 STARTS OVER, with what the function registered meanwhile. The same
	// function again would say the same, and a chain of new ones has to end.
	for (int turns = 0;; ++turns) {
		const found_spec found = spec_for(state, asked);
		if (found.spec == nullptr ||
		    (turns != 0 && (turns == 32 || (found.spec->of == last.of && found.spec->name == last.name &&
		                                    found.spec->function == last.function))))
			return;
		// A copy: the function may register others, and `compopt` changes this one.
		last = *found.spec;
		what.command = found.name;
		out = match_list{};
		bash_tables& tables = state.writable_bash_tables();
		completion_spec* const outer = std::exchange(tables.running, &last);
		const generated how = generate(state, last, what, out);
		if (bash_tables* const now = state.bash_tables_or_null())
			now->running = outer;
		if (how == generated::again)
			continue;
		if (how == generated::leaving)
			into.interrupted = true;
		if (how != generated::done)
			return;
		options = last.options;
		break;
	}

	into.filenames = (options & (opt_filenames | opt_fullquote)) != 0 ||
	                 (last.actions & (action("file") | action("directory"))) != 0 ||
	                 (last.given & completion_spec::has_glob) != 0 ||
	                 (out.size() != 0 && (options & (opt_dirnames | opt_plusdirs)) != 0);
	into.verbatim = (options & opt_noquote) != 0;
	into.no_space = (options & opt_nospace) != 0;
	into.keep_order = (options & opt_nosort) != 0;
	if (out.size() == 0)
		into.then = (options & (opt_default | opt_bashdefault)) != 0 && word.starts_with('$')
		                ? completion_reply::otherwise::variables
		            : (options & opt_default) != 0 ? completion_reply::otherwise::files
		                                           : completion_reply::otherwise::nothing;
	for (size_t i = 0; i < out.size(); ++i) {
		completion_reply::match one;
		one.at = static_cast<uint32_t>(into.text.size());
		one.length = static_cast<uint32_t>(out[i].size());
		if (into.filenames)
			one.is = is_directory(directory_of(state, out[i]).c_str()) ? completion_reply::kind::directory
			                                                           : completion_reply::kind::file;
		into.text.insert(into.text.end(), out[i].data(), out[i].data() + out[i].size());
		into.matches.push_back(one);
	}
}

builtin_result builtin_compgen(shell_state& state, char** argv) {
	request asked;
	if (const int status = read_request(state, argv, true, asked); status != 0)
		return {status};
	const std::string_view to = asked.variable;
	if (asked.has_variable) {
		if (!shell_name::is(to)) {
			report("compgen: `%.*s': not a valid identifier", static_cast<int>(to.size()), to.data());
			return {2};
		}
		if (state.is_hash(to)) {
			report("compgen: %.*s: not an indexed array", static_cast<int>(to.size()), to.data());
			return failed();
		}
		if (state.is_readonly(to)) {
			shell_state::report_readonly({}, to);
			return failed();
		}
	}
	const completion_spec& spec = asked.spec;
	if (!asked.has_variable && spec.given == 0 && spec.actions == 0 && spec.options == 0)
		return {0};
	const std::string_view word =
		*asked.operands != nullptr ? std::string_view{*asked.operands} : std::string_view{};
	if ((spec.given & completion_spec::has_function) != 0)
		report("compgen: warning: -F option may not work as you expect");
	if ((spec.given & completion_spec::has_command) != 0)
		report("compgen: warning: -C option may not work as you expect");

	match_list out;
	switch (generate(state, spec, told{.word = word}, out)) {
		case generated::failed: return failed();
		case generated::leaving: return {state.last_status()};
		case generated::done:
		case generated::again: break;
	}
	// And something at all.
	tl::string whole;
	const auto take = [&out](std::string_view one) { out.add(one); };
	if (out.size() == 0 && (spec.options & opt_bashdefault) != 0 && word.starts_with('$'))
		variables_starting(state, word.substr(word.starts_with("${") ? 2 : 1), action("variable"),
		                   [&](std::string_view one) {
			                   whole.assign(word.substr(0, word.starts_with("${") ? 2 : 1));
			                   whole.append(one);
			                   if (word.starts_with("${"))
				                   whole.push_back('}');
			                   out.add(whole.view());
		                   });
	if (out.size() == 0 && (spec.options & opt_default) != 0)
		files_starting(state, word, wanted::files, take);

	if (asked.has_variable) {
		tl::vector<std::string_view> elements;
		elements.reserve(out.size());
		for (size_t i = 0; i < out.size(); ++i)
			elements.push_back(out[i]);
		if (!state.set_array(to, {elements.data(), elements.size()}))
			return failed();
	} else {
		output_sink sink{state.captured_output()};
		for (size_t i = 0; i < out.size(); ++i) {
			sink.put(out[i]);
			sink.put('\n');
		}
	}
	return out.size() != 0 ? builtin_result{0} : failed();
}

} // namespace lesh::runtime
