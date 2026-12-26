#include "ui/process_names.h"

#include "runtime/signals.h"
#include "substrate/lazy_symbol.h"
#include "substrate/numeric.h"
#include "ui/foreign_files.h"
#include "ui/spec_completion.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <unistd.h>

#ifdef __APPLE__
#include <sys/proc.h>
#include <sys/sysctl.h>
#else
#include <dirent.h>
#endif

namespace lesh::ui {
namespace {

constexpr std::size_t kMostAbout = 200;

[[nodiscard]] char lower(char c) noexcept { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c; }

[[nodiscard]] bool begins_like(std::string_view text, std::string_view head) noexcept {
	return text.size() >= head.size()
	       && std::equal(head.begin(), head.end(), text.begin(),
	                     [](char a, char b) { return lower(a) == lower(b); });
}

// Whether a word of `line`, or a part of a path in it, begins like `head`.
[[nodiscard]] bool has_word(std::string_view line, std::string_view head) noexcept {
	for (std::size_t at = 0; at < line.size(); ++at)
		if ((at == 0 || line[at - 1] == ' ' || line[at - 1] == '/') && begins_like(line.substr(at), head))
			return true;
	return false;
}

[[nodiscard]] std::string_view without_folder(std::string_view path) noexcept {
	return path.substr(path.rfind('/') + 1);  // npos + 1 is 0
}

#ifdef __APPLE__
// Looked up on the first Tab: an import would cost every start (tools/dynamic_surface.py).
int ask_kernel(int* mib, unsigned int length, void* into, std::size_t* size) {
	using sysctl_fn = int (*)(int*, unsigned int, void*, std::size_t*, void*, std::size_t);
	static const auto fn = reinterpret_cast<sysctl_fn>(lesh_lazy_symbol("sysctl"));
	return fn == nullptr ? -1 : fn(mib, length, into, size, nullptr, 0);
}
#endif

} // namespace

bool process_names::complete(const provider_request& request, provider_sink& sink) const {
	if (request.command() != "kill" && signals(request, sink))
		return true;
	if (request.prefix.starts_with('-'))
		return false;
	return request.command() == "kill" ? numbers(request, sink) : names(request, sink);
}

bool process_names::numbers(const provider_request& request, provider_sink& sink) const {
	const std::string_view prefix = request.prefix;
	if (prefix.starts_with('%') || request.previous() == "-s" || request.previous() == "-n"
	    || given_already(request, 1, "-l"))
		return false;
	const verdict is = const_cast<process_names*>(this)->want(request);
	if (is == verdict::waiting) {
		sink.wait();
		return true;
	}
	if (is == verdict::nothing)
		return false;
	// A letter behind an empty word is about the command and not the number.
	sink.answer_depends_on_word();
	offer_sources(spec::job, request, sink);
	sink.in_order();
	const bool by_number = prefix.find_first_not_of("0123456789") == std::string_view::npos;
	for (const process& one : _processes) {
		const std::string_view number = view(one.number);
		const std::string_view about = view(one.about);
		if (given_already(request, 1, number))
			continue;
		if (by_number)
			sink.add(number, leshper::pager_kind::word, about);
		else if (begins_like(view(one.name), prefix) || has_word(about, prefix))
			sink.add_replacement(number, leshper::pager_kind::word, about);
	}
	return true;
}

// `pkill -TERM`, once and in front of the names; beside the options that whoever
// answers next knows. Linux has the longer spelling too.
bool process_names::signals(const provider_request& request, provider_sink& sink) const {
#ifdef __APPLE__
	constexpr std::string_view kValue = "  ";
#else
	const std::string_view kValue = request.command() == "killall" ? " -s --signal " : " --signal ";
#endif
	if (listed(kValue, request.previous())) {
		offer_sources(spec::signal, request, sink);
		return true;
	}
	if (!request.prefix.starts_with('-') || request.prefix.starts_with("--") || request.command() == "pgrep")
		return false;
	for (std::size_t i = 1; i < request.current; ++i)
		if (!is_option(request.words[i]) || request.words[i] == "--" || runtime::signal_state::signal_number(request.words[i].substr(1)) > 0)
			return false;
	offer_signal_options(sink);
	sink.answers_in_part();
	return false;
}

bool process_names::names(const provider_request& request, provider_sink& sink) const {
	const bool every = request.command() == "killall";
	const std::string_view values = every ? " -u -t -c " : " -F -G -P -U -g -t -u -s ";
	std::size_t given = 0;
	for (std::size_t i = 1; i < request.current; ++i) {
		if (listed(values, request.words[i])) {
			if (++i == request.current)
				return false;  // the word is this option's
		} else if (!is_option(request.words[i])) {
			++given;
		}
	}
	if (given != 0 && !every)
		return false;
	const verdict is = const_cast<process_names*>(this)->want(request);
	if (is == verdict::waiting)
		sink.wait();
	if (is != verdict::known)
		return is == verdict::waiting;
	for (const name_row& one : _names) {
		const std::string_view name = view(one.name);
		// pkill and pgrep take a pattern, and there `Helper (GPU)` is not itself.
		if ((every || name.find_first_of("()[]{}*+?|^$\\") == std::string_view::npos)
		    && !given_already(request, 1, name))
			sink.add(name, leshper::pager_kind::word, view(one.about));
	}
	return true;
}

process_names::run process_names::keep(std::string_view text) {
	const run one{static_cast<std::uint32_t>(_text.size()), static_cast<std::uint32_t>(text.size())};
	_text.append(text);
	return one;
}

void process_names::forget() noexcept {
	_text = tl::small_string{};
	_processes = {};
	_names = {};
	_arguments = tl::small_string{};
	_described = 0;
}

bool process_names::read(bool begins) {
	if (begins) {
		forget();
		list();
		return _processes.empty();
	}
	for (std::size_t n = 0; n < k_a_piece && _described < _processes.size(); ++n)
		describe(_processes[_described++]);
	if (_described < _processes.size())
		return false;
	_arguments = tl::small_string{};
	put_in_order();
	return true;
}

void process_names::put_in_order() {
	// What ended between the list and the look at it has no name.
	_processes.erase(std::remove_if(_processes.begin(), _processes.end(),
	                                [](const process& one) { return one.name.length == 0; }),
	                 _processes.end());
	// By the name, and in the end as they are offered. One comparison for both, for
	// each one that `sort` is made for has 7 KB of code.
	bool by_name = true;
	const auto before = [&](const process& a, const process& b) {
		if (by_name && view(a.name) != view(b.name))
			return view(a.name) < view(b.name);
		return a.terminal != b.terminal ? a.terminal : a.started != b.started ? a.started > b.started : a.pid > b.pid;
	};
	std::sort(_processes.begin(), _processes.end(), before);
	for (std::size_t i = 0; i < _processes.size();) {
		std::size_t end = i + 1;
		while (end < _processes.size() && view(_processes[end].name) == view(_processes[i].name))
			++end;
		run about = _processes[i].about;
		if (end - i > 1) {
			char many[32];
			const int n = std::snprintf(many, sizeof many, "%zu processes", end - i);
			about = keep({many, static_cast<std::size_t>(n)});
		}
		_names.push_back({_processes[i].name, about});
		i = end;
	}
	by_name = false;
	std::sort(_processes.begin(), _processes.end(), before);
	for (process& one : _processes) {
		char digits[16];
		const int n = std::snprintf(digits, sizeof digits, "%d", static_cast<int>(one.pid));
		one.number = keep({digits, static_cast<std::size_t>(n)});
	}
}

#ifdef __APPLE__

[[gnu::cold]] void process_names::list() {
	const ::uid_t user = ::geteuid();
	int mib[4] = {CTL_KERN, KERN_PROC, user == 0 ? KERN_PROC_ALL : KERN_PROC_UID, static_cast<int>(user)};
	std::size_t size = 0;
	if (ask_kernel(mib, 4, nullptr, &size) != 0 || size == 0)
		return;
	// Room for those that start meanwhile.
	tl::vector<struct ::kinfo_proc> all;
	all.resize(size / sizeof(struct ::kinfo_proc) + 32);
	size = all.size() * sizeof(struct ::kinfo_proc);
	if (ask_kernel(mib, 4, all.data(), &size) != 0)
		return;
	const ::pid_t self = ::getpid();
	for (std::size_t i = 0; i < size / sizeof(struct ::kinfo_proc); ++i) {
		const struct ::extern_proc& its = all[i].kp_proc;
		if (its.p_pid <= 0 || its.p_pid == self || its.p_stat == SZOMB)
			continue;
		process one;
		one.pid = its.p_pid;
		one.terminal = all[i].kp_eproc.e_tdev != static_cast<::dev_t>(-1);
		one.started = std::int64_t{its.p_starttime.tv_sec} * 1000000 + its.p_starttime.tv_usec;
		std::string_view name{its.p_comm, sizeof its.p_comm};
		name = name.substr(0, name.find('\0'));
		if (usable_name(name))
			one.name = keep(name);
		_processes.push_back(one);
	}
}

[[gnu::cold]] void process_names::describe(process& one) {
	if (one.name.length == 0)
		return;
	one.about = one.name;
	int most_mib[2] = {CTL_KERN, KERN_ARGMAX};
	int most = 0;
	std::size_t size = sizeof most;
	if (_arguments.empty()) {
		if (ask_kernel(most_mib, 2, &most, &size) != 0 || most <= 0)
			return;
		_arguments.resize(static_cast<std::size_t>(most));
	}
	int mib[3] = {CTL_KERN, KERN_PROCARGS2, static_cast<int>(one.pid)};
	size = _arguments.size();
	// Not for a process with rights of its own: then the short name is all there is.
	if (ask_kernel(mib, 3, _arguments.data(), &size) != 0 || size <= sizeof(int))
		return;
	int count = 0;
	std::memcpy(&count, _arguments.data(), sizeof count);
	std::string_view left = std::string_view{_arguments}.substr(sizeof count, size - sizeof count);
	const auto next = [&] {
		const std::string_view word = left.substr(0, left.find('\0'));
		left.remove_prefix(std::min(word.size() + 1, left.size()));
		return word;
	};
	const std::string_view path = next();
	left.remove_prefix(std::min(left.find_first_not_of('\0'), left.size()));
	tl::small_string line;
	for (int i = 0; i < count && !left.empty() && line.size() < kMostAbout; ++i) {
		std::string_view word = next();
		if (i == 0) {
			// The kernel's name ends after 16 bytes; pkill and killall know the rest.
			for (const std::string_view whole : {without_folder(word), without_folder(path)})
				if (one.name.length == MAXCOMLEN && whole.starts_with(view(one.name)) && usable_name(whole)) {
					one.name = keep(whole);
					break;
				}
			// Not where a program wrote its own title there, `postgres: a/b`.
			if (word.starts_with('/') || word.starts_with('.'))
				word = without_folder(word);
		} else {
			line.push_back(' ');
		}
		append_clean(word.substr(0, kMostAbout), line);
	}
	std::memset(_arguments.data(), 0, size);
	if (!line.empty())
		one.about = keep(line);
}

#else

[[gnu::cold]] void process_names::list() {
	DIR* const all = ::opendir("/proc");
	if (all == nullptr)
		return;
	const ::uid_t user = ::geteuid();
	const ::pid_t self = ::getpid();
	tl::small_string path;
	while (const struct ::dirent* const entry = ::readdir(all)) {
		const std::string_view name{entry->d_name};
		process one;
		const digit_run number = scan_digits(name, 10, INT32_MAX);
		if (number.consumed == name.size() && !number.overflowed)
			one.pid = static_cast<::pid_t>(number.value);
		struct ::stat info {};
		path.assign("/proc/").append(name);
		if (one.pid > 0 && one.pid != self && ::stat(path.c_str(), &info) == 0
		    && (user == 0 || info.st_uid == user))
			_processes.push_back(one);
	}
	(void)::closedir(all);
}

[[gnu::cold]] void process_names::describe(process& one) {
	char path[40];
	const auto slurp = [&](const char* file) {
		(void)std::snprintf(path, sizeof path, "/proc/%d/%s", static_cast<int>(one.pid), file);
		_arguments.clear();
		file_stamp stamp;
		const int fd = open_regular(path, stamp);
		if (fd < 0)
			return std::string_view{};
		(void)read_some(fd, _arguments, 4096);
		(void)::close(fd);
		return std::string_view{_arguments};
	};
	// `12 (name) S 1 ...`: the state, five numbers with the terminal as the fourth,
	// and the start as the twentieth.
	const std::string_view stat = slurp("stat");
	const std::size_t open = stat.find('(');
	const std::size_t close = stat.rfind(')');
	if (open == std::string_view::npos || close == std::string_view::npos || close < open)
		return;
	const std::string_view name = stat.substr(open + 1, close - open - 1);
	std::string_view fields = stat.substr(close + 1);
	for (int i = 0; !fields.empty() && i < 20; ++i) {
		fields.remove_prefix(std::min(fields.find_first_not_of(' '), fields.size()));
		const std::string_view field = fields.substr(0, fields.find(' '));
		fields.remove_prefix(field.size());
		if (i == 0 && field == "Z")
			return;
		if (i == 4)
			one.terminal = field != "0";
		if (i == 19)
			one.started = static_cast<std::int64_t>(scan_digits(field, 10, INT64_MAX).value);
	}
	if (!usable_name(name))
		return;
	one.about = one.name = keep(name);
	tl::small_string line;
	std::string_view left = slurp("cmdline");
	for (bool first = true; !left.empty() && line.size() < kMostAbout; first = false) {
		std::string_view word = left.substr(0, left.find('\0'));
		left.remove_prefix(std::min(word.size() + 1, left.size()));
		if (first && (word.starts_with('/') || word.starts_with('.')))
			word = without_folder(word);
		if (!first)
			line.push_back(' ');
		append_clean(word.substr(0, kMostAbout), line);
	}
	if (!line.empty())
		one.about = keep(line);
}

#endif

} // namespace lesh::ui
