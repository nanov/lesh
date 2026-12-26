#pragma once

// A COMPILED SPEC AS BYTES (#407 phase 4): the image the on-disk spec cache
// stores, and the one a spec reads in place when it is loaded again.
//
// THE ROWS AS THEY ARE. `command_spec` is a text buffer and seven tables of
// fixed-size rows that name each other by 32-bit index - no pointer anywhere -
// so an image is those tables copied verbatim behind a header, each section
// 8-aligned, and reading one back is pointing a spec's rows at the sections.
// Nothing is decoded and nothing is copied: a load costs the checks below.
//
// THE HEADER says what the bytes are and for what:
//
//   magic        "lesh-spc"
//   checksum     a 64-bit hash of every byte after it, to the end
//   byte order   0x01020304 as the writer wrote it: a big-endian reader
//                (or writer) is a mismatch, never a misreading
//   format       kFormatVersion and the size of every row kind: a lesh that
//                lays rows out otherwise reads every image as a miss
//   key          the caller's bytes, compared whole: the cache's says which
//                source file, at which mtime/size/inode, compiled by which
//                compiler version
//   extra        the caller's bytes, returned as they were (fish's coverage)
//
// CHECKED BEFORE IT IS TRUSTED. A file can be truncated, a byte flipped, a
// version of lesh can have written it under a format it never bumped: the
// checksum catches the first two, the row sizes most of the third, and then
// every index and text run is checked against its table, so a spec read from
// an image can never index past one, and its parents always point back
// toward the root. A failed check is a miss: null, and the caller compiles.

#include "spec/command_spec.h"
#include "leshtl/heap.h"
#include "leshtl/vector.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace lesh::spec {

// Bumped whenever the rows or the header change meaning. 2: an option's
// `requirement_count` (#407 phase 5).
inline constexpr std::uint32_t kFormatVersion = 3;

// `spec` as an image, keyed by `key`, carrying `extra`; appended to `out`.
void write_image(const command_spec& spec, std::string_view key, std::span<const std::byte> extra,
                 tl::vector<std::byte>& out);

// The spec in `image`, reading its rows in place - `image` must outlive it and
// be 8-aligned - when the image is whole, of this format, and keyed `key`;
// null otherwise. `release` is called with the image when the spec is
// destroyed, and never when this returns null. `extra` is set to the
// caller's bytes, inside the image.
[[nodiscard]] tl::unique<command_spec> read_image(const void* image, std::size_t size,
                                                  std::string_view key,
                                                  std::span<const std::byte>& extra,
                                                  command_spec::image_release release);

} // namespace lesh::spec
