// `path` (#502): the entries of $PATH, and paths taken apart, with no process.
//
//   path prepend DIR...   put DIRs at the front of $PATH, in the order given
//   path append DIR...    put those that are not in it at the end
//   path remove DIR...    take every entry equal to one of them out
//   path has DIR          status 0 when it is an entry
//
// These four take `-v NAME` for another list with colons. An entry is text: `/a`
// and `/a/` are two. They write through the normal assignment, and only when the
// list changes. The rest is fish 4's `path`: basename, dirname, extension,
// change-extension, normalize, resolve, filter, is, mtime, sort.
//
// WHERE IT DIFFERS FROM FISH, on purpose:
//   - fish reads standard input when it is redirected for this very command, and
//     refuses operands then. A builtin here cannot see that, and `while read x; do
//     path basename "$x"; done <list` has to work: operands win, and with none the
//     input is read unless it is a terminal.
//   - `path extension a.b/` is `.b` and `path change-extension c a.b/` is `a.c`.
//     fish 4.9 counts the slashes from the wrong end and answers `b/` and `a..c`.
//   - a wrong use says one line, in lesh's words. The status is fish's 2, since 1
//     is an answer here.
//
//   - `basename`, `dirname` and `normalize` are 0 when there was a path, one that
//     is not empty. fish 4.9 is 1 when every path comes out as it went in, and
//     `set -e; n=$(path basename x)` would end a script on a right answer.
//
// STATUS of the others, as fish has it: 0 when there was an extension, when a path
// was there or passed. `normalize -q` prints no answer, so there it is fish's
// question: 0 when a path would change.

#include "runtime/builtins.h"
#include "runtime/diagnostic.h"
#include "runtime/modifiers.h"
#include "runtime/output_sink.h"
#include "runtime/shell_state.h"

#include "leshtl/merge_sort.h"
#include "leshtl/nul_terminated.h"
#include "leshtl/small_string.h"
#include "leshtl/stable_bytes.h"
#include "leshtl/string.h"
#include "leshtl/vector.h"
#include "substrate/args.h"
#include "substrate/grapheme.h"
#include "substrate/shell_name.h"
#include "substrate/unicode_ctype.h"

#include <algorithm>
#include <climits>
#include <csignal>
#include <cstring>
#include <ctime>
#include <sys/stat.h>
#include <unistd.h>

