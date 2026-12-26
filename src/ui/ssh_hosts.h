#pragma once

// THE HOSTS OF ssh AND ITS KIN (#407): those that `~/.ssh/config` names, with the
// files it includes, and those `~/.ssh/known_hosts` remembers in plain text. Behind
// a host stands where it leads, `deploy@10.0.0.9`, when the configuration says so.
//
// READ, NEVER RUN, and read again only when one of the files or of the directories a
// pattern looked into has another size or time. No name is kept outside this process.
//
// A KEY IS NEVER OPENED. `Include ~/.ssh/*` names the keys as well, and ssh reads
// them for it. Here a file that a pattern found is left alone when its name is one
// that keys have, or when `NAME.pub` stands beside it.

#include "leshtl/heap.h"
#include "leshtl/name_table.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"
#include "ui/completion_provider.h"
#include "ui/foreign_files.h"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace lesh::ui {

class ssh_hosts {
public:
	struct host {
		tl::small_string name;
		tl::small_string about;
	};
	// Those of the configuration that `request`'s `-F` names, or of the user's.
	const tl::vector<host>& of(const provider_request& request);

private:
	static constexpr std::size_t k_most_known = std::size_t{4} << 20;
	static constexpr std::size_t k_most_config = std::size_t{1} << 20;  // all files together
	static constexpr std::size_t k_most_files = 64;
	static constexpr int k_deepest = 16;  // as in ssh

	struct source {
		tl::small_string path;
		file_stamp stamp;
	};
	bool add(std::string_view name);
	void read_config(std::string_view path, int depth, const provider_request& request);
	// The files that `pattern` names, and those below `directory` that `rest` does.
	void include(std::string_view pattern, int depth, const provider_request& request);
	void look_into(tl::small_string directory, std::string_view rest, int depth,
	               const provider_request& request);
	void read_known(std::string_view text);

	tl::vector<host> _hosts;
	tl::name_table<bool> _seen;
	tl::vector<source> _sources;
	tl::small_string _wanted;
	tl::small_string _read;  // the configuration `_hosts` is from; empty for none
	tl::small_string _known;
	tl::small_string _ssh;  // `~/.ssh/`, where a relative Include begins
	std::size_t _left = 0;
	bool _whole = false;  // nothing was left out that may answer later
};

} // namespace lesh::ui
