#include "ui/completion_provider.h"

#include "ui/background_names.h"
#include "ui/fish_completion.h"
#include "ui/git_completion.h"
#include "ui/git_refs.h"
#include "ui/docker_names.h"
#include "ui/man_options.h"
#include "ui/spec_completion.h"
#include "ui/suitable_files.h"

#include <algorithm>
#include <iterator>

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

bool start_directory(const provider_request& request, tl::small_string& into) {
	std::string_view pwd;
	if (request.knowledge == nullptr || !request.knowledge->variable("PWD", pwd)
	    || !pwd.starts_with('/'))
		return false;
	while (pwd.size() > 1 && pwd.back() == '/')
		pwd.remove_suffix(1);
	into.assign(pwd);
	return true;
}

bool go_to(const provider_request& request, std::string_view value, tl::small_string& at) {
	std::string_view home;
	if (value.find_first_of("$`*?[") != std::string_view::npos)
		return false;
	if (value.starts_with('~')) {
		if ((value.size() > 1 && value[1] != '/') || request.knowledge == nullptr
		    || !request.knowledge->variable("HOME", home) || !home.starts_with('/'))
			return false;
		at.assign(home);
		value.remove_prefix(1);
	} else if (value.starts_with('/')) {
		at.clear();
	}
	while (!at.empty() && at.back() == '/')
		at.pop_back();
	while (!value.empty()) {
		const std::string_view part = value.substr(0, value.find('/'));
		value.remove_prefix(std::min(part.size() + 1, value.size()));
		if (part == "..")
			at.resize(at.empty() ? 0 : at.rfind('/'));
		else if (!part.empty() && part != ".")
			at.append("/").append(part);
	}
	if (at.empty())
		at.push_back('/');
	return true;
}

provider_registry::provider_registry() noexcept
	: _fish(tl::make_unique<fish_completions>()), _git(tl::make_unique<git_completion>()),
	  _refs(tl::make_unique<git_refs>()), _docker(tl::make_unique<docker_names>()) {
	register_core_providers(*this);
	_git->set_fish(_fish.get());
	set_core("git", _git.get());
	set_core("docker", _docker.get());
}

provider_registry::~provider_registry() = default;

void provider_registry::set_core(std::string_view name, const completion_provider* provider) {
	_entries[name].core = provider;
}

bool provider_registry::user_slot::ask(const provider_request& request, provider_sink& sink) const {
	if (fn != nullptr) {
		sink.answer_depends_on_word();
		provider_call call{&request, &sink};
		return fn(&call, userdata);
	}
	if (spec == nullptr)
		return false;
	// A user spec is built on its first Tab; one that cannot be passes.
	const spec::command_spec* const built = spec->resolve(userdata);
	return built != nullptr && complete_from_spec(*built, request, sink, spec, userdata);
}

void provider_registry::set_user(std::string_view name, user_provider_fn fn, void* userdata) {
	const user_slot slot{fn, nullptr, fn == nullptr ? nullptr : userdata};
	if (name == "*") {
		_fallback = slot;
		return;
	}
	if (fn == nullptr) {
		if (entry* found = _entries.find(name); found != nullptr)
			found->user = user_slot{};
		return;
	}
	_entries[name].user = slot;
}

void provider_registry::set_user_spec(std::string_view name, const spec::owner_hooks* hooks,
                                      void* userdata) {
	if (hooks == nullptr) {
		set_user(name, nullptr, nullptr);
		return;
	}
	const user_slot slot{nullptr, hooks, userdata};
	if (name == "*")
		_fallback = slot;
	else
		_entries[name].user = slot;
}

void provider_registry::set_builtin_spec(std::string_view name, const spec::owner_hooks* hooks,
                                         void* userdata) {
	if (hooks == nullptr) {
		if (entry* found = _entries.find(name); found != nullptr)
			found->builtin = user_slot{};
		return;
	}
	_entries[name].builtin = user_slot{nullptr, hooks, userdata};
}

const spec::command_spec* provider_registry::builtin_spec(std::string_view name) const {
	const entry* found = _entries.find(name);
	if (found == nullptr || found->builtin.spec == nullptr)
		return nullptr;
	return found->builtin.spec->resolve(found->builtin.userdata);
}

bool provider_registry::has_user(std::string_view name) const noexcept {
	if (name == "*")
		return _fallback.live();
	const entry* found = _entries.find(name);
	return found != nullptr && found->user.live();
}

