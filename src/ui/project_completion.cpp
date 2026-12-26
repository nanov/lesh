#include "ui/project_completion.h"

#include "ui/background_names.h"
#include "ui/foreign_files.h"
#include "ui/rex/wire.h"
#include "leshtl/name_table.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"

#include <algorithm>
#include <cstdint>
#include <string_view>

namespace lesh::ui {
namespace {

using leshper::pager_kind;
using leshper::pager_origin;

// Names with a text each, in the order of the file, under the titles it has.
class described_names {
public:
	void clear() noexcept {
		_text.assign("\n");
		_rows.clear();
		_places.clear();
		_title = {};
	}
	// The names from here on stand under `title`.
	void under(std::string_view title) { _title = title.empty() ? run{} : keep(title); }
	void add(std::string_view name, std::string_view description,
	         pager_origin origin = pager_origin::none) {
		if (!usable_name(name))
			return;
		std::uint32_t& place = _places[name];
		if (place == 0) {
			_rows.push_back({keep(name), {}, _title, origin});
			place = static_cast<std::uint32_t>(_rows.size());
		}
		if (row& one = _rows[place - 1]; one.description.length == 0 && !description.empty()) {
			one.description = keep(description);
			one.origin = origin;
			one.title = _title;  // where it is explained is where it belongs
		}
	}
	[[nodiscard]] bool empty() const noexcept { return _rows.empty(); }
	// Without those that the line has already.
	void offer(provider_sink& sink, const provider_request& request, std::size_t first) const {
		for (const row& one : _rows)
			if (!given_already(request, first, view(one.name)))
				sink.add(view(one.name), pager_kind::word, view(one.description), one.origin);
	}
	void offer(provider_sink& sink) const {
		std::uint32_t title = 0;
		for (const row& one : _rows) {
			if (one.title.at != title) {
				title = one.title.at;
				sink.section(view(one.title));
			}
			sink.add(view(one.name), pager_kind::word, view(one.description), one.origin);
		}
		if (title != 0)
			sink.section({});
	}

private:
	struct run {
		std::uint32_t at = 0;
		std::uint32_t length = 0;
	};
	struct row {
		run name;
		run description;
		run title;
		pager_origin origin = pager_origin::none;
	};
	run keep(std::string_view text) {
		const run one{static_cast<std::uint32_t>(_text.size()), static_cast<std::uint32_t>(text.size())};
		_text.append(text);
		return one;
	}
	[[nodiscard]] std::string_view view(const run& one) const noexcept {
		return std::string_view{_text}.substr(one.at, one.length);
	}

	tl::small_string _text{"\n"};  // so that no run begins at 0, which is none
	run _title;
	tl::vector<row> _rows;
	tl::name_table<std::uint32_t> _places;  // one more than the row
};

[[nodiscard]] std::string_view trimmed(std::string_view text) noexcept {
	const std::size_t from = text.find_first_not_of(" \t\r");
	if (from == std::string_view::npos)
		return {};
	return text.substr(from, text.find_last_not_of(" \t\r") - from + 1);
}

// --- package.json --------------------------------------------------------------

struct package_names {
	described_names scripts;
	described_names packages;  // each with the version asked for

	void clear() noexcept {
		scripts.clear();
		packages.clear();
	}
};

class package_file {
public:
	// What the first `package.json` from `directory` upwards names.
	const package_names& in(std::string_view directory, const provider_request& request) {
		for (std::string_view at = directory;;) {
			_path.assign(at == "/" ? std::string_view{} : at).append("/package.json");
			if (!request.may_read(_path, true))
				break;
			const file_stamp now = file_stamp::of(_path);
			if (now.exists()) {
				if (_path != _read || !(now == _stamp))
					read();
				return _names;
			}
			if (at.size() <= 1)
				break;
			const std::size_t slash = at.rfind('/');
			at = slash == 0 ? std::string_view{"/"} : at.substr(0, slash);
		}
		_read.clear();
		_names.clear();
		return _names;
	}

private:
	void read() {
		_read.assign(_path);
		_names.clear();
		tl::small_string text;
		if (!read_regular(_path, text, k_most_text, _stamp))
			return;
		std::string_view all{text};
		if (all.starts_with("\xEF\xBB\xBF"))
			all.remove_prefix(3);
		take(all, "scripts", _names.scripts);
		for (const std::string_view one :
		     {"dependencies", "devDependencies", "optionalDependencies", "peerDependencies"})
			take(all, one, _names.packages);
	}

