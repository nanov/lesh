#include "ui/git_refs.h"

#include "ui/completion.h"
#include "ui/slow_paths.h"

#include <algorithm>
#include <cstdio>
#include <iterator>
#include <utility>

namespace lesh::ui {
namespace {

using leshper::pager_kind;
using leshper::pager_origin;

constexpr std::string_view kRoots[] = {"refs/heads", "refs/remotes", "refs/tags"};
constexpr std::size_t kChunk = std::size_t{64} * 1024;
// No ref's line is as long; a file with one that is, is something else.
constexpr std::size_t kLongestLine = 8192;
constexpr std::size_t kLongestPath = 1024;
// The branches that go on top.
constexpr std::size_t kMostRecent = 64;
constexpr int kDeepestInclude = 5;
constexpr std::size_t kMostConfigFiles = 32;

[[nodiscard]] std::string_view without_line_end(std::string_view text) noexcept {
	while (!text.empty() && (text.back() == '\n' || text.back() == '\r'))
		text.remove_suffix(1);
	return text;
}

// `path` as it is meant in `directory`.
void place_in(std::string_view directory, std::string_view path, tl::small_string& into) {
	if (path.starts_with('/')) {
		into.assign(path);
		return;
	}
	into.assign(directory);
	into.push_back('/');
	into.append(path);
}

// `origin/HEAD` says which branch is the remote's own; it is no branch.
[[nodiscard]] bool is_remote_head(std::string_view name) noexcept { return name.ends_with("/HEAD"); }

[[nodiscard]] char lowered(char c) noexcept {
	return c >= 'A' && c <= 'Z' ? static_cast<char>(c + ('a' - 'A')) : c;
}
[[nodiscard]] bool is_key_byte(char c) noexcept {
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-';
}
[[nodiscard]] bool is_blank(char c) noexcept { return c == ' ' || c == '\t' || c == '\r'; }

// GIT'S CONFIGURATION FORMAT. `each(section, subsection, key, value)` for every
// setting, and with an empty key for every section's head. A line that is not one
// is passed over; git would stop there.
template <typename Each>
void parse_config(std::string_view text, Each&& each) {
	tl::small_string section;
	tl::small_string sub;
	tl::small_string key;
	tl::small_string value;
	std::size_t at = 0;
	const auto end_of_line = [&] { at = std::min(text.find('\n', at), text.size()); };
	while (at < text.size()) {
		const char c = text[at];
		if (is_blank(c) || c == '\n') {
			++at;
			continue;
		}
		if (c == '[') {
			section.clear();
			sub.clear();
			for (++at; at < text.size() && (is_key_byte(text[at]) || text[at] == '.'); ++at)
				section.push_back(lowered(text[at]));
			// `[remote.origin]`, the old way.
			if (const std::size_t dot = section.find('.'); dot != std::string_view::npos) {
				sub.assign(std::string_view{section}.substr(dot + 1));
				section.resize(dot);
			}
			while (at < text.size() && is_blank(text[at]))
				++at;
			if (at < text.size() && text[at] == '"') {
				for (++at; at < text.size() && text[at] != '"' && text[at] != '\n'; ++at) {
					if (text[at] == '\\' && at + 1 < text.size())
						++at;
					sub.push_back(text[at]);
				}
				if (at < text.size() && text[at] == '"')
					++at;
			}
			if (at >= text.size() || text[at] != ']') {
				section.clear();
				end_of_line();
				continue;
			}
			++at;
			each(std::string_view{section}, std::string_view{sub}, std::string_view{},
			     std::string_view{});
			continue;
		}
		key.clear();
		for (; at < text.size() && is_key_byte(text[at]); ++at)
			key.push_back(lowered(text[at]));
		while (at < text.size() && is_blank(text[at]))
			++at;
		if (key.empty() || at >= text.size() || text[at] != '=') {
			end_of_line();  // a comment, a switch without a value, or neither
			continue;
		}
		++at;
		while (at < text.size() && is_blank(text[at]))
			++at;
		value.clear();
		std::size_t kept = 0;  // up to the last byte that is no blank at the end
		bool quoted = false;
		for (; at < text.size() && text[at] != '\n'; ++at) {
			char one = text[at];
			if (one == '"') {
				quoted = !quoted;
				kept = value.size();
				continue;
			}
			if (!quoted && (one == '#' || one == ';')) {
				end_of_line();
				break;
			}
			const bool escaped = one == '\\' && at + 1 < text.size();
			if (escaped) {
				one = text[++at];
				if (one == '\r' && at + 1 < text.size() && text[at + 1] == '\n')
					one = text[++at];
				if (one == '\n')
					continue;  // goes on in the next line
				one = one == 'n' ? '\n' : one == 't' ? '\t' : one == 'b' ? '\b' : one;
			}
			value.push_back(one);
			if (quoted || escaped || !is_blank(one))
				kept = value.size();
		}
		value.resize(kept);
		each(std::string_view{section}, std::string_view{sub}, std::string_view{key},
		     std::string_view{value});
	}
}

// A remote's URL WITHOUT WHAT SIGNS IN THERE: `https://me:token@host/x` would put
// the token on the screen, and `https://token@host/x` too.
void append_url(std::string_view url, tl::small_string& into) {
	const std::size_t scheme = url.find("://");
	if (scheme != std::string_view::npos) {
		const std::size_t host = scheme + 3;
		const std::string_view authority = url.substr(host, url.find('/', host) - host);
		if (const std::size_t sign = authority.rfind('@'); sign != std::string_view::npos) {
			into.append(url.substr(0, host));
			// The user of ssh is no secret, and mostly `git`.
			if (url.starts_with("ssh://")) {
				into.append(authority.substr(0, std::min(authority.find(':'), sign)));
				into.push_back('@');
			}
			into.append(url.substr(host + sign + 1));
			return;
		}
	}
	into.append(url);
}

// The rows of one answer, up to the most it has.
struct rows_put {
	provider_sink& sink;
	const name_matcher* match;  // null: all of them
	std::size_t count = 0;

