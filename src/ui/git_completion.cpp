#include "ui/git_completion.h"

#include "lua/run.h"
#include "spec/command_spec.h"
#include "ui/fish_completion.h"
#include "ui/git_options.h"
#include "ui/spec_cache.h"
#include "ui/spec_completion.h"
#include "leshtl/name_table.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"

#include <algorithm>
#include <cstdint>
#include <fcntl.h>
#include <iterator>
#include <sys/stat.h>
#include <unistd.h>

namespace lesh::ui {
namespace {

// The name the list of builtins is kept under; no subcommand is called so.
constexpr std::string_view kBuiltins = ".";
constexpr std::string_view kKind = "helper";
constexpr std::uint32_t kProducer = 1;
// Generous: the first run of a program on a cold disk.
constexpr double kSeconds = 5;
constexpr std::size_t kMostOutput = std::size_t{64} * 1024;

// The commands whose own subcommands are asked too. Each of them parses its
// arguments before it does anything, which not every `git x y` does.
constexpr std::string_view kNested[] = {"config", "notes", "remote", "sparse-checkout", "stash",
                                        "worktree"};

[[nodiscard]] bool starts_with(std::string_view text, std::string_view head) noexcept {
	return text.substr(0, head.size()) == head;
}

// The next piece of `text` up to `end`, taken off its front.
[[nodiscard]] std::string_view take(std::string_view& text, char end) noexcept {
	const std::size_t at = text.find(end);
	const std::string_view piece = text.substr(0, at);
	text.remove_prefix(at == std::string_view::npos ? text.size() : at + 1);
	return piece;
}

// A word of git's answer, without the `=` that says it takes a value.
[[nodiscard]] std::string_view name_of(std::string_view word) noexcept {
	return !word.empty() && word.back() == '=' ? word.substr(0, word.size() - 1) : word;
}

[[nodiscard]] bool names(std::string_view words, std::string_view one) noexcept {
	while (!words.empty())
		if (name_of(take(words, ' ')) == one)
			return true;
	return false;
}

// Git's output as words with a space between them. False when it is anything
// but option and subcommand names.
[[nodiscard, gnu::cold]] bool read_words(std::string_view output, tl::small_string& into) {
	for (std::size_t at = 0; at < output.size();) {
		const std::size_t from = output.find_first_not_of(" \n", at);
		if (from == std::string_view::npos)
			break;
		at = std::min(output.find_first_of(" \n", from), output.size());
		const std::string_view word = output.substr(from, at - from);
		if (word == "--")
			continue;
		const std::string_view name = name_of(word);
		if (name.empty() || (name.size() != word.size() && name.front() != '-'))
			return false;
		for (const char c : name)
			if ((c < 'a' || c > 'z') && (c < 'A' || c > 'Z') && (c < '0' || c > '9') && c != '-')
				return false;
		if (!into.empty())
			into.push_back(' ');
		into.append(word);
	}
	return true;
}

// The section `=name` of lesh's own text; empty for none.
[[nodiscard]] std::string_view section(std::string_view name) {
	tl::small_string head{"\n="};
	head.append(name);
	head.push_back('\n');
	const std::string_view all = git_option_table();
	const std::size_t at = all.find(std::string_view{head}.substr(name.empty() ? 1 : 0));
	if (at == std::string_view::npos)
		return {};
	const std::string_view rest = all.substr(at + head.size() - (name.empty() ? 1 : 0));
	return rest.substr(0, rest.find("\n="));
}

// What git said about one subcommand, or the list of builtins.
struct answer {
	enum class status : std::uint8_t {
		unasked,
		owed,   // in the queue
		none,   // it was asked, or will not be
		known,
	};
	status is = status::unasked;
	// Every option git takes is named, the ones it hides from its own completion
	// among them. An old git cannot say.
	bool whole = false;
	bool unsaved = false;
	tl::small_string words;
};

// One subcommand's node, made from the two sources.
class node_writer {
public:
	node_writer(spec::builder& into, spec::index at, const answer* git, const spec::command_spec* fish,
	            spec::index fish_node)
		: _b(into), _at(at), _git(git != nullptr && git->is == answer::status::known ? git : nullptr),
		  _fish(fish), _fish_node(fish_node) {
		if (_git == nullptr)
			return;
		std::string_view words{_git->words};
		for (std::uint32_t i = 0; !words.empty(); ++i) {
			const std::string_view word = take(words, ' ');
			// Sorted as they come: there are at most two hundred, and a sort of
			// their own is several KB of code.
			const std::string_view name = name_of(word);
			_words.insert(first_past(name, true), told{name, i, word.back() == '=', false});
			_names_subcommands |= word.front() != '-';
		}
	}

