# tools/setup — the first-run engine

The Windows setup script takes a checkout and an empty folder to a playable install. The launcher
(`third_party/fefw-recomp/runtime/apps/launcher`) is only the view: it runs this and reads
`<install>/setup/status.json` back to draw its checklist.

```powershell
python tools\setup\xc2_setup.py --repo . --install D:\XC2 --nup D:\dumps\xc2.nup
python tools\setup\xc2_setup.py --repo . --install D:\XC2 --exefs D:\dump\xc2ns301 --romfs D:\dump\romfs
```

## Arm64 tools package

On native Linux Arm64 or Apple Silicon, use CMake 3.25+, Python 3 and .NET SDK 10.0.403. From the checkout, build an archive and its checksum with:

```bash
repo=$(git rev-parse --show-toplevel)
build=$(mktemp -d)
cmake -S "$repo/tools/shader" -B "$build"
cmake --build "$build"
(cd "$build" && cpack -G TGZ)
```

Extract the archive into an empty directory. The shader translator includes the .NET runtime. The package includes the SDL/Vulkan player sources and CMake project for lifting, linking and installing a seven-module executable from the player's own 3.0.1 ExeFS. See the [Arm64 guide](../../docs/ARM64.md) for the commands.

Installing the player requires Python 3.12, CMake 3.25+, a C++20 compiler, `patch`, pkg-config and the development libraries for dav1d, Vorbis and Ogg. The installed player loads the system codec libraries.

On Linux, provide a Vulkan 1.3 driver, the Vulkan loader and development files for X11 or Wayland. Ubuntu CI uses `pkg-config libdav1d-dev libvorbis-dev libogg-dev` for the codecs, `libvulkan1 mesa-vulkan-drivers` for Vulkan and the following X11 packages:

```bash
sudo apt-get install libx11-dev libxext-dev libxrandr-dev libxinerama-dev libxcursor-dev libxi-dev libxss-dev libxtst-dev
```

For a Wayland build, install your distribution's development files for `wayland-client`, `wayland-egl`, `wayland-cursor`, EGL and xkbcommon, plus `wayland-scanner`. SDL checks for a desktop backend during configuration. For manual headless development builds, pass `-DSDL_UNIX_CONSOLE_BUILD=ON` to CMake.

On macOS, run the following in the terminal used for setup and play:

```bash
brew install molten-vk vulkan-loader dav1d libvorbis libogg pkgconf
export VK_DRIVER_FILES="$(brew list molten-vk | awk '/MoltenVK_icd.json$/ {print; exit}')"
export DYLD_FALLBACK_LIBRARY_PATH="$(brew --prefix molten-vk)/lib:$(brew --prefix vulkan-loader)/lib:$(brew --prefix)/lib:/usr/local/lib:/usr/lib"
```

From the extracted package, run `python3 "$kit/tools/setup/xc2_setup.py" --install-arm64 --install "$XC2_INSTALL" --exefs "$XC2_EXEFS" --romfs "$XC2_ROMFS"`. This links the input directories, creates a local Python build environment, builds and installs the executable, then prepares its cache. Launch the installed player with `"$XC2_INSTALL/xc2-play"` from any directory. It reads the installed launch settings and shader cache, writes `logs/player.log` and opens an SDL window. Pass `--gfx headless` to run without a window. Setup and play share one installation lock.

The native cache entry point is `python3 "$kit/tools/setup/xc2_setup.py" --prepare-cache --install "$XC2_INSTALL"`. The installation directory supplies `exefs/`, `romfs/bf2.ard` and the locally linked `xc2_boot`. The native runner captures runtime shader blocks, waits for the operator to exit, and translates captured blocks even after an incomplete run. For retail 3.0.1, setup requires a recorded game frame, at least 12,132 indexed archive translations and five translated programs observed in game requests outside that archive. Refreshing translations retains valid shaders stored only in the existing preload pack. In a terminal, Ctrl+C closes the foreground run. Setup records that result separately in `setup/status.json` and retains the archive shaders if prefill cannot finish.

On macOS, installation and resumed preparation finish with a Metal cache step. The installed player opens its configured Vulkan pipeline cache (default `pipeline_cache.bin`) on a headless device. This lets Metal compile cached shader libraries during setup. A cold run can take about a minute on M5. The step also runs when the SPIR-V cache is already complete. It reads the saved pipeline cache without rewriting it and skips an absent or disabled cache. If preparation fails, setup records a note and the player can prepare graphics at launch. See `setup/metal-prepare.log` for the driver result.

## The seven Windows steps

Each one is skipped when its artifact is already there, so a second run is nearly free.

| step | what it does | artifact it looks for |
|---|---|---|
| `doctor` | `tools/setup/doctor.ps1` | exit 0 |
| `sources` | nxrecomp from `deps.lock.json`, then `fetch_third_party.ps1` | `third_party/nxrecomp` |
| `runtime` | the two cmake configures and their builds | `third_party/fefw-recomp/build/*` |
| `ingest` | a `.nup`, or a folder that already holds the modules | `<install>/exefs`, `<install>/romfs` |
| `lift` | `tools/build/build.ps1`, seven modules | `xc2/build/301/lib/*.lib` |
| `link` | `tools/build/build-release.ps1` | `xc2/build/release/xc2_boot.exe` (the release split a package ships) |
| `done` | `setup_state.tsv` and the romfs link | — |

Measured on a bare export with every build artifact removed: **8 min 13 s**, exit 0
(`runtime` 223.6 s, `lift` 259.6 s, the rest under 7 s). The exe it produced was the same size
as the maintainer build, byte for byte — the chain is deterministic.

## Two things that were bugs and are now load-bearing

**`XC2_ENV`.** The toolchain lives in a directory a script puts on PATH, so `cmake` is not
findable until that script has run. The engine sources it itself when the variable names it,
because the alternative is a first-time user meeting `WinError 2` from `subprocess`.

**The romfs link under `xc2/build/boot/game/romfs-301`.** `tools/run/play-301.cmd` sets
`NXRT_FS_ROMFS=game/romfs-301` relative to that working directory, which is what keeps a
checkout movable. Nothing used to create that path, so an install could report "ready to play"
and the first launch would die in `svcBreak` with exit code 4. The `done` step links it to
`<install>/romfs`; the relative path is the contract and stays as it is.

## Contract

`<install>/setup/status.json` — `state`, `step`, `steps[]` of `{name, state, seconds, note}`,
rewritten atomically on every change. `<install>/setup/setup.log` holds every command and its
output. `<install>/setup_state.tsv` is what the Win32 launcher's own check reads.

Nothing is written into the dump, and the romfs is linked, never copied — 28 GB is not a copy
anyone wants on a first run.

## Related

[../../docs/BUILD.md](../../docs/BUILD.md) is the manual version of these steps.
[../../docs/QUICKSTART.md](../../docs/QUICKSTART.md) is the short one with the failures people hit.
