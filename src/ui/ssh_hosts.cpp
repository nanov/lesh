#include "ui/ssh_hosts.h"

#include <algorithm>
#include <dirent.h>
#include <fnmatch.h>

namespace lesh::ui {
namespace {

constexpr std::string_view kBlanks = " \t\r";

template <typename Each>
void each_line(std::string_view text, Each&& each) {
	while (!text.empty()) {
		const std::string_view line = text.substr(0, text.find('\n'));
		text.remove_prefix(std::min(line.size() + 1, text.size()));
		each(line);
	}
}

// The next word of `line`, which it loses: `"a b"` is one, and `#` ends the line.
[[nodiscard]] std::string_view next_word(std::string_view& line) {
	const std::size_t from = line.find_first_not_of(kBlanks);
	if (from == std::string_view::npos || line[from] == '#')
		return line = {};
	line.remove_prefix(from);
	const bool quoted = line.front() == '"';
	if (quoted)
		line.remove_prefix(1);
	const std::string_view word = line.substr(0, quoted ? line.find('"') : line.find_first_of(kBlanks));
	line.remove_prefix(std::min(word.size() + (quoted ? 1 : 0), line.size()));
	return word;
}

[[nodiscard]] bool is_word(std::string_view word, std::string_view lower) noexcept {
	return std::equal(word.begin(), word.end(), lower.begin(), lower.end(), [](char c, char want) {
		return want == (c >= 'A' && c <= 'Z' ? static_cast<char>(c + ('a' - 'A')) : c);
	});
}

// Whether a file that a pattern found may be a key, by its name.
[[nodiscard]] bool may_be_key(std::string_view name) noexcept {
	if (name.starts_with("id_") || name.starts_with("identity") || name.starts_with("ssh_host_"))
		return true;
	for (const std::string_view one : {".pub", ".pem", ".key", ".ppk", ".p8", ".p12", ".pfx", "_rsa",
	                                   "_dsa", "_ecdsa", "_ed25519"})
		if (name.ends_with(one))
			return true;
	return false;
}

} // namespace

const tl::vector<ssh_hosts::host>& ssh_hosts::of(const provider_request& request) {
	std::string_view home;
	if (request.knowledge == nullptr || !request.knowledge->variable("HOME", home) || !home.starts_with('/')) {
		_hosts.clear();
		_read.clear();
		return _hosts;
	}
	_ssh.assign(home).append("/.ssh/");
	_wanted.assign(_ssh).append("config");
	for (std::size_t i = 1; i < request.current; ++i) {
		std::string_view word = request.words[i];
		if (!word.starts_with("-F"))
			continue;
		word.remove_prefix(2);
		if (word.empty() && ++i < request.current)
			word = request.words[i];
		if (word == "none" || word.empty() || !start_directory(request, _wanted)
		    || !go_to(request, word, _wanted))
			_wanted.assign("/dev/null");
	}
	_ssh.append("known_hosts");
	const bool same = _known == _ssh;
	_known.assign(_ssh);
	_ssh.resize(_ssh.size() - std::string_view{"known_hosts"}.size());
	if (_whole && same && _read == _wanted
	    && std::all_of(_sources.begin(), _sources.end(), [&](const source& one) {
		       return request.may_read(one.path) && file_stamp::of(one.path) == one.stamp;
	       }))
		return _hosts;
	_read.assign(_wanted);
	_hosts.clear();
	_seen.clear();
	_sources.clear();
	_left = k_most_config;
	_whole = true;
	read_config(_wanted, 0, request);
	if (!request.may_read(_known)) {
		_whole = false;
		return _hosts;
	}
	tl::small_string text;
	file_stamp stamp;
	if (read_regular(_known, text, k_most_known, stamp))
		read_known(text);
	else
		stamp = file_stamp::of(_known);
	_sources.push_back({_known, stamp});
	return _hosts;
}

bool ssh_hosts::add(std::string_view name) {
	if (!usable_name(name) || name.find_first_of("*?!") != std::string_view::npos
	    || _seen.find(name) != nullptr)
		return false;
	_seen[name] = true;
	_hosts.push_back({tl::small_string{name}, {}});
	return true;
}

void ssh_hosts::read_config(std::string_view path, int depth, const provider_request& request) {
	if (_sources.size() >= k_most_files
	    || std::any_of(_sources.begin(), _sources.end(), [&](const source& one) { return one.path == path; }))
		return;
	if (!request.may_read(path)) {
		_whole = false;
		return;
	}
	tl::small_string text;
	file_stamp stamp;
	const bool any = read_regular(path, text, _left, stamp);
	_sources.push_back({tl::small_string{path}, any ? stamp : file_stamp::of(path)});
	if (!any)
		return;
	_left -= std::min(_left, text.size());

	// The hosts of the last `Host` line, and what is said of them.
	std::size_t from = 0;
	std::size_t to = 0;
	tl::small_string user;
	tl::small_string leads_to;
	const auto explain = [&] {
		for (std::size_t i = from; i < to && !(user.empty() && leads_to.empty()); ++i) {
			tl::small_string& about = _hosts[i].about;
			if (!user.empty()) {
				append_clean(user, about);
				about.push_back('@');
			}
			append_clean(leads_to.empty() ? std::string_view{_hosts[i].name} : std::string_view{leads_to}, about);
		}
		user.clear();
		leads_to.clear();
		from = to = _hosts.size();
	};
	each_line(text, [&](std::string_view line) {
		line.remove_prefix(std::min(line.find_first_not_of(kBlanks), line.size()));
		const std::string_view key = line.substr(0, line.find_first_of(" \t\r="));
		line.remove_prefix(key.size());
		// `Host=a` and `Host = a`.
		if (const std::size_t sign = line.find_first_not_of(kBlanks);
		    sign != std::string_view::npos && line[sign] == '=')
			line.remove_prefix(sign + 1);
		if (is_word(key, "host")) {
			explain();
			for (std::string_view name = next_word(line); !name.empty(); name = next_word(line))
				(void)add(name);
			to = _hosts.size();
		} else if (is_word(key, "match")) {
			explain();
		} else if (is_word(key, "hostname") && leads_to.empty()) {
			// `%h.example.org` is the name with more behind it.
			if (const std::string_view value = next_word(line); value.find('%') == std::string_view::npos)
				leads_to.assign(value);
		} else if (is_word(key, "user") && user.empty()) {
			if (const std::string_view value = next_word(line); value.find_first_of("%$") == std::string_view::npos)
				user.assign(value);
		} else if (is_word(key, "include") && depth < k_deepest) {
			for (std::string_view name = next_word(line); !name.empty(); name = next_word(line))
				include(name, depth + 1, request);
		}
	});
	explain();
}

void ssh_hosts::include(std::string_view pattern, int depth, const provider_request& request) {
	tl::small_string at{_ssh};
	const std::size_t star = pattern.find_first_of("*?[");
	if (star == std::string_view::npos) {
		if (go_to(request, pattern, at))
			read_config(at, depth, request);
		return;
	}
	const std::size_t slash = pattern.rfind('/', star);
	if (slash != std::string_view::npos) {
		// `/etc*` begins at `/`, `~/x*` at the home folder.
		if (!go_to(request, pattern.substr(0, std::max(slash, std::size_t{1})), at))
			return;
		pattern.remove_prefix(slash + 1);
	} else {
		at.pop_back();
	}
	look_into(std::move(at), pattern, depth, request);
}

void ssh_hosts::look_into(tl::small_string directory, std::string_view rest, int depth,
                          const provider_request& request) {
	if (_sources.size() >= k_most_files)
		return;
	if (!request.may_read(directory)) {
		_whole = false;
		return;
	}
	const file_stamp stamp = file_stamp::of(directory);
	_sources.push_back({directory, stamp});
	DIR* const all = stamp.exists() ? ::opendir(directory.c_str()) : nullptr;
	if (all == nullptr)
		return;
	const tl::small_string part{rest.substr(0, rest.find('/'))};
	rest.remove_prefix(std::min(part.size() + 1, rest.size()));
	tl::vector<tl::small_string> found;
	while (const struct ::dirent* const one = ::readdir(all)) {
		const std::string_view name{one->d_name};
		if (name != "." && name != ".." && ::fnmatch(part.c_str(), one->d_name, FNM_PERIOD) == 0
		    && found.size() < k_most_files)
			found.emplace_back(name);
	}
	(void)::closedir(all);
	if (directory.back() != '/')
		directory.push_back('/');
	tl::small_string path;
	for (const tl::small_string& name : found) {
		path.assign(directory).append(name);
		if (!rest.empty()) {
			look_into(path, rest, depth, request);
			continue;
		}
		if (may_be_key(name))
			continue;
		const std::size_t length = path.size();
		const bool key = file_stamp::of(path.append(".pub")).exists();
		path.resize(length);
		if (!key)
			read_config(path, depth, request);
	}
}

void ssh_hosts::read_known(std::string_view text) {
	each_line(text, [&](std::string_view line) {
		// `|1|...` is a name nobody can read.
		if (line.empty() || line.front() == '#' || line.front() == '|')
			return;
		// `@cert-authority host,... key`: the hosts are the second field.
		if (line.front() == '@')
			line.remove_prefix(std::min(line.find(' '), line.size() - 1) + 1);
		for (std::string_view hosts = line.substr(0, line.find_first_of(" \t")); !hosts.empty();) {
			std::string_view one = hosts.substr(0, hosts.find(','));
			hosts.remove_prefix(std::min(one.size() + 1, hosts.size()));
			// `[host]:port`
			if (one.starts_with('[')) {
				const std::size_t close = one.find(']');
				one = close == std::string_view::npos ? std::string_view{} : one.substr(1, close - 1);
			}
			(void)add(one);
		}
	});
}

} // namespace lesh::ui
