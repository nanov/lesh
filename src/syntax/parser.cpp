#include "syntax/parser.h"
#include "substrate/unwind_canary.h"
#include "substrate/stack_room.h"

#include "substrate/numeric.h"

#include "substrate/shell_name.h"

#include <atomic>
#include <utility>
#include "leshtl/string.h"
#include "leshtl/vector.h"

namespace lesh::syntax {

uint64_t next_tree_serial() noexcept {
	// Relaxed: uniqueness is all a serial promises, and the editor parses on a
	// thread of its own.
	static std::atomic<uint64_t> next{1};
	return next.fetch_add(1, std::memory_order_relaxed);
}

namespace {

// Where the NAME a word begins with ends, 0 when it begins with none.
size_t assigned_name_end(std::string_view text) noexcept {
	size_t i = shell_name::take(text);
	// A line continuation inside the NAME is removed before the input is
	// tokenised, so `fo\<newline>o=bar` is an assignment to `foo`. Read as a
	// backslash it was not an assignment at all and `foo=bar` ran as a command
	// (quote-p.tst's 'line continuation in assignment').
	while (i != 0 && i + 1 < text.size() && text[i] == '\\' && text[i + 1] == '\n')
		i = shell_name::end(text, i + 2);
	return i;
}

// A word is an assignment when it is NAME=anything and it appears in the command
// prefix. POSIX is specific: the part before '=' must be a NAME, so `a-b=c` is an
// ordinary word and `PATH=/x` is an assignment. Once a command name has been
// seen, later NAME=value words are ordinary arguments.
bool looks_like_assignment(std::string_view text) noexcept {
	const size_t end = assigned_name_end(text);
	return end != 0 && end < text.size() && text[end] == '=';
}

// THE HEAD OF AN ASSIGNMENT POSIX HAS NO SPELLING FOR (#283): `NAME+=...`,
// `NAME[...]=...`, `NAME[...]+=...`, and `NAME=` when a list follows. dash runs
// every one of them as a command name (or a syntax error, for the list), so
// reading them as assignments changes nothing a POSIX script can rely on;
// bash, ksh and zsh all read them this way.
struct assignment_head {
	// The word ends at its `=`, so a `(` straight after it opens a list.
	bool list_capable = false;
	// Not a plain `NAME=value`: it is an extended assignment whatever follows.
	bool extended = false;
	// An assignment of either kind; false for every other word. One scan
	// answers both questions, so a command word is read once, as it was before.
	bool assignment = false;
	uint32_t flags = 0;  // extended_assignment_flags
};

assignment_head classify_head(std::string_view text) noexcept {
	assignment_head head;
	size_t i = assigned_name_end(text);
	if (i == 0)
		return head;
	if (i < text.size() && text[i] == '[') [[unlikely]] {
		const uint32_t close = subscript_end(text, static_cast<uint32_t>(i), false);
		if (close == i)
			return head;
		i = close;
		head.flags |= extended_subscript;
		head.extended = true;
	}
	if (i < text.size() && text[i] == '+') {
		head.flags |= extended_append;
		head.extended = true;
		++i;
	}
	if (i >= text.size() || text[i] != '=')
		return {};
	head.list_capable = i + 1 == text.size();
	head.assignment = true;
	return head;
}

// zsh's `2=x` and `3+=y`, which set a positional parameter, and `0=x`, the
// first line of most plugins: digits, then `=` or `+=`. No list and no
// subscript.
assignment_head classify_positional(std::string_view text) noexcept {
	assignment_head head;
	if (text.empty() || text[0] < '0' || text[0] > '9')
		return head;
	size_t i = 1;
	while (text[0] != '0' && i < text.size() && text[i] >= '0' && text[i] <= '9')
		++i;
	if (i < text.size() && text[i] == '+') {
		head.flags |= extended_append;
		head.extended = true;
		++i;
	}
	if (i >= text.size() || text[i] != '=')
		return {};
	head.assignment = true;
	return head;
}

// Reserved words are recognised by POSITION, not lexically. `if` is a keyword in
// command position and an ordinary argument elsewhere - `echo if` prints `if`.
// The lexer deliberately has no reserved-word token kind (#9); this is where the
// decision lives, and it is the caller the mode channel was designed for.
enum class reserved {
	none, kw_if, kw_then, kw_elif, kw_else, kw_fi,
	kw_while, kw_until, kw_do, kw_done,
	kw_for, kw_in, kw_case, kw_esac, kw_lbrace, kw_rbrace, kw_bang,
	// `[[` (#320). Reserved in EVERY mode, as in bash and zsh (owner,
	// 2026-12-19); `]]` is not a reserved word, only what closes one.
	kw_dlbracket,
	// `function name { ... }` (#347), ksh's and zsh's and bash's. POSIX lists
	// `function` among the words that MAY be reserved, so reserving it is
	// within the floor; dash does not, and runs a command called `function`.
	kw_function,
	// Every word from here on is reserved only in some grammars, which
	// peek_reserved tests as one range. zsh's (#344), reserved only where
	// zsh_loop_forms is on - and `end` only inside a `foreach`.
	kw_end, kw_repeat, kw_foreach,
	// `select` (bash's, ksh's and zsh's), reserved with zsh's loop forms.
	kw_select,
	// zsh's and bash's `time pipeline` and `coproc` (amp_redirects): the sh
	// preset runs the utility called `time`, as dash does.
	kw_time, kw_coproc,
};

reserved reserved_of(std::string_view text) noexcept {
	// By length, then by bytes: nearly every word asked is no keyword at all,
	// and most of those are told so by their length or first byte alone. A
	// keyword zsh's grammar adds costs the words of its length one compare.
	switch (text.size()) {
		case 1:
			switch (text[0]) {
				case '{': return reserved::kw_lbrace;
				case '}': return reserved::kw_rbrace;
				case '!': return reserved::kw_bang;
				default: return reserved::none;
			}
		case 2:
			switch (text[0]) {
				case 'i': return text[1] == 'f' ? reserved::kw_if
				               : text[1] == 'n' ? reserved::kw_in : reserved::none;
				case 'f': return text[1] == 'i' ? reserved::kw_fi : reserved::none;
				case 'd': return text[1] == 'o' ? reserved::kw_do : reserved::none;
				case '[': return text[1] == '[' ? reserved::kw_dlbracket : reserved::none;
				default: return reserved::none;
			}
		case 3:
			if (text == "for") return reserved::kw_for;
			if (text == "end") return reserved::kw_end;
			return reserved::none;
		case 4:
			switch (text[0]) {
				case 't':
					if (text == "then") return reserved::kw_then;
					return text == "time" ? reserved::kw_time : reserved::none;
				case 'e':
					if (text == "elif") return reserved::kw_elif;
					if (text == "else") return reserved::kw_else;
					return text == "esac" ? reserved::kw_esac : reserved::none;
				case 'd': return text == "done" ? reserved::kw_done : reserved::none;
				case 'c': return text == "case" ? reserved::kw_case : reserved::none;
				default: return reserved::none;
			}
		case 5:
			if (text == "while") return reserved::kw_while;
			return text == "until" ? reserved::kw_until : reserved::none;
		case 6:
			if (text == "repeat") return reserved::kw_repeat;
			if (text == "coproc") return reserved::kw_coproc;
			return text == "select" ? reserved::kw_select : reserved::none;
		case 7: return text == "foreach" ? reserved::kw_foreach : reserved::none;
		case 8: return text == "function" ? reserved::kw_function : reserved::none;
		default: return reserved::none;
	}
}

constexpr bool is_redirect_operator(token_kind k) noexcept {
	switch (k) {
		case token_kind::less: case token_kind::great: case token_kind::dless:
		case token_kind::dgreat: case token_kind::dless_dash: case token_kind::tless:
		case token_kind::less_and:
		case token_kind::great_and: case token_kind::less_great: case token_kind::clobber:
		case token_kind::amp_great: case token_kind::amp_dgreat:
		case token_kind::dgreat_clobber: case token_kind::amp_clobber:
		case token_kind::amp_dgreat_clobber:
			return true;
		default:
			return false;
	}
}

// Tokens that end a command: a separator, a pipe, or end of input.
constexpr bool ends_command(token_kind k) noexcept {
	switch (k) {
		case token_kind::end: case token_kind::newline: case token_kind::semi:
		case token_kind::amp: case token_kind::pipe: case token_kind::pipe_amp:
		case token_kind::and_if:
		case token_kind::or_if: case token_kind::dsemi: case token_kind::rparen:
		// `;&` ends a case item's compound_list exactly as `;;` does; the only
		// difference is what happens AFTER the item, which is run_case's concern.
		case token_kind::semi_and: case token_kind::semi_pipe:
			return true;
		default:
			return false;
	}
}

class parser_impl {
public:
	// `from` is where in `source` to start. The whole source is handed over even
	// when only a tail of it is to be parsed, so every span in the tree is an
	// offset into the input the user actually wrote - which is what keeps $LINENO
	// and a line editor's highlighting honest when input is read one command at a
	// time.
	parser_impl(tl::buffer_pool& pool, std::string_view source,
	            const alias_source* aliases, uint32_t from = 0,
	            parse_context context = parse_context::execution) noexcept
		: _lexer(source, from), _tree(pool, source), _scratch(pool, 64),
		  _aliases(aliases), _words(aliases), _input_cursor(from),
		  _max_depth(context == parse_context::reactor ? kMaxReactorParseDepth
		                                               : kMaxParseDepth) {
		const bool global_aliases = aliases != nullptr && aliases->has_global_aliases();
		const uint16_t grammar = aliases != nullptr ? aliases->grammar_options() : 0;
		_close_braces = (grammar & alias_source::close_brace_ends_command) != 0;
		_word_groups = (grammar & alias_source::groups_in_words) != 0;
		_zsh_loops = (grammar & alias_source::zsh_loop_forms) != 0;
		_short_loops = _zsh_loops && (grammar & alias_source::short_loops) != 0;
		_short_repeat = _zsh_loops && (grammar & alias_source::short_repeat) != 0;
		_zsh_grammar = (grammar & alias_source::zsh_grammar) != 0;
		_amp_redirects = (grammar & alias_source::amp_redirects) != 0;
		_posix_declarations = (grammar & alias_source::posix_declarations_take_lists) != 0;
		_rare = static_cast<uint8_t>((global_aliases ? rare_global_aliases : 0) |
		                             (grammar & rare_grammar) / alias_source::words_disabled);
		_brace_words = (grammar & alias_source::brace_words) != 0 && _zsh_grammar;
		// Of the presets that take `export a=(1)`, bash is the one without
		// zsh's grammar.
		_bash_grammar = _posix_declarations && !_zsh_grammar;
		_times_stages = (grammar & alias_source::timed_stages) != 0;
		_dash_grammar = aliases != nullptr && !_posix_declarations && !_zsh_grammar;
		_lexer.allow_word_groups(_word_groups);
		_ksh_groups = (grammar & alias_source::ksh_groups_in_words) != 0;
		_lexer.allow_ksh_groups(_ksh_groups);
		_lexer.allow_amp_redirects(_amp_redirects);
		_lexer.allow_zsh_operators(_zsh_grammar);
		_process_subs = (grammar & alias_source::process_substitution) != 0;
		_equals_subs = (grammar & alias_source::equals_substitution) != 0;
		_lexer.allow_process_subs(_process_subs, _equals_subs);
		_lexer.nest_braces(_zsh_grammar);
		fill();
	}

	tree take() noexcept {
		// Too deep is not incomplete, whatever ran out of input on the way: closing
		// every construct would leave it exactly as deep, and an interactive reader
		// that saw incomplete() would hold the user at PS2 for a line no
		// continuation can fix.
		if (_too_deep) {
			_tree.set_incomplete(false);
			_tree.set_too_deep(true);
			_tree.set_out_of_stack(_no_stack);
		}
		return std::move(_tree);
	}

	// Made over the input as far as it is parsed, whose end the first token drawn
	// is; the second one is the first of the command.
	[[gnu::cold]] void start_feeding(source_feed& feed, std::string_view source) noexcept {
		_feed = &feed;
		_lexer.set_fed(true);
		_lexer.extend(source);
		_tree.extend_source(source);
		_tree.set_growing(source_feed::kLargest);
		fill();
	}
	// What is read from here on comes from the text there is.
	void stop_feeding() noexcept {
		if (_feed != nullptr) [[unlikely]] {
			_feed = nullptr;
			_lexer.set_fed(false);
		}
	}

	void parse_program() noexcept {
		_tree.set_root(parse_body(false));
		settle_here_docs();
	}

	// One complete command, so the caller can run it before the next is read.
	void parse_complete_command() noexcept {
		_tree.set_root(parse_body(true));
		settle_here_docs();
	}

	// Parses the interior of every command substitution the parse above found, and
	// the interiors those turn up in their turn. See sub_parse in ast.h.
	//
	// AFTER the top-level parse rather than at the word that holds the segment,
	// and that ordering is the whole safety argument. Parsed in place, an
	// interior's tokens would land in the middle of the token array, inside the
	// range of the simple_command still being built - and tree::error_detail
	// SCANS a node's token range for a defect to name, so a half-typed quote three
	// levels down inside a substitution would become the phrase reported for the
	// command containing it. Deferred, every token and every node the executor
	// reads is below the watermark seal_top_level() draws, and a walker that never
	// heard of #104 cannot reach one of these.
	//
	// A WORKLIST rather than recursion: parsing `$(echo $(date))`'s interior
	// appends the inner `$(date)` to the same table being drained, so nesting
	// falls out of the loop and costs no parser frames.
	void parse_sub_interiors() noexcept {
		_tree.seal_top_level();
		if (_tree.sub_parse_count() == 0)
			return;
		// State the top-level parse ended in and the caller still reads:
		// parse_next_command resumes from the cursor, which the fills below move.
		const uint32_t cursor = _input_cursor;
		// ALIASES ARE NOT SUBSTITUTED IN AN INTERIOR. The subtree exists to be
		// painted, and an alias body is text the user cannot see or edit - which is
		// the same reason parse() defaults the table to nullptr for the highlight
		// parse (#95). It also keeps every span here an offset into the input,
		// rather than into a region registered above it.
		// The words `disable -r` switched off still count (_words): they are
		// grammar and leave the spans alone.
		const alias_source* const aliases = _aliases;
		const uint8_t rare = _rare;
		_aliases = nullptr;
		_rare &= rare_words_disabled;
		_in_sub_parse = true;
		_alias_stack.clear();
		_pending_here_docs.clear();
		for (uint32_t i = 0; i < _tree.sub_parse_count(); ++i) {
			// BY VALUE: parsing this interior appends to the table being iterated.
			const sub_parse entry = _tree.sub_parse_at(i);
			// What a substitution found INSIDE this one is worth. The top-level parse
			// leaves this 0, so a `$(...)` the user typed is at depth 0.
			_sub_depth = entry.depth + 1;
			// The source is TRUNCATED rather than the lexer bounded: a view ending at
			// the interior's last byte makes the closing delimiter end-of-input, so
			// every offset the lexer reports is still its true position in the text
			// the user typed. That is the whole reason the lexer takes (source,
			// position) and owns neither (#9).
			_lexer = word_lexer(_tree.source().substr(0, entry.interior.end()));
			_lexer.seek(entry.interior.offset);
			_index = 0;
			fill();
			const uint32_t node_begin = static_cast<uint32_t>(_tree.node_count());
			const node_index root = parse_body(false);
			_tree.set_sub_parse_result(i, root, node_begin,
			                           static_cast<uint32_t>(_tree.node_count()));
			// A here-document opened inside an interior has no line after it to take
			// a body from once the interior ends; leaving the record pending would
			// hand it to the NEXT interior's fill.
			_pending_here_docs.clear();
		}
		_in_sub_parse = false;
		_aliases = aliases;
		_rare = rare;
		_input_cursor = cursor;
	}

	// Where reading stopped, as a byte offset into the source. Only meaningful
	// after parse_complete_command: it is what the next call must start from.
	[[nodiscard]] uint32_t input_cursor() const noexcept { return _input_cursor; }

private:
	// Returns the root of what it parsed rather than setting the tree's, because
	// an interior's parse produces a root that is nobody's tree root (#104).
	node_index parse_body(bool one_command) noexcept {
		const uint32_t mark = mark_scratch();
		const uint32_t first = _index;
		bool after_item = false;

		while (peek().kind != token_kind::end) {
			if (is_separator(peek().kind)) {
				if (refuse_stray_separator(after_item))
					continue;
				after_item = false;
				// A NEWLINE of the input ends a complete command: POSIX substitutes an
				// alias when the command is READ, so `alias e=echo` on one line has to
				// take effect before the next line is read. A newline drawn from an
				// ALIAS BODY ends nothing - `alias b='cat | c - ; a '` yields two
				// commands from one word, and stopping inside the body would throw the
				// rest of it away.
				const bool ends_command = one_command && _alias_stack.empty() &&
				                          peek().kind == token_kind::newline;
				if (!ends_command) {
					advance();
					continue;
				}
				// The next line is not this command's to read.
				stop_feeding();
				advance();
				break;
			}

			const uint32_t before = _index;
			const node_index item = parse_list_item();
			_scratch.push(item);
			after_item = _zsh_grammar || _tree[item].kind != node_kind::async_list;

			// PROGRESS GUARANTEE. Recovery that consumes nothing is not recovery, it
			// is a hang. `;;` at top level ends a command without being a separator,
			// so parse_and_or returns having consumed no tokens and the loop spins.
			// Any token that cannot begin a command is consumed as an error node
			// instead, which is what makes "the parser never fails" true rather than
			// merely intended.
			if (_index == before)
				_scratch.push(error_node(advance(), parse_error::unexpected_operator));
		}

		// Nothing but blanks, comments or end of input is left, and the cursor
		// recorded by fill() still points before them. Saying so ends the caller's
		// read loop; leaving it where it was would offer the same bytes again.
		if (peek().kind == token_kind::end)
			_input_cursor = static_cast<uint32_t>(_tree.source().size());

		node n;
		n.kind = node_kind::program;
		n.first_token = first;
		n.last_token = _index;
		commit_children(n, mark);
		return _tree.add_node(n);
	}

	static constexpr bool is_separator(token_kind k) noexcept {
		return k == token_kind::newline || k == token_kind::semi || k == token_kind::amp;
	}

	// A `;` or `&` with no command before it, consumed as an error node (#272).
	//
	// The grammar has no empty `and_or`: a `separator_op` always FOLLOWS one, so
	// `; echo b`, `echo a; ; echo b` and `echo a & ; echo b` are each a syntax
	// error in dash and bash - lesh skipped every separator as if it were a
	// newline and ran them all. A NEWLINE is different, because `newline_list` may
	// stand anywhere a linebreak may: blank lines are not empty commands.
	//
	// `after_item` is whether the last thing read was a list item that did not
	// consume its own `&` - `echo a &` already ended with its separator. zsh's
	// grammar takes a `;` after one, `a & ; b` and `a &| ; b`, so there every
	// item counts.
	bool refuse_stray_separator(bool after_item) noexcept {
		// zsh reads a `;` as a newline here too: `; echo a`, `echo a; ; echo b`.
		if (after_item || peek().kind == token_kind::newline ||
		    (_zsh_grammar && peek().kind == token_kind::semi))
			return false;
		_scratch.push(error_node(advance(), parse_error::unexpected_operator));
		return true;
	}

	// kAsyncDisown when the `&` token at `amp` is spelled `&|` or `&!` - its
	// last byte, since a line continuation may sit inside it.
	[[nodiscard]] uint32_t disowns(uint32_t amp) const noexcept {
		const std::string_view text = text_of_token(amp);
		return text.back() == '|' || text.back() == '!' ? kAsyncDisown : 0u;
	}

	// One and-or list plus the `&` that may follow it, which makes it ASYNCHRONOUS.
	//
	// Shared by parse_program and parse_compound_list because it was fixed in only
	// one of them once already. `&` is in is_separator, so a list that is not
	// wrapped here has its `&` silently consumed as a `;` and runs in the
	// foreground - and that deadlocks the moment the background command waits on
	// something the foreground has yet to do, which is exactly what
	// `( echo x >fifo & ); cat fifo` does. It ran in the program body and hung in
	// every compound command.
	node_index parse_list_item() noexcept {
		const node_index item = parse_and_or();
		if (peek().kind != token_kind::amp)
			return item;
		return async_list(item);
	}

	// Out of line, as every frame on the recursion's path is kept small: the
	// list item is one of them, and its `&` is not.
	[[gnu::noinline]] node_index async_list(node_index item) noexcept {
		const uint32_t amp = advance();
		node async;
		async.kind = node_kind::async_list;
		async.first_token = _tree[item].first_token;
		async.last_token = _index > 0 ? _index - 1 : 0;
		// zsh's `&|` and `&!`, which only its grammar lexes as one token.
		if (_tree.token_at(amp).length > 1) [[unlikely]]
			async.aux = disowns(amp);
		const uint32_t child_mark = mark_scratch();
		_scratch.push(item);
		if (_zsh_grammar && names_nothing(item)) [[unlikely]]
			_scratch.push(error_node(amp, parse_error::unexpected_operator));
		commit_children(async, child_mark);
		return _tree.add_node(async);
	}

