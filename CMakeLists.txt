cmake_minimum_required(VERSION 3.21)

project(lesh CXX C)

# ---------------------------------------------------------------------------
# Toolchain policy
#
# Homebrew LLVM is required; Apple clang is not supported. Apple's toolchain
# ships no LeakSanitizer ("detect_leaks is not supported on this platform"),
# and proving the substrate does not leak is a gate we cannot reach without it.
#
# Configure through a preset, which pins the compiler:
#   cmake --preset debug && cmake --build --preset debug
# ---------------------------------------------------------------------------
if(CMAKE_CXX_COMPILER_ID STREQUAL "AppleClang" AND NOT LESH_ALLOW_APPLECLANG)
	message(FATAL_ERROR
		"Apple clang is not supported: it ships no LeakSanitizer, so the substrate\n"
		"  leak gate cannot run, and a green build would be meaningless.\n"
		"  Fix:  brew install llvm  &&  cmake --preset debug\n"
		"  To build anyway, without leak detection: -DLESH_ALLOW_APPLECLANG=ON")
endif()
if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
	message(FATAL_ERROR
		"lesh is clang-only by policy. Found: ${CMAKE_CXX_COMPILER_ID}")
endif()

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
# libc++ everywhere, compiled AND linked (#246). It is clang's default on macOS,
# so there the compile flag changes nothing; on Linux clang defaults to
# libstdc++, and a link-only flag mixed the two. Global rather than on
# lesh_options because googletest's objects must use the same library.
set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -stdlib=libc++")
# `-lc++abi` only off Apple: macOS's libc++.dylib re-exports libc++abi, so the
# flag added nothing there except a load command the release lesh, which links
# neither (#350 stage 6d), could not shed - an explicit -l survives
# -dead_strip_dylibs.
set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -stdlib=libc++")
if(NOT APPLE)
	set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -lc++abi")
endif()

# ---------------------------------------------------------------------------
# Shared build options.
#
# Attached per target, never to global CMAKE_CXX_FLAGS, so vendored
# dependencies are neither instrumented nor held to our warning policy.
# Sanitizers were previously global, which meant every ASan build also rebuilt
# and instrumented googletest.
# ---------------------------------------------------------------------------
add_library(lesh_options INTERFACE)
target_compile_features(lesh_options INTERFACE cxx_std_23)
target_include_directories(lesh_options INTERFACE "${PROJECT_SOURCE_DIR}/src")
target_compile_options(lesh_options INTERFACE
	-Wall -Wextra
	# Designated array initializers are a C99 extension, used deliberately for
	# the character lookup tables. We are clang-only by policy, so this is a
	# choice rather than an accident.
	-Wno-c99-designator
	# Partial designated initializers are the whole point of the ABI's OPTIONS
	# STRUCT convention (#157: required arguments positional, optionals in a
	# by-value struct - `{ .style = "magenta", .prefix = "on " }` leaves every
	# unnamed field at its zero default). Naming every field defeats it, so this
	# warning is off by policy rather than by omission.
	-Wno-missing-designated-field-initializers
	# No exceptions and no RTTI (#357, #350 stage 6d, ADR-0019): allocation
	# failure is `tl::out_of_memory()`, nothing throws and nothing catches, and
	# nothing asks a type its name. Without them the binary needs nothing from
	# libc++abi. Vendored code keeps its own flags: LuaJIT is C.
	-fno-exceptions
	-fno-rtti
	# BUT KEEP THE UNWIND TABLES. LuaJIT raises a Lua error with the system
	# unwinder (external unwinding, arm64 macOS), and the frames it crosses on
	# the way to the `pcall` include lesh's C++ API functions (`luaL_error` from
	# a `lua_CFunction`). Without exceptions clang drops their unwind info, the
	# unwinder stops at the first one and LuaJIT panics ("unprotected error").
	# The tables cost __unwind_info bytes, no code. No landing pads come with
	# them: a C++ local in such a frame is NOT destroyed when the error passes,
	# so code that can raise must hold nothing to destroy (runtime.cpp's
	# `search_module` scopes its strings before `lua_error` for this reason).
	-funwind-tables
	# Function-local statics initialise without a lock (`__cxa_guard_*`, also
	# libc++abi's). lesh is one thread (ADR-0011): src/ starts none, and the
	# tests that start threads drive the history and directory stores, which
	# hold no such static. A static that a second thread could reach must be
	# constant-initialised or a namespace-scope global.
	-fno-threadsafe-statics
	# Release's -Werror makes this an error; Debug held it as a warning, and two
	# loops that copied each element slipped through a debug-only iteration
	# (#350 stage 6c-1). The same rule in every configuration.
	-Werror=range-loop-construct
	# Release treats warnings as errors. The hygiene categories below are
	# demoted to plain warnings for now: they are noisy in code that ADR-0002
	# and the module-layout ticket are about to delete or move wholesale. They
	# still print, so they cannot hide; they must reach zero before module
	# layout lands, at which point these lines come out.
	$<$<CONFIG:Release>:-Werror>
	$<$<CONFIG:Release>:-Wno-error=unused-parameter>
	$<$<CONFIG:Release>:-Wno-error=unused-private-field>
	$<$<CONFIG:Release>:-Wno-error=unused-variable>
	$<$<CONFIG:Release>:-Wno-error=reorder-ctor>
	$<$<CONFIG:Release>:-Wno-error=deprecated-copy-with-user-provided-copy>
	$<$<CONFIG:Debug>:-fno-omit-frame-pointer;-fsanitize=address,undefined;-fno-sanitize-recover=undefined>
	$<$<CONFIG:RelWithDebInfo>:-fno-omit-frame-pointer>)
target_link_options(lesh_options INTERFACE
	$<$<CONFIG:Debug>:-fsanitize=address,undefined>)
# Assertions live everywhere except Release: a profiling run should still catch
# a broken invariant rather than produce a fast wrong answer.
target_compile_definitions(lesh_options INTERFACE
	$<$<NOT:$<CONFIG:Release>>:LESH_ENABLE_ASSERTS>)
# libc++'s bounds and precondition checks, in Debug only (#246). ASan cannot see
# `std::string_view{""}[0]`: the byte it reads is the terminator, inside the
# allocation. The library's own check can, at run time and inside a constant
# expression alike, so a constexpr self-test that steps off the end fails to
# compile here instead of only under libstdc++.
target_compile_definitions(lesh_options INTERFACE
	$<$<CONFIG:Debug>:_LIBCPP_HARDENING_MODE=_LIBCPP_HARDENING_MODE_EXTENSIVE>)
# What a libc++ header does where it would have thrown (#350 stage 6d): see
# src/leshtl/libcpp_config.h, force-included outside Debug because the macro
# must precede every libc++ header and a function-like macro cannot go on the
# command line.
target_compile_options(lesh_options INTERFACE
	$<$<NOT:$<CONFIG:Debug>>:SHELL:-include ${PROJECT_SOURCE_DIR}/src/leshtl/libcpp_config.h>)

# ---------------------------------------------------------------------------
# trace-level logging.
#
# #109's cost rule: the other four levels are runtime-gated and their call sites
# ship, but `trace` is not compiled at all unless this is on - "N-1 never sees
# logging in release", literally. The debug and bench presets turn it on and the
# release preset turns it off, which is where the decision is meant to be read.
#
# OFF is the default rather than ON so that a build configured WITHOUT a preset
# also ships no trace call sites. Presets are this project's supported way to
# configure (see the toolchain policy above), and a default that quietly puts
# keystroke logging into an unattended release build is the wrong way round.
# ---------------------------------------------------------------------------
option(LESH_TRACE_LOGGING "Compile trace-level log call sites into the binary" OFF)
target_compile_definitions(lesh_options INTERFACE
	$<$<BOOL:${LESH_TRACE_LOGGING}>:LESH_ENABLE_TRACE_LOGGING>)

# ---------------------------------------------------------------------------
# ls's -G flavour (#181's owner decision; the constant landed with #222).
#
# One letter, two systems' meanings - GNU's -G drops the group column, BSD's
# turns colour on - so the flavour is compiled in, not switched at runtime.
# UNSET IS THE DEFAULT AND MEANS "the host platform decides": the decision then
# lives in src/leshnici/coreutils/flavor.h on compiler predefines, so a build
# configured without a preset - or with none of this file at all, as in an IDE's
# quick syntax check - still answers correctly. Set gnu or bsd only to build the
# OTHER platform's ls on this one. The constant selects the tty quoting
# default (#222) and, since #224, `-G` itself: gnu makes it --no-group,
# bsd makes it --color=auto, and `ls`'s usage line says which one was built.
# ---------------------------------------------------------------------------
set(LESH_LS_G_FLAVOR "" CACHE STRING
	"Override ls's -G flavour: gnu or bsd (empty: the host platform decides)")
set_property(CACHE LESH_LS_G_FLAVOR PROPERTY STRINGS "" gnu bsd)
if(LESH_LS_G_FLAVOR STREQUAL "gnu")
	target_compile_definitions(lesh_options INTERFACE LESH_LS_G_FLAVOR_GNU)
elseif(LESH_LS_G_FLAVOR STREQUAL "bsd")
	target_compile_definitions(lesh_options INTERFACE LESH_LS_G_FLAVOR_BSD)
elseif(NOT LESH_LS_G_FLAVOR STREQUAL "")
	message(FATAL_ERROR "LESH_LS_G_FLAVOR must be gnu, bsd or empty, not "
	                    "'${LESH_LS_G_FLAVOR}'")
endif()

# testing
add_subdirectory("include/googletest")

# A release build in which each function reports its first call, for
# tools/order_file.py (the `order` preset). The call is put in after inlining, so
# the functions are the ones the release binary has.
option(LESH_FUNCTION_TRACE "Report the first call of each function" OFF)
if(LESH_FUNCTION_TRACE)
	add_library(lesh_function_trace STATIC tools/function_trace.c)
	target_compile_options(lesh_function_trace PRIVATE -fno-lto)
	link_libraries(lesh_function_trace)
	add_compile_options(-finstrument-function-entry-bare)
endif()
enable_testing()

