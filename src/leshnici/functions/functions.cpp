#include "leshnici/functions/functions.h"

#include "leshtl/small_string.h"
#include "runtime/diagnostic.h"

#include <sys/stat.h>
#include <unistd.h>

namespace lesh::leshnici {

bool program_comes_first(const runtime::shell_state& state, char** argv,
                         std::span<const std::string_view>) {
	const std::string_view name{argv[0]};
	std::string_view path = state.search_path();
	tl::small_string candidate;
	for (;;) {
		const std::size_t colon = path.find(':');
		const std::string_view directory = path.substr(0, colon);
		candidate.assign(directory.empty() ? std::string_view{"."} : directory);
		candidate += '/';
		candidate.append(name);
		struct ::stat st{};
		if (::stat(candidate.c_str(), &st) == 0 && S_ISREG(st.st_mode)
		    && ::access(candidate.c_str(), X_OK) == 0)
			return true;
		if (colon == std::string_view::npos)
			return false;
		path.remove_prefix(colon + 1);
	}
}

runtime::builtin_result only_a_function(runtime::shell_state&, const runtime::builtin_context&,
                                        char** argv) {
	runtime::report("%s: is a function, and runs only as a command", argv[0]);
	return {1, runtime::control_flow::normal, 1, runtime::failure_kind::operational};
}

void usage_clipcopy(const args::sink& out) {
	out("usage: clipcopy [file ...]\n"
	    "Puts the files, or what comes in, on the system clipboard. Over ssh the terminal\n"
	    "is asked to do it, for 75000 bytes at most.\n");
}

void usage_clippaste(const args::sink& out) {
	out("usage: clippaste [-h]\n"
	    "Writes what is on the system clipboard.\n");
}

void usage_copyfile(const args::sink& out) {
	out("usage: copyfile [-h] file\n"
	    "Puts what the file holds on the clipboard, as clipcopy does.\n");
}

void usage_copypath(const args::sink& out) {
	out("usage: copypath [path]\n"
	    "Puts the whole path, or the current directory's, on the clipboard, as clipcopy\n"
	    "does.\n");
}

void usage_extract(const args::sink& out) {
	out("usage: extract [-r] [-t directory] archive ...\n"
	    "  -r, --remove              remove an archive once it is unpacked\n"
	    "  -t, --to-directory dir    unpack there, not here\n"
	    "Unpacks each archive with the program for its kind. More than one thing in it\n"
	    "arrives in a directory named after the archive; nothing is written over.\n");
}

void usage_take(const args::sink& out) {
	out("usage: take [-h] directory ...\n"
	    "       take url-of-an-archive | url-of-a-git-repository\n"
	    "Makes the directories and goes into the last one, or fetches what the URL names\n"
	    "and goes into that.\n");
}

void usage_git_current_branch(const args::sink& out) {
	out("usage: git_current_branch\n"
	    "Writes the branch, or the short commit where none is checked out.\n");
}

void usage_git_develop_branch(const args::sink& out) {
	out("usage: git_develop_branch\n"
	    "Writes which of dev, devel, develop and development is a branch here; develop,\n"
	    "with status 1, when none is.\n");
}

void usage_git_main_branch(const args::sink& out) {
	out("usage: git_main_branch\n"
	    "Writes which of main, trunk, mainline, default, stable and master is a branch\n"
	    "here, or of origin or upstream; master, with status 1, when none is.\n");
}

} // namespace lesh::leshnici
