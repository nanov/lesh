// zsh/stat's `zstat`, and `stat` for the same (#347).

#include "leshtl/decimal.h"
#include "runtime/builtins.h"
#include "runtime/diagnostic.h"
#include "runtime/output_sink.h"
#include "runtime/prompt_escapes.h"
#include "runtime/shell_state.h"
#include "substrate/numeric.h"

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdlib>
#include <ctime>
#include <grp.h>
#include <pwd.h>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>

namespace lesh::runtime {

namespace {

enum field : std::uint8_t {
	device, inode, mode, nlink, uid, gid, rdev, size, atime, mtime, ctime, blksize, blocks, link, all
};
constexpr std::string_view kFields[] = {"device", "inode",   "mode",   "nlink", "uid",
                                        "gid",    "rdev",    "size",   "atime", "mtime",
                                        "ctime",  "blksize", "blocks", "link"};

// The access, modification or change time, by field.
timespec time_of(const struct stat& s, int f) noexcept {
#if defined(__APPLE__)
	return f == atime ? s.st_atimespec : f == mtime ? s.st_mtimespec : s.st_ctimespec;
#else
	return f == atime ? s.st_atim : f == mtime ? s.st_mtim : s.st_ctim;
#endif
}

struct stat_options {
	bool gmt = false, names = false, no_names = false, octal = false, list = false;
	bool of_link = false, types = false, no_types = false, raw = false, strings = false;
	const char* array = nullptr;
	const char* hash = nullptr;
	const char* descriptor = nullptr;
	const char* format = nullptr;
	int element = all;
};

class file_status {
public:
	file_status(shell_state& state, std::string_view who) noexcept : _state(state), _who(who) {}

	builtin_result run(char** at) {
		if (!options(at))
			return {1};
		if (_o.list)
			return list();
		std::size_t files = 0;
		while (at[files] != nullptr)
			++files;
		if (_o.descriptor != nullptr && files != 0)
			return refuse("no files allowed with -f");
		if (_o.descriptor == nullptr && files == 0)
			return refuse("no files given");
		if (_o.array != nullptr && _o.hash != nullptr)
			return refuse("both array and hash requested");
		if (_o.hash != nullptr && files > 1)
			return refuse("only one file allowed with -H");

		const bool stored = _o.array != nullptr || _o.hash != nullptr;
		_names = !_o.no_names && (_o.names || (!stored && files > 1));
		_types = !_o.no_types && (_o.types || (!stored && _o.element == all));
		int status = 0;
		tl::vector<tl::small_string> values;  // -A's elements, or -H's keys and values
		tl::string text;
		for (std::size_t i = 0; i < std::max<std::size_t>(files, 1); ++i) {
			struct stat found {};
			const char* const file = files == 0 ? "" : at[i];
			if (!look(file, found)) {
				status = 1;
				if (stored)
					return {1};
			} else if (stored) {
				if (_names) {
					if (_o.hash != nullptr)
						values.emplace_back(std::string_view{"name"});
					values.emplace_back(std::string_view{file});
				}
				each([&](int f) {
					text.clear();
					put_field(found, file, f, text);
					if (_o.hash != nullptr)
						values.emplace_back(kFields[f]);
					values.emplace_back(text.view());
				});
			} else {
				show(found, file, i + 1 < files);
			}
		}
		if (_o.array != nullptr)
			return give_array(_state, _o.array, values);
		return _o.hash != nullptr ? give_hash(_state, _o.hash, values) : builtin_result{status};
	}

private:
	builtin_result refuse(const char* text) const {
		report_zsh(_who, "%s", text);
		return {1};
	}

	template <class Do>
	void each(Do&& one) const {
		for (int f = 0; f < all; ++f)
			if (_o.element == all || _o.element == f)
				one(f);
	}

