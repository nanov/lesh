#include "ui/git_completion.h"

#include "lua/run.h"
#include "spec/command_spec.h"
#include "ui/fish_completion.h"
#include "ui/git_options.h"
#include "ui/git_refs.h"
#include "ui/spec_cache.h"
#include "ui/spec_completion.h"
#include "substrate/file_watch.h"
#include "leshtl/inline_vector.h"
#include "leshtl/name_table.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"

#include <algorithm>
#include <cstdint>
#include <fcntl.h>
#include <initializer_list>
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
			{"STASH", spec::stash},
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
	git_changes changed;
	bool asking_changes = false;

	// The line with git's own alias in place (#407), and `-C` worked out.
	tl::vector<std::string_view> words;
	tl::vector<std::string_view> before;  // those of the alias before
	tl::small_string alias_text;
	tl::small_string directory;

	// The git `$PATH` finds.
	bool located = false;
	tl::small_string program;
	source_stamp stamp;
	spec_cache cache;
	// On a disk that may not answer (#477): the cache's, else null; and whether the
	// completion that runs may read it.
	slow_paths* slow_cache = nullptr;
	bool cache_answers = true;
	bool program_slow = false;
	const spec::command_spec* built_with = nullptr;

	// Whether an entry may be written now.
	[[nodiscard]] bool may_write() {
		return slow_cache == nullptr || slow_cache->settled(cache.directory());
	}
	void locate(const provider_request& request);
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
	if (_state == nullptr)
		return;
	_state->located = false;
	_state->changed.command_boundary();
}

void git_completion::set_clock(git_changes::clock_fn now) {
	if (_state == nullptr)
		_state = tl::make_unique<state>();
	_state->changed.set_clock(now);
}