	// Whether the command that ends `item` has no word, only assignments and
	// redirections: zsh takes no `&` behind it, `x=5 &` (#511).
	[[nodiscard]] bool names_nothing(node_index item) const noexcept {
		for (;;) {
			const node& n = _tree[item];
			if (n.children_count == 0)
				return false;
			if (n.kind == node_kind::simple_command)
				break;
			if (n.kind != node_kind::and_or && n.kind != node_kind::pipeline &&
			    n.kind != node_kind::negation && n.kind != node_kind::timed_pipeline)
				return false;
			item = _tree.child_of(n, n.children_count - 1);
		}
		const node& command = _tree[item];
		for (uint32_t i = 0; i < command.children_count; ++i)
			if (_tree[_tree.child_of(command, i)].kind == node_kind::word)
				return false;
		return true;
	}

	// The reserved word a token spells once its LINE CONTINUATIONS are removed.
	//
	// False unless the joined text could BE one: only lower-case letters, `{`, `}`
	// and `!` are accepted, so a quote, a `$`, or a backslash before anything but a
	// newline refuses rather than being guessed at. False too when nothing was
	// joined, which means the word is quoted some other way - `\case` is not a
	// keyword and must not become one.
	[[nodiscard]] static bool reserved_across_line_continuations(
		std::string_view text, char* buffer, size_t capacity,
		std::string_view& out) noexcept {
		size_t at = 0;
		bool joined_any = false;
		for (size_t i = 0; i < text.size(); ++i) {
			if (text[i] == '\\' && i + 1 < text.size() && text[i + 1] == '\n') {
				++i;
				joined_any = true;
				continue;
			}
			const char c = text[i];
			const bool allowed = (c >= 'a' && c <= 'z') || c == '{' || c == '}' || c == '!';
			if (!allowed || at == capacity)
				return false;
			buffer[at++] = c;
		}
		if (!joined_any)
			return false;
		out = std::string_view{buffer, at};
		return true;
	}

	[[nodiscard]] reserved peek_reserved() const noexcept {
		const token& t = peek();
		if (t.kind != token_kind::word || t.is_error())
			return reserved::none;
		// A quoted or expanded word is never a keyword: `"if"` and `$x` are
		// arguments however they spell out. flag_literal is exactly that test, and
		// the lexer already computed it.
		const reserved r = (t.flags & syntax::flag_literal) != 0
		                       ? reserved_of(text_of_token(_index))
		                       : reserved_without_flag();
		if (r >= reserved::kw_end) [[unlikely]]
			return gated_reserved(r);
		return r;
	}

	// A word reserved only in some grammars: none where this one lacks it.
	[[nodiscard]] reserved gated_reserved(reserved r) const noexcept {
		switch (r) {
			case reserved::kw_time:
			case reserved::kw_coproc: return _amp_redirects ? r : reserved::none;
			// Everywhere in zsh; elsewhere only where a `foreach` waits for it.
			case reserved::kw_end:
				return _zsh_grammar || _foreach_depth != 0 ? r : reserved::none;
			default: return _zsh_loops ? r : reserved::none;
		}
	}

	// Out of line: its buffer would cost every word asked a stack check.
	[[nodiscard, gnu::noinline]] reserved reserved_without_flag() const noexcept {
		// zsh's `disable -r`: unreserve took the flag away.
		if ((_rare & rare_words_disabled) != 0 && _words->reserved_word_disabled(text_of_token(_index))) [[unlikely]]
			return reserved::none;
		// `[[` is flag_literal since #326 and does not come here. Read by its
		// text here as well, which any quoting at all makes something else.
		if (text_of_token(_index) == "[[")
			return reserved::kw_dlbracket;
		// With ONE exception: a line continuation quotes nothing, so
		// `c\<newline>ase` is the reserved word `case`. flag_literal is cleared by
		// any backslash, which made every one of these an ordinary word - so
		// `\<newline>{\<newline> echo 1` ran a command called `{`. The join accepts
		// only the bytes a reserved word is spelled with, so anything else quoted
		// still refuses.
		char joined[8];
		std::string_view text;
		if (!reserved_across_line_continuations(text_of_token(_index), joined,
		                                        sizeof joined, text))
			return reserved::none;
		return reserved_of(text);
	}

	// True for words that close or continue a construct, so a command list stops
	// rather than swallowing them as arguments.
	[[nodiscard]] bool at_list_terminator() const noexcept {
		if (_condition_depth == _depth && ends_condition()) [[unlikely]]
			return true;
		switch (peek_reserved()) {
			case reserved::kw_then: case reserved::kw_elif: case reserved::kw_else:
			case reserved::kw_fi:   case reserved::kw_do:   case reserved::kw_done:
			case reserved::kw_esac: case reserved::kw_rbrace: case reserved::kw_end:
				return true;
			default:
				return false;
		}
	}

	// The `linebreak` of the grammar, where nothing but newlines may stand: between
	// a `for` name or a `case` subject and the `in` that may follow it. No alias is
	// substituted here, unlike skip_linebreak - the next word is `in`, a reserved
	// word, and offering it to the alias table would be offering the word that
	// follows a keyword rather than one in command position.
	void skip_newlines() noexcept {
		while (peek().kind == token_kind::newline)
			advance();
	}

	// POSIX allows a newline after `&&`, `||` and `|` - the grammar spells it
	// `linebreak` - and the continuation line is part of the SAME command. Without
	// this, `echo foo |` followed by `cat` on the next line lost the right-hand side
	// of the pipeline entirely and printed nothing, and `false &&` followed by a
	// command ran that command unconditionally, because reading one command at a
	// time ended the unit at the newline.
	void skip_linebreak() noexcept {
		for (;;) {
			// zsh reads a `;` there as it reads a newline: `a | ; b` is `a | b`.
			while (peek().kind == token_kind::newline ||
			       (_zsh_grammar && peek().kind == token_kind::semi))
				advance();
			// An alias that substituted to NOTHING leaves the newline it stood in front
			// of, and the linebreak rule then applies again: with `alias a=`,
			// `echo foo | a` followed by `cat` is one pipeline of two commands in dash.
			// Substituting here rather than only in parse_command_or_compound is what
			// makes that true: the empty replacement has to be read before the newline
			// after it can be recognised as a linebreak.
			const uint32_t before = _index;
			substitute_word();
			if (_index == before)
				return;
		}
	}

	// Consumes a reserved word if it is next. Recovery depends on this returning
	// false rather than throwing: `if x; then y` with no `fi` must still parse.
	//
	// Every keyword position that CONTINUES or CLOSES a construct arrives here:
	// `then`, `elif`, `else`, `fi`, `do`, `done`, `in`, `esac`, `}` and the `!` of a
	// negation, the last six of those through require(). Accepting the word is the
	// moment it becomes a keyword, so it is also where that is recorded (#105).
	//
	// Recorded on ACCEPTANCE and not at the sites that merely LOOK: at_list_terminator
	// and the `esac` test in parse_case peek at a word they leave for a later accept
	// to consume, and a mark on the peek would flag words no construct ever takes.
	// `if a; then b; fi fi` is where that shows - both peeks see the second `fi` and
	// neither takes it, so the construct is closed by the first and the second is a
	// stray the parse refuses. Only the one a construct actually took is a keyword.
	bool accept(reserved want) noexcept {
		if (peek_reserved() != want)
			return false;
		accept_keyword();
		return true;
	}

	// Consumes the keyword the parser is looking at, which it has already recognised.
	//
	// The OPENING keyword of a compound command comes through here rather than
	// through accept(): parse_command_or_compound dispatches on peek_reserved() and
	// each parse_ function then steps over the word it was chosen for, so there is
	// nothing left to test. One helper for both so the recording lives in one place
	// - a keyword the parser consumed and did not mark is a keyword the painter
	// cannot see, and that is the whole failure mode this bit exists to close.
	uint32_t accept_keyword() noexcept {
		_tree.mark_keyword(_index);
		return advance();
	}

	// Records that a construct is missing a piece the grammar requires: a
	// terminating keyword, or an operand.
	//
	// THE ONE MECHANISM for all nine terminator positions - `then`, `fi`, `do`,
	// `done`, `in`, `esac`, `}` and the two `)` - because accept() returning false
	// rather than throwing is exactly right for the line editor and five of the six
	// compound commands then DISCARDED that false. `lesh -c '{ echo x'` printed x
	// and reported success where dash reports a syntax error (#49); fixing the sites
	// one at a time is how five of the six end up subtly different. It is now also
	// the mechanism for #58's nine OPERAND positions - eight required
	// `compound_list`s and the `for` name - which are the same defect one production
	// earlier: `{ echo x` has no `}`, `{ }` has no command.
	//
	// The defect travels on the COMPOUND NODE's own error field, which is #47's
	// shape unchanged: a word whose quote was never closed is still a word, and an
	// `if` whose `fi` was never typed is still an if - the kind is what the line
	// editor highlights and what node_at() puts completion inside of, so the defect
	// goes beside it rather than replacing it. tree::has_errors() already consults
	// the field, so nothing downstream changes.
	//
	// INCOMPLETE stays ORTHOGONAL, and that is the whole reason this looks at what
	// is next. `if true` ran out of INPUT, so more of it would help and an
	// interactive reader answers with a continuation prompt; `if true; fi` has a
	// `fi` where `then` belongs and no continuation helps. Both are defects, only
	// the first is incomplete - the same split the lexer keeps between an
	// unterminated quote and a trailing backslash.
	bool record_missing(parse_error& defect, parse_error why) noexcept {
		if (peek().kind == token_kind::end)
			mark_incomplete();
		// The FIRST thing missing is the one worth naming, and a construct has one
		// error field: `if true` misses `then` and `fi` both, and `while; do` misses
		// its condition before it misses anything else.
		if (defect == parse_error::none)
			defect = why;
		return false;
	}

	// Consumes a reserved word the grammar requires, or records its absence.
	bool require(reserved want, parse_error& defect) noexcept {
		return accept(want) || record_missing(defect, parse_error::missing_terminator);
	}

	// The same, for a construct closed by an operator rather than by a keyword: a
	// subshell's `)` and the `)` after a case item's patterns.
	bool require(token_kind want, parse_error& defect) noexcept {
		if (peek().kind != want)
			return record_missing(defect, parse_error::missing_terminator);
		advance();
		return true;
	}

	// A `compound_list` position where POSIX requires at least one command, passed
	// through so the caller can wrap the call that produced it.
	//
	// `compound_list` reduces to `term`, and `term` to at least one `and_or`, so an
	// EMPTY list is a syntax error everywhere the grammar spells one - every body
	// and every condition. dash refuses every such shape and lesh accepted all of
	// them at status 0, two of them by looping: `while; do echo x; done` and
	// `while true; do done` both spin, because an empty list runs to status 0 and 0
	// is what keeps a `while` going (#58).
	//
	// Deliberately NOT applied to a `case` item, whose list POSIX makes optional
	// (`case a in b) ;; esac` is valid), nor to `program`, which may be empty
	// (`lesh -c ''` is status 0). Those two are why the CALLER decides rather than
	// parse_compound_list itself.
	node_index require_list(node_index list, parse_error& defect) noexcept {
		if (_tree[list].children_count == 0)
			record_missing(defect, parse_error::missing_operand);
		return list;
	}

	// A sequence of and_or lists, ending at a terminator or end of input. The body
	// of every compound command, and what `program` is - so one walker handles all.
	// `empty_is_valid` for a case item's list, the one POSIX makes optional - where
	// a stray separator has no require_list to speak for it.
	// An if's or a loop's test under zsh_loop_forms (#344) is a list read at
	// _condition_depth: see parse_condition.
	node_index parse_compound_list(bool empty_is_valid = false) noexcept {
		const uint32_t first = _index;
		const uint32_t mark = mark_scratch();

		// `)` closes a subshell or a case pattern, and `;;` or `;&` ends a case
		// item. All three end a compound list without being reserved words, and
		// without them the list loops making no progress and error-nodes the
		// closer.
		bool after_item = false;
		// The first stray `;` or `&` (see refuse_stray_separator), recorded rather
		// than refused on the spot: in a list that ends up EMPTY - `if; then` -
		// require_list names the construct, which says more than the separator
		// does, and an error node made now would be the first defect in the tree.
		constexpr uint32_t no_token = 0xFFFFFFFFu;
		uint32_t stray = no_token;
		for (;;) {
			if (is_separator(peek().kind)) {
				if (!after_item && peek().kind != token_kind::newline && stray == no_token &&
				    !(_zsh_grammar && peek().kind == token_kind::semi))
					stray = _index;
				after_item = false;
				advance();
				continue;
			}
			// The word here is in COMMAND POSITION, so an alias has to be substituted
			// before the word is tested for CLOSING the list: `alias d='do echo'` and
			// `alias dn='done | cat -'` are how alias-p.tst spells a loop, and the
			// terminator test on the un-substituted word saw neither.
			substitute_word();
			// A replacement may BEGIN with a separator - `alias r='<newline>)<newline>'`
			// is how alias-p.tst closes a subshell - and the separator has to be
			// consumed here rather than handed to a command parser that would consume
			// nothing and trip the progress guarantee into an error node.
			if (is_separator(peek().kind))
				continue;
			if (peek().kind == token_kind::end ||
			    peek().kind == token_kind::rparen ||
			    peek().kind == token_kind::dsemi ||
			    peek().kind == token_kind::semi_and ||
			    peek().kind == token_kind::semi_pipe ||
			    at_list_terminator())
				break;
			const uint32_t before = _index;
			const node_index item = parse_list_item();
			_scratch.push(item);
			after_item = _zsh_grammar || _tree[item].kind != node_kind::async_list;
			if (_index == before)  // progress guarantee, as in parse_program
				_scratch.push(error_node(advance(), parse_error::unexpected_operator));
		}
		if (stray != no_token && (_scratch.size() > mark || empty_is_valid))
			_scratch.push(error_node(stray, parse_error::unexpected_operator));

		node n;
		n.kind = node_kind::compound_list;
		n.first_token = first;
		n.last_token = _index > first ? _index - 1 : first;
		commit_children(n, mark);
		return _tree.add_node(n);
	}

	enum class zsh_if_step : uint8_t { none, next_condition, closed };

	// zsh's if forms (#344), after a test: `if [[ c ]] { ... } elif [[ d ]]
	// { ... } else { ... }`, with no `fi` and no separator before `elif` or
	// `else`, and under shortloops `if [[ c ]] command`, which takes neither.
	// Out of line, so parse_if's frame stays its own.
	[[gnu::noinline]] zsh_if_step zsh_if_body(uint32_t& pairs, parse_error& defect) noexcept {
		if (peek_reserved() == reserved::kw_lbrace) {
			_scratch.push(parse_brace_group());
			++pairs;
			if (accept(reserved::kw_elif))
				return zsh_if_step::next_condition;
			if (accept(reserved::kw_else)) {
				if (peek_reserved() == reserved::kw_lbrace)
					_scratch.push(parse_brace_group());
				else
					record_missing(defect, parse_error::missing_terminator);
			}
			return zsh_if_step::closed;
		}
		if (_short_loops && peek_reserved() != reserved::kw_then && starts_short_body()) {
			_scratch.push(parse_and_or());
			++pairs;
			return zsh_if_step::closed;
		}
		// A word that closes something else leaves the body empty: in `if a; then
		// b; else if c; d; fi` the one `fi` is the outer `if`'s, and `d` part of
		// the inner test (#486, oh-my-zsh's gallois theme).
		if (_short_loops && peek_reserved() != reserved::kw_then &&
		    peek().kind == token_kind::word && at_list_terminator()) {
			_scratch.push(if_body(defect));
			++pairs;
			return zsh_if_step::closed;
		}
		return zsh_if_step::none;
	}

	// A `then` or an `else` body. zsh lets either be empty, which runs nothing
	// at status 0: `if false; then else echo x; fi`. POSIX does not (#58).
	node_index if_body(parse_error& defect) noexcept {
		if (_zsh_loops) [[unlikely]]
			return parse_compound_list(true);
		return require_list(parse_compound_list(), defect);
	}

	// A do-group's list, which zsh too lets be empty: `while false; do done`.
	node_index do_body(parse_error& defect) noexcept { return if_body(defect); }

	node_index parse_if() noexcept {
		const uint32_t first = _index;
		const uint32_t mark = mark_scratch();
		accept_keyword();  // `if`
		uint32_t pairs = 0;
		parse_error defect = parse_error::none;
		bool closed_by_zsh_form = false;

		for (;;) {
			// `if; then echo x; fi` printed x and reported success. Every one of these
			// three lists is a required `compound_list` and an empty one is a syntax
			// error - the condition of the `if` and of each `elif`, each body, and the
			// `else` part below (#58).
			_scratch.push(condition_list(defect));  // condition
			if (_zsh_loops) [[unlikely]] {
				const zsh_if_step step = zsh_if_body(pairs, defect);
				if (step == zsh_if_step::next_condition)
					continue;
				if (step == zsh_if_step::closed) {
					closed_by_zsh_form = true;
					break;
				}
			}
			if (!require(reserved::kw_then, defect))
				break;
			_scratch.push(if_body(defect));   // body
			++pairs;
			if (!accept(reserved::kw_elif))
				break;
		}
		if (!closed_by_zsh_form) {
			if (accept(reserved::kw_else))
				_scratch.push(if_body(defect));
			require(reserved::kw_fi, defect);
		}

		node n;
		n.kind = node_kind::if_clause;
		n.error = defect;
		n.first_token = first;
		n.last_token = _index > first ? _index - 1 : first;
		n.aux = pairs;  // how many (condition, body) pairs; anything after is else
		commit_children(n, mark);
		return _tree.add_node(n);
	}

	node_index parse_while_or_until(bool is_until) noexcept {
		const uint32_t first = _index;
		const uint32_t mark = mark_scratch();
		accept_keyword();  // `while` / `until`
		parse_error defect = parse_error::none;

		// THE HANG. An empty condition runs to status 0, and 0 is exactly what keeps a
		// `while` going, so `while; do echo x; done` spun - a typo a user can make by
		// hand wedging the shell. `while true; do done` is the same defect at the other
		// list. #19's 10-million-iteration ceiling in run_loop is a guard against
		// taking the MACHINE down, not against this: measured here, the empty
		// condition reaches the ceiling in 40 seconds with a no-op body and about 100
		// with `echo x`, and then returns 0 - so the ceiling turns an unbounded hang
		// into a long one that reports SUCCESS for input dash refuses (#58).
		_scratch.push(condition_list(defect));  // condition
		if (_zsh_loops) [[unlikely]] {
			zsh_body(defect, _short_loops);
		} else {
			if (require(reserved::kw_do, defect))
				_scratch.push(do_body(defect));  // body
			require(reserved::kw_done, defect);
		}

		node n;
		n.kind = is_until ? node_kind::until_loop : node_kind::while_loop;
		n.error = defect;
		n.first_token = first;
		n.last_token = _index > first ? _index - 1 : first;
		commit_children(n, mark);
		return _tree.add_node(n);
	}

	// What zsh takes as a `for` loop's name: an identifier, or digits.
	[[nodiscard]] static bool loop_name(std::string_view text) noexcept {
		if (!text.empty() && text[0] >= '0' && text[0] <= '9')
			return text.find_first_not_of("0123456789") == std::string_view::npos;
		return assigned_name_end(text) == text.size();
	}