namespace lesh::runtime {

namespace {

// --- the words -----------------------------------------------------------------

constexpr std::string_view kTypes[] = {"file", "dir", "link", "block", "char", "fifo", "socket"};
constexpr std::string_view kPermissions[] = {"read", "write", "exec", "suid", "sgid", "user", "group"};
constexpr std::string_view kKeys[] = {"basename", "dirname", "path"};

// The bit of `word` in one of the lists above; 0 for none.
template <std::size_t N>
constexpr unsigned bit(const std::string_view (&words)[N], std::string_view word) noexcept {
	for (std::size_t i = 0; i < N; ++i)
		if (words[i] == word)
			return 1u << i;
	return 0;
}
constexpr unsigned type_bit(std::string_view word) noexcept { return bit(kTypes, word); }
constexpr unsigned permission_bit(std::string_view word) noexcept { return bit(kPermissions, word); }

// `-t dir,file`, given once or often: the bits, and the first word that is none.
struct word_set {
	unsigned (*bit_of)(std::string_view) noexcept;
	unsigned bits = 0;
	bool given = false;
	std::string_view unknown = {};
};

void add_words(void* into, std::string_view list) {
	word_set& set = *static_cast<word_set*>(into);
	set.given = true;
	for (std::size_t at = 0; at <= list.size();) {
		const std::size_t end = std::min(list.find(',', at), list.size());
		if (const std::string_view word = list.substr(at, end - at); !word.empty()) {
			const unsigned found = set.bit_of(word);
			set.bits |= found;
			if (found == 0 && set.unknown.empty())
				set.unknown = word;
		}
		at = end + 1;
	}
}

struct path_opts {
	std::string_view variable = "PATH";
	bool null_in = false, null_out = false, quiet = false;
	bool no_extension = false, relative = false, reverse = false, unique = false;
	bool invert = false, all = false;
	bool file = false, dir = false, link = false, read = false, write = false, exec = false;
	args::view_sink types{};
	args::view_sink permissions{};
	std::string_view key = "path";
};

using args::field;
using args::option;
constexpr option kNullIn = option{'z', "null-in", field<&path_opts::null_in>}
	.help("standard input is separated by NUL bytes");
constexpr option kNullOut = option{'Z', "null-out", field<&path_opts::null_out>}
	.help("end each path with a NUL byte");
constexpr option kQuiet = option{'q', "quiet", field<&path_opts::quiet>}
	.help("print nothing, only answer with the status");

constexpr auto kList = args::spec<path_opts>(
	option{'v', field<&path_opts::variable>, args::value("NAME")}
		.help("the variable to use instead of PATH"));
constexpr auto kText = args::spec<path_opts>(kNullIn, kNullOut, kQuiet);
constexpr auto kBasename = args::spec<path_opts>(kNullIn, kNullOut, kQuiet,
	option{'E', "no-extension", field<&path_opts::no_extension>}.help("without the extension"));
constexpr auto kMtime = args::spec<path_opts>(kNullIn, kNullOut, kQuiet,
	option{'R', "relative", field<&path_opts::relative>}.help("how many seconds ago"));
constexpr auto kSort = args::spec<path_opts>(kNullIn, kNullOut, kQuiet,
	option{'r', "reverse", field<&path_opts::reverse>}.help("the other way round"),
	option{'u', "unique", field<&path_opts::unique>}.help("the first of several equal ones only"),
	option{'k', "key", field<&path_opts::key>, args::value("PART")}
		.help("compare only the basename or the dirname"));
constexpr auto kFilter = args::spec<path_opts>(kNullIn, kNullOut, kQuiet,
	option{'v', "invert", field<&path_opts::invert>}.help("the paths that do not match"),
	option{'\0', "all", field<&path_opts::all>}.help("only answer whether every path matches"),
	option{'t', "type", field<&path_opts::types>, args::value("TYPE")}.help("of one of these types"),
	option{'p', "perm", field<&path_opts::permissions>, args::value("PERMISSION")}
		.help("with all of these permissions"),
	option{'f', field<&path_opts::file>}.help("files"),
	option{'d', field<&path_opts::dir>}.help("folders"),
	option{'l', field<&path_opts::link>}.help("symbolic links"),
	option{'r', field<&path_opts::read>}.help("paths you may read"),
	option{'w', field<&path_opts::write>}.help("paths you may write"),
	option{'x', field<&path_opts::exec>}.help("paths you may execute, or enter"));

// --- one call's words -------------------------------------------------------------

struct words_of_call {
	path_opts opts;
	word_set types{&type_bit};
	word_set permissions{&permission_bit};
	args::error error{};
	char** operands = nullptr;
	// The operands when options stood between them; `operands` points into it.
	tl::vector<char*> gathered;

