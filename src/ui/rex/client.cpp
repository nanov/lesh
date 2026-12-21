#include "ui/rex/client.h"

#include "substrate/log.h"

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

namespace lesh::ui::rex {

namespace {

constexpr std::string_view kControlPath = "/api/control";
constexpr std::string_view kControlProtocol = "rex.control.v1";
constexpr std::string_view kDataPath = "/api/data";
constexpr std::string_view kDataProtocol = "rex.data.terminal.v1";
// The largest message accepted. A `session.attach` view of a busy session is
// tens of kilobytes; a `format` reply is at most 960 KiB of JSON.
constexpr std::size_t kMessageLimit = 4u << 20;
// What one `blob_read` asks for, Rex's own ceiling.
constexpr std::int64_t kBlobChunk = 983040;

int remaining_ms(clock::time_point due) noexcept {
	const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(due - clock::now());
	if (left.count() <= 0)
		return 0;
	return left.count() > 60000 ? 60000 : static_cast<int>(left.count()) + 1;
}

void append_int(tl::small_string& out, std::int64_t v) {
	if (v < 0) {
		out.push_back('-');
		v = -v;
	}
	char d[20];
	int n = 0;
	do {
		d[n++] = static_cast<char>('0' + v % 10);
		v /= 10;
	} while (v != 0);
	while (n > 0)
		out.push_back(d[--n]);
}

int hex_value(char c) noexcept {
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

} // namespace

// ---------------------------------------------------------------------------
// Transports
// ---------------------------------------------------------------------------

void transport::close(int fd) noexcept {
	if (fd >= 0)
		(void)::close(fd);
}

int unix_transport::connect(std::string_view path) noexcept {
	struct sockaddr_un address{};
	if (path.empty() || path.size() >= sizeof address.sun_path)
		return -1;
	address.sun_family = AF_UNIX;
	std::memcpy(address.sun_path, path.data(), path.size());
	const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0)
		return -1;
	// A local stream socket connects at once or not at all, so the connect is
	// made blocking and the descriptor turned non-blocking after it.
	if (::fcntl(fd, F_SETFD, FD_CLOEXEC) != 0
	    || ::connect(fd, reinterpret_cast<const struct sockaddr*>(&address), sizeof address) != 0
	    || ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL) | O_NONBLOCK) != 0) {
		(void)::close(fd);
		return -1;
	}
	return fd;
}

bool unix_transport::wait(int fd, int ms) noexcept {
	if (_wait != nullptr)
		return _wait(_context, fd, ms);
	struct pollfd one{};
	one.fd = fd;
	one.events = POLLIN;
	(void)::poll(&one, fd >= 0 ? 1 : 0, ms);
	return true;
}

// ---------------------------------------------------------------------------
// The environment
// ---------------------------------------------------------------------------

rex_presence detect_rex(const char* (*get)(const char* name), rex_environment& out) {
	const char* server = get("REX_SERVER");
	const char* block = get("REX_BLOCK");
	if (server == nullptr || *server == '\0' || block == nullptr || *block == '\0')
		return rex_presence::absent;

	// Something between this lesh and the pane: REX_BLOCK's screen is not what
	// this lesh's terminal shows.
	static constexpr const char* between[] = {
		"TMUX", "STY", "ZELLIJ", "NVIM", "VIMRUNTIME", "INSIDE_EMACS",
		"SSH_CONNECTION", "SSH_CLIENT", "SSH_TTY",
	};
	for (const char* name : between) {
		const char* v = get(name);
		if (v != nullptr && *v != '\0')
			return rex_presence::multiplexed;
	}

	const std::string_view url{server};
	constexpr std::string_view scheme = "unix://";
	if (!url.starts_with(scheme))
		return rex_presence::malformed;
	out.socket_path.clear();
	for (std::size_t i = scheme.size(); i < url.size(); ++i) {
		if (url[i] == '%') {
			if (i + 2 >= url.size() + 0 || hex_value(url[i + 1]) < 0 || hex_value(url[i + 2]) < 0)
				return rex_presence::malformed;
			out.socket_path.push_back(static_cast<char>(hex_value(url[i + 1]) * 16 + hex_value(url[i + 2])));
			i += 2;
		} else {
			out.socket_path.push_back(url[i]);
		}
	}
	if (out.socket_path.empty() || out.socket_path.view().front() != '/')
		return rex_presence::malformed;

	const std::string_view id{block};
	if (!id.starts_with("block:") || id.size() < 10 || id.size() > 100)
		return rex_presence::malformed;
	for (const char c : id.substr(6))
		if (hex_value(c) < 0 && c != '-')
			return rex_presence::malformed;
	out.block_id.assign(id);

	struct stat info{};
	if (::stat(out.socket_path.c_str(), &info) != 0 || !S_ISSOCK(info.st_mode))
		return rex_presence::no_socket;
	return rex_presence::usable;
}

