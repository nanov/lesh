# ADR-0025: Sound through a vendored miniaudio, loaded on first use

**Status:** Accepted (owner, 2026-12-21)
**Date:** 2026-12-21

Issue #416, phase 1. Read with [ADR-0005](0005-no-runtime-shared-library-dependencies.md)
(no runtime shared-library dependencies) and
[ADR-0011](0011-one-thread-cooperative-fibers.md) (one thread).

## Context

The owner wants simple sounds from Lua and from scripts: a note from a key
binding, a tune from a reactor, a piano written as a Lua command. That needs
the platform's audio device, and lesh has three rules in the way:

- **No new dylib** (ADR-0005, `tools/dynamic_surface.py`). The release binary
  links only libSystem.
- **One thread** (ADR-0011). An audio device is serviced by a real-time thread
  that the platform owns.
- **Zero cost when unused.** Startup instructions, allocations and
  `AllocationTest` must not move for a session that never plays.

## Decision

**miniaudio 0.11.26, vendored** in `third_party/miniaudio/` (one header,
public domain or MIT-0), compiled in one C translation unit with its own
flags, as minicoro and LuaJIT are. Trimmed with its `MA_NO_*` macros to device
playback plus `ma_waveform` and `ma_noise`: no decoding, encoding, resource
manager, node graph or engine. Backends: CoreAudio on macOS; PulseAudio and
ALSA on Linux; the null device for the tests.

**Runtime linking stays miniaudio's default.** CoreAudio, AudioToolbox and
CoreFoundation are `dlopen`ed by the first call that needs them, never linked,
so the binary gains no dylib. The imports miniaudio's own code needs from
libSystem (`dlopen`, `dlsym`, `pthread_*`) are measured with the release build
and listed in #416; the baseline is the orchestrator's to move.

**Lazy, and silent when it cannot.** Nothing is initialised before the first
call. Detection (the context and a default output device) runs once; any
failure is one debug line in the log's `sound` category and a sticky false for
the process. The device opens on the first note, in shared mode, and closes
after 10 s of silence.

**Our own small synth** (`src/sound/synth.*`) on top: sixteen voices of an
oscillator under a linear attack and release, mixed, master volume, voice
stealing. It runs on the audio callback. The shell reaches it only through a
lock-free single-producer single-consumer queue of fixed-size commands; the
callback takes no lock, allocates nothing and logs nothing.

**Three doors, one engine.** `require("lesh.sound")` (alias `lesh.sound`), the
`sound` builtin, and keys bound to either. One option, `sound`, gates all of
them, and reads as on only where the platform can play.

## Consequences

- **A lesh process can have threads.** Once a note has played there is the
  platform's audio thread and lesh's idle helper (which closes the device).
  Neither runs lesh code beyond the synth and the close. ADR-0011's rule still
  holds for everything else: no shell, editor or Lua code runs off the main
  thread.
- **A forked child of a shell that has played cannot play.** macOS's frameworks
  refuse after a fork without exec. Every engine call checks the pid first and
  answers false in a child, which never touches the parent's device. The
  script host execs a lesh script instead of running it in place once audio is
  loaded, so a script plays as usual.
- The synth's shape beyond simple tones (ADSR, plucked strings, SoundFonts,
  WAV playback) is still to be settled with the owner; this ADR covers the
  library and the engine, not the instrument.

## Addendum: files, songs and SoundFonts (#416 phase 2, owner 2026-12-21)

The owner settled the next step: `play(path)` for `.wav`, `.flac`, `.mp3`,
`.mid` and `.abc`, and `soundfont(path)` for `.sf2`.

- **Two more vendored single-header libraries**, compiled the same way as
  miniaudio (one C file, `-w`, no sanitizers): TinySoundFont (MIT) renders
  SoundFonts, and TinyMidiLoader (zlib) reads Standard MIDI Files. Both are
  built with `TSF_NO_STDIO` and `TML_NO_STDIO`: lesh reads every file itself.
  miniaudio's decoding is turned back on for its three built-in decoders, WAV,
  FLAC and MP3. The ABC reader is lesh's own (`src/sound/abc.cpp`), a subset
  documented in `docs/lua/reference.md`.
- **Everything is built on the shell's side and handed over.** `play` reads
  the file, parses it into MIDI events or opens a decoder over the bytes, and
  for a song takes its own `tsf_copy` of the loaded SoundFont, with its voices
  (`tsf_set_max_voices`) and its sixteen channels allocated. A pointer to that
  player goes through the command queue. The callback steps through the events,
  renders, and when the player ends or is stopped sends the pointer back on a
  second SPSC queue; the shell frees it the next time it calls in, under the
  same lock as the idle helper, which frees whatever is still out when it
  closes the device. The callback still allocates nothing, takes no lock and
  logs nothing.
- **At most eight files play at once.** The ninth `play` answers why.
- **The SoundFont is loaded once and kept** until it is replaced or the shell
  exits. Song copies share its samples; tsf counts the sharers in a plain
  `int`, so the master is closed under the engine's lock, as the copies are.
- Without a SoundFont, songs play on the phase-1 synth: a triangle per
  channel and noise for the drums.
