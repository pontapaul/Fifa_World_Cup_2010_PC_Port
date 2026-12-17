# Linux build (experimental)

Native Linux x86_64 build of the port, rendered with Vulkan. Like the Windows
build, it recompiles the game locally from **your own** extracted ISO; no game
files or generated game code are included here.

Status: builds with Clang 20. With the PAL disc a friendly match is playable on
a Steam Deck (SteamOS 3.9.5, RADV) at the title's own rates, 60 FPS in play and
30 in cutscenes; menus, match intro cutscenes, HUD and gameplay also render
correctly on WSL2 with llvmpipe. Not yet covered: a settings UI (the Windows
`Settings.exe` has no Linux counterpart) and the DLC installer GUI
(`tools/install_xcontent.py` is plain Python and should work as is).

## 1. Extract your ISO

```bash
python3 linux/extract_xiso.py "/path/to/your game.iso" GameData
```

`extract-xiso` works too; this script only avoids the extra dependency.

## 2. Prepare the ReXGlue SDK

```bash
git clone https://github.com/rexglue/rexglue-sdk.git ReXGlue
cd ReXGlue
git checkout c94f5ebdcb3c9d1a460ca48e04f9758448f8d518
git submodule update --init --recursive
git apply ../patches/rexglue-v0.3-local.patch
git apply ../patches/rexglue-linux.patch
cd ..
```

`patches/rexglue-libmspack-v0.3.patch` is **not** needed on Linux: it only
replaces the symlinks that a Windows checkout cannot represent.

`patches/rexglue-linux.patch` holds the Linux-only fixes on top of the Windows
patch set:

- `src/ui/game_ui_fonts.cpp`: `_fseeki64` is MSVC-only, use `fseeko` elsewhere.
- `src/system/function_dispatcher.cpp`: `TerminateProcess` is Win32-only, use
  `std::_Exit` elsewhere.
- `src/core/dynlib_posix.cpp`: the recompiled `fifadllzf` module is requested by
  bare target name, which `LoadLibrary` resolves on Windows but `dlopen` does
  not; fall back to `lib<name>.so` beside the executable.
- `src/ui/renderdoc_api.cpp`: only use RenderDoc when it is already injected.
  A plain `dlopen` loads it whenever it is installed, as on SteamOS, and its
  capture overlay then shows over the game.
- `src/audio/sdl/sdl_audio_driver.cpp`: ask the endpoint for its channel count
  before opening it. PulseAudio and PipeWire accept a 6-channel stream on stereo
  hardware and report six channels back, so the runtime's own stereo fold was
  never used and the sound server's 5.1 downmix clipped during matches. The
  driver also logs, at most every five seconds and only when it happens, how
  many frames it had to play as silence and how many samples clipped.
- `src/audio/audio_system.cpp`: leave at least 4 ms between two callbacks into
  the title's mixer. SDL on PipeWire and PulseAudio asks for four 256-sample
  frames at a time; the title's mixer was then called four times in a burst,
  had one frame ready and returned silence for the others - a constant crackle
  from the end of match loading onwards.
- `src/core/threading_posix.cpp`: wait time-outs were truncated to whole
  milliseconds, so a wait with less than 1 ms left polled without sleeping and
  kept the audio worker on a full core.
- `src/core/memory_posix.cpp`: unlink the guest memory object right after
  creating it. The title exits with a hard exit, so the unlink at close never
  ran and every session left a multi-gigabyte file in `/dev/shm`; once that
  filled up, matches crashed while loading.
- `src/core/memory_posix.cpp`: check that a reserved range is mapped with
  `msync(MS_ASYNC)`, which fails at the first gap, instead of reading and
  parsing `/proc/self/maps`. Every commit of reserved guest memory makes that
  check, and with the guest memory split into thousands of mappings each
  reading took milliseconds: the game lost 4 to 6 frames (66-100 ms) whenever
  an overlay appeared during a match, as it allocates memory for it. Now it
  loses at most one.
- `src/ui/presenter.cpp`: drive the guest vblank from the display's own vblank
  (`DRM_IOCTL_WAIT_VBLANK`, which needs no DRM master and works under gamescope
  and desktop compositors) when an active display runs within 1 Hz of the guest
  refresh rate, as the Windows build does with `IDXGIOutput::WaitForVBlank`.
  The guest vblank came from a timer that drifts against the display: the game
  ran at a steady 60 FPS, but for stretches of tens of seconds up to 17
  refreshes a second showed a frame twice and the next one never - a judder
  that no FPS counter shows. Otherwise, as on WSL2 or with a 90 Hz display, the
  timer is still used; `--linux_monitor_vblank=false` forces it.