	// The lines of `text` up to the first `+`; `each_child` gets every `+` line
	// with the lines after it.
	template <typename Child>
	void lines(std::string_view text, Child&& each_child) {
		while (!text.empty()) {
			if (text.front() == '+') {
				const std::size_t end = text.find("\n+");
				std::string_view rest = text.substr(0, end);
				text.remove_prefix(end == std::string_view::npos ? text.size() : end + 1);
				std::string_view head = take(rest, '\n');
				head.remove_prefix(1);
				const std::string_view name = take(head, '|');
				told* const known = find(name);
				if (known != nullptr)
					known->used = true;
				// A git that lists its subcommands and not this one has not got it.
				else if (_names_subcommands)
					continue;
				each_child(name, head, rest);
				continue;
			}
			line(take(text, '\n'));
		}
	}

	// What only git named: the options, and the subcommands to `each_child`.
	template <typename Child>
	void others(Child&& each_child) {
		for (const told& one : _words) {
			if (one.used)
				continue;
			if (one.name.front() != '-') {
				each_child(one.name);
				continue;
			}
			std::uint8_t flags = 0;
			std::string_view description = in_fish(one.name);
			// THE OTHER SIDE of an option git named before it: `--no-quiet` is
			// one, and `--verify` where the option itself is `--no-verify`.
			_text.assign("--");
			if (starts_with(one.name, "--no-"))
				_text.append(one.name.substr(5));
			else
				_text.append("no-").append(one.name.substr(2));
			if (const told* const other = find(_text); other != nullptr && other->order < one.order) {
				if (starts_with(one.name, "--no-"))
					flags = spec::option_no_form;
				if (description.empty()) {
					_text.insert(0, "the opposite of ");
					description = _text;
				}
			}
			spec::index value = spec::kNone;
			if (one.takes_value) {
				value = _b.value(spec::file);
				flags |= spec::option_joins_value;
			}
			_b.option(_at, {one.name}, description, value, flags);
		}
	}

	// Whether the options are all known now: git named them, and lesh's text says
	// that what it names is everything.
	[[nodiscard]] bool settled() const noexcept {
		return _git != nullptr && _git->whole && !_partial;
	}

private:
	struct told {
		std::string_view name;
		std::uint32_t order = 0;
		bool takes_value = false;
		bool used = false;  // described, or not to be offered
	};

	// The first word that sorts after `name`, or - not `past_equal` - with it.
	[[nodiscard]] told* first_past(std::string_view name, bool past_equal) noexcept {
		std::size_t low = 0;
		std::size_t high = _words.size();
		while (low < high) {
			const std::size_t middle = low + (high - low) / 2;
			const std::string_view here = _words[middle].name;
			if (here < name || (past_equal && here == name))
				low = middle + 1;
			else
				high = middle;
		}
		return _words.data() + low;
	}

	[[nodiscard]] told* find(std::string_view name) noexcept {
		told* const at = first_past(name, false);
		return at != _words.end() && at->name == name ? at : nullptr;
	}

	// More than one row may carry a name: git lists some options twice.
	void use(std::string_view name) noexcept {
		for (told* at = find(name); at != nullptr && at != _words.end() && at->name == name; ++at)
			at->used = true;
	}

	[[nodiscard]] std::string_view in_fish(std::string_view name) const noexcept {
		if (_fish == nullptr || _fish_node == spec::kNone)
			return {};
		std::size_t joined = 0;
		const spec::index found = _fish->find_option(_fish_node, name, joined);
		return found == spec::kNone ? std::string_view{}
		                            : _fish->view(_fish->option_at(found).description);
	}