	words_of_call(const path_command& self, char** argv) {
		opts.types = {&add_words, &types};
		opts.permissions = {&add_words, &permissions};
		// Options may follow operands, as in fish, up to a `--`. Each round
		// parses from the operand the last one stopped at.
		for (char** from = argv;;) {
			const args::scan_result r = args::detail::parse_core(self.options, nullptr, from, &opts);
			error = r.err;
			if (error)
				return;
			char** const rest = r.rest;
			const bool ended = rest > from + 1 && std::strcmp(rest[-1], "--") == 0;
			char** next = rest;
			if (!ended && *rest != nullptr)
				for (next = rest + 1; *next != nullptr && ((*next)[0] != '-' || (*next)[1] == '\0');)
					++next;
			if (ended || *next == nullptr) {
				if (gathered.empty()) {
					operands = rest;
					return;
				}
				for (char** at = rest; *at != nullptr; ++at)
					gathered.push_back(*at);
				gathered.push_back(nullptr);
				operands = gathered.data();
				return;
			}
			gathered.insert(gathered.end(), rest, next);
			from = next - 1;
		}
	}
	words_of_call(const words_of_call&) = delete;
	words_of_call& operator=(const words_of_call&) = delete;
};

// `path basename`, the name in front of a complaint.
struct full_name {
	tl::small_string text{"path "};
	explicit full_name(const path_command& self) { text.append(self.name); }
};

[[gnu::cold]] builtin_result refuse(const path_command& self, std::string_view word, const char* why) {
	report("path %.*s: %.*s%s%s", static_cast<int>(self.name.size()), self.name.data(),
	       static_cast<int>(word.size()), word.data(), word.empty() ? "" : ": ", why);
	return {2};
}

// Whether the words are wrong, having said so.
bool refused(const path_command& self, const words_of_call& call, builtin_result& out) {
	if (call.error) [[unlikely]] {
		(void)report_option_error(full_name{self}.text, call.error);
		out = {2};
	} else if (!call.types.unknown.empty()) [[unlikely]] {
		out = refuse(self, call.types.unknown, "no such type");
	} else if (!call.permissions.unknown.empty()) [[unlikely]] {
		out = refuse(self, call.permissions.unknown, "no such permission");
	} else {
		return false;
	}
	return true;
}

// --- the list in $PATH -------------------------------------------------------------

template <class Visit>
void each_entry(std::string_view list, Visit&& visit) {
	// An empty value is a list of nothing. `:` is two empty entries.
	if (list.empty())
		return;
	for (std::size_t at = 0; at <= list.size();) {
		const std::size_t end = std::min(list.find(':', at), list.size());
		visit(list.substr(at, end - at));
		at = end + 1;
	}
}

struct new_list {
	tl::string text;
	bool any = false;
	void add(std::string_view entry) {
		if (any)
			text.push_back(':');
		text.append(entry);
		any = true;
	}
};

builtin_result run_list(shell_state& state, const path_command& self, char** argv) {
	const words_of_call call{self, argv};
	builtin_result out;
	if (refused(self, call, out))
		return out;
	const std::string_view name = call.opts.variable;
	if (!shell_name::is(name))
		return refuse(self, name, "not a variable name");
	if (state.is_array(name) || state.is_hash(name))
		return refuse(self, name, "an array, not a list with colons");
	char* const* const operands = call.operands;
	const bool asks = self.effect == path_effect::none;
	if (operands[0] == nullptr)
		return refuse(self, {}, "missing folder");
	if (asks && operands[1] != nullptr)
		return refuse(self, {}, "too many operands");
	const bool adds = self.name != "remove" && !asks;

	tl::stable_bytes made;
	tl::vector<std::string_view> dirs;
	const auto among = [&dirs](std::string_view entry) {
		return std::find(dirs.begin(), dirs.end(), entry) != dirs.end();
	};
	for (char* const* at = operands; *at != nullptr; ++at) {
		std::string_view dir{*at};
		std::string_view home;
		if (dir.starts_with('~') && (dir.size() == 1 || dir[1] == '/') && state.lookup("HOME", home)) {
			tl::string whole{home};
			whole.append(dir.substr(1));
			dir = made.keep(whole);
		}
		if (adds && dir.empty())
			return refuse(self, {}, "an empty name is no folder");
		if (adds && dir.find(':') != std::string_view::npos)
			return refuse(self, dir, "a colon cannot be in an entry");
		if (!among(dir))
			dirs.push_back(dir);
	}

	std::string_view old;
	(void)state.lookup(name, old);
	if (asks) {
		bool found = false;
		each_entry(old, [&](std::string_view entry) { found = found || entry == dirs[0]; });
		return {found ? 0 : 1};
	}
	new_list list;
	list.text.reserve(old.size() + 64);
	if (self.name == "append") {
		each_entry(old, [&](std::string_view entry) {
			list.add(entry);
			if (const auto held = std::find(dirs.begin(), dirs.end(), entry); held != dirs.end())
				dirs.erase(held);
		});
		for (const std::string_view dir : dirs)
			list.add(dir);
	} else {
		if (adds)
			for (const std::string_view dir : dirs)
				list.add(dir);
		each_entry(old, [&](std::string_view entry) {
			if (!among(entry))
				list.add(entry);
		});
	}
	// One empty entry, the current folder, is written `:`: an empty value is none.
	if (list.any && list.text.empty())
		list.text.push_back(':');
	if (list.text.view() == old)
		return {0};
	if (!state.set(name, list.text)) {
		shell_state::report_readonly("path", name);
		return {1};
	}
	return {0};
}

// --- where the paths come from, and where they go ---------------------------------

// The operands, or standard input, one path a line. A NUL in the first PATH_MAX
// bytes makes NUL the separator, so `find -print0 | path ...` needs no -z.
class input {
public:
	input(shell_state& state, char* const* operands, bool null)
		: _state(state), _operand(operands), _reads(*operands == nullptr && ::isatty(STDIN_FILENO) == 0),
		  _separator(null ? '\0' : '\n'), _decided(null) {}

