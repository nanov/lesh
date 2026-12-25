#include "syntax/deparse.h"

#include "leshtl/vector.h"
#include "substrate/stack_room.h"
#include "syntax/token.h"

namespace lesh::syntax {

namespace {

// A word as zsh prints it: its text as written, with every line continuation
// taken out - zsh's lexer drops `\<newline>` before the word is stored, so
// `echo a\<newline>b` comes back `echo ab`. Inside single quotes a backslash
// is a byte like any other and the newline after it stays.
void put_word_text(tl::string& out, std::string_view text) {
	if (text.find("\\\n") == std::string_view::npos) {
		out.append(text);
		return;
	}
	// Which quotes the scan is inside. Removing a continuation is the only
	// edit, and inside '...' or $'...' it would change the word.
	enum class in : uint8_t { plain, single, ansi, dquote } state = in::plain;
	size_t escaped = text.size();  // the byte the last backslash quoted
	for (size_t i = 0; i < text.size(); ++i) {
		const char c = text[i];
		if (state == in::single) {
			out.push_back(c);
			if (c == '\'')
				state = in::plain;
			continue;
		}
		if (c == '\\' && i + 1 < text.size()) {
			if (text[i + 1] != '\n' || state == in::ansi) {
				out.push_back(c);
				out.push_back(text[i + 1]);
			}
			++i;
			escaped = i;
			continue;
		}
		out.push_back(c);
		if (state == in::ansi) {
			if (c == '\'')
				state = in::plain;
		} else if (state == in::dquote) {
			if (c == '"')
				state = in::plain;
		} else if (c == '"') {
			state = in::dquote;
		} else if (c == '\'') {
			state = i > 0 && text[i - 1] == '$' && escaped != i - 1 ? in::ansi : in::single;
		}
	}
}

// The delimiter line a here-document ends at: the operand with its quoting
// removed, which is how zsh stores it.
void put_unquoted(tl::string& out, std::string_view text) {
	for (size_t i = 0; i < text.size(); ++i) {
		const char c = text[i];
		if (c == '\'' || c == '"')
			continue;
		if (c == '\\' && i + 1 < text.size()) {
			++i;
			if (text[i] != '\n')
				out.push_back(text[i]);
			continue;
		}
		out.push_back(c);
	}
}

[[nodiscard]] constexpr bool is_name_start(char c) noexcept {
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}
[[nodiscard]] constexpr bool is_name_char(char c) noexcept {
	return is_name_start(c) || (c >= '0' && c <= '9');
}

// `name=...`, `name+=...` or `name[sub]=...`, the shape an operand of
// `typeset` takes when it assigns.
[[nodiscard]] bool assigns(std::string_view text) noexcept {
	if (text.empty() || !is_name_start(text[0]))
		return false;
	size_t i = 1;
	while (i < text.size() && is_name_char(text[i]))
		++i;
	if (i < text.size() && text[i] == '[') {
		const size_t close = text.find(']', i);
		if (close == std::string_view::npos)
			return false;
		i = close + 1;
	}
	if (i < text.size() && text[i] == '+')
		++i;
	return i < text.size() && text[i] == '=';
}

// zsh's typeset family, parsed as reserved words: a command of one of these
// that assigns is printed with a blank after every operand (text.c's
// WC_TYPESET), so the line ends in one.
[[nodiscard]] bool typeset_family(std::string_view name) noexcept {
	return name == "typeset" || name == "local" || name == "export" || name == "readonly" ||
	       name == "declare" || name == "integer" || name == "float";
}

[[nodiscard]] uint32_t default_fd(token_kind op) noexcept {
	switch (op) {
		case token_kind::less: case token_kind::less_and: case token_kind::less_great:
		case token_kind::dless: case token_kind::dless_dash: case token_kind::tless:
			return 0;
		default:
			return 1;
	}
}

[[nodiscard]] const char* operator_text(token_kind op) noexcept {
	switch (op) {
		case token_kind::less: return "<";
		case token_kind::great: return ">";
		case token_kind::dgreat: return ">>";
		case token_kind::less_and: return "<&";
		case token_kind::great_and: return ">&";
		case token_kind::less_great: return "<>";
		case token_kind::clobber: return ">|";
		case token_kind::amp_great: return "&>";
		case token_kind::amp_dgreat: return "&>>";
		case token_kind::dgreat_clobber: return ">>|";
		case token_kind::amp_clobber: return "&>|";
		case token_kind::amp_dgreat_clobber: return "&>>|";
		case token_kind::tless: return "<<<";
		case token_kind::dless: return "<<";
		case token_kind::dless_dash: return "<<-";
		default: return "";
	}
}

class printer {
public:
	printer(tl::string& out, const tree& t, const deparse_options& o) noexcept
		: _out(out), _t(t), _o(o) {}

