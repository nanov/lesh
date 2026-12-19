#pragma once

// `leshper import atuin` (#251): atuin's history, into lesh's.
//
// WHAT AN IMPORTED COMMAND IS. One record per distinct command line - lesh's
// dedup key, the same one the merge walk and the vacuum use - carrying the
// newest run's timestamp (atuin's nanoseconds, to seconds), working directory
// and exit status, and the low 64 bits of atuin's session id. It enters
// `history.data` through an ordinary vacuum, so it ranks among the OTHER
// sessions by recency and never as this session's own (#248).
//
// DURATION IS DROPPED. atuin records one and `history.fbs` has no field for
// it; adding one is a format change (ADR-0010) that this ticket does not make.
//
// IDEMPOTENT BY CONSTRUCTION. A row is SKIPPED when lesh already holds its
// command line at the same time or later, when a newer row of this import
// already carries that command line, when atuin marked it deleted, or when it
// has no command, and when the history cap evicts it as older than everything
// kept (the vacuum places imported runs by their own times). Everything else
// is IMPORTED. A second run over the same file
// therefore finds every command already there at its newest time and imports
// nothing.
//
// READ-ONLY on atuin's side, by `sqlite_reader`'s construction: both files are
// opened `O_RDONLY`, and nothing beside them is created.

#include "runtime/builtins.h"
#include "ui/history/store.h"
#include "leshtl/function_ref.h"
#include "leshtl/small_string.h"

#include <cstddef>
#include <optional>

namespace lesh::ui::history {

struct import_report {
	std::size_t imported = 0;
	std::size_t skipped = 0;
	// Rows read from atuin's table, deleted ones included.
	std::size_t rows = 0;
	// Snapshot reads repeated because atuin checkpointed mid-read.
	std::size_t retries = 0;
};

// Imports `atuin_db` into `target`, which must be open on a data directory. False
// with `error` set when the file cannot be read or the vacuum that writes the
// records does not land; nothing has been written to lesh's history then.
[[nodiscard]] bool import_atuin(store& target, std::string_view atuin_db,
                                import_report& report, tl::small_string& error);

// What `leshper import` reaches through (runtime/builtins.h). A STORE OF ITS OWN
// per import, opened on the data directory, rather than the session's: the
// import is a vacuum, which is a sibling's operation in ADR-0010's terms, and
// an interactive session's store picks the new `history.data` up through its
// watch exactly as it does a sibling terminal's. So one implementation serves
// both modes, and `src/main.cpp` installs it in both.
namespace test_hooks {

// Called with the attempt number (from 0) between each snapshot's `open` and
// its `scan`, where a checkpoint landing would tear the read. Null in every
// shipping run. BORROWED (#350 stage 6c), as the store's vacuum hook is: the
// caller keeps the callable alive until it sets null again.
void set_between_open_and_scan(tl::function_ref<void(int attempt)> hook);

} // namespace test_hooks

class import_console final : public runtime::history_console {
public:
	// `data_directory` is lesh's (`store::default_data_directory()`); nullopt
	// makes every import the "no history" error.
	explicit import_console(std::optional<tl::small_string> data_directory)
		: _directory(std::move(data_directory)) {}
	// The shell's own (#262): the directory is decided at each import, from
	// `$LESH_HISTDIR` or the default, so it is the one the session's store
	// opens in.
	explicit import_console(const runtime::shell_state& state) : _state(&state) {}

	import_result import_atuin(std::string_view path) override;

private:
	std::optional<tl::small_string> _directory;
	const runtime::shell_state* _state = nullptr;
};

} // namespace lesh::ui::history
