# Blua

Blood bindings for Lua (Tyxt extension runtime: LuaJIT 2.1 primary, Lua 5.4
fallback).

**Read `README.md` first** for current build/test commands and behaviour;
`HANDOFF.md` is the historical initial-spike handoff (kept for the verified
findings, pitfalls and open decisions, not current repo state). Do not link
both Lua static archives into one binary without an architecture decision
(their C symbols collide).

The flake pins Blood 0.0.28 (see `flake.nix`). The binding lives in
`blua.blood` and `c/blua_luajit.c`; the pinned LuaJIT runtime is built once per
checkout with `./scripts/build-luajit.sh` before `blood check`/`blood test`.
