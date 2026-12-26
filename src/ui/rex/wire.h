#pragma once

// THE WIRE PIECES OF THE REX CLIENT (#406): the bytes, not the I/O. A WebSocket
// frame codec, the HTTP upgrade's two halves, base64, CRC-32C and just enough
// JSON to read Rex's answers - each a pure function over buffers, so the fake
// server in the tests speaks with the same code and nothing here waits on a
// descriptor. `client.h` is the side that does.
//
// WHAT IS LEFT OUT, ON PURPOSE (the release lesh links libSystem and nothing
// else, `tools/dynamic_surface.py`): no SHA-1, so `Sec-WebSocket-Accept` is not
// verified - the peer is a Unix socket that only this user can open, and a
// server that is not Rex fails at the first JSON answer anyway; no zlib, so
// `permessage-deflate` is never offered.

#include "leshtl/small_string.h"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace lesh::ui::rex {

// ---------------------------------------------------------------------------
// Checksums and encodings
// ---------------------------------------------------------------------------

// CRC-32C (Castagnoli), what a GHOSTSNP record carries over its tag, its length
// and its payload.
[[nodiscard]] std::uint32_t crc32c(std::uint32_t crc, std::string_view bytes) noexcept;

void base64_encode(std::string_view bytes, tl::small_string& out);
// base64url without padding (a data ticket). False on a byte outside the alphabet.
[[nodiscard]] bool base64url_decode(std::string_view text, tl::small_string& out);

// ---------------------------------------------------------------------------
// JSON, read-only and allocation-light
// ---------------------------------------------------------------------------
//
// Values are handled as the raw text they occupy: a lookup answers a view into
// the message, and only a string is ever decoded. Malformed input answers
// "absent" - the caller's fallback is the same either way.

// The raw text of member `key` of the object `object`, or empty when absent.
[[nodiscard]] std::string_view json_member(std::string_view object, std::string_view key) noexcept;
// The members one after the other, from `at` 0: the raw text between a key's
// quotes, and the raw value. False at the end, and where it is malformed.
[[nodiscard]] bool json_next_member(std::string_view object, std::size_t& at, std::string_view& key,
                                    std::string_view& value) noexcept;
// The elements the same way, from `at` 0.
[[nodiscard]] bool json_next_element(std::string_view array, std::size_t& at,
                                     std::string_view& value) noexcept;
// Element `index` of the array `array`, or empty.
[[nodiscard]] std::string_view json_element(std::string_view array, std::size_t index) noexcept;
// A string value, unescaped (`\uXXXX` and surrogate pairs included) into `out`.
[[nodiscard]] bool json_string(std::string_view raw, tl::small_string& out);
// A string value with no escapes in it, as a view: an id, a type name.
[[nodiscard]] std::string_view json_plain_string(std::string_view raw) noexcept;
[[nodiscard]] bool json_integer(std::string_view raw, std::int64_t& out) noexcept;
[[nodiscard]] bool json_true(std::string_view raw) noexcept;
// `text` as a JSON string literal, quotes included, appended to `out`.
void json_quote(std::string_view text, tl::small_string& out);

// ---------------------------------------------------------------------------
// WebSocket (RFC 6455), the client's side and enough of the server's to test it
// ---------------------------------------------------------------------------

enum class ws_opcode : std::uint8_t {
	continuation = 0x0,
	text = 0x1,
	binary = 0x2,
	close = 0x8,
	ping = 0x9,
	pong = 0xA,
};

// The upgrade request for `path` asking for `protocol`, with a fresh key.
void ws_upgrade_request(std::string_view path, std::string_view protocol, std::string_view key,
                        tl::small_string& out);
// How many bytes of `in` the response head takes (through the blank line), or 0
// while it is incomplete.
[[nodiscard]] std::size_t ws_head_length(std::string_view in) noexcept;
// Whether `head` is a `101` that switched to `protocol` and negotiated no
// extension. The key's accept hash is not checked (see the top of the file).
[[nodiscard]] bool ws_upgrade_accepted(std::string_view head, std::string_view protocol) noexcept;

// One frame onto `out`. A client's frames are masked (`mask` non-null, four
// bytes); a server's are not.
void ws_frame(ws_opcode op, std::string_view payload, const unsigned char* mask,
              tl::small_string& out);

struct ws_frame_view {
	ws_opcode op = ws_opcode::continuation;
	bool fin = true;
	// Into the buffer that was parsed; unmasked IN PLACE when the frame was masked.
	std::string_view payload;
};

// One frame from the front of `in`. Answers the bytes it takes, 0 while the
// frame is incomplete, and -1 for a frame no endpoint of this protocol sends
// (a reserved bit, a reserved opcode, a control frame over 125 bytes, a length
// past `limit`). A masked frame is unmasked in place, which is why `in` is
// mutable.
[[nodiscard]] std::ptrdiff_t ws_parse(char* in, std::size_t size, ws_frame_view& frame,
                                      std::size_t limit) noexcept;

} // namespace lesh::ui::rex
