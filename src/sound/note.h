#pragma once

// The words a sound is spelled in (#416): note names, wave names and tunes.
// Pure functions over text, shared by the `sound` builtin and `lesh.sound`, so
// both doors accept exactly the same spellings. Nothing here touches a device.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

namespace lesh::sound {

// The oscillators a voice can play. `noise` is white noise.
enum class wave : uint8_t { sine, square, triangle, saw, noise };

// "sine", "square", "triangle", "saw" (or "sawtooth"), "noise".
[[nodiscard]] std::optional<wave> parse_wave(std::string_view name) noexcept;
[[nodiscard]] std::string_view wave_name(wave w) noexcept;

// MIDI note number to Hz, A4 = 69 = 440 Hz, equal temperament.
[[nodiscard]] double midi_to_hz(double midi) noexcept;

// A pitch, in Hz:
//   a note name   `C4`, `A#3`, `Bb2`, `c#-1` - a letter A-G (either case), any
//                 number of `#` or `b`, and an octave from -1 to 9 (C4 = 60);
//   a MIDI number `0` to `127`;
//   a frequency   `440hz`, `261.6Hz` - a positive number and `hz` in any case.
// Nothing else, and nothing outside 1 Hz to 22 kHz.
[[nodiscard]] std::optional<double> parse_note(std::string_view text) noexcept;

// A positive finite number with nothing after it: `0.3`, `2`, `1e-1`.
[[nodiscard]] std::optional<double> parse_number(std::string_view text) noexcept;
// A number from 0 to 1, both included: a velocity or a volume.
[[nodiscard]] std::optional<double> parse_level(std::string_view text) noexcept;

// One step of a tune: a pitch held for `beats` beats, or a rest (`hz == 0`).
struct tune_step {
	double hz = 0;
	double beats = 1;
};

inline constexpr std::size_t kMaxTuneSteps = 256;

// A tune is words separated by blanks: a note as `parse_note` reads one,
// optionally `:beats` (`E4:2`, `G4:0.5`), or a rest, `r`, `-` or `_`, also
// optionally with `:beats`. `count` steps were written to `out`; on a bad word
// `ok` is false and `bad` is that word. An empty tune, or one longer than
// `out`, is not ok (`bad` empty for those).
struct tune_parse {
	std::size_t count = 0;
	bool ok = false;
	std::string_view bad;
};
[[nodiscard]] tune_parse parse_tune(std::string_view text, std::span<tune_step> out) noexcept;

} // namespace lesh::sound