	// The members of `all`'s object `which` that are strings.
	static void take(std::string_view all, std::string_view which, described_names& into) {
		const std::string_view object = rex::json_member(all, which);
		tl::small_string name;
		tl::small_string text;
		std::string_view key;
		std::string_view value;
		for (std::size_t at = 0; rex::json_next_member(object, at, key, value);) {
			name.clear();
			text.clear();
			// The quotes of the key stand around it in `object`.
			if (rex::json_string({key.data() - 1, key.size() + 2}, name) && rex::json_string(value, text))
				into.add(name, text);
		}
	}

	tl::small_string _path;
	tl::small_string _read;
	file_stamp _stamp;
	package_names _names;
};

struct manager_row {
	std::string_view name;
	std::string_view runs;         // the subcommands that take a script
	std::string_view packages;     // and those that take packages the project has
	std::string_view directories;  // the options whose value is where to look
	std::string_view values;       // those that take another one
	bool bare = false;             // a script is a command of its own
};

constexpr manager_row kManagers[] = {
	{"npm", " run run-script rum urn ",
	 " uninstall remove rm r un unlink update up upgrade udpate outdated ls list la ll explain why ",
	 " --prefix -C ", " -w --workspace ", false},
	{"yarn", " run ", " remove upgrade upgrade-interactive up why outdated ", " --cwd ", " ", true},
	{"pnpm", " run run-script ",
	 " remove rm uninstall un update up upgrade outdated list ls la ll why patch ", " -C --dir ", " -F --filter ", true},
	{"bun", " run ", " remove rm update outdated why patch ", " --cwd ", " -F --filter ", true},
};

class scripts_provider final : public completion_provider {
public:
	bool complete(const provider_request& request, provider_sink& sink) const override {
		static package_file file;
		const std::string_view command = request.command();
		const manager_row* const row = std::find_if(
			std::begin(kManagers), std::end(kManagers),
			[&](const manager_row& one) { return one.name == command; });
		if (row == std::end(kManagers) || is_option(request.prefix))
			return false;
		static tl::small_string where;  // one thread; kept for its capacity
		if (!start_directory(request, where))
			return false;
		bool runs = false;
		std::size_t packages = 0;  // where they begin
		for (std::size_t i = 1; i < request.current; ++i) {
			const std::string_view word = request.words[i];
			// What is installed for every project is in no file of this one.
			if (word == "--" || word == "-g" || word == "--global")
				return false;
			if (is_option(word)) {
				const std::size_t equals = word.find('=');
				const std::string_view name = word.substr(0, equals);
				const bool directory = listed(row->directories, name);
				if (!directory && !listed(row->values, name))
					continue;
				if (equals == std::string_view::npos && ++i == request.current)
					return false;  // the word is this option's
				if (directory
				    && !go_to(request, equals == std::string_view::npos ? request.words[i]
				                                                       : word.substr(equals + 1),
				              where))
					return false;
				continue;
			}
			if (packages != 0)
				continue;
			if (!runs && listed(row->packages, word)) {
				packages = i + 1;
				continue;
			}
			if (runs || !listed(row->runs, word))
				return false;
			runs = true;
		}
		if (packages != 0) {
			const described_names& found = file.in(where, request).packages;
			found.offer(sink, request, packages);
			return !found.empty();
		}
		if (!runs && !row->bare)
			return false;
		const described_names& found = file.in(where, request).scripts;
		found.offer(sink);
		if (runs) {
			// `bun run` takes a file as well.
			if (command == "bun")
				sink.files_if_nothing();
			return true;
		}
		if (!found.empty())
			sink.answers_in_part();
		return false;
	}
};

// --- make -------------------------------------------------------------------------

class make_targets {
public:
	// Those of `named` makefiles, or without any of the one make looks for.
	const described_names& in(std::string_view directory, const tl::vector<std::string_view>& named,
	                          const provider_request& request) {
		_wanted.assign(directory);
		if (named.empty()) {
			for (const std::string_view name : {"GNUmakefile", "makefile", "Makefile"}) {
				_path.assign(directory).append("/").append(name);
				if (!request.may_read(_path, true))
					break;
				if (file_stamp::of(_path).exists()) {
					_wanted.append("\n").append(name);
					break;
				}
			}
		}
		for (const std::string_view one : named)
			_wanted.append("\n").append(one);
		if (_wanted == _for && std::all_of(_files.begin(), _files.end(), [&](const file& one) {
			    return (!one.slow || request.may_read(one.path, true))
			           && file_stamp::of(one.path) == one.stamp;
		    }))
			return _targets;
		_for.assign(_wanted);
		_files.clear();
		_targets.clear();
		_left = k_most_text;
		std::string_view names{_for};
		names.remove_prefix(directory.size());
		while (!names.empty()) {
			names.remove_prefix(1);
			const std::string_view one = names.substr(0, names.find('\n'));
			names.remove_prefix(one.size());
			read(directory, one, request);
		}
		return _targets;
	}

private:
	struct file {
		tl::small_string path;
		file_stamp stamp;
		bool slow = false;  // to be asked about before it is looked at
	};
	static constexpr std::size_t k_most_files = 32;