	// The next path, which stays until the call after this one.
	bool next(std::string_view& path) {
		if (*_operand != nullptr) [[likely]] {
			path = *_operand++;
			return true;
		}
		return _reads && next_read(path);
	}
	[[nodiscard]] bool reads() const noexcept { return _reads; }
	// Where a signal ended the reading, the status that goes with it; or `status`.
	[[nodiscard]] builtin_result ended(int status) const noexcept {
		return {_over == byte_read::interrupted ? 128 + SIGINT
		        : _over == byte_read::left      ? _state.last_status()
		                                        : status};
	}

private:
	bool next_read(std::string_view& path) {
		for (std::size_t from = _at;;) {
			if (_decided || !_text.empty()) {
				const std::string_view held{_text.data() + from, _text.size() - from};
				if (const std::size_t end = held.find(_separator); end != std::string_view::npos) {
					path = {_text.data() + _at, from + end - _at};
					_at = from + end + 1;
					_decided = true;
					return true;
				}
			}
			if (_done) {
				path = {_text.data() + _at, _text.size() - _at};
				_at = _text.size();
				return !path.empty();
			}
			// What was handed out goes, and the rest starts at the front.
			_text.assign(_text.view().substr(_at));
			_at = 0;
			from = _text.size();
			char block[16384];
			ssize_t got = 0;
			_over = read_some(_state, STDIN_FILENO, block, sizeof block, got);
			if (_over != byte_read::byte) {
				_text.clear();
				_done = true;
				return false;
			}
			if (got <= 0) {
				_done = true;
				continue;
			}
			_text.append({block, static_cast<std::size_t>(got)});
			if (!_decided && from < PATH_MAX &&
			    _text.view().substr(0, PATH_MAX).find('\0') != std::string_view::npos) {
				_separator = '\0';
				_decided = true;
				from = 0;
			}
		}
	}