	void line(std::string_view text) {
		switch (text.empty() ? '\0' : text.front()) {
			case '\0':
				return;
			case '&': {
				tl::small_string part{"."};
				part.append(text.substr(1));
				lines(section(part), [](std::string_view, std::string_view, std::string_view) {});
				return;
			}
			case '^':
				text.remove_prefix(1);
				while (!text.empty())
					use(take(text, ' '));
				return;
			case '@':
				operands(text.substr(1));
				return;
			default:
				if (text == "?")
					_partial = true;
				else
					option(text);
		}
	}

	void operands(std::string_view text) {
		while (!text.empty()) {
			const spec::index v = value(take(text, ' '));
			if (text.empty())
				_b.rest(_at, v);
			else
				_b.positional(_at, v);
		}
	}

	[[nodiscard]] spec::index value(std::string_view text) {
		if (text.find(',') != std::string_view::npos) {
			const spec::index made = _b.value(0, "WORD");
			while (!text.empty())
				_b.choice(made, take(text, ','));
			return made;
		}
		struct place {
			std::string_view name;
			spec::sources from;
		};
		constexpr place kPlaces[] = {
			{"FILE", spec::file},
			{"DIR", spec::directory},
			{"LOCAL", spec::branch},
			{"BRANCH", spec::branch | spec::remote_branch},
			{"TAG", spec::tag},
			{"REF", spec::branch | spec::remote_branch | spec::tag},
			{"REMOTE", spec::remote},
		};
		spec::sources from = 0;
		for (std::string_view left = text; !left.empty();) {
			const std::string_view word = take(left, '+');
			for (const place& one : kPlaces)
				if (one.name == word)
					from |= one.from;
		}
		return _b.value(from, text);
	}

	void option(std::string_view text) {
		std::uint8_t flags = 0;
		bool listed = !_partial;
		for (;; text.remove_prefix(1)) {
			if (text.front() == '*')
				flags |= spec::option_repeatable;
			else if (text.front() == '~')
				flags |= spec::option_no_form;
			else if (text.front() == '?')
				listed = false;
			else
				break;
		}
		std::string_view spelled = take(text, '|');
		spec::index takes = spec::kNone;
		if (const std::size_t equals = spelled.find('='); equals != std::string_view::npos) {
			std::string_view what = spelled.substr(equals + 1);
			std::size_t end = equals;
			if (spelled[equals - 1] == '[') {
				flags |= spec::option_value_optional;
				what.remove_suffix(1);
				--end;
			} else {
				flags |= spec::option_joins_value;
			}
			takes = value(what);
			spelled = spelled.substr(0, end);
		}
		std::string_view kept[4];
		std::size_t count = 0;
		bool any_long = false;
		bool any_kept = false;
		while (!spelled.empty() && count < std::size(kept)) {
			const std::string_view name = take(spelled, ' ');
			const bool is_long = starts_with(name, "--");
			any_long |= is_long;
			// GIT DECIDES what it takes, where it named everything. It never names
			// the short ones, which go with their long one.
			if (is_long && listed && _git != nullptr && _git->whole && find(name) == nullptr)
				continue;
			use(name);
			any_kept |= is_long;
			kept[count++] = name;
		}
		if (count != 0 && any_kept == any_long)
			_b.option(_at, std::span<const std::string_view>{kept, count}, text, takes, flags);
	}

	spec::builder& _b;
	spec::index _at;
	const answer* _git;
	const spec::command_spec* _fish;
	spec::index _fish_node;
	tl::vector<told> _words;  // sorted by name
	tl::small_string _text;
	bool _names_subcommands = false;
	bool _partial = false;
};

// FISH'S OPTIONS BESIDE LESH'S: those that `ours` has not got. Only the names of
// options come this way.
class added_options final : public provider_sink {
public:
	added_options(provider_sink& to, const spec::command_spec& ours, spec::index node,
	              bool settled) noexcept
		: _to(to), _ours(ours), _node(node), _settled(settled) {}

