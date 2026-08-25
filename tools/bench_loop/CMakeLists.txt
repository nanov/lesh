# The event-loop probes (issue #115). A benchmark target only: nothing here is
# linked into `lesh`, and nothing in src/ is touched.
#
# kqueue is the hand-rolled path, so this target only exists on kqueue platforms.
# On anything else it is silently absent rather than a build failure, because a
# benchmark that cannot run is not a broken build.
if(NOT (APPLE OR CMAKE_SYSTEM_NAME MATCHES "BSD|DragonFly"))
	message(STATUS "lesh_bench_loop skipped: kqueue only")
	return()
endif()

set(LIBUV_DIR "${PROJECT_SOURCE_DIR}/include/libuv")
if(NOT EXISTS "${LIBUV_DIR}/include/uv.h")
	message(STATUS
		"lesh_bench_loop skipped: include/libuv is empty.\n"
		"  Fix: git submodule update --init --recursive")
	return()
endif()

# ADR-0005: vendored, built from source by us, statically linked. `uv_a` is
# libuv's static target; the shared library is not built at all, so nothing here
# can accidentally acquire a runtime dependency on it.
#
# EXCLUDE_FROM_ALL keeps libuv out of every other build in the tree: it compiles
# only when a bench_loop target asks for it. The probes are the only consumer
# until the decision on #115 is made.
set(LIBUV_BUILD_SHARED OFF CACHE BOOL "" FORCE)
set(LIBUV_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(LIBUV_BUILD_BENCH OFF CACHE BOOL "" FORCE)
set(ENABLE_CLANG_TIDY OFF CACHE BOOL "" FORCE)
add_subdirectory("${LIBUV_DIR}" "${CMAKE_BINARY_DIR}/libuv" EXCLUDE_FROM_ALL)

# The probes are held to the project's own flags (lesh_options) so that the two
# paths under test are compiled the same way as each other AND the same way as
# the shell would compile them. Vendored libuv keeps its own flags, as every
# other vendored dependency in this tree does.
add_executable(lesh_bench_loop
	main.cpp
	loop_kqueue.h
	loop_uv.h
	probe_common.h)
target_link_libraries(lesh_bench_loop PRIVATE lesh_options uv_a)
target_include_directories(lesh_bench_loop PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")

# The size probe: one source, compiled twice, identical in every respect except
# which loop it links. The delta between the two stripped binaries is the
# ADR-0005 number.
add_executable(lesh_bench_loop_size_hand size_probe.cpp)
target_link_libraries(lesh_bench_loop_size_hand PRIVATE lesh_options)
target_include_directories(lesh_bench_loop_size_hand PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")

add_executable(lesh_bench_loop_size_uv size_probe.cpp)
target_compile_definitions(lesh_bench_loop_size_uv PRIVATE LESH_LOOP_UV)
target_link_libraries(lesh_bench_loop_size_uv PRIVATE lesh_options uv_a)
target_include_directories(lesh_bench_loop_size_uv PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")

foreach(t lesh_bench_loop lesh_bench_loop_size_hand lesh_bench_loop_size_uv)
	# openpty(3) lives in libutil on the BSDs; on macOS it is in libSystem.
	if(NOT APPLE)
		target_link_libraries(${t} PRIVATE util)
	endif()
endforeach()