	[[nodiscard]] bool full() const noexcept { return count >= git_refs::k_most_rows; }
	[[nodiscard]] bool takes(std::string_view label) const noexcept {
		return match == nullptr || (*match)(label);
	}
	void put(std::string_view label, std::string_view description) {
		sink.add(label, pager_kind::word, description, pager_origin::branch);
		++count;
	}
};

} // namespace

git_refs::~git_refs() { stop(); }

// ---------------------------------------------------------------------------
// Where
// ---------------------------------------------------------------------------

void git_refs::forget() noexcept {
	stop();
	_packed = {};
	_loose = {};
	_directories.clear();
	for (tl::vector<std::string_view>& one : _names)
		one.clear();
	_recent.clear();
	_others.clear();
	_whole = _settled = _ordered = false;
	_packed_stamp = _head_stamp = _log_stamp = _stash_stamp = {};
	_head.clear();
	_log.clear();
	_stash.clear();
}

// Up from the directory to the first one with a `.git`, as git goes. Every Tab
// goes there again: a `git init` or a `cd` may have been anybody's.
bool git_refs::find(const provider_request& request) {
	std::string_view start = request.repository;
	if (start.empty() && (request.knowledge == nullptr || !request.knowledge->variable("PWD", start)))
		start = {};
	while (start.size() > 1 && start.back() == '/')
		start.remove_suffix(1);
	if (request.open && _found && start == std::string_view{_directory})
		return true;
	_directory.assign(start);
	_found = false;
	const auto none = [&] {
		_git.clear();
		_common.clear();
		forget();
		return false;
	};
	if (start.empty() || start.front() != '/')
		return none();
	for (std::string_view at = start;;) {
		_path.assign(at == "/" ? std::string_view{} : at);
		const std::size_t length = _path.size();
		_path.append("/.git");
		if (!request.may_read(_path, true))
			return none();
		struct ::stat info {};
		file_stamp stamp;
		if (::stat(_path.c_str(), &info) == 0) {
			_place.assign(_path);
			if (!S_ISDIR(info.st_mode)) {
				// A worktree or a submodule: `gitdir: <path>`.
				if (!read_regular(_path, _text, kLongestLine, stamp) || !_text.starts_with("gitdir: "))
					return none();
				place_in(at, without_line_end(std::string_view{_text}.substr(8)), _place);
			}
			break;
		}
		// The directory of a repository without a working tree.
		_path.resize(length);
		_path.append("/HEAD");
		if (::stat(_path.c_str(), &info) == 0 && S_ISREG(info.st_mode)) {
			_path.resize(length);
			_path.append("/objects");
			if (::stat(_path.c_str(), &info) == 0 && S_ISDIR(info.st_mode)) {
				_place.assign(at);
				break;
			}
		}
		if (at == "/")
			return none();
		const std::size_t slash = at.rfind('/');
		at = slash == 0 ? std::string_view{"/"} : at.substr(0, slash);
	}
	if (!request.may_read(_place, true))
		return none();
	_shared.assign(_place);
	_path.assign(_place).append("/commondir");
	file_stamp stamp;
	if (read_regular(_path, _text, kLongestLine, stamp))
		if (const std::string_view to = without_line_end(_text); !to.empty())
			place_in(_place, to, _shared);
	if (!request.may_read(_shared, true))
		return none();
	if (_place != _git || _shared != _common) {
		forget();
		std::swap(_git, _place);
		std::swap(_common, _shared);
	}
	_local = request.slow == nullptr
	         || (request.slow->local(_git) && request.slow->local(_common));
	_found = true;
	return true;
}

// ---------------------------------------------------------------------------
// The names
// ---------------------------------------------------------------------------

void git_refs::list::add(area where, std::string_view name) {
	if (rows.size() >= k_most_names || !usable_name(name))
		return;
	rows.push_back({static_cast<std::uint32_t>(text.size()), static_cast<std::uint32_t>(name.size()),
	                where});
	text.append(name);
}

// Git writes `packed-refs` sorted, so mostly there is nothing to do.
void git_refs::list::sort() {
	const auto before = [this](const row& a, const row& b) {
		return a.where != b.where ? a.where < b.where : view(a) < view(b);
	};
	if (!std::is_sorted(rows.begin(), rows.end(), before))
		std::sort(rows.begin(), rows.end(), before);
}

bool git_refs::loose_changed() {
	if (_directories.size() > k_most_looks)
		return _command_ran || clock::now() - _read_at >= k_good;
	return std::any_of(_directories.begin(), _directories.end(), [&](const directory& one) {
		_path.assign(_common).append("/").append(one.path);
		return !(file_stamp::of(_path) == one.stamp);
	});
}

void git_refs::stop() noexcept {
	if (_packed_fd >= 0)
		::close(std::exchange(_packed_fd, -1));
	if (_open != nullptr)
		::closedir(std::exchange(_open, nullptr));
	_chunk.clear();
	_loose_owed = _reading = false;
}

// THE LOOSE ONES FIRST, as git does: `git pack-refs` writes the packed file and
// then takes the loose ones away, so what is gone from the first is in the second.
void git_refs::begin(bool packed, bool loose) {
	stop();
	_whole = _command_ran = false;
	_reading = true;
	if (loose) {
		_loose.clear();
		_directories.clear();
		for (const std::string_view root : kRoots)
			_directories.push_back({tl::small_string{root}, {}});
		_walked = 0;
		_loose_owed = true;
	}
	if (packed) {
		_packed.clear();
		++_packed_reads;
		_path.assign(_common).append("/packed-refs");
		_packed_stamp = {};
		_packed_fd = open_regular(_path, _packed_stamp);
		_packed_left = std::min(static_cast<std::size_t>(_packed_stamp.size), k_most_bytes);
	}
}

bool git_refs::read_on(std::size_t bytes, std::size_t entries) {
	_settled = false;
	if (_loose_owed)
		read_loose(entries);
	if (!_loose_owed && _packed_fd >= 0)
		read_packed(bytes);
	if (_loose_owed || _packed_fd >= 0)
		return false;
	_reading = false;
	_whole = true;
	_read_at = clock::now();
	return true;
}

void git_refs::read_loose(std::size_t& entries) {
	while (entries != 0) {
		if (_walked == _directories.size()) {
			_loose_owed = false;
			return;
		}
		--entries;
		if (_open == nullptr) {
			directory& one = _directories[_walked];
			_path.assign(_common).append("/").append(one.path);
			one.stamp = file_stamp::of(_path);  // before, so that what comes meanwhile is a change
			_open = ::opendir(_path.c_str());
			if (_open == nullptr)
				++_walked;
			continue;
		}
		const dirent* const found = ::readdir(_open);
		if (found == nullptr) {
			::closedir(std::exchange(_open, nullptr));
			++_walked;
			continue;
		}
		const std::string_view name{found->d_name};
		if (name == "." || name == ".." || name.ends_with(".lock"))
			continue;
		const std::string_view above{_directories[_walked].path};
		if (above.size() + name.size() > kLongestPath)
			continue;
		_path.assign(above);
		_path.push_back('/');
		_path.append(name);
		bool is_directory = found->d_type == DT_DIR;
		if (!is_directory && found->d_type != DT_REG) {
			_text.assign(_common).append("/").append(_path);
			struct ::stat info {};
			if (::stat(_text.c_str(), &info) != 0)
				continue;
			is_directory = S_ISDIR(info.st_mode);
			// Not through a link, which may lead back up.
			if (!S_ISREG(info.st_mode) && (!is_directory || found->d_type == DT_LNK))
				continue;
		}
		if (is_directory) {
			if (_directories.size() < k_most_names)
				_directories.push_back({_path, {}});
			continue;
		}
		for (std::uint8_t i = heads; i < areas; ++i)
			if (_path.starts_with(kRoots[i]) && _path[kRoots[i].size()] == '/')
				_loose.add(static_cast<area>(i), std::string_view{_path}.substr(kRoots[i].size() + 1));
	}
}

void git_refs::read_packed(std::size_t& bytes) {
	while (_packed_left != 0 && bytes != 0) {
		const std::size_t got = read_some(_packed_fd, _chunk, std::min({kChunk, _packed_left, bytes}));
		_packed_left = got == 0 ? 0 : _packed_left - got;
		bytes -= got;
		if (_packed_left == 0)
			_chunk.push_back('\n');
		take_lines();
		if (_chunk.size() > kLongestLine)
			_packed_left = 0;
	}
	if (_packed_left == 0) {
		::close(std::exchange(_packed_fd, -1));
		_chunk.clear();
	}
}

// `<hash> refs/heads/<name>` for each whole line of `_chunk`.
void git_refs::take_lines() {
	const std::string_view all{_chunk};
	std::size_t at = 0;
	for (std::size_t end = 0; (end = all.find('\n', at)) != std::string_view::npos; at = end + 1) {
		std::string_view line = without_line_end(all.substr(at, end - at));
		// `#` is the file's head, `^` what the tag above it stands for.
		if (line.empty() || line.front() == '#' || line.front() == '^')
			continue;
		line.remove_prefix(std::min(line.find(' '), line.size() - 1) + 1);
		for (std::uint8_t i = heads; i < areas; ++i)
			if (line.size() > kRoots[i].size() && line[kRoots[i].size()] == '/'
			    && line.starts_with(kRoots[i]))
				_packed.add(static_cast<area>(i), line.substr(kRoots[i].size() + 1));
	}
	_chunk.erase(0, at);
}

git_refs::verdict git_refs::read_refs(const provider_request& request) {
	if (!(request.open && _whole)) {
		if (!_reading) {
			_path.assign(_common).append("/packed-refs");
			const bool packed = !_whole || !(file_stamp::of(_path) == _packed_stamp);
			const bool loose = !_whole || loose_changed();
			if (packed || loose)
				begin(packed, loose);
		}
		if (_reading && !read_on(k_inline_bytes, k_inline_entries)) {
			if (!_local) {
				stop();  // each piece may be the one that does not come
			} else {
				if (_owe != nullptr)
					_owe(_owe_userdata);
				if (request.waits == source_patience::may_wait)
					return verdict::waiting;
			}
		}
	}
	settle();
	return verdict::some;
}

bool git_refs::step() {
	if (!_reading)
		return false;
	if (read_on(k_step_bytes, k_step_entries)) {
		settle();
		if (_ready != nullptr)
			_ready(_ready_userdata);
	}
	return true;
}

// The two lists as one. A ref that is in both has moved since it was packed.
void git_refs::settle() {
	if (_settled)
		return;
	_settled = true;
	_ordered = false;
	_packed.sort();
	_loose.sort();
	const row* a = _packed.rows.begin();
	const row* b = _loose.rows.begin();
	for (std::uint8_t i = heads; i < areas; ++i) {
		tl::vector<std::string_view>& into = _names[i];
		into.clear();
		for (;;) {
			const bool some_a = a != _packed.rows.end() && a->where == i;
			const bool some_b = b != _loose.rows.end() && b->where == i;
			if (!some_a && !some_b)
				break;
			const std::string_view next = !some_b ? _packed.view(*a)
			                              : !some_a ? _loose.view(*b)
			                                        : std::min(_packed.view(*a), _loose.view(*b));
			if (some_a && _packed.view(*a) == next)
				++a;
			if (some_b && _loose.view(*b) == next)
				++b;
			if (into.empty() || into.back() != next)
				into.push_back(next);
		}
	}
}

bool git_refs::has(area where, std::string_view head, std::string_view tail) const noexcept {
	const tl::vector<std::string_view>& all = _names[where];
	// `head/tail` against a name, without putting it together.
	const auto compare = [&](std::string_view name) {
		if (head.empty())
			return name.compare(tail);
		if (const int first = name.substr(0, head.size()).compare(head); first != 0)
			return first;
		name.remove_prefix(head.size());
		if (name.empty() || name.front() != '/')
			return name.empty() || name.front() < '/' ? -1 : 1;
		return name.substr(1).compare(tail);
	};
	std::size_t low = 0;
	std::size_t high = all.size();
	while (low < high) {
		const std::size_t middle = low + (high - low) / 2;
		const int side = compare(all[middle]);
		if (side == 0)
			return true;
		(side < 0 ? low : high) = side < 0 ? middle + 1 : middle;
	}
	return false;
}

// THE BRANCHES HEAD WAS ON, the last one first: `checkout: moving from A to B` is
// a line of its reflog for each time it moved.
void git_refs::put_in_order() {
	const auto look = [&](std::string_view name, tl::small_string& text, file_stamp& stamp,
	                      std::size_t most, from_end tail) {
		_path.assign(_git).append(name);
		if (file_stamp::of(_path) == stamp)
			return;
		(void)read_regular(_path, text, most, stamp, tail);
		_ordered = false;
	};
	look("/HEAD", _head, _head_stamp, kLongestLine, from_end::no);
	look("/logs/HEAD", _log, _log_stamp, k_most_log, from_end::yes);
	if (_ordered)
		return;
	_ordered = true;
	_recent.clear();
	_others.clear();
	const tl::vector<std::string_view>& all = _names[heads];
	const auto place = [&](std::string_view name) {
		const std::string_view* const at = std::lower_bound(all.begin(), all.end(), name);
		return at != all.end() && *at == name ? static_cast<std::uint32_t>(at - all.begin()) : UINT32_MAX;
	};
	const auto used = [&](std::string_view name) {
		const std::uint32_t at = place(name);
		if (at != UINT32_MAX && _recent.size() < kMostRecent
		    && std::find(_recent.begin(), _recent.end(), at) == _recent.end())
			_recent.push_back(at);
	};
	constexpr std::string_view kBranch = "ref: refs/heads/";
	const std::string_view head = without_line_end(_head);
	_current = head.starts_with(kBranch) ? place(head.substr(kBranch.size())) : UINT32_MAX;
	if (_current != UINT32_MAX)
		_recent.push_back(_current);
	for (std::string_view left = without_line_end(_log); !left.empty() && _recent.size() < kMostRecent;) {
		const std::size_t end = left.rfind('\n');
		std::string_view line = end == std::string_view::npos ? left : left.substr(end + 1);
		left = end == std::string_view::npos ? std::string_view{} : left.substr(0, end);
		constexpr std::string_view kMoved = "\tcheckout: moving from ";
		const std::size_t at = line.find(kMoved);
		if (at == std::string_view::npos)
			continue;
		line.remove_prefix(at + kMoved.size());
		const std::size_t to = line.find(" to ");
		if (to == std::string_view::npos)
			continue;
		used(line.substr(to + 4));
		used(line.substr(0, to));
	}
	std::uint32_t taken[kMostRecent];
	std::uint32_t* const last = std::copy(_recent.begin(), _recent.end(), taken);
	// With a comparison of its own: libc++ keeps `sort` of plain numbers in its library,
	// which lesh does not link.
	std::sort(taken, last, [](std::uint32_t a, std::uint32_t b) { return a < b; });
	const std::uint32_t* next = taken;
	for (std::uint32_t i = 0; i < all.size(); ++i) {
		if (next != last && *next == i)
			++next;
		else
			_others.push_back(i);
	}
}

// ---------------------------------------------------------------------------
// The configuration
// ---------------------------------------------------------------------------

void git_refs::read_config_file(std::string_view path, const provider_request& request, int depth) {
	if (_config_files.size() >= kMostConfigFiles || depth > kDeepestInclude)
		return;
	const std::size_t mine = _config_files.size();
	_config_files.push_back({tl::small_string{path}, {}});
	if (!request.may_read(path)) {
		_config_files[mine].stamp.inode = UINT64_MAX;  // no file's: read again next time
		return;
	}
	const tl::small_string here{path};
	tl::small_string text;
	file_stamp stamp;
	const bool any = read_regular(here, text, k_most_config, stamp);
	_config_files[mine].stamp = file_stamp::of(here) == stamp ? stamp : file_stamp{0, 0, 0, UINT64_MAX, 0};
	if (!any)
		return;
	const auto keep = [&](std::string_view what) {
		const row one{static_cast<std::uint32_t>(_config_text.size()),
		              static_cast<std::uint32_t>(what.size()), heads};
		_config_text.append(what);
		return one;
	};
	const auto setting_of = [&](tl::vector<setting>& in, std::string_view name) -> setting* {
		for (setting& one : in)
			if (std::string_view{_config_text}.substr(one.name.at, one.name.length) == name)
				return &one;
		if (!usable_name(name))
			return nullptr;
		in.push_back({keep(name), {}});
		return &in.back();
	};
	parse_config(text, [&](std::string_view section, std::string_view sub, std::string_view key,
	                       std::string_view value) {
		if (section == "remote" && !sub.empty()) {
			setting* const one = setting_of(_remote_rows, sub);
			// The first is the one git fetches from.
			if (one != nullptr && key == "url" && one->value.length == 0) {
				tl::small_string shown;
				append_url(value, shown);
				one->value = keep(shown);
			}
		} else if (section == "alias" && sub.empty() && !key.empty() && !value.empty()) {
			if (setting* const one = setting_of(_alias_rows, key); one != nullptr)
				one->value = keep(value);
		} else if (section == "include" && key == "path" && !value.empty()) {
			tl::small_string to;
			std::string_view home;
			if (value.starts_with("~/") && request.knowledge != nullptr
			    && request.knowledge->variable("HOME", home))
				to.assign(home).append(value.substr(1));
			else
				place_in(std::string_view{here}.substr(0, here.rfind('/')), value, to);
			read_config_file(to, request, depth + 1);
		}
	});
}

void git_refs::read_config(const provider_request& request) {
	std::string_view home;
	std::string_view xdg;
	if (request.knowledge != nullptr) {
		(void)request.knowledge->variable("HOME", home);
		(void)request.knowledge->variable("XDG_CONFIG_HOME", xdg);
	}
	_text.assign(_git).append("\n").append(home).append("\n").append(xdg);
	if (_text == _config_for
	    && (request.open
	        || std::all_of(_config_files.begin(), _config_files.end(), [&](const config_file& one) {
		           // A home directory that has not answered: what was read stands.
		           return !request.may_read_own(one.path) || file_stamp::of(one.path) == one.stamp;
	           })))
		return;
	_config_for.assign(_text);
	++_config_reads;
	_config_files.clear();
	_config_text.clear();
	_remote_rows.clear();
	_alias_rows.clear();
	tl::small_string path;
	if (xdg.starts_with('/'))
		read_config_file(path.assign(xdg).append("/git/config"), request, 0);
	else if (home.starts_with('/'))
		read_config_file(path.assign(home).append("/.config/git/config"), request, 0);
	if (home.starts_with('/'))
		read_config_file(path.assign(home).append("/.gitconfig"), request, 0);
	if (!_common.empty()) {
		read_config_file(path.assign(_common).append("/config"), request, 0);
		read_config_file(path.assign(_git).append("/config.worktree"), request, 0);
	}
	const std::string_view all{_config_text};
	const auto views = [&](const tl::vector<setting>& from, tl::vector<pair>& into) {
		into.clear();
		for (const setting& one : from)
			into.push_back({all.substr(one.name.at, one.name.length),
			                all.substr(one.value.at, one.value.length)});
	};
	views(_remote_rows, _remotes);
	views(_alias_rows, _aliases);
}

const tl::vector<git_refs::pair>& git_refs::aliases(const provider_request& request) {
	(void)find(request);
	read_config(request);
	return _aliases;
}

// ---------------------------------------------------------------------------
// What is offered
// ---------------------------------------------------------------------------

// Nearly always all of them, for the completer to match. Of a great many only the
// ones that match, by its rules (completion.cpp): those that begin with the word,
// else those that contain it, else its letters.
template <typename Offer>
void git_refs::within_reach(std::size_t names, const provider_request& request, provider_sink& sink,
                            Offer&& offer) {
	if (names <= k_most_rows) {
		(void)offer(nullptr);
		return;
	}
	sink.answer_depends_on_word();
	std::string_view word = request.prefix;
	if (word.starts_with('-'))  // `--fixup=ma`
		word.remove_prefix(std::min(word.find('='), word.size() - 1) + 1);
	for (const match_stage stage :
	     {match_stage::prefix, match_stage::substring, match_stage::subsequence}) {
		const name_matcher match{word, true, stage};
		if (offer(&match) != 0 || word.empty())
			return;
	}
}

template <typename Rows>
void git_refs::put_locals(Rows& rows, bool current_last) const {
	const auto put = [&](std::uint32_t at) {
		if (const std::string_view name = _names[heads][at]; !rows.full() && rows.takes(name))
			rows.put(name, at == _current ? "current branch" : "branch");
	};
	for (const tl::vector<std::uint32_t>* const part : {&_recent, &_others})
		for (const std::uint32_t at : *part)
			if (!current_last || at != _current)
				put(at);
	if (current_last && _current != UINT32_MAX)
		put(_current);
}

void git_refs::offer_stash(const provider_request& request, provider_sink& sink) {
	_path.assign(_common).append("/logs/refs/stash");
	if (!request.open && !(file_stamp::of(_path) == _stash_stamp))
		(void)read_regular(_path, _stash, k_most_log, _stash_stamp, from_end::yes);
	sink.in_order();
	char label[32];
	std::size_t n = 0;
	for (std::string_view left = without_line_end(_stash); !left.empty() && n < k_most_rows; ++n) {
		const std::size_t end = left.rfind('\n');
		const std::string_view line = end == std::string_view::npos ? left : left.substr(end + 1);
		left = end == std::string_view::npos ? std::string_view{} : left.substr(0, end);
		const std::size_t tab = line.find('\t');
		const int length = std::snprintf(label, sizeof label, "stash@{%zu}", n);
		sink.add({label, static_cast<std::size_t>(length)}, pager_kind::word,
		         tab == std::string_view::npos ? std::string_view{} : line.substr(tab + 1),
		         pager_origin::branch);
	}
}

void git_refs::offer(spec::sources from, const provider_request& request, provider_sink& sink) {
	if (!find(request))
		return;
	if ((from & spec::remote) != 0) {
		read_config(request);
		for (const pair& one : _remotes)
			sink.add(one.name, pager_kind::word, one.value.empty() ? "remote" : one.value,
			         pager_origin::branch);
	}
	if ((from & spec::stash) != 0)
		offer_stash(request, sink);
	if ((from & (spec::branch | spec::remote_branch | spec::tag)) == 0)
		return;
	if (read_refs(request) == verdict::waiting) {
		sink.wait();
		return;
	}
	const auto wanted = [&](spec::source one, area where) {
		return (from & one) != 0 ? _names[where].size() : 0;
	};
	const std::size_t locals = wanted(spec::branch, heads);
	const std::size_t others = wanted(spec::remote_branch, remotes);
	const std::size_t marks = wanted(spec::tag, tags);
	if (locals != 0)
		put_in_order();
	sink.in_order();
	within_reach(locals + others + marks, request, sink, [&](const name_matcher* match) {
		rows_put rows{sink, match};
		if (locals != 0)
			put_locals(rows, request.current_last);
		if (others != 0)
			for (const std::string_view name : _names[remotes])
				if (!rows.full() && !is_remote_head(name) && rows.takes(name))
					rows.put(name, "remote branch");
		if (marks != 0)
			for (const std::string_view name : _names[tags])
				if (!rows.full() && rows.takes(name))
					rows.put(name, "tag");
		return rows.count;
	});
}

bool git_refs::offer_branches_of(std::string_view remote, const provider_request& request,
                                 provider_sink& sink) {
	if (remote.empty() || !find(request))
		return false;
	if (read_refs(request) == verdict::waiting) {
		sink.wait();
		return true;
	}
	const tl::vector<std::string_view>& all = _names[remotes];
	const auto below = [&](std::string_view name) {
		return name.size() > remote.size() && name[remote.size()] == '/' && name.starts_with(remote);
	};
	_text.assign(remote);
	_text.push_back('/');
	const std::string_view* const first = std::lower_bound(all.begin(), all.end(), std::string_view{_text});
	const std::string_view* last = first;
	while (last != all.end() && below(*last))
		++last;
	if (first == last)
		return false;
	_text.assign("branch on ").append(remote);
	within_reach(static_cast<std::size_t>(last - first), request, sink, [&](const name_matcher* match) {
		rows_put rows{sink, match};
		for (const std::string_view* at = first; at != last && !rows.full(); ++at) {
			const std::string_view name = at->substr(remote.size() + 1);
			if (name != "HEAD" && rows.takes(name))
				rows.put(name, _text);
		}
		return rows.count;
	});
	return true;
}

void git_refs::offer_to_switch(const provider_request& request, provider_sink& sink) {
	if (!find(request))
		return;
	if (read_refs(request) == verdict::waiting) {
		sink.wait();
		return;
	}
	put_in_order();
	const tl::vector<std::string_view>& tracked = _names[remotes];
	// The remotes that have branches here. They are one run each in a sorted list.
	std::string_view known[16];
	std::size_t count = 0;
	for (const std::string_view* at = tracked.begin(); at != tracked.end() && count < std::size(known);) {
		const std::string_view head = at->substr(0, at->find('/'));
		known[count++] = head;
		at = std::partition_point(at, tracked.end(), [&](std::string_view name) {
			return name.substr(0, name.find('/')) == head;
		});
	}
	sink.in_order();
	within_reach(_names[heads].size() + tracked.size(), request, sink, [&](const name_matcher* match) {
		rows_put rows{sink, match};
		put_locals(rows, request.current_last);
		for (const std::string_view whole : tracked) {
			const std::size_t slash = whole.find('/');
			if (rows.full())
				break;
			if (slash == std::string_view::npos || is_remote_head(whole))
				continue;
			const std::string_view name = whole.substr(slash + 1);
			if (!rows.takes(name) || has(heads, {}, name))
				continue;
			// Git does not guess between two remotes.
			if (std::any_of(known, known + count, [&](std::string_view other) {
				    return other != whole.substr(0, slash) && has(remotes, other, name);
			    }))
				continue;
			_text.assign("remote branch ").append(whole);
			rows.put(name, _text);
		}
		return rows.count;
	});
}

} // namespace lesh::ui
