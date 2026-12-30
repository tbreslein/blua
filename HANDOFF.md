# Blua handoff — Lua bindings for Blood

Status: historical handoff from the initial binding spike. The binding is now
implemented in this repo (`blua.blood`, `c/blua_luajit.c`, `package.blood`) and
the flake pins Blood 0.0.28; see `README.md` for current build/test commands.
The binding knowledge below comes from the approved Lua spike in the Tyxt
repo:

- Repo: `~/Projects/tyxt`
- Reference implementation: `~/Projects/tyxt/spikes/tyxt-lua/`
  (committed in `tyxt` at `de2ef37`, docs/decisions in `691a406` and later)
- Spike README with test/benchmark evidence:
  `~/Projects/tyxt/spikes/tyxt-lua/README.md`
- Tyxt runtime decision and gates:
  `/home/tommy/Projects/tyxt/DESIGN.org` §11 (including “Spike outcome”),
  `/home/tommy/Projects/tyxt/PROTOCOL.org` §9
- Flake here was originally the same fixed Blood 0.0.20 setup as Tyxt; it now
  pins Blood 0.0.28 (Linux patching reseals `std-store` from matching Blood source).

The reference spike is a prototype, not production binding architecture. It
proved the FFI path and exposed the decisive pitfalls. Use it as a starting
point and read the “Not done / do not assume” section before designing the
library.

## Verified environment

- Spike-time Blood: `0.0.20` (`blood 0.0.20 (#46d1449e, store vintage #c0ae8ad1)`);
  current pin is in `flake.nix` (0.0.28). Nix dev shell. `nix develop` provides `blood`, git, curl, cacert, clang/lld on
  Linux.
- Tested host platform: **Linux x86_64**, clang 21.1.8, glibc.
- Not verified on macOS arm64 (including signed/hardened JIT), Linux arm64, or
  Windows. Tyxt's flake targets aarch64-darwin, x86_64-linux, aarch64-linux.
- Lua 5.4.9 (`lua/lua` tag `v5.4.9`, tarball sha256
  `76def9b3b100e029bfbe37c985d869d0ed993a0cf1a157df282d6dcd9d6a4e15`).
- LuaJIT 2.1 commit `b82d612fe6d4d9901e63cb9fb9d7ddd201b03180` (tarball sha256
  `f3d3ac2702e8fac5e7db30d8ac8092e5180113f769d6f5ae0ac88d1f79c2ae9e`).

## Runtime build facts

### LuaJIT (primary)

Build with **both** `LUAJIT_ENABLE_GC64` and **`LUAJIT_ENABLE_CHECKHOOK`**:

```sh
make -C src HOST_CC=clang CC=clang \
  XCFLAGS="-DLUAJIT_ENABLE_GC64 -DLUAJIT_ENABLE_CHECKHOOK" libluajit.a
```

`LUAJIT_ENABLE_CHECKHOOK` is not optional for Tyxt's watchdog/deadline
requirements. Without it, stock LuaJIT count hooks do **not** interrupt
compiled traces: a runaway `while true do end` under a count hook with JIT on
hung until the 30 s test timeout. With JIT disabled the same test passed. With
`CHECKHOOK`, the count hook aborts runaway loops with JIT on and off, under a
50 ms deadline, and the error is catchable with the VM still usable.
`lj_record.c` gates the trace hook check behind this compile-time option.

- `GC64` is needed for modern 64-bit builds; keep it in the required build
  flags and record it in build metadata/tests.
- The library build must fail loudly/tests must assert CHECKHOOK behavior; do
  not silently swap in a stock LuaJIT archive.
- If a platform cannot build/run LuaJIT with CHECKHOOK or hits signed/hardened
  macOS JIT constraints, Tyxt's locked fallback is Lua 5.4. That platform gate
  is still unverified.

### Lua 5.4 (fallback)

```sh
make -s liblua.a CC=clang \
  MYCFLAGS="-O2 -fPIC -DLUA_USE_POSIX -DLUA_USE_DLOPEN" MYLIBS=""
```

The reference build ended up with `ltests.o` in the archive because of the
make target used; production should build only the intended runtime C sources
(objects such as `lapi.c`, `lauxlib.c`, etc.; exclude `ltests.c`/test driver).
`LUA_USE_POSIX`/`LUA_USE_DLOPEN` were used for `io.popen`/`dlopen` support; if
native modules are part of the ABI, include/link `dl` and test `package.loadlib`
explicitly.

### Both in one tree

The two static archives export the same `lua_*` symbols. The spike used two
separate Blood packages/binaries (`lua54/` and `luajit/`) with a shared shim
source copied into each package. Linking both static archives into one binary
naively will collide. Decide deliberately whether Blua ships:

- two compile-time-selectable Blood packages/targets (LuaJIT and 5.4) with a
  shared high-level API; and/or
- symbol prefixing/renaming, separate shared libraries, or process/host
  isolation if both must coexist in one binary.

Do not leave that choice implicit.

## Critical findings and contracts

### 1. Hooks, deadlines and JIT (the decisive result)

- `lua_sethook(L, hook, LUA_MASKCOUNT, count)` with a count hook works for
  aborting runaway loops in Lua 5.4 and in CHECKHOOK-enabled LuaJIT.
- Measure hook overhead; the reference measured the hook armed during every
  command. On LuaJIT dispatch went from ~21 ns to ~201 ns with a count every
  1000 instructions (traces exit to interpreter to check hooks); Lua 5.4 went
  from ~62 ns to ~71 ns. Both are far below Tyxt's 10 ms keystroke budget, but
  a production runtime may prefer a watchdog/native timer/signal that arms the
  hook only when the deadline expires (LuaJIT's own source comments support
  setting the hook from a signal handler/other native thread for asynchronous
  interrupt; the spike did **not** implement or verify a watchdog thread).
- The hook must reset/clear the deadline before raising so a caught error does
  not keep firing; clear with `lua_sethook(L, NULL, 0, 0)`.
- A Blood callback hook (rather than C shim hook) and Lua error/longjmp from a
  hook through Blood frames was not tested; keep watchdog/error raising in the C
  boundary or return status to it.

### 2. Allocator cap and OOM recovery

- Create state with `lua_newstate(alloc_cb, ctx)`. In callbacks recover `ctx`
  via `lua_getallocf(L, &ud)`.
- Track `used`, `peak`, `cap`, `oom_count`; return NULL when growth would
  exceed the cap. `osize` is valid when `ptr != NULL`; update accounting only
  after `realloc` succeeds.
- Tested with a 4 MiB cap and a bomb growing a table of unique 1 KiB strings
  (`string.rep("x",1024) .. tostring(i)`): `lua_pcall`/protected call fails
  with a catchable "not enough memory" error, `oom_count > 0`, `peak <= cap`,
  and after raising the cap the same state runs scripts normally. Works with
  LuaJIT JIT on/off and Lua 5.4.
- Pitfall: repeated identical `string.rep("x",1024)` values may be interned/
  reused and not allocate the expected bomb; tests must use unique strings.
- Need to design: whether state struct/allocator bookkeeping counts against
  cap, behavior if allocation fails in `lua_newstate` itself, maximum cap,
  emergency GC settings, and reporting OOM distinctly from script errors.

### 3. Blood callbacks and Lua errors: never longjmp through a Blood frame

- A Blood `@c_fn` callback is a C function pointer (`fn(L: std.ffi.Ptr<u8>) -> i32`
  for a `lua_CFunction`) obtained via an extern service with
  `@c_symbol("...") fn callback() -> std.ffi.CFn<fn(std.ffi.Ptr<u8>) -> i32>;`.
- Do not assume `lua_error`/`luaL_error` can unwind safely through a live Blood
  frame. The tested contract: register a C trampoline closure; the trampoline
  stores the Blood callback pointer as an upvalue and calls it. The Blood
  callback returns `n >= 0` = number of Lua results, or `-1` after pushing an
  error message. The C trampoline then calls `lua_error(L)` **after** the Blood
  callback has returned. Tested: Lua `pcall` catches a Blood-raised error and
  the VM continues.
- Not tested: Blood traps/panics inside `@c_fn` (assume process-level trap, not
  Lua-catchable). Keep callback bodies trap-free or validate inputs and return
  the status protocol.
- `@c_fn` bodies can call extern services if the function declares
  `needs { Shim }`; make sure the callback body doesn't do heap/panic work where
  avoidable. In Blood 0.0.20 `@c_fn` with `needs` and merged extern service
  worked; a `provide` block is not a substitute for root wiring.
- `host_apply_ops`/`blood_add`/`blood_boom` in the spike demonstrate C host
  functions, Blood callback success, and Blood callback error return.

### 4. C API symbols vs macros

- Do not declare Lua C API functions as Blood `extern` blindly. In Lua 5.4 many
  common names are macros (`lua_tonumber` -> `lua_tonumberx`,
  `lua_pcall` -> `lua_pcallk`, etc.); direct link failed on `lua_tonumber`.
  LuaJIT also has header macros and lacks some 5.4 functions.
- The robust pattern is a small C shim compiled once per runtime with that
  runtime’s headers, exposing `tyxt_lua_*` functions that call the macros/
  functions correctly. Some stable symbols (`lua_gettop`) were verified direct
  via Blood extern FFI; keep direct bindings where symbols/ABI are verified,
  use shim wrappers for macro/variant behavior.
