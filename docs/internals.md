# How mac32 works inside

What someone changing the engine needs to know. The [README](../README.md) has
the overview.

## Building and releases

- Nothing compiled is kept in git. `make` builds the libraries in `guest/` and
  `src/fastlibc.h`, the machine code of `guest/fastlibc.c` as a C array.
- Xcode 27 compiles i386 code but cannot link it. `tools/get-ld64.sh` builds Apple's
  older ld64 for that. It reads no `.tbd` files, so `guest/Makefile` turns them into
  small stub libraries, and it leaves its output unsigned, so `make app` signs the
  libraries before the app.
- `.github/workflows/release.yml` builds every push to `master`, runs the self-test
  without OpenGL, and replaces the download of the release `latest`. A tag such as
  `v0.2` makes a release of its own. No game is on that machine, so the parity tests
  only run on a Mac that has them.
- A program starts only on the macOS it was built for, or newer:
  `MACOSX_DEPLOYMENT_TARGET`, or else the version of the Mac that builds it. Releases
  are built for macOS 15.
- The app has only an ad-hoc signature and is not notarized, which needs a paid Apple
  developer account.

## Rosetta and the mode switch

- The host is an x86_64 program under Rosetta 2. Rosetta runs 32-bit code once
  the process has a 32-bit code segment in its local descriptor table.
- Set it with an explicit index: `i386_set_ldt(16, &desc, 1)` gives selector
  0x87. `LDT_AUTO_ALLOC` and more than one selector per call are refused, and
  so is the 32-bit selector of the GDT (0x1b).
- Enter 32-bit mode with `iretq` and a frame {rip, cs=0x87, rflags, rsp, ss}.
  `ljmp` does not switch modes. Leave with `push $0x2b; push eip; lret`.
- `%gs`-relative reads of thread data in 64-bit mode still work after a trip
  through 32-bit mode. A nonzero GS selector is refused.
- x87 `st(0)` survives the switch, so a `double` can be returned in it.
- `src/tramp.s` holds the switches and is copied into a low page: `t_call32`
  goes from 64 to 32 bits and can nest, `t_hostcall32` goes back. An import
  stub is `push index; jmp t_hostcall32`, and the host function runs on the
  guest's stack.
- Arguments of a nested guest call go well below the real `rsp`, not below
  `__builtin_frame_address`.
- A host `pthread_exit` inside a 32-bit call hangs Rosetta; the guest's version
  jumps back to the start of its thread.
- 32-bit code knows its thread by its stack pointer (`cpu_stack_words` in
  `src/cpu.c`). With it `guest/fastlibc.c` takes and releases mutexes nobody
  waits for, reads thread values, and gives out and takes back small heap blocks
  from a cache each thread has (`src/lowmem.c`), all without a mode switch. A
  mutex lives in the guest's own object (`struct gmutex` in `src/pthread.c`). The
  host does the waiting and everything unusual.
- A write to a page that holds 32-bit code makes Rosetta translate the page
  again. Keep data off such pages.

## Memory below 4 GB

- The host is linked at 0x200000000 with a zero page of 0x1000, and a
  `__RESERVE` segment covers the space below 4 GB from the start of the process.
  Without it the kernel puts the host's own early allocations there.
- `low_pages` (`src/lowmem.c`) hands out page blocks, first fit, and takes freed
  ones back. The guest's `malloc` and thread stacks come from it. Host AppKit
  code runs on guest stacks, so they are at least 8 MB.
- Code pages may be writable and executable at once.
- `gmalloc` keeps up to 64 MB of big blocks that were freed and hands them out
  again. The first use of a new page from the kernel costs ten times as much as
  clearing it.

## Loader

- `src/macho.c` handles classic relocations, indirect symbols, 5-byte
  `__jump_table` stubs and `LC_DYLD_INFO`, binds everything at load, and runs the
  initializers. The addresses in classic relocations count from segment 0.