	void function(std::string_view name, node_index body) {
		_out.append(name);
		_out.append(" () {");
		++_indent;
		if (_o.undefined) {
			newline();
			_out.append("# undefined");
		}
		if (_o.traced) {
			newline();
			_out.append("# traced");
		}
		newline();
		const node_index redirected = function_body(body);
		--_indent;
		newline();
		_out.push_back('}');
		if (redirected != no_node)
			trailing_redirects(redirected);
		flush_here_docs();
		_out.push_back('\n');
	}

	// The body's list alone, each line `indent` levels in. A body whose braces
	// carry redirections keeps them, braces and all, since the list alone
	// would lose them.
	void body_only(node_index body, uint32_t indent) {
		const node& b = at(body);
		// A body with redirections is its brace group, which zsh prints from
		// the margin: `{`, the commands one level in, `} > file`.
		if (b.kind == node_kind::brace_group && redirect_wrapper(b) && indent > 0)
			--indent;
		_indent = indent;
		for (uint32_t i = 0; i < _indent; ++i)
			put_indent_unit();
		if (b.kind == node_kind::brace_group && !redirect_wrapper(b))
			list(child(b, 0));
		else
			item(body, true);
		if (_here_docs.size() != 0) {
			flush_here_docs();
		}
	}

	// One command of a list as it stands, braces and all.
	void command_only(node_index n) {
		item(n, true);
		flush_here_docs();
	}

private:
	struct pending_here_doc {
		uint32_t body;      // the here_doc record
		uint32_t delimiter; // its token
	};

	tl::string& _out;
	const tree& _t;
	const deparse_options& _o;
	uint32_t _indent = 0;
	tl::vector<pending_here_doc> _here_docs;

	bool _cut = false;

	// Whether the stack ends here (#485): a function defined at the top may be
	// printed from the bottom. The text then says so, once, as a comment.
	[[nodiscard]] bool no_room() {
		if (!stack_room::low()) [[likely]]
			return false;
		if (!_cut) {
			_cut = true;
			_out.append("# nested too deeply: no stack left\n");
		}
		return true;
	}

	[[nodiscard]] const node& at(node_index n) const noexcept { return _t[n]; }
	[[nodiscard]] node_index child(const node& n, uint32_t i) const noexcept {
		return _t.child_of(n, i);
	}
	[[nodiscard]] std::string_view token_text(uint32_t i) const noexcept {
		return _t.text_of_token(_t.token_at(i));
	}
	void word(uint32_t token) { put_word_text(_out, token_text(token)); }

	// A brace group the parser made to carry a compound command's trailing
	// redirections: its first child is that command, not a list.
	[[nodiscard]] bool redirect_wrapper(const node& n) const noexcept {
		return n.kind == node_kind::brace_group && n.children_count > 0 &&
		       at(child(n, 0)).kind != node_kind::compound_list;
	}

	// A function body: a brace group is the function's list; anything else is
	// a list of one command. Returns the redirect wrapper whose redirections
	// follow the closing brace, or no_node.
	node_index function_body(node_index body) {
		const node& b = at(body);
		if (redirect_wrapper(b) && at(child(b, 0)).kind == node_kind::brace_group &&
		    !redirect_wrapper(at(child(b, 0)))) {
			list(child(at(child(b, 0)), 0));
			return body;
		}
		if (b.kind == node_kind::brace_group && !redirect_wrapper(b)) {
			list(child(b, 0));
			return no_node;
		}
		item(body, true);
		return no_node;
	}