	node_index parse_for() noexcept {
		const uint32_t first = _index;
		const uint32_t mark = mark_scratch();
		// The word this advance DRAWS is the loop's name, and no reserved word is
		// accepted there - so an alias named `in` or `do` applies to it. Cleared
		// immediately: the word after the name is read by the next advance, and there
		// `in` and `do` really are keywords (alias-p.tst:351).
		_plain_word_position = true;
		accept_keyword();  // `for`
		_plain_word_position = false;
		parse_error defect = parse_error::none;

		// `for (( init; test; step ))` (#347), zsh's, bash's and ksh's: the token
		// after `for` is the arithmetic, then an optional `;` and newlines, then
		// a do-group or, as zsh allows, a brace group.
		if (peek().kind == token_kind::arith_command) {
			advance();
			if (peek().kind == token_kind::semi)
				advance();
			skip_newlines();
			if (peek_reserved() == reserved::kw_lbrace) {
				_scratch.push(parse_brace_group());
			} else if (peek_reserved() != reserved::kw_do && _aliases != nullptr &&
			           _aliases->loops_end_with_end()) [[unlikely]] {
				end_body(defect);
			} else if (peek_reserved() != reserved::kw_do && peek().kind == token_kind::word &&
			           (_short_loops || !_zsh_loops)) {
				// zsh's short form, `for (( ... )) command`.
				_scratch.push(parse_command_or_compound());
			} else {
				if (require(reserved::kw_do, defect))
					_scratch.push(do_body(defect));
				require(reserved::kw_done, defect);
			}
			if (_scratch.size() == mark)
				record_missing(defect, parse_error::missing_operand);
			node n;
			n.kind = node_kind::for_arith;
			n.error = defect;
			n.first_token = first;
			n.last_token = _index > first ? _index - 1 : first;
			commit_children(n, mark);
			return _tree.add_node(n);
		}

		// `for name` - the one compound command whose operand is a WORD rather than a
		// list, and the grammar makes it mandatory in all three productions. `for ; do
		// echo x; done` ran the body zero times at status 0 where dash reports 2 (#58).
		//
		// The test is "is this a word", not "is this a NAME": the lexer has no
		// reserved-word kind and the parser decides by position, so `for in in a b; do`
		// names a variable called `in` and dash runs it. A word that is not a valid
		// name - `for 1 in a` - is a different refusal dash spells `Bad for loop
		// variable`, and is not this one.
		uint32_t name_token = _index;
		if (peek().kind == token_kind::word && !_bash_grammar && _aliases != nullptr &&
		    !loop_name(text_of_token(_index)))
			[[unlikely]]
			_scratch.push(error_node(name_token = advance(), parse_error::unexpected_operator));
		else if (peek().kind == token_kind::word)
			name_token = advance();
		else
			record_missing(defect, parse_error::missing_operand);
		uint32_t flags = text_of_token(first) == "select" ? for_select : 0u;
		// zsh's several names, `for k v in ...`: words up to `in` or `(`.
		if (_zsh_grammar && flags == 0) [[unlikely]]
			flags |= more_loop_names();

		// zsh's `for x (a b) body` (#344): the words in parentheses, newlines
		// allowed among them, and then the body with no separator needed.
		if (_zsh_loops && peek().kind == token_kind::lparen) [[unlikely]]
			return parse_for_parenthesised(first, mark, defect, name_token | flags);

		// POSIX puts a `linebreak` between the name and `in`, so `for i<newline>in a b`
		// is one loop. Without this the `in` was read as the first word of the BODY,
		// and `do` was then missing - which cost nothing while a missing `do` was
		// discarded, and would have turned a loop dash runs into a syntax error the
		// moment it stopped being.
		const uint32_t after_name = _index;
		skip_newlines();
		const bool newline_after_name = _index != after_name;

		// `for x do ...` and `for x; do ...` iterate the POSITIONAL PARAMETERS;
		// `for x in a b; do` iterates the listed words. The distinction matters and
		// is not the same as an empty list: `for x in; do` iterates nothing.
		// Recorded in the node so the executor can tell them apart.
		bool has_in = false;
		if (accept(reserved::kw_in)) {
			has_in = true;
			// The word list is a list of WORDS (#65) - `do` and `in` are reserved
			// only by POSITION (#19), and this is not a reserved-word position at
			// all: `for i in in; do` names the word `in`, and `for i in do\ndo`
			// names the word `do` before the do_group's OWN `do` starts on the next
			// line. peek_reserved() must not be consulted here, unlike
			// at_list_terminator() a compound_list checks - the only thing that
			// closes a for loop's word list is running out of WORD tokens; the
			// keyword that follows is read by require(kw_do) below, after the
			// separator loop, exactly as the grammar's `sequential_sep do_group`
			// spells it.
			while (peek().kind == token_kind::word || opens_group_word())
				_scratch.push(word_node(advance(), node_kind::word));
		}
		// `sequential_sep: ';' linebreak | newline_list` - at most one `;`, and never
		// an `&`. Skipping every separator ran `for i in a & do echo $i; done`, which
		// dash, bash and zsh all refuse (#272).
		const uint32_t before_separator = _index;
		if (peek().kind == token_kind::semi)
			advance();
		skip_newlines();
		const bool separated =
			_index != before_separator || (!has_in && newline_after_name);
		// The stray separator is the defect worth naming, rather than the `do`
		// it stands in front of - which is there, and would be reported missing.
		while (peek().kind == token_kind::semi || peek().kind == token_kind::amp) {
			_scratch.push(error_node(advance(), parse_error::unexpected_operator));
			skip_newlines();
		}

		// The `do_group`'s list is required even though the WORDLIST is not: `for i in;
		// do echo x; done` iterates nothing and is valid, `for i in a; do done` is not.
		if (_zsh_loops) [[unlikely]] {
			// zsh's (#344): a brace group, or under shortloops one sublist - after
			// a separator, which is what ends the words: `for x y in a b` is
			// zsh's two names, not lesh's, and refused rather than misread.
			zsh_body(defect, _short_loops && separated);
		} else {
			if (require(reserved::kw_do, defect))
				_scratch.push(do_body(defect));
			require(reserved::kw_done, defect);
		}
		return finish_for(first, mark, defect, name_token | flags, has_in);
	}

	// The names after a `for` loop's first, in zsh's grammar: plain words up to
	// the `in` or the `(`. for_several_names when there were any.
	[[gnu::noinline]] uint32_t more_loop_names() noexcept {
		uint32_t flags = 0;
		while (peek().kind == token_kind::word && (peek().flags & flag_literal) != 0 &&
		       peek_reserved() != reserved::kw_in && peek_reserved() != reserved::kw_do &&
		       peek_reserved() != reserved::kw_lbrace) {
			advance();
			flags = for_several_names;
		}
		return flags;
	}

	[[gnu::noinline]] node_index parse_for_parenthesised(uint32_t first, uint32_t mark,
	                                                     parse_error defect,
	                                                     uint32_t name_token) noexcept {
		read_parenthesised_words(defect);
		if (peek().kind == token_kind::semi)
			advance();
		skip_newlines();
		zsh_body(defect, _short_loops);
		return finish_for(first, mark, defect, name_token, true);
	}

	[[gnu::noinline]] node_index finish_for(uint32_t first, uint32_t mark, parse_error defect,
	                                        uint32_t name_token, bool has_in) noexcept {
		node n;
		n.kind = node_kind::for_loop;
		n.error = defect;
		n.first_token = first;
		n.last_token = _index > first ? _index - 1 : first;
		// aux packs the name token and the has_in flag: the top bit says whether
		// an `in` clause was written.
		n.aux = name_token | (has_in ? for_has_in : 0u);
		commit_children(n, mark);
		return _tree.add_node(n);
	}

	// `( word ... )` after a for or foreach name (#344): its words, newlines
	// allowed anywhere among them.
	void read_parenthesised_words(parse_error& defect) noexcept {
		advance();  // `(`
		for (;;) {
			skip_newlines();
			if (peek().kind != token_kind::word && !opens_group_word())
				break;
			_scratch.push(word_node(advance(), node_kind::word));
		}
		require(token_kind::rparen, defect);
	}

	// The test of an if, while or until (#344). Under zsh_loop_forms it ends, as
	// zsh's does, after a `[[ ]]` or `(( ))` that no separator follows, so
	// `if [[ -n $x ]] { ... }` and `while (( i < 3 )) cmd` find their body. The
	// list knows it is one by its depth, a member rather than a parameter, so
	// parse_compound_list's frame - on every level of the recursion - does not
	// grow for it (ParserStack).
	// zsh lets a test be empty too, which is true: `if ; then echo a; fi`.
	node_index condition_list(parse_error& defect) noexcept {
		if (_zsh_grammar) [[unlikely]]
			return parse_condition();
		return require_list(parse_condition(), defect);
	}

	[[gnu::noinline]] node_index parse_condition() noexcept {
		const uint32_t saved = _condition_depth;
		_condition_depth = _zsh_loops ? _depth : kNoCondition;
		const node_index list = parse_compound_list();
		_condition_depth = saved;
		return list;
	}

	// In a test, the token just read closed a `[[ ]]` or an `(( ))` and no
	// separator followed it, so the test is over. Asked by at_list_terminator,
	// which parse_compound_list already calls, so its frame does not grow.
	[[gnu::noinline]] bool ends_condition() const noexcept {
		if (_index == 0)
			return false;
		const token& last = _tree.token_at(_index - 1);
		if (last.kind == token_kind::arith_command || last.kind == token_kind::rparen)
			return true;
		if (last.kind != token_kind::word)
			return false;
		const std::string_view text = text_of_token(_index - 1);
		// `]]`, and the keyword closing a compound command: zsh ends a list at
		// any complex command no separator follows, so `if (true) { ... }` and
		// `if { true } print x` find their bodies.
		return text == "]]" || ((last.flags & flag_keyword) != 0 &&
		                        (text == "}" || text == "fi" || text == "done" || text == "esac"));
	}

	// Whether a short body (#344) can begin here: something that starts a
	// command, and not a word that closes the construct around it.
	[[nodiscard]] bool starts_short_body() const noexcept {
		const token_kind k = peek().kind;
		if (k != token_kind::word && k != token_kind::lparen && k != token_kind::arith_command &&
		    !is_redirect_operator(k))
			return false;
		return !at_list_terminator();
	}

	// A zsh loop's body (#344): a do-group, a brace group, or - when `short_ok`
	// - one sublist. Pushed onto the scratch; a missing one is the construct's
	// defect.
	[[gnu::noinline]] void zsh_body(parse_error& defect, bool short_ok) noexcept {
		if (accept(reserved::kw_do)) {
			_scratch.push(do_body(defect));
			require(reserved::kw_done, defect);
		} else if (peek_reserved() == reserved::kw_lbrace) {
			_scratch.push(parse_brace_group());
		} else if (_aliases != nullptr && _aliases->loops_end_with_end()) [[unlikely]] {
			end_body(defect);
		} else if (short_ok && starts_short_body()) {
			_scratch.push(parse_and_or());
		} else {
			record_missing(defect, parse_error::missing_terminator);
		}
	}

	// A loop's body up to `end`: foreach's, and every loop's under cshjunkieloops.
	[[gnu::noinline]] void end_body(parse_error& defect) noexcept {
		++_foreach_depth;
		_scratch.push(do_body(defect));
		require(reserved::kw_end, defect);
		--_foreach_depth;
	}

	// zsh's `repeat word body` (#344): a do-group or a brace group, and under
	// shortrepeat or shortloops one sublist, a separator before it or not.
	[[gnu::noinline]] node_index parse_repeat() noexcept {
		const uint32_t first = _index;
		const uint32_t mark = mark_scratch();
		accept_keyword();  // `repeat`
		parse_error defect = parse_error::none;
		if (peek().kind == token_kind::word)
			_scratch.push(word_node(advance(), node_kind::word));
		else
			record_missing(defect, parse_error::missing_operand);
		if (peek().kind == token_kind::semi)
			advance();
		skip_newlines();
		zsh_body(defect, _short_repeat);
		node n;
		n.kind = node_kind::repeat_loop;
		n.error = defect;
		n.first_token = first;
		n.last_token = _index > first ? _index - 1 : first;
		commit_children(n, mark);
		return _tree.add_node(n);
	}

	// zsh's `foreach name ( word ... ) list end` (#344), a for loop.
	[[gnu::noinline]] node_index parse_foreach() noexcept {
		const uint32_t first = _index;
		const uint32_t mark = mark_scratch();
		_plain_word_position = true;
		accept_keyword();  // `foreach`
		_plain_word_position = false;
		parse_error defect = parse_error::none;
		uint32_t name_token = _index;
		if (peek().kind == token_kind::word)
			name_token = advance();
		else
			record_missing(defect, parse_error::missing_operand);
		if (peek().kind == token_kind::lparen)
			read_parenthesised_words(defect);
		else
			record_missing(defect, parse_error::missing_terminator);
		if (peek().kind == token_kind::semi)
			advance();
		skip_newlines();
		if (peek_reserved() == reserved::kw_do || peek_reserved() == reserved::kw_lbrace) {
			zsh_body(defect, false);
		} else {
			end_body(defect);
		}
		return finish_for(first, mark, defect, name_token, true);
	}

	node_index parse_case() noexcept {
		const uint32_t first = _index;
		const uint32_t mark = mark_scratch();
		accept_keyword();  // `case`
		parse_error defect = parse_error::none;

		// The subject is REQUIRED: `case; echo x` ran `echo x` at status 0 (#272).
		if (peek().kind == token_kind::word || opens_group_word())
			_scratch.push(word_node(advance(), node_kind::word, word_role::case_subject));
		else
			record_missing(defect, parse_error::missing_operand);
		// A `linebreak` is allowed on either side of `in`: `case a<newline>in` is one
		// clause in dash. Without skipping it the `in` was read as the first PATTERN
		// of the first item, which happened to produce dash's output for the cases
		// that reach it and would have become a syntax error here.
		//
		// And ONLY a linebreak: `case a in ; a) ...` is a syntax error in dash, and
		// skipping every separator here accepted it (#272). zsh takes both.
		skip_case_separators();
		// Without its `in` there are no items to read: what follows is not a
		// pattern list, and reading it as one named the wrong defect first.
		// zsh's `case word { ... }` takes braces for `in` and `esac`.
		reserved closer = reserved::kw_esac;
		uint32_t ranges = 0;
		bool has_in = false;
		if (_zsh_grammar && peek().length == 1 && peek_reserved() == reserved::kw_lbrace) [[unlikely]] {
			accept_keyword();
			closer = reserved::kw_rbrace;
			has_in = true;
		} else {
			has_in = require(reserved::kw_in, defect);
		}
		skip_case_separators();

		while (has_in && peek().kind != token_kind::end && peek_reserved() != closer) {
			const uint32_t item_first = _index;
			const uint32_t item_mark = mark_scratch();
			parse_error item_defect = parse_error::none;
			const uint32_t patterns = _word_groups ? zsh_case_patterns(item_defect)
			                                       : case_patterns(item_defect);
			if (_word_groups)
				for (uint32_t p = item_mark; ranges != kCaseHasRange && p < _scratch.size(); ++p)
					if (const uint32_t r = range_in(_tree[_scratch[p]].first_token); r != 0)
						ranges = r;

			// NOT require_list: a case item's `compound_list` is the one POSIX makes
			// optional, so `case a in b) ;; esac` and `case a in esac` are both valid
			// and dash runs them. The other exception is `program` itself (#58).
			_scratch.push(parse_compound_list(/*empty_is_valid=*/true));

			// zsh's `a) b) x;;`: nothing opened the second `)`.
			if (peek().kind == token_kind::rparen && _zsh_grammar) [[unlikely]]
				_scratch.push(error_node(advance(), parse_error::unexpected_operator));

			// Read before the terminator is consumed, so the node records which one
			// closed IT rather than whatever follows.
			const bool falls_through = peek().kind == token_kind::semi_and;
			// bash's `;;&` is zsh's `;|`; the lexer reads `;;` and `&`.
			bool tests_on = peek().kind == token_kind::semi_pipe;
			if (tests_on && !_zsh_grammar)
				record_missing(item_defect, parse_error::missing_terminator);

			node item;
			item.kind = node_kind::case_item;
			item.error = item_defect;
			item.first_token = item_first;
			item.last_token = _index > item_first ? _index - 1 : item_first;
			if (_bash_grammar && peek().kind == token_kind::dsemi) [[unlikely]] {
				const uint32_t end = peek().offset + peek().length;
				advance();
				if (peek().kind == token_kind::amp && peek().offset == end) {
					tests_on = true;
					advance();
				}
			}
			// The high bit says `;&` (POSIX.1-2024) closed this item rather than
			// `;;` or `esac` directly - the same packing for_loop uses for its name
			// token and `in` flag. run_case reads it to decide whether to keep
			// running into the NEXT item's body without testing its pattern.
			item.aux = patterns | (falls_through ? kCaseFallsThrough : 0u) |
			           (tests_on ? kCaseTestsOn : 0u);
			commit_children(item, item_mark);
			_scratch.push(_tree.add_node(item));

			if (peek().kind == token_kind::dsemi || peek().kind == token_kind::semi_and ||
			    peek().kind == token_kind::semi_pipe)
				advance();
			// `case_item: pattern ')' compound_list DSEMI linebreak` - a linebreak and
			// nothing else, so `a) echo;; ; esac` is refused as dash refuses it.
			skip_newlines();
			if (_index == item_first)  // progress guarantee
				break;
		}
		require(closer, defect);

		node n;
		n.kind = node_kind::case_clause;
		n.aux = ranges;
		n.error = defect;
		n.first_token = first;
		n.last_token = _index > first ? _index - 1 : first;
		commit_children(n, mark);
		return _tree.add_node(n);
	}

	// Whether a case pattern may have a numeric range: case_clause's aux.
	[[nodiscard]] uint32_t range_in(uint32_t at) const noexcept {
		if ((_tree.token_at(at).flags & flag_literal) != 0)
			return 0;
		uint32_t found = 0;
		for (const char c : text_of_token(at)) {
			if (c == '<' || c == '~')
				return kCaseHasRange;
			if (c == '$' || c == '`')
				found = kCaseMayExpandToRange;
		}
		return found;
	}

	void skip_case_separators() noexcept {
		skip_newlines();
		while (_zsh_grammar && peek().kind == token_kind::semi) [[unlikely]] {
			advance();
			skip_newlines();
		}
	}

	// A case item's patterns and the `)` after them, POSIX's way: an optional
	// `(`, then WORDs separated by `|`.
	[[gnu::noinline]] uint32_t case_patterns(parse_error& item_defect) noexcept {
		uint32_t patterns = 0;
		// An optional leading '(' is allowed before the first pattern.
		if (peek().kind == token_kind::lparen)
			advance();

		while (peek().kind == token_kind::word) {
			_scratch.push(pattern_node(advance()));
			++patterns;
			if (peek().kind != token_kind::pipe)
				break;
			advance();  // `|` separates alternative patterns
		}
		// `case a in ) echo y;; esac` has no pattern at all, which the grammar's
		// `pattern: WORD | pattern '|' WORD` does not allow (#272).
		if (patterns == 0)
			record_missing(item_defect, parse_error::missing_operand);
		// The `)` closing the pattern list is what dash names for `case a in`
		// itself - `expecting ")"`. Recorded on the ITEM rather than on the clause
		// so `case a in a) x;; b x;; esac` points at the item that is wrong.
		require(token_kind::rparen, item_defect);
		return patterns;
	}

	// The same in zsh's grammar (groups_in_words), where a pattern is read as
	// zsh's lexer reads it: groups whole, blanks and `|` inside them included,
	// and an alternative may be empty (`a||b)`, `|b)`). A leading `(` either
	// opens the list or a group of the first pattern, and zsh tells the two
	// apart by what follows the balanced word it begins: `)` or `|` means a
	// pattern (`(a)(b))`), anything else the list, whose parentheses come off
	// and whose `|`s split it (`( a | (b) ) cmd`).
	[[gnu::noinline]] uint32_t zsh_case_patterns(parse_error& item_defect) noexcept {
		// A list that opens with a plain word is read in command mode for as
		// long as command mode reads it as case_pattern would: a word with no
		// `(` or `<` against its end, and `|`, `||` and `)`. Only a token that
		// is not one of those is relexed, and the mode switched from there on.
		// A POSIX list - nearly every one - so costs what case_patterns does.
		if (peek().kind != token_kind::word) [[unlikely]] {
			if (!relex_current(lex_mode::case_pattern))
				return case_patterns(item_defect);
			if (peek().kind == token_kind::word && !peek().is_error() &&
			    text_of_token(_index).front() == '(' && !pattern_follows(peek()))
				return split_case_list();
			_lex_mode = lex_mode::case_pattern;
		}
		uint32_t patterns = 0;
		for (;;) {
			if (_lex_mode == lex_mode::command && needs_pattern_mode(peek())) [[unlikely]] {
				if (!relex_current(lex_mode::case_pattern))
					break;
				_lex_mode = lex_mode::case_pattern;
			}
			if (peek().kind == token_kind::word) {
				_scratch.push(pattern_node(advance()));
			} else if (peek().kind == token_kind::pipe || peek().kind == token_kind::rparen ||
			           peek().kind == token_kind::or_if) {
				_scratch.push(word_node(pattern_token(peek().offset, 0), node_kind::word,
				                        word_role::pattern));
			} else {
				break;
			}
			++patterns;
			// `||` is two separators with an empty pattern between them: the
			// lexer reads it as one operator, as it does everywhere.
			if (peek().kind == token_kind::or_if) {
				const uint32_t between = peek().offset + 1;
				advance();
				_scratch.push(word_node(pattern_token(between, 0), node_kind::word,
				                        word_role::pattern));
				++patterns;
				continue;
			}
			if (peek().kind != token_kind::pipe)
				break;
			advance();
		}
		_lex_mode = lex_mode::command;
		if (patterns == 0)
			record_missing(item_defect, parse_error::missing_operand);
		require(token_kind::rparen, item_defect);
		return patterns;
	}

	// Whether command mode may have read `t` other than case_pattern would.
	[[nodiscard]] bool needs_pattern_mode(const token& t) const noexcept {
		if (t.kind == token_kind::word) {
			const std::string_view src = _lexer.source();
			const uint32_t end = t.end_offset();
			return end < src.size() && (src[end] == '(' || src[end] == '<');
		}
		return t.kind != token_kind::pipe && t.kind != token_kind::rparen &&
		       t.kind != token_kind::or_if;
	}

	// `( a | (b) )`, one balanced word: its parentheses are the item's, and the
	// patterns are what its top-level `|`s separate, blanks trimmed.
	[[gnu::noinline]] uint32_t split_case_list() noexcept {
		const token whole = peek();
		const std::string_view text = text_of_token(_index);
		uint32_t patterns = 0;
		uint32_t piece = 1;
		int depth = 0;
		for (uint32_t i = 1; i < text.size(); ++i) {
			const bool last = i + 1 == text.size();
			const char c = last ? '|' : text[i];
			if (c == '\\' && i + 2 < text.size()) {
				++i;
				continue;
			}
			if (c == '\'' || c == '"') {
				const size_t close = text.find(c, i + 1);
				if (close != std::string_view::npos && close + 1 < text.size())
					i = static_cast<uint32_t>(close);
				continue;
			}
			if (c == '(' || c == '[')
				++depth;
			else if ((c == ')' || c == ']') && depth > 0)
				--depth;
			if (c != '|' || (depth != 0 && !last))
				continue;
			uint32_t from = piece, to = i;
			while (from < to && is_pattern_blank(text[from]))
				++from;
			while (to > from && is_pattern_blank(text[to - 1]))
				--to;
			_scratch.push(pattern_node(pattern_token(whole.offset + from, to - from)));
			++patterns;
			piece = i + 1;
		}
		advance();
		return patterns;
	}

	static constexpr bool is_pattern_blank(char c) noexcept {
		return c == ' ' || c == '\t' || c == '\n';
	}

