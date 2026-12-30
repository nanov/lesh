#pragma once

// `lesh.complete.provider` (#308 phase 1): a Lua function that answers Tab for
// one command - or, under `*`, for every command nothing else answered.
//
// THE REGISTRY IS THE UI'S (`ui/completion_provider.h`), and this library is
// below the UI, so it is reached through function pointers the host hands in -
// `complete_abi`, the same shape as the prompt verbs' `prompt_abi`. The registry
// stores a function and a record of this class's; the function turns the call
// into a Lua one.
//
// A PROVIDER RUNS INSIDE THE KEYSTROKE (ADR-0024 lane 1): one protected call,
// under the `provider` context, which may neither fork nor wait. It gets one
// context table - `{ words, current, prefix, context, command }`, reused across
// calls - and returns nil (pass the question to the next tier) or a list of
// candidates: strings, or `{ label, description, kind = "..." }`, with
// `files`, `dirs` or `commands` set to ask for those as well.
//
// ITS HANDLE is ADR-0024's: `:close()` unregisters it, `:alive()` answers
// whether this registration is still the name's.

#include "spec/command_spec.h"
#include "leshtl/heap.h"
#include "leshtl/small_string.h"
#include "leshtl/name_table.h"
#include "leshtl/vector.h"

#include <cstddef>
#include <cstdint>
#include <string_view>

struct lua_State;

namespace lesh::lua {

class key_bindings;

// The registry's verbs, as the UI fills them in. `call` is the registry's
// opaque per-request pointer, valid only during the provider function.
struct complete_abi {
	void* registry = nullptr;
	// Registers `fn(call, userdata)` for `name` (`*` for the fallback); a null
	// `fn` removes the registration.
	void (*set)(void* registry, std::string_view name, bool (*fn)(void* call, void* userdata),
	            void* userdata) = nullptr;
	std::size_t (*word_count)(void* call) = nullptr;
	std::string_view (*word)(void* call, std::size_t at) = nullptr;
	std::size_t (*current)(void* call) = nullptr;
	std::string_view (*context)(void* call) = nullptr;
	// A candidate. `kind` is a LESH_PAGER_* kind with a LESH_PAGER_ORIGIN_*
	// in bits 16-23, as `lesh_pager_add` takes it.
	void (*add)(void* call, std::string_view label, std::string_view description,
	            std::uint32_t kind) = nullptr;
	// 0 the files of the word's directory, 1 only its directories, 2 command
	// names.
	void (*want)(void* call, std::uint32_t what) = nullptr;
	// Whether a pause in the typing asked, and no key (#453), and the answer
	// that leaves this word to Tab: the automatic popup does not open on it.
	bool (*automatic)(void* call) = nullptr;
	void (*leave_to_key)(void* call) = nullptr;
	// Registers a SPEC for `name` (#407): `hooks` resolve it and answer its
	// escape hatches, with `userdata`. Removed as `set` removes.
	void (*set_spec)(void* registry, std::string_view name, const spec::owner_hooks* hooks,
	                 void* userdata) = nullptr;
	// Registers a LUA BUILTIN'S spec for `name` (#422), in the registry's
	// builtin slot: asked after a user provider of the name and before the
	// shipped core, and the one the highlighter checks a line against. Null
	// `hooks` removes it.
	void (*set_builtin_spec)(void* registry, std::string_view name, const spec::owner_hooks* hooks,
	                         void* userdata) = nullptr;
};

// A builtin spec's flags (#422).
enum : std::uint8_t {
	// `--help` is the builtin's own word: no help is generated.
	builtin_spec_no_help = 1u << 0,
	// Declared on a `lesh.lazy` line: kept when the module it loads registers
	// the builtin without a spec of its own.
	builtin_spec_lazy = 1u << 1,
};

class completion_providers {
public:
	completion_providers(lua_State* L, key_bindings& tasks) noexcept;
	~completion_providers();
	LESH_TL_CLASS_HEAP

	completion_providers(const completion_providers&) = delete;
	completion_providers& operator=(const completion_providers&) = delete;

	// The registry's verbs; null - a unit test with no session, a config
	// check - means `add` answers "no line editor". Attaching registers every
	// live record with the new registry.
	void attach(const complete_abi* abi) noexcept;

