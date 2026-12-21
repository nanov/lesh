# miniaudio (vendored single-header audio playback library)

Upstream: <https://github.com/mackron/miniaudio>
Version: **0.11.26** (release tag `0.11.26`, 2026-10-31).

Files fetched from that tag, raw, and committed here byte for byte:

| file | source | SHA-256 |
|---|---|---|
| `miniaudio.h` | <https://raw.githubusercontent.com/mackron/miniaudio/0.11.26/miniaudio.h> | `6b376c7fbb1352ba1e0e432ab66069b335ea9405e45cb6c30b97ef0f3c9c3e0e` |
| `LICENSE` | <https://raw.githubusercontent.com/mackron/miniaudio/0.11.26/LICENSE> | `457f1b500e0adf6bc059edddfa78a2f62012e7c3bb43476c20e0bd23b25ba0eb` |

Licence: **public domain (Unlicense) OR MIT No Attribution**, the recipient's
choice. The upstream `LICENSE` is copied here verbatim, and the same notice
stays at the end of `miniaudio.h`.

## Nothing here is modified

`miniaudio.h` is the published header, unpatched. lesh makes its choices from
its own side (#416, ADR-0025):

- `src/sound/miniaudio.c` is the one translation unit that defines
  `MINIAUDIO_IMPLEMENTATION`. It is C, built without lesh's warning or
  sanitizer flags (`-w`), like the other vendored code.
- The `MA_*` configuration macros are compile definitions on the
  `lesh_sound` target in `CMakeLists.txt`, so every file that includes the
  header sees the same struct layouts. They turn off encoding, the resource
  manager, the node graph and the engine. Decoding stays on for its three
  built-in decoders, WAV, FLAC and MP3 (#416 phase 2, `sound play`); 0.11 has
  no other built-in decoder to turn off. They enable only CoreAudio
  on macOS, ALSA and PulseAudio on Linux (PipeWire answers through its
  PulseAudio server; 0.11 has no PipeWire backend of its own), plus the null
  backend, which only the tests select.
- Runtime linking stays miniaudio's default: the system audio libraries are
  `dlopen`ed on the first sound, never linked, so the release binary gains no
  dylib (ADR-0005, `tools/dynamic_surface.py`).

## Re-vendoring

Fetch both files from the new tag, check that the build and the `Sound*` tests
pass, and update the version and hashes above.
