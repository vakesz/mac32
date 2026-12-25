# mac32

Play the original 32-bit Mac versions of **Counter-Strike 1.6** and **Half-Life**
on current macOS, Apple Silicon included.

macOS stopped running 32-bit apps with Catalina in 2019, and Apple Silicon Macs
never could. mac32 loads the game into a 64-bit process, runs its code under
Rosetta 2, and passes each call it makes to the 64-bit system libraries. The
slowest parts of the game's drawing code are replaced in memory with faster ones.

![A match on de_nuke, played back at 645 FPS](docs/images/cs16-nuke.jpg)

## Status

This version is developed mainly for Counter-Strike 1.6.

- Plays online and on servers you host yourself, with sound, raw mouse
  input and Steam avatars on the scoreboard.
- On an M1 Pro, in a 1024x768 window, it usually runs at about 790 to 860 FPS in
  live play on a local server and 650 to 960 FPS in recorded matches. 99% of
  frames take about 3 ms or less.
- Online, the game moves the player again for every command the server has not
  yet confirmed, so ping costs speed. With simulated delay and 100 updates a
  second, as real servers send them (not measured again since the latest small
  speedups):

  | Ping the game shows | FPS | 99% of frames within |
  | --- | --- | --- |
  | 12 ms | 820 | 2.4 ms |
  | 27 ms | 780 | 2.7 ms |
  | 55 ms | 650 | 3.4 ms |
  | 96 ms | 475 | 4.2 ms |

  The game can predict at most 63 waiting commands, so at high ping the frame
  rate is held just below that limit instead of letting prediction stop.
- In short undisturbed tests, after loading, one single frame still takes 11 to
  17 ms: the first mouse click in the window. Other busy programs can slow the
  game down and cause more long frames.

Half-Life's single player runs too. The libraries Steam ships for it crash on most
maps within seconds, and mac32 repairs them in memory. In a recorded playthrough of
the whole game, every part runs at 760 FPS or more with V-Sync off, and nearly all
frames longer than 10 ms are level loads. The game's own settings hold it lower:
V-Sync, and `fps_max` in its console.

These two are the only games tested so far. Counter-Strike: Source, Half-Life 2 and
its episodes, and Team Fortress 2 are being worked on:
[docs/internals.md](docs/internals.md) says what each needs. Other 32-bit Mac games
and apps, such as Portal 2, may start too.

## Read this before playing on VAC servers

mac32 changes the running game's code in memory. The files on disk stay as Steam
installed them, and mac32 does not hide anything from or change anti-cheat.
VAC may still treat changed game memory as tampering, and a VAC ban is
permanent. Nobody has shown that this is safe, so play on VAC servers at your
own risk. `MAC32_NOPATCH=1` turns every patch off; the game is then much slower.

## Install

You need an Apple Silicon Mac with Rosetta 2 or an Intel Mac, macOS 15 or newer
(tested on macOS 27 only), and Counter-Strike 1.6 installed through Steam.