// ---------------------------------------------------------------------------
// A WebSocket connection
// ---------------------------------------------------------------------------

bool ws_connection::open(transport& via, std::string_view socket, std::string_view path,
                         std::string_view protocol, clock::time_point due) {
	drop();
	_via = &via;
	_fd = via.connect(socket);
	if (_fd < 0)
		return false;
	unsigned char nonce[16];
	::arc4random_buf(nonce, sizeof nonce);
	tl::small_string key;
	base64_encode(std::string_view{reinterpret_cast<const char*>(nonce), sizeof nonce}, key);
	_out.clear();
	ws_upgrade_request(path, protocol, key.view(), _out);
	if (!write_all(_out.view(), due))
		return false;
	for (;;) {
		const std::size_t head = ws_head_length(_in.view().substr(_used));
		if (head != 0) {
			const bool ok = ws_upgrade_accepted(_in.view().substr(_used, head), protocol);
			_used += head;
			if (!ok)
				drop();
			return ok;
		}
		if (_in.size() - _used > 16384 || !fill(due)) {
			drop();
			return false;
		}
	}
}

bool ws_connection::write_all(std::string_view bytes, clock::time_point due) {
	while (!bytes.empty()) {
		const ssize_t n = ::write(_fd, bytes.data(), bytes.size());
		if (n > 0) {
			bytes.remove_prefix(static_cast<std::size_t>(n));
			continue;
		}
		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0 && errno == EAGAIN) {
			// A full socket buffer: Rex reads what lesh sends long before this
			// matters (a request is a few hundred bytes), so a short sleep
			// through the waiter is enough.
			if (remaining_ms(due) == 0)
				return false;
			if (!_via->wait(-1, 1))
				return false;
			continue;
		}
		return false;
	}
	return true;
}

bool ws_connection::fill(clock::time_point due) {
	if (_fd < 0)
		return false;
	// Consumed bytes go before more are read, so the buffer stays one message.
	if (_used > 0 && _used == _in.size()) {
		_in.clear();
		_used = 0;
	} else if (_used > 65536) {
		_in.erase(0, _used);
		_used = 0;
	}
	for (;;) {
		char chunk[65536];
		const ssize_t n = ::read(_fd, chunk, sizeof chunk);
		if (n > 0) {
			_in.append(chunk, static_cast<std::size_t>(n));
			return true;
		}
		if (n == 0)
			return false;
		if (errno == EINTR)
			continue;
		if (errno != EAGAIN)
			return false;
		const int ms = remaining_ms(due);
		if (ms == 0)
			return false;
		if (!_via->wait(_fd, ms))
			return false;
	}
}

bool ws_connection::send(ws_opcode op, std::string_view payload, clock::time_point due) {
	if (_fd < 0)
		return false;
	unsigned char mask[4];
	::arc4random_buf(mask, sizeof mask);
	_out.clear();
	ws_frame(op, payload, mask, _out);
	return write_all(_out.view(), due);
}