	// zsh's getjobtext: a blank after what cannot take a `;`.
	size_t _after_in = 0;  // where a `case x in` ends

	void line_break() {
		const std::string_view so_far = _out.view();
		const bool bare = so_far.ends_with('{') || so_far.ends_with('(') || so_far.ends_with('&') ||
		                  so_far.ends_with('|') || so_far.ends_with(";;") || so_far.size() == _after_in;
		_out.append(bare ? " " : "; ");
	}

	void newline() {
		if (_o.one_line) {
			line_break();
			return;
		}
		flush_here_docs();
		_out.push_back('\n');
		for (uint32_t i = 0; i < _indent; ++i)
			put_indent_unit();
	}

	void put_indent_unit() {
		if (_o.indent_spaces == 0)
			_out.push_back('\t');
		else
			for (uint32_t k = 0; k < _o.indent_spaces; ++k)
				_out.push_back(' ');
	}

	void flush_here_docs() {
		if (_here_docs.size() == 0 || _o.one_line)
			return;
		for (size_t i = 0; i < _here_docs.size(); ++i) {
			const here_doc_body& b = _t.here_doc_at(_here_docs[i].body);
			std::string_view text = _t.here_doc_text(_here_docs[i].body);
			_out.push_back('\n');
			// zsh stores the body with `<<-`'s tabs already stripped.
			// An expanding body's line continuations are joined too, so the
			// tab after one is mid-line and stays (A04redirect:141).
			const bool strip = b.strip_tabs;
			bool line_start = true;
			bool escaped = false;
			for (size_t k = 0; k < text.size(); ++k) {
				const char c = text[k];
				if (line_start && strip && c == '\t')
					continue;
				if (b.expand && c == '\\' && !escaped && k + 1 < text.size() &&
				    text[k + 1] == '\n') {
					++k;
					line_start = false;
					continue;
				}
				line_start = c == '\n';
				escaped = c == '\\' && !escaped;
				_out.push_back(c);
			}
			if (!text.empty() && text.back() != '\n')
				_out.push_back('\n');
			put_unquoted(_out, token_text(_here_docs[i].delimiter));
		}
		_here_docs.clear();
	}

	// A body in a construct's own body position: a compound_list, a brace group
	// standing in for one (zsh's `if c { ... }`, `for x (a) { ... }`), or one
	// command (a short form).
	void body(node_index n) {
		const node& b = at(n);
		if (b.kind == node_kind::compound_list || b.kind == node_kind::program) {
			list(n);
		} else if (b.kind == node_kind::brace_group && !redirect_wrapper(b)) {
			list(child(b, 0));
		} else {
			item(n, true);
		}
	}

	void list(node_index n) {
		const node& l = at(n);
		bool first = true;
		for (uint32_t i = 0; i < l.children_count; ++i) {
			const node_index c = child(l, i);
			if (at(c).kind == node_kind::error)
				continue;
			if (!first)
				newline();
			first = false;
			item(c, i + 1 == l.children_count);
		}
	}

	// One and-or list, possibly asynchronous.
	void item(node_index n, bool last) {
		(void)last;
		const node& self = at(n);
		if (self.kind == node_kind::async_list) {
			if (self.children_count > 0)
				and_or(child(self, 0));
			// zsh prints `&!` as `&|`.
			_out.append((self.aux & kAsyncDisown) != 0 ? " &|" : " &");
			return;
		}
		and_or(n);
	}

	void and_or(node_index n) {
		const node& self = at(n);
		if (self.kind != node_kind::and_or) {
			pipeline(n);
			return;
		}
		// Up the left spine in a loop, as run_and_or does: the list's length is
		// no nesting, and no limit bounds it.
		tl::vector<node_index> spine;
		while (at(n).kind == node_kind::and_or) {
			spine.push_back(n);
			n = child(at(n), 0);
		}
		pipeline(n);
		for (size_t i = spine.size(); i-- > 0;) {
			const node& list = at(spine[i]);
			_out.append(_t.token_at(list.aux).kind == token_kind::and_if ? " && " : " || ");
			pipeline(child(list, 1));
		}
	}

