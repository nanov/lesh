#pragma once

// THE REX CLIENT (#406): reads the terminal's screen from Rex, on demand.
//
// One read is one exchange, start to finish, with nothing kept open between
// reads: a control WebSocket on `$REX_SERVER` (`/api/control`,
// `rex.control.v1`), hello and welcome, `session.attach` to the block's
// session, `data.connect` for a ticket, a data WebSocket (`/api/data`,
// `rex.data.terminal.v1`), HELLO, WELCOME, the GHOSTSNP records up to READY,
// close 1000 on both. Rex keeps nothing for a client that closed with 1000, so
// there is no keepalive to answer and no event backlog to drain between
// prompts - the cost is two connections per read, well under a millisecond on
// the local socket. The session's id is resolved once (`target.resolve` names
// the session that holds `$REX_BLOCK`), and the block is confirmed to be THIS
// lesh's terminal once (`process`: its foreground process is this one).
//
// A snapshot that fails in any way - a GHOSTSNP version other than 1, a CRC, a
// record that does not parse, a REJECT, the data half running out of time -
// falls back to `format vt` on the same control connection, read whole or, when
// Rex splits it, as a tail through `blob_read`. When that fails too the read
// fails, and the caller uses the placement it had.
//
// THE WAIT IS THE CALLER'S. Every descriptor is non-blocking and every wait
// goes through `transport::wait`, which the interactive host answers by parking
// the calling fiber (`event_loop::await_deadline`) and a test answers by
// running its fake server. Nothing here blocks the thread.

#include "leshtl/clock.h"
#include "leshtl/heap.h"
#include "leshtl/small_string.h"
#include "ui/rex/ghostsnp.h"
#include "ui/rex/grid.h"
#include "ui/rex/wire.h"

#include <chrono>
#include <cstdint>
#include <string_view>

namespace lesh::ui::rex {

using clock = tl::steady_clock;  // not std's: the release lesh links no C++ runtime

// Where the bytes go. The system's is `unix_transport`; tests supply their own.
class transport {
public:
	LESH_TL_CLASS_HEAP
	virtual ~transport() = default;
	// A connected, non-blocking stream socket to the Unix socket `path`, or -1.
	[[nodiscard]] virtual int connect(std::string_view path) noexcept = 0;
	// Return once `fd` may be readable, or after at most `ms` milliseconds.
	// Returning early for no reason is allowed: the caller asks again. False:
	// give up now (the host is shutting the read down), and the read fails.
	[[nodiscard]] virtual bool wait(int fd, int ms) noexcept = 0;
	virtual void close(int fd) noexcept;
};

// `socket` + `connect` + `O_NONBLOCK`; waits through `wait_fn`, or `poll` when
// it is null.
class unix_transport final : public transport {
public:
	using wait_fn = bool (*)(void* context, int fd, int ms) noexcept;
	explicit unix_transport(wait_fn wait = nullptr, void* context = nullptr) noexcept
	    : _wait(wait), _context(context) {}
	[[nodiscard]] int connect(std::string_view path) noexcept override;
	[[nodiscard]] bool wait(int fd, int ms) noexcept override;

private:
	wait_fn _wait;
	void* _context;
};

// ---------------------------------------------------------------------------
// The environment: is there a Rex terminal under this lesh at all?
// ---------------------------------------------------------------------------

enum class rex_presence : std::uint8_t {
	usable,        // both variables, well formed, and the socket exists
	absent,        // no REX_SERVER or no REX_BLOCK
	malformed,     // set, but not a unix:// address or not a block id
	no_socket,     // the address names nothing that is a socket
	multiplexed,   // tmux, screen, zellij, an editor's terminal or ssh sits between
};

struct rex_environment {
	tl::small_string socket_path;  // decoded from REX_SERVER's unix:// URL
	tl::small_string block_id;     // REX_BLOCK
};

// THE CANDIDATE CHECK, cheap and done once: the two variables (inherited, so
// they prove nothing on their own), their shapes, a `stat` of the socket, and
// the variables that say something else owns the screen REX_BLOCK names -
// TMUX, STY, ZELLIJ, NVIM, VIMRUNTIME (vim's :terminal), INSIDE_EMACS,
// SSH_CONNECTION/SSH_CLIENT/SSH_TTY. `get` is `getenv`'s shape, for tests.
[[nodiscard]] rex_presence detect_rex(const char* (*get)(const char* name), rex_environment& out);

// ---------------------------------------------------------------------------
// One connection
// ---------------------------------------------------------------------------

class ws_connection {
public:
	ws_connection() = default;
	ws_connection(const ws_connection&) = delete;
	ws_connection& operator=(const ws_connection&) = delete;
	~ws_connection() { drop(); }

