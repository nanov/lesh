#include "ui/completion_provider.h"

#include "ui/fish_completion.h"

namespace lesh::ui {

std::string_view context_name(completion_context context) noexcept {
	switch (context) {
		case completion_context::argument: return "argument";
		case completion_context::option: return "option";
		case completion_context::option_value: return "option_value";
		case completion_context::command: return "command";
		case completion_context::parameter: return "parameter";
		case completion_context::redirection: return "redirection";
	}
	return "argument";
}

std::string_view provider_request::command() const noexcept {
	std::string_view name = word(0);
	if (const std::size_t slash = name.rfind('/'); slash != std::string_view::npos)
		name.remove_prefix(slash + 1);
	return name;
}

provider_registry::provider_registry() noexcept : _fish(tl::make_unique<fish_completions>()) {
	register_core_providers(*this);
}

provider_registry::~provider_registry() = default;

void provider_registry::set_core(std::string_view name, const completion_provider* provider) {
	_entries[name].core = provider;
}

void provider_registry::set_user(std::string_view name, user_provider_fn fn, void* userdata) {
	if (name == "*") {
		_fallback = user_slot{fn, userdata};
		return;
	}
	if (fn == nullptr) {
		if (entry* found = _entries.find(name); found != nullptr)
			found->user = user_slot{};
		return;
	}
	_entries[name].user = user_slot{fn, userdata};
}

bool provider_registry::has_user(std::string_view name) const noexcept {
	if (name == "*")
		return _fallback.fn != nullptr;
	const entry* found = _entries.find(name);
	return found != nullptr && found->user.fn != nullptr;
}

void provider_registry::set_fish(tl::unique<fish_completions> fish) noexcept {
	_fish = std::move(fish);
}

void provider_registry::command_boundary() noexcept {
	if (_fish != nullptr)
		_fish->command_boundary();
}

bool provider_registry::dispatch(const provider_request& request, provider_sink& sink,
                                 provider_source& source) {
	const std::string_view command = request.command();
	provider_call call{&request, &sink};
	// ONE LOOKUP for the two tiers this table holds.
	if (const entry* found = _entries.find(command); found != nullptr) {
		if (found->user.fn != nullptr && found->user.fn(&call, found->user.userdata)) {
			source = provider_source::user;
			return true;
		}
		if (found->core != nullptr && found->core->complete(request, sink)) {
			source = provider_source::core;
			return true;
		}
	} else {
		++_lookups;
	}
	if (_fish != nullptr) {
		const fish_spec* spec = _fish->spec(command, request.knowledge);
		if (spec != nullptr && complete_from_fish(*spec, request, sink)) {
			source = provider_source::fish;
			return true;
		}
	}
	if (_fallback.fn != nullptr && _fallback.fn(&call, _fallback.userdata)) {
		source = provider_source::fallback;
		return true;
	}
	return false;
}

} // namespace lesh::ui
