# lesh

A POSIX-conformant shell built as a systems-craft exercise. This glossary fixes the
words the project argues in. Where POSIX defines a term, POSIX's meaning wins.

Terms are marked **[floor]** when they belong to the POSIX language lesh conforms to,
**[curated]** when they belong to the zsh-inspired layer on top, and **[lesh]** when
they are the project's own vocabulary.

## The shell language

### Lexical

**Token** _[floor]_:
The unit the lexer emits. Every token is either an operator or a word.
_Avoid_: using "word" for this. The codebase currently has no token concept at all.

**Word** _[floor]_:
A token that is not an operator. A word exists **before** expansion.
_Avoid_: using "word" for an argument, a field, a fragment of a word, a parameter
name, an array element, or the unsplit body of a brace list. All six of those appear
in the current code.

**Operator** _[floor]_:
A token of shell punctuation. **Control operators** (`|`, `;`, `&`, `&&`, `||`,
`(`, `)`, newline) separate and combine commands; **redirection operators**
(`<`, `>`, `>>`, `<<`, and friends) introduce redirections.
_Avoid_: separator, special char.

**Name** _[floor]_:
An identifier: `[A-Za-z_][A-Za-z0-9_]*`. What a variable is denoted by. In the
lesh and zsh presets a letter or digit beyond ASCII counts too, first as well
(`größe`, `名`), unless `posixidentifiers` is on (#499). `substrate/shell_name.h`
is the one place that decides it.
_Avoid_: var name, key.

**Blank** _[floor]_:
A space or tab. What separates words in the absence of an operator.

### Parameters

**Parameter** _[floor]_:
An entity that stores a value. Covers variables, positional parameters (`$1`), and
special parameters (`$?`, `$#`, `$@`).
_Avoid_: using "parameter" for an argument of a command. The current code does this.

**Variable** _[floor]_:
A parameter denoted by a name. Scalars are variables too, not only maps and arrays.
_Avoid_: env, which names only the exported subset.

**Readonly variable** _[floor]_:
A variable that assignment and `unset` both refuse. The flag belongs to the
variable rather than to a separate list, so a name can be readonly while **unset**:
`readonly x` then `x=1` fails, and `${x-unset}` still says unset.
Under `errorabort` (the lesh, zsh, ksh, csh and bash presets) a refused write
is an **error abort** (ADR-0015, ADR-0018).
_Avoid_: constant, immutable, frozen.

**Error abort** _[curated]_:
zsh's answer to a refused readonly write, under `errorabort`: everything up to
the nearest `eval` (status 1), dot script (126) or subshell (1) is abandoned; at
the top a script exits 1 and a prompt drops the rest of the line. A prefix to an
external command fails only that command (ADR-0015).
_Avoid_: errflag (zsh's variable, not a lesh term), fatal error (POSIX's, which
an `eval` does not stop).

**Local variable** _[curated]_:
A binding made by `local`, or by `typeset` without `-g`, inside a function. It
hides the binding the caller could see until the function returns, and every
function called meanwhile sees and writes it: dynamic scope, as in zsh. At the
top level there is nothing to hide and both make a global (#285, ADR-0015).
Without `posixbuiltins`, `readonly` in a function makes one too, as `local -r`.
_Avoid_: scoped variable, private variable (zsh's `private` is a different thing).

**Recorded option** _[curated]_:
A zsh option name lesh does not implement. `setopt` accepts it, remembers it and
lists it; `set -o` does not show it, and nothing in the shell reads it, so it is
a no-op until implemented. A name lesh does implement is never recorded, and
neither is a **state option** (ADR-0015).
_Avoid_: fake option, stub option.

**Emulation** _[curated]_:
Which shell the options are set up to imitate: zsh's four, zsh, sh, ksh and csh,
and lesh's two **presets**, bash and lesh. Every option row carries the
emulations it is on in; `emulate X` resets the rows zsh flags as portability
risks, `emulate -R X` every settable one. A shell started as `sh` (or `bash`,
`ksh`, ...) or with `--emulate` begins in that emulation; any other start is the
lesh preset (#286, #329, ADR-0016, ADR-0018).
_Avoid_: mode.

**Preset** _[curated]_:
An emulation as a table of option values and nothing else: every behaviour that
differs between lesh, zsh, bash, sh, ksh and csh is an option, zsh's where zsh
has one and lesh's own otherwise (`errorabort`, `newerthanmissing`, ...). The
lesh preset equals zsh's and is where scripts, `-c` and the prompt all start.
`set -o zsh` is `emulate zsh` and `set +o zsh` is `emulate sh` (#329, ADR-0018).
Only the lesh preset has the `path` builtin (#502).
_Avoid_: profile, mode.

**Sticky emulation** _[curated]_:
The emulation, `-R` and `-o` flags of an `emulate X -c` that a function was
defined under. Calling the function installs it and puts every option back on
return, unless the caller is already in the same sticky emulation (ADR-0016).
_Avoid_: function emulation, per-function options.

**zsh module** _[curated]_:
A named set of features - builtins, parameters, math functions - that
`zmodload` turns on and off (#347), in the presets with zsh's grammar. lesh
loads no file for it: the features are compiled in, and
`src/runtime/zsh_modules.h` lists the modules that exist. Every other module
fails to load with status 1, so `zmodload zsh/x && ...` sees the truth. The
features zsh autoloads work without a `zmodload` here too.
_Avoid_: "plugin" for it, and "loaded" for a module lesh does not have.

**State option** _[curated]_:
A zsh option that states a fact about the shell: `interactive`, `shinstdin`,
`singlecommand`, `zle`, `monitor`. `setopt` refuses to change it, `can't change
option`, and lists it from lesh's real state, never from a recorded bit
(ADR-0015).
_Avoid_: read-only option.

**Attribute** _[curated]_:
A `typeset` letter that changes what a variable reads as: `-i` integer, `-l`/`-u`
case, `-L`/`-R`/`-Z` justification, `-U` unique elements. The value is stored as
readers see it and the text as assigned is kept for `typeset -p`. Export and
readonly are flags, not attributes, though `typeset -x` and `-r` set them.
_Avoid_: type, property.

**Subscript** _[curated]_:
What sits between the brackets in `$var[key]` — the selector into a map or an array.
On an Array it is arithmetic and 1-based, a negative one counts from the end, and
`[a,b]` is a range; on a scalar it selects characters. The braced form `${f[i]}`
always takes one, and chains (`${f[i][1,2]}`). The unbraced `$f[i]` and `$#f` take
one on any name, unless `ksharrays` (for `$f[i]`) or `posixidentifiers` (for
`$#f`) is on, as in the sh, ksh and bash presets, where they never do (#283,
#329). For the same reason `"$#-$1"` begins with the length of `$-` in the lesh
and zsh presets, as in zsh, and with the number of arguments in the others:
`${#}` is that number everywhere (#534).
_Avoid_: key, index. The code currently uses both, for opposite halves of the same
call.

**Map** _[curated]_:
A variable whose values are addressed by string subscript. zsh and bash call this an
associative array; POSIX has no equivalent. lesh keeps the shorter name.
_Avoid_: associative array, dictionary, hash.

**Array** _[curated]_:
A variable whose values are addressed by integer subscript. Exists in every mode
(#283): `f=(a b)`, `f+=(c)`, `f[i]=v`. Every scalar reader sees an Array as unset,
it is never in the environment, and an element outside it is unset. Unquoted, each
element is its own field with empty elements dropped, split under
`shwordsplit` and a pattern under `globsubst` (both off in the lesh preset).
See ADR-0014, ADR-0018.
_Avoid_: list, vector.

### Expansion

**Expansion** _[floor]_:
The transformation of a word into zero or more fields. POSIX defines the sequence:
tilde expansion, parameter expansion, command substitution, arithmetic expansion,
field splitting, pathname expansion, quote removal.
_Avoid_: using "expansion" for alias substitution, which POSIX explicitly excludes.
The current code uses the word exclusively for aliases.

**Field** _[floor]_:
A unit produced by field splitting. One word yields zero, one, or many fields.
_Avoid_: word, argument.

**Field splitting** _[floor]_:
Splitting the result of an unquoted expansion on the characters in `IFS`. A
**separator** has a SHAPE rather than being one byte: IFS white space, then at most
one non-white-space IFS character, then more IFS white space. Two separators in a
row therefore leave an EMPTY field between them, which is the difference between
this and dropping IFS bytes. A parameter's value and an arithmetic result split
only under `shwordsplit`; without it (the lesh and zsh presets) one is a single
field, and an empty one none. A command substitution splits in every preset, as
in zsh (#336).
_Avoid_: word splitting, tokenizing. Also avoid calling the run between two fields
a "delimiter" when it may be several characters — separator is the POSIX word.

**Parameter expansion** _[floor]_:
The `${...}` family, including the bare `$name` form. An operator lesh does not
implement (`${x^^}`, `${!x}`, a parameter flag such as `${(@)f}`, or a pattern
operator on a whole Array such as `${f#a}`) is a fatal "bad substitution", never a
value.

**Substring expansion** _[curated]_:
`${x:offset}` and `${x:offset:length}`, counted in characters as `${#x}` counts
them, and `${@:offset:length}` over the positional parameters. Follows zsh where it
and bash differ: a negative offset clamps to the start, a negative length counts
from the end, and a letter right after the colon (`${x:a}`, a zsh modifier) is
refused. `${x:-2}` is still the default-value operator; `${x: -2}` is the
substring.

**Pattern substitution** _[curated]_:
`${x/pat/rep}` (first match), `${x//pat/rep}` (every match), `${x/#pat/rep}` and
`${x/%pat/rep}` (anchored at the start or the end), and zsh's `${x/#%pat/rep}` and
`${x:/pat/rep}` (the whole value). The match at the leftmost position wins:
the longest one, but of zsh's `(a|b)` and its repeats the first that matches,
alternatives from left to right (#347), as for `##`. The replacement is never
rescanned; matching is by **character**, as for the trims. Follows zsh where it and bash differ: `&` in the replacement is an
ordinary byte, an empty pattern matches before every character, an unset
parameter is substituted into as empty, `//#` and `//%` anchor, and `"${*/a/b}"`
substitutes once into the joined value while `"${@/a/b}"` and unquoted
`${*/a/b}` substitute per parameter. Follows bash in reading a QUOTED `/` as part
of the pattern, and lesh's own rules in splitting an unquoted result (#240).

**Trims** _[curated]_:
`${x#pat}`, `${x##pat}`, `${x%pat}` and `${x%%pat}`: the shortest or longest
match removed from the start or the end, by character. On `$@`, and on unquoted
`$*`, each positional parameter is trimmed on its own. `"${*#pat}"` trims the
joined value once, as zsh does; bash trims each parameter and then joins (#244).

**Command substitution** _[floor]_:
`$(...)` — replacing a command with its standard output, trailing newlines removed.
_Avoid_: subshell, which names an execution environment, not this.

**Pathname expansion** _[floor]_:
Replacing a word containing `*`, `?`, or `[...]` with matching pathnames. A
metacharacter that came out of an expansion is live only under `globsubst`;
without it (the lesh and zsh presets) it is data, to the glob and to a `case`,
`[[`, trim or replacement pattern alike (#337).
_Avoid_: globbing in prose, though "glob pattern" is fine for the pattern itself.

**Brace expansion** _[curated]_:
`{a,b,c}` producing one word per alternative, and `{1..3}`, `{1..10..3}`, `{01..03}`
or `{a..c}` producing a range. Not a POSIX feature, and always on (#283). The
structure is read from the word as written, so braces from a value are text; a
range's endpoints are expanded first, which is what makes `{1..$#f}` work.
_Avoid_: list expansion, which is what `README.md` currently calls it.

**Alias substitution** _[floor]_:
Replacing a command word with an alias's definition. Happens at read time and is
**not** an expansion.
_Avoid_: alias expansion.

**Alias pack** _[curated]_:
A named set of aliases in the binary (`git`, `docker`, ...; #519). `lesh.plugins`
marks one as on; no alias is made, and a word that is no alias of the user's is
looked for in the packs that are on.
_Avoid_: "plugin" for it; that is Lua code.

**Own plugin** _[curated]_:
A Lua file of the user's, `lua/plugins/<name>.lua`, that `lesh.plugins` loads on a key, a
command, an event or at startup (#540). One loader with `lesh.lazy`. A load that raises
is undone.

**Lazy alias** _[curated]_:
An alias whose chain is resolved at use rather than pre-flattened at definition.

### Commands

**Simple command** _[floor]_:
A command name with its arguments, optionally preceded by assignments and mixed with
redirections.

**Command name** _[floor]_:
The word that names what to run. Currently unnamed in the code, where it is only
`children[0]`.

**Argument** _[floor]_:
A field passed to a command after the command name.
_Avoid_: word, child, parameter, command part — all four are used for this today.

**Compound command** _[floor]_:
`if`, `while`, `until`, `for`, `case`, a subshell `(...)`, or a brace group `{...}`.

**Pipeline** _[floor]_:
Commands joined by `|`, output to input.
_Avoid_: using "pipeline" for lesh's own lexer/parser/executor architecture — see
**Syntax layer** below. Also avoid "pipe", which names the `|` operator and the syscall.

**List** _[floor]_:
Pipelines joined by `;`, `&`, `&&`, or `||`. An **AND-OR list** is the `&&`/`||` case.

**Job** _[curated]_:
What a line started in the background or Ctrl-Z stopped: a pipeline, a `( )`, a
command or the rest of a function, with its number, text, directory and processes.
`jobs`, `fg`, `bg`, `wait`, `kill` and `disown` name it `%n`; the shell keeps it in
the **job table** (`src/runtime/jobs.h`), one per shell process or subshell. **Job
control**, a process group and the terminal for each job, is on at the prompt and
under `set -m`; a script has the table without it.
_Avoid_: "job" for a pid, or for what `lesh.job` runs.

**Subshell** _[floor]_:
A separate execution environment whose changes do not affect its parent.
_Avoid_: using this for command substitution or for its output buffer.

**Special builtin** _[floor]_:
One of the POSIX-designated builtins (`break`, `:`, `continue`, `.`, `eval`, `exec`,
`exit`, `export`, `readonly`, `return`, `set`, `shift`, `times`, `trap`, `unset`)
whose failure exits the shell and whose assignments persist. Distinct from a
**regular builtin**, where neither is true.

**Extension builtin** _[lesh]_:
A builtin lesh ships that POSIX does not name, contributed by **leshnici** rather
than by the runtime and installed at startup instead of compiled into the
registry. Always a **regular builtin**, never a special one, and always reported
by `command -v` as its own bare name. It lives in a SECOND table — `runtime`
declares the row (`extension_builtin`) and holds a borrowed view of it on shell
state; `src/main.cpp` installs leshnici's; the core's two `constexpr` tables and
the `static_assert` between them are untouched. The command search reaches it
after special builtins, functions and core regular builtins, and only when
`set -o leshnici` is on — which defaults to on interactively and off in every
script, so a script sees the POSIX search unless it asks otherwise. A name that
collides with a core builtin is refused at install time, whole and reported once;
core always wins.
_Avoid_: calling one a regular builtin without qualification when the point is
where it came from; expecting one in a script that has not set the option.

**Exit status** _[floor]_:
The value a command reports on completion, readable as `$?`.

**Here-document** _[floor]_:
A redirection whose input is taken from the lines following the command.

## The implementation

**Layering** _[lesh]_:
One directory, one namespace, one target: `src/X/Y.cpp` holds `lesh::X::Y` and is
compiled into `lesh_X`. `src/substrate/` is the one flat exception — it is
`lesh::` with no second component, because it is what everything else is built
out of. `src/leshtl/` (#350, ADR-0019) is `lesh::tl`: the arena, its containers and
the one allocation entry point, below the substrate. The order is
`leshtl ← substrate ← {syntax ← runtime ← lua, leshper, spec} ← ui ← leshnici ← lesh`
(`lesh_spec`, the command spec model of #407 and ADR-0026, is linked by both
`lesh_lua` and `lesh_ui`), and each target
names every dependency it uses rather than inheriting one: a layer violation is a
link failure, not a review comment. Two rules are load-bearing and worth saying
out loud — **leshper never includes `ui/` or `runtime/`** (the editor declares
shapes; the host fills them in over shell state), and `lesh_ui` is the ONE
library that links both halves. The editor/host line runs between the last two:
`loop`, `tty`, the reactor fibers and the shell handoff are `src/ui/` (#168
Phase A; #202), so
nothing under `src/leshper/` holds a thread, a descriptor or a clock; the
highlighter, the autosuggester, the history search and the completion sources are
`src/ui/` too (#168 Phase B), so **`lesh_leshper` links `lesh_substrate` and
nothing else** — not `lesh_syntax` either, because the editor neither parses nor
lexes. Highlighting and suggesting are runtime, syntax and history KNOWLEDGE; the
editor only colours regions. The prompt engine went the same way (#170) — it
renders shell facts, so it is `src/ui/prompt/` — and the C ABI split at that
seam: `leshper/abi.h` declares the editor's verbs, `ui/prompt/abi.h` the
`lesh_prompt_*` ones, and the registry carries the engine as an opaque `void*`
so that no header under `src/leshper/` names `ui::prompt::engine`.
_Avoid_: reaching for a symbol across a link the target does not declare; adding
a dependency by relying on transitivity.

**Substrate** _[lesh]_:
The allocation and container layer everything else is built on: the arena and the
stack-first hybrid containers. Depends on nothing.

**Builtin registry** _[lesh]_:
The one table naming every builtin, its kind, and where its implementation lives.
Classification and dispatch both read it, so a name cannot be classified without
being implemented — the disagreement that had `test 1 = 2` reporting success.
_Avoid_: builtin table, which named either of the two tables that disagreed.

**Arena** _[lesh]_:
A pool that hands out memory and reclaims it in one shot, rather than per object.

**Lexer** _[lesh]_:
Turns input into tokens. Owns no memory and mutates nothing, so it can run on every
keystroke over a buffer it does not own.

**Parser** _[lesh]_:
Turns tokens into a tree. Always returns a tree; invalid input yields error nodes.

**Expander** _[lesh]_:
Turns one word plus the shell state into fields. Called by the executor per command,
at execution time. Re-entrant — a parameter default, an assignment value and
arithmetic's inner text all re-enter it — and therefore depth-limited.

Still the last line of defence against a **defect** the syntax layer could not see,
but a narrower one than #48 recorded: the word scan followed nothing but braces
then, so an unterminated construct inside `${x-...}` was only lexed when the
default was expanded. The scan now follows quoting and nesting (#42), so the word
itself carries the defect and the parser refuses it. What is left to the expander is
text no word scan ever saw: `eval`, `.`, an assignment value and arithmetic's inner
text.

**Expansion context** _[lesh]_:
The properties that decide how a piece of text expands, held together rather than
inferred from one flag. POSIX applies its treatments independently and one bool
standing for several of them has been wrong three times: field splitting, the
double-quote backslash rules, whether a FIELD LIST is being produced (so `"$@"` may
make more than one), whether the text is itself the RESULT of an expansion (so its
literal blanks separate), whether it is a PATTERN (so quoting becomes escapes rather
than nothing), and whether it is the interior of `${...}` (so `\}` escapes). The
lexing **mode** is a sixth, and separate again.
_Avoid_: "quoted", which named two of these at once and then three.

**Executor** _[lesh]_:
Runs a tree. An interface, so the back end stays replaceable.

**Syntax layer** _[lesh]_:
The lexer and parser together — what `src/syntax/` holds. Use this, or name
the components individually, when you would otherwise reach for "pipeline" —
that word belongs to POSIX.
_Avoid_: front end.

**Language** _[lesh]_:
What the syntax layer reads — today the shell language. The axis along which
a second language would someday be added.
_Avoid_: front end, dialect.

**UI** _[lesh]_:
Two senses, and both are in use. The layer as a whole is everything an
interactive shell has that `lesh -c` does not — leshper, prompts, rendering.
`src/ui/` is the narrower thing: the **host**. It owns the poll loop, the
terminal, the timers, the reactor fibers, the shell handoff, and the session that runs
an interactive shell to its end; it drives leshper by sending **events** and
performing **effects**, and by nothing else. It also holds every piece of
KNOWLEDGE the editing experience needs (#168 Phase B): the highlighter and the
autosuggester reactors (`ui/reactors.h`), the history searcher (`ui/history_search.h`)
and the two-tier history store itself (`ui/history/`, ADR-0010 — #113's
`runtime::history_store` and its `history_store_source` adapter stay in the tree
as the historical implementation and are wired to nothing), the completion sources
(`ui/completion.h`), the **line context** they and the highlighter read
(`ui/line_context.h`, #455), the **directory cache**
both of them and the highlighter read directories through (`ui/directory_cache.h`,
#249), the shell's own tables
(`ui/shell_knowledge.h`, `shell_state_knowledge` over shell state), and the one
object that fills leshper's one door (`ui/editor_host.h` — `leshper::host`). The
**prompt** engine is its state too (#170): `src/ui/prompt/` is the engine, the
built-in modules, the template language and the `lesh_prompt_*` ABI
(`ui/prompt/abi.h`), because what a prompt renders is shell facts. The prompt and
binding consoles run in the other direction. leshper is the editor BENEATH it;
leshnici the extension set ABOVE it. The shell proper is everything else.

**Front end** _[retired]_:
A word that carried three meanings at once and now carries none. What it
named: the lexer and parser together is the **syntax layer**; the interactive
side is the **UI**; the legacy-or-next axis is gone entirely - #28 deleted
`src/legacy/`, the `LESH_FRONTEND` variable and `spec_run.py --frontend` with
it, so there is one shell and nothing to select between.
_Avoid_: the word itself, in every sense.
_Note_: the one `LESH_*` variable that selects anything today is
`LESH_EXECUTION=inline` (#208), and it selects an **execution mode** inside the
one shell rather than a shell — the accept path's stack, nothing else.

**Shell state** _[lesh]_:
Variables, scopes, functions, aliases, options, working directory, and `$?`. Read by
both the expander and the executor.

**Function body** _[lesh]_:
What a shell function runs: a copy of its definition's subtree, taken when the
definition RUNS, that owns the nodes, the tokens, the here-document records and
the bytes its words point into, alias bodies included (`syntax::owned_subtree`,
#234). It is valid wherever it was parsed (the shell's input, `eval`, `.`, a trap
action, an rc file) because no command's tree or text is kept once the command
has run. A shell's memory therefore grows with the functions it defines and not
with the commands it runs. A body is reference-counted: the function table holds
one reference and a running call holds another, so `f` can replace or unset
itself mid-call. Redefinition and `unset -f` free the old body. The copy starts at
a line start and carries its first line number, so `$LINENO` inside it counts the
lines of the text it was written in.
_Avoid_: re-parsing a body's text at call or definition time. POSIX substitutes
aliases when the definition is READ, and a here-document body can sit past the
closing brace, outside the body's own text.

**Logical working directory** _[floor]_:
Where the shell BELIEVES it is: a name it remembers, made by `cd` out of the
pathnames it was given, with `.` and `..` resolved lexically. A symlink followed on
the way in is unfollowed on the way out, so `cd link` then `cd ..` returns to the
link's parent rather than the target's. What `cd -L` - the default - maintains, and
what `pwd` prints. `$PWD` is a copy: assigning it moves nothing, and a directory
renamed under the shell keeps the name it was entered by until the next `cd`. The
disk is asked once, at startup, whether the inherited `$PWD` is true (#334).
_Avoid_: calling it a cache of the physical one, or stale. It is not an optimisation
of anything: the two name different directories deliberately, and #24 chose this one.

**Physical working directory** _[floor]_:
The directory the KERNEL says the process is in, every symlink resolved - what
`getcwd` answers and what any pathname handed to another process resolves against.
What `cd -P` reads back into `$PWD`. On macOS `/tmp` is a symlink to `/private/tmp`,
which is why the difference is visible in one line there and invisible on a system
where it is not.

**Span** _[lesh]_:
A token or node's location in the source, carried so errors and highlighting can
point at it.

**Error node** _[lesh]_:
A tree node standing in for input the parser could not make sense of. What makes the
parser total. Not the only way a tree records a problem — see **Defect**.

**Defect** _[lesh]_:
Something wrong with a node, recorded in that node's own error field. Distinct from
an error node, which is a defect that has no other shape: a word whose quote was
never closed is still a word, so the defect travels on the word and the kind is left
alone. "Does this tree hold a defect" is the question an executor asks before running
it, and asking it of the kind alone is how an unterminated quote came to execute.

**Line context** _[lesh]_:
The one parse of the line being typed, shared by everybody who reads the line
while it is typed (#455): the text as typed, the shell's grammar options, no alias
substituted. A reader holds it by a handle and is told "stale" once the line has
moved on. What the command stands for through its aliases is asked of it
separately.
_Avoid_: "context" alone, which is the editing context or a completion context.

**Incomplete** _[lesh]_:
Said of input the lexer ran out of mid-construct, so more of it would help.
Orthogonal to a defect, not a milder form of one: an unterminated quote is both, and
a trailing backslash is incomplete without being defective. A reader answers
incomplete with a continuation prompt; an executor holding the whole input has
nothing to continue and answers the defect with a diagnostic.

**leshper** _[lesh]_:
lesh Prompt Editing & Reading — the shell's own line editor, the largest piece
of the interactive layer and the one BENEATH `src/ui/`. A pure editor:
`step(state, event, now) -> effects`, with **no thread, fd, poll, timer or
mailbox** anywhere in it, driven by a **host**. Integrated: linked into the lesh
binary, not shipped as a library anyone else builds against, and it never sees
the shell — `lesh_leshper` links `lesh_substrate` and nothing else, so it declares
shapes that `src/ui/` fills in. **It knows nothing**: not the shell, not syntax,
not history, not git (#168 Phase B), and not the prompt (#170) — it takes prompt
BYTES and a pen and never learns what they say. What is left is the buffer, the
keymap and actions, vi, undo and kill, decoding, layout and blit, the pager and
selection UI, the **decoration**/**proposal** vocabulary, the style grammar and
the theme, and the ABI that registers actions and reactors (`leshper/abi.h`; the
`lesh_prompt_*` verbs are `ui/prompt/abi.h`'s). One door out to what it cannot
know: `leshper::host` (`host.h`).
_Avoid_: LLE, the retired earlier name; the reader; readline; calling the
session, the loop, the reactors, the adapters or the prompt engine "leshper" —
those are `src/ui/`.

**leshnici** _[lesh]_:
The shipped extension set: what lesh ships on top of the host and the runtime but
does not owe either — **prompt modules** and **extension builtins**. A layer ABOVE
both (`lesh_leshnici` links `lesh_ui` and `lesh_runtime`, never the other
way; what a prompt module installs into is `ui::prompt::engine`), and each half arrives by being INSTALLED rather than by being compiled in:
`src/main.cpp` hands `install_prompt_modules` to the session as its extension
hook and calls `install_builtins` on shell state before either mode runs, so an
engine or a shell built anywhere else — a test's, a tool's — is the bare one.
`git` is the first prompt module, there rather than among leshper's built-ins
because it reads a filesystem where every built-in is a pure function of the
facts struct. `ls`, `cat`, `head` and `tail` are the first builtins, behind
`set -o leshnici` — on by default when the shell is interactive, off in every
script — so the POSIX command search a script sees is unchanged.
`coreutils/` and `prompt/` are its two halves (`lesh::leshnici::coreutils`,
`::prompt`); `leshnici.h` is the visible list. `ls` is POSIX XCU whole since #180
— every letter of `-ikqrs -glno -A -C -F -H -L -R -S -a -c -d -f -m -p -t -u -x
-1`, with coreutils' column layout, its stat-only-when-read rule and its two
failure statuses; the GNU long-option layer is #181's, arriving a sub-ticket at a
time, and the lsd layer #183's.
Its SIZES are coreutils' since #220 — `-h`, `--si` and `--block-size=SIZE` over
gnulib's `human.c` (ceiling rounding, one decimal under ten, `1.0K` and not
`1K`), the SIZE grammar whole (base-zero number, the `K`/`kB`/`KiB` suffix
family, the `human-readable` and `si` words), and the
`LS_BLOCK_SIZE > BLOCK_SIZE > BLOCKSIZE > POSIXLY_CORRECT ? 512 : 1024` chain,
which `-h`/`--si`/`--block-size` stop dead and `-k` overrides. `BLOCKSIZE`, `-k`
and `POSIXLY_CORRECT` reach the `-s` column and the `total` line and NOT the
long format's size column, which is coreutils' own split and not an oversight.
Its NAME ORDER is the user's collating sequence since #218 — `strcoll_l` on a
`locale_t` that `substrate/collate.h` resolves from `LC_ALL`/`LC_COLLATE`/
`LC_CTYPE`/`LANG` and caches, falling back to byte order when the system has no
such locale, which is what `/bin/ls` gives under `LC_ALL=C`.
Its SORT WORDS are coreutils' since #221 — `--sort=` over
`none size time version extension name width`, the letters `-v` (gnulib's
`filevercmp`, ported whole in `coreutils/filevercmp.h` — the `~` and dot
priorities, the suffix cut, digit runs numeric), `-X` and `-U`, and
`--group-directories-first`, a partition ahead of whichever sort is on that
`--sort=none` disables and `-r` never flips — the halves reverse, the
directories stay on top. Last sort wins across the letters and the word; every
tie-break collates through #218's one comparator EXCEPT `-v`, whose tie-break
is bytes, coreutils' own pairing. A `-c`, `-u` or `--time=` with no sort and no
long format asked SORTS by that time — ls.c's explicit-time rule, GNU's answer
to a case POSIX leaves open — and the time sorts compare whole timespecs, so
files a loop wrote inside one second still order.
Its QUOTING is gnulib quotearg's since #222 — `--quoting-style=` over
`literal shell shell-always shell-escape shell-escape-always c escape locale
clocale` (`c-maybe` refused, not guessed), the letters `-N -Q -b`,
`--show-control-chars` against `-q` (two stores, as in ls.c: the `?`
substitution runs over the QUOTED bytes), `QUOTING_STYLE` read off the shell
and quietly ignored when junk, and coreutils' alignment pad — an unquoted name
in a partly-quoted block prints one space later in the long and column formats.
The port lives in `coreutils/quoting.h` so tests reach it; names are UTF-8
everywhere (a printable multibyte sequence stays raw, which is gls's UTF-8-
locale answer, not its `LC_ALL=C` one). The TTY DEFAULT is the first reader of
`LESH_LS_G_FLAVOR` (`coreutils/flavor.h`: CMake override, else the host
platform by compiler predefines — gnu means coreutils' shell-escape at a
terminal, bsd means #180's raw bytes with `-q`; both flavours compile and are
asserted in one test binary, the precedent `-G` reuses since #224).
Its TIME STYLES are coreutils' since #223 — `--time-style=` over `full-iso
long-iso iso locale` and the two-line `+FORMAT` (a newline splits old above,
recent below; `%N` is rendered in-house, libc strftime has no nanoseconds),
`--full-time` (one store with `--time-style`, last wins), `TIME_STYLE` read
off the shell and REFUSED when junk under `-l` (coreutils refuses it too —
the quiet-junk rule QUOTING_STYLE follows deliberately does not apply), and
`--time=birth`/`creation` — `st_birthtimespec` here, `statx` parked in
`st_mtim` on Linux (coreutils' own trick), a padded `?` where the filesystem
cannot say. `locale` renders as the traditional pair because the shell sets
no LC_TIME, which is also gls under `LC_ALL=C`; the `posix-` prefix defers to
`POSIXLY_CORRECT` where coreutils asks `hard_locale (LC_TIME)`, the one
deliberate translation. The date column is the one long-format column never
padded by the printer — every named style renders equal widths by
construction and a ragged `+FORMAT` misaligns exactly as gls's does.
Its COLOURS are ls.c's since #224 — `--color[=WHEN]` and `--hyperlink[=WHEN]`
(optional arguments, `arg::optional` in args; bare means always), `LS_COLORS`
parsed VERBATIM (two-letter keys, `*.ext` entries, `ln=target`, the
`\ooo`/`\xHH`/`^X` escape grammar; an unrecognized prefix poisons the whole
variable, quietly), the built-in palette as SGR *indices* into the user's own
terminal palette gated by COLORTERM/dircolors' TERM database, OSC 8 `file://`
URIs with the hostname and RFC 3986 escaping, and `CLICOLOR`/`CLICOLOR_FORCE`
in BOTH flavours with /bin/ls's exact semantics. `-G` itself landed here:
`make_ls_spec<kGFlavor>()` selects the row (`g_row`), gnu `-G` = `--no-group`,
bsd `-G` = `--color=auto`, both tables instantiated and asserted in one test
binary through `probe_ls_g`, and the usage's `-G` line names the flavour. The
palette SOURCE is one seam so #225's LSCOLORS parser is a second parser, not a
rework — and since #228 the seam, both parsers and the extension matcher live
in `substrate/file_palette.h` (`FilePalette*` owns the parser's own tests),
cached on the four variable strings and NEVER on `getenv` (the shell never
syncs exports back to `environ`, #218): `ls` keeps a thin `resolve_palette`
adapter that reads `state.lookup` and hands the strings down, so anything
below leshnici — #229's completion pager first — can wear the same colours.
Colour wraps AFTER quoting and after measurement,
so column widths never see an escape; `--zero` writes `--color=never` as a
companion (ZERO_OPTION's own store), and colour zeroes the tab stop as ls.c
does.

`head` and `tail` take coreutils' whole argument grammar since #178 — `head -n -N`
and `head -c -N` for all but the last N, the `b kB K KiB M MiB G T P E` multiplier
suffixes, `-q`/`-v` header control, `-z` for a NUL delimiter and the obsolete
`head -5` / `tail +5c` forms; `-f` is #179's. A count they cannot READ exits 1
(coreutils' `EXIT_FAILURE`) where an option they cannot read exits 2.
`take`, `extract`, `clipcopy`, `clippaste`, `copyfile` and `copypath` (#418) are
rows whose body is a shell function of lesh's
own (`own_function`; the text is in `src/runtime/functions`): the first call
defines it, and a function, an alias or a program in PATH of that name wins.
_Avoid_: calling a leshnici prompt module a built-in; a template naming one on an
engine without leshnici is refused as an unknown module, like any other name.
Assuming a leshnici builtin runs in a script: it does not until the option is on.
Assuming `ls -G` means one thing: since #224 the letter is the BUILD's
(`kGFlavor`, flavor.h) — gnu drops the group column, bsd is `--color=auto` —
and the usage's `-G` line is what says which binary this is.
Assuming `ls -s` counts 512-byte blocks: it
did until #220 and now counts kibibytes, coreutils' default — `POSIXLY_CORRECT=1`
or `--block-size=512` is the 512, and `-k` is what takes the kibibytes back from
an environment that said otherwise. Assuming the shell calls `setlocale`: it
never has, and #218 deliberately did not make it — a global one would move regex
ranges, ctype and pattern matching all at once, so the collation locale is an
object handed to one comparison instead. Assuming `export LC_COLLATE=…` re-orders
a listing mid-session: it does not reach the builtin, which reads the process
environment the shell started in (raised on #218).

**Prompt** _[lesh]_:
What the shell draws before the line it is about to read, and the engine that
draws it (spec §6.10). HOST STATE, in `src/ui/prompt/` (#170): a prompt is a
function of shell facts — cwd, exit status, job count, elapsed time, the git
branch — and those are the host's to know, so `ui::prompt::engine` lives beside
the session that owns them. leshper takes the rendered BYTES and a pen
(`loop_options::prompt` and `.continuation`) and nothing more. A surface (`left`,
`continuation`) is a list of placements, each a literal, a style or a **module**;
modules are singletons with free placement, and the eight built-in ones are pure
functions of the facts struct while `git` is **leshnici**'s. Configuration is the
`prompt` builtin's template language, or the `lesh_prompt_*` verbs across
`ui/prompt/abi.h`, which resolve the engine through an opaque slot on the
registry. Recalculation is BY CAUSE: a tick re-renders only the item whose
deadline came up.
_Avoid_: calling the engine leshper's; calling `git` a built-in; "PS1" for a
surface.

**Widget** _[lesh]_:
Reserved for a future UI surface a plugin can draw into — panels, pickers,
floating surfaces. Nothing ships under this name yet.
_Avoid_: using "widget" for an **action**, which is zsh's usage and was this
glossary's until #84.

**Action** _[lesh]_:
A named, invocable, rebindable unit of editing behaviour. Built-in actions are
native code; user actions are lesh functions. The only thing that mutates
buffer, cursor or selection, and it runs synchronously, only when invoked.
A key bound with `bind -x` names an action whose whole body asks the **host**
to run a shell function (`lesh_run_shell_function`, #186): the function runs
outside the action, the way an accepted line runs, and what it writes to
`$BUFFER`/`$LBUFFER`/`$RBUFFER`/`$CURSOR` comes back as one `set_buffer` event.
_Avoid_: widget, zsh's word for this — reserved here for future UI surfaces.

**Mode** _[lesh]_:
The named keymap at the base of the stack — emacs, vi_insert, vi_command.
Switching mode swaps the base; **sub-modes** (visual, operator-pending, the
pager) are pushes above it and never change the mode. Not an enum anywhere:
adding a mode is registering keymaps and actions.

**Reactor** _[lesh]_:
A subscriber to editor state-change events that computes derived state —
decorations and proposals — on a **fiber** of its own, sliced by the loop
(#202; it was a helper thread until then). Never mutates buffer,
cursor or selection. The highlighter and the autosuggester are reactors, and both
are the **host**'s (`src/ui/reactors.cpp`, #168 Phase B) because what they compute
is knowledge; they reach the editor through the ABI, the way a Lua reactor would.
What leshper owns is the mechanism — the reactor table, `apply_batch`, the
generation drop rule — and the vocabulary the answers arrive in.
_Avoid_: calling a reactor's work an effect; an **effect** is synchronous and
the loop's own.

**Binding** _[lesh]_:
A language's frontend to the action/reactor ABI: the lesh binding exposes
editor state as shell variables, the Lua binding (later) as a table API. A
binding wraps the one C surface; the ABI itself belongs to no binding.

**Request token** _[lesh]_:
The opaque, generation-bound handle a reactor or provider computes against.
The only mint for results: decorations, proposals and candidates are emitted
through it or not at all, which is what makes applying a stale result
impossible rather than checked.

**Provider** _[lesh]_:
A named lesh subsystem the interactive layer pulls from on demand — the syntax
layer, completer, history store, prompt. The syntax layer is sealed; the other
three are **override points**. All four are the **host**'s (#168 Phase B): they
are named in `ui::provider_bundle` and assembled by the session, and the editor
does not know any of them by name. What the editor knows is one door,
`leshper::host`, which the session fills with an object holding the completer and
the shell's tables; the history store and the prompt never cross that door at all
— the reactors and the prompt engine reach them on the host's own side.
_Avoid_: calling a provider a reactor; reactors are pushed events, providers
are asked. Saying leshper "pulls" a provider — it asks its host, or nothing.

**Override point** _[lesh]_:
A provider whose default implementation user code may replace or wrap, by
supplying it in the bundle the session is built with. Native implementations run
as trusted threads; user-supplied ones run as killable spawned processes, so a
broken override cannot wedge the editor. The replacement happens entirely on the
host's side of the boundary — the editor sees the same one door whichever
implementation is behind it.

**Selection** _[lesh]_:
An anchor position plus an active flag; **the cursor is the head**. The
region is derived — exclusive half-open between anchor and cursor, endpoints
on grapheme boundaries — and shape (charwise, linewise, blockwise) belongs
to the acting mode's projection, never to the type. Emacs, vi visual and
helix all project onto this one pair.
_Avoid_: region as a stored range; mark as a separate synchronized position.

**Proposal** _[lesh]_:
Derived state offered to the user — an autosuggestion, a candidate list. It
becomes a buffer edit only through an accepting action; it never auto-applies.

**Decoration** _[lesh]_:
A namespaced annotation anchored to buffer positions: a highlight span or
virtual text. Survives edits. The one system highlighting and autosuggestions
both render through. Normalized at APPLICATION time, not at render time — nested
spans are resolved into one sorted, disjoint list so the layout walk carries no
scratch — and the normalization itself allocates nothing in the steady state
(#168 Phase B): its sweep buffers are held, not built, and a copy of them starts
empty so a copied **state** compares and costs the same as the original.

**Overlay** _[lesh]_:
A framed box of up to eight rows, emitted by a reactor through
`lesh_emit_overlay` and drawn under (or, with no room there, above) a buffer
position. It is a **decoration** on the emitting reactor's layer, one per
request, and one on screen at a time: the most recently registered reactor
with a non-empty overlay wins. Unlike a span it does NOT survive edits - it is
shown only while the buffer generation and the cursor are the ones it was
computed for, so any edit or cursor move its reactor does not answer hides it.
Esc (`dismiss_overlay`, `lesh_overlay_dismiss`) hides it until the buffer
changes. It never takes a key: Enter and Tab do what they would without it,
and the host takes it off the screen before an accepted line runs. The
`overlay` theme slot is its default pen. lesh ships no producer of its own; a
Lua reactor shows one with `req:overlay`.
_Avoid_: popup, tooltip, a second pager - the pager takes input, the overlay
never does.

**Panel** _[lesh]_ (proposed, ADR-0023, #381):
The one primitive for anything drawn that is not the edit line: a window
config (placement `below`, `above` or `float`; anchor; size constraints;
z-index; focusable; keymap layer), held as data on the registry, over a tree
of content components (box, list, text, input), placed by `lay_out` into rows
the frame owns. The **History picker** and the **Directory picker** are the
`history` and `directories` panels (step 4); the pager's drawing and the
**Overlay** are meant to follow. A focused panel's keymap is
pushed on the **Keymap** stack; the theme owns its pens and its chrome.
_Avoid_: window (Neovim's word, and the terminal's), widget, popup as the
general name - "the popup" is the completion panel's float variant.

**Host** _[lesh]_:
Whatever drives the editor — `src/ui/` in the shell, a fake in a test. It owns
the loop, the terminal, the timers, the reactor fibers and the shell handoff; it owns
**everything the editor is not allowed to know** — the shell's tables, the
history, the syntax, the completion sources, the reactors that use them; and it
sends **events** in and performs the **effects** that come back. The editor never
calls it except through the one interface it declares for exactly that,
`leshper::host` (`host.h`): a borrowed pointer on the registry, answering
`lesh_request_command_kind` and carrying out `want_completion`. A question raised
there is an **effect** value and its answer is an **event** value, the same
vocabulary the deferred half uses, so a question that moves off the host's own
stack later is a change on the host's side and nowhere else.
_Avoid_: calling the host "leshper", or a driver "the editor"; a second interface
between the two — there is one door and it is `leshper::host`.

**Event** _[lesh]_:
The only way into the editor: a closed variant the host constructs and hands to
`step`. A key, a resize, a worker result, a job notice, injected input, a signal,
a paste, a timer expiry. There is no side channel — a new kind of input has
to be argued for by adding an alternative to the variant (`event.h`). `completion_candidates`
is an event type without being a variant alternative, because it answers a
`want_completion` inside the turn that asked rather than arriving at `step`
(`history_entry` answers `want_history` the same way, #253); it
obeys the channel's rules regardless — trivially copyable, and the candidate list
is a pointer into storage the **host** owns and keeps alive until the next
`want_completion` it carries out. Anything an event carries that is not a scalar
is borrowed on the same terms.

**Effect** _[lesh]_:
The only way out of the editor: what one turn of its state machine emits
alongside the new state. A repaint, a worker request, a spawn, an armed or
disarmed timer, a request for completion candidates, and the four that end a
line — accepted, cancelled, end of file, recursive edit. Synchronous, returned as
a value, and carried out by the **host**. Trivially copyable, with one exception:
a `static_assert` per type in `effect.h` says so, because an effect is emitted per
turn and, for a timer, per expiry, and text on the channel travels as a borrowed
view into storage the host owns. `spawn_request` is the exception — it carries an
already-expanded argv and has no producer yet — and `effect.h` names it in the
comment above those assertions, the way `event.h` names
`completion_candidates`. `run_shell_function` (#186, `bind -x`) is the second,
named there too: it carries a function's name once per keypress that is about
to fork. `want_completion` is carried out where it is raised rather
than after the turn, because `lesh_complete` answers a count the same ABI call
reads back; it is the same value type either way. `want_history{generation,
index, fresh}` (#253) is carried out the same way, for the same reason:
`lesh_history_move` stages the entry it gets back in the same call.
_Avoid_: using it for a reactor's output, which is a decoration or proposal
arriving later as an event; a host reaching into the editor for something an
effect should have carried.

**Surface** _[lesh]_:
The grid of styled cells leshper renders into. A blitter turns surfaces into
terminal output; tests assert cell grids, never escape sequences. A repaint
REPLACES the frame on screen rather than appending one (#185): it walks up to
that frame's top row, erases from there down, and paints — and how far up that
is is the **host's** answer, because after a resize a reflowing terminal has
rewrapped the frame and the surface that was painted no longer describes it.
Every row knows which KIND of line it begins (#189): a row a long line wrapped
into is SOFT and the blitter reaches it by writing through the right edge, so
the terminal joins it to the row above as one logical line and rewraps the pair
the way the layout does; a row after a hard newline is a line of its own and is
positioned to. Painting a soft row as a hard one is what left clipped fragments
behind on a shrink and the old top row behind on a grow.
_Avoid_: treating the cursor at repaint time as being at the surface's origin;
that is true only of the first paint of a read. _Avoid_: erasing to end of line
or screen while a wrap is pending — the cursor is still on the last column and
the erase eats the glyph just written.

**Grapheme cluster** _[lesh]_:
What a user calls a character: the unit the cursor rests on, one Backspace deletes,
one `forward-char` crosses. UAX #29 extended grapheme cluster boundaries, computed
against tables lesh generates rather than a library's.
_Avoid_: character, which the shell language uses for a code point (see below);
codepoint, which is one of the several a cluster may hold.

**Character** _[lesh]_:
What `${#x}` counts, `?` and a bracket expression match, the `#`/`%` trims cut
between, and `$CURSOR` counts: one UTF-8 code point, read as UTF-8 whatever the
locale. An invalid byte is one character on its own, and an unfinished but still
viable sequence at the very end of a value is one. One definition,
`grapheme::character_length` (#235, #238); a pattern and a subject that are both
ASCII skip it, since there a byte is a character.
_Avoid_: byte, except for ASCII; grapheme cluster, which is the editor's unit.

**Cluster width** _[lesh]_:
How many terminal cells one grapheme cluster occupies. Not the sum of its
codepoints' widths — that reads a woman-ZWJ-boy emoji as four columns where a
terminal draws two, and leaves the cursor two cells from where the user sees it.
The half of the problem no surveyed Unicode library answers.
_Avoid_: wcwidth, which names the per-codepoint question and gets that answer.

**Width policy** _[lesh]_:
The replaceable object that turns a width class into a column count. Width belongs
to the terminal on the far side of the pty, not to Unicode: East Asian Ambiguous is
one cell or two depending on the locale, and a Unicode 9 terminal disagrees with a
Unicode 17 one about emoji. The tables give the default; the policy is where a
negotiated protocol or a user override lands, without the segmenter changing.
_Avoid_: treating a width as a constant, which is how a redraw drifts.

**Generation** _[lesh]_:
A counter bumped on every buffer mutation. An async result carries the
generation it was computed against; a stale result is dropped, structurally.

**Topic** _[lesh]_:
A source of loop events — `tty`, `signal`, `timer`, `watch`. Four since #202,
which took the `worker` topic with the pool that wrote to it. The loop polls
topics and drains each into events; a topic's file descriptor or deadline
is its implementation detail. A plugin's fd-readable hook is one more topic.
`watch` is one topic over a list of consumers (#247): each registers its own
descriptor and hook, and a readable descriptor runs only its own consumer's hook.
_Avoid_: naming the fd; the topic is what the editor sees.

**Quiesce** _[lesh]_:
Handing the terminal back and parking the **emitters** group before the fork,
plus superseding whatever those fibers had in flight. It used to be parking every
WORKER THREAD at a known-idle point holding no lock — the only thing that made
`fork()` safe in a threaded shell, since the child inherits every other thread's
held locks frozen — and #202 made that structural instead: a lesh process has one
thread, so a fork here is taken from a single-threaded moment by construction.
What parking still buys is F-22's rule, that nothing computes for a line which
has already run and nothing it computed is applied. Resumed after the command is
reaped.

**Fiber** _[lesh]_:
A stackful coroutine in the loop's own `fiber::scheduler` (`src/fiber/`, #198;
minicoro under `third_party/`). Long-lived and never called: it parks on a
channel, the host is the only thing that resumes it, and every yield returns to
the host — there is no fiber call stack (#145). Since #202 every **reactor** has
one, in the `emitters` **group**, and a turn gives each runnable one a slice
before and after the UI part; since #208 EXECUTION has one too, in a lane of its
own, and a turn slices both sets with one mask because they are never runnable at
the same time.
_Avoid_: a fiber per event; calling a fiber; resuming one from inside another.

**Slice** _[lesh]_:
One resume of one fiber: it runs until it yields, parks or returns (#198). The
unit the tick hands out — a turn gives every runnable **emitter** one before the
UI part and one after — and the unit the debug watchdog measures, because a slice
that runs 50 ms without yielding is a frozen terminal. A slice is bounded by the
fiber's OWN cancellation poll and never by the host: there is no preemption.
_Avoid_: "a task", "a job"; and never assume a compute is one slice.

**Emitter** _[lesh]_:
A **reactor** whose output is a function of a buffer state and whose lifetime is
the LINE's: the highlighter and the autosuggester (#145, ADR-0011). Superseded on
every edit, cancelled and parked at accept, alive for the next line. Fed by a
**slot**, so latest-wins is correct for it.
_Avoid_: calling one a worker; "effect" (leshper already uses that for the
editor's outbound commands).

**Observer** _[lesh]_:
A **reactor** that consumes EVENTS rather than buffer states — a line was
accepted — and whose lifetime is the SESSION's: history persistence, and
recording or telemetry plugins later (#145, ADR-0011). Latest-wins is a BUG for
one: it must see every event, in order. Its channel is an ordered `queue<T,N>`,
its group stays runnable through `boundary`, and it has no members yet.
_Avoid_: giving an observer a **slot**; cancelling one on supersede.

**Cooperation** _[lesh]_:
What the runtime wants of whatever is hosting it — `runtime::cooperation`
(`src/runtime/cooperation.h`, #199). Four verbs: `on_command_boundary()`, called
where the executor already polls `g_pending`; `wait_child(pid, flags, status)`
(#208), whose no-op implementation IS `::waitpid`; `await_readable(fd)` (#209),
said by `read` before each blocking read, whose no-op implementation is EMPTY —
which is why neither of those two moved a behaviour; and
`await_deadline(ms, wake_on)` (#179, #217), `tail -f`'s wait, whose no-op IS
`poll(wake_on, n, ms)` and which a caught signal ends early (the interactive host
completes it when it drains a signal byte). `wake_on` is at most two descriptors
(`kMaxWakeDescriptors`: a **Watch** and an output pipe) that end it as soon as
either has something to say, and `ms < 0` is no deadline - the readable-or-deadline
wait, said as a deadline that a descriptor may cut short rather than as a timeout
on `await_readable`, whose promise (the read after it does not block) a timeout
would break. `await_readable` on the interactive host also ends early for
one signal: a Ctrl-C the shell will abandon the command for (#242), so `read`
returns 130. NEVER NULL: `shell_state` starts with a static no-op, so
`lesh -c`, a script, a test and a forked child all cooperate with nobody at the
cost of an indirect call. The name says "cooperation" and never "fibers" on
purpose - the runtime must not learn what is on the other side.
_Avoid_: a null check; a template parameter; naming a scheduler from the runtime;
a `waitpid` anywhere in `src/runtime/` except `reap`'s one line; giving
`await_readable` a return value — a verb that could report an error would put the
host inside `read`'s POSIX behaviour; giving `await_readable` a timeout (#217) -
it would return to a read that blocks; telling `await_deadline`'s caller which
of its ends happened - the caller drains and looks.

**Reap** _[lesh]_:
`tree_walking_executor::reap(pid, flags, &status)`, the runtime's ONE wait (#208).
All seven former direct `waitpid` calls go through it and it is nothing but
`_state.cooperation().wait_child(...)`. `WUNTRACED` stays where the file already
had it: the foreground simple command and the foreground `( )`, which are the two
waits Ctrl-Z can reach.
_Avoid_: adding a wait beside it; a null check; taking `WUNTRACED` off a
foreground wait "for symmetry".

**Block-or-park** _[lesh]_:
`fiber::scheduler::block_or_park(slot, run_blocking, enlist)` — the ONE place in
the tree where "is there a fiber to park" is asked (#208). Null `current()` runs
the blocking thing inline and answers with it; on a fiber it enlists the caller's
`await_slot`, parks, and answers with what the completer stored. Completing from
inside `enlist` means the fiber never parks. `src/fiber/` sees no pid and no fd:
the waiter table is the host's, on the awaiting fiber's own frozen frame.
_Avoid_: a second `current() == nullptr` branch anywhere; putting a pid or an fd
in `src/fiber/`; reaping `-1`.

**Awaiter** _[lesh]_:
One outstanding wait, on the waiting fiber's own frozen frame — a probe
(`bool(void* self, intptr_t& answer)`), the `void*` it reads, the descriptors the
turn's poll set needs (up to two since #217; all `-1` for a child, whose wake is
the SIGCHLD byte), an optional due instant, and the `await_slot`. ONE TABLE FOR EVERY KIND OF WAIT since #211: `event_loop::_awaits`
is a fixed array of eight pointers, `service_awaits()` is the one servicer, and
`awaited()` the one counter. The pid, its flags, the status pointer and the fd
live in the caller's frame, so `src/fiber/` still sees neither.

**Fd interest** _[lesh]_:
One fiber's question about one descriptor, for the length of one wait (#209) — an
`awaiter` whose `fd` is set, appended to the poll set each turn. It is NOT a
topic: nothing drains it, so the byte that ended the wait is still in the kernel
for the waiter's own `::read`. That is also how the tty gets back into the poll
set during `executing`, where #208 took its topic out.
_Avoid_: draining an interest; a `revents` mapping back from the poll set
(`service_awaits` asks per waiter, which is what gives it the enlist probe for
free); waiting on a descriptor `poll` reports POLLNVAL for.

**Watch** _[lesh]_:
`lesh::file_watch` (`src/substrate/file_watch.h`, #217): ONE pollable descriptor
that becomes readable when something a consumer asked about changes on disk -
kqueue `EVFILT_VNODE` on macOS, inotify on Linux. A watch is a SET: files (their
contents and identity, held by the caller's descriptor on macOS and by name on
Linux) and directories (their entries - how a `rename` over a name, which the old
inode never hears, is seen). `drain()` reads to empty and answers which KINDS of
thing happened (`watch_content`, `watch_identity`, `watch_entries`), never which
entry: every consumer re-looks at what it cares about when woken. Edge-triggered,
no thread, no allocation on the drain. It REFUSES a file on a filesystem other
hosts write, so a watch that is established is one that will fire; every refusal
is a degradation the consumer already has (it polls, or re-checks on its next
action). In the substrate because its consumers are in leshnici (`tail -f`, the
first) and ui (the history's watch, #195, which is this class now: the data
directory, and since #248 the append log too).
Not the loop's `watch` **Topic**, which since #247 is a fixed list of up to four
`(fd, hook, consumer)` registrations keyed by the consumer, each consumer owning
its own `file_watch` (one shared instance could not say whose change a drain was
about); today the history's is the only one. And not an **Fd interest**, which
is one wait's question about a descriptor. `tail -f` reaches its watch through
`await_deadline`'s `wake_on`. The git prompt's cache (`git_head_cache`, #247)
holds one too and drains it at each read instead of joining the topic: the
prompt after a `git checkout` can come before any poll, and the prompt is not
repainted while waiting, so a wake would buy nothing. The **directory cache**
(#249) holds two on the same terms, drained at each highlight and Tab.
_Avoid_: per-entry answers from `drain` (own one watch per entry instead); a
watch on a network filesystem; a level-triggered registration; trusting a wake
to say what changed rather than looking.

**Directory cache** _[lesh]_:
`ui::directory_cache` (`src/ui/directory_cache.h`, #249): the `$PATH` directories
and the directories Tab lists, each read once into a sorted listing and kept until
a **Watch** says its entries changed. Its consumers are the completer (`$PATH`
sweep and path listing, by binary search on the typed prefix) and the
highlighter's "is this a command" (`classify_command_name`), so Tab and a keystroke
cost a drain and a few lookups instead of a `readdir`/`stat` per directory.
TWO watches, one per side: a drain says which kinds, never which directory, so a
watch invalidates everything it covers, and the working directory churns where
`$PATH` does not. Drained on use, never a **Topic** consumer (nothing is
repainted at an idle prompt). An entry's kind (directory, symlink, executable)
is `stat`ed once and kept for a COMMAND EPOCH: the session's command boundary
(`refresh_prompt`, the end of every `execute`, `port_call` and `run_function`)
calls `command_boundary()`, which makes every kept kind stale, because no
directory watch hears a `chmod`; the same boundary warms the `$PATH` side so the
cold read is not the next keystroke's. Re-targeted by value: `$PATH` is compared
at each use, and a relative listing remembers the working directory's device and
inode (`cd`). NOT cached: a relative `$PATH` element, a directory no watch can be
established for (network filesystem, out of instances), one over `kMaxRows`
entries; those are read exactly as before. It is not the **Command hash
table**: `hash -r` empties that one, and the command boundary already makes this
one's kinds stale.
_Avoid_: "rehash" as a user-facing step - nothing here needs one; a cached
listing of a directory no watch covers.

**Named directory** _[curated]_:
What `hash -d name=path` gives a name (#444, `src/runtime/zsh_tables.h`): `~name`
in a word is the path, and `%~`, `dirs` and `print -D` write the path as `~name`.
It is looked up before a user of the same name; a scalar parameter holding an
absolute path counts as one without being listed. The sh and bash presets have
none, and bash's `hash -d` forgets a command instead.
_Avoid_: bookmark, directory alias.

**Math function** _[curated]_:
A name `functions -M` lets arithmetic call as `name(args)`; a shell function
does the work (#444, `src/runtime/math_functions.cpp`). The arguments are
evaluated and passed as text, and the answer is the last expression the function
evaluated, not its status. Its body runs in the shell, inside the expansion that
called it, so the no-fork lanes count the call as an effect.
_Avoid_: builtin function, `sin()` and the like (lesh has none of zsh's
`zsh/mathfunc`).

**Command hash table** _[lesh]_:
`runtime::command_hash` (`src/runtime/command_hash.h`, #254): where `$PATH` found
each external command the shell ran, kept on `shell_state` in every shell mode.
The shell fills it before the fork, and the child execs the remembered pathname
first, falling back to the full search when that file has gone. Emptied when
`$PATH`'s VALUE changes (compared at each use), by `hash -r`, and never filled
through a relative `$PATH` element or for a command with a `PATH=` prefix. The
`hash` builtin reads and edits it; `type` reports a name in it as hashed.
_Avoid_: "cache" alone - the **Directory cache** is the interactive host's and a
different thing.

**Group** _[lesh]_:
A scheduler tag, eight of them, that parks a SET of fibers with one bit (#200).
Also called a LANE when the point is which kind of work it holds rather than how
it is parked - #145's word, and the reason `loop.h` calls a reactor's fiber,
slot and storage its `reactor_lane`.
`emitters = 0` are the per-line reactors — the highlighter and the autosuggester,
superseded on every edit and parked at accept; `observers = 1` is reserved for the
session-lived kind (history persistence, telemetry) and has no members yet;
`execution = 2` holds the one execution fiber and is NEVER parked by phase, because
it is what the phase is about (#208). Which of the other groups are runnable is
derived from the **phase** and never written beside it.

**Phase** _[lesh]_:
Where an interactive session is: `editing`, `executing`, `boundary`
(`ui/loop.h`, #202). Written at exactly two places — `quiesce()`, which is the
accept path's park, and `resume_after_execution()`, which runs when `execute`
returns — and the emitters group's bit is written FROM it. Since #208 it also says
what a turn polls: while `executing` the tty and timer topics are OUT of the poll
set, render is suppressed, and the signal topic's events are deferred rather than
dispatched. A deferred SIGINT becomes `cancel_line` at the prompt only if the
shell still has it pending (#241): one the command already answered paints nothing.

**Execution fiber** _[lesh]_:
The fiber an accepted line runs on (#208): `for(;;){ line = inbox.recv();
done.send(shell.execute(line)); }`, in the `execution` lane, 8 MB of reserve stack
(16 under ASan), spawned on the first accepted line and parked on its inbox
between commands. Its point is that `reap` can PARK: the host keeps turning while
a command runs, so the signal topic and the history's watch stay alive — and since
#209 an interactive `read` parks there too, so the loop is live for as long as a
user is willing to think.
_Avoid_: a second one; calling it; assuming a line is one slice — a line with a
foreground command in it is at least two.

**Execution mode** _[lesh]_:
Which of the two ways the host runs an accepted line (`loop_options::execution`,
`LESH_EXECUTION=inline`, #208). `on_a_fiber` is the default; `inline_` runs
`execute` on the host's own stack with `current()` null throughout and every wait a
blocking `::waitpid`, which is the shell exactly as it ran before #208. Both are
first-class and both are covered by `UiLoop*` and `UiPty*`. The inline path is
also what an action's `port_call` and the EXIT trap take regardless of the mode,
because neither has a fiber under it.
_Avoid_: calling `inline_` a fallback in code; branching on the mode below
`event_loop`.

**Slot** _[lesh]_:
A capacity-one conflating channel, `fiber::slot<T>` (`src/fiber/slot.h`, #198).
The UI writes into one per reactor and OVERWRITE IS CANCELLATION: every send bumps
a counter that supersedes every outstanding token, which the reactor reads at its
next cancellation poll. The only channel v1 has; an ordered `queue<T,N>` arrives
with its first customer, which is the `observers` group.

**Shell side** _[lesh]_:
The one owner of shell state — `shell_side::execute` and `port_call` over the
executor (`src/ui/session.cpp`). It executes at accept and runs an action's
shell code, and nothing reads shell state while either is running. It was the
main THREAD serving three latest-wins slots (`execute`, `port_call`,
`highlight`) until #201 deleted them: the loop calls the two verbs, so the
serialization is a call stack rather than a channel. Everything else in the
process is stateless or owns only editor state.
_Avoid_: reading shell state from another thread; a definitions version or
concurrent collection for it — one owner makes both unnecessary (ADR-0011). There
is no other thread to read from since #202.

**Loop** _[lesh]_:
The **host's** poll loop — `src/ui/loop.cpp`, not leshper's (#168): owns editor
state and the tty while editing, waits in `poll` on its topics, and drops any
result whose generation is not current. It runs ON MAIN since #201 (it was a
spawned thread, and `run()` is now what `session::run` calls), which makes the
shell-state reactor a call in place rather than a message. It keeps the previous
frame's INPUT beside the previous frame, so that a resize can re-lay it at the
new size and answer where the terminal has moved that frame's top row to (#185;
`loop_options::assume_reflow` picks the model). Which thread it is on is the
host's private choice; the editor it drives is told nothing about it.

**Replay file** _[lesh]_:
The structured (jsonl) record of every loop input — key events, resize,
signals, worker results with generation and timing — written by the logger's
structured sink when asked. Feeding it back through the editor must reproduce
an equal state; that equality is the N-3 harness.
_Avoid_: a second event serialization for tests; the replay file is the one.

**Kill store** _[lesh]_:
The one keyed store of killed and yanked text. Emacs's kill ring and vi's
unnamed register are the same store under its default key; named registers
and a clipboard-backed key arrive later as views over it.
_Avoid_: clipboard as the primary name — the terminal clipboard is a
possible backing for one key, not the store.

**Keymap** _[lesh]_:
A flat table binding key sequences to action names, keyed by symbolic key
events — never raw bytes; the decoder owns escape sequences exactly once.
First-class data: created, copied, modified, pushed and popped at runtime —
modal input is a stack of keymaps, never a second dispatch system.
_Avoid_: binding a key to another key sequence; a binding names an action,
so vim's map-vs-noremap distinction has nothing to distinguish here.

**Keyboard protocol** _[lesh]_:
The kitty keyboard protocol, a terminal mode like bracketed paste (#278). At
the first prompt the host writes `CSI ? u` with a DA1 `CSI c` behind it and does
not wait. A `CSI ? flags u` answer means the terminal supports it, and a DA1
answer with nothing before it means it does not. The answer is
`event_loop::keyboard_protocol()`: `kitty`, `legacy`, or `unknown` for a
terminal that never answered. On a `kitty` terminal, `enter_raw` pushes flags
1|4 (`CSI > 5 u`) and `leave_raw` and the exit restore pop them, so the flags are
on only while the editor reads and every command gets legacy keys. The decoder
turns `CSI ... u` into the codes legacy bytes already decode to. A modifier stays
on the key only where the legacy encoding lost it: Ctrl-Shift-G is U+0007 with
`shift`, and Ctrl-I is U+0009 with `ctrl`, which is not Tab. When nothing is bound
to such a chord, the keymap falls back to its **legacy spelling**, so existing
bindings keep working. Under the protocol Ctrl-C is a key, not a signal, so the
loop raises SIGINT for it. A line accepted before the answer arrives waits for it
for at most 50 ms after the query; no other line waits. The query goes out only
with nothing typed ahead, and the wait reads one line at most, which then runs at
the next prompt (#500).
_Avoid_: "CSI u mode" for the whole protocol; CSI u is the key encoding,
and the mode is the pushed flags.

**Type-ahead** _[lesh]_:
Keys typed before the shell reads them. They mean what they would have meant to
a shell that was waiting for them, however late it reads them. Keys behind an
accepted line's Enter go to the command (#264): the shell never reads past an
Enter, so they are still in the terminal's queue (#500). Once that queue has wrapped
around its 1,024 bytes, macOS spoils it on the way back to line editing. So with more
than 256 bytes there, or while more keep coming, the command runs without `ICANON`:
`cat` then ends on Ctrl-C and not on Ctrl-D. The first line that finds the queue empty has `ICANON` again.
While the editor reads, VSUSP and
VQUIT are off, so Ctrl-Z and Ctrl-\ are keys that lose no input (#483), and a
Ctrl-Z behind an Enter stops the first job of that line, before it has read
anything. The driver drops what was typed between the two, as in zsh; what is
typed behind the Ctrl-Z stays for the next prompt. Once the line runs the driver
makes signals again: a Ctrl-Z or Ctrl-\ that comes when no job has the terminal
goes to the line's next job, and is forgotten when there is none. Ctrl-C keeps its signal and
the driver's flush: what was typed before it is cancelled, and what is typed
behind it is kept. That includes an Enter the shell had not read yet, whose
command never runs, with `$?` 130. `NOFLSH` would keep those bytes but not where
the Ctrl-C stood among them, and the shell could no longer tell `foo^Cbar` Enter
from `foobar` Enter Ctrl-C. Under the keyboard protocol the flags go off as soon
as the Enter is read. A key the terminal encoded before it heard of that is no
signal for the command: unless the command reads it, it is that key again at the
next prompt.
_Avoid_: "input queue" for it; part of it is already read.

**Capability probe** _[lesh]_:
The one write of terminal queries at the first interactive prompt (#410):
OSC 10/11, XTVERSION `CSI > 0 q`, DA2 `CSI > c`, DECRQM for 2027, 2031, 1004,
1006 and 2026, the kitty query `CSI ? u`, and DA1 `CSI c` last, because
terminals answer in the order asked. Nothing waits for it. The decoder reads
the replies like keys, and `ui::terminal_caps` turns them into a **host**
(Rex, Ghostty, kitty, iTerm2, WezTerm, other) and a yes/no/unknown per feature.
Until the replies arrive the caps are the environment's, every feature is
`unknown`, and an `unknown` feature is not used. The host and whether it draws
24-bit colour reach every extension builtin through the builtin context.
_Avoid_: "terminal detection" for the environment sniffing alone; the probe is
the terminal answering for itself.

**Mode stack** _[lesh]_:
`ui::mode_stack` (#410), the one owner of every terminal mode the editor turns
on: bracketed paste, the kitty flags, focus, mouse, 2027, application
cursor/keypad, the alternate screen, plus the cursor shape and the
synchronized-output end marker. `enter` writes the wanted modes in a fixed
order, and `leave` writes all their resets in one write before any command
gets the terminal, which also covers `exec` and Ctrl-Z. The same restore bytes
go to the exit path and the fatal-signal handler, and only the process that
armed them writes them.
_Avoid_: writing a mode's set sequence anywhere else; a mode the stack does not
know is a mode nothing restores.

**Bind** _[lesh]_:
The builtin that edits keymaps from shell code: `bind KEYS ACTION`, `bind -m
KEYMAP`, `bind -N`, `bind -l` (#117), `bind -a` and `bind -r` (#256), and `bind -x KEYS FUNCTION` (#186), which
binds KEYS to run a shell function with the terminal, bash's spelling of zsh's
`zle -N` + `bindkey`. The function is looked up when the key is pressed, not
when it is bound. While it runs, `$BUFFER`, `$LBUFFER`, `$RBUFFER` and `$CURSOR`
(characters, zsh's unit) read and write the line through the **editor
console**; outside it they are unset and a write is refused ("not editing").
Every row of `bind`'s listing is the operands that rebuild it, so a `-x`
binding lists as `-x KEYS FUNCTION`. A TUI the function runs inside `$( )`
reads the terminal, because a command substitution's child stays in the
shell's process group, the terminal's foreground group, as in zsh (#237).
`bind -a` (#256) writes every action name, sorted, one per line: zsh's
`zle -la`, bash's `bind -l` and fish's `bind -f`. `-l` was already zsh's
keymap listing, and bash's `-f` reads a file, so the letter is `-a` for
"actions". A `-x` function's action is listed under the function's name.
`bind [-m KEYMAP] -r KEYS...` (#256) is zsh's `bindkey -r`: it removes exactly
those sequences, keeps any longer binding they prefix, and answers 0 for a
sequence nothing binds, as zsh, bash and fish all do. The key then resolves as
any unbound key: a printable in emacs types itself through the `self_insert`
floor (zsh's emacs map binds printables, so there it becomes `undefined-key`),
and in opaque vi command mode it is swallowed.
_Avoid_: calling a `-x` binding a widget; the function is shell code the host
runs, and the action that asks for it is the only editor part.

**leshper builtin** _[lesh]_:
The door from shell code to the editor's own actions (#186), zsh's `zle VERB`:
`leshper accept-line` and `leshper reset-prompt`, and nothing else yet. It works
only inside a function run by a `bind -x` key; anywhere else it reports "not
editing". A verb is queued on the **editor console** by its registry action name
and runs when the function returns, after the buffer writes land, so
`accept-line` accepts the function's final buffer the way Enter would, with a
history entry. `reset-prompt` is accepted and does nothing extra, because the
prompt is re-evaluated and repainted after every bound function anyway.
_Avoid_: calling the verbs widgets, and expecting `accept-line` to run the line
at the moment it is called; zsh does not either.

**Autosuggestion** _[lesh]_:
The greyed-out completion of the current line drawn from history.
_Avoid_: hint, which was replxx's word and left with replxx (#28).

**Shared history** _[lesh]_:
Every running session reads every other session's commands as they are
written (#248), and ranks its OWN first (owner, 2026-12-16). Ingestion: the
store's **Watch** holds the append log beside the data directory, so a
sibling's append wakes `store::drain_watch`, which reads only the bytes past
the last whole frame it took. A log that shrank or changed inode, or a
`history.data` that changed (a vacuum renames one, then truncates the log),
is re-read from zero. A wake that finds nothing new is two `stat`s and no
allocation. Ranking is the ORDER OF TIERS in the merge walk, never a sort or
a scan: this session's items since its last vacuum, then its OWN ARCHIVE
(the items its vacuums moved into the blob), then the other sessions' log
frames newest first, then the blob. A command line shows once, at its
highest-ranked occurrence, so a line this session ever ran stays in the own
tiers however recently a sibling ran it too. The autosuggester, any search
over the store, Up/Down (#253) and Ctrl-R's **History picker** (#251) inherit
the order.
_Avoid_: re-reading the whole log on a wake; telling own from foreign by
scanning the blob for `session_id`; calling a sibling's command "imported" -
nothing is copied into this session's own tiers.

**History walk** _[lesh]_:
What Up and Down step through (#253). Up and Down are zsh's
`up-line-or-history` / `down-line-or-history`: in a multi-line buffer they
move between lines, and only from the first line (the last, for Down) do they
step into the history. vi command mode's `k`/`j` do the same, landing on the
last character. The order is the **Shared history** order: this session's
commands first, then other sessions' by recency. The EDITOR holds the
position, the draft (the line being typed before the first Up, put back with
the cursor at its end when Down walks past the newest entry) and the
generation the last move left; the HOST holds one snapshot of the store,
taken at the walk's first Up (`want_history.fresh`) and kept until the line is
edited or accepted, so a sibling's command that arrives mid-walk never shifts
the next Up. An edit (any other generation, an undo included) ends the walk
and the edited line becomes the next walk's draft, which is fish's behaviour;
zsh keeps the edit in the walk instead. A step is an index into what the
host's cursor has already yielded, or one more entry from it - never a walk
of the store. Every entry shows once (#248's rule), so there are no
consecutive duplicates to skip.
_Avoid_: calling it a search - that is the **History picker**, and vi command
mode's `<C-r>` is still redo; re-walking the store per keypress.

**History picker** _[lesh]_:
Emacs `<C-r>` (#251): a ten-row list under the prompt, with the query on the
edit line and the buffer untouched until the picker closes. It is the
`history` **Panel** (ADR-0023 step 4), opened by the `history_search` action
with its option set, and its keymap is `history`, a copy of `picker` (zsh's
`isearch`). The query opens as the current line. Its words are split on
spaces and every word must appear as a substring, in any order; a word with an
uppercase letter is case-sensitive and the rest are not (fzf's per-word smart
case, which atuin also follows). A paste types into the query at its cursor, a
line break as a space. Up/Down and `<C-p>`/`<C-n>` move the selection;
Enter puts the selection on the line and runs it, Tab and Right put it on the
line to edit, Esc and `<C-g>` leave the line as it was. `<C-r>` again cycles
the FILTER: global (the **Shared history** order, own first), session (this
session's commands only) and directory (entries whose recorded cwd is the
logical `$PWD`). The header names the filter and shows `N/T`. The EDITOR owns
the query, the filter number, the selection and the ten-row window; the HOST
owns the matches, answering `want_picker` synchronously from one snapshot
taken when the picker opens (`fresh`), as the **History walk** does. A longer
query narrows the previous answer, Backspace returns to an answer already
computed, and a warm keystroke allocates nothing. vi modes leave `<C-r>`
alone: zsh 5.9's viins binds it to redisplay, fish 4.9's vi insert leaves it
unbound, and vi command mode's is redo.
_Avoid_: calling it the pager (it shares neither the pager's state nor its
keymap); expecting the directory filter to find a command whose newest run was
elsewhere - one entry is kept per command line, with that run's cwd.

**Config conversion** _[lesh]_:
`leshper convert [file]` (#412, `src/ui/convert.{h,cpp}`) writes a zsh or sh
config as an init.lua plus its **companions**, the shell files that hold lines
with no exact Lua. Nothing moves: each run of such lines is one companion,
sourced where the run stood, or, when it is short and no error in it can end the
file, text in `lesh.cmd` there. From a line that can end the file or change how
later lines read, the rest is one companion. The report names, never quotes.
_Avoid_: calling it a translator of scripts; reading a file it was not given.

**History import** _[lesh]_:
`leshper import atuin [path]` (#251) copies atuin's history into lesh's: one
record per command line with its newest run's time, cwd, exit status and
session, entered through an ordinary vacuum so it ranks with the other
sessions. A row lesh already holds at that time or later is skipped, so a
second run imports nothing. Each imported record ranks by its own time, so
past the history cap the genuinely oldest go whichever history they came
from, and the summary counts what was kept. atuin's `history.db` is read by a
minimal SQLite reader that opens the database and its `-wal` read-only and
creates nothing beside them. atuin's duration is dropped: `history.fbs` has
no field for it.
_Avoid_: calling it sync (#255); expecting imported commands to rank as this
session's own.

**Visit** _[lesh]_:
One change of an interactive session's logical `$PWD`, seen at the command
boundary (`refresh_prompt`), which scores one in the **Directory store** (#251).
zoxide's `--hook pwd` as bash runs it: `cd`, `z`, a sourced script or a bound
function that moved all count once, the directory a shell starts in does not,
and `$HOME` is removed rather than ranked. A line that passes THROUGH
directories (`cd a; cd b`) scores only where it ended, where zsh's `chpwd` hook
would score both.
_Avoid_: deriving visits from history entries' `cwd` - a command run in a
directory is not a visit to it.

**Directory store** _[lesh]_:
`ui::history::directory_store` (`src/ui/history/directories.h`, #251): zoxide's
database, kept by lesh. Ranks, frecency, aging, keyword matching and the lazy
drop are zoxide 0.11's to the constant, so an imported database keeps its
meaning. Its file is `directories.log` beside the history, in the history's
frame format, appended under the history's lock and shared live the same way:
each append reads the log's tail, so every terminal folds every visit in file
order and holds the same ranks. Frames are visits, imports (merged by max, so
`leshper import zoxide` twice changes nothing) and removals; a log far longer
than its table is compacted into one import frame per directory, followed
verbatim by any frame of another version, which an older lesh never erases.
`z` and `zi` ask it through `runtime::directory_console`, which only an
interactive session installs.
_Avoid_: calling it the history, or a cache - it is the only place the ranks
live.

**Directory picker** _[lesh]_:
`zi [WORD...]` (#251): the **History picker**'s list over the **Directory
store**, opened by a command: the `directories` **Panel**, under the `picker`
keymap. The header says `dirs`; the rows are the store's
existing directories, best first, snapshotted once per `zi`; WORD... is the
initial query, matched by `z`'s keyword rule as it is typed. Enter cds (a
**Visit**, as any `cd` is), and so do Tab and Right, since there is no line
to edit a directory onto. Esc and `<C-g>` leave the directory alone and answer
1, Ctrl-C answers the interrupted line's 130, and words that match nothing
end `zi` at once with "no match found" (zoxide's `--exit-0`). The list is a
NESTED READ: the builtin waits inside its command while the loop draws the
picker and reads keys, then gets the answer back from the host, never from
the buffer. So `zi && make` makes in the picked directory. Keys typed ahead
are read in order, as they would be from the terminal: the keys after `zi`'s
Enter go to the list, as they go to fzf in zoxide's `zi`, and the keys after the
key that closed it go to the prompt after `zi` returns. `directory_picker`
is the same thing as a key, bound to nothing (`bind '<M-c>' directory_picker`):
it keeps the line being typed and adds nothing to the history. With no terminal
to draw on (`$(zi)`, a pipeline stage, a script) `zi` says so and answers 1.
_Avoid_: expecting fzf's fuzzy match - the words are zoxide's keywords, in
order, the last one in the last path component.

**Capability surface** _[lesh]_:
The flat C ABI a plugin is written against. Everything a plugin can do, and nothing
that requires C++ types or pointers into the arena.

**Lua runtime** _[lesh]_:
The process's one `lua_State` (`src/lua/`, #258, ADR-0012). The session owns it,
and it is created on first use: a shell without an init.lua never creates one.
Every entry is a protected call, so a Lua error is one `lesh: file:line: msg`
line and never ends the shell. It runs on the host stack only, for now.
_Avoid_: "the interpreter" when the shell's own executor is also in the sentence.

**Env file** _[lesh]_:
`${XDG_CONFIG_HOME:-~/.config}/lesh/env` (#355, ADR-0027): shell code every lesh
in the lesh preset reads first, a script and `-c` too, for PATH and exports. zsh's
`.zshenv` role. `lesh -f` skips it.
_Avoid_: "the rc" for it; `$ENV`, which names the shell rc.

**init.lua** _[lesh]_:
`${XDG_CONFIG_HOME:-~/.config}/lesh/init.lua`, the Lua config an interactive
shell runs after its **shell rc** (`$ENV`, else `~/.leshrc`). When both exist,
both run, init.lua last. Its modules live in `<config>/lua/`, and `require`
searches nowhere else.
_Avoid_: "the rc" for init.lua; the rc is the shell file.

**Bytecode cache** _[lesh]_:
`${XDG_CACHE_HOME:-~/.cache}/lesh/luac/`: one entry per chunk, a header (LuaJIT
build id, source size, source mtime in seconds and nanoseconds, source path)
followed by bytecode with its line info. A hit skips the parser, and any mismatch is a
miss. Written by temp file and rename. A cache directory that cannot be written
means the chunk runs uncached, silently. `require`'s entries are keyed by
module name and record what the name resolved to.

**Lazy binding** _[lesh]_:
A `lesh.<name>` submodule built the first time a script reads it, through the
`lesh` table's `__index`, and stored so the next read is a plain table read
(ADR-0006).

**`lesh.var` / `lesh.env`** _[lesh]_:
`lesh.var` is every shell variable; writing one is `NAME=value` and leaves its
export flag alone. `lesh.env` is the environment: it reads only exported
names, and writing one is `export NAME=value`. Nil or `false` unsets either.
Each has a table form, `lesh.var{ NAME = value, ... }`, that is one
**crossing** (#276), as do `lesh.opt{}` and `lesh.alias{}`, which writes the
alias table without the parser.

**Shell-state verb** _[lesh]_:
A C ABI verb over the shell's own tables (`src/runtime/abi.h`, #276):
`lesh_option_*`, `lesh_var_*`, `lesh_env_*`, `lesh_alias_*`, `lesh_report`. The
setters are batches: parallel arrays of names and values, a count, and one
status per entry, so a table form is one call. Strings cross as borrowed
(pointer, length) views and are copied once, into the entry that keeps them.

**Origin** _[lesh]_:
The file:line of the Lua statement that last wrote a variable, alias or option
(#276), kept on the entry for introspection (#277). The file name is interned
once per shell. A shell write leaves an origin alone.

**Cost class** _[lesh]_:
How often lesh calls a Lua function, or how often it is meant to be called, and
so what it may spend (ADR-0013). Four: **config-time** (while init.lua loads;
lesh's side allocates only what it stores, one allocation per stored value at
most), **per-command** (once per accepted line), **per-prompt** (once per render)
and **per-keystroke** (once per key or buffer change, with the buffer passed as a
borrowed view). The last three allocate nothing on lesh's side once warm. Every function in
`docs/lua/reference.md` names one.

**Crossing** _[lesh]_:
One transition from Lua into lesh's native code, a `lua_CFunction` call; each
one reaches exactly one verb, and `lesh::runtime::abi_crossings()` counts them.
With the JIT off, crossings are the cost a config pays, so every
setter's table form (`lesh.opt{...}`) is one crossing for the whole table.
_Avoid_: "call" when the question is how many times Lua reached the shell; a Lua
function calling another Lua function is not a crossing.

**`lesh.api` / `lesh.*`** _[lesh]_:
The two layers of the Lua surface (ADR-0013), Neovim's `vim.api` and `vim.*`.
`lesh.api` binds the C ABI one function per verb, `lesh_` dropped, as thin
`lua_CFunction`s (measured faster than FFI calls with the JIT off, #276), with
the ABI's 0-based offsets; it only grows. `lesh.*` is
the ergonomic layer written in Lua on top of it: tables, 1-based indices, table
forms, warnings and provenance, versioned by `lesh.version.api`.
_Avoid_: "the binding" for `lesh.*` alone; the **binding** is both layers.

**Lua action** _[lesh]_:
An **action** registered from Lua with `lesh.action{ name, desc, run }`. It
shares one namespace with the built-in actions, so keymaps, `bind` and a future
command palette name either the same way, and registering a built-in's name
replaces it with `.name` left pointing at the original. `run` receives a
borrowed view of the buffer and its edits commit as one undo step.
_Avoid_: "Lua callback" for one; a callback is anything Lua hands lesh to call,
and an action is the named, bindable kind.

**Key code** _[lesh]_:
One integer naming a key with its modifiers (#259): the base key in the low
bits, `shift`, `alt`, `ctrl` and `super` as flags above, each with a guard bit
that catches a modifier added twice. `lesh.keys` (`K`) holds the base keys and
modifiers and `K(...)` ORs them; strings like `"ctrl+g"` are parsed into the same
integer at config time. A **key class** (`any_digit`, `any_letter`) is a code
that matches a set of keys, as the last key of a sequence only, and only after
an exact binding missed.
_Avoid_: "keybinding string" for the key itself; a string is sugar for a code.

**Lua-bound key** _[lesh]_:
A key bound to a Lua function. It runs as a coroutine on the host; `lesh.run`
inside it suspends it while the editor keeps reading keys, and it resumes with
the result through the internal `lua_resume` action. Each run is timed, and one
that holds the line past `LESH_KEY_BLOCK_WARN_MS` warns once.
_Avoid_: "async binding"; the binding is ordinary code that may suspend once
per `lesh.run`.

**Hook** _[lesh]_:
A function the session calls at a shell event (#260): `preexec` before an
accepted line runs, `precmd` before each prompt (the first one too), `chpwd`
when a line moved the working directory, `exit` before the shell tears down. A
Lua hook is a `lesh_hook_add` subscription made by `lesh.on`; a **hook
function** is a shell function of the same name (`precmd() { ...; }`), zsh's
form, which runs first, followed by each function its **hook Array**
(`precmd_functions`, `preexec_functions`, `chpwd_functions`,
`periodic_functions`, `zshexit_functions`; #368) names, in order - the Arrays
add-zsh-hook writes. The shell function and its Array are zsh's, so `chpwd`
runs from `cd` itself, in a script too, and `zshexit` when the main shell
exits; the Lua `chpwd` event still fires at the boundary, once per line. With
nothing subscribed, no function defined and no hook Array written, an event
site costs one flag check. A Lua hook owns one event table, refreshed in
place for each call; its first error is printed and later ones are counted.
_Avoid_: "callback" for a hook; a hook is the subscription, not the function.

**Command lane** _[lesh]_:
Where commands run: the execution fiber in the default mode, the host's own
stack with `LESH_EXECUTION=inline`. Hooks and **Lua builtins** run on it, so
waiting there (`lesh.run`, a hook function's command) holds the line the way a
command does and nothing else.
_Avoid_: "background" for it; the lane is the foreground.

**Lua builtin** _[lesh]_:
A builtin whose body is a Lua function, registered with `lesh.builtin` (#260)
through `lesh_builtin_register`. It is a row in the extension table that
**leshnici**'s builtins sit in, ahead of a shipped row of the same name, so it
is visible only where those are (`set -o leshnici`, on in interactive shells).
One C trampoline serves every one, dispatching on `argv[0]`. A core builtin's
name is refused. Its output is written to the builtin's file descriptors and
flushed before it returns, and `io.read`, `io.lines()` and `io.stdin` read its
fd 0 (#388), so it works in pipelines and `$( )`.

**Prompt module (Lua)** _[lesh]_:
A prompt **module** whose render is a Lua function, registered with
`lesh.prompt.module` (#260). It is called at most once per render (the
per-render memo), receives `{ status, arg }`, and may not fork or wait:
`lesh.run` and `lesh.cmd` raise inside one. Its first error is printed, and
an erroring module renders empty.

**Style value** _[lesh]_:
One integer naming a style (#260): since #284 the parts packed, `attrs +
fg * 2^7 + bg * 2^32`, with 0 for none. `lesh.styles` (`S`) holds the sixteen
named colours, `S.fg(n)`, `S.hex(rgb)`, `S.bg(style)` and the attributes;
`S(...)` merges its arguments by arithmetic (a later colour wins, attributes
OR). A truecolour background does not fit in 53 bits, so that style alone is an
interned id. A style string (`"cyan.bold"`) is parsed once and kept.

**Typed prompt** _[lesh]_:
A prompt built from values (#260): `lesh.prompt(...)` takes segments as
varargs (`P.path(style)`, `P.char(normal, root, style)`, `P.group(...)`, a Lua
module's constructor, a string as plain text) and returns one value;
`lesh.prompt.set(main[, continuation])` hands both to the engine in one crossing
(`lesh_prompt_set_surfaces`), which compiles them through the same builder a
template reaches, without writing or parsing a template string. A string passed
to `set` is a template, compiled once. No value is a table (#284): a leaf
(`P.path(s)`) is a number and an aggregate (`P.group`, `P(...)`) is a handle to
records on **the scratch stack**, released by the `set` that reads them.

**Scratch stack** _[lesh]_:
One Lua array the builder APIs share (#284; the typed prompt is the first),
made once and never replaced. A builder writes records to it and returns an
integer handle carrying the record's position and a generation. A set
releases everything its coroutine built, passed to it or not, and moves the
generation on, so a handle used after its records were released raises instead
of naming other records. While records are unconsumed the build belongs to one
coroutine. ADR-0013 holds the contract.

**`char` module** _[lesh]_:
The built-in prompt module for the prompt character (#260): its normal text, or
its root text when the effective uid is 0. The engine reads `geteuid()` once,
when it is built. In a template the type slot holds both texts,
`{char:blue.bold:» #}`.

**The floor** _[lesh]_:
The POSIX language lesh conforms to. Contrasted with **the curated layer**, the
zsh-inspired features admitted on top by explicit decision.

**Reference shell** _[lesh]_:
The shell a differential test compares against. dash is authoritative for the floor;
zsh only for the curated layer.

**Divergence** _[lesh]_:
A place lesh deliberately answers differently from the reference shell. Written down
in ADR-0001, excluded from the differential comparison — dash cannot be the
expectation of a case that exists because lesh differs — and carried as a
`[divergence: ...]` case that states its own expected output. Counted in its own
tally, so **known-fail** means only a gap not yet implemented.
_Avoid_: "known failure" and "xfail" for one, which is what conflating the two cost:
a score that could not tell "we chose this" from "we have not built this".

**Shell under test** _[lesh]_:
Whichever shell a differential case is currently running in — lesh in one half of a
comparison, the reference shell in the other. Named `$TESTEE` in a case's
environment, absolute, so a case may re-invoke it with arbitrary argv and the
comparison stays lesh-invoking-lesh against dash-invoking-dash.
_Avoid_: "testee" on its own, which does not say under test of what; and "the shell"
in a case that re-invokes, where it names two different processes.

**Strangler** _[lesh]_:
The migration in which the new implementation is built beside the old parser
and driven to parity before the old one is deleted.
