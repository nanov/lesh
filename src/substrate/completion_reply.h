#pragma once

// A question about the word under the cursor and what shell code answers to it
// (#487): values, for the runtime that runs the code and the editor that knows the
// line. runtime/shell_completion.h has the calls.

#include "leshtl/vector.h"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace lesh {

struct completion_question {
	enum class place : uint8_t { argument, command_name, empty_line };
	std::string_view line;   // the command: its name, and to its end
	size_t cursor = 0;       // in `line`
	place at = place::argument;
};

struct completion_reply {
	enum class kind : uint8_t { word, file, directory };
	struct match {
		uint32_t at = 0, length = 0;  // in `text`
		kind is = kind::word;
	};
	// What the editor's own sources may still answer.
	enum class otherwise : uint8_t { nothing, files, variables };

	tl::vector<char> text;
	tl::vector<match> matches;
	// Where in `line` the word begins that a match takes the place of, behind the
	// quote that is open there, or 0 for none.
	size_t from = 0;
	char quote = '\0';
	bool filenames = false;  // the matches are names: quoted, and `/` after a directory
	bool verbatim = false;   // though names, they go in as they are
	bool no_space = false;
	bool keep_order = false;
	otherwise then = otherwise::nothing;
	bool interrupted = false;  // Ctrl-C ended it

	[[nodiscard]] std::string_view operator[](size_t i) const noexcept {
		return {text.data() + matches[i].at, matches[i].length};
	}
	void clear() noexcept {
		text.clear();
		matches.clear();
		from = 0;
		quote = '\0';
		filenames = verbatim = no_space = keep_order = interrupted = false;
		then = otherwise::nothing;
	}
};

} // namespace lesh
