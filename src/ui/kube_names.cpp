#include "ui/kube_names.h"

#include "ui/foreign_files.h"
#include "ui/slow_paths.h"

#include <algorithm>
#include <cstring>

namespace lesh::ui {
namespace {

enum class takes : std::uint8_t { nothing, context, space };

[[nodiscard]] takes value_of(std::string_view option) noexcept {
	if (listed(" --context --kube-context ", option))
		return takes::context;
	return listed(" -n --namespace ", option) ? takes::space : takes::nothing;
}

// The value behind a key: `"a"`, `'a'`, or plain up to a comment. Empty for one that
// is no name as it stands.
[[nodiscard]] std::string_view scalar(std::string_view text) noexcept {
	const std::size_t from = text.find_first_not_of(" \t");
	if (from == std::string_view::npos)
		return {};
	text.remove_prefix(from);
	if (text.front() == '"' || text.front() == '\'') {
		const std::string_view inside = text.substr(1, text.find(text.front(), 1) - 1);
		return inside.find('\\') == std::string_view::npos ? inside : std::string_view{};
	}
	text = text.substr(0, text.find(" #"));
	text = text.substr(0, text.find_last_not_of(" \t\r") + 1);
	return text.find_first_of("{}[]&*!|>") == 0 ? std::string_view{} : text;
}

} // namespace

bool kube_names::complete(const provider_request& request, provider_sink& sink) const {
	const std::string_view command = request.command();
	const std::string_view prefix = request.prefix;
	const bool switches = command == "kubectx" || command == "kubens";
	takes what = takes::nothing;
	std::size_t joined = 0;  // how much of the word is the option
	if (switches) {
		if (request.current == 1 && !is_option(prefix))
			what = command == "kubectx" ? takes::context : takes::space;
	} else if (const std::size_t equals = prefix.find('=');
	           prefix.starts_with("--") && equals != std::string_view::npos) {
		what = value_of(prefix.substr(0, equals));
		joined = equals + 1;
	} else if (!is_option(prefix)) {
		what = value_of(request.previous());
	}
	// `kubectl config use-context NAME`.
	std::size_t operands = 0;
	std::string_view first[2];
	for (std::size_t i = 1; i < request.current; ++i) {
		const std::string_view word = request.words[i];
		if (word == "--")
			return false;  // what follows is a command for the pod
		if (value_of(word) != takes::nothing || word == "--kubeconfig") {
			++i;
			continue;
		}
		if (is_option(word))
			continue;
		if (operands < 2)
			first[operands] = word;
		++operands;
	}
	if (what == takes::nothing && !switches && !is_option(prefix) && operands == 2 && first[0] == "config"
	    && listed(" use-context use delete-context rename-context get-contexts set-context ", first[1]))
		what = takes::context;
	if (what == takes::nothing)
		return false;
	const verdict is = const_cast<kube_names*>(this)->want(request);
	if (is == verdict::waiting)
		sink.wait();
	if (is != verdict::known)
		return is == verdict::waiting;
	const tl::vector<row>& rows = what == takes::context ? _contexts : _spaces;
	if (rows.empty())
		return false;
	if (joined != 0)
		sink.narrow(joined);
	for (const row& one : rows)
		sink.add(one.name, leshper::pager_kind::word, one.about);
	return true;
}

bool kube_names::prepare(const provider_request& request) {
	_slow = request.slow;
	_files.clear();
	const auto want_file = [&](std::string_view name) {
		if (!name.empty() && start_directory(request, _path) && go_to(request, name, _path)
		    && std::string_view{_path}.find('\n') == std::string_view::npos)
			_files.append(_path).append("\n");
	};
	bool named = false;
	for (std::size_t i = 1; i < request.current; ++i) {
		constexpr std::string_view kOption = "--kubeconfig";
		std::string_view word = request.words[i];
		if (!word.starts_with(kOption))
			continue;
		word.remove_prefix(kOption.size());
		if (word.empty() ? i + 1 < request.current : word.front() == '=') {
			want_file(word.empty() ? request.words[i + 1] : word.substr(1));
			named = true;
		}
	}
	std::string_view all;
	if (!named && request.knowledge != nullptr && request.knowledge->variable("KUBECONFIG", all) && !all.empty()) {
		named = true;
		for (; !all.empty(); all.remove_prefix(std::min(all.find(':') + 1, all.size()))) {
			want_file(all.substr(0, all.find(':')));
			if (all.find(':') == std::string_view::npos)
				break;
		}
	}
	if (!named)
		want_file("~/.kube/config");
	if (_files == _wanted)
		return false;
	_wanted.assign(_files);
	return true;
}

void kube_names::forget() noexcept {
	_current = tl::small_string{};
	_contexts = {};
	_spaces = {};
	_left = {};
}

bool kube_names::read(bool begins) {
	if (begins) {
		forget();
		_left = _wanted;
	}
	if (!_left.empty()) {
		const std::string_view path = _left.substr(0, _left.find('\n'));
		_left.remove_prefix(path.size() + 1);
		tl::small_string text;
		file_stamp stamp;
		if ((_slow == nullptr || _slow->local(path)) && read_regular(path, text, k_most_text, stamp))
			take(text);
		// Not optimised away: the text is handed to the call.
		if (!text.empty())
			std::memset(text.data(), 0, text.size());
		__asm__ volatile("" : : "r"(text.data()) : "memory");
	}
	if (!_left.empty())
		return false;
	for (row& one : _contexts)
		if (one.name == _current) {
			tl::small_string about{"current"};
			if (!one.about.empty())
				about.append(", ").append(one.about);
			one.about = std::move(about);
		}
	return true;
}

// kubectl writes one key on a line, and the entries of a list with `- ` before the
// first. That much of YAML is read: a file in another form gives no names.
void kube_names::take(std::string_view text) {
	bool contexts = false;
	std::size_t keys = 0;  // where the keys of the entry stand
	bool open = false;
	bool inside = false;   // its `context:`
	std::string_view name;
	std::string_view cluster;
	std::string_view space;
	const auto over = [&] {
		if (open && !name.empty())
			add(name, cluster, space);
		name = cluster = space = {};
		open = inside = false;
	};
	while (!text.empty()) {
		std::string_view line = text.substr(0, text.find('\n'));
		text.remove_prefix(std::min(line.size() + 1, text.size()));
		std::size_t indent = line.find_first_not_of(' ');
		if (indent == std::string_view::npos || line[indent] == '#' || line[indent] == '\r')
			continue;
		line.remove_prefix(indent);
		const bool entry = line.starts_with("- ");
		if (indent == 0 && !entry) {
			over();
			contexts = line.starts_with("contexts:");
			if (constexpr std::string_view kKey = "current-context:"; line.starts_with(kKey) && _current.empty())
				_current.assign(scalar(line.substr(kKey.size())));
			continue;
		}
		if (!contexts)
			continue;
		if (entry && (!open || indent < keys)) {
			over();
			const std::size_t more = line.find_first_not_of(' ', 1);
			if (more == std::string_view::npos)
				continue;
			line.remove_prefix(more);
			indent += more;
			keys = indent;
			open = true;
		}
		if (!open)
			continue;
		const std::size_t colon = line.find(':');
		if (colon == std::string_view::npos)
			continue;
		const std::string_view key = line.substr(0, colon);
		const std::string_view value = line.substr(colon + 1);
		if (indent == keys) {
			inside = key == "context";
			if (key == "name")
				name = scalar(value);
		} else if (inside && key == "namespace") {
			space = scalar(value);
		} else if (inside && key == "cluster") {
			cluster = scalar(value);
		}
	}
	over();
}

void kube_names::add(std::string_view name, std::string_view cluster, std::string_view space) {
	const auto has = [](const tl::vector<row>& rows, std::string_view one) {
		return std::any_of(rows.begin(), rows.end(), [&](const row& other) { return other.name == one; });
	};
	if (!usable_name(name) || has(_contexts, name))
		return;
	tl::small_string about;
	if (!space.empty())
		append_clean(space, about.append("namespace "));
	else if (!cluster.empty() && cluster != name)
		append_clean(cluster, about.append("cluster "));
	_contexts.push_back({tl::small_string{name}, std::move(about)});
	if (usable_name(space) && !has(_spaces, space)) {
		tl::small_string of{"of "};
		append_clean(name, of);
		_spaces.push_back({tl::small_string{space}, std::move(of)});
	}
}

} // namespace lesh::ui