# ---------------------------------------------------------------------------
# Modules.
#
# One target per module, with dependencies expressed through
# target_link_libraries. This is what makes the dependency rules in the scope
# spec enforceable rather than merely documented: a module can only use what its
# target links, so a violation is a build failure instead of a review comment.
#
# Sources are listed explicitly. file(GLOB) does not re-run when a file is added,
# so new sources are silently missed until CMake is re-run by hand.
#
# Current graph:
#
#   lesh_leshtl ───► lesh_substrate ──► lesh_syntax ──► lesh_runtime ──► lesh_lua ─┐
#                            ├──► lesh_spec (#407) ──► lesh_lua, lesh_ui        │
#                            │                                          ▲ ▼        ▼
#                            └───────────► lesh_leshper ────────────────┴► lesh_ui ───────────► lesh
#                                                                      │                       ▲
#                                                                      └─► lesh_leshnici ──────┘
#
# `lesh_leshnici` links `lesh_ui` (prompt modules) and `lesh_runtime`
# (extension builtins, #165); it is still named only by `src/main.cpp`.
#
# `lesh_leshper` is the EDITOR and `lesh_ui` is the HOST that drives it (#168).
# `lesh_lua` links it too (#259), for the editor's ABI: keymaps, actions, keys.
#
# `lesh_fiber` (#198) hangs off `lesh_substrate` BESIDE `lesh_leshper`, and since
# #202 `lesh_ui` links it: `event_loop` owns the scheduler and every reactor is a
# fiber in it. `lesh_bench` names it too.
#
# THE EDITOR HANGS OFF THE SUBSTRATE AND NOTHING ELSE, since #168 Phase B. It
# used to link `lesh_syntax` for the highlighter's parse and the completer's lex;
# both moved to `lesh_ui` with the rest of the knowledge, and a `syntax/` include
# under `src/leshper/` would now fail to compile. What the editor depends on is
# text, arenas, grapheme widths and logging.
#
# One directory, one namespace, one target: `src/X/Y` is `lesh::X::Y`, with
# `substrate/` the one flat exception and `leshtl/` the one short one (`lesh::tl`).
# `lesh_leshtl` links `lesh_options`. `lesh_ui` is the ONE library that links
# both `lesh_runtime` and `lesh_leshper`; `lesh_leshnici` is the layer above it
# and is named only by `src/main.cpp`. See CONTEXT.md's "Layering".
#
# The strangler quarantine (ADR-0002) is GONE: src/legacy/ and the lesh_legacy
# target were deleted by #28, along with the third-party trees only they linked -
# replxx, sol2 and Lua. What replaced legacy is syntax/ and runtime/, which never
# linked any of them, so nothing here inherits a dependency by accident.
# ---------------------------------------------------------------------------

# leshtl: lesh's own template library (#350, ADR-0019) - the arena, the arena
# containers and `inline_vector`, namespace `lesh::tl`, and the one allocation
# entry point. INTERFACE: headers, and one source, memory_limit.cpp, which is
# compiled into the substrate. Below the substrate: `fork_guard.h`
# counts the arena's allocations. The one header it takes from the substrate is
# `substrate/assert.h`, a macro with no object code.
add_library(lesh_leshtl INTERFACE
	src/leshtl/arena.h
	src/leshtl/argument_stack.h
	src/leshtl/arena_array.h
	src/leshtl/arena_blocks.h
	src/leshtl/clock.h
	src/leshtl/decimal.h
	src/leshtl/find_byte.h
	src/leshtl/function_ref.h
	src/leshtl/hash.h
	src/leshtl/heap.h
	src/leshtl/inline_vector.h
	src/leshtl/insertion_map.h
	src/leshtl/libcpp_config.h
	src/leshtl/memory_limit.h
	src/leshtl/merge_sort.h
	src/leshtl/name_table.h
	src/leshtl/nul_terminated.h
	src/leshtl/small_string.h
	src/leshtl/stable_bytes.h
	src/leshtl/string.h
	src/leshtl/vector.h)
target_link_libraries(lesh_leshtl INTERFACE lesh_options)

# The heaps (#350, ADR-0019, "Allocator decision"). No build parameter: lesh's
# own blocks come from the C library's malloc family behind lesh::tl::alloc
# (src/leshtl/heap.h), and the Lua state's from the same malloc behind lesh's
# lua_Alloc hook (src/lua/runtime.cpp) - on every platform but aarch64 Linux,
# where LuaJIT keeps its own lj_alloc because malloc's blocks there can sit above
# GC64's 2^47. Debug and release run the same heaps, so the sanitized gate sees
# every block.

# substrate: assertions, character classification, unicode, the logger and the
# other OS-facing pieces. Depends on leshtl.
#
# STATIC rather than INTERFACE since #120: the logger owns two descriptors and a
# gate word, and one translation unit has to own them or every linked target
# would get its own copy of the state and the gate a keystroke checks would not
# be the gate `configure` armed. `collate.cpp` is here for the same reason and
# not a second one (#218): a cached `locale_t` that every target resolved for
# itself is N calls to `newlocale` and N objects to free. `file_palette.cpp`
# (#228) is the third tenant of that argument: one cached LS_COLORS resolution,
# owned by one translation unit, or `ls` and the completion pager each parse
# and cache their own.
add_library(lesh_substrate STATIC
	src/leshtl/memory_limit.cpp
	src/substrate/abi_status.h
	src/substrate/args.cpp
	src/substrate/args.h
	src/substrate/assert.h
	src/substrate/char_utils.h
	src/substrate/collate.cpp
	src/substrate/collate.h
	src/substrate/file_palette.cpp
	src/substrate/file_palette.h
	src/substrate/environ.h
	src/substrate/file_watch.cpp
	src/substrate/file_watch.h
	src/substrate/fork_guard.h
	src/substrate/grapheme.h
	src/substrate/lazy_symbol.c
	src/substrate/lazy_symbol.h
	src/substrate/log.cpp
	src/substrate/log.h
	src/substrate/measure.h
	src/substrate/process_room.cpp
	src/substrate/process_room.h
	src/substrate/shell_name.cpp
	src/substrate/shell_name.h
	src/substrate/stack_room.cpp
	src/substrate/stack_room.h
	src/substrate/unicode_ctype.h
	src/substrate/unicode_ctype_tables.h
	src/substrate/unicode_tables.h
	src/substrate/unwind_canary.h)
target_link_libraries(lesh_substrate PUBLIC lesh_leshtl)
set_source_files_properties(src/substrate/lazy_symbol.c PROPERTIES COMPILE_OPTIONS "-w;-fno-builtin")

# spec: the command spec (#407, ADR-0026) - commands, subcommands, options and
# operands in one flat interned form every completion source compiles into, and
# the walk that says where in it a command line's cursor is. BELOW lesh_lua and
# lesh_ui on purpose: a Lua table compiles into it on the Lua side, the
# completer reads it on the UI side, and a Lua builtin's help and validation
# (#422) will read it too. Pure computation: no descriptor, no import - the
# image format (#407 phase 4) is bytes in, bytes out; the file it lives in is
# lesh_ui's (src/ui/spec_cache).
add_library(lesh_spec STATIC
	src/spec/check.cpp
	src/spec/check.h
	src/spec/command_spec.cpp
	src/spec/command_spec.h
	src/spec/spec_image.cpp
	src/spec/spec_image.h)
target_link_libraries(lesh_spec PUBLIC lesh_substrate)

# sound: simple tones on the audio device (#416, ADR-0025) - the note and
# tune parser, the SPSC queue, the synth the audio callback runs, and the lazy
# engine over miniaudio. Below lesh_runtime, beside lesh_syntax: the `sound`
# builtin and `lesh.sound` both reach it, and it reaches nothing of the shell -
# what it depends on is assertions, the logger and libc.
#
# miniaudio is compiled ONCE, as C, in `src/sound/miniaudio.c`, with `-w` and
# without lesh_options (vendored code is held to neither our warnings nor our
# sanitizers). Its `MA_*` configuration is compile definitions here, not
# macros in that file, because `synth.cpp` and `engine.cpp` include the header
# too and must see the same struct layouts. What it keeps: device playback,
# `ma_waveform`, `ma_noise` and, since #416's phase 2, decoding - its three
# built-in decoders, WAV, FLAC and MP3, for `sound play`. What it drops:
# encoding, the resource manager, the node graph and the engine. Backends: CoreAudio on macOS, ALSA
# and PulseAudio elsewhere, and the null device, which only the tests select.
# Runtime linking is miniaudio's default: the audio libraries are dlopen'd on
# the first sound and never linked, so no dylib is added (ADR-0005).
set(LESH_MINIAUDIO_CONFIG
	MA_NO_ENCODING MA_NO_RESOURCE_MANAGER MA_NO_NODE_GRAPH MA_NO_ENGINE
	MA_ENABLE_ONLY_SPECIFIC_BACKENDS MA_ENABLE_NULL)
if(APPLE)
	list(APPEND LESH_MINIAUDIO_CONFIG MA_ENABLE_COREAUDIO)
else()
	list(APPEND LESH_MINIAUDIO_CONFIG MA_ENABLE_ALSA MA_ENABLE_PULSEAUDIO)
endif()
# An OBJECT library of its own, so that nothing of lesh_options reaches it:
# not our warnings, not the sanitizers, not the C++-only flags.
add_library(lesh_miniaudio OBJECT src/sound/miniaudio.c)
target_include_directories(lesh_miniaudio SYSTEM PRIVATE "${PROJECT_SOURCE_DIR}/third_party/miniaudio")
target_compile_definitions(lesh_miniaudio PRIVATE ${LESH_MINIAUDIO_CONFIG})
target_compile_options(lesh_miniaudio PRIVATE -w)
# TinySoundFont and TinyMidiLoader (#416 phase 2): SoundFont rendering and
# the Standard MIDI File reader, one C file the same way, with no stdio.
set(LESH_TINYSOUNDFONT_CONFIG TSF_NO_STDIO TML_NO_STDIO)
add_library(lesh_tinysoundfont OBJECT src/sound/tinysoundfont.c)
target_include_directories(lesh_tinysoundfont SYSTEM PRIVATE "${PROJECT_SOURCE_DIR}/third_party/tinysoundfont")
target_compile_definitions(lesh_tinysoundfont PRIVATE ${LESH_TINYSOUNDFONT_CONFIG})
target_compile_options(lesh_tinysoundfont PRIVATE -w)
# Sound's libc on macOS (libc_shim.h): every file above and every sound
# source below is compiled with the header forced in first, which renames the
# 34 libSystem functions nothing else in lesh imports to wrappers resolved on
# the first sound, so no exec binds them (tools/dynamic_surface.py holds the
# count). The wrappers' own file is a separate C object without that header,
# and with -fno-builtin so its math stays the `pow` and `exp` lesh already
# imports. _FORTIFY_SOURCE is off for the vendored C, whose checked memset
# would import __memset_chk.
set(LESH_SOUND_SHIM "")
if(APPLE)
	set(LESH_SOUND_SHIM "SHELL:-include ${PROJECT_SOURCE_DIR}/src/sound/libc_shim.h")
	target_compile_options(lesh_miniaudio PRIVATE ${LESH_SOUND_SHIM} -DLESH_SHIM_POW -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0)
	target_compile_options(lesh_tinysoundfont PRIVATE ${LESH_SOUND_SHIM} -DLESH_SHIM_POW -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0)
