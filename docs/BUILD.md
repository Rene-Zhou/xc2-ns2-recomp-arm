# Building (Arm64)

Full build reference for **Apple Silicon (`macos-arm64`)** and **Linux Arm64 (`linux-arm64`)**. Keep every CMake build directory outside the checkout (`mktemp -d` or external paths). See [QUICKSTART.md](QUICKSTART.md) for the short setup path and [ENVIRONMENT.md](ENVIRONMENT.md) for all toolchain and diagnostic switches.

---

## 1. Host Toolchain & External Sources

| Tool / Package | Version / Role |
|---|---|
| CMake + Make / Ninja | CMake 3.25+ |
| C++20 Compiler | AppleClang (`clang++`) on macOS; `clang++` (tested in CI) or `g++` on Linux Arm64 |
| Python | 3.12+ with venv (`lz4`, `capstone`, plus `ziglang==0.14.1` when running synthetic `xc2/tests/lift` ELF tests) |
| `patch` | Required by `FetchContent` when applying `tools/lifter/patches/0003-native-arm64-build.patch` |
| `pkg-config` (`pkgconf`), `dav1d`, `libvorbis`, `libogg` | Required for AV1 + Vorbis cutscene decoding (`NXRT_BUILD_MEDIA=ON`) |
| Vulkan 1.3 + Validation | macOS: Homebrew `molten-vk`, `vulkan-loader`, `vulkan-validationlayers`; Linux: `libvulkan1`, GPU Vulkan 1.3 ICD (CI tests `mesa-vulkan-drivers` `lavapipe`) |
| .NET 10 SDK *(optional)* | Only needed when building `spirv_harness` from source (`tools/shader`); prebuilt in the `xc2-arm64-tools` CI tarball |

Pinned external dependencies (`nxrecomp`, `sdl3`, `vulkan_headers`, `volk`, `vma`, `imgui`, `zstd`, `xxhash`, `astc-encoder`, `ryubing`, `bc7enc_rdo`) are declared with SHA-256 verification in [tools/setup/deps.lock.json](../tools/setup/deps.lock.json) and fetched automatically at configure time (no manual git clone of `nxrecomp` is required or supported, as upstream history moved).

---

## 2. Game Files Layout (Out of Tree)

Nothing derived from the game is ever committed or packaged:

```text
<your 3.0.1 exefs>/    main, sdk, subsdk0, subsdk1, subsdk2, subsdk3, rtld, main.npdm
<your 3.0.1 romfs>/    bf2.ard, bf2.arh, stream/    (--romfs / NXRT_FS_ROMFS)
<your dlc dir>/        optional add-on content      (--dlc / NXRT_AOC_DIR)
```

Arm64 setup links the supplied ExeFS and RomFS directories. A base-only installation needs no DLC options.

If your dump is packaged as a `.nup`, inspect and extract it with `tools/analysis/nup_extract.py` (pass `--nup FILE` with `--list`, `--verify`, or `--pkg N --part exefs|romfs --out DIR`). Python 3.14+ uses the built-in `compression.zstd` to verify or extract compressed files. On Python 3.13 and earlier, install `zstandard` with `python3 -m pip install zstandard`.

### Optional add-ons

Point `--dlc` at the **parent of the title-ID folders**. For example, a dump can contain any subset of these layouts.

```text
dlc/
  0100E95004039001/romfs/
  0100E95004039005/0/data/0/romfs/
  0100E95004039063/0/updates/65536/data/0/romfs/
```

```bash
python3 "$kit/tools/setup/xc2_setup.py" --install-arm64 --install "$XC2_INSTALL" \
    --exefs "$XC2_EXEFS" --romfs "$XC2_ROMFS" --dlc "$XC2_DLC"
```

Without `--dlc`, setup checks for a sibling `dlc/` beside the resolved RomFS and ExeFS, then for title-ID folders directly in their parents. The first source with compatible add-ons wins. Setup links each selected RomFS at `<install>/dlc/<lowercase-id>/romfs`. If two IDs describe the same index, setup and the player prefer the standard data ID. They try a flat `romfs/` first, then nested directories in descending update version and increasing depth. A symbolic link inside an image invalidates that candidate. The root itself can be a link.

