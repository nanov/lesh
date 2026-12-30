#pragma once

#include "runtime/abbreviations.h"
#include "runtime/abi.h"
#include "runtime/builtin_context.h"
#include "substrate/unwind_canary.h"
#include "runtime/command_hash.h"
#include "runtime/cooperation.h"
#include "runtime/expander.h"
#include "runtime/name_filter.h"
#include "runtime/script_host.h"
#include "runtime/shopt.h"
#include "runtime/signals.h"
#include "runtime/zsh_options.h"
#include "runtime/zsh_tables.h"
#include "syntax/owned_subtree.h"
#include "syntax/parser.h"
#include "syntax/source_map.h"
#include "leshtl/argument_stack.h"
#include "leshtl/insertion_map.h"
#include "leshtl/name_table.h"
#include "leshtl/small_string.h"
#include "leshtl/stable_bytes.h"
#include "leshtl/string.h"
#include "leshtl/vector.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <utility>

struct termios;

namespace lesh::runtime {

// Shell state: variables, scopes, options, and $?. See issue #12.
//
// OWNERSHIP IS EXPLICIT, per ADR-0007. Every allocation has an owner that
// releases it before main returns, so the leak gate's expected result is exactly
// zero with no suppression file. Legacy got this wrong in a way worth recording:
// SimpleParsingState strdup()s its input and never frees it, alias ASTs point
// into that buffer, and freeing it produces a use-after-free. That is what
// implicit ownership costs. Here, values are owned by the map that holds them.

// POSIX distinguishes special builtins from regular ones, and the distinction is
// not cosmetic: a failure in a special builtin exits a non-interactive shell,
// and its variable assignments persist after the command completes.
enum class builtin_kind {
	none,
	special,   // break : continue . eval exec exit export readonly return set shift times trap unset
	regular,   // cd echo false pwd true and the rest
};

// Defined in builtins.cpp, from the ONE registry that also carries the handlers.
// It used to be defined here, over two name lists of its own, and the two tables
// disagreed: `test` and `readonly` were classified with no handler anywhere, so
// the command search never reached PATH and `test 1 = 2` silently succeeded (#35).
[[nodiscard]] builtin_kind classify_builtin(std::string_view name) noexcept;
// The registry row of the first builtin only some presets have (builtins.cpp).
[[nodiscard]] uint8_t first_gated_builtin() noexcept;

// The names a variable write must do more than store (#327), visible so a test
// can pin the precheck to the lists it summarises (#326). Defined in
// shell_state.cpp.
namespace write_hooks {
// HISTSIZE and SAVEHIST: a write that is not a count is refused.
[[nodiscard]] bool is_count_variable(std::string_view name) noexcept;
// SAVEHIST and LESH_HISTDIR: a write bumps the history settings' generation.
[[nodiscard]] bool is_history_setting(std::string_view name) noexcept;
// WORDCHARS (#374): a write bumps the editor settings' generation.
[[nodiscard]] bool is_editor_setting(std::string_view name) noexcept;
// TERM, COLORTERM and NO_COLOR (#377): a write bumps the terminal settings'
// generation.
[[nodiscard]] bool is_terminal_setting(std::string_view name) noexcept;
// What the builtin context reads besides those three (#433): CLICOLOR,
// CLICOLOR_FORCE, LANG, LC_ALL, LC_CTYPE, HOME, PWD and SHLVL. A write bumps
// the context's generation, so the next builtin call refreshes it.
[[nodiscard]] bool is_context_setting(std::string_view name) noexcept;
// The UI's styling (#381 follow-up): every LESH_COLOR_<ROLE> and the four
// LESH_<SCOPE>_CHROME. A write bumps the UI settings' generation, so the line
// editor reads them again only when one of them moved.
[[nodiscard]] bool is_ui_setting(std::string_view name) noexcept;
// zsh's special ties (#367): PATH and path, FPATH and fpath, CDPATH and
// cdpath, MANPATH and manpath, MODULE_PATH and module_path, MAILPATH and
// mailpath. True for either side, with both names given back.
[[nodiscard]] bool special_tie(std::string_view name, std::string_view& scalar,
                               std::string_view& array) noexcept;
// zsh's prompt pairs: PS1 and PROMPT, PS2 and PROMPT2, PS3 and PROMPT3, PS4
// and PROMPT4, RPS1 and RPROMPT, RPS2 and RPROMPT2 - one parameter under two
// names. True for either name, with the other given back.
[[nodiscard]] bool prompt_partner(std::string_view name, std::string_view& partner) noexcept;
// The one test set_variable makes of every name: true for each name of
// editor_console::variable_named, is_count_variable, is_history_setting,
// is_editor_setting, is_terminal_setting, is_context_setting, special_tie, and OPTIND, PATH,
// FUNCNEST, pipestatus and PIPESTATUS (#421) - and for no other.
[[nodiscard]] bool has_write_hook(std::string_view name) noexcept;
} // namespace write_hooks

// Declared in runtime/builtins.h; only POINTED AT here, so shell_state can hold
// the `bind` seam (#134) without this header depending on the builtin table.
class binding_console;
class terminal_description;
struct terminal_capability;
// The prompt's, on the same terms (#157). Two consoles, one rule.
class prompt_console;
// And the editor's (#186): the line being edited, as `$BUFFER` and friends.
class editor_console;
// And the history's (#251): `leshper import`, which writes lesh's history file.
class history_console;
// #251's: see runtime/builtins.h.
class directory_console;
// #277's: `leshper lua check`, see runtime/builtins.h.
class lua_console;
// And the third thing installed on those terms (#165): one row of the extension
// builtin table leshnici hands the runtime at startup. Declared in
// runtime/builtins.h, where `builtin_result` is, and only NAMED here - the span
// below holds an incomplete type on purpose, so this header keeps knowing
// nothing about what a builtin returns.
struct extension_builtin;
struct builtin_descriptor;
struct disabled_tables;  // builtin_disable.cpp
struct bash_tables;      // bash_tables.h
class output_sink;

// bash's one-line text of a command, for $BASH_COMMAND.
void bash_command_text(lesh::tl::string& out, const syntax::tree& t, syntax::node_index n);

// Where a binding came from (#276); see shell_state::make_origin. At namespace
// scope so its member initializers are usable inside shell_state's definition.
struct binding_origin {
	uint32_t file = 0;  // 1-based index into the shell's interned file names; 0 is none
	uint32_t line = 0;
};

class shell_state final : public parameter_source,
                          public arithmetic_variables,
                          public parameter_assigner,
                          public syntax::alias_source {
public:
	shell_state();
	~shell_state() override;
	// Four roots each name one; this one settles which.
	LESH_TL_CLASS_HEAP

	shell_state(const shell_state&) = delete;
	shell_state& operator=(const shell_state&) = delete;

	// --- parameter_source -----------------------------------------------------

	[[nodiscard]] bool lookup(std::string_view name, std::string_view& value) const override;
	[[nodiscard]] std::string_view home_directory() const override;
	// zsh_directory_name, or what $zsh_directory_name_functions lists.
	[[nodiscard]] bool names_directories() const {
		return has_hook(hook_function::zsh_directory_name) && like_zsh();
	}
	[[nodiscard]] directory_base directory_base_of(std::string_view path,
	                                               std::string_view home) const override {
		const directory_base best =
			_zsh_tables == nullptr ? directory_base{home, {}} : named_base_of(path, home);
		return names_directories() ? base_by_function(path, best) : best;
	}
	[[nodiscard]] bool home_directory_of(std::string_view user,
	                                     std::string_view& out) const override;
	[[nodiscard]] bool stacked_directory(char sign, std::string_view digits,
	                                     std::string_view& out) const;
	[[nodiscard]] std::string_view ifs() const override;
	[[nodiscard]] std::string_view ifs_default() const noexcept;
	[[nodiscard]] int last_status_value() const override { return _last_status; }
	[[nodiscard]] int process_id_value() const override { return _pid; }
	void become_a_shell();
	// Whether `name` is one zsh shows and refuses to have written.
	[[nodiscard]] bool refuses_write(std::string_view name) const;
	[[nodiscard]] size_t positional_count() const override { return _positional.size(); }
	[[nodiscard]] bool positional_at(size_t index, std::string_view& out) const override;
	[[nodiscard]] std::string_view script_name_value() const override {
		return _argzero.data() != nullptr ? _argzero : std::string_view{_script_name};
	}
	[[nodiscard]] std::string_view option_flags() const override;

	// --- arithmetic_variables -------------------------------------------------

	[[nodiscard]] int64_t status_value() const noexcept override { return last_status(); }
	[[nodiscard]] int64_t get(std::string_view name) const override {
		bool ignored = false;
		return read_number(name, ignored);
	}
	[[nodiscard]] int64_t read_number(std::string_view name, bool& is_set) const override {
		std::string_view ignored;
		return read_value(name, is_set, ignored).as_integer();
	}
	[[nodiscard]] arith_value read_value(std::string_view name, bool& is_set,
	                                     std::string_view& expression) const override;
	[[nodiscard]] bool set_value(std::string_view name, arith_value& value) override;
	[[nodiscard]] int64_t read_integer(std::string_view name, bool& is_set,
	                                   bool& plain) const override;
	[[nodiscard]] integer_write write_integer(std::string_view name, int64_t value,
	                                          arith_undo& undo) override;
	void restore_integer(const arith_undo& undo) override;
	void keep_base(std::string_view name, int8_t literal, int8_t output) override;
	[[nodiscard]] bool set_shaped(std::string_view name, arith_value& value) override;
	[[nodiscard]] bool read_text(std::string_view name, std::string_view& text) const override {
		if (lookup(name, text))
			return true;
		// The start of an Array's elements, joined.
		parameter_value v;
		if (!lookup_value(name, v) || !v.is_array || v.elements.count == 0)
			return false;
		text = v.elements[0];
		if (text.empty() && v.elements.count > 1 && !_options.on(zsh_opt::opt::ksharrays))
			text = " ";
		return true;
	}

	[[nodiscard]] bool is_keyed(std::string_view name) const noexcept override {
		return is_hash(name);
	}
	[[nodiscard]] arith_value read_keyed(std::string_view name, std::string_view key,
	                                     std::string_view& expression) const override;
	[[nodiscard]] element_write set_keyed(std::string_view name, std::string_view key,
	                                      arith_value& value) override;
	[[nodiscard]] arith_value read_element(std::string_view name, int64_t index, bool& is_set,
	                                       std::string_view& expression) const override;
	[[nodiscard]] arith_value read_other_element(std::string_view name, const parameter_value& v,
	                                             int64_t i, std::string_view& expression) const;
	[[nodiscard]] element_write set_element_value(std::string_view name, int64_t index,
	                                              arith_value& value) override;
	[[nodiscard]] arith_modes arithmetic_mode() const noexcept override {
		return static_cast<arith_modes>(
			(_options.on(zsh_opt::opt::octalzeroes) ? arith_octal_zeroes : 0) |
			(_options.on(zsh_opt::opt::cprecedences) ? arith_c_precedences : 0) |
			(_options.on(zsh_opt::opt::basharrays) ? arith_bash : 0) |
			(_options.on(zsh_opt::opt::zsharithmetic) ? arith_zsh | _recorded_mode : 0));
	}
	bool set(std::string_view name, int64_t value) override;
	[[nodiscard]] bool defined(std::string_view name) const override {
		std::string_view ignored;
		return lookup(name, ignored);
	}

	// --- variables ------------------------------------------------------------

	// Copies the value in. The state owns it from here, which is what makes the
	// zero-leak gate reachable.
	//
	// Returns FALSE when the name is readonly, having written nothing. The result
	// is [[nodiscard]] because a refused assignment that the caller ignores is the
	// bug #35 is about: POSIX makes a variable assignment error fatal to a
	// non-interactive shell, so `readonly a=1; a=2; echo not reached` must print
	// nothing, and every writer has to decide what its own failure means. The
	// DIAGNOSTIC is the caller's too, because dash prefixes it with the builtin
	// that refused: `export: a: is read only` but a bare `a: is read only`.
	[[nodiscard]] bool set(std::string_view name, std::string_view value);
	[[nodiscard]] bool set_exported(std::string_view name, std::string_view value);

	// --- provenance and batches (#276) ----------------------------------------
	//
	// WHERE A BINDING CAME FROM. A write from Lua carries the file:line of the
	// statement that made it, and the entry keeps it for introspection (#277
	// lists them). A shell write leaves an entry's origin alone, so an origin
	// reads "the Lua statement that last wrote this". `file == 0` is no origin.
	//
	// The file name is interned once, so an entry carries eight bytes of
	// provenance and no allocation of its own.
	using origin = binding_origin;
	// Interns `file`. Allocates nothing when `file` is the name interned last,
	// which is every call but the first from one config file.
	[[nodiscard]] origin make_origin(std::string_view file, uint32_t line);
	// The file an origin names, or empty for none.
	[[nodiscard]] std::string_view origin_file(origin where) const noexcept;

	// THE BATCH SETTERS: the writes a batch verb (runtime/abi.h) makes, one per
	// entry, recording the entry's origin. Results as for the plain forms.
	//
	// SIZED ONCE PER BATCH. `still_to_come` is how many writes the batch has
	// left, this one included. The first write that CREATES a name reserves room
	// for all of them in one step, so a table form of N new names does not rehash
	// its way up - and a batch that only re-sets or removes names reserves
	// nothing, because nothing in it creates one.
	[[nodiscard]] bool set(std::string_view name, std::string_view value, origin where,
	                       size_t still_to_come);
	[[nodiscard]] bool set_exported(std::string_view name, std::string_view value, origin where,
	                                size_t still_to_come);

	// Room for `more` entries beyond the current count, in one step. A no-op
	// when the room is there already: it never shrinks, which a bare `reserve`
	// with a smaller count can.
	void reserve_variables(size_t more);
	void reserve_aliases(size_t more);

	// Origins, for introspection. `{}` for none, or for no such name.
	[[nodiscard]] origin variable_origin(std::string_view name) const;
	[[nodiscard]] origin alias_origin(std::string_view name) const;
	[[nodiscard]] origin option_origin(std::string_view name) const;

	bool assign_parameter(std::string_view name, std::string_view value) override;
	void assign_integer(std::string_view name, int64_t value) override;
	bool assign_array(std::string_view name,
	                  std::span<const std::string_view> elements) override;
	bool assign_key(std::string_view name, std::string_view key,
	                std::string_view value) override;
	bool assign_element(std::string_view name, int64_t first, int64_t last,
	                    std::string_view value) override;
	size_t describe_parameter(std::string_view name, char* out,
	                          size_t capacity) const override;
	bool assigned_value(std::string_view name, std::string_view& out) const override {
		return assigned_text(name, out);
	}
	[[nodiscard]] bool unset(std::string_view name);
	[[nodiscard]] bool is_exported(std::string_view name) const;
	// `lookup` for an exported variable, false for any other (#446): one table
	// lookup answers both questions, hit or miss.
	[[nodiscard]] bool lookup_exported(std::string_view name, std::string_view& value) const;

	// --- arrays (#283) ----------------------------------------------------------
	//
	// AN ARRAY IS A VARIABLE WHOSE VALUE IS A LIST. Its elements live packed in a
	// side table - one byte buffer, one table of end offsets - and the variable
	// holds a slot number in what was padding, so a scalar pays nothing for
	// arrays existing: see the static_assert beside `variable`.
	//
	// Every scalar reader - `lookup`, so PATH, IFS, HOME, arithmetic - sees an
	// Array as UNSET; `lookup_value` is the one reader that sees it. A scalar
	// write (`set`) over an Array makes the name a scalar again.
	//
	// Every writer below returns FALSE having written nothing when the write is
	// refused, and the refusal is worded by `report_readonly` like any other:
	// `f: is read only`, `f: array too large`, `f: assignment to invalid
	// subscript range`.
	static constexpr uint32_t kMaxArrayElements = 1u << 24;
	// The elements are copied in; the state owns them from here.
	[[nodiscard]] bool set_array(std::string_view name,
	                             std::span<const std::string_view> elements);
	// `f+=(...)`: an Array grows, a scalar becomes `(scalar, elements...)`, and
	// an unset name becomes a new Array.
	[[nodiscard]] bool append_array(std::string_view name,
	                                std::span<const std::string_view> elements);
	// ELEMENT WRITES (#283 step 4). An index is 1-based and a negative one counts
	// back from the end; one that lands at 0 or before the start is refused,
	// where zsh would prepend (the owner's decision, tests/spec_zsh/arrays.spec).
	// A write past the end fills the gap with empty elements. An unset name
	// becomes an Array.
	// A scalar's subscripts are its characters, as zsh's (`x[2]=Z`); under
	// basharrays it is refused.
	//
	// bash's Arrays have gaps instead (#349): under basharrays a write past the
	// end leaves the indices between unset, and a scalar written by subscript
	// becomes an Array with the text at index 0. A gapped Array another preset
	// meets keeps its gaps under single writes and has them filled with empty
	// elements by a list or a range.
	//
	// `f[i]=v`.
	[[nodiscard]] bool set_element(std::string_view name, int64_t index, std::string_view value);
	// `f[i]+=v`: text appended to the element, which is empty when absent.
	[[nodiscard]] bool append_element(std::string_view name, int64_t index,
	                                  std::string_view value);
	// One element of bash's list (#349): `[written]=v`, or a word for the index
	// after the last one set when `written` is null. `next` is that index.
	[[nodiscard]] bool put_listed(std::string_view name, const int64_t* written,
	                              std::string_view value, bool append, uint64_t& next);
	// `f[a,b]=(...)`, `f[i]=(...)` and `f[a,b]=v`: elements a..b replaced by
	// `with`. `a > b` inserts before `a`, so `f[2]=()` deletes the second.
	// A scalar's characters take one value, and no `list`.
	[[nodiscard]] bool splice(std::string_view name, int64_t first, int64_t last,
	                          std::span<const std::string_view> with, bool list = false);
	// The gaps of an Array filled with empty elements, for a writer that knows
	// none. False when that would be too large, and nothing has changed.
	[[nodiscard]] bool close_gaps(std::string_view name) {
		return lookup_indices(name).count == 0 || splice(name, 2, 1, {});
	}
	// `unset 'f[i]'`: the element becomes empty and the count stays, as in zsh.
	// An index outside the Array is no write at all, and succeeds.
	[[nodiscard]] bool clear_element(std::string_view name, int64_t index);
	// bash's `unset 'f[i]'`: the element goes and its index is left unset.
	[[nodiscard]] bool remove_element(std::string_view name, int64_t index);
	[[nodiscard]] bool is_array(std::string_view name) const;
	// The element count, or zero for a name that is not an Array.
	[[nodiscard]] size_t array_length(std::string_view name) const;
	// The 0-based index a subscript_index names in `name` (#349), counted back
	// from one past the highest index when negative; -1 before the start.
	[[nodiscard]] int64_t element_index(std::string_view name, int64_t subscript) const;
	// Whether the Array `name` has an element at the 0-based `index`.
	[[nodiscard]] bool has_element(std::string_view name, int64_t index) const;
	[[nodiscard]] bool lookup_value(std::string_view name, parameter_value& out) const override;
	// bash's `declare -i x` (#469): the name has its attributes and no value.
	void leave_unassigned(std::string_view name) {
		if (const auto it = _vars.find(name); it != nullptr)
			it->assigned = false;
	}
	// --- namerefs (#469), nameref.cpp ---------------------------------------------
	// The name `name` stands for when it is a nameref: the end of its chain. The
	// nameref itself when that is an element, none yet, or a circle.
	[[nodiscard]] std::string_view followed(std::string_view name) const;
	[[nodiscard]] std::string_view read_name(std::string_view name) const {
		return _vars.references() ? followed(name) : name;
	}
	// The text a nameref holds. False when `name` is none.
	[[nodiscard]] bool reference_target(std::string_view name,
	                                    std::string_view& target) const override;
	[[nodiscard]] bool is_reference(std::string_view name) const {
		std::string_view target;
		return reference_target(name, target);
	}
	// The end of the chain as an operand: a name, or `a[1]`. False for no nameref.
	[[nodiscard]] bool resolve_reference(std::string_view name, lesh::tl::string& out) const;
	// `declare -n name=target`; false when refused, with the reason reported.
	[[nodiscard]] bool set_reference(std::string_view name, std::string_view target);
	// `declare +n`: the target's name becomes the value.
	void clear_reference(std::string_view name);
	[[nodiscard]] bool unset_reference(std::string_view name);
	[[nodiscard]] bool reference_is_readonly(std::string_view name) const;
	void mark_reference(std::string_view name, bool readonly, bool exported);
	// A subscript that came as text, its quotes and expansions done.
	[[nodiscard]] lesh::tl::string subscript_text(std::string_view subscript) const;
	[[nodiscard]] bool find_subscript(std::string_view name, std::string_view text, int64_t& first,
	                                  int64_t& last, bool& range) {
		return _hook_runner != nullptr && _hook_runner->find_subscript(name, text, first, last, range);
	}
	[[nodiscard]] bool read_searched(std::string_view name, std::string_view subscript,
	                                 tl::string& found) override {
		return _hook_runner != nullptr && _hook_runner->read_searched(name, subscript, found);
	}
	[[nodiscard]] element_write set_searched(std::string_view name, std::string_view subscript,
	                                         arith_value& value) override;
	[[nodiscard]] bool attribute_letters(std::string_view name, tl::string& out) const override;
	void declaration_of(std::string_view name, tl::string& out) const override;
	void names_starting(std::string_view prefix, tl::string& names) const override;
	// `(%)` and `(%%)` (#370), through runtime/prompt_escapes.h.
	[[nodiscard]] bool expand_prompt(std::string_view text, bool full,
	                                 lesh::tl::string& out) const override;
	// lookup_value without listing a hash (#365): its `elements` are left
	// empty, since listing costs a pass over it the first time after a write.
	[[nodiscard]] bool peek_value(std::string_view name, parameter_value& out) const override;

	// --- every stage's status: $pipestatus and $PIPESTATUS (#421) ---------------
	//
	// RECORDED AS NUMBERS, READ AS AN ARRAY. The executor records after a
	// pipeline (one status per stage) and after whatever else the preset says
	// is a pipeline of one; a record is a count and a few ints, written in
	// place, with no allocation up to kInlineStatuses stages. The array a
	// reader sees is not in the variable table: lookup_value answers it on a
	// miss, as LINENO is answered, and turns the numbers into text only when
	// they differ from the last read's. Which commands record is a bit on the
	// node (syntax::node_flags); records_mask() is the preset's.
	//
	// zsh's `pipestatus` in the zsh, lesh, ksh and csh presets (it exists,
	// empty, from the start), bash's `PIPESTATUS` in the bash preset (unset
	// until the first record), and neither under sh: dash has none.
	//
	// A WRITE goes to a real entry, seeded from the record so `pipestatus[2]=7`
	// keeps the other elements; the entry answers until the next record drops
	// it. `unset` removes zsh's for good, as zsh does, and bash's until the
	// next record.
	enum class status_style : uint8_t { none, zsh, bash };
	[[nodiscard]] status_style statuses_style() const noexcept { return _status_style; }
	[[nodiscard]] uint8_t records_mask() const noexcept { return _records_mask; }
	[[nodiscard]] static status_style statuses_style_of(emulation e) noexcept {
		switch (e) {
			case emulation::sh: return status_style::none;
			case emulation::bash: return status_style::bash;
			default: return status_style::zsh;
		}
	}
	[[nodiscard]] static uint8_t records_mask_of(status_style style) noexcept {
		switch (style) {
			case status_style::zsh: return syntax::records_zsh;
			case status_style::bash: return syntax::records_bash;
			case status_style::none: break;
		}
		return 0;
	}
	static constexpr uint32_t kInlineStatuses = 8;
	void record_status(int status) noexcept {
		if (_status_shadowed) [[unlikely]]
			drop_status_shadow();
		_status_count = 1;
		_status_inline[0] = status;
	}
	void record_statuses(std::span<const int> statuses);
	// What a `$( )` run in the shell and a bash trap put back when they end:
	// neither changes the array its caller sees.
	struct status_snapshot {
		uint32_t count = 0;
		bool shadowed = false;
		int first[kInlineStatuses]{};
		lesh::tl::vector<int> more;
	};
	[[nodiscard]] status_snapshot save_statuses() const;
	void restore_statuses(const status_snapshot& saved);
	// zsh's warncreateglobal (#347): what a write that creates a variable is
	// told as, or nothing for a declaration and a command's prefix.
	enum class creation : uint8_t { scalar, array, numeric, quiet };
	class creation_hold : private unwind_canary::guard {
	public:
		creation_hold(shell_state& state, creation as) noexcept
			: _state(state), _saved(state._creates) {
			if (as != creation::scalar)
				state._creates = as;
		}
		~creation_hold() { _state._creates = _saved; }
		creation_hold(const creation_hold&) = delete;
		creation_hold& operator=(const creation_hold&) = delete;

	private:
		shell_state& _state;
		creation _saved;
	};
	class status_hold : private unwind_canary::guard {
	public:
		explicit status_hold(shell_state& state) : _state(state), _saved(state.save_statuses()) {}
		~status_hold() { _state.restore_statuses(_saved); }
		status_hold(const status_hold&) = delete;
		status_hold& operator=(const status_hold&) = delete;

	private:
		shell_state& _state;
		status_snapshot _saved;
	};

	// --- associative arrays (#365) ----------------------------------------------
	//
	// A HASH IS AN ARRAY WITH KEYS. It takes an Array slot like any Array, and
	// the slot points at its entries, a tl::insertion_map: so a scalar pays
	// nothing and an indexed Array pays one pointer test where a hash and it
	// part ways. Entries iterate in INSERTION ORDER (ADR-0022); zsh's order is
	// its hash order, which no script can rely on.
	//
	// Every reader of a whole Array - `lookup_value`, `variables()` - sees a
	// hash's VALUES as the elements, with its keys beside them. The listing is
	// built on the first whole read after a write and kept, so reading one key
	// never pays for it.
	//
	// The writers return false having written nothing, worded through
	// `report_readonly` as the Array writers are. `set_array` and
	// `append_array` on a hash take KEY VALUE pairs, zsh's `h=(k v ...)`.
	// One test of g_hashes_alive while no hash exists, so a script without
	// one pays no lookup for asking (`f[i]=v` asks before its subscript).
	[[nodiscard]] bool is_hash(std::string_view name) const {
		return (g_hashes_alive.load(std::memory_order_relaxed) != 0 && find_hash(name)) ||
		       computed_hash(name);
	}
	// zsh's `$functions` (zsh/parameter): a hash COMPUTED from the function
	// table, never stored. Its keys are the functions' names, a value is the
	// body as `functions` prints it, a tab before each line; writing a key
	// defines that function from the text, `unset 'functions[k]'` removes it.
	// Only while nothing else is called `functions`, and only in the zsh and
	// lesh presets - an sh or bash script may use the name for itself. The
	// first test is the name's length, so asking costs any other name one
	// compare.
	[[nodiscard]] bool functions_parameter(std::string_view name) const {
		return name.size() == 9 && name == "functions" && functions_parameter_live();
	}
	// zsh's `$options` (zsh/parameter), the same way: every option's name to
	// `on` or `off`, as `[[ -o ]]` reads it, computed at each read. Writing a
	// key sets that option.
	[[nodiscard]] bool options_parameter(std::string_view name) const {
		return name.size() == 7 && name == "options" && computed_parameter_live(name);
	}
	// The rest of zsh/parameter's a config asks about (zsh_parameters.cpp):
	// `$commands` ($PATH and what `hash` holds), `$aliases` and `$galiases`,
	// `$builtins`, `$parameters` (a name's type, as `(t)` says it) and
	// `$nameddirs`. One key is looked up, never found in a listing of all.
	enum class zsh_hash : uint8_t {
		functions, options, commands, aliases, galiases, saliases, builtins, parameters, nameddirs, modules,
		jobstates, jobtexts, jobdirs, history, function_files,
		// what `disable` put away
		dis_functions, dis_function_files, dis_aliases, dis_galiases, dis_saliases, dis_builtins,
		widgets, termcap,
		// from here on, only with their module loaded
		sysparams, terminfo, langinfo, none
	};
	// One test of length and first letter on every variable read; the names and
	// the emulation are asked out of line.
	[[nodiscard]] bool computed_hash(std::string_view name) const {
		return kZshHashNames.may_have(name) && computed_hash_named(name) != zsh_hash::none;
	}
	// The terminfo description of $TERM, for $terminfo and `echoti`: read from
	// its file at the first question, and again when $TERM names another.
	[[nodiscard]] const terminal_description& terminal() const;
	// One of its capabilities. `lines` and `cols` are $LINES and $COLUMNS where
	// those are set, as curses has them.
	[[nodiscard]] terminal_capability terminal_capability_named(std::string_view name) const;
	// `typeset -A name`: `name` becomes an empty hash, whatever it was. A
	// hash stays as it is. Refused for a readonly or tied name.
	// `declared` marks a hash this call makes as bash's declared-but-unset
	// (`declare -A h`), which `declare -p` prints without a value.
	[[nodiscard]] bool make_hash(std::string_view name, bool declared = false);
	[[nodiscard]] bool hash_declared_only(std::string_view name) const;
	// `h[key]=value`, and with `append` `h[key]+=value`.
	[[nodiscard]] bool set_key(std::string_view name, std::string_view key, std::string_view value,
	                           bool append = false);
	// `unset 'h[key]'`. A missing key is no write, and succeeds.
	[[nodiscard]] bool unset_key(std::string_view name, std::string_view key);
	[[nodiscard]] bool lookup_key(std::string_view name, std::string_view key,
	                              std::string_view& out) const override;
	[[nodiscard]] bool names_hash(std::string_view name) const override {
		return find_hash(name) || computed_hash(name);
	}
	[[nodiscard]] bool lookup_keys(std::string_view name, const array_view& values,
	                               array_view& out) const override;
	[[nodiscard]] array_indices lookup_indices(std::string_view name) const override;

	// A NAME'S WHOLE VALUE, put aside and put back - what an assignment that
	// prefixes a command needs (`f=x cmd` must not destroy an Array `f`).
	struct saved_value {
		lesh::tl::small_string name;
		bool was_set = false;
		bool was_array = false;
		bool was_hash = false;  // `bytes` and `ends` hold key, value, key, value...
		bool exported = false;
		bool unexport = false;  // the command exported it, and it was not
		bool readonly = false;
		uint8_t attrs = 0;
		lesh::tl::small_string value;
		lesh::tl::vector<char> bytes;
		lesh::tl::vector<uint32_t> ends;
		lesh::tl::vector<int64_t> indices;  // a gapped Array's (#349)
	};
	// `typeset -F SECONDS`: how many decimals it answers with, or -1.
	void set_seconds_digits(int digits) noexcept {
		_computed.seconds_digits = static_cast<int8_t>(digits);
		_numbers |= numbers_apart;
	}
	// Whether the table holds the name at all, with or without a value.
	[[nodiscard]] bool has_entry(std::string_view name) const { return _vars.find(name) != nullptr; }
	[[nodiscard]] bool is_computed(std::string_view name) const {
		std::string_view ignored;
		return _vars.find(name) == nullptr && lookup_computed(name, ignored);
	}
	// What it answers while nothing has assigned it.
	[[nodiscard]] bool computed_value(std::string_view name, std::string_view& value) const {
		return lookup_computed(name, value);
	}
	[[nodiscard]] saved_value save_value(std::string_view name) const;
	// Puts it back. A refusal - the command made the name readonly - is the
	// correct outcome and nobody is told: a readonly variable stays readonly.
	void restore_value(saved_value&& saved);
	// `x+=v` on a scalar or an unset name: text appended, or - on a `typeset
	// -i` integer - the value added, as zsh does. One table lookup for the
	// common case. False when refused, worded as `set`'s refusals are.
	[[nodiscard]] bool append_scalar(std::string_view name, std::string_view value);

	// --- function scope and attributes (#285) ----------------------------------
	//
	// DYNAMIC SCOPE, zsh's. The table always holds the INNERMOST binding of every
	// name, so a read is the one hash lookup it always was and nothing on the
	// lookup or assignment path knows scopes exist. `local x` inside a function
	// moves the binding it hides - value, flags, attributes and Array slot, no
	// byte copied - onto an undo list, and leaving the function puts every
	// hidden binding of that call back. The undo list is per call, so a return
	// costs what that call declared and never a scan of the table.
	//
	// Restoring re-runs the hooks a write runs (PATH, OPTIND, FUNCNEST, the
	// history settings), so `local PATH=...` cannot leave the command hash
	// pointing into the function's PATH after it returns. IFS needs no hook:
	// every reader asks the table.
	//
	// The level of a binding - which call made it, 0 for a global - is not
	// stored on the variable: it is where on the undo list the name was hidden,
	// which only the declaration builtins and their listings ever ask.
	void enter_function_scope() {
		_scope_marks.push_back(static_cast<uint32_t>(_shadowed.size()));
		if (_privates != 0) [[unlikely]]
			set_privates_aside();
	}
	// The same for code that is no function: it sees the caller's privates.
	void enter_code_scope() { _scope_marks.push_back(static_cast<uint32_t>(_shadowed.size())); }
	// zsh's `private` (zsh/param/private): the running call's `name` is hidden
	// from what it calls. A call changes places with each private binding of
	// its caller and the one that hid, and its return changes them back, so
	// only a call made while one is there does any work. No layer is open then
	// (needs_own_process): its records would name the wrong binding.
	void mark_private(std::string_view name);
	[[nodiscard]] bool shows_privates() const noexcept { return _privates != 0; }
	// A name `private` refuses without -h: one the shell reads or keeps.
	[[nodiscard]] bool special_parameter(std::string_view name) const;

	// bash's TEMPORARY BINDINGS (#469): `v=x f`, `v=x eval ...`. Each is a
	// binding of its own on the undo list, as a `local`'s is, exported and with
	// no attributes of the one it hides; `unset v` takes it away and shows that
	// one again. begin/end enclose the command, and the bindings of a function's
	// prefix become its locals: `scope_takes_prefix` moves the running call's
	// mark below them.
	// `declares`: the command is a builtin that may keep them (keep_temporary).
	void begin_prefix(bool declares = false) noexcept {
		++_prefix_level;
		_declaring_prefix = declares ? _prefix_level : 0;
	}
	// `keep_locals`: a binding the command made a local stays one, as
	// `v=x local v` leaves it.
	void end_prefix(bool keep_locals = false) noexcept;
	// False when refused: a readonly name, or a value the name does not take.
	[[nodiscard]] bool make_temporary(std::string_view name, std::string_view value);
	// `v=x export v`, and readonly and declare with -x or -r: the binding the
	// command's own prefix made is the one it hid, from here on. Says nothing
	// of a binding any other prefix made.
	void keep_temporary(std::string_view name);
	void scope_takes_prefix() noexcept;
	[[nodiscard]] bool is_temporary(std::string_view name) const noexcept;
	// bash's `unset`: a name's innermost binding goes when a caller made it or
	// it is temporary, and what it hid is back. A local of the running call
	// stays local, unset. False for a readonly name.
	bool unset_binding(std::string_view name);
	// Whether `name`'s innermost binding was made outside the open layer, so
	// that taking it away is no write the layer saves.
	[[nodiscard]] bool bound_outside_layer(std::string_view name) const noexcept;
	// Also where zsh's LOCAL_OPTIONS and LOCAL_TRAPS take effect (#286): a call
	// that changed an option and returns with localoptions on gets the options
	// it was entered with back, and a trap it set under localtraps is put back.
	// `restore_options` puts them back whatever localoptions says, which is
	// what leaving a sticky emulation does.
	// True when the return had something to put back - options or traps - so
	// the caller asks take_function_exit_trap only then.
	bool leave_function_scope(bool restore_options = false) noexcept;
	void localize_set_options();
	// How many function calls deep the shell is, zsh's `locallevel`.
	[[nodiscard]] uint32_t scope_level() const noexcept {
		return static_cast<uint32_t>(_scope_marks.size());
	}
	// The level that made `name`'s current binding: the call whose `local` hid
	// the one before it, or 0 for a global.
	[[nodiscard]] uint32_t binding_level(std::string_view name) const noexcept;
	// The names local to the running call, sorted: those unset since too.
	[[nodiscard]] lesh::tl::vector<std::string_view> local_names() const;
	// A NEW BINDING for `name` in the running call, the old one hidden. Set and
	// empty, unexported, without attributes - what zsh's `local x` makes, even
	// over a readonly global. When `name` is already local to this call, the
	// binding is left as it is and false comes back; true when one was made.
	// At level 0 there is no call to scope it to and nothing is hidden.
	bool make_local(std::string_view name, bool hide = false);
	// The local `name` just made begins with the value and the attributes of the
	// binding it hides, as bash's `local -I`. False when that one had no value.
	[[gnu::cold]] bool inherit_hidden(std::string_view name);
	// Whether the binding make_local has just hidden was exported.
	[[nodiscard]] bool hid_exported(std::string_view name) const noexcept {
		return !_shadowed.empty() && _shadowed.back().saved.exported &&
		       _shadowed.back().existed && name_of(_shadowed.back()) == name;
	}

	// --- the layer: a subshell in this process (#331 phase 2) --------------------
	//
	// WHAT A FORKED CHILD GIVES A `( )` FOR FREE, WITHOUT THE FORK: ksh93's
	// virtual subshell, on lesh's own undo list. `enter_layer` pushes a mark;
	// from then on the FIRST write of each piece of state in the layer saves a
	// COPY of it, and `leave_layer` puts every copy back, newest first, so the
	// state is what it was at the mark whatever the body did. A layer that
	// writes nothing costs a mark and a few words copied, and no heap once the
	// stacks are warm.
	//
	// VARIABLES go on #285's undo list itself, beside `local`'s records and
	// told apart by a flag: a `local` MOVES the binding it hides, because the
	// call gets a fresh one, while a layer COPIES, because the old value stays
	// visible until something overwrites it. Every write reaches `_vars`
	// through `variable_table`, whose non-const lookups save first when a layer
	// is open - set, unset, element and key writes, attribute-only changes,
	// export and readonly marks, `make_local` itself and the tie partners they
	// rewrite - so no write path can forget. Whether a name is saved already is
	// one lookup in `_layer_stamps`, not ksh's scan of the list.
	//
	// THE REST is saved the same lazy way, each on its first write: functions
	// and aliases per name (`unset -f f` in a layer must not run the old `f`
	// afterwards, and a redefinition must not leak out: att/ast#73), the
	// positional parameters of the frame the layer opened in, the umask, the
	// working directory (a descriptor held from the first `cd` and fchdir'd
	// back, ksh's way), the directory stack, the command hash, the user ties
	// and the trap table. Options are a few words and are copied on entry, as
	// ksh does. Restoring re-runs every write hook (PATH, OPTIND, FUNCNEST, the
	// history and editor settings), so no cache outlives the value it was
	// derived from.
	//
	// The subshell's own changes are made as TABLE state at entry: the traps
	// reset as a fork's would (`reset_handlers_in_table`: no sigaction, pending
	// signals stay the process's), no trap entry status, `in_subshell()`, and
	// no terminal. The executor's half - the layer-lifetime
	// descriptors `exec` saves and the boundary that contains an `exit` - is
	// tree_walking_executor::run_in_layer.
	//
	// Phase 3 calls it for a `$( )` whose body needs no process
	// (tree_walking_executor::capture_in_layer). A layer level is at least an
	// `eval`'s frames, so 64 levels stay under 2 MB of the execution fiber's 8
	// even under ASan. Past the cap `enter_layer` refuses and the caller forks,
	// the accepted fallback.
	static constexpr uint32_t kMaxLayerDepth = 64;
	// False at the cap, having entered nothing.
	[[nodiscard]] bool enter_layer();
	// Whether enter_layer would open one more.
	[[nodiscard]] bool room_for_a_layer() const noexcept { return _layers.size() < kMaxLayerDepth; }
	enum class layer_exit : uint8_t {
		restored,
		// The working directory could not be put back: the caller must not let
		// the shell go on in the wrong directory (ksh93u+m NEWS L3747).
		cwd_lost,
	};
	[[nodiscard]] layer_exit leave_layer() noexcept;
	[[nodiscard]] uint32_t layer_depth() const noexcept { return _vars.layers(); }

	// STATE THE LAYER CANNOT TAKE BACK. A path that changes something outside
	// this object - Lua's own state, a C module's, the process's resource
	// limits, a real signal's disposition - says so here BEFORE it acts.
	//
	// THE LAZY FORK (#331 phase 4). Inside a layer a `$( )` opened, the shell
	// forks right there (hook_runner::fork_out_of_layer): the child becomes
	// the subshell the layer stood for and goes on to act, and the parent
	// abandons the body. True comes back in that parent, and the caller must
	// then do nothing - return at once, and leave the action undone. False
	// everywhere else: no layer, the child, or a layer nobody can fork out of
	// (run_in_layer's), where the innermost layer remembers the first reason
	// and the action runs, unscoped.
	enum class unscoped : uint8_t {
		none,
		extension,    // an extension builtin ran: Lua's state, or a C module's
		lua,          // the Lua config was reloaded
		hook,         // a C hook was added, removed or run
		signal_trap,  // a trap set on a real signal: the PID and delivery must be real
		rlimit,       // `ulimit` set a limit, which may not be raised back
		exec_command, // `exec cmd` replaces the process, not the layer
		cwd,          // no descriptor on the working directory to come back to
		process,      // a command, pipeline or job needs a process, and fd 1
		output,       // a builtin or a redirection writes or asks about fd 1 itself
	};
	[[nodiscard]] bool note_unscoped(unscoped why) {
		if (layer_depth() != 0) [[unlikely]]
			return leave_layer_for(why);
		return false;
	}
	// note_unscoped's layer half, out of line.
	[[gnu::cold, gnu::noinline]] bool leave_layer_for(unscoped why);
	// THE CHILD OF A LAZY FORK, or any child forked inside a layer: the state
	// it holds IS the subshell's now, so every layer's records are dropped
	// without being put back, the held working-directory descriptors closed,
	// and the kernel's signal dispositions made what the trap table says - a
	// layer changed the table only. Nothing when no layer is open.
	void forget_layers() noexcept;
	// forget_layers, plus what enter_subshell does that a layer did not do
	// already: cooperate with nobody, close the parent's private descriptors.
	void become_layer_child() noexcept;
	// The first reason the innermost layer was given, none when it was given
	// none or there is no layer.
	[[nodiscard]] unscoped layer_must_fork() const noexcept;
	// THE SIGNALS A SUBSHELL WOULD ANSWER DIFFERENTLY FROM THIS PROCESS (#331
	// phase 5, #434), as signal_state::reset_by_subshell gives them: a trap
	// with an action on a real signal, and the interactive defaults. A command
	// spawned from a layer has this process as its parent, so it could signal
	// it (`kill -s TERM $PPID`) where a forked body's command signalled a
	// subshell; spawn_in_layer and pipeline_in_layer hold these in a
	// spawn_signal_window for its lifetime. Inside a layer the table has been
	// reset while the kernel still holds the outermost layer's handlers, so
	// the answer is the one recorded when that layer opened: O(1). Outside,
	// a scan of the table.
	[[nodiscard]] uint64_t signals_a_subshell_resets() const noexcept {
		return _layers.empty() ? _signals.reset_by_subshell() : _layers.back().subshell_signals;
	}
	// Whether this process runs a trap for SIGCHLD: the shell's, a layer's
	// reset table aside.
	[[nodiscard]] bool traps_sigchld() const noexcept {
		return _layers.empty() ? _signals.disposition_of(SIGCHLD) == disposition::handler
		                       : ((_layers.back().subshell_signals >> SIGCHLD) & 1) != 0;
	}
	// bash's and dash's CHLD trap hears of every child, and so of every subshell:
	// under one, none is a layer or a builtin of this process (#531).
	[[nodiscard]] bool counts_subshells() const noexcept { return traps_sigchld() && !like_zsh(); }
	// What the window cannot act out (signal_state::needs_a_subshell): the
	// command keeps the lazy fork's real subshell.
	[[nodiscard]] bool signals_need_a_subshell() const noexcept {
		return _layers.empty() ? _signals.needs_a_subshell()
		                       : (_layers.back().subshell_signals & signal_state::kNeedsASubshell) != 0;
	}

	// The first-write hooks of the state that has no table of its own; the
	// writers call them before they write. Each costs one test with no layer.
	void note_umask_change() {
		if (layer_depth() != 0) [[unlikely]]
			save_umask();
	}
	// `cd`, `pushd`, `popd`, before the chdir. True as note_unscoped's is:
	// the layer could not hold the directory and this is the abandoned parent.
	[[nodiscard]] bool note_cwd_change([[maybe_unused]] std::string_view to) {
		if (layer_depth() != 0) [[unlikely]] {
#if defined(__linux__)
			// These lead to the process that asks. A child the body forks later
			// would stand in this one's /proc entry, with this one's fd 1.
			if (to.starts_with("/proc/self") || to.starts_with("/proc/thread-self") ||
			    to.starts_with("/dev/fd"))
				return leave_layer_for(unscoped::cwd);
#endif
			return save_cwd();
		}
		return false;
	}
	// `hash` with an operand or -r.
	void note_command_hash_write() {
		if (layer_depth() != 0) [[unlikely]]
			save_command_hash();
	}

	// zsh's `typeset` attributes. Bits in a byte the variable had as padding,
	// so a variable without one pays one byte test on a write and nothing on a
	// read: a value is STORED as readers see it (case-converted, justified,
	// evaluated) and the text as assigned is kept beside it, for `typeset -p`
	// and for an attribute that is later taken away.
	enum attribute : uint8_t {
		attr_integer = 1u << 0,  // -i: every assignment is evaluated arithmetically
		attr_lower = 1u << 1,    // -l
		attr_upper = 1u << 2,    // -u
		attr_left = 1u << 3,     // -L: left-justified to the width
		attr_right = 1u << 4,    // -R: right-justified to the width
		attr_zero = 1u << 5,     // -Z: right-justified, zero-filled
		attr_unique = 1u << 6,   // -U: an Array keeps the first of equal elements
		// One side of a `typeset -T` pair (#367). zsh's own ties - PATH and
		// path, and the rest of kSpecialTies - are known by NAME and never
		// carry it; see tie_of.
		attr_tied = 1u << 7,
	};
	// The attributes that change how a scalar's value reads.
	static constexpr uint8_t kValueAttributes =
		attr_integer | attr_lower | attr_upper | attr_left | attr_right | attr_zero;
	// The bits that send a scalar write off the plain store: the same one
	// byte test a write already paid for the value attributes.
	static constexpr uint8_t kSlowWriteAttributes = kValueAttributes | attr_tied;
	[[nodiscard]] uint8_t attributes(std::string_view name) const noexcept;
	// zsh's `typeset -H`, `-t` and `-h`, which no expansion asks: a value a
	// listing leaves out, a tag, and a function's own variable that has
	// nothing of the special one it hides (`local -h path`).
	enum : uint8_t { hide_value = 1, tagged = 2, hidden = 4, is_private = 8 };
	[[nodiscard]] uint8_t display_flags(std::string_view name) const noexcept;
	void change_display_flags(std::string_view name, uint8_t on, uint8_t off);
	// The width -L, -R or -Z justify to; 0 when none was given.
	[[nodiscard]] uint32_t attribute_width(std::string_view name) const noexcept;
	// Turns `on` on and `off` off, and re-derives the value from the text as
	// assigned. `width` replaces the justification width when non-zero. An
	// Array takes only -U. False when the name is readonly. `replaced`: a value
	// follows, and one made a number does not evaluate its old text.
	[[nodiscard]] bool change_attributes(std::string_view name, uint8_t on, uint8_t off,
	                                     uint32_t width, bool replaced = false);
	// FLOATING POINT: `typeset -E` and `-F` are attr_integer - "every
	// assignment is evaluated arithmetically" - with a float form kept beside
	// it: `kind` 'e' or 'f', 0 for an integer, and the precision, 0 for zsh's
	// ten. Set before change_attributes, which derives the value in that form.
	// The variable keeps the double and shows it in the form (#494): arithmetic
	// reads the double, everything else the text.
	// `base`, from `-i N`, is the integer's output base; 0 keeps the one it has.
	void set_numeric_format(std::string_view name, char kind, uint8_t precision,
	                        int8_t base = 0);
	// An integer's output base (attribute_extra::base).
	[[nodiscard]] int8_t numeric_base(std::string_view name) const noexcept;
	// The form, 0 for an integer or a variable that is not numeric.
	[[nodiscard]] char numeric_kind(std::string_view name) const noexcept;
	// A float's precision, `typeset -F N`; 0 is zsh's ten.
	[[nodiscard]] uint8_t numeric_precision(std::string_view name) const noexcept;
	// The longest double in any form: DBL_MAX has 309 digits, and 99 decimals.
	static constexpr size_t kFloatTextMax = 416;
	// The double a float keeps; false for a variable that is not one.
	[[nodiscard]] bool float_value(std::string_view name, double& out) const noexcept;
	// The value as ASSIGNED, before the attributes made it what readers see:
	// what `typeset -p` prints. The plain value when there are none, and the
	// shown one for a float (see float_value).
	[[nodiscard]] bool assigned_text(std::string_view name, std::string_view& out) const;
	// Whether `name` is local to some running call.
	[[nodiscard]] bool is_local(std::string_view name) const noexcept {
		return binding_level(name) != 0;
	}


	// --- tied parameters (#367) -------------------------------------------------
	//
	// A SCALAR AND AN ARRAY THAT ARE ONE VALUE: `PATH` and `path`, or a pair
	// `typeset -T VAR var [sep]` made. BOTH SIDES ARE STORED, each as readers
	// see it, so a read of either - PATH on every command search above all -
	// is the one hash lookup it always was. The work is on the write: a write
	// to either side rewrites the other, the scalar the array's elements
	// joined by the separator, the array the scalar split at it.
	//
	// zsh's SPECIAL ties, kSpecialTies, are known by name and are on for the
	// presets zsh has them in (zsh, csh, and lesh's); `untie_specials` turns
	// them off once, at startup, for sh, ksh and bash, where the scalar is a
	// plain variable and the array an ordinary name, as in `zsh --emulate sh`.
	// A special pair is tied whatever happens to it: unset, it comes back
	// tied with its next write; local, both sides are local together.
	//
	// A USER tie is a pair of bindings, each marked attr_tied: unsetting
	// either side unsets both and the tie is gone, and a `local` of one side
	// is a plain variable that hides it, as in zsh. A write to the other side
	// meanwhile reaches only the visible binding; the hidden one is brought
	// up to date when the call returns.
	//
	// EXPORT FOLLOWS THE SCALAR: only the scalar is ever in the environment,
	// and `export path` changes nothing a child sees. -U is per side, as in
	// zsh: it uniquifies the writes made THROUGH that side.
	struct tie_view {
		std::string_view scalar;
		std::string_view array;
		char separator = ':';
		bool special = false;
	};
	// The tie `name`'s visible binding is a side of, if any.
	[[nodiscard]] bool tie_of(std::string_view name, tie_view& out) const;
	enum class tie_refusal : uint8_t {
		none,
		special,       // a special parameter tied to anything but its partner
		itself,        // `typeset -T A A`
		array_tied,    // the scalar is the array side of another tie
		separator,     // a special pair's separator is ':'
		readonly,      // a new separator would write both sides
		scalar_tied,   // the scalar is already tied to another array
	};
	// `typeset -T scalar array sep`, on the bindings visible now (the builtin
	// makes them local first inside a function). The scalar keeps a value it
	// has and the array is that value split; an unset scalar makes both
	// empty. Tying a pair that is already tied only updates the separator.
	// An array tied to another scalar is taken from it, the old scalar unset,
	// as zsh does.
	[[nodiscard]] tie_refusal tie(std::string_view scalar, std::string_view array, char separator);
	// The sh, ksh and bash presets, from main before anything runs.
	void untie_specials() noexcept;
	[[nodiscard]] bool specials_tied() const noexcept { return _special_ties; }

	// AN ARRAY OPERAND of a declaration builtin (#285): `local f=(a b)`,
	// `typeset f[2]=x`, `typeset f[2,3]=(y)`. The executor expands it while it
	// builds argv - argv[index] holds the bare name - and the builtin assigns
	// it in its turn among the other operands, which is what lets `local
	// f=() f[2]=x` make the local first. Owned here rather than viewed, so no
	// arena's lifetime is in question; only a command that has one pays.
	struct declaration_operand {
		size_t index = 0;
		// argv[index] itself, the string and not its text: how a builtin tells
		// its own command's operands from any other's.
		const char* text = nullptr;
		bool subscripted = false;
		bool append = false;     // `+=( ... )`
		bool range = false;      // `[a,b]`
		bool list = false;       // `=( ... )`
		int64_t first = 0;
		int64_t last = 0;
		lesh::tl::vector<lesh::tl::string> values;  // the list's fields, or the one value
		// A hash's (#365): `h[key]=v` on a name that held a hash when the
		// operand expanded, and `([k]=v ...)`, whose `values` are then key,
		// value, key, value...
		bool hash_key = false;
		bool keyed = false;
		lesh::tl::string key;
		// A list mixing `[i]=v` with plain words, `(a [3]=c d)`: `values` are
		// pairs as for `keyed`, and `plain` says which pairs are a plain word
		// (an empty key, the word as the value: 1) and which bash's `[i]+=v`
		// (2). Only an Array takes it.
		bool mixed = false;
		lesh::tl::vector<uint8_t> plain;
	};
	[[nodiscard]] lesh::tl::vector<declaration_operand>& declaration_operands() noexcept {
		return _declaration_operands;
	}

	// A VALUE MAY HOLD A NUL, as in zsh (#471), and an argv is C strings. So the
	// words of the running command that hold one are noted here with their
	// length: build_argv notes them, `operand_scope` drops them, and a builtin
	// whose operand is text reads it through argument(). An external command
	// gets the word up to the NUL, as it does from zsh.
	[[nodiscard]] std::string_view argument(const char* word) const noexcept {
		if (_nul_words.empty()) [[likely]]
			return std::string_view{word};
		return nul_argument(word);
	}
	[[nodiscard]] bool has_nul_words() const noexcept { return !_nul_words.empty(); }
	[[nodiscard]] std::string_view nul_argument(const char* word) const noexcept;
	void note_nul_word(std::string_view word);
	// A command is over: its operands and its words with a NUL go. While such a
	// word waits, declaration_operands() holds one entry with no text, so the
	// one test of it is all a command pays for both.
	[[gnu::cold]] void drop_operands(std::span<char* const> argv) noexcept;

	// --- the working directory, logical and physical --------------------------
	//
	// THE SHELL REMEMBERS WHERE IT WENT (#334), as zsh, bash and dash do: the name
	// `cd` moved to, in no variable. `pwd`, `dirs`, OLDPWD, the prompt and the base
	// a relative `cd` is joined onto are all this name, so they cannot disagree and
	// `cd /` asks nothing of a directory whose server is gone. $PWD is the copy a
	// script may assign, make readonly or unset, and none of that moves the shell
	// (#51). A directory renamed under the shell keeps the name it was entered by.

	// The remembered name; empty when no name was ever known.
	[[nodiscard]] std::string_view working_directory() const noexcept {
		return _working_directory;
	}
	// The same, or getcwd's answer while there is none.
	[[nodiscard]] lesh::tl::string logical_working_directory() const;
	// `cd` moved here. $PWD is the caller's to write.
	void set_working_directory(std::string_view path) { _working_directory.assign(path); }
	// POSIX 2.5.3, once at startup and the only time the disk is asked: an
	// inherited $PWD is kept when it names the current directory, and is getcwd's
	// answer otherwise.
	void find_working_directory();

	// Whether `path` is absolute, has no component that is dot or dot-dot, and
	// names the directory the process is in: by DEVICE AND INODE, not text, since
	// `/tmp` and `/private/tmp` are one directory.
	[[nodiscard]] static bool names_current_directory(std::string_view path);

	// getcwd, as a string. Empty when the kernel cannot say - a directory that has
	// been removed under the shell, which is a state `pwd -P` and `cd -e` both have
	// to report rather than paper over.
	[[nodiscard]] static lesh::tl::string physical_working_directory();

	// zsh's directory stack (#347): the entries BELOW the top, which is always
	// the working directory itself, nearest first. `pushd`, `popd` and `dirs`
	// are its only writers and readers; a cold path, so a vector of strings.
	// The writable one is a write as far as a layer knows (#331): it saves the
	// stack first.
	[[nodiscard]] lesh::tl::vector<lesh::tl::string>& directory_stack() {
		if (layer_depth() != 0) [[unlikely]]
			save_directory_stack();
		return _dir_stack;
	}
	[[nodiscard]] const lesh::tl::vector<lesh::tl::string>& directory_stack() const noexcept {
		return _dir_stack;
	}

	// --- marking a name: export and readonly ----------------------------------
	//
	// ONE RULE, because POSIX asks both builtins the same question and answers it
	// the same way: an attribute belongs to the NAME, so marking a name neither
	// requires nor creates a value. `export x` marks it "whether or not it is set";
	// a readonly variable cannot be assigned to or unset, set or not.
	//
	// Both flags therefore live ON THE VARIABLE, beside an `assigned` bit, rather
	// than in a set of names off to the side. An entry that is marked but not
	// assigned is ABSENT to every reader - `${x-unset}` says unset, `set -u` errors,
	// the environment block skips it - and the mark is still there to catch the
	// value when an assignment finally arrives.
	//
	// They were split once and drifted (#71): `readonly x` recorded the flag while
	// `export x` fabricated an assignment of the empty string, so `${x-unset}` and
	// `${x:-empty}` stopped being distinguishable after a bare `export x`, a child
	// saw `x=` where dash exports nothing, and `export -p` listed a variable that
	// did not exist - a listing POSIX requires to be re-inputtable, which is the
	// defect #40 and #38 both hit. Sharing the mechanism is what stops that
	// recurring; #24 chose it for readonly and export now uses it too.
	//
	// Marking is NOT an assignment, which is also why neither routes through set():
	// `export x` on a readonly x is a command dash allows and POSIX permits, and
	// set() would refuse it.

	void mark_exported(std::string_view name);
	// `typeset +x` (#285): the flag taken away, the value kept.
	void unmark_exported(std::string_view name);
	void mark_readonly(std::string_view name);
	// zsh's `typeset +r` (#285): the name is writable again.
	void unmark_readonly(std::string_view name);
	// Whether the line editor, and not the table, answers for `name`.
	[[nodiscard]] bool answered_by_editor(std::string_view name) const noexcept;
	[[nodiscard]] bool is_readonly(std::string_view name) const;

	// The one wording for a refused write. `who` is the builtin that refused, or
	// empty for a plain assignment; dash prints `export: a: is read only` for the
	// first and `a: is read only` for the second, and one function means the six
	// call sites cannot word it six ways.
	//
	// Under zshdiagnostics the wording is zsh's, `(eval):3: read-only variable: r`,
	// for every `who`: zsh names no builtin in it (#285 follow-up).
	static void report_readonly(std::string_view who, std::string_view name);
	// Refuses a write past the memory limit (#493), for report_readonly to word.
	// Always false.
	[[gnu::cold, gnu::noinline]] static bool refuse_large();
	// Whether the last report_readonly was a readonly refusal, cleared by asking.
	// The executor's assignment error and try_run_builtin ask it: under `set -o
	// zsh` a readonly refusal is zsh's error abort, any other refusal keeps
	// POSIX's fate.
	[[nodiscard]] static bool take_readonly_report() noexcept;
	[[nodiscard, gnu::cold]] static bool refuses_name(std::string_view name) noexcept;
	// Whether it was for text bash cannot read as arithmetic, given to an
	// integer: bash drops the line for one. Cleared by asking too.
	[[nodiscard]] static bool take_integer_report() noexcept;

	// Every variable, sorted by name, for the listing forms of `export` and
	// `readonly`. Sorted because the map is unordered and POSIX leaves the order
	// unspecified: a stable order is what makes `export -p` output diffable.
	struct variable_row {
		std::string_view name;
		std::string_view value;
		bool assigned = false;   // false for a name marked but never assigned
		bool exported = false;
		bool readonly = false;
		bool is_array = false;   // `value` is empty and `elements` holds it
		bool is_hash = false;    // and `keys` holds a hash's keys (#365)
		array_view elements;
		array_view keys;
		bool is_reference = false;  // `value` is a nameref's target (#469)
		array_indices indices{};    // of `elements`, when there are gaps (#349)
	};
	[[nodiscard]] lesh::tl::vector<variable_row> variables() const;

	// --- the exported environment (#288) ------------------------------------
	//
	// THE ENVP A CHILD IS HANDED, CACHED. Built in the parent, before the fork,
	// and rebuilt only when the export generation has moved since the last build:
	// a warm external command with an unchanged environment builds nothing. A
	// rebuild is one contiguous byte buffer and one pointer vector, both reused,
	// so it costs at most two allocations and none when the old ones fit.
	//
	// Every write that can change what a child sees bumps the generation:
	// assigning an exported name (to a different value), exporting a set name,
	// unsetting an exported one, an Array write over an exported scalar, and a
	// creating write under `set -a`. Marking readonly, writing an unexported
	// name and rehashing the table do not.
	//
	// The block is owned here and stays valid until the next call that rebuilds
	// it. A fork copies it, so a child inherits a block that is still current
	// and its own writes rebuild its own copy, never the parent's.
	[[nodiscard]] char** environment_block();
	// The block with an assignment PREFIX laid over it - `x=1 cmd` - without
	// writing a variable: `prefix` holds expanded `name=value` entries. A name
	// the shell would refuse to assign (readonly, or one of the line editor's)
	// is skipped, and a repeated name takes its last value. Built into a second
	// pair of reused buffers, valid until the next call; an empty prefix is the
	// cached block itself.
	[[nodiscard]] char** environment_block(std::span<const std::string_view> prefix);
	// The value the prefix gives `name`, by the overlay's rules. False when it
	// gives none.
	[[nodiscard]] bool prefix_value(std::span<const std::string_view> prefix, std::string_view name,
	                                std::string_view& out) const;
	// Moves whenever the exported environment may have changed.
	[[nodiscard]] uint64_t environment_generation() const noexcept { return _export_gen; }
	// Moves on every variable write, exported or not: what a plan made from the
	// table before a fork compares to learn the child has written since.
	[[nodiscard]] uint64_t variable_generation() const noexcept { return _variable_gen; }
	// How many times the block has been built, for the tests that pin the cache.
	[[nodiscard]] uint64_t environment_rebuilds() const noexcept { return _env_rebuilds; }

	// --- special and positional parameters ------------------------------------

	[[nodiscard]] int last_status() const noexcept { return _last_status; }
	void set_last_status(int status) noexcept { _last_status = status; }

	// The `$?` a TRAP ACTION was entered with, held for as long as one is running.
	//
	// POSIX XCU `exit`: "when exit is executed in a trap action, the last command
	// is considered to be the command that executed immediately preceding the trap
	// action". So `exit` with no operand inside a trap reports the status the trap
	// INTERRUPTED and not the status of whatever the body itself last ran, which is
	// why this cannot be `last_status()`: the body's own commands do update `$?`,
	// and `trap '(exit 2); echo $?' EXIT` prints 2.
	//
	// An optional, not an int, because zero is a status a trap can genuinely be
	// entered with - the value has to be able to say "no trap action is running"
	// rather than encoding that as a number a real trap could carry. Held here
	// rather than in the executor because the builtins that read it - `exit` and
	// `return` - are handed nothing but this object.
	void set_trap_entry_status(std::optional<int> status) noexcept {
		_trap_entry_status = status;
	}
	[[nodiscard]] std::optional<int> trap_entry_status() const noexcept {
		return _trap_entry_status;
	}
	// A trap reads the line of the command it runs at, not one of its own text
	// (#428): zsh's every trap, bash's DEBUG. Not in a function the trap calls,
	// which reads its own lines. `line` is one more than the line, 0 for none.
	struct lineno_pin {
		uint32_t line = 0;
		uint32_t level = 0;
	};
	[[nodiscard]] lineno_pin lineno_pin_now() const noexcept { return _lineno_pin; }
	void set_lineno_pin(lineno_pin pin) noexcept { _lineno_pin = pin; }
	[[nodiscard]] bool lineno_is_pinned() const noexcept {
		return _lineno_pin.line != 0 && _lineno_pin.level == scope_level();
	}
	void pin_lineno() noexcept { _lineno_pin = {lineno() + 1, scope_level()}; }
	// The line `$LINENO` says: zsh counts a function's from its definition.
	[[nodiscard]] uint32_t lineno() const noexcept {
		if (lineno_is_pinned())
			return _lineno_pin.line - 1;
		const uint32_t line = where().line;
		return like_zsh() ? naming_frame().relative(line) : line;
	}

	// $0 is the shell or script name; $1.. are the positional parameters. Held
	// separately from variables because they are not variables: they have no
	// names, `shift` renumbers them, and a function replaces them for the
	// duration of a call (#25).
	//
	// A FRAME STACK (#350 stage 3): a call pushes a frame and its return pops
	// it; `set --` replaces the top frame. The bytes are packed, so neither
	// allocates per argument and a warm call allocates nothing. A view from
	// positional_at survives a push and a pop above it, and `shift`; `set --`
	// in the same frame invalidates it (tl::argument_stack says why), so a
	// reader that runs code before it is done with the views copies them.
	//
	// The argv forms take a NULL-terminated array, as a command's argv is.
	// `N=value` (zsh): false when `name` is not a number a parameter can have.
	[[nodiscard]] bool assign_positional(std::string_view name, std::string_view value, bool append);
	void set_positional(char* const* argv) {
		note_positional_write();
		if (!_nul_words.empty()) [[unlikely]]
			return set_nul_positional(argv);
		_positional.replace(argv_count(argv),
		                    [argv](size_t i) { return std::string_view{argv[i]}; });
	}
	void set_positional(std::span<const std::string_view> args) {
		note_positional_write();
		_positional.replace(args.size(), [args](size_t i) { return args[i]; });
	}
	void push_positional(char* const* argv) {
		_positional.push(argv_count(argv),
		                 [argv](size_t i) { return std::string_view{argv[i]}; });
	}
	// set_positional where a word holds a NUL (#471). A call pushes its frame as
	// ever and its executor calls this when it has noted one.
	[[gnu::cold, gnu::noinline]] void set_nul_positional(char* const* argv);
	// A dot script's arguments. Its own form, so the argv one keeps a single
	// caller, the function call, and stays inlined there.
	void push_positional(std::span<const std::string_view> args) {
		_positional.push(args.size(), [args](size_t i) { return args[i]; });
	}
	void pop_positional() noexcept { _positional.pop(); }
	// Frames on the positional stack: 1 at the top level, one more per call.
	[[nodiscard]] size_t positional_depth() const noexcept { return _positional.depth(); }

private:
	// A layer saves the frame it opened in on the first write to it (#331).
	void note_positional_write() {
		if (layer_depth() != 0) [[unlikely]]
			save_positional();
	}
	[[nodiscard]] static size_t argv_count(char* const* argv) noexcept {
		size_t n = 0;
		while (argv[n] != nullptr)
			++n;
		return n;
	}

public:
	void set_script_name(std::string_view name) { _script_name.assign(name); }
	[[nodiscard]] std::string_view script_name() const noexcept { return _script_name; }
	// `$0` inside a function or a dot script under functionargzero (#343): the
	// function's name or the operand. A null view is the script name. The
	// executor sets it around a call and puts the caller's back; the view's
	// text outlives the call.
	[[nodiscard]] std::string_view argzero_now() const noexcept { return _argzero; }
	void set_argzero(std::string_view name) noexcept { _argzero = name; }

	// --- where the shell is (#76) ----------------------------------------------
	//
	// WHICH COMMAND IS RUNNING, as a tree and a byte offset into it. `$LINENO`
	// reads it, and so does every runtime diagnostic.
	//
	// AN OFFSET, NOT A LINE NUMBER, and that is the whole reason this is cheap
	// enough to maintain per command: recording the offset is two stores, where
	// recording the line would be a scan for a number almost no script ever reads.
	// The scan happens when the number is ASKED FOR, which is when a script writes
	// `$LINENO` or when the shell has already failed.
	//
	// The tree travels with the offset because a tree carries the SOURCE it was
	// parsed from, and the shell runs trees from more than one: a function body
	// owns a copy of its own text (#234), and it may be called from inside an
	// `eval` whose own source is a different string entirely. Keeping only an
	// offset would measure a script offset against an eval string.
	//
	// Two stores and nothing else: the line mapper is seated when a line is ASKED
	// for (see where), so entering and leaving a function body - a different
	// source on every call - costs the call path nothing.
	void set_command_origin(const syntax::tree& t, uint32_t offset) noexcept {
		_origin = &t;
		_origin_offset = offset;
	}

	// The line mapper over `source`, re-seated only when the SOURCE changes, so
	// its memo survives a whole script. Comparing the buffer rather than the text:
	// two sources may hold equal bytes and still be different buffers.
	//
	// TWO MAPPERS, most recent first, because a function body is a source of its
	// own (#234): a loop at the bottom of a script calling a function at the top
	// alternates between the two on every iteration, and one mapper would lose
	// its memo each time and rescan from byte zero for every `$LINENO`.
	const syntax::source_map& lines_over(std::string_view source) const noexcept {
		if (!seated_on(_lines[0], source)) {
			if (seated_on(_lines[1], source)) {
				std::swap(_lines[0], _lines[1]);
			} else if (_lines[0].source().data() == source.data() &&
			           _lines[0].source().size() < source.size()) {
				_lines[0].extend(source);
			} else {
				_lines[1] = _lines[0];
				_lines[0] = syntax::source_map{source};
			}
		}
		return _lines[0];
	}

	// A SOURCE IS GOING AWAY: nothing here may go on pointing into it. Called by
	// whoever owns the text - the read loop when its input ends, `eval` and `.`
	// when theirs does, a function body when its last reference goes - because a
	// later buffer at the same address would otherwise inherit a memo counted in
	// different text, and an origin left on a dead tree is a dangling pointer the
	// next `$LINENO` follows.
	void forget_source(std::string_view source) noexcept {
		for (syntax::source_map& mapper : _lines)
			if (mapper.source().data() == source.data())
				mapper = syntax::source_map{{}};
		if (_origin != nullptr && _origin->source().data() == source.data())
			_origin = nullptr;
	}
	// One TREE is going away, its source staying: the read loop parses a tree per
	// command over one input.
	void forget_origin(const syntax::tree& t) noexcept {
		if (_origin == &t)
			_origin = nullptr;
	}

	// Save and restore around a nested source - an `eval`, a dot script, a trap
	// body. Returning the old value rather than keeping a stack: the nesting IS the
	// C++ call stack, and a second stack would be a second thing to get wrong.
	struct command_origin {
		const syntax::tree* tree = nullptr;
		uint32_t offset = 0;
		std::string_view file;
	};
	[[nodiscard]] command_origin command_origin_now() const noexcept {
		return {_origin, _origin_offset, _origin_file};
	}
	void restore_command_origin(const command_origin& saved) noexcept {
		if (saved.tree != nullptr)
			set_command_origin(*saved.tree, saved.offset);
		else
			_origin = nullptr;
		_origin_file = saved.file;
	}

	// bash's $FUNCNAME, $BASH_SOURCE, $BASH_LINENO and `caller` (#469): the
	// functions and dot scripts among the call_frames below, worked out when one
	// of the four asks. The others are bash's arrays made when asked for.
	enum class call_list : uint8_t { function, source, line, groups, directories, version, argument_counts, arguments, none };
	// Which of the three arrays `name` is: none outside the bash preset and
	// after the script unset it. $GROUPS and $DIRSTACK are arrays made when
	// asked for just so.
	[[nodiscard]] call_list call_list_named(std::string_view name) const {
		return !name.empty() && name[0] >= 'B' && name[0] <= 'G' &&
		               (name.size() == 8 || name.size() == 11 || name.size() == 6 || name.size() == 13 ||
		                name.size() == 9)
		           ? find_call_list(name)
		           : call_list::none;
	}
	// The array's elements, innermost first. A view until the next call.
	[[nodiscard]] array_view call_stack(call_list which) const;
	// bash's $BASH_ARGC and $BASH_ARGV: the arguments of the calls and dot
	// scripts that began under `shopt -s extdebug`, written down as each begins.
	[[gnu::cold]] void push_call_arguments(char* const* args);
	[[gnu::cold]] void pop_call_arguments() noexcept;
	// And below them the script's own, as it was started: a view of argv.
	void keep_script_arguments(char* const* args) noexcept { _script_arguments = args; }
	// $BASH_XTRACEFD, the descriptor a trace goes to; -1 for standard error.
	[[nodiscard]] int trace_fd() const noexcept { return _trace_fd; }

	// ZSH'S ARRAYS OVER THE SHELL'S OWN TABLES (#347, zsh_parameters.cpp):
	// `$argv` is the positional parameters, `$dirstack` the directory stack,
	// `$funcstack` and its three traces the call_frames below. `$signals` is an
	// ordinary variable in zsh: here the first write makes it one (#534).
	// None in the sh and bash presets, nor while a variable has the name. Asked
	// after a name was not found, or was found to need more than a store.
	enum class zsh_array : uint8_t {
		signals, argv, dirstack, funcstack, functrace, funcfiletrace, funcsourcetrace, eval_context,
		history_words, reserved_words, dis_reserved_words,
		// from here on, only with their module loaded
		scheduled, epochtime, errnos, none
	};
	[[nodiscard]] zsh_array zsh_array_named(std::string_view name) const {
		return kZshArrayNames.may_have(name) && has_no_value(name) ? find_zsh_array(name)
		                                                           : zsh_array::none;
	}

	// WHICH FILE A DIAGNOSTIC NAMES while a DOT SCRIPT is running.
	//
	// `$0` everywhere else, per #61 - but a dot script's lines are not `$0`'s
	// lines, and naming `$0` with a line number counted in another file is the one
	// way this format can lie. bash and zsh both name the dot script; dash names
	// `$0` AND appends the script's path, which says the same thing at greater
	// length.
	//
	// A view, not a string: the pathname lives in run_dot_script's own frame, which
	// outlives the run, and the guard that restores the origin restores this with
	// it. Empty means `$0`, which is what an `eval` and a trap body want - neither
	// is a file.
	void set_origin_file(std::string_view file) noexcept { _origin_file = file; }

	// WHAT ZSH CALLS THE PLACE A DIAGNOSTIC COMES FROM, its `scriptname`: a
	// function's name inside a call, `(eval)` inside an `eval`, and the file
	// (origin_file) otherwise. `line_base` is subtracted from the line, because
	// zsh counts a function's lines from its definition. Only a diagnostic
	// worded as zsh's reads it (write_zsh_prefix); the executor sets it around
	// a call, an `eval` and a dot script and puts the caller's back.
	//
	// THE ONE RECORD OF WHAT IS RUNNING. The frames are linked, each in its
	// guard's own C++ frame, and what a script can ask of them - `$funcstack`,
	// `$functrace` and `$ZSH_EVAL_CONTEXT` (#347), bash's `$FUNCNAME` and its
	// kin (#469) - is worked out from the chain when it asks. A trap's or a
	// substitution's frame, from `trap` on, has `what` and `outer` alone: a
	// diagnostic names the one around it (naming_frame).
	struct function_definition;
	struct call_frame {
		enum class kind : uint8_t {
			none, startup, function, file, eval, trap, command_subst, in_subst, out_subst, equal_subst,
			glob_qualifier, glob_sort, style
		};
		std::string_view name; // empty: origin_file()
		uint32_t line_base = 0;
		// One more than the line a function whose body is not `{ }` reports:
		// its caller's, since zsh sets no line of its own for `f() g`
		// (E02xtrace's `+f:4> g`). Zero for every other frame, and set only
		// when the call is traced (#395).
		uint32_t fixed_line = 0;
		kind what = kind::none;
		const function_definition* function = nullptr;
		const command_origin* caller = nullptr;  // where it was called
		lineno_pin pin;                          // and the trap it was called from
		const call_frame* outer = nullptr;
		// The line zsh's `%i` says for `line`, a line of the source.
		[[nodiscard]] uint32_t relative(uint32_t line) const noexcept {
			return fixed_line != 0 ? fixed_line - 1 : line > line_base ? line - line_base : 0;
		}
	};
	[[nodiscard]] const call_frame& call_frame_now() const noexcept { return *_call_frame; }
	void set_call_frame(const call_frame* frame) noexcept { _call_frame = frame; }
	[[nodiscard]] const call_frame& naming_frame() const noexcept {
		const call_frame* f = _call_frame;
		while (f->what >= call_frame::kind::trap) [[unlikely]]
			f = f->outer;
		return *f;
	}

	// Whether a `.` or a startup file is being read, below any number of evals.
	[[nodiscard]] bool in_sourced_file() const noexcept {
		for (const call_frame* f = _call_frame; f != nullptr; f = f->outer)
			if (f->what == call_frame::kind::file || f->what == call_frame::kind::startup)
				return true;
		return false;
	}

	// Whether this shell reads its commands from standard input: neither `-c`
	// nor a script operand. zsh's SHIN_STDIN, which `setopt` lists from here.
	[[nodiscard]] bool reads_commands_from_stdin() const noexcept { return _reads_stdin; }
	void set_reads_commands_from_stdin(bool v) noexcept { _reads_stdin = v; }
	void set_reads_startup_file(bool reading) noexcept {
		_base_frame.what = reading ? call_frame::kind::startup : call_frame::kind::none;
	}

	// `$ZSH_SUBSHELL` and bash's `$BASH_SUBSHELL` are the forks counted here and
	// the open layers. The child about to run a `( )` in its own place counted it
	// already. And bash expands a stage's words before it counts the stage:
	// `echo $BASH_SUBSHELL | cat` is 0, where zsh has 1.
	void fork_is_the_subshell() noexcept { --_subshell_forks; }
	void count_stage() noexcept { ++_subshell_forks; }
	[[nodiscard]] int64_t open_subshells() const noexcept {
		return int64_t{_subshell_forks} + static_cast<int64_t>(_layers.size());
	}
	// `$SHLVL` one up as the shell starts and one down when it becomes a
	// command, as zsh counts.
	void step_shell_level(int by);
	[[nodiscard]] std::string_view origin_file() const noexcept {
		return _origin_file.empty() ? std::string_view{_script_name} : _origin_file;
	}
	// zsh's name in a diagnostic for text that is in no file - `-c`, standard input,
	// a prompt: the shell's own, whatever $0 is. lesh's is the last component of
	// argv[0], and a login shell's has no `-`.
	void set_own_name(std::string_view zero) {
		zero.remove_prefix(zero.rfind('/') + 1);
		_own_name.assign(zero.substr(zero.starts_with('-') ? 1 : 0));
	}
	void set_command_string() noexcept { _is_command_string = true; }
	[[nodiscard]] bool is_command_string() const noexcept { return _is_command_string; }
	[[nodiscard]] std::string_view zsh_origin_file() const noexcept {
		return _origin_file.empty() && !_own_name.empty()
		           ? std::string_view{_own_name}
		           : origin_file();
	}

	// The line of a place command_origin_now() gave earlier.
	[[nodiscard]] uint32_t line_of(const command_origin& at) const noexcept {
		if (at.tree == nullptr)
			return 0;
		return lines_over(at.tree->source()).at(at.tree->invocation_of(at.offset).offset).line +
		       at.tree->first_line() - 1;
	}
	// Where the running command sits in the text the user typed, as 1-based line
	// and column. An offset inside an ALIAS BODY has no such place, so it resolves
	// to the invocation site and the aliases crossed come back in `site`.
	//
	// Line zero means the shell is not running a command - startup, or a diagnostic
	// about the command line itself. A caller printing a position must test it.
	[[nodiscard]] syntax::source_position where(syntax::invocation_site* site = nullptr) const noexcept {
		if (_origin == nullptr)
			return {0, 0};
		const syntax::invocation_site at = _origin->invocation_of(_origin_offset);
		if (site != nullptr)
			*site = at;
		syntax::source_position position = lines_over(_origin->source()).at(at.offset);
		// A function body's text starts on the line its definition did (#234).
		position.line += _origin->first_line() - 1;
		return position;
	}

	// POSIX: `shift n` discards the first n, and is an error if n exceeds $#.
	// O(1): the frame's start moves and no byte does (#273, #350).
	[[nodiscard]] bool shift_positional(size_t n) {
		note_positional_write();
		return _positional.shift(n);
	}

	// The path to this shell's own executable, resolved once at startup.
	//
	// POSIX requires the ENOEXEC fallback: when a file is found and readable but
	// execve rejects it - no shebang, no magic number - the shell runs it as a
	// SHELL SCRIPT rather than reporting a format error. Doing that needs a path to
	// re-exec, and argv[0] is not one when the shell was found on PATH.
	[[nodiscard]] std::string_view own_path() const noexcept { return _own_path; }
	// The file that path named at startup, so a binary replaced since is not
	// taken for this image (#330).
	[[nodiscard]] const image_identity& own_identity() const noexcept { return _own_identity; }
	// For a fresh lesh started in place of an exec (#330): the path the exec'd
	// image would have resolved, which is not always this process's - a
	// shebang names lesh by its own path, `env` by the one PATH found.
	void set_own_path(std::string_view path) { _own_path.assign(path); }

	// LESH'S OWN SCRIPTS RUN IN THE FORKED CHILD (#330): see script_host.h.
	// Main lends the entry points; null - in every state a unit test builds,
	// and in a process started with `LESH_SCRIPT=exec`, read once in the
	// constructor - and the child execs lesh as it always did.
	void set_fresh_shell(const fresh_shell* host) noexcept { _fresh_shell = host; }
	[[nodiscard]] const fresh_shell* fresh_shell_host() const noexcept {
		return _scripts_in_place ? _fresh_shell : nullptr;
	}
	// The pathnames known not to be lesh scripts; see script_verdicts.
	[[nodiscard]] script_verdicts& not_lesh_scripts() const noexcept { return _not_lesh_scripts; }

	// --- getopts ---------------------------------------------------------------
	//
	// POSIX puts getopts' argument index in the OPTIND *variable*, so that a caller
	// can restart the parse with `OPTIND=1`. The position WITHIN a word - the `b` of
	// `-ab`, parsed by the second of two calls - has no such home, and OPTIND cannot
	// express it. It lives here.
	//
	// ANY assignment to OPTIND clears it, which is what makes the documented reset
	// work. Comparing OPTIND against a shadow copy would NOT: OPTIND names the word
	// still being parsed, so it is 1 all the way through `-abc`, and `OPTIND=1`
	// mid-word writes the value that is already there. dash splits the state the
	// same way and clears the offset from its own assignment hook (var.c
	// getoptsreset), for the same reason.
	[[nodiscard]] size_t getopts_offset() const noexcept { return _getopts_offset; }

	// --- function nesting (#269) ------------------------------------------------
	//
	// How deep shell functions may call one another: zsh's FUNCNEST, read once
	// whenever the variable is assigned or unset rather than on every call, so a
	// call pays an integer compare for it and nothing else. Unset, empty or not a
	// number is the default; negative is no limit at all, as in zsh.
	//
	// THE DEFAULT IS zsh's 500. A level of `f() { f; }` is 1,150 bytes in
	// release and 9,600 in debug (2026-12, #485), and 2,700 / 16,000 for a call
	// nested in a loop, a group, a `for` and a `case`. The count is what a script
	// can see; that no mix of levels reaches the end of the stack is
	// stack_room::low's, asked beside it.
	static constexpr int kDefaultFunctionNest = 500;
	[[nodiscard]] int function_nest_limit() const noexcept { return _function_nest_limit; }

	// --- the history settings (#262) ---------------------------------------------
	//
	// `SAVEHIST` and `HISTSIZE` are COUNTS, and an assignment that is not one is
	// REFUSED - `SAVEHIST=abc` and `SAVEHIST=-3` report the variable and the
	// value, set nothing and keep the old value, as a readonly write does. zsh
	// coerces both silently (`abc` reads back as 0 or 1); lesh refuses on
	// purpose, because a history cap that quietly became 0 deletes history.
	// HISTSIZE is validated and otherwise ignored: lesh has no in-memory list
	// for it to size.
	//
	// SAVEHIST's value is kept here, decoded at the write, so the session's
	// command boundary reads a field and not the variable table. Unset means
	// lesh's default (no value here), not zsh's 0.
	[[nodiscard]] bool save_history_set() const noexcept { return _save_history_set; }
	[[nodiscard]] std::uint64_t save_history() const noexcept { return _save_history; }
	// Bumped by every write or unset of SAVEHIST or LESH_HISTDIR, so the session
	// tells "nothing changed" with one integer compare.
	[[nodiscard]] std::uint64_t history_settings_generation() const noexcept {
		return _history_settings_generation;
	}
	// Bumped by every write or unset of WORDCHARS (#374): the session pushes
	// the editor its word characters when this moves, and the editor never
	// reads the variable while it edits.
	[[nodiscard]] std::uint64_t editor_settings_generation() const noexcept {
		return _editor_settings_generation;
	}
	// The generation the editor's word table already answers for (#375). The
	// session pushes `$WORDCHARS` only when the generation above has moved past
	// it; `lesh.opt.wordchars`, which writes the table itself, settles it at the
	// present one. So of the two doors the later write wins: a `$WORDCHARS`
	// write before the Lua one is not pushed over it, one after it is. Starts
	// at "none", so the first boundary pushes an inherited value.
	[[nodiscard]] std::uint64_t word_chars_settled() const noexcept { return _word_chars_settled; }
	// Bumped by every write or unset of TERM, COLORTERM or NO_COLOR (#377):
	// the session recomputes the terminal's colour depth when this moves, and
	// nothing reads the three while a line is edited or painted.
	[[nodiscard]] std::uint64_t terminal_settings_generation() const noexcept {
		return _terminal_settings_generation;
	}
	// Bumped by every write or unset of a UI setting (`is_ui_setting`): the
	// line editor re-reads the theme and chrome variables when this moves,
	// and not at a paint that follows none.
	[[nodiscard]] std::uint64_t ui_settings_generation() const noexcept {
		return _ui_settings_generation;
	}
	// THE UI SETTINGS' VALIDATOR (#381 follow-up), installed by the line
	// editor's host, which owns the grammars (`theme_spec.h`, `chrome_setting.h`)
	// this layer cannot name. Null, or why `value` may not be assigned to
	// `name`; a refused value is reported as a bad SAVEHIST is, and the
	// variable keeps what it had. With none installed (a script), any value is
	// taken and the editor that later reads it falls back.
	using ui_setting_check = const char* (*)(std::string_view name, std::string_view value);
	void set_ui_setting_check(ui_setting_check check) noexcept { _ui_setting_check = check; }
	void settle_word_chars(std::uint64_t generation) noexcept { _word_chars_settled = generation; }

	// getopts' own write of OPTIND. The one path that does NOT clear the offset,
	// since getopts is reporting the position it just reached rather than asking to
	// start over. dash spells this `setvarsafe("OPTIND", s, VNOFUNC)`.
	//
	// False when OPTIND is readonly, which POSIX XBD 8.1 lets getopts fail over
	// rather than ignore - and dash does fail, so the offset is left alone too.
	[[nodiscard]] bool set_optind(size_t index, size_t offset);
	// OPTIND and OPTARG, which zsh's getopts writes though they are readonly.
	[[nodiscard]] bool set_for_getopts(std::string_view name, std::string_view value);

	// zsh's getopts frame: a function call starts its own parse, OPTIND 1 and
	// no offset, and the caller's comes back on return - unless posixbuiltins
	// is set, as it is in the sh, ksh and bash presets, where OPTIND is one
	// global as POSIX has it. An OPTIND unset at the call is left alone, as zsh
	// leaves it. A call that finds 1 and no offset and leaves them so writes
	// nothing, which is every call of a script that never runs getopts.
	struct optind_frame {
		tl::small_string value;
		size_t offset = 0;
		uint32_t writes = 0;  // _optind_writes when the call's OPTIND was 1
		bool saved = false;
		bool one = false;  // the caller's was 1 with no offset
	};
	void enter_optind_frame(optind_frame& frame);
	void leave_optind_frame(optind_frame& frame);

	// --- options --------------------------------------------------------------

	// Held here rather than as globals so a subshell can copy them.
	//
	// HONOURED: -a allexport, -C noclobber, -e errexit, -f noglob, -n noexec,
	// -u nounset, -v verbose, -x xtrace, -o pipefail.
	//
	// RECORDED BUT INERT, still accepted because POSIX requires the shell to take
	// them on its own command line and in `set` - rejecting them is what kept lesh
	// from reading a single byte of the yash signal suite, which invokes the testee
	// as `sh +i +m`:
	//   -b notify, -m monitor  job control, out of scope per ADR-0001
	//   -o ignoreeof           the line editor's business (Phase 4)
	//   -h hashondef           lesh always hashes (runtime/command_hash.h, #254)
	//   -o nolog               history, which needs the line editor too
	// Each is listed by `set -o` and reported by `$-` all the same: a shell that
	// accepts an option must say what it holds, and lying about the value would be
	// worse than admitting the effect is missing.
	struct options {
		bool all_export = false;      // -a
		bool notify = true;           // -b, inert; on in the lesh preset, as in zsh
		bool no_clobber = false;      // -C
		bool exit_on_error = false;   // -e
		bool no_glob = false;         // -f
		bool hash_all = false;        // -h, inert
		bool monitor = false;         // -m, inert
		// Off after `unsetopt monitor` at a zsh prompt, whose job control stays:
		// nothing is said of a `&` and of its end (#537).
		bool job_notices = true;
		bool no_exec = false;         // -n
		bool error_on_unset = false;  // -u
		bool verbose = false;         // -v
		bool trace = false;           // -x
		bool ignore_eof = false;      // -o ignoreeof, read by the editor's Ctrl-D
		bool no_log = false;          // -o nolog, inert
		bool pipefail = false;        // -o pipefail
		// THE EDITOR'S SETTINGS (#262), read by the interactive session at every
		// command boundary and by nothing else: a script records them and they
		// change nothing it can see. `vi` and `emacs` are bash's and zsh's pair
		// and exclude each other (`apply_option_name`); with both off the
		// editor stays on emacs, as zsh's does. `emacs` defaults ON in an
		// interactive shell, beside leshnici. `autosuggest` and `highlight` are
		// lesh's own (no zsh or bash option exists; fish has only a variable for
		// the first), ON by default everywhere, so a script's `set -o` says what
		// an interactive shell would do; OFF, the session unregisters the
		// reactor, and nothing subscribed costs nothing.
		bool vi = false;              // -o vi
		bool emacs = false;           // -o emacs
		bool autosuggest = true;      // -o autosuggest
		bool highlight = true;        // -o highlight
		// -o leshnici (#165). NOT a POSIX option and deliberately named for the
		// layer it gates rather than for what it does: it turns leshnici's
		// extension builtins on. Default ON in an interactive shell and OFF in
		// every script, set in src/main.cpp beside set_interactive - so the
		// conformance corpus, which is non-interactive throughout, sees the POSIX
		// command search and nothing else, and a script that wants `ls` in-process
		// says `set -o leshnici` at its top.
		bool leshnici = false;        // -o leshnici
		// -o sound (#416): lesh's own, like `highlight`. What it HOLDS is the
		// user's wish; what it READS as is the wish AND the platform's support
		// (`sound_on`), which asks the sound engine's one-time detection. ON
		// by default; turning it on where there is no device is refused and
		// leaves it off; off makes every `sound` and `lesh.sound` call a no-op
		// answering false.
		bool sound = true;            // -o sound
		// THE OPTIONS LESH READS WHERE THE PRESETS DIFFER (#329): one bit per
		// zsh_opt::opt, so a read is one AND - the `[[` and the expander read
		// it on every word. Starts at the lesh preset, which is zsh's; `emulate`
		// and the command line move it. `set -o zsh` is no longer an option
		// but `emulate zsh` (ADR-0018).
		uint64_t flags = zsh_opt::kLeshPresetFlags;
		// bash's shopt options that no option of zsh's names (#469,
		// runtime/shopt.h): a bit is set while the value is not bash's
		// default. Always zero outside the bash preset.
		uint64_t shopts = 0;
		[[nodiscard]] bool on(zsh_opt::opt o) const noexcept {
			return (flags & zsh_opt::flag(o)) != 0;
		}
		void set(zsh_opt::opt o, bool value) noexcept {
			if (value)
				flags |= zsh_opt::flag(o);
			else
				flags &= ~zsh_opt::flag(o);
		}
	};

	// One row per POSIX shell option: the letter, the `-o` spelling, and where the
	// value lives.
	//
	// ONE TABLE. `set`, command-line parsing, `set -o` listing and `$-` all read
	// this, so an option cannot be added to one and forgotten in the others - which
	// is how `sh -m` and `set -m` would come to disagree about which letters exist.
	struct option_descriptor {
		char letter;            // '\0' when POSIX gives the option no letter
		std::string_view name;  // empty when POSIX gives it no `-o` spelling
		bool options::*field;
	};
	static constexpr size_t kOptionCount = 20;
	[[nodiscard]] static const std::array<option_descriptor, kOptionCount>&
		option_table() noexcept;

	// Applies one option letter or `-o` name. Returns false when the option is not
	// one POSIX names, which is an error rather than something to shrug at.
	//
	// Shared by the `set` builtin and by command-line parsing, because POSIX gives
	// them the same option set and two tables would drift apart.
	[[nodiscard]] static bool apply_option_letter(options& o, char letter, bool enable);
	[[nodiscard]] static bool apply_option_name(options& o, std::string_view name,
	                                            bool enable);
	// `apply_option_name` on this shell's options, recording `where` (#276).
	// False for an unknown name, having changed nothing.
	[[nodiscard]] bool set_option(std::string_view name, bool enable, origin where);
	// Reading is `opts()`. Writing is `mutable_opts()`, and only that: a write
	// inside a function is what LOCAL_OPTIONS may have to undo (#286), so the
	// first one in a call saves what the call was entered with. A read pays
	// nothing for it.
	[[nodiscard]] const options& opts() const noexcept { return _options; }
	[[nodiscard]] options& mutable_opts() noexcept {
		note_option_write();
		return _options;
	}

	// zsh's options lesh does not implement, RECORDED AND INERT (#285
	// follow-up, owner 2026-12-18): `setopt cbases` is accepted and remembered,
	// `setopt` lists it, and nothing reads it. `set -o` does not show them. One
	// bit per row of zsh_opt::kTable (runtime/zsh_options.h), set when the
	// option is NOT at zsh's default, so a new shell is all zeros.
	static constexpr size_t kRecordedOptionWords = 4;
	[[nodiscard]] bool recorded_option_flipped(size_t row) const noexcept {
		return (_recorded_options[row / 64] >> (row % 64) & 1U) != 0;
	}
	void set_recorded_option_flipped(size_t row, bool flipped) noexcept {
		note_option_write();
		const uint64_t bit = uint64_t{1} << (row % 64);
		if (flipped)
			_recorded_options[row / 64] |= bit;
		else
			_recorded_options[row / 64] &= ~bit;
		refresh_recorded_mode();
	}
	// forcefloat and cbases as arithmetic reads them: recorded options
	// whose bits arithmetic_variables::recorded_mode() hands the expander.
	// posixstrings goes to the reader of `$'...'` the same way.
	void refresh_recorded_mode() noexcept {
		static constexpr auto kForceFloat = static_cast<size_t>(zsh_opt::row("forcefloat"));
		static constexpr auto kCBases = static_cast<size_t>(zsh_opt::row("cbases"));
		static constexpr auto kStrings = static_cast<size_t>(zsh_opt::row("posixstrings"));
		_strings_end_at_nul = recorded_option_flipped(kStrings);
		_recorded_mode = static_cast<arith_modes>(
			(recorded_option_flipped(kForceFloat) ? arith_force_float : 0) |
			(recorded_option_flipped(kCBases) ? arith_c_bases : 0) |
			(_zsh_tables != nullptr && _zsh_tables->has_math() ? arith_calls : 0) |
			((_numbers & numbers_cut) != 0 ? arith_no_narrow : 0));
	}

	// --- emulation (#286) -------------------------------------------------------
	//
	// zsh's `emulate`. Which shell is emulated, and whether it was asked for
	// with -R ("fully"), which sticky emulation compares. Every zsh option row
	// carries a mask of the emulations it is on in (runtime/zsh_options.h);
	// installing an emulation writes each row it covers through the same path
	// `setopt` does, so a row lesh implements reaches lesh's real option.
	// lesh's two presets, bash and lesh, are emulations the same way (#329):
	// what the shell does is decided by the options alone, never by asking
	// which emulation is in force. A new state is in the lesh preset.
	struct emulation_mode {
		emulation shell = emulation::lesh;
		bool fully = false;
		friend bool operator==(emulation_mode, emulation_mode) = default;
	};
	[[nodiscard]] emulation_mode current_emulation() const noexcept { return _emulation; }
	// The lesh preset or zsh's own: where no option says whose words to use.
	[[nodiscard]] bool like_zsh() const noexcept {
		return _emulation.shell == emulation::lesh || _emulation.shell == emulation::zsh;
	}
	void install_emulation(emulation_mode mode);
	// An option by its row (zsh_opt::at): lesh's own field where lesh has one
	// (`clobber` is `noclobber` turned the other way), its bit of
	// `options::flags` where lesh reads it, and the recorded bit otherwise.
	// A table lookup and a load; a hot path reads `opts().on(...)` instead.
	// A state option (zsh_opt::X) is the caller's to judge.
	[[nodiscard]] bool zsh_option_on(size_t row) const noexcept;
	void set_zsh_option(size_t row, bool on) noexcept;
	// After options changed: `16#FF` is `0xFF` under cbases.
	void note_base_options() {
		if ((_numbers & numbers_based) != 0) [[unlikely]]
			show_bases_again();
	}
	// Whether the row is one of lesh's own `set -o` fields rather than a
	// flag or a recorded bit.
	[[nodiscard]] static bool zsh_option_is_lesh(size_t row) noexcept;

	// Everything an option write can change, for `emulate -c`, which runs its
	// command under the emulation and then puts all of it back.
	struct option_state {
		options opts;
		std::array<uint64_t, kRecordedOptionWords> recorded{};
		emulation_mode mode;
		uint16_t patterns_off = 0;
	};
	[[nodiscard]] option_state option_state_now() const noexcept {
		return {_options, _recorded_options, _emulation, zsh_opt::patterns_off};
	}
	// zsh's `disable -p`: the pattern characters that are off from now on.
	void set_patterns_off(uint16_t off) noexcept;
	void note_zsh_glob() noexcept;
	[[nodiscard]] bool option_flipped(size_t row) const override { return recorded_option_flipped(row); }
	void restore_option_state(const option_state& saved) noexcept {
		note_option_write();
		put_option_state(saved);
	}

	// STICKY EMULATION. `emulate X -c '...'` makes every function DEFINED while
	// it runs carry that emulation: calling one installs it, unless the caller
	// is already in the same sticky emulation, and puts every option back when
	// it returns. The same emulation is the same mode AND the same `-o`
	// options, so each distinct one is interned once and a function carries
	// its number (0: none) in padding its definition already had; comparing
	// two is comparing two numbers. The table only grows, by one row per
	// distinct `emulate ... -c` spelling a session ever runs.
	struct sticky_emulation {
		emulation_mode mode;
		// Rows of zsh_opt::kTable and their values, sorted by row.
		lesh::tl::vector<std::pair<uint16_t, bool>> options;
		friend bool operator==(const sticky_emulation&, const sticky_emulation&) = default;
	};
	[[nodiscard]] uint32_t intern_sticky(sticky_emulation sticky);
	[[nodiscard]] uint32_t current_sticky() const noexcept { return _sticky; }
	void set_current_sticky(uint32_t id) noexcept { _sticky = id; }
	// Installs sticky emulation `id`: the mode, then its options.
	void install_sticky(uint32_t id);

	// LOCAL_TRAPS: called by `trap` before it changes `signo`. Inside a
	// function with localtraps on, the first change a call makes to a signal
	// saves what it was, and the call's return puts it back. True when a
	// layer forked lazily for it and this is the parent (see note_unscoped).
	[[nodiscard]] bool note_trap_change(int signo);

	// --- aliases --------------------------------------------------------------
	//
	// The state OWNS its alias text, per ADR-0007. Legacy's aliases were the last
	// blocker to a zero-leak gate: it strdup()s the text, points parse trees into
	// it, and can therefore never free it - the "leak" LeakSanitizer reports there
	// cannot be fixed without a use-after-free. Owning the bytes here means the
	// text outlives every use and is released in the destructor.

	void set_alias(std::string_view name, std::string_view value);
	// A batch's write (#276): records where it came from, and sizes the table
	// once per batch as the variable batch setters do.
	void set_alias(std::string_view name, std::string_view value, origin where,
	               size_t still_to_come);
	// zsh's `alias -g` and `alias -r` (#347): makes `name` global or regular.
	// A global alias is substituted for an unquoted word in ANY position, not
	// only a command word; lookup_alias answers both kinds.
	void set_alias_global(std::string_view name, bool global) noexcept;
	[[nodiscard]] bool alias_is_global(std::string_view name) const noexcept;
	// False when there was no such alias, which POSIX makes an error for `unalias`.
	// The name is gone from the packs too, those turned on later as well.
	bool unset_alias(std::string_view name);

	// THE ALIAS PACKS THAT ARE ON (#519, alias_packs.h). Turning one on makes no
	// alias: find_alias looks a word up there when the user has no alias, no
	// function and no builtin of his own by that name, and did not take it away.
	// What lists aliases adds the rows of the packs at that moment.
	// What a session does for the names without aliases (#539). `changed` is told when
	// one goes on or off, with what was on; `man_colors` adds `NAME=value`s.
	struct pack_host {
		void* self = nullptr;
		void (*changed)(void* self, uint16_t was) = nullptr;
		void (*man_colors)(void* self, lesh::tl::vector<lesh::tl::string>& into) = nullptr;
		void (*abbreviated)(void* self) = nullptr;  // see `abbreviations_changed`
	};
	void set_pack_host(const pack_host* host) noexcept { _pack_host = host; }
	[[nodiscard]] const pack_host* host_of_packs() const noexcept { return _pack_host; }
	void turn_packs_on(uint16_t packs) { set_packs(static_cast<uint16_t>(_packs_on | packs)); }
	void hide_pack_row(size_t row);

	// The abbreviations (#383), null for none. Whoever writes says `abbreviations_changed`
	// after it: the session looks at them only while there are some.
	[[nodiscard]] const abbreviation_table* abbreviations() const noexcept { return _abbreviations.get(); }
	[[nodiscard]] abbreviation_table& change_abbreviations();
	void abbreviations_changed() noexcept;
	[[nodiscard]] bool pack_is_on(size_t pack) const noexcept { return (_packs_on >> pack & 1) != 0; }
	// Whether row `row` of the packs' table stands for its alias right now.
	[[nodiscard]] bool pack_row_shows(size_t row) const noexcept;
	// The rows taken away, for whoever says what is on.
	[[nodiscard]] bool pack_row_hidden(size_t row) const noexcept;
	struct pack_marks {
		uint16_t on = 0;
		lesh::tl::vector<uint16_t> hidden;
	};
	// For a config that is loaded again: what the rc file took away stays, the rest
	// starts over. The caller keeps what it answers and may put it back.
	void note_packs_before_config() noexcept { 
		_packs_hidden_by_rc = static_cast<uint16_t>(_packs_hidden.size());
	}
	[[nodiscard]] pack_marks forget_packs();
	void restore_packs(pack_marks marks) noexcept;
	// `unalias -a`.
	void clear_aliases() noexcept;
	// The parser's lookups answer nothing under zsh's noaliases; `find_alias`
	// is the table itself, for `alias`, `type` and `whence`.
	[[nodiscard]] bool lookup_alias(std::string_view name, std::string_view& value) const override;
	[[nodiscard]] bool find_alias(std::string_view name, std::string_view& value) const;
	[[nodiscard]] bool has_global_aliases() const noexcept override {
		return _global_aliases != 0 && _options.on(zsh_opt::opt::aliases);
	}
	// --- bash's shopt (#469, runtime/shopt.h) -------------------------------------
	// Its completions, history list and `bind` tables (bash_tables.h).
	[[nodiscard]] bash_tables* bash_tables_or_null() const noexcept { return _bash_tables; }
	[[nodiscard]] bash_tables& writable_bash_tables();
	void drop_bash_tables() noexcept;
	// bash's `set -o history`: the commands the shell reads are recorded, at a
	// prompt by default. A script's go to bash_tables' list alone.
	[[nodiscard]] bool history_recorded() const noexcept { return _records_history; }
	void record_history(bool on) noexcept { _records_history = on; }
	// `bash -i` that reads its commands from a pipe.
	[[nodiscard]] bool history_from_pipe() const noexcept { return _history_from_pipe; }
	[[nodiscard]] bool is_bash_option_list(std::string_view name) const noexcept;
	// `set -E` and `set -T`: a bit past the table's rows.
	void set_shopt_bit(uint64_t bit, bool on) noexcept;
	// Which traps those two let a function and a subshell keep, told to the
	// trap table: after every write that may have changed them.
	void note_trace_options() noexcept;
	// $BASH_COMMAND: the command that runs, or in a trap the one it came
	// after, which the trap pins as it does $LINENO. The text is made when
	// something reads it, so a command pays nothing for it.
	void running_command(lesh::tl::string& out) const;
	[[nodiscard]] const lesh::tl::string* exchange_command_pin(const lesh::tl::string* text) noexcept {
		return std::exchange(_command_pin, text);
	}
	[[nodiscard]] int& status_before_return() noexcept { return _status_before_return; }
	// bash's dot scripts running now, where `return` has something to end.
	[[nodiscard]] uint32_t& dot_depth() noexcept { return _dot_depth; }
	// What bash settles once at its start: a login shell (`-l`), and `-c`.
	// Builtins switched off: bash's `enable -n` (#469), zsh's `disable` (#347).
	// The command search looks closer at every builtin from `gated_builtins`
	// on, which is all of them once one is off.
	[[nodiscard]] uint8_t gated_builtins() const noexcept { return _gated_builtins; }
	[[nodiscard]] bool builtin_disabled(size_t row) const noexcept {
		return (_disabled_builtins[row / 64] >> (row % 64) & 1u) != 0;
	}
	void disable_builtin(size_t row, bool off) noexcept {
		const uint64_t bit = uint64_t{1} << (row % 64);
		uint64_t& word = _disabled_builtins[row / 64];
		word = off ? word | bit : word & ~bit;
		_gated_builtins = (_disabled_builtins[0] | _disabled_builtins[1]) != 0 ? uint8_t{0} : first_gated_builtin();
	}
	// zsh's $histchars: what starts a history expansion and what starts `^a^b^`,
	// '\0' for one that is switched off. Its third, for a comment, is not read.
	struct history_characters {
		char bang = '!';
		char hat = '^';
	};
	[[nodiscard]] history_characters history_marks() const noexcept;
	// zsh's buffer stack: the prompt's, or in a script one of the shell's own.
	void push_buffer(std::string_view text);
	[[nodiscard]] bool pop_buffer(lesh::tl::string& out);
	void set_login_shell(bool on) noexcept { _login_shell = on; }
	[[nodiscard]] bool login_shell() const noexcept { return _login_shell; }
	// The last process of a `<( )` and its like, for zsh's $sysparams.
	void note_process_sub(int pid) noexcept { _process_sub_pid = pid; }
	// Whether `code` names bash's $BASHPID or, once zsh/system is loaded, zsh's
	// $sysparams: what the shell would run without a process of its own needs
	// one then. A function whose body does has function_reads_pid.
	[[nodiscard]] bool names_own_pid(std::string_view code) const noexcept {
		return (_emulation.shell == emulation::bash || _pid_in_table) &&
		       (_pid_by_other_name ||
		        code.find(_pid_in_table ? "sysparams" : "BASHPID") != std::string_view::npos);
	}
	// A name the code does not show, `${!v}` or `${(P)v}`: the layer is left where
	// the name turns up. True in the parent, which gives the word up.
	[[nodiscard]] bool leaves_to_read(std::string_view text) const override {
		return (_emulation.shell == emulation::bash || _pid_in_table) && leaves_for_pid(text);
	}
	[[gnu::cold, gnu::noinline]] bool leaves_for_pid(std::string_view text) const;
	// An alias or a nameref holds the name: from here on no body is trusted.
	void note_pid_name(std::string_view text) noexcept {
		if (text.size() >= 7 && (text.find("BASHPID") != std::string_view::npos ||
		                         text.find("sysparams") != std::string_view::npos)) [[unlikely]]
			_pid_by_other_name = true;
	}
	[[nodiscard]] bool needs_own_process(std::string_view code) const noexcept {
		return _privates != 0 || names_own_pid(code);
	}
	// A TRAPEXIT the `$( )` or `<( )` about to start runs at its end, as zsh's
	// do and a `( )` does not (#482). A function hides the trap of its caller.
	[[nodiscard]] bool substitution_runs_exit_function() const noexcept {
		return _signals.exit_is_function() && like_zsh() &&
		       (_signals.exit_level() == scope_level() ||
		        (_signals.exit_level() == 0 && _options.on(zsh_opt::opt::posixtraps)));
	}
	void set_runs_command_string(bool on) noexcept { _runs_command_string = on; }
	[[nodiscard]] bool runs_command_string() const noexcept { return _runs_command_string; }
	// Its start as bash's: the option lists the environment brought are taken
	// over and stay exported, and the prompts are the environment's, or in a
	// script none at all.
	[[gnu::cold]] void start_as_bash(bool prompts_on_pipe);
	// In the presets like zsh: the parameters zsh sets over an inherited value.
	void start_as_zsh(bool interactive);
	[[nodiscard]] bool shopt_on(size_t row) const noexcept;
	// The value alone; whether it may change is the builtin's question.
	void set_shopt(size_t row, bool on) noexcept;
	[[nodiscard]] bash_glob bash_glob_settings() const override;
	[[nodiscard]] bool tilde_in_arguments() const override {
		return current_emulation().shell == emulation::bash && (_options.shopts & shopt::kPosix) == 0;
	}
	[[nodiscard]] bool ampersand_is_match() const override {
		return (_options.shopts & shopt::kPlainReplacement) == 0;
	}

	// The dialect a builtin's `-m` pattern is read in: `[[ == ]]`'s (#347).
	[[nodiscard]] uint8_t name_dialect(std::string_view pattern) const noexcept {
		const uint8_t dialect = zsh_opt::pattern_dialect(_options.flags);
		return pattern.find('<') != std::string_view::npos && !_options.on(zsh_opt::opt::shglob)
		           ? static_cast<uint8_t>(dialect | pattern_numeric)
		           : dialect;
	}
	[[nodiscard]] bool name_matches(std::string_view pattern, std::string_view name) const noexcept {
		return pattern_match(pattern, name, false, name_dialect(pattern));
	}
	[[nodiscard]] uint16_t grammar_options() const noexcept override {
		return grammar_of(_emulation.shell, zsh_opt::option_flags{_options.flags}) | _rare_grammar;
	}
	// The grammar `shell` reads with `options`.
	[[nodiscard]] static constexpr uint16_t grammar_of(emulation shell,
	                                                   zsh_opt::option_flags options) noexcept {
		uint16_t g = 0;
		// bash's extglob (#469): a `(` after one of `?*+@!` opens a group of
		// the word. In zsh's grammar any `(` in a word does already.
		if (options.on(zsh_opt::opt::kshglob) && options.on(zsh_opt::opt::shglob))
			g |= ksh_groups_in_words;
		if (!options.on(zsh_opt::opt::ignorebraces) && !options.on(zsh_opt::opt::ignoreclosebraces))
			g |= close_brace_ends_command;
		if (!options.on(zsh_opt::opt::ignorebraces))
			g |= brace_words;
		if (!options.on(zsh_opt::opt::shglob))
			g |= groups_in_words;
		// zsh's loop grammar (#344), which zsh keeps under every emulation. The
		// sh preset alone refuses it, as dash does, unless shortloops or
		// shortrepeat asks for the short forms, which need the rest.
		const bool short_loops_on = options.on(zsh_opt::opt::shortloops);
		const bool short_repeat_on = short_loops_on || options.on(zsh_opt::opt::shortrepeat);
		if (shell != emulation::sh || short_repeat_on)
			g |= zsh_loop_forms;
		if (short_loops_on)
			g |= short_loops;
		if (short_repeat_on)
			g |= short_repeat;
		if (shell != emulation::sh && shell != emulation::bash)
			g |= zsh_grammar;
		if (shell != emulation::sh && shell != emulation::bash && shell != emulation::ksh)
			g |= timed_stages;
		if (shell != emulation::sh)
			g |= amp_redirects | process_substitution | posix_declarations_take_lists;
		// zsh's `=(cmd)` (#400): bash has no such thing, and dash neither.
		if (shell != emulation::sh && shell != emulation::bash)
			g |= equals_substitution;
		return g;
	}
	[[nodiscard]] bool lookup_global_alias(std::string_view name,
	                                       std::string_view& value) const override;
	[[nodiscard]] bool has_aliases() const noexcept { return !_aliases.empty(); }

	// --- zsh's user math functions (#444, runtime/math_functions.cpp) -------------
	[[nodiscard]] const math_function* find_math_function(
		std::string_view name) const noexcept override;
	[[nodiscard]] math_call_end call_math_function(const math_function& f,
	                                               std::span<const tl::small_string> args) override;
	// zsh/mathfunc's, zsh_math.cpp.
	[[nodiscard]] const math_function* find_module_math(std::string_view name) const noexcept;
	[[nodiscard]] math_call_end call_module_math(const math_function& f,
	                                             std::span<const lesh::tl::small_string> args);
	[[nodiscard]] bool random_48(std::string_view name, double& out);
	void define_math_function(math_function f);
	// The one named so, or with `pattern` every one it matches.
	void remove_math_functions(std::string_view name, bool pattern);
	[[nodiscard]] const zsh_tables* zsh_tables_or_null() const noexcept { return _zsh_tables; }

	// --- zsh's modules (#347, runtime/builtin_zmodload.cpp) ------------------------
	[[nodiscard]] const module_state& modules() const noexcept;
	[[nodiscard]] bool module_loaded(std::size_t m) const noexcept;
	[[nodiscard]] std::uint64_t module_on(std::size_t m) const noexcept;  // its features' bits
	// Whether a module's feature works now; true for a name no module has.
	// Whether a parameter of a module that is off until loaded is on.
	[[nodiscard]] bool module_parameter_on(std::string_view name) const noexcept {
		return _zsh_tables != nullptr && module_has('p', name);
	}
	[[nodiscard, gnu::cold]] bool module_has(char kind, std::string_view name) const noexcept;
	// A builtin that autoloads was used: its module is loaded from here on, with
	// that feature on.
	void note_module_used(char kind, std::string_view name);
	// The tables above, for a write: made at the first one, saved by a layer.
	zsh_tables& writable_zsh_tables();
	// WHAT `print -P` LEFT ON (#488): zsh keeps the colours between two of them
	// and `${(%)x}`, so `%b` puts back the colour the one before set. The next
	// prompt starts from none.
	[[nodiscard]] prompt_attributes shown_attributes() const noexcept;
	void leave_attributes(const prompt_attributes& now);
	void note_modules_changed() noexcept { refresh_recorded_mode(); }
	// A module's parameter: read-only, hidden and without a value of its own, so
	// a read goes on to the computed ones. `kind` is a float's form or 'i' for
	// a number. Off, its entry goes.
	void show_module_parameter(std::string_view name, char kind, bool on);

	// --- zsh's named directories (#444, runtime/zsh_tables.h) --------------------
	//
	// The sh and bash presets have none: `~name` there is a user and nothing
	// else, whatever a zsh preset named before the `emulate`.
	[[nodiscard]] bool has_zsh_tables_preset() const noexcept {
		return _emulation.shell != emulation::sh && _emulation.shell != emulation::bash;
	}
	// `hash -d name=path`, `unhash -d name` (false when there was none) and
	// `hash -rd`.
	void name_directory(std::string_view name, std::string_view path);
	bool unname_directory(std::string_view name);
	void clear_named_directories();
	// What `~name` is before any user: a named directory, or a scalar parameter
	// holding an absolute path. Good until the next write to either.
	[[nodiscard]] bool named_directory_of(std::string_view name, std::string_view& path) const;
	// All of them, sorted by name.
	[[nodiscard]] const lesh::tl::vector<named_directory>& named_directories() const;

	// Every alias, sorted by name, for the listing form of `alias`. Sorted for the
	// same reason variables() is: the map is unordered, POSIX leaves the order
	// unspecified, and a stable order is what makes the listing diffable - which is
	// exactly what alias-p.tst's `alias >save_1; unalias -a; eval alias $(cat
	// save_1); alias >save_2; diff save_1 save_2` round trip asks of it. dash prints
	// in hash order, so this is a deliberate divergence in a place POSIX left open.
	struct alias_row {
		std::string_view name;
		std::string_view value;
	};
	enum class alias_kind : uint8_t { command, suffix };
	[[nodiscard]] lesh::tl::vector<alias_row> aliases(alias_kind kind = alias_kind::command) const;

	// zsh's `alias -s txt=less` (#347): `notes.txt` as a command is `less
	// notes.txt`. In the alias table, under names no alias can have, so a layer
	// undoes them and a tree may view them as it does the others.
	void set_suffix_alias(std::string_view suffix, std::string_view value);
	// `typeset -fu name`: a function that loads itself when it is called.
	void define_autoload_stub(std::string_view name, bool no_aliases) {
		set_function_text(name, no_aliases ? "builtin autoload -XU" : "builtin autoload -X", false);
		set_function_flags(name, function_undefined, 0);
	}
	// --- zsh's `disable` and `enable` (#347, builtin_disable.cpp) ---------------
	// The table is the option's letter, 'b' for builtins.
	bool set_disabled(char table, std::string_view name, bool off);
	[[nodiscard]] lesh::tl::vector<lesh::tl::small_string> names_disabled(char table, bool off) const;
	// What `disable` put away of a table, with what each stands for, for
	// $dis_aliases and the rest: `g` is the global aliases, `F` the functions'
	// files.
	void each_disabled(char table,
	                   lesh::tl::function_ref<void(std::string_view, std::string_view)> fn) const;
	void write_disabled(output_sink& out, char table, bool off);
	[[nodiscard]] bool reserved_word_disabled(std::string_view word) const noexcept override;
	bool unset_suffix_alias(std::string_view suffix);
	void clear_suffix_aliases();
	[[nodiscard]] bool find_suffix_alias(std::string_view suffix, std::string_view& value) const;
	// The suffix alias `word` ends in, and what the command becomes.
	[[nodiscard]] bool suffix_alias_of(std::string_view word, std::string_view& suffix,
	                                   std::string_view& value) const;
	[[nodiscard]] bool lookup_token_alias(std::string_view name, std::string_view& value,
	                                      bool anywhere) const override;
	[[nodiscard]] bool aliases_name_functions() const noexcept override;
	[[nodiscard]] bool gives_way_to_function(std::string_view value) const noexcept override;
	[[nodiscard]] bool loops_end_with_end() const noexcept override;
	[[nodiscard]] std::string_view keep_text(std::string_view text) const override;
	[[nodiscard]] bool lookup_suffix_alias(std::string_view word,
	                                       std::string_view& text) const override;

	// A PARSED TREE VIEWS THE ALIAS BODIES IT SUBSTITUTED (#359). Aliases are
	// substituted when a command is READ, so a tree runs the bodies as they were
	// then, whatever the command does to the table meanwhile: `alias a='echo
	// one'; for i in 1 2; do a; alias a='echo two'; done; a` prints `one one
	// two` in zsh, bash and dash alike. A redefinition or `unalias` therefore
	// never frees nor rewrites a body a parse was handed: the body is RETIRED,
	// left exactly as it was, and freed by the sweep. A body no parse was handed
	// since it was written is rewritten or freed at once.
	//
	// THE SWEEP runs when the last hold goes. Every tree parsed against this
	// table lives inside one (the executor's read loops, `eval`/`.`, the two
	// check parses), so with none left no tree can still view a retired body.
	// That is between two top-level commands, and anywhere else no parse is
	// alive. A count, not a stack: holds taken on the execution fiber and on the
	// host's stack interleave, and only "none at all" is a safe point for both.
	//
	// Anything that keeps a tree past its hold copies the bodies once, as it is
	// stored: a function's body is an owned_subtree, which holds its alias text.
	class alias_hold : private unwind_canary::guard {
	public:
		explicit alias_hold(shell_state& state) noexcept : _state(state) { ++state._alias_holds; }
		~alias_hold() {
			if (--_state._alias_holds == 0 && _state._retired_aliases != nullptr)
				_state.sweep_retired_aliases();
		}
		alias_hold(const alias_hold&) = delete;
		alias_hold& operator=(const alias_hold&) = delete;

	private:
		shell_state& _state;
	};
	// How many retired bodies wait for the sweep. Walks the list: for tests.
	[[nodiscard]] size_t retired_alias_bodies() const noexcept;

	// --- functions --------------------------------------------------------------
	//
	// Shell functions, by name. Here rather than in the executor because that is
	// where the glossary puts them, and because the executor is an INTERFACE: a
	// function table living inside one back end vanishes when the back end is
	// replaced, while functions are shell state in exactly the way variables and
	// aliases are (#106).
	//
	// A body is A COPY THE FUNCTION OWNS (#234): the subtree, the bytes its words
	// view and the alias bodies it was read with, taken when the definition RUNS
	// - see syntax::owned_subtree. So a function is valid wherever it was parsed:
	// the shell's input, an `eval`, a dot script, a trap action, an rc file. The
	// trees and texts those were parsed from die with the command, and the
	// shell's memory is proportional to the functions it defines rather than to
	// the commands it has run.
	//
	// A COPY OF THIS STRUCT IS A REFERENCE to the body, which is how a running
	// call keeps a body alive that its own code replaced or unset. Copying is a
	// non-atomic increment, never an allocation: the call path pays nothing it did
	// not pay for the two words this used to be.
	struct function_definition {
		function_definition() = default;
		// Adopts the one reference `copy` hands back.
		explicit function_definition(syntax::owned_subtree* adopted) noexcept
			: owner(adopted), tree(&adopted->tree()), body(adopted->root()) {}
		function_definition(const function_definition& other) noexcept
			: owner(other.owner), tree(other.tree), body(other.body), sticky(other.sticky),
			  flags(other.flags) {
			if (owner != nullptr)
				owner->retain();
		}
		function_definition(function_definition&& other) noexcept
			: owner(other.owner), tree(other.tree), body(other.body), sticky(other.sticky),
			  flags(other.flags) {
			other.owner = nullptr;
		}
		function_definition& operator=(function_definition other) noexcept {
			std::swap(owner, other.owner);
			tree = other.tree;
			body = other.body;
			sticky = other.sticky;
			flags = other.flags;
			return *this;
		}
		~function_definition() {
			if (owner != nullptr)
				owner->release();
		}
		// True when no other reference shares the body - when THIS one going away
		// frees it.
		[[nodiscard]] bool last_reference() const noexcept {
			return owner != nullptr && !owner->shared();
		}

		syntax::owned_subtree* owner = nullptr;
		const syntax::tree* tree = nullptr;
		syntax::node_index body = syntax::no_node;
		// The sticky emulation it was defined under (#286), 0 for none, and
		// zsh's function flags (function_flag). Both in the padding after
		// `body`: a definition is the size it was, and a call tests the two
		// with one load.
		uint16_t sticky = 0;
		uint16_t flags = 0;
	};
	// The file the function was defined in, for `whence -v`; empty for one
	// typed at a prompt.
	[[nodiscard]] std::string_view function_file(const function_definition& def) const noexcept;
	// zsh's per-function flags (`functions -t`, `autoload`), kept beside the
	// sticky emulation so a call that has neither pays one test for both.
	enum function_flag : uint16_t {
		function_traced = 1u << 0,        // `functions -t`: runs under xtrace
		function_traced_local = 1u << 1,  // `functions -T`: the same, zsh's local form
		function_undefined = 1u << 2,     // an autoload stub not loaded yet
		function_reads_pid = 1u << 3,     // the body asks which process it is in (names_own_pid)
	};
	// Sets and clears `function_flag` bits on `name`'s definition; false when
	// there is no such function.
	bool set_function_flags(std::string_view name, uint16_t set, uint16_t clear);
	// Says which file `name` came from, empty for none: a stub's to come, and
	// what `functions -c` copied.
	void set_function_file(std::string_view name, std::string_view file);
	// `name`'s text is a file's with a header line before it: its lines are the file's.
	void uncount_header_line(std::string_view name);
	static_assert(sizeof(function_definition) == 3 * sizeof(void*));

	// A redefinition replaces the previous body, which is what POSIX requires and
	// what makes reloading an rc file work. `body` is a node of `t`, and is COPIED:
	// neither needs to outlive this call.
	// `sticky` is the sticky emulation it runs under (#286), 0 for none.
	void define_function(std::string_view name, const syntax::tree& t,
	                     syntax::node_index body, uint32_t sticky = 0);
	// nullptr when there is no such function. The result is a POINTER INTO the
	// table, so a caller that runs the body must take a copy first: the body may
	// redefine the function, and an insertion rehashes. The copy is also what keeps
	// the body alive if the call replaces or unsets it.
	[[nodiscard]] const function_definition* lookup_function(std::string_view name) const;
	// The function a command the search does not find runs: zsh's
	// command_not_found_handler, or bash's command_not_found_handle.
	[[nodiscard]] const char* not_found_function() const noexcept {
		return _emulation.shell == emulation::bash ? "command_not_found_handle"
		                                           : "command_not_found_handler";
	}
	[[nodiscard]] const function_definition* not_found_handler() const {
		return lookup_function(not_found_function());
	}
	[[nodiscard]] bool has_function(std::string_view name) const {
		return lookup_function(name) != nullptr;
	}
	// POSIX: `unset -f` on a name that is not a function is not an error, so there
	// is nothing to report and nothing to return.
	void unset_function(std::string_view name);

	// --- traps and zsh's TRAPxxx functions -------------------------------------
	//
	// THE ONE DOOR FOR A TRAP CHANGE: `trap`, a TRAPxxx function's definition and
	// its removal all come through here, so LOCAL_TRAPS, the function a `trap`
	// replaces and the call a zsh EXIT trap belongs to are decided in one place.
	enum class trap_change : uint8_t { reset, ignore, command };
	// True in the parent a lazy fork left (note_unscoped): nothing changed.
	bool change_trap(int signo, trap_change what, std::string_view command = {});
	// bash's DEBUG trap around a function call or a `.` script (#428):
	// signal_state's hide and unhide, saved first inside a layer.
	void hide_trap(int condition, signal_state::hidden_trap& out);
	void unhide_trap(int condition, signal_state::hidden_trap& in);
	// zsh's TRAPxxx: the condition a function of this name is the trap for, -1
	// for a name that is not one: TRAPZERR, TRAPEXIT, TRAPINT and the rest.
	[[nodiscard]] static int trap_function_condition(std::string_view name) noexcept;
	// `TRAP` and the condition's name: the function a function trap calls.
	[[nodiscard]] lesh::tl::string trap_function_name(int signo) const;
	// zsh's endtrapscope: an EXIT trap the returning call set is taken by the
	// return, after the call's other traps are put back, for the executor to run
	// - a command, or the TRAPEXIT function it had, no longer in the table.
	struct taken_exit_trap {
		bool function = false;
		lesh::tl::string command;
		function_definition definition;
	};
	// True once, after a return took one.
	[[nodiscard]] bool take_function_exit_trap(taken_exit_trap& out) noexcept;

	// Every function's name, sorted, for the completer's enumeration read
	// (#139, spec 6.9). Sorted for the same reason `aliases()` and `variables()`
	// are: the map is unordered and a stable order is what makes a listing
	// reproducible.
	//
	// NAMES ONLY, and deliberately: the bodies are trees this state keeps alive
	// and the caller is on the other side of a thread boundary, so what crosses
	// is a copy of the names and nothing that points back in here.
	[[nodiscard]] lesh::tl::vector<std::string_view> function_names() const;

	// What the function table holds on the heap, bodies and all. Proportional to
	// the functions defined and NOTHING ELSE: no command's tree or text is kept
	// once it has run (#234).
	[[nodiscard]] size_t function_storage_bytes() const noexcept;

	// What a SUBSHELL changes about the state it was forked from, in ONE place.
	//
	// The traps reset to default (except those set to ignore, which stay ignored),
	// and the trap action's entry status goes away: a subshell is a new execution
	// environment, so an `exit` inside one reports ITS last command rather than the
	// command the enclosing trap interrupted. exit-p.tst's 'default exit status in
	// subshell in signal trap' is precisely that case - `trap '((exit 2); exit);
	// echo $?' INT` prints 2 - and it regressed the moment the entry status was
	// added without this, because the child inherited a value that stopped applying
	// to it. Two facts about one event, so they live in one call.
	void enter_subshell(bool pipeline_stage = false) {
		_signals.reset_for_subshell(pipeline_stage);
		_trap_entry_status.reset();
		++_subshell_forks;
		note_context_change();
		monitor_is_the_shells();
		// A THIRD: A SUBSHELL HANDS THE TERMINAL TO NOBODY. The fd is what gates
		// the handoff in `spawn`, so `nvim &` cannot take the terminal from the
		// editor. A child that is part of a foreground job took the terminal for
		// the job's group before this (join_job), and what it runs is in that
		// group (#275).
		_tty_fd = -1;

		// A FOURTH FACT (#202, the question #199
		// recorded): A CHILD COOPERATES WITH NOBODY.
		//
		// `_cooperation` is a pointer into the PARENT's host, and `fork()` copies
		// it. While the only implementation was the static no-op that could not
		// matter; the moment a real host is installed it does, because a forked
		// non-exec child - a subshell, `&` on shell code, a non-external pipeline
		// stage, a command substitution - goes on running shell code and reaches a
		// command boundary at every command it runs. Left inherited, the child
		// would call into an object describing its parent's session: a scheduler
		// whose fibers do not exist in this address space in any runnable sense, a
		// terminal it does not own, and a queue whose other end is a process that
		// will never read it.
		//
		// UNCONDITIONAL: nothing a child can do makes its parent's host the right
		// thing to talk to.
		//
		// WHERE THIS IS NOT ENOUGH, written down rather than discovered later: the
		// child of an `exec`less fork whose parent installed a host is covered
		// because every such fork runs through this function (executor.cpp's two
		// `enter_subshell` call sites plus `run_pipeline`'s). A future fork site that
		// runs shell code WITHOUT calling `enter_subshell` would inherit the pointer,
		// and the fix then is to call this, not to null-check at the boundary.
		_cooperation = &noop_cooperation();
		// A FIFTH (#368): the child is not the main shell, whose exit is the one
		// that runs `zshexit`.
		_in_subshell = true;
		tl::memory_limit::forked();
		// A SIXTH (#316): the parent's own write ends - a Lua job's stdin pipe -
		// are closed, or a subshell that never execs would keep them open and
		// the job's program would see no EOF until it ended.
		if (_parent_fd_count != 0)
			close_parent_fds();
	}

	// THE PARENT'S PRIVATE DESCRIPTORS (#316): ones close-on-exec cannot keep
	// out of a child that does not exec. Held while open, released just before
	// the holder closes them; `enter_subshell` closes whatever is held. A full
	// table holds nothing more, which is the behaviour before this table.
	void hold_parent_fd(int fd) noexcept {
		for (int& each : _parent_fds)
			if (each < 0) {
				each = fd;
				++_parent_fd_count;
				return;
			}
	}
	void release_parent_fd(int fd) noexcept {
		for (int& each : _parent_fds)
			if (each == fd) {
				each = -1;
				--_parent_fd_count;
				return;
			}
	}

	[[nodiscard]] signal_state& signals() noexcept { return _signals; }
	[[nodiscard]] const signal_state& signals() const noexcept { return _signals; }

	[[nodiscard]] bool interactive() const noexcept { return _interactive; }
	// Told to the signal state as well, because POSIX scopes "a signal ignored on
	// entry cannot be trapped" to a NON-interactive shell and signal_state has to
	// answer that on its own - see signal_state::cannot_be_trapped. Setting one and
	// not the other would silently make an interactive shell untrappable.
	void set_interactive(bool v) noexcept {
		_interactive = v;
		note_context_change();
		_signals.set_interactive(v);
	}

	// THE TERMINAL THIS SHELL MANAGES (#158 decision 6, #159), or -1 for a shell
	// that manages none.
	//
	// A `dup` of the tty taken once at interactive startup; NON-OWNING here, like
	// the binding console below - the interactive wiring site (src/main.cpp) took
	// it and closes it. Two things follow from it being a saved dup rather than
	// fd 0. It is still a terminal in a child whose stdin has been replaced by a
	// pipe, which is exactly when the handoff runs; and it survives `exec 3>&-`
	// and friends, because it lives above the descriptors shell code can name.
	//
	// -1 IS THE GATE, and it is the only one the runtime asks. A non-interactive
	// shell never sets it, so every tty syscall added by #159 is skipped by
	// construction rather than by an `interactive()` test repeated at each site;
	// and `enter_subshell` clears it for every child but a foreground `( )`, which
	// is what scopes the handoff to foreground jobs. See the note there for why
	// that one child is the exception and why a pipeline stage is not.
	void set_tty_fd(int fd) noexcept {
		_tty_fd = fd;
		note_context_change();
	}
	[[nodiscard]] int tty_fd() const noexcept { return _tty_fd; }

	// The shell's ends of the last `coproc`'s pipes, -1 when none is running:
	// the one zsh's `>&p`, `print -p` and `read -p` write and read. Owned by
	// the executor, which closes them when the next coproc starts.
	struct coprocess_fds {
		int read = -1;   // the coprocess's standard output
		int write = -1;  // its standard input
	};
	[[nodiscard]] coprocess_fds& coprocess() noexcept { return _coprocess; }

	// Whether a child this shell forks gets a process group of its own (#237,
	// #304).
	//
	// ONLY UNDER JOB CONTROL, and lesh's job control is the interactive session's:
	// the host turns this on where it takes the terminal (`start_job_control`)
	// and off where it gives it back. POSIX: a shell without job control - every
	// script, `-c` and `-i` on a pipe, and `set -m` is inert (ADR-0001) - creates
	// no process groups, so each child it runs, foreground or `&`, a pipeline
	// stage or a `( )`, stays in the shell's own group. That is what dash, bash
	// and zsh do, and it is what makes a terminal Ctrl-C reach the command a
	// script is waiting on and a `killpg` of a script reach its children.
	//
	// AND NEVER INSIDE A COMMAND SUBSTITUTION, even under job control. A `$( )`
	// child stays in the group of the shell that forked it - which at a prompt is
	// the terminal's foreground group - and so does everything it runs,
	// pipelines and subshells included. Measured on this machine over a pty,
	// `ps -o pgid,tpgid` from inside `$(cmd)`, `$(cmd | cat)` and `$( (cmd) )`:
	// zsh and bash both report the interactive shell's own pgid for every one,
	// and that is what lets `$(atuin search -i)` and `$(... | fzf)` read the
	// terminal. A group of its own made the child a background job: `x=$(head
	// -1)` at the prompt failed with EIO, and atuin's stock widget hung on a
	// stopped `stty`. Turned off once, in the substitution's child, and
	// inherited by fork from there: nothing inside a substitution can form a
	// group again, which is the whole of what zsh does. It does not touch
	// `_tty_fd`: the child is still detached and hands the terminal to nobody -
	// it simply never left the group that has it.
	void set_forms_process_groups(bool v) noexcept { _forms_process_groups = v; }
	// `monitor` in a subshell: zsh turns it off there, bash and dash go on
	// saying what the shell above has.
	void monitor_is_the_shells() noexcept {
		if (opts().monitor && like_zsh()) [[unlikely]]
			mutable_opts().monitor = false;
	}
	[[nodiscard]] bool forms_process_groups() const noexcept { return _forms_process_groups; }
	// `set -m` and `set +m` in the bash and sh presets (#275): job control on or
	// off, in a script too. The terminal is the controlling one, and only while
	// this shell's group has it.
	void set_job_control(bool on) noexcept;

	// The terminal modes the shell gives a command (#275), which come back when
	// a job stops and leaves its own. Non-owning; null without a host, and
	// `c_cflag` is 0 until the host has read them.
	void set_shell_modes(struct termios* modes) noexcept { _shell_modes = modes; }
	[[nodiscard]] const struct termios* shell_modes() const noexcept { return _shell_modes; }
	// The line typed at the prompt runs with ICANON off, for the sake of what is
	// typed ahead (#500): see `ui::terminal::line_editing_withheld`.
	[[nodiscard]] bool line_editing_withheld() const noexcept;
	// A builtin had ICANON off and is about to put it on again, or the shell is
	// about to become `exec`'s command: whether it stays off, because something is
	// queued. Asked of a terminal without ICANON, and never at a script's.
	[[nodiscard]] bool keeps_line_editing_off(int tty) noexcept;

	// Whether an external command that needs no terminal handoff may start with
	// `posix_spawn` instead of fork and exec (#290). True unless the process was
	// started with `LESH_SPAWN=fork`, which sends every command down the fork
	// lane: the bisect switch, as `LESH_EXECUTION=inline` is for the fiber.
	// Read once, in the constructor; a forked child inherits the answer.
	void set_spawns_without_fork(bool v) noexcept { _spawns_without_fork = v; }
	[[nodiscard]] bool spawns_without_fork() const noexcept { return _spawns_without_fork; }
	// Whether the last command of `lesh -c` may replace the shell (#420). True
	// unless the process was started with `LESH_LAST=wait`, which puts it back
	// on a spawn (or fork) and a wait: the bisect switch for #420. Read once, in
	// the constructor.
	[[nodiscard]] bool last_in_place() const noexcept { return _last_in_place; }
	// Whether a `$( )` whose body body_fits_layer accepts runs in a layer of
	// this process (#331 phase 3). True unless the process was started with
	// `LESH_SUBSHELL=fork`, the bisect switch for the layer, independent of
	// LESH_SPAWN (owner decision 4). Read once, in the constructor. At a prompt it
	// also makes the last stage of every pipeline a process again (#523).
	void set_subshells_in_layer(bool v) noexcept { _subshells_in_layer = v; }
	[[nodiscard]] bool subshells_in_layer() const noexcept { return _subshells_in_layer; }

	// Where a builtin's standard output goes while a `$( )` runs it in this
	// process (#291), or null for stdout. Read through output_sink by the
	// builtins that may run that way; set and cleared by the executor around
	// exactly one of them.
	void set_captured_output(lesh::tl::string* into) noexcept {
		if (into != _captured_output) {
			_captured_output = into;
			note_context_change();
		}
	}
	[[nodiscard]] lesh::tl::string* captured_output() const noexcept { return _captured_output; }

	// --- the builtin context (#433) ----------------------------------------------
	//
	// WHAT EVERY EXTENSION BUILTIN IS HANDED (builtin_context.h): the kinds of
	// its three streams and where its stdout goes, the terminal's size and
	// colour, the shell's own facts. PREPARED HERE AND REFRESHED ON CHANGE, never
	// built per call: everything that can move what it says bumps one
	// generation - a capture set or cleared (set_captured_output), an fd 0-2
	// redirection or its restore (the executor), a layer entered or left, a
	// fork's child, an option, an emulation, a write of TERM, COLORTERM,
	// NO_COLOR, CLICOLOR, CLICOLOR_FORCE, LANG, LC_ALL, LC_CTYPE, HOME, PWD or
	// SHLVL (write_hooks::is_context_setting) - and a call refreshes only when
	// the generation, or the line editor's resize count, moved since the last
	// one. A builtin call with nothing changed costs two compares.
	[[nodiscard]] const builtin_context& builtin_context_for_call() {
		if (_context_built != _context_generation ||
		    (_resize_counter != nullptr && *_resize_counter != _context_resizes)) [[unlikely]]
			refresh_builtin_context();
		return _builtin_context;
	}
	// THE BUILTIN ABOUT TO RUN HAS FD 0 FOR ITSELF (#388): it is a stage of a
	// pipeline and nothing else, so nobody reads the pipe after it. Said by the
	// executor around the call, and taken by the one builtin it is said to, an
	// extension's or `read` (#508): what that one runs in turn shares the pipe
	// with it.
	void set_private_input(bool on) noexcept { _private_input = on; }
	[[nodiscard]] bool take_private_input() noexcept {
		return std::exchange(_private_input, false);
	}
	// One more change for the next call to see.
	void note_context_change() noexcept { ++_context_generation; }
	// Moves with every move of fd 0, 1 or 2, among others.
	[[nodiscard]] uint64_t context_generation() const noexcept { return _context_generation; }
	// WHAT THE TERMINAL SAID (#410): the interactive session's probe names the
	// host (a LESH_HOST_*) and whether it draws 24-bit colour. Until then the
	// context reads the environment, as every non-interactive shell does.
	void set_terminal_probe(uint8_t host, bool truecolor) noexcept {
		if (host == _probed_host && truecolor == _probed_truecolor)
			return;
		_probed_host = host;
		_probed_truecolor = truecolor;
		note_context_change();
	}
	// A nested builtin's caller gets its own facts back (run_extension); the
	// next call refreshes them.
	void restore_builtin_context(const builtin_context& outer) noexcept {
		_builtin_context = outer;
		_context_built = 0;
	}
	// How many refreshes there have been: a caller that must know whether a
	// nested builtin rebuilt the struct under it compares two of these.
	[[nodiscard]] uint64_t builtin_context_refreshes() const noexcept { return _context_refreshes; }
	// The line editor's SIGWINCH counter (#128's), installed by the session: a
	// resize moves it, and the next call reads the new size. Null in a shell
	// with no editor, where the size is the one read at the last refresh.
	void set_resize_counter(const volatile sig_atomic_t* counter) noexcept {
		_resize_counter = counter;
		note_context_change();
	}
	// The shell's side of an extension builtin call that cannot be forked out of
	// (#433): while one runs, a layer open at its start must not fork lazily -
	// the call's own frames are on this stack, and the parent of such a fork
	// would go on running them. What it does then runs unscoped in that layer
	// (mark_unscoped), as Lua's own state always does. Returns the floor before.
	[[nodiscard]] uint32_t raise_lazy_floor() noexcept {
		const uint32_t before = _lazy_floor;
		_lazy_floor = layer_depth();
		return before;
	}
	void restore_lazy_floor(uint32_t before) noexcept { _lazy_floor = before; }
	// Whether the innermost layer is above the floor, so it may fork lazily.
	[[nodiscard]] bool layer_above_lazy_floor() const noexcept { return layer_depth() > _lazy_floor; }

	// The keymap registry `bind` reaches, or null when there is no line editor
	// (#118, #134). NON-OWNING and per-shell: the interactive wiring site owns
	// the editing context and lends this view of it for the life of the session,
	// so ADR-0007's "everything has an owner that frees it" is answered on the
	// other side of the boundary. It lived at file scope in builtins.cpp until
	// the loop was wired up, which is what the note there said would happen.
	//
	// `binding_console` is declared in runtime/builtins.h and only pointed at
	// here, so this header stays free of it.
	void set_binding_console(binding_console* console) noexcept {
		_binding_console = console;
	}
	[[nodiscard]] binding_console* console() const noexcept { return _binding_console; }

	// The prompt registry a configuration builtin will reach, or null when there
	// is no line editor (#157, §6.10). Installed and taken away by the same owner
	// on the same terms as the binding console above - non-owning, per-shell,
	// alive for exactly as long as the session that lent it, and null in every
	// non-interactive shell.
	//
	// NOT THE PROMPT PROVIDER, which is leshper's own `prompt_source` and reads
	// `$PS1`. That one answers "what bytes is the prompt"; this one answers "what
	// is the prompt MADE OF", and §6.10 has the second superseding the first
	// rather than either growing into the other.
	void set_prompt_console(prompt_console* console) noexcept {
		_prompt_console = console;
	}
	[[nodiscard]] prompt_console* prompts() const noexcept { return _prompt_console; }

	// The line editor's buffer, as variables (#186), or null when there is no
	// line editor. Installed and taken away like the two consoles above. While
	// it is installed, `BUFFER`, `LBUFFER`, `RBUFFER` and `CURSOR` are answered
	// by it in `lookup` and `set` rather than by the variable table - see the
	// class in runtime/builtins.h.
	void set_editor_console(editor_console* console) noexcept {
		_editor_console = console;
		note_context_change();
	}
	[[nodiscard]] editor_console* editor() const noexcept { return _editor_console; }

	// lesh's history, for the verbs that import into it (#251), or null when
	// nothing installed one. Unlike the consoles above it is installed in BOTH
	// modes by `src/main.cpp`: an import is a file operation, and `lesh -c
	// 'leshper import atuin'` is as good a place to run it as the prompt.
	void set_history_console(history_console* console) noexcept {
		_history_console = console;
	}
	[[nodiscard]] history_console* history() const noexcept { return _history_console; }
	// The visited-directory store `z` asks (#251), or null when there is no
	// interactive host. Installed and taken away like the three consoles above.
	void set_directory_console(directory_console* console) noexcept {
		_directory_console = console;
	}
	[[nodiscard]] directory_console* directories() const noexcept { return _directory_console; }
	// The Lua config's door (#277), or null when nothing installed one.
	// Installed in BOTH modes, the history console's way: a check reads files
	// and applies nothing, so `lesh -c 'leshper lua check'` is a fine place for it.
	void set_lua_console(lua_console* console) noexcept { _lua_console = console; }
	[[nodiscard]] lua_console* lua() const noexcept { return _lua_console; }

	// --- the command hash table (#254) -----------------------------------------
	//
	// Where `$PATH` found each external command this shell ran; see
	// runtime/command_hash.h. Copied into every forked child with the rest of
	// this object, which is what lets the child exec a remembered pathname.
	[[nodiscard]] command_hash& commands() noexcept { return _commands; }
	[[nodiscard]] const command_hash& commands() const noexcept { return _commands; }
	// The spawn lanes' PRIVATE search cache (#425): where `$PATH` found `name`,
	// kept apart from `commands()` so `hash` never lists what a pipeline stage or a
	// `$( )` ran, as a forked child's copy never did. A visible-table hit is the
	// caller's to use first. Emptied when the visible table is (`hash -r`, a PATH
	// change) and keyed on the PATH it was filled under; an entry whose file has
	// gone is dropped and searched afresh. Null when `name` is not on the path.
	[[nodiscard]] const char* lane_command(std::string_view name, std::string_view path_value);
	// `$PATH`, or the default the command search uses when it is unset.
	[[nodiscard]] std::string_view search_path() const {
		std::string_view value;
		return lookup("PATH", value) ? value : std::string_view{"/usr/bin:/bin"};
	}

	// --- cooperation (#199, step 1a of #145) -----------------------------------
	//
	// WHOEVER IS HOSTING THIS SHELL, and the third thing installed on the consoles'
	// terms above with ONE difference that decides the shape: it is NEVER NULL. See
	// runtime/cooperation.h for why - "nobody is waiting for a command boundary" is
	// a behaviour with an empty body, not an absence to be null-checked at a call
	// site inside the command loop.
	//
	// NON-OWNING and per-shell, like the consoles: the interactive wiring site owns
	// the host and lends this view of it for the life of the session. A shell nobody
	// installed anything on - `lesh -c`, a script, a unit test - keeps
	// `noop_cooperation()`, which has static storage duration and nothing to free.
	//
	// A REFERENCE parameter rather than a pointer, so there is no spelling for
	// installing null. Taking it away again is `set_cooperation(noop_cooperation())`
	// and reads as what it is.
	//
	// AND A FORKED CHILD COOPERATES WITH NOBODY (#202, answering the question #199
	// recorded here). `enter_subshell` resets this to `noop_cooperation()` for
	// every subshell, beside the `_tty_fd` clear it already did for the same class of
	// reason - see the argument there. So a `( )`, an `&`, a `$( )` and a pipeline
	// stage all run their shell code cooperating with nobody, which is what a
	// non-interactive shell does anyway.
	void set_cooperation(runtime::cooperation& host) noexcept { _cooperation = &host; }
	[[nodiscard]] runtime::cooperation& cooperation() const noexcept { return *_cooperation; }

	// --- extension builtins (#165) ---------------------------------------------
	//
	// THE SECOND BUILTIN TABLE, and the first restructuring of `src/runtime/`
	// before #93. The two `constexpr` tables in runtime/builtins.{h,cpp} are
	// cross-checked by a `static_assert` and have no runtime registration at all,
	// which is exactly what keeps them trustworthy; and `runtime` must not include
	// `leshnici`. So the shipped extension set arrives the way the two consoles
	// above do - declared here, filled in at the wiring site that links both, and
	// BORROWED: `install_builtins` hands over a view of a `constexpr` array with
	// static storage duration, so ADR-0007's "everything has an owner that frees
	// it" is answered by there being nothing to free.
	//
	// EMPTY BY DEFAULT. A shell nobody installed anything on - a unit test's, a
	// tool's - has the core set and only the core set, the same way an engine
	// built by a test is the bare seven-module one (#163).
	//
	// CORE WINS ON COLLISION, and the refusal is at INSTALL time rather than at
	// lookup time: a table naming `cd` is rejected whole, reported once at
	// startup, and the shell runs with the core set. Deciding it per lookup would
	// mean a name that shadows nothing today starts shadowing the day the core
	// grows it, which is the kind of drift #35's static_assert exists to make
	// impossible one layer down.
	//
	// Returns false when a name collides; the table is not installed and the
	// caller reports. Defined in builtins.cpp, where `kBuiltinRegistry` is - the
	// same place `classify_builtin` is defined and for the same reason.
	//
	// `for_packs`: rows that are there only while an alias pack wants them (#519),
	// so that no command word is compared with them before.
	[[nodiscard]] bool set_extension_builtins(std::span<const extension_builtin> table,
	                                          std::span<const extension_builtin> for_packs);
	[[nodiscard]] bool set_extension_builtins(std::span<const extension_builtin> table);
	// Those rows while they are there, for a shell with the rest turned off.
	[[nodiscard]] std::span<const extension_builtin> pack_builtins() const noexcept;
	[[nodiscard]] std::span<const extension_builtin> extension_builtins() const noexcept;

	// A ROW ADDED ONE AT A TIME (#260), `lesh_builtin_register`'s body: MERGED
	// with the shipped table rather than replacing it. The registered row wins
	// over a shipped one of the same name - it is the user's - and
	// `remove_extension_builtin` puts the shipped one back. The table above is
	// then a merged view this state owns: the registered rows first, the
	// shipped ones they do not shadow after. LESH_OK, LESH_ERR_REFUSED for a
	// core name; the name is copied.
	[[nodiscard]] std::int32_t add_extension_builtin(std::string_view name, lesh_builtin_fn fn,
	                                                 void* userdata);
	[[nodiscard]] bool remove_extension_builtin(std::string_view name);
	// `lesh_builtin_set_help` (#422): false when no row is registered under
	// `name`.
	[[nodiscard]] bool set_extension_help(std::string_view name, lesh_builtin_help_fn fn,
	                                      void* userdata);
	// The row `add_extension_builtin` registered under `name`, or null - a
	// shipped row is not one (#277's reload, `lesh_builtin_lookup`).
	[[nodiscard]] const extension_builtin* registered_builtin(std::string_view name) const noexcept;

	// --- hooks (#260) ---------------------------------------------------------
	//
	// `lesh_hook_add`'s subscribers, per event. `hooked(event)` is the whole cost
	// of an event site nobody subscribed to: one load and a compare, before any
	// event is built. `run_hooks` calls each subscriber in order; one may add or
	// remove subscribers while it runs (see `lesh_hook_remove`).
	[[nodiscard]] bool hooked(std::uint32_t event) const noexcept {
		return event < kHookEvents && _hook_counts[event] != 0;
	}
	[[nodiscard]] std::int32_t add_hook(std::uint32_t event, lesh_hook_fn fn, void* userdata,
	                                    std::uint64_t& id_out);
	[[nodiscard]] bool remove_hook(std::uint64_t id) noexcept;
	void run_hooks(const lesh_hook_event& event);
	static constexpr std::uint32_t kHookEvents = 7;

	// THE ZSH HOOK FUNCTIONS (#260): whether `preexec`, `precmd`, `chpwd`,
	// `periodic` or `zshexit` is defined, kept as a bit each by `define_function`
	// and `unset_function`, so the event site asks a flag rather than the
	// function table.
	enum class hook_function : std::uint8_t {
		preexec = 1, precmd = 2, chpwd = 4, periodic = 8, zshexit = 16,
		zsh_directory_name = 32  // called for a name, not run as a hook (#347)
	};
	[[nodiscard]] bool has_hook_function(hook_function which) const noexcept {
		return (_hook_functions & static_cast<std::uint8_t>(which)) != 0;
	}
	// AND THEIR ARRAYS (#368), `precmd_functions` and the rest: a bit each,
	// set by every Array write to the name (`array_target`, the one door) and
	// cleared by `forget_hook_array` once a top-level run finds it empty. So the
	// bit says "may be non-empty", and a shell that never wrote one asks nothing.
	[[nodiscard]] bool has_hook_array(hook_function which) const noexcept {
		return (_hook_arrays & static_cast<std::uint8_t>(which)) != 0;
	}
	void forget_hook_array(hook_function which) noexcept {
		_hook_arrays &= static_cast<std::uint8_t>(~static_cast<std::uint8_t>(which));
	}
	// The function, its array, or both: the whole cost of a hook site nobody
	// uses is this one test.
	[[nodiscard]] bool has_hook(hook_function which) const noexcept {
		return ((_hook_functions | _hook_arrays) & static_cast<std::uint8_t>(which)) != 0;
	}
	// The hook's name, `chpwd` for chpwd; its array is that plus `_functions`.
	[[nodiscard]] static std::string_view hook_name(hook_function which) noexcept;

	// WHAT RUNS A HOOK (#368): zsh's callhookfunc - the function, then each
	// function its array names - needs the executor, and `cd` is a builtin
	// that only has the state. The executor installs itself; the state only
	// points at it.
	// What a trap that ran during a wait for input makes of the wait. `ends`:
	// the command is over with what it has, status 1. `leaves`: it is over with
	// nothing done, and its status is `last_status()`.
	enum class trap_in_wait : std::uint8_t { goes_on, ends, leaves };
	// One job as the state's readers see it (#275).
	struct job_row {
		uint32_t number = 0;
		bool stopped = false;
		lesh::tl::string text;
		lesh::tl::string state;  // `$jobstates`'s
		lesh::tl::string directory;
	};
	enum class list_text : uint8_t { assigned, failed, no_list };
	class hook_runner {
	public:
		// True when the shell is leaving from inside a hook: `exit`, or errexit.
		virtual bool run_hook(hook_function which, std::span<const std::string_view> args) = 0;
		// PROMPT_SUBST (#370): `text` with its parameters, command
		// substitutions and arithmetic expanded as a here-document body is,
		// into `out`. False when the expansion failed. `$?` is the same after.
		virtual bool substitute_prompt(std::string_view text, lesh::tl::string& out) {
			(void)text;
			(void)out;
			return false;
		}
		// A user math function's shell function, run with `args` (#444).
		virtual math_call_end run_math_function(const math_function& f,
		                                        std::span<const lesh::tl::small_string> args) {
			(void)f;
			(void)args;
			return math_call_end::no_shell_function;
		}
		// `test -v operand` as `[[ -v ]]` answers it; `aborted` when it could not.
		virtual bool is_variable_set(std::string_view operand, bool& aborted) {
			(void)operand;
			(void)aborted;
			return false;
		}
		// Shell code a builtin runs as part of its own work (#372). False when
		// the shell is leaving from inside it. `status` gets the code's own.
		virtual bool run_in_builtin(std::string_view code, int* status) {
			(void)code;
			(void)status;
			return true;
		}
		// zsh_directory_name's answer to `d` and a path (#347): the name, and the
		// length of what it names. Empty for none.
		virtual void name_of_directory(std::string_view path,
		                               lesh::tl::vector<lesh::tl::small_string>& answer) {
			(void)path;
			(void)answer;
		}
		// A function a builtin calls (#488: `zle WIDGET`), with the status it
		// returned. False when the line is over: `exit`, an interrupt, FUNCNEST.
		virtual bool call_function(std::string_view name, std::span<const std::string_view> args,
		                           int& status) {
			(void)name;
			(void)args;
			(void)status;
			return true;
		}
		// zsh's %j (#370): jobs that have not ended.
		[[nodiscard]] virtual std::size_t live_jobs() const { return 0; }
		// Those jobs (#275), for `$jobstates` and its like and for what `kill`,
		// `fg` and `%` complete to.
		virtual void list_jobs(lesh::tl::vector<job_row>& out) const { (void)out; }
		// `kill %n`: the signal sent, or the complaint made. Its status.
		virtual int signal_job(const char* spec, int signo) {
			(void)spec;
			(void)signo;
			return 1;
		}
		// The lazy fork (#331 phase 4): see note_unscoped. True in the parent,
		// which abandons the layer's body.
		virtual bool fork_out_of_layer(unscoped why) {
			(void)why;
			return false;
		}
		// Runs the traps of the signals that came while a builtin waits for
		// input (#472): see trap_in_wait. `break` and `continue` in bash are
		// held until end_wait.
		virtual trap_in_wait run_traps_in_wait() { return trap_in_wait::goes_on; }
		virtual void end_wait() {}
		// A trap on SIGCHLD was set (#531): it does not hear of a job that has
		// ended already.
		virtual void sigchld_trap_set() {}
		// The last stage of a pipeline at a prompt (#523), which the shell runs:
		// its pipe is at its end, true when a stage before it had news to look
		// at; and the terminal, which those stages have, for a read of the
		// shell's own. False when there is nothing to take.
		virtual bool stage_input_ended() { return false; }
		virtual bool take_stage_terminal() { return false; }
		virtual void give_stage_terminal_back() {}
		// The elements a subscript with search flags names, as an assignment to it
		// would find them. False when it was refused, and reported.
		virtual bool find_subscript(std::string_view name, std::string_view text, int64_t& first,
		                            int64_t& last, bool& range) {
			(void)name, (void)text, (void)first, (void)last, (void)range;
			return false;
		}
		// The text a subscript with flags selects, for arithmetic.
		virtual bool read_searched(std::string_view name, std::string_view subscript,
		                           lesh::tl::string& found) {
			(void)name, (void)subscript, (void)found;
			return false;
		}
		// A subscript a builtin or a nameref holds as text, expanded as the word
		// of an assignment. False when the expansion failed.
		virtual bool expand_subscript(std::string_view text, lesh::tl::string& out) {
			(void)text;
			(void)out;
			return false;
		}
		// `name=TEXT`, with `+=` for `append`, where TEXT is a list in
		// parentheses (#469).
		virtual list_text assign_list_text(std::string_view name, std::string_view text,
		                                   bool append) {
			(void)name;
			(void)text;
			(void)append;
			return list_text::no_list;
		}

	protected:
		~hook_runner() = default;
	};
	list_text assign_list_text(std::string_view name, std::string_view text, bool append) const {
		return _hook_runner != nullptr ? _hook_runner->assign_list_text(name, text, append)
		                               : list_text::no_list;
	}
	// The two prompt questions, through the runner when there is one.
	bool substitute_prompt(std::string_view text, lesh::tl::string& out) const {
		return _hook_runner != nullptr && _hook_runner->substitute_prompt(text, out);
	}
	[[nodiscard]] bool is_variable_set(std::string_view operand, bool& aborted) {
		return _hook_runner != nullptr && _hook_runner->is_variable_set(operand, aborted);
	}
	bool run_in_builtin(std::string_view code, int* status = nullptr) {
		return _hook_runner != nullptr && _hook_runner->run_in_builtin(code, status);
	}
	bool call_function(std::string_view name, std::span<const std::string_view> args, int& status) {
		return _hook_runner != nullptr && _hook_runner->call_function(name, args, status);
	}
	[[nodiscard]] std::size_t live_jobs() const {
		return _hook_runner != nullptr ? _hook_runner->live_jobs() : 0;
	}
	void list_jobs(lesh::tl::vector<job_row>& out) const {
		if (_hook_runner != nullptr)
			_hook_runner->list_jobs(out);
	}
	int signal_job(const char* spec, int signo) {
		return _hook_runner != nullptr ? _hook_runner->signal_job(spec, signo) : 1;
	}
	// %h's number (#370): the event the next line will be, as the session
	// counts them. Zero in a script, as zsh's is.
	[[nodiscard]] std::uint64_t history_event() const noexcept { return _history_event; }
	void set_history_event(std::uint64_t event) noexcept { _history_event = event; }
	[[nodiscard]] hook_runner* exchange_hook_runner(hook_runner* runner) noexcept {
		hook_runner* const was = _hook_runner;
		_hook_runner = runner;
		return was;
	}
	[[nodiscard]] trap_in_wait run_traps_in_wait() {
		return _hook_runner != nullptr ? _hook_runner->run_traps_in_wait() : trap_in_wait::goes_on;
	}
	void note_sigchld_trap() {
		if (_hook_runner != nullptr)
			_hook_runner->sigchld_trap_set();
	}
	void end_wait() {
		if (_hook_runner != nullptr)
			_hook_runner->end_wait();
	}
	bool stage_input_ended() {
		return _hook_runner != nullptr && _hook_runner->stage_input_ended();
	}
	bool take_stage_terminal() {
		return _hook_runner != nullptr && _hook_runner->take_stage_terminal();
	}
	void give_stage_terminal_back() {
		if (_hook_runner != nullptr)
			_hook_runner->give_stage_terminal_back();
	}
	// Runs the hook when it has a function or an array, one flag test when not.
	// True when the shell is leaving from inside it, with `last_status()` the
	// status it leaves with: a builtin that ran it answers that, not its own.
	bool run_hook(hook_function which, std::span<const std::string_view> args = {}) {
		if (has_hook(which) && _hook_runner != nullptr) [[unlikely]]
			return _hook_runner->run_hook(which, args);
		return false;
	}
	// A forked child running shell code (`enter_subshell`): not the main shell,
	// so not the one `zshexit` belongs to.
	[[nodiscard]] bool in_subshell() const noexcept { return _in_subshell; }

	// Whether the extension table is CONSULTED. `set -o leshnici`, default on iff
	// the shell is interactive (src/main.cpp), so the conformance corpus - which
	// is non-interactive throughout - never sees a name that is not POSIX's.
	//
	// A method rather than `opts().leshnici` at each site, because every reader of
	// it is asking one question and it should have one spelling: an extension
	// builtin is visible when there is a table AND the option is on.
	[[nodiscard]] bool extension_builtins_enabled() const noexcept {
		return _options.leshnici && _extension_builtin_count != 0;
	}

	// `-o sound` as every door reads it (#416): wanted AND supported. The
	// first read where it is wanted runs the sound engine's detection, once
	// per process (src/sound/engine.h); `set -o` and `setopt` with no operand
	// list what is held and detect nothing.
	[[nodiscard]] bool sound_on() const noexcept;
	// The same answer, and where there is no support the held value is turned
	// off too, so the listings agree from then on. What `sound` and
	// `lesh.sound` ask before every call.
	[[nodiscard]] bool sound_enabled() noexcept;
	// Whether turning `sound` on is refused: it is off now and the platform
	// has no audio device. Asking detects; turning it off is never refused.
	[[nodiscard]] bool sound_refused(bool enable) const noexcept;

private:
	struct variable {
		variable() = default;
		// From a view, so a new entry's value is built IN the map's node, copied
		// once from the caller's bytes rather than through a temporary (#276).
		variable(std::string_view v, bool exported_, bool readonly_ = false, bool assigned_ = true)
			: value(v), exported(exported_), readonly(readonly_), assigned(assigned_) {}
		lesh::tl::small_string value;
		bool exported = false;
		bool readonly : 1 = false;
		// What only a listing and `${(t)x}` read (display_flags), beside it.
		uint8_t display : 4 = 0;
		// `readonly x` or `export x` on an unset x creates the entry to hold the
		// flag without creating the variable. lookup() reports it as absent, and
		// the environment block leaves it out - otherwise `export x` would send an
		// empty x to every child, which dash does not (#71).
		bool assigned = true;
		// `typeset` attributes (#285), in the byte of padding after the flags.
		// With any of kValueAttributes set, `_attribute_extras` has an entry.
		uint8_t attrs = 0;
		origin where{};
		// Which `_arrays` entry holds this name's elements, plus one; zero is a
		// scalar (#283). In the padding after `where`: see the assert below.
		uint32_t array_slot = 0;
	};
	// SCALARS PAY NOTHING FOR ARRAYS: the slot sits in padding the struct had
	// anyway. Against a mirror rather than a literal, because the string's size
	// is the library's (24 on libc++, 32 on libstdc++).
	struct variable_without_arrays {
		lesh::tl::small_string value;
		bool exported;
		bool readonly : 1;
		uint8_t display : 4;
		bool assigned;
		origin where;
	};
	static_assert(sizeof(variable) == sizeof(variable_without_arrays),
	              "an array slot and the attributes must not grow the scalar variable");
	// bash's nameref (nameref.cpp): these two bits on a variable that is not
	// assigned, with attr_lower for the nameref's own -r.
	static constexpr uint8_t kNameref = attr_tied | attr_unique;
	[[nodiscard]] static bool is_nameref(const variable& v) noexcept {
		return (v.attrs & ~attr_lower) == kNameref && !v.assigned && v.array_slot == 0;
	}
	// The funnel's work before a write: the name to write, its binding saved.
	[[nodiscard, gnu::noinline, gnu::cold]] std::string_view before_write(std::string_view name);
	[[nodiscard, gnu::noinline, gnu::cold]] bool lookup_reference(std::string_view name,
	                                                              std::string_view& value) const;
	// The same for peek_value, where `a[@]` is an Array: no short lane takes it (#471).
	[[nodiscard, gnu::noinline, gnu::cold]] bool peek_reference(std::string_view name,
	                                                            parameter_value& out) const;
	// The refusal was reported where it happened.
	static void refusal_was_reported() noexcept;

	// What a variable with value attributes keeps beside it (#285): the text as
	// assigned, and the justification width. Keyed by name, and touched only
	// when the variable's attribute byte says there is something here.
	struct attribute_extra {
		lesh::tl::small_string raw;
		uint32_t width = 0;
		// A numeric variable's form: 0 an integer, 'e' `typeset -E`, 'f'
		// `typeset -F`, with its precision, 0 for zsh's ten.
		char numeric_kind = 0;
		uint8_t precision = 0;
		// An integer's output base, `typeset -i N` or its first constant's; 0
		// while it has none, and below 0 one shown without its prefix.
		int8_t base = 0;
		// A FLOAT'S `raw` IS THE EIGHT BYTES OF ITS DOUBLE (#494), not text: they
		// fit in the string itself, so no other variable's entry is larger for it.
		bool holds_real = false;
		void keep(std::string_view text) {
			raw.assign(text);
			holds_real = false;
		}
		void keep(double value) {
			char bytes[sizeof value];
			std::memcpy(bytes, &value, sizeof value);
			raw.assign(std::string_view{bytes, sizeof bytes});
			holds_real = true;
		}
		[[nodiscard]] double real() const noexcept {
			double value;
			std::memcpy(&value, raw.data(), sizeof value);
			return value;
		}
		// The number as text that evaluates to it again: every digit of a double.
		[[nodiscard]] lesh::tl::small_string number_text() const;
		// A float's number in its form, before any width.
		[[nodiscard]] std::string_view float_form(std::span<char> text) const noexcept;
	};
	// A number is not what its variable's text reads as: a float was written
	// once, `$SECONDS` is one, or a width or a base without its prefix cut an
	// integer, which is arith_no_narrow too. None is ever taken back.
	enum : uint8_t {
		numbers_apart = 1,
		numbers_cut = 2,
		numbers_based = 4,  // some integer shows its base: `16#FF`
	};
	uint8_t _numbers = 0;
	// cbases and octalzeroes as the numbers with a base were last shown.
	uint8_t _bases_shown_for = 0;
	[[nodiscard]] uint8_t base_options() const noexcept {
		return static_cast<uint8_t>(((_recorded_mode & arith_c_bases) != 0 ? 1 : 0) |
		                            (_options.on(zsh_opt::opt::octalzeroes) ? 2 : 0));
	}
	void show_bases_again();
	[[gnu::cold, gnu::noinline]] void note_based(const attribute_extra& extra) noexcept;
	// read_integer for text that is no number: what an integer variable keeps.
	[[nodiscard, gnu::cold, gnu::noinline]] int64_t kept_integer(std::string_view name,
	                                                             bool& plain) const noexcept;
	// read_value's answer for a variable that keeps its number beside its text.
	void read_kept_number(std::string_view name, arith_value& value,
	                      std::string_view& expression) const;
	// Arithmetic's write to a float; false for anything else, unwritten.
	[[nodiscard]] bool store_float(std::string_view name, arith_value& value);
	// A variable with value attributes shows `text`, which is `extra`'s number or
	// raw text in its form, justified and in its case.
	void show(variable& v, attribute_extra& extra, std::string_view text);
	void show_float(variable& v, attribute_extra& extra);
	void show_integer(variable& v, attribute_extra& extra);
	[[nodiscard]] lesh::tl::small_string plain_form(const attribute_extra& extra);
	lesh::tl::name_table<attribute_extra> _attribute_extras;
	// The value readers see, from the text as assigned. False with the
	// refusal worded when an integer's expression does not evaluate.
	// An integer's text is evaluated only when `evaluate_integer` says so; its
	// attribute still decides how -Z pads.
	// A value's text as arithmetic reads it; see read_value.
	[[nodiscard]] arith_value number_of(std::string_view text, std::string_view& expression) const;
	// set_value's writes that are not a plain scalar's.
	[[nodiscard]] bool store_integer(variable& v, std::string_view name, arith_value& value,
	                                 std::string_view shown);
	[[nodiscard]] bool set_value_slowly(std::string_view name, arith_value& value,
	                                    std::string_view shown);
	[[nodiscard]] bool derive_value(uint8_t attrs, uint32_t width, std::string_view raw,
	                                lesh::tl::small_string& out, bool evaluate_integer,
	                                int8_t base = 0);
	// The number an assignment to a numeric variable gives; blank is zero. False
	// with the refusal worded when the expression does not evaluate.
	// Its base, if a constant named one, is left in literal_base.
	[[nodiscard]] bool evaluate_number(std::string_view text, arith_value& out);
	// The write a variable with value attributes takes instead of the plain one.
	[[nodiscard]] bool set_with_attributes(variable& v, std::string_view name,
	                                       std::string_view value);
	// Drops a variable's attributes and what they keep.
	void clear_attributes(variable& v, std::string_view name) noexcept;
	// -U: equal elements after the first are dropped. Elements [first, last)
	// are the ones just written; the rest differ from each other already,
	// unless the slot is in _repeating_slots, and then all are looked at.
	void make_unique(variable& v, uint32_t first, uint32_t last);
	void make_unique(variable& v) {
		make_unique(v, 0, static_cast<uint32_t>(storage_of(v).ends.size()));
	}
	// After a write that puts elements into a -U Array and keeps the repeats:
	// `unset 'a[i]'`, a tied scalar without -U, a value put back. The next
	// make_unique looks at every element.
	void note_repeats(const variable& v);

	// TIES (#367). User pairs; the special ones are a constant table.
	struct tie_entry {
		lesh::tl::small_string scalar;
		lesh::tl::small_string array;
		char separator = ':';
	};
	lesh::tl::vector<tie_entry> _ties;
	bool _special_ties = true;
	// The tie `name`'s binding `v` (may be null) is a side of. `hooked` is
	// has_write_hook(name), which every special name passes.
	[[nodiscard]] bool tie_for(std::string_view name, const variable* v, bool hooked,
	                           tie_view& out) const;
	// The other side rewritten from this one. A user tie's other binding must
	// be tied itself; a special's is created when absent.
	void sync_array_from_scalar(const tie_view& t, std::string_view value);
	void sync_scalar_from_array(const tie_view& t, const variable& array);
	// A scalar write to either side of `t`: the array side takes it as its
	// one element.
	[[nodiscard]] bool write_tied(variable& v, std::string_view name, std::string_view value,
	                              const tie_view& t);
	// set_variable's two ways off its plain store: a tied side or a value
	// attribute on an existing entry, and a special side created anew.
	enum class write_outcome : uint8_t { plain, written, refused };
	[[nodiscard]] write_outcome write_reference(variable& v, std::string_view name,
	                                            std::string_view value, const origin* where);
	[[nodiscard]] write_outcome write_slow(variable& v, std::string_view name,
	                                       std::string_view value, const origin* where,
	                                       bool hooked);
	// Both names of a prompt pair, written as one (see prompt_partner).
	[[nodiscard]] write_outcome write_prompt_pair(std::string_view name, std::string_view value,
	                                              const origin* where, std::string_view partner);
	[[nodiscard]] write_outcome create_tied(std::string_view name, std::string_view value,
	                                        const origin* where, bool exported);
	// After any Array write: the scalar follows when `v` is tied.
	void after_array_write(std::string_view name, const variable& v);
	// Hides one binding; make_local hides a special's partner with it.
	bool make_local_one(std::string_view name);
	// zsh's ties of an environment the constructor imported.
	void tie_specials();

	// THE UNDO LIST (#285). One record per binding a `local` hid, in the order
	// they were hidden; `_scope_marks[k]` is where call k+1's records start.
	//
	// The names are a byte stack beside the records (#350), pushed and popped
	// with them, so a warm `local` of any length of name allocates nothing.
	//
	// A LAYER'S RECORDS (#331 phase 2) share the list, flagged `layer`: a COPY
	// of the binding as it was before the layer's first write, where a
	// `local`'s record holds the binding itself. A `local` scan and a call's
	// return pass over them; leaving the layer puts them back.
	struct shadowed {
		uint32_t name_at = 0;     // where the name starts in _shadowed_names
		uint32_t name_size = 0;
		bool existed = false;     // false: the name had no binding to hide
		bool had_extra = false;
		bool layer = false;       // a layer's copy, not a `local`'s move
		bool temporary = false;   // a prefix's (#469), until a `local` takes it over
		uint32_t prefix = 0;      // the level of the prefix that made it, or 0
		uint32_t is_private = 0;  // kPrivate, or past it the level of the call it is aside for
		uint32_t prior_stamp = 0; // a layer's: what _layer_stamps held for the name
		// A `local`'s owns the hidden binding's Array slot, if any. A layer's
		// `array_slot` is instead one past its copy's index in _layer_arrays.
		variable saved;
		attribute_extra extra;
	};
	lesh::tl::vector<shadowed> _shadowed;
	lesh::tl::vector<char> _shadowed_names;
	[[nodiscard]] std::string_view name_of(const shadowed& record) const noexcept {
		return {_shadowed_names.data() + record.name_at, record.name_size};
	}
	lesh::tl::vector<uint32_t> _scope_marks;
	// THE LOCALS OF A CALL WITH MANY, BY NAME. Half a name's hash and, plus one, the
	// record it was last seen at; zero is a free bucket. It holds every `local`
	// from _indexed_mark up to _indexed_through, and may hold more: what it finds
	// is compared with the record, and only a name it lacks is known to be new.
	lesh::tl::vector<uint64_t> _local_index;
	uint32_t _local_index_used = 0;
	uint32_t _indexed_mark = 0;
	uint32_t _indexed_through = 0;
	[[nodiscard]] size_t local_of_call(std::string_view name);
	[[nodiscard]] uint32_t indexed_local(std::string_view name, uint32_t mark);
	static constexpr uint32_t kPrivate = 1;
	uint32_t _privates = 0;        // private bindings alive, and those of them set aside
	uint32_t _privates_aside = 0;
	uint32_t _aside_for = 0;  // the innermost call with some aside, as is_private says it
	[[gnu::cold, gnu::noinline]] void set_privates_aside();
	[[gnu::cold, gnu::noinline]] void bring_privates_back(uint32_t level);
	void change_places(shadowed& record, lesh::tl::vector<lesh::tl::small_string>& retied);
	creation _creates = creation::scalar;
	[[gnu::noinline, gnu::cold]] void warn_created(std::string_view name, creation as) const;
	uint32_t _prefix_level = 0;  // how many prefixes with bindings are open
	uint32_t _declaring_prefix = 0;  // the level of a declaration builtin's, or 0
	// The innermost record of `name`, or SIZE_MAX. A record whose binding was
	// taken away keeps its place on the list, without a name.
	[[nodiscard]] size_t innermost(std::string_view name) const noexcept;
	void hide_binding(std::string_view name, variable* it);
	void take_away(size_t record) noexcept;
	// A record put back: by a call's return, or by a layer's leaving. Written
	// through the raw table, since a restore is never a write a layer saves.
	void put_back(shadowed& record, lesh::tl::vector<lesh::tl::small_string>& retied) noexcept;
	// A call's return with layer records above its mark (#331): those move
	// below the `local`s, to stay for the layer, and the `local`s are popped.
	void set_aside_layer_records(uint32_t mark);
	void resync_retied(const lesh::tl::vector<lesh::tl::small_string>& retied) noexcept;
	lesh::tl::vector<declaration_operand> _declaration_operands;
	// The hooks a write to `name` runs, for a binding that changed WITHOUT an
	// assignment: `local` made it fresh, or a call's return put the caller's
	// back (#326 renamed it from rerun_write_hooks). Nothing is refused here.
	// nullptr: the binding is now unset.
	void run_rebinding_hooks(std::string_view name, const std::string_view* value) noexcept;

	// An Array's elements (#283), packed: every element's bytes concatenated in
	// `bytes`, and `ends[i]` one past element i's last byte, so `ends.size()` is
	// the count. Two heap blocks whatever the length; a `tl::vector<char>` rather
	// than a string, because a moved short string changes address and `_arrays`
	// relocates as it grows.
	//
	// What an Array has beside its elements when position alone does not name
	// them: a hash's entries, or the indices of an Array with gaps (#349).
	struct array_extra {
		array_shape shape;
	};
	// The indices of the elements in `bytes` and `ends`, ascending. Only while
	// there is a gap: the last index is then past the count, and an Array whose
	// last gap closes lets this go.
	struct index_storage : array_extra {
		LESH_TL_CLASS_HEAP
		index_storage() noexcept : array_extra{array_shape::gapped} {}
		lesh::tl::vector<int64_t> at;
	};
	// A HASH'S entries (#365), and the listing of them `view_of` hands out:
	// keys and values packed as an Array's elements are, rebuilt on the first
	// whole read after a write (`fresh` false). The byte totals are kept so a
	// write that would make a listing past what an end offset holds is refused.
	struct hash_storage : array_extra {
		LESH_TL_CLASS_HEAP
		hash_storage() noexcept : array_extra{array_shape::hash} { g_hashes_alive.fetch_add(1, std::memory_order_relaxed); }
		~hash_storage() { g_hashes_alive.fetch_sub(1, std::memory_order_relaxed); }
		hash_storage(const hash_storage&) = delete;
		hash_storage& operator=(const hash_storage&) = delete;
		lesh::tl::insertion_map map;
		lesh::tl::vector<char> key_bytes;
		lesh::tl::vector<uint32_t> key_ends;
		lesh::tl::vector<char> value_bytes;
		lesh::tl::vector<uint32_t> value_ends;
		size_t key_total = 0;
		size_t value_total = 0;
		bool fresh = false;
		// bash's `declare -A h` with nothing assigned, which `declare -p`
		// prints without `=()`. Cleared by every write.
		bool declared_only = false;
		void refresh();
		void clear() noexcept {
			map.clear();
			key_total = value_total = 0;
			fresh = false;
		}
	};
	struct array_storage {
		lesh::tl::vector<char> bytes;
		lesh::tl::vector<uint32_t> ends;
		// Null for a dense Array. For a hash `bytes` and `ends` are unused.
		array_extra* extra = nullptr;
		array_storage() = default;
		array_storage(array_storage&& other) noexcept
			: bytes(std::move(other.bytes)), ends(std::move(other.ends)),
			  extra(std::exchange(other.extra, nullptr)) {}
		array_storage& operator=(array_storage&& other) noexcept {
			if (this != &other) {
				bytes = std::move(other.bytes);
				ends = std::move(other.ends);
				drop_extra();
				extra = std::exchange(other.extra, nullptr);
			}
			return *this;
		}
		array_storage(const array_storage&) = delete;
		array_storage& operator=(const array_storage&) = delete;
		~array_storage() { drop_extra(); }
		// The hash's entries, or null: a dense or a gapped Array has none.
		[[nodiscard]] hash_storage* hash() const noexcept {
			return extra != nullptr && extra->shape == array_shape::hash
			           ? static_cast<hash_storage*>(extra)
			           : nullptr;
		}
		// The gapped Array's indices, or null.
		[[nodiscard]] index_storage* gaps() const noexcept {
			return extra != nullptr && extra->shape == array_shape::gapped
			           ? static_cast<index_storage*>(extra)
			           : nullptr;
		}
		void drop_extra() noexcept {
			if (extra != nullptr) [[unlikely]]
				destroy(std::exchange(extra, nullptr));
		}
		[[gnu::noinline]] static void destroy(array_extra* extra) noexcept {
			if (extra->shape == array_shape::hash)
				delete static_cast<hash_storage*>(extra);
			else
				delete static_cast<index_storage*>(extra);
		}
	};
	lesh::tl::vector<array_storage> _arrays;
	lesh::tl::vector<uint32_t> _free_array_slots;  // released slots, reused last-in first
	// The -U Arrays that may hold equal elements; see note_repeats. A slot left
	// here after its Array went only costs the next -U Array one full look.
	lesh::tl::vector<uint32_t> _repeating_slots;
	[[nodiscard]] array_storage& storage_of(const variable& v) noexcept {
		return _arrays[v.array_slot - 1];
	}
	[[nodiscard]] const array_storage& storage_of(const variable& v) const noexcept {
		return _arrays[v.array_slot - 1];
	}
	// A hash's view is its values, listed first if a write made them stale.
	[[nodiscard]] array_view view_of(const variable& v) const noexcept {
		const array_storage& a = storage_of(v);
		if (hash_storage* const h = a.hash(); h != nullptr) [[unlikely]]
			return hash_values(*h);
		return {a.bytes.data(), a.ends.data(), static_cast<uint32_t>(a.ends.size())};
	}
	[[nodiscard]] static array_indices indices_of(const array_storage& a) noexcept {
		const index_storage* const gaps = a.gaps();
		return gaps == nullptr ? array_indices{}
		                       : array_indices{gaps->at.data(), static_cast<uint32_t>(gaps->at.size())};
	}
	[[nodiscard]] static array_view hash_values(hash_storage& h) noexcept;
	[[nodiscard]] static array_view hash_keys(hash_storage& h) noexcept;
	[[nodiscard]] bool find_hash(std::string_view name) const;
	[[nodiscard]] bool functions_parameter_live() const;
	[[nodiscard]] bool computed_parameter_live(std::string_view name) const;
	[[gnu::cold]] zsh_hash computed_hash_named(std::string_view name) const;
	[[gnu::cold]] bool lookup_table_key(zsh_hash which, std::string_view key,
	                                    std::string_view& out) const;
	[[gnu::cold]] bool set_table_key(zsh_hash which, std::string_view key, std::string_view value,
	                                 bool append);
	void drop_table_listings() noexcept;
	// `functions+=(name body)`, `options=(...)`: a list written to a computed
	// hash, whose variable the caller has made and this takes away again.
	[[gnu::cold]] bool fill_computed_hash(std::string_view name,
	                                      std::span<const std::string_view> pairs, bool append);
	[[gnu::cold]] void unset_table_key(zsh_hash which, std::string_view key);
	// `$functions`' listing: names sorted, values beside them, built on the
	// first read after the function table changed.
	struct function_listing {
		lesh::tl::string keys;
		lesh::tl::vector<uint32_t> key_ends;
		lesh::tl::string values;
		lesh::tl::vector<uint32_t> value_ends;
		bool fresh = false;
	};
	const function_listing& functions_listing() const;
	static void append_function_text(lesh::tl::string& out, const function_definition& def);
	const function_listing& options_listing() const;
	// The listing a computed_hash name reads: made anew, unless `beside` is the
	// values of the one that is held.
	const function_listing& computed_listing(std::string_view name,
	                                         const char* beside = nullptr) const;
	bool set_function_text(std::string_view name, std::string_view body, bool append);
	[[nodiscard]] bool holds_hash(const variable& v) const noexcept {
		return v.array_slot != 0 && storage_of(v).hash() != nullptr;
	}
	// The entry a key write lands in: a hash, or null with the refusal worded.
	[[nodiscard]] variable* hash_target(std::string_view name);
	// `h=(k v ...)` and `h+=(...)` on a hash.
	[[nodiscard]] bool fill_hash(variable& v, std::span<const std::string_view> pairs, bool append);
	// One key written; the totals checked first.
	[[nodiscard]] static bool put_key(hash_storage& h, std::string_view key, std::string_view value,
	                                  bool append);
	// lookup_value's body; `Whole` lists a hash. A template so lookup_value
	// is one function again, as it was before hashes.
	template <bool Whole>
	[[nodiscard]] bool read_value(std::string_view name, parameter_value& out) const;
	// Gives `v` an empty Array of its own, or empties the one it has.
	array_storage& make_array(variable& v);
	static constexpr name_filter kZshArrayNames = [] {
		name_filter names;
		names.add("argv");
		names.add("dirstack");
		names.add("signals");
		for (const std::string_view name :
		     {"funcstack", "functrace", "funcfiletrace", "funcsourcetrace", "zsh_eval_context", "epochtime", "errnos",
		      "zsh_scheduled_events",
		      "historywords", "reswords", "dis_reswords"})
			names.add(name);
		return names;
	}();
	[[nodiscard]] zsh_array find_zsh_array(std::string_view name) const;
	// No entry, or one that holds flags only: `readonly x` on an unset x, and a
	// loaded module's parameter (show_module_parameter).
	[[nodiscard]] bool has_no_value(std::string_view name) const {
		const variable* const v = _vars.find(name);
		return v == nullptr || !v->assigned;
	}
	[[nodiscard]] array_view zsh_array_view(zsh_array which) const;
	[[gnu::cold]] variable* seed_zsh_array(std::string_view name);
	[[gnu::cold]] void take_zsh_array(std::string_view name);
	// Makes `v` a scalar again, its slot back on the free list.
	void release_array(variable& v) noexcept;
	// The entry an array write lands in: refused (null) when readonly, created
	// when absent. The hooks every write runs - PATH, OPTIND, FUNCNEST - run here.
	[[nodiscard]] variable* array_target(std::string_view name, bool& created);
	// Whether the string `now`, or a new one, may come to `size` bytes. Refuses.
	[[gnu::cold, gnu::noinline]] static bool takes_large(const tl::small_string* now, size_t size);
	[[nodiscard]] static bool has_room_for(const array_storage* now, size_t bytes,
	                                       size_t entries) noexcept;
	[[nodiscard]] bool fill_array(variable& v, std::span<const std::string_view> elements,
	                              bool append);
	// The entry an element write lands in, an Array whatever it was: null, with
	// the refusal worded, for a readonly name or a scalar.
	// `made` says that the variable holds an Array only since this call.
	enum class element_home : uint8_t { was_there, now_assigned, now_array };
	[[nodiscard]] variable* element_target(std::string_view name, bool& created,
	                                       element_home& made);
	// bash's -i, -l and -u on an Array (#469) act on every element written.
	// array_target refuses such an Array with kDeriveFirst, so the writers pay
	// nothing for it; the write comes back here and is made again with the
	// derived values. For a hash the values of `list` are its odd entries.
	template <typename Write>
	bool write_derived(std::string_view name, std::span<const std::string_view> list, Write write);
	bool _writes_derived = false;
	// A write to a scalar's characters, zsh's `x[2]=Z` (see splice).
	[[nodiscard]] bool splice_scalar(std::string_view name, std::string_view value, int64_t first,
	                                 int64_t last, std::string_view with, bool append);
	[[nodiscard]] bool write_scalar_characters(std::string_view name, int64_t first, int64_t last,
	                                           std::span<const std::string_view> with, bool append);
	// Elements [first, last) of `a`, 0-based, replaced by `with`; a `first` past
	// the end pads with empty elements first. The one primitive every element
	// write is, so a same-size replace moves no byte it does not have to.
	// The gaps (#349). put_index writes the element at a 0-based index,
	// remove_index takes it away, fill_gaps makes the Array dense with empty
	// elements. A write that is refused changes nothing.
	[[nodiscard]] static bool put_index(array_storage& a, int64_t index, std::string_view value);
	static void remove_index(array_storage& a, int64_t index);
	[[nodiscard]] static bool fill_gaps(array_storage& a);
	[[nodiscard]] static index_storage& open_gaps(array_storage& a);
	[[nodiscard]] bool splice_by_index(std::string_view name, variable* v, int64_t first,
	                                   std::string_view value);
	[[nodiscard]] static bool replace_elements(array_storage& a, size_t first, size_t last,
	                                           std::span<const std::string_view> with);
	// One alias body (#359): a header that chains it onto the retired list or a
	// free list, so retiring one allocates nothing, then its bytes. A body of up
	// to kAliasSlabText[1] bytes is a block of a 64-block slab, so an rc file's
	// aliases cost a chunk and not an allocation apiece, as the std::string's
	// inline bytes made them before (#276); a longer one is a tl::alloc block
	// of its own. `capacity` says which.
	struct alias_text {
		alias_text* next;
		uint32_t size;
		uint32_t capacity;
		[[nodiscard]] char* bytes() noexcept { return reinterpret_cast<char*>(this + 1); }
		[[nodiscard]] std::string_view view() const noexcept {
			return {reinterpret_cast<const char*>(this + 1), size};
		}
	};
	static constexpr std::array<uint32_t, 2> kAliasSlabText{16, 48};
	struct alias_entry {
		alias_entry(alias_text* t, origin w) noexcept : text(t), where(w) {}
		alias_entry(const alias_entry&) = delete;
		alias_entry& operator=(const alias_entry&) = delete;
		[[nodiscard]] std::string_view value() const noexcept { return text->view(); }
		// The shell's to free, not the entry's: see release_alias_text.
		alias_text* text;
		origin where{};
		bool global = false;  // `alias -g` (#347)
		// A lookup handed `text` out since it was written, so a tree may view it.
		// Mutable: the lookup is a const query, and this is the sweep's
		// bookkeeping, not anything an observer can see.
		mutable bool lent = false;
	};
	// Replaces `entry`'s body with `value`: in place when no lookup was handed
	// the old one and it fits, else the old one retired (lent) or freed.
	void assign_alias(alias_entry& entry, std::string_view value) noexcept;
	// Lets go of `entry`'s body before the entry is erased.
	void release_alias_text(alias_entry& entry) noexcept;
	void sweep_retired_aliases() noexcept;
	[[nodiscard]] alias_text* make_alias_text(std::string_view value) noexcept;
	void free_alias_text(alias_text* text) noexcept;
	// Each slab class's free blocks, and every slab chunk, for the destructor.
	std::array<alias_text*, 2> _free_alias_text{};
	void* _alias_slabs = nullptr;
	// Bodies a lookup was handed and the table has since let go of. Freed when
	// the last alias_hold goes.
	alias_text* _retired_aliases = nullptr;
	uint32_t _alias_holds = 0;
	// How many entries of _aliases are global: the parser asks for a word's
	// global alias only while this is non-zero (#347).
	size_t _global_aliases = 0;
	// The one body of both public `set` forms; `where` may be null.
	[[nodiscard]] bool set_variable(std::string_view name, std::string_view value, const origin* where,
	                                size_t still_to_come);

	// _vars, the variable table, is the LAST member: see the end of the class.
	// zsh's ends in a NUL, so `$(find . -print0)` splits (#471).
	static constexpr std::string_view kIfsDefault = " \t\n";
	static constexpr std::string_view kZshIfsDefault{" \t\n\0", 4};
	// IFS's entry in _vars, or null for "not looked up yet" (#327). See ifs();
	// erase_variable is the one way an entry leaves _vars, and it clears this.
	mutable const variable* _ifs_entry = nullptr;
	void erase_variable(variable* v) noexcept {
		_ifs_entry = nullptr;
		_vars.erase(v);
	}
	// `~user` lookups, cached. getpwnam returns a pointer into storage the NEXT
	// call may reuse, and the expander is handed a string_view that has to outlive
	// the call, so the answer is copied. Cached because a word can hold several
	// (`PATH=~a/bin:~a/sbin`) and because a failed lookup is worth not repeating.
	// `mutable`: this is a cache behind a const query, not state the shell has.
	//
	// The three tables below are name_tables (#350 stage 4): an entry's address
	// holds from its insert to its own erase, whatever else is inserted or
	// erased. A home directory's view lives that long. An alias's body is never
	// rewritten nor freed while a tree may view it: see alias_hold. A
	// function's entry may be replaced or erased
	// by the body it holds, so a call runs from its own reference to the body
	// (tree_walking_executor::try_run_function).
	mutable lesh::tl::name_table<lesh::tl::string> _user_homes;
	// Null until something is named; see zsh_tables.h. Owned.
	zsh_tables* _zsh_tables = nullptr;
	// The table, made if need be and saved for the open layer: every write's door.
	static void drop_zsh_tables(zsh_tables*& tables) noexcept;
	[[nodiscard]] bool absolute_parameter(std::string_view name, std::string_view& path) const;
	// Interactive zsh's: a `~name` that found a parameter or a user names it.
	void remember_directory(std::string_view name, std::string_view path,
	                        directory_source source) const;
	[[nodiscard]] directory_base named_base_of(std::string_view path, std::string_view home) const;
	[[nodiscard, gnu::cold]] directory_base base_by_function(std::string_view path,
	                                                         directory_base best) const;
	lesh::tl::name_table<alias_entry> _aliases;
	// The packs that are on, a bit each, and the first letters of their aliases: 0
	// for none, which is all a shell without one reads.
	uint32_t _pack_letters = 0;
	uint16_t _packs_on = 0;
	uint16_t _packs_hidden_by_rc = 0;
	const pack_host* _pack_host = nullptr;
	lesh::tl::unique<abbreviation_table> _abbreviations;
	// Rows taken away by `unalias` or `except`. It only grows, so a layer goes back
	// to its length.
	lesh::tl::vector<uint16_t> _packs_hidden;
	void set_packs(uint16_t on) noexcept;
	void show_pack_builtins(bool on);
	// The user's alias `name` out of the table, and no word to the packs.
	bool erase_alias(std::string_view name);
	[[nodiscard]] size_t shown_pack_row(std::string_view name) const noexcept;
	bool find_own_alias(std::string_view name, std::string_view& value) const;
	bool find_alias_or_packs(std::string_view name, std::string_view& value) const;
	[[nodiscard]] bool find_pack_alias(std::string_view name, std::string_view& value) const noexcept;
	bool _suffix_aliases = false;  // `alias -s` was used, ever
	uint16_t _rare_grammar = 0;    // words_disabled, suffix_aliases and token_aliases
	disabled_tables* _disabled = nullptr;  // null until `disable` is used
	static void drop_disabled(disabled_tables* tables) noexcept;
	// Interned origin file names (#276); an origin's `file` is an index + 1.
	lesh::tl::vector<lesh::tl::small_string> _origin_files;
	lesh::tl::vector<lesh::tl::string> _dir_stack;
	std::array<origin, kOptionCount> _option_origins{};
	lesh::tl::name_table<function_definition> _functions;
	// Lets go of a body the table held, forgetting its source if this was the last
	// reference. See forget_source.
	void drop_function(function_definition& old) noexcept;
	[[nodiscard]] static bool seated_on(const syntax::source_map& mapper,
	                                    std::string_view source) noexcept {
		return mapper.source().data() == source.data() &&
		       mapper.source().size() == source.size();
	}
	// $0 for a state nobody invoked - a unit test's, chiefly. A real shell always
	// overrides it: parse_invocation names $0 from an operand or from argv[0], so
	// this literal is never what a running shell reports. It WAS, for every
	// invocation that named no command_file, which is issue #43.
	lesh::tl::string _script_name{std::string_view{"lesh"}};
	lesh::tl::string _own_name;
	bool _is_command_string = false;
	std::string_view _argzero;
	// Where the running command begins. See set_command_origin.
	const syntax::tree* _origin = nullptr;
	uint32_t _origin_offset = 0;
	std::string_view _origin_file;
	// See lines_over. `mutable` for the reason the mapper's own memo is: which
	// source is seated changes nothing an observer can see.
	mutable std::array<syntax::source_map, 2> _lines{syntax::source_map{{}},
	                                                 syntax::source_map{{}}};
	// `$LINENO`'s digits. A member because lookup() hands back a view and has
	// nowhere else to put them; 12 bytes holds every uint32_t and its NUL. Mutable
	// because writing them changes nothing an observer can see - the same offset
	// gives the same digits - which is what keeps lookup() const.
	mutable std::array<char, 12> _lineno_digits{};
	// The parameters whose value is a question - $RANDOM, $SECONDS, $OSTYPE, ... -
	// asked in lookup()'s miss path, so a script that names none pays nothing
	// (#467). A write to one but the first two is an ordinary variable.
	struct computed_parameters {
		uint32_t random = 0;       // the generator, 0 until it is first asked
		int64_t random_level = 0;  // the open_subshells() it belongs to, in bash
		int8_t seconds_digits = -1;  // the decimals after `typeset -F SECONDS`
		int64_t started = 0;       // $SECONDS is 0 here, in nanoseconds
		uint64_t unset = 0;        // the ones `unset` made ordinary names
		bool signals_unset = false;  // zsh's $signals, the same
		int64_t subshells = 0;     // what a script's BASH_SUBSHELL=n adds to the count
	};
	mutable computed_parameters _computed;
	mutable lesh::tl::small_string _user_name;  // $USERNAME, once asked, for this id
	mutable uid_t _user_name_of = 0;
	const lesh::tl::string* _command_pin = nullptr;
	mutable lesh::tl::string _command_text;
	uint32_t _dot_depth = 0;
	uint32_t _subshell_forks = 0;
	bool _pid_in_table = false;        // $sysparams is there
	int _process_sub_pid = 0;
	uint8_t _call_lists_gone = 0;  // a bit per call_list the script unset
	[[nodiscard]] call_list find_call_list(std::string_view name) const;
	[[nodiscard]] bool answer_zsh_array(std::string_view name, parameter_value& out) const;
	[[nodiscard]] bool answer_calls(std::string_view name, parameter_value& out) const;
	[[nodiscard]] uint32_t line_of_call(const call_frame& frame) const noexcept;
	[[nodiscard]] static bool called_from_trap(const call_frame& frame) noexcept;
	int _status_before_return = 0;
	uint8_t _gated_builtins = first_gated_builtin();
	std::array<uint64_t, 2> _disabled_builtins{};  // a bit per registry row
	bool _login_shell = false;
	bool _runs_command_string = false;
	// $SHELLOPTS or $BASHOPTS is exported: a child's environment is built anew
	// each time, as any option may have changed.
	bool _exports_option_lists = false;
	[[nodiscard]] arith_value read_array_value(std::string_view name, bool& is_set,
	                                           std::string_view& expression) const;
	uint32_t _own_file = 0;  // what define_function calls the shell's own text
	mutable std::array<char, 128> _computed_text{};
	// A whole array read in arithmetic, joined.
	mutable tl::string _joined_elements;
	[[gnu::noinline]] bool lookup_missing(std::string_view name, std::string_view& value) const;
	[[gnu::cold, gnu::noinline]] bool lookup_computed(std::string_view name,
	                                                  std::string_view& value) const;
	[[gnu::cold]] bool hold_constant(std::string_view name);
	[[gnu::cold, gnu::noinline]] bool assign_computed(std::string_view name, std::string_view value);
	// The record behind $pipestatus / $PIPESTATUS (#421); its members are last.
	[[nodiscard]] const int* status_data() const noexcept {
		return _status_count <= kInlineStatuses ? _status_inline : _status_more.data();
	}
	// The name the preset reads, or empty under sh.
	[[nodiscard]] std::string_view statuses_name() const noexcept;
	// `name` is the live array: the preset's name, not unset, not shadowed by
	// an assigned entry. One length test for every other name.
	[[nodiscard]] bool statuses_parameter(std::string_view name) const {
		return name.size() == 10 && statuses_named(name);
	}
	// Cold and out of line, each behind a length test, so the hot readers
	// and writers that ask (read_value, set_variable, ...) keep their frames.
	[[gnu::cold, gnu::noinline]] bool statuses_named(std::string_view name) const;
	[[gnu::cold, gnu::noinline]] array_view statuses_view() const;
	// read_value's answer for `name`, false when it is not the live array.
	[[gnu::cold, gnu::noinline]] bool answer_statuses(std::string_view name,
	                                                  parameter_value& out) const;
	// A scalar written to the name: 1 written, 0 refused, -1 not the name.
	[[nodiscard]] int assign_shown_array(std::string_view name, std::string_view value);
	[[gnu::cold, gnu::noinline]] int assign_statuses_scalar(std::string_view name,
	                                                        std::string_view value);
	[[gnu::cold, gnu::noinline]] void unset_statuses(std::string_view name);
	[[gnu::cold, gnu::noinline]] void drop_status_shadow();
	// A write to the array's name: the entry it makes starts as the record.
	// False when `name` is not the preset's.
	[[gnu::cold, gnu::noinline]] bool seed_status_entry(std::string_view name);
	int _pid = 0;
	lesh::tl::string _own_path;
	image_identity _own_identity;
	const fresh_shell* _fresh_shell = nullptr;
	bool _scripts_in_place = true;
	mutable script_verdicts _not_lesh_scripts;
	signal_state _signals;
	int _last_status = 0;
	std::optional<int> _trap_entry_status;
	size_t _getopts_offset = 0;
	// Every write, unset and rebinding of OPTIND counts here; `_optind_one` is
	// the count at which OPTIND was last known to be 1 (startup's is 0).
	uint32_t _optind_writes = 0;
	uint32_t _optind_one = 0;
	// FUNCNEST, as a number. See function_nest_limit.
	int _function_nest_limit = kDefaultFunctionNest;
	void note_function_nest(const std::string_view* value) noexcept;
	bool _save_history_set = false;
	std::uint64_t _save_history = 0;
	std::uint64_t _history_settings_generation = 0;
	std::uint64_t _editor_settings_generation = 0;
	std::uint64_t _word_chars_settled = UINT64_MAX;
	std::uint64_t _terminal_settings_generation = 0;
	std::uint64_t _ui_settings_generation = 0;
	ui_setting_check _ui_setting_check = nullptr;
	void note_editor_setting(std::string_view name) noexcept;
	// Keeps zsh_opt::kBashGlobNote (#469), after a change of one of the shopt
	// options it stands for.
	[[gnu::cold]] void note_bash_glob(std::string_view ignore) noexcept;
	// GLOBIGNORE's hook, nullptr when it is unset. bash turns dotglob on with a
	// value and off when the variable goes.
	[[gnu::cold]] void note_globignore(const std::string_view* value) noexcept;
	// `assigned`: by an empty value or `unset` themselves, which close the
	// descriptor, and not by a `local` or its end.
	[[gnu::cold]] void note_trace_fd(const std::string_view* value, bool assigned) noexcept;
	// The history variables' hooks (#262). `refuse_history_value` answers
	// whether `value` may be assigned to `name`, wording the refusal when not;
	// `note_history_setting` records an accepted write (nullptr: an unset).
	[[nodiscard]] static bool refuse_history_value(std::string_view name,
	                                               std::string_view value);
	void note_history_setting(std::string_view name, const std::string_view* value) noexcept;
	// Every hook of an ASSIGNMENT, for a name has_write_hook accepts (#326
	// renamed it from run_write_hooks). False when the value is refused.
	[[nodiscard]] bool run_assignment_hooks(std::string_view name, std::string_view value);
	options _options;
	bool _interactive = false;
	// Non-owning; see set_tty_fd. -1 in every non-interactive shell and in every
	// detached subshell, which is what makes the terminal handoff opt-in.
	int _tty_fd = -1;
	// See set_forms_process_groups. True only under the interactive session's job
	// control, and never inside a command substitution.
	bool _forms_process_groups = false;
	// See spawns_without_fork.
	bool _spawns_without_fork = true;
	bool _last_in_place = true;
	bool _subshells_in_layer = true;
	// See captured_output.
	lesh::tl::string* _captured_output = nullptr;
	// See builtin_context_for_call.
	void refresh_builtin_context();
	builtin_context _builtin_context{};
	uint64_t _context_generation = 1;
	uint64_t _context_built = 0;
	uint64_t _context_refreshes = 0;
	const volatile sig_atomic_t* _resize_counter = nullptr;
	sig_atomic_t _context_resizes = 0;
	// The terminal emulator, read from the environment once (it is the
	// process's, not a variable's).
	uint8_t _context_host = 0xFF;
	// See set_terminal_probe; 0xFF until the probe answers.
	uint8_t _probed_host = 0xFF;
	bool _probed_truecolor = false;
	bool _private_input = false;
	// See raise_lazy_floor.
	uint32_t _lazy_floor = 0;
	// Non-owning; see set_binding_console. Null in every non-interactive shell,
	// which is what makes `bind` say "no line editor" rather than pretend.
	binding_console* _binding_console = nullptr;
	// Non-owning; see set_prompt_console. Null in every non-interactive shell,
	// which is what a prompt-configuration builtin will answer "no line editor"
	// from, exactly as `bind` does today.
	prompt_console* _prompt_console = nullptr;
	// Non-owning; see set_editor_console. Null in every non-interactive shell,
	// where the four names it answers are ordinary variables.
	editor_console* _editor_console = nullptr;
	// Non-owning; see set_history_console.
	history_console* _history_console = nullptr;
	// Non-owning; see set_directory_console. Null in every non-interactive shell.
	directory_console* _directory_console = nullptr;
	// Non-owning; see set_lua_console.
	lua_console* _lua_console = nullptr;
	struct termios* _shell_modes = nullptr;
	command_hash _commands;
	command_hash _lane_commands;  // see lane_command
	std::uint64_t _lane_generation = 0;
	// Non-owning; see set_cooperation. NEVER NULL - the static no-op is what a
	// shell nobody hosts cooperates with, so the runtime has no null check for it.
	runtime::cooperation* _cooperation = &noop_cooperation();
	// Non-owning; see set_extension_builtins. A view of a `constexpr` array with
	// static storage duration, held as a pointer and a count rather than a
	// `std::span` member so that `extension_builtin` may stay incomplete here.
	const extension_builtin* _extension_builtins = nullptr;
	std::size_t _extension_builtin_count = 0;
	// THE MERGED TABLE (#260), once a row was registered one at a time:
	// `_extension_builtins` then points into `_merged_builtins`. The shipped
	// span is kept to rebuild from; a registered row's name lives in
	// `_registered_names`, whose strings do not move.
	void merge_extension_builtins();
	void compact_hooks() noexcept;
	[[nodiscard]] static std::uint8_t hook_bit(std::string_view name) noexcept;
	std::span<const extension_builtin> _shipped_builtins;
	const extension_builtin* _pack_builtins = nullptr;
	uint8_t _pack_builtin_count = 0;
	bool _pack_builtins_on = false;
	void install_extension_builtins();
	lesh::tl::vector<extension_builtin> _registered_builtins;
	lesh::tl::stable_bytes _registered_names;
	lesh::tl::vector<extension_builtin> _merged_builtins;

	struct hook_row {
		std::uint32_t event;
		lesh_hook_fn fn;  // null once removed
		void* userdata;
		std::uint64_t id;
	};
	lesh::tl::vector<hook_row> _hooks;
	std::array<std::uint32_t, kHookEvents> _hook_counts{};
	std::uint64_t _next_hook_id = 1;
	std::uint32_t _hook_depth = 0;
	bool _hooks_removed = false;
	std::uint8_t _hook_functions = 0;
	std::uint8_t _hook_arrays = 0;
	bool _in_subshell = false;
	// `hold_parent_fd`'s table: a Lua job's stdin at most per job, and a run's.
	void close_parent_fds() noexcept;
	std::array<int, 72> _parent_fds = [] {
		std::array<int, 72> none{};
		none.fill(-1);
		return none;
	}();
	std::size_t _parent_fd_count = 0;
	hook_runner* _hook_runner = nullptr;
	std::uint64_t _history_event = 0;
	// Backing store for option_flags(). Rebuilt on demand and mutable because
	// parameter_source::option_flags() is const, for the same reason
	// environment_block() owns its strings: the returned view must outlive the call.
	[[nodiscard]] std::string_view zsh_flags() const;
	mutable lesh::tl::string _option_flags;

	// THE ENVIRONMENT CACHE (#288). `_env_bytes` holds every `name=value\0`
	// back to back and `_env_pointers` points into it, null-terminated; both are
	// reused, so a rebuild that fits allocates nothing. Current while
	// `_env_built == _export_gen`. The overlay pair is environment_block(prefix)'s.
	lesh::tl::vector<char> _env_bytes;
	lesh::tl::vector<char*> _env_pointers;
	lesh::tl::vector<char> _overlay_bytes;
	lesh::tl::vector<char*> _overlay_pointers;
	uint64_t _export_gen = 1;
	uint64_t _env_built = 0;
	uint64_t _variable_gen = 0;
	uint64_t _env_rebuilds = 0;
	// The one bump, so a write that changes the environment cannot move one
	// generation and forget the other.
	void note_write(bool environment_changed) noexcept {
		++_variable_gen;
		if (environment_changed)
			++_export_gen;
	}
	// Whether a variable is in the environment block: exported, assigned, and
	// not an Array (#283).
	[[nodiscard]] static bool in_environment(const variable& v) noexcept {
		return v.exported && v.assigned && v.array_slot == 0;
	}
	// Whether set() would accept a write to `name` - neither readonly nor one of
	// the line editor's names.
	[[nodiscard]] bool accepts_write(std::string_view name) const;
	void mark_assigned_exported(std::string_view name);

	// Last, so the hot members above keep their offsets. See call_frame and
	// recorded_option_flipped.
	call_frame _base_frame;
	const call_frame* _call_frame = &_base_frame;
	bool _reads_stdin = false;
	std::array<uint64_t, kRecordedOptionWords> _recorded_options{};

	// --- LOCAL_OPTIONS, LOCAL_TRAPS and emulation (#286) ----------------------
	//
	// SAVED LAZILY, so a call that changes no option costs nothing. zsh copies
	// every option on every call; here the FIRST option write inside a call
	// saves the options as they were, and that one copy is the entry state of
	// every call between the deepest one already saved and this one, since no
	// option changed in between. `_options_saved_through` is the deepest call
	// the top snapshot covers, 0 for none, so the write path's whole test is
	// one compare against the call depth.
	struct option_snapshot {
		option_state state;
		uint32_t lowest;   // the shallowest call this is the entry state of
		uint32_t highest;  // and the deepest
	};
	void note_option_write() noexcept {
		if (_scope_marks.size() > _options_saved_through) [[unlikely]]
			save_options_for_calls();
	}
	void save_options_for_calls();
	void put_option_state(const option_state& saved) noexcept;
	// What leaving call `level` owes: its options back, and its traps.
	void restore_call(uint32_t level, bool restore_options) noexcept;
	struct saved_trap {
		uint32_t level;
		int signo;
		disposition how;
		lesh::tl::string command;
		// EXIT's call level (signal_state::exit_level), and the TRAPxxx
		// function when the trap was one.
		uint32_t exit_level = 0;
		bool function = false;
		function_definition definition;
	};
	// A function's TRAPxxx removed from the table, no trap change made.
	void erase_trap_function(int signo) noexcept;
	// Puts a saved trap back, function and all.
	void put_saved_trap(saved_trap& t);
	lesh::tl::vector<option_snapshot> _option_snapshots;
	lesh::tl::vector<saved_trap> _saved_traps;
	uint32_t _options_saved_through = 0;
	// The deepest call with anything to put back, so a return tests one number.
	uint32_t _restore_through = 0;
	emulation_mode _emulation;
	uint32_t _sticky = 0;
	lesh::tl::vector<sticky_emulation> _stickies;
	mutable function_listing _function_listing;
	mutable function_listing _option_listing;

	// The positional parameters, one frame per function call in progress (#350
	// stage 3). Its inline block, offsets and frames mean a start with short
	// arguments and shallow calls allocate nothing. About 1.1 KB, which is why it sits here
	// with _vars after everything else rather than where the vector it replaced
	// was: the members declared after it would have moved 1 KB further from the
	// object's base for it. Its own counters come before its inline storage.
	lesh::tl::argument_stack<> _positional;

	// Late in the class, so no member a command reads moves (see _vars).
	coprocess_fds _coprocess;
	// THE VARIABLE TABLE (#350 stage 2): a flat index over slots that never
	// move, so a `variable*` and the views into its value hold across inserts,
	// rehashes and erases of OTHER names - the three contracts the node map
	// used to give for one malloc per variable. See leshtl/name_table.h.
	//
	// TWO CHUNKS INLINE, 128 variables: an environment of a hundred-odd names
	// and the shell's dozen seeds fit without a tl::alloc, so `lesh -c true`
	// allocates nothing to hold its variables.
	// About 15 KB, which shell_state - one per shell, on main's stack - holds.
	//
	// LAST, because those 15 KB would otherwise push every member declared
	// after it past the 4 KB an arm64 byte load reaches from its base in one
	// instruction: in the middle of the class it cost the #322 loop 30-40
	// instructions an iteration in address arithmetic. The table's own fields
	// come before its inline storage, so they stay within reach.
	//
	// THE WRITE FUNNEL (#331 phase 2). The table behind one door whose
	// non-const lookups - every one a write path takes - save the binding for
	// the open layer first, so no writer can forget to. With no layer that is
	// one test of a word ahead of the table's own fields; a const lookup, which
	// is every read, pays nothing. A layer's restore goes around it (`raw`).
	class variable_table {
	public:
		using table = lesh::tl::name_table<variable, 2>;
		explicit variable_table(shell_state& owner) noexcept : _owner(owner) {}
		variable_table(const variable_table&) = delete;
		variable_table& operator=(const variable_table&) = delete;

		[[nodiscard]] variable* find(std::string_view name) noexcept {
			if (_watch != 0) [[unlikely]]
				name = _owner.before_write(name);
			return _table.find(name);
		}
		// No layer to save a binding for, and no nameref: a name is itself.
		[[nodiscard]] bool unwatched() const noexcept { return _watch == 0; }
		// The entry of `name` itself, a nameref too, where find() gives the
		// variable the nameref names.
		[[nodiscard]] variable* find_own(std::string_view name) noexcept {
			touch(name);
			return _table.find(name);
		}
		[[nodiscard]] const variable* find(std::string_view name) const noexcept {
			return _table.find(name);
		}
		template <typename... Args>
		std::pair<variable*, bool> try_emplace(std::string_view name, Args&&... args) {
			if (_watch != 0) [[unlikely]]
				name = _owner.before_write(name);
			return _table.try_emplace(name, std::forward<Args>(args)...);
		}
		template <typename U>
		variable& insert_or_assign(std::string_view name, U&& value) {
			touch(name);
			return _table.insert_or_assign(name, std::forward<U>(value));
		}
		// The lookup that handed `v` out already saved it.
		void erase(variable* v) noexcept { _table.erase(v); }
		// A write about to happen to `name` by a path that does not look it up
		// first (`set_numeric_format`).
		void touch(std::string_view name) {
			if (layers() != 0) [[unlikely]]
				_owner.save_binding(name);
		}
		[[nodiscard]] std::size_t size() const noexcept { return _table.size(); }
		void reserve(std::size_t count) { _table.reserve(count); }
		template <typename Visit>
		void for_each(Visit&& visit) const {
			_table.for_each(std::forward<Visit>(visit));
		}
		[[nodiscard]] table& raw() noexcept { return _table; }
		[[nodiscard]] uint32_t layers() const noexcept { return _watch & ~kReferences; }
		// Zero while a layer's records are put back: a restore saves nothing.
		void set_layers(uint32_t depth) noexcept { _watch = (_watch & kReferences) | depth; }
		// Whether a nameref was ever declared (#469), which stays.
		[[nodiscard]] bool references() const noexcept { return (_watch & kReferences) != 0; }
		void note_reference() noexcept { _watch |= kReferences; }

	private:
		static constexpr uint32_t kReferences = 1u << 31;
		// What a write has to do first, in one word: the open layers, and
		// whether a name may be a nameref.
		uint32_t _watch = 0;
		shell_state& _owner;
		table _table;
	};
	variable_table _vars{*this};

	// AFTER the table, for the reason it is last: only a function's return
	// with an EXIT trap of its own reads these. See take_function_exit_trap.
	taken_exit_trap _taken_exit;
	bool _exit_taken = false;

	// --- the layer's own state (#331 phase 2), cold: only a layer reads it ------
	//
	// One frame per open layer. The lazily saved pieces are empty until their
	// first write, so an empty layer's frame holds no heap; and the frames are
	// reused from the vector's capacity, so a warm one allocates nothing.
	struct layer_frame {
		uint32_t undo_mark = 0;         // _shadowed's size at entry
		uint32_t scope_depth = 0;       // _scope_marks's size at entry
		uint32_t array_mark = 0;        // _layer_arrays's
		uint32_t function_mark = 0;     // _layer_functions's
		uint32_t alias_mark = 0;        // _layer_aliases's
		uint16_t packs_on = 0;
		uint16_t packs_hidden = 0;      // _packs_hidden's
		size_t positional_depth = 0;    // the frame `set --` and `shift` write
		option_state options;
		uint32_t sticky = 0;
		size_t getopts_offset = 0;
		uint32_t optind_writes = 0;
		uint32_t optind_one = 0;
		computed_parameters computed;
		std::optional<int> trap_entry_status;
		int tty_fd = -1;
		bool in_subshell = false;
		bool forms_process_groups = false;
		lesh::tl::string* captured_output = nullptr;
		coprocess_fds coprocess;
		unscoped must_fork = unscoped::none;
		// The signals a subshell resets, as the kernel holds them: set when the
		// outermost layer opened, carried inward (a layer's own traps on real
		// signals fork). See signals_a_subshell_resets.
		uint64_t subshell_signals = 0;
		// The lazy ones: -1 or false until the first write in this layer.
		int umask = -1;
		int cwd_fd = -1;
		lesh::tl::string working_directory;  // with `cwd_fd`
		bool cwd_tried = false;
		bool positional_saved = false;
		bool dir_stack_saved = false;
		bool commands_saved = false;
		bool ties_saved = false;
		bool zsh_tables_saved = false;
		zsh_tables* zsh = nullptr;               // owned: a copy, or null for none
		signal_state::saved_table traps;
		lesh::tl::string positional;             // the arguments, back to back
		lesh::tl::vector<uint32_t> positional_ends;
		lesh::tl::vector<lesh::tl::string> dir_stack;
		command_hash::saved commands;
		lesh::tl::vector<tie_entry> ties;
	};
	lesh::tl::vector<layer_frame> _layers;
	// THE ALREADY-SAVED TEST: a name maps to the depth of the innermost layer
	// that saved it, and a record keeps what it mapped to before. A write saves
	// only for the innermost layer: an outer one either saved the name before
	// the inner one opened, or the name was unchanged between the two marks.
	lesh::tl::name_table<uint32_t> _layer_stamps;
	lesh::tl::name_table<uint32_t> _layer_function_stamps;
	lesh::tl::name_table<uint32_t> _layer_alias_stamps;
	// Array values the layer records copied, indexed from a record's slot.
	lesh::tl::vector<array_storage> _layer_arrays;
	struct saved_function {
		lesh::tl::small_string name;
		bool existed = false;
		uint32_t prior_stamp = 0;
		function_definition definition;
	};
	lesh::tl::vector<saved_function> _layer_functions;
	struct saved_alias {
		lesh::tl::small_string name;
		bool existed = false;
		bool global = false;
		uint32_t prior_stamp = 0;
		origin where{};
		lesh::tl::string text;
	};
	lesh::tl::vector<saved_alias> _layer_aliases;

	// The first-write saves, each for the innermost layer only.
	void save_binding(std::string_view name);
	void note_function_write(std::string_view name) {
		if (layer_depth() != 0) [[unlikely]]
			save_function(name);
	}
	void note_alias_write(std::string_view name) {
		if (layer_depth() != 0) [[unlikely]]
			save_alias(name);
	}
	void save_function(std::string_view name);
	void save_alias(std::string_view name);
	void save_umask();
	bool save_cwd();
	void save_command_hash();
	void save_positional();
	void save_directory_stack();
	void save_ties();
	void save_traps();
	void mark_unscoped(unscoped why) noexcept;
	// A name's stamp put back as a record had it.
	static void restamp(lesh::tl::name_table<uint32_t>& stamps, std::string_view name,
	                    uint32_t prior) noexcept;
	static void copy_array(const array_storage& from, array_storage& to);

	// The record behind $pipestatus / $PIPESTATUS (#421); see record_status.
	// Last, so no member before it moved: the hot ones keep their offsets.
	// _status_style is statuses_style_of(_emulation.shell), which every
	// command asks.
	status_style _status_style = status_style::zsh;
	uint8_t _records_mask = syntax::records_zsh;
	// `_status_more` holds a pipeline longer than the inline array, and keeps
	// its room for the next one.
	uint32_t _status_count = 0;
	int _status_inline[kInlineStatuses]{};
	lesh::tl::vector<int> _status_more;
	bool _status_gone = false;     // zsh's `unset pipestatus`, for good
	bool _status_shadowed = false; // a write made an entry; the next record drops it
	// bash's PIPESTATUS is unset while the count is 0: before the first
	// record and after `unset`.
	// The text the last read built, and the numbers it was built from.
	mutable uint32_t _status_view_count = UINT32_MAX;
	mutable lesh::tl::vector<int> _status_view_ints;
	mutable lesh::tl::vector<char> _status_bytes;
	mutable lesh::tl::vector<uint32_t> _status_ends;
	// The DEBUG trap's `$LINENO` (#428); see pin_lineno. Last, as above.
	lineno_pin _lineno_pin;
	// The text a read of a call_list built.
	mutable lesh::tl::vector<char> _call_bytes[6];
	mutable lesh::tl::vector<uint32_t> _call_ends[6];
	// bash's `local -`: the `set` options a call gives back when it returns.
	struct local_options {
		uint32_t level;
		uint32_t on;
	};
	lesh::tl::vector<local_options> _local_options;
	// zsh_parameters.cpp: the text of each array's last read, and the one a
	// write has made an entry for.
	struct array_listing {
		lesh::tl::vector<char> bytes;
		lesh::tl::vector<uint32_t> ends;
	};
	mutable array_listing _zsh_array_listings[static_cast<size_t>(zsh_array::none)];
	zsh_array _seeded_array = zsh_array::none;
	// One listing per hash that is not functions or options, and the value the
	// last key lookup made.
	struct traced_place { std::string_view name; uint32_t line; };
	[[nodiscard]] traced_place place_of(const call_frame& frame, zsh_array which) const;
	struct table_listings;
	mutable table_listings* _table_listings = nullptr;
	mutable lesh::tl::string _table_value;
	bash_tables* _bash_tables = nullptr;  // null until the first write; owned
	bool _records_history = false;
	bool _history_from_pipe = false;
	int _trace_fd = -1;
	char* const* _script_arguments = nullptr;
	mutable lesh::tl::vector<char> _argument_bytes;
	mutable lesh::tl::vector<uint32_t> _argument_ends;
	// The name `cd` moved to (#334). Here, where it moves no hot field.
	lesh::tl::string _working_directory;
	lesh::tl::vector<std::string_view> _nul_words;  // see argument()
	lesh::tl::vector<lesh::tl::string> _set_aside;  // push_buffer's, in a script
	bool _pid_by_other_name = false;                // see note_pid_name
	// zsh's `$-` and the options it was made from; `shell` is 0 before the first.
	struct zsh_flags_kept {
		options opts;
		std::array<uint64_t, kRecordedOptionWords> recorded;
		char text[80];
		uint8_t size;
		uint8_t shell;
	};
	mutable zsh_flags_kept _zsh_flags{};
};

} // namespace lesh::runtime
