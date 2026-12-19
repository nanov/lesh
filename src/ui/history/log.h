#pragma once

// TIER 2 OF THE TWO-TIER HISTORY: `history.new.log`, the append log (#192,
// ADR-0010 §Tier 2).
//
// Tier 1 is one file rewritten whole. Tier 2 is the thing that makes that
// affordable: every command line lands here as one frame, and the expensive
// rewrite happens once every 25 of them (#194). So this layer is written on the
// path where a shell has just been asked to run something, and read on the path
// where a shell is starting up - and both of those are paths where the process
// can die halfway.
//
// THE FRAME, and it is the whole format:
//
//     [u32 payload_len LE] [u32 crc32(payload)] [u8 format_version] [payload]
//
// Nine bytes and then the bytes, where the payload is one `record` as a
// standalone finished FlatBuffer - `record_writer` and `record_reader` in
// `blob.h`, the latter being where the eight-byte alignment these nine bytes
// destroy is handed back to FlatBuffers. Fixed-width, little-endian, no
// delimiter anywhere: THE FORMAT HAS NO ESCAPING PROBLEM, which is the entire
// reason it replaced a text scanner. A command line containing a newline, a
// NUL, or the four bytes of some other frame's header is just bytes inside a
// length the reader already knows.
//
// WHY A CRC AND NOT JUST A LENGTH. A length alone cannot tell a whole frame
// from a torn one whose first four bytes happen to parse; the CRC is what makes
// "this is a frame" a question with an answer, and it is what a resync can test
// a candidate header against. It is NOT a security property - it is a way to
// notice a half-written frame and the bytes a crash scribbled beside it.
//
// ONE WRITE PER FRAME, and that is a correctness requirement rather than a
// performance one. Two sibling shells append to this file with no lock (locking
// is #195's), so the only thing keeping their frames from being spliced into
// each other is POSIX's guarantee that a single `O_APPEND` write is atomic
// against every other appender. `append` therefore issues exactly one `writev`
// and treats a short write as a failure - never as something to finish with a
// second call, which is precisely the window the single call exists to close.
// `runtime/history_store.cpp` made the same argument for the file this replaces.
//
// NO LOCKING AND NO FILE HERE. `append` is handed a descriptor; who opened it,
// with which flags, under which `flock`, and what happens when it turns out to
// point at a vacuumed-away inode are #195's questions. `for_each` is handed
// bytes; who mapped or read them is #193's and #194's. This file knows framing
// and nothing else, and that is why it can be tested by flipping bytes in a
// `std::vector` rather than by orchestrating processes.

#include "ui/history/blob.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include "leshtl/heap.h"
#include <span>

#include "leshtl/function_ref.h"
#include "leshtl/vector.h"

namespace lesh::ui::history {

// `[u32 len][u32 crc][u8 version]`, ahead of every payload.
inline constexpr std::size_t k_frame_header_bytes = 9;

// What `append` stamps into the version byte, and the only value `for_each`
// hands to a sink.
//
// A frame carrying anything else is SKIPPED, not resynced past: its length is
// still trustworthy (the CRC said so), so a future lesh's frames cost this one
// exactly nothing to walk over. That is the whole job of the byte - it buys the
// right to change the payload format later without making an older shell treat
// a newer shell's log as damage.
inline constexpr std::uint8_t k_log_format_version = 1;

// CRC32, IEEE 802.3, reflected: the polynomial 0xEDB88320, initial and final
// value 0xFFFFFFFF. Same function zlib's `crc32` computes, hand-rolled off a
// compile-time table because ADR-0010 says so and because a checksum is not
// worth a dependency. `crc32({})` is 0.
[[nodiscard]] std::uint32_t crc32(std::span<const std::byte> bytes) noexcept;

// How an `append` ended.
enum class append_status : std::uint8_t {
	// The whole frame reached the descriptor in one call.
	ok,
	// `writev` failed. `log_appender::error()` is the errno.
	write_failed,
	// It wrote SOMETHING, but not the whole frame - a full filesystem, or a
	// `RLIMIT_FSIZE` hit mid-frame. The file now ends in a partial frame, which
	// the reader will resync past; what must not happen is a second write to
	// finish it, because a sibling shell's frame may already have landed in
	// between. The caller's recourse is to report the loss, not to patch it up.
	short_write,
	// The serialized record does not fit a `u32` length. Unreachable with any
	// command line a terminal can deliver; named rather than asserted because
	// the length field is four bytes and something has to say what happens at
	// the edge of them.
	too_large,
};

// Appends frames to a descriptor somebody else owns.
//
// A CLASS AND NOT A FREE FUNCTION for one reason: the FlatBuffers builder that
// serializes the record. It is reused across appends, so the once-per-command
// path settles into no allocation at all rather than building and destroying a
// builder per command line. `error()` is the second reason - an errno wants
// somewhere to live that is not a return value the caller has to unpack.
//
// NOT THREAD-SAFE, and does not need to be: appends run at a command boundary,
// on the one thread (ADR-0011). Two PROCESSES appending to the same file is the
// case this format is built for; two threads sharing one appender is not a thing
// that happens - and if the append ever moves to ADR-0011's I/O thread, it moves
// whole, with the appender.
class log_appender {
public:
	log_appender();
	~log_appender();