endif()
add_library(lesh_sound_shim OBJECT src/sound/libc_shim.c)
target_compile_options(lesh_sound_shim PRIVATE -w -fno-builtin)
add_library(lesh_sound STATIC
	$<TARGET_OBJECTS:lesh_miniaudio>
	$<TARGET_OBJECTS:lesh_tinysoundfont>
	$<TARGET_OBJECTS:lesh_sound_shim>
	src/sound/abc.cpp
	src/sound/engine.cpp
	src/sound/engine.h
	src/sound/libc_shim.h
	src/sound/midi.cpp
	src/sound/mixer.cpp
	src/sound/mixer.h
	src/sound/note.cpp
	src/sound/note.h
	src/sound/queue.h
	src/sound/song.h
	src/sound/synth.cpp
	src/sound/synth.h)
target_link_libraries(lesh_sound PUBLIC lesh_substrate)
target_include_directories(lesh_sound SYSTEM PRIVATE "${PROJECT_SOURCE_DIR}/third_party/miniaudio"
	"${PROJECT_SOURCE_DIR}/third_party/tinysoundfont")
target_compile_definitions(lesh_sound PRIVATE ${LESH_MINIAUDIO_CONFIG} ${LESH_TINYSOUNDFONT_CONFIG})
target_compile_options(lesh_sound PRIVATE ${LESH_SOUND_SHIM})
if(NOT APPLE)
	target_link_libraries(lesh_sound PUBLIC ${CMAKE_DL_LIBS} m pthread)
endif()

# syntax: lexer, tokens, and (later) the parser. The replacement front end.
# Depends only on the substrate - never on legacy, never on the executor. That is
# the dependency rule from the scope spec, made enforceable: this target does not
# link them, so reaching for them will not compile.
add_library(lesh_syntax STATIC
	src/syntax/ast.h
	src/syntax/cursor.cpp
	src/syntax/cursor.h
	src/syntax/deparse.cpp
	src/syntax/deparse.h
	src/syntax/lexer.cpp
	src/syntax/lexer.h
	src/syntax/owned_subtree.cpp
	src/syntax/owned_subtree.h
	src/syntax/parser.cpp
	src/syntax/parser.h
	src/syntax/token.h)
target_link_libraries(lesh_syntax PUBLIC lesh_substrate)

# runtime: expansion, and later shell state and execution. Depends on syntax and
# the substrate; never on legacy, never on the editor.
add_library(lesh_runtime STATIC
	src/runtime/abi.cpp
	src/runtime/builtin_context.cpp
	src/runtime/abi.h
	src/runtime/arithmetic.cpp
	src/runtime/arithmetic.h
	src/runtime/builtin_bindkey.cpp
	src/runtime/builtin_zle_call.cpp
	src/runtime/zsh_function_folders.cpp
	src/runtime/builtin_print.cpp
	src/runtime/builtin_printf.cpp
	src/runtime/builtin_shopt.cpp
	src/runtime/builtin_complete.cpp
	src/runtime/builtin_bash_bind.cpp
	src/runtime/builtin_fc.cpp
	src/runtime/builtin_history.cpp
	src/runtime/history_expand.cpp
	src/runtime/builtin_limit.cpp
	src/runtime/bash_tables.h
	src/runtime/nameref.cpp
	src/runtime/builtin_abbr.cpp
	src/runtime/builtin_path.cpp
	src/runtime/builtin_sound.cpp
	src/runtime/builtin_functions.cpp
	src/runtime/math_functions.cpp
	src/runtime/named_directories.cpp
	src/runtime/builtin_typeset.cpp
	src/runtime/builtins.cpp
	src/runtime/builtins.h
	src/runtime/builtins_utility.cpp
	src/runtime/command_hash.cpp
	src/runtime/command_hash.h
	src/runtime/conditional.cpp
	src/runtime/cooperation.cpp
	src/runtime/cooperation.h
	src/runtime/executor.cpp
	src/runtime/executor.h
	src/runtime/expander.cpp
	src/runtime/expander_modifiers.cpp
	src/runtime/modifiers.cpp
	src/runtime/modifiers.h
	src/runtime/glob.cpp
	src/runtime/glob.h
	src/runtime/history_store.cpp
	src/runtime/history_store.h
	src/runtime/job_builtins.cpp
	src/runtime/job_keywords.cpp
	src/runtime/jobs.cpp
	src/runtime/last_stage.cpp
	src/runtime/job_report.cpp
	src/runtime/job_report.h
	src/runtime/pattern.cpp
	src/runtime/alias_packs.cpp
	src/runtime/alias_packs.h
	src/runtime/builtin_alias.cpp
	src/runtime/builtin_disable.cpp
	src/runtime/builtin_datetime.cpp
	src/runtime/builtin_echoti.cpp
	src/runtime/builtin_zcompile.cpp
	src/runtime/url_quote.cpp
	src/runtime/builtin_zselect.cpp
	src/runtime/builtin_pcre.cpp
	src/runtime/builtin_sched.cpp
	src/runtime/builtin_zpty.cpp
	src/runtime/builtin_zregexparse.cpp
	src/runtime/terminfo.cpp
	src/runtime/builtin_stat.cpp
	src/runtime/builtin_system.cpp
	src/runtime/builtin_zmodload.cpp
	src/runtime/builtin_zparseopts.cpp
	src/runtime/builtin_zstyle.cpp
	src/runtime/zsh_math.cpp
	src/runtime/zsh_parameters.cpp
	src/runtime/zpattern.cpp
	src/runtime/prompt_escapes.cpp
	src/runtime/prompt_escapes.h
	src/runtime/pattern.h
	src/runtime/regex_cache.h
	src/runtime/expander.h
	src/runtime/invocation.cpp
	src/runtime/invocation.h
	src/runtime/script_host.cpp
	src/runtime/script_host.h
	src/runtime/shell_state.cpp
	src/runtime/signals.cpp
	src/runtime/signals.h
	src/runtime/zle.cpp
	src/runtime/zle.h
	src/runtime/own_functions.h
	"${CMAKE_CURRENT_BINARY_DIR}/generated/runtime/own_functions.cpp"
	src/runtime/shell_state.h)
target_link_libraries(lesh_runtime PUBLIC lesh_syntax lesh_sound)

# `src/runtime/functions/*.zsh` (#418), lesh's own is-at-least, zmv and their
# like, embedded as text: const pages nothing reads until `autoload` finds no
# file in $fpath.
file(GLOB LESH_OWN_FUNCTIONS CONFIGURE_DEPENDS "${PROJECT_SOURCE_DIR}/src/runtime/functions/*.zsh")
set(own_functions "// GENERATED by CMake from src/runtime/functions (#418). Do not edit.\n#include \"runtime/own_functions.h\"\n\nnamespace lesh::runtime {\n\nconst own_function kOwnFunctions[] = {\n")
foreach(path IN LISTS LESH_OWN_FUNCTIONS)
	get_filename_component(name "${path}" NAME_WE)
	file(READ "${path}" text)
	string(APPEND own_functions "{\"${name}\", R\"zsh(${text})zsh\"},\n")
	set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${path}")
endforeach()
string(APPEND own_functions "};\nconst std::size_t kOwnFunctionCount = sizeof kOwnFunctions / sizeof kOwnFunctions[0];\n\n} // namespace lesh::runtime\n")
file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/generated/runtime/own_functions.cpp" CONTENT "${own_functions}")

# leshper: the line editor's state machine, its events and its effects.
#
# THE EDITOR, AND NOTHING THAT DRIVES IT (#168). `loop`, `tty`, `workers` and
# the shell handoff were here and are `lesh_ui`'s now: leshper is
# `step(state, event, now) -> effects` with no thread, fd, poll, timer or
# mailbox in it, and a host sends it events and performs its effects. What is
# left here has no `<poll.h>`, no `<termios.h>`, and no thread, fd or clock of
# its own - `<thread>` appears once, in `registry.cpp`, to hash a thread id for
# handle ownership.
#
# Links THE SUBSTRATE AND NOTHING ELSE (#168 Phase B). Not lesh_runtime, which
# is spec §4.4's rule made enforceable the same way every other one here is - a
# call into execution does not compile rather than being caught in review - and
# no longer lesh_syntax either. Running user code goes through the port #92
# shaped, whose lane-2 half is a spawn_request effect the host carries out;
# nothing in this target executes, parses or lexes anything.
#
# AND NOT THE PROMPT, since #170. `src/leshper/prompt/` was here; it is
# `src/ui/prompt/` now, because a prompt renders SHELL FACTS - cwd, exit status,
# jobs, time, the git branch - and that is host knowledge. The editor takes
# prompt BYTES (`loop_options::prompt` and a pen) and nothing else, and
# `abi.h` split at the same seam: the `lesh_prompt_*` verbs are
# `ui/prompt/abi.h`'s, and the registry carries the engine as an opaque `void*`
# so that no header here names `ui::prompt::engine`.
#
# AND NOT lesh_syntax EITHER, since #168 Phase B. It was linked here for one
# client: the highlighter called `parse()` and `complete.cpp` lexed to find the
# token under the cursor. Both were KNOWLEDGE - what a line MEANS and what a name
# COULD be - and both are `lesh_ui`'s now, so no file under `src/leshper/`
# includes `syntax/` at all. The editor's dependency is the substrate and nothing
# else: text, arena, grapheme widths, logging. C-1 to C-6 are still leshper's
# public API in the sense §4 means - the layer above may call them - but the
# editor itself does not, and the link line is what says so.
add_library(lesh_leshper STATIC
	src/leshper/decode.cpp
	src/leshper/decode.h
	src/leshper/blit.cpp
	src/leshper/blit.h
	src/leshper/banner.cpp
	src/leshper/banner.h
	src/leshper/completion_settings.h
	src/leshper/abi.h
	src/leshper/default_actions.h
	src/leshper/builtin_actions.cpp
	src/leshper/decoration.cpp
	src/leshper/decoration.h
	src/leshper/editor.cpp
	src/leshper/editor.h
	src/leshper/effect.h
	src/leshper/host.h
	src/leshper/layout.cpp
	src/leshper/layout.h
	src/leshper/pager.cpp
	src/leshper/pager.h
	src/leshper/pager_actions.cpp
	src/leshper/panel.cpp
	src/leshper/theme_spec.cpp
	src/leshper/chrome_setting.cpp
	src/leshper/panel_actions.cpp
	src/leshper/proposal.cpp
	src/leshper/proposal.h
	src/leshper/sgr.h
	src/leshper/style_grammar.h
	src/leshper/theme.h
	src/leshper/registry.cpp
	src/leshper/registry.h
	src/leshper/event.h
	src/leshper/keymap.cpp
	src/leshper/keymap.h
	src/leshper/key_codes.cpp
	src/leshper/kill_store.cpp
	src/leshper/kill_store.h
	src/leshper/vi.cpp
	src/leshper/vi.h
	src/leshper/state.h
	src/leshper/surface.cpp
	src/leshper/surface.h
	src/leshper/text.h
	src/leshper/undo.h)
