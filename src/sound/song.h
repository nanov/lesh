#pragma once

// A song, as the audio side plays it (#416, phase 2): MIDI events in time
// order, whatever file they came from. A Standard MIDI File is read by
// TinyMidiLoader and an ABC tune by lesh's own parser (abc.cpp), both on the
// shell's side; the audio callback walks the array and allocates nothing.

#include "leshtl/small_string.h"
#include "leshtl/vector.h"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace lesh::sound {

struct song_event {
	enum class kind : uint8_t {
		note_on,     // a = key, b = velocity (1..127)
		note_off,    // a = key
		program,     // a = program
		control,     // a = controller, b = value
		pitch_bend,  // a | b << 7 = the 14-bit wheel
	};
	uint32_t ms = 0;  // from the start of the song
	kind what = kind::note_on;
	uint8_t channel = 0;  // 0..15; 9 is General MIDI's drums
	uint8_t a = 0;
	uint8_t b = 0;
};

using song_events = tl::vector<song_event>;

// A Standard MIDI File (types 0 and 1) to events. False, with `why`, when
// the bytes are not one or it plays nothing.
[[nodiscard]] bool parse_midi(const void* bytes, std::size_t size, song_events& out,
                              const char*& why);

// An ABC tune - the first one in the text - to events on channel 0. False,
// with `why`, when there is no tune or it has no notes. The subset is in
// abc.cpp and in docs/lua/reference.md.
[[nodiscard]] bool parse_abc(std::string_view text, song_events& out, const char*& why);

} // namespace lesh::sound
