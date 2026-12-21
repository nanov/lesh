#include "sound/mixer.h"

#include "leshtl/heap.h"
#include "substrate/read_file.h"

#include "miniaudio.h"
#include "tsf.h"

#include <algorithm>

// See mixer.h.

namespace lesh::sound {

// --- the shell's side -----------------------------------------------------------

namespace {

constexpr uint32_t kOutputChannels = 2;
// A song's SoundFont copy: voices pre-allocated, so a note never reallocates
// on the audio side; past this many, tsf ends the one furthest into its release.
constexpr int kFontVoices = 96;

enum class file_kind : uint8_t { none, audio, midi, abc };

file_kind kind_of(std::string_view path) noexcept {
	const std::size_t dot = path.rfind('.');
	const std::size_t slash = path.rfind('/');
	if (dot == std::string_view::npos || (slash != std::string_view::npos && dot < slash))
		return file_kind::none;
	char ext[6] = {};
	const std::string_view raw = path.substr(dot + 1);
	if (raw.size() >= sizeof ext)
		return file_kind::none;
	for (std::size_t i = 0; i < raw.size(); ++i)
		ext[i] = static_cast<char>(raw[i] >= 'A' && raw[i] <= 'Z' ? raw[i] - 'A' + 'a' : raw[i]);
	const std::string_view e{ext};
	if (e == "wav" || e == "wave" || e == "flac" || e == "mp3")
		return file_kind::audio;
	if (e == "mid" || e == "midi")
		return file_kind::midi;
	if (e == "abc")
		return file_kind::abc;
	return file_kind::none;
}

} // namespace

bool needs_font(std::string_view path) noexcept {
	const file_kind kind = kind_of(path);
	return kind == file_kind::midi || kind == file_kind::abc;
}

player* open_player(std::string_view path, uint32_t rate, tsf* font, const char*& why) noexcept {
	why = nullptr;
	const file_kind kind = kind_of(path);
	if (kind == file_kind::none) {
		why = "unsupported file type (.wav .flac .mp3 .mid .abc)";
		return nullptr;
	}
	player* const p = tl::make<player>();
	if (!read_file(path, p->bytes)) {
		tl::destroy(p);
		why = "cannot read the file";
		return nullptr;
	}
	if (kind == file_kind::audio) {
		p->what = player::kind::audio_file;
		const ma_decoder_config config = ma_decoder_config_init(ma_format_f32, kOutputChannels, rate);
		p->decoder = static_cast<ma_decoder*>(tl::alloc_or_die(sizeof(ma_decoder)));
		if (ma_decoder_init_memory(p->bytes.data(), p->bytes.size(), &config, p->decoder) != MA_SUCCESS) {
			tl::free(p->decoder);
			p->decoder = nullptr;
			tl::destroy(p);
			why = "cannot decode the file (WAV, FLAC or MP3)";
			return nullptr;
		}
		return p;
	}
	p->what = player::kind::song;
	const bool parsed = kind == file_kind::midi
	                        ? parse_midi(p->bytes.data(), p->bytes.size(), p->events, why)
	                        : parse_abc(p->bytes.view(), p->events, why);
	p->bytes = tl::small_string{};
	if (!parsed) {
		tl::destroy(p);
		return nullptr;
	}
	if (font != nullptr) {
		// This song's own copy: voices and channels of its own over the shared
		// samples, every allocation made here so the callback makes none.
		p->font = tsf_copy(font);
		if (p->font != nullptr) {
			tsf_set_output(p->font, TSF_STEREO_INTERLEAVED, static_cast<int>(rate), 0);
			(void)tsf_set_max_voices(p->font, kFontVoices);
			for (int ch = 0; ch < 16; ++ch)
				(void)tsf_channel_set_presetnumber(p->font, ch, 0, ch == 9 ? 1 : 0);
		}
	}
	return p;
}

void free_player(player* p) noexcept {
	if (p == nullptr)
		return;
	if (p->decoder != nullptr) {
		ma_decoder_uninit(p->decoder);
		tl::free(p->decoder);
	}
	if (p->font != nullptr)
		tsf_close(p->font);
	tl::destroy(p);
}

tsf* load_font(std::string_view path, const char*& why) noexcept {
	why = nullptr;
	tl::small_string bytes;
	if (!read_file(path, bytes)) {
		why = "cannot read the file";
		return nullptr;
	}
	if (bytes.size() > 0x7fffffff) {
		why = "the file is too large";
		return nullptr;
	}
	tsf* const loaded = tsf_load_memory(bytes.data(), static_cast<int>(bytes.size()));
	if (loaded == nullptr || tsf_get_presetcount(loaded) == 0) {
		close_font(loaded);
		why = "not a SoundFont (.sf2) file";
		return nullptr;
	}
	return loaded;
}

void close_font(tsf* font) noexcept {
	if (font != nullptr)
		tsf_close(font);
}

// --- the audio side: everything below runs on the callback - no allocation,
// no lock, no logging ---------------------------------------------------------

namespace {

constexpr uint32_t kChunk = 256;
// A song on the synth: drums are a short burst of noise.
constexpr float kDrumSeconds = 0.08f;
// A song through a SoundFont ends when its voices have, or this long after
// its last event.
constexpr double kTailSeconds = 10.0;

// The synth's handle for a song's key: above every handle the shell gives out.
uint32_t song_handle(const player& p, uint8_t channel, uint8_t key) noexcept {
	return 0x80000000u | (static_cast<uint32_t>(p.slot) << 11) | (static_cast<uint32_t>(channel) << 7) | key;
}

} // namespace

mixer::mixer(uint32_t sample_rate) noexcept : _synth(sample_rate), _rate(_synth.sample_rate()) {}

bool mixer::silent() const noexcept { return playing() == 0 && _synth.silent(); }

std::size_t mixer::playing() const noexcept {
	std::size_t n = 0;
	for (const player* p : _players)
		n += p != nullptr ? 1 : 0;
	return n;
}

void mixer::retire(player*& p) noexcept {
	(void)_retired.push(p);  // kRetired > kPlayers: there is always room
	p = nullptr;
}

void mixer::retire_all() noexcept {
	for (player*& p : _players)
		if (p != nullptr)
			retire(p);
}

void mixer::stop(player& p) noexcept {
	if (p.what == player::kind::song && p.font == nullptr) {
		for (uint8_t ch = 0; ch < 16; ++ch)
			for (uint8_t key = 0; key < 128; ++key)
				if (p.held[ch][key >> 3] & (1u << (key & 7))) {
					command off;
					off.what = command::kind::note_off;
					off.handle = song_handle(p, ch, key);
					_synth.apply(off);
				}
	}
	p.done = true;
}

void mixer::apply(const command& c) noexcept {
	switch (c.what) {
	case command::kind::play: {
		player* incoming = c.song;
		for (std::size_t i = 0; i < kPlayers; ++i)
			if (_players[i] == nullptr) {
				incoming->slot = static_cast<uint8_t>(i);
				_players[i] = incoming;
				return;
			}
		retire(incoming);  // the shell keeps to eight; this is the belt to its braces
		return;
	}
	case command::kind::stop_one:
		for (player*& p : _players)
			if (p != nullptr && p->handle == c.handle) {
				stop(*p);
				retire(p);
			}
		_synth.apply(c);
		return;
	case command::kind::stop:
		for (player*& p : _players)
			if (p != nullptr) {
				stop(*p);
				retire(p);
			}
		_synth.apply(c);
		return;
	case command::kind::volume:
		_volume = std::clamp(c.value, 0.0f, 1.0f);
		return;
	default:
		_synth.apply(c);
		return;
	}
}

void mixer::event(player& p, const song_event& e) noexcept {
	const int ch = e.channel;
	if (p.font != nullptr) {
		switch (e.what) {
		case song_event::kind::note_on:
			tsf_channel_note_on(p.font, ch, e.a, static_cast<float>(e.b) / 127.0f);
			break;
		case song_event::kind::note_off:
			tsf_channel_note_off(p.font, ch, e.a);
			break;
		case song_event::kind::program:
			tsf_channel_set_presetnumber(p.font, ch, e.a, ch == 9);
			break;
		case song_event::kind::control:
			tsf_channel_midi_control(p.font, ch, e.a, e.b);
			break;
		case song_event::kind::pitch_bend:
			tsf_channel_set_pitchwheel(p.font, ch, e.a | (e.b << 7));
			break;
		}
		return;
	}
	// The synth: a triangle per key, noise for the drums, no programs.
	if (e.what == song_event::kind::note_on) {
		command on;
		on.what = command::kind::note_on;
		on.velocity = static_cast<float>(e.b) / 127.0f;
		if (ch == 9) {
			on.shape = wave::noise;
			on.seconds = kDrumSeconds;
			on.velocity *= 0.5f;
		} else {
			on.shape = wave::triangle;
			on.hz = static_cast<float>(midi_to_hz(e.a));
			on.handle = song_handle(p, e.channel, e.a);
			p.held[ch][e.a >> 3] = static_cast<uint8_t>(p.held[ch][e.a >> 3] | (1u << (e.a & 7)));
		}
		_synth.apply(on);
	} else if (e.what == song_event::kind::note_off && ch != 9) {
		command off;
		off.what = command::kind::note_off;
		off.handle = song_handle(p, e.channel, e.a);
		p.held[ch][e.a >> 3] = static_cast<uint8_t>(p.held[ch][e.a >> 3] & ~(1u << (e.a & 7)));
		_synth.apply(off);
	}
}

void mixer::render_song(player& p, float* mix, uint32_t frames) noexcept {
	uint32_t at = 0;
	const std::size_t count = p.events.size();
	while (p.next < count) {
		const song_event& e = p.events[p.next];
		const uint64_t due = static_cast<uint64_t>(e.ms) * _rate / 1000;
		if (due >= p.frame + frames)
			break;
		const uint32_t offset = due > p.frame ? static_cast<uint32_t>(due - p.frame) : 0;
		if (p.font != nullptr && offset > at) {
			tsf_render_float(p.font, mix + 2 * at, static_cast<int>(offset - at), 1);
			at = offset;
		}
		event(p, e);
		++p.next;
		p.tail = 0;
	}
	if (p.font != nullptr && at < frames)
		tsf_render_float(p.font, mix + 2 * at, static_cast<int>(frames - at), 1);
	p.frame += frames;
	if (p.next < count)
		return;
	p.tail += frames;
	if (p.font == nullptr || tsf_active_voice_count(p.font) == 0 ||
	    static_cast<double>(p.tail) > kTailSeconds * _rate)
		p.done = true;
}

void mixer::render_file(player& p, float* mix, uint32_t frames) noexcept {
	float decoded[2 * kChunk];
	ma_uint64 read = 0;
	if (ma_decoder_read_pcm_frames(p.decoder, decoded, frames, &read) != MA_SUCCESS)
		read = 0;
	for (ma_uint64 i = 0; i < 2 * read; ++i)
		mix[i] += decoded[i];
	if (read < frames)
		p.done = true;
}

void mixer::render(float* out, uint32_t frames, uint32_t channels) noexcept {
	while (frames > 0) {
		const uint32_t n = std::min(frames, kChunk);
		float mix[2 * kChunk];
		// Songs on the synth first, so their notes sound in this chunk.
		for (player*& p : _players)
			if (p != nullptr && p->what == player::kind::song && p->font == nullptr) {
				render_song(*p, mix, n);
				if (p->done)
					retire(p);
			}
		float mono[kChunk];
		_synth.render(mono, n, 1);
		for (uint32_t f = 0; f < n; ++f)
			mix[2 * f] = mix[2 * f + 1] = mono[f];
		for (player*& p : _players) {
			if (p == nullptr || (p->what == player::kind::song && p->font == nullptr))
				continue;
			if (p->what == player::kind::song)
				render_song(*p, mix, n);
			else
				render_file(*p, mix, n);
			if (p->done)
				retire(p);
		}
		for (uint32_t f = 0; f < n; ++f) {
			const float left = std::clamp(mix[2 * f] * _volume, -1.0f, 1.0f);
			const float right = std::clamp(mix[2 * f + 1] * _volume, -1.0f, 1.0f);
			for (uint32_t ch = 0; ch < channels; ++ch)
				*out++ = ch == 0 ? left : right;
		}
		frames -= n;
	}
}

} // namespace lesh::sound
