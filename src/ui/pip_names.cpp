#include "ui/pip_names.h"

#include "ui/foreign_files.h"
#include "ui/slow_paths.h"

#include <algorithm>
#include <dirent.h>

namespace lesh::ui {
namespace {

// The folder `path` is in, or nothing.
[[nodiscard]] std::string_view folder_of(std::string_view path) noexcept {
	const std::size_t slash = path.rfind('/');
	return slash == std::string_view::npos ? std::string_view{} : path.substr(0, slash);
}

} // namespace

bool is_pip(std::string_view command) noexcept {
	return command.starts_with("pip") && command.find_first_not_of("0123456789.", 3) == std::string_view::npos;
}

bool pip_names::complete(const provider_request& request, provider_sink& sink) const {
	if (request.prefix.starts_with('-'))
		return false;
	std::string_view does;
	std::size_t first = 0;
	bool upgrades = false;
	for (std::size_t i = 1; i < request.current; ++i) {
		const std::string_view word = request.words[i];
		// Another Python's packages.
		if (word.starts_with("--python") || word.starts_with("--target") || word == "-t" || word.starts_with("--prefix")
		    || word.starts_with("--root"))
			return false;
		if (listed(" -r --requirement -c --constraint -e --editable -i --index-url --extra-index-url -f --find-links "
		           "--log --proxy --retries --timeout --cert --client-cert --cache-dir ",
		           word)) {
			if (++i == request.current)
				return false;  // the word is this option's
		} else if (is_option(word)) {
			upgrades = upgrades || word == "-U" || word == "--upgrade";
		} else if (does.empty()) {
			does = word;
			first = i + 1;
		}
	}
	const bool installs = does == "install" && upgrades;
	if (!installs && does != "uninstall" && does != "show")
		return false;
	const verdict is = const_cast<pip_names*>(this)->want(request);
	if (is == verdict::waiting)
		sink.wait();
	if (is != verdict::known)
		return is == verdict::waiting;
	for (const row& one : _rows)
		if (!given_already(request, first, one.name))
			sink.add(one.name, leshper::pager_kind::word, one.version);
	// `install` takes a folder or a wheel as well.
	if (installs && !_rows.empty())
		sink.answers_in_part();
	return !installs && !_rows.empty();
}

bool pip_names::prepare(const provider_request& request) {
	_slow = request.slow;
	const std::string_view program = request.words[0];
	std::string_view home;
	std::string_view path;
	if (request.knowledge != nullptr) {
		(void)request.knowledge->variable("HOME", home);
		(void)request.knowledge->path(path);
	}
	_asked.clear();
	if (program.find('/') == std::string_view::npos)
		_asked.assign(program);
	else if (!start_directory(request, _asked) || !go_to(request, program, _asked))
		_asked.clear();
	_asked.append("\n").append(home).append("\n").append(path);
	if (_asked == _wanted)
		return false;
	_wanted.assign(_asked);
	return true;
}

void pip_names::forget() noexcept {
	_folders = {};
	_next = 0;
	_rows = {};
}

// `lib/python3.14/site-packages` below `prefix`, or with no version known each that
// is there.
void pip_names::add_prefix(std::string_view prefix, std::string_view version) {
	tl::small_string lib{prefix};
	lib.append("/lib");
	if (prefix.empty() || (_slow != nullptr && !_slow->local(lib)))
		return;
	const auto add = [&](std::string_view python) {
		tl::small_string folder{std::string_view{lib}};
		folder.append("/").append(python).append("/site-packages");
		if (std::find(_folders.begin(), _folders.end(), folder) == _folders.end())
			_folders.push_back(std::move(folder));
	};
	if (!version.empty()) {
		add(version);
		return;
	}
	DIR* const all = ::opendir(lib.c_str());
	if (all == nullptr)
		return;
	while (const struct ::dirent* const one = ::readdir(all))
		if (const std::string_view name{one->d_name}; name.starts_with("python"))
			add(name);
	(void)::closedir(all);
}

void pip_names::find_folders() {
	std::string_view path{_wanted};
	const std::string_view program = path.substr(0, path.find('\n'));
	path.remove_prefix(program.size() + 1);
	const std::string_view home = path.substr(0, path.find('\n'));
	path.remove_prefix(home.size() + 1);

	// The script, and the Python in its first line.
	tl::small_string script;
	tl::small_string text;
	const auto begins = [&](std::string_view at) {
		file_stamp stamp;
		if (_slow != nullptr && !_slow->local(at))
			return false;
		const int fd = open_regular(at, stamp);
		if (fd < 0)
			return false;
		text.clear();
		(void)read_some(fd, text, 512);
		::close(fd);
		return true;
	};
	if (program.starts_with('/')) {
		if (!begins(script.assign(program)))
			return;
	} else {
		bool found = false;
		while (!found && !program.empty() && !path.empty()) {
			const std::string_view one = path.substr(0, path.find(':'));
			path.remove_prefix(std::min(one.size() + 1, path.size()));
			found = one.starts_with('/') && begins(script.assign(one).append("/").append(program));
		}
		if (!found)
			return;
	}
	std::string_view python{text};
	if (!python.starts_with("#!"))
		return;  // a program that looks for one, as Apple's
	python = python.substr(2, python.find_first_of(" \r\n", 2) - 2);
	std::string_view version = python.substr(python.rfind('/') + 1);
	if (!version.starts_with("python") || version.find('.') == std::string_view::npos)
		version = {};
	const std::string_view own = folder_of(folder_of(script));
	add_prefix(own, version);
	add_prefix(folder_of(folder_of(python)), version);
	// What `--user` installed, which a virtual environment does not see.
	tl::small_string at{own};
	if (home.empty() || version.empty() || file_stamp::of(at.append("/pyvenv.cfg")).exists())
		return;
	add_prefix(at.assign(home).append("/.local"), version);
#ifdef __APPLE__
	constexpr std::string_view kPython = "python";
	add_prefix(at.assign(home).append("/Library/Python/").append(version.substr(kPython.size())), kPython);
#endif
}

bool pip_names::read(bool begins) {
	if (begins) {
		forget();
		find_folders();
		return _folders.empty();
	}
	DIR* const all = ::opendir(_folders[_next++].c_str());
	if (all != nullptr) {
		while (const struct ::dirent* const one = ::readdir(all))
			take(one->d_name);
		(void)::closedir(all);
	}
	return _next == _folders.size();
}

// `requests-2.32.0.dist-info`, `future-0.18.2-py3.9.egg-info`.
void pip_names::take(std::string_view folder) {
	if (!folder.ends_with(".dist-info") && !folder.ends_with(".egg-info"))
		return;
	folder = folder.substr(0, folder.rfind('.'));
	const std::string_view name = folder.substr(0, folder.find('-'));
	folder.remove_prefix(std::min(name.size() + 1, folder.size()));
	const std::string_view version = folder.substr(0, folder.find('-'));
	if (name.starts_with('~') || !usable_name(name) || !presentable(version) || _rows.size() >= k_most
	    || std::any_of(_rows.begin(), _rows.end(), [&](const row& one) { return one.name == name; }))
		return;
	_rows.push_back({tl::small_string{name}, tl::small_string{version}});
}

} // namespace lesh::ui
