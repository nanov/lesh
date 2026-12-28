# LuaJIT (vendored extension runtime)

Upstream: <https://github.com/LuaJIT/LuaJIT>, branch `v2.1`
Commit: **`b82d612fe6d4d9901e63cb9fb9d7ddd201b03180`** (short `b82d612`,
2026-11-28, "Reset buf->L after __tostring metamethod call"). This is the
commit Neovim and Homebrew pin. `luajit -v` for it reads `LuaJIT 2.1.1795877850`:
v2.1 is a rolling release, the patch number is the commit's Unix timestamp
(`.relver`), and there are no tags, so the pin is the hash.

Source: the commit tarball, as Neovim fetches it.

| what | source | SHA-256 |
|---|---|---|
| tarball | <https://github.com/LuaJIT/LuaJIT/archive/b82d612fe6d4d9901e63cb9fb9d7ddd201b03180.tar.gz> | `f3d3ac2702e8fac5e7db30d8ac8092e5180113f769d6f5ae0ac88d1f79c2ae9e` |

The tarball's `src/` was also checked byte for byte against a `git clone` of the
same commit (`diff -r`, no differences).

Copied from the tarball here: `src/`, `dynasm/`, `COPYRIGHT`, `README`,
`Makefile` and `.relver`. Left out: `doc/` and `etc/`, which the build does not
read. `.relver` matters: without a `.git` beside it, `src/Makefile` reads the
version number from it.

Licence: MIT, `COPYRIGHT`, copied verbatim.

## NOTHING HERE IS MODIFIED

Every vendored file is the published byte. Every choice lesh makes is made from
our side, in `CMakeLists.txt`'s LuaJIT block:

- the tree is copied into the build directory and built there with upstream's
  own `make` (`BUILDMODE=static`, target `libluajit.a`), so generated files
  (`luajit.h`, `lj_vm.S`, the `*def.h` headers) never land in the source tree;
- `CC` is the preset's clang, and `MACOSX_DEPLOYMENT_TARGET` is set (the
  Makefile refuses to build on Darwin without it);
- **no sanitizer flags.** UBSan fires inside the VM by design (tagged pointers,
  shifts of negative values), and lesh's `-fno-sanitize-recover=undefined`
  would abort on the first one. Debug builds add `LUAJIT_USE_SYSMALLOC` (Lua
  heap objects go through malloc, so ASan in the host sees them),
  `LUA_USE_APICHECK` and `LUA_USE_ASSERT`. The exception is aarch64 Linux,
  which gets no SYSMALLOC: ASan's heap there sits above 2^47, and GC64 refuses
  a state whose memory it cannot address (`luaL_newstate` returns NULL);
- every build defines `LUAJIT_DISABLE_PROFILE` and `LUAJIT_DISABLE_FFI`
  (#362): the profiler imports `setitimer` and the FFI's C library loader
  `dlopen`, `dlsym`, `dlclose` and `dlerror`, and lesh uses neither. lesh
  also does not call `luaL_openlibs`; `src/lua/stdlib.cpp` opens the
  libraries it keeps and provides its own `os`, `io` and `package`, so
  `lib_os.o`, `lib_io.o`, `lib_package.o` and `lib_init.o` are never linked
  into `lesh`;
- every build defines `LUAJIT_ENABLE_CHECKHOOK` (#423): a compiled loop looks at
  the hook mask once an iteration, so Ctrl-C and a reactor's deadline end it;
- the JIT is compiled in and on; lesh marks the chunks of a config load
  interpreted until the load is over (ADR-0013).

The repository `.gitignore` ignores `Makefile` and `*.a`; it carries a
`!third_party/luajit/**` exception so the two upstream Makefiles are tracked.

## Re-vendoring

```sh
C=<new v2.1 commit sha>
curl -sSL -o /tmp/luajit.tar.gz "https://github.com/LuaJIT/LuaJIT/archive/$C.tar.gz"
shasum -a 256 /tmp/luajit.tar.gz
rm -rf third_party/luajit/{src,dynasm,COPYRIGHT,README,Makefile,.relver}
tar -xzf /tmp/luajit.tar.gz -C /tmp
cp -R /tmp/LuaJIT-$C/{src,dynasm,COPYRIGHT,README,Makefile,.relver} third_party/luajit/
```

Record the commit and the hash above. A new commit changes the bytecode build
id, so every cached init.lua and module is re-parsed once (ADR-0012); that is
the cache working, not a regression. Then run the gate.
