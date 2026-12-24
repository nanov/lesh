// zsh/zselect's `zselect` (#347): waits until one of some descriptors can be
// read or written, or for a time.

#include "leshtl/clock.h"
#include "leshtl/decimal.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"
#include "runtime/builtins.h"
#include "runtime/diagnostic.h"
#include "runtime/shell_state.h"
#include "runtime/signals.h"
#include "substrate/char_utils.h"
#include "substrate/numeric.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <sys/select.h>

namespace lesh::runtime {

namespace {

constexpr std::string_view kWho{"zselect"};
constexpr std::string_view kModes{"rwe"};

// The number at the start of `text`, moved past; -1 when there is none.
std::int64_t leading_number(const char*& text) {
	const std::string_view digits{text, std::strspn(text, "0123456789")};
	if (digits.empty())
		return -1;
	text += digits.size();
	return std::min<std::int64_t>(parse_integer(digits, numeric_site::module_number).value, INT32_MAX);
}

bool is_name(std::string_view text) noexcept {
	return !text.empty() && (text[0] < '0' || text[0] > '9') &&
	       std::all_of(text.begin(), text.end(), [](char c) {
		       return string_utils::is_valid_var_name_non_first_char(static_cast<unsigned char>(c));
	       });
}

builtin_result wrong(const char* what, const char* text) {
	report_zsh(kWho, "%s%s", what, text);
	return {1};
}

} // namespace

builtin_result builtin_zselect(shell_state& state, char** argv) {
	std::array<fd_set, 3> asked;
	for (fd_set& one : asked)
		FD_ZERO(&one);
	int top = -1;
	std::int64_t hundredths = -1;
	std::string_view array{"reply"};
	std::string_view hash;
	std::size_t mode = 0;

	const auto add = [&](const char* text) -> const char* {
		const std::int64_t fd = leading_number(text);
		if (fd < 0)
			return "expecting file descriptor: ";
		if (*text != '\0')
			return "garbage after file descriptor: ";
		if (fd >= FD_SETSIZE)
			return "error on select: file descriptor too large";
		FD_SET(static_cast<int>(fd), &asked[mode]);
		top = std::max(top, static_cast<int>(fd));
		return nullptr;
	};

	for (char** at = argv + 1; *at != nullptr; ++at) {
		const char* text = *at;
		if (*text != '-') {
			if (const char* const error = add(text); error != nullptr)
				return wrong(error, text + std::strspn(text, "0123456789"));
			continue;
		}
		while (*++text != '\0') {
			const char letter = *text;
			if (const std::size_t which = kModes.find(letter); which != std::string_view::npos) {
				mode = which;
				continue;
			}
			if (letter != 't' && letter != 'a' && letter != 'A') {
				if (const char* const error = add(text); error != nullptr)
					return wrong(error, text + std::strspn(text, "0123456789"));
				break;
			}
			const char* value = text[1] != '\0' ? text + 1 : *++at;
			if (value == nullptr) {
				report_zsh(kWho, "argument expected after -%c", letter);
				return {1};
			}
			if (letter == 't') {
				hundredths = leading_number(value);
				if (hundredths < 0)
					return wrong("number expected after -t", "");
				if (*value != '\0')
					return wrong("garbage after -t argument: ", value);
			} else {
				if (!is_name(value))
					return wrong("invalid array name: ", value);
				(letter == 'a' ? array : hash) = value;
			}
			break;
		}
	}

	const std::int64_t begun = tl::steady_clock::now().time_since_epoch().count();
	std::array<fd_set, 3> ready;
	for (;;) {
		ready = asked;
		timeval left{};
		if (hundredths >= 0) {
			const std::int64_t passed =
				(tl::steady_clock::now().time_since_epoch().count() - begun) / 1000;
			const std::int64_t rest = std::max<std::int64_t>(hundredths * 10'000 - passed, 0);
			left.tv_sec = static_cast<time_t>(rest / 1'000'000);
			left.tv_usec = static_cast<suseconds_t>(rest % 1'000'000);
		}
		const int n = ::select(top + 1, &ready[0], &ready[1], &ready[2],
		                       hundredths < 0 ? nullptr : &left);
		if (n > 0)
			break;
		if (n == 0)
			return {1};
		const int error = errno;
		if (state.signals().pending(SIGINT))
			return {128 + SIGINT};
		if (error == EINTR)
			continue;
		report_zsh_reason(kWho, "error on select", error);
		return {1};
	}

	tl::vector<tl::small_string> words;
	if (!hash.empty()) {
		for (int fd = 0; fd <= top; ++fd) {
			tl::small_string how;
			for (std::size_t m = 0; m < ready.size(); ++m)
				if (FD_ISSET(fd, &ready[m]))
					how += kModes[m];
			if (how.empty())
				continue;
			words.emplace_back(tl::decimal{fd}.view());
			words.push_back(std::move(how));
		}
		return give_hash(state, hash, words);
	}
	for (std::size_t m = 0; m < ready.size(); ++m) {
		bool named = false;
		for (int fd = 0; fd <= top; ++fd) {
			if (!FD_ISSET(fd, &ready[m]))
				continue;
			if (!named) {
				const char option[] = {'-', kModes[m]};
				words.emplace_back(std::string_view{option, 2});
				named = true;
			}
			words.emplace_back(tl::decimal{fd}.view());
		}
	}
	return give_array(state, array, words);
}

} // namespace lesh::runtime
