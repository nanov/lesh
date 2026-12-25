// zsh/zutil's `zregexparse` (#347): a text walked by a regular expression whose
// letters are patterns, with code to run on the way and at the place where the
// text no longer fits. zsh's `_regex_arguments` completes with it.
//
// The expression becomes a graph: one state for each `/pattern/`, and for each
// state the ones that may come next, every step with the code it runs.

#include "leshtl/small_string.h"
#include "leshtl/string.h"
#include "leshtl/vector.h"
#include "runtime/builtins.h"
#include "runtime/diagnostic.h"
#include "runtime/expander.h"
#include "runtime/shell_state.h"
#include "runtime/zpattern.h"
#include "substrate/char_utils.h"
#include "substrate/grapheme.h"
#include "substrate/stack_room.h"

#include <algorithm>
#include <cstring>

namespace lesh::runtime {

namespace {

constexpr std::string_view kWho{"zregexparse"};
constexpr int kInvalid = 3;

using actions = tl::vector<std::string_view>;

struct step_to {
	uint32_t state = 0;
	actions code;
};

struct regex_state {
	tl::string pattern;
	bool never = false;            // `/[]/`
	char cutoff = '/';             // or the `+` or `-` after the pattern
	std::string_view guard;        // `-code`
	std::string_view completion;   // `:code`
	tl::vector<step_to> next;
};

// A part of the expression: where it begins, where it ends, and what an empty
// text runs when it matches one.
struct fragment {
	tl::vector<step_to> in;
	tl::vector<step_to> out;
	bool empty = false;
	actions empty_code;
};

step_to joined(uint32_t state, const actions& first, const actions& second) {
	step_to s{state, {}};
	for (const auto& a : first)
		s.code.push_back(a);
	for (const auto& a : second)
		s.code.push_back(a);
	return s;
}

class regex_parser {
public:
	regex_parser(const shell_state& state, char** words, tl::vector<regex_state>& states)
		: _state(state), _at(words), _states(states) {}

	// False with the complaint made.
	bool parse(fragment& out) {
		if (alternatives(out) && *_at == nullptr)
			return true;
		if (*_at != nullptr)
			report_zsh(kWho, "invalid regex : %s", *_at);
		else
			report_zsh(kWho, "not enough regex arguments");
		return false;
	}

private:
	// With the NULs a word has.
	[[nodiscard]] std::string_view word_of(const char* word) const noexcept {
		return _state.argument(word);
	}
	static bool enclosed(std::string_view word, char open, char close) noexcept {
		return word.size() >= 2 && word.front() == open && word.back() == close;
	}

	bool element(fragment& out) {
		if (*_at == nullptr)
			return false;
		std::string_view word = word_of(*_at);
		if (word == "(") {
			if (stack_room::low())
				return false;
			++_at;
			if (!alternatives(out) || *_at == nullptr || std::string_view{*_at} != ")")
				return false;
			++_at;
			return true;
		}
		char cutoff = '/';
		if (word.size() >= 3 && word[word.size() - 2] == '/' &&
		    (word.back() == '+' || word.back() == '-')) {
			cutoff = word.back();
			word.remove_suffix(1);
		}
		if (!enclosed(word, '/', '/'))
			return false;
		++_at;
		word = word.substr(1, word.size() - 2);
		regex_state s;
		s.cutoff = cutoff;
		s.never = word == "[]";
		std::string_view ahead;
		if (*_at != nullptr && enclosed(word_of(*_at), '%', '%')) {
			ahead = word_of(*_at++).substr(1);
			ahead.remove_suffix(1);
		}
		if (*_at != nullptr && **_at == '-')
			s.guard = word_of(*_at++).substr(1);
		if (*_at != nullptr && **_at == ':')
			s.completion = word_of(*_at++).substr(1);
		for (const std::string_view part : {std::string_view{"(#b)((#B)"}, word, std::string_view{")"},
		                                    ahead, std::string_view{"*"}})
			s.pattern.append(part);
		const auto state = static_cast<uint32_t>(_states.size());
		_states.push_back(std::move(s));
		out.in.push_back({state, {}});
		out.out.push_back({state, {}});
		return true;
	}

	void connect(const tl::vector<step_to>& from, const tl::vector<step_to>& to) {
		for (const step_to& f : from)
			for (const step_to& t : to)
				_states[f.state].next.push_back(joined(t.state, f.code, t.code));
	}

	bool closure(fragment& out) {
		if (!element(out))
			return false;
		if (*_at != nullptr && std::string_view{*_at} == "#") {
			while (*_at != nullptr && std::string_view{*_at} == "#")
				++_at;
			connect(out.out, out.in);
			out.empty = true;
		}
		return true;
	}

	bool sequence(fragment& out) {
		out.empty = true;
		while (*_at != nullptr && std::string_view{*_at} != "|" && std::string_view{*_at} != ")") {
			if (enclosed(word_of(*_at), '{', '}')) {
				std::string_view code = word_of(*_at++).substr(1);
				code.remove_suffix(1);
				if (out.empty)
					out.empty_code.push_back(code);
				for (step_to& o : out.out)
					o.code.push_back(code);
				continue;
			}
			fragment more;
			if (!closure(more))
				return false;
			connect(out.out, more.in);
			if (out.empty)
				for (const step_to& i : more.in)
					out.in.push_back(joined(i.state, out.empty_code, i.code));
			tl::vector<step_to> ends = std::move(more.out);
			if (more.empty)
				for (const step_to& o : out.out)
					ends.push_back(joined(o.state, o.code, more.empty_code));
			out.out = std::move(ends);
			if (out.empty && more.empty) {
				for (const auto& a : more.empty_code)
					out.empty_code.push_back(a);
			} else {
				out.empty = false;
				out.empty_code.clear();
			}
		}
		return true;
	}