	bool options(char**& at) {
		bool ended = false;  // by `-`, which `--` is not
		for (bool open = true; *at != nullptr; ++at) {
			const char* c = *at;
			if (*c == '+' && !ended) {
				if (_o.element != all || _element_given)
					return true;
				if (!element(c + 1))
					return false;
				if (!open) {
					++at;
					return true;
				}
				continue;
			}
			if (!open || *c != '-')
				return true;
			++c;
			if (*c == '\0' || (*c == '-' && c[1] == '\0')) {
				open = false;
				ended = *c == '\0';
				continue;
			}
			for (; *c != '\0'; ++c) {
				bool* const flag = *c == 'g'   ? &_o.gmt
				                   : *c == 'n' ? &_o.names
				                   : *c == 'N' ? &_o.no_names
				                   : *c == 'o' ? &_o.octal
				                   : *c == 'l' ? &_o.list
				                   : *c == 'L' ? &_o.of_link
				                   : *c == 't' ? &_o.types
				                   : *c == 'T' ? &_o.no_types
				                   : *c == 'r' ? &_o.raw
				                   : *c == 's' ? &_o.strings
				                               : nullptr;
				if (flag != nullptr) {
					*flag = true;
					continue;
				}
				const char letter = *c;
				const char** const value = letter == 'A'   ? &_o.array
				                           : letter == 'H' ? &_o.hash
				                           : letter == 'F' ? &_o.format
				                           : letter == 'f' ? &_o.descriptor
				                                           : nullptr;
				if (value == nullptr) {
					report_zsh(_who, "bad option: -%c", letter);
					return false;
				}
				*value = c[1] != '\0' ? c + 1 : at[1] != nullptr ? *++at : nullptr;
				if (*value == nullptr) {
					report_zsh(_who, "%s", letter == 'F'   ? "missing time format"
					                       : letter == 'f' ? "missing file descriptor"
					                                       : "missing parameter name");
					return false;
				}
				break;
			}
		}
		return true;
	}

	bool element(std::string_view name) {
		_element_given = true;
		if (name.empty())
			return true;
		int found = all;
		for (int f = 0; f < all; ++f) {
			if (!kFields[f].starts_with(name))
				continue;
			if (found != all) {
				report_zsh(_who, "%s: ambiguous stat element", name.data());
				return false;
			}
			found = f;
		}
		if (found == all) {
			report_zsh(_who, "%s: no such stat element", name.data());
			return false;
		}
		_o.element = found;
		_o.of_link = _o.of_link || found == link;
		return true;
	}

	builtin_result list() {
		if (_o.array != nullptr) {
			tl::vector<tl::small_string> names;
			for (const std::string_view name : kFields)
				names.emplace_back(name);
			return give_array(_state, _o.array, names);
		}
		output_sink out{_state.captured_output()};
		for (int f = 0; f < all; ++f) {
			out.put(kFields[f]);
			out.put(f + 1 < all ? ' ' : '\n');
		}
		return {0};
	}

	bool look(const char* file, struct stat& found) const {
		int failed = 0;
		if (_o.descriptor != nullptr) {
			const numeric_result fd = parse_integer(_o.descriptor, numeric_site::module_descriptor);
			if (fd.status != numeric_parse::ok) {
				report_zsh(_who, "bad file descriptor");
				return false;
			}
			file = _o.descriptor;
			failed = ::fstat(static_cast<int>(fd.value), &found);
		} else {
			failed = _o.of_link ? ::lstat(file, &found) : ::stat(file, &found);
		}
		if (failed != 0)
			report_zsh_reason(_who, file, errno);
		return failed == 0;
	}

	void show(const struct stat& found, const char* file, bool more) {
		output_sink out{_state.captured_output()};
		const bool whole = _o.element == all;
		if (_names) {
			out.put(std::string_view{file});
			out.put(whole ? ":\n" : " ");
		}
		each([&](int f) {
			tl::string text;
			put_field(found, file, f, text, whole);
			out.put(text.view());
			out.put('\n');
		});
		if (whole && more)
			out.put('\n');
	}

