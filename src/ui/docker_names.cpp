#include "ui/docker_names.h"

#include "ui/foreign_files.h"
#include "ui/rex/wire.h"
#include "ui/slow_paths.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <iterator>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace lesh::ui {
namespace {

// Whether `word` is one of `words`, which have a blank around each.
[[nodiscard]] bool listed(std::string_view words, std::string_view word) noexcept {
	for (std::size_t at = 0; !word.empty() && (at = words.find(word, at)) != std::string_view::npos; ++at)
		if (at != 0 && words[at - 1] == ' ' && at + word.size() < words.size()
		    && words[at + word.size()] == ' ')
			return true;
	return false;
}

enum class takes : std::uint8_t { running, stopped, paused, any, image, both };

struct subcommand_row {
	std::string_view under;   // `docker container stop`; blank for `docker stop` too
	std::string_view names;
	takes one;
	bool many;                // all its operands, not only the first
	std::string_view values;  // the options whose value is the next word
	std::string_view flags{}; // or those that have none, where most have one
};

constexpr std::string_view kRunFlags =
	" -d --detach -i --interactive -t --tty -P --publish-all -q --quiet --rm --init --privileged"
	" --read-only --no-healthcheck --oom-kill-disable --sig-proxy --disable-content-trust --help ";

constexpr subcommand_row kSubcommands[] = {
	{" container ", " stop ", takes::running, true, " -t --time --timeout -s --signal "},
	{" container ", " kill ", takes::running, true, " -s --signal "},
	{" container ", " pause ", takes::running, true, " "},
	{" container ", " stats ", takes::running, true, " --format "},
	{" container ", " top port ", takes::running, false, " "},
	{" container ", " attach ", takes::running, false, " --detach-keys "},
	{" container ", " exec ", takes::running, false,
	 " -e --env --env-file -u --user -w --workdir --detach-keys "},
	{" container ", " unpause ", takes::paused, true, " "},
	{" container ", " start ", takes::stopped, true, " --detach-keys --checkpoint --checkpoint-dir "},
	{" container ", " restart ", takes::any, true, " -t --time --timeout -s --signal "},
	{" container ", " rm ", takes::any, true, " "},
	{" container ", " logs ", takes::any, false, " --since --until -n --tail "},
	{" container ", " wait ", takes::any, true, " "},
	{" container ", " rename diff ", takes::any, false, " "},
	{" container ", " export ", takes::any, false, " -o --output "},
	{" container ", " commit ", takes::any, false, " -a --author -c --change -m --message "},
	{" container ", " update ", takes::any, true, {}, " --help "},
	{" container ", " run create ", takes::image, false, {}, kRunFlags},
	{" image ", " rmi push history ", takes::image, true, " --format --platform "},
	{" image ", " save ", takes::image, true, " -o --output --platform "},
	{" image ", " tag ", takes::image, false, " "},
	{" ", " inspect ", takes::both, true, " -f --format --type "},
	{" container", " inspect ", takes::any, true, " -f --format "},
	{" image", " inspect ", takes::image, true, " -f --format --platform "},
	{" image", " rm ", takes::image, true, " --platform "},
};

[[nodiscard]] bool is_option(std::string_view word) noexcept {
	return word.size() > 1 && word.front() == '-';
}

// `412 MB`, as docker writes a size.
void append_size(std::int64_t bytes, tl::small_string& into) {
	static constexpr std::string_view kUnits[] = {" B", " kB", " MB", " GB", " TB"};
	std::size_t unit = 0;
	std::int64_t rest = 0;
	while (bytes >= 1000 && unit + 1 < std::size(kUnits)) {
		rest = bytes % 1000;
		bytes /= 1000;
		++unit;
	}
	char digits[24];
	std::size_t at = sizeof digits;
	if (bytes < 10 && unit != 0) {
		digits[--at] = static_cast<char>('0' + rest / 100);
		digits[--at] = '.';
	}
	do
		digits[--at] = static_cast<char>('0' + bytes % 10);
	while ((bytes /= 10) != 0);
	into.append(digits + at, sizeof digits - at).append(kUnits[unit]);
}

} // namespace

docker_names::~docker_names() {
	if (_fd >= 0)
		::close(_fd);
}