	shell_state& _state;
	char* const* _operand;
	bool _reads;
	char _separator;
	bool _decided;
	bool _done = false;
	byte_read _over = byte_read::byte;
	std::size_t _at = 0;
	tl::string _text;
};

class output {
public:
	output(shell_state& state, const path_opts& opts)
		: _sink{state.captured_output()}, _quiet(opts.quiet), _end(opts.null_out ? '\0' : '\n') {}
	void path(std::string_view text) {
		if (_quiet)
			return;
		_sink.put(text);
		_sink.put(_end);
	}

private:
	output_sink _sink;
	bool _quiet;
	char _end;
};

// --- paths as text -----------------------------------------------------------------

[[nodiscard]] bool only_slashes(std::string_view path) noexcept {
	return !path.empty() && path.find_first_not_of('/') == std::string_view::npos;
}

// `:t` and `:h` (#372), which answer the root otherwise. fish keeps `//` as it is
// and makes one slash of any other root.
[[nodiscard]] std::string_view basename_of(std::string_view path) noexcept {
	return only_slashes(path) ? path.substr(0, 1) : modifier::tail(path, 0);
}
[[nodiscard]] std::string_view dirname_of(std::string_view path) noexcept {
	const std::string_view head = path == "//" ? path : modifier::head(path, 0);
	return head == "//" && path != "//" ? head.substr(1) : head;
}

// The last name's extension with its dot, a view into `path`; empty for none: a
// dot at the start of the name begins no extension.
[[nodiscard]] std::string_view extension_of(std::string_view path) noexcept {
	const std::string_view name = basename_of(path);
	const std::size_t dot = name.rfind('.');
	return dot == std::string_view::npos || dot == 0 || name == ".." ? std::string_view{}
	                                                                : name.substr(dot);
}

// Without `.`, `//` and the `..` that a name before it answers.
void normalize(std::string_view path, tl::string& out) {
	out.clear();
	const bool rooted = path.starts_with('/');
	if (rooted)
		out.push_back('/');
	const std::size_t root = out.size();
	for (std::size_t at = 0; at < path.size();) {
		const std::size_t end = std::min(path.find('/', at), path.size());
		const std::string_view part = path.substr(at, end - at);
		at = end + 1;
		if (part.empty() || part == ".")
			continue;
		if (part == "..") {
			const std::string_view so_far = out.view().substr(root);
			const std::size_t slash = so_far.rfind('/');
			const std::string_view last = so_far.substr(slash == std::string_view::npos ? 0 : slash + 1);
			if (!last.empty() && last != "..") {
				out.resize(slash == std::string_view::npos ? root : root + slash);
				continue;
			}
			if (rooted)
				continue;
		}
		if (out.size() > root)
			out.push_back('/');
		out.append(part);
	}
	if (out.empty())
		out.push_back('.');
}

using transform = std::string_view (*)(std::string_view path, const path_opts& opts, tl::string& room);

std::string_view to_basename(std::string_view path, const path_opts& opts, tl::string&) {
	const std::string_view name = basename_of(path);
	return opts.no_extension ? name.substr(0, name.size() - extension_of(path).size()) : name;
}
std::string_view to_dirname(std::string_view path, const path_opts&, tl::string&) {
	return dirname_of(path);
}
std::string_view to_normal(std::string_view path, const path_opts&, tl::string& room) {
	normalize(path, room);
	if (room[0] == '-') {  // an option to the command that gets it
		const tl::string plain{room};
		room.assign("./");
		room.append(plain);
	}
	return room;
}

template <transform How>
builtin_result run_transform(shell_state& state, const path_command& self, char** argv) {
	const words_of_call call{self, argv};
	builtin_result refusal;
	if (refused(self, call, refusal))
		return refusal;
	input in{state, call.operands, call.opts.null_in};
	output out{state, call.opts};
	tl::string room;
	int status = 1;
	for (std::string_view path; in.next(path);) {
		if (path.empty())
			continue;
		const std::string_view made = How(path, call.opts, room);
		if (!call.opts.quiet || How != &to_normal || made != path) {
			status = 0;
			if (call.opts.quiet)
				break;
		}
		out.path(made);
	}
	return in.ended(status);
}

builtin_result run_extension(shell_state& state, const path_command& self, char** argv) {
	const words_of_call call{self, argv};
	builtin_result refusal;
	if (refused(self, call, refusal))
		return refusal;
	input in{state, call.operands, call.opts.null_in};
	output out{state, call.opts};
	int status = 1;
	for (std::string_view path; in.next(path);) {
		const std::string_view found = extension_of(path);
		out.path(found);
		if (!found.empty()) {
			status = 0;
			if (call.opts.quiet)
				break;
		}
	}
	return in.ended(status);
}

builtin_result run_change_extension(shell_state& state, const path_command& self, char** argv) {
	const words_of_call call{self, argv};
	builtin_result refusal;
	if (refused(self, call, refusal))
		return refusal;
	if (call.operands[0] == nullptr)
		return refuse(self, {}, "missing extension");
	const std::string_view extension{call.operands[0]};
	input in{state, call.operands + 1, call.opts.null_in};
	output out{state, call.opts};
	tl::string made;
	int status = 1;
	for (std::string_view path; in.next(path);) {
		status = 0;
		if (call.opts.quiet)
			break;
		const std::string_view old = extension_of(path);
		made.assign(old.empty() ? path : path.substr(0, static_cast<std::size_t>(old.data() - path.data())));
		if (!extension.empty() && extension[0] != '.')
			made.push_back('.');
		made.append(extension);
		out.path(made);
	}
	return in.ended(status);
}

// --- paths as files ----------------------------------------------------------------

// A path with a NUL in it, which only standard input can bring, names no file.
[[nodiscard]] bool names_a_file(std::string_view path) noexcept {
	return !path.empty() && path.find('\0') == std::string_view::npos;
}

builtin_result run_resolve(shell_state& state, const path_command& self, char** argv) {
	const words_of_call call{self, argv};
	builtin_result refusal;
	if (refused(self, call, refusal))
		return refusal;
	input in{state, call.operands, call.opts.null_in};
	output out{state, call.opts};
	tl::string whole;
	tl::string made;
	char resolved[PATH_MAX];
	int status = 1;
	for (std::string_view path; in.next(path);) {
		if (!names_a_file(path))
			continue;
		status = 0;
		if (call.opts.quiet)
			break;
		whole.clear();
		if (!path.starts_with('/')) {
			whole.append(state.logical_working_directory());
			whole.push_back('/');
		}
		whole.append(path);
		// `..` is the file system's as far as the path exists, and text after it.
		const modifier::resolved_path parts = modifier::resolve_prefix(whole, resolved);
		made.assign(parts.done);
		made.append(parts.rest);
		normalize(made, whole);
		out.path(whole);
	}
	return in.ended(status);
}

struct file_check {
	bool asks_type = false, asks_permission = false;
	unsigned types = 0, permissions = 0;

