# Mac32 agent guide

## Goal and environment

- Deliver faithful CS 1.6 gameplay on macOS with consistently below 10 ms frame times, including firefights. Continue improving further. Small reproducible gains count.
- Preserve gameplay, visuals, effects, input, and networking. Steam server compatibility matters. VAC safety is unproven. Do not bypass anti-cheat.
- Use zsh, Homebrew for dependencies, and `rg` for searches.
- Consult Xash3D at `/Users/vakesz/projects/references/xash3d-fwgs` before reconstructing engine algorithms from assembly. Record its commit, check licensing, and verify differences against the installed Steam binary.

## Execute independently

1. Identify your deliverable, owned files, and next check. Then inspect, edit, test, and fix failures until the deliverable is complete.
2. An implementation assignment authorizes its necessary edits and focused tests. Choose routine details yourself. Do not ask again or stop at a plan, scaffold, diagnostic, or partial result when implementation was requested.
3. Resolve uncertainty with a targeted source, header, binary, or command check. Avoid repeated task paraphrases, speculative analysis, and rereading unchanged files. Keep brief notes and move to the next executable step.
4. After a failed attempt, diagnose and retry a permitted recovery. An aborted tool dispatch is not a user pause. Retry unless an actual user instruction or permission boundary prevents it.
5. Report a blocker immediately with the exact command/error, attempted recovery, and smallest help needed. Continue independent work. Ask the parent about ownership or dependencies instead of opening routine user questions.
6. Back progress updates with concrete evidence such as a diff, test output, measurement, or specific blocker. Distinguish implemented, tested, and pending work.
7. Finish with verified changes and logical commits, staging only your files. State remaining limitations honestly. Compilation alone does not establish correctness or a performance gain.

## Coordination

- Work directly on small or sequential tasks. Delegate sizeable, independent pieces to subagents or workflows; the parent then coordinates and reviews them. Prefer inexpensive models where the task permits.
- Assign file ownership. The parent assigns shared build and game slots. Standalone compilation and offscreen tests may proceed independently when they do not touch shared artifacts or contaminate performance measurements.
- The parent helps with blockers and narrows or reassigns repeatedly stalled work. Avoid conflicting design changes while an agreed implementation is underway.
- Continue beyond one experiment. Honor an explicit user pause and disable scheduled supervision while paused.

## Correctness and performance

- Preserve rendering and GL state. Texture optimizations must handle identity, overlap, lifetime, context, and transfer state. Hash equality alone proves neither exact bytes nor GPU contents.
- Use normal-speed `tools/benchmark-cs16-replay.py` with the user's `dHb_gg_rec_1.dem`, `_2.dem`, and `_3.dem` in installed `cstrike`, plus live movement, jumping, and repeated firing. Short demos require shorter windows.
- To compare builds, add `--frames FIRST LAST`: a timedemo over exactly the same recorded frames. Cover every demo, repeat, and confirm the result at normal speed.
- An HLTV recording (such as Na'Vi vs SK) shows a wall until a player is picked. Measure a copy made with `tools/demo-commands.py` that picks one.
- Serialize game runs, confirm playback and full measurement coverage, and discard contaminated runs. Back up and restore configs. Leave Godot running.
- Explicitly select and identify the tested engine. Confirm that the candidate path executes. Separate unprofiled comparisons from tracing, capture, and readback diagnostics.
- Report p95, p99, frames above 10 ms, and FPS. Keep reproducible gains automatic. Remove failed experiments and unnecessary final flags.

## Build and install

- Use `make app`, relevant parity tests, and `bin/mac32 selftest gl` on the signed build. Xcode 27 cannot link i386: run `tools/get-llvm.sh` and `tools/get-ld64.sh` once, and `make` links the libraries in `guest/` with that linker. They are never committed, and neither is `src/fastlibc.h`, which `make` compiles from `guest/fastlibc.c`.
- Every push to `master` publishes a new download (`.github/workflows/release.yml`), so push only tested work and check that the run passes.
- Install only verified work. Replace `/Applications/Mac32.app` with the tested bundle and keep no backup copies of it on this Mac (git can rebuild any version), verify signature and binary identity, and confirm the desktop CS launcher uses it. Never leave a copied executable unsigned.

## Instructions

`docs/internals.md` describes the engine and the patches. Documents say how things are now: update them with the change that makes them wrong, and leave history to git.

`AGENTS.md` is canonical. Alternate agent filenames and `docs/optimization-index.md` are symlinks. Edit this file only to update the shared guide.