	log_appender(const log_appender&) = delete;
	log_appender& operator=(const log_appender&) = delete;
	log_appender(log_appender&&) noexcept;
	log_appender& operator=(log_appender&&) noexcept;

	// Serializes `one`, frames it, and writes the frame to `fd` with a single
	// `writev`. `fd` should have been opened `O_WRONLY|O_APPEND`; nothing here
	// seeks, so a descriptor without `O_APPEND` writes wherever it happens to
	// be, which is the caller's business and not this one's.
	//
	// `one`'s spans need only outlive the call.
	append_status append(int fd, const record& one);

	// The errno from the `writev` that failed, when the last `append` answered
	// `write_failed`; zero otherwise.
	[[nodiscard]] int error() const noexcept;

private:
	struct impl;
	tl::unique<impl> _impl;
};

// What a walk over a log found. Counters, for a caller that wants to say
// something about a damaged file and for tests that want to say it precisely.
struct log_scan {
	// Frames handed to the sink: whole, CRC-checked, this version, and a
	// payload the FlatBuffers Verifier accepted as a `Record`.
	std::size_t frames = 0;
	// Whole, CRC-checked frames carrying a `format_version` this build does not
	// know. Walked over by their length; never handed to the sink.
	std::size_t skipped_frames = 0;
	// Every byte no frame claimed - the resync's leavings plus the torn tail.
	// Zero for a log written by this code and never damaged.
	std::size_t discarded_bytes = 0;
	// Of those, the ones after the last good frame: the torn tail on its own.
	// A crash during an append leaves exactly this and nothing else.
	std::size_t tail_bytes = 0;
};

// ---------------------------------------------------------------------------
// The framing on its own (#251)
// ---------------------------------------------------------------------------
//
// THE SAME FRAME CARRIES A SECOND FILE: the directory store's
// `directories.log` (`directories.h`) is an append log shared live between
// terminals exactly as this one is, so it takes the frame, the CRC and the
// resyncing walk from here rather than growing a format of its own. What
// differs is only the payload, which is why these three take bytes and a
// version and know nothing of `record`.

// Is there a frame at `offset`, and if so how long is its payload and what
// version does it claim? The ONE predicate both the walk and its resync ask.
// A zero length is never a frame (nine zero bytes validate themselves).
[[nodiscard]] bool frame_at(std::span<const std::byte> bytes, std::size_t offset,
                            std::size_t& length, std::uint8_t& version) noexcept;

// The nine header bytes that frame `payload` as `version`.
void encode_frame_header(std::byte (&header)[k_frame_header_bytes],
                         std::span<const std::byte> payload, std::uint8_t version) noexcept;

// Appends one frame - header, then `payload` - to `out`, for a writer that
// batches several into one `write` (the directory store's import and its
// compaction, the vacuum's foreign frames). `payload` must fit a `u32` length
// and must not point into `out`. A template over the buffer (#350 stage 5): a
// `tl::vector<std::byte>` in the history, a `std::vector<std::byte>` in the
// directory store until that file is migrated.
template <typename Buffer>
void encode_frame(Buffer& out, std::span<const std::byte> payload, std::uint8_t version) {
	std::byte header[k_frame_header_bytes];
	encode_frame_header(header, payload, version);
	const std::size_t at = out.size();
	out.resize(at + k_frame_header_bytes + payload.size());
	std::memcpy(out.data() + at, header, k_frame_header_bytes);
	if (!payload.empty())
		std::memcpy(out.data() + at + k_frame_header_bytes, payload.data(), payload.size());
}

// What a sink says about one CRC-checked frame.
enum class frame_verdict : std::uint8_t {
	// A frame, used.
	taken,
	// A frame of a version the sink does not read: walked over by its length.
	skipped,
	// The CRC agreed and the payload is not one: NOT a boundary, so the walk
	// resyncs from the next byte as it would for a CRC mismatch.
	not_a_frame,
};

// The walk `for_each` below is, over raw payloads: `sink(version, payload)`
// answers a `frame_verdict` per CRC-checked frame, in file order. A template so
// the directory store's tail read - which runs at a visit - costs no
// `std::function` and no allocation. The torn-tail, resync and unknown-version
// rules are `for_each`'s, documented there.
template <typename Sink>
log_scan for_each_frame(std::span<const std::byte> bytes, Sink&& sink) {
	log_scan result;
	std::size_t offset = 0;
	std::size_t after_last_frame = 0;
	while (offset < bytes.size()) {
		std::size_t length = 0;
		std::uint8_t version = 0;
		if (frame_at(bytes, offset, length, version)) {
			const frame_verdict verdict =
				sink(version, bytes.subspan(offset + k_frame_header_bytes, length));
			if (verdict != frame_verdict::not_a_frame) {
				if (verdict == frame_verdict::taken)
					++result.frames;
				else
					++result.skipped_frames;
				offset += k_frame_header_bytes + length;
				after_last_frame = offset;
				continue;
			}
		}
		// RESYNC, one byte at a time, and framing-only (see `for_each`).
		++offset;
		++result.discarded_bytes;
	}
	result.tail_bytes = bytes.size() - after_last_frame;
	return result;
}

// Walks `bytes` and calls `sink` once per good frame, in file order (which is
// APPEND ORDER, oldest first - the opposite of Tier 1's, because a log grows at
// the end and a blob is sorted before it is written).
//
// The record handed to `sink` BORROWS from `bytes`, exactly as `mapped_blob`'s
// do from a mapping: `cmd` and `cwd` point into the caller's buffer, and a sink
// that means to keep them copies them.
//
// THE THREE WAYS A LOG IS NOT A CLEAN SEQUENCE OF FRAMES, and what each costs:
//
//   - A TORN TAIL. The process died between the `writev` and the end of it, or
//     the disk filled. The last header's length runs off the end of the buffer,
//     the walk stops, and everything before it is kept - ADR-0010's rule, and
//     the reason an append never needs a commit record.
//
//   - A FRAME THAT DOES NOT CHECK OUT. The CRC disagrees, or agrees over bytes
//     the Verifier will not read as a `Record`. Both mean the same thing: the
//     reader is not where it thought it was. It RESYNCS - advances one byte at
//     a time until it finds a header whose length fits and whose CRC validates
//     the bytes it frames - and the payload is never searched for a delimiter,
//     because there are none to search for. Frames after the damage survive.
//
//   - AN UNKNOWN VERSION. Skipped by its length, counted, walk continues -
//     and, when `foreign` is given, appended to it whole (header and payload,
//     in file order), for a caller about to truncate the log that must not
//     erase a newer lesh's frames with it (#251).
//
// THE ONE PLACE THIS READS ADR-0010 GENEROUSLY. The ADR states the torn-tail
// rule as "`offset + 9 + len > size` -> stop", and a length field is exactly
// where a single flipped byte turns a middle frame into a header claiming the
// rest of the file. Read literally, one bit rot in the middle of a log would
// discard every frame after it - and #192 requires the opposite in as many
// words ("corrupt one byte in every position of the middle frame - reader
// yields the other four"). So a length that does not fit is treated as what it
// is, a header that failed its check, and it resyncs. When the input really was
// truncated the resync finds nothing, the walk stops, and the behaviour is the
// ADR's to the byte; the generosity only shows up in the case the ADR does not
// describe.
log_scan for_each(std::span<const std::byte> bytes,
                  tl::function_ref<void(const record&)> sink,
                  tl::vector<std::byte>* foreign = nullptr);

} // namespace lesh::ui::history
