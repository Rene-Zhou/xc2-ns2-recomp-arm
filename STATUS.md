# Status — Arm64 Port

This repository (`Rene-Zhou/xc2-ns2-recomp-arm`, branch `port/arm64`) is forked from [`weile10000/xc2-ns2-recomp`](https://github.com/weile10000/xc2-ns2-recomp) at `b8d3c1e` to target **Apple Silicon (`macos-arm64`)** and **Linux Arm64 (`linux-arm64`)** natively.

## Milestone status

| Milestone | Scope | CI / Synthetic State | Retail 3.0.1 State |
|---|---|---|---|
| **M1 · Minimal lift & host ABI** | Pin `nxrecomp` + Arm64 patches, lift AArch64 integer/float/vector/exclusive ops, verify host ABI | **Passing** on `macos-arm64` & `linux-arm64` | Verified on synthetic & host ABI probes |
| **M2 · POSIX runtime & memory** | ELF/NSO loader, 4 KiB guest / 16 KiB macOS page tracking, guest fibers & TLS, sync/IPC, RomFS & save volumes, anonymous shared heaps | **Passing** (**53/53** headless CTest locally on Apple Silicon, `host` + Darwin fallback modes) | Pending full 3.0.1 boot exercise |
| **M3 · Retail 7-module boot chain** | 7-module relocation & ABI registration, `rtld` → `main` handoff, `svcMapPhysicalMemory`/`UnmapPhysicalMemory`, retail SDK boot param & VAMM window clamping, 3.0.1 frame-rate/resolution/16:10 camera hooks, parallel lift workers (`XC2_LIFT_JOBS`), `pl`/`misc`/`aoc:u`/`network`/`logfault` services | **Passing** synthetic 7-module & service CTest (including 39-bit HIPC audit across all 24 service test sources) | Pending first on-hardware **3.0.1** dump bring-up |
| **M4 · Graphics, audio, media & input** | NVN → Vulkan 1.3 / MoltenVK replay with coherent shadow-buffer fallback, VAMM chunked pool import & RO SSBO fallback, adaptive 16:10/ultrawide support, sparse MurmurHash3 `write_watch`, `astcenc` + C++ `bc7e`, SDL3 audio/controllers, keyboard/mouse `controls.ini` + F1 ImGui overlay, `dav1d`/Vorbis movie EOS fixes | **Passing** (**65/65** graphics CTest locally on Apple Silicon with MoltenVK & Khronos validation; `58/58` prior dual-platform CI run before latest port additions) | Pending retail 3.0.1 rendering, `logicOp` visual audit on MoltenVK, hardware audio/input/overlay playtesting |
| **M5 · Arm64 toolkit & packaging** | Standalone `xc2-arm64-tools` tarballs, `.NET 10` `spirv_harness`, empty-dir install (`xc2_setup.py --install-arm64`), append-only cache preservation | **Passing** CI build, install & archive packaging on `macos-15` & `ubuntu-24.04-arm` | Pending full **12,137**-shader prefill and second-boot check on retail 3.0.1 |

## Recently resolved

* **Apple Silicon Option 1 VA layout & toolchain fallback**: Reserves `[0x7000000000, 0x8000000000)` via Mach-O `__NXRT_GUEST` on capable Xcode toolchains (`no_huge_prot_none`), probes compatibility at CMake configure time with automatic runtime `vm_allocate` fallback on older toolchains (e.g. Xcode 16.4), and exposes usable alias window size through `nxrt::mem::alias_size()` ([docs/ARM64.md](docs/ARM64.md)).
* **POSIX retail 3.0.1 boot & memory blockers**: Added POSIX `svcMapPhysicalMemory (0x2C)` / `svcUnmapPhysicalMemory (0x2D)`, 4 KiB guest protection tracking on 16 KiB host pages, `nxrt.ini`-first startup in [`xc2_boot_posix.cpp`](xc2/src/xc2_boot_posix.cpp), `[nvn] gob_switch1 = 1`, `rtld+0x1470`, and enabled `pl`/`misc`/`network`/`logfault`.
* **Runtime architecture upgrades**: Compact 64-page MurmurHash3 `write_watch`, anonymous POSIX heap views (`mach_vm_remap` on macOS, `memfd_create` on Linux), and coherent mapped Vulkan shadow-buffer fallback when `VK_EXT_external_memory_host` is unavailable or refused.
* **POSIX 3.0.1 gameplay hooks, desktop play/overlay & upstream runtime sync**: Added parallel lifter worker control (`XC2_LIFT_JOBS`) in [`xc2/recomp/CMakeLists.txt`](xc2/recomp/CMakeLists.txt), fixed POSIX empty-path handling in `fs_romfs`, added Option 1 VAMM window clamping (`XC2_301_VAMM_REGION_GB`), ported 3.0.1 frame-rate/resolution/frame-boundary hooks ([`xc2_hooks_301.h`](xc2/src/xc2_hooks_301.h)), ported & wired `controls.ini` keyboard/mouse + F1 Dear ImGui overlay ([`xc2_play_posix.h`](xc2/src/xc2_play_posix.h), [`xc2_boot_posix.cpp`](xc2/src/xc2_boot_posix.cpp)), and synced upstream VAMM chunked pool import + RO SSBO fallback, adaptive 16:10/ultrawide Hor+ display support, and movie EOS fixes.
* **CI parity**: Added 39-bit guest buffer allocation across POSIX service tests and `apt-get` mirror-sync retries on Linux Arm64 runners.

## Current limits & pending work

* **Retail 3.0.1 hardware bring-up**: No real 3.0.1 game boot log, title screen, or gameplay session has been captured on Apple Silicon or Linux Arm64 yet.
* **Apple Silicon VAMM address window**: The low-address alias window (typically ~49–57 GiB below `commpage`) cannot hold two un-clamped 60 GiB `VammManager` reservations; auto-clamping is implemented in [`xc2_sdk_boot.h`](xc2/src/xc2_sdk_boot.h) and awaits validation on a real 3.0.1 startup ([docs/ARM64.md](docs/ARM64.md)).
* **MoltenVK feature gaps**: Metal lacks native `logicOp`, `geometryShader`, and `transformFeedback`; replay logs unsupported-feature warnings once and the visual impact in 3.0.1 scenes remains to be verified on-hardware.
* **UMA tuning & retail UX validation**: POSIX `controls.ini` keyboard/mouse input, F1 ImGui overlay, and 60 fps / resolution / 16:10 hooks are wired into `xc2_boot`, awaiting real 3.0.1 gameplay validation; `[nvn] pool_mirror` default tuning for UMA SoCs also awaits retail benchmarks.
