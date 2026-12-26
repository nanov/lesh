#include "ui/spec_completion.h"

#include "leshper/state.h"

namespace lesh::ui {
namespace {

using leshper::pager_kind;
using leshper::pager_origin;

void offer_value(const spec::command_spec& spec, spec::index v, const provider_request& request,
                 provider_sink& sink, const spec::owner_hooks* hooks, void* userdata,
                 const spec::position& at) {
	const spec::value& one = spec.value_at(v);
	for (const spec::choice& c : spec.choices(one))
		sink.add(spec.view(c.label), pager_kind::word, spec.view(c.description));
	if (one.from != 0)
		offer_sources(one.from, request, sink);
	if (!one.suits.empty())
		sink.suitable(spec.view(one.suits));
	if (one.dynamic != spec::kNone && hooks != nullptr && hooks->dynamic != nullptr) {
		sink.answer_depends_on_word();
		provider_call call{&request, &sink};
		(void)hooks->dynamic(&call, userdata, one.dynamic, at);
	}
}

// Whether `o` may still be offered: unused, or repeatable, excluded by
// nothing used, and - when it has requirements - one of them used.
[[nodiscard]] bool still_open(const spec::command_spec& spec, spec::index o,
                              const spec::position& at) noexcept {
	const spec::option& one = spec.option_at(o);
	if (at.was_used(o) && (one.flags & spec::option_repeatable) == 0)
		return false;
	for (const spec::index other : spec.exclusions(one))
		if (at.was_used(other))
			return false;
	if (one.requirement_count == 0)
		return true;
	for (const spec::index other : spec.requirements(one))
		if (at.was_used(other))
			return true;
	return false;
}

bool offer_options(const spec::command_spec& spec, const spec::position& at,
                   std::string_view prefix, provider_sink& sink) {
	// Options declared only to parse by: someone else lists them.
	if ((spec.at(at.node).flags & spec::node_options_incomplete) != 0)
		return false;
	bool any = false;
	const bool no_forms = prefix.substr(0, 4) == "--no";
	bool held_back = false;
	for (spec::index n = at.node; n != spec::kNone; n = spec.at(n).parent) {
		const spec::node& one = spec.at(n);
		for (spec::index o = one.first_option; o < one.first_option + one.option_count; ++o) {
			const spec::option& option = spec.option_at(o);
			if (n != at.node && (option.flags & spec::option_persistent) == 0)
				continue;
			any = true;
			if (!still_open(spec, o, at))
				continue;
			if ((option.flags & spec::option_no_form) != 0) {
				held_back = true;
				if (!no_forms)
					continue;
			}
			const std::string_view description = spec.view(option.description);
			for (const spec::text& name : spec.names(option)) {
				const std::string_view spelled = spec.view(name);
				char joined[64];
				if ((option.flags & spec::option_joins_value) != 0 && spelled.substr(0, 2) == "--"
				    && spelled.size() < sizeof joined) {
					spelled.copy(joined, spelled.size());
					joined[spelled.size()] = '=';
					sink.add(std::string_view{joined, spelled.size() + 1}, pager_kind::plain, description,
					         pager_origin::option);
				} else {
					sink.add(spelled, pager_kind::word, description, pager_origin::option);
				}
			}
		}
	}
	if (held_back)
		sink.answer_changes_at("--no");
	return any;
}

} // namespace

bool complete_from_spec(const spec::command_spec& whole, const provider_request& request,
                        provider_sink& sink, const spec::owner_hooks* hooks, void* userdata) {
	// A DEFERRED SUBTREE on the way is built by its owner, and the walk done
	// again over the spec that holds it; once built, it never stops a walk.
	const spec::command_spec* built = &whole;
	spec::position at;
	for (int expansions = 0;; ++expansions) {
		spec::resolve(*built, request.words, request.current, at);
		if (at.deferred == spec::kNone)
			break;
		if (hooks == nullptr || hooks->expand == nullptr || expansions == 64)
			return false;
		built = hooks->expand(userdata, *built, at.deferred);
		if (built == nullptr)
			return false;
	}
	const spec::command_spec& spec = *built;
	switch (at.what) {
		case spec::position::kind::unknown:
			return false;
		case spec::position::kind::option_name:
			return offer_options(spec, at, request.prefix, sink);
		case spec::position::kind::option_value: {
			if (at.value_at != 0)
				sink.narrow(at.value_at);
			offer_value(spec, spec.option_at(at.option).value, request, sink, hooks, userdata, at);
			return true;
		}
		case spec::position::kind::operand:
			break;
	}
	const spec::node& here = spec.at(at.node);
	if (at.subcommand)
		sink.subcommands_of(request.command(), spec, at.node);
	if (at.subcommand)
		for (spec::index c = here.first_child; c < here.first_child + here.child_count; ++c)
			if ((spec.at(c).flags & spec::node_hidden) == 0)
				sink.add(spec.view(spec.at(c).name), pager_kind::word, spec.view(spec.at(c).description));
	// Where a subcommand may be named, `rest` is what an operand that names
	// none is: only a declared first positional is offered beside them.
	const spec::index v = !at.subcommand ? spec.operand_value(at.node, at.operand)
	                      : here.positional_count != 0 ? spec.operand_value(at.node, 0)
	                                                   : spec::kNone;
	if (v == spec::kNone)
		return at.subcommand;
	offer_value(spec, v, request, sink, hooks, userdata, at);
	return true;
}

bool spec_provider::complete(const provider_request& request, provider_sink& sink) const {
	return complete_from_spec(spec(), request, sink);
}

const spec::command_spec& spec_provider::spec() const {
	if (_spec == nullptr)
		_spec = _build();
	return *_spec;
}

} // namespace lesh::ui
