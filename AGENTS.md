# Working on this repository

Guidance for human developers and coding agents working on this Arm64-only fork of *Xenoblade Chronicles 2 – Nintendo Switch 2 Edition* (retail 3.0.1).

## What this repository is

This fork (`Rene-Zhou/xc2-ns2-recomp-arm`, branch `main`) statically recompiles the Switch 2 Edition 3.0.1 NSO modules to run natively on **Apple Silicon (macOS)** and **Linux Arm64** over Vulkan 1.3 / MoltenVK. It is not an emulator: [nxrecomp](https://github.com/drakolordx7/nxrecomp) lifts the seven ARM64 NSO modules (`main`, `sdk`, `subsdk0..3`, `rtld`) ahead of time into C++, and the POSIX/Arm64 runtime in `third_party/fefw-recomp/` replays Horizon OS calls and NVN/NVN2 command buffers on Vulkan.

Legacy Windows reference files (`xc2/src/xc2_boot.cpp`, `launcher/`, `tools/build/`, `tools/run/*.cmd`, `xc2/release/`) remain temporarily in-tree only as a hook/behavior reference during retail 3.0.1 Arm64 bring-up. New features, fixes, CI, and documentation target **Apple Silicon** and **Linux Arm64** exclusively.

See [docs/ARM64.md](docs/ARM64.md), [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md), and [STATUS.md](STATUS.md) for current design and verification status.

## Ground rules

1. **No game data, ever.** Never commit NSO modules, RomFS archives/files, cryptographic keys, lifted game C++, shader caches, or anything derived from the game's own assets (including hand-edited game shaders or `patch` lines in `xc2/sites/`). Rule of thumb: *if it cannot be reconstructed without the user's game files, it does not belong in git.* See [docs/INVARIANTS.md](docs/INVARIANTS.md).
2. **The shader cache is append-only.** Never delete or rebuild a working cache from scratch. `spirv.preload.pack` is loaded before loose `.spv` files, so a stale pack masks updated shaders. A complete retail 3.0.1 cache contains **12,137** translated shaders: **12,132** translated from archive blocks (12,126 embedded groups + 28 in `ndsr.pck` = 12,154 blocks) plus **5** runtime-built shaders captured via `NXRT_NVN_DUMP_MISSING`. Never add the 12 unreferenced `ndsr.pck` compute control variants.
3. **Single game instance managed by the operator.** `xc2-play` / `xc2_setup.py` share an advisory instance lock (`setup/prepare-cache.lock`). Automation must not forcibly kill or restart a running operator session.
4. **Out-of-tree builds and clean root layout.** Keep all build directories, virtualenvs, downloads, and temporary test artifacts outside the repository checkout (e.g. `mktemp -d` or external paths). `python3 tools/ci/check_invariants.py` enforces a fixed set of top-level directories and files.
5. **Never push upstream or leak local paths.** Only push to `origin` when requested; never push to upstream `weile10000`. Keep personal/absolute machine paths out of tracked files, commit messages, and PR descriptions.
6. **Target Linux Arm64 in general, not one test device.** The AYN Odin 3 (Adreno 830, Mesa Turnip, Gamescope, 118.7 Hz panel) is currently the only Linux Arm64 test device. Use it for measurement, but do not design for it.
   - **Gate behavior on capabilities.** Base runtime decisions on Vulkan extensions and features, the pool memory model (host import or staged), and measured runtime properties, not on vendor, device or driver IDs. An ID check is acceptable only to work around a known driver bug or to set a measured performance default. In either case, document it in [docs/COMPATIBILITY.md](docs/COMPATIBILITY.md) and make it overridable through config.
   - **Keep defaults safe on unknown hardware.** That means:
     - tile-based and immediate-mode GPUs
     - other Mesa and vendor drivers, such as Turnip, PanVK/Panfrost, proprietary Mali, NVIDIA Tegra, and lavapipe
     - other compositors, such as Gamescope, other Wayland compositors, and X11
     - any panel refresh rate, resolution, or orientation

     A new optimization that has been measured on only one device ships either off by default or limited to that measured configuration. In both cases it needs a config key, so other devices can opt in after validation.
   - **Never trade correctness for device tuning.** Game time must stay real time, and audio and video must stay in sync. Do not change game speed or the guest vsync rate to fit a display's refresh rate. Prefer matching the display refresh rate to the content, VRR, or present timing.
   - **Keep device constants out of runtime code.** No device-specific constants in runtime code paths. Benchmark and setup tooling may default to the test device's paths and environment, but every such default must be overridable.
   - **Label device-specific results.** In reports, docs and PRs, state which device a measurement comes from and which behavior has not been tested on other hardware.

## Repository layout

| Path | Contents |
|---|---|
| `xc2/` | Game-specific Arm64 port: `src/` (`xc2_boot_posix.cpp`, `xc2_sdk_boot.h`, Opus/audio shims), `sites/` (hook addresses), `recomp/` (7-module build), `tests/` (lift/runtime CTest suite) |
| `third_party/fefw-recomp/` | Vendored Switch runtime and NVN → Vulkan replay (`runtime/platform/posix/` holds the macOS & Linux Arm64 implementation) |
| `tools/` | `setup/` (`xc2_setup.py`), `shader/` (packager & cache builders), `lifter/` (`nxrecomp` Arm64 patches), `mods/`, `ci/` (repo checks), `tests/` |
| `config/` | Runtime configuration schema (`keys.tsv`) and default install template (`nxrt.ini.in`) |
| `docs/` | Public guides (`ARM64.md`, `QUICKSTART.md`, `BUILD.md`, `COMPATIBILITY.md`, `ARCHITECTURE.md`, `ENVIRONMENT.md`, `TROUBLESHOOTING.md`, `SETTINGS.md`, `INVARIANTS.md`, `MEDIA.md`, `MODS.md`) |

## Build and test (Apple Silicon & Linux Arm64)

```bash
# Host ABI & exclusive atomic check
out=$(mktemp -d)
libs=()
if [[ $(uname -s) == Linux ]]; then libs+=(-latomic); fi
clang++ -std=c++20 -Ithird_party/fefw-recomp/recomp/include \
  xc2/tests/host_abi.cpp xc2/src/rt_stub.cpp "${libs[@]}" -o "$out/xc2-host-abi" && "$out/xc2-host-abi"

# Full lift, POSIX runtime, and Vulkan/MoltenVK CTest suite
python3 -m venv "$out/venv" && source "$out/venv/bin/activate"
cmake -S xc2/tests/lift -B "$out/lift" -DCMAKE_CXX_COMPILER=clang++ \
  -DNXRT_BUILD_AUDIO=ON -DNXRT_BUILD_MEDIA=ON -DNXRT_BUILD_INPUT=ON -DNXRT_BUILD_GRAPHICS=ON
python -m pip install -r "$out/lift/_deps/xc2_nxrecomp-src/recomp/requirements.txt" ziglang==0.14.1
cmake --build "$out/lift" --parallel
ctest --test-dir "$out/lift" --output-on-failure
```

On Apple Silicon, export `VK_DRIVER_FILES`, `VK_LAYER_PATH`, and `DYLD_FALLBACK_LIBRARY_PATH` from Homebrew (`molten-vk`, `vulkan-loader`, `vulkan-validationlayers`) so the Vulkan/NVN rendering and pool tests (`nvn_mask_clear`, `nvn_present_pass`, `nvn_scene_clear`, `nvn_pool_import`, `nvn_staged_pool`, `nvn_refused_pool_import`, `nvn_disjoint_pool_copy`, `nvn_capture_frame_batch`, `nvn_bind_plan`, `nvn_slice_sampling`, and `play_posix`) run with Khronos validation enabled (**109/109** tests with `NXRT_BUILD_GRAPHICS=ON`, or **34/34** media-only headless). Linux lavapipe also passed 109/109. On AYN Odin 3 with Mesa Turnip, 105 of 109 graphics-enabled CTests passed and four host-import cases skipped. With `VK_LAYER_VALIDATE_SYNC=1`, the 30 `nvn_*` CTests passed on MoltenVK and lavapipe. Turnip passed 26 and skipped the same four host-import cases. Retail boot and the 1080p and 720p handheld routes are documented in [docs/COMPATIBILITY.md](docs/COMPATIBILITY.md). See [docs/BUILD.md](docs/BUILD.md) and [docs/ENVIRONMENT.md](docs/ENVIRONMENT.md).

## Before committing or opening a PR

Run all repository hygiene checks and Python tests:

```bash
git diff --check
python3 tools/ci/check_links.py
python3 tools/ci/check_invariants.py
python3 tools/ci/config_table.py --check
python3 tools/ci/check_play_settings.py
python3 tools/ci/check_install_template.py
python3 -m unittest discover -s tools/tests -p "test_*.py" -v
```

If you modify any file under `third_party/fefw-recomp/`, add a dated summary line at the top of [third_party/fefw-recomp/MODIFICATIONS.md](third_party/fefw-recomp/MODIFICATIONS.md) as required by GPL-3.0.
