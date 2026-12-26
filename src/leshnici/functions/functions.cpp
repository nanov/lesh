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

} // namespace lesh::leshnici