target_link_libraries(lesh_leshper PUBLIC lesh_substrate)

# fiber: stackful cooperative fibers - the switcher, guard-page stacks, an
# instantiable scheduler and the one channel type v1 needs (#198, part of #82).
#
# BESIDE lesh_leshper, NOT ABOVE IT, and for the same reason: it links
# lesh_substrate AND NOTHING ELSE. That is the whole sweep-exemption argument for
# `Fiber*`, made enforceable the way every other rule here is - this target does
# not link lesh_syntax, lesh_runtime or lesh_ui, so a fiber that reached for a
# parse tree, a shell variable or a file descriptor would fail to link rather
# than fail review. What it depends on is assertions, the logger and libc.
#
# NOTHING LINKS IT YET. Step 0 is the probe and the scaffold: `lesh_tests` runs
# `Fiber*` and `lesh_bench` times a switch, and the shell binary does not name
# this target at all. Step 1 (#145) is what puts the scheduler inside
# `event_loop` and makes the reactors fibers; until then no shipped behaviour
# depends on a single line here.
#
# The vendored switcher is PRIVATE: `src/fiber/minicoro.cpp` is the one
# translation unit that compiles minicoro, and no header above it names an
# `mco_*` type - `stack.h` and `scheduler.h` forward-declare `struct mco_coro`
# and stop there. SYSTEM plus `-w` on that one source keeps the vendoring promise
# at the top of this file: somebody else's single-header library is neither held
# to our warning policy nor allowed to fail a `-Werror` release build. It IS
# instrumented, deliberately and unlike the other vendored trees - minicoro's
# `__sanitizer_*_switch_fiber` annotations are compiled in from
# `__has_feature(address_sanitizer)`, so a TU built without `-fsanitize=address`
# would hand ASan no fiber annotations at all and the gate would be measuring
# nothing.
add_library(lesh_fiber STATIC
	src/fiber/minicoro.cpp
	src/fiber/scheduler.cpp
	src/fiber/scheduler.h
	src/fiber/slot.h
	src/fiber/stack.cpp
	src/fiber/stack.h)
target_link_libraries(lesh_fiber PUBLIC lesh_substrate)
target_include_directories(lesh_fiber SYSTEM PRIVATE
	"${PROJECT_SOURCE_DIR}/third_party/minicoro")
set_source_files_properties(src/fiber/minicoro.cpp PROPERTIES COMPILE_OPTIONS "-w")

# LuaJIT (#258, ADR-0012): the vendored tree, built by UPSTREAM'S OWN `make`.
#
# Neovim's route rather than a CMake port: minilua, DynASM and buildvm generate
# the interpreter and half the headers, and a port would be 200 lines of that
# logic to re-check on every re-vendor. The tree is COPIED into the build
# directory first, because the Makefile writes its products beside its sources
# and `third_party/` stays exactly what upstream published.
#
# NOT `lesh_options`, and that is the point: no sanitizer and no warning flag of
# ours reaches LuaJIT's C. UBSan fires inside the VM by design (tagged pointers,
# shifts of negatives) and our `-fno-sanitize-recover=undefined` would abort on
# the first one. Debug instead gets LuaJIT's own checks, APICHECK and ASSERT.
# The host's ASan still sees the Lua heap: lesh creates its state with its own
# lua_Alloc over malloc (src/lua/runtime.cpp), so lj_alloc serves nothing there
# (aarch64 Linux aside, where ASan's heap is above GC64's 2^47 and lj_alloc,
# which maps below the line, stays the Lua heap).
#
# The JIT is compiled in; `src/lua/runtime.cpp` turns it off at state creation
# (ADR-0006's default). `MACOSX_DEPLOYMENT_TARGET` is mandatory on Darwin, and is
# the host's version unless a deployment target was configured - the same minos
# clang gives every other object in the link.
#
# NO PROFILER AND NO FFI (#362). Every libSystem import costs every launch
# ~48k instructions, used or not. The profiler is `setitimer`; the FFI's C
# library loader is `dlopen`, `dlsym`, `dlclose` and `dlerror`, and lesh's Lua
# reaches C through `lua_CFunction`s (ADR-0013), loads no native code (the
# binary exports nothing, #356) and has no use for `ffi`.
#
# LUA 5.2 COMPATIBILITY ON (#316, owner 2026-12-21; ADR-0024): `table.pack`,
# `table.unpack`, `__pairs`/`__ipairs`/`__len` on tables, the 5.2 `load` and
# `xpcall`, and `coroutine.running()` answering the main coroutine and `true`
# on the main thread instead of nil. Measured at no runtime cost (hook, key and
# reactor rows within noise), 224 bytes of binary and no new import.
#
# CHECKHOOK ON (#423, ADR-0013): every compiled loop looks at the hook mask once
# an iteration, so Ctrl-C and the reactors' deadline end it. Three instructions;
# without it a compiled `while true do end` never stops.
find_program(LESH_MAKE NAMES gmake make REQUIRED)
set(LUAJIT_BUILD_DIR "${CMAKE_BINARY_DIR}/luajit")
set(LUAJIT_LIBRARY "${LUAJIT_BUILD_DIR}/src/libluajit.a")
file(GLOB_RECURSE LUAJIT_VENDORED CONFIGURE_DEPENDS
	"${PROJECT_SOURCE_DIR}/third_party/luajit/src/*"
	"${PROJECT_SOURCE_DIR}/third_party/luajit/dynasm/*")
set(LUAJIT_XCFLAGS "-DLUAJIT_DISABLE_PROFILE -DLUAJIT_DISABLE_FFI -DLUAJIT_ENABLE_LUA52COMPAT -DLUAJIT_ENABLE_CHECKHOOK")
if(CMAKE_BUILD_TYPE STREQUAL "Debug")
	string(APPEND LUAJIT_XCFLAGS " -DLUA_USE_APICHECK -DLUA_USE_ASSERT")
endif()
# Not XCFLAGS, which its host tools are built with too.
set(LUAJIT_TRACE "")
if(LESH_FUNCTION_TRACE)
	set(LUAJIT_TRACE "TARGET_FLAGS=-finstrument-function-entry-bare")
endif()
set(LUAJIT_ENV "")
if(APPLE)
	set(LUAJIT_DEPLOYMENT_TARGET "${CMAKE_OSX_DEPLOYMENT_TARGET}")
	if(NOT LUAJIT_DEPLOYMENT_TARGET)
		execute_process(COMMAND sw_vers -productVersion
			OUTPUT_VARIABLE LUAJIT_DEPLOYMENT_TARGET OUTPUT_STRIP_TRAILING_WHITESPACE)
		string(REGEX MATCH "^[0-9]+\\.[0-9]+" LUAJIT_DEPLOYMENT_TARGET "${LUAJIT_DEPLOYMENT_TARGET}.0")
	endif()
	set(LUAJIT_ENV "MACOSX_DEPLOYMENT_TARGET=${LUAJIT_DEPLOYMENT_TARGET}")
endif()
# The flags are a dependency too: upstream's Makefile does not track them, so a
# change here must rebuild from clean. `file(CONFIGURE)` rewrites the file only
# when its content changes, which is what makes it a usable stamp.
file(CONFIGURE OUTPUT "${CMAKE_BINARY_DIR}/luajit-flags.txt"
	CONTENT "${CMAKE_C_COMPILER} ${LUAJIT_ENV} ${LUAJIT_XCFLAGS}\n")
add_custom_command(
	OUTPUT "${LUAJIT_LIBRARY}" "${LUAJIT_BUILD_DIR}/src/luajit.h"
	COMMAND ${CMAKE_COMMAND} -E copy_directory
		"${PROJECT_SOURCE_DIR}/third_party/luajit" "${LUAJIT_BUILD_DIR}"
	COMMAND ${CMAKE_COMMAND} -E env ${LUAJIT_ENV}
		${LESH_MAKE} -C "${LUAJIT_BUILD_DIR}/src" --no-print-directory -s clean
		"CC=${CMAKE_C_COMPILER}"
	COMMAND ${CMAKE_COMMAND} -E env ${LUAJIT_ENV}
		${LESH_MAKE} -C "${LUAJIT_BUILD_DIR}/src" -j8 --no-print-directory -s
		libluajit.a luajit.h BUILDMODE=static
		"CC=${CMAKE_C_COMPILER}" "XCFLAGS=${LUAJIT_XCFLAGS}" ${LUAJIT_TRACE}
	DEPENDS ${LUAJIT_VENDORED} "${CMAKE_BINARY_DIR}/luajit-flags.txt"
	COMMENT "Building vendored LuaJIT"
	VERBATIM)
add_custom_target(lesh_luajit_build DEPENDS "${LUAJIT_LIBRARY}")
# The include directory must exist at configure time for an IMPORTED target.
file(MAKE_DIRECTORY "${LUAJIT_BUILD_DIR}/src")
add_library(lesh_luajit STATIC IMPORTED GLOBAL)
set_target_properties(lesh_luajit PROPERTIES IMPORTED_LOCATION "${LUAJIT_LIBRARY}")
target_include_directories(lesh_luajit SYSTEM INTERFACE "${LUAJIT_BUILD_DIR}/src")
target_link_libraries(lesh_luajit INTERFACE ${CMAKE_DL_LIBS} m)
add_dependencies(lesh_luajit lesh_luajit_build)

# lua: THE EXTENSION RUNTIME (#258, ADR-0012). One lazily created `lua_State`
# per interactive process, init.lua, the bytecode cache and the `lesh` global.
#
# ABOVE lesh_runtime and BELOW lesh_ui: the bindings read and write
# `shell_state` and run shell code through the session's executor, and the
# session is what decides when init.lua runs. NOT linked by lesh_leshper, which
# still links the substrate and nothing else.
#
# LuaJIT is PRIVATE: no header under `src/lua/` includes a Lua header (they
# forward-declare `lua_State`), so nothing above this target compiles against
# LuaJIT's API, and the header self-containment check proves it.
#
# `src/lua/prelude.lua` (#276) - the config half of `lesh.*`, written in Lua
# over `lesh.api` - is compiled to bytecode at BUILD time by a host tool linked
# against the same libluajit.a, and embedded as a byte array: loading bytecode
# instead of parsing the source took ~0.14 ms off every start that uses it.
# The tool links LuaJIT and nothing of lesh's, so it gets no sanitizer.
add_executable(lesh_embed_bytecode src/lua/embed_bytecode.cpp)
target_link_libraries(lesh_embed_bytecode PRIVATE lesh_luajit)
add_custom_command(
	OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/generated/lua/prelude.cpp"
	COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/generated/lua"
	COMMAND lesh_embed_bytecode "${PROJECT_SOURCE_DIR}/src/lua/prelude.lua"
		"${CMAKE_CURRENT_BINARY_DIR}/generated/lua/prelude.cpp" lesh
	DEPENDS lesh_embed_bytecode "${PROJECT_SOURCE_DIR}/src/lua/prelude.lua"
	COMMENT "Compiling the Lua prelude to bytecode"
	VERBATIM)
