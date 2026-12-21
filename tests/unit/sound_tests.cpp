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
#include "sound/note.h"
#include "sound/queue.h"
#include "sound/synth.h"
#include "syntax/parser.h"

#include "temp_path.h"
#include "leshtl_print.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cmath>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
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
