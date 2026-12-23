#pragma once

// THE COMPLETION REGISTRY'S VERBS, FOR LUA (#308), the way `lua_prompt_verbs.h`
// hands over the prompt's: `lesh_lua` sits below this layer, so the registry
// reaches it as function pointers. Inline so the session and the tests that
// stand one up build the same table.

#include "leshper/abi.h"
#include "lua/providers.h"
#include "ui/completion_provider.h"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace lesh::ui {

// `lesh.complete.provider` registers through these, and a Lua provider reads
// its request and fills its sink through them.
inline lua::complete_abi make_complete_abi(provider_registry& registry) {
	lua::complete_abi abi;
	abi.registry = &registry;
	abi.set = [](void* r, std::string_view name, bool (*fn)(void*, void*), void* userdata) {
		static_cast<provider_registry*>(r)->set_user(name, fn, userdata);
	};
	abi.word_count = [](void* c) -> std::size_t {
		return static_cast<provider_call*>(c)->request->words.size();
	};
	abi.word = [](void* c, std::size_t at) -> std::string_view {
		return static_cast<provider_call*>(c)->request->word(at);
	};
	abi.current = [](void* c) -> std::size_t {
		return static_cast<provider_call*>(c)->request->current;
	};
	abi.context = [](void* c) -> std::string_view {
		return context_name(static_cast<provider_call*>(c)->request->context);
	};
	abi.add = [](void* c, std::string_view label, std::string_view description, std::uint32_t kind) {
		const std::uint32_t base = kind & 0xFFu;
		const std::uint32_t origin = (kind >> LESH_PAGER_ORIGIN_SHIFT) & 0xFFu;
		static_cast<provider_call*>(c)->sink->add(
			label, static_cast<leshper::pager_kind>(base <= LESH_PAGER_FILE ? base : LESH_PAGER_WORD),
			description,
			static_cast<leshper::pager_origin>(origin <= LESH_PAGER_ORIGIN_BRANCH ? origin : 0));
	};
	abi.want = [](void* c, std::uint32_t what) {
		provider_sink& sink = *static_cast<provider_call*>(c)->sink;
		if (what == 0)
			sink.files();
		else if (what == 1)
			sink.directories();
		else if (what == 2)
			sink.commands();
	};
	abi.automatic = [](void* c) -> bool {
		return static_cast<provider_call*>(c)->request->automatic;
	};
	abi.leave_to_key = [](void* c) { static_cast<provider_call*>(c)->sink->leave_to_key(); };
	abi.set_spec = [](void* r, std::string_view name, const spec::owner_hooks* hooks, void* userdata) {
		static_cast<provider_registry*>(r)->set_user_spec(name, hooks, userdata);
	};
	abi.set_builtin_spec = [](void* r, std::string_view name, const spec::owner_hooks* hooks,
	                          void* userdata) {
		static_cast<provider_registry*>(r)->set_builtin_spec(name, hooks, userdata);
	};
	return abi;
}

} // namespace lesh::ui