Setup links the source’s optional `indices.txt` into an empty installation. When adding packs to an existing collection, setup keeps its titles and filter intact. A different source filter limits which new packs can be added. An explicit source with no compatible folders or a conflicting link fails the install. To try another source without changing any links, use the player override.

```bash
"$XC2_INSTALL/xc2-play" --dlc "$XC2_DLC"
```

The player override takes priority for that launch. Otherwise the runtime checks `NXRT_AOC_DIR` (shell before `launch.env`), then `[aoc] dir` in `nxrt.ini` or the file selected by `NXRT_INI`, then the installed `dlc/` directory. The original `game/dlc` default applies if the installed directory is absent. Relative runtime settings use the installation as their working directory. Setup does not write an automatic directory override to `launch.env`.

On both Arm64 targets, IDs can be mixed case and need not be consecutive. An optional `indices.txt` lists decimal indices, one per line. Only entries with a valid RomFS are served. The RomFS root may be a symlink. A symlink inside it makes that pack unreadable, so the runtime skips it and logs the reason. Retail 3.0.1 already includes the legacy upgrade pack, so index 98 (`0100E95004039062`) is excluded. Use `NXRT_AOC_LIST=0` to disable add-ons for a run.

Check `logs/player.log` for the expected indices, a positive `ListAddOnContent` result and `OpenDataStorageByDataId(...) -> served` for each requested pack. A base RomFS containing `dlcver.bin` alone does not establish that any separate packs are present. Synthetic tests cover enumeration, storage reads and account save commit/reopen and recovery. See [retail verification status](../STATUS.md#current-limits--pending-work) for gameplay and save coverage.

---

## 3. Build Targets

### 3.1 POSIX Runtime & Verification Suite (`xc2/tests/lift`)

Covers host ABI, lifted synthetic AArch64 execution, POSIX memory reservations/aliases (both Darwin `__NXRT_GUEST` and fallback modes), 4 KiB-on-16 KiB permissions, kernel/SDK sync, IPC/HIPC, RomFS/save volumes, SDL3 audio/input, media decoding, and Vulkan 1.3 / MoltenVK NVN clear/present readback tests:

```bash
repo=$(git rev-parse --show-toplevel)
out=$(mktemp -d)
python3 -m venv "$out/venv" && source "$out/venv/bin/activate"
cmake -S "$repo/xc2/tests/lift" -B "$out/lift" -DCMAKE_CXX_COMPILER=clang++ \
    -DNXRT_BUILD_AUDIO=ON -DNXRT_BUILD_MEDIA=ON -DNXRT_BUILD_INPUT=ON -DNXRT_BUILD_GRAPHICS=ON
python -m pip install -r "$out/lift/_deps/xc2_nxrecomp-src/recomp/requirements.txt" ziglang==0.14.1
cmake --build "$out/lift" --parallel
ctest --test-dir "$out/lift" --output-on-failure
```

Important CMake options in `third_party/fefw-recomp/runtime/platform/posix/CMakeLists.txt`:

| Option | Default (`xc2/recomp`) | Effect |
|---|---|---|
| `NXRT_BUILD_GRAPHICS` | `ON` | Compiles Vulkan device/replay layer, `astcenc` + C++ `bc7e`, and SDL3 window presentation |
| `NXRT_BUILD_MEDIA` | `ON` | Links `dav1d`, `vorbis`, and `ogg` for cutscene video/audio |
| `NXRT_BUILD_AUDIO` | `ON` | Links SDL3 audio playback streams and `x2_audio301.cpp` |
| `NXRT_BUILD_INPUT` | `ON` | Links SDL3 controller input (`nxrt_input`) |
| `NXRT_BUILD_SHADER_CACHE` | `ON` | Compiles runtime `.spv` / `spirv.preload.pack` reader |
| `SDL_UNIX_CONSOLE_BUILD` | `OFF` (`ON` when `!NXRT_BUILD_GRAPHICS` on Linux) | Builds SDL3 without X11/Wayland desktop window backends (for headless CI) |

On macOS, configuring `nxrt_memory` runs a `try_run` probe for Mach-O `__NXRT_GUEST` flags (`-no_huge`, `-segaddr __NXRT_GUEST 0x7000000000`, `-segprot __NXRT_GUEST rw -`) and automatically falls back to runtime `vm_allocate` when rejected by older toolchains (e.g. Xcode 16.4).

### 3.2 Seven-Module Boot Executable (`xc2/recomp`)

Lifts all seven retail 3.0.1 modules using the game profile and shipped hook sites in [xc2/sites/README.md](../xc2/sites/README.md) (`sites-main.txt`, `sites-sdk.txt`, `sites-rtld.txt`; optional local diagnostic additions live in untracked `xc2/build/sites-<module>.txt`), links the POSIX runtime, and installs `xc2_boot` + `xc2-play`:

```bash
repo=$(git rev-parse --show-toplevel)
out=$(mktemp -d)
cmake -S "$repo/xc2/recomp" -B "$out/recomp" -DCMAKE_CXX_COMPILER=clang++ -DXC2_EXEFS="$XC2_EXEFS"
cmake --build "$out/recomp" --target xc2_boot --parallel
cmake --install "$out/recomp" --prefix "$XC2_INSTALL"
```

After updating the kit or editing a hook table under `xc2/sites/`, rerun the configure and build steps above. Arm64 setup does this automatically. CMake copies each table into the build directory when its contents change, so an older archive timestamp cannot hide a new hook from the incremental build. On a reduced alias window with automatic sizing, check for two `VAMM region clamped` messages marked `(main arena)` in the startup log.

### 3.3 Standalone Shader & Arm64 Tools Package (`tools/shader`)

Builds the self-contained `.NET 10` `spirv_harness` (`osx-arm64` or `linux-arm64`), stages the runtime/CMake sources, verifies warp tests, and creates a CPack `.tar.gz` + `.sha256`:

```bash
repo=$(git rev-parse --show-toplevel)
out=$(mktemp -d)
cmake -S "$repo/tools/shader" -B "$out/shader-build"
cmake --build "$out/shader-build"
cmake --install "$out/shader-build" --prefix "$out/shader-install"
(cd "$out/shader-build" && cpack -G TGZ && shasum -a 256 -c xc2-arm64-tools-*.tar.gz.sha256)
```

---

## 4. Shader Cache Pipeline (Append-Only · Target = 12,137)

The runtime reads translated SPIR-V shaders from `shader_cache/spirv` (`NXRT_NVN_SHADER_CACHE`). **Never delete an established shader cache:** `spirv.preload.pack` is read before loose `.spv` files, so any modified shader requires updating/dropping `spirv.preload.pack` (`tools/shader/cache/pack.py`).

A complete retail **3.0.1** shader cache contains **12,137** shaders:

| Source | Count | Mechanism |
|---|---|---|
| Embedded groups in `bf2.ard` (`12,126`) + `ndsr.pck` (`28`) = `12,154` blocks | **12,132** translated | `tools/shader/cache/extract_embedded.py` + `build_cache.py` (22 misaligned slices rejected cleanly by translator) |
| Runtime-built shaders absent from any file | **+5 = 12,137** | Headless prefill pass (`NXRT_NVN_DUMP_MISSING`) during `xc2_setup.py --install-arm64` / `--prepare-cache` |

An archive-only cache (`12,104` or `12,132`) is incomplete and can render a **black title screen**; conversely, the 12 extra compute control entries listed in `ndsr.pck` are never dispatched by the retail game and are intentionally omitted. See [tools/shader/README.md](../tools/shader/README.md), [tools/shader/PATCHES.md](../tools/shader/PATCHES.md), and [tools/shader/cache/README.md](../tools/shader/cache/README.md) for details.
