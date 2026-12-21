#pragma once

// `lesh.sound` (#416): simple tones from Lua, on the engine the `sound`
// builtin drives (src/sound/engine.h).
//
// A LAZY MODULE. `require("lesh.sound")` is the canonical form, served from
// `package.preload`: the one thing the state holds before that is the preload
// entry, a C closure. The module's table and its functions are built by the
// first `require`, and `lesh.sound` - the alias - requires it on first touch,
// so both are the same table. Until then nothing sound-related exists, and the
// device is opened later still, by the first note.
//
// EVERY CALL IS A NON-BLOCKING ENQUEUE, so every context may make one: config,
// a hook, a key binding, a timer, a reactor's slice (ADR-0024's table refuses
// only what forks or waits). Each answers true, or false when there is no
// sound (`-o sound` off, no audio device); a malformed call raises at the
// caller's line.

struct lua_State;

namespace lesh::lua {

class runtime;

// `package.preload["lesh.sound"]`. Called once, when the libraries open.
void preload_sound(lua_State* L, runtime& self);

// Pushes the module, loading it as `require` would the first time.
void push_sound(lua_State* L);

} // namespace lesh::lua
