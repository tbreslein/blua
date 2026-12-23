# Blua

Blood bindings for Lua. The current tree is a **reference implementation for v0.1**,
targeting **LuaJIT 2.1** built with **GC64 + CHECKHOOK**. Lua 5.1–5.4 runtimes are
future work; the C shim and `blua.blood` API are structured so another runtime can
provide the same `LuaJitSys`-shaped service behind a shared Blood surface.

## Build the pinned runtime

The runtime archive is not checked in. Fetch and build the pinned LuaJIT commit with
GC64 and CHECKHOOK forced:

```sh
./scripts/build-luajit.sh
```

This writes ignored build artifacts under `vendor/luajit/` (`src/` headers/source,
`lib/libblua_luajit.a`). The pinned commit is
`b82d612fe6d4d9901e63cb9fb9d7ddd201b03180` (tarball SHA-256 verified by the script).
The script requires Clang 16+ (the Nix dev shell provides it).

## Test

```sh
blood test
blood check
blood lint
```

`blua_tests.blood` covers:

- protected load/pcall, typed syntax/runtime errors, exact-byte error messages (NUL),
  clean recovery after failures
- byte strings (NUL, invalid UTF-8) and full-userdata handles with arbitrary 64-bit
  values (including 300 high-bit handles beyond LuaJIT's 255 lightuserdata segments)
- hard allocator cap, OOM accounting/peak, cap recovery, JIT on and off, and zero-byte
  cap failure
- count-hook deadlines with a warmed JIT trace and JIT disabled, hook clearing after a
  caught error, stale-hook checks, and fresh re-arming
- Blood `@c_fn` callbacks staged through C and raised after the Blood frame returns
  (numbers, bytes with NUL, handles, error replies)

## Layout

- `blua.blood` — Blood API: linear `Lua` state, `Error`, `MemoryLimit`, `ValueKind`,
  `Value`, `Stats`, `LuaJitSys` FFI service, `Callback` staging helpers.
- `c/blua_luajit.c` — the only code that calls the Lua C API. Capped allocator with
  GC64 `< 2^47` rejection, count-hook deadline, protected shim operations, exact-byte
  error copy, full-userdata handle metatable, callback trampoline.
- `package.blood` — C source, headers, static archive and FFI symbol wiring.
- `scripts/build-luajit.sh` — pinned runtime build.

## Design contract

- **One owner:** `Lua` is `linear`; `close(move l)` consumes it and the checker rejects
  leaks/double close/use after close. Methods declare `needs { LuaJitSys }`, so callers
  explicitly provide the raw service at a root (and external packages opt into FFI).
- **Protected boundary:** allocating/error-prone Lua operations go through
  `lua_pcall`-wrapped C helpers. Lua errors never cross a live Blood frame. Callback
  replies stage values in C *without calling Lua*, and the C trampoline pushes/raises
  only after the Blood callback has returned.
- **Byte strings:** every push/copy uses `lua_pushlstring`/`lua_tolstring` with explicit
  lengths, including errors. `str` helpers validate/lossily decode only at the Blood
  edge; `Bytes` preserves exact bytes.
- **Handles:** opaque 64-bit values are full userdata with a private metatable and
  value `__eq`, not raw lightuserdata (whose GC64 segment table caps distinct high-bit
  values at 255).
- **Limits:** `MemoryLimit.Bytes` is a real cap (zero is zero, not unlimited); OOM is a
  typed `Error.Memory`, and used/peak/oom counters are exposed via `Lua.stats`. The
  count hook is armed with `LUA_MASKCOUNT`; `LUAJIT_ENABLE_CHECKHOOK` makes it abort
  compiled traces too. `pcall` clears the restored hook again after an error.
- **Known v0.1 reference limits:** openlibs is full-trust (no sandbox); no async/watchdog
  interrupt thread; coroutines are usable via Lua's own `coroutine` library but there is
  no host-side `lua_resume`/`lua_yieldk` policy yet; native modules/`ffi` escape hatch
  is intentionally open; Lua 5.1–5.4 runtimes and non-Linux-x86_64 gates are not wired
  yet.
