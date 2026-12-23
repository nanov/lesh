#pragma once

// `lesh.term` (#410): what the terminal is, and a way to talk to it.
//
// `lesh.term.caps` IS A VIEW, NOT A TABLE. One userdata, made once per state,
// whose `__index` reads `ui::terminal_caps` - the host's, live - field by
// name. Every string it answers is made when the view is: the host names, the
// capability words, `dark` and `light`, the field names `pairs` walks. So a
// read allocates nothing, and the strings stay referenced for as long as the
// state lives. XTVERSION's text is the one string the terminal makes up: it is
// made once per change and kept. Writes raise. A state with no host (a script,
// `lesh --check`, a test) reads the defaults: every capability unknown.
//
// `lesh.term.osc(n, text)` hands `ESC ] n ; text ST` to the host, which writes
// it with its own bytes (`binding_host::write_osc`). No host, no write: false.
//
// `lesh.term.clipboard(text)` hands `text` to the host for OSC 52
// (`binding_host::write_clipboard`, ui/clipboard.h): any bytes, base64'd
// there. Not written: `false` and why - `"no terminal"`, `"too large"` or
// `"not supported"`, strings made with the function and pushed, not made.
//
// `lesh.term.notify` and `lesh.term.progress` (#409) are lua/term_signals.cpp.
//
// A LAZY ROOT KEY, like `lesh.sound`: nothing here exists until `lesh.term`
// is first touched, or a `term_caps` or `color_scheme` handler subscribes.

#include <cstdint>

struct lua_State;

namespace lesh::lua {

class key_bindings;

// Pushes `lesh.term`, building it on the first call.
void push_term(lua_State* L, key_bindings& bindings);

// Pushes the caps view, building it (and pinning its strings) on the first
// call. A `term_caps` handler's event is this view.
void push_term_caps(lua_State* L, key_bindings& bindings);

// Sets `notify` and `progress` (#409, lua/term_signals.cpp) on the table at
// the top of the stack.
void add_term_signals(lua_State* L, key_bindings& bindings);

// Pushes `"dark"` (1) or `"light"` (2) - a `color_scheme` handler's
// `scheme` - without allocating once the view exists.
void push_color_scheme(lua_State* L, std::int32_t scheme);

} // namespace lesh::lua
