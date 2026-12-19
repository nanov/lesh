#pragma once

// FORCE-INCLUDED into every lesh translation unit outside Debug (CMakeLists.txt,
// `lesh_options`), ahead of any libc++ header (#350 stage 6d, ADR-0019).
//
// Under -fno-exceptions a libc++ header that would have thrown -
// `string_view::substr` past the end, `optional::value()` on nothing - calls
// `std::__libcpp_verbose_abort` instead, and that function lives in
// libc++.dylib: the last import that tied the binary to it. This is libc++'s
// documented customisation point for that call, and it aborts in place, the same
// end an uncaught `out_of_range` had, without the message.
//
// Debug does not include this: its hardening checks report through the
// library's handler, whose message names the check that fired, so Debug links
// libc++ for it.

#define _LIBCPP_VERBOSE_ABORT(...) __builtin_abort()