	explicit file_check(const words_of_call& call) {
		const path_opts& o = call.opts;
		types = call.types.bits | (o.file ? type_bit("file") : 0) | (o.dir ? type_bit("dir") : 0) |
		        (o.link ? type_bit("link") : 0);
		permissions = call.permissions.bits | (o.read ? permission_bit("read") : 0) |
		              (o.write ? permission_bit("write") : 0) |
		              (o.exec ? permission_bit("exec") : 0);
		asks_type = call.types.given || types != 0;
		asks_permission = call.permissions.given || permissions != 0;
	}

	// One of the types, and all of the permissions. A link is what it leads to, and
	// a link as well.
	[[nodiscard]] bool passes(const char* path) const noexcept {
		if (!asks_type && !asks_permission)
			return ::access(path, F_OK) == 0;
		constexpr unsigned kOwnership = permission_bit("suid") | permission_bit("sgid") |
		                                permission_bit("user") | permission_bit("group");
		struct stat info {};
		if ((asks_type || (permissions & kOwnership) != 0) && ::stat(path, &info) != 0)
			return false;
		if (asks_type && (types & type_of(info.st_mode)) == 0) {
			struct stat link {};
			if ((types & type_bit("link")) == 0 || ::lstat(path, &link) != 0 || !S_ISLNK(link.st_mode))
				return false;
		}
		if (!asks_permission)
			return true;
		const auto wants = [this](std::string_view word) {
			return (permissions & permission_bit(word)) != 0;
		};
		return ::access(path, (wants("read") ? R_OK : 0) | (wants("write") ? W_OK : 0) |
		                          (wants("exec") ? X_OK : 0)) == 0 &&
		       (!wants("suid") || (info.st_mode & S_ISUID) != 0) &&
		       (!wants("sgid") || (info.st_mode & S_ISGID) != 0) &&
		       (!wants("user") || info.st_uid == ::geteuid()) &&
		       (!wants("group") || info.st_gid == ::getegid());
	}

