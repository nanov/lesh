#include "ui/manual_names.h"

#include "ui/foreign_files.h"
#include "ui/slow_paths.h"

#include <algorithm>

namespace lesh::ui {
namespace {

// A section as `man` takes it: `3`, `3p`, `n`.
[[nodiscard]] bool is_section(std::string_view word) noexcept {
	return !word.empty() && word.size() <= 4
	       && ((word.front() >= '0' && word.front() <= '9') || listed(" n l o p tcl ", word));
}

// Whether `1, 3ssl` has `section`, or with `like` one that begins so, which is how
// `man` looks.
[[nodiscard]] bool in_section(std::string_view sections, std::string_view section, bool like) noexcept {
	while (!sections.empty()) {
		const std::string_view one = sections.substr(0, sections.find(','));
		if (like ? one.starts_with(section) : one == section)
			return true;
		sections.remove_prefix(std::min(one.size() + 2, sections.size()));
	}
	return false;
}

template <typename Each>
void each_part(std::string_view list, Each&& each) {
	for (bool more = true; more;) {
		const std::size_t colon = list.find(':');
		each(list.substr(0, colon));
		more = colon != std::string_view::npos;
		list.remove_prefix(more ? colon + 1 : list.size());
	}
}

} // namespace

bool manual_names::complete(const provider_request& request, provider_sink& sink) const {
	if (is_option(request.prefix))
		return false;
	std::string_view section;
	std::size_t operands = 0;
	for (std::size_t i = 1; i < request.current; ++i) {
		const std::string_view word = request.words[i];
		// These take words to look for, and no names.
		if (listed(" -k -K -f --apropos --whatis --global-apropos ", word))
			return false;
		if (listed(" -M -P -C -m -p -S -s ", word)) {
			if (++i == request.current)
				return false;  // the word is this option's
			if ((word == "-S" || word == "-s") && is_section(request.words[i]))
				section = request.words[i];
		} else if (!is_option(word) && ++operands == 1 && is_section(word)) {
			section = word;
		}
	}
	// A page may be a file of its own.
	if (request.prefix.find('/') != std::string_view::npos) {
		sink.files();
		return true;
	}
	const verdict is = const_cast<manual_names*>(this)->want(request);
	if (is == verdict::waiting)
		sink.wait();
	if (is != verdict::known)
		return is == verdict::waiting;
	if (_rows.empty())
		return false;
	for (const row& one : _rows)
		if (section.empty() || in_section(view(one.sections), section, true))
			sink.add(view(one.name), leshper::pager_kind::word, view(one.sections));
	return true;
}

bool manual_names::prepare(const provider_request& request) {
	_slow = request.slow;
	std::string_view manuals;
	std::string_view path;
	if (request.knowledge != nullptr) {
		(void)request.knowledge->variable("MANPATH", manuals);
		(void)request.knowledge->path(path);
	}
	_asked.assign(manuals).append("\n").append(path);
	if (_asked == _wanted)
		return false;
	_wanted.assign(_asked);
	return true;
}

void manual_names::close() noexcept {
	if (_open != nullptr)
		(void)::closedir(_open);
	_open = nullptr;
}

void manual_names::forget() noexcept {
	close();
	_manuals = {};
	_folders = {};
	_next_manual = _next_folder = 0;
	_text = tl::small_string{};
	_rows = {};
	_places = nullptr;
}

manual_names::run manual_names::keep(std::string_view text) {
	const run one{static_cast<std::uint32_t>(_text.size()), static_cast<std::uint32_t>(text.size())};
	_text.append(text);
	return one;
}

void manual_names::add_manual(std::string_view directory) {
	if (!directory.starts_with('/')
	    || std::any_of(_manuals.begin(), _manuals.end(),
	                   [&](const tl::small_string& one) { return one == directory; }))
		return;
	_manuals.emplace_back(directory);
}

// `$MANPATH` alone, or where it has an empty part, or none is set, what `man` finds
// from `$PATH` and the places it knows.
void manual_names::find_folders() {
	const std::string_view all{_wanted};
	const std::size_t line = all.find('\n');
	bool usual = false;
	each_part(all.substr(0, line), [&](std::string_view one) {
		usual = usual || one.empty();
		add_manual(one);
	});
	if (!usual)
		return;
	tl::small_string at;
	each_part(all.substr(line + 1), [&](std::string_view one) {
		if (one.ends_with('/'))
			one.remove_suffix(1);
		if (one.empty())
			return;
		add_manual(at.assign(one).append("/man"));
		if (!one.ends_with("/bin") && !one.ends_with("/sbin"))
			return;
		one = one.substr(0, one.rfind('/'));
		add_manual(at.assign(one).append("/share/man"));
		add_manual(at.assign(one).append("/man"));
	});
	for (const std::string_view one : {
			 "/usr/share/man", "/usr/local/share/man",
#ifdef __APPLE__
			 // The developer tools', where `xcode-select` has them.
			 "/Library/Apple/usr/share/man", "/var/db/xcode_select_link/usr/share/man",
			 "/var/db/xcode_select_link/SDKs/MacOSX.sdk/usr/share/man",
			 "/var/db/xcode_select_link/Platforms/MacOSX.platform/Developer/SDKs/MacOSX.sdk/usr/share/man",
			 "/var/db/xcode_select_link/Toolchains/XcodeDefault.xctoolchain/usr/share/man",
#endif
		 })
		add_manual(one);
}

bool manual_names::read(bool begins) {
	if (begins) {
		forget();
		_places = tl::make_unique<places>();
		find_folders();
		return _manuals.empty();
	}
	// One manual's folders, `man1` and its like,
	if (_next_manual < _manuals.size()) {
		const tl::small_string& manual = _manuals[_next_manual++];
		if (_slow != nullptr && !_slow->local(manual))
			return false;
		DIR* const all = ::opendir(manual.c_str());
		if (all == nullptr)
			return false;
		while (const struct ::dirent* const one = ::readdir(all))
			if (const std::string_view name{one->d_name}; name.size() > 3 && name.starts_with("man"))
				_folders.emplace_back(std::string_view{manual}).append("/").append(name);
		(void)::closedir(all);
		return false;
	}
	// and then the files of each, some at a time.
	if (_open == nullptr) {
		if (_next_folder == _folders.size() || _rows.size() >= k_most) {
			_manuals = {};
			_folders = {};
			_places = nullptr;
			return true;
		}
		_open = ::opendir(_folders[_next_folder++].c_str());
		return false;
	}
	for (std::size_t n = 0; n < k_a_piece; ++n) {
		const struct ::dirent* const one = ::readdir(_open);
		if (one == nullptr) {
			close();
			break;
		}
		take(one->d_name);
	}
	return false;
}

// `git-log.1`, `X509_new.3ssl.gz`.
void manual_names::take(std::string_view file) {
	for (const std::string_view packed : {".gz", ".bz2", ".xz", ".zst", ".lz", ".lzma", ".Z"})
		if (file.ends_with(packed)) {
			file.remove_suffix(packed.size());
			break;
		}
	const std::size_t dot = file.rfind('.');
	if (dot == std::string_view::npos || dot == 0 || dot + 1 == file.size())
		return;
	const std::string_view name = file.substr(0, dot);
	const std::string_view section = file.substr(dot + 1);
	if (name.front() == '.' || section.size() > 16 || !usable_name(name) || !presentable(section))
		return;
	std::uint32_t& place = (*_places)[name];
	if (place == 0) {
		_rows.push_back({keep(name), keep(section)});
		place = static_cast<std::uint32_t>(_rows.size());
		return;
	}
	row& one = _rows[place - 1];
	if (in_section(view(one.sections), section, false))
		return;
	// A folder has no order of its own.
	tl::small_string all;
	bool put = false;
	for (std::string_view left = view(one.sections); !left.empty() || !put;) {
		const std::string_view next = left.substr(0, left.find(','));
		const bool mine = !put && (next.empty() || section < next);
		all.append(all.empty() ? "" : ", ").append(mine ? section : next);
		put = put || mine;
		if (!mine)
			left.remove_prefix(std::min(next.size() + 2, left.size()));
	}
	one.sections = keep(all);
}

} // namespace lesh::ui