	void read(std::string_view directory, std::string_view name, const provider_request& request) {
		tl::small_string path;
		if (name.front() != '/')
			path.assign(directory).append("/");
		path.append(name);
		if (_files.size() >= k_most_files
		    || std::any_of(_files.begin(), _files.end(), [&](const file& one) { return one.path == path; }))
			return;
		if (!request.may_read(path)) {
			_for.clear();  // to be read again
			return;
		}
		const bool slow = request.slow != nullptr && request.slow->was_slow();
		tl::small_string text;
		file_stamp stamp;
		const bool any = read_regular(path, text, _left, stamp);
		_files.push_back({path, stamp, slow});
		if (!any)
			return;
		_left -= text.size();

		std::string_view left{text};
		const auto next_line = [&] {
			const std::size_t end = left.find('\n');
			std::string_view line = left.substr(0, end);
			left.remove_prefix(end == std::string_view::npos ? left.size() : end + 1);
			if (line.ends_with('\r'))
				line.remove_suffix(1);
			return line;
		};
		tl::small_string joined;
		std::string_view above;  // a `## text` on a line of its own
		int defining = 0;
		while (!left.empty()) {
			std::string_view line = next_line();
			const bool recipe = line.starts_with('\t');
			const bool whole = !line.ends_with('\\');
			if (!whole) {
				joined.clear();
				while (line.ends_with('\\')) {
					joined.append(line.substr(0, line.size() - 1));
					joined.push_back(' ');
					line = left.empty() ? std::string_view{} : next_line();
				}
				joined.append(line);
				line = joined;
			}
			if (recipe)
				continue;
			line = trimmed(line);
			const std::string_view word = line.substr(0, line.find_first_of(" \t"));
			if (word == "define")
				++defining;
			else if (word == "endef")
				defining = std::max(defining - 1, 0);
			if (defining != 0)
				continue;
			if (line.starts_with('#')) {
				// `##@ Build` is a heading, and an empty one ends the last.
				if (whole && line.starts_with("##@"))
					_targets.under(trimmed(line.substr(3)));
				above = whole && line.starts_with("##") && !line.starts_with("##@")
				            ? trimmed(line.substr(2))
				            : std::string_view{};
				continue;
			}
			if (word == "include" || word == "-include" || word == "sinclude")
				include(directory, line.substr(word.size()), request);
			else
				rule(line, above);
			above = {};
		}
	}

	void include(std::string_view directory, std::string_view names, const provider_request& request) {
		// Copied: the text it is in may be the scratch of the file being read.
		const tl::small_string all{names.substr(0, names.find('#'))};
		for (std::string_view left = trimmed(all); !left.empty();) {
			const std::string_view one = left.substr(0, left.find_first_of(" \t"));
			left = trimmed(left.substr(one.size()));
			if (one.find_first_of("$*?[%~") == std::string_view::npos)
				read(directory, one, request);
		}
	}

	// `[prod]` or `[danger]` in a target's text.
	[[nodiscard]] static bool marked(std::string_view text) noexcept {
		for (std::size_t at = 0; (at = text.find('[', at)) != std::string_view::npos; ++at)
			for (const std::string_view one : {"prod]", "danger]"})
				if (text.size() - at > one.size()
				    && std::equal(one.begin(), one.end(), text.begin() + static_cast<std::ptrdiff_t>(at) + 1,
				                  [](char want, char c) {
					                  return want == (c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c);
				                  }))
					return true;
		return false;
	}

