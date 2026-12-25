# Local CS 1.6 profile

Based on the user's config gist:
https://gist.github.com/vakesz/3aa06cdf82e1a5b7f1ad637709afc77e

Clone the repository (the profile is not in the download) and run
`python3 tools/install-cs16-profile.py` in it while the game is closed.
The installer backs up existing files. Server files are merged to preserve
other settings; config.cfg and userconfig.cfg are replaced.

Binds and sensitivity come from the gist. The profile leaves FPS uncapped
(`fps_max 1000` with `fps_override 1`) and disables VSync, uses raw mouse
input, raises rate to 100000,
and keeps the command and update rates at 101. Gamma is limited to 3 rather
than the gist's 10.

Resource overrides repair control names absent from the shipped Mac UI
layouts. The options dialog height fix is in patches/goldsrc_gameui.c.
Local server defaults give new players $16000 and set freeze time to zero.

The GoldSrc video patch exposes classic render sizes in desktop fullscreen,
so 4:3 rendering does not require the monitor to expose a native 4:3 mode.
Do not use -stretchaspect if you want pillarboxing.

## Local server: warmup, war and lo3

Type these in the console (`-`, `` ` `` or `~`):

| Command | Effect |
| --- | --- |
| `start_warmup` | from the main menu: de_dust2 in warmup mode |
| `start_war` | from the main menu: de_dust2 with match rules |
| `warmup` | switch the running server to warmup |
| `war` | switch the running server to match rules |
| `lo3` | match rules, then three restarts and live |

For another map use `exec war.cfg` (or `warmup.cfg`) and then
`map de_inferno`. The mode stays on after a map change: listenserver.cfg runs
at every map start and ends with `server_mode`, an alias that the last mode
file set. To start straight from the launcher, add
`+maxplayers 16 +exec war.cfg +map de_dust2`.

`war.cfg` follows the ESL 5on5 settings for CS 1.6 (2009): $800, 10 s freeze
time, 1:45 rounds, 35 s bomb timer, 15 s buy time, friendly fire on, dead
players see only their own team. MR15 is counted by the players: swap sides after
15 rounds and run `lo3` again. Voice and spectators stay allowed, unlike ESL.

`lo3.cfg` holds the frame rate at 100 while it runs, since `wait` lasts one
frame, and then sets `fps_max` back to 1000. Change that line if you use a
different cap. The game has no working bots without extra files.

listenserver.cfg raises the network limits to 102 updates and 100000 bytes per
second; the game's own defaults are 30 updates.

Do not put a semicolon in a comment: the game runs what follows it.

## Measuring

Every benchmark backs up the game's configs and restores them afterwards. Close
other copies of the game first, and leave the mouse and keyboard alone while one
runs. The figures are times between frames, so they include waiting for the GPU
and for other programs; loading and menus are left out. Results and one CSV file
for each run go to the output folder. `--engine` takes the program to test, such
as `Mac32.app/Contents/MacOS/mac32` in another checkout.

**Live play** on a local server at 1024x768, with movement, jumps, reloads and
shots:

```bash
python3 tools/benchmark-cs16-live.py --output /tmp/cs16-live --seconds 20
```

The script joins the Terrorists by itself and stops if the game loses focus. It
counts on this profile's keys: W/S, R, mouse1, and wheel down to jump. For
realistic numbers add `--cvar host_limitlocal=1`: without it the server answers a
local player every frame. The script cannot simulate ping: the game
resets `fakelag` to 0 when it starts, before cheats are on.

**A demo at normal speed**, from the `cstrike` folder:

```bash
python3 tools/benchmark-cs16-replay.py --recording NAME.dem --output /tmp/cs16-demo --offset 10 --seconds 20
```

**To compare two builds**, add `--frames FIRST LAST`. The demo then runs as a
timedemo, which draws each recorded frame once, so both builds draw exactly the
same frames. Single runs differ by 3 to 5%: repeat them, and use several demos.

An HLTV recording shows a wall until a player is picked. `tools/demo-commands.py`
makes a copy of a demo with console commands at chosen frames, which can do that.

To watch the frame rate while playing, set `MAC32_FRAMESTATS=1`: the log then
reports FPS and frame-time percentiles every five seconds.