	// `lesh.api.complete_provider(name, fn, file, line)`: LESH_OK with
	// `generation` naming this registration, or LESH_ERR_NOTFOUND with no
	// registry to register in. A TABLE at `fn_index` is a spec (#407), kept
	// as it is and compiled on the command's first Tab.
	std::int32_t add(lua_State* L, std::string_view name, int fn_index, std::string_view file,
	                 std::uint32_t line, std::uint32_t& generation);
	// A handle's `close`: LESH_ERR_NOTFOUND unless `generation` is still the
	// name's live registration.
	std::int32_t remove(std::string_view name, std::uint32_t generation) noexcept;
	// Takes off what `file` or a file below `folder` made (#540).
	void remove_from(std::string_view file, std::string_view folder);
	[[nodiscard]] bool live(std::string_view name, std::uint32_t generation) const noexcept;

	// How many times `name`'s provider raised, for the tests.
	[[nodiscard]] std::uint64_t errors(std::string_view name) const noexcept;

	struct record;

	// A LUA BUILTIN'S SPEC (#422): the table at `table_index` (0: none), kept
	// as it is and compiled on its first use - a call, a `--help`, a Tab, a
	// highlight. Works with no registry attached: a script validates too. No
	// table removes the name's spec, except one a `lesh.lazy` line declared
	// (`builtin_spec_lazy`) when this registration is not from one. Raises
	// nothing.
	void set_builtin_spec(lua_State* L, std::string_view name, int table_index,
	                      std::string_view usage, std::uint8_t flags, std::string_view file,
	                      std::uint32_t line);
	// Whether any builtin has a spec: one load, so a builtin without one pays
	// nothing more.
	[[nodiscard]] bool has_builtin_specs() const noexcept { return _builtin_live != 0; }
	// The live builtin spec record of `name`, or null.
	[[nodiscard]] record* builtin_record(std::string_view name) const noexcept;
	// Its compiled spec - compiled now if it was not - or null when it cannot
	// be (reported once). `expand` builds deferred node `node` of `spec` and
	// answers the spec that holds it.
	const spec::command_spec* resolve(record& one);
	const spec::command_spec* expand(record& one, const spec::command_spec& spec, spec::index node);
	[[nodiscard]] static std::string_view usage(const record& one) noexcept;
	[[nodiscard]] static std::uint8_t flags(const record& one) noexcept;

private:
	static bool on_complete(void* call, void* record);
	static const spec::command_spec* on_resolve(void* record);
	static bool on_dynamic(void* call, void* record, std::uint32_t id, const spec::position& at);
	static const spec::command_spec* on_expand(void* record, const spec::command_spec& spec,
	                                           spec::index node);
	static const spec::owner_hooks kSpecHooks;
	// Compiles `one`'s table with the subtrees it has descended into.
	const spec::command_spec* compile(record& one);
	// `at`: where a spec's escape hatch was asked, for `ctx.path` and `ctx.option`;
	// null for a provider function.
	bool call_function(record& one, int fn_ref, void* call, const spec::position* at = nullptr);
	void report(record& one, const char* message);
	void publish(record& one) const noexcept;
	// Every live registration out of the attached registry.
	void unpublish_all() noexcept;
	void forget_compiled(record& one) noexcept;
	[[nodiscard]] record* find(std::string_view name) const noexcept;

	lua_State* _L;
	lua_State* _lane = nullptr;
	int _lane_ref = -2;  // LUA_NOREF
	int _ctx_ref = -2;
	int _words_ref = -2;
	std::size_t _words_length = 0;
	int _path_ref = -2;
	std::size_t _path_length = 0;
	key_bindings* _tasks;
	const complete_abi* _abi = nullptr;
	tl::vector<tl::unique<record>> _records;
	// The builtins' specs (#422), one per name, apart from the providers: a
	// name may have both, and the user's provider answers its Tab first.
	tl::vector<tl::unique<record>> _builtin_specs;
	// By name, for the check before every call: one hash, not a scan.
	tl::name_table<record*> _builtin_index;
	std::size_t _builtin_live = 0;
};

} // namespace lesh::lua
