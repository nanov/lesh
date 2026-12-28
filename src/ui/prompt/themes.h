#pragma once

// THE SHIPPED PROMPT THEMES (#514): what `lesh.prompt.preset(NAME)` sets when the
// user has no file of that name. Each is the template text `lesh.prompt.set`
// takes, both sides of the prompt; the continuation is the default's in all of them.
//
// FIXED ARRAYS AND NO POINTERS, so the table is plain read-only data: nothing in
// it is relocated, and its page is read when a theme is asked for and not before.
//
// The looks are those of the oh-my-zsh themes of the same names, written anew. A
// part no module of lesh's can show is left out: docs/lua/reference.md lists them.

#include "ui/prompt/prompt.h"

#include <cstddef>
#include <string_view>

namespace lesh::ui::prompt {

// `from` and its NUL. One that does not fit writes past the array, which does not
// compile.
template <std::size_t N>
consteval void put_text(char (&into)[N], std::string_view from) {
	for (std::size_t i = 0; i < from.size(); ++i)
		into[i] = from[i];
	into[from.size()] = '\0';
}

struct shipped_theme {
	char name[16]{};
	char about[72]{};
	char main[320]{};

	consteval shipped_theme(std::string_view named, std::string_view says, std::string_view text) {
		put_text(name, named);
		put_text(about, says);
		put_text(main, text);
	}
};

inline constexpr shipped_theme kShippedThemes[] = {
	// The prompt of a shell without a configuration, from the text it is compiled from.
	{"lesh", "the default: the folder and >", kDefaultLeftTemplate},
	{"robbyrussell", "an arrow, red after a failure, the folder's name and the git branch",
	 R"({literal:green.bold/red.bold::➜}  {path:cyan.bold:short}( {literal:blue.bold::git\:\(}{git:red.bold}{literal:blue.bold::\)}{git_dirty:yellow.bold:✗: }) )"},
	{"ys", "who, where, branch, time and exit status, then $ on a line of its own",
	 R"(\n{literal:blue.bold::#} {user:cyan} @ {host:green} in {path:yellow.bold}( on git:{git:cyan}{git_dirty:red:x: }{git_clean:green:o: }) [{time}]( C:{status:red})\n{char:red.bold:$ #} )"},
	{"bira", "two lines in a frame: who, where, branch; a failure on the right",
	 R"(╭─{user:green.bold:::@}{host:green.bold} {path:blue.bold}( {literal:yellow::‹}{git:yellow}{git_dirty:red:●}{literal:yellow::›})\n╰─{char:bold:$ #} {right}{status:red::: ↵})"},
	{"avit", "the folder and the branch, then an arrow on a line of its own",
	 R"(\n{user:cyan:ssh::@}{host:cyan:ssh::\:}{path:blue.bold}{git:green:: }{git_dirty:red:✗: }{git_clean:green:✔: }\n{literal:/red::▶} )"},
	{"candy", "who, the time, where and the branch, then -> %",
	 R"({user:green.bold:::@}{host:green.bold} {time:blue::[:]} [{path}]( {literal:green::[}{git:green}{git_dirty:red:*: }{literal:green::]})\n{literal:blue::->} {char:blue.bold:% #} )"},
};

} // namespace lesh::ui::prompt
