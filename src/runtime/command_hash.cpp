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

void command_hash::save(saved& out) const {
	out.path.assign(_path.view());
	_entries.for_each([&](std::string_view name, const entry& one) {
		out.names.append(name);
		out.name_ends.push_back(static_cast<std::uint32_t>(out.names.size()));
		out.paths.append(one.path.view());
		out.path_ends.push_back(static_cast<std::uint32_t>(out.paths.size()));
		out.hits.push_back(one.hits);
	});
}

void command_hash::restore(const saved& from) {
	_entries.clear();
	_path.assign(from.path.view());
	for (std::size_t i = 0; i < from.hits.size(); ++i) {
		const std::uint32_t nb = i == 0 ? 0 : from.name_ends[i - 1];
		const std::uint32_t pb = i == 0 ? 0 : from.path_ends[i - 1];
		entry& made = *_entries.try_emplace(from.names.view().substr(nb, from.name_ends[i] - nb)).first;
		made.path.assign(from.paths.view().substr(pb, from.path_ends[i] - pb));
		made.hits = from.hits[i];
	}
}

} // namespace lesh::runtime