	// Whether a `)` or a `|` follows the word `w`, blanks between.
	[[nodiscard]] bool pattern_follows(const token& w) const noexcept {
		const std::string_view src = _lexer.source();
		uint32_t at = w.end_offset();
		while (at < src.size() && (src[at] == ' ' || src[at] == '\t'))
			++at;
		return at < src.size() && (src[at] == ')' || src[at] == '|');
	}

	// A word token over `length` bytes of the input at `offset`, added for a
	// pattern zsh's grammar cuts out of a larger word. Not literal, so it is
	// always expanded the long way.
	[[nodiscard]] uint32_t pattern_token(uint32_t offset, uint32_t length) noexcept {
		token t;
		t.kind = token_kind::word;
		t.offset = offset;
		t.length = length;
		return _tree.add_token(t);
	}

	// Lexes the token the parser is looking at again, in `mode`: it was lexed
	// as a command word before anything knew it begins a case pattern. Only
	// for a token straight from the input and the last one drawn, which nothing
	// refers to yet; false otherwise, and nothing changes.
	bool relex_current(lex_mode mode) noexcept {
		const token old = peek();
		if (!_alias_stack.empty() || old.kind == token_kind::end ||
		    _index + 1 != _tree.token_count() || old.offset >= _lexer.source().size())
			return false;
		_lexer.seek(old.offset);
		token t = _lexer.next(mode);
		t.flags |= old.flags & flag_preceded_by_blank;
		_tree.set_token(_index, t);
		if (_lexer.incomplete())
			mark_incomplete();
		return true;
	}

	// `ls (a|b)*`: whether the `(` here, where a word belongs, opens a pattern's
	// group in zsh's grammar. The token becomes that word.
	[[nodiscard]] bool opens_group_word() noexcept {
		const token_kind k = peek().kind;
		return (k == token_kind::lparen || k == token_kind::arith_command) && group_word();
	}
	[[gnu::noinline, gnu::cold]] bool group_word() noexcept {
		const token old = peek();
		if (!_word_groups || (old.kind != token_kind::lparen && old.kind != token_kind::arith_command) ||
		    _index + 1 != _tree.token_count())
			return false;
		const uint32_t base = _alias_stack.empty() ? 0 : _alias_stack.back().base;
		lexer& from = _alias_stack.empty() ? _lexer : _alias_stack.back().lex;
		if (old.offset < base || old.offset - base >= from.source().size())
			return false;
		from.seek(old.offset - base);
		token t = from.group_word();
		if (t.length == 0) {
			from.seek(old.end_offset() - base);
			return false;
		}
		t.offset += base;
		if (t.is_error())
			t.error_offset += base;
		t.flags |= old.flags & flag_preceded_by_blank;
		_tree.set_token(_index, t);
		if (from.incomplete())
			mark_incomplete();
		return true;
	}

	// bash reads `h[a b]=x` and, in a list, `([a b]=x)` as one word: a `[`
	// after the name of an assignment, or at the start of an element, takes
	// all that comes before its `]`, blanks and newlines too. The lexer cut the
	// word at the first of them; it is put together again here. As
	// relex_current: only the last token drawn, and only from the input. A
	// command's word is left alone when no `=` follows the `]`; an element with
	// no `]` at all is unterminated.
	[[gnu::noinline]] void widen_subscript(bool element) noexcept {
		const std::string_view text = text_of_token(_index);
		size_t open = 0;
		if (!element) {
			if (!shell_name::starts(text))
				return;
			open = shell_name::end(text);
			if (open == text.size() || text[open] != '[') [[likely]]
				return;
		}
		if (subscript_end(text, static_cast<uint32_t>(open), false) != open)
			return;
		token t = peek();
		if (!_alias_stack.empty() || _index + 1 != _tree.token_count() ||
		    t.offset >= _lexer.source().size())
			return;
		const std::string_view source = _lexer.source();
		const auto from = static_cast<uint32_t>(t.offset + open);
		const uint32_t close = subscript_end(source, from, false);
		if (close == from) {
			if (element) {
				t.error = token_error::unterminated_group;
				_tree.set_token(_index, t);
				mark_incomplete();
			}
			return;
		}
		uint32_t end = close;
		uint8_t flags = 0;
		const std::string_view rest = source.substr(close);
		const bool assigns = rest.starts_with('=') || rest.starts_with("+=");
		if (!assigns && !element)
			return;
		_lexer.seek(close);
		if (assigns || (!rest.empty() && std::string_view{" \t\n();&|<>#"}.find(rest[0]) ==
		                                     std::string_view::npos)) {
			const token tail = _lexer.next(lex_mode::command);
			end = tail.end_offset();
			flags = tail.flags;
			t.error = tail.error;
			if (_lexer.incomplete())
				mark_incomplete();
		}
		t.length = end - t.offset;
		t.flags = static_cast<uint8_t>((t.flags | flags) & ~(flag_literal | flag_open_bracket));
		_tree.set_token(_index, t);
	}

	// bash's `let x=( 1 + 2 )` (#471): what stands in the parentheses right after
	// the `=` belongs to the word, blanks and quotes too, for `let` to evaluate.
	// The word at `at`, with the `(` as the current token.
	[[gnu::noinline, gnu::cold, clang::minsize]] node_index let_operand(uint32_t at) noexcept {
		const std::string_view text = text_of_token(at);
		const uint32_t start = _tree.token_at(at).offset;
		if ((peek().flags & flag_preceded_by_blank) != 0 || !_alias_stack.empty() ||
		    text.size() < 2 || !shell_name::starts(text) || text.back() != '=')
			return word_node(at, node_kind::word);
		uint32_t end = 0;
		for (int depth = 0;;) {
			const token& t = peek();
			if (t.kind == token_kind::lparen)
				++depth;
			else if (t.kind == token_kind::rparen)
				--depth;
			else if (t.kind == token_kind::end)
				mark_incomplete();
			if (t.kind != token_kind::rparen && t.kind != token_kind::newline && ends_command(t.kind))
				return error_node(at, parse_error::unexpected_operator);
			end = t.end_offset();
			advance();
			if (depth == 0)
				break;
		}
		// In place: a token of its own would stand behind the one already looked at.
		token whole = _tree.token_at(at);
		whole.length = end - start;
		whole.flags &= flag_preceded_by_blank;
		_tree.set_token(at, whole);
		return word_node(at, node_kind::word);
	}

	node_index parse_brace_group() noexcept {
		const uint32_t first = _index;
		const uint32_t mark = mark_scratch();
		// Before the `{` is stepped over: that draws the group's first word.
		++_brace_depth;
		accept_keyword();  // `{`
		parse_error defect = parse_error::none;
		// `{ }` and `f() { }` both ran to status 0; dash refuses both, because the
		// grammar is `{ compound_list }` and a compound_list holds at least one
		// and_or. A group holding nothing but a REDIRECTION is a different thing and
		// stays valid - `{ >/dev/null; }` is a simple command with no words (#58).
		// zsh runs an empty one, as it runs an empty `( )`.
		const node_index list = parse_compound_list();
		_scratch.push(_zsh_grammar ? list : require_list(list, defect));
		// Before the `}` is stepped over, for the same reason: the word after it
		// is outside this group.
		--_brace_depth;
		require(reserved::kw_rbrace, defect);

		node n;
		n.kind = node_kind::brace_group;
		n.error = defect;
		n.first_token = first;
		n.last_token = _index > first ? _index - 1 : first;
		commit_children(n, mark);
		return _tree.add_node(n);
	}

	node_index parse_subshell() noexcept {
		const uint32_t first = _index;
		const uint32_t mark = mark_scratch();
		advance();  // `(`
		parse_error defect = parse_error::none;
		const node_index list = parse_compound_list();  // `( )` - see parse_brace_group
		_scratch.push(_zsh_grammar ? list : require_list(list, defect));
		require(token_kind::rparen, defect);

		node n;
		n.kind = node_kind::subshell;
		n.error = defect;
		n.first_token = first;
		n.last_token = _index > first ? _index - 1 : first;
		commit_children(n, mark);
		return _tree.add_node(n);
	}

	// --- `[[ ... ]]` (#320, ADR-0017) -----------------------------------------
	//
	//   conditional := `[[` or `]]`
	//   or          := and ( `||` and )*
	//   and         := not ( `&&` not )*
	//   not         := `!` not | primary
	//   primary     := `(` or `)` | -X word | word binop word | word
	//
	// Every token inside is lexed in lex_mode::conditional, and the operand after
	// a binary operator in conditional_operand, which is the only lexing the
	// construct needs of its own: `<` and `>` arrive as the redirection
	// operators and `(`, `)`, `&&`, `||` as themselves, and the parser reads them
	// as the conditional's grammar. Newlines between tokens are blanks.
	//
	// A malformed expression is ONE defect on the conditional node, the first
	// one found, and the rest up to `]]` is stepped over - so the phrase is
	// zsh's "condition expected" and nothing inside is ever run.

	[[nodiscard]] bool at_cond_close() const noexcept {
		return peek().kind == token_kind::word && text_of_token(_index) == "]]";
	}

	// Consumes the token the parser is looking at, lexing the next one in `mode`.
	uint32_t advance_as(lex_mode mode) noexcept {
		_lex_mode = mode;
		const uint32_t consumed = advance();
		_lex_mode = lex_mode::conditional;
		return consumed;
	}

	void skip_cond_newlines() noexcept {
		while (peek().kind == token_kind::newline)
			advance_as(lex_mode::conditional);
	}

	// The operand position the grammar requires something in, and nothing is.
	node_index cond_missing() noexcept {
		if (_cond_defect == parse_error::none && _zsh_grammar && _cond_no_condition == 0 &&
		    peek().kind != token_kind::end)
			_cond_no_condition = _index | cond_stopped_at;
		record_missing(_cond_defect, parse_error::missing_operand);
		return no_node;
	}

	// zsh's "condition expected: WORD": the word that begins no condition.
	node_index cond_expected(uint32_t word) noexcept {
		if (_cond_defect == parse_error::none && !_bash_grammar)
			_cond_no_condition = word;
		return cond_missing();
	}

	static cond_op unary_op_of(std::string_view text) noexcept {
		if (text.size() != 2 || text[0] != '-')
			return cond_op::unknown;
		switch (text[1]) {
			case 'n': return cond_op::nonempty;
			case 'z': return cond_op::empty;
			case 'a': case 'e': return cond_op::exists;
			case 'f': return cond_op::regular;
			case 'd': return cond_op::directory;
			case 'r': return cond_op::readable;
			case 'w': return cond_op::writable;
			case 'x': return cond_op::executable;
			case 's': return cond_op::non_empty_file;
			case 'h': case 'L': return cond_op::symlink;
			case 'b': return cond_op::block;
			case 'c': return cond_op::character;
			case 'p': return cond_op::fifo;
			case 'S': return cond_op::socket;
			case 'g': return cond_op::setgid;
			case 'u': return cond_op::setuid;
			case 'k': return cond_op::sticky;
			case 'O': return cond_op::owned;
			case 'G': return cond_op::group_owned;
			case 'N': return cond_op::modified;
			case 't': return cond_op::terminal;
			case 'o': return cond_op::option;
			case 'v': return cond_op::variable;
			default:  return cond_op::unknown;
		}
	}

	// The binary operator the token at `i` spells, or unknown.
	[[nodiscard]] cond_op binary_op_at(uint32_t i) const noexcept {
		const token& t = _tree.token_at(i);
		if (t.kind == token_kind::less)
			return cond_op::str_lt;
		if (t.kind == token_kind::great)
			return cond_op::str_gt;
		// The text decides alone: any quoting makes it a different text, and
		// `=~` is never flag_literal, a `~` being a tilde byte.
		if (t.kind != token_kind::word)
			return cond_op::unknown;
		const std::string_view text = text_of_token(i);
		if (text == "==" || text == "=") return cond_op::str_eq;
		if (text == "!=") return cond_op::str_ne;
		if (text == "=~") return cond_op::regex;
		if (text == "-eq") return cond_op::int_eq;
		if (text == "-ne") return cond_op::int_ne;
		if (text == "-lt") return cond_op::int_lt;
		if (text == "-le") return cond_op::int_le;
		if (text == "-gt") return cond_op::int_gt;
		if (text == "-ge") return cond_op::int_ge;
		if (text == "-nt") return cond_op::newer;
		if (text == "-ot") return cond_op::older;
		if (text == "-ef") return cond_op::same_file;
		return cond_op::unknown;
	}

	[[nodiscard]] bool at_cond_word() const noexcept {
		return peek().kind == token_kind::word && !at_cond_close();
	}

	node_index cond_node(node_kind kind, uint32_t first, cond_op op, uint32_t mark) noexcept {
		node n;
		n.kind = kind;
		n.first_token = first;
		n.last_token = _index > first ? _index - 1 : first;
		n.aux = static_cast<uint32_t>(op);
		commit_children(n, mark);
		return _tree.add_node(n);
	}

	node_index parse_cond_primary() noexcept {
		skip_cond_newlines();
		if (peek().kind == token_kind::lparen) {
			const depth_guard guard{*this};
			if (guard.too_deep())
				return too_deep_node();
			advance_as(lex_mode::conditional);
			const node_index inner = parse_cond_or();
			if (inner == no_node)
				return no_node;
			skip_cond_newlines();
			if (peek().kind != token_kind::rparen)
				return cond_missing();
			advance_as(lex_mode::conditional);
			return inner;
		}
		if (!at_cond_word())
			return cond_missing();

		const uint32_t first = _index;
		const uint32_t mark = mark_scratch();
		const token& w1 = peek();
		const std::string_view text1 = text_of_token(first);
		const bool dashed = (w1.flags & flag_literal) != 0 && text1[0] == '-';
		const bool dash_word = dashed && text1.size() >= 2;
		const uint32_t left = advance_as(lex_mode::conditional);

		// bash decides on the first word: a unary operator takes whatever word is
		// next, `[[ -f == ]]`, and needs one; any other `-X` is text.
		if (_bash_grammar && dash_word) [[unlikely]] {
			const cond_op unary = unary_op_of(text1);
			if (unary != cond_op::unknown || text1 == "-R") {
				if (!at_cond_word())
					return cond_missing();
				_scratch.push(word_node(advance_as(lex_mode::conditional), node_kind::word,
				                        word_role::cond_operand));
				return cond_node(node_kind::cond_unary, first, unary, mark);
			}
		}

		// `word op word`: the operator decides how the next word is lexed.
		const cond_op binary = binary_op_at(_index);
		if (binary != cond_op::unknown) {
			_scratch.push(word_node(left, node_kind::word, word_role::cond_operand));
			advance_as(binary == cond_op::regex ? lex_mode::conditional_regex
			                                    : lex_mode::conditional_operand);
			if (!at_cond_word()) {
				_scratch.truncate(mark);
				return binary == cond_op::str_lt || binary == cond_op::str_gt ? cond_missing()
				                                                              : cond_expected(first);
			}
			const word_role role = binary == cond_op::str_eq || binary == cond_op::str_ne
				? word_role::cond_pattern
				: binary == cond_op::regex ? word_role::cond_regex : word_role::cond_operand;
			const uint32_t right = advance_as(lex_mode::conditional);
			_scratch.push(role == word_role::cond_pattern ? pattern_node(right, role)
			                                              : word_node(right, node_kind::word, role));
			return cond_node(node_kind::cond_binary, first, binary, mark);
		}
		if (dash_word && !_bash_grammar) {
			// `-X word`. A `-X` zsh has no test for still parses, and fails when it
			// runs; so does a two-byte one with nothing after it (`[[ -f ]]`).
			if (at_cond_word()) {
				const cond_op unary = unary_op_of(text1);
				// A module's test takes as many words as are there, patterns among
				// them, such as zsh's completion conditions: `[[ -prefix 1 (a|b): ]]`.
				const lex_mode then = unary == cond_op::unknown ? lex_mode::conditional_operand
				                                                : lex_mode::conditional;
				_scratch.push(word_node(advance_as(then), node_kind::word, word_role::cond_operand));
				if (!at_cond_word()) [[likely]]
					return cond_node(node_kind::cond_unary, first, unary, mark);
				while (at_cond_word())
					_scratch.push(word_node(advance_as(then), node_kind::word,
					                        word_role::cond_operand));
				return cond_node(node_kind::cond_unary, first, cond_op::unknown, mark);
			}
			if (text1.size() == 2)
				return cond_node(node_kind::cond_unary, first, cond_op::unknown, mark);
		}
		if (dashed && !dash_word && !_bash_grammar && !at_cond_word())  // `[[ - ]]`
			return cond_expected(first);
		// A lone operand is true when it is not empty; a second word with no
		// operator between them is zsh's "condition expected".
		if (at_cond_word()) {
			// `a -xyz b` is zsh's test of a module, and fails when it runs.
			const uint32_t op = _index;
			if (_bash_grammar || (peek().flags & flag_literal) == 0 ||
			    text_of_token(op).size() < 3 || text_of_token(op)[0] != '-')
				return cond_expected(first);
			advance_as(lex_mode::conditional);
			if (!at_cond_word())
				return cond_expected(first);
			_scratch.push(word_node(left, node_kind::word, word_role::cond_operand));
			_scratch.push(word_node(advance_as(lex_mode::conditional), node_kind::word,
			                        word_role::cond_operand));
			return cond_node(node_kind::cond_unary, op, cond_op::unknown, mark);
		}
		_scratch.push(word_node(left, node_kind::word, word_role::cond_operand));
		return cond_node(node_kind::cond_unary, first, cond_op::nonempty, mark);
	}

	node_index parse_cond_not() noexcept {
		skip_cond_newlines();
		if (peek().kind != token_kind::word || (peek().flags & flag_literal) == 0 ||
		    text_of_token(_index) != "!")
			return parse_cond_primary();
		const depth_guard guard{*this};
		if (guard.too_deep())
			return too_deep_node();
		const uint32_t first = _index;
		_tree.mark_keyword(_index);
		advance_as(lex_mode::conditional);
		const node_index inner = parse_cond_not();
		if (inner == no_node)
			return no_node;
		const uint32_t mark = mark_scratch();
		_scratch.push(inner);
		return cond_node(node_kind::cond_not, first, cond_op::unknown, mark);
	}

	// `&&` and `||` make ONE node holding every operand of the run, so a
	// thousand-long `a && b && ...` is a loop to evaluate rather than a thousand
	// frames of recursion.
	node_index parse_cond_run(node_kind kind, token_kind joiner) noexcept {
		const uint32_t mark = mark_scratch();
		const node_index first =
			kind == node_kind::cond_or ? parse_cond_run(node_kind::cond_and, token_kind::and_if)
			                           : parse_cond_not();
		if (first == no_node)
			return no_node;
		_scratch.push(first);
		for (;;) {
			skip_cond_newlines();
			if (peek().kind != joiner)
				break;
			advance_as(lex_mode::conditional);
			const node_index next =
				kind == node_kind::cond_or ? parse_cond_run(node_kind::cond_and, token_kind::and_if)
				                           : parse_cond_not();
			if (next == no_node) {
				_scratch.truncate(mark);
				return no_node;
			}
			_scratch.push(next);
		}
		if (_scratch.size() - mark == 1) {
			_scratch.truncate(mark);
			return first;
		}
		node n;
		n.kind = kind;
		n.first_token = _tree[first].first_token;
		n.last_token = _tree[_scratch[_scratch.size() - 1]].last_token;
		commit_children(n, mark);
		return _tree.add_node(n);
	}

	node_index parse_cond_or() noexcept {
		return parse_cond_run(node_kind::cond_or, token_kind::or_if);
	}

	node_index parse_conditional() noexcept {
		const uint32_t first = _index;
		const uint32_t mark = mark_scratch();
		const parse_error outer = std::exchange(_cond_defect, parse_error::none);
		const uint32_t outer_word = std::exchange(_cond_no_condition, 0);
		_tree.mark_keyword(_index);
		advance_as(lex_mode::conditional);  // `[[`
		skip_cond_newlines();

		const node_index expr = at_cond_close() ? cond_missing() : parse_cond_or();
		if (expr != no_node) {
			_scratch.push(expr);
			skip_cond_newlines();
			// Something other than `]]` after a whole expression: `[[ a ) ]]`.
			if (!at_cond_close() && peek().kind != token_kind::end) {
				if (at_cond_word() && _tree[expr].kind == node_kind::cond_binary)
					cond_expected(_tree[expr].first_token | cond_after_whole);
				else
					cond_missing();
			}
		}
		// Recovery: step over what is left of a malformed expression, up to its
		// `]]` or to whatever ends a command, so none of it is read as commands.
		while (_cond_defect != parse_error::none && !at_cond_close()) {
			const token_kind k = peek().kind;
			if (k == token_kind::end || k == token_kind::newline || k == token_kind::semi ||
			    k == token_kind::amp || k == token_kind::pipe || k == token_kind::dsemi ||
			    k == token_kind::semi_and || k == token_kind::semi_pipe)
				break;
			advance_as(lex_mode::conditional);
		}
		if (at_cond_close()) {
			_tree.mark_keyword(_index);
			advance_as(lex_mode::command);
		} else {
			record_missing(_cond_defect, parse_error::missing_terminator);
		}
		_lex_mode = lex_mode::command;

		node n;
		n.kind = node_kind::conditional;
		n.error = std::exchange(_cond_defect, outer);
		n.aux = std::exchange(_cond_no_condition, outer_word);
		n.first_token = first;
		n.last_token = _index > first ? _index - 1 : first;
		commit_children(n, mark);
		return _tree.add_node(n);
	}

