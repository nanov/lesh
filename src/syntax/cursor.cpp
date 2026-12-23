#include "syntax/cursor.h"

#include <algorithm>
#include <string_view>

namespace lesh::syntax {

namespace {

// The part of the tree one text was parsed into: the line's, or one `$( )`'s.
// Both lay their nodes and tokens down as one run each.
struct region {
	std::uint32_t node_begin = 0;
	std::uint32_t node_end = 0;
	std::uint32_t token_begin = 0;
	std::uint32_t token_end = 0;  // past the last token, its `end` left out
};

class locator {
public:
	explicit locator(const tree& t) noexcept : _t(t) {}

	[[nodiscard]] region region_of(std::uint32_t interior) const noexcept {
		region r;
		node_index root = _t.root();
		if (interior == no_interior) {
			r.node_end = root == no_node ? 0 : root + 1;
		} else {
			const sub_parse& sub = _t.sub_parse_at(interior);
			root = sub.root;
			r.node_begin = sub.node_begin;
			r.node_end = sub.node_end;
		}
		if (root == no_node || root >= _t.node_count())
			return r;
		r.token_begin = _t[root].first_token;
		r.token_end = std::min<std::uint32_t>(_t[root].last_token,
		                                      static_cast<std::uint32_t>(_t.token_count()));
		return r;
	}

	// The innermost `$( )` whose text holds the cursor. Its two ends count: right
	// after the `(` and right before the `)` is inside.
	[[nodiscard]] std::uint32_t interior_at(std::uint32_t cursor) const noexcept {
		std::uint32_t found = no_interior;
		for (std::uint32_t i = 0; i < _t.sub_parse_count(); ++i) {
			const sub_parse& one = _t.sub_parse_at(i);
			if (cursor < one.interior.offset || cursor > one.interior.end())
				continue;
			if (found == no_interior || one.depth >= _t.sub_parse_at(found).depth)
				found = i;
		}
		return found;
	}

	// The node one word token became: the word, the assignment, or the
	// here-document whose delimiter it is.
	[[nodiscard]] node_index word_of(const region& r, std::uint32_t token) const noexcept {
		for (node_index i = r.node_begin; i < r.node_end; ++i) {
			const node& n = _t[i];
			switch (n.kind) {
				case node_kind::word:
				case node_kind::assignment:
				case node_kind::extended_assignment:
					if (n.first_token == token)
						return i;
					break;
				case node_kind::here_doc:
					if (n.last_token == token)
						return i;
					break;
				default:
					break;
			}
		}
		return no_node;
	}

	// The innermost node of a kind `wanted` says yes to whose tokens hold `token`.
	// Children are added before their parents, so the first is the innermost.
	template <typename Wanted>
	[[nodiscard]] node_index holder(const region& r, std::uint32_t token,
	                                Wanted&& wanted) const noexcept {
		for (node_index i = r.node_begin; i < r.node_end; ++i) {
			const node& n = _t[i];
			if (n.first_token <= token && token <= n.last_token && wanted(n))
				return i;
		}
		return no_node;
	}

	// The command a word standing after `token` in `command` is an argument of:
	// none before its name.
	[[nodiscard]] bool named_by(const node& command, std::uint32_t token) const noexcept {
		for (std::uint32_t i = 0; i < command.children_count; ++i) {
			const node& child = _t[_t.child_of(command, i)];
			if (child.kind == node_kind::word && child.first_token <= token
			    && static_cast<word_role>(child.aux) == word_role::command_name)
				return true;
		}
		return false;
	}