	void pipeline(node_index n) {
		const node& self = at(n);
		if (self.kind == node_kind::negation) {
			_out.push_back('!');
			if (self.children_count > 0) {
				const node& inner = at(child(self, 0));
				if (inner.kind == node_kind::simple_command && inner.children_count == 0)
					return;
				_out.push_back(' ');
				pipeline(child(self, 0));
			}
			return;
		}
		if (self.kind == node_kind::timed_pipeline) {
			_out.append("time");
			if ((self.aux & kTimePosix) != 0)
				_out.append(" -p");
			if (self.children_count > 0) {
				_out.push_back(' ');
				pipeline(child(self, 0));
			}
			return;
		}
		if (self.kind == node_kind::coproc) {
			_out.append("coproc ");
			if (self.aux != kCoprocUnnamed) {
				word(self.aux);
				_out.push_back(' ');
			}
			if (self.children_count > 0)
				pipeline(child(self, 0));
			return;
		}
		if (self.kind != node_kind::pipeline) {
			command(n);
			return;
		}
		bool first = true;
		for (uint32_t i = 0; i < self.children_count; ++i) {
			const node_index c = child(self, i);
			if (at(c).kind == node_kind::error)
				continue;
			if (!first)
				_out.append(" | ");
			first = false;
			command(c);
		}
	}

	void command(node_index n) {
		if (no_room()) [[unlikely]]
			return;
		const node& self = at(n);
		switch (self.kind) {
			case node_kind::simple_command: simple(self); return;
			case node_kind::brace_group:
				if (redirect_wrapper(self)) {
					command(child(self, 0));
					trailing_redirects(n);
				} else {
					brace(self);
				}
				return;
			case node_kind::subshell: subshell(self); return;
			case node_kind::if_clause: if_clause(self); return;
			case node_kind::while_loop: loop(self, "while "); return;
			case node_kind::until_loop: loop(self, "until "); return;
			case node_kind::for_loop: for_loop(self); return;
			case node_kind::for_arith: for_arith(self); return;
			case node_kind::repeat_loop: repeat(self); return;
			case node_kind::case_clause: case_clause(self); return;
			case node_kind::try_always: try_always(self); return;
			case node_kind::conditional: conditional(self); return;
			case node_kind::arith_command: word(self.first_token); return;
			case node_kind::function_definition: definition(self); return;
			case node_kind::negation: case node_kind::pipeline:
			case node_kind::timed_pipeline: case node_kind::coproc: pipeline(n); return;
			case node_kind::and_or: and_or(n); return;
			case node_kind::async_list: item(n, true); return;
			case node_kind::compound_list: case node_kind::program: list(n); return;
			default: return;
		}
	}

	void trailing_redirects(node_index wrapper) {
		const node& w = at(wrapper);
		for (uint32_t i = 1; i < w.children_count; ++i)
			redirect(child(w, i));
	}

	void simple(const node& self) {
		bool wrote = false;
		// The words: assignments first (each with its blank), then the words.
		for (uint32_t i = 0; i < self.children_count; ++i) {
			const node& c = at(child(self, i));
			if (c.kind == node_kind::assignment ||
			    (c.kind == node_kind::extended_assignment && (c.aux & extended_operand) == 0)) {
				assignment(c);
				_out.push_back(' ');
				wrote = true;
			}
		}
		bool declaring = false;
		bool assigned = false;
		bool first_word = true;
		for (uint32_t i = 0; i < self.children_count; ++i) {
			const node& c = at(child(self, i));
			if (c.kind == node_kind::word) {
				if (!first_word)
					_out.push_back(' ');
				const std::string_view text = token_text(c.first_token);
				if (first_word)
					declaring = typeset_family(text);
				else if (declaring && assigns(text))
					assigned = true;
				first_word = false;
				put_word_text(_out, text);
			} else if (c.kind == node_kind::extended_assignment &&
			           (c.aux & extended_operand) != 0) {
				if (!first_word)
					_out.push_back(' ');
				first_word = false;
				assigned = assigned || declaring;
				assignment(c);
			}
		}
		if (assigned)
			_out.push_back(' ');
		(void)wrote;
		for (uint32_t i = 0; i < self.children_count; ++i)
			redirect(child(self, i));
	}