	// Dispatches on what a command starts with. A reserved word here is a keyword;
	// the same word after a command name is an argument, which is what makes
	// `echo if` print `if`.
	// `name ( ) compound-command`. There is no keyword, so this is recognised by
	// SHAPE: a word in command position followed by `(` then `)`. It must be
	// checked before parse_command consumes the name as a command.
	// `Alias` only tells the callers apart: with one caller each, the optimizer keeps
	// the test inside parse_command_or_compound, which every command goes through.
	template <bool Alias = false>
	[[nodiscard]] bool at_function_definition() noexcept {
		if (peek().kind != token_kind::word || peek_reserved() != reserved::none)
			return false;
		token after[2];
		probe_ahead(after, 2);
		// `f=()` is an empty Array, not a function called `f=` (#283): a list head
		// with its `(` right against it. dash calls the old reading a syntax error.
		if (after[0].kind == token_kind::lparen &&
		    (after[0].flags & flag_preceded_by_blank) == 0 &&
		    extended_head_at(_index).list_capable)
			return false;
		return after[0].kind == token_kind::lparen &&
		       after[1].kind == token_kind::rparen;
	}
	// The same for the word of a pack's alias (#519).
	[[nodiscard]] [[gnu::noinline, gnu::cold]] bool defines_function() noexcept {
		return at_function_definition<true>();
	}

	// Lexes the next tokens WITHOUT consuming them, from wherever the next token
	// would actually come from: the innermost alias body first, the ones outside it
	// next, the input last.
	//
	// Probing the input alone was wrong the moment an alias could supply the
	// lookahead: `alias def='f()'` puts both parentheses in the alias body, and a
	// probe over the source saw whatever happened to sit at a virtual offset past
	// the end of it. Copies, because a probe must consume nothing - a lexer owns no
	// input and copying one is three words.
	// The alias a PROBED word names, if it names one. Separate from
	// try_substitute_alias because a probed token is not in the tree: its offsets are
	// relative to the body it was lexed from, so the text comes in as an argument
	// rather than through text_of_token.
	[[nodiscard]] bool probe_alias_value(const token& t, std::string_view from,
	                                     std::string_view& value) const noexcept {
		if (_aliases == nullptr || t.kind != token_kind::word || t.is_error())
			return false;
		if (static_cast<size_t>(t.offset) + t.length > from.size())
			return false;
		const std::string_view raw = from.substr(t.offset, t.length);
		char joined[64];
		std::string_view name;
		if ((t.flags & syntax::flag_literal) != 0)
			name = raw;
		else if (!name_across_line_continuations(raw, joined, sizeof joined, name))
			return false;
		// The same rule the real substitution applies: a reserved word is not an
		// alias. There is no plain-word position to except here, because a function
		// definition's name is never a keyword.
		if (reserved_of(name) != reserved::none)
			return false;
		return _aliases->lookup_alias(name, value);
	}

	[[gnu::always_inline]] void probe_ahead(token* out, size_t count) noexcept {
		// Text and position rather than lexer copies, so nothing here needs a lexer
		// that can be default-constructed. A lexer owns neither, which is what makes
		// resuming one at a recorded position the same operation as starting it.
		//
		// trailing_blank travels with the frame for the same reason it does on
		// alias_frame: the eligible word is the one drawn once the body RUNS OUT, and
		// a probe that ignored it could not see a lookahead token that does not exist
		// until an alias is substituted. `alias f='f ' p='()'` is exactly that - the
		// name ends one body and both parentheses are a second alias the trailing
		// blank makes eligible (alias-p.tst:439).
		struct probe_frame { std::string_view text; uint32_t at; bool trailing_blank; };
		probe_frame bodies[kMaxAliasDepth];
		size_t depth = 0;
		for (const auto& frame : _alias_stack) {
			if (depth == static_cast<size_t>(kMaxAliasDepth))
				break;
			bodies[depth++] = {frame.lex.source(), frame.lex.position(),
			                   frame.trailing_blank};
		}
		// THE LEXER'S VIEW, not the tree's. They are the same text for the input
		// itself, and different while a command substitution's interior is being
		// parsed: the interior is bounded by handing the lexer a view that ends at
		// its last byte (#104). Reading the tree's source here probed straight past
		// that bound and into the rest of the script - correct answers, because the
		// probe only ever looks for `(` and `)`, but it scanned every construct
		// between the interior and the end of the input, once per interior, which
		// made a 100 KiB paste with a thousand substitutions in it QUADRATIC.
		probe_frame input{_lexer.source(), _lexer.position(), false};
		for (size_t i = 0; i < count; ++i) {
			bool eligible = false;
			// Bounded rather than `for (;;)`: each round either draws the token or
			// pushes a body, and the depth ceiling is what stops `alias a=b; alias b=a`
			// from spinning here as well as in try_substitute_alias.
			for (int guard = 0; guard <= kMaxAliasDepth; ++guard) {
				probe_frame& from = depth == 0 ? input : bodies[depth - 1];
				lexer probe{from.text, from.at};
				out[i] = probe.next(lex_mode::command);
				// The probe wants the next GRAMMAR token; trivia is not one (#103).
				while (out[i].kind == token_kind::comment)
					out[i] = probe.next(lex_mode::command);
				if (out[i].kind == token_kind::end && depth != 0) {
					eligible = eligible || from.trailing_blank;
					--depth;
					continue;
				}
				from.at = probe.position();
				if (!eligible)
					break;
				std::string_view value;
				if (!probe_alias_value(out[i], from.text, value) ||
				    depth == static_cast<size_t>(kMaxAliasDepth))
					break;
				// A body already being probed is not re-entered, which is the cycle
				// guard try_substitute_alias states over the real stack.
				bool cycle = false;
				for (size_t d = 0; d < depth; ++d)
					cycle = cycle || bodies[d].text == value;
				for (const auto& frame : _alias_stack)
					cycle = cycle || frame.text == value;
				if (cycle)
					break;
				bodies[depth++] = {value, 0,
				                   !value.empty() &&
				                       (value.back() == ' ' || value.back() == '\t')};
				// The head of the replacement is itself subject to substitution, as in
				// try_substitute_alias, so eligibility carries into the new body.
			}
		}
	}

	// zsh refuses `f() { }` whose `f` came from an alias and whose `()` did not,
	// unless aliasfuncdef is set. The parser stands on the `(`; no_node when the
	// definition is one.
	[[gnu::noinline]] node_index function_of_alias(uint32_t first) noexcept {
		if (!_zsh_grammar || _aliases == nullptr || _aliases->aliases_name_functions())
			return no_node;
		const tree::text_region* const here = _tree.region_of(peek().offset);
		for (uint32_t i = first; i < _index; ++i) {
			const tree::text_region* const from = _tree.region_of(_tree.token_at(i).offset);
			if (from != nullptr && from != here) {
				node n;
				n.kind = node_kind::error;
				n.error = parse_error::function_of_alias;
				n.aux = i;
				n.first_token = n.last_token = _index;
				return _tree.add_node(n);
			}
		}
		return no_node;
	}

	// dash takes only a variable's name for a function's (#347). One with quotes
	// or a `$` is the executor's to refuse, and `:` and `.` are left alone: they
	// go on being the builtins.
	[[nodiscard]] bool dash_refuses_function(uint32_t name_token) const noexcept {
		if ((_tree.token_at(name_token).flags & flag_literal) == 0)
			return false;
		const std::string_view name = text_of_token(name_token);
		if (name == ":" || name == ".")
			return false;
		return !shell_name::is(name);
	}

	node_index parse_function_definition() noexcept {
		const uint32_t first = _index;
		const uint32_t name_token = advance();  // the name
		if (_dash_grammar && dash_refuses_function(name_token)) [[unlikely]]
			return error_node(first, parse_error::bad_function_name);
		if (_tree.region_count() != 0) [[unlikely]]
			if (const node_index refused = function_of_alias(name_token); refused != no_node)
				return refused;
		advance();  // (
		advance();  // )
		// `fname '(' ')' linebreak function_body`: newlines may stand here and
		// nothing else may. Skipping every separator made `f() & { ...; }` and
		// `f() ; { ...; }` definitions (#272).
		skip_newlines();

		const uint32_t mark = mark_scratch();
		// The body is a compound command - in practice a brace group, but POSIX
		// permits any of them. dash and zsh take any command, bash does not.
		const uint32_t body = _index;
		_scratch.push(parse_command_or_compound());
		if (_bash_grammar) [[unlikely]] {
			const node_kind kind = _tree[_scratch[_scratch.size() - 1]].kind;
			if (kind == node_kind::simple_command || kind == node_kind::function_definition)
				_scratch.push(error_node(body, parse_error::unexpected_operator));
		}

		node n;
		n.kind = node_kind::function_definition;
		n.first_token = first;
		n.last_token = _index > first ? _index - 1 : first;
		n.aux = name_token;
		commit_children(n, mark);
		return _tree.add_node(n);
	}

	// `function name [()] body` (#347). The same function_definition node as
	// `name() body`, its first token the keyword; an optional `()` after the
	// name, then newlines, then any compound command. zsh's several names
	// (`function a b { }`) are not taken: the node holds one.
	node_index parse_function_keyword() noexcept {
		const uint32_t first = _index;
		const uint32_t mark = mark_scratch();
		_plain_word_position = true;
		accept_keyword();  // `function`
		_plain_word_position = false;
		parse_error defect = parse_error::none;
		// zsh's options: `-T` defines it traced, `--` ends them, so
		// `function -- -T { }` is a function named `-T`.
		uint32_t traced = 0;
		if (_zsh_grammar) [[unlikely]] {
			while (peek().kind == token_kind::word && peek_reserved() == reserved::none) {
				const std::string_view option = text_of_token(_index);
				if (option == "-T") {
					traced = kFunctionTraced;
					advance();
					continue;
				}
				if (option == "--")
					advance();
				break;
			}
		}
		uint32_t name_token = _index;
		// `function { body } args`: zsh's anonymous function.
		if (_zsh_grammar && peek_reserved() == reserved::kw_lbrace) [[unlikely]] {
			_scratch.truncate(mark);
			return parse_anonymous_function(first, 0, traced);
		}
		// `function () { body } args` is one too.
		if (_zsh_grammar && peek().kind == token_kind::lparen && at_anonymous_function()) [[unlikely]] {
			_scratch.truncate(mark);
			return parse_anonymous_function(first, 2, traced);
		}
		// In zsh any word but the `{` is a name there, a reserved one too.
		const auto at_name = [this] {
			return peek().kind == token_kind::word &&
			       (peek_reserved() == reserved::none ||
			        (_zsh_grammar && peek_reserved() != reserved::kw_lbrace));
		};
		if (at_name())
			name_token = advance();
		else
			record_missing(defect, parse_error::missing_operand);
		// zsh's several names, `function a b { }`: each is defined.
		if (_zsh_grammar && defect == parse_error::none) [[unlikely]]
			while (at_name()) {
				advance();
				name_token |= kFunctionSeveralNames;
			}
		if (peek().kind == token_kind::lparen) {
			advance();
			require(token_kind::rparen, defect);
		}
		skip_newlines();
		if (defect == parse_error::none)
			_scratch.push(parse_command_or_compound());

		node n;
		n.kind = node_kind::function_definition;
		n.error = defect;
		n.first_token = first;
		n.last_token = _index > first ? _index - 1 : first;
		n.aux = name_token | traced;
		commit_children(n, mark);
		return _tree.add_node(n);
	}

	// A subshell, or zsh's anonymous function. Out of line: this is the frame
	// every level of nesting pays for (ParserStack's budget).
	[[gnu::noinline]] node_index parse_paren_command() noexcept {
		if (_zsh_grammar && at_anonymous_function()) [[unlikely]]
			return parse_anonymous_function(_index, 2);
		return attach_trailing_redirects(parse_subshell());
	}

	// `()` in command position, the two together: zsh's anonymous function.
	// `( )` is an empty subshell, as zsh's lexer tells them. zsh takes any
	// command for its body.
	[[nodiscard, gnu::noinline]] bool at_anonymous_function() noexcept {
		token after[1];
		probe_ahead(after, 1);
		return after[0].kind == token_kind::rparen &&
		       (after[0].flags & flag_preceded_by_blank) == 0;
	}

	// zsh's anonymous function: `skip` tokens (`(` and `)`), the body, then
	// the words and redirections of its call, read as a simple command's.
	[[gnu::noinline]] node_index parse_anonymous_function(uint32_t first, int skip,
	                                                      uint32_t traced = 0) noexcept {
		const uint32_t mark = mark_scratch();
		for (int i = 0; i < skip; ++i)
			advance();
		skip_newlines();
		_scratch.push(parse_command_or_compound());
		// Any word is an argument but one that closes the construct around.
		bool argument = peek().kind == token_kind::word || opens_group_word();
		if (argument) {
			switch (peek_reserved()) {
				case reserved::kw_then: case reserved::kw_elif: case reserved::kw_else:
				case reserved::kw_fi: case reserved::kw_do: case reserved::kw_done:
				case reserved::kw_esac: case reserved::kw_rbrace:
					argument = false;
					break;
				default:
					argument = peek_reserved() != reserved::kw_end;
					break;
			}
		}
		if (argument || is_io_prefix(peek().kind) || is_redirect_operator(peek().kind))
			_scratch.push(parse_command(false));
		node n;
		n.kind = node_kind::function_definition;
		n.first_token = first;
		n.last_token = _index > first ? _index - 1 : first;
		n.aux = first | kFunctionAnonymous | traced;
		commit_children(n, mark);
		return _tree.add_node(n);
	}

	// Whether a word may be one of the modifiers noglob_modifier reads: `echo` is
	// as long as `exec`, and is no reason to look.
	[[nodiscard]] static bool may_be_modifier(std::string_view word) noexcept {
		switch (word.size()) {
			case 1: return word[0] == '-';
			case 4: return word[1] == 'x';
			case 6: return word[0] == 'n';
			case 7: return word[0] == 'b';
			default: return false;
		}
	}

	// kSimpleNoglob and its count, when a literal `noglob` is among the precommand
	// modifiers the command begins with.
	[[gnu::noinline]] uint32_t noglob_modifier(uint32_t mark) const noexcept {
		uint32_t words = 0;
		uint32_t found = 0;  // the words up to the last `noglob`
		for (uint32_t i = mark; i < _scratch.size(); ++i) {
			const node& w = _tree[_scratch[i]];
			if (w.kind != node_kind::word)
				continue;
			// The ksh preset, which has no timed stages either, knows the first word alone.
			if (found != 0 && !_times_stages)
				break;
			if (w.first_token != w.last_token ||
			    (_tree.token_at(w.first_token).flags & flag_literal) == 0)
				break;
			const std::string_view text = text_of_token(w.first_token);
			++words;
			if (text == "noglob")
				found = words;
			else if (!_times_stages || (text != "-" && text != "builtin" && text != "exec"))
				break;
		}
		return found == 0 ? 0 : kSimpleNoglob | found << kSimpleNoglobShift;
	}

	// zsh's `{ ... } always { ... }`, the brace group read: `always` after its
	// `}` makes it the try list of a try_always.
	// The test inline, the rest out of line: every brace group asks.
	node_index maybe_always(node_index group) noexcept {
		if (!_zsh_grammar || peek().kind != token_kind::word || peek().length != 6) [[likely]]
			return group;
		return always_block(group);
	}

	[[gnu::noinline]] node_index always_block(node_index group) noexcept {
		if ((peek().flags & flag_literal) == 0 || text_of_token(_index) != "always" ||
		    _tree[group].kind != node_kind::brace_group)
			return group;
		const uint32_t mark = mark_scratch();
		_scratch.push(group);
		accept_keyword();  // `always`
		parse_error defect = parse_error::none;
		skip_newlines();
		if (peek_reserved() == reserved::kw_lbrace)
			_scratch.push(parse_brace_group());
		else
			record_missing(defect, parse_error::missing_terminator);
		node n;
		n.kind = node_kind::try_always;
		n.error = defect;
		n.first_token = _tree[group].first_token;
		n.last_token = _index > n.first_token ? _index - 1 : n.first_token;
		commit_children(n, mark);
		return _tree.add_node(n);
	}

	// `a b () body` (zsh's multifuncdef), the parser standing on the `(`: when
	// every word before it is a plain word and a `)` follows, a definition of
	// each. no_node, and nothing consumed, otherwise.
	[[gnu::noinline]] node_index several_names_defined(uint32_t first, uint32_t mark) noexcept {
		for (uint32_t i = mark; i < _scratch.size(); ++i) {
			const node& w = _tree[_scratch[i]];
			if (w.kind != node_kind::word || (_tree.token_at(w.first_token).flags & flag_literal) == 0)
				return no_node;
		}
		token after[1];
		probe_ahead(after, 1);
		if (after[0].kind != token_kind::rparen)
			return no_node;
		const uint32_t name_token = _tree[_scratch[mark]].first_token;
		if (_tree.region_count() != 0) [[unlikely]]
			if (const node_index refused = function_of_alias(name_token); refused != no_node) {
				_scratch.truncate(mark);
				return refused;
			}
		_scratch.truncate(mark);
		advance();  // (
		advance();  // )
		skip_newlines();
		_scratch.push(parse_command_or_compound());
		node n;
		n.kind = node_kind::function_definition;
		n.first_token = first;
		n.last_token = _index > first ? _index - 1 : first;
		n.aux = name_token | kFunctionSeveralNames;
		commit_children(n, mark);
		return _tree.add_node(n);
	}

	// POSIX permits redirections AFTER a compound command: `if ...; fi > file`
	// redirects the whole construct. They are attached to the compound node so the
	// executor applies them around it.
	node_index attach_trailing_redirects(node_index compound) noexcept {
		if (!is_redirect_operator(peek().kind) && !is_io_prefix(peek().kind) &&
		    peek().kind != token_kind::pipe_amp)
			return compound;

		const uint32_t mark = mark_scratch();
		_scratch.push(compound);
		while (is_redirect_operator(peek().kind) || is_io_prefix(peek().kind))
			_scratch.push(parse_redirect());
		if (peek().kind == token_kind::pipe_amp) [[unlikely]]
			_scratch.push(stderr_to_pipe());

		// A brace group wrapping the compound plus its redirections: the executor
		// already applies a command's redirect children, so reusing that shape
		// avoids a second mechanism.
		node n;
		n.kind = node_kind::brace_group;
		n.first_token = _tree[compound].first_token;
		n.last_token = _index > n.first_token ? _index - 1 : n.first_token;
		commit_children(n, mark);
		return _tree.add_node(n);
	}

	// Whether a compound command starts here, after redirections alone.
	[[nodiscard]] bool opens_after_redirect(bool assigned) const noexcept {
		if (assigned)
			return false;
		if (peek().kind == token_kind::lparen || peek().kind == token_kind::arith_command)
			return true;
		switch (peek_reserved()) {
			case reserved::kw_if:     case reserved::kw_while:   case reserved::kw_until:
			case reserved::kw_for:    case reserved::kw_repeat:  case reserved::kw_foreach:
			case reserved::kw_select: case reserved::kw_case:    case reserved::kw_lbrace:
			case reserved::kw_dlbracket:
				return true;
			case reserved::kw_time:
				return _times_stages && !_in_time;
			default:
				return false;
		}
	}

	// zsh's `>f { ... }`: the redirections in _scratch from `mark` on, and the
	// compound command after them, as attach_trailing_redirects groups them.
	[[gnu::noinline]] node_index redirected_compound(uint32_t first, uint32_t mark) noexcept {
		const node_index compound = parse_command_or_compound();
		_scratch.push(compound);
		for (uint32_t i = static_cast<uint32_t>(_scratch.size()) - 1; i > mark; --i)
			_scratch[i] = _scratch[i - 1];
		_scratch[mark] = compound;
		node n;
		n.kind = node_kind::brace_group;
		n.first_token = first;
		n.last_token = _index > first ? _index - 1 : first;
		commit_children(n, mark);
		return _tree.add_node(n);
	}

	// Offers the word the parser is looking at to alias substitution.
	//
	// Called from two kinds of place. In COMMAND POSITION, because that is where
	// POSIX substitutes an alias - `ls foo` substitutes ls, `echo ls` does not - and
	// BEFORE the word is classified, because the replacement is RE-SCANNED and may
	// itself be a keyword (`alias i='if echo'`), a function definition
	// (`alias def='f()'`) or a `!`. Substituting inside parse_command, after the
	// keyword and function-definition tests had already run on the un-substituted
	// word, is why a third of alias-p.tst failed while substitution itself worked.
	//
	// And from fill(), for the word a TRAILING BLANK in a definition made eligible,
	// wherever that word sits. See the call there.
	void substitute_word() noexcept {
		if (_aliases != nullptr)
			try_substitute_alias();
	}
	// A word in command position, which alone may end in a suffix alias.
	void substitute_command_word() noexcept {
		if ((_rare & rare_suffix_aliases) != 0) [[unlikely]]
			substitute_suffix();
		else
			substitute_word();
	}
	[[gnu::noinline, gnu::cold]] void substitute_suffix() noexcept {
		try_substitute_alias<true>();
	}