	// `padded`: the listing of every field, its names in a column.
	void put_field(const struct stat& s, const char* file, int f, tl::string& out,
	               bool padded = false) {
		if (_types) {
			out.append(kFields[f]);
			for (std::size_t n = kFields[f].size(); padded && n < 7; ++n)
				out.push_back(' ');
			out.push_back(' ');
		}
		if (f == link) {
			if (!_o.of_link || !S_ISLNK(s.st_mode))
				return;
			char target[PATH_MAX];
			const ssize_t n = ::readlink(file, target, sizeof target);
			if (n > 0)
				out.append(std::string_view{target, static_cast<std::size_t>(n)});
			return;
		}
		const bool worded = f == mode || f == uid || f == gid || (f >= atime && f <= ctime);
		const bool strings = worded && (_o.strings || _o.gmt || _o.format != nullptr || _o.raw);
		if (!strings || _o.raw)
			put_raw(s, f, out);
		if (!strings)
			return;
		if (_o.raw)
			out.append(std::string_view{" ("});
		put_words(s, f, out);
		if (_o.raw)
			out.push_back(')');
	}

	void put_raw(const struct stat& s, int f, tl::string& out) const {
		if (f == mode && _o.octal) {
			char digits[16];
			out.append(std::string_view{
				digits, static_cast<std::size_t>(std::snprintf(digits, sizeof digits, "0%o",
				                                               static_cast<unsigned>(s.st_mode)))});
			return;
		}
		long long value = 0;
		switch (f) {
			case device: value = s.st_dev; break;
			case inode: value = static_cast<long long>(s.st_ino); break;
			case mode: value = s.st_mode; break;
			case nlink: value = static_cast<long long>(s.st_nlink); break;
			case uid: value = s.st_uid; break;
			case gid: value = s.st_gid; break;
			case rdev: value = s.st_rdev; break;
			case size: value = s.st_size; break;
			case atime:
			case mtime:
			case ctime: value = time_of(s, f).tv_sec; break;
			case blksize: value = s.st_blksize; break;
			case blocks: value = s.st_blocks; break;
			default: break;
		}
		out.append(tl::decimal{value});
	}

	void put_words(const struct stat& s, int f, tl::string& out) const {
		switch (f) {
			case mode: put_mode(s.st_mode, out); return;
			case uid:
				if (const passwd* const user = ::getpwuid(s.st_uid); user != nullptr)
					out.append(std::string_view{user->pw_name});
				else
					put_raw(s, f, out);
				return;
			case gid:
				if (const group* const one = ::getgrgid(s.st_gid); one != nullptr)
					out.append(std::string_view{one->gr_name});
				else
					put_raw(s, f, out);
				return;
			default: break;
		}
		const timespec when = time_of(s, f);
		std::tm tm{};
		if (_o.gmt) {
			::gmtime_r(&when.tv_sec, &tm);
		} else {
			use_shell_time_zone(_state);
			::localtime_r(&when.tv_sec, &tm);
		}
		put_time(_o.format != nullptr ? _o.format : "%a %b %e %k:%M:%S %Z %Y", tm, when.tv_nsec, out);
	}

	static void put_mode(mode_t m, tl::string& out) {
		out.push_back(S_ISBLK(m)    ? 'b'
		              : S_ISCHR(m)  ? 'c'
		              : S_ISDIR(m)  ? 'd'
		              : S_ISFIFO(m) ? 'p'
		              : S_ISLNK(m)  ? 'l'
		              : S_ISSOCK(m) ? 's'
		                            : '-');
		constexpr mode_t kSpecial[] = {S_ISUID, S_ISGID, S_ISVTX};
		for (int who = 0; who < 3; ++who) {
			const mode_t bits = m >> (6 - 3 * who);
			out.push_back((bits & 4) != 0 ? 'r' : '-');
			out.push_back((bits & 2) != 0 ? 'w' : '-');
			const bool runs = (bits & 1) != 0;
			if ((m & kSpecial[who]) != 0)
				out.push_back(who == 2 ? (runs ? 't' : 'T') : (runs ? 's' : 'S'));
			else
				out.push_back(runs ? 'x' : '-');
		}
	}

	shell_state& _state;
	std::string_view _who;
	stat_options _o;
	bool _element_given = false;
	bool _names = false;
	bool _types = false;
};

} // namespace

builtin_result builtin_zstat(shell_state& state, char** argv) {
	return file_status{state, argv[0]}.run(argv + 1);
}

} // namespace lesh::runtime
