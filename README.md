# Blua

Blood bindings for Lua.

Blua embeds LuaJIT 2.1 in Blood behind a small C shim and a linear Blood API.
It is a reference implementation for v0.1, targeting LuaJIT built with GC64 and
CHECKHOOK. Lua 5.1–5.4 runtimes are future work; the C shim and Blood surface
are structured so another runtime can provide the same `LuaJitSys`-shaped
service later.

## What you get

- **Linear state ownership** — `Lua` owns one `lua_State`; forgetting to close
  it, closing twice, or using it after close is a compile error.
- **Protected calls** — syntax, runtime, memory and deadline failures are typed
  as `blua.Error`; the VM stays usable after a caught error.
- **Exact byte strings** — Lua strings round-trip arbitrary bytes, including
  embedded NUL and invalid UTF-8.
- **Opaque host handles** — pass arbitrary `u64` values to Lua and back as
  full-userdata tokens with value equality.
- **Hard memory caps** — constrain allocations in bytes or MiB, inspect
  used/peak/OOM counters, and raise the cap after a caught `Memory` error.
- **Deadlines** — arm a count hook that interrupts both interpreted loops and
  warmed JIT traces, producing a catchable `Deadline` error.
- **Host callbacks** — register Blood functions as Lua globals and stage
  results or errors safely across the Lua boundary.

## Requirements

- The pinned Blood toolchain from `nix develop`.
- Clang 16+ when building the pinned LuaJIT runtime.
- The reference implementation has been exercised on Linux x86_64; macOS arm64
  and Linux arm64 runtime gates are not yet verified.

## Quick start

Blua exposes its raw FFI behind the public `blua.LuaJitSys` service. Provide it
at the root of your program or test (and enable FFI in the consuming package):

```blood
provide { blua.LuaJitSys } {
    let lua = blua.Lua.open(blua.MemoryLimit.mib(16u64))?
    defer lua.close()
    lua.openlibs()?

    lua.eval("function greet(name) return 'hello ' .. name end")?
    lua.load("return greet(...)")?
    lua.push_str("Blood")?
    lua.pcall(1i32, 1i32)?

    let greeting = lua.to_bytes(-1) ?? std.bytes.Bytes.new()
    lua.pop(1i32)
    // greeting contains "hello Blood"
}
```

Call helpers that touch Lua from functions declaring
`needs { blua.LuaJitSys }`; provide the service once at the root.

## Working with Lua values

`Lua.load` compiles a chunk and leaves the function on the stack. `Lua.eval`
loads and runs a chunk with zero arguments and zero results. `Lua.pcall` runs
a protected call over values you have already pushed.

```blood
lua.load("return ...")?
lua.push_number(20.0)?
lua.push_number(22.0)?
lua.pcall(2i32, 1i32)?
assert lua.to_number(-1) == Option.Some(42.0)
lua.pop(1i32)
```

Push and read values with:

- `push_nil`, `push_bool`, `push_number`, `push_str`, `push_bytes`, `push_handle`
- `top`, `settop`, `pop`
- `kind_at`, `truthy`, `to_bool`, `to_number`, `to_bytes`, `to_handle`
- `value_at` for a snapshot-like `blua.Value` tag (bytes are copied; handles are
  validated tokens)

`to_bytes` returns an owned `std.bytes.Bytes` copy. `last_error_bytes` returns
the exact bytes of the last failure; `last_error` returns a lossy UTF-8 view for
diagnostics.

### Handles

`push_handle` creates a full-userdata token with value equality. Unlike raw
LuaJIT lightuserdata, it is not limited to the GC64 lightuserdata segment
table, so arbitrary 64-bit handles work:

```blood
let handle = 16045690984503098036u64
lua.push_handle(handle)?
assert lua.is_handle(-1)
assert lua.to_handle(-1) == Option.Some(handle)
lua.pop(1i32)
```

### Errors

Every failing Lua operation returns a typed `blua.Error`: `OpenFailed`,
`Syntax`, `Runtime`, `Memory`, `Deadline`, `Handler`, or `Invalid`.

```blood
let err = try { lua.eval("error('boom')")?; blua.Error.Invalid } catch { e => e }
assert err is .Runtime
assert lua.last_error().contains("boom")
```

A caught error does not poison the state; you can reset the stack with
`settop(0i32)` or `pop` and continue.

### Memory limits