	void assignment(const node& c) {
		word(c.first_token);
		if (c.kind != node_kind::extended_assignment || (c.aux & extended_list) == 0)
			return;
		_out.push_back('(');
		bool first = true;
		for (uint32_t k = 0; k < c.children_count; ++k) {
			const node& w = at(child(c, k));
			if (w.kind != node_kind::word)
				continue;
			if (!first)
				_out.push_back(' ');
			first = false;
			word(w.first_token);
		}
		_out.push_back(')');
	}

	// A redirection, with the blank before it.
	void redirect(node_index n) {
		const node& r = at(n);
		if (r.kind != node_kind::redirect && r.kind != node_kind::here_doc)
			return;
		uint32_t op_token = r.first_token;
		if (is_io_prefix(_t.token_at(op_token).kind))
			++op_token;
		const token_kind op = _t.token_at(op_token).kind;
		// `|&`'s own `2>&1`, which zsh prints so.
		if (op == token_kind::pipe_amp) {
			_out.append(" 2>&1");
			return;
		}
		uint32_t fd = 0xFFFFFFFFu;
		if (r.kind == node_kind::here_doc)
			fd = _t.here_doc_at(r.aux).fd;
		else
			fd = r.aux;
		_out.push_back(' ');
		if (fd == kVariableFd) [[unlikely]]
			_out.append(_t.text_of_token(_t.token_at(r.first_token)));
		else if (fd != 0xFFFFFFFFu && fd != default_fd(op)) {
			char digits[12];
			int len = 0;
			uint32_t v = fd;
			do {
				digits[len++] = static_cast<char>('0' + v % 10);
				v /= 10;
			} while (v != 0);
			while (len > 0)
				_out.push_back(digits[--len]);
		}
		if (r.kind == node_kind::here_doc) {
			_out.append("<<");
			word(r.last_token);
			_here_docs.push_back({r.aux, r.last_token});
			return;
		}
		_out.append(operator_text(op));
		if (op != token_kind::less_and && op != token_kind::great_and)
			_out.push_back(' ');
		word(r.last_token);
	}

	void brace(const node& self) {
		_out.push_back('{');
		++_indent;
		newline();
		if (self.children_count > 0)
			list(child(self, 0));
		--_indent;
		newline();
		_out.push_back('}');
	}

	void subshell(const node& self) {
		_out.push_back('(');
		++_indent;
		newline();
		if (self.children_count > 0)
			list(child(self, 0));
		--_indent;
		newline();
		_out.push_back(')');
	}

	// The test of an if or a loop: its continuation lines one level in.
	void condition(node_index n) {
		++_indent;
		body(n);
		--_indent;
	}

	void indented_body(node_index n) {
		++_indent;
		newline();
		body(n);
		--_indent;
		newline();
	}

	void if_clause(const node& self) {
		const uint32_t pairs = self.aux;
		for (uint32_t p = 0; p < pairs; ++p) {
			if (2 * p + 1 >= self.children_count)
				break;
			_out.append(p == 0 ? "if " : "elif ");
			condition(child(self, 2 * p));
			newline();
			_out.append("then");
			indented_body(child(self, 2 * p + 1));
		}
		if (self.children_count > 2 * pairs) {
			_out.append("else");
			indented_body(child(self, 2 * pairs));
		}
		_out.append("fi");
	}

	void do_group(node_index n) {
		newline();
		_out.append("do");
		indented_body(n);
		_out.append("done");
	}

	void loop(const node& self, const char* keyword) {
		_out.append(keyword);
		if (self.children_count > 0)
			condition(child(self, 0));
		if (self.children_count > 1)
			do_group(child(self, 1));
	}