bool ws_connection::receive(clock::time_point due, ws_opcode& op, tl::small_string& message) {
	message.clear();
	bool started = false;
	for (;;) {
		ws_frame_view frame;
		const std::ptrdiff_t took =
			ws_parse(_in.data() + _used, _in.size() - _used, frame, kMessageLimit);
		if (took < 0)
			return false;
		if (took == 0) {
			if (!fill(due))
				return false;
			continue;
		}
		_used += static_cast<std::size_t>(took);
		switch (frame.op) {
			case ws_opcode::ping: {
				tl::small_string payload{frame.payload};
				if (!send(ws_opcode::pong, payload.view(), due))
					return false;
				continue;
			}
			case ws_opcode::pong:
				continue;
			case ws_opcode::close:
				return false;
			case ws_opcode::continuation:
				if (!started)
					return false;
				break;
			default:
				if (started)
					return false;
				started = true;
				op = frame.op;
				break;
		}
		if (message.size() + frame.payload.size() > kMessageLimit)
			return false;
		message.append(frame.payload);
		if (frame.fin)
			return true;
	}
}

void ws_connection::close(clock::time_point due) {
	if (_fd < 0)
		return;
	const char code[2] = {static_cast<char>(1000 >> 8), static_cast<char>(1000 & 0xFF)};
	(void)send(ws_opcode::close, std::string_view{code, 2}, due);
	drop();
}

void ws_connection::drop() noexcept {
	if (_fd >= 0 && _via != nullptr)
		_via->close(_fd);
	_fd = -1;
	_in.clear();
	_used = 0;
}

// ---------------------------------------------------------------------------
// The client
// ---------------------------------------------------------------------------

bool rex_client::call(std::string_view method, std::string_view payload, clock::time_point due,
                      tl::small_string& answer) {
	tl::small_string id{"lesh-"};
	append_int(id, static_cast<std::int64_t>(++_next_id));
	_scratch.assign(R"({"type":"request","id":)");
	json_quote(id.view(), _scratch);
	_scratch.append(R"(,"method":)");
	json_quote(method, _scratch);
	_scratch.append(R"(,"payload":)");
	_scratch.append(payload.empty() ? std::string_view{"{}"} : payload);
	_scratch.push_back('}');
	if (!_control.send(ws_opcode::text, _scratch.view(), due))
		return false;
	for (;;) {
		ws_opcode op{};
		if (!_control.receive(due, op, _message))
			return false;
		if (op != ws_opcode::text)
			continue;
		const std::string_view m = _message.view();
		// Events, and anything newer that is not this response, are skipped.
		if (json_plain_string(json_member(m, "type")) != "response"
		    || json_plain_string(json_member(m, "id")) != id.view())
			continue;
		if (!json_member(m, "error").empty()) {
			LESH_LOG(log::level::debug, log::category::render, "rex: %.*s failed: %.*s",
			         static_cast<int>(method.size()), method.data(),
			         static_cast<int>(json_member(m, "error").size()), json_member(m, "error").data());
			return false;
		}
		answer.assign(json_member(m, "payload"));
		return true;
	}
}

bool rex_client::block_method(std::string_view method, std::string_view args, clock::time_point due,
                              tl::small_string& answer) {
	tl::small_string payload{R"({"session_id":)"};
	json_quote(_session.view(), payload);
	payload.append(R"(,"block_id":)");
	json_quote(_where.block_id.view(), payload);
	payload.append(R"(,"method":)");
	json_quote(method, payload);
	payload.append(R"(,"args":)");
	payload.append(args.empty() ? std::string_view{"{}"} : args);
	payload.push_back('}');
	return call("block.method", payload.view(), due, answer);
}

