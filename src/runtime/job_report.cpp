#include "runtime/job_report.h"

#include <cstdio>

namespace lesh {

namespace {

template <typename... Args>
void put(tl::string& out, const char* fmt, Args... args) {
	char buffer[64];
	const int n = std::snprintf(buffer, sizeof buffer, fmt, args...);
	if (n > 0)
		out.append(buffer, static_cast<size_t>(n) < sizeof buffer ? static_cast<size_t>(n)
		                                                            : sizeof buffer - 1);
}

// zsh's printhhmmss: hours and minutes only when they are not zero.
void put_hhmmss(tl::string& out, double secs) {
	const int mins = static_cast<int>(secs) / 60;
	const int hours = mins / 60;
	secs -= 60 * mins;
	if (hours != 0)
		put(out, "%d:%02d:%06.3f", hours, mins - 60 * hours, secs);
	else if (mins != 0)
		put(out, "%d:%06.3f", mins, secs);
	else
		put(out, "%.3f", secs);
}

double pick(char which, const time_report& r) {
	return which == 'E' ? r.elapsed : which == 'U' ? r.user : r.system;
}

} // namespace

void format_zsh_time(std::string_view format, const time_report& r, std::string_view job,
                     tl::string& out) {
	const double cpu = r.user + r.system;
	const int percent = r.elapsed > 0 ? static_cast<int>(100.0 * cpu / r.elapsed) : 0;
	// The integral counters are per second of CPU, as zsh divides them.
	const auto per_cpu = [cpu](int64_t v) -> long {
		return cpu > 0 ? static_cast<long>(static_cast<double>(v) / cpu) : 0;
	};
	for (size_t i = 0; i < format.size(); ++i) {
		const char c = format[i];
		if (c != '%') {
			out.push_back(c);
			continue;
		}
		if (++i == format.size())
			break;
		const char f = format[i];
		switch (f) {
			case 'E': case 'U': case 'S':
				put(out, "%4.2fs", pick(f, r));
				break;
			// `%mE` milliseconds, `%uE` microseconds, `%*E` hh:mm:ss.ttt; any
			// other letter after them is printed as written, and read again.
			case 'm': case 'u': case '*': {
				const char unit = i + 1 < format.size() ? format[i + 1] : '\0';
				if (unit != 'E' && unit != 'U' && unit != 'S') {
					out.push_back('%');
					out.push_back(f);
					break;
				}
				++i;
				if (f == 'm')
					put(out, "%0.fms", pick(unit, r) * 1000.0);
				else if (f == 'u')
					put(out, "%0.fus", pick(unit, r) * 1000000.0);
				else
					put_hhmmss(out, pick(unit, r));
				break;
			}
			case 'P': put(out, "%d%%", percent); break;
			case 'J': out.append(job); break;
			case 'W': put(out, "%lld", static_cast<long long>(r.swaps)); break;
			case 'X': put(out, "%ld", per_cpu(r.shared_text)); break;
			case 'D': put(out, "%ld", per_cpu(r.unshared)); break;
			case 'K': put(out, "%ld", per_cpu(r.shared_text + r.unshared)); break;
			case 'M': put(out, "%lld", static_cast<long long>(r.max_rss_kb)); break;
			case 'F': put(out, "%lld", static_cast<long long>(r.major_faults)); break;
			case 'R': put(out, "%lld", static_cast<long long>(r.minor_faults)); break;
			case 'I': put(out, "%lld", static_cast<long long>(r.inputs)); break;
			case 'O': put(out, "%lld", static_cast<long long>(r.outputs)); break;
			case 'r': put(out, "%lld", static_cast<long long>(r.received)); break;
			case 's': put(out, "%lld", static_cast<long long>(r.sent)); break;
			case 'k': put(out, "%lld", static_cast<long long>(r.signals)); break;
			case 'w': put(out, "%lld", static_cast<long long>(r.voluntary)); break;
			case 'c': put(out, "%lld", static_cast<long long>(r.involuntary)); break;
			case '%': out.push_back('%'); break;
			default:
				out.push_back('%');
				out.push_back(f);
				break;
		}
	}
	out.push_back('\n');
}

namespace {

// bash's timeval_to_secs: whole seconds and milliseconds, rounded.
void split_seconds(double value, long& secs, int& millis) {
	if (value < 0)
		value = 0;
	const long long micros = static_cast<long long>(value * 1000000.0);
	secs = static_cast<long>(micros / 1000000);
	const long long usec = micros % 1000000;
	millis = static_cast<int>(usec / 1000);
	if (usec % 1000 >= 500)
		++millis;
	if (millis >= 1000) {
		++secs;
		millis -= 1000;
	}
}

// bash's mkfmt: `prec` fraction digits, and with `lng` minutes and an `s`.
void put_bash_seconds(tl::string& out, int prec, bool lng, long secs, int millis) {
	if (lng) {
		put(out, "%ldm", secs / 60);
		secs %= 60;
	}
	put(out, "%ld", secs);
	if (prec > 0) {
		int frac = millis;
		for (int p = 3; p > prec; --p)
			frac /= 10;
		put(out, prec == 3 ? ".%03d" : prec == 2 ? ".%02d" : ".%d", frac);
	}
	if (lng)
		out.push_back('s');
}

} // namespace

bool format_bash_time(std::string_view format, const time_report& r, tl::string& out) {
	for (size_t i = 0; i < format.size(); ++i) {
		const char c = format[i];
		if (c != '%' || i + 1 == format.size()) {
			out.push_back(c);
			continue;
		}
		char f = format[++i];
		if (f == '%') {
			out.push_back('%');
			continue;
		}
		if (f == 'P') {
			const long cpu = r.elapsed > 0
			                     ? static_cast<long>((r.user + r.system) * 10000.0 / r.elapsed)
			                     : 0;
			put(out, "%ld.%02ld", cpu / 100, cpu % 100);
			continue;
		}
		int prec = 3;
		bool lng = false;
		if (f >= '0' && f <= '9') {
			prec = f - '0' > 3 ? 3 : f - '0';
			f = i + 1 < format.size() ? format[++i] : '\0';
		}
		if (f == 'l') {
			lng = true;
			f = i + 1 < format.size() ? format[++i] : '\0';
		}
		if (f != 'R' && f != 'U' && f != 'S') {
			out.clear();
			out.append("TIMEFORMAT: `");
			if (f != '\0')
				out.push_back(f);
			out.append("': invalid format character");
			return false;
		}
		long secs = 0;
		int millis = 0;
		split_seconds(f == 'R' ? r.elapsed : f == 'U' ? r.user : r.system, secs, millis);
		put_bash_seconds(out, prec, lng, secs, millis);
	}
	out.push_back('\n');
	return true;
}

} // namespace lesh
