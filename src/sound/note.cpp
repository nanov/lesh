#include "sound/note.h"

#include "substrate/numeric.h"

#include <cmath>

namespace lesh::sound {

namespace {

constexpr double kLowestHz = 1.0;
constexpr double kHighestHz = 22000.0;

char lower(char c) noexcept { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }

bool equals_folded(std::string_view text, std::string_view lower_word) noexcept {
	if (text.size() != lower_word.size())
		return false;
	for (std::size_t i = 0; i < text.size(); ++i)
		if (lower(text[i]) != lower_word[i])
			return false;
	return true;
}

std::optional<double> in_range(double hz) noexcept {
	if (!(hz >= kLowestHz && hz <= kHighestHz))
		return std::nullopt;
	return hz;
}

// `C4`, `A#3`, `Bb2`, `c-1`: semitones from C within the octave, then the
// octave. MIDI 60 is C4.
std::optional<double> parse_name(std::string_view text) noexcept {
	constexpr int kFromC[] = {9, 11, 0, 2, 4, 5, 7};  // a b c d e f g
	const char letter = lower(text[0]);
	if (letter < 'a' || letter > 'g')
		return std::nullopt;
	int semitone = kFromC[letter - 'a'];
	std::size_t at = 1;
	for (; at < text.size() && (text[at] == '#' || text[at] == 'b'); ++at)
		semitone += text[at] == '#' ? 1 : -1;
	bool negative = false;
	if (at < text.size() && text[at] == '-') {
		negative = true;
		++at;
	}
	if (at + 1 != text.size() || text[at] < '0' || text[at] > '9')
		return std::nullopt;
	const int octave = negative ? -(text[at] - '0') : text[at] - '0';
	if (octave < -1)
		return std::nullopt;
	return in_range(midi_to_hz((octave + 1) * 12 + semitone));
}

} // namespace

std::optional<wave> parse_wave(std::string_view name) noexcept {
	if (equals_folded(name, "sine"))
		return wave::sine;
	if (equals_folded(name, "square"))
		return wave::square;
	if (equals_folded(name, "triangle"))
		return wave::triangle;
	if (equals_folded(name, "saw") || equals_folded(name, "sawtooth"))
		return wave::saw;
	if (equals_folded(name, "noise"))
		return wave::noise;
	return std::nullopt;
}

std::string_view wave_name(wave w) noexcept {
	switch (w) {
	case wave::sine: return "sine";
	case wave::square: return "square";
	case wave::triangle: return "triangle";
	case wave::saw: return "saw";
	case wave::noise: return "noise";
	}
	return "sine";
}

double midi_to_hz(double midi) noexcept { return 440.0 * std::exp2((midi - 69.0) / 12.0); }

std::optional<double> parse_number(std::string_view text) noexcept {
	if (text.empty())
		return std::nullopt;
	const float_run run = scan_float(text, false);
	if (run.consumed != text.size() || !std::isfinite(run.value) || run.value <= 0)
		return std::nullopt;
	return run.value;
}

std::optional<double> parse_level(std::string_view text) noexcept {
	if (text.empty())
		return std::nullopt;
	const float_run run = scan_float(text, false);
	if (run.consumed != text.size() || !(run.value >= 0 && run.value <= 1))
		return std::nullopt;
	return run.value;
}

std::optional<double> parse_note(std::string_view text) noexcept {
	if (text.empty())
		return std::nullopt;
	if (text.size() > 2 && equals_folded(text.substr(text.size() - 2), "hz")) {
		const std::optional<double> hz = parse_number(text.substr(0, text.size() - 2));
		return hz ? in_range(*hz) : std::nullopt;
	}
	if (text[0] >= '0' && text[0] <= '9') {
		int midi = 0;
		for (const char c : text) {
			if (c < '0' || c > '9')
				return std::nullopt;
			midi = midi * 10 + (c - '0');
			if (midi > 127)
				return std::nullopt;
		}
		return in_range(midi_to_hz(midi));
	}
	return parse_name(text);
}

tune_parse parse_tune(std::string_view text, std::span<tune_step> out) noexcept {
	tune_parse result;
	std::size_t at = 0;
	const auto blank = [](char c) { return c == ' ' || c == '\t' || c == '\n'; };
	while (true) {
		while (at < text.size() && blank(text[at]))
			++at;
		if (at == text.size())
			break;
		std::size_t end = at;
		while (end < text.size() && !blank(text[end]))
			++end;
		const std::string_view word = text.substr(at, end - at);
		at = end;
		std::string_view pitch = word;
		tune_step step;
		if (const std::size_t colon = word.find(':'); colon != std::string_view::npos) {
			pitch = word.substr(0, colon);
			const std::optional<double> beats = parse_number(word.substr(colon + 1));
			if (!beats || *beats > 64) {
				result.bad = word;
				return result;
			}
			step.beats = *beats;
		}
		if (pitch == "r" || pitch == "R" || pitch == "-" || pitch == "_") {
			step.hz = 0;
		} else if (const std::optional<double> hz = parse_note(pitch); hz) {
			step.hz = *hz;
		} else {
			result.bad = word;
			return result;
		}
		if (result.count == out.size())
			return result;
		out[result.count++] = step;
	}
	result.ok = result.count != 0;
	return result;
}

} // namespace lesh::sound