	void for_loop(const node& self) {
		const uint32_t name = self.aux & for_name_mask;
		const bool select = (self.aux & for_select) != 0;
		_out.append(select ? "select " : "for ");
		const uint32_t last_name = (self.aux & for_several_names) != 0 ? last_plain_name(name) : name;
		for (uint32_t i = name; i <= last_name; ++i) {
			if (i != name)
				_out.push_back(' ');
			word(i);
		}
		if ((self.aux & for_has_in) != 0) {
			_out.append(" in");
			bool any = false;
			for (uint32_t i = 0; i + 1 < self.children_count; ++i) {
				const node& w = at(child(self, i));
				if (w.kind != node_kind::word)
					continue;
				_out.push_back(' ');
				word(w.first_token);
				any = true;
			}
			if (!any)
				_out.push_back(' ');
		}
		if (self.children_count == 0)
			return;
		const node_index b = child(self, self.children_count - 1);
		if (select) {
			// zsh's text.c prints a select's body at the loop's own level.
			newline();
			_out.append("do");
			newline();
			body(b);
			newline();
			_out.append("done");
			return;
		}
		do_group(b);
	}

	// Names after the first one of `for k v in`, up to the `in` or the `(`.
	[[nodiscard]] uint32_t last_plain_name(uint32_t first) const noexcept {
		uint32_t last = first;
		for (uint32_t i = first + 1; i < _t.token_count(); ++i) {
			const token& w = _t.token_at(i);
			if (w.kind != token_kind::word || (w.flags & flag_keyword) != 0)
				break;
			const std::string_view text = token_text(i);
			if (text == "in" || text == "do" || text == "{")
				break;
			last = i;
		}
		return last;
	}

	// `for ((init; test; step))`: the three expressions as zsh stores them,
	// each with its leading blanks dropped and its trailing ones kept, joined
	// by `; `.
	void for_arith(const node& self) {
		const std::string_view text = token_text(self.first_token + 1);
		std::string_view inner = text;
		if (inner.size() >= 4 && inner.substr(0, 2) == "((" && inner.substr(inner.size() - 2) == "))")
			inner = inner.substr(2, inner.size() - 4);
		_out.append("for ((");
		int depth = 0;
		size_t start = 0;
		uint32_t part = 0;
		for (size_t i = 0; i <= inner.size(); ++i) {
			const char c = i < inner.size() ? inner[i] : ';';
			if (c == '(')
				++depth;
			else if (c == ')')
				--depth;
			if (c != ';' || depth > 0)
				continue;
			if (i == inner.size() && part > 2)
				break;
			std::string_view piece = inner.substr(start, i - start);
			while (!piece.empty() && (piece.front() == ' ' || piece.front() == '\t' ||
			                          piece.front() == '\n'))
				piece.remove_prefix(1);
			if (part > 0)
				_out.append("; ");
			_out.append(piece);
			++part;
			start = i + 1;
		}
		_out.append(")) do");
		if (self.children_count > 0)
			indented_body(child(self, 0));
		else
			newline();
		_out.append("done");
	}

	void repeat(const node& self) {
		_out.append("repeat ");
		if (self.children_count > 0)
			word(at(child(self, 0)).first_token);
		if (self.children_count > 1)
			do_group(child(self, 1));
	}

	void case_clause(const node& self) {
		_out.append("case ");
		if (self.children_count > 0)
			word(at(child(self, 0)).first_token);
		_out.append(" in");
		_after_in = _out.size();
		++_indent;
		for (uint32_t i = 1; i < self.children_count; ++i) {
			const node& it = at(child(self, i));
			if (it.kind != node_kind::case_item)
				continue;
			newline();
			const uint32_t patterns = it.aux & kCasePatternMask;
			_out.push_back('(');
			for (uint32_t p = 0; p < patterns && p < it.children_count; ++p) {
				if (p > 0)
					_out.append(" | ");
				word(at(child(it, p)).first_token);
			}
			_out.append(") ");
			++_indent;
			if (it.children_count > patterns)
				list(child(it, it.children_count - 1));
			--_indent;
			_out.append((it.aux & kCaseFallsThrough) != 0 ? " ;&"
			            : (it.aux & kCaseTestsOn) == 0    ? " ;;"
			            : _t.token_at(it.last_token + 1).kind == token_kind::dsemi ? " ;;&"
			                                                                       : " ;|");
		}
		--_indent;
		newline();
		_out.append("esac");
	}

	void try_always(const node& self) {
		if (self.children_count > 0)
			brace(at(child(self, 0)));
		_out.append(" always ");
		if (self.children_count > 1)
			brace(at(child(self, 1)));
	}

