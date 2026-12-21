#include "sound/synth.h"

#include "miniaudio.h"

#include <algorithm>
#include <new>

namespace lesh::sound {

namespace {

// One chunk of the mix; a callback block is rendered as many as it needs.
constexpr uint32_t kChunk = 256;

// Each voice's share of full scale, so a chord of four is not clipped and
// sixteen are clamped rather than wrapped.
constexpr float kVoiceGain = 0.25f;

union oscillator_state {
	ma_waveform waveform;
	ma_noise noise;
};
static_assert(sizeof(oscillator_state) <= sizeof(synth::oscillator::bytes));
static_assert(alignof(oscillator_state) <= alignof(synth::oscillator));

oscillator_state& state_of(synth::oscillator& o) noexcept {
	return *std::launder(reinterpret_cast<oscillator_state*>(o.bytes));
}

// Roughly equal loudness across the waves: a square at full amplitude is
// twice a sine's power.
float loudness(wave w) noexcept {
	switch (w) {
	case wave::sine: return 1.0f;
	case wave::triangle: return 1.0f;
	case wave::square: return 0.5f;
	case wave::saw: return 0.6f;
	case wave::noise: return 0.4f;
	}
	return 1.0f;
}

ma_waveform_type waveform_type(wave w) noexcept {
	switch (w) {
	case wave::square: return ma_waveform_type_square;
	case wave::triangle: return ma_waveform_type_triangle;
	case wave::saw: return ma_waveform_type_sawtooth;
	default: return ma_waveform_type_sine;
	}
}

} // namespace

synth::synth(uint32_t sample_rate) noexcept
	: _rate(sample_rate == 0 ? 48000 : sample_rate),
	  _attack_step(1.0f / std::max(1.0f, kAttackSeconds * static_cast<float>(_rate))) {}

bool synth::silent() const noexcept { return _scheduled_count == 0 && sounding() == 0; }

std::size_t synth::sounding() const noexcept {
	std::size_t n = 0;
	for (const voice& v : _voices)
		n += v.at != stage::off ? 1 : 0;
	return n;
}

void synth::release(voice& v, float seconds) noexcept {
	if (v.at == stage::off || v.at == stage::release)
		return;
	v.at = stage::release;
	v.release_step = 1.0f / std::max(1.0f, seconds * static_cast<float>(_rate));
}

void synth::apply(const command& c) noexcept {
	switch (c.what) {
	case command::kind::note_on:
		if (c.delay > 0) {
			if (_scheduled_count == kScheduled) {
				_unscheduled.fetch_add(1, std::memory_order_relaxed);
				return;
			}
			_scheduled[_scheduled_count++] = {
				c, _clock + static_cast<uint64_t>(c.delay * static_cast<float>(_rate))};
			return;
		}
		start(c, 0);
		return;
	case command::kind::note_off:
		for (voice& v : _voices)
			if (v.handle == c.handle && c.handle != 0)
				release(v, kReleaseSeconds);
		return;
	case command::kind::stop:
		_scheduled_count = 0;
		for (voice& v : _voices)
			release(v, kStopSeconds);
		return;
	case command::kind::volume:
		_volume = std::clamp(c.value, 0.0f, 1.0f);
		return;
	case command::kind::stop_one:
		for (voice& v : _voices)
			if (v.handle == c.handle && c.handle != 0)
				release(v, kStopSeconds);
		return;
	case command::kind::play:
		return;  // the mixer's
	}
}

void synth::start(const command& c, uint32_t offset) noexcept {
	voice* slot = nullptr;
	for (voice& v : _voices)
		if (v.at == stage::off) {
			slot = &v;
			break;
		}
	if (slot == nullptr) {
		slot = &_voices[0];
		for (voice& v : _voices)
			if (v.started < slot->started)
				slot = &v;
		_stolen.fetch_add(1, std::memory_order_relaxed);
	}
	voice& v = *slot;
	v.at = stage::attack;
	v.shape = c.shape;
	v.handle = c.handle;
	v.started = _clock + offset;
	v.delay = offset;
	v.hold = c.seconds > 0 ? static_cast<int64_t>(c.seconds * static_cast<float>(_rate)) : -1;
	v.level = 0;
	v.gain = std::clamp(c.velocity, 0.0f, 1.0f) * loudness(c.shape) * kVoiceGain;
	oscillator_state& osc = state_of(v.osc);
	if (c.shape == wave::noise) {
		_seed = _seed * 1103515245u + 12345u;
		const ma_noise_config config = ma_noise_config_init(
			ma_format_f32, 1, ma_noise_type_white, static_cast<ma_int32>(_seed >> 1), 1.0);
		// White noise needs no heap: the preallocated form allocates nothing.
		if (ma_noise_init_preallocated(&config, nullptr, &osc.noise) != MA_SUCCESS)
			v.at = stage::off;
	} else {
		const ma_waveform_config config = ma_waveform_config_init(
			ma_format_f32, 1, _rate, waveform_type(c.shape), 1.0, c.hz);
		if (ma_waveform_init(&config, &osc.waveform) != MA_SUCCESS)
			v.at = stage::off;
	}
}

void synth::run_voice(voice& v, float* mix, uint32_t frames) noexcept {
	const uint32_t skip = std::min(v.delay, frames);
	v.delay -= skip;
	if (skip == frames)
		return;
	const uint32_t n = frames - skip;
	float wave_out[kChunk];
	oscillator_state& osc = state_of(v.osc);
	if (v.shape == wave::noise)
		ma_noise_read_pcm_frames(&osc.noise, wave_out, n, nullptr);
	else
		ma_waveform_read_pcm_frames(&osc.waveform, wave_out, n, nullptr);
	for (uint32_t i = 0; i < n; ++i) {
		switch (v.at) {
		case stage::attack:
			v.level += _attack_step;
			if (v.level >= 1.0f) {
				v.level = 1.0f;
				v.at = stage::hold;
			}
			break;
		case stage::hold:
			break;
		case stage::release:
			v.level -= v.release_step;
			if (v.level <= 0.0f) {
				v.level = 0;
				v.at = stage::off;
				v.handle = 0;
				return;
			}
			break;
		case stage::off:
			return;
		}
		if (v.hold > 0 && --v.hold == 0)
			release(v, kReleaseSeconds);
		mix[skip + i] += wave_out[i] * v.level * v.gain;
	}
}

void synth::render(float* out, uint32_t frames, uint32_t channels) noexcept {
	while (frames > 0) {
		const uint32_t n = std::min(frames, kChunk);
		// Start what is due in this chunk, at its own frame.
		for (std::size_t i = 0; i < _scheduled_count;) {
			if (_scheduled[i].at < _clock + n) {
				const uint64_t at = std::max(_scheduled[i].at, _clock);
				start(_scheduled[i].c, static_cast<uint32_t>(at - _clock));
				_scheduled[i] = _scheduled[--_scheduled_count];
			} else {
				++i;
			}
		}
		float mix[kChunk] = {};
		for (voice& v : _voices)
			if (v.at != stage::off)
				run_voice(v, mix, n);
		for (uint32_t f = 0; f < n; ++f) {
			const float s = std::clamp(mix[f] * _volume, -1.0f, 1.0f);
			for (uint32_t ch = 0; ch < channels; ++ch)
				*out++ = s;
		}
		_clock += n;
		frames -= n;
	}
}

} // namespace lesh::sound
