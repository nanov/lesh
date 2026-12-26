#include "ui/cargo_names.h"

#include "ui/foreign_files.h"
#include "ui/slow_paths.h"

#include <algorithm>
#include <dirent.h>

namespace lesh::ui {
namespace {

using leshper::pager_kind;

// --- TOML, as much of it as a manifest needs ---------------------------------------
//
// Tables, dotted and quoted keys, strings, lists and inline tables over several lines.
// A string with a `\` in it is taken as it stands: no name has one.

struct key_path {
	static constexpr std::size_t k_most = 8;
	std::string_view parts[k_most];
	std::size_t count = 0;

	void push(std::string_view one) {
		if (count < k_most)
			parts[count++] = one;
	}
	[[nodiscard]] std::string_view operator[](std::size_t at) const noexcept {
		return at < count ? parts[at] : std::string_view{};
	}
};

[[nodiscard]] std::size_t skip_string(std::string_view text, std::size_t at) noexcept {
	const char quote = text[at];
	if (text.substr(at + 1, 2).find_first_not_of(quote) == std::string_view::npos && text.size() >= at + 3) {
		const std::size_t end = text.find(text.substr(at, 3), at + 3);
		return end == std::string_view::npos ? text.size() : end + 3;
	}
	for (++at; at < text.size() && text[at] != quote && text[at] != '\n'; ++at)
		if (text[at] == '\\' && quote == '"' && at + 1 < text.size())
			++at;
	return std::min(at + 1, text.size());
}

// Where the value at `at` ends: before a comma or a bracket that is not its own, or
// with the line.
[[nodiscard]] std::size_t skip_value(std::string_view text, std::size_t at) noexcept {
	std::size_t depth = 0;
	while (at < text.size()) {
		switch (text[at]) {
			case '"':
			case '\'': at = skip_string(text, at); continue;
			case '#': at = std::min(text.find('\n', at), text.size()); continue;
			case '[':
			case '{': ++depth; break;
			case ']':
			case '}':
				if (depth == 0)
					return at;
				--depth;
				break;
			case ',':
			case '\n':
				if (depth == 0)
					return at;
				break;
			default: break;
		}
		++at;
	}
	return at;
}

[[nodiscard]] std::size_t skip_space(std::string_view text, std::size_t at) noexcept {
	while (at < text.size()) {
		if (text[at] == '#')
			at = std::min(text.find('\n', at), text.size());
		else if (text[at] == ' ' || text[at] == '\t' || text[at] == '\n' || text[at] == '\r')
			++at;
		else
			break;
	}
	return at;
}

[[nodiscard]] std::size_t read_key(std::string_view text, std::size_t at, key_path& into) {
	const auto blanks = [&] {
		while (at < text.size() && (text[at] == ' ' || text[at] == '\t'))
			++at;
	};
	for (;;) {
		blanks();
		if (at < text.size() && (text[at] == '"' || text[at] == '\'')) {
			const std::size_t end = skip_string(text, at);
			into.push(text.substr(at + 1, end > at + 1 ? end - at - 2 : 0));
			at = end;
		} else {
			const std::size_t end = std::min(text.find_first_of(" \t\r\n.=]#", at), text.size());
			into.push(text.substr(at, end - at));
			at = end;
		}
		blanks();
		if (at >= text.size() || text[at] != '.')
			return at;
		++at;
	}
}

// The text of a string, or nothing for another value.
[[nodiscard]] std::string_view string_of(std::string_view value) noexcept {
	if (value.empty() || (value.front() != '"' && value.front() != '\''))
		return {};
	const std::size_t end = skip_string(value, 0);
	const std::size_t marks = end >= 6 && value[1] == value[0] && value[2] == value[0] ? 3 : 1;
	return end < 2 * marks ? std::string_view{} : value.substr(marks, end - 2 * marks);
}

template <typename Each>
void each_string(std::string_view list, Each&& each) {
	if (!list.starts_with('['))
		return;
	for (std::size_t at = skip_space(list, 1); at < list.size() && list[at] != ']';) {
		const std::size_t end = skip_value(list, at);
		if (const std::string_view one = string_of(list.substr(at, end - at)); !one.empty())
			each(one);
		if (end >= list.size() || list[end] == ']')
			break;
		at = skip_space(list, end + 1);
	}
}

// The members of `{ version = "1", optional = true }`.
template <typename Each>
void each_member(std::string_view table, Each&& each) {
	if (!table.starts_with('{'))
		return;
	for (std::size_t at = skip_space(table, 1); at < table.size() && table[at] != '}';) {
		key_path key;
		at = read_key(table, at, key);
		if (at >= table.size() || table[at] != '=')
			return;
		at = skip_space(table, at + 1);
		const std::size_t end = skip_value(table, at);
		each(key[0], table.substr(at, end - at));
		if (end >= table.size() || table[end] == '}')
			return;
		at = skip_space(table, end + 1);
	}
}

// `header(path, list)` for `[path]` and `[[path]]`, `entry(path, value)` for a key,
// with the path of its table in front.
template <typename Header, typename Entry>
void each_entry(std::string_view text, Header&& header, Entry&& entry) {
	key_path table;
	for (std::size_t at = 0; (at = skip_space(text, at)) < text.size();) {
		if (text[at] == '[') {
			const bool list = at + 1 < text.size() && text[at + 1] == '[';
			table = {};
			at = read_key(text, at + (list ? 2 : 1), table);
			header(table, list);
		} else {
			key_path key = table;
			at = read_key(text, at, key);
			if (at < text.size() && text[at] == '=') {
				at = std::min(text.find_first_not_of(" \t", at + 1), text.size());
				const std::size_t end = skip_value(text, at);
				entry(key, text.substr(at, end - at));
				at = end;
			}
		}
		at = std::min(text.find('\n', at), text.size());
	}
}

// --- where the word is -------------------------------------------------------------

constexpr std::string_view kPackageOptions = " -p --package --exclude ";
constexpr std::string_view kFeatureOptions = " -F --features ";

struct target_option {
	std::string_view name;
	cargo_names::kind is;
};
constexpr target_option kTargets[] = {
	{"--bin", cargo_names::kind::bin},
	{"--example", cargo_names::kind::example},
	{"--test", cargo_names::kind::test},
	{"--bench", cargo_names::kind::bench},
};

// The options in front of a subcommand, or anywhere, that take a word.
[[nodiscard]] bool takes_word(std::string_view word) noexcept {
	return listed(" -C -Z --color --config --manifest-path --target --target-dir --profile --message-format -j "
	              "--jobs ",
	              word)
	       || listed(kPackageOptions, word) || listed(kFeatureOptions, word)
	       || std::any_of(std::begin(kTargets), std::end(kTargets),
	                      [&](const target_option& one) { return one.name == word; });
}

[[nodiscard]] bool wild(std::string_view pattern, std::string_view name) noexcept {
	std::size_t p = 0;
	std::size_t n = 0;
	std::size_t star = std::string_view::npos;
	std::size_t from = 0;
	while (n < name.size()) {
		if (p < pattern.size() && pattern[p] == '*') {
			star = p++;
			from = n;
		} else if (p < pattern.size() && (pattern[p] == '?' || pattern[p] == name[n])) {
			++p;
			++n;
		} else if (star != std::string_view::npos) {
			p = star + 1;
			n = ++from;
		} else {
			return false;
		}
	}
	return pattern.find_first_not_of('*', p) == std::string_view::npos;
}

template <typename Each>
void each_line(std::string_view text, Each&& each) {
	while (!text.empty()) {
		const std::string_view line = text.substr(0, text.find('\n'));
		text.remove_prefix(std::min(line.size() + 1, text.size()));
		each(line);
	}
}

} // namespace

bool cargo_names::complete(const provider_request& request, provider_sink& sink) const {
	std::string_view option = request.previous();
	std::string_view typed = request.prefix;
	std::size_t skip = 0;
	if (typed.starts_with("--")) {
		// `--bin=na`.
		const std::size_t equals = typed.find('=');
		if (equals == std::string_view::npos)
			return false;
		option = typed.substr(0, equals);
		skip = equals + 1;
		typed.remove_prefix(skip);
	} else if (typed.starts_with('-')) {
		return false;
	}

	std::string_view does;
	bool all = false;
	bool chosen = false;
	kind removes = kind::normal;
	std::size_t first = 0;
	for (std::size_t i = 1; i < request.current; ++i) {
		const std::string_view word = request.words[i];
		if (word == "--")
			return false;
		if (takes_word(word)) {
			chosen = chosen || ((word == "-p" || word == "--package") && i + 1 < request.current);
			++i;
		} else if (is_option(word)) {
			all = all || word == "--workspace" || word == "--all";
			chosen = chosen || word.starts_with("--package=");
			removes = word == "--dev" ? kind::dev : word == "--build" ? kind::build : removes;
		} else if (does.empty() && !word.starts_with('+')) {
			does = word;
			first = i + 1;
		}
	}
	// These are about packages that are somewhere else, and `new --bin` takes no name.
	const bool elsewhere = listed(" new init install uninstall search login logout owner yank help info ", does);
	const bool of_package = listed(kPackageOptions, option);
	const bool of_feature = listed(kFeatureOptions, option) && does != "add";
	const auto* const target = std::find_if(std::begin(kTargets), std::end(kTargets),
	                                        [&](const target_option& one) { return one.name == option; });
	const bool dependency = skip == 0 && (does == "remove" || does == "rm") && !takes_word(option);
	if (does.empty() || elsewhere
	    || (!of_package && !of_feature && !dependency && target == std::end(kTargets)))
		return false;

	const verdict is = const_cast<cargo_names*>(this)->want(request);
	if (is == verdict::waiting)
		sink.wait();
	if (is != verdict::known)
		return is == verdict::waiting;
	if (_packages.empty())
		return false;
	if (of_feature) {
		// `-F one,two`, and with quotes `"one two"`.
		const std::size_t last = typed.find_last_of(", ");
		skip += last == std::string_view::npos ? 0 : last + 1;
	}
	if (skip != 0)
		sink.narrow(skip);
	if (of_package) {
		for (const package& one : _packages)
			sink.add(view(one.name), pager_kind::word, view(one.about));
		return true;
	}
	// What the command is about: the packages it names, or the one it stands in, or all
	// of a workspace whose root is no package.
	const auto about_it = [&](std::uint32_t of) {
		if (!chosen)
			return all || _current == k_none || of == _current;
		const std::string_view name = view(_packages[of].name);
		for (std::size_t i = 1; i < request.current; ++i) {
			std::string_view word = request.words[i];
			constexpr std::string_view kJoined = "--package=";
			if (word.starts_with(kJoined))
				word.remove_prefix(kJoined.size());
			else if ((word == "-p" || word == "--package") && i + 1 < request.current)
				word = request.words[++i];
			else
				continue;
			if (word.substr(0, word.find('@')) == name)
				return true;
		}
		return false;
	};
	const kind wanted = dependency ? removes : of_feature ? kind::feature : target->is;
	for (const row& one : _rows) {
		if (one.is != wanted || !about_it(one.of) || (dependency && given_already(request, first, view(one.name))))
			continue;
		std::string_view about = view(one.about);
		if (about.empty() && _packages.size() > 1)
			about = view(_packages[one.of].name);
		sink.add(view(one.name), pager_kind::word, about);
	}
	return true;
}

bool cargo_names::prepare(const provider_request& request) {
	_slow = request.slow;
	bool known = start_directory(request, _asked);
	bool named = false;
	for (std::size_t i = 1; known && i < request.current; ++i) {
		constexpr std::string_view kManifest = "--manifest-path";
		std::string_view word = request.words[i];
		if (word == "--")
			break;
		if (word == "-C" && i + 1 < request.current) {
			known = go_to(request, request.words[++i], _asked);
		} else if (word.starts_with(kManifest)) {
			word.remove_prefix(kManifest.size());
			if (word.starts_with('='))
				word.remove_prefix(1);
			else if (word.empty() && i + 1 < request.current)
				word = request.words[++i];
			else
				continue;
			const std::size_t slash = word.rfind('/');
			named = true;
			if (slash != std::string_view::npos)
				known = go_to(request, slash == 0 ? word.substr(0, 1) : word.substr(0, slash), _asked);
		}
	}
	if (!known)
		_asked.clear();
	else if (named)
		_asked.insert(0, "!");
	if (_asked == _wanted)
		return false;
	_wanted.assign(_asked);
	return true;
}

void cargo_names::forget() noexcept {
	_at = stage::nearest;
	_folder.clear();
	_above.clear();
	_root.clear();
	_members.clear();
	_exclude.clear();
	_folders = {};
	_next = 0;
	_current = k_none;
	_text = tl::small_string{};
	_packages = {};
	_rows = {};
}

cargo_names::run cargo_names::keep(std::string_view text) {
	const run one{static_cast<std::uint32_t>(_text.size()), static_cast<std::uint32_t>(text.size())};
	_text.append(text);
	return one;
}

void cargo_names::add(kind is, std::string_view name, std::string_view about, std::uint32_t of) {
	if (!usable_name(name))
		return;
	for (std::size_t i = _rows.size(); i-- > 0 && _rows[i].of == of;)
		if (_rows[i].is == is && view(_rows[i].name) == name) {
			if (_rows[i].about.length == 0 && presentable(about))
				_rows[i].about = keep(about);
			return;
		}
	const run named = keep(name);
	_rows.push_back({named, presentable(about) ? keep(about) : run{}, of, is});
}

bool cargo_names::take_manifest(std::string_view directory, bool only_workspace) {
	if (_packages.size() >= k_most_packages || (_slow != nullptr && !_slow->local(directory)))
		return false;
	tl::small_string path{directory};
	path.append("/Cargo.toml");
	tl::small_string text;
	file_stamp stamp;
	if (!read_regular(path, text, k_most_text, stamp))
		return false;

	// A member that calls itself a workspace is none.
	bool workspace = false;
	if (_at != stage::members)
		each_entry(
		text, [&](const key_path& table, bool) { workspace = workspace || table[0] == "workspace"; },
		[&](const key_path& key, std::string_view value) {
			if (key[0] != "workspace")
				return;
			workspace = true;
			tl::small_string* const into = key.count != 2         ? nullptr
			                               : key[1] == "members"  ? &_members
			                               : key[1] == "exclude" ? &_exclude
			                                                      : nullptr;
			if (into != nullptr)
				each_string(value, [&](std::string_view one) {
					while (one.starts_with("./"))
						one.remove_prefix(2);
					if (one.find('\n') == std::string_view::npos)
						into->append(one).append("\n");
				});
		});
	if (only_workspace && !workspace)
		return false;
	if (workspace)
		_root.assign(directory);

	std::string_view name;
	std::string_view version;
	std::string_view about;
	each_entry(
		text, [](const key_path&, bool) {},
		[&](const key_path& key, std::string_view value) {
			if (key[0] != "package" || key.count != 2)
				return;
			if (key[1] == "name")
				name = string_of(value);
			else if (key[1] == "version")
				version = string_of(value);
			else if (key[1] == "description")
				about = string_of(value);
		});
	// One name is one package, so this is one that was read already.
	if (!usable_name(name)
	    || std::any_of(_packages.begin(), _packages.end(), [&](const package& one) { return view(one.name) == name; }))
		return true;
	const auto of = static_cast<std::uint32_t>(_packages.size());
	tl::small_string clean;
	append_clean(about.empty() ? version : about, clean);
	const run named = keep(name);
	_packages.push_back({named, keep(clean)});

	// The targets that have a table, and what else the package has.
	tl::small_string claimed{"\n"};  // their files
	tl::small_string off{" "};       // `autobins = false`
	tl::small_string optional{"\n"};
	tl::small_string kept{" "};      // `dep:name`, which makes no feature of its own
	std::string_view target;
	std::string_view file;
	kind is = kind::bin;
	bool open = false;
	const auto over = [&] {
		if (open && !target.empty())
			add(is, target, {}, of);
		if (open && !file.empty())
			claimed.append(file).append("\n");
		target = file = {};
		open = false;
	};
	const auto depends = [&](const key_path& key, std::string_view value) {
		const std::size_t at = key[0] == "target" ? 2 : 0;
		const std::string_view table = key[at];
		if (key.count < at + 2
		    || (table != "dependencies" && table != "dev-dependencies" && table != "build-dependencies"))
			return;
		const kind of_it = table[0] == 'd' && table[2] == 'p' ? kind::normal
		                   : table[0] == 'd'                   ? kind::dev
		                                                       : kind::build;
		const std::string_view crate = key[at + 1];
		std::string_view asked = key.count == at + 2 ? string_of(value) : std::string_view{};
		const auto member = [&](std::string_view one, std::string_view its) {
			if (one == "version")
				asked = string_of(its);
			else if (one == "optional" && its.starts_with("true"))
				optional.append(crate).append("\n");
		};
		if (key.count == at + 2)
			each_member(value, member);
		else
			member(key[at + 2], value);
		add(of_it, crate, asked, of);
	};
	each_entry(
		text,
		[&](const key_path& table, bool list) {
			over();
			depends(table, {});
			if (!list || table.count != 1)
				return;
			for (const target_option& one : kTargets)
				if (one.name.substr(2) == table[0]) {
					is = one.is;
					open = true;
				}
		},
		[&](const key_path& key, std::string_view value) {
			if (open) {
				if (key.count == 2 && key[1] == "name")
					target = string_of(value);
				else if (key.count == 2 && key[1] == "path")
					file = string_of(value);
				return;
			}
			if (key[0] == "package" && key.count == 2 && key[1].starts_with("auto") && value.starts_with("false")) {
				off.append(key[1]).append(" ");
			} else if (key[0] == "features" && key.count == 2) {
				clean.clear();
				each_string(value, [&](std::string_view one) {
					clean.append(clean.empty() ? "" : ", ").append(one);
					if (one.starts_with("dep:"))
						kept.append(one.substr(4)).append(" ");
				});
				add(kind::feature, key[1], clean, of);
			} else {
				depends(key, value);
			}
		});
	over();
	each_line(std::string_view{optional}.substr(1), [&](std::string_view one) {
		if (!listed(kept, one))
			add(kind::feature, one, "optional dependency", of);
	});
	find_targets(directory, of, claimed, off);
	return true;
}

// `src/main.rs`, and in the four folders `name.rs` and `name/main.rs`.
void cargo_names::find_targets(std::string_view directory, std::uint32_t of, std::string_view claimed,
                               std::string_view off) {
	const auto is_claimed = [&](std::string_view file) {
		for (std::size_t at = 0; (at = claimed.find(file, at)) != std::string_view::npos; ++at)
			if (claimed[at - 1] == '\n' && claimed[at + file.size()] == '\n')
				return true;
		return false;
	};
	struct place {
		std::string_view folder;
		std::string_view off;
		kind is;
	};
	static constexpr place kPlaces[] = {
		{"src/bin", "autobins", kind::bin},
		{"examples", "autoexamples", kind::example},
		{"tests", "autotests", kind::test},
		{"benches", "autobenches", kind::bench},
	};
	tl::small_string path;
	if (!listed(off, "autobins") && !is_claimed("src/main.rs")
	    && file_stamp::of(path.assign(directory).append("/src/main.rs")).exists()) {
		const tl::small_string name{view(_packages[of].name)};
		add(kind::bin, name, {}, of);
	}
	for (const place& one : kPlaces) {
		if (listed(off, one.off))
			continue;
		path.assign(directory).append("/").append(one.folder);
		DIR* const all = ::opendir(path.c_str());
		if (all == nullptr)
			continue;
		while (const struct ::dirent* const entry = ::readdir(all)) {
			const std::string_view name{entry->d_name};
			if (name.starts_with('.'))
				continue;
			path.assign(one.folder).append("/").append(name);
			if (name.ends_with(".rs")) {
				if (!is_claimed(path))
					add(one.is, name.substr(0, name.size() - 3), {}, of);
			} else if (entry->d_type == DT_DIR || entry->d_type == DT_LNK || entry->d_type == DT_UNKNOWN) {
				path.append("/main.rs");
				if (is_claimed(path))
					continue;
				path.insert(0, "/").insert(0, directory);
				if (file_stamp::of(path).exists())
					add(one.is, name, {}, of);
			}
		}
		(void)::closedir(all);
	}
}

bool cargo_names::excluded(std::string_view directory) const {
	bool is = false;
	each_line(_exclude, [&](std::string_view one) {
		std::string_view rest = directory;
		if (one.ends_with('/'))
			one.remove_suffix(1);
		if (one.empty() || !rest.starts_with(std::string_view{_root}))
			return;
		rest.remove_prefix(_root.size());
		if (!rest.starts_with('/') || !rest.substr(1).starts_with(one))
			return;
		rest.remove_prefix(one.size() + 1);
		is = is || rest.empty() || rest.front() == '/';
	});
	return is;
}

// The folders below `base` that `crates/*` and its like name.
void cargo_names::expand(const tl::small_string& base, std::string_view pattern, int depth) {
	if (depth > 8 || _folders.size() >= k_most_packages)
		return;
	const std::string_view part = pattern.substr(0, pattern.find('/'));
	pattern.remove_prefix(std::min(part.size() + 1, pattern.size()));
	if (part.empty()) {
		if (pattern.empty())
			_folders.emplace_back(std::string_view{base});
		return;
	}
	tl::small_string next;
	if (part.find_first_of("*?") == std::string_view::npos) {
		next.assign(base);
		if (part != ".")
			next.append("/").append(part);
		expand(next, pattern, depth + 1);
		return;
	}
	if (_slow != nullptr && !_slow->local(base))
		return;
	DIR* const all = ::opendir(base.c_str());
	if (all == nullptr)
		return;
	while (const struct ::dirent* const one = ::readdir(all)) {
		const std::string_view name{one->d_name};
		if (name.starts_with('.') || one->d_type == DT_REG || !wild(part, name))
			continue;
		next.assign(base).append("/").append(name);
		expand(next, pattern, depth + 1);
	}
	(void)::closedir(all);
}

bool cargo_names::read(bool begins) {
	const auto parent = [](tl::small_string& of) {
		const std::size_t slash = std::string_view{of}.rfind('/');
		if (slash == std::string_view::npos)
			return false;
		of.resize(slash);  // the root is the empty text: "/Cargo.toml" is appended to it
		return true;
	};
	if (begins) {
		forget();
		std::string_view from{_wanted};
		if (from.empty())
			return true;
		const bool only_there = from.starts_with('!');
		if (only_there)
			from.remove_prefix(1);
		_folder.assign(from == "/" ? std::string_view{} : from);
		while (!take_manifest(_folder, false))
			if (only_there || !parent(_folder))
				return true;
		_current = _packages.empty() ? k_none : 0;
		_above.assign(_folder);
		_at = _root.empty() ? stage::above : stage::patterns;
		return false;
	}
	switch (_at) {
		case stage::nearest: return true;
		case stage::above:
			// One folder up at a time, to the first that is a workspace.
			if (!parent(_above))
				return true;
			if (take_manifest(_above, true)) {
				if (excluded(_folder)) {
					_packages.resize(std::min<std::size_t>(_packages.size(), 1));
					tl::erase_if(_rows, [](const row& one) { return one.of != 0; });
					return true;
				}
				_at = stage::patterns;
			}
			return false;
		case stage::patterns:
			each_line(_members, [&](std::string_view one) {
				if (one.ends_with('/'))
					one.remove_suffix(1);
				if (!one.empty() && !one.starts_with('/'))
					expand(_root, one, 0);
			});
			_at = stage::members;
			return _folders.empty();
		case stage::members:
			if (const tl::small_string& one = _folders[_next++]; !excluded(one))
				(void)take_manifest(one, false);
			return _next == _folders.size();
	}
	return true;
}

} // namespace lesh::ui
