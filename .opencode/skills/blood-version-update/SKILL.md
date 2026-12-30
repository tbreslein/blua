---
name: blua blood version update
description: Update blua's pinned Blood toolchain — bump flake pins, build the pinned LuaJIT runtime, fix FFI/API breakages, and report std-lib opportunities. Use for Blood version bumps in this repo or when /update-blood delegates to it.
---

# blua Blood version update

Inputs: TARGET is the Blood version to move to (if absent, read the latest release tag from https://api.github.com/repos/anomalyco/blood/releases/latest and strip the leading `v`). If /update-blood delegated to you, it supplies TARGET, the extracted Blood source path (with `releases/` notes), the old-skill path, and the updated skill path. Otherwise load the `blood` skill at `~/gearflake/dotfiles/opencode/skills/blood/SKILL.md` and fetch the vTARGET release archive for its release notes. When present, the cache directory `~/Projects/.blood-versions/vTARGET/` holds `source/` release notes, `old-skill/`, `signatures.txt` and `api-diff.txt` for analysis.

Before changing anything, compare the old skill (or the previously pinned version's docs) with the updated skill and read the release notes. Work only in this repository. Check `git status` first and never commit pre-existing unrelated changes.

`README.md` is the current source of truth. `AGENTS.md` and `HANDOFF.md` are badly stale (they claim no binding code exists and describe a flake pinned to 0.0.20 / Linux-only scaffold); do not trust them for project state, and update or flag their version claims if the bump touches them.

If the orchestrator supplied cached hashes (`$HOME/Projects/.blood-versions/vTARGET/pins.env`), run `~/gearflake/scripts/bump-blood-flake.sh <TARGET> .` from this repo root instead of editing `flake.nix` by hand. Otherwise bump the Blood pin in `flake.nix` directly:
- set `version = "TARGET"`
- refresh `sourceHash` with `nix store prefetch-file --unpack --json https://github.com/anomalyco/blood/archive/refs/tags/vTARGET.tar.gz`
- refresh each release asset hash (`macos-arm64`, `linux-x86_64`, `linux-arm64`) with `nix store prefetch-file --json <url>`
- keep SRI `sha256-...` format; leave unrelated dependencies unchanged
- update `flake.lock` only if an input changed

## Verify and fix

Root package with FFI binding (`c/blua_luajit.c`, ignored `vendor/luajit/`), no lockfile. A clean checkout needs the pinned LuaJIT build before linking:

```sh
nix develop
./scripts/build-luajit.sh     # fetches pinned LuaJIT commit, builds static lib; needs network + Clang 16+
blood check
blood test
blood lint
```

Run the script once per checkout/session; never commit `vendor/` artifacts. Breakages usually surface in FFI declarations/typed pointers, extern service wiring, C flags, or symbol names; fix minimally and keep `blood lint` clean.

Commit the bump and breakage fixes only, staging explicit paths (never `git add -A` over unrelated dirty files). Use a clear message naming the Blood version.

Push only when the commit contains nothing beyond the version bump, repo-required bump bookkeeping, and breakage fixes. Use plain `git push` (git rejects non-fast-forward pushes by default; there is no `--ff-only` push option). If you changed scope, applied refactors, or left required repo bump work undone, do not push; report exactly what remains.

Read-only analysis (do not apply): compare the previously pinned Blood version with TARGET using the release notes and old-vs-new skill diff, then inspect this repo for concrete useful standard-library or language changes — a new std function replacing hand-written code, a new feature simplifying code or removing a workaround, or changed/removed API behavior the project uses. Cite file paths and line numbers, explain the change and benefit, and state explicitly when there are none.

Specific focus: typed-pointer/FFI origin or ABI changes since the old pin; opportunities to replace hand-written helpers with new std APIs (rare here — state explicitly if none).

Report back: check/test commands and results, breakage fixes made, commit hash and push status (or why not pushed and what remains), and the read-only std-lib/language findings.
