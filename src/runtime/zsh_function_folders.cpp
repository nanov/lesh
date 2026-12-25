#include "runtime/zsh_function_folders.h"

#include <algorithm>
#include <dirent.h>
#include <sys/stat.h>

namespace lesh::runtime {

namespace {

// zsh's own folders of functions, but the completions': lesh has its own.
constexpr std::string_view kSubjects[] = {
	"Misc", "Zle", "VCS_Info", "VCS_Info/Backends", "Chpwd", "Prompts", "Math",
	"MIME", "Calendar", "Exceptions", "TCP", "Zftp", "Newuser", "Example"};

[[nodiscard]] bool is_file(const tl::string& path) noexcept {
	struct stat info{};
	return ::stat(path.c_str(), &info) == 0 && S_ISREG(info.st_mode);
}

[[nodiscard]] bool is_folder(const tl::string& path) noexcept {
	struct stat info{};
	return ::stat(path.c_str(), &info) == 0 && S_ISDIR(info.st_mode);
}

[[nodiscard]] tl::string joined(std::string_view folder, std::string_view name) {
	tl::string path{folder};
	path.push_back('/');
	path.append(name);
	return path;
}

[[nodiscard]] bool is_digit(char c) noexcept { return c >= '0' && c <= '9'; }

// 5.10 is newer than 5.9.
[[nodiscard]] bool newer(std::string_view a, std::string_view b) noexcept {
	while (!a.empty() && !b.empty()) {
		std::size_t in_a = 0;
		std::size_t in_b = 0;
		unsigned x = 0;
		unsigned y = 0;
		while (in_a < a.size() && in_a < 6 && is_digit(a[in_a]))
			x = x * 10 + static_cast<unsigned>(a[in_a++] - '0');
		while (in_b < b.size() && in_b < 6 && is_digit(b[in_b]))
			y = y * 10 + static_cast<unsigned>(b[in_b++] - '0');
		if (x != y)
			return x > y;
		if (in_a == 0 && in_b == 0 && a[0] != b[0])
			return a[0] > b[0];
		a.remove_prefix(std::max<std::size_t>(in_a, 1));
		b.remove_prefix(std::max<std::size_t>(in_b, 1));
	}
	return a.size() > b.size();
}

// The folders of HOME named for a version, the newest first.
void versions_in(std::string_view home, tl::vector<tl::string>& out) {
	DIR* const dir = ::opendir(tl::string{home}.c_str());
	if (dir == nullptr)
		return;
	while (const dirent* const entry = ::readdir(dir))
		if (is_digit(entry->d_name[0]))
			out.emplace_back(std::string_view{entry->d_name});
	::closedir(dir);
	std::sort(out.begin(), out.end(), [](const tl::string& a, const tl::string& b) {
		return newer(a.view(), b.view());
	});
}

[[nodiscard]] tl::string look_in(const tl::string& functions, std::string_view name,
                                 tl::vector<tl::string>& folders) {
	if (tl::string file = joined(functions, name); is_file(file)) {
		folders.push_back(functions);
		return file;
	}
	for (const std::string_view subject : kSubjects) {
		tl::string file = joined(joined(functions, subject), name);
		if (!is_file(file))
			continue;
		for (const std::string_view each : kSubjects)
			if (tl::string folder = joined(functions, each); is_folder(folder))
				folders.push_back(std::move(folder));
		return file;
	}
	return {};
}

} // namespace

tl::string find_installed_function(std::span<const std::string_view> homes, std::string_view name,
                                   tl::vector<tl::string>& folders) {
	if (name.empty() || name.find('/') != std::string_view::npos)
		return {};
	for (const std::string_view home : homes) {
		if (tl::string file = look_in(joined(home, "functions"), name, folders); !file.empty())
			return file;
		tl::vector<tl::string> versions;
		versions_in(home, versions);
		for (const tl::string& version : versions)
			if (tl::string file = look_in(joined(joined(home, version), "functions"), name, folders);
			    !file.empty())
				return file;
	}
	return {};
}

bool is_zsh_function_folder(std::string_view folder) noexcept {
	const std::size_t at = folder.rfind("/share/zsh/");
	if (at == std::string_view::npos)
		return false;
	std::string_view rest = folder.substr(at + 11);
	if (!rest.empty() && is_digit(rest[0])) {
		const std::size_t slash = rest.find('/');
		rest = slash == std::string_view::npos ? std::string_view{} : rest.substr(slash + 1);
	}
	constexpr std::string_view kFunctions{"functions"};
	return rest.starts_with(kFunctions)
	       && (rest.size() == kFunctions.size() || rest[kFunctions.size()] == '/');
}

} // namespace lesh::runtime
