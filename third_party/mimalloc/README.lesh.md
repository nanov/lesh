# mimalloc (vendored allocator behind lesh's entry point)

Upstream: <https://github.com/microsoft/mimalloc>
Tag: **`v3.7.2`**, the release #333 round 2 built and measured.

Source: the tag tarball.

| what | source | SHA-256 |
|---|---|---|
| tarball | <https://github.com/microsoft/mimalloc/archive/refs/tags/v3.7.2.tar.gz> | `17dc88504eeb6afd06608fb3ee9ded73e1b482a8a606fbccf195a0fd3200b7eb` |

Copied from the tarball here: `src/`, `include/`, `cmake/`, `CMakeLists.txt`,
`mimalloc.pc.in` (the CMakeLists configures it) and `LICENSE`. Left out: `bin/`
(Windows redirection DLLs), `doc/`, `docs/`, `test/`, `ide/`, `contrib/`, the
readme and the CI files, none of which the build reads.

Licence: MIT, `LICENSE`, copied verbatim.

## NOTHING HERE IS MODIFIED

Every vendored file is the published byte. What lesh chooses is set from our
side, in `CMakeLists.txt`'s mimalloc block (ADR-0019):

- built by upstream's own CMake as a SEPARATE project (`ExternalProject`), into
  `build/<preset>/mimalloc/`. As a separate project its `CMAKE_SOURCE_DIR` is
  this directory, so upstream's `git describe` probe finds no `.git` and does
  not make lesh's index a configure dependency;
- `MI_OVERRIDE=OFF`: malloc, `operator new` and the system zone are untouched.
  lesh reaches mimalloc only through `lesh::tl::alloc`/`realloc`/`free`
  (`src/leshtl/heap.h`) and, on macOS, the release Lua state's allocator
  (`src/lua/runtime.cpp`);
- static only (`MI_BUILD_SHARED=OFF`, `MI_BUILD_OBJECT=OFF`,
  `MI_BUILD_TESTS=OFF`), `CMAKE_BUILD_TYPE=Release` whatever lesh's own type is;
- `-DMI_PRIM_HAS_PROCESS_ATTACH=1`: no load-time constructor. mimalloc
  initialises on the first allocation through it, so `lesh -c true` pays
  nothing for a heap it never touches (#333: +3.1% instructions eager, +1.9%
  lazy). The same flag drops the exit-time destructor; the process's pages go
  back with the process;
- upstream compiles with `-fvisibility=hidden`, so the `mi_*` symbols link into
  the lesh binary and are exported from it under no name (`nm -gU`);
- `MI_OPT_ARCH` keeps upstream's default: on arm64 that is `-march=armv8.1-a`
  (LSE atomics), which every Apple Silicon machine has.

Debug builds do not build it: `LESH_ALLOCATOR` is forced to `system` there so
AddressSanitizer sees every block.

## Re-vendoring

```sh
V=<new tag, e.g. v3.7.3>
curl -sSL -o /tmp/mimalloc.tar.gz "https://github.com/microsoft/mimalloc/archive/refs/tags/$V.tar.gz"
shasum -a 256 /tmp/mimalloc.tar.gz
rm -rf third_party/mimalloc/{src,include,cmake,CMakeLists.txt,mimalloc.pc.in,LICENSE}
tar -xzf /tmp/mimalloc.tar.gz -C /tmp
cp -R /tmp/mimalloc-${V#v}/{src,include,cmake,CMakeLists.txt,mimalloc.pc.in,LICENSE} third_party/mimalloc/
```

Record the tag and the hash above. Then run the gate, and the release
`lesh_tests` on the default build (CLAUDE.md, "Measuring"): the sanitized gate
never runs mimalloc.