read_outcome rex_client::read(std::uint16_t first, std::uint16_t count, clock::time_point due,
                              screen_grid& out, read_stats* stats) {
	const clock::time_point started = clock::now();
	read_outcome outcome = read_outcome::failed;
	const auto finish = [&](read_outcome result) {
		_control.close(due);
		if (stats != nullptr)
			stats->milliseconds =
				std::chrono::duration<double, std::milli>(clock::now() - started).count();
		return result;
	};

	if (!_control.open(_via, _where.socket_path.view(), kControlPath, kControlProtocol, due))
		return finish(read_outcome::failed);
	_scratch.assign(R"({"type":"hello","api_revision":31,"client":{"kind":"cli","name":"lesh","version":"1"}})");
	if (!_control.send(ws_opcode::text, _scratch.view(), due))
		return finish(read_outcome::failed);
	{
		ws_opcode op{};
		if (!_control.receive(due, op, _message) || op != ws_opcode::text
		    || json_plain_string(json_member(_message.view(), "type")) != "welcome"
		    || json_plain_string(json_member(_message.view(), "protocol")) != kControlProtocol)
			return finish(read_outcome::failed);
	}

	tl::small_string answer;
	if (_session.empty()) {
		tl::small_string payload{R"({"kinds":["session"],"queries":[)"};
		json_quote(_where.block_id.view(), payload);
		payload.append("]}");
		if (!call("target.resolve", payload.view(), due, answer))
			return finish(read_outcome::failed);
		const std::string_view result = json_element(json_member(answer.view(), "results"), 0);
		if (json_plain_string(json_member(result, "status")) != "resolved")
			return finish(read_outcome::refused);
		const std::string_view id =
			json_plain_string(json_member(json_member(result, "target"), "session_id"));
		if (id.empty())
			return finish(read_outcome::refused);
		_session.assign(id);
	}
	{
		tl::small_string payload{R"({"session_id":)"};
		json_quote(_session.view(), payload);
		payload.push_back('}');
		if (!call("session.attach", payload.view(), due, answer))
			return finish(read_outcome::failed);
	}

	// THE CONFIRMATION, once: the block's foreground process is this lesh. The
	// variables are inherited, so a lesh started by a program in another pane,
	// or in a pane of its own under something that kept them, names a block
	// whose screen it does not draw on.
	if (!_confirmed) {
		if (!block_method("process", {}, due, answer))
			return finish(read_outcome::failed);
		std::int64_t foreground = -1;
		std::int64_t child = -1;
		(void)json_integer(json_member(json_member(answer.view(), "foreground"), "pid"), foreground);
		(void)json_integer(json_member(json_member(answer.view(), "child"), "pid"), child);
		if (foreground != _own_pid && child != _own_pid) {
			LESH_LOG(log::level::debug, log::category::render,
			         "rex: block %s is not this terminal (foreground %lld, this %lld)",
			         _where.block_id.c_str(), static_cast<long long>(foreground),
			         static_cast<long long>(_own_pid));
			return finish(read_outcome::refused);
		}
		_confirmed = true;
	}

	if (stats != nullptr)
		*stats = read_stats{};
	if (!force_format) {
		// The data half gets two thirds of what is left, so the fallback has time.
		const clock::time_point now = clock::now();
		const clock::time_point data_due = due > now ? now + (due - now) * 2 / 3 : due;
		if (snapshot(first, count, data_due, out, stats))
			return finish(read_outcome::snapshot);
		LESH_LOG(log::level::debug, log::category::render,
		         "rex: snapshot unusable, reading format vt");
	}
	if (stats != nullptr)
		stats->fell_back = true;
	outcome = format(first, count, due, out, stats) ? read_outcome::format : read_outcome::failed;
	return finish(outcome);
}

