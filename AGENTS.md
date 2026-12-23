# Blua

Blood bindings for Lua (Tyxt extension runtime: LuaJIT 2.1 primary, Lua 5.4
fallback).

**Read `HANDOFF.md` first.** It contains the verified findings, pitfalls, spike
results, reference implementation location and open decisions from the initial
binding spike. Do not link both Lua static archives into one binary without an
architecture decision (their C symbols collide).

The flake provides Blood 0.0.20 (see `flake.nix`); no binding code exists in
this repo yet.
