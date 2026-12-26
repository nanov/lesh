#pragma once

// WHAT A PROJECT'S OWN FILE NAMES (#407): the scripts of the nearest
// `package.json`, for npm, yarn, pnpm and bun, each with the command it runs, the
// packages it asks for, for `npm uninstall` and `update`, each with the version, and
// the targets of the Makefile that make would read, each with its `## text`.
//
// READ, NEVER RUN: no npm and no make. A target that make only knows after working
// something out (`$(TARGETS):`, a pattern) is not offered.
//
// ONE FILE OF EACH KIND IS KEPT, the last one asked about, under its size, times
// and inode. A file larger than `k_most_text` is not read: it is no list that
// somebody wrote.

#include "ui/completion_provider.h"

namespace lesh::ui {

inline constexpr std::size_t k_most_text = std::size_t{1} << 20;

void register_project_providers(provider_registry& into);

} // namespace lesh::ui