	// `required` is false only where the grammar lets a command be absent - see
	// parse_command.
	[[nodiscard]] node_index parse_command_or_compound(bool required = true) noexcept {
		// THE ONE PLACE A LEVEL OF NESTING IS ENTERED. Every compound command and
		// every function body arrives through here, so a counter compare here is
		// the whole of the guard; see kMaxParseDepth for the size.
		const depth_guard guard{*this};
		if (guard.too_deep())
			return too_deep_node();
		substitute_command_word();
		if (_brace_words && (peek().flags & flag_brace) != 0 && peek().length > 1) [[unlikely]]
			split_opening_brace();
		if (peek().kind == token_kind::lparen)
			return parse_paren_command();
		if (peek().kind == token_kind::arith_command) {
			node n;
			n.kind = node_kind::arith_command;
			n.first_token = n.last_token = advance();
			return attach_trailing_redirects(_tree.add_node(n));
		}
		if (at_function_definition())
			return parse_function_definition();
		switch (peek_reserved()) {
			case reserved::kw_if:     return attach_trailing_redirects(parse_if());
			case reserved::kw_while:  return attach_trailing_redirects(parse_while_or_until(false));
			case reserved::kw_until:  return attach_trailing_redirects(parse_while_or_until(true));
			case reserved::kw_for:    return attach_trailing_redirects(parse_for());
			case reserved::kw_repeat: return attach_trailing_redirects(parse_repeat());
			case reserved::kw_foreach: return attach_trailing_redirects(parse_foreach());
			case reserved::kw_select: return attach_trailing_redirects(parse_for());
			case reserved::kw_case:   return attach_trailing_redirects(parse_case());
			case reserved::kw_lbrace:
				return attach_trailing_redirects(maybe_always(parse_brace_group()));
			case reserved::kw_dlbracket: return attach_trailing_redirects(parse_conditional());
			case reserved::kw_function: return parse_function_keyword();
			case reserved::kw_time:
				// `a | time b | c` times `b | c`.
				if (_times_stages && !_in_time)
					return parse_time();
				return parse_command(required);
			default:                  return parse_command(required);
		}
	}

	// Counts one level of recursion for as long as it lives. Entering past the
	// limit is still counted, so the destructor is unconditional; the caller asks
	// too_deep() and does not descend.
	class depth_guard : private unwind_canary::guard {
	public:
		explicit depth_guard(parser_impl& p) noexcept : _p(p) { ++_p._depth; }
		~depth_guard() { --_p._depth; }
		depth_guard(const depth_guard&) = delete;
		depth_guard& operator=(const depth_guard&) = delete;
		// Or no stack for a level: a parse may begin deep inside functions and
		// `eval`s, on any stack (#485).
		[[nodiscard]] bool too_deep() const noexcept {
			if (_p._depth > _p._max_depth)
				return true;
			if (!stack_room::low()) [[likely]]
				return false;
			_p._no_stack = true;
			return true;
		}

	private:
		parser_impl& _p;
	};

	// Where the next level would have begun, an error node that consumes nothing.
	// Every caller already has a progress guarantee, so the rest of the input is
	// read at this depth as a run of error nodes - linear, and no deeper.
	node_index too_deep_node() noexcept {
		// An interior's depth is the expander's to report, as every other defect
		// inside one is (mark_incomplete).
		if (!_in_sub_parse)
			_too_deep = true;
		return error_node(_index, parse_error::nested_too_deeply);
	}

	// One token of lookahead, lexed on demand so the parser keeps control of the
	// lexer's mode. Lexing everything up front would surrender that, and the mode
	// channel is the whole reason the lexer takes one.
	// Alias substitution replaces a command word with its definition, which is
	// then re-scanned. A STACK of lexers rather than textual pre-substitution:
	// pre-substituting would lose the association between a token and the text the
	// user typed, and the line editor needs that association to survive (#10).
	//
	// The cost, recorded rather than hidden: tokens produced from an alias body
	// carry spans into the ALIAS TEXT, not into the typed line. Highlighting an
	// aliased command therefore has nothing to underline in the user's buffer.
	// Solving that needs a span that can name its origin, which is line-editor
	// work (#14 found zsh has the same problem and solves it no better).
	struct alias_frame {
		lexer lex;
		std::string_view text;
		// Where this body lives in the tree's virtual text space, so the tokens it
		// yields can be read back. See tree::add_text_region.
		uint32_t base;
		// The definition ended in a blank, which makes the word AFTER this body
		// eligible for substitution as well. Recorded on the frame rather than
		// checked at substitution time because the eligible word is the one drawn
		// once this body RUNS OUT - `alias e='echo '` followed by `e c c` substitutes
		// the first `c`, not the `echo` inside the body.
		bool trailing_blank;
	};

	void fill() noexcept {
		// Draw from an alias body while one is active, popping when it runs out.
		bool eligible = false;
		while (!_alias_stack.empty()) {
			token t = _alias_stack.back().lex.next(_lex_mode);
			// Trivia from an alias body: recorded at its virtual offset - the same
			// shift every real token from this frame gets - and drawn past (#103).
			if (t.kind == token_kind::comment) {
				_tree.add_comment({t.offset + _alias_stack.back().base, t.length});
				continue;
			}
			if (t.is_error() && t.end_offset() == _alias_stack.back().text.size() && read_past_alias(t))
				[[unlikely]]
				continue;
			if (t.kind != token_kind::end) {
				// The lexer reports offsets within the body it was handed; the tree
				// addresses that body above the input. Without the shift a token from an
				// alias reads back as a slice of the script.
				alias_frame& frame = _alias_stack.back();
				t.offset += frame.base;
				if (t.is_error())
					t.error_offset += frame.base;
				_index = _tree.add_token(t);
				// A here-document opened on this line takes its body from the lines that
				// follow the newline ENDING that line - and when the newline came from an
				// alias body, those lines are in the alias body too. Collected before the
				// eligible word is substituted, so the body is never lexed as commands.
				if (!_pending_here_docs.empty() && t.kind == token_kind::newline) {
					const uint32_t resume = collect_here_doc_bodies(
						frame.text, frame.base, t.end_offset());
					_alias_stack.back().lex.seek(resume - frame.base);
				}
				if (eligible)
					substitute_word();
				else if ((_rare & (rare_global_aliases | rare_words_disabled)) != 0)
					rare_word();
				return;
			}
			eligible = eligible || _alias_stack.back().trailing_blank;
			_alias_stack.pop_back();
			_alias_depth = _alias_stack.size();
		}

		// Where the input stands BEFORE this token is drawn from it. A caller reading
		// one command at a time resumes here, so the lookahead token this fill is
		// about to produce is read again rather than lost.
		_input_cursor = _lexer.position();
		token drawn = _lexer.next(_lex_mode);
		// A comment is trivia: recorded for the painter, excluded from the token
		// array so no node's span moves (#103). The cursor advances past it, so a
		// caller reading one command at a time does not record it twice.
		while (drawn.kind == token_kind::comment) {
			_tree.add_comment({drawn.offset, drawn.length});
			_input_cursor = _lexer.position();
			drawn = _lexer.next(_lex_mode);
		}
		_index = _tree.add_token(drawn);
		if (_lexer.incomplete()) [[unlikely]]
			drawn = input_ran_out();
		// Inside a group only, and only a word the lexer saw a `}` in.
		if ((drawn.flags & flag_close_brace) != 0 && _brace_depth != 0 && _brace_words &&
		    _lex_mode == lex_mode::command) [[unlikely]]
			split_closing_brace();

		// A here-doc body begins after the newline that ends the command line.
		// Collect the pending ones and resume past them, so the body is never
		// lexed as commands.
		if (!_pending_here_docs.empty() &&
		    _tree.token_at(_index).kind == token_kind::newline) {
			const uint32_t after_newline = _tree.token_at(_index).end_offset();
			// A body is read from the INPUT, on the lines after the one that opened it.
			// A newline drawn from an ALIAS body has no such line, and seeking the
			// input lexer to an alias offset would silently skip the rest of the
			// script - so the here-doc is left unterminated, which is what it is.
			// THE LEXER'S VIEW, for probe_ahead's reason: inside a command
			// substitution's interior it ends where the interior does, so a body that
			// never terminates inside the interior is unterminated rather than
			// swallowing the rest of the script.
			if (after_newline <= _lexer.source().size())
				_lexer.seek(collect_here_doc_bodies(_lexer.source(), 0, after_newline));
			else {
				_pending_here_docs.clear();
				mark_incomplete();
			}
		}

		// The trailing-blank rule reaches out of the alias body and into the input:
		// `alias e='echo '` makes the `c` of `e c` eligible too. Applied as the word
		// is READ rather than at each grammatical position that might ask, which is
		// what gets the argument, case-pattern and `for`-word positions right without
		// a call in each of them - `alias c='case a in ' p='(a)'` closes a case
		// clause with `c p`.
		if (eligible)
			substitute_word();
		else if ((_rare & (rare_global_aliases | rare_words_disabled)) != 0)
			rare_word();
	}

	// One more line of the input. False when there is none.
	[[nodiscard]] bool feed_line() noexcept {
		std::string_view source = _lexer.source();
		if (_feed == nullptr || !_feed->more(source))
			return false;
		_lexer.extend(source);
		_tree.extend_source(source);
		return true;
	}

	// The token just drawn, which the input ran out in front of or inside, drawn
	// again with the lines it still needs. A line that cannot end it is added
	// without a look at the token, so a long quoted text is not read once a line.
	[[gnu::noinline, gnu::cold]] token input_ran_out() noexcept {
		if (_feed == nullptr)
			mark_incomplete();
		while (_feed != nullptr && _lexer.incomplete()) {
			const token t = peek();
			const char closer = t.error == token_error::unterminated_single_quote ? '\''
			                    : t.error == token_error::unterminated_double_quote ? '"'
			                    : t.error == token_error::unterminated_backquote    ? '`'
			                    : t.error == token_error::unterminated_parameter_expansion ? '}'
			                    : t.kind == token_kind::end                         ? '\n'
			                                                                        : ')';
			size_t from = 0;
			bool fed = false;
			do {
				from = _lexer.source().size();
				if (!feed_line())
					break;
				fed = true;
			} while (_lexer.source().find(closer, from) == std::string_view::npos);
			if (!fed) {
				if (t.is_error())
					mark_incomplete();
				break;
			}
			_lexer.seek(_input_cursor);
			token again = _lexer.next(_lex_mode);
			while (again.kind == token_kind::comment) {
				_tree.add_comment({again.offset, again.length});
				_input_cursor = _lexer.position();
				again = _lexer.next(_lex_mode);
			}
			_tree.redraw_token(_index, again);
		}
		return peek();
	}

	// `alias foo='echo $('` and `foo date)`: what an alias's body opens ends in
	// the text after the alias. The token's own bytes from both become the rest
	// of the body, and what follows is read from where the token ended. False
	// when nothing after the alias closes it either.
	//
	// preserve_most: fill, which every token goes through, saves nothing for it.
	[[gnu::noinline, gnu::cold, clang::preserve_most]] bool read_past_alias(const token& t) noexcept {
		tl::string joined{_alias_stack.back().text.substr(t.offset)};
		const size_t own = joined.size();
		for (size_t i = _alias_stack.size() - 1; i-- > 0;)
			joined.append(_alias_stack[i].text.substr(_alias_stack[i].lex.position()));
		joined.append(_lexer.source().substr(_lexer.position()));
		lexer from = word_lexer(joined.view());
		const token whole = from.next(_lex_mode);
		if (whole.is_error() || whole.end_offset() <= own) {
			if (from.incomplete() && feed_line())
				return read_past_alias(t);
			if (from.incomplete())
				mark_incomplete();
			return false;
		}
		const std::string_view kept =
			_words->keep_text(joined.view().substr(0, whole.end_offset()));
		if (kept.empty())
			return false;
		size_t taken = whole.end_offset() - own;
		for (size_t i = _alias_stack.size() - 1; i-- > 0;) {
			alias_frame& frame = _alias_stack[i];
			const size_t step = std::min(taken, frame.text.size() - frame.lex.position());
			frame.lex.seek(static_cast<uint32_t>(frame.lex.position() + step));
			taken -= step;
		}
		_lexer.seek(static_cast<uint32_t>(_lexer.position() + taken));
		alias_frame& top = _alias_stack.back();
		uint32_t region = static_cast<uint32_t>(_tree.region_count() - 1);
		while (region != 0 && _tree.region_at(region).base != top.base)
			--region;
		const auto site = _tree.region_at(region);
		top.lex = word_lexer(kept);
		top.text = kept;
		top.base = _tree.add_text_region(kept, site.name, site.invoked_at);
		top.trailing_blank = false;
		return true;
	}

	// zsh's `{` and `}` inside words (close_brace_ends_command with its
	// grammar): `{` opens a group where a command begins whatever follows it,
	// so `{!}` and `{echo x}` are groups, and inside a group a `}` ending a
	// word with no `{` of its own to close is the group's: `{ echo a}` prints
	// a. Done on the token the input's lexer just drew, which is shortened and
	// the lexer sent back to read the rest - never one from an alias body.
	// Outside every group zsh refuses `echo a}`; lesh leaves it a word.
	[[gnu::noinline]] void split_opening_brace() noexcept {
		token t = peek();
		if (!_alias_stack.empty() || t.end_offset() != _lexer.position() ||
		    _tree.source()[t.offset] != '{')
			return;
		t.length = 1;
		t.error = token_error::none;
		t.error_offset = 0;
		t.flags = static_cast<uint8_t>((t.flags & flag_preceded_by_blank) | flag_literal);
		_tree.set_token(_index, t);
		_lexer.seek(t.offset + 1);
	}

	[[gnu::noinline]] void split_closing_brace() noexcept {
		token t = _tree.token_at(_index);
		const std::string_view source = _lexer.source();
		if (t.length < 2 || t.is_error() || t.end_offset() > source.size() ||
		    source[t.end_offset() - 1] != '}')
			return;
		// The braces outside quotes and expansions, by the word's own segments:
		// the last must be a literal ending in an unescaped `}`.
		lexer segments{source.substr(0, t.end_offset()), t.offset};
		int balance = 0;
		bool last_literal = false;
		for (token seg = segments.next(lex_mode::word_interior); seg.kind != token_kind::end;
		     seg = segments.next(lex_mode::word_interior)) {
			last_literal = seg.kind == token_kind::seg_literal;
			if (!last_literal)
				continue;
			const std::string_view text = source.substr(seg.offset, seg.length);
			for (size_t i = 0; i < text.size(); ++i) {
				if (text[i] == '\\') {
					if (i + 1 == text.size())
						last_literal = false;
					++i;
					continue;
				}
				balance += text[i] == '{' ? 1 : text[i] == '}' ? -1 : 0;
			}
		}
		if (!last_literal || balance >= 0)
			return;
		t.length -= 1;
		_tree.set_token(_index, t);
		_lexer.seek(t.end_offset());
	}

	// A lexer over an alias body or a sub-parse's interior, told what the
	// input's lexer was told (#347).
	[[nodiscard]] lexer word_lexer(std::string_view text) const noexcept {
		lexer l{text};
		l.allow_word_groups(_word_groups);
		l.allow_ksh_groups(_ksh_groups);
		l.allow_amp_redirects(_amp_redirects);
		l.allow_zsh_operators(_zsh_grammar);
		l.allow_process_subs(_process_subs, _equals_subs);
		l.nest_braces(_zsh_grammar);
		return l;
	}

	// zsh's GLOBAL ALIAS (#347): an unquoted word that names one is replaced
	// wherever it stands, as it is drawn - the argument, the redirection target
	// and the command word alike, so a global alias in command position is
	// substituted here and its replacement is then offered to
	// try_substitute_alias like any other command word. Only while the table
	// had one when the parse began: a shell without global aliases pays the
	// flag test per word and nothing else.
	// A word read while there are global aliases or disabled reserved words. One
	// of those loses flag_literal, which every reserved word is read by.
	[[gnu::noinline]] void rare_word() noexcept {
		if ((_rare & rare_words_disabled) != 0 && peek().kind == token_kind::word &&
		    _words->reserved_word_disabled(text_of_token(_index))) {
			token t = peek();
			t.flags &= static_cast<uint8_t>(~syntax::flag_literal);
			_tree.set_token(_index, t);
		}
		if ((_rare & rare_global_aliases) != 0)
			substitute_global();
	}
	// An alias of a reserved word, or with `anywhere` a global one of an
	// operator. A `{` is read out of `{word` first, as the shell reads it.
	[[gnu::noinline, gnu::cold]] bool substitute_token(bool anywhere) noexcept {
		if (_aliases == nullptr || peek().is_error() || peek().kind == token_kind::newline ||
		    peek().kind == token_kind::end)
			return false;
		const bool word = peek().kind == token_kind::word;
		std::string_view value;
		if (anywhere == word)
			return false;
		if (word && _brace_words && (peek().flags & flag_brace) != 0 && peek().length > 1 &&
		    _aliases->lookup_token_alias("{", value, false))
			split_opening_brace();
		if ((word && (_plain_word_position || peek_reserved() == reserved::none)) ||
		    !_aliases->lookup_token_alias(text_of_token(_index), value, anywhere))
			return false;
		return push_alias(value);
	}
	// The alias's text in place of the token, unless it is being read already.
	bool push_alias(std::string_view value) noexcept {
		if (_alias_stack.size() >= static_cast<size_t>(kMaxAliasDepth))
			return false;
		for (const auto& frame : _alias_stack)
			if (frame.text == value)
				return false;
		const uint32_t invoked_at = peek().offset;
		const std::string_view spelled = text_of_token(_index);
		const bool trailing_blank =
			!value.empty() && (value.back() == ' ' || value.back() == '\t');
		_alias_stack.push_back(
			{word_lexer(value), value, _tree.add_text_region(value, spelled, invoked_at), trailing_blank});
		_alias_depth = _alias_stack.size();
		fill();
		return true;
	}
	void substitute_global() noexcept {
		if ((_rare & rare_token_aliases) != 0 && peek().kind != token_kind::word) [[unlikely]] {
			(void)substitute_token(/*anywhere=*/true);
			return;
		}
		if (_aliases == nullptr || peek().kind != token_kind::word || peek().is_error() ||
		    (peek().flags & syntax::flag_literal) == 0 ||
		    _alias_stack.size() >= static_cast<size_t>(kMaxAliasDepth))
			return;
		std::string_view value;
		if (!_aliases->lookup_global_alias(text_of_token(_index), value))
			return;
		(void)push_alias(value);
	}

	[[nodiscard]] const token& peek() const noexcept { return _tree.token_at(_index); }
	uint32_t advance() noexcept {
		const uint32_t consumed = _index;
		if (_tree.token_at(_index).kind != token_kind::end)
			fill();
		return consumed;
	}

	node_index parse_and_or() noexcept {
		node_index left = parse_pipeline();
		while (peek().kind == token_kind::and_if || peek().kind == token_kind::or_if) {
			const uint32_t op = advance();
			skip_linebreak();
			const node_index right = parse_pipeline();

			const node_index pair[2] = {left, right};
			node n;
			n.kind = node_kind::and_or;
			n.first_token = _tree[left].first_token;
			n.last_token = _tree[right].last_token;
			n.children_start = _tree.add_children(pair, 2);
			n.children_count = 2;
			n.aux = op;  // which operator joined them
			left = _tree.add_node(n);
		}
		return left;
	}

	node_index parse_pipeline() noexcept {
		const uint32_t first = _index;

		// Before the `!` test, because an alias may expand to one: `alias e='! echo'`.
		substitute_word();
		// An alias that substituted to NOTHING may leave nothing to run, and that is
		// not the user's syntax error: `alias a=` then `a` alone runs in dash and
		// bash. Only this position is excused; the substitution is what consumed the
		// word, so the empty command is the alias's, not the grammar's.
		const bool aliased = _index != first;

		// `! pipeline` inverts the pipeline's status: zero becomes one and anything
		// non-zero becomes zero. POSIX puts Bang in the pipeline production, so it
		// binds to the WHOLE pipeline - `! a | b` negates the pipeline, not `a`.
		const reserved opening = peek_reserved();
		// Where a stage may begin with `time`, the first one is read as the others are.
		if (opening == reserved::kw_bang || (opening == reserved::kw_time && !_times_stages) ||
		    opening == reserved::kw_coproc)
			return pipeline_keyword(opening, first);

		const uint32_t mark = mark_scratch();
		_scratch.push(parse_command_or_compound(/*required=*/!aliased));
		while (peek().kind == token_kind::pipe || peek().kind == token_kind::pipe_amp) {
			advance();
			skip_linebreak();
			// `!` opens a PIPELINE, so after a `|` it is a word in command position
			// that the grammar never accepts: `true | ! true` ran a command called
			// `!`. dash, bash and zsh all refuse it (#272).
			// So does zsh's `coproc`.
			if (const reserved r = peek_reserved();
			    r == reserved::kw_bang || (r == reserved::kw_coproc && _zsh_grammar))
				_scratch.push(error_node(advance(), parse_error::unexpected_operator));
			_scratch.push(parse_command_or_compound());
		}

		if (_scratch.size() - mark == 1) {
			// A pipeline of one is just the command. Not wrapping it keeps the tree
			// shallow, which matters when every consumer walks it per keystroke.
			const node_index only = _scratch[mark];
			_scratch.truncate(mark);
			return only;
		}

		node n;
		n.kind = node_kind::pipeline;
		n.first_token = first;
		n.last_token = _index > first ? _index - 1 : first;
		commit_children(n, mark);
		return _tree.add_node(n);
	}

