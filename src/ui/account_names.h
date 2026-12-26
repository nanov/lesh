#pragma once

// USERS AND GROUPS (#407), for `chown` and `chgrp`.
//
// THE FILES ARE READ, AND THE SYSTEM IS NOT ASKED. `getpwent` goes to a directory
// service, opendirectoryd on macOS or NSS on Linux, and that may ask a server and
// wait for it. So a user that only the service knows is not offered, except the one
// who sits here and those with a home on this machine: macOS keeps no person in
// /etc/passwd, and its own files about them are root's.

#include "leshtl/small_string.h"
#include "leshtl/vector.h"
#include "ui/background_names.h"

#include <cstdint>

namespace lesh::ui {

class account_names final : public background_names {
public:
	bool complete(const provider_request& request, provider_sink& sink) const override;

	// Takes the lines of an /etc/passwd, or of an /etc/group with `groups`.
	void take(std::string_view text, bool groups);
	void offer(bool groups, leshper::pager_kind kind, provider_sink& sink) const;

private:
	struct run {
		std::uint32_t at = 0;
		std::uint32_t length = 0;
	};
	// In the order they are offered.
	enum class rank : std::uint8_t { person, system, service };
	struct row {
		run name;
		run about;
		rank is = rank::system;
		bool group = false;
	};

	bool prepare(const provider_request& request) override;
	bool read(bool begins) override;
	void forget() noexcept override;
	void add(std::string_view name, std::string_view about, rank is, bool group);
	run keep(std::string_view text);
	[[nodiscard]] std::string_view view(const run& one) const noexcept {
		return std::string_view{_text}.substr(one.at, one.length);
	}

	tl::small_string _user;  // `$USER`
	tl::small_string _text;
	tl::vector<row> _rows;
	int _step = 0;
};

} // namespace lesh::ui
