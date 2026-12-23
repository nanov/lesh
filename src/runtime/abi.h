#ifndef LESH_RUNTIME_ABI_H
#define LESH_RUNTIME_ABI_H

/* The shell-state verbs (#276, ADR-0013): options, variables, the environment
 * and aliases, as flat C on the same boundary as leshper/abi.h and
 * ui/prompt/abi.h, under the same rules - one status space
 * (substrate/abi_status.h), copy-in and copy-out, lists as a pointer and a
 * count, additive growth only. Lua reaches them through the FFI function table
 * (src/lua/bindings.cpp), never `ffi.C`; any other binding may call them
 * directly.
 *
 * BATCHES ARE THE SHAPE. Every setter takes PARALLEL ARRAYS - names, their
 * lengths, values, their lengths - and a count, and writes one status per
 * entry into `status` (which has `count` slots), so a
 * Lua table form is one call however many names it holds - one CROSSING - and
 * an unknown name is reported for its own entry while the rest apply. A setter
 * returns how many entries did not apply (zero when all did), or
 * LESH_ERR_INVAL for a malformed call (a null handle; a null array or status
 * with a nonzero count), which applies nothing. Arrays of scalars rather than
 * of structs because that is what an FFI fills cheapest: with the JIT off,
 * LuaJIT writes `names[i] = s` straight into the array, while touching a field
 * of `entries[i]` first boxes a reference to the element.
 *
 * STRINGS ARE BORROWED VIEWS: a pointer and a length, not NUL-terminated, read
 * during the call only. The shell copies each one once, into the entry that
 * keeps it. A setter reserves room for `count` new entries in one step and
 * builds nothing temporary: no allocation for the crossing itself, at most one
 * per stored value, and none for re-setting an existing name to a value that
 * fits in the storage it has.
 *
 * ORIGIN. Every setter takes the file:line the write came from, recorded on
 * each entry it writes for introspection (#277). NULL is "no origin".
 *
 * Getters follow leshper/abi.h's copy-out convention: `out` with `capacity`
 * bytes, the length written to `*length_out` - and LESH_ERR_TOOSMALL, with the
 * length still written, when it does not fit. `out` may be NULL when
 * `capacity` is 0.
 *
 * THREADING: the loop thread, and never re-entrantly from inside a shell
 * command a verb is running - none of these runs one. The hook and builtin
 * verbs (#260) register callbacks that the shell CALLS: a hook at its event
 * site, a builtin from the command search. Registering is config time. */

#include "substrate/abi_status.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The shell's state. Long-lived: valid for as long as the shell. */
typedef struct lesh_shell lesh_shell;

/* Where a write came from: a file name (borrowed, interned by the shell) and a
 * 1-based line. */
typedef struct lesh_origin {
	const char* file;
	size_t file_len;
	uint32_t line;
} lesh_origin;

/* --- options -------------------------------------------------------------- */

/* EVERY OPTION `setopt` OR `set -o` NAMES (#415), by zsh's rules: case and
 * underscores do not count, and a `no` in front turns an option around
 * unless the whole word is an option (`nomatch`, `notify`). A `set -o` name
 * spelled exactly is looked up first. */

/* `*enable_out` is 0 or 1. LESH_ERR_NOTFOUND for a name no option has.
 * `sound` reads as on only where it is set AND the platform can play,
 * which runs the sound engine's one-time detection (#416). */
int32_t lesh_option_get(lesh_shell* shell, const char* name, size_t name_len,
                        int32_t* enable_out);

/* `enable[i]` is 0 or 1. Per entry: LESH_OK; LESH_ERR_NOTFOUND for an
 * unknown name; LESH_ERR_REFUSED for an option zsh will not change
 * (`interactive`, ...) and for turning `sound` on where there is no audio
 * device (#416). Nothing changed for a failed entry. */
int32_t lesh_option_set(lesh_shell* shell, const char* const* names, const size_t* name_lens,
                        const int32_t* enable, size_t count, const lesh_origin* origin,
                        int32_t* status);

/* The `index`th option name (0-based): `set -o`'s long names in its order,
 * then every other row `setopt` knows, in zsh's order. LESH_ERR_NOTFOUND past
 * the last. For did-you-mean, and for listing. */
int32_t lesh_option_name(lesh_shell* shell, size_t index, char* out, size_t capacity,
                         size_t* length_out);