	// `!`, `time` and `coproc` opening a pipeline, the parser standing on the
	// word. Out of line, so the frame parse_pipeline keeps on every level of a
	// nested parse stays as small as it was.
	[[gnu::noinline]] node_index pipeline_keyword(reserved opening, uint32_t first) noexcept {
		if (opening == reserved::kw_time)
			return parse_time();
		if (opening == reserved::kw_coproc)
			return parse_coproc();
		accept_keyword();  // `!`
		// Each `!` is a level, so `! ! ! ...` a million long is refused rather
		// than recursed through (#271 B-2).
		const depth_guard guard{*this};
		const uint32_t child_mark = mark_scratch();
		if (guard.too_deep())
			_scratch.push(too_deep_node());
		// A BARE `!`, with nothing after it but the end of the command: bash and
		// zsh run it to status 1, and only dash refuses. Kept running rather than
		// becoming #272's empty-command error, which is for a command an
		// OPERATOR promised.
		else if (bare_keyword_ends_here())
			_scratch.push(parse_command(/*required=*/false));
		else {
			if (_zsh_grammar && peek_reserved() == reserved::kw_coproc) [[unlikely]]
				_scratch.push(error_node(advance(), parse_error::unexpected_operator));
			_scratch.push(parse_pipeline());
		}
		node neg;
		neg.kind = node_kind::negation;
		neg.first_token = first;
		neg.last_token = _index > first ? _index - 1 : first;
		commit_children(neg, child_mark);
		return _tree.add_node(neg);
	}

	// Nothing follows a `!` or a `time` but the end of the command: a `}`,
	// `done` and the like, or an operator other than a pipe. zsh's `{!}`.
	[[nodiscard]] bool bare_keyword_ends_here() const noexcept {
		const token_kind k = peek().kind;
		if (k == token_kind::pipe || k == token_kind::pipe_amp)
			return false;
		return ends_command(k) || (k == token_kind::word && at_list_terminator());
	}

	// zsh's and bash's `time [pipeline]`, the parser standing on `time`. bash's
	// `-p` asks for the POSIX format, and so, in bash, does `--`. zsh reads the word
	// once: anywhere in what a `time` times, another one is the program.
	[[gnu::noinline]] node_index parse_time() noexcept {
		const uint32_t first = _index;
		accept_keyword();  // `time`
		uint32_t flags = 0;
		if (!_zsh_grammar)
			while (peek().kind == token_kind::word && (peek().flags & flag_literal) != 0 &&
			       (text_of_token(_index) == "-p" || text_of_token(_index) == "--")) {
				flags |= kTimePosix;
				advance();
			}
		const uint32_t child_mark = mark_scratch();
		// zsh's `time | cat`: a stage that reports what the shell used.
		const bool alone = _times_stages && (peek().kind == token_kind::pipe ||
		                                     peek().kind == token_kind::pipe_amp);
		if (!alone && !bare_keyword_ends_here()) {
			const depth_guard guard{*this};
			_in_time = _times_stages;
			_scratch.push(guard.too_deep() ? too_deep_node() : parse_pipeline());
			_in_time = false;
		}
		node n;
		n.kind = node_kind::timed_pipeline;
		n.first_token = first;
		n.last_token = _index > first ? _index - 1 : first;
		n.aux = flags;
		commit_children(n, child_mark);
		return _tree.add_node(n);
	}

	// zsh's `coproc pipeline` and bash's `coproc [NAME] command`. bash takes a
	// NAME only before a compound command, since before a simple one the word
	// is the command's.
	[[gnu::noinline]] node_index parse_coproc() noexcept {
		const uint32_t first = _index;
		accept_keyword();  // `coproc`
		parse_error defect = parse_error::none;
		uint32_t name = kCoprocUnnamed;
		// Probed in the input only: a probed token's offsets are into whatever
		// body it was lexed from.
		if (!_zsh_grammar && _alias_stack.empty() && peek().kind == token_kind::word &&
		    (peek().flags & flag_literal) != 0 && peek_reserved() == reserved::none) {
			token after[1];
			probe_ahead(after, 1);
			const std::string_view input = _lexer.source();
			if (after[0].kind == token_kind::word && (after[0].flags & flag_literal) != 0 &&
			    after[0].end_offset() <= input.size()) {
				const reserved r = reserved_of(input.substr(after[0].offset, after[0].length));
				if (r == reserved::kw_lbrace || r == reserved::kw_if || r == reserved::kw_while ||
				    r == reserved::kw_until || r == reserved::kw_for || r == reserved::kw_case ||
				    r == reserved::kw_dlbracket || r == reserved::kw_select)
					name = advance();
			} else if (after[0].kind == token_kind::lparen || after[0].kind == token_kind::arith_command) {
				name = advance();
			}
		}
		const uint32_t child_mark = mark_scratch();
		if (bare_keyword_ends_here()) {
			record_missing(defect, parse_error::missing_operand);
		} else {
			const depth_guard guard{*this};
			if (const reserved r = peek_reserved();
			    _zsh_grammar && (r == reserved::kw_bang || r == reserved::kw_coproc)) [[unlikely]]
				_scratch.push(error_node(advance(), parse_error::unexpected_operator));
			_scratch.push(guard.too_deep()       ? too_deep_node()
			              : _zsh_grammar         ? parse_pipeline()
			                                     : parse_command_or_compound());
		}
		node n;
		n.kind = node_kind::coproc;
		n.error = defect;
		n.first_token = first;
		n.last_token = _index > first ? _index - 1 : first;
		n.aux = name;
		commit_children(n, child_mark);
		return _tree.add_node(n);
	}

	// `required` says the grammar promised a command here, which is everywhere but
	// after a bare `!` and after an alias that substituted to nothing. A required
	// command that turns out EMPTY - no word, no assignment, no redirection - is
	// #272's B-7: `echo a |` ran `echo a`, `echo a | ; echo b` ran `echo b`, and
	// `| echo hi` ran `echo hi`, each at status 0 where dash and bash refuse. At the
	// END of the input it is incomplete as well, which is what makes an
	// interactive `echo a |` answer with PS2 rather than run.
	node_index parse_command(bool required = true) noexcept {
		const uint32_t first = _index;
		const uint32_t mark = mark_scratch();
		bool seen_command_name = false;
		bool declaring = false;
		bool elements = true;  // and `name[i]=value` is one of its operands
		bool letting = false;  // bash's `let x=( 1 )`
		bool redirected = false;

		while (!ends_command(peek().kind)) {
			// A reserved word is only a keyword in COMMAND position. `echo done`
			// prints `done`, while `echo yes; done` ends the loop - the `;` is what
			// puts `done` back in command position. Checking every position made
			// `echo done` a syntax error.
			if (_scratch.size() == mark && at_list_terminator())
				break;

			const token& t = peek();

			if (is_redirect_operator(t.kind) || is_io_prefix(t.kind)) {
				_scratch.push(parse_redirect());
				redirected = true;
				continue;
			}

			// zsh's sole `}` (#347): after the first word it closes the command, and
			// the brace group's `}` test then takes it, as `echo x; }` would.
			if (_close_braces && _scratch.size() > mark && t.kind == token_kind::word &&
			    (t.flags & syntax::flag_literal) != 0 && t.length == 1 &&
			    text_of_token(_index) == "}") [[unlikely]]
				break;

			// zsh keeps the word after redirections and assignments in command
			// position: `>f for ...` is the loop redirected, and `A=b for` nothing.
			if (!seen_command_name && _scratch.size() > mark && _zsh_grammar) [[unlikely]] {
				bool assigned = false;
				for (uint32_t i = mark; i < _scratch.size(); ++i)
					assigned |= _tree[_scratch[i]].kind != node_kind::redirect &&
					            _tree[_scratch[i]].kind != node_kind::here_doc;
				if (opens_after_redirect(assigned))
					return redirected_compound(first, mark);
				if (const reserved r = peek_reserved(); r != reserved::none && r != reserved::kw_in &&
				                                            (assigned || r != reserved::kw_time)) {
					_scratch.push(error_node(advance(), parse_error::unexpected_operator));
					continue;
				}
			}

			if (t.kind == token_kind::word) {
				if (_bash_grammar && !seen_command_name) [[unlikely]]
					widen_subscript(/*element=*/false);
				// POSIX substitutes an alias for the COMMAND WORD, which is the first
				// word that is not an assignment: `alias s=sh; a=A s -c ...` runs sh, and
				// `alias e=echo; >/dev/null e x` runs echo. The word that opened the
				// command was already offered before it was classified (see
				// substitute_word); this is the one that follows a prefix.
				//
				// Round again only when something was actually replaced - the
				// replacement may carry its own prefix, as ` >&- c >/dev/null ` does, and
				// its command word deserves the same turn. A word that is not an alias
				// falls through and is consumed, so the loop cannot spin.
				// zsh's `nocorrect`, before the command word: spelling correction
				// is off for the command, which lesh never corrects, so the word
				// is dropped. The word after it is in command position still.
				if (!seen_command_name && t.length == 9 && _zsh_grammar &&
				    (t.flags & syntax::flag_literal) != 0 &&
				    text_of_token(_index) == "nocorrect") [[unlikely]] {
					advance();
					substitute_command_word();
					if (const reserved r = peek_reserved(); r != reserved::none && r != reserved::kw_in)
						_scratch.push(error_node(advance(), parse_error::unexpected_operator));
					continue;
				}
				if (!seen_command_name && _scratch.size() > mark &&
				    !looks_like_assignment(text_of_token(_index)) &&
				    !extended_head_at(_index).extended) {
					const uint32_t before = _index;
					substitute_command_word();
					if (_index != before)
						continue;
				}
				const uint32_t at = advance();
				node_kind kind = node_kind::word;
				word_role role = word_role::ordinary;
				if (!seen_command_name) {
					// One read of the word answers both: a plain assignment, an
					// assignment POSIX has no spelling for (#283), or the command
					// name. After the name `f+=x` is an argument like any other.
					assignment_head head = classify_head(text_of_token(at));
					if (!head.assignment && _zsh_grammar) [[unlikely]]
						head = classify_positional(text_of_token(at));
					if (head.list_capable && peek().kind == token_kind::lparen &&
					    (peek().flags & flag_preceded_by_blank) == 0) [[unlikely]] {
						_scratch.push(parse_array_list(at, head.flags));
						continue;
					}
					if (head.extended) [[unlikely]] {
						// word_node's `aux` slot carries the flags here, not a role.
						_scratch.push(word_node(at, node_kind::extended_assignment,
						                        static_cast<word_role>(head.flags)));
						continue;
					}
					if (head.assignment) {
						kind = node_kind::assignment;
					} else {
						seen_command_name = true;
						declaring = declares_arrays(text_of_token(at));
						if (_bash_grammar) [[unlikely]]
							letting = text_of_token(at) == "let";
						if (!declaring && _posix_declarations &&
						    posix_declaration(text_of_token(at))) [[unlikely]] {
							declaring = true;
							// bash's `export a[1]=x` is a word, which names nothing.
							elements = _zsh_grammar;
						}
						// The flip IS the classification: this word names the
						// command (#103). The expander treats it exactly as
						// ordinary; the role is for the readers that resolve it -
						// highlighter, completer.
						role = word_role::command_name;
					}
				} else if (declaring) [[unlikely]] {
					// `local f=(a b)` and `typeset f[2]=x` (#285): an operand of a
					// declaration builtin that only zsh's grammar can spell. A
					// plain `name=value` stays a word, which the declaration scan
					// already expands as an assignment.
					const assignment_head head = classify_head(text_of_token(at));
					// `declare a+=(1)`: bash's, and a refusal of the builtin's in
					// zsh, not of the grammar.
					if (head.list_capable &&
					    ((head.flags & extended_append) == 0 || _posix_declarations) &&
					    peek().kind == token_kind::lparen &&
					    (peek().flags & flag_preceded_by_blank) == 0) {
						_scratch.push(parse_array_list(at, head.flags | extended_operand));
						continue;
					}
					if (elements && (head.flags & extended_subscript) != 0 &&
					    (head.flags & extended_append) == 0) {
						_scratch.push(word_node(at, node_kind::extended_assignment,
						                        static_cast<word_role>(head.flags |
						                                               extended_operand)));
						continue;
					}
				} else if (letting && peek().kind == token_kind::lparen) [[unlikely]] {
					_scratch.push(let_operand(at));
					continue;
				}
				_scratch.push(word_node(at, kind, role));
				continue;
			}

			// zsh's multifuncdef, `a b () { }`: every word before the `()` names a
			// function, as `function a b` does.
			if (_zsh_grammar && t.kind == token_kind::lparen && _scratch.size() > mark + 1)
				[[unlikely]] {
				const node_index defined = several_names_defined(first, mark);
				if (defined != no_node)
					return defined;
			}
			if ((t.kind == token_kind::lparen || t.kind == token_kind::arith_command) &&
			    (seen_command_name || (_scratch.size() == mark && !required)) && opens_group_word())
				continue;
			// An operator where a word belongs. Emit an error node for it and keep
			// going: the point of recovery is that the rest of the line still parses.
			_scratch.push(error_node(advance(), parse_error::unexpected_operator));
		}

		// Before the missing test: `|&` alone is still nothing to run.
		const bool empty = _scratch.size() == mark;
		if (peek().kind == token_kind::pipe_amp) [[unlikely]]
			_scratch.push(stderr_to_pipe());
		node n;
		n.kind = node_kind::simple_command;
		n.first_token = first;
		n.last_token = _index > first ? _index - 1 : first;
		if (required && empty)
			record_missing(n.error, parse_error::missing_operand);
		// The first child like `noglob` or a modifier before one, or not a word
		// at all (an assignment or a redirection may come first): only then look.
		if (_zsh_grammar && _scratch.size() > mark) [[unlikely]] {
			const node& head = _tree[_scratch[mark]];
			if (head.kind != node_kind::word || may_be_modifier(text_of_token(head.first_token)))
				n.aux = noglob_modifier(mark);
			if (declaring && redirected)
				n.aux = kSimpleRedirectsFirst;
		}
		commit_children(n, mark);
		return _tree.add_node(n);
	}

	// A here-document with no terminator makes the input INCOMPLETE, whether its
	// body ran out or never started (`cat <<E` with no newline yet, #451). A line
	// that is malformed besides is not: zsh and dash refuse `cat <<E ;;` at once,
	// because no body would help it. Hence after the parse, when both are known.
	void settle_here_docs() noexcept {
		if ((_open_here_doc || !_pending_here_docs.empty()) && !_tree.has_errors())
			_tree.set_incomplete(true);
	}

	// A here-document whose delimiter has been seen but whose body has not been
	// collected yet. POSIX puts the body after the NEXT newline, not after the
	// operator, so `cat <<A <<B` collects both bodies in order once the line ends.
	struct pending_here_doc {
		node_index node;
		uint32_t delimiter_token;
	};

	// Collects every pending here-doc body out of `src`, whose bytes begin at `base`
	// in the tree's virtual text space, starting at the virtual offset `from`.
	// Returns where the last body ended, again virtual, so lexing can resume past it.
	//
	// TEXT AND BASE RATHER THAN THE INPUT, because a here-document can be written
	// entirely inside an alias body: `alias c='cat <<\END' d='c<newline>here-doc
	// <newline>END'` puts the operator in one definition and the body in the other,
	// and dash runs it (alias-p.tst:223). The body then lives in the alias text, and
	// a collector that could only read _tree.source() had nowhere to find it. Both
	// callers hand over the buffer the NEWLINE came from, which is the buffer whose
	// following lines the body occupies.
	//
	// The parser does this, not the lexer. The lexer never reads and never seeks
	// on its own - it is handed a buffer and a position, which is exactly what
	// makes it safe to run on every keystroke over an editor's buffer.
	uint32_t collect_here_doc_bodies(std::string_view src, uint32_t base,
	                                 uint32_t from) noexcept {
		uint32_t at = from - base;

		for (const auto& pending : _pending_here_docs) {
			const std::string_view raw = text_of_token(pending.delimiter_token);

			// A quoted delimiter suppresses expansion in the body: <<'EOF' is
			// literal, <<EOF is expanded. flag_literal is nearly that test, but it is
			// cleared by a LINE CONTINUATION too, which quotes nothing - so
			// `<<E\<newline>ND` would have suppressed expansion in a body dash
			// expands. Re-scanned for the real thing.
			const bool quoted = (_tree.token_at(pending.delimiter_token).flags &
			                     syntax::flag_literal) == 0 &&
			                    here_doc_delimiter_is_quoted(raw);
			// The delimiter is compared with quote removal applied on the fly - see
			// here_doc_delimiter_matches. `raw` is the word exactly as it was typed.

			const node& n = _tree[pending.node];

			const uint32_t body_start = at;
			// One logical line at a time - see find_here_doc_end, which the scan
			// inside `$(...)` asks too, so the two cannot disagree.
			const bool strip_tabs = n.aux != 0xFFFFFFFFu && _tree.here_doc_at(n.aux).strip_tabs;
			here_doc_extent extent = find_here_doc_end(src, at, raw, strip_tabs,
			                                           /*joins_lines=*/!quoted);
			// An empty delimiter matches where the text stops.
			while (base == 0 && _feed != nullptr &&
			       (!extent.terminated || extent.body_end == src.size())) [[unlikely]] {
				// Only a line as short as the delimiter can be it.
				bool fed = false;
				for (size_t length = SIZE_MAX; length > raw.size() + 1;) {
					fed = feed_line();
					if (!fed)
						break;
					const std::string_view line = _lexer.source().substr(src.size());
					src = _lexer.source();
					length = line.size() - std::min(line.find_first_not_of('\t'), line.size());
				}
				extent = find_here_doc_end(src, at, raw, strip_tabs, /*joins_lines=*/!quoted);
				if (!fed)
					break;
			}
			const uint32_t body_end = extent.body_end;
			at = extent.resume;

			if (!extent.terminated) {
				// INCOMPLETE, not malformed, and settle_here_docs says so once the
				// parse is over. An interior's is the expander's (mark_incomplete).
				if (!_in_sub_parse)
					_open_here_doc = true;
			}

			syntax::here_doc_body body{};
			// Back into the tree's virtual space, where the executor reads it from.
			body.offset = base + body_start;
			body.length = body_end > body_start ? body_end - body_start : 0;
			body.expand = !quoted;
			body.strip_tabs = n.aux != 0xFFFFFFFFu && _tree.here_doc_at(n.aux).strip_tabs;
			body.fd = n.aux != 0xFFFFFFFFu ? _tree.here_doc_at(n.aux).fd : 0;
			// Overwrite the placeholder recorded when the operator was seen.
			const_cast<syntax::here_doc_body&>(_tree.here_doc_at(n.aux)) = body;
		}

		_pending_here_docs.clear();
		return base + at;
	}

	// The alias name a word spells once its LINE CONTINUATIONS are removed, for a
	// word the lexer did not call plainly literal.
	//
	// `ee\<newline>e\<newline>e` is the name `eeee`: a line continuation quotes
	// nothing, and dash substitutes an alias for it. Every other backslash and quote
	// does quote, and blocks substitution outright - `ech\o` is never an alias - so
	// this accepts only the bytes POSIX allows in an alias name and refuses the rest
	// rather than guessing. False also for a name longer than the buffer, which is
	// not a name any script writes.
	[[nodiscard]] static bool name_across_line_continuations(
		std::string_view text, char* buffer, size_t capacity,
		std::string_view& name) noexcept {
		size_t at = 0;
		bool joined_any = false;
		for (size_t i = 0; i < text.size(); ++i) {
			if (text[i] == '\\' && i + 1 < text.size() && text[i + 1] == '\n') {
				++i;
				joined_any = true;
				continue;
			}
			const unsigned char c = static_cast<unsigned char>(text[i]);
			const bool allowed = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
			                     (c >= '0' && c <= '9') || c == '_' || c == '!' ||
			                     c == '%' || c == ',' || c == '@';
			if (!allowed || at == capacity)
				return false;
			buffer[at++] = text[i];
		}
		if (!joined_any)
			return false;  // nothing was joined, so the word is quoted some other way
		name = std::string_view{buffer, at};
		return true;
	}

	// Replaces a word with its alias definition, if it has one.
	//
	// A RESERVED WORD is never substituted, whatever its position. POSIX checks the
	// word against the reserved words first and only then against the alias table,
	// so `alias if=:` cannot shadow `if` - while an alias that EXPANDS to `if` still
	// produces the keyword, because the replacement is re-scanned. The rule holds
	// for a word a trailing blank made eligible too: `alias forx='for x ' do=';'`
	// leaves `forx do echo $x; done` looping over the positional parameters, which
	// is the case alias-p.tst calls an inapplicable substitution.
	template <bool Suffix = false>
	void try_substitute_alias() noexcept {
		for (int guard = 0; guard < kMaxAliasDepth; ++guard) {
			if (peek().kind != token_kind::word || peek().is_error())
				return;
			// A reserved word blocks substitution only where the grammar could accept
			// one. See _plain_word_position: `in` after `for` is a NAME, not a keyword.
			if ((_rare & rare_token_aliases) != 0) [[unlikely]] {
				if (substitute_token(/*anywhere=*/false))
					continue;
			}
			if (!_plain_word_position && peek_reserved() != reserved::none)
				return;
			// A quoted word is never an alias: `\ls` and `'ls'` are how you bypass
			// one, and flag_literal is exactly that test - with one exception, a LINE
			// CONTINUATION, which quotes nothing.
			char joined[64];
			std::string_view name;
			// A word with real quoting is looked up AS SPELLED, quotes and all
			// (#347): zsh's `alias '\bar=echo'` names an alias `\bar` that the
			// command word `\bar` runs, while `\ls` still bypasses `ls` - there is
			// no alias spelled `\ls`. POSIX alias names cannot hold a quote, so
			// the lookup can only find a name zsh's rules made.
			if ((peek().flags & syntax::flag_literal) != 0)
				name = text_of_token(_index);
			else if (!name_across_line_continuations(text_of_token(_index), joined,
			                                        sizeof joined, name))
				name = text_of_token(_index);

			std::string_view value;
			if (!_aliases->lookup_alias(name, value) &&
			    (!Suffix || !_aliases->lookup_suffix_alias(name, value)))
				return;
			// `gst() { ... }` with the git pack on defines gst (#519).
			if (_aliases->gives_way_to_function(value) && defines_function())
				return;

			// Cycle guard: `alias a=b; alias b=a` must terminate. POSIX says an
			// alias is not re-substituted while its own expansion is being read,
			// and a depth limit is the simplest form of that which also stops
			// mutual recursion.
			for (const auto& frame : _alias_stack)
				if (frame.text == value)
					return;

			// Replace the word: drop it and lex the definition in its place.
			//
			// The word's own offset goes to the region as its invocation site (#76).
			// It is read BEFORE the substitution because that is the last moment it
			// exists: from here on the parser is looking at the replacement. For a
			// NESTED alias this offset is itself inside the outer body, which is
			// exactly what lets invocation_of walk the whole chain out.
			const uint32_t invoked_at = peek().offset;
			// The word AS SPELLED, not `name`: across a line continuation `name`
			// views `joined`, a buffer that dies with this scope, and a region
			// outlives the parse. The spelling is a view into the tree's own text and
			// is what the user typed, which is what a diagnostic should quote back.
			const std::string_view spelled = text_of_token(_index);
			const bool trailing_blank =
				!value.empty() && (value.back() == ' ' || value.back() == '\t');
			_alias_stack.push_back(
				{word_lexer(value), value,
				 _tree.add_text_region(value, spelled, invoked_at), trailing_blank});
			_alias_depth = _alias_stack.size();
			fill();

			// Round again, because POSIX RE-SCANS the replacement: the first word of
			// the definition is itself subject to substitution, which is what makes
			// `alias e='echo echo'` with an aliased `echo` expand twice. The loop used
			// to be entered only when the definition ended in a blank, which confused
			// re-scanning with the trailing-blank rule and got both wrong.
		}
	}