	// What a word would be that is typed after `token`, the last one before it;
	// no_token at the start of the text. THE GRAMMAR'S OWN ANSWER WHERE A NODE
	// HAS ONE, and the token's kind only where nothing was built from it yet.
	void after(const region& r, std::uint32_t token, cursor_facts& out) const noexcept {
		out.role = cursor_role::command_name;
		out.command = no_node;
		if (token == no_token)
			return;

		// Inside `[[ ]]` and an array's parentheses every token leads to the next
		// operand or element.
		const node_index whole = holder(r, token, [&](const node& n) {
			return (n.kind == node_kind::conditional && !closes(n, token, "]]"))
			       || (n.kind == node_kind::extended_assignment && (n.aux & extended_list) != 0
			           && !(token == n.last_token && _t.token_at(token).kind == token_kind::rparen));
		});
		if (whole != no_node) {
			const bool conditional = _t[whole].kind == node_kind::conditional;
			out.role = conditional ? cursor_role::argument : cursor_role::construct_word;
			out.command = conditional ? whole : no_node;
			return;
		}

		const syntax::token& last = _t.token_at(token);
		switch (last.kind) {
			case token_kind::word:
				after_word(r, token, out);
				return;
			case token_kind::newline: {
				// A line break after `case x in` or `;;` leaves a pattern expected.
				std::uint32_t before = token;
				while (before > r.token_begin && _t.token_at(before).kind == token_kind::newline)
					--before;
				const token_kind kind = _t.token_at(before).kind;
				if (((kind == token_kind::dsemi || kind == token_kind::semi_and
				      || kind == token_kind::semi_pipe) && in_case(r, before))
				    || expects_pattern(r, before))
					out.role = cursor_role::construct_word;
				return;
			}
			case token_kind::dsemi:
			case token_kind::semi_and:
			case token_kind::semi_pipe:
				if (in_case(r, token))
					out.role = cursor_role::construct_word;
				return;
			case token_kind::pipe:
			case token_kind::or_if:
			case token_kind::lparen:
				if (in_patterns(r, token) || opens_words(r, token))
					out.role = cursor_role::construct_word;
				return;
			case token_kind::io_number:
			case token_kind::io_varname:
			case token_kind::comment:
			case token_kind::end:
				out.role = cursor_role::none;
				return;
			default:
				if (last.kind >= token_kind::less && last.kind <= token_kind::amp_dgreat_clobber)
					out.role = cursor_role::redirect_target;
				return;  // `;`, `&`, `&&`, `|&`, `)`, `(( ))`: a command
		}
	}

private:
	void after_word(const region& r, std::uint32_t token, cursor_facts& out) const noexcept {
		const syntax::token& last = _t.token_at(token);
		const std::string_view text = _t.text_of_token(last);
		if ((last.flags & flag_keyword) != 0) {
			// A command follows the words that open a list; a name, a count or the
			// words of a list follow the others, and nothing the ones that close.
			static constexpr std::string_view kOpens[] = {
				"if", "then", "elif", "else", "while", "until", "do", "{", "!", "time", "coproc",
				"always",
			};
			if (std::find(std::begin(kOpens), std::end(kOpens), text) == std::end(kOpens))
				out.role = cursor_role::construct_word;
			return;
		}
		const node_index word = word_of(r, token);
		const node_index command = holder(r, token, [](const node& n) {
			return n.kind == node_kind::simple_command;
		});
		if (word != no_node && command != no_node && command > word) {
			if (named_by(_t[command], token)) {
				out.role = cursor_role::argument;
				out.command = command;
			}
			return;
		}
		// A word of a construct: the next one is another, except after `repeat 3`.
		const node_index construct = holder(r, token, [](const node& n) {
			switch (n.kind) {
				case node_kind::for_loop:
				case node_kind::case_clause:
				case node_kind::function_definition:
				case node_kind::repeat_loop:
				case node_kind::brace_group:
				case node_kind::extended_assignment:
					return true;
				default:
					return false;
			}
		});
		if (construct != no_node && _t[construct].kind != node_kind::repeat_loop)
			out.role = cursor_role::construct_word;
	}

	[[nodiscard]] bool closes(const node& n, std::uint32_t token,
	                          std::string_view text) const noexcept {
		return token == n.last_token && n.last_token != n.first_token
		       && _t.text_of_token(_t.token_at(token)) == text;
	}

	[[nodiscard]] bool expects_pattern(const region& r, std::uint32_t token) const noexcept {
		const syntax::token& t = _t.token_at(token);
		if ((t.flags & flag_keyword) == 0 || _t.text_of_token(t) != "in")
			return false;
		const node_index owner = holder(r, token, [](const node& n) {
			return n.kind == node_kind::case_clause || n.kind == node_kind::for_loop;
		});
		return owner != no_node && _t[owner].kind == node_kind::case_clause;
	}

	[[nodiscard]] bool in_case(const region& r, std::uint32_t token) const noexcept {
		return holder(r, token, [](const node& n) { return n.kind == node_kind::case_clause; })
		       != no_node;
	}

	// `token` stands among a case item's patterns: no `)` of the item before it.
	[[nodiscard]] bool in_patterns(const region& r, std::uint32_t token) const noexcept {
		const node_index item = holder(r, token, [](const node& n) {
			return n.kind == node_kind::case_item;
		});
		if (item == no_node)
			return false;
		for (std::uint32_t i = _t[item].first_token; i <= token; ++i)
			if (_t.token_at(i).kind == token_kind::rparen)
				return false;
		return true;
	}

	// zsh's `for x (`, `foreach x (`: the loop's words are inside.
	[[nodiscard]] bool opens_words(const region& r, std::uint32_t token) const noexcept {
		const node_index loop = holder(r, token, [](const node& n) {
			return n.kind == node_kind::for_loop || n.kind == node_kind::subshell
			       || n.kind == node_kind::simple_command;
		});
		return loop != no_node && _t[loop].kind == node_kind::for_loop;
	}

