#pragma once

// THE PROCESSES `kill`, `pkill`, `pgrep` AND `killall` TAKE (#407), each with its command
// line behind it. The kernel is asked, not `ps`.
//
// THE USER'S OWN, for those are the ones he can signal; root's shell offers all. What
// was started from a terminal comes first, and what was started last before the rest.
//
// `kill node` and Tab offers the numbers of the processes with a word in their command
// that begins like this, as zsh does. `kill 4` goes by the number.
//
// THE KERNEL HANDS OUT A PROCESS'S ENVIRONMENT WITH ITS ARGUMENTS. That part is not
// looked at and is overwritten before the next process.

#include "leshtl/small_string.h"
#include "leshtl/vector.h"
#include "ui/background_names.h"

#include <cstdint>
#include <sys/types.h>

namespace lesh::ui {

class process_names final : public background_names {
public:
	bool complete(const provider_request& request, provider_sink& sink) const override;

private:
	struct run {
		std::uint32_t at = 0;
		std::uint32_t length = 0;
	};
	struct process {
		::pid_t pid = 0;
		bool terminal = false;
		std::int64_t started = 0;
		run number;
		run name;
		run about;  // the command line, the program without its folder
	};
	struct name_row {
		run name;
		run about;
	};
	static constexpr std::size_t k_a_piece = 64;

	bool prepare(const provider_request&) override { return false; }
	bool read(bool begins) override;
	void forget() noexcept override;
	void list();
	void describe(process& one);
	void put_in_order();
	run keep(std::string_view text);
	[[nodiscard]] std::string_view view(const run& one) const noexcept {
		return std::string_view{_text}.substr(one.at, one.length);
	}
	[[nodiscard]] bool numbers(const provider_request& request, provider_sink& sink) const;
	[[nodiscard]] bool signals(const provider_request& request, provider_sink& sink) const;
	[[nodiscard]] bool names(const provider_request& request, provider_sink& sink) const;

	tl::small_string _text;
	tl::vector<process> _processes;
	tl::vector<name_row> _names;  // each name once
	tl::small_string _arguments;  // the kernel's answer for one process
	std::size_t _described = 0;
};

} // namespace lesh::ui