	// `one two: three ## text`.
	void rule(std::string_view line, std::string_view above) {
		std::size_t colon = 0;
		for (int depth = 0; colon < line.size(); ++colon) {
			const char c = line[colon];
			if (c == '(' || c == '{')
				++depth;
			else if (c == ')' || c == '}')
				--depth;
			else if (depth <= 0 && (c == '=' || c == '#'))
				return;  // a variable, or nothing
			else if (depth <= 0 && c == ':')
				break;
		}
		if (colon == line.size())
			return;
		// `a := b`, and `::=` and `:::=`.
		if (const std::size_t after = line.find_first_not_of(':', colon);
		    after != std::string_view::npos && line[after] == '=')
			return;
		std::string_view text = above;
		if (const std::size_t mark = line.find("##", colon);
		    mark != std::string_view::npos && !line.substr(mark).starts_with("##@"))
			text = trimmed(line.substr(mark + 2));
		for (std::string_view left = trimmed(line.substr(0, colon)); !left.empty();) {
			std::string_view one = left.substr(0, left.find_first_of(" \t"));
			left = trimmed(left.substr(one.size()));
			if (one.ends_with('&'))
				one.remove_suffix(1);  // `a b &: c`: one recipe makes both
			// `.PHONY`, `.c.o`; but a file in a hidden directory is a target.
			if (one.starts_with('.') && one.find('/') == std::string_view::npos)
				continue;
			if (one.find_first_of("$%()*?[\\") == std::string_view::npos)
				_targets.add(one, text, marked(text) ? pager_origin::danger : pager_origin::none);
		}
	}

	tl::small_string _wanted;
	tl::small_string _for;
	tl::small_string _path;
	tl::vector<file> _files;
	std::size_t _left = 0;
	described_names _targets;
};

class make_provider final : public completion_provider {
public:
	bool complete(const provider_request& request, provider_sink& sink) const override {
		static make_targets targets;
		static tl::vector<std::string_view> named;
		if (is_option(request.prefix) || request.prefix.find('=') != std::string_view::npos)
			return false;
		static tl::small_string where;  // one thread; kept for its capacity
		if (!start_directory(request, where))
			return false;
		named.clear();
		for (std::size_t i = 1; i < request.current; ++i) {
			const std::string_view word = request.words[i];
			if (!is_option(word))
				continue;
			if (word == "--")
				break;
			std::string_view name;
			std::string_view value;
			if (word[1] == '-') {
				const std::size_t equals = word.find('=');
				name = word.substr(0, equals);
				value = equals == std::string_view::npos ? std::string_view{} : word.substr(equals + 1);
			} else {
				name = word.substr(0, 2);
				value = word.substr(2);
			}
			const bool directory = listed(" -C --directory ", name);
			const bool file = listed(" -f --file --makefile ", name);
			if (value.empty()) {
				// `-j` takes the next word only when it is a number.
				const std::string_view next = request.words[i + 1];
				const bool count = listed(" -j --jobs -l --load-average ", name) && !next.empty()
				                   && next.find_first_not_of("0123456789.") == std::string_view::npos;
				if (!directory && !file && !count
				    && !listed(" -I -o -W -E --include-dir --old-file --assume-old --what-if --new-file "
				               "--assume-new --eval ",
				               name))
					continue;
				if (++i == request.current)
					return false;
				value = request.words[i];
			}
			if (directory && !go_to(request, value, where))
				return false;
			if (file)
				named.push_back(value);
		}
		if (std::any_of(named.begin(), named.end(), [](std::string_view one) {
			    return one.empty() || one.find_first_of("\n$`~*?[") != std::string_view::npos;
		    }))
			return false;
		const described_names& found = targets.in(where, named, request);
		if (found.empty())
			return false;
		found.offer(sink);
		// A rule for `%.o` makes files that nobody names.
		if (!request.prefix.empty())
			sink.files_if_nothing();
		return true;
	}
};

const scripts_provider kScripts;
const make_provider kMake;

} // namespace

void register_project_providers(provider_registry& into) {
	for (const manager_row& one : kManagers)
		into.set_core(one.name, &kScripts);
	for (const std::string_view name : {"make", "gmake"})
		into.set_core(name, &kMake);
}

} // namespace lesh::ui
