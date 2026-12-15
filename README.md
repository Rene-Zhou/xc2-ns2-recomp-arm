<div align="center">

# Xenoblade Chronicles 2 · Nintendo Switch 2 Edition (Arm64)

**Static recompilation targeting Apple Silicon (macOS) and Linux Arm64**

[![Arm64 CI](https://github.com/Rene-Zhou/xc2-ns2-recomp-arm/actions/workflows/ci.yml/badge.svg?branch=main)](https://github.com/Rene-Zhou/xc2-ns2-recomp-arm/actions/workflows/ci.yml?query=branch%3Amain)
[![Platform: macOS & Linux Arm64](https://img.shields.io/badge/Platform-macOS%20%26%20Linux%20Arm64-2b7fff?style=flat-square)](#build-and-test-from-source)
[![Graphics: Vulkan 1.3 / MoltenVK](https://img.shields.io/badge/Graphics-Vulkan%201.3%20%2F%20MoltenVK-AC162C?style=flat-square)](#architecture)
[![License: GPL-3.0-or-later](https://img.shields.io/badge/License-GPL--3.0--or--later-blue.svg?style=flat-square)](LICENSE)

[Arm64 Guide](docs/ARM64.md) · [Arm64 CI Artifacts](https://github.com/Rene-Zhou/xc2-ns2-recomp-arm/actions/workflows/ci.yml?query=branch%3Amain) · [Architecture](docs/ARCHITECTURE.md) · [Mods](docs/MODS.md) · [Issues](https://github.com/Rene-Zhou/xc2-ns2-recomp-arm/issues)

</div>

---

An ahead-of-time ("static") recompilation of the **Nintendo Switch 2 program of *Xenoblade Chronicles 2 – Nintendo Switch 2 Edition*** (retail **3.0.1**) running natively on **Apple Silicon (macOS)** and **Linux Arm64** via **Vulkan 1.3 / MoltenVK**. **No emulator:** the game's original ARM64 NSO modules are lifted to C++, compiled for the host, and linked against a lightweight Switch OS and NVN/NVN2 runtime layer.

> [!IMPORTANT]
> **This repository contains no game code, game assets, or cryptographic keys, and nothing here decrypts anything.**
> Any prebuilt tool archives contain only open-source tooling (`spirv_harness`, runtime sources, CMake/Python setup scripts, and shader cache builders). Game-derived binaries (`xc2_boot`, lifted module libraries) and translated shader caches (`.spv`) are never distributed — they are built locally on your own machine from your own legally acquired copy of *Xenoblade Chronicles 2 – Nintendo Switch 2 Edition* (3.0.1).

---

## Status

| Area | Current State | Pending Verification |
|---|---|---|
| **M1 · Lift & Host ABI** | Synthetic AArch64 lifting, compilation, NEON/exclusive memory ops, and host ABI checks pass on both `macos-arm64` and `linux-arm64` | — |
| **M2 · POSIX Runtime & Memory** | ELF/NSO loading on 4 KiB guest / 16 KiB macOS host pages, guest fibers/threads/TLS, sync primitives, RomFS/save volumes, and anonymous alias heaps pass CI | — |
| **M3 · Retail 7-Module Boot Chain** | 7-module synthetic ABI/relocation/boot smoke tests, POSIX `svcMapPhysicalMemory`/`UnmapPhysicalMemory`, retail SDK boot param & Option 1 VAMM window-clamping hooks (`xc2_sdk_boot.h`), and 3.0.1 frame-rate/resolution/16:10+ultrawide hooks pass; verified on Apple M5 retail **3.0.1** (`rtld` → `main` → opening cutscene, `0` live-pool escapes) and all seven modules booted on Odin 3 | — |
| **M4 · Graphics, Audio, Media & Input** | NVN → Vulkan 1.3 / MoltenVK replay with chunked VAMM pool import & RO SSBO fallback (**109/109** graphics CTests on Apple M5 and Linux lavapipe, **105 passed and four host-import skips** on Odin 3, and **34/34** media-only headless on Apple Silicon). Batch 5 synchronization validation passed all 42 NVN CTests on MoltenVK and lavapipe. Turnip passed 38 and skipped four host-import cases. Apple M5 retail 3.0.1 title cloud sea (**60.09 FPS**) & opening cutscene (**57.74 FPS**) verified with `controls.ini`, F1 ImGui overlay, `XC2_PRESS`, and `0` audio underruns | Later gameplay/boss encounters, locked 60 FPS GPU headroom at 1080p on Apple M5 |
| **M5 · Arm64 Toolkit & Packaging** | Self-contained `xc2-arm64-tools` tarballs, SHA-256 verification, empty-dir install, and append-only SPIR-V cache reuse pass CI on both hosts; full **12,137**-shader prefill & second-boot verified on Apple M5 retail 3.0.1 and the verified cache loaded on Odin 3 | — |

On Odin 3, the handheld 720p title, flyover and King Crustip fight averaged about 60 FPS. Goldmouth averaged 52.68–53.39 FPS at 720p and 33.72 FPS at default 1080p. Reduced effects raised 1080p Goldmouth to 40.96 FPS. [Hardware measurements](docs/COMPATIBILITY.md#retail-performance-on-ayn-odin-3)

---

## Target Program

| Field | Detail |
|---|---|
| **Title / Application ID** | `0100E95004038000` (update `1114112`) |
| **Recompiled Program** | **Program 1** (`0400E95004038001`) · SDK 21.4.4 ("Ounce") · NVN2 231.39 · Retail **3.0.1** |
| **Add-on Content (DLC)** | `0100E95004039001` … `0100E95004039063` (auto-discovered from your dump, non-contiguous IDs) |
| **Target Hosts** | **Apple Silicon (`macos-arm64`)** via MoltenVK · **Linux Arm64 (`linux-arm64`)** via Vulkan 1.3 |

---

## Architecture

```
ExeFS (7 NSO modules) ──▶ nxrecomp (ARM64 → C++) ──▶ Clang / GCC ──▶ module libs ──┐
                                                                                    ├──▶ xc2_boot
fefw-recomp POSIX/Arm64 runtime (kernel, HIPC, fs, audio, hid, NVN → Vulkan 1.3) ───┘
        │
        ├──▶ Vulkan 1.3 / MoltenVK Replay ──▶ Coherent Shadow Staging Fallback (when host import unavailable)
        └──▶ Offline Shader Cache ──▶ spirv_harness (Ryujinx translator) + append-only .spv / preload pack
```

* **Recompilation**: `nxrecomp` lifts all 7 Switch 2 NSO modules (`main`, `sdk`, `subsdk0..3`, `rtld`) into C++ static libraries linked directly into the native `xc2_boot` executable ([`xc2/recomp/CMakeLists.txt`](xc2/recomp/CMakeLists.txt)).
* **Memory & Virtual Address Layout**: POSIX heaps use anonymous shared views (`mach_vm_remap` on macOS, `memfd_create` on Linux) and track 4 KiB guest permissions cleanly on 16 KiB Apple Silicon host pages. On Apple Silicon, Option 1 reserves `[0x7000000000, 0x8000000000)` via the Mach-O `__NXRT_GUEST` zero-fill segment (falling back to runtime `vm_allocate` when rejected by older toolchains) and reports the usable alias span through `nxrt::mem::alias_size()`. See [docs/ARM64.md](docs/ARM64.md) for the full VA layout decision and retail acceptance criteria.
* **Graphics & Shaders**: NVN/NVN2 command lists replay onto Vulkan 1.3 (native Vulkan on Linux Arm64, MoltenVK on macOS) using sparse-chunked **XXH3-128** POSIX write-watching with per-submission bind reuse, Apple GPU automatic frame-level submission batching (`submit_batch = frame`), hardware ASTC or `astcenc` + C++ `bc7e` transcoding, and a coherent mapped shadow-buffer fallback when `VK_EXT_external_memory_host` is unavailable or refused. Shaders are translated offline by the bundled `.NET` `spirv_harness` into an **append-only** SPIR-V cache.
* **Audio & Cutscenes**: Retail software Opus and `nn::audio` output streams run over SDL3 stereo/6-channel playback; 4K AV1 + Vorbis cutscenes decode via `dav1d`, `libvorbis`, and `libogg`.
* **Input & UI**: SDL3 controller sampling (`xc2-play`), `controls.ini` keyboard/mouse remapping, and the Vulkan **F1** Dear ImGui settings/HUD overlay are wired into `xc2_boot` via [`xc2/src/xc2_play_posix.h`](xc2/src/xc2_play_posix.h).
* **Retail 3.0.1 Hooks & VAMM Clamping**: Portable 60 fps cadence, render resolution / docked mode, adaptive 16:10 & ultrawide Hor+ camera aspect, frame-boundary pacing ([`xc2/src/xc2_hooks_301.h`](xc2/src/xc2_hooks_301.h)), and automatic Apple Silicon VAMM window sizing ([`xc2/src/xc2_sdk_boot.h`](xc2/src/xc2_sdk_boot.h)) are integrated and tested on synthetic guest modules.

---

## Quick Start (Arm64 Toolkit)

Download the matching `xc2-arm64-tools-macos-arm64` or `xc2-arm64-tools-linux-arm64` artifact from a green run on the [branch CI workflow](https://github.com/Rene-Zhou/xc2-ns2-recomp-arm/actions/workflows/ci.yml?query=branch%3Amain), verify the SHA-256 digest, and extract it:

```bash
shasum -a 256 -c xc2-arm64-tools-*.tar.gz.sha256
kit=$(mktemp -d)
tar -xzf xc2-arm64-tools-*.tar.gz --strip-components=1 -C "$kit"
```

### Prerequisites

* **Apple Silicon (macOS)**:
  ```bash
  brew install molten-vk vulkan-loader vulkan-validationlayers pkgconf dav1d libvorbis libogg
  export VK_DRIVER_FILES="$(brew list molten-vk | awk '/MoltenVK_icd.json$/ {print; exit}')"
  export DYLD_FALLBACK_LIBRARY_PATH="$(brew --prefix molten-vk)/lib:$(brew --prefix vulkan-loader)/lib:$(brew --prefix)/lib:/usr/local/lib:/usr/lib"
  ```
* **Linux Arm64 (Ubuntu/Debian)**:
  * Runtime, Vulkan, and media deps: `libvulkan1`, `mesa-vulkan-drivers` (or your GPU's Vulkan 1.3 ICD), `pkg-config`, `libdav1d-dev`, `libvorbis-dev`, `libogg-dev`.
  * Windowed desktop builds also need X11/Wayland SDL3 dev headers (e.g., `libx11-dev libxext-dev libxrandr-dev libxinerama-dev libxcursor-dev libxi-dev libxss-dev libxtst-dev`).

Ensure `cmake` (>= 3.25), a C++20 compiler (`clang++` or `g++`), `python3` (>= 3.12), and `patch` are on `PATH`, then set absolute paths to your extracted retail 3.0.1 dump and target install directory:

```bash
python3 "$kit/tools/setup/xc2_setup.py" --install-arm64 \
    --install "$XC2_INSTALL" \
    --exefs "$XC2_EXEFS" \
    --romfs "$XC2_ROMFS"
```

Launch the installed player (`--gfx window` by default, or pass `--gfx headless`):

```bash
"$XC2_INSTALL/xc2-play"
```

See [docs/ARM64.md](docs/ARM64.md) for standalone `--prepare-cache` usage and detailed notes.

---

## Build and Test from Source

All build outputs stay outside the checkout in temporary directories.

### 1. Host ABI Check

```bash
repo=$(git rev-parse --show-toplevel)
out=$(mktemp -d)
libs=()
if [[ $(uname -s) == Linux ]]; then libs+=(-latomic); fi
clang++ -std=c++20 -I"$repo/third_party/fefw-recomp/recomp/include" \
    "$repo/xc2/tests/host_abi.cpp" "$repo/xc2/src/rt_stub.cpp" \
    "${libs[@]}" -o "$out/xc2-host-abi" && "$out/xc2-host-abi"
```

### 2. Full Lift, Runtime, and Vulkan CTest Suite

```bash
repo=$(git rev-parse --show-toplevel)
out=$(mktemp -d)
python3 -m venv "$out/venv"
source "$out/venv/bin/activate"
cmake -S "$repo/xc2/tests/lift" -B "$out/build" -DCMAKE_CXX_COMPILER=clang++ \
    -DNXRT_BUILD_AUDIO=ON -DNXRT_BUILD_MEDIA=ON -DNXRT_BUILD_INPUT=ON -DNXRT_BUILD_GRAPHICS=ON
python -m pip install -r "$out/build/_deps/xc2_nxrecomp-src/recomp/requirements.txt" ziglang==0.14.1
cmake --build "$out/build" --parallel
ctest --test-dir "$out/build" --output-on-failure
```

### 3. Seven-Module Local Build (`xc2_boot`)

```bash
repo=$(git rev-parse --show-toplevel)
out=$(mktemp -d)
cmake -S "$repo/xc2/recomp" -B "$out/recomp" -DXC2_EXEFS="$XC2_EXEFS"
cmake --build "$out/recomp" --target xc2_boot --parallel
cmake --install "$out/recomp" --prefix "$XC2_INSTALL"
```

---

## Repository Layout

| Path | Description |
|---|---|
| [`xc2/`](xc2/README.md) | Game-specific code: hook/site tables (`sites/`), POSIX boot glue & hooks (`src/`), module config & CMake (`recomp/`), lift & runtime smoke tests (`tests/`) |
| [`third_party/fefw-recomp/`](third_party/fefw-recomp/MODIFICATIONS.md) | Vendored Switch OS & NVN → Vulkan runtime (POSIX/Arm64 platform layer under `runtime/platform/posix/`; changes logged in `MODIFICATIONS.md`) |
| [`tools/`](tools/README.md) | Arm64 setup & packaging (`setup/`, `shader/`), lifter patches (`lifter/`), CI checks (`ci/`), mod tooling (`mods/`) |
| [`config/`](config/) | Runtime configuration schema (`keys.tsv`), install ini template (`nxrt.ini.in`) |
| [`docs/`](docs/) | Guides, architecture specs, media/mod/settings docs |
| [`licenses/`](licenses/) & [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md) | Bundled third-party dependency licences |
| [`.github/`](.github/) | Arm64 & tree-hygiene CI workflows |

## Documentation

| Category | Documents |
|---|---|
| **Getting Started & Status** | [docs/QUICKSTART.md](docs/QUICKSTART.md) · [docs/BUILD.md](docs/BUILD.md) · [docs/COMPATIBILITY.md](docs/COMPATIBILITY.md) · [docs/ARM64.md](docs/ARM64.md) · [STATUS.md](STATUS.md) · [CHANGELOG.md](CHANGELOG.md) |
| **Architecture & Diagnostics** | [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) · [docs/ENVIRONMENT.md](docs/ENVIRONMENT.md) · [docs/TROUBLESHOOTING.md](docs/TROUBLESHOOTING.md) · [docs/SETTINGS.md](docs/SETTINGS.md) · [docs/MEDIA.md](docs/MEDIA.md) · [docs/MODS.md](docs/MODS.md) |
| **Governance & Contributing** | [docs/INVARIANTS.md](docs/INVARIANTS.md) · [CONTRIBUTING.md](CONTRIBUTING.md) · [SECURITY.md](SECURITY.md) · [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) |

---

## Credits & Legal Notice

* **[weile10000/xc2-ns2-recomp](https://github.com/weile10000/xc2-ns2-recomp)** — Upstream Xenoblade Chronicles 2 Switch 2 Edition recompilation project
* **[nxrecomp](https://github.com/drakolordx7/nxrecomp)** — Static ARM64 → C++ recompiler
* `Goldoire/fefw-recomp` — Base Switch runtime, NVN/NVN2 Vulkan replay, and shader pipeline (vendored fork preserved at [`third_party/fefw-recomp/`](third_party/fefw-recomp/MODIFICATIONS.md))
* **Ryujinx** (MIT) — Shader translator behind `spirv_harness`
* **[@capibawa](https://github.com/capibawa)** — [`nxnative` (`xc2-ns2-profile`)](https://github.com/capibawa/nxnative/tree/xc2-ns2-profile) launch switches & host media patterns
* **[AksharDP/xc2-recomp](https://github.com/AksharDP/xc2-recomp)** & **[Lichii](https://github.com/zortos293/Lichii)** — Address & reference findings
* **Vendored Libraries** — SDL3, Vulkan-Headers, VMA, `astc-encoder`, `bc7enc_rdo`, `dav1d`, `libvorbis`, `libogg`, `zstd`, `xxHash`, Dear ImGui ([THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)).

**Licence:** Project code is licensed under **GPL-3.0-or-later** ([LICENSE](LICENSE)). Third-party dependencies retain their respective licences. **No licence here grants any rights to Nintendo's copyrighted game code or assets; lifted user binaries remain the property of their respective rights holders.**

**Legal Notice:** Independent, non-commercial fan project. Not affiliated with, sponsored by, or endorsed by Nintendo or MONOLITH SOFT. *Xenoblade Chronicles*, *Xenoblade Chronicles 2*, *Nintendo Switch*, and *Nintendo Switch 2* are trademarks of Nintendo.