/* --- variables and the environment --------------------------------------- */

/* A shell variable's value. LESH_ERR_NOTFOUND when unset. An Array (#283)
 * reads as its elements joined by one space; setting the name replaces it with
 * a scalar. */
int32_t lesh_var_get(lesh_shell* shell, const char* name, size_t name_len, char* out,
                     size_t capacity, size_t* length_out);

/* `values[i] == NULL` unsets the name (`value_lens[i]` is then unread).
 *
 * Sets or unsets shell variables, leaving each one's export flag as it was.
 * Per entry: LESH_OK; LESH_ERR_INVAL for a name that is not a shell name;
 * LESH_ERR_REFUSED for a readonly variable (or a line-editor variable outside a
 * bound function). Unsetting a name that is not set is LESH_OK, as `unset`. */
int32_t lesh_var_set(lesh_shell* shell, const char* const* names, const size_t* name_lens,
                     const char* const* values, const size_t* value_lens, size_t count,
                     const lesh_origin* origin, int32_t* status);

/* An EXPORTED variable's value. LESH_ERR_NOTFOUND when unset or not exported. */
int32_t lesh_env_get(lesh_shell* shell, const char* name, size_t name_len, char* out,
                     size_t capacity, size_t* length_out);

/* `export NAME=value` per entry, or unset; statuses as lesh_var_set. */
int32_t lesh_env_set(lesh_shell* shell, const char* const* names, const size_t* name_lens,
                     const char* const* values, const size_t* value_lens, size_t count,
                     const lesh_origin* origin, int32_t* status);

/* --- aliases -------------------------------------------------------------- */

/* An alias's value. LESH_ERR_NOTFOUND when there is none. */
int32_t lesh_alias_get(lesh_shell* shell, const char* name, size_t name_len, char* out,
                       size_t capacity, size_t* length_out);

/* Defines or removes (`values[i] == NULL`) aliases, straight into the table `alias` uses - no parser.
 * Per entry: LESH_OK; LESH_ERR_INVAL for an empty name or one holding `=`;
 * LESH_ERR_NOTFOUND for removing an alias that does not exist. */
int32_t lesh_alias_set(lesh_shell* shell, const char* const* names, const size_t* name_lens,
                       const char* const* values, const size_t* value_lens, size_t count,
                       const lesh_origin* origin, int32_t* status);

/* --- hooks (#260) --------------------------------------------------------- */

/* The events, zsh's names. Numbered for the verbs; `lesh_hook_event_id` and
 * `lesh_hook_event_name` translate. New events arrive as new numbers. */
#define LESH_HOOK_PREEXEC 0u /* an accepted line is about to run */
#define LESH_HOOK_PRECMD 1u  /* before a prompt, after the line ran */
#define LESH_HOOK_CHPWD 2u   /* the working directory changed */
#define LESH_HOOK_EXIT 3u    /* the shell is about to tear down */
#define LESH_HOOK_TERM_CAPS 4u    /* the terminal answered the probe (#410) */
#define LESH_HOOK_COLOR_SCHEME 5u /* the terminal switched light/dark (#410) */
#define LESH_HOOK_FOCUS 6u        /* the terminal gained or lost focus (#410) */

/* One event, BORROWED: every pointer is valid during the call only. Only the
 * fields the event names are set; the rest are zero.
 *   preexec  `line`, `line_len`: the line as accepted
 *   precmd   `status`: `$?`; `duration_ms`: how long the line ran
 *   chpwd    `old_dir`, `new_dir`: the logical `$PWD` before and after
 *   exit     `status`: what the shell is about to exit with
 *   term_caps     nothing: the answer is the host's to read
 *   color_scheme  `status`: 1 dark, 2 light (DSR 997's own numbers)
 *   focus         `status`: 1 focused (CSI I), 2 not (CSI O)
 * Frozen at birth, as every struct on this boundary: a new field is a new
 * verb's struct, never an appended one. */
typedef struct lesh_hook_event {
	uint32_t event;
	int32_t status;
	uint64_t duration_ms;
	const char* line;
	size_t line_len;
	const char* old_dir;
	size_t old_dir_len;
	const char* new_dir;
	size_t new_dir_len;
} lesh_hook_event;

