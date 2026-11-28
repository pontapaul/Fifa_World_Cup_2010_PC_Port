# Linux build (experimental)

Native Linux x86_64 build of the port, rendered with Vulkan. Like the Windows
build, it recompiles the game locally from **your own** extracted ISO; no game
files or generated game code are included here.

Status: builds with Clang 20. With the PAL disc a friendly match is playable on
a Steam Deck (SteamOS 3.9.5, RADV, 90 FPS); menus, match intro cutscenes, HUD
and gameplay also render correctly on WSL2 with llvmpipe. Not yet covered: a
settings UI (the Windows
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
  never used and the sound server's 5.1 downmix clipped during matches.
- `src/core/memory_posix.cpp`: unlink the guest memory object right after
  creating it. The title exits with a hard exit, so the unlink at close never
  ran and every session left a multi-gigabyte file in `/dev/shm`; once that
  filled up, matches crashed while loading.

One more Linux difference lives in the game project rather than in the SDK:
`Installer/recomp-template/src/worldcup2010_app.h` turns on
`execute_unclipped_draw_vs_on_cpu` outside Windows. Without it the Vulkan
backend presents replays and cutscenes black and loses the player marker and
the radar during matches (pass `--execute_unclipped_draw_vs_on_cpu=false` to
see the difference).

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

Audio needs one of PipeWire, PulseAudio or ALSA at run time. Without a working
audio device the game stops on a black screen after the first logo.
