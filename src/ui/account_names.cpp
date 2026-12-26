#include "ui/account_names.h"

#include "substrate/numeric.h"
#include "ui/foreign_files.h"

#include <algorithm>
#include <dirent.h>

namespace lesh::ui {
namespace {

constexpr std::size_t kMostText = std::size_t{1} << 20;
constexpr std::size_t kMost = 20000;
#ifdef __APPLE__
constexpr std::string_view kHomes = "/Users/";
constexpr std::uint64_t kFirstPerson = 500;
#else
constexpr std::string_view kHomes = "/home/";
constexpr std::uint64_t kFirstPerson = 1000;
#endif
constexpr std::uint64_t kLastPerson = 60000;  // `nobody` is above it

} // namespace

bool account_names::complete(const provider_request& request, provider_sink& sink) const {
	if (request.prefix.starts_with('-'))
		return false;
	const bool owner = request.command() == "chown";
	for (std::size_t i = 1; i < request.current; ++i) {
		const std::string_view word = request.words[i];
		if (word == "--")
			continue;
		// The rest is files, and all of it where the owner is that of another file.
		if (!is_option(word) || word.starts_with("--reference"))
			return false;
		if (word == "--from" && ++i == request.current)
			return false;
	}
	const verdict is = const_cast<account_names*>(this)->want(request);
	if (is == verdict::waiting)
		sink.wait();
	if (is != verdict::known)
		return is == verdict::waiting;
	sink.answer_changes_at(":");
	sink.in_order();
	const std::size_t colon = request.prefix.find(':');
	if (!owner) {
		offer(true, leshper::pager_kind::word, sink);
	} else if (colon != std::string_view::npos) {
		sink.narrow(colon + 1);
		offer(true, leshper::pager_kind::word, sink);
	} else {
		// No blank behind it: a `:` and the group may follow.
		offer(false, leshper::pager_kind::plain, sink);
	}
	return true;
}

void account_names::offer(bool groups, leshper::pager_kind kind, provider_sink& sink) const {
	for (const rank now : {rank::person, rank::system, rank::service})
		for (const row& one : _rows)
			if (one.group == groups && one.is == now)
				sink.add(view(one.name), kind, view(one.about));
}

bool account_names::prepare(const provider_request& request) {
	std::string_view user;
	if (request.knowledge != nullptr)
		(void)request.knowledge->variable("USER", user);
	if (user == _user)
		return false;
	_user.assign(user);
	return true;
}

void account_names::forget() noexcept {
	_text = tl::small_string{};
	_rows = {};
	_step = 0;
}

account_names::run account_names::keep(std::string_view text) {
	const run one{static_cast<std::uint32_t>(_text.size()), static_cast<std::uint32_t>(text.size())};
	_text.append(text);
	return one;
}

void account_names::add(std::string_view name, std::string_view about, rank is, bool group) {
	if (!usable_name(name) || _rows.size() >= kMost)
		return;
	// A person may be in both places; the first word counts.
	if (is == rank::person
	    && std::any_of(_rows.begin(), _rows.end(),
	                   [&](const row& one) { return one.group == group && view(one.name) == name; }))
		return;
	tl::small_string clean;
	append_clean(about, clean);
	const run named = keep(name);
	_rows.push_back({named, keep(clean), is, group});
}

// `name:password:uid:gid:About Him,Room 1:home:shell`, `name:password:gid:members`.
void account_names::take(std::string_view text, bool groups) {
	while (!text.empty()) {
		std::string_view line = text.substr(0, text.find('\n'));
		text.remove_prefix(std::min(line.size() + 1, text.size()));
		if (line.starts_with('#'))
			continue;
		std::string_view fields[5];
		for (std::string_view& one : fields) {
			one = line.substr(0, line.find(':'));
			line.remove_prefix(std::min(one.size() + 1, line.size()));
		}
		const digit_run number = scan_digits(fields[2], 10, UINT32_MAX);
		const bool person = !groups && number.consumed != 0 && number.value >= kFirstPerson
		                    && number.value < kLastPerson;
		add(fields[0], groups ? std::string_view{} : fields[4].substr(0, fields[4].find(',')),
		    person ? rank::person : fields[0].starts_with('_') ? rank::service : rank::system, groups);
	}
}

bool account_names::read(bool begins) {
	if (begins)
		forget();
	tl::small_string text;
	file_stamp stamp;
	switch (_step++) {
		case 0:
			if (read_regular("/etc/passwd", text, kMostText, stamp))
				take(text, false);
			add(_user, {}, rank::person, false);
			return false;
		case 1: {
			DIR* const homes = ::opendir(tl::nul_terminated{kHomes}.c_str());
			if (homes == nullptr)
				return false;
			while (const struct ::dirent* const one = ::readdir(homes)) {
				const std::string_view name{one->d_name};
				struct ::stat its {};
				text.assign(kHomes).append(name);
				// `/Users/Shared` is root's.
				if (!name.starts_with('.') && ::lstat(text.c_str(), &its) == 0 && S_ISDIR(its.st_mode)
				    && its.st_uid >= kFirstPerson)
					add(name, {}, rank::person, false);
			}
			(void)::closedir(homes);
			return false;
		}
		default:
			if (read_regular("/etc/group", text, kMostText, stamp))
				take(text, true);
			return true;
	}
}

} // namespace lesh::ui
