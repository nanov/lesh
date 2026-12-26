#include "ui/brew_names.h"

#include "ui/foreign_files.h"
#include "ui/slow_paths.h"

#include <algorithm>
#include <dirent.h>
#include <unistd.h>

namespace lesh::ui {
namespace {

// Those that take a formula or a cask, a formula only, and a tap.
constexpr std::string_view kEither =
	" uninstall remove rm upgrade reinstall info abv list ls outdated cleanup home homepage edit cat desc"
	" fetch log ";
constexpr std::string_view kFormula =
	" link ln unlink pin unpin deps uses postinstall post_install test linkage options gist-logs bottle ";
constexpr std::string_view kService = " start stop restart run kill info ";

// Each name in `directory` that begins with no dot; nothing for none.
template <typename Each>
void each_entry(const tl::small_string& directory, Each&& each) {
	DIR* const all = ::opendir(directory.c_str());
	if (all == nullptr)
		return;
	while (const struct ::dirent* const one = ::readdir(all))
		if (one->d_name[0] != '.' && !each(std::string_view{one->d_name}))
			break;
	(void)::closedir(all);
}

} // namespace

bool brew_names::complete(const provider_request& request, provider_sink& sink) const {
	if (is_option(request.prefix))
		return false;
	std::size_t at = 1;
	while (at < request.current && is_option(request.words[at]))
		++at;
	if (at >= request.current)
		return false;
	const std::string_view subcommand = request.words[at++];
	bool formulae = true;
	bool casks = listed(kEither, subcommand);
	const bool taps = subcommand == "untap";
	if (subcommand == "services") {
		while (at < request.current && is_option(request.words[at]))
			++at;
		if (at >= request.current || !listed(kService, request.words[at++]))
			return false;
	} else if (!casks && !taps && !listed(kFormula, subcommand)) {
		return false;
	}
	for (std::size_t i = 1; i < request.current; ++i) {
		if (listed(" --cask --casks ", request.words[i]))
			formulae = false;
		if (listed(" --formula --formulae ", request.words[i]))
			casks = false;
	}
	const verdict is = const_cast<brew_names*>(this)->want(request);
	if (is == verdict::waiting)
		sink.wait();
	if (is != verdict::known)
		return is == verdict::waiting;
	if (_rows.empty())
		return false;
	for (const row& one : _rows) {
		const bool fits = taps ? one.is == kind::tap : one.is == kind::formula ? formulae : one.is == kind::cask && casks;
		if (fits && !given_already(request, at, view(one.name)))
			sink.add(view(one.name), leshper::pager_kind::word, view(one.version));
	}
	return true;
}

bool brew_names::prepare(const provider_request& request) {
	_slow = request.slow;
	std::string_view prefix;
	if (request.knowledge != nullptr)
		(void)request.knowledge->variable("HOMEBREW_PREFIX", prefix);
	if (_wanted == prefix)
		return false;
	_wanted.assign(prefix);
	return true;
}

brew_names::run brew_names::keep(std::string_view text) {
	const run one{static_cast<std::uint32_t>(_text.size()), static_cast<std::uint32_t>(text.size())};
	_text.append(text);
	return one;
}

void brew_names::forget() noexcept {
	_text = tl::small_string{};
	_rows = {};
	_looked_at = 0;
}

bool brew_names::read(bool begins) {
	if (!begins) {
		for (std::size_t n = 0; n < k_a_piece && _looked_at < _rows.size(); ++n)
			find_version(_rows[_looked_at++]);
		return _looked_at == _rows.size();
	}
	forget();
	const auto there = [&](std::string_view prefix) {
		_prefix.assign(prefix);
		tl::small_string cellar{prefix};
		cellar.append("/Cellar");
		return prefix.starts_with('/') && (_slow == nullptr || _slow->local(cellar))
		       && file_stamp::of(cellar).exists();
	};
	// `brew shellenv` sets the variable; without it, where brew installs itself.
	const bool found = !_wanted.empty() ? there(_wanted)
	                                    : there("/opt/homebrew") || there("/usr/local")
	                                          || there("/home/linuxbrew/.linuxbrew");
	if (!found)
		return true;
	tl::small_string directory{_prefix};
	list(directory.append("/Cellar"), {}, kind::formula);
	directory.assign(_prefix);
	list(directory.append("/Caskroom"), {}, kind::cask);
	// `Library/Taps/user/homebrew-tools` is `user/tools`. On Intel it is in `Homebrew`.
	for (const std::string_view where : {"/Library/Taps", "/Homebrew/Library/Taps"}) {
		directory.assign(_prefix).append(where);
		tl::vector<tl::small_string> users;
		each_entry(directory, [&](std::string_view user) {
			users.emplace_back(user);
			return users.size() < k_most;
		});
		for (const tl::small_string& user : users) {
			directory.assign(_prefix).append(where).append("/").append(user);
			list(directory, user, kind::tap);
		}
	}
	return _rows.empty();
}

void brew_names::list(std::string_view directory, std::string_view before, kind is) {
	tl::small_string name;
	each_entry(tl::small_string{directory}, [&](std::string_view entry) {
		if (is == kind::tap) {
			if (entry.starts_with("homebrew-"))
				entry.remove_prefix(std::string_view{"homebrew-"}.size());
			name.assign(before).append("/").append(entry);
			entry = name;
		}
		if (usable_name(entry))
			_rows.push_back({keep(entry), {}, is});
		return _rows.size() < k_most;
	});
}

// `opt/NAME` leads to the version in use, `../Cellar/NAME/1.2`. A cask has a folder of
// that name.
void brew_names::find_version(row& one) {
	if (one.is == kind::tap)
		return;
	tl::small_string path{_prefix};
	path.append(one.is == kind::formula ? "/opt/" : "/Caskroom/").append(view(one.name));
	tl::small_string version;
	if (one.is == kind::formula) {
		char target[512];
		const ::ssize_t length = ::readlink(path.c_str(), target, sizeof target);
		if (length > 0) {
			const std::string_view to{target, static_cast<std::size_t>(length)};
			append_clean(to.substr(to.rfind('/') + 1), version);
		}
	} else {
		version.assign("cask");
		each_entry(path, [&](std::string_view entry) {
			append_clean(entry, version.append(" "));
			return false;
		});
	}
	one.version = keep(version);
}

} // namespace lesh::ui