- Keep `lua_State*` (callback receives this) distinct from the host context
  (`TyxtLuaState*`). The spike had:
  - `tyxt_lua_*` wrappers taking host context;
  - `tyxt_lua_l_*` wrappers taking raw `lua_State*` for callback-side
    gettop/tonumber/pushnumber/pushlstring.
  Passing the host context to a callback-side wrapper was a caught bug; keep
  these types/structure explicit or wrap them in a type-safe Blood API.
- Include `lualib.h` for `luaL_openlibs` on LuaJIT.
- `lua_pcall` protected-call wrapper should be designed with message handler/
  stack discipline in mind (spike only handled the simple 0/1-result cases).

### 5. Handles, bytes, coroutines, modules

- **Opaque 64-bit handles:** lightuserdata (`lua_pushlightuserdata` /
  `lua_touserdata`) round-tripped full 64-bit values including high bits; Lua
  numbers only safely hold 53 bits. Spike used raw lightuserdata. Production
  needs decision on ownership/lifetime/type safety (registry generation or
  full userdata/metatable, invalid handle detection, zero handle ambiguity;
  spike had an `is_handle` check but lightuserdata is only pointer-width).
- **UTF-8/byte strings:** use `lua_pushlstring` and `lua_tolstring` lengths, not
  NUL-terminated strings. Embedded NUL + UTF-8 byte round-trip passed. Host
  API stays UTF-8 byte-oriented; core handles grapheme/display helpers.
- **Coroutines:** Lua-level `coroutine.create/yield/resume` tested and passes
  both runtimes. **Not tested:** `lua_resume`, `lua_yieldk`/continuations, yields
  across C callbacks; LuaJIT vs 5.4 differ. Design this explicitly before
  promising host-async support.
- **LuaJIT FFI:** `require("ffi")` and an FFI call to libc `abs` passed in
  LuaJIT. `ffi` is a full-trust power tool, not part of Lua 5.4 fallback.
- **Helper processes:** `io.popen("printf helper-ok")` passed in both builds
  (POSIX/dlopen flags). Production helper-process/native-module design is
  separate.
- **Native modules:** C host functions registered by the shim/Blood callback
  path were tested. `package.loadlib` loading an external shared module was
  **not** tested; the C module ABI/escape hatch still needs a design and
  platform tests.

## Extension-path benchmark evidence (reference baseline)

Linux x86_64, Blood 0.0.20, clang 21, median of 3 runs. These are synthetic
host-slice workloads (not a full editor), all `ok=true` and orders of magnitude
below 10 ms; use them to preserve parity when building real Blua benches.

| path | LuaJIT 2.1 (+GC64/CHECKHOOK) | Lua 5.4.9 |
|---|---:|---:|
| cold load + `pcall` (us) | 342 | 280 |
| command dispatch (ns) | 21 | 62 |
| mode/key handler (ns) | 24 | 64 |
| statusline/element-tree build (ns) | 3019 | 5479 |
| hook batch, 16 hooks (ns) | 148 | 533 |
| buffer-op marshalling, 8 host calls (ns) | 203 | 331 |
| hot reload/load chunk + `pcall` (us) | 37 | 33 |
| dispatch while count hook armed (ns) | 201 | 71 |

Binary sizes of stripped spike benchmark binaries: Lua 5.4 387,360 B; LuaJIT
722,696 B; rope benchmark (no Lua) 147,952 B. Cold-load/reload numbers in the
reference bench use an embedded small script.

Tests in the reference spike: `cd lua54 && blood test` → 10 passed; `cd
luajit && blood test` → 10 passed. Test files/README document the exact
assertions (error recovery, handles, bytes, coroutines, helper process, FFI,
OOM JIT on/off, deadline JIT on/off, callbacks/error trampoline, direct C API
symbol check).

## Blood FFI/package lessons from the spike

- Manifest FFI form used:

```blood
Package {
    name: "..."
    caps: [.Clock, .Stdio]
    ffi: Ffi {
        symbols: ["tyxt_lua_*", "lua_*", "luaL_*", "luaJIT_*", "tyxt_blood_host_*"]
        common: Link {
            c_sources: ["shim.c"]
            include_dirs: ["vendor/src"]      // or vendor for Lua 5.4
            libs: ["tyxt_luajit", "m", "dl"]
            lib_dirs: ["build"]
            c_flags: ["-std=c11", "-D_GNU_SOURCE", "-O2", "-Wall", "-Wextra", "-DTYXT_LUAJIT"]
        }
    }
}
```

- `c_sources`, `include_dirs`, `lib_dirs` paths must stay inside the package;
  `../common/shim.c` was rejected. Either keep shim inside each package or have
  the build step copy it (spike `build-runtimes.sh` does the copy).