void provider_registry::set_fish(tl::unique<fish_completions> fish) noexcept {
	_fish = std::move(fish);
	if (_fish != nullptr && _owe != nullptr)
		_fish->defer_stores(_owe, _owe_userdata);
	_git->set_fish(_fish.get());
}

void provider_registry::on_work(owe_fn owe, void* userdata) noexcept {
	_owe = owe;
	_owe_userdata = userdata;
	if (_fish != nullptr)
		_fish->defer_stores(owe, userdata);
	_git->on_work(owe, userdata);
	_refs->on_work(owe, userdata);
	_docker->on_work(owe, userdata);
}

void provider_registry::on_source_done(owe_fn ready, void* userdata) noexcept {
	_git->on_changes(ready, userdata);
	_refs->on_read(ready, userdata);
	_docker->on_read(ready, userdata);
	_source_done = ready;
	_source_done_userdata = userdata;
}

std::string_view provider_registry::suitable_for(const provider_request& request) {
	if (_suitable == nullptr)
		_suitable = tl::make_unique<suitable_files>();
	return _suitable->for_word(request);
}

background_names* provider_registry::background(std::string_view command) {
	static_assert(k_backgrounds == static_cast<std::size_t>(background_kind::count));
	const background_kind kind = background_kind_of(command);
	if (kind == background_kind::none || _owe == nullptr)
		return nullptr;
	tl::unique<background_names>& one = _backgrounds[static_cast<std::size_t>(kind)];
	if (one == nullptr) {
		one = make_background(kind);
		one->on_work(_owe, _owe_userdata);
		one->on_read(_source_done, _source_done_userdata);
	}
	return one.get();
}

bool provider_registry::read_step() {
	if (_refs->step() || _docker->step() || (_man != nullptr && _man->step()))
		return true;
	return std::any_of(std::begin(_backgrounds), std::end(_backgrounds),
	                   [](const tl::unique<background_names>& one) { return one != nullptr && one->step(); });
}

void provider_registry::word_begins(const provider_request& request) {
	if (request.command() == "git")
		_git->word_begins(request);
}

bool provider_registry::idle_step() {
	return (_fish != nullptr && _fish->store_step()) || _git->step();
}

void provider_registry::command_boundary() noexcept {
	if (_fish != nullptr)
		_fish->command_boundary();
	_git->command_boundary();
	_refs->command_boundary();
	_docker->command_boundary();
	if (_man != nullptr)
		_man->command_boundary();
	for (const tl::unique<background_names>& one : _backgrounds)
		if (one != nullptr)
			one->command_boundary();
}

bool provider_registry::dispatch(const provider_request& request, provider_sink& sink,
                                 provider_source& source) {
	const std::string_view command = request.command();
	// ONE LOOKUP for the two tiers this table holds.
	const entry* const found = _entries.find(command);
	if (found != nullptr) {
		if (found->user.live() && found->user.ask(request, sink)) {
			source = provider_source::user;
			return true;
		}
		if (found->builtin.live() && found->builtin.ask(request, sink)) {
			source = provider_source::user;
			return true;
		}
	} else {
		++_lookups;
	}
	// The names the machine knows, and then what is known of the command itself.
	if (const background_names* names = background(command);
	    (names != nullptr && names->complete(request, sink))
	    || (found != nullptr && found->core != nullptr && found->core->complete(request, sink))) {
		source = provider_source::core;
		return true;
	}
	if (_fish != nullptr) {
		// A FISH FILE THAT SAYS ANYTHING answers for its command, as #308's
		// reader did: what the spec leaves undeclared is not passed on.
		if (const spec::command_spec* spec = _fish->spec(command, request.knowledge, request.slow); spec != nullptr) {
			(void)complete_from_spec(*spec, request, sink);
			source = provider_source::fish;
			return true;
		}
	}
	if (_fallback.live() && _fallback.ask(request, sink)) {
		source = provider_source::fallback;
		return true;
	}
	// THE MANUAL PAGE, for an option of a command nobody knows (#407). Git's own
	// source has said what there is to say of git.
	if (request.prefix.starts_with('-') && _owe != nullptr && command != "git") {
		if (_man == nullptr) {
			_man = tl::make_unique<man_options>();
			_man->on_work(_owe, _owe_userdata);
			_man->on_read(_source_done, _source_done_userdata);
		}
		if (_man->complete(request, sink)) {
			source = provider_source::man;
			return true;
		}
	}
	return false;
}

} // namespace lesh::ui