bool docker_names::complete(const provider_request& request, provider_sink& sink) const {
	if (_watch == nullptr || is_option(request.prefix))
		return false;
	// The subcommand, past the options of `docker` itself. One that says where its
	// Docker is means another than the one asked here.
	std::size_t at = 1;
	std::string_view group;
	const subcommand_row* row = nullptr;
	for (; at < request.current && row == nullptr; ++at) {
		const std::string_view word = request.words[at];
		if (is_option(word)) {
			if (listed(" -H --host -c --context --config ", word.substr(0, word.find('=')))
			    || (word.size() > 2 && (word.starts_with("-H") || word.starts_with("-c"))))
				return false;
			if (listed(" -l --log-level --tlscacert --tlscert --tlskey ", word))
				++at;
			continue;
		}
		if (group.empty() && (word == "container" || word == "image")) {
			group = word;
			continue;
		}
		for (const subcommand_row& one : kSubcommands) {
			// A row under ` container` without a blank behind it needs the word.
			const std::string_view under = one.under;
			const bool here = group.empty() ? under.back() == ' ' : under.substr(1).starts_with(group);
			if (here && listed(one.names, word)) {
				row = &one;
				break;
			}
		}
		if (row == nullptr)
			return false;
	}
	if (row == nullptr || at > request.current)
		return false;
	const std::size_t first = at;
	bool options = true;
	for (; at < request.current; ++at) {
		const std::string_view word = request.words[at];
		if (!options || !is_option(word)) {
			if (!row->many)
				return false;
			continue;
		}
		if (word == "--") {
			options = false;
			continue;
		}
		if (word.find('=') != std::string_view::npos)
			continue;
		bool value = false;
		if (row->flags.empty()) {
			value = listed(row->values, word);
		} else if (word.starts_with("--")) {
			value = !listed(row->flags, word);
		} else {
			// `-it` is two flags; `-p80:80` has its value with it.
			const std::size_t takes_one = word.find_first_not_of("ditPq", 1);
			value = takes_one != std::string_view::npos && takes_one + 1 == word.size();
		}
		if (value && ++at == request.current)
			return false;  // the word is this option's
	}

	docker_names& self = const_cast<docker_names&>(*this);
	const bool containers = row->one != takes::image;
	const bool images = row->one == takes::image || row->one == takes::both;
	const verdict ones = containers ? self.want(what::containers, request) : verdict::nothing;
	const verdict others = images ? self.want(what::images, request) : verdict::nothing;
	if (ones == verdict::waiting || others == verdict::waiting) {
		sink.wait();
		return true;
	}
	bool any = false;
	const auto offer = [&](const list& from) {
		any = true;
		const std::string_view text{from.text};
		for (const auto& one : from.rows) {
			const bool fits = &from == &_lists[1] || row->one == takes::any || row->one == takes::both
			                  || (row->one == takes::running && one.is == docker_names::row::state::running)
			                  || (row->one == takes::paused && one.is == docker_names::row::state::paused)
			                  || (row->one == takes::stopped && one.is == docker_names::row::state::stopped);
			const std::string_view name = text.substr(one.name.at, one.name.length);
			if (!fits || std::find(request.words.begin() + static_cast<std::ptrdiff_t>(first),
			                       request.words.begin() + static_cast<std::ptrdiff_t>(request.current), name)
			                 != request.words.begin() + static_cast<std::ptrdiff_t>(request.current))
				continue;
			sink.add(name, leshper::pager_kind::word, text.substr(one.about.at, one.about.length));
		}
	};
	if (ones == verdict::known)
		offer(_lists[0]);
	if (others == verdict::known)
		offer(_lists[1]);
	return any;
}

docker_names::verdict docker_names::want(what one, const provider_request& request) {
	list& here = _lists[static_cast<std::size_t>(one)];
	// AN OPEN LIST STAYS WHAT IT IS, made from this answer or without it.
	if (request.open)
		return here.at == stage::known && !here.fell_back ? verdict::known : verdict::nothing;
	here.fell_back = false;
	const clock::time_point now = _now();
	if (_fd >= 0 && now - _begun >= k_patience) {
		_rests_until = now + k_rest;
		settle(stage::failed);
	}
	const auto variable = [&](std::string_view name) {
		std::string_view value;
		if (request.knowledge != nullptr)
			(void)request.knowledge->variable(name, value);
		return value;
	};
	const bool over = here.at == stage::known || here.at == stage::failed;
	if (here.at == stage::none
	    || (over && request.waits != source_patience::waited && now - here.when >= k_good)) {
		if (now < _rests_until)
			return verdict::nothing;
		_host.assign(variable("DOCKER_HOST"));
		_context.assign(variable("DOCKER_CONTEXT"));
		_config.assign(variable("DOCKER_CONFIG"));
		_home.assign(variable("HOME"));
		_slow = request.slow;
		here.at = stage::owed;
		if (_owe != nullptr)
			_owe(_owe_userdata);
	}
	if (here.at == stage::known)
		return verdict::known;
	if (here.at != stage::failed && request.waits == source_patience::may_wait)
		return verdict::waiting;
	here.fell_back = true;
	return verdict::nothing;
}