	[[nodiscard]] bool open(transport& via, std::string_view socket, std::string_view path,
	                        std::string_view protocol, clock::time_point due);
	[[nodiscard]] bool send(ws_opcode op, std::string_view payload, clock::time_point due);
	// The next text or binary MESSAGE, its fragments joined. Pings are answered
	// on the way; a close, an error or the deadline answers false.
	[[nodiscard]] bool receive(clock::time_point due, ws_opcode& op, tl::small_string& message);
	// A close frame with 1000, best effort, then the descriptor.
	void close(clock::time_point due);
	void drop() noexcept;
	[[nodiscard]] bool is_open() const noexcept { return _fd >= 0; }

private:
	[[nodiscard]] bool fill(clock::time_point due);
	[[nodiscard]] bool write_all(std::string_view bytes, clock::time_point due);

	transport* _via = nullptr;
	int _fd = -1;
	tl::small_string _in;
	std::size_t _used = 0;
	tl::small_string _out;
};

// ---------------------------------------------------------------------------
// The client
// ---------------------------------------------------------------------------

enum class read_outcome : std::uint8_t {
	snapshot,   // GHOSTSNP, decoded
	format,     // the `format vt` fallback, parsed
	failed,     // nothing usable this time
	refused,    // the block is not this lesh's terminal: never ask again
};

struct read_stats {
	double milliseconds = 0;
	std::size_t bytes = 0;   // GHOSTSNP bytes to READY, or the vt read
	bool fell_back = false;
};

class rex_client {
public:
	rex_client(transport& via, const rex_environment& where, std::int64_t own_pid) noexcept
	    : _via(via), _where(where), _own_pid(own_pid) {}

	// Screen rows `first .. first + count - 1` into `out`, with the cursor and
	// the terminal's size, before `due`.
	[[nodiscard]] read_outcome read(std::uint16_t first, std::uint16_t count, clock::time_point due,
	                                screen_grid& out, read_stats* stats = nullptr);

	[[nodiscard]] bool confirmed() const noexcept { return _confirmed; }
	[[nodiscard]] std::string_view session_id() const noexcept { return _session.view(); }

	// TEST ONLY: skip the GHOSTSNP stream and read `format vt` straight away.
	bool force_format = false;

private:
	[[nodiscard]] bool call(std::string_view method, std::string_view payload,
	                        clock::time_point due, tl::small_string& answer);
	[[nodiscard]] bool snapshot(std::uint16_t first, std::uint16_t count, clock::time_point due,
	                            screen_grid& out, read_stats* stats);
	[[nodiscard]] bool format(std::uint16_t first, std::uint16_t count, clock::time_point due,
	                          screen_grid& out, read_stats* stats);
	[[nodiscard]] bool block_method(std::string_view method, std::string_view args,
	                                clock::time_point due, tl::small_string& answer);

	transport& _via;
	const rex_environment& _where;
	std::int64_t _own_pid;
	ws_connection _control;
	tl::small_string _session;
	bool _confirmed = false;
	std::uint64_t _next_id = 0;
	tl::small_string _message;
	tl::small_string _scratch;
	snapshot_reader _reader;
};

} // namespace lesh::ui::rex