	node_index parse_redirect() noexcept {
		const uint32_t first = _index;
		uint32_t fd = 0xFFFFFFFFu;  // unspecified: the operator's default applies

		if (peek().kind == token_kind::io_number) {
			const std::string_view digits = text_of_token(_index);
			// Accumulated through the shared checked form, though the LEXER has
			// already guaranteed it fits: a run of digits too large to be a descriptor
			// is not lexed as an IO_NUMBER at all. Both take the limit from the same
			// policy row, which is what stops the guarantee from quietly ceasing to
			// hold (#63).
			uint64_t value = 0;
			const uint64_t limit = static_cast<uint64_t>(
				lesh::policy_for(lesh::numeric_site::redirection_word_fd).high);
			for (size_t i = 0; i < digits.size(); ++i) {
				// The token spans any line continuations between the digits, because
				// the lexer records the extent it consumed rather than the text it
				// means. `1\<newline>2>file` is fd 12.
				if (digits[i] == '\\' && i + 1 < digits.size() && digits[i + 1] == '\n') {
					++i;
					continue;
				}
				(void)lesh::accumulate_digit(
					value, static_cast<uint64_t>(digits[i] - '0'), 10, limit);
			}
			fd = static_cast<uint32_t>(value);
			advance();
		} else if (peek().kind == token_kind::io_varname) [[unlikely]] {
			fd = kVariableFd;
			advance();
		}

		if (!is_redirect_operator(peek().kind))
			return error_node(advance(), parse_error::unexpected_operator);

		const token_kind op = peek().kind;
		advance();  // the operator

		if (op == token_kind::dless || op == token_kind::dless_dash) {
			if (peek().kind != token_kind::word) {
				node n;
				n.kind = node_kind::error;
				n.error = parse_error::missing_operand;
				n.first_token = first;
				n.last_token = _index > first ? _index - 1 : first;
				return _tree.add_node(n);
			}
			// The pending record MUST be pushed before advancing past the
			// delimiter. advance() lexes the next token, and if that token is the
			// newline, fill() collects bodies right then - so pushing afterwards
			// means fill() sees an empty list and the body gets lexed as commands.
			const uint32_t delimiter = _index;

			syntax::here_doc_body placeholder{};
			placeholder.strip_tabs = op == token_kind::dless_dash;
			placeholder.fd = fd == 0xFFFFFFFFu ? 0 : fd;
			node n;
			n.kind = node_kind::here_doc;
			n.first_token = first;
			n.last_token = delimiter;
			// `cat <<"EOF` - the DELIMITER is a word, and an unterminated one makes
			// the redirection as unrunnable as an unterminated argument does.
			if (_tree.token_at(delimiter).is_error())
				n.error = parse_error::unterminated_word;
			n.aux = _tree.add_here_doc(placeholder);
			const node_index node = _tree.add_node(n);
			// The body starts after the next newline, so it cannot be collected
			// here - the rest of this line may hold more redirections.
			_pending_here_docs.push_back({node, delimiter});
			advance();
			return node;
		}

		if (peek().kind != token_kind::word) {
			// `echo >` - an operator with nothing to redirect to.
			node n;
			n.kind = node_kind::error;
			n.error = parse_error::missing_operand;
			n.first_token = first;
			n.last_token = _index > first ? _index - 1 : first;
			n.aux = fd;
			return _tree.add_node(n);
		}

		const uint32_t target = advance();
		// The target becomes a WORD NODE like every other word, so it has a span
		// for a painter and a place for completion to stand (#103). The executor
		// still reads the token at last_token and expands its text - the child is
		// additive, and its role records what POSIX 2.7 makes the target:
		// expanded, never field-split.
		const uint32_t children = mark_scratch();
		_scratch.push(word_node(target, node_kind::word, word_role::redirect_target));
		node n;
		n.kind = node_kind::redirect;
		n.first_token = first;
		n.last_token = target;
		// `cat > "x` opened a file called `x` with the quote still open, and
		// reported "No such file or directory" for a name the shell should never
		// have expanded. dash calls it a syntax error, and so does this.
		if (_tree.token_at(target).is_error())
			n.error = parse_error::unterminated_word;
		n.aux = fd;
		commit_children(n, children);
		return _tree.add_node(n);
	}

	// The `2>&1` a `|&` after a command gives it, after its own redirections,
	// as zsh's and bash's parsers add one: a redirect node whose operator token
	// is the `|&` itself, and which has no target. The pipe loop then reads the
	// token as a `|`.
	[[gnu::noinline]] node_index stderr_to_pipe() noexcept {
		node n;
		n.kind = node_kind::redirect;
		n.first_token = n.last_token = _index;
		n.aux = 2;
		return _tree.add_node(n);
	}

	node_index error_node(uint32_t at, parse_error why) noexcept {
		node n;
		n.kind = node_kind::error;
		n.error = why;
		n.first_token = at;
		n.last_token = at;
		return _tree.add_node(n);
	}

	// The input ran out mid-construct - unless the construct is inside a command
	// substitution's interior, where it did not.
	//
	// `echo $(if true)` is COMPLETE input holding an incomplete interior, and an
	// interactive reader that saw incomplete() there would sit at a continuation
	// prompt for a line the user has finished typing. The interior's own defect is
	// still on its own nodes; it just does not speak for the command containing
	// it, which is seal_top_level()'s rule applied to the other half of C-2's
	// tristate. An interior that is incomplete because the SUBSTITUTION never
	// closed - `echo $(ls` - is already reported by the word token that holds it.
	void mark_incomplete() noexcept {
		if (!_in_sub_parse)
			_tree.set_incomplete(true);
	}

	// Records every command substitution written in a word, for parse_sub_interiors
	// to come back to. See sub_parse in ast.h.
	//
	// Called from word_node for the reason the defect is recorded there: it is the
	// ONE place a word node is made, and every grammatical position that makes one
	// - command word, assignment, `for` list word, `case` subject, `case` pattern,
	// redirect target - would otherwise each have to remember.
	void queue_sub_parses(uint32_t word_token) noexcept {
		if (_sub_depth >= kMaxSubParseDepth)
			return;
		const token& w = _tree.token_at(word_token);
		// flag_literal means the word holds no `$` and no backquote, so it provably
		// holds no substitution. Most words are literal, and this is what keeps the
		// scan off the common path entirely.
		if ((w.flags & flag_literal) != 0 || w.length == 0)
			return;
		// A word drawn from an ALIAS body. Its bytes are not in the input, so a span
		// into them would not point at anything the user typed.
		const uint32_t input_end = static_cast<uint32_t>(_tree.source().size());
		if (w.offset >= input_end)
			return;
		scan_for_interiors(w.offset, std::min(w.end_offset(), input_end), word_token,
		                   lex_mode::word_interior, 0);
	}

	// Walks one run of word interior and records the `$(...)` it finds.
	//
	// Re-lexing the word rather than having the lexer record the extent on the
	// token: a token is exactly 16 bytes and one is produced per input byte run,
	// so the extent would cost every word in the input to serve the few that hold
	// a substitution. The lexer is independently callable at any offset (C-6),
	// which is how the expander reads the same segments, so this is the cheap half
	// of the same question.
	//
	// It descends into a DOUBLE-QUOTED segment, because `echo "$(ls)"` is one such
	// segment with a substitution inside it. It does NOT descend into
	// `seg_parameter`: `${x:-$(ls)}` is a limitation of this version, and a
	// deliberate one - the `${...}` interior has its own grammar (which operator,
	// where the word begins) that the parser does not model at all, and guessing
	// at it here would put spans on text by position rather than by rule.
	// `seg_arithmetic` is opaque for the settled reason: `$(( ))`'s mini-parser
	// lives in the expander (#30/#56), it is not the shell grammar, and a tree
	// this parser did not build has no business hanging off this tree's words.
	void scan_for_interiors(uint32_t from, uint32_t to, uint32_t word_token,
	                        lex_mode mode, uint32_t quote_nesting) noexcept {
		// `"..."` cannot nest directly - only through a substitution, which this does
		// not follow - so one level is all a well-formed word needs. The ceiling is
		// against a pathological run of quotes on the keystroke path, where each
		// level is a stack frame.
		if (quote_nesting > 8 || from >= to)
			return;
		lexer scan{_tree.source().substr(0, to), from};
		// A `<(...)` interior is shell input too (#400).
		scan.allow_process_subs((_tree.token_at(word_token).flags & flag_process_sub) != 0,
		                        true);
		scan.nest_braces(_zsh_grammar);
		for (;;) {
			const token s = scan.next(mode);
			if (s.kind == token_kind::end || s.length == 0)
				break;
			if (s.kind == token_kind::seg_command_sub || s.kind == token_kind::seg_process_sub) {
				uint32_t begin = 0, end = 0;
				if (command_sub_interior(_tree.source(), s, begin, end))
					_tree.add_sub_parse({.word_token = word_token,
					                     .interior = {begin, end - begin},
					                     .root = no_node,
					                     .depth = _sub_depth});
			} else if (s.kind == token_kind::seg_double_quoted) {
				// The closing `"` is the segment's last byte when it closed at all.
				const uint32_t inner_end =
					s.error == token_error::none ? s.end_offset() - 1 : s.end_offset();
				scan_for_interiors(s.offset + 1, inner_end, word_token,
				                   lex_mode::double_quote_interior, quote_nesting + 1);
			}
		}
	}

	// A node for one word token, carrying that token's own defect.
	//
	// The defect has to travel with the word or nothing downstream can see it:
	// tree::has_errors() is what stops a tree with an unterminated quote in it from
	// being executed, and a word built without this step is a word the shell runs
	// anyway. Recorded here, in the one place a word node is made, rather than at
	// each of the four grammatical positions that make one - the command's own
	// words did it and the `for` list, the `case` subject and its patterns did not,
	// so `for i in "a; do echo $i; done` was accepted in silence (#47).
	//
	// The kind is a parameter because an assignment prefix is the same token with
	// the same defect: `x="abc` is as unterminated as `echo "abc`.
	// A word read as a pattern. A `[` alone is a bad one there, where the lexer
	// marks it as nothing but the command `[`.
	[[nodiscard]] node_index pattern_node(uint32_t at, word_role role = word_role::pattern) noexcept {
		if (_tree.token_at(at).length == 1 && text_of_token(at) == "[") [[unlikely]] {
			token bracket = _tree.token_at(at);
			bracket.flags |= flag_open_bracket;
			_tree.set_token(at, bracket);
		}
		return word_node(at, node_kind::word, role);
	}
	[[nodiscard]] node_index word_node(uint32_t at, node_kind kind,
	                                   word_role role = word_role::ordinary) noexcept {
		node w;
		w.kind = kind;
		w.first_token = at;
		w.last_token = at;
		w.aux = static_cast<uint32_t>(role);
		if (_tree.token_at(at).is_error())
			w.error = parse_error::unterminated_word;
		// The word's `$(...)` interiors, for parse_sub_interiors to come back to
		// once this parse is finished (#104). Recorded here and parsed later; doing
		// it now would interleave the interior's tokens with this command's.
		queue_sub_parses(at);
		return _tree.add_node(w);
	}

	// The token at `i` as an assignment head (#283); nothing for a non-word.
	[[nodiscard]] assignment_head extended_head_at(uint32_t i) const noexcept {
		if (_tree.token_at(i).kind != token_kind::word)
			return {};
		return classify_head(text_of_token(i));
	}

	// `NAME=(`, the `(` not yet consumed: the list's words up to the `)` (#283).
	// Newlines inside are blanks; reserved words are words and aliases are not
	// substituted, as in zsh. Any other operator is an error node and the scan
	// goes on to the `)`, so the rest of the line still parses. Running out of
	// input first is incomplete, so an interactive `f=(a` gets PS2.
	[[nodiscard]] node_index parse_array_list(uint32_t head, uint32_t flags) noexcept {
		const uint32_t mark = mark_scratch();
		parse_error defect = parse_error::none;
		advance();  // `(`
		uint32_t bracket = 0;
		for (;;) {
			const token_kind k = peek().kind;
			if (k == token_kind::rparen) {
				advance();
				break;
			}
			if (k == token_kind::end) {
				record_missing(defect, parse_error::missing_terminator);
				break;
			}
			if (k == token_kind::newline) {
				advance();
				continue;
			}
			if (k == token_kind::word || opens_group_word()) {
				if (text_of_token(_index).starts_with('[')) [[unlikely]] {
					bracket = extended_bracket;
					if (_bash_grammar)
						widen_subscript(/*element=*/true);
				}
				_scratch.push(word_node(advance(), node_kind::word));
				continue;
			}
			_scratch.push(error_node(advance(), parse_error::unexpected_operator));
		}
		node n;
		n.kind = node_kind::extended_assignment;
		n.error = defect;
		n.first_token = head;
		n.last_token = _index > head ? _index - 1 : head;
		n.aux = flags | extended_list | bracket;
		if (_tree.token_at(head).is_error() && n.error == parse_error::none)
			n.error = parse_error::unterminated_word;
		commit_children(n, mark);
		return _tree.add_node(n);
	}

	[[nodiscard]] std::string_view text_of_token(uint32_t i) const noexcept {
		return _tree.text_of_token(_tree.token_at(i));
	}

	// Children accumulate here and are committed to the tree as a contiguous run
	// once the node owning them is complete. Recursion makes this necessary: a
	// child's own descendants would otherwise land between it and its siblings.
	[[nodiscard]] uint32_t mark_scratch() const noexcept {
		return static_cast<uint32_t>(_scratch.size());
	}
	void commit_children(node& n, uint32_t mark) noexcept {
		const uint32_t count = static_cast<uint32_t>(_scratch.size()) - mark;
		n.children_start = _tree.add_children(_scratch.data() + mark, count);
		n.children_count = count;
		_scratch.truncate(mark);
	}

	lexer _lexer;
	tree _tree;
	tl::arena_array<node_index> _scratch;
	tl::vector<pending_here_doc> _pending_here_docs;
	// A body was collected without its terminator. See settle_here_docs.
	bool _open_here_doc = false;
	tl::vector<alias_frame> _alias_stack;
	const alias_source* _aliases = nullptr;  // null in an interior, which substitutes none
	source_feed* _feed = nullptr;
	const alias_source* _words = nullptr;    // the same source, for reserved_word_disabled
	// The table had a global alias when this parse began (#347): only then is
	// every word drawn looked up as one. See substitute_global.
	// What few shells use, in one byte: the grammar's last bits, then the global
	// aliases. A bit says the pointer it is read through is there: the words' is
	// _words, the other two's _aliases.
	static constexpr uint8_t rare_words_disabled = 1u << 0;  // zsh's `disable -r`
	static constexpr uint8_t rare_suffix_aliases = alias_source::suffix_aliases / alias_source::words_disabled;
	static constexpr uint8_t rare_token_aliases = alias_source::token_aliases / alias_source::words_disabled;
	static constexpr uint8_t rare_global_aliases = 1u << 3;
	static constexpr uint16_t rare_grammar =
		alias_source::words_disabled | alias_source::suffix_aliases | alias_source::token_aliases;
	uint8_t _rare = 0;
	// A sole `}` ends the simple command it stands in (#347). See
	// alias_source::close_brace_ends_command.
	bool _close_braces = false;
	// `(` inside a word opens a group of it (#347). Every lexer the parse makes
	// - the input's and each alias body's - is told.
	bool _word_groups = false;
	bool _ksh_groups = false;
	// zsh's loop forms and their short bodies (#344). See alias_source.
	bool _zsh_loops = false;
	uint32_t _foreach_depth = 0;
	bool _short_loops = false;
	bool _short_repeat = false;
	// zsh's grammar past its loop forms, and `&>` (alias_source::zsh_grammar,
	// amp_redirects).
	bool _zsh_grammar = false;
	bool _amp_redirects = false;
	bool _posix_declarations = false;
	bool _dash_grammar = false;  // the sh preset
	bool _bash_grammar = false;
	bool _times_stages = false;  // alias_source::timed_stages
	bool _in_time = false;       // in what a `time` times, where that is set
	bool _process_subs = false;  // `<(...)` and `>(...)` (#400)
	bool _equals_subs = false;   // zsh's `=(...)`
	// zsh's `{` and `}` inside words: _close_braces in its grammar. See
	// split_opening_brace.
	bool _brace_words = false;
	// Brace groups open around the word being drawn.
	uint32_t _brace_depth = 0;
	// The _depth whose compound list is an if's or a loop's test (#344), or
	// none. See parse_condition.
	static constexpr uint32_t kNoCondition = 0xFFFFFFFFu;
	uint32_t _condition_depth = kNoCondition;
	// The word about to be drawn stands where the grammar accepts NO reserved word,
	// so the alias table applies to it even if it spells one. POSIX 2.4 recognises a
	// reserved word only where one can appear, and the `for` NAME is the position
	// where that distinction is observable: `alias f=' for ' w=' in ' in=' x '` makes
	// `f w in 1` a loop over `x`, because the `in` from `w`'s body is a name there
	// rather than the keyword (alias-p.tst:298, which dash also passes).
	//
	// A flag on the parser rather than an argument to try_substitute_alias, because
	// substitution happens when the token is READ - inside the advance() that
	// consumes `for` - and the reading is several frames below the parse function
	// that knows which position it is filling.
	bool _plain_word_position = false;
	// How fill() lexes the next token: `command` everywhere but inside `[[`,
	// where parse_conditional sets it before each advance (ADR-0017).
	lex_mode _lex_mode = lex_mode::command;
	// The first defect of the `[[` being parsed; see parse_conditional.
	parse_error _cond_defect = parse_error::none;
	// Its word where no condition begins with it, and the node's `aux`; 0 is none.
	uint32_t _cond_no_condition = 0;
	size_t _alias_depth = 0;
	static constexpr int kMaxAliasDepth = 16;
	uint32_t _index = 0;
	uint32_t _input_cursor = 0;
	// Parsing a command substitution's interior rather than the input itself. What
	// it changes: incomplete() is not the outer input's to report (mark_incomplete)
	// and aliases are not substituted (parse_sub_interiors).
	bool _in_sub_parse = false;
	// The depth a substitution found right now would have. See kMaxSubParseDepth.
	uint32_t _sub_depth = 0;
	// Compound levels entered and not yet left. See depth_guard.
	uint32_t _depth = 0;
	// A level was refused for depth, in the input itself rather than an interior.
	bool _too_deep = false;
	// kMaxParseDepth or kMaxReactorParseDepth, by the stack the parse runs on.
	uint32_t _max_depth;
	// The stack ended first. See tree::out_of_stack.
	bool _no_stack = false;
};

} // namespace

tree parse(tl::buffer_pool& pool, std::string_view source,
           const alias_source* aliases, parse_context context) noexcept {
	parser_impl p{pool, source, aliases, 0, context};
	p.parse_program();
	p.parse_sub_interiors();
	return p.take();
}

tree parse_next_command(tl::buffer_pool& pool, std::string_view source, size_t& position,
                        const alias_source* aliases) noexcept {
	parser_impl p{pool, source, aliases, static_cast<uint32_t>(position)};
	p.parse_complete_command();
	p.parse_sub_interiors();
	position = p.input_cursor();
	return p.take();
}

tree parse_next_command(tl::buffer_pool& pool, std::string_view source, size_t& position,
                        const alias_source* aliases, source_feed& feed) noexcept {
	parser_impl p{pool, source.substr(0, position), aliases, static_cast<uint32_t>(position)};
	p.start_feeding(feed, source);
	p.parse_complete_command();
	p.stop_feeding();
	p.parse_sub_interiors();
	position = p.input_cursor();
	return p.take();
}

bool is_reserved_word(std::string_view text) noexcept {
	return reserved_of(text) != reserved::none;
}

} // namespace lesh::syntax