	void add(std::string_view label, leshper::pager_kind kind, std::string_view description,
	         leshper::pager_origin origin) override {
		std::size_t joined = 0;
		if (_settled && starts_with(label, "--"))
			return;  // git has not got it
		if (_ours.find_option(_node, label, joined) == spec::kNone)
			_to.add(label, kind, description, origin);
	}
	void add_replacement(std::string_view, leshper::pager_kind, std::string_view) override {}
	void narrow(std::size_t) override {}
	void files() override {}
	void leave_to_key() override {}
	void answer_depends_on_word() override {}
	void directories() override {}
	void directories_in(std::string_view) override {}
	void commands() override {}
	void delegate(const provider_request&, std::size_t) override {}
	[[nodiscard]] lesh_registry* editor_registry() const noexcept override {
		return _to.editor_registry();
	}

private:
	provider_sink& _to;
	const spec::command_spec& _ours;
	spec::index _node;
	bool _settled;
};

// `stash push` for that node; empty for git itself.
[[nodiscard]] tl::small_string path_of(const spec::command_spec& of, spec::index node) {
	tl::small_string path;
	for (; node != 0; node = of.at(node).parent) {
		if (!path.empty())
			path.insert(0, " ");
		path.insert(0, of.view(of.at(node).name));
	}
	return path;
}

} // namespace

struct git_completion::state {
	LESH_TL_CLASS_HEAP

	tl::unique<spec::command_spec> spec;  // null: to be built
	// The subcommands lines have named, `stash` and `stash push`: these are
	// built whole, the rest are names.
	tl::vector<tl::small_string> open;
	tl::vector<tl::small_string> settled;  // those whose options are all known
	tl::name_table<answer> answers;
	tl::vector<tl::small_string> queue;
	tl::small_string asked;     // the question git is working on; empty for none
	bool plainly = false;       // it is put the way an old git understands
	bool outdated = false;      // another git was found meanwhile

	// The git `$PATH` finds.
	bool located = false;
	tl::small_string program;
	source_stamp stamp;
	spec_cache cache;

