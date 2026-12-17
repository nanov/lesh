#include "runtime/command_hash.h"

#include <algorithm>
#include <sys/stat.h>
#include <unistd.h>

namespace lesh::runtime {

bool is_executable_file(const char* path) noexcept {
	if (::access(path, X_OK) != 0)
		return false;
	struct ::stat st{};
	return ::stat(path, &st) == 0 && !S_ISDIR(st.st_mode);
}

namespace {

// Calls `fn(dir)` per `$PATH` element, an empty one as `.`, until it answers
// false.
template <class Fn>
void for_each_directory(std::string_view path_value, Fn&& fn) {
	std::size_t at = 0;
	while (at <= path_value.size()) {
		const std::size_t colon = path_value.find(':', at);
		const std::string_view dir = path_value.substr(
			at, colon == std::string_view::npos ? std::string_view::npos : colon - at);
		if (!fn(dir.empty() ? std::string_view{"."} : dir))
			return;
		if (colon == std::string_view::npos)
			return;
		at = colon + 1;
	}
}

} // namespace

void for_each_on_path(std::string_view name, std::string_view path_value,
                      const std::function<bool(const std::string&)>& fn) {
	std::string candidate;
	for_each_directory(path_value, [&](std::string_view dir) {
		candidate.assign(dir);
		candidate += '/';
		candidate.append(name);
		return !is_executable_file(candidate.c_str()) || fn(candidate);
	});
}

bool find_on_path(std::string_view name, std::string_view path_value, std::string& out) {
	bool found = false;
	for_each_on_path(name, path_value, [&](const std::string& path) {
		out = path;
		found = true;
		return false;
	});
	return found;
}

void command_hash::rebind(std::string_view path_value) {
	if (path_value == _path)
		return;
	_entries.clear();
	_path.assign(path_value);
}

const std::string* command_hash::find(std::string_view name,
                                      std::string_view path_value) const noexcept {
	if (path_value != _path)
		return nullptr;
	const auto it = _entries.find(name);
	return it == _entries.end() ? nullptr : &it->second.path;
}

const command_hash::entry* command_hash::remember(std::string_view name,
                                                  std::string_view path_value, bool hit) {
	rebind(path_value);
	if (auto it = _entries.find(name); it != _entries.end()) {
		if (hit)
			++it->second.hits;
		return &it->second;
	}
	std::string found;
	if (!find_on_path(name, path_value, found) || found.front() != '/')
		return nullptr;
	entry& made = _entries[std::string{name}];
	made.path = std::move(found);
	made.hits = hit ? 1 : 0;
	return &made;
}

void command_hash::assign(std::string_view name, std::string_view path,
                          std::string_view path_value) {
	rebind(path_value);
	entry& made = _entries[std::string{name}];
	made.path.assign(path);
	made.hits = 0;
}

bool command_hash::forget(std::string_view name, std::string_view path_value) {
	rebind(path_value);
	const auto it = _entries.find(name);
	if (it == _entries.end())
		return false;
	_entries.erase(it);
	return true;
}

void command_hash::sorted(std::string_view path_value,
                          std::vector<std::pair<std::string_view, const entry*>>& out) {
	rebind(path_value);
	out.clear();
	out.reserve(_entries.size());
	for (const auto& [name, one] : _entries)
		out.emplace_back(name, &one);
	std::sort(out.begin(), out.end(),
	          [](const auto& a, const auto& b) { return a.first < b.first; });
}

} // namespace lesh::runtime
