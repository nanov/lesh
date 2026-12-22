#pragma once

// lesh's sound engine (#416, phase 1; ADR-0025): simple tones on the
// platform's audio device, through miniaudio, for `lesh.sound` and the `sound`
// builtin.
//
// LAZY. Nothing here runs, allocates or loads until the first call. The first
// call that needs the device - `supported()` included - initialises
// miniaudio's context, which `dlopen`s the system's audio libraries (CoreAudio
// on macOS; ALSA or PulseAudio on Linux), and checks there is a default output
// device. The first note opens the device in shared mode and starts it. A
// session that never plays a sound runs none of this.
//
// SILENT WHEN IT CANNOT. No device, no library, a sandbox, an ssh session with
// no audio, an init failure: every call answers false (or 0), one debug line
// goes to the log (category `sound`), and the answer is sticky for the
// process. Nothing is printed.
//
// NEVER BLOCKS ON AUDIO. A note, a stop or a volume change is a fixed-size
// command pushed onto a lock-free SPSC queue (256 entries; a push into a full
// queue is dropped and counted). The device's callback - CoreAudio's own I/O
// thread - drains it and renders. The callback takes no lock, allocates
// nothing and logs nothing.
//
// IDLE CLOSE. After `idle_seconds` (10 s) with no voice sounding, a small
// helper thread started with the device closes it; the next note opens it
// again. The helper sleeps on a condition variable and wakes four times a
// second while the device is open; it exits with the device.
//
// FORK SAFETY. Once the device is open the process has CoreAudio's thread
// (and the helper). A forked child that does not exec - a subshell, `cmd &`, a
// builtin in a pipeline - must never touch any of it: every entry point
// compares `getpid()` with the pid that opened the context and answers false
// in any other process, before it reads anything else. The child does not
// close the device either; its copy of the state is simply never used. A
// child of a process that never touched sound starts from nothing and may
// open its own device.
//
// Called from the shell's thread only (the one thread lesh runs, ADR-0011).
// The helper thread shares the device with it under one mutex; the audio
// callback shares only the queue and a few atomics.

#include "sound/note.h"

#include <cstdint>
#include <span>
#include <string_view>

namespace lesh::sound {

// Detects once: the context and a default output device. Opens nothing.
[[nodiscard]] bool supported() noexcept;

// True once anything in this process has initialised the audio context -
// loaded the system audio libraries. A forked child of such a process cannot
// use them (CoreFoundation refuses after fork), so the script host execs a
// script there instead of running it in place.
[[nodiscard]] bool touched() noexcept;

// A note of `seconds` (attack, hold, release), at `velocity` 0..1, from now:
// `note_on` and a `note_off` scheduled on the audio side.
bool note(double hz, double seconds, wave shape, float velocity) noexcept;

// A held note: a handle, 1 or more, for `note_off`; 0 when sound is
// unavailable. When all voices sound, the oldest stops for it.
[[nodiscard]] uint32_t note_on(double hz, wave shape, float velocity) noexcept;
// Releases the voice `handle` names, over the release time. False when sound
// is unavailable; true (and nothing happens) for a handle that has ended.
bool note_off(uint32_t handle) noexcept;

// `steps` at `tempo` beats per minute, scheduled on the audio side: each step
// is one command with its own start delay, pushed now.
bool tune(std::span<const tune_step> steps, double tempo, wave shape, float velocity) noexcept;

// Releases every voice and drops every scheduled note.
bool stop() noexcept;

// The master volume, 0..1 (default 1). Kept across the device closing.
bool set_volume(float volume) noexcept;
[[nodiscard]] float volume() noexcept;

// FILES AND SONGS (#416, phase 2). `path` is read on the shell's side and
// chosen by its extension: .wav .flac .mp3 decode through miniaudio; .mid
// (Standard MIDI File, types 0 and 1) and .abc (a subset, see abc.cpp) become
// MIDI events that play through the SoundFont `load_soundfont` loaded, or
// through the synth without one. A handle, 1 or more, for `stop(handle)`; 0
// with `why` set when the file cannot be played, 0 with `why` null when sound
// is unavailable. At most eight play at once. The first song after
// `load_soundfont` reads the SoundFont; if it cannot be loaded, `font_why`
// says why (that once) and songs play on the synth.
[[nodiscard]] uint32_t play(std::string_view path, const char*& why,
                            const char*& font_why) noexcept;

// Stops what `handle` names - a file playing or a held note - at once.
bool stop(uint32_t handle) noexcept;

// Names the .sf2 songs play through, replacing the one before (songs already
// playing keep theirs). LAZY: a stat and nothing else - no detection, no
// read - so init.lua can call it every start; the first song that needs it
// reads and parses it (`play`). False with `why` when there is no such file.
[[nodiscard]] bool load_soundfont(std::string_view path, const char*& why) noexcept;
// The path `load_soundfont` named, loaded yet or not, or empty.
[[nodiscard]] std::string_view soundfont() noexcept;

// Closes the device and frees everything (ADR-0007). A no-op in a process
// that is not the one that opened it.
void shutdown() noexcept;

struct statistics {
	bool touched = false;      // the context was initialised
	bool unavailable = false;  // detection or an open failed (sticky)
	bool open = false;         // the device is open now
	uint32_t opens = 0;        // device opens so far
	uint32_t closes = 0;       // idle closes so far
	uint32_t dropped = 0;      // commands dropped on a full queue
	uint32_t stolen = 0;       // voices taken from a sounding note
	uint32_t sounding = 0;     // voices sounding at the last callback
	uint32_t sample_rate = 0;  // of the open device, or 0
	uint32_t playing = 0;      // files and songs playing at the last callback
	uint32_t font_loads = 0;   // SoundFont reads so far
	uint32_t live = 0;         // players handed to the audio side, not yet freed
};
[[nodiscard]] statistics stats() noexcept;

// For the tests: which backend the next detection uses, and the idle time.
// Selecting shuts the engine down first, so the next call detects afresh.
namespace testing {
enum class backend : uint8_t {
	platform,  // the real one: CoreAudio, ALSA, PulseAudio
	null,      // miniaudio's null device: a thread that consumes, silently
	none,      // detection fails, as with no device at all
};
void select(backend b) noexcept;
void set_idle_seconds(double seconds) noexcept;
// Whether the audio callback's thread blocks `signo`: 1 or 0, or -1 when no
// callback ran in five seconds (the device must be open).
[[nodiscard]] int callback_blocks(int signo) noexcept;
} // namespace testing

} // namespace lesh::sound
