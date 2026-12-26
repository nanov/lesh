#pragma once

// A COMMAND SPEC'S CANDIDATES (#407 phase 1, ADR-0026).
//
// `spec::resolve` says where the cursor is - an option's name, its value, an
// operand, a subcommand - and this turns that into candidates in a provider's
// sink: the options still unused, with every spelling and its description; a
// value's choices, its named sources and its owner's escape hatch; the
// subcommands with theirs. Like any provider it puts in everything and the
// completer filters.
//
// WHAT PASSES. An operand the spec says nothing about, an option word at a
// node that declares no options (or declares them only for parsing), and an
// option the spec does not know with a value joined to it: each returns
// false, so the next tier - fish's files, the paths - answers it.

#include "spec/command_spec.h"
#include "ui/completion_provider.h"

namespace lesh::ui {

// What `spec` offers for `request`. `hooks` and `userdata` answer a value's
// escape hatch; null when the spec has none.
bool complete_from_spec(const spec::command_spec& spec, const provider_request& request,
                        provider_sink& sink, const spec::owner_hooks* hooks = nullptr,
                        void* userdata = nullptr);

// Every candidate the named `sources` list for `request` (completion_core.cpp:
// signals, jobs, hosts, branches and the rest are the core's).
void offer_sources(spec::sources from, const provider_request& request, provider_sink& sink);
// The signals as options, `-TERM`, each with what it is.
void offer_signal_options(provider_sink& sink);

// A hand-written spec as a core provider: built by `build` on its command's
// first Tab, read on every one after.
class spec_provider final : public completion_provider {
public:
	using build_fn = tl::unique<spec::command_spec> (*)();
	explicit spec_provider(build_fn build) noexcept : _build(build) {}

	bool complete(const provider_request& request, provider_sink& sink) const override;

	// The spec, built if it was not; for the tests.
	[[nodiscard]] const spec::command_spec& spec() const;

private:
	build_fn _build;
	mutable tl::unique<spec::command_spec> _spec;
};

} // namespace lesh::ui
