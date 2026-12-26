#include "ui/background_names.h"

#include "ui/account_names.h"
#include "ui/brew_names.h"
#include "ui/cargo_names.h"
#include "ui/kube_names.h"
#include "ui/manual_names.h"
#include "ui/pip_names.h"
#include "ui/process_names.h"

namespace lesh::ui {

background_kind background_kind_of(std::string_view command) noexcept {
	struct row {
		std::string_view names;
		background_kind kind;
	};
	static constexpr row kRows[] = {
		{" kill pkill pgrep killall ", background_kind::processes},
		{" brew ", background_kind::brew},
		{" kubectl kubecolor oc helm flux k9s stern kubectx kubens ", background_kind::kube},
		{" man ", background_kind::manual},
		{" chown chgrp ", background_kind::accounts},
		{" cargo ", background_kind::cargo},
	};
	for (const row& one : kRows)
		if (listed(one.names, command))
			return one.kind;
	return is_pip(command) ? background_kind::pip : background_kind::none;
}

tl::unique<background_names> make_background(background_kind kind) {
	switch (kind) {
		case background_kind::processes: return tl::make_unique<process_names>();
		case background_kind::brew: return tl::make_unique<brew_names>();
		case background_kind::kube: return tl::make_unique<kube_names>();
		case background_kind::manual: return tl::make_unique<manual_names>();
		case background_kind::accounts: return tl::make_unique<account_names>();
		case background_kind::cargo: return tl::make_unique<cargo_names>();
		case background_kind::pip: return tl::make_unique<pip_names>();
		case background_kind::none: break;
	}
	return nullptr;
}

background_names::verdict background_names::want(const provider_request& request) {
	// AN OPEN LIST STAYS WHAT IT IS, made with these names or without them.
	if (request.open)
		return _at == stage::known && !_fell_back ? verdict::known : verdict::nothing;
	_fell_back = false;
	const bool other = prepare(request);
	if (other || _at == stage::none
	    || (_at == stage::known && request.waits != source_patience::waited && _now() - _when >= k_good)) {
		_at = stage::owed;
		if (_owe != nullptr)
			_owe(_owe_userdata);
	}
	if (_at == stage::known)
		return verdict::known;
	if (request.waits == source_patience::may_wait)
		return verdict::waiting;
	_fell_back = true;
	return verdict::nothing;
}

bool background_names::step() {
	if (_at != stage::owed && _at != stage::reading)
		return false;
	const bool begins = _at == stage::owed;
	_at = stage::reading;
	if (read(begins)) {
		_at = stage::known;
		_when = _now();
		if (_ready != nullptr)
			_ready(_ready_userdata);
	}
	return true;
}

void background_names::command_boundary() noexcept {
	if (_at != stage::none)
		forget();
	_at = stage::none;
}

bool listed(std::string_view words, std::string_view word) noexcept {
	for (std::size_t at = 0; !word.empty() && (at = words.find(word, at)) != std::string_view::npos; ++at)
		if (at != 0 && words[at - 1] == ' ' && at + word.size() < words.size()
		    && words[at + word.size()] == ' ')
			return true;
	return false;
}

bool given_already(const provider_request& request, std::size_t first, std::string_view word) noexcept {
	for (std::size_t i = first; i < request.current; ++i)
		if (request.words[i] == word)
			return true;
	return false;
}

} // namespace lesh::ui
