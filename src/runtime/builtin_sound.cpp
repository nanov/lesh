// `sound` (#416): simple tones from a script, the rc or a `bind -x` key, on the
// same engine `lesh.sound` drives (src/sound/engine.h).
//
//   sound note NOTE [SECONDS [WAVE [VELOCITY]]]   play one note (0.3 s, sine, 0.8)
//   sound tone HZ [SECONDS [WAVE [VELOCITY]]]     the same, at a frequency in Hz
//   sound tune TUNE [TEMPO [WAVE [VELOCITY]]]     `C4 E4:2 r G4:0.5` at TEMPO bpm (120)
//   sound on NOTE [WAVE [VELOCITY]]               start a held note; prints its handle
//   sound off HANDLE                              release it
//   sound stop                                    release everything
//   sound volume [LEVEL]                          set the master volume 0..1, or print it
//   sound available                               the status answers
//
// STATUS. 0 when the call went through; 1, silently, when there is no sound -
// `-o sound` off, no audio device, a forked child of a shell that has played;
// 2 with a message for a malformed call. Nothing here waits for the sound: a
// note is queued and the builtin returns.

#include "runtime/builtins.h"
#include "runtime/diagnostic.h"
#include "runtime/output_sink.h"
#include "runtime/shell_state.h"
#include "sound/engine.h"
#include "sound/note.h"

#include <cmath>
#include <cstdio>
#include <string_view>

namespace lesh::runtime {

namespace {

constexpr double kDefaultSeconds = 0.3;
constexpr float kDefaultVelocity = 0.8f;
constexpr double kDefaultTempo = 120;
constexpr double kMaxSeconds = 60;

builtin_result usage() {
	report("sound: usage: sound note|tone|tune|on|off|stop|volume|available [argument...]");
	return {2};
}

builtin_result bad(const char* what, const char* word) {
	report("sound: bad %s: %s", what, word);
	return {2};
}

// The optional trailing operands every playing verb shares: a number (seconds
// or tempo) at `at`, then a wave, then a velocity. Null leaves the default.
struct tail {
	double number;
	sound::wave shape = sound::wave::sine;
	float velocity = kDefaultVelocity;
};

bool read_tail(char** argv, std::size_t at, bool has_number, tail& out, builtin_result& error) {
	if (has_number && argv[at] != nullptr) {
		const auto n = sound::parse_number(argv[at]);
		if (!n || *n > kMaxSeconds * 60) {
			error = bad("number", argv[at]);
			return false;
		}
		out.number = *n;
		++at;
	}
	if (argv[at] != nullptr) {
		const auto w = sound::parse_wave(argv[at]);
		if (!w) {
			error = bad("wave", argv[at]);
			return false;
		}
		out.shape = *w;
		++at;
	}
	if (argv[at] != nullptr) {
		const auto v = sound::parse_level(argv[at]);
		if (!v) {
			error = bad("velocity", argv[at]);
			return false;
		}
		out.velocity = static_cast<float>(*v);
		++at;
	}
	if (argv[at] != nullptr) {
		error = usage();
		return false;
	}
	return true;
}

} // namespace

builtin_result builtin_sound(shell_state& state, char** argv) {
	if (argv[1] == nullptr)
		return usage();
	const std::string_view verb{argv[1]};
	builtin_result error{2};

	if (verb == "available")
		return argv[2] == nullptr ? builtin_result{state.sound_enabled() ? 0 : 1} : usage();

	if (verb == "note" || verb == "tone") {
		if (argv[2] == nullptr)
			return usage();
		const std::optional<double> hz =
			verb == "note" ? sound::parse_note(argv[2]) : sound::parse_number(argv[2]);
		if (!hz || *hz > 22000)
			return bad(verb == "note" ? "note" : "frequency", argv[2]);
		tail t{kDefaultSeconds};
		if (!read_tail(argv, 3, true, t, error))
			return error;
		if (t.number > kMaxSeconds)
			return bad("duration", argv[3]);
		if (!state.sound_enabled())
			return {1};
		return {sound::note(*hz, t.number, t.shape, t.velocity) ? 0 : 1};
	}

	if (verb == "tune") {
		if (argv[2] == nullptr)
			return usage();
		sound::tune_step steps[sound::kMaxTuneSteps];
		const sound::tune_parse parsed = sound::parse_tune(argv[2], steps);
		if (!parsed.ok) {
			if (parsed.bad.empty()) {
				report("sound: a tune is 1 to %zu notes", sound::kMaxTuneSteps);
				return {2};
			}
			report("sound: bad note in tune: %.*s", static_cast<int>(parsed.bad.size()),
			       parsed.bad.data());
			return {2};
		}
		tail t{kDefaultTempo};
		if (!read_tail(argv, 3, true, t, error))
			return error;
		if (!state.sound_enabled())
			return {1};
		return {sound::tune({steps, parsed.count}, t.number, t.shape, t.velocity) ? 0 : 1};
	}

	if (verb == "on") {
		if (argv[2] == nullptr)
			return usage();
		const std::optional<double> hz = sound::parse_note(argv[2]);
		if (!hz)
			return bad("note", argv[2]);
		tail t{0};
		if (!read_tail(argv, 3, false, t, error))
			return error;
		if (!state.sound_enabled())
			return {1};
		const uint32_t handle = sound::note_on(*hz, t.shape, t.velocity);
		if (handle == 0)
			return {1};
		char text[16];
		const int n = std::snprintf(text, sizeof text, "%u\n", handle);
		output_sink out{state.captured_output()};
		out.put(std::string_view{text, static_cast<std::size_t>(n)});
		return {0};
	}

	if (verb == "off") {
		if (argv[2] == nullptr || argv[3] != nullptr)
			return usage();
		const auto n = sound::parse_number(argv[2]);
		if (!n || *n != std::floor(*n) || *n > 0x7fffffff)
			return bad("handle", argv[2]);
		if (!state.sound_enabled())
			return {1};
		return {sound::note_off(static_cast<uint32_t>(*n)) ? 0 : 1};
	}

	if (verb == "stop") {
		if (argv[2] != nullptr)
			return usage();
		if (!state.sound_enabled())
			return {1};
		return {sound::stop() ? 0 : 1};
	}

	if (verb == "volume") {
		if (argv[2] == nullptr) {
			char text[16];
			const int n = std::snprintf(text, sizeof text, "%g\n", static_cast<double>(sound::volume()));
			output_sink out{state.captured_output()};
			out.put(std::string_view{text, static_cast<std::size_t>(n)});
			return {0};
		}
		if (argv[3] != nullptr)
			return usage();
		const auto v = sound::parse_level(argv[2]);
		if (!v)
			return bad("volume", argv[2]);
		if (!state.sound_enabled())
			return {1};
		return {sound::set_volume(static_cast<float>(*v)) ? 0 : 1};
	}

	return usage();
}

} // namespace lesh::runtime