- Calls to other libraries that go through `jmp *pointer` in `__symbol_stub`
  become plain jumps, since every pointer is bound at load.
- Most functions of 32-bit libraries learn their own address with a `call` to the
  next instruction and a `pop`. Under Rosetta the pair costs about 1 ns, one
  frame of a Source game runs very many of them, and `src/textfix.c` puts
  `mov $address` in their place when a library is loaded.
- Weak imports that do not exist bind to 0. A data import that is an object of
  the host is looked up with `dlsym`.
- A host function whose name starts with `!` wins over every guest library.

## Bridges

- A signature string describes how a plain function's arguments and result are
  converted. Functions whose i386 layout differs, or that take variable
  arguments, have code of their own in `src/`.
- `long`, `size_t` and pointers are 4 bytes and `CGFloat` is a `float`. Some
  layouts to watch: `stat$INODE64` has 108 bytes, an `AudioBufferList` entry 12,
  `ATSLayoutRecord` and `TMTask` are packed to 2 bytes, Steam's callbacks to 4.
- `tools/gen_gl.py`, `tools/gen_api.py` and `tools/gen_steam.py` generate the
  OpenGL, CoreGraphics/CoreFoundation/Carbon and Steam tables. A function
  written by hand wins over a generated one. `tools/wanted.txt` lists the Carbon names
  `gen_api.py` looks for. It leaves out functions newer than macOS 10.14, the last to
  run 32-bit programs.
- `src/libc3.c` answers for parts that are not bridged, such as Carbon events, with an
  ordinary failure instead of stopping the program.

### Objective-C

- Each guest class becomes a real host subclass. Its methods are forwarded to the
  32-bit code, and messages to host objects go through `NSInvocation`.
- `NSRect` comes back through `objc_msgSend_stret`, `NSPoint` and `NSSize` in
  `edx:eax`, floating point in `st(0)`.
- Do not wrap a forwarded message in `@autoreleasepool`: what it returns belongs
  to the guest's own pools. Retain the invocation while it runs, since the
  message may release the pool that owns it.
- `.cxx_destruct` and `.cxx_construct` are called without a selector, so they
  need real implementations, not forwarding stubs.
- Nib outlets use setters, which guest instance variables get if they have none.

### Windows

- `NSApp` exists, with a regular activation policy, before the program runs.
  Carbon's `TransformProcessType` and `SetFrontProcess` are answered through
  AppKit: called for real before `NSApp` exists, they leave the process unable to
  show windows.

- The SDL in Source games hides the pointer with a cursor rectangle holding a
  see-through cursor. That does not last when the game keeps moving the pointer
  to the middle of its window, so Mac32 hides the pointer itself while it is over
  such a view.
- SDL updates its OpenGL context on the thread that draws after the window has
  changed, and AppKit stops a program that does so off the main thread. Mac32
  hands that update to the main thread and waits for it, 50 ms at most, because
  the main thread may be waiting for the drawing thread.

### Steam

- The game's own 32-bit `libsteam_api` opens `steamclient.dylib` and gets a
  handle whose functions call the running 64-bit Steam client. Steam makes every
  check itself, ownership included. Never fake an answer.
- An interface reaches the guest as a block with a table of host stubs. The
  position of a method is read from the wrappers in the game's `libsteam_api`,
  because Valve's published description leaves out private methods.
- For an interface older than the tables, the game's own `libsteam_api` gives the
  slots if it was built with that version. Its wrappers can have older names:
  no `_DEPRECATED`, and `GetStat` and `GetStat0` for two overloads. Without such
  a library the old layout is taken to be the start of the next newer one.
- Programs that ask for `SteamGameServer()` without a version get
  `SteamGameServer012`; later versions order their methods differently.

### C++

- `dlclose` unloads nothing. What a closed library left with `atexit` or
  `__cxa_atexit` does not run at the end either: on a Mac it runs at the close,
  while the libraries it needs still work.
