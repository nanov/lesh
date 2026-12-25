// zsh's `zcompile` (#418). Rc files compile their completion dump and their
// plugins with it. lesh has no compiled form and reads no `.zwc`, so this
// checks its arguments as zsh does and writes nothing.
//
// zsh parses the files and refuses one with a syntax error; here that error
// comes when the file is read.

#include "leshtl/nul_terminated.h"
#include "leshtl/string.h"
#include "runtime/builtins.h"
#include "runtime/diagnostic.h"
#include "runtime/own_functions.h"
#include "runtime/pattern.h"
#include "runtime/shell_state.h"

#include <fcntl.h>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>

namespace lesh::runtime {

namespace {

constexpr std::string_view kWho{"zcompile"};

builtin_result wrong(const char* what, std::string_view name = {}) {
	report_zsh(kWho, "%s%.*s", what, static_cast<int>(name.size()), name.data());
	return {1, control_flow::normal, 1, failure_kind::operational};
}

// A regular file that can be read, which is what zsh compiles.
bool readable_file(const char* path) noexcept {
	struct ::stat st{};
	return ::access(path, R_OK) == 0 && ::stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

// Whether the compiled `file` could be made where it would go.
bool could_write(std::string_view file) {
	const std::size_t slash = file.rfind('/');
	const tl::nul_terminated directory{slash == std::string_view::npos ? std::string_view{"."}
	                                                                   : file.substr(0, slash + 1)};
	return ::access(directory.c_str(), W_OK) == 0;
}

// Whether `autoload` would find a file, or a function of lesh's own, for `name`.
bool autoload_finds(const shell_state& state, std::string_view name) {
	if (!own_function_text(name).empty())
		return true;
	std::string_view directories;
	if (!state.lookup(std::string_view{"FPATH"}, directories))
		return false;
	tl::string file;
	while (!directories.empty()) {
		const std::size_t colon = directories.find(':');
		file.assign(directories.substr(0, colon));
		file.push_back('/');
		file.append(name);
		if (readable_file(file.c_str()))
			return true;
		directories = colon == std::string_view::npos ? std::string_view{}
		                                              : directories.substr(colon + 1);
	}
	return false;
}

} // namespace

builtin_result builtin_zcompile(shell_state& state, char** argv) {
	bool test = false, functions = false, autoloads = false, match = false;
	bool raw = false, mapped = false, zsh_style = false, ksh_style = false, no_aliases = false;
	char** at = argv + 1;
	for (; *at != nullptr && (*at)[0] == '-'; ++at) {
		const std::string_view word{*at};
		if (word == "-" || word == "--") {
			++at;
			break;
		}
		for (const char c : word.substr(1)) {
			switch (c) {
				case 't': test = true; break;
				case 'c': functions = true; break;
				case 'a': autoloads = true; break;
				case 'm': match = true; break;
				case 'R': raw = true; break;
				case 'M': mapped = true; break;
				case 'z': zsh_style = true; break;
				case 'k': ksh_style = true; break;
				case 'U': no_aliases = true; break;
				default: return wrong("bad option: -", {&c, 1});
			}
		}
	}
	const bool from_memory = functions || autoloads;
	if ((raw && mapped) || (zsh_style && ksh_style) || (match && !from_memory) ||
	    (functions && (no_aliases || zsh_style || ksh_style)))
		return wrong("illegal combination of options");
	if (*at == nullptr)
		return wrong("too few arguments");

	tl::string compiled{std::string_view{*at}};
	if (!compiled.view().ends_with(".zwc"))
		compiled.append(".zwc");
	if (test)
		return wrong("can't open zwc file: ", compiled.view());

	if (!from_memory) {
		// `zcompile file` compiles that one; after `zcompile file name...` it is
		// the names.
		for (char** file = at[1] != nullptr ? at + 1 : at; *file != nullptr; ++file)
			if (!readable_file(*file))
				return wrong("can't open file: ", *file);
	} else {
		bool any = false;
		// What keeps `name` out of the file, or null.
		const auto refused = [&](std::string_view name) -> const char* {
			const shell_state::function_definition* const def = state.lookup_function(name);
			if (def == nullptr)
				return "unknown function: ";
			if ((def->flags & shell_state::function_undefined) == 0)
				return functions ? nullptr : "function is already loaded: ";
			if (!autoloads)
				return "function is not loaded: ";
			return autoload_finds(state, name) ? nullptr : "can't load function: ";
		};
		const auto asked_for = [&](std::string_view name) {
			const auto* const def = state.lookup_function(name);
			return def != nullptr &&
			       ((def->flags & shell_state::function_undefined) != 0 ? autoloads : functions);
		};
		if (at[1] == nullptr || match) {
			for (const std::string_view name : state.function_names()) {
				bool wanted = at[1] == nullptr;
				for (char** pattern = at + 1; !wanted && *pattern != nullptr; ++pattern)
					wanted = state.name_matches(*pattern, name);
				if (!wanted || !asked_for(name))
					continue;
				any = true;
				if (const char* const why = refused(name); why != nullptr)
					return wrong(why, name);
			}
		} else {
			for (char** name = at + 1; *name != nullptr; ++name) {
				any = true;
				if (const char* const why = refused(*name); why != nullptr)
					return wrong(why, *name);
			}
		}
		if (!any)
			return wrong("no functions");
	}
	if (!could_write(compiled.view()))
		return wrong("can't write zwc file: ", compiled.view());
	return {0};
}

} // namespace lesh::runtime