/* A subscriber. It runs on the command lane - the execution fiber, or the
 * host's stack before and after the loop - where waiting is allowed. */
typedef void (*lesh_hook_fn)(lesh_shell* shell, const lesh_hook_event* event, void* userdata);

/* Subscribes `fn` to `event`; `*id_out` is the handle `lesh_hook_remove`
 * takes. Subscribers run in the order they subscribed. LESH_ERR_NOTFOUND for
 * an event this shell does not have; LESH_ERR_INVAL for a null `fn` or
 * `id_out`. A subscriber may subscribe or remove others, and itself, while it
 * runs: a removed one is not called again, an added one from the next event. */
int32_t lesh_hook_add(lesh_shell* shell, uint32_t event, lesh_hook_fn fn, void* userdata,
                      uint64_t* id_out);

/* Unsubscribes. LESH_ERR_NOTFOUND for an id that is not subscribed (twice is
 * not an error the caller must avoid; it is told). */
int32_t lesh_hook_remove(lesh_shell* shell, uint64_t id);

/* `name` to its event number; LESH_ERR_NOTFOUND for an unknown name. */
int32_t lesh_hook_event_id(const char* name, size_t name_len, uint32_t* event_out);

/* The `index`th event's name (0-based); LESH_ERR_NOTFOUND past the last. For
 * did-you-mean. */
int32_t lesh_hook_event_name(size_t index, char* out, size_t capacity, size_t* length_out);

/* --- builtins (#260) ------------------------------------------------------ */

/* WHAT A BUILTIN IS RUN IN (#433): the facts about its streams, the terminal
 * and the shell that it would otherwise ask the kernel and the shell for one
 * by one - and, inside a `$( )` the shell runs in its own process, would get
 * wrong from the kernel, because fd 1 is not where its output goes.
 *
 * PREPARED, NOT BUILT PER CALL. The shell keeps one, refreshes it only when
 * something it describes changed (a redirection of fd 0, 1 or 2, a capture
 * entered or left, one of the variables below written, an option, a resize),
 * and hands every builtin a pointer to it.
 *
 * READ-ONLY AND ADVISORY. A plugin may still call isatty, ioctl or write
 * itself: inside a capture the shell points fd 1 at an unlinked temporary file
 * for the length of the call and appends what lands there after it, so what
 * the kernel answers agrees with `stdout_kind` (not a terminal) and what is
 * written to fd 1 directly reaches the capture - after whatever went through
 * `write`. Nothing changes the shell through this struct; writes go through
 * the verbs above.
 *
 * STRINGS ARE BORROWED VIEWS (pointer and length, not NUL-terminated), valid
 * for the call - and only until the builtin itself writes the variable a view
 * comes from (`cwd` is `$PWD`, `home` `$HOME`, `term` `$TERM`).
 *
 * GROWTH. `size` is `sizeof` the struct the shell filled and `version` its
 * layout's number; new fields are only ever APPENDED, so a plugin built
 * against a later header checks `size` before it reads a field past the end
 * of an older one. The C ABI is not released yet (#433): until it is, a field
 * may still move. */

/* What a stream is. */
#define LESH_STREAM_CLOSED 0u   /* not open */
#define LESH_STREAM_TERMINAL 1u /* a terminal */
#define LESH_STREAM_PIPE 2u     /* a pipe, a FIFO or a socket */
#define LESH_STREAM_FILE 3u     /* a regular file, or /dev/null and other devices */
#define LESH_STREAM_CAPTURE 4u  /* stdout only: a `$( )` the shell runs in itself */

/* The emulation in force (`emulate`), lesh's preset by default. */
#define LESH_EMULATION_ZSH 0u
#define LESH_EMULATION_SH 1u
#define LESH_EMULATION_KSH 2u
#define LESH_EMULATION_CSH 3u
#define LESH_EMULATION_BASH 4u
#define LESH_EMULATION_LESH 5u

/* How many colours the terminal takes, from TERM and COLORTERM - lifted to
 * TRUECOLOR when the probe names a host that draws it (#410). */
#define LESH_COLOR_DEPTH_NONE 0u
#define LESH_COLOR_DEPTH_16 1u
#define LESH_COLOR_DEPTH_256 2u
#define LESH_COLOR_DEPTH_TRUECOLOR 3u