- Exceptions and RTTI are LLVM's libunwind and libc++abi built for i386
  (`guest/cxxrt/build.sh`), and `/usr/lib/libc++.1.dylib` is its libc++. `guest/rtstring.c` and `guest/iostream.cpp` match the
  memory layout of GCC 4's strings and streams, which programs partly inline.

## Counter-Strike 1.6 and Half-Life

Patches in `patches/` run only on the library build whose SHA-256 they name, and
those marked `tested_games` only in the games they name, Counter-Strike 1.6 or
Half-Life or both, not in other mods, which share the engine.
`src/patches.c` lists them in the order they must be applied.

- **Video settings** (`patches/goldsrc_video.c`): fullscreen is always the
  desktop's own resolution. The engine draws at the chosen one off screen and
  scales the picture. Low video quality turned that scaling off; it now only goes
  without multisampling and anisotropic textures.
- **Restart** (`patches/goldsrc_restart.c`): new video settings make the game
  restart, for which `hl_osx` closes the engine's library and opens it again. As
  `dlclose` unloads nothing, `restart_program` (`src/main.c`) runs Mac32 again in
  the same process instead, with the command line `hl_osx` made for the next run.
- **Drawing** (`src/gl_batch.c`): immediate-mode calls are recorded by 32-bit
  code and replayed in groups. State changes that change nothing are left out,
  walls that follow each other become one draw, and so do letters and particles.
  The recording is sent before any host call that could depend on it. Apple's
  driver runs on a thread of its own, so asking OpenGL for a value makes the game
  wait for it: answer from what is already known.
- **Water** (`patches/goldsrc_water.c`): the engine moves every corner of every
  water, slime and portal surface each frame. `guest/fastlibc.c` computes them in
  SSE2, equal to the engine's at double precision, and queues a polygon as one
  command, like a wall.
- **Streamed sounds** (`patches/goldsrc_streams.c`): sounds named with `*` are
  read from their file while they play. The engine leaves that file open between
  the words of a sentence and makes the shared cache block too small, which
  crashes Half-Life on map c3a2. The patch closes the file and allocates the
  largest block.
- **Light maps** (`src/gl_lightmaps.c`): a change between two walls makes the GPU
  stop and start over, so changes are sent ahead of the walls. One whose texels an
  earlier wall uses stays in place, and sends only the rectangle that differs.
- **Hit boxes** (`patches/goldsrc_hulls.c`): the engine works out a model's
  skeleton for every trace that comes near it. The boxes are remembered for the
  frame, since a shotgun makes up to 20 traces at once. A few models are posed
  while a level loads, so Rosetta has translated that code before the first shot.
- **Textures of models** (`patches/goldsrc_model_textures.c`): many models have
  them in a second file, which the engine reads when it first draws the model.
  They are loaded with the level instead, and so are the marks of shots, blood
  and explosions, which the engine reads when the first of each is made.
- **Texture names** (`src/gl_upload.c`): asking the driver for a name makes it
  finish its work first, so names are asked for 2048 at a time.
- **Models** (`patches/goldsrc_lambert.c`): meshes are lit and drawn from a
  buffer by host code.
- **Floating point:** x87 code is slow under Rosetta. `goldsrc_x87.c` turns
  drawing code into SSE2 that may differ in the last bits. `goldsrc_x87_exact.c`
  does it for everything that movement, prediction, hits, the server or the network
  depend on and for the loading of levels, and the results are identical to the bit.
- **Library functions** (`guest/fastlibc.c`): small functions run in 32-bit code,
  without a mode switch. A thread's own values (`pthread_getspecific`,
  `pthread_self`) lie above its 32-bit stack, where that code finds them by the
  stack pointer (`src/cpu.c`).
- **Waiting for the server** (`patches/goldsrc_pending.c`): the engine remembers
  64 unconfirmed commands and stops predicting beyond that, so frames are spaced
  out before it gets there. It does nothing while a demo plays.

