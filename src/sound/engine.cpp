#include "sound/engine.h"

#include "leshtl/heap.h"
#include "sound/queue.h"
#include "sound/synth.h"
#include "substrate/log.h"

#include "miniaudio.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <ctime>
#include <new>

#include <pthread.h>
#include <sys/types.h>
#include <unistd.h>

// See engine.h. Everything here but `data_callback` and the synth it drives
// runs on the shell's thread or on the idle helper, and those two share the
// device under `lock`. Every global below is constant-initialised: nothing
// here runs before the first call.

namespace lesh::sound {

namespace {

constexpr std::size_t kQueueCapacity = 256;
constexpr uint32_t kChannels = 2;
// How often the idle helper looks, while the device is open.
constexpr long kIdlePollNanoseconds = 250'000'000;

struct engine {
	ma_context context;
	ma_device device;
	bool device_open = false;
	spsc_queue<command, kQueueCapacity> queue;
	// Constructed into this storage when the device opens, at its rate.
	alignas(synth) unsigned char synth_bytes[sizeof(synth)];
	synth* voices = nullptr;
	// Frames rendered in a row with nothing sounding; the callback writes it.
	std::atomic<uint64_t> idle_frames{0};
	std::atomic<uint32_t> sounding{0};

	pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
	pthread_cond_t wake = PTHREAD_COND_INITIALIZER;
	pthread_t helper{};
	bool helper_started = false;  // a thread to join, running or finished
	bool helper_quit = false;
};

engine* g_engine = nullptr;
pid_t g_owner = 0;          // the process that initialised the context
bool g_unavailable = false;
float g_volume = 1.0f;
uint32_t g_next_handle = 0;
uint32_t g_dropped = 0;
uint32_t g_opens = 0;
uint32_t g_closes = 0;
double g_idle_seconds = 10.0;
testing::backend g_backend = testing::backend::platform;

// Not the process that opened it: a forked child. Checked FIRST by every
// entry point, before anything the parent's threads might hold is read.
bool foreign_process() noexcept { return g_owner != 0 && ::getpid() != g_owner; }

void give_up(const char* what, ma_result result) noexcept {
	g_unavailable = true;
	LESH_LOG(log::level::debug, log::category::sound, "sound unavailable: %s (%s)", what,
	         ma_result_description(result));
}

// THE AUDIO CALLBACK. CoreAudio's I/O thread. No lock, no allocation, no log.
void data_callback(ma_device* device, void* out, const void*, ma_uint32 frames) {
	engine& e = *static_cast<engine*>(device->pUserData);
	command c;
	while (e.queue.pop(c))
		e.voices->apply(c);
	e.voices->render(static_cast<float*>(out), frames, device->playback.channels);
	if (e.voices->silent())
		e.idle_frames.fetch_add(frames, std::memory_order_relaxed);
	else
		e.idle_frames.store(0, std::memory_order_relaxed);
	e.sounding.store(static_cast<uint32_t>(e.voices->sounding()), std::memory_order_relaxed);
}

// Under `lock`.
void close_device(engine& e) noexcept {
	if (!e.device_open)
		return;
	ma_device_uninit(&e.device);
	e.device_open = false;
	e.voices->~synth();
	e.voices = nullptr;
	e.queue.reset();
	e.sounding.store(0, std::memory_order_relaxed);
}

// THE IDLE HELPER. Wakes four times a second while the device is open and
// closes it once it has been silent for `g_idle_seconds` with nothing queued.
// Ends with the device, or when `shutdown` asks.
void* idle_helper(void* arg) {
	engine& e = *static_cast<engine*>(arg);
	pthread_mutex_lock(&e.lock);
	while (!e.helper_quit && e.device_open) {
		timespec until{};
		clock_gettime(CLOCK_REALTIME, &until);
		until.tv_nsec += kIdlePollNanoseconds;
		if (until.tv_nsec >= 1'000'000'000) {
			until.tv_nsec -= 1'000'000'000;
			++until.tv_sec;
		}
		(void)pthread_cond_timedwait(&e.wake, &e.lock, &until);
		if (e.helper_quit || !e.device_open)
			break;
		const double idle = static_cast<double>(e.idle_frames.load(std::memory_order_relaxed)) /
		                    static_cast<double>(e.device.sampleRate);
		if (idle >= g_idle_seconds && e.queue.size() == 0) {
			close_device(e);
			++g_closes;
		}
	}
	pthread_mutex_unlock(&e.lock);
	return nullptr;
}

// Joins a helper that has finished or been asked to. Not under `lock`.
void join_helper(engine& e) noexcept {
	if (!e.helper_started)
		return;
	pthread_join(e.helper, nullptr);
	e.helper_started = false;
}

bool detect() noexcept {
	if (foreign_process() || g_unavailable)
		return false;
	if (g_engine != nullptr)
		return true;
	ma_backend backends[2]{};
	ma_uint32 count = 0;
	switch (g_backend) {
	case testing::backend::none:
		give_up("no backend selected", MA_NO_BACKEND);
		return false;
	case testing::backend::null:
		backends[count++] = ma_backend_null;
		break;
	case testing::backend::platform:
#if defined(__APPLE__)
		backends[count++] = ma_backend_coreaudio;
#else
		backends[count++] = ma_backend_pulseaudio;
		backends[count++] = ma_backend_alsa;
#endif
		break;
	}
	engine* const e = tl::make<engine>();
	g_owner = ::getpid();
	const ma_context_config config = ma_context_config_init();
	if (const ma_result r = ma_context_init(backends, count, &config, &e->context); r != MA_SUCCESS) {
		tl::destroy(e);
		give_up("no audio backend", r);
		return false;
	}
	ma_device_info info;
	if (const ma_result r = ma_context_get_device_info(&e->context, ma_device_type_playback,
	                                                   nullptr, &info);
	    r != MA_SUCCESS) {
		ma_context_uninit(&e->context);
		tl::destroy(e);
		give_up("no default output device", r);
		return false;
	}
	g_engine = e;
	return true;
}

// Under `lock`. Opens and starts the device, and the idle helper with it.
bool open_device(engine& e) noexcept {
	if (e.device_open)
		return true;
	join_helper(e);  // the last one closed the device and has ended
	ma_device_config config = ma_device_config_init(ma_device_type_playback);
	config.playback.format = ma_format_f32;
	config.playback.channels = kChannels;
	config.playback.shareMode = ma_share_mode_shared;
	config.sampleRate = 0;  // the device's own
	config.performanceProfile = ma_performance_profile_low_latency;
	config.noPreSilencedOutputBuffer = MA_TRUE;  // the synth writes every frame
	config.noClip = MA_TRUE;                     // and clamps them
	config.dataCallback = data_callback;
	config.pUserData = &e;
	if (const ma_result r = ma_device_init(&e.context, &config, &e.device); r != MA_SUCCESS) {
		give_up("the output device did not open", r);
		return false;
	}
	e.voices = ::new (e.synth_bytes) synth(e.device.sampleRate);
	e.queue.reset();
	e.idle_frames.store(0, std::memory_order_relaxed);
	e.device_open = true;
	command v;
	v.what = command::kind::volume;
	v.value = g_volume;
	(void)e.queue.push(v);
	if (const ma_result r = ma_device_start(&e.device); r != MA_SUCCESS) {
		close_device(e);
		give_up("the output device did not start", r);
		return false;
	}
	++g_opens;
	e.helper_quit = false;
	e.helper_started = pthread_create(&e.helper, nullptr, &idle_helper, &e) == 0;
	return true;
}

// Every command's door: detect, open, push - the device and the push under
// `lock`, so the idle helper cannot close the device between the two.
bool send(const command* commands, std::size_t count) noexcept {
	if (!detect())
		return false;
	engine& e = *g_engine;
	pthread_mutex_lock(&e.lock);
	bool ok = open_device(e);
	if (ok) {
		e.idle_frames.store(0, std::memory_order_relaxed);
		for (std::size_t i = 0; i < count; ++i)
			if (!e.queue.push(commands[i]))
				++g_dropped;
	}
	pthread_mutex_unlock(&e.lock);
	return ok;
}

uint32_t next_handle() noexcept {
	g_next_handle = g_next_handle >= 0x7fffffff ? 1 : g_next_handle + 1;
	return g_next_handle;
}

command note_command(double hz, double seconds, wave shape, float velocity) noexcept {
	command c;
	c.what = command::kind::note_on;
	c.hz = static_cast<float>(hz);
	c.seconds = static_cast<float>(seconds);
	c.shape = shape;
	c.velocity = std::clamp(velocity, 0.0f, 1.0f);
	return c;
}

} // namespace

bool supported() noexcept { return detect(); }

bool touched() noexcept { return g_owner != 0; }

bool note(double hz, double seconds, wave shape, float velocity) noexcept {
	const command c = note_command(hz, seconds, shape, velocity);
	return send(&c, 1);
}

uint32_t note_on(double hz, wave shape, float velocity) noexcept {
	command c = note_command(hz, 0, shape, velocity);
	if (!detect())
		return 0;
	c.handle = next_handle();
	return send(&c, 1) ? c.handle : 0;
}

bool note_off(uint32_t handle) noexcept {
	if (!detect())
		return false;
	// Nothing to release with the device closed: every voice has ended.
	if (g_engine != nullptr && !g_engine->device_open)
		return true;
	command c;
	c.what = command::kind::note_off;
	c.handle = handle;
	return send(&c, 1);
}

bool tune(std::span<const tune_step> steps, double tempo, wave shape, float velocity) noexcept {
	if (steps.empty() || !(tempo > 0))
		return false;
	command commands[kMaxTuneSteps];
	std::size_t count = 0;
	const double beat = 60.0 / tempo;
	double at = 0;
	for (const tune_step& step : steps) {
		if (count == kMaxTuneSteps)
			break;
		if (step.hz > 0) {
			// A little short of the beat, so repeated notes are heard as two.
			command c = note_command(step.hz, step.beats * beat * 0.9, shape, velocity);
			c.delay = static_cast<float>(at);
			commands[count++] = c;
		}
		at += step.beats * beat;
	}
	if (count == 0)
		return detect();
	return send(commands, count);
}

bool stop() noexcept {
	if (!detect())
		return false;
	if (g_engine != nullptr && !g_engine->device_open)
		return true;
	command c;
	c.what = command::kind::stop;
	return send(&c, 1);
}

bool set_volume(float value) noexcept {
	if (!detect())
		return false;
	g_volume = std::clamp(value, 0.0f, 1.0f);
	engine& e = *g_engine;
	// Kept for the next open; sent now only to an open device.
	pthread_mutex_lock(&e.lock);
	if (e.device_open) {
		command c;
		c.what = command::kind::volume;
		c.value = g_volume;
		if (!e.queue.push(c))
			++g_dropped;
	}
	pthread_mutex_unlock(&e.lock);
	return true;
}

float volume() noexcept { return g_volume; }

void shutdown() noexcept {
	if (foreign_process() || g_engine == nullptr)
		return;
	engine& e = *g_engine;
	pthread_mutex_lock(&e.lock);
	e.helper_quit = true;
	pthread_cond_signal(&e.wake);
	pthread_mutex_unlock(&e.lock);
	join_helper(e);
	pthread_mutex_lock(&e.lock);
	close_device(e);
	pthread_mutex_unlock(&e.lock);
	ma_context_uninit(&e.context);
	pthread_mutex_destroy(&e.lock);
	pthread_cond_destroy(&e.wake);
	tl::destroy(g_engine);
	g_engine = nullptr;
}

statistics stats() noexcept {
	statistics s;
	s.touched = touched();
	s.unavailable = g_unavailable;
	s.opens = g_opens;
	s.closes = g_closes;
	s.dropped = g_dropped;
	if (g_engine != nullptr && !foreign_process()) {
		engine& e = *g_engine;
		pthread_mutex_lock(&e.lock);
		s.open = e.device_open;
		if (e.device_open) {
			s.stolen = e.voices->stolen();
			s.sample_rate = e.device.sampleRate;
			s.sounding = e.sounding.load(std::memory_order_relaxed);
		}
		pthread_mutex_unlock(&e.lock);
	}
	return s;
}

namespace testing {

void select(backend b) noexcept {
	shutdown();
	g_backend = b;
	g_owner = 0;
	g_unavailable = false;
	g_volume = 1.0f;
	g_dropped = g_opens = g_closes = 0;
}

void set_idle_seconds(double seconds) noexcept { g_idle_seconds = seconds; }

} // namespace testing

} // namespace lesh::sound