/* The terminal emulator: from the environment the shell was started in, and
 * in an interactive shell from the terminal's own XTVERSION answer once it
 * arrives (#410). Appended to, never renumbered. */
#define LESH_HOST_UNKNOWN 0u
#define LESH_HOST_REX 1u
#define LESH_HOST_GHOSTTY 2u
#define LESH_HOST_KITTY 3u
#define LESH_HOST_OTHER 4u
#define LESH_HOST_ITERM 5u
#define LESH_HOST_WEZTERM 6u

/* The layout's number; see `size` and `version`. */
#define LESH_BUILTIN_CONTEXT_VERSION 1u

typedef struct lesh_builtin_context lesh_builtin_context;
struct lesh_builtin_context {
	uint32_t size;    /* sizeof the struct the shell filled */
	uint32_t version; /* LESH_BUILTIN_CONTEXT_VERSION the shell was built with */

	/* --- the streams ---------------------------------------------------- */
	uint8_t stdin_kind;  /* LESH_STREAM_* */
	uint8_t stdout_kind; /* LESH_STREAM_*; CAPTURE inside a `$( )` run in-process */
	uint8_t stderr_kind; /* LESH_STREAM_* */
	/* Colour on stdout: a terminal, NO_COLOR unset, TERM not `dumb` - or
	 * CLICOLOR and CLICOLOR_FORCE both set, whatever stdout is. A builtin with a
	 * `--color` option of its own still decides for itself. */
	uint8_t color_allowed;
	uint8_t color_depth; /* LESH_COLOR_DEPTH_*: what the terminal takes */
	uint8_t utf8;        /* LC_ALL, else LC_CTYPE, else LANG names UTF-8 (or all unset) */
	uint8_t host;        /* LESH_HOST_* */
	uint8_t reserved0;
	uint16_t columns; /* stdout's terminal; 0 when stdout is not a terminal */
	uint16_t rows;

	/* --- the shell -------------------------------------------------------- */
	uint8_t interactive;     /* `$-` holds `i` (subshells keep it, as in zsh) */
	uint8_t emulation;       /* LESH_EMULATION_* */
	uint8_t in_layer;        /* a subshell run in this process (#331) */
	uint8_t in_capture;      /* inside a `$( )` run in this process */
	uint8_t owns_terminal;   /* this shell manages a terminal (foreground jobs) */
	uint8_t has_line_editor; /* an interactive line editor is attached */
	uint8_t privileged;      /* effective uid 0 */
	uint8_t in_subshell;     /* any subshell: one in this process, or a forked child */
	uint32_t layer_depth; /* how many such subshells are open */
	int32_t pid;          /* the process the builtin runs in (not `$$`) */
	int32_t ppid;
	int32_t shlvl; /* `$SHLVL`, 0 when unset */

	/* --- the place ------------------------------------------------------- */
	const char* cwd; /* the logical working directory, `$PWD` */
	size_t cwd_len;
	const char* home; /* `$HOME`; NULL when unset */
	size_t home_len;
	const char* term; /* `$TERM`; NULL when unset */
	size_t term_len;

	/* --- calls back ------------------------------------------------------ */
	/* Writes to `fd` 1 or 2 where the shell's standard output or error goes:
	 * into the capture inside an in-process `$( )` (at once - what the
	 * builtin writes to fd 1 directly follows when it returns), and otherwise
	 * to the descriptor itself, after whatever stdio holds for it. 0, or -1
	 * with errno (EPIPE when the reader is gone). */
	int32_t (*write)(const lesh_builtin_context* ctx, int32_t fd, const char* data, size_t len);
	/* A shell variable (the layer's current value), borrowed until the next
	 * write of it. LESH_ERR_NOTFOUND when unset. */
	int32_t (*getvar)(const lesh_builtin_context* ctx, const char* name, size_t name_len,
	                  const char** value_out, size_t* value_len_out);
	/* An option by any name `setopt` takes: 1 on, 0 off, LESH_ERR_NOTFOUND. */
	int32_t (*option)(const lesh_builtin_context* ctx, const char* name, size_t name_len);
	/* 1 when a keyboard interrupt (SIGINT) is pending: a long loop asks and
	 * stops, returning 130. One load. */
	int32_t (*interrupted)(const lesh_builtin_context* ctx);
	/* The monotonic clock in milliseconds, and the virtual tick (#424), which
	 * is that divided by 10. */
	uint64_t (*now_ms)(const lesh_builtin_context* ctx);
	uint64_t (*tick)(const lesh_builtin_context* ctx);
	/* The PHYSICAL working directory (getcwd), copied out as the getters
	 * above copy: computed when asked, never before. */
	int32_t (*physical_cwd)(const lesh_builtin_context* ctx, char* out, size_t capacity,
	                        size_t* length_out);
	/* The columns `text` takes on a terminal, grapheme by grapheme (#235): the
	 * width the line editor lays text out by. */
	size_t (*text_width)(const lesh_builtin_context* ctx, const char* text, size_t len);
	/* The shell, for the verbs above. */
	lesh_shell* shell;
};