[[gnu::cold]] void git_completion::state::locate(const provider_request& request) {
	const shell_knowledge* const knowledge = request.knowledge;
	if (located || knowledge == nullptr)
		return;
	located = true;
	tl::small_string found;
	source_stamp now;
	std::string_view path;
	// A SLOW DISK'S GIT ONLY WHEN THERE IS NO OTHER (#474).
	const bool any = knowledge->path(path);
	for (const bool local : {true, false}) {
		for (std::string_view rest = any && found.empty() ? path : std::string_view{}; !rest.empty();) {
			const std::string_view directory = take(rest, ':');
			// A `git` lying in the current directory is not ours to run.
			if (directory.empty() || directory.front() != '/')
				continue;
			found.assign(directory).append("/git");
			const bool here = request.slow == nullptr || request.slow->local(found);
			if (here != local || (!here && !request.may_read(found))) {
				// To be looked for again when the child has said.
				located = located && here != local;
				found.clear();
				continue;
			}
			if (stamp_file(found.c_str(), now) && ::access(found.c_str(), X_OK) == 0) {
				program_slow = !here;
				break;
			}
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
			if (request.may_read(real) && stamp_file(real.c_str(), now)) {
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
		if (request.slow != nullptr && request.slow->table().spelled_on(cache.directory()) != nullptr)
			slow_cache = request.slow;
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

// A PROGRAM ON A SERVER is read by whoever starts it, and a spawn does that on the
// thread that spawns (#477).
[[gnu::cold]] void start_from_a_shell(lua::run_spec& run) {
	tl::vector<tl::small_string> argv;
	for (const std::string_view word : {"/bin/sh", "-c", "exec \"$0\" \"$@\""})
		argv.emplace_back(word);
	for (tl::small_string& word : run.argv)
		argv.push_back(std::move(word));
	run.argv = std::move(argv);
}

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
	if (one.is != answer::status::unasked || program.empty() || !cache.enabled() || !cache_answers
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

git_completion::state& git_completion::state_for(const provider_request& request) const {
	if (_state == nullptr)
		const_cast<git_completion*>(this)->_state = tl::make_unique<state>();
	_state->locate(request);
	return *_state;
}

// ---------------------------------------------------------------------------
// The files that changed (#475)
// ---------------------------------------------------------------------------

namespace {

constexpr std::string_view kDot = ".";
constexpr spec::sources kCommits = spec::branch | spec::remote_branch | spec::tag;
constexpr std::initializer_list<std::string_view> kMoves = {"--soft", "--mixed", "--hard", "--merge",
                                                            "--keep"};
// More words than this on the line and the files are the ordinary ones.
constexpr std::size_t kMostWords = 256;

// The directory git is to work in, from the options in front of the subcommand.
// False when they name another repository, or a directory only the shell can work
// out. `at` is left at the subcommand.
[[nodiscard]] bool read_place(const provider_request& request, git_changes::place& where,
                              tl::small_string& home,
                              tl::inline_vector<std::string_view, 4>& inside, std::size_t& at) {
	if (request.knowledge != nullptr)
		(void)request.knowledge->variable("PWD", where.directory);
	for (at = 1; at < request.current; ++at) {
		const std::string_view word = request.words[at];
		if (word.empty() || word.front() != '-')
			break;
		if (starts_with(word, "--git-dir") || starts_with(word, "--work-tree") || word == "--bare")
			return false;
		if (word == "-c" || word == "--config-env" || word == "--namespace") {
			++at;
			continue;
		}
		if (word != "-C")
			continue;
		std::string_view value = request.word(++at);
		if (at >= request.current || value.find_first_of("$`*?[") != std::string_view::npos)
			return false;
		if (value.substr(0, 1) == "~") {
			std::string_view of;
			if (!home.empty() || (value.size() > 1 && value[1] != '/') || request.knowledge == nullptr
			    || !request.knowledge->variable("HOME", of))
				return false;
			home.assign(of).append(value.substr(1));
			value = home;
		}
		inside.push_back(value);
	}
	where.inside = {inside.data(), inside.size()};
	return at < request.current;
}

// `./a/` as git_changes names it: `a`.
[[nodiscard]] std::string_view plain_path(std::string_view path) noexcept {
	while (starts_with(path, "./"))
		path.remove_prefix(2);
	while (path.size() > 1 && path.back() == '/')
		path.remove_suffix(1);
	return path.empty() ? kDot : path;
}

// Whether `named`, on the line already, takes `path` with it.
[[nodiscard]] bool covers(std::string_view named, std::string_view path) noexcept {
	named = plain_path(named);
	const auto climbs = [](std::string_view& from) {
		std::size_t count = 0;
		for (; from == ".." || starts_with(from, "../"); ++count)
			from.remove_prefix(from.size() == 2 ? 2 : 3);
		return count;
	};
	if (named == path)
		return true;
	std::string_view below = named == kDot ? std::string_view{} : named;
	const std::size_t up = climbs(below);
	if (below.empty())
		return climbs(path) <= up;
	return path.size() > named.size() && starts_with(path, named) && path[named.size()] == '/';
}

[[nodiscard]] std::string_view what_happened(char letter, bool submodule) noexcept {
	switch (letter) {
		case 'A': case '?': return "new";
		case 'D': return "deleted";
		case 'T': return "type changed";
		case 'U': return "conflict";
		default: return submodule ? "new commits" : "modified";
	}
}

} // namespace

// WHAT EACH SUBCOMMAND TAKES, checked against git 2.56. One that would fail on a
// file, or destroy it (`restore` empties one added with `-N`), is not offered it.
git_completion::changes git_completion::offer_changes(const provider_request& request,
                                                      const spec::position& at,
                                                      provider_sink& sink) const {
	state& s = *_state;
	const spec::command_spec& spec = *s.spec;
	const tl::small_string command = path_of(spec, at.node);
	const auto used = [&](std::string_view name) {
		std::size_t joined = 0;
		const spec::index found = spec.find_option(at.node, name, joined);
		return found != spec::kNone && at.was_used(found);
	};
	const auto any = [&](std::initializer_list<std::string_view> names) {
		return std::any_of(names.begin(), names.end(), used);
	};
	// THESE MOVE THE BRANCH and take a commit, no file. With `--mixed` git still
	// takes files, and warns against it.
	if (command == "reset" && any(kMoves)) {
		if (at.operand == 0 && !at.options_ended)
			offer_sources(kCommits, request, sink);
		return changes::offered;
	}
	if (_run == nullptr || s.program.empty() || request.current > kMostWords)
		return changes::not_here;

	bool tree = false;       // changed since it was staged
	bool index = false;      // staged
	bool fresh = false;      // files git does not know
	bool conflicts = false;
	bool gone = true;        // deleted ones too
	bool overwrites = false; // puts the file back
	bool dot = false;
	bool refs = false;       // a commit may stand here as well
	bool all_files = false;
	if (command == "add") {
		if (any({"--force", "--refresh", "--renormalize", "--chmod"}))
			return changes::not_here;
		tree = conflicts = dot = true;
		fresh = !any({"--update", "--patch"});
	} else if (command == "restore") {
		index = used("--staged");
		tree = !index || used("--worktree");
		conflicts = !tree || any({"--ours", "--theirs", "--merge", "--conflict"});
		overwrites = dot = true;
	} else if (command == "checkout" && at.options_ended) {
		tree = overwrites = true;
		conflicts = any({"--ours", "--theirs", "--merge", "--conflict"});
	} else if (command == "diff") {
		if (any({"--no-index", "--merge-base"}))
			return changes::not_here;
		index = any({"--cached", "--staged"});
		tree = !index;
		conflicts = true;
		// Without a `--` git takes the name of a file that is gone for a commit's.
		gone = at.options_ended;
		refs = !at.options_ended;
	} else if (command == "reset") {
		// NO `.` FIRST: `git reset` alone takes everything back, and the first
		// word is as often a commit.
		index = conflicts = true;
		// Only the first word is looked at, and only without a `--`.
		gone = at.options_ended || at.operand != 0;
		refs = !gone;
	} else if (command == "stash push") {
		if (used("--all"))
			return changes::not_here;
		index = true;
		tree = !used("--staged");
		fresh = used("--include-untracked");
		overwrites = true;
	} else if (command == "commit") {
		tree = index = true;
	} else if (command == "rm") {
		all_files = true;  // and those the listing cannot have
	} else {
		return changes::not_here;
	}
	if (any({"--source", "--pathspec-from-file"}))
		return changes::not_here;

	git_changes::place where;
	tl::small_string home;
	tl::inline_vector<std::string_view, 4> inside;
	std::size_t subcommand_at = 0;
	if (!read_place(request, where, home, inside, subcommand_at))
		return changes::not_here;
	// Git starts there. A server's files are a key's to read (#453).
	if (!request.may_read(where.directory, true))
		return changes::not_here;

	// What the line names already, and whether one of them is a commit: then it is
	// no longer the changes since the last one that are asked about.
	tl::vector<std::string_view> named;
	std::size_t before_dashes = 0;
	for (std::size_t i = subcommand_at + 1; i < request.current; ++i) {
		spec::position there;
		spec::resolve(spec, request.words, i, there);
		if (there.node != at.node || there.what != spec::position::kind::operand)
			continue;
		if (there.operand == 0 && spec.find_child(at.node, request.words[i]) != spec::kNone)
			continue;
		named.push_back(request.words[i]);
		if (!there.options_ended)
			before_dashes = named.size();
	}
	if (command == "checkout" && before_dashes != 0)
		return changes::not_here;

	const bool from_head =
		command == "reset" && before_dashes != 0 && (named[0] == "HEAD" || named[0] == "@");

	const git_changes::verdict said = s.changed.ask(where, request.waits, request.open);
	if (s.changed.owed() && _owe != nullptr)
		_owe(_owe_userdata);
	if (said == git_changes::verdict::files)
		return changes::not_here;
	if (said == git_changes::verdict::waiting) {
		sink.wait();
		return changes::offered;
	}

	// Git refuses every file while there is no commit to put it back to.
	if (s.changed.unborn()
	    && ((command == "restore" && index) || command == "stash push" || from_head))
		return changes::offered;

	std::size_t perhaps_commits = command == "diff" ? before_dashes : 0;
	if (command == "reset" && !from_head)
		perhaps_commits = std::min<std::size_t>(before_dashes, 1);
	for (std::size_t i = 0; i < perhaps_commits; ++i)
		if (std::none_of(s.changed.changes().begin(), s.changed.changes().end(),
		                 [&](const git_changes::change& one) {
			                 return covers(named[i], s.changed.path(one));
		                 }))
			return changes::not_here;

	bool here = false;
	tl::small_string label;
	// Out of the index and still a file, after `git rm --cached`: git lists it a
	// second time, among those it does not know.
	tl::name_table<bool> unknown;
	if (!gone && std::any_of(s.changed.changes().begin(), s.changed.changes().end(),
	                         [](const git_changes::change& one) { return one.index == 'D'; }))
		for (const git_changes::change& one : s.changed.changes())
			if (one.tree == '?')
				unknown[s.changed.path(one)] = true;
	const auto still_there = [&](std::string_view path) {
		for (;;) {
			if (unknown.find(path) != nullptr)
				return true;
			const std::size_t slash = path.rfind('/');
			if (slash == std::string_view::npos)
				return false;
			path = path.substr(0, slash);
		}
	};
	const bool from_dot = starts_with(request.prefix, "./");
	for (const git_changes::change& one : s.changed.changes()) {
		char letter = '.';
		if (one.tree == '?')
			letter = fresh ? '?' : '.';
		else if (one.tree == 'U')
			letter = conflicts ? 'U' : '.';
		else if (all_files)
			letter = one.tree == 'D' ? 'D' : '.';
		else if (tree && one.tree != '.')
			letter = one.tree;
		else if (index)
			letter = one.index;
		if (letter == '.')
			continue;
		if (!gone && (one.tree == 'D' || (letter == 'D' && !still_there(s.changed.path(one)))))
			continue;
		if (overwrites && (one.submodule || one.tree == 'A'))
			continue;
		// `git rm` has taken it from the index, where stash looks for names.
		if (command == "stash push" && one.index == 'D')
			continue;
		const std::string_view path = s.changed.path(one);
		if (std::any_of(named.begin(), named.end(),
		                [&](std::string_view word) { return covers(word, path); }))
			continue;
		if (path.empty() || path == ".." || (path.size() > 2 && path.substr(path.size() - 3) == "/..")) {
			// The current directory is new, or in one that is: so is all in it.
			here = true;
			sink.files();
			continue;
		}
		const bool above = starts_with(path, "../");
		here |= !above;
		label.clear();
		if (!above && (from_dot || path.front() == ':' || (path.front() == '-' && !at.options_ended)))
			label.append("./");
		label.append(path);
		sink.add(label, one.kind, what_happened(letter, one.submodule));
	}
	if (dot && here) {
		sink.add(kDot, leshper::pager_kind::word,
		         command == "restore" && !tree ? "everything staged here" : "everything changed here");
		sink.put_first(kDot);
	}
	if (refs)
		offer_sources(kCommits, request, sink);
	if (all_files)
		sink.files();
	// Letters that begin nothing that changed: the user means another file.
	else if (!request.prefix.empty())
		sink.files_if_nothing();
	return changes::offered;
}

void git_completion::word_begins(const provider_request& request) {
	git_changes::place where;
	tl::small_string home;
	tl::inline_vector<std::string_view, 4> inside;
	std::size_t at = 0;
	if (_run == nullptr || !read_place(request, where, home, inside, at))
		return;
	const std::string_view command = request.words[at];
	const std::string_view last = request.words[request.current - 1];
	// `commit ` and `diff ` are mostly followed by Enter or by an option; behind a
	// `--` stands a file.
	bool files = command == "add" || command == "restore";
	if (command == "reset")
		files = std::none_of(request.words.begin() + at, request.words.begin() + request.current,
		                     [](std::string_view word) {
			                     return std::find(kMoves.begin(), kMoves.end(), word) != kMoves.end();
		                     });
	const bool perhaps = command == "checkout" || command == "diff" || command == "commit"
	                     || command == "stash" || command == "rm";
	if (last == "--" ? !files && !perhaps : !files || last.substr(0, 1) == "-")
		return;
	if (request.slow != nullptr && !request.slow->local(where.directory))
		return;
	state& s = state_for(request);
	if (s.program.empty())
		return;
	s.changed.ask_ahead(where);
	if (s.changed.owed() && _owe != nullptr)
		_owe(_owe_userdata);
}

namespace {

// AN ALIAS'S WORDS, split as git does it: at blanks, with quotes and backslashes.
// They are put into `text`, which the views are of. False for a quote left open.
[[nodiscard]] bool split_alias(std::string_view value, tl::small_string& text,
                               tl::vector<std::string_view>& words) {
	// As long as `value` at most, so that the views stay.
	const std::size_t begin = text.size();
	text.reserve(begin + value.size());
	std::size_t from = begin;
	char quote = 0;
	bool any = false;
	const auto end_word = [&] {
		if (any)
			words.push_back(std::string_view{text}.substr(from));
		from = text.size();
		any = false;
	};
	for (std::size_t i = 0; i < value.size(); ++i) {
		const char c = value[i];
		if (quote == 0 && (c == ' ' || c == '\t' || c == '\n')) {
			end_word();
			continue;
		}
		any = true;
		if (quote != 0 ? c == quote : c == '"' || c == '\'') {
			quote = quote == 0 ? c : '\0';
			continue;
		}
		if (c == '\\' && quote != '\'' && i + 1 < value.size())
			++i;
		text.push_back(value[i]);
	}
	end_word();
	return quote == 0;
}

} // namespace

bool git_completion::meant(provider_request& request) const {
	state& s = *_state;
	const std::string_view git = request.words[0];
	s.alias_text.clear();
	// Git goes from alias to alias, and refuses one that comes back to itself.
	for (int hops = 0; hops < 8; ++hops) {
		git_changes::place where;
		tl::small_string home;
		tl::inline_vector<std::string_view, 4> inside;
		std::size_t at = 0;
		if (!read_place(request, where, home, inside, at) && at < request.current)
			return false;
		if (!start_directory(request, s.directory))
			return true;
		for (const std::string_view one : where.inside)
			if (!go_to(request, one, s.directory))
				return false;
		request.repository = s.directory;
		if (at >= request.current)
			return true;
		// GIT'S OWN COMMANDS COME FIRST: an alias of such a name does nothing.
		const std::string_view name = request.words[at];
		if (s.spec->find_child(0, name) != spec::kNone)
			return true;
		std::string_view value;
		for (const git_refs::pair& one : request.refs->aliases(request))
			if (std::equal(one.name.begin(), one.name.end(), name.begin(), name.end(),
			               [](char a, char b) { return a == (b >= 'A' && b <= 'Z' ? b + 32 : b); }))
				value = one.value;
		if (value.empty() || value.front() == '!')
			return true;
		std::swap(s.words, s.before);  // `request.words` may be of them
		s.words.clear();
		s.words.push_back(git);
		for (std::size_t i = 1; i < at; ++i)
			s.words.push_back(request.words[i]);
		// The text grows by it, and what is there already must not move.
		if (s.alias_text.capacity() - s.alias_text.size() < value.size()) {
			if (hops != 0)
				return true;
			s.alias_text.reserve(std::max<std::size_t>(value.size() * 2, 4096));
		}
		if (!split_alias(value, s.alias_text, s.words))
			return true;
		for (std::size_t i = at + 1; i <= request.current; ++i)
			s.words.push_back(request.words[i]);
		request.words = {s.words.data(), s.words.size()};
		request.current = s.words.size() - 1;
	}
	return true;
}

bool git_completion::leaves_the_current(const spec::position& at) const {
	const spec::command_spec& spec = *_state->spec;
	if (at.node == 0)
		return false;
	const tl::small_string command = path_of(spec, at.node);
	if (command == "branch") {
		const auto used = [&](std::string_view name) {
			std::size_t joined = 0;
			const spec::index found = spec.find_option(at.node, name, joined);
			return found != spec::kNone && at.was_used(found);
		};
		return used("--delete") || used("-D");
	}
	return command == "switch" || command == "checkout" || command == "merge" || command == "rebase";
}

bool git_completion::offer_names(const provider_request& request, const spec::position& at,
                                 provider_sink& sink) const {
	const spec::command_spec& spec = *_state->spec;
	if (at.node == 0 || at.options_ended || request.refs == nullptr)
		return false;
	const tl::small_string command = path_of(spec, at.node);
	const auto used = [&](std::string_view name) {
		std::size_t joined = 0;
		const spec::index found = spec.find_option(at.node, name, joined);
		return found != spec::kNone && at.was_used(found);
	};
	git_refs& names = *request.refs;
	if (command == "switch") {
		if (used("--orphan"))
			return true;
		// Without one of these it takes a branch and nothing else, and makes one
		// for a branch that only a remote has.
		if (used("--detach") || used("--create") || used("--force-create"))
			names.offer(kCommits, request, sink);
		else
			names.offer_to_switch(request, sink);
		return true;
	}
	if (command == "branch") {
		constexpr std::string_view kOnBranches[] = {"--delete", "-D", "--move", "-M", "--copy", "-C"};
		if (used("--remotes"))
			names.offer(spec::remote_branch, request, sink);
		// `git branch new main`: the second is where it starts.
		else if (at.operand != 0
		         && !std::any_of(std::begin(kOnBranches), std::end(kOnBranches), used))
			names.offer(kCommits, request, sink);
		else
			names.offer(spec::branch, request, sink);
		return true;
	}
	if (command == "tag" && (used("--delete") || used("--verify"))) {
		names.offer(spec::tag, request, sink);
		return true;
	}
	const bool deletes = command == "push" && used("--delete");
	if (at.operand == 0 || !(deletes || command == "fetch" || command == "pull"))
		return false;
	// The branches of the remote that is named.
	for (std::size_t i = 1; i < request.current; ++i) {
		spec::position there;
		spec::resolve(spec, request.words, i, there);
		if (there.node == at.node && there.what == spec::position::kind::operand && there.operand == 0)
			return names.offer_branches_of(request.words[i], request, sink);
	}
	return false;
}

bool git_completion::complete(const provider_request& asked, provider_sink& sink) const {
	state& s = state_for(asked);
	provider_request request = asked;
	const spec::command_spec* const fish =
		_fish == nullptr ? nullptr : _fish->spec("git", request.knowledge, request.slow);

	if (s.slow_cache != nullptr) {
		const bool answers = request.may_read_own(s.cache.directory());
		if (!answers && request.slow->pending())
			return true;
		// What was passed over meanwhile is looked for now.
		if (answers && !s.cache_answers) {
			s.open.clear();
			s.spec = nullptr;
		}
		s.cache_answers = answers;
	}
	// The fish file may have come later than the rest.
	if (std::exchange(s.built_with, fish) != fish)
		s.spec = nullptr;
	if (s.spec == nullptr)
		s.build(fish);
	if (request.refs != nullptr && !meant(request))
		request.refs = nullptr;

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
	request.current_last = leaves_the_current(at);
	if (at.what == spec::position::kind::operand && !at.subcommand
	    && (offer_names(request, at, sink) || offer_changes(request, at, sink) == changes::offered))
		return true;
	if (!complete_from_spec(*s.spec, request, sink))
		return false;
	if (at.what == spec::position::kind::operand && at.subcommand && at.node == 0
	    && request.refs != nullptr)
		for (const git_refs::pair& one : request.refs->aliases(request))
			if (s.spec->find_child(0, one.name) == spec::kNone)
				sink.add(one.name, leshper::pager_kind::word, one.value, leshper::pager_origin::alias);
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
	if (program_slow)
		start_from_a_shell(run);
	return owner._run(owner._runner, run, &git_completion::answered,
	                  const_cast<git_completion*>(&owner));
}

[[gnu::cold]] bool git_completion::step() {
	if (_state == nullptr)
		return false;
	state& s = *_state;
	bool saved = false;
	s.answers.for_each([&](std::string_view path, answer& one) {
		if (saved || !one.unsaved || !s.may_write())
			return;
		s.save(path, one);
		saved = true;
	});
	if (saved)
		return true;
	if (!s.asked.empty() || s.asking_changes)
		return false;
	// Somebody may be waiting for this one.
	if (s.changed.owed()) {
		lua::run_spec run;
		s.changed.put(s.program, run);
		if (s.program_slow)
			start_from_a_shell(run);
		s.asking_changes = !s.program.empty() && _run(_runner, run, &git_completion::changes_answered, this);
		if (!s.asking_changes)
			take_changes(nullptr);
		return true;
	}
	if (s.queue.empty() || !s.may_write())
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

void git_completion::changes_answered(void* self, const lua::run_outcome& outcome) {
	static_cast<git_completion*>(self)->take_changes(&outcome);
}

void git_completion::take_changes(const lua::run_outcome* outcome) {
	_state->asking_changes = false;
	const bool settled = _state->changed.answered(outcome);
	if (_owe != nullptr)
		_owe(_owe_userdata);
	if (settled && _ready != nullptr)
		_ready(_ready_userdata);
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
