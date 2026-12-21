#pragma once

// What the audio callback runs (#416): the synth's voices plus up to eight
// players - an audio file decoding from memory, or a song (MIDI or ABC)
// stepping through its events into a SoundFont or, without one, into the
// synth.
//
// A PLAYER CROSSES THE QUEUE TWICE. The shell builds it - reads the file,
// parses the song, initialises the decoder or copies the SoundFont, sizes
// every buffer - and sends a pointer in a `play` command. The audio side plays
// it and, when it ends or is stopped, sends the pointer back on the `retired`
// queue; the shell frees it. So the callback never allocates, frees or locks:
// TinySoundFont's voices are pre-allocated (`tsf_set_max_voices`) and its
// sixteen channels set up before the hand-over, and a miniaudio decoder reads
// the bytes it was given.

#include "leshtl/small_string.h"
#include "sound/queue.h"
#include "sound/song.h"
#include "sound/synth.h"

#include <cstddef>
#include <cstdint>
#include <string_view>

struct tsf;
struct ma_decoder;

namespace lesh::sound {

struct player {
	enum class kind : uint8_t { audio_file, song };
	kind what = kind::song;
	uint32_t handle = 0;

	// An audio file: the decoder (shell-allocated) and the bytes it reads.
	ma_decoder* decoder = nullptr;
	tl::small_string bytes;

	// A song: its events, and this song's copy of the SoundFont, or null for
	// the synth.
	song_events events;
	tsf* font = nullptr;

	// The audio side's.
	std::size_t next = 0;           // the next event
	uint64_t frame = 0;             // frames played
	uint64_t tail = 0;              // frames played since the last event
	uint8_t slot = 0;
	bool done = false;
	uint8_t held[16][16]{};         // the synth's keys sounding, per channel, as bits
};

// THE SHELL'S SIDE of a player. Reads `path`, chosen by its extension (.wav
// .flac .mp3 .mid .midi .abc, any case), and builds everything the audio side
// will need at `rate`: a decoder for an audio file; for a song, its events and
// a copy of `font` (when not null) with its voices and sixteen channels
// allocated. Null with `why` when it cannot. The handle is the caller's.
[[nodiscard]] player* open_player(std::string_view path, uint32_t rate, tsf* font,
                                  const char*& why) noexcept;
// True for a song - .mid, .midi, .abc - which plays through a SoundFont.
[[nodiscard]] bool needs_font(std::string_view path) noexcept;
// Frees a player - the shell's, or one the audio side handed back. Null is fine.
void free_player(player* p) noexcept;

// A SoundFont read from `path`; null with `why` when it cannot be read or is
// not one. Songs take copies of it (`tsf_copy`), which share its samples.
[[nodiscard]] tsf* load_font(std::string_view path, const char*& why) noexcept;
void close_font(tsf* font) noexcept;

class mixer {
public:
	static constexpr std::size_t kPlayers = 8;
	static constexpr std::size_t kRetired = 16;

	explicit mixer(uint32_t sample_rate) noexcept;

	// The commands the synth takes, plus `play`, `stop_one` and `volume`.
	void apply(const command& c) noexcept;

	// `frames` interleaved frames of `channels` channels; the first carries
	// the left, every other the right.
	void render(float* out, uint32_t frames, uint32_t channels) noexcept;

	[[nodiscard]] bool silent() const noexcept;
	[[nodiscard]] std::size_t playing() const noexcept;
	[[nodiscard]] synth& voices() noexcept { return _synth; }
	[[nodiscard]] const synth& voices() const noexcept { return _synth; }

	// Players the audio side is done with, for the shell to free.
	[[nodiscard]] spsc_queue<player*, kRetired>& retired() noexcept { return _retired; }
	// Only with the device stopped: every player still playing, retired.
	void retire_all() noexcept;

private:
	void retire(player*& p) noexcept;
	void stop(player& p) noexcept;
	void event(player& p, const song_event& e) noexcept;
	void render_song(player& p, float* mix, uint32_t frames) noexcept;
	void render_file(player& p, float* mix, uint32_t frames) noexcept;

	synth _synth;
	uint32_t _rate;
	float _volume = 1;
	player* _players[kPlayers]{};
	spsc_queue<player*, kRetired> _retired;
};

} // namespace lesh::sound