/* A builtin's body. `argv` is NULL-terminated and `argv[0]` is the name it was
 * called by, so one function may serve several names. It writes through
 * `ctx->write`, or to file descriptors 1 and 2 (or stdio's stdout and stderr,
 * which the shell flushes after it), so its output follows every redirection,
 * pipeline and `$( )`. The return value is the exit status. */
typedef int32_t (*lesh_builtin_fn)(const lesh_builtin_context* ctx, char** argv, void* userdata);

/* Adds a builtin to the extension table `set -o leshnici` makes visible,
 * BESIDE the shipped ones: a name the shipped set already has is replaced, and
 * so is one this verb registered before. LESH_ERR_REFUSED for a core builtin's
 * name (`cd`, `set`, ...), which nothing replaces; LESH_ERR_INVAL for a null
 * `fn` or a name that cannot be a command word (empty, or holding `/`, `=`, a
 * blank, a quote, `$`, a backquote, a backslash or one of `|&;<>()`). */
int32_t lesh_builtin_register(lesh_shell* shell, const char* name, size_t name_len,
                              lesh_builtin_fn fn, void* userdata);

/* Removes a builtin this verb registered; a shipped one it replaced comes
 * back. LESH_ERR_NOTFOUND when the name was not registered here. */
int32_t lesh_builtin_unregister(lesh_shell* shell, const char* name, size_t name_len);

/* What `help NAME` writes for a registered builtin (#422): its help, through
 * `ctx->write`, and LESH_OK - or LESH_ERR_NOTFOUND when it has none, and
 * `help` writes the bare `usage: NAME`. */
typedef int32_t (*lesh_builtin_help_fn)(const lesh_builtin_context* ctx, const char* name,
                                        size_t name_len, void* userdata);

/* Sets the help writer of the builtin registered under `name`; null clears it.
 * A registration of the name clears it too. LESH_ERR_NOTFOUND when this verb's
 * table has no such name. */
int32_t lesh_builtin_set_help(lesh_shell* shell, const char* name, size_t name_len,
                              lesh_builtin_help_fn fn, void* userdata);

/* What `lesh_builtin_register` registered under `name` (#277's reload): its
 * function and userdata, copied out, so a binder that replaced the row can put
 * it back. LESH_ERR_NOTFOUND when this verb registered nothing of that name - a
 * shipped builtin is not a registration. */
int32_t lesh_builtin_lookup(lesh_shell* shell, const char* name, size_t name_len,
                            lesh_builtin_fn* fn_out, void** userdata_out);

/* --- diagnostics ---------------------------------------------------------- */

/* Writes `lesh: <text>\n` to standard error, as one write. For a binding's
 * warnings, so they look like every other diagnostic. */
int32_t lesh_report(lesh_shell* shell, const char* text, size_t text_len);

#ifdef __cplusplus
}

#include <cstdint>

namespace lesh::runtime {

class shell_state;

// The handle for `state`. A `lesh_shell*` IS the `shell_state*`, renamed for C.
[[nodiscard]] inline lesh_shell* abi_handle(shell_state& state) noexcept {
	return reinterpret_cast<lesh_shell*>(&state);
}

[[nodiscard]] inline shell_state& state_of(lesh_shell* shell) noexcept {
	return *reinterpret_cast<shell_state*>(shell);
}

// Every call into one of the verbs above, process-wide: the crossing counter
// ADR-0013's "one crossing per table" is asserted with.
[[nodiscard]] uint64_t abi_crossings() noexcept;

} // namespace lesh::runtime
#endif

#endif
