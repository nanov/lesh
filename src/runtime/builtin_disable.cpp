// zsh's `disable` and `enable` (#347): builtins, or with -a, -s, -f and -r
// aliases, suffix aliases, functions and reserved words, off without being
// forgotten. A disabled alias or function moves out of its table, so a lookup
// pays nothing.

#include "leshtl/small_string.h"
#include "leshtl/vector.h"
#include "runtime/builtins.h"
#include "runtime/diagnostic.h"
#include "runtime/output_sink.h"
#include "runtime/pattern.h"
#include "runtime/shell_state.h"
#include "syntax/deparse.h"

#include <cstring>
#include <algorithm>
#include <string_view>

namespace lesh::runtime {

struct disabled_tables {
	struct alias {
		tl::small_string name;
		tl::string value;
		bool global;
	};
	struct function {
		tl::small_string name;
		shell_state::function_definition definition;
	};
	tl::vector<alias> aliases;
	tl::vector<alias> suffixes;
	tl::vector<function> functions;
	tl::vector<std::string_view> words;  // of kWords
	LESH_TL_CLASS_HEAP
};

namespace {

constexpr builtin_result kFailed{1, control_flow::normal, 1, failure_kind::operational};

// zsh's reserved words, sorted.
constexpr std::string_view kWords[] = {
	"!", "[[", "case", "coproc", "declare", "do", "done", "elif", "else", "end", "esac",
	"export", "fi", "float", "for", "foreach", "function", "if", "integer", "local",
	"nocorrect", "readonly", "repeat", "select", "then", "time", "typeset", "until",
	"while", "{", "}"};

// zsh's builtins that lesh has not. Disabling one is what a .zshrc asks for
// (`disable r`), and the command it hid is found already.
constexpr std::string_view kNotHere[] = {
	"compadd", "comparguments", "compcall", "compctl", "compdescribe",
	"compfiles", "compgroups", "compquote", "compset", "comptags", "comptry", "compvalues",
	"echotc", "log", "noglob", "sched", "suspend"};

template <class Row>
[[nodiscard]] Row* find_row(tl::vector<Row>& rows, std::string_view name) {
	for (Row& row : rows)
		if (row.name.view() == name)
			return &row;
	return nullptr;
}

template <class Row>
void sort_rows(tl::vector<Row>& rows) {
	std::sort(rows.begin(), rows.end(),
	          [](const Row& a, const Row& b) { return a.name.view() < b.name.view(); });
}

} // namespace

void shell_state::drop_disabled(disabled_tables* tables) noexcept { delete tables; }

bool shell_state::reserved_word_disabled(std::string_view word) const noexcept {
	if (_disabled == nullptr)
		return false;
	return std::find(_disabled->words.begin(), _disabled->words.end(), word) !=
	       _disabled->words.end();
}

// One name off or back on. False where the table has no such name.
bool shell_state::set_disabled(char table, std::string_view name, bool off) {
	if (_disabled == nullptr)
		_disabled = new disabled_tables;
	disabled_tables& d = *_disabled;
	switch (table) {
		case 'a':
		case 's': {
			auto& rows = table == 'a' ? d.aliases : d.suffixes;
			std::string_view value;
			const bool live =
				table == 'a' ? find_alias(name, value) : find_suffix_alias(name, value);
			auto* const held = find_row(rows, name);
			if (off) {
				if (!live)
					return held != nullptr;
				if (held != nullptr)
					rows.erase(held);
				rows.push_back({tl::small_string{name}, tl::string{value}, alias_is_global(name)});
				if (table == 'a')
					unset_alias(name);
				else
					unset_suffix_alias(name);
				return true;
			}
			if (held == nullptr)
				return live;
			// Defined again meanwhile: the newer one stands, as it does in zsh.
			if (!live && table == 'a') {
				set_alias(name, held->value.view());
				set_alias_global(name, held->global);
			} else if (!live) {
				set_suffix_alias(name, held->value.view());
			}
			rows.erase(held);
			return true;
		}
		case 'f': {
			function_definition* const live = _functions.find(name);
			auto* const held = find_row(d.functions, name);
			if (off) {
				if (live == nullptr)
					return held != nullptr;
				if (held != nullptr) {
					drop_function(held->definition);
					d.functions.erase(held);
				}
				d.functions.push_back({tl::small_string{name}, *live});
				unset_function(name);
				return true;
			}
			if (held == nullptr)
				return live != nullptr;
			if (live == nullptr) {
				note_function_write(name);
				(void)_functions.try_emplace(name, std::move(held->definition));
				_hook_functions |= hook_bit(name);
				_function_listing.fresh = false;
			} else {
				drop_function(held->definition);
			}
			d.functions.erase(held);
			return true;
		}
		case 'r': {
			const auto* const word = std::find(std::begin(kWords), std::end(kWords), name);
			if (word == std::end(kWords))
				return false;
			auto* const held = std::find(d.words.begin(), d.words.end(), name);
			if (off && held == d.words.end())
				d.words.push_back(*word);
			else if (!off && held != d.words.end())
				d.words.erase(held);
			_rare_grammar = static_cast<uint16_t>(
				d.words.empty() ? _rare_grammar & ~words_disabled : _rare_grammar | words_disabled);
			return true;
		}
		default: break;
	}
	for (size_t row = 0; row < kBuiltinRegistry.size(); ++row) {
		if (kBuiltinRegistry[row].name != name)
			continue;
		disable_builtin(row, off);
		return true;
	}
	return std::binary_search(std::begin(kNotHere), std::end(kNotHere), name);
}

// The names of one table, sorted: those that are on, or those that are off.
tl::vector<tl::small_string> shell_state::names_disabled(char table, bool off) const {
	tl::vector<tl::small_string> names;
	const disabled_tables* const d = _disabled;
	switch (table) {
		case 'a':
		case 's':
			if (!off) {
				for (const alias_row& row :
				     aliases(table == 'a' ? alias_kind::command : alias_kind::suffix))
					names.emplace_back(row.name);
			} else if (d != nullptr) {
				for (const auto& row : table == 'a' ? d->aliases : d->suffixes)
					names.push_back(row.name);
			}
			break;
		case 'f':
			if (!off) {
				for (const std::string_view name : function_names())
					names.emplace_back(name);
			} else if (d != nullptr) {
				for (const auto& row : d->functions)
					names.push_back(row.name);
			}
			break;
		case 'r':
			for (const std::string_view word : kWords)
				if (reserved_word_disabled(word) == off)
					names.emplace_back(word);
			break;
		default:
			for (size_t row = 0; row < kBuiltinRegistry.size(); ++row)
				if (builtin_disabled(row) == off)
					names.emplace_back(kBuiltinRegistry[row].name);
			break;
	}
	std::sort(names.begin(), names.end(), [](const tl::small_string& a, const tl::small_string& b) {
		return a.view() < b.view();
	});
	return names;
}

void shell_state::each_disabled(
	char table, tl::function_ref<void(std::string_view, std::string_view)> fn) const {
	if (_disabled == nullptr)
		return;
	switch (table) {
		case 'a':
		case 'g':
			for (const auto& row : _disabled->aliases)
				if (row.global == (table == 'g'))
					fn(row.name.view(), row.value.view());
			break;
		case 's':
			for (const auto& row : _disabled->suffixes)
				fn(row.name.view(), row.value.view());
			break;
		case 'f':
			for (const auto& row : _disabled->functions) {
				tl::string text;
				syntax::deparse_body(text, *row.definition.tree, row.definition.body,
				                     (row.definition.flags & function_undefined) != 0 ? 0 : 1);
				fn(row.name.view(), text.view());
			}
			break;
		case 'F':
			for (const auto& row : _disabled->functions)
				fn(row.name.view(), function_file(row.definition));
			break;
		default: break;
	}
}

void shell_state::write_disabled(output_sink& out, char table, bool off) {
	for (const tl::small_string& name : names_disabled(table, off)) {
		if (table == 'f') {
			const function_definition* def = _functions.find(name.view());
			if (off)
				def = &find_row(_disabled->functions, name.view())->definition;
			tl::string text;
			syntax::deparse_options o;
			o.undefined = (def->flags & function_undefined) != 0;
			o.traced = (def->flags & (function_traced | function_traced_local)) != 0;
			syntax::deparse_function(text, name.view(), *def->tree, def->body, o);
			out.put(text.view());
			continue;
		}
		if (table == 'a' || table == 's') {
			std::string_view value;
			if (off)
				value = find_row(table == 'a' ? _disabled->aliases : _disabled->suffixes, name.view())
				            ->value.view();
			else if (table == 'a')
				(void)find_alias(name.view(), value);
			else
				(void)find_suffix_alias(name.view(), value);
			put_zsh_quoted(out, name.view());
			out.put('=');
			put_zsh_quoted(out, value);
		} else {
			out.put(name.view());
		}
		out.put('\n');
	}
}

namespace {

// `disable -p` and `enable -p`: a pattern character off, or back on.
builtin_result disable_patterns(shell_state& state, std::string_view who, char** names) {
	uint16_t off = zsh_opt::patterns_off;
	const bool disables = who == "disable";
	if (*names == nullptr) {
		output_sink out{state.captured_output()};
		const char* before = "";
		for (size_t row = 0; row < std::size(zsh_opt::kPatternNames); ++row)
			if ((off >> row & 1u) == (disables ? 1u : 0u)) {
				out.put(before);
				out.put('\'');
				out.put(zsh_opt::kPatternNames[row]);
				out.put('\'');
				before = " ";
			}
		if (*before != '\0')
			out.put('\n');
		return {0};
	}
	for (; *names != nullptr; ++names) {
		const auto* const row =
			std::find_if(std::begin(zsh_opt::kPatternNames), std::end(zsh_opt::kPatternNames),
		                 [&](const char* name) { return std::strcmp(name, *names) == 0; });
		if (row == std::end(zsh_opt::kPatternNames)) {
			state.set_patterns_off(off);
			report_zsh(who, "invalid pattern: %s", *names);
			return {1, control_flow::exit_shell, 1, failure_kind::aborts};
		}
		const auto bit = static_cast<uint16_t>(1u << (row - std::begin(zsh_opt::kPatternNames)));
		off = static_cast<uint16_t>(disables ? off | bit : off & ~bit);
	}
	state.set_patterns_off(off);
	return {0};
}

} // namespace

builtin_result builtin_disable(shell_state& state, char** argv) {
	const std::string_view who{argv[0]};
	const bool off = who == "disable";
	char table = 'b';
	bool match = false;
	char** at = argv + 1;
	for (; *at != nullptr && (*at)[0] == '-' && (*at)[1] != '\0'; ++at) {
		const std::string_view word{*at};
		if (word == "--") {
			++at;
			break;
		}
		for (const char c : word.substr(1)) {
			if (c == 'm') {
				match = true;
			} else if (c == 'a' || c == 'f' || c == 'r' || c == 's') {
				table = c;
			} else if (c == 'p') {
				table = c;
			} else {
				report_zsh(who, "bad option: -%c", c);
				return kFailed;
			}
		}
	}
	if (table == 'p')
		return disable_patterns(state, who, at);
	if (*at == nullptr) {
		output_sink out{state.captured_output()};
		state.write_disabled(out, table, off);
		return {0};
	}
	int status = 0;
	if (match) {
		status = 1;
		const tl::vector<tl::small_string> names = state.names_disabled(table, !off);
		for (; *at != nullptr; ++at)
			for (const tl::small_string& name : names)
				if (state.name_matches(*at, name.view())) {
					(void)state.set_disabled(table, name.view(), off);
					status = 0;
				}
	} else {
		for (; *at != nullptr; ++at)
			if (!state.set_disabled(table, *at, off)) {
				report_zsh(who, "no such hash table element: %s", *at);
				status = 1;
			}
	}
	return status == 0 ? builtin_result{0} : kFailed;
}

} // namespace lesh::runtime