# `src/lua/types.lua` (#287), what `leshper lua types` writes, embedded as text:
# const pages nothing reads until that command runs.
add_custom_command(
	OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/generated/lua/types.cpp"
	COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/generated/lua"
	COMMAND lesh_embed_bytecode --types "${PROJECT_SOURCE_DIR}/src/lua/types.lua"
		"${CMAKE_CURRENT_BINARY_DIR}/generated/lua/types.cpp"
	DEPENDS lesh_embed_bytecode "${PROJECT_SOURCE_DIR}/src/lua/types.lua"
	COMMENT "Embedding the Lua API's types"
	VERBATIM)
add_library(lesh_lua STATIC
	src/lua/api.cpp
	src/lua/api.h
	src/lua/bindings.cpp
	src/lua/bindings.h
	src/lua/builtin_input.cpp
	src/lua/builtin_input.h
	src/lua/cache.cpp
	src/lua/callbacks.cpp
	src/lua/callbacks.h
	src/lua/providers.cpp
	src/lua/providers.h
	src/lua/spec_compile.cpp
	src/lua/spec_compile.h
	src/lua/cache.h
	src/lua/check.cpp
	src/lua/check.h
	src/lua/context.cpp
	src/lua/context.h
	src/lua/jobs.cpp
	src/lua/jobs.h
	src/lua/key_bindings.cpp
	src/lua/key_bindings.h
	src/lua/lazy.cpp
	src/lua/lazy.h
	src/lua/reactors.cpp
	src/lua/runaway_guard.cpp
	src/lua/reactors.h
	src/lua/reload.cpp
	src/lua/reload.h
	src/lua/locations.cpp
	src/lua/themes.cpp
	src/lua/themes.h
	src/lua/locations.h
	src/lua/abbr.cpp
	src/lua/plugins.cpp
	src/lua/plugins.h
	src/lua/prelude.h
	src/lua/prelude.lua
	src/lua/protected.cpp
	src/lua/protected.h
	"${CMAKE_CURRENT_BINARY_DIR}/generated/lua/prelude.cpp"
	src/lua/types.h
	src/lua/types.lua
	"${CMAKE_CURRENT_BINARY_DIR}/generated/lua/types.cpp"
	src/lua/run.cpp
	src/lua/run.h
	src/lua/sound.cpp
	src/lua/sound.h
	src/lua/runtime.cpp
	src/lua/runtime.h
	src/lua/stdlib.cpp
	src/lua/stdlib.h
	src/lua/term.cpp
	src/lua/term_signals.cpp
	src/lua/term.h
	src/lua/timers.cpp
	src/lua/timers.h)
# `lesh_leshper` because `lesh.keymap`, `lesh.action` and the keys bound to Lua
# (#259) speak the editor's flat ABI - `leshper/abi.h` and nothing above it.
target_link_libraries(lesh_lua PUBLIC lesh_runtime lesh_leshper lesh_spec PRIVATE lesh_luajit)


# ui: THE HOST. The session that runs an interactive shell, the loop that drives
# the editor, the terminal, the workers, the timers, and the adapters that carry
# shell facts across (#164, #168).
#
# It owns everything with a thread, a descriptor or a clock in it, and drives
# leshper by sending events and performing the effects that come back - and by
# nothing else. `src/ui/loop.cpp` is the only caller of `step`.
#
# AND IT OWNS THE PROMPT ENGINE (#170). `src/ui/prompt/` is the engine, the
# seven built-in modules, the template language and the `lesh_prompt_*` ABI
# (`ui/prompt/abi.h`) - host state, because what a prompt renders is shell
# facts. `session.cpp` holds the one engine and hands the editor bytes.
#
# THE ONE LIBRARY THAT LINKS BOTH HALVES. `lesh_leshper` does not link
# `lesh_runtime` - spec §4.4 - so the shapes leshper declares have to be filled
# in somewhere that sees both, and this is that somewhere. Nothing in
# `lesh_leshper` may include `ui/`; the arrow points one way, and a file that
# drifted the other way would fail to link rather than fail review.
#
# NOT leshnici, which sits ABOVE this rather than beside it: the shipped
# extension set arrives through `run_interactive_shell`'s installer hook, which
# `src/main.cpp` fills in with `install_prompt_modules`. A
# `#include "leshnici/..."` from here would not link.
add_library(lesh_ui STATIC
	src/ui/completion.cpp
	src/ui/completion.h
	src/ui/completion_core.cpp
	src/ui/completion_provider.cpp
	src/ui/completion_provider.h
	src/ui/fish_completion.cpp
	src/ui/fish_completion.h
	src/ui/function_completion.cpp
	src/ui/function_completion.h
	src/ui/spec_cache.cpp
	src/ui/spec_cache.h
	src/ui/spec_completion.cpp
	src/ui/ssh_hosts.cpp
	src/ui/git_changes.cpp
	src/ui/git_stand_in.cpp
	src/ui/prompt_git.cpp
	src/ui/git_completion.cpp
	src/ui/git_refs.cpp
	src/ui/account_names.cpp
	src/ui/background_names.cpp
	src/ui/brew_names.cpp
	src/ui/cargo_names.cpp
	src/ui/docker_names.cpp
	src/ui/kube_names.cpp
	src/ui/manual_names.cpp
	src/ui/pip_names.cpp
	src/ui/process_names.cpp
	src/ui/man_options.cpp
	src/ui/project_completion.cpp
	src/ui/suitable_files.cpp
	src/ui/git_options.cpp
	src/ui/spec_completion.h
	src/ui/directory_cache.cpp
	src/ui/directory_cache.h
	src/ui/local_paths.cpp
	src/ui/local_paths.h
	src/ui/slow_paths.cpp
	src/ui/slow_paths.h
	src/ui/directory_picker.cpp
	src/ui/directory_picker.h
	src/ui/consoles.cpp
	src/ui/consoles.h
	src/ui/editor_host.cpp
	src/ui/editor_host.h
	src/ui/usage.cpp
	src/ui/usage.h
	src/ui/word_actions.cpp
	src/ui/directory_trail.h
	src/ui/word_actions.h
	src/ui/history_picker.cpp
	src/ui/history_picker.h
	src/ui/history_search.cpp
	src/ui/history_search.h
	src/ui/history/blob.cpp
	src/ui/history/import.cpp
	src/ui/history/import.h
	src/ui/history/blob.h
	src/ui/history/sqlite_reader.cpp
	src/ui/history/sqlite_reader.h
	src/ui/history/directories.cpp
	src/ui/history/directories.h
	src/ui/history/store.cpp
	src/ui/history/store.h
	src/ui/history/history_generated.h
	src/ui/history/locking.cpp
	src/ui/history/locking.h
	src/ui/history/log.cpp
	src/ui/history/log.h
	src/ui/history/vacuum.cpp
	src/ui/history/vacuum.h
	src/ui/line_context.cpp
	src/ui/line_context.h
	src/ui/line_hooks.cpp
	src/ui/loop.cpp
	src/ui/lua_check.cpp
	src/ui/lua_check.h
	src/ui/lua_types.cpp
	src/ui/lua_types.h
	src/ui/lua_complete_verbs.h
	src/ui/lua_host.cpp
	src/ui/loop.h
	src/ui/prompt/abi.h
	src/ui/prompt/prompt.cpp
	src/ui/prompt/prompt.h
	src/ui/prompt/themes.h
	src/ui/prompt_facts.h
	src/ui/prompt_themes.cpp
	src/ui/prompt_themes.h
	src/ui/prompt/module.h
	src/ui/prompt/module_char.h
	src/ui/prompt/module_duration.h
	src/ui/prompt/module_env.h
	src/ui/prompt/module_jobs.h
	src/ui/prompt/module_mode.h
	src/ui/prompt/module_path.h
	src/ui/prompt/module_status.h
	src/ui/prompt/module_time.h
	src/ui/prompt/modules.h
	src/ui/reactor_call.cpp
	src/ui/reactor_call.h
	src/ui/reactors.cpp
	src/ui/reactors.h
	src/ui/rex/client.cpp
	src/ui/rex/client.h
	src/ui/rex/ghostsnp.cpp
	src/ui/rex/ghostsnp.h
	src/ui/rex/grid.cpp
	src/ui/rex/grid.h
	src/ui/rex/save_under.cpp
	src/ui/rex/save_under.h
	src/ui/rex/wire.cpp
	src/ui/rex/wire.h
	src/ui/session.cpp
	src/ui/session.h
	src/ui/shell_knowledge.h
	src/ui/shell_side.h
	src/ui/shell_state_knowledge.h
	src/ui/terminal_caps.cpp
	src/ui/terminal_caps.h
	src/ui/terminal_integration.cpp
	src/ui/terminal_signals.cpp
	src/ui/loop_signals.cpp
	src/ui/terminal_modes.h
	src/ui/tty.cpp
	src/ui/tty.h)
