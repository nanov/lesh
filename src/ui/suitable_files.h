#pragma once

// WHICH FILES SUIT A COMMAND (#407): `tsc` takes `.ts`, `tar xf` an archive. They
// stand first in the list, and every other file stays in it behind them.
//
// The spec model says it (`spec::value::suits`). A command's own source may have
// said so already, as fish's files do; for the others there is a table here, one
// small spec per command, made on the first Tab that lists files for it. This
// one only ever orders files: it offers nothing and hides nothing.

#include "leshtl/heap.h"
#include "leshtl/name_table.h"
#include "spec/command_spec.h"
#include "ui/completion_provider.h"

#include <string_view>

namespace lesh::ui {

class suitable_files {
public:
	// What suits the word `request` is about, as `spec::suits` reads it, or empty.
	[[nodiscard]] std::string_view for_word(const provider_request& request);

private:
	struct entry {
		bool looked = false;
		tl::unique<spec::command_spec> spec;  // null: nothing is known
	};
	tl::name_table<entry> _entries;
};

} // namespace lesh::ui
