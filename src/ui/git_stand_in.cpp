#include "ui/git_stand_in.h"

#include "leshtl/decimal.h"
#include "lua/run.h"
#include "ui/foreign_files.h"
#include "ui/git_refs.h"
#include "ui/local_paths.h"

#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <optional>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <utility>

namespace lesh::ui {
namespace {

// A longer one is asked for each time.
constexpr std::size_t kMostSettings = std::size_t{256} * 1024;
constexpr std::size_t kMostAnswer = std::size_t{1} << 20;

// What git has in the common directory and a status reads. A link may lead nowhere:
// `packed-refs` comes with the first `git gc`. `logs` and `hooks` are left out.
constexpr std::string_view kLinks[] = {"objects", "refs", "packed-refs", "reftable", "info", "shallow"};

struct setting {
	std::string_view section;
	std::string_view sub;
	std::string_view key;
};

// `branch.main.merge`: the section ends at the first dot, the key begins at the last.
[[nodiscard]] setting parts_of(std::string_view name) noexcept {
	const std::size_t first = name.find('.');
	const std::size_t last = name.rfind('.');
	if (first == std::string_view::npos)
		return {};
	return {name.substr(0, first),
	        last > first ? name.substr(first + 1, last - first - 1) : std::string_view{},
	        name.substr(last + 1)};
}

template <std::size_t N>
[[nodiscard]] bool among(std::string_view word, const std::string_view (&list)[N]) noexcept {
	return std::find(std::begin(list), std::end(list), word) != std::end(list);
}

// WHAT A STATUS NEEDS, AND NOTHING THAT NAMES A PROGRAM. A setting that is not here
// is not copied, so a new one of a new git is harmless until somebody adds it.
[[nodiscard]] bool copied(const setting& one) noexcept {
	static constexpr std::string_view kCore[] = {
		"attributesfile", "autocrlf", "bare", "bigfilethreshold", "checkroundtripencoding", "checkstat",
		"commitgraph", "eol", "excludesfile", "filemode", "ignorecase", "ignorestat", "multipackindex",
		"precomposeunicode", "preloadindex", "protecthfs", "protectntfs", "repositoryformatversion",
		"safecrlf", "sparsecheckout", "sparsecheckoutcone", "splitindex", "symlinks", "trustctime",
		"untrackedcache", "usereplacerefs", "worktree"};
	static constexpr std::string_view kExtensions[] = {
		"compatobjectformat", "noop", "objectformat", "partialclone", "preciousobjects", "refstorage",
		"relativeworktrees"};
	static constexpr std::string_view kIndex[] = {"skiphash", "sparse", "threads", "version"};
	static constexpr std::string_view kBranch[] = {"merge", "remote"};
	// The URL for the user's own `includeIf "hasconfig:remote.*.url:"`.
	static constexpr std::string_view kRemote[] = {"fetch", "partialclonefilter", "promisor", "url"};
	static constexpr std::string_view kSubmodule[] = {"active", "ignore"};
	if (one.sub.empty())
		return (one.section == "core" && among(one.key, kCore))
		       || (one.section == "extensions" && among(one.key, kExtensions))
		       || (one.section == "index" && among(one.key, kIndex))
		       || (one.section == "status" && one.key == "showuntrackedfiles")
		       || (one.section == "diff" && one.key == "ignoresubmodules")
		       || (one.section == "submodule" && one.key == "active");
	return (one.section == "branch" && among(one.key, kBranch))
	       || (one.section == "remote" && among(one.key, kRemote))
	       || (one.section == "submodule" && among(one.key, kSubmodule));
}

void append_quoted(std::string_view text, tl::small_string& into) {
	into.push_back('"');
	for (const char c : text) {
		if (c == '"' || c == '\\')
			into.push_back('\\');
		if (c == '\n')
			into.append("\\n");
		else
			into.push_back(c);
	}
	into.push_back('"');
}

// Pairs of a scope and a setting, a NUL after each: `local`, and the name with its
// value on the next line, or with none for a bare `key`. False when the answer is not
// only what the two files say.
bool copy_settings(std::string_view answer, tl::small_string& into) {
	const auto take = [&] {
		const std::size_t at = answer.find('\0');
		const std::string_view piece = answer.substr(0, at);
		answer.remove_prefix(at == std::string_view::npos ? answer.size() : at + 1);
		return piece;
	};
	bool whole = true;
	while (!answer.empty()) {
		const std::string_view scope = take();
		const std::string_view said = take();
		if (scope != "local" && scope != "worktree")
			continue;
		const std::size_t line = said.find('\n');
		const setting one = parts_of(said.substr(0, line));
		whole = whole && one.section != "include" && one.section != "includeif";
		if (!copied(one))
			continue;
		into.push_back('[');
		into.append(one.section);
		if (!one.sub.empty()) {
			into.push_back(' ');
			append_quoted(one.sub, into);
		}
		into.append("]\n\t").append(one.key);
		if (line != std::string_view::npos) {
			const std::string_view value = said.substr(line + 1);
			into.append(" = ");
			if (one.section == "remote" && one.key == "url") {
				tl::small_string shown;
				append_url(value, shown);  // the token in it stays where it is
				append_quoted(shown, into);
			} else {
				append_quoted(value, into);
			}
		}
		into.push_back('\n');
	}
	return whole;
}

[[nodiscard]] bool write_file(const tl::small_string& path, std::string_view text) {
	const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
	if (fd < 0)
		return false;
	bool good = true;
	while (good && !text.empty()) {
		const ::ssize_t n = ::write(fd, text.data(), text.size());
		if (n > 0)
			text.remove_prefix(static_cast<std::size_t>(n));
		good = n > 0 || (n < 0 && errno == EINTR);
	}
	::close(fd);
	return good;
}

} // namespace

void git_stand_ins::clear() noexcept {
	if (_owner == ::getpid())
		for (entry& one : _entries)
			remove(one);
}

bool git_stand_ins::locate(std::string_view top, git_place& place) {
	tl::small_string path{top};
	path.append(path.ends_with('/') ? ".git" : "/.git");
	struct ::stat info {};
	if (!_paths->reaches(path, {}) || ::stat(path.c_str(), &info) != 0)
		return false;
	if (S_ISDIR(info.st_mode)) {
		place.link.clear();
		if (place.git != path || place.common != path) {
			place = {};
			place.git = place.common = path;
		}
		return true;
	}
	// A worktree or a submodule: `gitdir: <path>`.
	file_stamp stamp = file_stamp::from(info);
	if (place.link == path && place.link_stamp == stamp)
		return _paths->reaches(place.git, {}) && _paths->reaches(place.common, {});
	place = {};
	tl::small_string text;
	if (!read_regular(path, text, kLongestLine, stamp) || !text.starts_with("gitdir: "))
		return false;
	place_in(top, without_line_end(std::string_view{text}.substr(8)), place.git);
	if (!_paths->reaches(place.git, {}))
		return false;
	place.common = place.git;
	place.link = path;
	place.link_stamp = stamp;
	path.assign(place.git).append("/commondir");
	if (read_regular(path, text, kLongestLine, stamp))
		if (const std::string_view to = without_line_end(text); !to.empty())
			place_in(place.git, to, place.common);
	return _paths->reaches(place.common, {});
}

// `config`, and `config.worktree`. False when it cannot be known what is in them.
bool git_stand_ins::look(git_place& place) {
	tl::small_string paths[2];
	git_place::seen now[2];
	const ::time_t clock = ::time(nullptr);
	for (int i = 0; i < 2; ++i) {
		paths[i].assign(i == 0 ? place.common : place.git)
			.append(i == 0 ? "/config" : "/config.worktree");
		struct ::stat info {};
		if (!_paths->reaches(paths[i], {}))
			return false;
		if (::stat(paths[i].c_str(), &info) != 0) {
			if (errno != ENOENT)
				return false;
			now[i].settled = true;  // none is an answer too
			continue;
		}
		now[i].stamp = file_stamp::from(info);
#ifdef __APPLE__
		const struct ::timespec& changed = info.st_ctimespec;
#else
		const struct ::timespec& changed = info.st_ctim;
#endif
		now[i].changed = static_cast<std::int64_t>(changed.tv_sec) * 1'000'000'000 + changed.tv_nsec;
		now[i].settled = clock - changed.tv_sec > k_settled.count();
	}
	if (place.compared && now[0].settled && now[1].settled && now[0] == place.files[0]
	    && now[1] == place.files[1])
		return true;
	place.settings.clear();
	place.compared = false;
	for (int i = 0; i < 2; ++i) {
		tl::small_string text;
		file_stamp stamp;
		if (now[i].stamp.exists()
		    && (!read_regular(paths[i], text, kMostSettings, stamp) || stamp != now[i].stamp))
			return false;
		place.files[i] = now[i];
		place.settings.append(text);
		place.settings.push_back('\0');  // which of the two it was in
	}
	return place.compared = true;
}

std::string_view git_stand_ins::find(git_place& place) {
	if (!look(place)) {
		place.compared = false;
		return {};
	}
	for (entry& one : _entries)
		if (!one.directory.empty() && one.compared && one.git == place.git
		    && one.common == place.common && one.settings == place.settings)
			return one.directory;
	return {};
}

void git_stand_ins::question(lua::run_spec& run) {
	for (const std::string_view word : {"config", "--list", "--show-scope", "-z"})
		run.argv.emplace_back(word);
	run.env.emplace_back(tl::small_string{"GIT_CONFIG"}, std::nullopt);
	run.max_bytes = kMostAnswer;
}

std::string_view git_stand_ins::make(const git_place& place, std::string_view answer) {
	tl::small_string settings;
	const bool whole = copy_settings(answer, settings);
	// THE OLDEST GOES, and not an older one of the same repository: a run may read it.
	entry* const into = &_entries[std::exchange(_next, (_next + 1) % _entries.size())];
	const ::pid_t self = ::getpid();
	if (_owner != self) {
		// The folders of the shell this one was forked from are that one's.
		_entries = {};
		_owner = self;
	}
	remove(*into);

	tl::small_string base = _temporary != nullptr ? _temporary(_userdata) : tl::small_string{};
	while (base.size() > 1 && base.ends_with('/'))
		base.pop_back();
	if (!base.starts_with('/'))
		base.assign("/tmp");
	if (!_paths->reaches(base, {}))
		return {};
	base.append("/lesh-git.").append(tl::decimal{self}.view()).push_back('.');
	// `mkdir` never takes one that is there, so nobody can have laid one out.
	for (int tries = 0; into->directory.empty(); ++tries) {
		tl::small_string path{base};
		path.append(tl::decimal{_made++}.view());
		if (::mkdir(path.c_str(), 0700) == 0)
			into->directory = std::move(path);
		else if (errno != EEXIST || tries == 100)
			return {};
	}
	into->git = place.git;
	into->common = place.common;
	into->settings = place.settings;
	into->compared = place.compared && whole;
	tl::small_string path{into->directory};
	path.append("/config");
	bool good = write_file(path, settings);
	const auto link = [&](std::string_view name) {
		tl::small_string to{place.common};
		to.append("/").append(name);
		path.assign(into->directory).append("/").append(name);
		good = good && ::symlink(to.c_str(), path.c_str()) == 0;
	};
	for (const std::string_view name : kLinks)
		link(name);
	// The user's git-lfs keeps there what it makes of a changed file. Not a link that
	// leads nowhere: it could make no directory of that name.
	path.assign(place.common).append("/lfs");
	struct ::stat info {};
	if (place.compared && ::stat(path.c_str(), &info) == 0)
		link("lfs");
	if (!good) {
		remove(*into);
		return {};
	}
	return into->directory;
}

void git_stand_ins::use(std::string_view directory, lua::run_spec& run) {
	run.env.emplace_back(tl::small_string{"GIT_COMMON_DIR"}, tl::small_string{directory});
}

void git_stand_ins::forget(std::string_view directory) noexcept {
	for (entry& one : _entries)
		if (!one.directory.empty() && one.directory == directory)
			remove(one);
}

void git_stand_ins::remove(entry& one) noexcept {
	if (one.directory.empty())
		return;
	tl::small_string path;
	const auto drop = [&](std::string_view name) {
		path.assign(one.directory).append("/").append(name);
		(void)::unlink(path.c_str());
	};
	drop("config");
	drop("lfs");
	for (const std::string_view name : kLinks)
		drop(name);
	(void)::rmdir(one.directory.c_str());
	one = {};
}

} // namespace lesh::ui