- `src/graphics/pipeline/shader/spirv_translator_rb.cpp`: a pixel shader that
  writes depth into a float24 buffer has to halve it, as every other depth
  written to that buffer is and as the DXBC translator does. The title rebuilds
  the depth buffer that way before its depth-of-field pass: cutscenes came out
  blurred all over.
- `src/graphics/pipeline/shader/spirv_translator_fetch.cpp`: the exponent bias
  of a texture fetch result is in word 3 of the fetch constant, where the DXBC
  translator reads it; the SPIR-V translator took the same bits from word 4,
  where they are part of the LOD bias. Anything sampled with a LOD bias of -1
  was scaled by 2^-16: once the pitch particles had left that bias in the
  sampler, the radar and the player indicator were drawn transparent. The
  crowd in the stands, missing before, shows with the same fix.

More Linux differences live in the game project rather than in the SDK:

- `Installer/recomp-template/src/worldcup2010_app.h` turns on
  `execute_unclipped_draw_vs_on_cpu` outside Windows. Without it the Vulkan
  backend presents replays and cutscenes black (pass
  `--execute_unclipped_draw_vs_on_cpu=false` to see the difference).
- `Installer/recomp-template/src/spin_waits_sleep.cpp` replaces the two places
  where the title waits by spinning on the PowerPC idle hint - its frame
  limiter and Direct3D's wait for the GPU - with sleeps. Recompiled as they
  are, they kept the main and the render thread on a full core each; with the
  sleeps both sit at about half a core during a match, at the same 60 FPS.
- `Installer/recomp-template/src/skip_cutscenes.cpp` lets A skip two things the
  title makes you watch, and says so on screen. Both hide a load, which a skip
  never overtakes: a press that comes during it is remembered, and the prompt
  reads "Loading..." until the skip can happen.
  - The boot intro: its three films and the second legal screen. A film is
    ended through the path it takes when it is over, and only after a second
    and 60 updates on screen: the menus lose what reaches them while they are
    still changing screen, and the boot then stops for good. The first legal
    screen keeps its four seconds for the same reason. From the first film to
    "Press Start" it takes 12 seconds instead of 34 on a Steam Deck, where the
    loads are 1.4 of them.
  - The substitution cutscene. The title refuses to skip it until the new
    line-up is loaded and drops the presses that come before; the title's own
    skip event is sent as soon as the load is done, for each of its sequences.
    3.0 seconds instead of 8.7 on a Steam Deck.
- `Installer/recomp-template/src/game_fonts.h` gives the overlays of the runtime
  the title's menu fonts. The runtime looks for those of another title, so on
  Linux the overlays were drawn with ImGui's bitmap font. Here they are RefPack
  entries of `data1.big`.

## 3. Build

With Docker (no toolchain needed on the host):

```bash
docker build -t fwc10-linux-build linux
docker run --rm --user "$(id -u):$(id -g)" -v "$PWD:/work" fwc10-linux-build \
    bash linux/build.sh --game-data GameData --output install --jobs 6
```

Or directly, with Clang 20, CMake >= 3.25, Ninja and the development packages
listed in `linux/Dockerfile`:

```bash
linux/build.sh --game-data GameData --output install --jobs 6
```

The first run generates the code (about 10 minutes) and compiles it. The image
is based on Ubuntu 24.04, so the binaries need glibc 2.39 or newer.

## 4. Run

The executable looks for `default.xex` beside itself, in `./GameData` or in
`../GameData`, so copy or move the extracted game data there:

```bash
cp -r GameData/. install/GameData/
cd install && "./FIFA World Cup 2010"
```

Saves and settings go to `~/.local/share/FIFA World Cup 2010`.

For a desktop entry or a Steam shortcut, copy `linux/fwc10.sh` next to the
executable and point the shortcut at it: it starts the game from its own
folder. On SteamOS, `steamos-add-to-steam <file.desktop>` adds it to the
library from desktop mode.

On a Steam Deck OLED, set the refresh rate to 60 Hz in the performance menu.
The game runs at 60 FPS: on a 90 Hz screen each frame stays up for one and a
half refreshes, which judders whatever the frame limit, and the game can only
follow the display's vblank when the display runs at 60 Hz.

Audio needs one of PipeWire, PulseAudio or ALSA at run time. Without a working
audio device the game stops on a black screen after the first logo.
