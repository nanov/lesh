// zsh/terminfo (#347): `echoti`, and the description of $TERM behind it and
// behind $terminfo, read at the first use. And `echotc` (#486), the same under
// termcap's two-letter names.

#include "runtime/builtins.h"
#include "runtime/diagnostic.h"
#include "runtime/output_sink.h"
#include "runtime/shell_state.h"
#include "runtime/terminfo.h"

#include <algorithm>
#include <cstring>
#include <string_view>

namespace lesh::runtime {

builtin_result builtin_echoti(shell_state& state, char** argv) {
	constexpr std::string_view kWho{"echoti"};
	char** at = argv + 1;
	if (*at != nullptr && std::strcmp(*at, "--") == 0)
		++at;
	if (*at == nullptr) {
		report_zsh(kWho, "not enough arguments");
		return {1};
	}
	const terminal_capability found = state.terminal_capability_named(*at);
	if (!found) {
		// Without a description zsh fails and says nothing.
		if (state.terminal())
			report_zsh(kWho, "no such terminfo capability: %s", *at);
		return {1};
	}
	output_sink out{state.captured_output()};
	if (found.what != terminal_capability::kind::text) {
		tl::decimal room{0};
		out.put(found.shown(room));
		out.put('\n');
		return {0};
	}
	std::size_t given = 0;
	while (at[1 + given] != nullptr)
		++given;
	if (given == 0)
		// As written, a parameter's place included; only the delays go.
		out.put(terminal_string(found.text, {}, true).view());
	else
		out.put(terminal_string(found.text, {at + 1, given}).view());
	return {0};
}

namespace {

struct termcap_name { std::string_view name, terminfo; };

// Strings and numbers.
constexpr termcap_name kTermcapNames[] = {
	{"cl", "clear"}, {"ce", "el"}, {"cd", "ed"}, {"cm", "cup"}, {"up", "cuu1"}, {"UP", "cuu"},
	{"do", "cud1"}, {"DO", "cud"}, {"le", "cub1"}, {"LE", "cub"}, {"nd", "cuf1"}, {"RI", "cuf"},
	{"ho", "home"}, {"so", "smso"}, {"se", "rmso"}, {"us", "smul"}, {"ue", "rmul"}, {"md", "bold"},
	{"mr", "rev"}, {"mb", "blink"}, {"mh", "dim"}, {"mk", "invis"}, {"mp", "prot"}, {"me", "sgr0"},
	{"ZH", "sitm"}, {"ZR", "ritm"}, {"vi", "civis"}, {"ve", "cnorm"}, {"vs", "cvvis"}, {"ti", "smcup"},
	{"te", "rmcup"}, {"ks", "smkx"}, {"ke", "rmkx"}, {"al", "il1"}, {"AL", "il"}, {"dl", "dl1"},
	{"DL", "dl"}, {"ic", "ich1"}, {"IC", "ich"}, {"im", "smir"}, {"ei", "rmir"}, {"dc", "dch1"},
	{"DC", "dch"}, {"ec", "ech"}, {"cb", "el1"}, {"cr", "cr"}, {"sf", "ind"}, {"sr", "ri"},
	{"SF", "indn"}, {"SR", "rin"}, {"ta", "ht"}, {"bt", "cbt"}, {"st", "hts"}, {"ct", "tbc"},
	{"bl", "bel"}, {"vb", "flash"}, {"sc", "sc"}, {"rc", "rc"}, {"cs", "csr"}, {"ch", "hpa"},
	{"cv", "vpa"}, {"AF", "setaf"}, {"AB", "setab"}, {"op", "op"}, {"ts", "tsl"}, {"fs", "fsl"},
	{"ds", "dsl"}, {"as", "smacs"}, {"ae", "rmacs"}, {"ac", "acsc"}, {"eA", "enacs"}, {"is", "is2"},
	{"r1", "rs1"}, {"r2", "rs2"}, {"rp", "rep"}, {"kb", "kbs"}, {"kD", "kdch1"}, {"kI", "kich1"},
	{"ku", "kcuu1"}, {"kd", "kcud1"}, {"kl", "kcub1"}, {"kr", "kcuf1"}, {"kh", "khome"}, {"@7", "kend"},
	{"kP", "kpp"}, {"kN", "knp"}, {"kB", "kcbt"}, {"k1", "kf1"}, {"k2", "kf2"}, {"k3", "kf3"},
	{"k4", "kf4"}, {"k5", "kf5"}, {"k6", "kf6"}, {"k7", "kf7"}, {"k8", "kf8"}, {"k9", "kf9"},
	{"k;", "kf10"}, {"F1", "kf11"}, {"F2", "kf12"},
	{"Co", "colors"}, {"co", "cols"}, {"li", "lines"}, {"it", "it"}, {"pa", "pairs"},
};
// Flags, which answer `no` where the terminal does not have them.
constexpr termcap_name kTermcapFlags[] = {
	{"am", "am"}, {"km", "km"}, {"bs", "OTbs"}, {"ms", "msgr"}, {"xn", "xenl"}, {"hs", "hs"},
	{"mi", "mir"}, {"ut", "bce"}, {"bw", "bw"}, {"es", "eslok"}, {"xo", "xon"}, {"5i", "mc5i"},
};

// The highest `%p1`..`%p9` in a capability: how many parameters it takes.
[[nodiscard]] std::size_t parameters_of(std::string_view text) noexcept {
	std::size_t most = 0;
	for (std::size_t i = 0; i + 2 < text.size(); ++i)
		if (text[i] == '%' && text[i + 1] == 'p' && text[i + 2] >= '1' && text[i + 2] <= '9')
			most = std::max(most, static_cast<std::size_t>(text[i + 2] - '0'));
	return most;
}

} // namespace

bool termcap_value(const shell_state& state, std::string_view name, tl::string& out) {
	for (const termcap_name& row : kTermcapFlags)
		if (row.name == name) {
			if (!state.terminal())
				return false;
			const terminal_capability found = state.terminal_capability_named(row.terminfo);
			out.assign(found && found.number != 0 ? "yes" : "no");
			return true;
		}
	for (const termcap_name& row : kTermcapNames)
		if (row.name == name) {
			const terminal_capability found = state.terminal_capability_named(row.terminfo);
			if (!found)
				return false;
			tl::decimal room{0};
			// termcap's `me` does not leave the drawing characters, as sgr0 does.
			out.assign(name == "me" ? std::string_view{"\x1b[0m"} : found.shown(room));
			return true;
		}
	return false;
}

void for_each_termcap_name(tl::function_ref<void(std::string_view)> visit) {
	for (const termcap_name& row : kTermcapFlags)
		visit(row.name);
	for (const termcap_name& row : kTermcapNames)
		visit(row.name);
}

builtin_result builtin_echotc(shell_state& state, char** argv) {
	constexpr std::string_view kWho{"echotc"};
	char** at = argv + 1;
	if (*at != nullptr && std::strcmp(*at, "--") == 0)
		++at;
	if (*at == nullptr) {
		report_zsh(kWho, "not enough arguments");
		return {1};
	}
	if (!state.terminal())
		return {1};
	output_sink out{state.captured_output()};
	const std::string_view asked{*at};
	for (const termcap_name& row : kTermcapFlags)
		if (row.name == asked) {
			const terminal_capability found = state.terminal_capability_named(row.terminfo);
			out.put(found && found.number != 0 ? "yes\n" : "no\n");
			return {0};
		}
	terminal_capability found;
	for (const termcap_name& row : kTermcapNames)
		if (row.name == asked)
			found = state.terminal_capability_named(row.terminfo);
	if (!found) {
		report_zsh(kWho, "no such capability: %s", *at);
		return {1};
	}
	// termcap's `me` does not leave the drawing characters, as sgr0 does.
	if (asked == "me")
		found.text = "\x1b[0m";
	if (found.what != terminal_capability::kind::text) {
		tl::decimal room{0};
		out.put(found.shown(room));
		out.put('\n');
		return {0};
	}
	std::size_t given = 0;
	while (at[1 + given] != nullptr)
		++given;
	if (const std::size_t takes = parameters_of(found.text); given != takes) {
		report_zsh(kWho, given < takes ? "not enough arguments" : "too many arguments");
		return {1};
	}
	out.put(terminal_string(found.text, {at + 1, given}).view());
	return {0};
}

} // namespace lesh::runtime
