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

// The digits at the start of TEXT without leading zeros, taken off it.
[[nodiscard]] std::string_view take_digits(std::string_view& text) noexcept {
	std::size_t end = 0;
	while (end < text.size() && is_digit(text[end]))
		++end;
	std::string_view digits = text.substr(0, end);
	text.remove_prefix(end);
	while (digits.size() > 1 && digits[0] == '0')
		digits.remove_prefix(1);
	return digits;
}

// 5.10 is newer than 5.9.
[[nodiscard]] bool newer(std::string_view a, std::string_view b) noexcept {
	while (!a.empty() && !b.empty()) {
		const std::string_view x = take_digits(a);
		const std::string_view y = take_digits(b);
		if (x != y)  // of two numbers the longer one is the larger
			return x.size() != y.size() ? x.size() > y.size() : x > y;
		if (a.empty() || b.empty())
			break;
		if (a[0] != b[0])
			return a[0] > b[0];
		a.remove_prefix(1);
		b.remove_prefix(1);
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
