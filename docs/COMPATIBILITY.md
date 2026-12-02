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
| **Apple Silicon (`macos-arm64` + MoltenVK)** | **58/58 CTest green** (incl. 3/3 MoltenVK render + Khronos validation readback) | Uses Option 1 `__NXRT_GUEST` reservation (`[0x7000000000, 0x8000000000)`) on compatible toolchains (`runtime vm_allocate` fallback on older Xcode linkers); 16 KiB host / 4 KiB guest page tracking; anonymous `mach_vm_remap` heaps; coherent Vulkan shadow staging when `VK_EXT_external_memory_host` is unavailable/refused; MoltenVK lacks `logicOp` / `geometryShader` / `transformFeedback`. **Retail 3.0.1 bring-up & VAMM window sizing pending.** |
| **Linux Arm64 (`linux-arm64` + Vulkan 1.3)** | **58/58 CTest green** (Mesa `lavapipe` Vulkan 1.3 software driver in CI) | Full 128 GiB 39-bit identity-mapped alias window; `memfd_create` shared anonymous heaps; coherent shadow staging fallback when `VK_EXT_external_memory_host` is absent on hardware/Mesa drivers; SDL3 X11/Wayland or headless console audio/input. **Hardware Arm64 GPU retail playtesting pending.** |

## What is verified on CI & local Arm64 harnesses

* **Static recompilation & ABI**: Lifting synthetic AArch64 modules (`nxrecomp` + Arm64 patches), NEON & 128-bit exclusive atomics, indirect calls, and seven-module registration/relocation.
* **Kernel, memory & services**: 4 KiB guest protection across 16 KiB Apple Silicon host pages, alias sharing (`mach_vm_remap` / `memfd_create`), `svcMapPhysicalMemory`/`UnmapPhysicalMemory`, sparse MurmurHash3 `write_watch`, guest threads/fibers, sync primitives, HIPC 39-bit buffer handling, `fsp-srv` RomFS + save transaction recovery, `pl`, `misc` (`aoc:u`), `network`, `logfault`, `hid`, `time`/`timezone`.
* **Graphics, media & audio**: NVN mask clear, scene clear, and output presentation passes verified pixel-by-pixel with Vulkan validation; `astcenc` + C++ `bc7e` transcoding; coherent staged GPU pool fallback; `dav1d`/Vorbis movie sample decode; SDL3 stereo/6-channel audio & controller input.
* **Setup & shader packaging**: `xc2-arm64-tools` build, checksum verification, clean-directory install, and append-only `spirv.preload.pack` preservation.

## Known Limits & Open Bring-Up Items

* **Retail 3.0.1 hardware boot & gameplay**: Performance figures, compatibility across in-game areas, and cutscene/boss stability have **not yet been measured** on real Apple Silicon or Linux Arm64 hardware.
* **Apple Silicon VAMM 2×60 GiB reservations**: XNU's commpage + GPU carve-out leave ~49–57 GiB below `0x1000000000`. Real 3.0.1 testing must confirm whether clamping `VammManager::AllocateAddressRegion` fits both `nninitStartup` and `nnMain` cleanly inside `nxrt::mem::alias_size()` (see [ARM64.md](ARM64.md)).
* **Metal / MoltenVK feature differences**: Metal omits Vulkan `logicOp` (used by parts of XC2's lighting/deferred passes), `geometryShader`, and `transformFeedback`. Replay logs unsupported features once at startup; visual behavior in retail 3.0.1 scenes remains to be inspected on-hardware.
* **UMA `[nvn] pool_mirror` tuning**: Enabled by default in `nvn_gpu_pool.cpp`; benchmarking on unified-memory Apple Silicon / Arm64 hardware is pending to verify whether disabling `pool_mirror` avoids redundant write-watch scans and copies.
* **Desktop input & hooks**: Native SDL controller input is wired in `xc2_boot_posix.cpp`; POSIX keyboard/mouse `controls.ini` remapping, the F1 ImGui overlay, and 60 fps / resolution hooks are being ported from Windows reference code.
* **Shader cache completeness**: Installing from `bf2.ard` alone yields 12,132 shaders (missing the 5 runtime-generated shaders); full **12,137**-shader prefill must complete on a real 3.0.1 dump to avoid a black title screen.