	void locate(const shell_knowledge* knowledge);
	const answer& want(std::string_view path, const git_completion& owner);
	void build(const spec::command_spec* fish);
	void write(spec::builder& b, spec::index at, std::string_view path, std::string_view text,
	           const spec::command_spec* fish, spec::index fish_node);
	[[nodiscard]] bool is_open(std::string_view path) const noexcept {
		return std::find(open.begin(), open.end(), path) != open.end();
	}
	[[nodiscard]] bool may_ask(std::string_view path) const;
	bool put(std::string_view path, const git_completion& owner);
	void save(std::string_view path, answer& one);
};

git_completion::git_completion() noexcept = default;
git_completion::~git_completion() = default;

void git_completion::command_boundary() noexcept {
	if (_state != nullptr)
		_state->located = false;
}

[[gnu::cold]] void git_completion::state::locate(const shell_knowledge* knowledge) {
	if (located || knowledge == nullptr)
		return;
	located = true;
	tl::small_string found;
	source_stamp now;
	std::string_view path;
	if (knowledge->path(path)) {
		while (!path.empty()) {
			const std::string_view directory = take(path, ':');
			// A `git` lying in the current directory is not ours to run.
			if (directory.empty() || directory.front() != '/')
				continue;
			found.assign(directory).append("/git");
			if (stamp_file(found.c_str(), now) && ::access(found.c_str(), X_OK) == 0)
				break;
			found.clear();
		}
	}
#ifdef __APPLE__
	// `/usr/bin/git` STANDS FOR ANOTHER: the one of the developer tools in use.
	// It stays the same file when they change, and without any it opens a dialog.
	if (found == "/usr/bin/git") {
		found.clear();
		for (const std::string_view one : {"/var/db/xcode_select_link/usr/bin/git",
		                                   "/Applications/Xcode.app/Contents/Developer/usr/bin/git",
		                                   "/Library/Developer/CommandLineTools/usr/bin/git"}) {
			tl::small_string real{one};
			if (stamp_file(real.c_str(), now)) {
				found = std::move(real);
				break;
			}
		}
	}
#endif
	if (!cache.enabled()) {
		std::string_view xdg;
		std::string_view home;
		(void)knowledge->variable("XDG_CACHE_HOME", xdg);
		(void)knowledge->variable("HOME", home);
		cache = spec_cache{spec_cache::directory_for(xdg, home)};
	}
	if (found == program
	    && (found.empty()
	        || (now.inode == stamp.inode && now.device == stamp.device && now.size == stamp.size
	            && now.mtime_sec == stamp.mtime_sec && now.mtime_nsec == stamp.mtime_nsec)))
		return;
	program = std::move(found);
	stamp = now;
	answers.clear();
	queue.clear();
	open.clear();  // so that this git is asked about each again
	outdated = !asked.empty();
	spec = nullptr;
}

namespace {

// `stash push` as the cache names it: `git-stash-push`.
void entry_name(std::string_view path, tl::small_string& into) {
	into.assign("git");
	if (path == kBuiltins)
		return;
	into.push_back('-');
	for (const char c : path)
		into.push_back(c == ' ' ? '-' : c);
}

} // namespace

const answer& git_completion::state::want(std::string_view path, const git_completion& owner) {
	answer& one = answers[path];
	// A typed word becomes a file name in the cache, so one with a slash does not go on.
	if (one.is != answer::status::unasked || program.empty() || !cache.enabled()
	    || path.find('/') != std::string_view::npos)
		return one;
	tl::small_string name;
	entry_name(path, name);
	// The words are kept as the description of a spec with nothing else in it,
	// after a sign that says whether they are all of them.
	if (const auto kept = cache.load(kKind, name, kProducer, program, stamp, {}); kept != nullptr) {
		const std::string_view text = kept->view(kept->at(0).description);
		one.whole = starts_with(text, "+");
		one.words.assign(text.substr(1));
		one.is = answer::status::known;
		spec = nullptr;
	} else if (owner._run != nullptr) {
		one.is = answer::status::owed;
		queue.emplace_back(path);
		if (owner._owe != nullptr)
			owner._owe(owner._owe_userdata);
	}
	return one;
}

void git_completion::state::build(const spec::command_spec* fish) {
	spec::builder b{"git"};
	settled.clear();
	write(b, spec::builder::root, {}, section({}), fish, fish == nullptr ? spec::kNone : 0);
	spec = b.finish();
}

void git_completion::state::write(spec::builder& b, spec::index at, std::string_view path,
                                  std::string_view text, const spec::command_spec* fish,
                                  spec::index fish_node) {
	const bool root = path.empty();
	const answer* const git = root ? nullptr : answers.find(path);
	node_writer node{b, at, git, fish, fish_node};
	tl::small_string below;
	const auto child = [&](std::string_view name, std::string_view description,
	                       std::string_view inside, std::uint8_t flags) {
		const spec::index made = b.subcommand(at, name, description);
		below.assign(path);
		if (!root)
			below.push_back(' ');
		below.append(name);
		if (!is_open(below)) {
			b.set_node_flags(made, flags | spec::node_deferred);
			return;
		}
		b.set_node_flags(made, flags);
		const tl::small_string whole{below};  // `below` is the next child's
		if (inside.empty())
			b.rest(made, b.value(spec::file, "PATH"));
		write(b, made, whole, inside, fish,
		      fish_node == spec::kNone ? spec::kNone : fish->find_child(fish_node, name));
	};
	// A subcommand with no operand named here takes paths, as far as we know.
	if (root || (!text.empty() && text.front() != '@' && text.find("\n@") == std::string_view::npos))
		b.rest(at, b.value(spec::file, "PATH"));
	node.lines(text, [&](std::string_view name, std::string_view description, std::string_view inside) {
		child(name, description, root ? section(name) : inside, 0);
	});
	node.others([&](std::string_view name) { child(name, {}, {}, 0); });
	if (node.settled() && !text.empty())
		settled.emplace_back(path);
	if (!root)
		return;
	// THE OTHER BUILTINS are not offered, but a line that names one is about it.
	const answer* const builtins = answers.find(kBuiltins);
	if (builtins == nullptr || builtins->is != answer::status::known)
		return;
	const std::string_view described = section({});
	for (std::string_view words{builtins->words}; !words.empty();) {
		const std::string_view name = take(words, ' ');
		below.assign("\n+").append(name).push_back('|');
		if (described.find(below) == std::string_view::npos)
			child(name, {}, {}, spec::node_hidden);
	}
}

bool git_completion::complete(const provider_request& request, provider_sink& sink) const {
	if (_state == nullptr)
		const_cast<git_completion*>(this)->_state = tl::make_unique<state>();
	state& s = *_state;
	s.locate(request.knowledge);
	const spec::command_spec* const fish =
		_fish == nullptr ? nullptr : _fish->spec("git", request.knowledge);

	// THE SUBCOMMANDS ON THE LINE are built when a line first names them.
	spec::position at;
	for (;;) {
		if (s.spec == nullptr)
			s.build(fish);
		spec::resolve(*s.spec, request.words, request.current, at);
		if (at.deferred == spec::kNone) {
			// An option after a word that is no subcommand we know. Perhaps it is
			// a builtin; the list says so, and it may be here from the cache.
			if (at.node == 0 && at.operand != 0 && at.what != spec::position::kind::operand
			    && s.want(kBuiltins, *this).is == answer::status::known && s.spec == nullptr)
				continue;
			break;
		}
		const tl::small_string path = path_of(*s.spec, at.deferred);
		s.open.push_back(path);
		s.spec = nullptr;
		(void)s.want(kBuiltins, *this);
		const std::size_t space = std::string_view{path}.find(' ');
		if (space == std::string_view::npos
		    || std::find(std::begin(kNested), std::end(kNested),
		                 std::string_view{path}.substr(0, space))
		           != std::end(kNested))
			(void)s.want(path, *this);
	}
	if (at.node == 0 && at.operand != 0 && at.what != spec::position::kind::operand) {
		// Such an option is not git's own.
		if (s.want(kBuiltins, *this).is != answer::status::known)
			for (std::size_t i = 1; i < request.current; ++i) {
				spec::resolve(*s.spec, request.words, i, at);
				if (at.subcommand) {
					if (at.what == spec::position::kind::operand)
						(void)s.want(request.words[i], *this);
					break;
				}
			}
		return false;
	}
	if (at.what == spec::position::kind::option_value && fish != nullptr) {
		// Only the name of the value is known here, or not even that.
		const spec::value& v = s.spec->value_at(s.spec->option_at(at.option).value);
		if (v.choice_count == 0 && (v.from == 0 || v.placeholder.empty()))
			return false;
	}
	if (!complete_from_spec(*s.spec, request, sink))
		return false;
	if (at.what == spec::position::kind::option_name && fish != nullptr) {
		const bool settled = std::find(s.settled.begin(), s.settled.end(), path_of(*s.spec, at.node))
		                     != s.settled.end();
		added_options added{sink, *s.spec, at.node, settled};
		(void)complete_from_spec(*fish, request, added);
	}
	return true;
}

bool git_completion::state::may_ask(std::string_view path) const {
	if (path == kBuiltins)
		return true;
	const auto has = [&](std::string_view of, std::string_view name) {
		const answer* const one = answers.find(of);
		return one != nullptr && one->is == answer::status::known && names(one->words, name);
	};
	const std::size_t space = path.find(' ');
	const std::string_view first = path.substr(0, space);
	return has(kBuiltins, first)
	       && (space == std::string_view::npos || has(first, path.substr(space + 1)));
}

// Puts one question to git. The environment is what a repository's own settings,
// a trace file or a prompt could come in by.
[[gnu::cold]] bool git_completion::state::put(std::string_view path, const git_completion& owner) {
	// The empty repository, whose directory is the working tree too.
	tl::small_string where{cache.directory()};
	where.append("/git.repo");
	for (const std::string_view part : {"/objects", "/refs"}) {
		tl::small_string directory{where};
		directory.append(part);
		if (!make_directories(directory))
			return false;
	}
	tl::small_string head{where};
	head.append("/HEAD");
	if (const int fd = ::open(head.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600); fd >= 0) {
		constexpr std::string_view kHead = "ref: refs/heads/main\n";
		const bool written = ::write(fd, kHead.data(), kHead.size()) == static_cast<::ssize_t>(kHead.size());
		::close(fd);
		if (!written) {
			(void)::unlink(head.c_str());
			return false;
		}
	}

	lua::run_spec run;
	run.argv.push_back(program);
	run.argv.emplace_back("--no-pager");
	if (path == kBuiltins) {
		run.argv.emplace_back("--list-cmds=parseopt");
	} else {
		for (std::string_view words = path; !words.empty();)
			run.argv.emplace_back(take(words, ' '));
		run.argv.emplace_back(plainly ? "--git-completion-helper" : "--git-completion-helper-all");
	}
	const auto set = [&](std::string_view name, std::string_view value) {
		run.env.emplace_back(tl::small_string{name}, tl::small_string{value});
	};
	set("GIT_DIR", where);
	set("GIT_WORK_TREE", where);
	set("GIT_OPTIONAL_LOCKS", "0");
	set("GIT_TERMINAL_PROMPT", "0");
	set("GIT_CONFIG_NOSYSTEM", "1");
	set("GIT_CONFIG_GLOBAL", "/dev/null");
	for (const std::string_view name :
	     {"GIT_COMMON_DIR", "GIT_INDEX_FILE", "GIT_OBJECT_DIRECTORY", "GIT_NAMESPACE",
	      "GIT_ALTERNATE_OBJECT_DIRECTORIES", "GIT_CONFIG_PARAMETERS", "GIT_CONFIG_COUNT", "GIT_TRACE",
	      "GIT_TRACE_SETUP", "GIT_TRACE2", "GIT_TRACE2_EVENT", "GIT_TRACE2_PERF"})
		run.env.emplace_back(tl::small_string{name}, std::nullopt);
	run.cwd = where;
	run.capture_stderr = false;
	run.own_group = true;
	run.timeout = kSeconds;
	run.max_bytes = kMostOutput;
	return owner._run(owner._runner, run, &git_completion::answered,
	                  const_cast<git_completion*>(&owner));
}

[[gnu::cold]] bool git_completion::step() {
	if (_state == nullptr)
		return false;
	state& s = *_state;
	bool saved = false;
	s.answers.for_each([&](std::string_view path, answer& one) {
		if (saved || !one.unsaved)
			return;
		s.save(path, one);
		saved = true;
	});
	if (saved)
		return true;
	if (!s.asked.empty() || s.queue.empty())
		return false;
	const tl::small_string path = std::move(s.queue.front());
	s.queue.erase(s.queue.begin());
	answer& one = s.answers[path];
	one.is = answer::status::none;
	s.plainly = false;
	if (s.may_ask(path) && s.put(path, *this))
		s.asked = path;
	return true;
}

[[gnu::cold]] void git_completion::answered(void* self, const lua::run_outcome& outcome) {
	git_completion& me = *static_cast<git_completion*>(self);
	state& s = *me._state;
	const tl::small_string path = std::move(s.asked);
	s.asked.clear();
	const auto more = [&] {
		if (me._owe != nullptr)
			me._owe(me._owe_userdata);
	};
	if (s.outdated) {
		s.outdated = false;
		return more();
	}
	answer& one = s.answers[path];
	const bool ran = outcome.signal == 0 && !outcome.timed_out && !outcome.truncated
	                 && !outcome.interrupted;
	tl::small_string words;
	if (ran && outcome.code == 0 && read_words(outcome.out, words)) {
		one.words = std::move(words);
		one.whole = !s.plainly;
		one.is = answer::status::known;
		one.unsaved = true;
		s.spec = nullptr;
	} else if (ran && outcome.code != 0 && !s.plainly && path != kBuiltins) {
		// Before git 2.27 there is only the shorter list.
		s.plainly = true;
		if (s.put(path, me)) {
			s.asked = path;
			return;
		}
	}
	more();
}

[[gnu::cold]] void git_completion::state::save(std::string_view path, answer& one) {
	one.unsaved = false;
	tl::small_string text{one.whole ? "+" : "-"};
	text.append(one.words);
	tl::small_string name;
	entry_name(path, name);
	spec::builder b{name, text};
	cache.store(kKind, name, kProducer, program, stamp, *b.finish(), {});
}

} // namespace lesh::ui