# `lesh_fiber` since #202: `event_loop` owns a `fiber::scheduler` and gives every
# registered reactor a fiber in it, so the target that was named by nothing above
# `lesh_substrate` is now named by the host. PUBLIC because `ui/loop.h` includes
# `fiber/scheduler.h` and every consumer of the loop compiles it.
target_link_libraries(lesh_ui PUBLIC lesh_leshper lesh_runtime lesh_fiber lesh_lua)
# `leshper convert` (#412) is a library of its own so that its strings, which no
# start reads, come behind the editor's and Lua's in the link. Inside lesh_ui they
# lay between strings a start does read and spread those over one page more. It
# names no library to link, or CMake would move it.
add_library(lesh_convert STATIC src/ui/convert.cpp src/ui/convert.h)
target_compile_features(lesh_convert PRIVATE cxx_std_23)
target_include_directories(lesh_convert PRIVATE $<TARGET_PROPERTY:lesh_ui,INCLUDE_DIRECTORIES>)
target_compile_definitions(lesh_convert PRIVATE $<TARGET_PROPERTY:lesh_ui,COMPILE_DEFINITIONS>)
target_compile_options(lesh_convert PRIVATE $<TARGET_PROPERTY:lesh_ui,COMPILE_OPTIONS>)
target_link_libraries(lesh_ui PUBLIC lesh_convert)
# The vendored FlatBuffers runtime (#191, ADR-0010): Tier 1 of the history is
# one mmap'd FlatBuffer, and `src/ui/history/blob.cpp` plus the committed
# `history_generated.h` are the only files in the tree that include it.
#
# HEADER-ONLY, SO ADR-0005 IS UNTOUCHED - there is no library to link and no new
# runtime shared object; the templates compile into `lesh_ui` and vanish. There
# is also no build-time codegen: `flatc` is not a build dependency, because the
# generated header is committed and a test (not the build) is what checks it is
# current. See `third_party/flatbuffers/README.lesh.md`.
#
# SYSTEM, because the block at the top of this file promises that vendored code
# is not held to our warning policy, and `-Werror` in Release would otherwise
# make somebody else's header our problem.
#
# PUBLIC and not PRIVATE for one reason only: the header self-containment target
# below compiles every `src/ui/**.h` on its own, `history_generated.h` among
# them, and it needs the path to do it. No lesh header above `blob.cpp` includes
# flatbuffers - `blob.h` deliberately hides the builder behind a pimpl - so the
# dependency is invisible to `lesh_leshnici` and to the tests despite this.
target_include_directories(lesh_ui SYSTEM PUBLIC
	"${PROJECT_SOURCE_DIR}/third_party/flatbuffers/include")

# leshnici: the shipped extension set (#163).
#
# A layer ABOVE leshper, not inside it. What lives here is everything lesh ships
# on top of the editor's own machinery but does not owe it - prompt modules now,
# builtins later - and the direction of the arrow is the whole point: leshnici
# links lesh_ui, and neither ui nor leshper knows leshnici exists, so a module
# that reached back into the engine's internals would fail to link rather than
# fail review. Nothing in leshper's own targets may name a symbol from here.
#
# `src/main.cpp` installs it, since #164: it passes
# `leshnici::install_prompt_modules` to `run_interactive_shell` as the session's
# extension hook. `lesh_ui` does not link this target - leshnici is ABOVE ui -
# so an engine built anywhere else, a unit test or a tool, is the bare
# seven-module one.
add_library(lesh_leshnici STATIC
	src/leshnici/coreutils/builtins.cpp
	src/leshnici/coreutils/builtins.h
	src/leshnici/coreutils/byte_stream.h
	src/leshnici/coreutils/cat.cpp
	src/leshnici/coreutils/filevercmp.h
	src/leshnici/coreutils/grep/grep.cpp
	src/leshnici/coreutils/grep/regex.cpp
	src/leshnici/coreutils/grep/regex.h
	src/leshnici/coreutils/grep/ugrep_search.h
	src/leshnici/coreutils/head.cpp
	src/leshnici/coreutils/head_tail.h
	src/leshnici/coreutils/ls.cpp
	src/leshnici/coreutils/tail.cpp
	src/leshnici/functions/functions.cpp
	src/leshnici/functions/functions.h
	src/leshnici/jump/z.cpp
	src/leshnici/jump/z.h
	src/leshnici/leshnici.h
	src/leshnici/prompt/git.h
	src/leshnici/prompt/git_head.cpp
	src/leshnici/prompt/git_head.h
	src/leshnici/prompt/modules.cpp
	src/leshnici/prompt/modules.h)
# BOTH HALVES OF THE TREE, and #165 is what added the second. The prompt modules
# need `lesh_ui` (they register against `ui::prompt::engine`, #170); the extension builtins
# need `lesh_runtime` (they are `builtin_result (*)(shell_state&, char**)` and
# they install onto a `shell_state`). The direction of both arrows is unchanged
# and is the whole point: leshnici names them, neither of them names leshnici, so
# a builtin that reached back into the shell's own tables would fail to link
# rather than fail review.
target_link_libraries(lesh_leshnici PUBLIC lesh_ui lesh_runtime)

add_subdirectory("tools")

# The `lesh` binary. The session lives in lesh_ui now (#164); what is left here
# is the process - argument parsing, the floor check, the rc lookup, logging -
# and the ONE call that names the shipped extension set.
#
# THE ONLY PLACE IN THE TREE THAT SAYS `leshnici`. `lesh_ui` links
# `lesh_leshper` and `lesh_runtime` and not this, because leshnici is the layer
# ABOVE ui - the arrow runs leshnici -> ui, never back; main.cpp passes
# `&leshnici::install_prompt_modules` into
# `run_interactive_shell` and the session calls it on the engine it built.
#
# The graph is stated ONCE, on the libraries' PUBLIC link lines above; an
# executable names only the top of it. Listing the whole stack here as well
# handed every archive to the linker twice ("ld: warning: ignoring duplicate
# libraries"), and said nothing the libraries had not already said.
# THE STRINGS A START READS, on one page (#418): the linker keeps equal strings
# once, where the first object has them, so this file comes before all others.
# tools/order_file.py writes it, with src/lesh.order.
add_executable(lesh
	$<$<AND:$<CONFIG:Release>,$<PLATFORM_ID:Darwin>>:src/start_strings.cpp>
	src/main.cpp)
target_link_libraries(lesh PRIVATE lesh_leshnici)
# NO EXPORTED SYMBOLS (#356, ADR-0019 "Exported symbols"). The list is empty on
# purpose: nothing loads a native module into lesh, and every symbol exported by
# accident (~110 from LuaJIT, 14 C++ inline variables that made the image
# WEAK_DEFINES) cost dyld ~0.6 M instructions at every launch. On Linux an
# executable exports nothing without `-rdynamic`; `--exclude-libs,ALL` keeps
# the archives' symbols out of the dynamic table should anything ask for one.
# The Linux half is UNTESTED here (the owner's machine is macOS).
if(APPLE)
	target_link_options(lesh PRIVATE
		"LINKER:-exported_symbols_list,${CMAKE_CURRENT_SOURCE_DIR}/src/lesh.exports")
	set_property(TARGET lesh APPEND PROPERTY LINK_DEPENDS
		"${CMAKE_CURRENT_SOURCE_DIR}/src/lesh.exports")
	# THE FUNCTIONS A SCRIPT RUNS, SIDE BY SIDE (#435): a page of code first
	# touched is a page fault, and by source file they are spread over sixty
	# pages. tools/order_file.py writes the list; a stale name is ignored.
	target_link_options(lesh PRIVATE
		"$<$<CONFIG:Release>:LINKER:-order_file,${CMAKE_CURRENT_SOURCE_DIR}/src/lesh.order>")
	set_property(TARGET lesh APPEND PROPERTY LINK_DEPENDS
		"${CMAKE_CURRENT_SOURCE_DIR}/src/lesh.order")
	# The tables and the strings of a start come first in their sections (#418).
	# Each section begins a page, so that what comes before it, longer or shorter,
	# never cuts them in two.
	target_link_options(lesh PRIVATE
		"$<$<CONFIG:Release>:LINKER:-sectalign,__TEXT,__const,0x4000>"
		"$<$<CONFIG:Release>:LINKER:-sectalign,__TEXT,__cstring,0x4000>")
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
	target_link_options(lesh PRIVATE "LINKER:--exclude-libs,ALL")
endif()
# NO libc++ (#350 stage 6d, ADR-0019 "Stage 6d"). The binary imports nothing
# from it: no STL symbol, no exception, no `steady_clock::now`, and the headers'
# would-be throws abort in place (src/leshtl/libcpp_config.h). Debug keeps it,
# for the hardening checks' message handler. The three array/sized
# `operator new`/`delete` FlatBuffers' DefaultAllocator names are defined in
# src/flatbuffers_operators.cpp over tl::alloc (owner's choice), so nothing is
# left for libc++abi either. The release binary links only libSystem.
target_link_options(lesh PRIVATE $<$<NOT:$<CONFIG:Debug>>:-nostdlib++;-Wno-unused-command-line-argument>)
target_sources(lesh PRIVATE $<$<NOT:$<CONFIG:Debug>>:src/flatbuffers_operators.cpp>)
# LIBSYSTEM BOUND ON FIRST CALL (#435, ADR-0019 "Lazy libSystem"): dyld binds
# every import at launch, called or not, and that was half of `lesh -c true`.
# Release only, as Debug's sanitizers interpose the binds. Never LTO: the file
# is assembly that defines libc's names. lesh_tests carries it too, so the
# release test run covers it.
set_source_files_properties(src/lazy_libsystem.c PROPERTIES
	COMPILE_OPTIONS "-fno-lto;-fno-builtin;-fno-stack-protector")
if(APPLE)
	target_sources(lesh PRIVATE $<$<CONFIG:Release>:src/lazy_libsystem.c>)
endif()
# `lesh --version` says which build this is.
target_compile_definitions(lesh PRIVATE LESH_BUILD_TYPE="${CMAKE_BUILD_TYPE}")