Open a state with a hard cap using `MemoryLimit.bytes(n)` or
`MemoryLimit.mib(n)` (or `MemoryLimit.Unlimited`). A zero-byte cap is a real
cap, not unlimited.

```blood
let lua = blua.Lua.open(blua.MemoryLimit.mib(4u64))?
defer lua.close()
lua.openlibs()?

let err = try {
    lua.eval("local t = {}; while true do t[#t + 1] = string.rep('x', 1024) end")?
    blua.Error.Invalid
} catch { e => e }
assert err is .Memory

let stats = lua.stats()
assert stats.oom_count > 0u64
assert stats.peak <= 4u64 * 1024u64 * 1024u64

lua.set_cap(blua.MemoryLimit.mib(64u64))
lua.eval("assert(6 * 7 == 42)")?
```

### Deadlines

`set_deadline(millis, count)` arms a Lua count hook; later protected calls fail
with `Error.Deadline` if they exceed it. `clear_deadline()` removes the hook.
Both JIT-on and JIT-off loops are interruptible when LuaJIT is built with
`LUAJIT_ENABLE_CHECKHOOK`.

```blood
lua.set_deadline(100u64, 1000i32)
let err = try { lua.eval("while true do end")?; blua.Error.Invalid } catch { e => e }
assert err is .Deadline
lua.clear_deadline()
```

Use `lua.jit_set(false)` to disable JIT for a state.

### Host callbacks

An `@c_fn` registered with `lua.register_callback(name, cfn)` becomes a global
Lua function. The callback receives the raw `lua_State*`, wraps it with
`Callback.new(L)`, reads arguments, stages one result, and returns `1` (or `0`
for no results, or `-1` with `Callback.error(message)`).

```blood
@c_fn("host_add")
fn host_add(L: std.ffi.Ptr<u8>) -> i32 needs { blua.LuaJitSys } {
    let cb = blua.Callback.new(L)
    let a = cb.arg_number(1i32) ?? 0.0
    let b = cb.arg_number(2i32) ?? 0.0
    cb.number(a + b)
    1i32
}
```

Callback results are staged in C without calling back into Lua; errors are
raised after the Blood frame returns. Read arguments with `arg_count`,
`arg_kind`, `arg_bool`, `arg_number`, `arg_bytes`, `arg_handle`; stage results
with `number`, `bool`, `nil`, `handle`, `bytes`, `error`.

## Building and testing

Enter the dev shell, build the pinned LuaJIT runtime once, then run the Blood
checks:

```sh
nix develop
./scripts/build-luajit.sh
blood check
blood test
blood lint
```

`scripts/build-luajit.sh` downloads and verifies the pinned LuaJIT commit
`b82d612fe6d4d9901e63cb9fb9d7ddd201b03180`, builds it with GC64 and CHECKHOOK,
and writes ignored artifacts under `vendor/luajit/` (`src/` headers/source,
`lib/libblua_luajit.a`). The script requires Clang 16+.

The test suite covers protected calls, exact-byte strings and errors, handles,
allocator caps and recovery, JIT on/off, count-hook deadlines, callbacks, and
stack hygiene.

## Layout

- `blua.blood` — Blood API: linear `Lua`, `Error`, `MemoryLimit`, `ValueKind`,
  `Value`, `Stats`, `LuaJitSys`, and `Callback` helpers.
- `c/blua_luajit.c` — the only code that calls the Lua C API: capped allocator,
  protected shim operations, handle metatable, callback trampoline and state
  management.
- `blua_tests.blood` — reference test suite.
- `package.blood` — manifest wiring the C source, headers, static archive and
  FFI symbols.
- `scripts/build-luajit.sh` — pinned LuaJIT build script.
- `HANDOFF.md` — implementation findings, decisions and open work.

## Current limits

- This is a v0.1 reference implementation; the API may still change.
- Only LuaJIT 2.1 (GC64 + CHECKHOOK) is wired; Lua 5.1–5.4 runtimes are future
  work.
- `openlibs` is full-trust and does not sandbox Lua.
- Deadlines use an in-process count hook; there is no async/watchdog interrupt
  thread yet.
- Coroutines are available through Lua's own `coroutine` library, but there is
  no host-side `lua_resume`/`lua_yieldk` policy yet.
- Native modules and the `ffi` escape hatch remain open by design.
- Only Linux x86_64 has been verified so far; macOS arm64 and Linux arm64
  gates are still to do.

## License

MIT — see [`LICENSE`](LICENSE).
