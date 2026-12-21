// A Standard MIDI File to song events (#416, phase 2), through TinyMidiLoader.
// tml reads the tracks, merges them in time and applies the tempo map, so its
// list is already in milliseconds and in order; this copies the channel
// messages lesh plays into one array and frees the list. Shell side only.

#include "sound/song.h"

#include "tml.h"

#include <climits>

namespace lesh::sound {

bool parse_midi(const void* bytes, std::size_t size, song_events& out, const char*& why) {
	if (size < 14 || size > INT_MAX) {
		why = "not a MIDI file";
		return false;
	}
	tml_message* const first = tml_load_memory(bytes, static_cast<int>(size));
	if (first == nullptr) {
		why = "not a MIDI file";
		return false;
	}
	bool notes = false;
	for (const tml_message* m = first; m != nullptr; m = m->next) {
		song_event e;
		e.ms = m->time;
		e.channel = static_cast<uint8_t>(m->channel & 15);
		switch (m->type) {
		case TML_NOTE_ON:
			e.what = m->velocity == 0 ? song_event::kind::note_off : song_event::kind::note_on;
			e.a = static_cast<uint8_t>(m->key & 127);
			e.b = static_cast<uint8_t>(m->velocity & 127);
			notes = true;
			break;
		case TML_NOTE_OFF:
			e.what = song_event::kind::note_off;
			e.a = static_cast<uint8_t>(m->key & 127);
			break;
		case TML_PROGRAM_CHANGE:
			e.what = song_event::kind::program;
			e.a = static_cast<uint8_t>(m->program & 127);
			break;
		case TML_CONTROL_CHANGE:
			e.what = song_event::kind::control;
			e.a = static_cast<uint8_t>(m->control & 127);
			e.b = static_cast<uint8_t>(m->control_value & 127);
			break;
		case TML_PITCH_BEND:
			e.what = song_event::kind::pitch_bend;
			e.a = static_cast<uint8_t>(m->pitch_bend & 127);
			e.b = static_cast<uint8_t>((m->pitch_bend >> 7) & 127);
			break;
		default:
			continue;
		}
		out.push_back(e);
	}
	tml_free(first);
	if (!notes) {
		why = "the MIDI file plays no notes";
		return false;
	}
	return true;
}

} // namespace lesh::sound
