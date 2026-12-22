#pragma once

// $pipestatus and $PIPESTATUS through every lane (#421): the one script the
// three equivalence suites (ExecutorPipelineEquivalence, ExecutorSpawnEquivalence,
// SubshellLayerEquivalence) run in each of their lanes. Its stages are
// externals and pure builtins (the spawn lane), a builtin last stage
// (#399's), `$( )` bodies of each shape #291 takes in the shell, and `( )`
// (the layer). No stage exits before the one feeding it has written, so no
// status depends on a SIGPIPE race.
//
// kPipelineStatusZsh is `zsh -f`'s output, which the lesh preset matches;
// kPipelineStatusBash is bash 5.3's, which `--emulate bash` matches. Under
// `--emulate sh` every line is `x|y`: dash has neither.

namespace lesh::testing {

inline constexpr const char* kPipelineStatusScript =
	"s() { echo \"${pipestatus[*]-x}|${PIPESTATUS[*]-y}\"; }\n"
	"true | false | (exit 3); s\n"
	"/usr/bin/true | /usr/bin/false | /bin/sh -c 'exit 3'; s\n"
	"echo a | grep -q a; s\n"
	"echo a | grep -q b; s\n"
	"printf 'a\\n' | cat | wc -l >/dev/null; s\n"
	"echo x | read v; s\n"
	"true | x=1; s\n"
	"printf '' | /usr/bin/false | cat; s\n"
	"false | false; x=$(printf '' | /usr/bin/false); s\n"
	"false | false; x=$(true | (exit 4)); s\n"
	"false | false; x=$(echo hi); s\n"
	"false | false; x=$(/usr/bin/false); s\n"
	"false | false; ( true | (exit 7) ); s\n"
	"false | false; ( exit 5 ); s\n"
	"( true | /usr/bin/false; s )\n"
	"x=$( true | /usr/bin/false; s ); echo \"$x\"\n"
	"! true | /usr/bin/false; s\n"
	"/bin/sh -c 'kill -9 $$' | true; s\n"
	"true | true | true | true | true | true | true | true | true | (exit 9); s\n";

inline constexpr const char* kPipelineStatusZsh =
	"0 1 3|y\n0 1 3|y\n0 0|y\n0 1|y\n0 0 0|y\n0 0|y\n0|y\n0 1 0|y\n1 1|y\n1 1|y\n"
	"1 1|y\n1 1|y\n7|y\n5|y\n0 1|y\n0 1|y\n0 1|y\n137 0|y\n0 0 0 0 0 0 0 0 0 9|y\n";

inline constexpr const char* kPipelineStatusBash =
	"x|0 1 3\nx|0 1 3\nx|0 0\nx|0 1\nx|0 0 0\nx|0 0\nx|0 0\nx|0 1 0\nx|1\nx|4\n"
	"x|0\nx|1\nx|7\nx|5\nx|0 1\nx|0 1\nx|0 1\nx|137 0\nx|0 0 0 0 0 0 0 0 0 9\n";

} // namespace lesh::testing
