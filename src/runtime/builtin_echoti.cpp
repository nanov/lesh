// zsh/terminfo (#347): `echoti`, and the description of $TERM behind it and
// behind $terminfo, read at the first use.

#include "runtime/builtins.h"
#include "runtime/diagnostic.h"
#include "runtime/output_sink.h"
#include "runtime/shell_state.h"
#include "runtime/terminfo.h"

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

} // namespace lesh::runtime