- Export a **single** `pub shareable extern service Shim { ... }` for the FFI
  surface if possible. A `provide { A, B }` with multiple services was rejected
  as unsupported in this Blood version; merged service plus root
  `provide { Shim } { ... }` worked. Helpers that call extern services need
  `needs { Shim }`; root tests/`main` wire it with `provide { Shim } { ... }`.
  Tests in the same package can use the private/package service; if external
  packages should call wrappers, service visibility/needs must be designed
  (`pub shareable extern service` and consumers providing it, as `pkg/quic`
  does in Blood).
- `[u8]`/`mut [u8]` extern parameters expand to `(ptr, len)` in C. Mutable
  slices need `mut` at the call site (`Shim.fn(ctx, mut b.slice_mut(0, 512))`).
  The spike used `std.bytes.Bytes.zeroed(cap)` + `slice_mut` for C output
  buffers; return full length separately from capacity.
- `-std=c11` hides `clock_gettime`/`CLOCK_MONOTONIC`; add `-D_GNU_SOURCE` (or
  appropriate POSIX feature macro). Link `m`/`dl` as needed; if adding a
  watchdog thread, include pthread flags/link and test.
- `Ffi.symbols` wildcard `tyxt_lua_*` did not match `tyxt_l_*`; keep naming
  consistent or list all prefixes.
- Blood `main` returning `u8` for benchmarks: declare `needs { std.sys.Clock,
  std.sys.Stdio }`, wrap FFI calls in root `provide { Shim } { ... }`, and
  handle `std.sys.IoError` from `stdio.write_out` explicitly. Add needed caps
  (`.Clock`, `.Stdio`) to `package.blood`.
- `Lua` was a `@derive(Copy)` struct wrapping `std.ffi.MutPtr<u8>`. Production
  should own the context linearly/explicitly (close/finalization/failure
  behavior) rather than leak/ignore close.
- No `std.Unsafe` was used; extern pointers crossed only as opaque
  `Ptr/MutPtr<u8>` and `CFn` via `@c_symbol`; slices/callbacks stayed typed.

## Not done / do not assume

- Spike is two standalone packages with a small host slice, not the final
  library API. Do not copy its raw wrapper names/error handling blindly.
- No watchdog/async signal/thread-based deadline arming was implemented; only
  always-armed count hook.
- No `lua_resume`/coroutine C-boundary tests, no Lua panic handler design, no
  yieldable pcall (`lua_pcallk`) semantics.
- No external native module loading test (`package.loadlib`/`dlopen` of a
  package-built module), no module unload/reload lifecycle, no C ABI versioning
  story.
- No worker-thread/VM-per-thread/multithreading tests; Lua states are not
  thread-safe; define thread affinity and cancellation in Blua.
- No protected-call message handler/stack-unwinding stress, no table/traversal
  helper API, no full value marshalling (only numbers/booleans/strings/handles
  in the spike).
- No macOS arm64/signed hardened JIT verification, no Linux arm64 verification;
  CHECKHOOK/GC64 architecture behavior must be tested.
- Reference Lua 5.4 static build included `ltests.o`; do not ship that in the
  real runtime archive.
- The spike’s fixed-size error/string buffers (512/4096 bytes) truncate; Blua
  should expose proper length/full-string allocation and avoid truncation.
- The spike used lightuserdata without ownership/lifetime tracking; decide the
  opaque-handle registry/metatable design before exposing host handles to Lua.
- Reference `build-runtimes.sh` downloads sources and builds into untracked
  `vendor/`/`build/`; vendor licenses (Lua/LuaJIT MIT) and pinned hashes must
  be preserved in whichever build/packaging scheme Blua picks.

## Suggested first steps for the next agent

1. Decide and record Blua package/target layout for LuaJIT vs Lua 5.4 (symbol
   collision solution, compile-time selection, shared high-level API).
2. Define the host-facing binding contract: state ownership/lifetime, error
   type, protected calls, value/stack helpers, opaque handle ownership, bytes,
   callbacks/error trampoline, allocator caps, deadline/watchdog hook arming,
   coroutine policy, module loader/native escape hatch, thread affinity.
3. Port the reference C shim/tests/benchmarks into Blua under that contract,
   pinning Lua 5.4.9 and LuaJIT commit `b82d612...`, and enforce
   GC64+CHECKHOOK in build metadata/tests.
4. Run the gate matrix on Linux x86_64 first, then Linux/macOS arm64,
   especially signed/hardened macOS JIT+hooks. Keep Lua 5.4 fallback green.
5. Record decisions in the repo and alert Tyxt (`/home/tommy/Projects/tyxt`)
   when the binding API or platform support changes the locked runtime plan.
