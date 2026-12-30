#pragma once

// `leshper convert` (#412): a .zshrc, or another zsh or sh config, as an init.lua
// and the shell files it sources.
//
// THE RULE: the shell ends in the state the original leaves. A line becomes Lua
// only when the Lua does exactly the same; every other line stays shell code,
// byte for byte. Nothing is run and only the one file is read, and where that loads
// zsh-abbr the one with its abbreviations (#383).
//
// THE ORDER IS THE FILE'S. Nothing moves: init.lua goes from top to bottom as the
// file did, and each run of lines that stay shell code is a companion file of
// its own, sourced where the run stood. A run of up to five lines stands there
// itself, as text for `lesh.cmd`, when it defines no function and either no error
// in it can end the file or nothing comes after it: `lesh.cmd` does not tell an
// error from a status. So no question about which line depends
// on which has to be answered, and there is none to get wrong. Neighbouring
// lines that set the same kind of thing share a table where their order cannot
// matter.
//
// OH-MY-ZSH STAYS (#519). The line that loads it is shell code like every other
// `source`, so its plugins make their aliases as before and no alias pack is turned
// on: everything would be there twice. Where lesh has packs for them, init.lua says
// in a comment before that line which `lesh.plugins` could stand there instead, and
// the report says what else of the plugins lesh has by itself.
//
// From a line on that can end the file early (`return`), or that changes how
// later lines read (`setopt rcquotes`, `emulate sh`, an alias of `export`), the
// rest is one companion file: only there does it mean what it meant.

#include "leshtl/small_string.h"
#include "leshtl/vector.h"

#include <cstdint>
#include <string_view>

namespace lesh::runtime {
class shell_state;
}

namespace lesh::ui {

struct conversion {
	struct file {
		tl::small_string name;  // beside each other in one directory
		tl::small_string text;
	};
	// init.lua, or the name used instead, then the companions in order.
	tl::vector<file> files;
	// A line per command of the original: names, never a value.
	tl::small_string report;
	uint32_t converted = 0;
	uint32_t passed = 0;
	uint32_t dropped = 0;
};

// Converts `source`. `shown` is the original's name for people, `base` the
// files' name without its ending (`init`), `directory` where init.lua will look
// for the companions, as `lesh.source` takes it. `home` and `config_home` (empty for
// `~/.config`) say where zsh-abbr keeps its file. False with a reason that names
// the line: the text does not parse, or asks for its own file's name.
[[nodiscard]] bool convert_config(std::string_view source, std::string_view shown,
                                  std::string_view base, std::string_view directory,
                                  std::string_view home, std::string_view config_home,
                                  conversion& into, tl::small_string& error);

// The command: reads `file` (`~/.zshrc` when empty) and writes the files into
// `directory`, over none that is there and readable by their owner alone, or into
// `out`.
[[nodiscard]] bool convert_config_file(const runtime::shell_state& shell, std::string_view file,
                                       std::string_view directory, bool to_stdout,
                                       tl::small_string& out, tl::small_string& report,
                                       tl::small_string& error);

} // namespace lesh::ui