bool rex_client::snapshot(std::uint16_t first, std::uint16_t count, clock::time_point due,
                          screen_grid& out, read_stats* stats) {
	tl::small_string payload{R"({"session_id":)"};
	json_quote(_session.view(), payload);
	payload.append(R"(,"block_id":)");
	json_quote(_where.block_id.view(), payload);
	payload.append(R"(,"data_ref_id":"terminal","subprotocol":)");
	json_quote(kDataProtocol, payload);
	payload.push_back('}');
	tl::small_string answer;
	if (!call("data.connect", payload.view(), due, answer))
		return false;
	tl::small_string ticket_text;
	tl::small_string ticket;
	if (!json_string(json_member(answer.view(), "ticket"), ticket_text)
	    || !base64url_decode(ticket_text.view(), ticket) || ticket.size() != 16)
		return false;

	ws_connection data;
	if (!data.open(_via, _where.socket_path.view(), kDataPath, kDataProtocol, due))
		return false;
	tl::small_string hello{"\x01"};
	hello.append(ticket.view());
	if (!data.send(ws_opcode::binary, hello.view(), due))
		return false;
	ws_opcode op{};
	if (!data.receive(due, op, _message) || op != ws_opcode::binary || _message.size() != 32
	    || static_cast<unsigned char>(_message.view()[0]) != 0x81) {
		LESH_LOG(log::level::debug, log::category::render, "rex: data connection refused");
		data.drop();
		return false;
	}
	_reader.reset();
	while (!_reader.ready()) {
		if (!data.receive(due, op, _message) || op != ws_opcode::binary
		    || !_reader.feed(_message.view())) {
			data.drop();
			return false;
		}
	}
	// 1000: the stream ends, and Rex keeps nothing for a resume.
	data.close(due);
	if (stats != nullptr)
		stats->bytes = _reader.bytes_to_ready();
	return _reader.decode(first, count, out);
}

bool rex_client::format(std::uint16_t first, std::uint16_t count, clock::time_point due,
                        screen_grid& out, read_stats* stats) {
	tl::small_string answer;
	if (!block_method("size", {}, due, answer))
		return false;
	std::int64_t columns = 0;
	std::int64_t rows = 0;
	if (!json_integer(json_member(answer.view(), "columns"), columns)
	    || !json_integer(json_member(answer.view(), "rows"), rows) || columns <= 0 || rows <= 0
	    || columns > 4096 || rows > 4096)
		return false;

	tl::small_string vt;
	// Ask for one byte: a reply that fits is the whole output; one that does
	// not carries an id and the total, and the tail is read with `blob_read`.
	if (!block_method("format", R"({"format":"vt","extra_cursor":true,"max_bytes":1})", due, answer))
		return false;
	// A copy: `answer` is reused by every `blob_read` below.
	const tl::small_string id{json_member(answer.view(), "id")};
	if (id.empty()) {
		if (!json_string(json_member(answer.view(), "content"), vt))
			return false;
	} else {
		std::int64_t total = 0;
		if (!json_integer(json_member(answer.view(), "total"), total) || total < 0)
			return false;
		// The screen is the tail. Start where a screenful of styled text
		// certainly fits, and read further back until the tail holds the
		// screen's rows.
		std::int64_t want = 32768;
		for (;;) {
			const std::int64_t offset = total > want ? total - want : 0;
			vt.clear();
			std::int64_t at = offset;
			for (int reads = 0; reads < 64; ++reads) {
				tl::small_string args{R"({"id":)"};
				args.append(id.view());
				args.append(R"(,"offset":)");
				append_int(args, at);
				args.append(R"(,"max_bytes":)");
				append_int(args, kBlobChunk);
				args.push_back('}');
				if (!block_method("blob_read", args.view(), due, answer))
					return false;
				const std::size_t before = vt.size();
				if (!json_string(json_member(answer.view(), "data"), vt))
					return false;
				at += static_cast<std::int64_t>(vt.size() - before);
				if (json_true(json_member(answer.view(), "eof")) || vt.size() == before)
					break;
			}
			if (offset == 0)
				break;
			// From the first row boundary: the bytes before it are a partial row.
			const std::size_t cut = vt.view().find("\r\n");
			std::size_t breaks = 0;
			for (std::size_t p = cut; p != std::string_view::npos; p = vt.view().find("\r\n", p + 2))
				++breaks;
			if (cut != std::string_view::npos && breaks > static_cast<std::size_t>(rows)) {
				vt.erase(0, cut + 2);
				break;
			}
			want *= 4;
		}
	}
	if (stats != nullptr)
		stats->bytes = vt.size();
	if (!parse_vt(vt.view(), static_cast<std::uint16_t>(columns), static_cast<std::uint16_t>(rows), out))
		return false;
	out.crop(first, count);
	return true;
}

} // namespace lesh::ui::rex