add_executable(lesh_tests
	tests/base_tests.cpp
	tests/unit/test_main.cpp
	tests/unit/working_directory_tests.cpp
	tests/unit/allocation_tests.cpp
	tests/unit/array_tests.cpp
	tests/unit/assoc_tests.cpp
	tests/unit/gapped_array_tests.cpp
	tests/unit/typeset_tests.cpp
	tests/unit/layer_tests.cpp
	tests/unit/memory_limit_tests.cpp
	tests/unit/subshell_layer_tests.cpp
	tests/unit/debug_trap_tests.cpp
	tests/unit/emulate_tests.cpp
	tests/unit/hook_array_tests.cpp
	tests/unit/parameter_flag_tests.cpp
	tests/unit/conditional_tests.cpp
	tests/unit/arithmetic_tests.cpp
	tests/unit/builtin_registry_tests.cpp
	tests/unit/zsh_function_folders_tests.cpp
	tests/unit/cd_tests.cpp
	tests/unit/cooperation_tests.cpp
	tests/unit/arena_tests.cpp
	tests/unit/job_report_tests.cpp
	tests/unit/lexer_tests.cpp
	tests/unit/leshper_selection_tests.cpp
	tests/unit/ui_highlight_tests.cpp
	tests/unit/ui_line_context_tests.cpp
	tests/unit/ui_autosuggest_tests.cpp
	tests/unit/leshper_tests.cpp
	tests/unit/leshper_paste_tests.cpp
	tests/unit/terminal_integration_tests.cpp
	tests/unit/terminal_signals_tests.cpp
	tests/unit/ui_pty_tests.cpp
	tests/unit/ui_session_tests.cpp
	tests/unit/ui_convert_tests.cpp
	tests/unit/leshper_replay_tests.cpp
	tests/unit/log_tests.cpp
	tests/unit/lua_tests.cpp
	tests/unit/lua_builtin_spec_tests.cpp
	tests/unit/lua_builtin_input_tests.cpp
	tests/unit/lua_input_pty_tests.cpp
	tests/unit/lua_hooks_tests.cpp
	tests/unit/lua_term_tests.cpp
	tests/unit/lua_keys_tests.cpp
	tests/unit/lua_lazy_tests.cpp
	tests/unit/lua_plugins_tests.cpp
	tests/unit/lua_types_tests.cpp
	tests/unit/lua_safety_tests.cpp
	tests/unit/lua_reload_tests.cpp
	tests/unit/lua_async_tests.cpp
	tests/unit/lua_reactor_tests.cpp
	tests/unit/lua_unwind_tests.cpp
	tests/unit/leshper_decoration_tests.cpp
	tests/unit/leshper_layout_tests.cpp
	tests/unit/leshper_pager_tests.cpp
	tests/unit/leshper_panel_tests.cpp
	tests/unit/leshper_theme_roles_tests.cpp
	tests/unit/leshper_popup_tests.cpp
	tests/unit/leshper_auto_popup_tests.cpp
	tests/unit/ui_auto_popup_tests.cpp
	tests/unit/ui_popup_refilter_tests.cpp
	tests/unit/ui_git_changes_tests.cpp
	tests/unit/ui_prompt_git_tests.cpp
	tests/unit/ui_git_completion_tests.cpp
	tests/unit/ui_git_refs_tests.cpp
	tests/unit/ui_project_completion_tests.cpp
	tests/unit/ui_suitable_files_tests.cpp
	tests/unit/ui_man_options_tests.cpp
	tests/unit/ui_docker_names_tests.cpp
	tests/unit/ui_background_names_tests.cpp
	tests/unit/ui_ssh_hosts_tests.cpp
	tests/unit/ui_late_answer_tests.cpp
	tests/unit/ui_usage_tests.cpp
	tests/unit/leshper_hyperlink_tests.cpp
	tests/unit/leshper_row_template_tests.cpp
	tests/unit/leshnici_builtins_tests.cpp
	tests/unit/leshnici_git_tests.cpp
	tests/unit/leshnici_function_tests.cpp
	tests/unit/leshnici_clipboard_tests.cpp
	tests/unit/leshnici_grep_tests.cpp
	tests/unit/leshnici_git_cache_tests.cpp
	tests/unit/leshtl_tests.cpp
	tests/unit/lazy_libsystem_tests.cpp
	tests/unit/banner_tests.cpp
	tests/unit/ui_prompt_tests.cpp
	tests/unit/ui_prompt_zsh_tests.cpp
	tests/unit/leshper_style_grammar_tests.cpp
	tests/unit/ui_style_grammar_tests.cpp
	tests/unit/leshper_proposal_tests.cpp
	tests/unit/ui_proposal_tests.cpp
	tests/unit/ui_loop_tests.cpp
	tests/unit/ui_reactor_fiber_tests.cpp
	tests/unit/ui_rex_tests.cpp
	tests/unit/ui_terminal_probe_tests.cpp
	tests/unit/args_tests.cpp
	tests/unit/executor_tests.cpp
	tests/unit/spawn_tests.cpp
	tests/unit/pipeline_lane_tests.cpp
	tests/unit/pipeline_status_tests.cpp
	tests/unit/env_file_tests.cpp
	tests/unit/abbreviation_tests.cpp
	tests/unit/path_builtin_tests.cpp
	tests/unit/last_in_place_tests.cpp
	tests/unit/stack_room_tests.cpp
	tests/unit/script_host_tests.cpp
	tests/unit/environment_tests.cpp
	tests/unit/file_palette_tests.cpp
	tests/unit/file_watch_tests.cpp
	tests/unit/getopts_tests.cpp
	tests/unit/grapheme_tests.cpp
	tests/unit/unicode_ctype_tests.cpp
	tests/unit/shell_name_tests.cpp
	tests/unit/history_store_tests.cpp
	tests/unit/ui_history_blob_tests.cpp
	tests/unit/ui_history_log_tests.cpp
	tests/unit/ui_history_search_tests.cpp
	tests/unit/ui_history_property_tests.cpp
	tests/unit/ui_history_stale_tests.cpp
	tests/unit/ui_history_shared_tests.cpp
	tests/unit/ui_history_import_tests.cpp
	tests/unit/ui_history_picker_tests.cpp
	tests/unit/ui_directory_picker_tests.cpp
	tests/unit/ui_history_recall_tests.cpp
	tests/unit/ui_history_tests.cpp
	tests/unit/ui_history_vacuum_tests.cpp
	tests/unit/leshper_keymap_tests.cpp
	tests/unit/ui_bind_tests.cpp
	tests/unit/leshper_vi_tests.cpp
	tests/unit/leshper_history_tests.cpp
	tests/unit/leshper_zsh_widget_tests.cpp
	tests/unit/leshper_picker_tests.cpp
	tests/unit/leshper_history_panel_tests.cpp
	tests/unit/ui_command_kind_tests.cpp
	tests/unit/ui_knowledge_tests.cpp
	tests/unit/ui_completion_tests.cpp
	tests/unit/ui_completion_provider_tests.cpp
	tests/unit/fish_reference.cpp
	tests/unit/ui_fish_spec_tests.cpp
	tests/unit/ui_spec_cache_tests.cpp
	tests/unit/ui_word_action_tests.cpp
	tests/unit/ui_completion_spec_tests.cpp
	tests/unit/ui_directory_cache_tests.cpp
	tests/unit/ui_slow_paths_tests.cpp
	tests/unit/ui_directory_store_tests.cpp
	tests/unit/invocation_tests.cpp
	tests/unit/measure_tests.cpp
	tests/unit/options_tests.cpp
	tests/unit/expander_tests.cpp
	tests/unit/fiber_tests.cpp
	tests/unit/pattern_tests.cpp
	tests/unit/zpattern_tests.cpp
	tests/unit/deparse_tests.cpp
	tests/unit/parser_tests.cpp
	tests/unit/syntax_cursor_tests.cpp
	tests/unit/prompt_builtin_tests.cpp
	tests/unit/prompt_themes_tests.cpp
	tests/unit/alias_packs_tests.cpp
	tests/unit/print_builtin_tests.cpp
	tests/unit/printf_builtin_tests.cpp
	tests/unit/read_tests.cpp
	tests/unit/readonly_tests.cpp
	tests/unit/test_builtin_tests.cpp
	tests/unit/utility_builtins_tests.cpp
	tests/unit/signal_tests.cpp
	tests/unit/sound_tests.cpp
	tests/unit/substrate_contract_tests.cpp)
# `lesh_fiber` IS NO LONGER NAMED HERE (#202). It used to be, because nothing
# else in the tree linked it; `lesh_ui` links it PUBLIC now, so it arrives
# transitively through `lesh_leshnici`, and naming it as well makes the linker say
# "ignoring duplicate libraries" on every build.
# `gtest`, not `gtest_main`: tests/unit/test_main.cpp is gtest_main plus the
# listener that fails a case which leaves the working directory moved (#257).
target_link_libraries(lesh_tests PRIVATE lesh_leshnici gtest)
if(APPLE)
	target_sources(lesh_tests PRIVATE $<$<CONFIG:Release>:src/lazy_libsystem.c>)
	target_compile_definitions(lesh_tests PRIVATE $<$<CONFIG:Release>:LESH_LAZY_TABLE>)
endif()
# The Lua headers, for LuaUnwind (#361): its cases are lua_CFunctions of their own.
target_link_libraries(lesh_tests PRIVATE lesh_luajit)
# The grapheme tests read the vendored UCD conformance file rather than a
# generated fixture, so a stale table cannot be validated by an equally stale
# expectation (#108).
target_compile_definitions(lesh_tests PRIVATE
	LESH_UCD_DIR="${PROJECT_SOURCE_DIR}/third_party/ucd")
# Same argument one directory over (#191): `history_generated.h` is committed
# rather than generated by the build, so something has to prove it is still what
# `flatc` emits from `history.fbs`. `UiHistoryBlobSchema.GeneratedHeaderIsCurrent`
# regenerates and diffs when `flatc` is on PATH and skips when it is not - so a
# machine without the schema compiler does not report a false regression, and a
# machine with one catches a hand-edited generated file.
target_compile_definitions(lesh_tests PRIVATE
	LESH_HISTORY_SCHEMA_DIR="${PROJECT_SOURCE_DIR}/src/ui/history")
# Real SQLite files for `leshper import atuin` (#251), made by the script beside
# them with the sqlite3 CLI and committed, so the tests need no sqlite3.
target_compile_definitions(lesh_tests PRIVATE
	LESH_FIXTURE_DIR="${PROJECT_SOURCE_DIR}/tests/fixtures")
# `LuaTypes` reads the C bindings' argument counts from their source (#287): a
# lua_CFunction does not say how many it takes.
target_compile_definitions(lesh_tests PRIVATE
	LESH_LUA_SOURCE_DIR="${PROJECT_SOURCE_DIR}/src/lua")
# The variable table's index against ankerl::unordered_dense (#350 stage 2).
# ankerl is a test-time comparator under tests/third_party/, SYSTEM so its
# warnings are not ours; nothing in src/ sees it. Release numbers only.
add_executable(lesh_name_table_bench tests/bench/name_table_bench.cpp)
target_link_libraries(lesh_name_table_bench PRIVATE lesh_substrate)
target_include_directories(lesh_name_table_bench SYSTEM PRIVATE
	"${PROJECT_SOURCE_DIR}/tests/third_party")
# The pty test drives the REAL binary rather than a session forked out of the
# test process (#134). It has to: `loop.cpp` captures the process's pid at static
# initialization to tell a forked child from the shell, so a session forked out
# of an already-running gtest binary sees every signal as "delivered to a child"
# and re-raises it. Exec'ing the shell is also the honest test - main.cpp's floor
# check, its rc lookup and its logging setup are all on the path.
target_compile_definitions(lesh_tests PRIVATE LESH_BINARY="$<TARGET_FILE:lesh>")
add_executable(lesh_idle_process tests/fixtures/idle_process.c)
target_compile_definitions(lesh_tests PRIVATE LESH_IDLE_PROCESS="$<TARGET_FILE:lesh_idle_process>")
add_dependencies(lesh_tests lesh_idle_process)
add_dependencies(lesh_tests lesh)

# WITH A LIMIT ON THE MEMORY OF ALL IT STARTS (#493): one shell that reads output
# without an end takes the machine down before any timeout.
find_package(Python3 COMPONENTS Interpreter)
set(LESH_GUARDED "")
set(LESH_GUARDED_TESTS "")
if(Python3_Interpreter_FOUND)
	set(LESH_GUARDED ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tools/memory_guard.py run)
	# A full sanitized run comes to over 2 GB, in blocks ASan keeps back after they
	# are freed. What the tests start keeps the usual limit.
	set(LESH_GUARDED_TESTS ${LESH_GUARDED} --own 4096)
	add_test(NAME memory_guard
		COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tools/memory_guard_test.py)