	const tree& _t;
};

} // namespace

cursor_facts locate(const tree& t, std::uint32_t cursor) noexcept {
	cursor_facts out;
	cursor = std::min(cursor, static_cast<std::uint32_t>(t.source().size()));
	out.word = {cursor, 0};
	const locator where{t};

	for (std::uint32_t i = 0; i < t.comment_count(); ++i) {
		const span& one = t.comment_at(i);
		if (cursor > one.offset && cursor <= one.end())
			return out;
	}
	out.interior = where.interior_at(cursor);
	const region r = where.region_of(out.interior);

	// The word the cursor is on or behind, and the last token that ends before it.
	std::uint32_t before = no_token;
	for (std::uint32_t i = r.token_begin; i < r.token_end; ++i) {
		const token& one = t.token_at(i);
		if (one.offset > cursor)
			break;
		if (one.kind == token_kind::word && cursor <= one.end_offset() && one.length != 0) {
			out.token = i;
			break;
		}
		if (cursor < one.end_offset() && cursor > one.offset)
			return out;  // inside an operator
		if (one.end_offset() <= cursor && one.offset != cursor)
			before = i;
	}

	// A here-document's body has no tokens: it lies between the line break before
	// it and whatever comes after. Its last line, the delimiter, is text too.
	if (out.token == no_token) {
		for (node_index i = r.node_begin; i < r.node_end; ++i) {
			const node& n = t[i];
			if (n.kind != node_kind::here_doc)
				continue;
			const here_doc_body& body = t.here_doc_at(n.aux);
			const std::string_view source = t.source();
			if (body.offset == 0 || body.offset > source.size())
				continue;
			const std::size_t stop = source.find('\n', body.offset + body.length);
			if (cursor >= body.offset && cursor <= std::min(stop, source.size())) {
				std::uint32_t from = cursor;
				while (from > body.offset && source[from - 1] != ' ' && source[from - 1] != '\t'
				       && source[from - 1] != '\n')
					--from;
				out.word = {from, cursor - from};
				out.role = cursor_role::here_doc;
				return out;
			}
		}
		where.after(r, before, out);
		return out;
	}

	const token& word = t.token_at(out.token);
	out.word = {word.offset, word.length};
	where.after(r, before, out);
	if ((word.flags & flag_keyword) != 0) {
		out.role = cursor_role::keyword;
		return out;
	}
	// The node says what the parser made of it.
	const node_index made = where.word_of(r, out.token);
	if (made == no_node)
		return out;
	const node& n = t[made];
	if (n.kind == node_kind::here_doc) {
		out.role = cursor_role::redirect_target;
		return out;
	}
	if (n.kind == node_kind::assignment
	    || (n.kind == node_kind::extended_assignment && (n.aux & extended_operand) == 0)) {
		out.role = cursor_role::assignment;
		out.command = no_node;
		return out;
	}
	if (n.kind != node_kind::word)
		return out;
	switch (static_cast<word_role>(n.aux)) {
		case word_role::command_name:
			out.role = cursor_role::command_name;
			out.command = no_node;
			break;
		case word_role::redirect_target:
			out.role = cursor_role::redirect_target;
			break;
		case word_role::pattern:
		case word_role::case_subject:
			out.role = cursor_role::construct_word;
			out.command = no_node;
			break;
		default:
			break;  // an argument, an operand, an element: `after` said which
	}
	return out;
}

cursor_facts locate_after(const tree& t) noexcept {
	cursor_facts out;
	out.word = {static_cast<std::uint32_t>(t.source().size()), 0};
	const locator where{t};
	const region r = where.region_of(no_interior);
	where.after(r, r.token_end == r.token_begin ? no_token : r.token_end - 1, out);
	return out;
}

std::size_t enclosing_constructs(const tree& t, const cursor_facts& at, std::uint32_t cursor,
                                 std::span<enclosing_construct> into) noexcept {
	const locator where{t};
	std::size_t count = 0;
	const auto put = [&](node_kind kind, node_index node, std::uint32_t interior) {
		if (count < into.size())
			into[count++] = {kind, node, interior};
	};
	std::uint32_t interior = at.interior;
	for (;;) {
		const region r = where.region_of(interior);
		for (node_index i = r.node_begin; i < r.node_end; ++i) {
			const node& n = t[i];
			switch (n.kind) {
				case node_kind::if_clause:
				case node_kind::while_loop:
				case node_kind::until_loop:
				case node_kind::for_loop:
				case node_kind::for_arith:
				case node_kind::repeat_loop:
				case node_kind::case_clause:
				case node_kind::case_item:
				case node_kind::subshell:
				case node_kind::brace_group:
				case node_kind::function_definition:
				case node_kind::try_always:
				case node_kind::conditional:
					break;
				default:
					continue;
			}
			const span covers = t.span_of(n);
			const bool open = n.error == parse_error::missing_terminator
			                  || n.error == parse_error::missing_operand;
			if (cursor > covers.offset && (cursor < covers.end() || open))
				put(n.kind, i, interior);
		}
		if (interior == no_interior)
			return count;
		const sub_parse& inside = t.sub_parse_at(interior);
		put(node_kind::program, inside.root, interior);
		// Out to the text the substitution's word stands in: the innermost one
		// that is less deep and holds it.
		const std::uint32_t depth = inside.depth;
		cursor = t.token_at(inside.word_token).offset;
		interior = no_interior;
		for (std::uint32_t i = 0; i < t.sub_parse_count(); ++i) {
			const sub_parse& one = t.sub_parse_at(i);
			if (one.depth + 1 == depth && cursor >= one.interior.offset
			    && cursor <= one.interior.end())
				interior = i;
		}
	}
}

} // namespace lesh::syntax