	void definition(const node& self) {
		if ((self.aux & kFunctionAnonymous) != 0) [[unlikely]] {
			_out.append("() {");
			++_indent;
			newline();
			node_index redirected = no_node;
			if (self.children_count > 0)
				redirected = function_body(child(self, 0));
			--_indent;
			newline();
			_out.push_back('}');
			if (redirected != no_node)
				trailing_redirects(redirected);
			if (self.children_count > 1) {
				_out.push_back(' ');
				simple(at(child(self, 1)));
			}
			return;
		}
		const uint32_t first = self.aux & kFunctionNameMask;
		const uint32_t last = (self.aux & kFunctionSeveralNames) != 0 ? last_plain_name(first) : first;
		for (uint32_t i = first; i <= last; ++i) {
			if (i != first)
				_out.push_back(' ');
			word(i);
		}
		_out.append(" () {");
		++_indent;
		newline();
		node_index redirected = no_node;
		if (self.children_count > 0)
			redirected = function_body(child(self, 0));
		--_indent;
		newline();
		_out.push_back('}');
		if (redirected != no_node)
			trailing_redirects(redirected);
	}

	// --- `[[ ... ]]` ------------------------------------------------------------

	void conditional(const node& self) {
		_out.append("[[ ");
		if (self.children_count > 0)
			cond(child(self, 0));
		_out.append(" ]]");
	}

	void cond(node_index n) {
		if (no_room()) [[unlikely]]
			return;
		const node& self = at(n);
		switch (self.kind) {
			case node_kind::cond_unary: {
				if (self.children_count == 0) {
					word(self.first_token);
					return;
				}
				const uint32_t operand = at(child(self, 0)).first_token;
				if (operand < self.first_token) {  // a module's `a -regex-match b`
					word(operand);
					_out.push_back(' ');
					word(self.first_token);
					_out.push_back(' ');
					word(at(child(self, 1)).first_token);
					return;
				}
				if (operand == self.first_token)
					_out.append("-n");
				else
					word(self.first_token);
				_out.push_back(' ');
				word(operand);
				for (uint32_t i = 1; i < self.children_count; ++i) {
					_out.push_back(' ');
					word(at(child(self, i)).first_token);
				}
				return;
			}
			case node_kind::cond_binary: {
				const uint32_t left = at(child(self, 0)).first_token;
				word(left);
				_out.push_back(' ');
				word(left + 1);
				_out.push_back(' ');
				if (self.children_count > 1)
					word(at(child(self, 1)).first_token);
				return;
			}
			case node_kind::cond_not: {
				_out.append("! ");
				if (self.children_count == 0)
					return;
				const node_kind inner = at(child(self, 0)).kind;
				const bool parens = inner == node_kind::cond_and || inner == node_kind::cond_or ||
				                    inner == node_kind::cond_not;
				if (parens)
					_out.append("( ");
				cond(child(self, 0));
				if (parens)
					_out.append(" )");
				return;
			}
			case node_kind::cond_and:
			case node_kind::cond_or: {
				const node_kind other =
					self.kind == node_kind::cond_and ? node_kind::cond_or : node_kind::cond_and;
				for (uint32_t i = 0; i < self.children_count; ++i) {
					if (i > 0)
						_out.append(self.kind == node_kind::cond_and ? " && " : " || ");
					const bool parens = at(child(self, i)).kind == other;
					if (parens)
						_out.append("( ");
					cond(child(self, i));
					if (parens)
						_out.append(" )");
				}
				return;
			}
			default:
				return;
		}
	}
};

} // namespace

void deparse_function(tl::string& out, std::string_view name, const tree& t, node_index body,
                      const deparse_options& options) {
	printer p{out, t, options};
	p.function(name, body);
}

void deparse_command(tl::string& out, const tree& t, node_index command) {
	const deparse_options options{};
	printer p{out, t, options};
	p.command_only(command);
}

void deparse_job(tl::string& out, const tree& t, node_index command) {
	const deparse_options options{.one_line = true};
	printer p{out, t, options};
	p.command_only(command);
}

void deparse_body(tl::string& out, const tree& t, node_index body, uint32_t indent) {
	const deparse_options options{};
	printer p{out, t, options};
	p.body_only(body, indent);
}

} // namespace lesh::syntax