The two games share the engine but have client and server libraries of their own,
so each `client.dylib` has a list of its own in `goldsrc_x87.c`. The code that moves
the skeletons of models is the same in both, and `goldsrc_client_math.c` replaces it
in both. The other patches of `client.dylib` and `cs.dylib` are for Counter-Strike alone.

- **Half-Life's classes** (`patches/halflife_classes.c`): the shipped `hl.dylib`
  and `client.dylib` mix code compiled with two class layouts that differ in one
  virtual function, and call the wrong function wherever the two meet. Without
  the patch most maps crash within seconds, so `MAC32_NOPATCH=1` does not help
  to find other faults there.

Letters of a text cannot be sorted by font texture to join more of them:
neighbors overlap by one pixel.

## Counter-Strike: Source

- The Mac download Steam installs now cannot run on any Mac: its `client.dylib`
  and `server.dylib` are older than the libraries in `bin/` and call
  `ICommandLine` and others through another method order. The game stops in
  `CBaseGameStats_Driver::Init`.
- Mac32 runs a matching older set from Steam's own depots, in a folder of its own:
  `steamapps/common/Counter-Strike Source Mac`. Nothing in it points to Steam's
  install of the game, whose updates would break it. To make it, with an account that
  owns the game:
  1. With Steam running, have it download both parts (4.3 GB) one after the other:
     `steam_osx -silent +download_depot 240 232332 4950872510606585468` (programs, June
     2017) and `steam_osx -silent +download_depot 240 241 6310444888016651523` (data,
     version 4630212). `steam_osx` is in
     `Steam.AppBundle/Steam/Contents/MacOS` of the Steam folder, and the files land next
     to it in `steamapps/content/app_240`.
  2. Copy the contents of `depot_241` and then of `depot_232332` into the new folder.
  3. Replace its `platform` with the one of the game as Steam installs it now.
  4. Write `240` into `steam_appid.txt` there.
  5. Put today's version number into `cstrike/steam.inf` (see below).
  6. Start it with `mac32 run "Counter-Strike Source Mac" -steam`, while Steam runs.
     The download can then be deleted.
- The maps are the same as today's.
- Programs and data must be of one time. A shader is chosen by its position in a
  `.vcs` file, and another version of the file has another order: letters get
  black boxes and walls vanish.
- Its font code gives one ATSUI layout each character in turn (`src/ats.m`).
- Source turns angles into matrices with `fsincos`, which Rosetta emulates.
  `src/sincos.c` finds those places in any game's libraries, except in
  Counter-Strike 1.6 and Half-Life, and jumps to SSE2 code that stores the same floats to the
  last bit.
- Source restarts its sound queue when a frame takes longer than the 93 ms the
  queue holds. The restart takes longer than that, so `src/audio.c` does not let
  the game wait for it.

- Servers compare the version in `cstrike/steam.inf` as text and refuse any other than
  their own, so the older set needs today's number there (11345315 in December 2026, in
  the lines for the patch, client and server version).
- They also refuse a client whose network tables have another checksum. Client and server
  each hold a list of the fields sent for every kind of object, and the client takes it
  from its own `server.dylib`. `patches/css2017_network.c` brings that list up to date and
  lets the game pass over fields it does not know. After an update of the servers, compare
  the tables again: every demo contains them, also one recorded by today's dedicated
  server (app 232330, which Steam gives to anyone) under Docker. With
  `+net_usesocketsforloopback 1` the game can join that server on the same Mac.
- The launcher adds `-insecure` unless it is started with `-steam`, as Steam does. Without
  `-steam` it cannot join secured servers.

- Maps and sounds of a server come over HTTP through libcurl, which `src/curl.c` passes on
  to the Mac's own. They land in `cstrike/download`. With `cl_downloadfilter "none"` the
  game does not try and stops with "Map is missing".
