#include "sound/engine.h"

#include "leshtl/heap.h"
#include "leshtl/nul_terminated.h"
#include "leshtl/small_string.h"
#include "sound/libc_shim.h"
#include "sound/mixer.h"
#include "sound/queue.h"
#include "substrate/log.h"

#include "miniaudio.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <ctime>
#include <new>

#include <pthread.h>
#include <signal.h>
#include <sys/stat.h>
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
	alignas(mixer) unsigned char mixer_bytes[sizeof(mixer)];
	mixer* voices = nullptr;
	// Frames rendered in a row with nothing sounding; the callback writes it.
	std::atomic<uint64_t> idle_frames{0};
	std::atomic<uint32_t> sounding{0};
	std::atomic<uint32_t> playing{0};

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
// Players handed to the audio side and not yet handed back (#416 phase 2).
uint32_t g_live = 0;
constexpr uint32_t kMaxLive = mixer::kPlayers;

// The SoundFont `soundfont()` loaded: the master every song copies. Made on
// the first load and kept until shutdown.
struct font_state {
	tl::small_string path;
	tsf* font = nullptr;  // null until the first song that needs it loads it
	bool tried = false;   // that load was attempted, for `path`
};
uint32_t g_font_loads = 0;
font_state* g_font = nullptr;

// Not the process that opened it: a forked child. Checked FIRST by every
// entry point, before anything the parent's threads might hold is read.
bool foreign_process() noexcept { return g_owner != 0 && ::getpid() != g_owner; }

void give_up(const char* what, ma_result result) noexcept {
	g_unavailable = true;
	LESH_LOG(log::level::debug, log::category::sound, "sound unavailable: %s (%s)", what,
	         ma_result_description(result));
}

// Test probe: a signal number the next callback reports on, and its answer.
std::atomic<int> g_probe_signo{0};
std::atomic<int> g_probe_blocked{-1};

// THE AUDIO CALLBACK. CoreAudio's I/O thread. No lock, no allocation, no log.
void data_callback(ma_device* device, void* out, const void*, ma_uint32 frames) {
	engine& e = *static_cast<engine*>(device->pUserData);
	if (const int probe = g_probe_signo.load(std::memory_order_relaxed); probe != 0) {
		sigset_t now;
		::pthread_sigmask(SIG_BLOCK, nullptr, &now);
		g_probe_blocked.store(sigismember(&now, probe), std::memory_order_relaxed);
		g_probe_signo.store(0, std::memory_order_relaxed);
	}
	command c;
	while (e.queue.pop(c))
		e.voices->apply(c);
	e.voices->render(static_cast<float*>(out), frames, device->playback.channels);
	if (e.voices->silent())
		e.idle_frames.fetch_add(frames, std::memory_order_relaxed);
	else
		e.idle_frames.store(0, std::memory_order_relaxed);
	e.sounding.store(static_cast<uint32_t>(e.voices->voices().sounding()), std::memory_order_relaxed);
	e.playing.store(static_cast<uint32_t>(e.voices->playing()), std::memory_order_relaxed);
}

// Shell side, under `lock`: frees what the audio side has handed back.
void reclaim(engine& e) noexcept {
	if (e.voices == nullptr)
		return;
	player* p = nullptr;
	while (e.voices->retired().pop(p)) {
		free_player(p);
		--g_live;
	}
}

// Under `lock`.
void close_device(engine& e) noexcept {
	if (!e.device_open)
		return;
	ma_device_uninit(&e.device);
	e.device_open = false;
	// The callback has stopped: what is still queued or playing comes back.
	command c;
	while (e.queue.pop(c))
		if (c.what == command::kind::play) {
			free_player(c.song);
			--g_live;
		}
	e.voices->retire_all();
	reclaim(e);
	e.voices->~mixer();
	e.voices = nullptr;
	e.queue.reset();
	e.sounding.store(0, std::memory_order_relaxed);
	e.playing.store(0, std::memory_order_relaxed);
}

// ADR-0011: every thread lesh makes besides the main one blocks the signals the
// shell catches, so a signal is always delivered to the main thread. miniaudio
// and the idle helper start their threads inside the calls this guard wraps; a
// thread inherits its creator's mask, so the creator blocks, creates, restores.
// Everything but SIGKILL/SIGSTOP (unblockable) and the synchronous faults, which
// are delivered to the faulting thread whatever the mask says.
class thread_start_guard {
public:
	thread_start_guard() noexcept {
		sigset_t all;
		sigfillset(&all);
		for (const int s : {SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGTRAP, SIGABRT})
			sigdelset(&all, s);
		_active = ::pthread_sigmask(SIG_BLOCK, &all, &_old) == 0;
	}
	~thread_start_guard() {
		if (_active)
			(void)::pthread_sigmask(SIG_SETMASK, &_old, nullptr);
	}
	thread_start_guard(const thread_start_guard&) = delete;
	thread_start_guard& operator=(const thread_start_guard&) = delete;

private:
	sigset_t _old{};
	bool _active = false;
};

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
#if defined(__APPLE__)
	// The threads, dlopen and stdio miniaudio uses, resolved now rather than at
	// every exec (libc_shim.h). Before anything below can call one.
	if (!lesh_shim_load()) {
		give_up("libSystem's functions could not be resolved", MA_ERROR);
		return false;
	}
