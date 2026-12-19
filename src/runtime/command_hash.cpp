#include "runtime/command_hash.h"

#include <sys/stat.h>
#include <unistd.h>

namespace lesh::runtime {

bool is_executable_file(const char* path) noexcept {
	if (::access(path, X_OK) != 0)
		return false;
	struct ::stat st{};
	return ::stat(path, &st) == 0 && !S_ISDIR(st.st_mode);
}

void command_hash::rebind(std::string_view path_value) {
	if (path_value == _path.view())
		return;
	_entries.clear();
	_path.assign(path_value);
}

const char* command_hash::find(std::string_view name,
                               std::string_view path_value) const noexcept {
	if (path_value != _path.view())
		return nullptr;
	const entry* const found = _entries.find(name);
	return found == nullptr ? nullptr : found->path.c_str();
}

const command_hash::entry* command_hash::remember(std::string_view name,
                                                  std::string_view path_value, bool hit) {
	rebind(path_value);
	if (entry* const found = _entries.find(name)) {
		if (hit)
			++found->hits;
		return found;
	}
	// The first match only, and only when it is absolute: one found through a
	// relative element is not remembered (see the top of the header).
	entry* made = nullptr;
	for_each_on_path(name, path_value, [&](const char* candidate) {
		if (candidate[0] == '/') {
			made = _entries.try_emplace(name).first;
			made->path.assign(candidate);
			made->hits = hit ? 1 : 0;
		}
		return false;
	});
	return made;
}

void command_hash::assign(std::string_view name, std::string_view path,
                          std::string_view path_value) {
	rebind(path_value);
	entry& made = *_entries.try_emplace(name).first;
	made.path.assign(path);
	made.hits = 0;
}

bool command_hash::forget(std::string_view name, std::string_view path_value) {
	rebind(path_value);
	return _entries.erase(name);
}

} // namespace lesh::runtime
