#include "ui/history/import.h"

#include "ui/history/sqlite_reader.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"
#include "leshtl/name_table.h"

#include <algorithm>
#include <cstdint>
#include <string_view>

namespace lesh::ui::history {

namespace {

// Snapshot reads before giving up on a database atuin keeps checkpointing.
constexpr int k_attempts = 3;

tl::function_ref<void(int)>& between_open_and_scan() {
	static tl::function_ref<void(int)> hook;
	return hook;
}

struct row {
	tl::small_string cmd;
	tl::small_string cwd;
	std::uint64_t when = 0;
	std::int32_t exit_code = 0;
	std::uint64_t session_id = 0;
	std::size_t order = 0;  // the row's place in atuin's order, for a stable sort
};

// atuin's session is a uuid as 32 hex digits (or with dashes): its low 64 bits,
// the way lesh keeps its own (ADR-0010 §Tier 1). Zero when it is not hex.
std::uint64_t low_bits_of(std::string_view hex) {
	std::uint64_t out = 0;
	int digits = 0;
	for (auto at = hex.rbegin(); at != hex.rend() && digits < 16; ++at) {
		const char c = *at;
		std::uint64_t nibble = 0;
		if (c >= '0' && c <= '9')
			nibble = static_cast<std::uint64_t>(c - '0');
		else if (c >= 'a' && c <= 'f')
			nibble = static_cast<std::uint64_t>(c - 'a' + 10);
		else if (c >= 'A' && c <= 'F')
			nibble = static_cast<std::uint64_t>(c - 'A' + 10);
		else if (c == '-')
			continue;
		else
			return 0;
		out |= nibble << (4 * digits);
		++digits;
	}
	return out;
}

std::span<const std::byte> as_bytes(std::string_view text) {
	return {reinterpret_cast<const std::byte*>(text.data()), text.size()};
}

bool read_rows(std::string_view path, tl::vector<row>& rows, import_report& report,
               tl::small_string& error) {
	static constexpr std::string_view columns[] = {"timestamp", "exit",    "command",
	                                               "cwd",       "session", "deleted_at"};
	for (int attempt = 0; attempt < k_attempts; ++attempt) {
		rows.clear();
		report.rows = 0;
		sqlite::reader db;
		if (!db.open(path, error))
			return false;
		if (between_open_and_scan())
			between_open_and_scan()(attempt);
		const bool read = db.scan("history", columns, [&](std::span<const sqlite::value> got) {
			++report.rows;
			// Deleted (`atuin history delete`), or nothing to run: never imported.
			if (got[5].type != sqlite::value::kind::null || got[2].type != sqlite::value::kind::text
			    || got[2].bytes.empty())
				return true;
			row one;
			one.cmd.assign(got[2].bytes);
			if (got[3].type == sqlite::value::kind::text)
				one.cwd.assign(got[3].bytes);
			const std::int64_t ns =
				got[0].type == sqlite::value::kind::integer ? got[0].integer : 0;
			one.when = ns > 0 ? static_cast<std::uint64_t>(ns / 1'000'000'000) : 0;
			if (got[1].type == sqlite::value::kind::integer)
				one.exit_code = static_cast<std::int32_t>(got[1].integer);
			if (got[4].type == sqlite::value::kind::text)
				one.session_id = low_bits_of(got[4].bytes);
			rows.push_back(std::move(one));
			return true;
		}, error);
		// STABLE IS ASKED ON BOTH PATHS. A checkpoint landing mid-read usually
		// shows up as a page that does not parse, which is the scan's error, not
		// a wrong row; only a file that is still what `open` saw makes that
		// error the file's own.
		if (db.stable())
			return read;
		++report.retries;
	}
	error = "the database kept changing while it was read";
	return false;
}

} // namespace

void test_hooks::set_between_open_and_scan(tl::function_ref<void(int attempt)> hook) {
	between_open_and_scan() = hook;
}

bool import_atuin(store& target, std::string_view atuin_db, import_report& report,
                  tl::small_string& error) {
	report = import_report{};
	tl::vector<row> rows;
	if (!read_rows(atuin_db, rows, report, error))
		return false;

	// What lesh holds now: each command line once, at its newest known time.
	struct known {
		std::uint64_t when = 0;
		std::uint32_t runs = 0;
	};
	tl::name_table<known> held;
	target.for_each_merged_newest_first([&held](const merged_entry& one) {
		const std::string_view cmd{reinterpret_cast<const char*>(one.what.cmd.data()),
		                           one.what.cmd.size()};
		auto [at, fresh] = held.try_emplace(cmd, known{one.what.when, one.what.runs});
		if (!fresh && at->when < one.what.when)
			at->when = one.what.when;
		return true;
	});

	// NEWEST FIRST, so the first row of a command line is the run to keep and
	// every older one is a skip - whatever order atuin's rowids are in.
	// Stable by `order`, with `std::sort`: `std::stable_sort` takes its buffer
	// from `operator new`, which the lesh binary does not have (#350 stage 6d).
	for (std::size_t i = 0; i < rows.size(); ++i)
		rows[i].order = i;
	std::sort(rows.begin(), rows.end(), [](const row& a, const row& b) {
		return a.when != b.when ? a.when > b.when : a.order < b.order;
	});
	// THE SKIPPED ROWS ARE THE COUNT (#473): how often atuin saw it run, but for
	// the times it was not found.
	tl::name_table<std::uint32_t> runs;
	for (const row& one : rows)
		runs[one.cmd] += one.exit_code == 127 ? 0 : 1;
	tl::name_table<bool> taken;
	tl::vector<record> records;
	for (const row& one : rows) {
		if (!taken.try_emplace(one.cmd, true).second) {
			++report.skipped;
			continue;
		}
		const std::uint32_t times = *runs.find(one.cmd);
		// A run lesh already has is offered again only for a larger count, which
		// the vacuum takes and leaves lesh's record as it is.
		if (const known* found = held.find(one.cmd);
		    found != nullptr && found->when >= one.when && found->runs >= times) {
			++report.skipped;
			continue;
		}
		records.push_back(record{
			.cmd = as_bytes(one.cmd),
			.when = one.when,
			.cwd = as_bytes(one.cwd),
			.exit_code = one.exit_code,
			.runs = times,
			.session_id = one.session_id,
		});
	}
	// Deleted and empty rows were never kept; they are skips too.
	report.skipped += report.rows - rows.size();
	report.imported = records.size();
	if (records.empty())
		return true;

	// OLDEST FIRST, `vacuum_request::session`'s order.
	std::reverse(records.begin(), records.end());
	const vacuum_result done = target.vacuum_now(records);
	switch (done.status) {
		case vacuum_status::renamed:
			// WHAT WAS KEPT, not what was offered: at the cap the vacuum evicts
			// the genuinely oldest records, and an imported one it took is a
			// skip like any other.
			report.skipped += records.size() - done.imported_kept;
			report.imported = done.imported_kept;
			return true;
		case vacuum_status::refused:
			error = "lesh's history file is not one this lesh may rewrite";
			break;
		case vacuum_status::gave_up:
			error = "lesh's history file could not be rewritten";
			break;
	}
	report.imported = 0;
	return false;
}

runtime::history_console::import_result import_console::import_atuin(std::string_view path) {
	import_result out;
	if (_state != nullptr) {
		std::string_view chosen;
		(void)_state->lookup(std::string_view{"LESH_HISTDIR"}, chosen);
		if (const std::optional<tl::string> dir = store::data_directory(chosen))
			_directory = tl::small_string{dir->view()};
		else
			_directory.reset();
	}
	if (!_directory) {
		out.error = "no history directory (neither $XDG_DATA_HOME nor $HOME)";
		return out;
	}
	store target;
	target.set_automatic_vacuum(false);
	const open_report opened = target.open(*_directory);
	if (opened.directory_unusable) {
		out.error = "lesh's history directory cannot be reached";
		return out;
	}
	if (opened.tier1_untouchable) {
		out.error = "lesh's history file is not one this lesh may rewrite";
		return out;
	}
	import_report report;
	tl::small_string error;
	if (!history::import_atuin(target, path, report, error)) {
		out.error = error.empty() ? "import failed" : error;
		return out;
	}
	out.imported = report.imported;
	out.skipped = report.skipped;
	return out;
}

} // namespace lesh::ui::history