- Source keeps its settings in Steam Cloud as well, in
  `userdata/<account>/<app>/remote/cfg/config.cfg` of the Steam folder, and that copy wins
  over `cfg/config.cfg`. Tests must put both back.

## Half-Life 2 and its episodes

- Half-Life 2, Episode One and Two and Lost Coast share one folder and the
  libraries in `bin/`. The fonts come from `src/srcfont.m`, because this build's
  `vguimatsurface.dylib` cannot make any.
- Lost Coast's own libraries are older than `bin/libtier0.dylib` and have shorter
  locks, so loading waits forever. `patches/lostcoast_locks.c` gives them locks
  of the layout they know.
- Source draws from a thread of its own and maps a vertex or index buffer
  hundreds of times per frame. Asking OpenGL anything waits for Apple's OpenGL
  thread, so `src/gl_special.c` remembers what is bound, how large it is and how
  written ranges are told, and only maps. Do not send the data with
  `glBufferSubData` instead: that is far slower.
- A buffer that is mapped often gets a second address below 4 GB for its own memory. The
  calls that map it, tell ranges and unmap it are then answered in 32-bit code
  (`gl_map_stub`). That needs a Mac whose processor and graphics share their memory;
  `near_test` tries it out before the first use, and otherwise each mapping is real.
- A pair of shaders is linked when it is first drawn with, which takes up to
  tens of milliseconds. At its start Source links the pairs listed in
  `glbaseshaders_osx.cfg` (meant to ship with a game, but these have none) and in
  `glshaders.cfg`, which it writes when it quits. Mac32 hands it
  `tools/half-life-2-shaders.cfg` (for Portal `tools/portal-shaders.cfg`) as the first one, so a first run is as smooth as
  a later one. The list was collected in all campaign maps. To add pairs, merge a
  `glshaders.cfg` into it with `tools/shader-list.py`.
- For each listed pair Source also compiles all relatives of its two shaders, 7500 in
  all. With Mac32's list a shader is compiled only when it goes into a pair
  (`late_shaders` in `src/gl_special.c`): the list then costs about 3 seconds at
  the start instead of 15. A game that gets no list from Mac32 compiles at once,
  or the wait would move into play.
- `patches/source2024_textures.c` makes pages of letters, new textures and the
  search for known drawing states fast. They happen in the middle of play.
- The campaign saves by itself at every checkpoint, in the middle of play.
  `patches/source2024_saves.c` writes plain fields itself and knows the usual ways to
  see that a field is empty. `src/steam.c` tells Steam from a thread of its own that a
  batch of files begins or ends. `patches/source_ground.c` (in all three games)
  finds the parts of uneven ground that a shadow or mark touches. Built with
  `make app CC="clang -DCHECK_PATCHES"` (after removing their objects), these two and
  `patches/source_bones.c` also run the game's code and report any difference in the log.
- Before a game is saved or a map loaded, the main thread has its worker threads stop. A
  worker without work looks for that message only every 100 ms, so each save was a pause.
  `patches/source_workers.c` (in all Source games) wakes them up for it.
- The engine looks settings up by name in every frame, through the list of all of them.
  `patches/source_cvars.c` remembers the ones it found until settings are removed.
- `patches/source_bones.c` (also for Counter-Strike: Source and Team Fortress 2) works
  out the poses of characters. The game can do the models it drew in the last frame on
  its other threads, before they are needed; the setting for that is hidden and off, and
  the patch switches it on. Models whose bones the camera's setup needs even earlier are
  done by all threads right before it. The sums for each bone come from
  `guest/fastlibc.c`. Half-Life 2, its episodes and Portal note the ground under each walking
  character in one list meanwhile (`CInput::AddIKGroundContactInfo`), which has no lock
  of its own, so the patch puts one around it.
