# Compatibility (Arm64)

Target program: **Xenoblade Chronicles 2 – Nintendo Switch 2 Edition**, retail **3.0.1** (Title ID `0100E95004038000`, Program 1 ID `0400E95004038001`). Requires your own extracted retail 3.0.1 ExeFS + RomFS dump; no game data is distributed here.

For virtual address space design and local verification commands, see [ARM64.md](ARM64.md).

## Requirements

* **Host OS & Architecture**:
  * **Apple Silicon macOS (`macos-arm64`)** running MoltenVK (Vulkan 1.3+)
  * **Linux Arm64 (`linux-arm64`)** running a Vulkan 1.3 driver (Mesa, proprietary ICD, or `lavapipe` software rasterizer in CI)
* **RAM**: 16 GB+ recommended (retail 3.0.1 physical memory usage is up to ~9 GiB)
* **Storage**: ~25.6 GB for retail 3.0.1 RomFS plus ~25–35 GB during local lifting and compilation

## Platform & Driver Matrix

| Target / Environment | CI / Synthetic Status | Retail 3.0.1 Status & Notes |
|---|---|---|
| **Apple Silicon (`macos-arm64` + MoltenVK)** | **77/77 graphics-enabled CTests passed locally on M5**, including a subdivided-quad visibility regression with Khronos validation. The previously verified headless suite passed 34/34. | Retail 3.0.1 reaches the first King Crustip fight on M5 with both Rex and the enemy visible. The runtime uses the `__NXRT_GUEST` reservation (`[0x7000000000, 0x8000000000)`) on compatible toolchains, with a `vm_allocate` fallback on older linkers. It tracks 4 KiB guest pages on 16 KiB host pages and uses anonymous `mach_vm_remap` heaps. |
| **Linux Arm64 (`linux-arm64` + Vulkan 1.3)** | **Passing CI** on `ubuntu-24.04-arm` (74-target graphics-enabled CTest suite under Mesa `lavapipe` + Khronos validation; tests requiring a live display/import skip cleanly with exit 77) | Full 128 GiB 39-bit identity-mapped alias window; `memfd_create` shared anonymous heaps; coherent shadow staging fallback when `VK_EXT_external_memory_host` is absent on hardware/Mesa drivers; SDL3 X11/Wayland or headless console audio/input. **Hardware Arm64 GPU retail playtesting pending.** |

## What is verified on CI & local Arm64 harnesses

* **Static recompilation & ABI**: Lifting synthetic AArch64 modules (`nxrecomp` + Arm64 patches), NEON & 128-bit exclusive atomics, indirect calls, and seven-module registration/relocation.
* **Kernel, memory & services**: 4 KiB guest protection across 16 KiB Apple Silicon host pages, alias sharing (`mach_vm_remap` / `memfd_create`), `svcMapPhysicalMemory`/`UnmapPhysicalMemory`, sparse XXH3-128 `write_watch`, guest threads/fibers, sync primitives, HIPC 39-bit buffer handling, `fsp-srv` RomFS + save transaction recovery, `pl`, `misc` (`aoc:u`), `network`, `logfault`, `hid`, `time`/`timezone`.
* **Graphics, media & audio**: NVN mask clear, scene clear, and output presentation passes verified pixel-by-pixel with Vulkan validation; `astcenc` + C++ `bc7e` transcoding; coherent staged GPU pool fallback; `dav1d`/Vorbis movie sample decode; SDL3 stereo/6-channel audio & controller input.
* **Setup & shader packaging**: `xc2-arm64-tools` build, checksum verification, clean-directory install, and append-only `spirv.preload.pack` preservation.

## Known Limits & Open Bring-Up Items

* **Retail 3.0.1 hardware performance**: An earlier 1080p M5 run averaged 51.80 FPS in the title cloud sea and 47.96 FPS during the opening. After the visibility fix, a warm-cache native 1920×1080 run averaged 49.68 FPS in the title (12–26 s), 50.39 FPS in the opening (40–58 s), and 59.98 FPS in the first fight (125–145 s). The respective P99 present intervals were 23.13, 25.48, and 18.68 ms. Automated input skipped the remaining cutscene at 100 s. Screenshots were taken on a separate run. Later gameplay, boss encounters and Linux Arm64 hardware still need coverage.
* **Apple Silicon VAMM 2×60 GiB reservations**: XNU's commpage + GPU carve-out leave ~49–57 GiB below `0x1000000000`. Option 1 clamping of `VammManager::AllocateAddressRegion` (`xc2/src/xc2_sdk_boot.h` with `XC2_301_VAMM=1`) is verified on Apple M5 retail 3.0.1 through the opening cutscene: both `nninitStartup` and `nnMain` fit cleanly inside `nxrt::mem::alias_size()` with `0` live-pool escapes (see [ARM64.md](ARM64.md)). Linux Arm64 uses the full 128 GiB 39-bit window without clamping.
* **Metal / MoltenVK feature differences**: The M5 driver lacks Vulkan `logicOp`, `geometryShader` and `transformFeedback`. For guest geometry pipelines, replay can link the preceding stage directly to the fragment shader when their interfaces match. Two incompatible pipelines were skipped during retail prewarm.
* **UMA `[nvn] pool_mirror` tuning**: The Apple M5 1080p retail walkthrough exercises `mirror_capture=on` and `present_ahead=1`. Captured pages can serve multiple draws in a submission.
* **Desktop input, overlay & hooks**: Native SDL3 controller input, `controls.ini` keyboard/mouse remapping, the F1 Dear ImGui overlay, `XC2_PRESS` scripted input, and 60 fps / resolution / adaptive 16:10+ultrawide hooks ([`xc2_play_posix.h`](../xc2/src/xc2_play_posix.h), [`xc2_press_posix.h`](../xc2/src/xc2_press_posix.h), [`xc2_hooks_301.h`](../xc2/src/xc2_hooks_301.h)) are wired and verified on Apple Silicon macOS; on-hardware Linux Arm64 Vulkan GPU playtesting remains pending.
* **Shader cache completeness**: Installing from `bf2.ard` alone yields 12,132 shaders (missing the 5 runtime-generated shaders); full **12,137**-shader prefill must complete on a real 3.0.1 dump to avoid a black title screen.
