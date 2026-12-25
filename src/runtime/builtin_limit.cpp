// zsh's `limit` and `unlimit` (#347): csh's way to `ulimit`, by resource name.
//
// zsh keeps the limits `limit` sets for its children and sets its own only with
// `-s`. Here they are set at once, as `ulimit` sets them in both shells; a
// child sees the same.

#include "runtime/builtins.h"
#include "runtime/diagnostic.h"
#include "runtime/shell_state.h"
#include "runtime/output_sink.h"
#include "substrate/numeric.h"

#include <sys/resource.h>

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <string_view>

namespace lesh::runtime {

namespace {

enum class unit : uint8_t { count, bytes, time };
struct resource_row {
	std::string_view name;
	int resource;
	unit in;
};

// In the order of the system's numbers, zsh's.
constexpr resource_row kResources[] = {
	{"cputime", RLIMIT_CPU, unit::time},          {"filesize", RLIMIT_FSIZE, unit::bytes},
	{"datasize", RLIMIT_DATA, unit::bytes},       {"stacksize", RLIMIT_STACK, unit::bytes},
	{"coredumpsize", RLIMIT_CORE, unit::bytes},
#if defined(RLIMIT_RSS) && RLIMIT_RSS != RLIMIT_AS
	{"resident", RLIMIT_RSS, unit::bytes},
#endif
#ifdef __APPLE__
	{"addressspace", RLIMIT_AS, unit::bytes},     {"memorylocked", RLIMIT_MEMLOCK, unit::bytes},
	{"maxproc", RLIMIT_NPROC, unit::count},       {"descriptors", RLIMIT_NOFILE, unit::count},
#else
	{"maxproc", RLIMIT_NPROC, unit::count},       {"descriptors", RLIMIT_NOFILE, unit::count},
	{"memorylocked", RLIMIT_MEMLOCK, unit::bytes}, {"addressspace", RLIMIT_AS, unit::bytes},
#endif
};

constexpr builtin_result kFailed{1, control_flow::normal, 1, failure_kind::operational};

// The resource `word` is the name of, or the start of only one name.
const resource_row* find_resource(const char* who, std::string_view word) {
	const resource_row* found = nullptr;
	// `limit 5`: the system's own number.
	if (const lesh::digit_run digits = lesh::scan_digits(word, 10, INT32_MAX);
	    digits.consumed != 0 && digits.consumed == word.size())
		for (const resource_row& row : kResources)
			if (row.resource == static_cast<int>(digits.value))
				return &row;
	for (const resource_row& row : kResources) {
		if (row.name == word)
			return &row;
		if (!row.name.starts_with(word))
			continue;
		if (found != nullptr) {
			report_zsh(who, "ambiguous resource specification: %.*s", static_cast<int>(word.size()),
			           word.data());
			return nullptr;
		}
		found = &row;
	}
	if (found == nullptr)
		report_zsh(who, "no such resource: %.*s", static_cast<int>(word.size()), word.data());
	return found;
}

bool show(const resource_row& row, bool hard, output_sink& out) {
	struct ::rlimit now{};
	if (::getrlimit(row.resource, &now) != 0)
		return false;
	const rlim_t value = hard ? now.rlim_max : now.rlim_cur;
	const auto number = static_cast<unsigned long long>(value);
	char line[96];
	int n = std::snprintf(line, sizeof line, "%-16.*s", static_cast<int>(row.name.size()), row.name.data());
	const auto rest = [&](const char* format, auto... values) {
		n += std::snprintf(line + n, sizeof line - static_cast<size_t>(n), format, values...);
	};
	if (value == RLIM_INFINITY)
		rest("%s\n", "unlimited");
	else if (row.in == unit::time)
		rest("%llu:%02llu:%02llu\n", number / 3600, number / 60 % 60, number % 60);
	else if (row.in == unit::count)
		rest("%llu\n", number);
	else if (number >= 1024 * 1024)
		rest("%lluMB\n", number / (1024 * 1024));
	else
		rest("%llukB\n", number / 1024);
	out.put(std::string_view{line, static_cast<size_t>(n)});
	return true;
}

// What `text` asks for in `row`'s unit: seconds, `M:S` or with an `h` or `m`;
// bytes in kilobytes, or with a `k`, `m` or `g`; a count.
bool read_amount(const char* who, const resource_row& row, std::string_view text, rlim_t& out) {
	if (text == "unlimited") {
		out = RLIM_INFINITY;
		return true;
	}
	const lesh::digit_run digits = lesh::scan_digits(text, 10, INT64_MAX / (1024 * 1024 * 1024));
	uint64_t value = static_cast<uint64_t>(digits.value);
	const std::string_view rest = text.substr(digits.consumed);
	const auto last = [&](char small, char big) {
		return rest.size() == 1 && (rest[0] == small || rest[0] == big);
	};
	const auto unknown = [&] {
		report_zsh(who, "unknown scaling factor: %.*s", static_cast<int>(rest.size()), rest.data());
		return false;
	};
	if (digits.consumed == 0 && (row.in == unit::count || text.empty())) {
		report_zsh(who, "limit must be a number");
		return false;
	}
	switch (row.in) {
		case unit::count:
			if (!rest.empty())
				return unknown();
			break;
		case unit::time:
			if (last('h', 'H')) {
				value *= 3600;
			} else if (last('m', 'M')) {
				value *= 60;
			} else if (rest.starts_with(':')) {
				value = value * 60 +
				        static_cast<uint64_t>(lesh::scan_digits(rest.substr(1), 10, INT32_MAX).value);
			} else if (!rest.empty()) {
				return unknown();
			}
			break;
		case unit::bytes:
			if (rest.empty() || last('k', 'K'))
				value *= 1024;
			else if (last('m', 'M'))
				value *= 1024 * 1024;
			else if (last('g', 'G'))
				value *= 1024 * 1024 * 1024;
			else
				return unknown();
			break;
	}
	out = static_cast<rlim_t>(value);
	return true;
}

// Sets one side, the hard one as well where it would be under the soft one.
bool change(const char* who, const resource_row& row, bool hard, rlim_t to) {
	struct ::rlimit now{};
	if (::getrlimit(row.resource, &now) != 0) {
		report_zsh_errno(who, errno, row.name);
		return false;
	}
	if (hard) {
		if (to > now.rlim_max && ::geteuid() != 0) {
			report_zsh(who, "can't raise hard limits");
			return false;
		}
		now.rlim_max = to;
		if (to < now.rlim_cur)
			now.rlim_cur = to;
	} else {
		if (to > now.rlim_max) {
			report_zsh(who, "limit exceeds hard limit");
			return false;
		}
		now.rlim_cur = to;
	}
	if (::setrlimit(row.resource, &now) == 0)
		return true;
	report_zsh_errno(who, errno, row.name);
	return false;
}

} // namespace

builtin_result builtin_limit(shell_state& state, char** argv) {
	const char* const who = argv[0];
	const bool lifts = who[0] == 'u';
	bool hard = false;
	bool own = false;  // -s: the shell's own limits, which they all are
	char** at = argv + 1;
	for (; *at != nullptr && (*at)[0] == '-' && (*at)[1] != '\0'; ++at) {
		if (std::strcmp(*at, "--") == 0) {
			++at;
			break;
		}
		for (const char* c = *at + 1; *c != '\0'; ++c) {
			if (*c == 'h') {
				hard = true;
			} else if (*c == 's') {
				own = true;
			} else {
				report_zsh(who, "bad option: -%c", *c);
				return kFailed;
			}
		}
	}
	int status = 0;
	if (lifts) {
		const auto lift = [&](const resource_row& row) {
			struct ::rlimit now{};
			if (::getrlimit(row.resource, &now) == 0 &&
			    !change(who, row, hard, hard ? RLIM_INFINITY : now.rlim_max))
				status = 1;
		};
		if (*at == nullptr)
			for (const resource_row& row : kResources)
				lift(row);
		for (; *at != nullptr; ++at) {
			if (const resource_row* const row = find_resource(who, *at))
				lift(*row);
			else
				status = 1;
		}
		return status == 0 ? builtin_result{0} : kFailed;
	}
	output_sink out{state.captured_output()};
	if (*at == nullptr && !own)
		for (const resource_row& row : kResources)
			(void)show(row, hard, out);
	for (; *at != nullptr; ++at) {
		const resource_row* const row = find_resource(who, *at);
		if (row == nullptr)
			return kFailed;
		if (at[1] == nullptr) {
			(void)show(*row, hard, out);
			break;
		}
		rlim_t to = 0;
		if (!read_amount(who, *row, *++at, to) || !change(who, *row, hard, to))
			return kFailed;
	}
	return {0};
}

} // namespace lesh::runtime