Download the [latest build](https://github.com/vakesz/mac32/releases/tag/latest),
made from every push to `master`. The app is not notarized, so macOS blocks it the
first time; the release page says how to open it and how to get the `mac32` command.

To build it yourself, with the Xcode command line tools:

```bash
git clone https://github.com/vakesz/mac32.git
cd mac32
tools/get-llvm.sh     # LLVM's libunwind and libc++abi sources, about 40 MB
tools/get-ld64.sh     # Apple's older linker, for an Xcode that cannot link 32-bit code
make
bin/mac32 selftest gl
```

`make` builds the `mac32` engine, the 32-bit runtime libraries in `guest/`, and
`Mac32.app`. An app you build yourself starts only on the macOS version you built it
on, or newer; `MACOSX_DEPLOYMENT_TARGET=15.0 make` allows older ones. `make install` links the `mac32` command into `~/.local/bin`.

## Play

Steam must be running and logged in; it checks that you own the game, and mac32
does not touch that check.

```bash
MOD=cstrike mac32 run Half-Life -fullscreen -nomsaa +maxplayers 16
```

`Half-Life` is the Steam folder Counter-Strike lives in. With `MOD=valve`
it starts Half-Life itself. `mac32 wrap` makes a
launcher you can keep in the Dock, and `mac32 logs` follows the game's log.

## Game settings and server modes

`configs/cs16` holds a full profile: uncapped frame rate, raw mouse input, modern
network rates, menu layout fixes, and configs for a server of your own. It is not
part of the download: clone the repository, and with the game closed, install it with

```bash
python3 tools/install-cs16-profile.py
```

It backs up the files it replaces. Look through `config.cfg` first: binds, name
and sensitivity are personal. In the console, `start_warmup` or `start_war`
starts a local server, and `lo3` goes live. See
[configs/cs16/README.md](configs/cs16/README.md).

## Settings for troubleshooting

All speed-ups are always on. These are for finding out what causes a problem:

| Setting | Effect |
|---|---|
| `MAC32_NOPATCH=1` | All in-memory game patches off |
| `MAC32_FRAMESTATS=1` | Log FPS and frame-time percentiles every five seconds |
| `mac32 run -v` | Detailed log; a system function mac32 lacks is named there |
| `mac32 run --trace name,name` | Log every call to system functions with these words in their names |

## How it works

- **32-bit code in a 64-bit process.** Rosetta 2 still runs 32-bit x86 code if
  the process sets up a 32-bit code segment. mac32 adds one to the process's
  local descriptor table and switches with `iretq` (in) and a far return (out).
- **Low memory.** The program must live below 4 GB. The mac32 binary reserves
  that range when it is linked and hands out pages and heap blocks from it,
  reusing freed ranges.
- **Loader.** Reads i386 Mach-O files: segments, rebases, binds (classic and
  `LC_DYLD_INFO`), lazy symbols, initializers, `LC_MAIN` and `LC_UNIXTHREAD`.
- **Bridges.** Each imported function becomes a small 32-bit stub that switches
  to 64-bit code. The host side reads the 32-bit arguments, converts them
  (`long` and pointers are 4 bytes, `CGFloat` is a float, structs differ), calls
  the real 64-bit function and converts the result back. Over 3,300 functions
  are covered: libc, pthreads, CoreFoundation, CoreGraphics, Carbon, IOKit,
  OpenGL, OpenAL, AudioQueue, AudioUnit, Sound Manager, zlib and more. Much of
  CoreGraphics, CoreFoundation and Carbon is generated from the SDK headers by
  `tools/gen_api.py`. A call costs about a tenth of a microsecond.
- **Objective-C.** The old i386 runtime differs from the 64-bit one. Classes the
  program defines become real 64-bit subclasses whose methods call back into
  32-bit code; messages to system objects go through `NSInvocation` with their
  types converted. ARC calls, blocks, categories and `@try`/`@throw` are bridged.
- **C++.** A 32-bit build of LLVM's libunwind and libc++abi gives programs
  exceptions and RTTI, and one of libc++ serves newer programs. The old GNU `std::string` and iostreams are rewritten to
  match GCC 4's memory layout, since old programs build parts of them inline.
- **Steam.** The game's own 32-bit `libsteam_api` talks to the running 64-bit
  Steam client through mac32, which stands in for each interface. Method slots
  are measured from the game's library when it loads.
- **Game patches.** Each patch in `patches/` runs only on the exact library build
  it was written for (SHA-256 of its i386 code), so an updated game is left
  alone. The drawing code that used slow x87 arithmetic is translated to SSE2,
  drawing calls are recorded in 32-bit code and handed over in groups, and small
  library functions run without leaving 32-bit mode. Movement, prediction, hit
  detection and network code keep the game's own arithmetic, or a shortcut tested
  to give the same result to the last bit (`make test-goldsrc-x87-exact`).

[docs/internals.md](docs/internals.md) has the details that matter when changing
the engine.

## Project layout

| Folder | What is in it |
|---|---|
| `bin/mac32` | The command-line tool |
| `src/` | The 64-bit engine: loader, mode switch, memory, and the bridges to macOS |
| `guest/` | 32-bit runtime libraries and small fast functions |
| `patches/` | In-memory changes for specific game builds |
| `configs/cs16` | Counter-Strike settings, server modes and menu layouts |
| `tools/` | Generators, tests and benchmarks |
| `third_party/` | Steamworks interface descriptions and Arm's `pow` (MIT) |
| `docs/` | How the engine works inside, and a screenshot |

`bin/mac32 selftest gl` checks the engine and its OpenGL code, `make test-x87-any`
compares every translated function with the original, and
[configs/cs16/README.md](configs/cs16/README.md) explains the benchmarks.

## Known limitations

- Game controllers and voice chat input are not supported yet.
- Signals are not delivered to 32-bit code.
- mac32 does not include any games or Apple files; you use your own copies.

## Credits and license

mac32 was made by Boris Khesin ([original project](https://github.com/Shagulka/mac32)),
with [Claude](https://claude.com/claude-code) (Anthropic) as a contributor. This
version concentrates on Counter-Strike 1.6. Licensed under the [GNU General Public License, version 3 or
later](COPYING); see [NOTICE](NOTICE).

- Steam interface descriptions in `third_party/` come from
  [Steamworks.NET](https://github.com/rlabrecque/Steamworks.NET) (MIT); see
  `third_party/README.md`.
- `third_party/arm/` comes from Arm's optimized-routines (MIT).
- The guest C++ runtime is built from LLVM libunwind, libc++abi and libc++
  (Apache-2.0 with LLVM exception).

Counter-Strike, Half-Life and Steam are trademarks of Valve Corporation; Mac and
macOS are trademarks of Apple Inc. This project is not made or endorsed by
either.
