# TinySoundFont and TinyMidiLoader (vendored single-header libraries)

Upstream: <https://github.com/schellingb/TinySoundFont>
Commit: **`a3621a19c6504885cd9583e6e26c35bc954fc8ec`** (the repository has no
release tags). It carries TinySoundFont v0.9 and TinyMidiLoader v0.7.

Files fetched from that commit, raw, and committed here byte for byte:

| file | source | SHA-256 |
|---|---|---|
| `tsf.h` | <https://raw.githubusercontent.com/schellingb/TinySoundFont/a3621a19c6504885cd9583e6e26c35bc954fc8ec/tsf.h> | `70d55963c98f60ebb81518eaa1f25d46888d5180eb5f5289fd6b74ffc177d197` |
| `tml.h` | <https://raw.githubusercontent.com/schellingb/TinySoundFont/a3621a19c6504885cd9583e6e26c35bc954fc8ec/tml.h> | `93257db259e0efb2ea2037d7157841bec8cb4a2d7986286e43c8090705326546` |
| `LICENSE` | <https://raw.githubusercontent.com/schellingb/TinySoundFont/a3621a19c6504885cd9583e6e26c35bc954fc8ec/LICENSE> | `ef10cb839de73fb6d5d32ea7151979e87809a6df70dc7e7ee8457ae1c9e7aa7e` |

Licences, both permissive, both by Bernhard Schelling:

- `tsf.h` is **MIT** (it credits SFZero, by Steve Folta, which it is based
  on). The upstream `LICENSE` is that notice, copied here verbatim; the same
  notice heads `tsf.h`.
- `tml.h` is **zlib**. Its notice is in its own header comment, which stays
  as published. The zlib terms ask only that the origin is not
  misrepresented, that altered versions say so, and that the notice stays.

No SoundFont, MIDI file or other sample data from the upstream repository is
vendored: the examples there are not copied.

## Nothing here is modified

Both headers are the published files, unpatched. lesh makes its choices from
its own side (#416, phase 2; ADR-0025):

- `src/sound/tinysoundfont.c` is the one translation unit that defines
  `TSF_IMPLEMENTATION` and `TML_IMPLEMENTATION`. It is C, built with `-w` and
  without lesh's sanitizer flags, like miniaudio.
- `TSF_NO_STDIO` and `TML_NO_STDIO` are compile definitions on the
  `lesh_tinysoundfont` and `lesh_sound` targets: lesh reads every file itself
  and hands the libraries memory.
- What runs on the audio callback is only `tsf_channel_*`, `tsf_render_float`
  and `tsf_active_voice_count`, on a per-song copy (`tsf_copy`) whose voices
  (`tsf_set_max_voices`) and sixteen channels were allocated on the shell's
  side, so the callback never reaches `realloc`.

## Re-vendoring

Fetch the three files from the new commit, check that the build and the
`Sound*` tests pass, and update the commit and hashes above.
