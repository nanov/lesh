#pragma once

// The voices and the mixer (#416, phase 1): what the audio callback runs.
//
// THE AUDIO SIDE. Everything in `synth` runs on the audio callback's thread
// (CoreAudio's I/O thread, or the null backend's worker in a test), and on
// nothing else once the device has started. So: no allocation, no lock, no
// logging, no function-local static (lesh builds with -fno-threadsafe-statics).
// The shell reaches it only through `command`s on the SPSC queue.
//
// A voice is one oscillator - miniaudio's `ma_waveform` (sine, square,
// triangle, saw) or `ma_noise` (white) - under a linear attack and release, so
// a note starts and ends without a click. Sixteen voices are summed, scaled by
// the master volume and clamped. When all sixteen sound, a new note takes the
// voice of the oldest one.

#include "sound/note.h"

#include <atomic>
#include <cstddef>  // std::max_align_t
#include <cstdint>

namespace lesh::sound {

struct player;

// One request from the shell to the audio side. Plain data, copied through
// the queue.
struct command {
	enum class kind : uint8_t {
		note_on,   // start a voice: `hz`, `shape`, `velocity`, `seconds`, `delay`
		note_off,  // release the voice playing `handle`
		stop,      // release every voice and forget every scheduled note
		volume,    // master volume = `value`
		play,      // the mixer takes `song` (#416 phase 2)
		stop_one,  // the mixer stops the player or releases the voice `handle` names
	};
	kind what = kind::note_on;
	wave shape = wave::sine;
	uint32_t handle = 0;    // note_on: 0 for a note no one will turn off
	float hz = 440;
	float velocity = 0.8f;  // 0..1
	float seconds = 0;      // note_on: release after this long; <= 0 holds until note_off
	float delay = 0;        // note_on: start this long after the command arrives
	float value = 1;        // volume
	player* song = nullptr; // play: built by the shell, handed back on `retired`
};

class synth {
public:
	static constexpr std::size_t kVoices = 16;
	static constexpr std::size_t kScheduled = 256;
	static constexpr float kAttackSeconds = 0.005f;
	static constexpr float kReleaseSeconds = 0.040f;
	static constexpr float kStopSeconds = 0.005f;

	explicit synth(uint32_t sample_rate) noexcept;

	// Applies one command at the start of the next rendered block.
	void apply(const command& c) noexcept;

	// Overwrites `frames` interleaved frames of `channels` channels in `out`
	// with the mix; every channel carries the same signal.
	void render(float* out, uint32_t frames, uint32_t channels) noexcept;

	// No voice sounding and nothing scheduled: the mix is silence.
	[[nodiscard]] bool silent() const noexcept;
	[[nodiscard]] std::size_t sounding() const noexcept;
	[[nodiscard]] uint32_t sample_rate() const noexcept { return _rate; }
	[[nodiscard]] float volume() const noexcept { return _volume; }

	// Counted on the audio side, read from the shell's.
	[[nodiscard]] uint32_t stolen() const noexcept { return _stolen.load(std::memory_order_relaxed); }
	[[nodiscard]] uint32_t unscheduled() const noexcept {
		return _unscheduled.load(std::memory_order_relaxed);
	}

	// Opaque storage for one voice's oscillator; sized and aligned for
	// miniaudio's types in synth.cpp, which is the one file that includes the
	// header.
	struct oscillator {
		alignas(std::max_align_t) unsigned char bytes[512];
	};

private:
	enum class stage : uint8_t { off, attack, hold, release };
	struct voice {
		stage at = stage::off;
		wave shape = wave::sine;
		uint32_t handle = 0;
		uint64_t started = 0;     // the sample clock at start, for stealing
		uint32_t delay = 0;       // frames of silence before it starts, this block
		int64_t hold = -1;        // frames until it releases by itself; -1 never
		float level = 0;          // the envelope, 0..1
		float release_step = 0;
		float gain = 0;           // velocity times the wave's loudness
		oscillator osc;
	};
	struct scheduled {
		command c;
		uint64_t at = 0;  // the sample clock to start at
	};

	void start(const command& c, uint32_t offset) noexcept;
	void release(voice& v, float seconds) noexcept;
	void run_voice(voice& v, float* mix, uint32_t frames) noexcept;

	uint32_t _rate;
	uint64_t _clock = 0;
	float _volume = 1;
	float _attack_step;
	voice _voices[kVoices];
	scheduled _scheduled[kScheduled];
	std::size_t _scheduled_count = 0;
	uint32_t _seed = 1;
	std::atomic<uint32_t> _stolen{0};
	std::atomic<uint32_t> _unscheduled{0};
};

} // namespace lesh::sound