endif()

add_test(NAME lesh_tests COMMAND ${LESH_GUARDED_TESTS} $<TARGET_FILE:lesh_tests>)

# The cases that nest, once more on the stack a user has (#485): ctest raises its
# own limit to the maximum, 64 MB on macOS, and what it starts inherits that.
add_test(NAME lesh_tests_users_stack
	COMMAND ${LESH_GUARDED} /bin/sh -c "ulimit -S -s 8176 && exec \"$1\" \"$2\"" sh $<TARGET_FILE:lesh_tests>
		"--gtest_filter=LuaBindings.Cmd*:ExecutorTest.FunctionNest*:ExecutorTest.EvalRecursion*:ExecutorTest.CompoundCommandsNested*:ConditionalParse.*:ArithmeticTest.*Nesting*:ArithmeticRecursion.*:ParserTest.Nesting*:ParserTest.ACopied*")

# THE LSan POSITIVE CONTROL (#198). `FiberLsan.ABlockHeldOnlyByAParkedFiberStackIsNotReported`
# asserts that LeakSanitizer does NOT report a block reachable only from a parked
# fiber's mmap'd stack - and a negative assertion about a detector is worthless
# unless something proves the detector was awake. This is that something: the
# same allocation, on the same kind of fiber frame, with the stack unmapped
# underneath it, run in a process of its own.
#
# WILL_FAIL inverts the verdict, so the case passes when the process exits
# non-zero (LSan reported the leak) and FAILS when the process exits clean. The
# day LSan stops seeing this shape - a sanitizer upgrade, a platform change, a
# stray `detect_leaks=0` - this case goes red on an otherwise green gate, which
# is the only way the negative control's silence keeps meaning anything.
#
# Debug only: there is no LeakSanitizer in the other configurations, so the
# process would exit 0 and WILL_FAIL would report a failure that is really just
# "you are not running the gate".
#
# The test itself is DISABLED_ in the binary, so the ordinary `lesh_tests` run
# does not deliberately leak 500 KB; only this case runs it, by name.
if(CMAKE_BUILD_TYPE STREQUAL "Debug")
	add_test(NAME fiber_lsan_positive_control
		COMMAND lesh_tests
			--gtest_also_run_disabled_tests
			--gtest_filter=FiberLsanPositiveControl.DISABLED_DroppedBlockIsReported)
	set_tests_properties(fiber_lsan_positive_control PROPERTIES
		WILL_FAIL TRUE
		ENVIRONMENT "ASAN_OPTIONS=detect_leaks=1")
endif()

# Differential conformance: every snippet in tests/spec runs through lesh and
# through a reference shell, and stdout plus exit status must match. dash is
# authoritative for the POSIX floor (ADR-0001); zsh only for the curated layer.
# Skipped rather than failed when the reference shell is absent, so a machine
# without dash does not report a false regression.
# Header self-containment. Every header must compile on its own, with nothing
# included before it. Splitting the monolith turned up two headers that only
# compiled because something else had already pulled in <algorithm> and
# <functional> - the kind of defect that stays invisible until an unrelated
# include is removed, and then breaks a file nobody touched.
file(GLOB_RECURSE LESH_PUBLIC_HEADERS
	RELATIVE ${PROJECT_SOURCE_DIR}/src
	${PROJECT_SOURCE_DIR}/src/leshtl/*.h
	${PROJECT_SOURCE_DIR}/src/substrate/*.h
	${PROJECT_SOURCE_DIR}/src/syntax/*.h
	${PROJECT_SOURCE_DIR}/src/fiber/*.h
	${PROJECT_SOURCE_DIR}/src/sound/*.h
	${PROJECT_SOURCE_DIR}/src/leshper/*.h
	${PROJECT_SOURCE_DIR}/src/leshnici/*.h
	${PROJECT_SOURCE_DIR}/src/runtime/*.h
	${PROJECT_SOURCE_DIR}/src/lua/*.h
	${PROJECT_SOURCE_DIR}/src/ui/*.h)
set(SELF_CONTAINMENT_DIR ${CMAKE_CURRENT_BINARY_DIR}/self_containment)
file(MAKE_DIRECTORY ${SELF_CONTAINMENT_DIR})
set(SELF_CONTAINMENT_SOURCES "")
foreach(header ${LESH_PUBLIC_HEADERS})
	string(REPLACE "/" "_" stem "${header}")
	string(REPLACE ".h" "" stem "${stem}")
	set(generated ${SELF_CONTAINMENT_DIR}/selftest_${stem}.cpp)
	file(WRITE ${generated} "#include \"${header}\"\n")
	list(APPEND SELF_CONTAINMENT_SOURCES ${generated})
endforeach()
add_library(lesh_header_self_containment OBJECT ${SELF_CONTAINMENT_SOURCES})
# lesh_luajit: src/lua/push_value.h needs lua.h, which lesh_lua keeps private.
target_link_libraries(lesh_header_self_containment PRIVATE lesh_leshnici lesh_luajit)

# The committed src/substrate/unicode_tables.h (and, since #397,
# unicode_ctype_tables.h) must be exactly what the
# generator emits from the vendored UCD (#108). The 766 conformance cases prove
# the rules agree with the table; only this proves the table agrees with Unicode.
# A hand-edited or half-regenerated table is a wrong answer that still compiles.
if(Python3_Interpreter_FOUND)
	add_test(NAME unicode_tables_current
		COMMAND ${Python3_EXECUTABLE}
			${PROJECT_SOURCE_DIR}/tools/gen_unicode_tables.py --check)
endif()

# The release lesh links only libSystem (#350 stage 6d, #357). This keeps it so:
# no new dylib, no library's import count up, no weak-def import. Release on
# macOS only - the debug binary links libc++ on purpose. The test reads the
# built binary, so it needs a single-config Release build.
if(APPLE AND CMAKE_BUILD_TYPE STREQUAL "Release" AND Python3_Interpreter_FOUND)
	add_test(NAME dynamic_surface
		COMMAND ${Python3_EXECUTABLE}
			${PROJECT_SOURCE_DIR}/tools/dynamic_surface.py $<TARGET_FILE:lesh>)
endif()

find_program(DASH_EXECUTABLE dash)
if(DASH_EXECUTABLE AND Python3_Interpreter_FOUND)
	# ONE axis, because there is one shell. The corpus ran twice - once per front
	# end - for as long as both were live (#8); #28 deleted legacy, and with it the
	# axis that measured a quarantine against dash.
	#
	# Under the sh preset (#329, D11): a plain lesh is the lesh preset, which is
	# zsh's, and dash is the POSIX reference, so lesh runs as `--emulate sh`.
	add_test(NAME spec_dash
		COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tools/spec_run.py
			--shell $<TARGET_FILE:lesh>
			--shell-arg=--emulate --shell-arg=sh
			--ref ${DASH_EXECUTABLE}
			${PROJECT_SOURCE_DIR}/tests/spec)
else()
	message(STATUS "spec_dash test skipped: need dash and python3")
endif()
# THE ZSH AXIS (#283): the curated zsh layer, against the shell it curates. Two
# corpora because the layer has two readings (#329, D11):
#   spec_zsh         both shells with `-o shwordsplit -o globsubst +o nomatch`
#                    (#319 item 8: lesh's command line takes zsh's names):
#                    unquoted expansions split and glob, and a pattern that
#                    matches nothing stays itself. Not a preset - sh would
#                    also turn on ksharrays.
#   spec_zsh_native  a plain lesh, the lesh preset, against zsh's defaults.
# `-f` for zsh in both, or `zsh -c` sources the user's .zshenv.
find_program(ZSH_EXECUTABLE zsh)
if(ZSH_EXECUTABLE AND Python3_Interpreter_FOUND)
	add_test(NAME spec_zsh
		COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tools/spec_run.py
			--shell $<TARGET_FILE:lesh>
			--shell-arg=-o --shell-arg=shwordsplit --shell-arg=-o --shell-arg=globsubst
			--shell-arg=+o --shell-arg=nomatch
			--ref ${ZSH_EXECUTABLE}
			--ref-arg=-f --ref-arg=-o --ref-arg=shwordsplit --ref-arg=-o --ref-arg=globsubst
			--ref-arg=+o --ref-arg=nomatch
			${PROJECT_SOURCE_DIR}/tests/spec_zsh)
	add_test(NAME spec_zsh_native
		COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tools/spec_run.py
			--shell $<TARGET_FILE:lesh>
			--ref ${ZSH_EXECUTABLE}
			--ref-arg=-f
			${PROJECT_SOURCE_DIR}/tests/spec_zsh_native)
	# The never-fork yardstick's correctness step (tools/nofork_cases.py): five
	# cases, same output in lesh, lesh under LESH_SPAWN=fork and zsh. Its timing
	# step is release-only and run by hand.
	add_test(NAME nofork_cases
		COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tools/nofork_cases.py
			--check-only --lesh $<TARGET_FILE:lesh> --zsh ${ZSH_EXECUTABLE})
else()
	message(STATUS "spec_zsh tests skipped: need zsh and python3")
endif()
# THE BASH AXIS (#320): where bash and lesh's bash preset agree, `[[` first of
# all; lesh runs as `--emulate bash` (#329, D11). bash 4 or later: macOS's /bin/bash is 3.2, which has no `[[ -v` and
# exits on an `||`-tested `[[` under errexit.
find_program(BASH_EXECUTABLE NAMES bash HINTS /opt/homebrew/bin /usr/local/bin NO_DEFAULT_PATH)
if(NOT BASH_EXECUTABLE)
	find_program(BASH_EXECUTABLE bash)
endif()
if(BASH_EXECUTABLE)
	execute_process(COMMAND ${BASH_EXECUTABLE} -c "echo \${BASH_VERSINFO[0]}"
		OUTPUT_VARIABLE LESH_BASH_MAJOR OUTPUT_STRIP_TRAILING_WHITESPACE)
endif()
if(BASH_EXECUTABLE AND LESH_BASH_MAJOR GREATER_EQUAL 4 AND Python3_Interpreter_FOUND)
	add_test(NAME spec_bash
		COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tools/spec_run.py
			--shell $<TARGET_FILE:lesh>
			--shell-arg=--emulate --shell-arg=bash
			--ref ${BASH_EXECUTABLE}
			${PROJECT_SOURCE_DIR}/tests/spec_bash)
else()
	message(STATUS "spec_bash test skipped: need bash 4 or later and python3")
endif()