	bool alternatives(fragment& out) {
		if (!sequence(out))
			return false;
		while (*_at != nullptr && std::string_view{*_at} == "|") {
			++_at;
			fragment more;
			if (!sequence(more))
				return false;
			for (step_to& i : more.in)
				out.in.push_back(std::move(i));
			for (step_to& o : more.out)
				out.out.push_back(std::move(o));
			if (more.empty && !out.empty) {
				out.empty = true;
				out.empty_code = std::move(more.empty_code);
			}
		}
		return true;
	}

	const shell_state& _state;
	char** _at;
	tl::vector<regex_state>& _states;
};

bool is_name(std::string_view text) noexcept {
	return !text.empty() && (text[0] < '0' || text[0] > '9') &&
	       std::all_of(text.begin(), text.end(), [](char c) {
		       return string_utils::is_valid_var_name_non_first_char(static_cast<unsigned char>(c));
	       });
}

} // namespace

int run_zregexparse(shell_state& state, char** argv, bool (*run)(void*, std::string_view, int&),
                    void* ctx) {
	bool completing = false;
	char** args = argv + 1;
	for (; *args != nullptr && (*args)[0] == '-' && (*args)[1] != '\0'; ++args) {
		if (std::strcmp(*args, "--") == 0) {
			++args;
			break;
		}
		for (const char* c = *args + 1; *c != '\0'; ++c) {
			if (*c != 'c') {
				report_zsh(kWho, "bad option: -%c", *c);
				return 1;
			}
			completing = true;
		}
	}
	if (args[0] == nullptr || args[1] == nullptr || args[2] == nullptr) {
		report_zsh(kWho, "not enough arguments");
		return 1;
	}
	const std::string_view from_name{args[0]};
	const std::string_view to_name{args[1]};
	for (const std::string_view name : {from_name, to_name})
		if (!is_name(name)) {
			report_zsh({}, "not an identifier: %.*s", static_cast<int>(name.size()), name.data());
			return 1;
		}
	std::string_view text = state.argument(args[2]);

	tl::vector<regex_state> states;
	fragment whole;
	if (!regex_parser{state, args + 3, states}.parse(whole))
		return kInvalid;

	// The patterns and the code are read with extendedglob on.
	static constexpr auto extended = static_cast<size_t>(zsh_opt::row("extendedglob"));
	struct option_back : private unwind_canary::guard {
		shell_state& state;
		bool was;
		explicit option_back(shell_state& s) : state(s), was(s.zsh_option_on(extended)) {
			state.set_zsh_option(extended, true);
		}
		~option_back() { state.set_zsh_option(extended, was); }
	} const extends{state};

	int status = 0;
	// False when the code left: `return`, `exit`, an abandoned command.
	const auto run_all = [&](const actions& code) {
		for (const std::string_view a : code)
			if (!run(ctx, a, status))
				return false;
		return true;
	};
	int64_t from = 0;
	int64_t to = 0;
	const auto tell = [&](std::string_view name, int64_t value) {
		(void)state.assign_integer(name, value);
	};
	tell(from_name, 0);
	tell(to_name, 0);
	if (!completing && text.empty() && whole.empty)
		return run_all(whole.empty_code) ? 0 : status;

	const auto dialect = static_cast<uint8_t>(zsh_opt::pattern_dialect(state.opts().flags) |
	                                          pattern_groups | pattern_numeric);
	const int64_t base = state.opts().on(zsh_opt::opt::ksharrays) ? 0 : 1;
	const tl::vector<step_to>* next = &whole.in;
	tl::vector<const tl::vector<step_to>*> open;
	open.push_back(next);
	uint32_t current = UINT32_MAX;
	std::string_view last_text;
	pattern_captures last;
	size_t idle = 0;  // steps in a row that took nothing
	for (bool moved = true; moved && idle <= states.size();) {
		moved = false;
		for (const step_to& s : *next) {
			const regex_state& state_to = states[s.state];
			if (state_to.never)
				continue;
			const extended_pattern* const x = extended_cached(state_to.pattern.view(), dialect);
			if (x == nullptr)
				return kInvalid;
			pattern_captures caps;
			if (!x->match(text, 0, text.size(), false, &caps))
				continue;
			if (!state_to.guard.empty()) {
				publish_captures(state, text, caps, base);
				if (!run(ctx, state_to.guard, status))
					return status;
				if (status != 0)
					continue;
				if (last.wanted())
					publish_captures(state, last_text, last, base);
			}
			// The step's code sees the match before this one.
			if (!run_all(s.code))
				return status;
			publish_captures(state, text, caps, base);
			last_text = text;
			last = caps;
			const std::string_view taken = text.substr(0, caps.end[0]);
			text.remove_prefix(taken.size());
			for (size_t i = 0; i < taken.size(); i += grapheme::character_length(taken, i))
				++to;
			idle = taken.empty() ? idle + 1 : 0;
			if (state_to.cutoff == '-' || (state_to.cutoff == '/' && !taken.empty())) {
				open.clear();
				from = to;
				tell(from_name, from);
			}
			tell(to_name, to);
			next = &state_to.next;
			open.push_back(next);
			current = s.state;
			moved = true;
			break;
		}
	}
	if (!completing && text.empty())
		for (const step_to& o : whole.out)
			if (o.state == current)
				return run_all(o.code) ? 0 : status;
	for (const auto* const steps : open)
		for (const step_to& s : *steps)
			if (!states[s.state].completion.empty() &&
			    !run(ctx, states[s.state].completion, status))
				return status;
	return next->empty() ? 2 : 1;
}

} // namespace lesh::runtime