	[[nodiscard]] static unsigned type_of(mode_t mode) noexcept {
		return S_ISREG(mode)    ? type_bit("file")
		       : S_ISDIR(mode)  ? type_bit("dir")
		       : S_ISBLK(mode)  ? type_bit("block")
		       : S_ISCHR(mode)  ? type_bit("char")
		       : S_ISFIFO(mode) ? type_bit("fifo")
		       : S_ISSOCK(mode) ? type_bit("socket")
		                        : 0;
	}
};

builtin_result run_filter(shell_state& state, const path_command& self, char** argv) {
	words_of_call call{self, argv};
	builtin_result refusal;
	if (refused(self, call, refusal))
		return refusal;
	if (self.name == "is")
		call.opts.quiet = true;
	const file_check check{call};
	input in{state, call.operands, call.opts.null_in};
	output out{state, call.opts};
	int status = 1;
	for (std::string_view path; in.next(path);) {
		const bool passes =
			(names_a_file(path) && check.passes(tl::nul_terminated{path}.c_str())) != call.opts.invert;
		if (call.opts.all) {
			status = passes ? 0 : 1;
			if (!passes)
				break;
			continue;
		}
		if (!passes)
			continue;
		status = 0;
		if (call.opts.quiet)
			break;
		if (path.starts_with('-')) {  // an option to the command that gets it
			tl::string made{"./"};
			made.append(path);
			out.path(made);
		} else {
			out.path(path);
		}
	}
	return in.ended(status);
}

builtin_result run_mtime(shell_state& state, const path_command& self, char** argv) {
	const words_of_call call{self, argv};
	builtin_result refusal;
	if (refused(self, call, refusal))
		return refusal;
	const std::time_t now = call.opts.relative ? std::time(nullptr) : 0;
	input in{state, call.operands, call.opts.null_in};
	output out{state, call.opts};
	int status = 1;
	for (std::string_view path; in.next(path);) {
		struct stat info {};
		if (!names_a_file(path) || ::stat(tl::nul_terminated{path}.c_str(), &info) != 0)
			continue;
		status = 0;
		if (call.opts.quiet)
			break;
		char text[24];
		const int n = std::snprintf(text, sizeof text, "%lld",
		                            static_cast<long long>(call.opts.relative ? now - info.st_mtime
		                                                                      : info.st_mtime));
		out.path({text, static_cast<std::size_t>(n)});
	}
	return in.ended(status);
}

// --- sort ----------------------------------------------------------------------------

constexpr bool is_digit(char c) noexcept { return c >= '0' && c <= '9'; }

// Two numbers at `a` and `b`, by value, both moved past theirs and the blanks
// after it.
int compare_numbers(std::string_view text_a, std::size_t& a, std::string_view text_b, std::size_t& b) {
	const auto digit_at = [](std::string_view text, std::size_t at) {
		return at < text.size() && is_digit(text[at]);
	};
	const auto skip_blanks = [](std::string_view text, std::size_t& at) {
		for (grapheme::decoded d; at < text.size(); at += d.length) {
			d = grapheme::decode(text, at);
			if (!d.valid || !(unicode::in_class(unicode::posix_class::space, d.cp) || d.cp == 0x85))
				return;
		}
	};
	while (a < text_a.size() && text_a[a] == '0')
		++a;
	while (b < text_b.size() && text_b[b] == '0')
		++b;
	int order = 0;
	for (; digit_at(text_a, a) && digit_at(text_b, b); ++a, ++b)
		if (order == 0)
			order = text_a[a] - text_b[b];
	if (digit_at(text_a, a))
		order = 1;
	else if (digit_at(text_b, b))
		order = -1;
	skip_blanks(text_a, a);
	skip_blanks(text_b, b);
	return order;
}

// fish's order of globs: numbers by value, letters without their case, and the
// bytes where that says equal.
int compare_paths(std::string_view a, std::string_view b) {
	std::size_t i = 0;
	std::size_t k = 0;
	while (i < a.size() && k < b.size()) {
		if (is_digit(a[i]) && is_digit(b[k])) {
			if (const int order = compare_numbers(a, i, b, k); order != 0)
				return order;
			continue;
		}
		const grapheme::decoded x = grapheme::decode(a, i);
		const grapheme::decoded y = grapheme::decode(b, k);
		// A byte that is no character: where fish puts it, in the private use area.
		const auto point = [](std::string_view text, std::size_t at, const grapheme::decoded& d) {
			return d.valid ? unicode::to_lower(d.cp)
			               : char32_t{0xF600} + static_cast<unsigned char>(text[at]);
		};
		const char32_t p = point(a, i, x);
		const char32_t q = point(b, k, y);
		if (p != q)
			return p < q ? -1 : 1;
		i += x.valid ? x.length : 1;
		k += y.valid ? y.length : 1;
	}
	if (i < a.size() || k < b.size())
		return i < a.size() ? 1 : -1;
	return a.compare(b);
}

builtin_result run_sort(shell_state& state, const path_command& self, char** argv) {
	const words_of_call call{self, argv};
	builtin_result refusal;
	if (refused(self, call, refusal))
		return refusal;
	const std::string_view key = call.opts.key;
	if (bit(kKeys, key) == 0)
		return refuse(self, key, "no such part (basename, dirname or path)");
	struct item {
		std::string_view path;
		std::string_view key;
	};
	tl::vector<item> items;
	tl::stable_bytes kept;
	input in{state, call.operands, call.opts.null_in};
	for (std::string_view path; in.next(path);) {
		if (in.reads())
			path = kept.keep(path);
		items.push_back({path, key == "basename"  ? path.empty() ? "." : basename_of(path)
		                       : key == "dirname" ? dirname_of(path)
		                                          : path});
	}
	if (const builtin_result over = in.ended(0); over.status != 0)
		return over;
	const int direction = call.opts.reverse ? -1 : 1;
	tl::vector<item> spare(items.size());
	tl::merge_sort(items.data(), items.size(), spare.data(), [direction](const item& a, const item& b) {
		const int order = compare_paths(a.key, b.key);
		return order == 0 ? 0 : (order < 0) == (direction > 0) ? -1 : 1;
	});
	output out{state, call.opts};
	const item* before = nullptr;
	for (const item& one : items) {
		if (!call.opts.unique || before == nullptr || before->key != one.key)
			out.path(one.path);
		before = &one;
	}
	return {0};
}

// --- the subcommands -----------------------------------------------------------------

constexpr path_command kCommands[] = {
	{"prepend", "put folders at the front of $PATH", "DIR", kList.view(), &run_list, path_effect::assigns},
	{"append", "put folders at the end of $PATH", "DIR", kList.view(), &run_list, path_effect::assigns},
	{"remove", "take folders out of $PATH", "DIR", kList.view(), &run_list, path_effect::assigns},
	{"has", "is a folder in $PATH?", "DIR", kList.view(), &run_list, path_effect::none},
	{"basename", "the last part of a path", "PATH", kBasename.view(), &run_transform<&to_basename>,
	 path_effect::none},
	{"dirname", "a path without its last part", "PATH", kText.view(), &run_transform<&to_dirname>,
	 path_effect::none},
	{"extension", "the extension, with its dot", "PATH", kText.view(), &run_extension, path_effect::none},
	{"change-extension", "give paths another extension", "EXTENSION", kText.view(),
	 &run_change_extension, path_effect::none},
	{"normalize", "take //, . and .. out of paths, as text", "PATH", kText.view(),
	 &run_transform<&to_normal>, path_effect::none},
	{"resolve", "absolute paths without symbolic links", "PATH", kText.view(), &run_resolve,
	 path_effect::asks_files},
	{"filter", "print the paths that exist and match", "PATH", kFilter.view(), &run_filter,
	 path_effect::asks_files},
	{"is", "does one of the paths exist and match?", "PATH", kFilter.view(), &run_filter,
	 path_effect::asks_files},
	{"mtime", "when files were changed, in seconds", "PATH", kMtime.view(), &run_mtime,
	 path_effect::asks_files},
	{"sort", "sort paths, numbers by their value", "PATH", kSort.view(), &run_sort, path_effect::none},
};

const path_command* command_named(std::string_view name) noexcept {
	for (const path_command& one : kCommands)
		if (one.name == name)
			return &one;
	return nullptr;
}

} // namespace

std::span<const path_command> path_commands() noexcept { return kCommands; }

std::span<const std::string_view> path_option_words(std::string_view option) noexcept {
	if (option == "type")
		return kTypes;
	if (option == "perm")
		return kPermissions;
	if (option == "key")
		return kKeys;
	return {};
}

path_effect path_effect_of(char* const* argv) {
	const path_command* const found = argv[1] == nullptr ? nullptr : command_named(argv[1]);
	if (found == nullptr)
		return path_effect::none;  // a complaint
	if (found->run == &run_list)
		return found->effect;
	const words_of_call call{*found, const_cast<char**>(argv) + 1};
	if (call.error)
		return path_effect::none;
	const char* const first =
		call.operands[0] != nullptr && found->run == &run_change_extension ? call.operands[1]
		                                                                  : call.operands[0];
	return first == nullptr ? path_effect::reads_input : found->effect;
}

builtin_result builtin_path(shell_state& state, char** argv) {
	if (argv[1] == nullptr) {
		report("path: missing subcommand (prepend, append, remove, has, basename, dirname, extension, "
		       "change-extension, normalize, resolve, filter, is, mtime or sort)");
		return {2};
	}
	if (const path_command* const found = command_named(argv[1]))
		return found->run(state, *found, argv + 1);
	report("path: %s: no such subcommand", argv[1]);
	return {2};
}

} // namespace lesh::runtime
