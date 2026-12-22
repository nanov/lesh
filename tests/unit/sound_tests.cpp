// lesh's sound (#416, phase 1): the note and tune parser, the SPSC queue, the
// synth rendered into a buffer, the engine on miniaudio's NULL device, the
// `sound` builtin, `-o sound` and `lesh.sound`.
//
// NOTHING HERE MAKES A SOUND. test_main.cpp selects the null backend before any
// case runs, and every engine case here selects it (or `none`) again, which
// also resets the engine so each case starts from nothing.

#include "lua/locations.h"
#include "lua/runtime.h"
#include "runtime/executor.h"
#include "runtime/shell_state.h"
#include "sound/engine.h"
#include "sound/mixer.h"
#include "sound/note.h"
#include "sound/queue.h"
#include "sound/song.h"
#include "sound/synth.h"
#include "syntax/parser.h"

#include "temp_path.h"
#include "leshtl_print.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <fstream>
#include <initializer_list>
#include <csignal>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <utility>

#include <pthread.h>
#include <unistd.h>
#include <vector>

namespace sound = lesh::sound;

namespace {

double rms(const std::vector<float>& s, std::size_t from, std::size_t to) {
	double sum = 0;
	for (std::size_t i = from; i < to; ++i)
		sum += static_cast<double>(s[i]) * s[i];
	return std::sqrt(sum / static_cast<double>(to - from));
}

std::size_t upward_crossings(const std::vector<float>& s, std::size_t from, std::size_t to) {
	std::size_t n = 0;
	for (std::size_t i = from + 1; i < to; ++i)
		n += s[i - 1] < 0 && s[i] >= 0 ? 1 : 0;
	return n;
}

// Mono frames from a synth.
std::vector<float> render(sound::synth& s, std::size_t frames) {
	std::vector<float> out(frames);
	s.render(out.data(), static_cast<uint32_t>(frames), 1);
	return out;
}

sound::command note_on(double hz, float seconds, uint32_t handle = 0, float velocity = 1.0f,
                       float delay = 0, sound::wave w = sound::wave::sine) {
	sound::command c;
	c.what = sound::command::kind::note_on;
	c.hz = static_cast<float>(hz);
	c.seconds = seconds;
	c.handle = handle;
	c.velocity = velocity;
	c.delay = delay;
	c.shape = w;
	return c;
}

template <typename F>
bool eventually(F&& done, int ms = 3000) {
	const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
	while (std::chrono::steady_clock::now() < until) {
		if (done())
			return true;
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	return done();
}

} // namespace

// --- the words -----------------------------------------------------------------

TEST(SoundNote, NamesMidiNumbersAndFrequencies) {
	EXPECT_NEAR(*sound::parse_note("A4"), 440.0, 1e-9);
	EXPECT_NEAR(*sound::parse_note("C4"), 261.6256, 1e-3);
	EXPECT_NEAR(*sound::parse_note("c4"), 261.6256, 1e-3);
	EXPECT_NEAR(*sound::parse_note("A#3"), *sound::parse_note("Bb3"), 1e-9);
	EXPECT_NEAR(*sound::parse_note("Bb2"), 116.5409, 1e-3);
	EXPECT_NEAR(*sound::parse_note("C5"), 2 * *sound::parse_note("C4"), 1e-9);
	EXPECT_NEAR(*sound::parse_note("Cb4"), *sound::parse_note("B3"), 1e-9);
	EXPECT_NEAR(*sound::parse_note("60"), *sound::parse_note("C4"), 1e-9);
	EXPECT_NEAR(*sound::parse_note("69"), 440.0, 1e-9);
	EXPECT_NEAR(*sound::parse_note("440hz"), 440.0, 1e-9);
	EXPECT_NEAR(*sound::parse_note("261.5Hz"), 261.5, 1e-9);
	EXPECT_NEAR(*sound::parse_note("C-1"), sound::midi_to_hz(0), 1e-9);
}

TEST(SoundNote, RefusesWhatIsNotANote) {
	for (const char* bad : {"", "H4", "C", "C#", "C10", "C-2", "128", "-1", "4C", "0hz", "hz",
	                        "C4x", "1e9hz", "A4 ", "7.5"})
		EXPECT_FALSE(sound::parse_note(bad).has_value()) << "'" << bad << "'";
}

TEST(SoundNote, WavesAndNumbers) {
	EXPECT_EQ(sound::parse_wave("sine"), sound::wave::sine);
	EXPECT_EQ(sound::parse_wave("Square"), sound::wave::square);
	EXPECT_EQ(sound::parse_wave("triangle"), sound::wave::triangle);
	EXPECT_EQ(sound::parse_wave("sawtooth"), sound::wave::saw);
	EXPECT_EQ(sound::parse_wave("noise"), sound::wave::noise);
	EXPECT_FALSE(sound::parse_wave("pulse").has_value());
	EXPECT_EQ(sound::parse_number("0.3"), 0.3);
	EXPECT_FALSE(sound::parse_number("0").has_value());
	EXPECT_FALSE(sound::parse_number("-1").has_value());
	EXPECT_FALSE(sound::parse_number("1s").has_value());
	EXPECT_EQ(sound::parse_level("0"), 0.0);
	EXPECT_EQ(sound::parse_level("1"), 1.0);
	EXPECT_FALSE(sound::parse_level("1.5").has_value());
}

TEST(SoundNote, Tunes) {
	sound::tune_step steps[8];
	const auto t = sound::parse_tune("  C4 E4:2\tr G4:0.5 -:1 ", steps);
	ASSERT_TRUE(t.ok);
	ASSERT_EQ(t.count, 5u);
	EXPECT_NEAR(steps[0].hz, *sound::parse_note("C4"), 1e-9);
	EXPECT_EQ(steps[1].beats, 2.0);
	EXPECT_EQ(steps[2].hz, 0.0);
	EXPECT_EQ(steps[3].beats, 0.5);
	EXPECT_EQ(steps[4].hz, 0.0);

	const auto bad = sound::parse_tune("C4 X9 E4", steps);
	EXPECT_FALSE(bad.ok);
	EXPECT_EQ(bad.bad, "X9");
	EXPECT_FALSE(sound::parse_tune("C4:0", steps).ok);
	EXPECT_FALSE(sound::parse_tune("   ", steps).ok);
	EXPECT_FALSE(sound::parse_tune("C4 C4 C4 C4 C4 C4 C4 C4 C4", steps).ok);
}

// --- the queue -----------------------------------------------------------------

TEST(SoundQueue, FirstInFirstOutAndAFullRingDrops) {
	sound::spsc_queue<int, 4> q;
	int out = 0;
	EXPECT_FALSE(q.pop(out));
	for (int i = 0; i < 4; ++i)
		EXPECT_TRUE(q.push(i));
	EXPECT_FALSE(q.push(99));
	EXPECT_EQ(q.size(), 4u);
	for (int round = 0; round < 10; ++round) {  // around the ring, many times
		ASSERT_TRUE(q.pop(out));
		EXPECT_EQ(out, round);
		EXPECT_TRUE(q.push(round + 4));
	}
}

TEST(SoundQueue, OneProducerOneConsumerSeeEveryValueInOrder) {
	auto q = std::make_unique<sound::spsc_queue<uint32_t, 64>>();
	constexpr uint32_t kCount = 200'000;
	std::thread consumer([&] {
		uint32_t expected = 0;
		uint32_t value = 0;
		while (expected < kCount)
			if (q->pop(value)) {
				ASSERT_EQ(value, expected);
				++expected;
			}
	});
	for (uint32_t i = 0; i < kCount;)
		if (q->push(i))
			++i;
	consumer.join();
	EXPECT_EQ(q->size(), 0u);
}

// --- the synth -----------------------------------------------------------------

TEST(SoundSynth, ASineIsAtItsPitchAndLoudness) {
	sound::synth s{48000};
	s.apply(note_on(440, 1.0f));
	const auto out = render(s, 48000 / 2);
	// 0.1 s past the attack: 44 cycles, at full velocity a quarter of full
	// scale, so an RMS of 0.25 / sqrt(2).
	EXPECT_NEAR(static_cast<double>(upward_crossings(out, 4800, 9600)), 44.0, 2.0);
	EXPECT_NEAR(rms(out, 4800, 9600), 0.25 / std::sqrt(2.0), 0.01);
	EXPECT_EQ(s.sounding(), 1u);
}

TEST(SoundSynth, TheEnvelopeStartsAndEndsWithoutAStep) {
	sound::synth s{48000};
	s.apply(note_on(1000, 0.05f));
	const auto out = render(s, 48000 / 5);
	// The first sample of the attack is near silence, not a jump to full.
	EXPECT_LT(std::fabs(out[0]), 0.01f);
	// 50 ms held, then 40 ms of release: silent and free by 100 ms.
	EXPECT_LT(rms(out, 4800, 9600), 1e-6);
	EXPECT_EQ(s.sounding(), 0u);
	EXPECT_TRUE(s.silent());
}

TEST(SoundSynth, VoicesMixAndVelocityScales) {
	sound::synth one{48000};
	one.apply(note_on(440, 1.0f, 0, 0.5f));
	const double half = rms(render(one, 9600), 4800, 9600);
	EXPECT_NEAR(half, 0.125 / std::sqrt(2.0), 0.005);

	sound::synth two{48000};
	two.apply(note_on(440, 1.0f));
	two.apply(note_on(660, 1.0f));
	const double chord = rms(render(two, 9600), 4800, 9600);
	// Two unrelated sines: their powers add.
	EXPECT_NEAR(chord, 0.25, 0.02);
	EXPECT_EQ(two.sounding(), 2u);
}

TEST(SoundSynth, NoteOffReleasesTheVoiceItNames) {
	sound::synth s{48000};
	s.apply(note_on(440, 0, 7));
	s.apply(note_on(550, 0, 8));
	(void)render(s, 4800);
	EXPECT_EQ(s.sounding(), 2u);
	sound::command off;
	off.what = sound::command::kind::note_off;
	off.handle = 7;
	s.apply(off);
	(void)render(s, 4800);
	EXPECT_EQ(s.sounding(), 1u);
	off.handle = 12345;  // ended or never was: nothing happens
	s.apply(off);
	(void)render(s, 480);
	EXPECT_EQ(s.sounding(), 1u);
}

TEST(SoundSynth, TheSeventeenthNoteTakesTheOldestVoice) {
	sound::synth s{48000};
	for (uint32_t i = 1; i <= 16; ++i) {
		s.apply(note_on(200 + i * 10, 0, i));
		(void)render(s, 16);
	}
	EXPECT_EQ(s.sounding(), 16u);
	s.apply(note_on(1000, 0, 17));
	(void)render(s, 16);
	EXPECT_EQ(s.sounding(), 16u);
	EXPECT_EQ(s.stolen(), 1u);
	// Handle 1 was the oldest and has gone: turning it off changes nothing.
	sound::command off;
	off.what = sound::command::kind::note_off;
	off.handle = 1;
	s.apply(off);
	(void)render(s, 4800);
	EXPECT_EQ(s.sounding(), 16u);
}

TEST(SoundSynth, AScheduledNoteStartsOnItsFrame) {
	sound::synth s{48000};
	s.apply(note_on(440, 0.2f, 0, 1.0f, 0.1f));
	const auto out = render(s, 9600);
	EXPECT_LT(rms(out, 0, 4800), 1e-9);
	EXPECT_GT(rms(out, 5100, 9600), 0.1);
}

TEST(SoundSynth, StopSilencesEverythingAndForgetsTheSchedule) {
	sound::synth s{48000};
	s.apply(note_on(440, 0));
	s.apply(note_on(880, 0.1f, 0, 1.0f, 0.05f));
	(void)render(s, 480);
	sound::command stop;
	stop.what = sound::command::kind::stop;
	s.apply(stop);
	const auto out = render(s, 9600);
	EXPECT_LT(rms(out, 480, 9600), 1e-9);
	EXPECT_TRUE(s.silent());
}

TEST(SoundSynth, EveryWaveSoundsAndStaysInRange) {
	for (const sound::wave w : {sound::wave::sine, sound::wave::square, sound::wave::triangle,
	                            sound::wave::saw, sound::wave::noise}) {
		sound::synth s{44100};
		for (int i = 0; i < 16; ++i)
			s.apply(note_on(100 + i * 37, 1.0f, 0, 1.0f, 0, w));
		std::vector<float> stereo(2 * 4410);
		s.render(stereo.data(), 4410, 2);
		double peak = 0;
		for (std::size_t i = 0; i < stereo.size(); i += 2) {
			EXPECT_EQ(stereo[i], stereo[i + 1]);
			peak = std::max(peak, static_cast<double>(std::fabs(stereo[i])));
		}
		EXPECT_GT(peak, 0.05) << sound::wave_name(w);
		EXPECT_LE(peak, 1.0) << sound::wave_name(w);
	}
}

// --- the engine, on the null device ------------------------------------------------

class SoundEngine : public ::testing::Test {
protected:
	void SetUp() override { sound::testing::select(sound::testing::backend::null); }
	void TearDown() override {
		sound::testing::set_idle_seconds(10);
		sound::testing::select(sound::testing::backend::null);
	}
};

TEST_F(SoundEngine, NothingIsTouchedBeforeTheFirstCall) {
	EXPECT_FALSE(sound::stats().touched);
	EXPECT_FALSE(sound::touched());
	EXPECT_EQ(sound::volume(), 1.0f);  // a number held here, no device
	EXPECT_FALSE(sound::stats().touched);
	EXPECT_TRUE(sound::supported());
	EXPECT_TRUE(sound::stats().touched);
	EXPECT_FALSE(sound::stats().open);  // detection opens nothing
}

TEST_F(SoundEngine, TheFirstNoteOpensTheDeviceAndTheCallbackPlaysIt) {
	EXPECT_TRUE(sound::note(440, 0.5, sound::wave::sine, 0.8f));
	EXPECT_TRUE(sound::stats().open);
	EXPECT_EQ(sound::stats().opens, 1u);
	EXPECT_GT(sound::stats().sample_rate, 0u);
	EXPECT_TRUE(eventually([] { return sound::stats().sounding == 1; }));
	EXPECT_TRUE(sound::stop());
	EXPECT_TRUE(eventually([] { return sound::stats().sounding == 0; }));
}

namespace {
std::atomic<int> g_usr2_main{0};
std::atomic<int> g_usr2_other{0};
pthread_t g_usr2_main_thread;
void on_usr2(int) {
	(pthread_equal(pthread_self(), g_usr2_main_thread) ? g_usr2_main : g_usr2_other)
	    .fetch_add(1, std::memory_order_relaxed);
}
} // namespace

// ADR-0011: the threads miniaudio and the idle helper start inherit a mask that
// blocks the signals the shell catches. A process-directed signal goes to any
// thread that does not block it, so with the device open (its callback thread
// and the helper running) every one of them must land on this thread.
TEST_F(SoundEngine, EveryThreadItStartsBlocksSignals) {
	g_usr2_main_thread = pthread_self();
	g_usr2_main = 0;
	g_usr2_other = 0;
	struct sigaction sa{};
	sa.sa_handler = on_usr2;
	sigemptyset(&sa.sa_mask);
	struct sigaction old{};
	ASSERT_EQ(::sigaction(SIGUSR2, &sa, &old), 0);
	sigset_t before;
	::pthread_sigmask(SIG_BLOCK, nullptr, &before);
	ASSERT_TRUE(sound::note(440, 0.5, sound::wave::sine, 0.8f));
	ASSERT_TRUE(sound::stats().open);
	sigset_t after;
	::pthread_sigmask(SIG_BLOCK, nullptr, &after);
	EXPECT_EQ(sigismember(&before, SIGINT), sigismember(&after, SIGINT));  // restored
	for (const int sig : {SIGINT, SIGCHLD, SIGWINCH, SIGTERM, SIGHUP, SIGUSR2})
		EXPECT_EQ(sound::testing::callback_blocks(sig), 1) << "signal " << sig;
	constexpr int kRaises = 200;
	for (int i = 0; i < kRaises; ++i) {
		::kill(::getpid(), SIGUSR2);
		if (i % 20 == 0)
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	EXPECT_TRUE(eventually([] { return g_usr2_main.load() + g_usr2_other.load() >= 1; }));
	::sigaction(SIGUSR2, &old, nullptr);
	EXPECT_EQ(g_usr2_other.load(), 0);
	EXPECT_GE(g_usr2_main.load(), 1);
	EXPECT_TRUE(sound::stop());
}

TEST_F(SoundEngine, HeldNotesHaveHandles) {
	const uint32_t a = sound::note_on(440, sound::wave::square, 0.5f);
	const uint32_t b = sound::note_on(660, sound::wave::saw, 0.5f);
	EXPECT_GE(a, 1u);
	EXPECT_NE(a, b);
	EXPECT_TRUE(eventually([] { return sound::stats().sounding == 2; }));
	EXPECT_TRUE(sound::note_off(a));
	EXPECT_TRUE(eventually([] { return sound::stats().sounding == 1; }));
	EXPECT_TRUE(sound::note_off(b));
	EXPECT_TRUE(sound::note_off(b));  // again: nothing to do, still true
	EXPECT_TRUE(eventually([] { return sound::stats().sounding == 0; }));
}

TEST_F(SoundEngine, ATuneIsScheduledOnTheAudioSide) {
	const sound::tune_step steps[] = {{440, 1}, {0, 1}, {550, 1}};
	EXPECT_TRUE(sound::tune(steps, 1200, sound::wave::triangle, 0.8f));  // 50 ms a beat
	EXPECT_TRUE(eventually([] { return sound::stats().sounding == 1; }));
	EXPECT_TRUE(eventually([] { return sound::stats().sounding == 0 && sound::stats().open; }));
}

TEST_F(SoundEngine, TheDeviceClosesWhenIdleAndOpensAgainOnDemand) {
	sound::testing::set_idle_seconds(0.2);
	EXPECT_TRUE(sound::note(440, 0.05, sound::wave::sine, 0.5f));
	EXPECT_TRUE(eventually([] { return !sound::stats().open; }));
	EXPECT_EQ(sound::stats().closes, 1u);
	EXPECT_TRUE(sound::note(440, 0.05, sound::wave::sine, 0.5f));
	EXPECT_TRUE(sound::stats().open);
	EXPECT_EQ(sound::stats().opens, 2u);
}

TEST_F(SoundEngine, TheVolumeIsKeptAcrossACloseAndChecked) {
	EXPECT_TRUE(sound::set_volume(0.25f));
	EXPECT_EQ(sound::volume(), 0.25f);
	EXPECT_TRUE(sound::set_volume(3.0f));  // clamped
	EXPECT_EQ(sound::volume(), 1.0f);
	EXPECT_FALSE(sound::stats().open);  // a volume opens nothing
}

TEST_F(SoundEngine, NoDeviceIsAStickyFalse) {
	sound::testing::select(sound::testing::backend::none);
	EXPECT_FALSE(sound::supported());
	EXPECT_TRUE(sound::stats().unavailable);
	EXPECT_FALSE(sound::note(440, 0.1, sound::wave::sine, 0.5f));
	EXPECT_EQ(sound::note_on(440, sound::wave::sine, 0.5f), 0u);
	EXPECT_FALSE(sound::note_off(1));
	EXPECT_FALSE(sound::stop());
	EXPECT_FALSE(sound::set_volume(0.5f));
	const sound::tune_step steps[] = {{440, 1}};
	EXPECT_FALSE(sound::tune(steps, 120, sound::wave::sine, 0.5f));
	EXPECT_FALSE(sound::supported());
	EXPECT_FALSE(sound::stats().open);
}

// --- the builtin and the option -------------------------------------------------

namespace {

class SoundShell : public SoundEngine {
protected:
	lesh::tl::buffer_pool pool{1024 * 64};
	lesh::runtime::shell_state state;
	lesh::testing::temp_path scratch;

	// Standard output, standard error and the status of `src`.
	int run(std::string_view src, std::string* out = nullptr, std::string* err = nullptr) {
		const std::string out_path = scratch.file("sound.out");
		const std::string err_path = scratch.file("sound.err");
		std::string wrapped{"{ "};
		wrapped.append(src);
		wrapped += "; } >" + out_path + " 2>" + err_path;
		lesh::runtime::tree_walking_executor ex{pool, state};
		const int status = ex.run(lesh::syntax::parse(pool, wrapped));
		const auto slurp = [](const std::string& path) {
			std::ifstream in{path};
			std::ostringstream text;
			text << in.rdbuf();
			return text.str();
		};
		if (out != nullptr)
			*out = slurp(out_path);
		if (err != nullptr)
			*err = slurp(err_path);
		return status;
	}
};

} // namespace

TEST_F(SoundShell, TheBuiltinsStatuses) {
	std::string out;
	std::string err;
	EXPECT_EQ(run("sound available"), 0);
	EXPECT_EQ(run("sound note C4"), 0);
	EXPECT_EQ(run("sound note A#3 0.2 square 0.5"), 0);
	EXPECT_EQ(run("sound tone 440 0.1"), 0);
	EXPECT_EQ(run("sound tune 'C4 E4:2 r G4' 240 triangle"), 0);
	EXPECT_EQ(run("sound on C4 saw", &out), 0);
	ASSERT_FALSE(out.empty());
	EXPECT_EQ(run("sound off " + out.substr(0, out.size() - 1)), 0);
	EXPECT_EQ(run("sound stop"), 0);
	EXPECT_EQ(run("sound volume 0.5"), 0);
	EXPECT_EQ(run("sound volume", &out), 0);
	EXPECT_EQ(out, "0.5\n");

	// Malformed calls: 2, and one line naming what was wrong.
	EXPECT_EQ(run("sound", nullptr, &err), 2);
	EXPECT_NE(err.find("usage"), std::string::npos);
	EXPECT_EQ(run("sound note H4", nullptr, &err), 2);
	EXPECT_NE(err.find("bad note: H4"), std::string::npos);
	EXPECT_EQ(run("sound note C4 0.2 pulse", nullptr, &err), 2);
	EXPECT_NE(err.find("bad wave: pulse"), std::string::npos);
	EXPECT_EQ(run("sound note C4 0.2 sine 2", nullptr, &err), 2);
	EXPECT_EQ(run("sound tune 'C4 Q2'", nullptr, &err), 2);
	EXPECT_NE(err.find("Q2"), std::string::npos);
	EXPECT_EQ(run("sound off x"), 2);
	EXPECT_EQ(run("sound volume 2"), 2);
	EXPECT_EQ(run("sound bogus"), 2);
}

TEST_F(SoundShell, TheOptionOffMakesEveryCallANoOp) {
	EXPECT_EQ(run("unsetopt sound"), 0);
	EXPECT_EQ(run("sound available"), 1);
	EXPECT_EQ(run("sound note C4"), 1);
	EXPECT_EQ(run("sound on C4"), 1);
	EXPECT_EQ(run("sound stop"), 1);
	EXPECT_EQ(run("[[ -o sound ]]"), 1);
	// A malformed call is still a malformed call.
	EXPECT_EQ(run("sound note H4 2>/dev/null"), 2);
	EXPECT_FALSE(sound::stats().touched);  // and the engine was never asked
	EXPECT_EQ(run("set -o sound && sound note C4"), 0);
	EXPECT_EQ(run("[[ -o sound ]]"), 0);
}

TEST_F(SoundShell, OnWhereThereIsNoDeviceIsRefusedAndStaysOff) {
	sound::testing::select(sound::testing::backend::none);
	std::string err;
	// Held on, read as off: the option reports support.
	EXPECT_TRUE(state.opts().sound);
	EXPECT_EQ(run("[[ -o sound ]]"), 1);
	EXPECT_EQ(run("sound available"), 1);
	EXPECT_FALSE(state.opts().sound);  // and now held off too
	EXPECT_EQ(run("setopt sound", nullptr, &err), 1);
	EXPECT_NE(err.find("sound: no audio device"), std::string::npos);
	EXPECT_FALSE(state.opts().sound);
	EXPECT_EQ(run("set -o sound", nullptr, &err), 0);
	EXPECT_NE(err.find("sound: no audio device"), std::string::npos);
	EXPECT_FALSE(state.opts().sound);
	EXPECT_EQ(run("unsetopt sound"), 0);  // off is always allowed
}

TEST_F(SoundShell, AScriptThatNeverPlaysTouchesNothing) {
	// Listing the options and turning `sound` off detect nothing; only a read
	// of it, a call, or turning it back on does.
	EXPECT_EQ(run("x=1; echo $x; set -o; set +o; setopt; setopt sound; unsetopt sound"), 0);
	EXPECT_FALSE(sound::stats().touched);
}

// --- lesh.sound -------------------------------------------------------------------

namespace {

class SoundLua : public SoundShell {
protected:
	lesh::runtime::tree_walking_executor executor{pool, state};

	bool lua(const std::string& code) {
		if (!_lua) {
			_lua = std::make_unique<lesh::lua::runtime>(
				state, executor,
				lesh::lua::locations{scratch.file("config/lesh"), scratch.file("cache/luac")});
			_lua->set_reporting(false);
		}
		return _lua->run_string(code, "t");
	}
	[[nodiscard]] std::string error() const { return _lua ? std::string{_lua->last_error().view()} : ""; }

private:
	std::unique_ptr<lesh::lua::runtime> _lua;
};

} // namespace

TEST_F(SoundLua, TheModuleIsBuiltOnFirstUseAndTheAliasIsTheSameTable) {
	ASSERT_TRUE(lua("assert(package.loaded['lesh.sound'] == nil)\n"
	                "assert(type(package.preload['lesh.sound']) == 'function')\n"
	                "local _ = lesh.opt.vi\n"
	                "assert(package.loaded['lesh.sound'] == nil)"))
		<< error();
	EXPECT_FALSE(sound::stats().touched);
	ASSERT_TRUE(lua("local s = require('lesh.sound')\n"
	                "assert(package.loaded['lesh.sound'] == s)\n"
	                "assert(lesh.sound == s)\n"
	                "for _, f in ipairs{'note', 'tone', 'tune', 'note_on', 'note_off', 'stop',\n"
	                "                   'volume', 'available'} do\n"
	                "  assert(type(s[f]) == 'function', f)\n"
	                "end"))
		<< error();
	EXPECT_FALSE(sound::stats().touched);  // requiring opens nothing either
}

TEST_F(SoundLua, TheAliasLoadsTheModuleToo) {
	ASSERT_TRUE(lua("local s = lesh.sound\n"
	                "assert(package.loaded['lesh.sound'] == s and require('lesh.sound') == s)"))
		<< error();
}

TEST_F(SoundLua, EveryCallAnswersTrueOnADevice) {
	ASSERT_TRUE(lua("local s = require('lesh.sound')\n"
	                "assert(s.available() == true)\n"
	                "assert(s.note{ 'C4', dur = 0.1, wave = 'sine', vel = 0.8 } == true)\n"
	                "assert(s.note('A#3', 0.1) == true)\n"
	                "assert(s.note(60) == true)\n"
	                "assert(s.tone(440, 0.1, 'square') == true)\n"
	                "assert(s.tune('C4 E4 G4 C5', { tempo = 240, wave = 'triangle' }) == true)\n"
	                "local v = s.note_on{ 'E4', wave = 'saw', vel = 0.5 }\n"
	                "assert(type(v) == 'number' and v >= 1)\n"
	                "assert(s.note_off(v) == true)\n"
	                "assert(s.volume(0.5) == true and s.volume() == 0.5)\n"
	                "assert(s.stop() == true)"))
		<< error();
	EXPECT_TRUE(sound::stats().open);
}

TEST_F(SoundLua, MalformedCallsRaiseAtTheCallersLine) {
	const auto raises = [&](const std::string& call, const std::string& message) {
		EXPECT_TRUE(lua("local ok, err = pcall(function() local s = require('lesh.sound')\n" + call +
		                "\nend)\n"
		                "assert(not ok)\n"
		                "assert(err:find('t:2:', 1, true), err)\n"
		                "assert(err:find([[" + message + "]], 1, true), err)"))
			<< call << ": " << error();
	};
	raises("s.note('H4')", "lesh.sound.note: bad note 'H4'");
	raises("s.note{ 'C4', duration = 1 }", "unknown field 'duration'");
	raises("s.note('C4', -1)", "dur must be above 0");
	raises("s.note('C4', 0.1, 'pulse')", "unknown wave 'pulse'");
	raises("s.note('C4', 0.1, 'sine', 2)", "vel must be from 0 to 1");
	raises("s.note(200)", "outside 0 to 127");
	raises("s.note({})", "expected a note");
	raises("s.tone('x')", "frequency must be a number");
	raises("s.tune('C4 Q2')", "bad note in tune: 'Q2'");
	raises("s.tune('C4', { speed = 2 })", "unknown option 'speed'");
	raises("s.note_off('x')", "expected the handle");
	raises("s.volume(2)", "from 0 to 1");
}

TEST_F(SoundLua, TheOptionOffAnswersFalseEverywhere) {
	ASSERT_TRUE(lua("lesh.opt.sound = false\n"
	                "local s = require('lesh.sound')\n"
	                "assert(lesh.opt.sound == false)\n"
	                "assert(s.available() == false)\n"
	                "assert(s.note('C4') == false)\n"
	                "assert(s.note_on('C4') == false)\n"
	                "assert(s.tune('C4 E4') == false)\n"
	                "assert(s.stop() == false)\n"
	                "lesh.opt.sound = true\n"
	                "assert(lesh.opt.sound == true and s.note('C4') == true)"))
		<< error();
}

TEST_F(SoundLua, NoDeviceReadsOffAndRefusesOnWithAWarning) {
	sound::testing::select(sound::testing::backend::none);
	ASSERT_TRUE(lua("assert(lesh.opt.sound == false)\n"
	                "assert(lesh.sound.note('C4') == false)\n"
	                "lesh.opt.sound = true\n"
	                "assert(lesh.opt.sound == false)"))
		<< error();
}

// --- phase 2: files, songs and SoundFonts ------------------------------------------
//
// Every fixture is made here: a MIDI file built byte by byte, a WAV of a
// generated sine, an .sf2 holding one generated sine sample, and ABC
// transcriptions of traditional public-domain melodies written for these
// tests. Nothing is read from outside the test's own scratch directory.

namespace {

void le16(std::string& s, unsigned v) {
	s += static_cast<char>(v & 0xff);
	s += static_cast<char>((v >> 8) & 0xff);
}
void le32(std::string& s, uint32_t v) {
	le16(s, v & 0xffff);
	le16(s, v >> 16);
}
void be16(std::string& s, unsigned v) {
	s += static_cast<char>((v >> 8) & 0xff);
	s += static_cast<char>(v & 0xff);
}
void be32(std::string& s, uint32_t v) {
	be16(s, v >> 16);
	be16(s, v & 0xffff);
}
std::string fixed(const char* text, std::size_t size) {
	std::string s{text};
	s.resize(size, '\0');
	return s;
}

void write_file(const std::string& path, const std::string& bytes) {
	std::ofstream out{path, std::ios::binary};
	out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

// --- a Standard MIDI File -------------------------------------------------------

// One track's events: each a delta in ticks and the message bytes.
struct track {
	std::string bytes;
	void event(uint32_t delta, std::initializer_list<int> message) {
		char buf[5];
		int n = 0;
		buf[n++] = static_cast<char>(delta & 0x7f);
		while ((delta >>= 7) != 0)
			buf[n++] = static_cast<char>(0x80 | (delta & 0x7f));
		while (n > 0)
			bytes += buf[--n];
		for (const int b : message)
			bytes += static_cast<char>(b);
	}
};

// 480 ticks to the quarter.
std::string midi_file(unsigned format, std::vector<track> tracks) {
	std::string s{"MThd"};
	be32(s, 6);
	be16(s, format);
	be16(s, static_cast<unsigned>(tracks.size()));
	be16(s, 480);
	for (track& t : tracks) {
		t.event(0, {0xff, 0x2f, 0x00});
		s += "MTrk";
		be32(s, static_cast<uint32_t>(t.bytes.size()));
		s += t.bytes;
	}
	return s;
}

// C major from middle C, a quarter each at 120 bpm: 500 ms a note.
std::string c_major_scale() {
	track t;
	t.event(0, {0xff, 0x51, 0x03, 0x07, 0xa1, 0x20});  // 500000 us a quarter
	for (const int key : {60, 62, 64, 65, 67, 69, 71, 72}) {
		t.event(0, {0x90, key, 100});
		t.event(480, {0x80, key, 0});
	}
	return midi_file(0, {t});
}

// --- a WAV and an .sf2, both of a generated sine ---------------------------------

std::string wav_file(double hz, double seconds, uint32_t rate = 44100) {
	const auto frames = static_cast<uint32_t>(seconds * rate);
	std::string data;
	for (uint32_t i = 0; i < frames; ++i)
		le16(data, static_cast<uint16_t>(static_cast<int16_t>(
			16000 * std::sin(2 * M_PI * hz * i / rate))));
	std::string s{"RIFF"};
	le32(s, static_cast<uint32_t>(36 + data.size()));
	s += "WAVEfmt ";
	le32(s, 16);
	le16(s, 1);  // PCM
	le16(s, 1);  // mono
	le32(s, rate);
	le32(s, rate * 2);
	le16(s, 2);
	le16(s, 16);
	s += "data";
	le32(s, static_cast<uint32_t>(data.size()));
	return s + data;
}

std::string riff_chunk(const char* id, const std::string& body) {
	std::string s{id, 4};
	le32(s, static_cast<uint32_t>(body.size()));
	s += body;
	if (body.size() % 2 != 0)
		s += '\0';
	return s;
}

// A SoundFont of one sample - ten periods of a 440 Hz sine at 44 kHz, looped -
// and two instruments over it: "plain", keyed as recorded (A4 sounds 440 Hz),
// and "high", whose root key is A3 so that A4 sounds 880 Hz. Presets: 0 in
// bank 0 is plain, 1 in bank 0 is high, and 0 in bank 128 (the drums) is high.
std::string sf2_file() {
	std::string ifil;
	le16(ifil, 2);
	le16(ifil, 1);
	const std::string info = riff_chunk("ifil", ifil) +
	                         riff_chunk("isng", fixed("EMU8000", 8)) +
	                         riff_chunk("INAM", fixed("lesh test", 10));
	std::string smpl;
	for (int i = 0; i < 1000; ++i)
		le16(smpl, static_cast<uint16_t>(static_cast<int16_t>(16000 * std::sin(2 * M_PI * i / 100))));
	for (int i = 0; i < 46; ++i)
		le16(smpl, 0);

	std::string phdr;
	const auto preset = [&](const char* name, unsigned number, unsigned bank, unsigned bag) {
		phdr += fixed(name, 20);
		le16(phdr, number);
		le16(phdr, bank);
		le16(phdr, bag);
		le32(phdr, 0);
		le32(phdr, 0);
		le32(phdr, 0);
	};
	preset("plain", 0, 0, 0);
	preset("high", 1, 0, 1);
	preset("kit", 0, 128, 2);
	preset("EOP", 0, 0, 3);
	std::string pbag;
	for (unsigned i = 0; i < 4; ++i) {
		le16(pbag, i);  // one generator a zone
		le16(pbag, 0);
	}
	const std::string pmod(10, '\0');
	std::string pgen;
	for (const unsigned instrument : {0u, 1u, 1u}) {
		le16(pgen, 41);  // instrument
		le16(pgen, instrument);
	}
	le32(pgen, 0);
	std::string inst = fixed("plain", 20);
	le16(inst, 0);
	inst += fixed("high", 20);
	le16(inst, 1);
	inst += fixed("EOI", 20);
	le16(inst, 2);
	std::string ibag;
	for (const unsigned gen : {0u, 2u, 5u}) {
		le16(ibag, gen);
		le16(ibag, 0);
	}
	const std::string imod(10, '\0');
	std::string igen;
	for (const auto& [oper, amount] : std::vector<std::pair<unsigned, unsigned>>{
	         {54, 1}, {53, 0},            // plain: looped, sample 0
	         {58, 57}, {54, 1}, {53, 0},  // high: root key A3, looped, sample 0
	         {0, 0}}) {
		le16(igen, oper);
		le16(igen, amount);
	}
	std::string shdr = fixed("sine", 20);
	le32(shdr, 0);
	le32(shdr, 1000);
	le32(shdr, 0);
	le32(shdr, 1000);
	le32(shdr, 44000);
	shdr += static_cast<char>(69);  // A4
	shdr += '\0';
	le16(shdr, 0);
	le16(shdr, 1);  // mono
	shdr += fixed("EOS", 46);

	const std::string pdta = riff_chunk("phdr", phdr) + riff_chunk("pbag", pbag) +
	                         riff_chunk("pmod", pmod) + riff_chunk("pgen", pgen) +
	                         riff_chunk("inst", inst) + riff_chunk("ibag", ibag) +
	                         riff_chunk("imod", imod) + riff_chunk("igen", igen) +
	                         riff_chunk("shdr", shdr);
	const std::string body = std::string{"sfbk"} + riff_chunk("LIST", "INFO" + info) +
	                         riff_chunk("LIST", "sdta" + riff_chunk("smpl", smpl)) +
	                         riff_chunk("LIST", "pdta" + pdta);
	return riff_chunk("RIFF", body);
}

// --- ABC: traditional melodies, transcribed for these tests -----------------------

constexpr const char* kTwinkle =
	"X:1\n"
	"T:Twinkle, Twinkle, Little Star (traditional)\n"
	"M:4/4\n"
	"L:1/4\n"
	"Q:1/4=120\n"
	"K:C\n"
	"CCGG|AAG2|FFEE|DDC2|]\n";

// Beethoven's Ode to Joy, the first phrase, in G: every F is sharp.
constexpr const char* kOdeToJoy =
	"X:2\n"
	"T:Ode to Joy (Beethoven, 1824)\n"
	"M:4/4\n"
	"L:1/4\n"
	"K:G\n"
	"BBcd|dcBA|GGAB|B>AA2|]\n";

struct onset {
	uint32_t ms;
	int key;
	bool operator==(const onset&) const = default;
};

std::vector<onset> onsets(const sound::song_events& events, int channel = -1) {
	std::vector<onset> out;
	for (const sound::song_event& e : events)
		if (e.what == sound::song_event::kind::note_on && (channel < 0 || e.channel == channel))
			out.push_back({e.ms, e.a});
	return out;
}

std::vector<int> keys(const std::vector<onset>& list) {
	std::vector<int> out;
	for (const onset& o : list)
		out.push_back(o.key);
	return out;
}

std::vector<uint32_t> times(const std::vector<onset>& list) {
	std::vector<uint32_t> out;
	for (const onset& o : list)
		out.push_back(o.ms);
	return out;
}

std::vector<onset> abc(std::string_view text) {
	sound::song_events events;
	const char* why = nullptr;
	EXPECT_TRUE(sound::parse_abc(text, events, why)) << (why ? why : "");
	return onsets(events);
}

std::vector<onset> tune_of(std::string_view body, std::string_view header = "L:1/8\n") {
	std::string text{"X:1\n"};
	text += header;
	text += "K:C\n";
	text += body;
	text += "\n";
	return abc(text);
}

} // namespace

TEST(SoundAbc, TwinkleTwinkle) {
	const auto notes = abc(kTwinkle);
	EXPECT_EQ(keys(notes), (std::vector<int>{60, 60, 67, 67, 69, 69, 67, 65, 65, 64, 64, 62, 62, 60}));
	EXPECT_EQ(times(notes), (std::vector<uint32_t>{0, 500, 1000, 1500, 2000, 2500, 3000, 4000, 4500,
	                                               5000, 5500, 6000, 6500, 7000}));
}

TEST(SoundAbc, OdeToJoyKeepsItsKeySignatureAndBrokenRhythm) {
	const auto notes = abc(kOdeToJoy);
	EXPECT_EQ(keys(notes), (std::vector<int>{71, 71, 72, 74, 74, 72, 71, 69, 67, 67, 69, 71, 71,
	                                         69, 69}));
	// No Q: a quarter at 120. `B>A` is a dotted quarter and an eighth.
	const auto t = times(notes);
	ASSERT_EQ(t.size(), 15u);
	EXPECT_EQ(t[12], 6000u);
	EXPECT_EQ(t[13], 6750u);
	EXPECT_EQ(t[14], 7000u);
}

TEST(SoundAbc, KeySignaturesAndBarAccidentals) {
	EXPECT_EQ(keys(abc("X:1\nK:G\nF|\n")), (std::vector<int>{66}));
	EXPECT_EQ(keys(abc("X:1\nK:F\nB|\n")), (std::vector<int>{70}));
	EXPECT_EQ(keys(abc("X:1\nK:Dm\nB|\n")), (std::vector<int>{70}));
	EXPECT_EQ(keys(abc("X:1\nK:Ador\nF|\n")), (std::vector<int>{66}));
	EXPECT_EQ(keys(abc("X:1\nK:Bb\nE|\n")), (std::vector<int>{63}));
	// An accidental holds to the bar line; `=` restores the natural.
	EXPECT_EQ(keys(tune_of("^F F|F _B =B")), (std::vector<int>{66, 66, 65, 70, 71}));
	EXPECT_EQ(keys(tune_of("^^C __E")), (std::vector<int>{62, 62}));
}

TEST(SoundAbc, OctavesLengthsRestsAndTies) {
	EXPECT_EQ(keys(tune_of("C, C c c' C,,")), (std::vector<int>{48, 60, 72, 84, 36}));
	// L:1/8 at the default quarter = 120: an eighth is 250 ms.
	EXPECT_EQ(times(tune_of("C2 C/ C3/2 C// C")), (std::vector<uint32_t>{0, 500, 625, 1000, 1063}));
	EXPECT_EQ(times(tune_of("C z C x2 C")), (std::vector<uint32_t>{0, 500, 1250}));
	EXPECT_EQ(times(tune_of("C Z D")), (std::vector<uint32_t>{0, 2250}));
	// A tie joins two notes of one pitch into one.
	sound::song_events events;
	const char* why = nullptr;
	ASSERT_TRUE(sound::parse_abc("X:1\nL:1/4\nK:C\nC2-C2 D\n", events, why));
	ASSERT_EQ(events.size(), 4u);
	EXPECT_EQ(events[0].ms, 0u);
	EXPECT_EQ(events[1].what, sound::song_event::kind::note_off);
	EXPECT_GT(events[1].ms, 1900u);
	EXPECT_EQ(events[2].ms, 2000u);
}

TEST(SoundAbc, ChordsTupletsAndTempo) {
	const auto chord = tune_of("[CEG]2 C");
	EXPECT_EQ(keys(chord), (std::vector<int>{60, 64, 67, 60}));
	EXPECT_EQ(times(chord), (std::vector<uint32_t>{0, 0, 0, 500}));
	EXPECT_EQ(times(tune_of("(3CDE F")), (std::vector<uint32_t>{0, 167, 333, 500}));
	EXPECT_EQ(times(tune_of("C D", "L:1/4\nQ:1/4=60\n")), (std::vector<uint32_t>{0, 1000}));
	EXPECT_EQ(times(tune_of("C [Q:1/4=240] D E", "L:1/4\n")), (std::vector<uint32_t>{0, 500, 750}));
}

TEST(SoundAbc, RepeatsAndEndings) {
	EXPECT_EQ(keys(tune_of("|: C D :| E")), (std::vector<int>{60, 62, 60, 62, 64}));
	EXPECT_EQ(keys(tune_of("C |: D :: E :| F")), (std::vector<int>{60, 62, 62, 64, 64, 65}));
	EXPECT_EQ(keys(tune_of("|: C |1 D :|2 E |]")), (std::vector<int>{60, 62, 60, 64}));
	EXPECT_EQ(keys(tune_of("|: C [1 D :| [2 E |]")), (std::vector<int>{60, 62, 60, 64}));
}

TEST(SoundAbc, WhatIsSkipped) {
	EXPECT_EQ(keys(tune_of("\"Am\"C !trill!D {g}E ~F (GA) .B % a comment C\nw: la la\n")),
	          (std::vector<int>{60, 62, 64, 65, 67, 69, 71}));
	EXPECT_EQ(keys(abc("some text before the tune\n\nX:1\nK:C\nC\n\nX:2\nK:C\nD\n")),
	          (std::vector<int>{60}));  // the first tune only
}

TEST(SoundAbc, NotATuneIsRefused) {
	sound::song_events events;
	const char* why = nullptr;
	EXPECT_FALSE(sound::parse_abc("hello, world\n", events, why));
	EXPECT_NE(why, nullptr);
	why = nullptr;
	EXPECT_FALSE(sound::parse_abc("X:1\nT:Silence\nK:C\n", events, why));
	EXPECT_NE(why, nullptr);
}

TEST(SoundMidi, AScaleBuiltInTheTest) {
	const std::string bytes = c_major_scale();
	sound::song_events events;
	const char* why = nullptr;
	ASSERT_TRUE(sound::parse_midi(bytes.data(), bytes.size(), events, why)) << why;
	const auto notes = onsets(events);
	EXPECT_EQ(keys(notes), (std::vector<int>{60, 62, 64, 65, 67, 69, 71, 72}));
	EXPECT_EQ(times(notes), (std::vector<uint32_t>{0, 500, 1000, 1500, 2000, 2500, 3000, 3500}));
	EXPECT_EQ(events.back().what, sound::song_event::kind::note_off);
	EXPECT_EQ(events.back().ms, 4000u);
}

TEST(SoundMidi, TypeOneMergesTracksWithProgramsAndDrums) {
	track tempo;
	tempo.event(0, {0xff, 0x51, 0x03, 0x0f, 0x42, 0x40});  // 1000000 us a quarter: 60 bpm
	track melody;
	melody.event(0, {0xc0, 5});
	melody.event(480, {0x90, 64, 90});
	melody.event(480, {0x90, 64, 0});  // a zero velocity is a note off
	track drums;
	drums.event(0, {0x99, 36, 120});
	drums.event(240, {0x89, 36, 0});
	const std::string bytes = midi_file(1, {tempo, melody, drums});
	sound::song_events events;
	const char* why = nullptr;
	ASSERT_TRUE(sound::parse_midi(bytes.data(), bytes.size(), events, why)) << why;
	EXPECT_EQ(onsets(events, 0), (std::vector<onset>{{1000, 64}}));
	EXPECT_EQ(onsets(events, 9), (std::vector<onset>{{0, 36}}));
	bool program = false;
	for (const sound::song_event& e : events)
		program = program || (e.what == sound::song_event::kind::program && e.channel == 0 && e.a == 5);
	EXPECT_TRUE(program);
}

TEST(SoundMidi, NotMidiIsRefused) {
	sound::song_events events;
	const char* why = nullptr;
	const std::string junk = "MThd but not really a MIDI file at all";
	EXPECT_FALSE(sound::parse_midi(junk.data(), junk.size(), events, why));
	EXPECT_NE(why, nullptr);
}

// --- the mixer, driven directly: what the callback would hear ---------------------

namespace {

class SoundMixer : public ::testing::Test {
protected:
	static constexpr uint32_t kRate = 44100;
	lesh::testing::temp_path scratch;
	sound::mixer mix{kRate};

	std::string file(const std::string& name, const std::string& bytes) {
		const std::string path = scratch.file(name);
		write_file(path, bytes);
		return path;
	}

	// Left-channel frames.
	std::vector<float> left(std::size_t frames) {
		std::vector<float> stereo(2 * frames);
		mix.render(stereo.data(), static_cast<uint32_t>(frames), 2);
		std::vector<float> out(frames);
		for (std::size_t i = 0; i < frames; ++i)
			out[i] = stereo[2 * i];
		return out;
	}

	uint32_t play(sound::player* p, uint32_t handle = 7) {
		p->handle = handle;
		sound::command c;
		c.what = sound::command::kind::play;
		c.song = p;
		mix.apply(c);
		return handle;
	}

	// Frees what the mixer handed back; how many.
	int reclaim() {
		int n = 0;
		sound::player* p = nullptr;
		while (mix.retired().pop(p)) {
			sound::free_player(p);
			++n;
		}
		return n;
	}

	void TearDown() override {
		mix.retire_all();
		reclaim();
	}
};

// The pitch heard after the first 20 ms (a chunk's start and the attack).
double hz_of(const std::vector<float>& s) {
	const std::size_t from = 882;
	return static_cast<double>(upward_crossings(s, from, s.size())) * 44100.0 /
	       static_cast<double>(s.size() - from);
}

} // namespace

TEST_F(SoundMixer, AnAbcSongPlaysOnTheSynthAndIsHandedBack) {
	const char* why = nullptr;
	sound::player* p = sound::open_player(
		file("a.abc", "X:1\nL:1/4\nQ:1/4=300\nK:C\nA\n"), kRate, nullptr, why);
	ASSERT_NE(p, nullptr) << why;
	play(p);
	EXPECT_EQ(mix.playing(), 1u);
	const auto heard = left(kRate / 10);  // 100 ms of a 200 ms A4
	EXPECT_NEAR(hz_of(heard), 440, 15);
	EXPECT_GT(rms(heard, 0, heard.size()), 0.01);
	(void)left(kRate / 2);
	EXPECT_EQ(mix.playing(), 0u);
	EXPECT_EQ(reclaim(), 1);
}

TEST_F(SoundMixer, AWavDecodesAtTheMixersRate) {
	const char* why = nullptr;
	sound::player* p = sound::open_player(file("tone.WAV", wav_file(330, 0.25, 22050)), kRate,
	                                      nullptr, why);
	ASSERT_NE(p, nullptr) << why;
	play(p);
	const auto heard = left(kRate / 5);
	EXPECT_NEAR(hz_of(heard), 330, 15);
	(void)left(kRate / 5);
	EXPECT_EQ(mix.playing(), 0u);
	EXPECT_EQ(reclaim(), 1);
}

TEST_F(SoundMixer, StopOneStopsOnlyThatPlayer) {
	const char* why = nullptr;
	const std::string path = file("long.mid", c_major_scale());
	play(sound::open_player(path, kRate, nullptr, why), 1);
	play(sound::open_player(path, kRate, nullptr, why), 2);
	(void)left(1024);
	EXPECT_EQ(mix.playing(), 2u);
	sound::command c;
	c.what = sound::command::kind::stop_one;
	c.handle = 1;
	mix.apply(c);
	EXPECT_EQ(mix.playing(), 1u);
	EXPECT_EQ(reclaim(), 1);
	c.what = sound::command::kind::stop;
	mix.apply(c);
	EXPECT_EQ(mix.playing(), 0u);
	EXPECT_EQ(reclaim(), 1);
}

TEST_F(SoundMixer, UnplayableFilesSayWhy) {
	const char* why = nullptr;
	EXPECT_EQ(sound::open_player(file("x.txt", "hello"), kRate, nullptr, why), nullptr);
	EXPECT_NE(std::string{why}.find("unsupported"), std::string::npos);
	EXPECT_EQ(sound::open_player(scratch.file("missing.mid"), kRate, nullptr, why), nullptr);
	EXPECT_NE(std::string{why}.find("cannot read"), std::string::npos);
	EXPECT_EQ(sound::open_player(file("x.wav", "RIFF nonsense"), kRate, nullptr, why), nullptr);
	EXPECT_NE(std::string{why}.find("cannot decode"), std::string::npos);
	EXPECT_EQ(sound::open_player(file("x.abc", "no tune here"), kRate, nullptr, why), nullptr);
	EXPECT_NE(why, nullptr);
}

TEST_F(SoundMixer, ASoundFontPlaysProgramsAndDrums) {
	const char* why = nullptr;
	tsf* const font = sound::load_font(file("sine.sf2", sf2_file()), why);
	ASSERT_NE(font, nullptr) << why;

	const auto pitch_of = [&](track t) {
		const char* reason = nullptr;
		sound::player* p = sound::open_player(file("one.mid", midi_file(0, {t})), kRate, font, reason);
		EXPECT_NE(p, nullptr) << reason;
		if (p == nullptr)
			return 0.0;
		play(p);
		const auto heard = left(kRate / 5);
		mix.retire_all();
		reclaim();
		return hz_of(heard);
	};
	track plain;  // channel 0, program 0: the sample as recorded
	plain.event(0, {0x90, 69, 100});
	plain.event(960, {0x80, 69, 0});
	EXPECT_NEAR(pitch_of(plain), 440, 15);
	track program;  // program 1 on channel 0: the octave-up instrument
	program.event(0, {0xc0, 1});
	program.event(0, {0x90, 69, 100});
	program.event(960, {0x80, 69, 0});
	EXPECT_NEAR(pitch_of(program), 880, 25);
	track drums;  // channel 10: bank 128's kit
	drums.event(0, {0x99, 69, 100});
	drums.event(960, {0x89, 69, 0});
	EXPECT_NEAR(pitch_of(drums), 880, 25);
	sound::close_font(font);
}

TEST_F(SoundMixer, ASongThroughASoundFontEndsWhenItsVoicesDo) {
	const char* why = nullptr;
	tsf* const font = sound::load_font(file("sine.sf2", sf2_file()), why);
	ASSERT_NE(font, nullptr) << why;
	sound::player* p = sound::open_player(file("short.abc", "X:1\nL:1/8\nQ:1/4=600\nK:C\nCDE\n"),
	                                      kRate, font, why);
	ASSERT_NE(p, nullptr) << why;
	play(p);
	const auto heard = left(kRate / 20);
	EXPECT_GT(rms(heard, 0, heard.size()), 0.01);
	(void)left(kRate);
	EXPECT_EQ(mix.playing(), 0u);
	EXPECT_EQ(reclaim(), 1);
	sound::close_font(font);  // after its copy: the samples outlive neither
}

TEST_F(SoundMixer, NotASoundFontIsRefused) {
	const char* why = nullptr;
	EXPECT_EQ(sound::load_font(file("junk.sf2", "RIFF....sfbk"), why), nullptr);
	EXPECT_NE(why, nullptr);
	EXPECT_EQ(sound::load_font(scratch.file("missing.sf2"), why), nullptr);
	EXPECT_NE(std::string{why}.find("cannot read"), std::string::npos);
}

// --- the engine on the null device -------------------------------------------------

namespace {

class SoundPlay : public SoundEngine {
protected:
	lesh::testing::temp_path scratch;
	std::string file(const std::string& name, const std::string& bytes) {
		const std::string path = scratch.file(name);
		write_file(path, bytes);
		return path;
	}
	// `play` without the SoundFont's answer, for the cases that have none.
	static uint32_t play_file(const std::string& path, const char*& why) {
		const char* font_why = nullptr;
		return sound::play(path, why, font_why);
	}
};

} // namespace

TEST_F(SoundPlay, AFilePlaysToItsEnd) {
	const char* why = nullptr;
	const uint32_t h = play_file(file("t.abc", "X:1\nL:1/4\nQ:1/4=600\nK:C\nCDEF\n"), why);
	ASSERT_GE(h, 1u) << (why ? why : "");
	EXPECT_TRUE(eventually([] { return sound::stats().playing == 1; }));
	EXPECT_TRUE(eventually([] { return sound::stats().playing == 0; }));
}

TEST_F(SoundPlay, EightAtOnceAndStopFreesThem) {
	const std::string path = file("long.mid", c_major_scale());
	const char* why = nullptr;
	std::vector<uint32_t> handles;
	for (int i = 0; i < 8; ++i)
		handles.push_back(play_file(path, why));
	for (const uint32_t h : handles)
		EXPECT_GE(h, 1u);
	EXPECT_EQ(play_file(path, why), 0u);
	ASSERT_NE(why, nullptr);
	EXPECT_NE(std::string{why}.find("too many"), std::string::npos);
	// All eight on the audio side first: a callback that ran between two of
	// the plays above has already reported seven.
	EXPECT_TRUE(eventually([] { return sound::stats().playing == 8; }));
	EXPECT_TRUE(sound::stop(handles[0]));
	EXPECT_TRUE(eventually([] { return sound::stats().playing == 7; }));
	EXPECT_EQ(sound::stats().live, 7u);
	EXPECT_GE(play_file(path, why), 1u) << (why ? why : "");  // the stopped one's place
	EXPECT_TRUE(sound::stop());
	EXPECT_TRUE(eventually([] { return sound::stats().playing == 0; }));
	EXPECT_GE(play_file(path, why), 1u);
}

TEST_F(SoundPlay, NamingASoundFontReadsNothingUntilASongNeedsIt) {
	const char* why = nullptr;
	const char* font_why = nullptr;
	EXPECT_TRUE(sound::soundfont().empty());
	// A file that is not a SoundFont yet: had naming it read it, it would
	// have been refused here.
	const std::string path = file("sine.sf2", "not yet");
	ASSERT_TRUE(sound::load_soundfont(path, why)) << why;
	EXPECT_EQ(sound::soundfont(), path);
	EXPECT_FALSE(sound::stats().touched);  // not even detection
	EXPECT_EQ(sound::stats().font_loads, 0u);
	write_file(path, sf2_file());
	// An audio file needs no SoundFont.
	EXPECT_GE(sound::play(file("t.wav", wav_file(440, 0.05)), why, font_why), 1u);
	EXPECT_EQ(sound::stats().font_loads, 0u);
	// The first song reads it, and finds a SoundFont there now.
	EXPECT_GE(sound::play(file("t.mid", c_major_scale()), why, font_why), 1u) << why;
	EXPECT_EQ(font_why, nullptr);
	EXPECT_EQ(sound::stats().font_loads, 1u);
	EXPECT_GE(sound::play(file("t.abc", kTwinkle), why, font_why), 1u);
	EXPECT_EQ(sound::stats().font_loads, 1u);  // loaded once, kept
	ASSERT_TRUE(sound::load_soundfont(path, why));  // replaced under songs playing
	EXPECT_EQ(sound::stats().font_loads, 1u);
	EXPECT_TRUE(sound::stop());
	EXPECT_TRUE(eventually([] { return sound::stats().playing == 0; }));
}

TEST_F(SoundPlay, AFontThatWillNotLoadWarnsOnceAndSongsPlayOnTheSynth) {
	const char* why = nullptr;
	const char* font_why = nullptr;
	const std::string path = file("junk.sf2", "nope");
	ASSERT_TRUE(sound::load_soundfont(path, why));
	EXPECT_GE(sound::play(file("t.mid", c_major_scale()), why, font_why), 1u);
	ASSERT_NE(font_why, nullptr);
	EXPECT_NE(std::string{font_why}.find("not a SoundFont"), std::string::npos);
	EXPECT_GE(sound::play(file("u.mid", c_major_scale()), why, font_why), 1u);
	EXPECT_EQ(font_why, nullptr);  // once
	EXPECT_EQ(sound::stats().font_loads, 1u);
	EXPECT_EQ(sound::soundfont(), path);  // still the one named
	EXPECT_TRUE(sound::stop());
}

TEST_F(SoundPlay, NoSuchSoundFontIsRefusedAtOnce) {
	const char* why = nullptr;
	EXPECT_FALSE(sound::load_soundfont(scratch.file("missing.sf2"), why));
	ASSERT_NE(why, nullptr);
	EXPECT_NE(std::string{why}.find("cannot read"), std::string::npos);
	EXPECT_FALSE(sound::load_soundfont(scratch.dir(), why));  // a directory
	EXPECT_TRUE(sound::soundfont().empty());
}

TEST_F(SoundPlay, NoDeviceIsSilent) {
	sound::testing::select(sound::testing::backend::none);
	const char* why = "unset";
	EXPECT_EQ(play_file(file("t.abc", kTwinkle), why), 0u);
	EXPECT_EQ(why, nullptr);
	// Naming a SoundFont needs no device: it is a path and a stat.
	EXPECT_TRUE(sound::load_soundfont(file("sine.sf2", sf2_file()), why));
	EXPECT_FALSE(sound::stop(1));
}

TEST_F(SoundShell, PlayStopAndFont) {
	const std::string song = scratch.file("twinkle.abc");
	write_file(song, kTwinkle);
	const std::string font = scratch.file("sine.sf2");
	write_file(font, sf2_file());
	std::string out;
	std::string err;
	EXPECT_EQ(run("sound font", &out), 1);  // none loaded
	EXPECT_EQ(run("sound font " + font), 0);
	EXPECT_EQ(run("sound font", &out), 0);
	EXPECT_EQ(out, font + "\n");
	EXPECT_EQ(run("sound play " + song, &out), 0);
	ASSERT_FALSE(out.empty());
	EXPECT_EQ(run("sound stop " + out.substr(0, out.size() - 1)), 0);
	EXPECT_EQ(run("sound play " + scratch.file("x.ogg"), nullptr, &err), 2);
	EXPECT_NE(err.find("unsupported file type"), std::string::npos);
	// Named, not read: the next song finds it is not a SoundFont, warns and
	// plays on the synth.
	EXPECT_EQ(run("sound font " + song), 0);
	EXPECT_EQ(run("sound play " + song, nullptr, &err), 0);
	EXPECT_NE(err.find("not a SoundFont"), std::string::npos);
	EXPECT_EQ(run("sound font " + scratch.file("missing.sf2"), nullptr, &err), 2);
	EXPECT_NE(err.find("cannot read"), std::string::npos);
	EXPECT_EQ(run("sound play"), 2);
	EXPECT_EQ(run("sound stop x"), 2);
	EXPECT_EQ(run("unsetopt sound; sound play " + song), 1);
}

TEST_F(SoundLua, PlayStopAndSoundfont) {
	const std::string song = scratch.file("ode.abc");
	write_file(song, kOdeToJoy);
	const std::string font = scratch.file("sine.sf2");
	write_file(font, sf2_file());
	const std::string junk = scratch.file("junk.sf2");
	write_file(junk, "nope");
	ASSERT_TRUE(lua("local s = require('lesh.sound')\n"
	                "assert(s.soundfont() == nil)\n"
	                "assert(s.soundfont('" + font + "') == true)\n"
	                "assert(s.soundfont() == '" + font + "')\n"
	                "assert(s.soundfont('" + junk + "') == true)\n"
	                "assert(s.soundfont('" + scratch.file("missing.sf2") + "') == false)\n"
	                "assert(s.soundfont() == '" + junk + "')\n"
	                "local h = s.play('" + song + "')\n"
	                "assert(type(h) == 'number' and h >= 1, tostring(h))\n"
	                "assert(s.stop(h) == true)\n"
	                "local none, why = s.play('" + scratch.file("x.ogg") + "')\n"
	                "assert(none == nil and why:find('unsupported'), why)\n"
	                "assert(s.stop() == true)\n"
	                "lesh.opt.sound = false\n"
	                "assert(s.play('" + song + "') == false)"))
		<< error();
	ASSERT_TRUE(lua("local ok, err = pcall(lesh.sound.play, 42)\n"
	                "assert(not ok and err:find('expected a path'), err)"))
		<< error();
}