void docker_names::command_boundary() noexcept {
	close();
	for (list& one : _lists)
		one.at = stage::none;
}

void docker_names::close() {
	if (_fd < 0)
		return;
	if (_watch != nullptr)
		(void)_watch(_loop, -1, nullptr, this);
	::close(_fd);
	_fd = -1;
	_answer = tl::small_string{};
}

// The question in flight, or the one that could not be asked, is over.
void docker_names::settle(stage how) {
	close();
	list& here = _lists[static_cast<std::size_t>(_asking)];
	here.at = how;
	here.when = _now();
}

bool docker_names::step() {
	if (_fd >= 0)
		return false;
	bool did = false;
	for (const what one : {what::containers, what::images})
		if (_fd < 0 && _lists[static_cast<std::size_t>(one)].at == stage::owed) {
			ask(one);
			did = true;
		}
	if (did && _fd < 0 && _ready != nullptr)
		_ready(_ready_userdata);
	return did;
}

// The socket the docker program would use, in its order: `DOCKER_HOST`, the context
// of `DOCKER_CONTEXT` or of its configuration, and the place it has by default.
[[gnu::cold]] bool docker_names::endpoint(tl::small_string& socket) const {
	constexpr std::string_view kUnix = "unix://";
	const auto at = [&](std::string_view url) {
		if (!url.starts_with(kUnix))
			return false;
		socket.assign(url.substr(kUnix.size()));
		return !socket.empty() && socket.front() == '/';
	};
	if (!_host.empty())
		return at(_host);
	tl::small_string directory{_config};
	if (directory.empty() && !_home.empty())
		directory.assign(_home).append("/.docker");
	const bool readable = !directory.empty() && directory.front() == '/'
	                      && (_slow == nullptr || _slow->local(directory));
	tl::small_string text;
	file_stamp stamp;
	tl::small_string path{directory};
	tl::small_string context{_context};
	if (context.empty() && readable
	    && read_regular(path.append("/config.json"), text, std::size_t{1} << 20, stamp))
		(void)rex::json_string(rex::json_member(text, "currentContext"), context);
	if (context.empty() || context == "default") {
		socket.assign("/var/run/docker.sock");
		return true;
	}
	if (!readable)
		return false;
	// A context is a directory named by a hash of its name, which its file has too.
	directory.append("/contexts/meta");
	DIR* const all = ::opendir(directory.c_str());
	if (all == nullptr)
		return false;
	bool found = false;
	tl::small_string name;
	while (const struct ::dirent* const one = ::readdir(all)) {
		if (one->d_name[0] == '.')
			continue;
		path.assign(directory).append("/").append(std::string_view{one->d_name}).append("/meta.json");
		name.clear();
		if (!read_regular(path, text, std::size_t{1} << 16, stamp)
		    || !rex::json_string(rex::json_member(text, "Name"), name) || name != context)
			continue;
		const std::string_view docker = rex::json_member(rex::json_member(text, "Endpoints"), "docker");
		name.clear();
		found = rex::json_string(rex::json_member(docker, "Host"), name) && at(name);
		break;
	}
	(void)::closedir(all);
	return found;
}

