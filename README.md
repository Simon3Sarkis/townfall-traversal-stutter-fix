# Townfall - Traversal Stutter Fix

**Based on [Ishimura Patch](https://github.com/lukeman3000/ishimura-patch) by lukeman3000.**
This is a separate fork (its engine is called Glidepath), not Ishimura Patch and not an
official version of it. See [LICENSE](LICENSE) - Ishimura Patch's license, included
unchanged as it requires.

Unofficial fan-made fix. Not affiliated with or endorsed by Townfall's developers or
Epic Games.

Reduces the stutter in Townfall (PC, DirectX 12, Unreal Engine 5.6): the hitches when
the game streams in a new area and creates hundreds of small GPU resources in one
frame, and, from the second session on, the shader compiles at scene changes.

## Results (RTX 4090, Ryzen 9 9950X3D)

With this fix, second session (shaders preloaded), after loading:

- No hitch over 28 ms; most sessions none over 26 ms.
- Shader compile hitches gone: about 5,300 requests per session answered with a
  pipeline that was already built.

Without it the same areas hitched from GPU memory requests and mid-game shader
compiles (up to 41 ms with the traversal part alone, more without).

**Known limit:** when a new area streams in, its game objects start up (their
`BeginPlay` scripts, sounds, navigation) on the game thread in one go. That costs a
frame or two of about 20 ms. It is the game's own code: a frame cap, Reflex off and
every streaming setting in this engine build were tried and none removes it
(measured with the hitch recorder below).

Tested on one PC so far. Reports from other hardware are welcome - attach `glidepath.log`.

## Install

1. Download the latest release.
2. Copy `winmm.dll` and `glidepath.ini` into
   `Townfall\Townfall\Binaries\Win64\`
   (the folder with `Townfall-Win64-Shipping.exe`).
3. Play twice: the first session records the game's shaders, the second is the smooth
   one. `glidepath.log` in the same folder shows what was applied.

**Uninstall:** delete `winmm.dll`, `glidepath.ini` and `glidepath_pipelines.bin` from
that folder.

Townfall doesn't load `version.dll` at startup, so this fix loads as `winmm.dll`.
Remove other stutter fixes first (SCSKiller's `d3d12.dll`, for example): SCSKiller also
holds pipelines, and two tools doing that at once isn't tested. No anti-cheat was found
in the game's files.

## Two options (new in 0.4.0)

The download has two settings files:

- **`glidepath.ini` - Option B (the default): stand-in pipelines.** When the game needs
  a graphics pipeline that hasn't been built on your PC yet, it gets a stand-in at once
  and the real one compiles in the background; what it draws appears a few frames late
  the first time, instead of the frame stalling. This removes most shader hitches even
  on a first playthrough. Compute pipelines are never stood in for (skipping compute
  work can leave lasting glitches), so a first playthrough can still show a few short
  compute-shader hitches - once each, then they are preloaded.
- **`Option A\glidepath.ini` - Option A: no stand-ins.** If you see anything wrong on
  screen (objects missing for more than a moment, flicker), copy this one over
  `glidepath.ini`. Shaders are then recorded in the first session and preloaded from the
  second, with no pop-in.

Tested on cold first boots with both options: the same once playing (the remaining 20-35 ms frames are the known limit below); Option B felt smoother. 0.4.0 also turns on the zero-filled memory pools from the RESIDENT EVIL 4 version and an automatic pool size.

## How it works

- **GPU memory suballocation** (from Ishimura Patch): the game's small GPU memory
  requests are carved out of a few large blocks made ahead of time, instead of each
  one being a slow round trip to Windows and the driver.
- **Engine settings at every launch**: Townfall deletes its `Engine.ini` when it exits,
  so a hand-edited one only lasts one launch. The fix writes its settings into it at
  every launch, before the engine reads it. Included: NVIDIA Aftermath crash tracking
  off, smoother level streaming, ray tracing shaders compiled in the background.
- **Shader preloading**: every shader pipeline the game builds is recorded in
  `glidepath_pipelines.bin` (beside the DLL, around 240 MB). At the next launch, once
  the game has made its own first pipelines, the recorded ones are built on 4
  background threads, and when the game asks for one that already exists it gets it
  back at once. The file holds the game's own compiled shaders, so it is made on your
  PC by playing and never shared. Holding the pipelines costs about 1-1.5 GB of RAM.
- Logs every hitch to `glidepath.log`, with what caused it, and saves a report if the
  GPU crashes.

Nothing in the game's files or code is modified. The fix hooks only Direct3D 12.

## Settings

Everything is in `glidepath.ini` and on by default. **F9** switches the memory fix on
and off while playing (rising chime = on), **F8** marks a stutter in the log.
`[Shaders] Async = 0` turns the stand-ins off; `[Shaders] Preload = 0` turns the shader preloading off (recording carries on).

**Chasing a stutter:** `[Diagnostics] HitchRecorder = 1` (off by default; it costs a
little CPU) writes what the game's main threads were doing during every hitch to
`glidepath_hitches.txt`. `python tools\symbolize.py glidepath_hitches.txt` turns the
addresses into function names - Townfall ships `Townfall-Win64-Shipping.pdb`, so they
are the engine's own - and `python tools\hitch_summary.py <file>.symbolized.txt` sums
each hitch up per thread.

## Building

`build.bat` (Visual Studio or Build Tools 2022, "Desktop development with C++").
Output: `dist\winmm.dll` (and the same file as `dist\version.dll`).

## Changes from Ishimura Patch

Marked `GLIDEPATH` in the source.

- Loads as `winmm.dll` or `version.dll` (`proxy.cpp`; export list generated by
  `tools/gen_proxy.py` from Windows' own DLLs) and passes their functions through.
- `ue5.cpp`: writes the game's `Engine.ini` at launch from `[UE.SystemSettings]`, as
  one block that is replaced whole each time.
- `pso.cpp`: records the game's pipelines, preloads them at the next launch and hands
  back pipelines that already exist.
- `sampler.cpp`: the hitch recorder.
- Dead Space / Frostbite-only parts left out: engine settings in memory
  (`frostbite.h`), the texture pool cap, the data read throttle, the development
  probe. Reflex is left to the game.
- Unreal Engine default settings (`glidepath.default.ini`) and this game's profile
  (`profiles/Townfall.ini`).
- 0.4.0: stand-in pipelines (`[Shaders] Async`, `pso.cpp`); frame timing that falls back to
  the kernel's present calls when something else takes over DXGI's Present; a controller
  recorder for automated test runs (`input.cpp`, off unless `[Input] Mode` is set); the last
  launch's log kept as `glidepath.last-launch.log`.
- 0.4.1: stand-in pipelines pass the private data mods attach to pipelines on to the
  real pipeline (a D3D12 wrapper mod, RE4RS, crashed the game with it kept on the
  stand-in), and turn themselves off when a `d3d12.dll` mod runs on Windows' own D3D12Core
  (`[Shaders] AsyncWithD3D12Mod = 1` forces them on); the recorded pipelines file is moved
  aside only by the game itself (another program that loads the DLL, such as a game's crash
  reporter, could move it while the game was still writing it).
- 0.4.1, also: the fix binds to the game's own device on the primary GPU (Unreal Engine makes a
  test device on every adapter first - an integrated GPU, or extra entries Windows lists for
  the same GPU, were picked up instead); a deadlock that left stand-ins compiling forever is
  fixed; only objects attached with `SetPrivateDataInterface` wait for the real pipeline.

## Credits

- Ishimura Patch by lukeman3000 - the D3D12 suballocation, logging and crash report
  this is built on: https://github.com/lukeman3000/ishimura-patch
- MinHook by Tsuda Kageyu (`third_party/minhook`, its own license).
- Engine settings informed by community UE5 stutter research, including the Silent
  Hill 2 Stuttering Fix by xNestya (behaviour observed from its logs only; no code used).