#endif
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
	const thread_start_guard mask;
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
	const thread_start_guard mask;
	if (const ma_result r = ma_device_init(&e.context, &config, &e.device); r != MA_SUCCESS) {
		give_up("the output device did not open", r);
		return false;
	}
	e.voices = ::new (e.mixer_bytes) mixer(e.device.sampleRate);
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
	reclaim(e);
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

// --- files and songs (#416 phase 2) -------------------------------------------

uint32_t play(std::string_view path, const char*& why, const char*& font_why) noexcept {
	why = nullptr;
	font_why = nullptr;
	if (!detect())
		return 0;
	// The SoundFont `load_soundfont` named, read on the first song that needs
	// it: here, on the shell's side and before the lock (a 30 MB file is ~20
	// ms). Tried once per path; a failure is reported once and songs play on
	// the synth.
	if (g_font != nullptr && !g_font->tried && needs_font(path)) {
		g_font->tried = true;
		++g_font_loads;
		g_font->font = load_font(g_font->path.view(), font_why);
	}
	engine& e = *g_engine;
	pthread_mutex_lock(&e.lock);
	reclaim(e);
	uint32_t handle = 0;
	player* p = nullptr;
	if (g_live >= kMaxLive) {
		why = "too many files playing (8)";
	} else if (open_device(e)) {
		// Read and built under the lock: the device's rate is the decoder's
		// and the SoundFont's, and the idle helper must not close it meanwhile.
		p = open_player(path, e.device.sampleRate, g_font != nullptr ? g_font->font : nullptr, why);
		if (p != nullptr) {
			p->handle = next_handle();
			command c;
			c.what = command::kind::play;
			c.song = p;
			e.idle_frames.store(0, std::memory_order_relaxed);
			if (e.queue.push(c)) {
				++g_live;
				handle = p->handle;
			} else {
				++g_dropped;
				why = "the sound queue is full";
			}
		}
	}
	pthread_mutex_unlock(&e.lock);
	if (handle == 0)
		free_player(p);
	return handle;
}

bool stop(uint32_t handle) noexcept {
	if (!detect())
		return false;
	if (g_engine != nullptr && !g_engine->device_open)
		return true;
	command c;
	c.what = command::kind::stop_one;
	c.handle = handle;
	return send(&c, 1);
}

bool load_soundfont(std::string_view path, const char*& why) noexcept {
	why = nullptr;
	if (foreign_process())
		return false;
	// A stat, no read: this is what init.lua calls, every start.
	struct ::stat st {};
	if (::stat(tl::nul_terminated{path}.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
		why = "cannot read the file";
		return false;
	}
	if (g_font == nullptr)
		g_font = tl::make<font_state>();
	if (g_font->font != nullptr) {
		// Songs playing keep their copies, which share the old samples until
		// they end. tsf counts the sharers in a plain int, and the idle helper
		// may close a copy, so the master is closed under the same lock.
		if (g_engine != nullptr)
			pthread_mutex_lock(&g_engine->lock);
		close_font(g_font->font);
		if (g_engine != nullptr)
			pthread_mutex_unlock(&g_engine->lock);
	}
	g_font->font = nullptr;
	g_font->tried = false;
	g_font->path = tl::small_string{path};
	return true;
}

std::string_view soundfont() noexcept {
	return g_font != nullptr ? g_font->path.view() : std::string_view{};
}

namespace {

void free_font() noexcept {
	if (g_font == nullptr)
		return;
	close_font(g_font->font);
	tl::destroy(g_font);
	g_font = nullptr;
}

} // namespace

void shutdown() noexcept {
	if (foreign_process())
		return;
	if (g_engine == nullptr) {
		free_font();  // named, never loaded: no engine to stop first
		return;
	}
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
	free_font();
}

statistics stats() noexcept {
	statistics s;
	s.touched = touched();
	s.unavailable = g_unavailable;
	s.opens = g_opens;
	s.font_loads = g_font_loads;
	s.closes = g_closes;
	s.dropped = g_dropped;
	s.live = g_live;
	if (g_engine != nullptr && !foreign_process()) {
		engine& e = *g_engine;
		pthread_mutex_lock(&e.lock);
		s.open = e.device_open;
		if (e.device_open) {
			reclaim(e);
			s.stolen = e.voices->voices().stolen();
			s.playing = e.playing.load(std::memory_order_relaxed);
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
	g_dropped = g_opens = g_closes = g_font_loads = 0;
}

void set_idle_seconds(double seconds) noexcept { g_idle_seconds = seconds; }

int callback_blocks(int signo) noexcept {
	g_probe_blocked.store(-1, std::memory_order_relaxed);
	g_probe_signo.store(signo, std::memory_order_relaxed);
	for (int i = 0; i < 500 && g_probe_blocked.load(std::memory_order_relaxed) < 0; ++i) {
		timespec ts{0, 10'000'000};
		::nanosleep(&ts, nullptr);
	}
	return g_probe_blocked.load(std::memory_order_relaxed);
}

} // namespace testing

} // namespace lesh::sound