[[gnu::cold]] void docker_names::ask(what one) {
	_asking = one;
	tl::small_string socket;
	struct sockaddr_un address {};
	if (!endpoint(socket) || socket.size() >= sizeof address.sun_path
	    || (_slow != nullptr && !_slow->local(socket))) {
		settle(stage::failed);
		return;
	}
	address.sun_family = AF_UNIX;
	std::memcpy(address.sun_path, socket.data(), socket.size());
	const std::string_view question = one == what::containers
	                                      ? "GET /containers/json?all=1 HTTP/1.0\r\nHost: docker\r\n\r\n"
	                                      : "GET /images/json HTTP/1.0\r\nHost: docker\r\n\r\n";
	_fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
	// Not blocking before it connects: a server that takes no more would hold it.
	if (_fd < 0 || ::fcntl(_fd, F_SETFD, FD_CLOEXEC) != 0
	    || ::fcntl(_fd, F_SETFL, ::fcntl(_fd, F_GETFL) | O_NONBLOCK) != 0
	    || ::connect(_fd, reinterpret_cast<const struct sockaddr*>(&address), sizeof address) != 0
	    || ::write(_fd, question.data(), question.size()) != static_cast<::ssize_t>(question.size())
	    || !_watch(_loop, _fd, [](void* self) { static_cast<docker_names*>(self)->read(); }, this)) {
		settle(stage::failed);
		return;
	}
	_begun = _now();
	_lists[static_cast<std::size_t>(one)].at = stage::asked;
}

void docker_names::read() {
	constexpr std::size_t kSome = std::size_t{64} << 10;
	const std::size_t had = _answer.size();
	_answer.resize(had + kSome);
	::ssize_t got = 0;
	do
		got = ::read(_fd, _answer.data() + had, kSome);
	while (got < 0 && errno == EINTR);
	_answer.resize(had + (got > 0 ? static_cast<std::size_t>(got) : 0));
	if (got > 0 && _answer.size() <= k_most_answer)
		return;
	if (got < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
		return;
	const tl::small_string answer = std::move(_answer);
	_answer = tl::small_string{};
	settle(got == 0 && take(answer) ? stage::known : stage::failed);
	// The other list, for `docker inspect`, and then whoever waits.
	if (!step() && _ready != nullptr)
		_ready(_ready_userdata);
}

// The answer in `answer` into the list that was asked for.
bool docker_names::take(std::string_view answer) {
	const std::size_t head = rex::ws_head_length(answer);
	// `HTTP/1.0 200 OK`. The answer to HTTP/1.0 ends where the connection does.
	if (head == 0 || !answer.starts_with("HTTP/1.") || answer.substr(8, 5) != " 200 ")
		return false;
	const std::string_view all = answer.substr(head);
	list& here = _lists[static_cast<std::size_t>(_asking)];
	here.text.clear();
	here.rows.clear();
	const auto keep = [&](std::string_view text) {
		const run one{static_cast<std::uint32_t>(here.text.size()), static_cast<std::uint32_t>(text.size())};
		here.text.append(text);
		return one;
	};
	tl::small_string name;
	tl::small_string about;
	std::string_view one;
	for (std::size_t at = 0; rex::json_next_element(all, at, one);) {
		about.clear();
		std::string_view label;
		if (_asking == what::containers) {
			// `/web`, and `/web/db` for one that is linked to it.
			bool named = false;
			for (std::size_t n = 0; !named && rex::json_next_element(rex::json_member(one, "Names"), n, label);) {
				name.clear();
				named = rex::json_string(label, name) && name.size() > 1 && name.front() == '/'
				        && std::string_view{name}.find('/', 1) == std::string_view::npos;
			}
			if (!named || !usable_name(std::string_view{name}.substr(1)))
				continue;
			name.erase(0, 1);
			tl::small_string status;
			(void)rex::json_string(rex::json_member(one, "Image"), about);
			if (rex::json_string(rex::json_member(one, "Status"), status) && !status.empty())
				about.append(about.empty() ? "" : ", ").append(status);
			row made;
			const std::string_view state = rex::json_plain_string(rex::json_member(one, "State"));
			made.is = state == "running"  ? row::state::running
			          : state == "paused" ? row::state::paused
			                              : row::state::stopped;
			made.name = keep(name);
			made.about = keep(about);
			here.rows.push_back(made);
			continue;
		}
		if (std::int64_t size = 0; rex::json_integer(rex::json_member(one, "Size"), size) && size >= 0)
			append_size(size, about);
		const run said = keep(about);
		for (std::size_t n = 0; rex::json_next_element(rex::json_member(one, "RepoTags"), n, label);) {
			name.clear();
			// `<none>:<none>` has no name to give.
			if (!rex::json_string(label, name) || !usable_name(name) || name.front() == '<')
				continue;
			row made;
			made.name = keep(name);
			made.about = said;
			here.rows.push_back(made);
		}
	}
	return true;
}

} // namespace lesh::ui