- A 32-bit function returns a float in an x87 register, and Rosetta emulates those. In
  every game but Counter-Strike 1.6 and Half-Life, `src/textfix.c` turns a call of the
  math library whose result is stored at once into a jump to the same sum in SSE2.
- Counter-Strike: Source sets the cursor in every frame. `src/objc.m` leaves it at that
  while the cursor and its rectangle stay the same; making the rectangle anew costs
  1.5 ms.
- Source asks all through a frame how many pixels of each glowing light are
  visible. `src/gl_special.c` fetches these answers together at the start of a
  frame, for the frame before last and older. Until then the game hears "not ready"
  and goes on with the last count.
- A demo loads a model when it is first seen, a real map before it starts. So a
  part of the slow frames in a demo does not exist in play.
- This build runs a script's `wait` commands at once. Steps that need time must
  come from key presses.

- The library Source plays MP3 files with loads its decoder,
  `bin/osx32/mssmp3.asi`, by itself. `patches/miles_mp3.c` runs its transforms as
  SSE2.
- Sines, angles, powers and logarithms come from `guest/fastlibc.c`. They are rounded more
  exactly than the host's, so the last bit of a float can differ. Counter-Strike
  1.6 and Half-Life get the host's.

## Portal

- Its libraries in `bin/` are the same files as Half-Life 2's, so all patches for those
  apply. Only its `client.dylib` and `server.dylib` are its own.
- Demos of speedruns do not play: they are recorded with older builds, whose
  objects have other fields. The player's way and shots can be read from them.

## Team Fortress 2

- The Mac programs are from January 2024, but Steam delivers today's data with
  them. The shader files (`.vcs`) no longer fit: letters and panels get black
  boxes. Files of 2018 fit, from depot 241, manifest 6310444888016651523 (see
  Counter-Strike: Source). They are not part of Mac32: unpack the folder `shaders`
  from `hl2/hl2_misc_dir.vpk` there, or of `Counter-Strike Source Mac`, into a folder of
  any name in `tf/custom`.
- It has the names of all players filtered by Steam every frame. `src/steam.c`
  keeps the answers for about ten seconds.
- `patches/tf2_client.c` sends the sorting of particles, the search for item
  attributes and the comparison of names to `guest/fastlibc.c`.
  `patches/source_fonts.c` does the same for the search for each drawn character, also
  in Counter-Strike: Source.
- More worker threads than its own three (`-threads`) make the slowest frames slower.
- `patches/source_light_maps.c` (also in Counter-Strike: Source) keeps the copy of a light
  map that changes, which the game would fetch back from OpenGL for each change.
- `patches/tf2_textures.c` leaves out clearing the memory of a texture that is
  overwritten right after.
- Its options for more threads (`r_threaded_renderables`, `snd_mix_async` and
  others) do not make it faster, and `cl_threaded_bone_setup` is not available.
- With `-insecure` it starts without contacting VAC-secured servers.
- Source games do not start while the display is asleep: macOS then has no
  renderer for it. They say that OS X 10.6.7 is needed, or crash. Run tests under
  `caffeinate -d -u`.

## Finding problems

| Setting | Effect |
|---|---|
| `MAC32_ENGINE=<path>` | `bin/mac32` starts this engine instead of the installed one |
| `MAC32_FRAMESTATS=1` | Prints frame times every five seconds, in every OpenGL game |
| `MAC32_FRAMECSV=<file>` | With `MAC32_FRAMESTATS=1`: the time of every frame |
| `MAC32_GL_BATCH_STATS=1` | What was recorded, joined and sent, every two seconds |
| `MAC32_GUEST_PROFILE=<file>` | Samples of what the main thread runs, 32-bit functions by name with their callers, and counts of its calls to the host |
| `MAC32_GUEST_PROFILE_DRAWING=1` | The same for the thread that shows the frames (Source has one of its own) |

A crash report shows the last 32 host calls of the thread and the guest's call
chain. `lldb` works on the host process under Rosetta.
