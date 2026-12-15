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
| **Apple Silicon (`macos-arm64` + MoltenVK)** | **114/114 graphics-enabled CTests passed locally on M5**, including a subdivided-quad visibility regression with Khronos validation. The previously verified headless suite passed 34/34. | Retail 3.0.1 reaches the King Crustip fight and Goldmouth Return Port on M5. Rex and the enemy render in combat, and NPCs render at the port. The runtime uses the `__NXRT_GUEST` reservation (`[0x7000000000, 0x8000000000)`) on compatible toolchains, with a `vm_allocate` fallback on older linkers. It tracks 4 KiB guest pages on 16 KiB host pages and uses anonymous `mach_vm_remap` heaps. |
| **Linux Arm64 (`linux-arm64` + Vulkan 1.3)** | Odin 3 passed 110 of 114 CTests with Khronos validation, including five window signal tests rerun under Gamescope Wayland. Four cases require external host-memory import and were skipped. Linux Arm64 passed 109/109 with Mesa lavapipe in Batch 5. | Full 128 GiB 39-bit identity-mapped alias window; `memfd_create` shared anonymous heaps; coherent shadow staging fallback when `VK_EXT_external_memory_host` is absent on hardware/Mesa drivers; SDL3 X11/Wayland or headless console audio/input. Odin 3 reached King Crustip and Goldmouth Return Port at both output sizes. |

Batch 5 synchronization validation covered 42 NVN tests on MoltenVK and lavapipe. Turnip passed 38 and skipped the four host-import cases. For current builds, set `VK_LAYER_VALIDATE_SYNC=1` and leave `VK_LAYER_ENABLES` unset.

## What is verified on CI & local Arm64 harnesses

* **Static recompilation & ABI**: Lifting synthetic AArch64 modules (`nxrecomp` + Arm64 patches), NEON & 128-bit exclusive atomics, indirect calls, and seven-module registration/relocation.
* **Kernel, memory & services**: 4 KiB guest protection across 16 KiB Apple Silicon host pages, alias sharing (`mach_vm_remap` / `memfd_create`), `svcMapPhysicalMemory`/`UnmapPhysicalMemory`, sparse XXH3-128 `write_watch`, guest threads/fibers, sync primitives, HIPC 39-bit buffer handling, `fsp-srv` RomFS + save transaction recovery, `pl`, `misc` (`aoc:u`), `network`, `logfault`, `hid`, `time`/`timezone`.
* **Graphics, media & audio**: NVN mask clear, scene clear, and output presentation passes verified pixel-by-pixel with Vulkan validation; `astcenc` + C++ `bc7e` transcoding; coherent staged GPU pool fallback; `dav1d`/Vorbis movie sample decode; SDL3 stereo/6-channel audio & controller input.
* **Setup & shader packaging**: `xc2-arm64-tools` build, checksum verification, clean-directory install, and append-only `spirv.preload.pack` preservation.

## Known Limits & Open Bring-Up Items

* **Retail 3.0.1 hardware performance**: An earlier 1080p M5 run averaged 51.80 FPS in the title cloud sea and 47.96 FPS during the opening. The [native 1080p measurements](#native-1080p-on-apple-m5) include the first fight with visible actors and Goldmouth Return Port. Later areas and boss encounters still need coverage on both platforms.
* **Apple Silicon VAMM 2×60 GiB reservations**. XNU leaves ~49–57 GiB of contiguous alias space on tested systems. On Apple M5 the previous SDK-only cap failed during Torna New Game. With [matching arena and SDK limits](ARM64.md#apple-silicon-virtual-address-space-decision), the same allocation succeeded and the opening movie started. Linux Arm64 retains the full 128 GiB window in automatic mode.
* **Metal / MoltenVK feature differences**. The M5 driver lacks Vulkan `logicOp`, `geometryShader` and `transformFeedback`. For guest geometry pipelines, replay can link the preceding stage directly to the fragment shader when their interfaces match. [Pipeline diagnostics on M5](#pipeline-diagnostics-on-m5) identified two incompatible keys used during play.
* **UMA `[nvn] pool_mirror` tuning**: The Apple M5 1080p retail walkthrough exercises `mirror_capture=on` and `present_ahead=1`. Captured pages can serve multiple draws in a submission.
* **Desktop input, overlay & hooks**: Native SDL3 controller input, `controls.ini` keyboard/mouse remapping, the F1 Dear ImGui overlay, `XC2_PRESS` scripted input, and 60 fps / resolution / adaptive 16:10+ultrawide hooks ([`xc2_play_posix.h`](../xc2/src/xc2_play_posix.h), [`xc2_press_posix.h`](../xc2/src/xc2_press_posix.h), [`xc2_hooks_301.h`](../xc2/src/xc2_hooks_301.h)) are wired and verified on Apple Silicon macOS; the scripted input route also ran under Gamescope Wayland on Odin 3.
* **Shader cache completeness**: Installing from `bf2.ard` alone yields 12,132 shaders (missing the 5 runtime-generated shaders); full **12,137**-shader prefill must complete on a real 3.0.1 dump to avoid a black title screen.

## Retail performance on AYN Odin 3

The AYN Odin 3 (Snapdragon 8 Elite, Adreno 830, Mesa Turnip 26.2.8) booted all seven retail 3.0.1 modules with the full 128 GiB guest alias window. Both 225-second Gamescope Wayland runs used a warm pipeline cache. The table reports mean FPS from present intervals in each scene at revision `d25755a`, with validation disabled for timing.

| Scene | Seconds from launch | 1080p | 720p handheld |
|---|---:|---:|---:|
| Title cloud sea | 12–26 | 34.84 | 58.56 |
| Opening credits | 40–58 | 33.34 | 56.12 |
| Opening flyover | 66–96 | 49.35 | 59.90 |
| King Crustip | 125–145 | 44.25 | 59.97 |
| Goldmouth Return Port | 212–222 | 29.91 | 42.69 |

Batch 3 (revision `d2d07b1`) averaged about 60 FPS at the title, opening flyover and King Crustip at handheld 720p. Goldmouth averaged 52.68–53.39 FPS across handheld runs. At 1080p, Goldmouth averaged 33.72 FPS with default effects and 40.96 FPS with `effects_quality=reduced`. The reduced-effects run averaged 59.81 FPS at King Crustip and 54.42 FPS at the title.

Batch 4 compared fresh controls from `af4018b` with compact RG sampling and cube-array mip grouping enabled on the Turnip Adreno 830 (device ID `0x44050000`). In separate timestamped title runs, the 960×544 read-only-depth cloud pass fell from 11.95 to 11.73 ms and the whole GPU submission from 24.04 to 23.62 ms. Read-only early fragment tests, explicit single-mip LOD and deferred storage usage remain opt-in on Turnip.

The two Batch 4 performance defaults use the same Adreno check. Both require Vulkan driver ID `VK_DRIVER_ID_MESA_TURNIP` **and** device ID `0x44050000` for automatic activation on Adreno. The measurements here cover the pair together on this Odin 3. They do not isolate either option's contribution or establish a gain on other GPUs or drivers.

| Setting in `[nvn]` | When `auto` enables it | Eligible work | Environment override |
|---|---|---|---|
| `compact_rg_textures` | The Turnip device above or a macOS build | Cache RG8 copies of eligible single-level, host-uploaded RGBA8 textures when a looped fragment shader reads only red and green. | `NXRT_NVN_COMPACT_RG_TEXTURES` |
| `group_cube_mips` | The Turnip device above or an Apple GPU (vendor ID `0x106b`) | Group adjacent cube-array mip draws into a layered attachment when vertex-stage layer selection is supported. | `NXRT_NVN_GROUP_CUBE_MIPS` |

Set either key independently to `off` or `on` in `nxrt.ini`, or pass the corresponding environment variable with the same value for one launch. Environment values take precedence. Explicit `on` still checks eligibility. To restore the defaults, unset the environment variable and set the key to `auto`.

| Goldmouth, 212–222 s | Control FPS | Candidate FPS | Candidate P95 / P99 ms | Candidate GPU / render CPU ms |
|---|---:|---:|---:|---:|
| 1080p default | 33.44 | 34.00 | 30.35 / 31.04 | 20.54 / 15.63 |
| 1080p reduced effects | 40.38 | 39.41 | 27.66 / 36.70 | 16.19 / 15.24 |
| 720p handheld | 52.31 | 53.50 | 21.23 / 22.73 | 10.78 / 12.67 |

In the first reduced-effects route, first-touch pool imports took 200.7 ms during a 234.9 ms frame and 88–89 ms during two 118 ms frames. These stalls account for the moving-route dip. Single-run differences of about ±1 FPS are within measurement noise. The six stationary seconds before the first stick input measured 31.30 versus 31.31 FPS at full 1080p, 35.67 versus 36.78 with reduced effects, and 45.22 versus 45.25 at handheld 720p. The reduced-effects repeat stayed in the tutorial view and averaged 31.35 FPS at 2,815 draws/frame, compared with 39.41 FPS at 2,441 draws/frame in the moving-camera run. Title FPS was 41.04 and 41.06 respectively. In a separate calibrated 1080p trace, 9.06 of 9.43 GPU-uncovered ms/frame coincided with replay outside the writer-fence wait. Swapchain acquire and queue-present calls each took about 0.02 ms/frame. A 60-second retail smoke run with the new defaults presented 1,743 frames with Khronos validation enabled and recorded zero Vulkan errors, guest traps or audio underruns.

Turnip A8xx uses a transfer for recognized spatial upscale dispatches. On this GPU, replay captures guest inputs before submit returns and overlaps staged uploads with earlier GPU work. A separate 45-second run with `native_res=1` and Khronos validation recorded zero Vulkan errors, down from ten reports each of VUID 06714 and 07796. The native tone-map transfer also logged one fallback to the bound 720p input.

## Native 1080p on Apple M5

Retail 3.0.1 at revision `7439de5`, with a warm cache, 1920×1080 scene and swapchain, 60 FPS target, and Accurate HDR. Each row uses complete intervals between successive present returns within the specified time since launch. Screenshots and scene transitions fall outside the four windows. Per-pass GPU profiling was disabled.

| Scene | Time (s) | Intervals | Mean FPS | P95 (ms) | P99 (ms) |
|---|---:|---:|---:|---:|---:|
| Title cloud sea | 12–26 | 703 | 50.23 | 21.52 | 28.58 |
| Opening cutscene | 40–58 | 917 | 51.03 | 23.07 | 23.83 |
| Rex and King Crustip | 125–145 | 1,198 | 59.97 | 17.31 | 18.12 |
| Goldmouth Return Port | 212–222 | 566 | 56.64 | 19.64 | 22.01 |

The first fight uses normal GPU visibility queries. A separate run at the same resolution measured 59.93 FPS and an 18.24 ms P99 for that fight. The route advances with A every three seconds from 12 s, skips the opening at 100 s and later cutscenes at 168 and 190 s, then moves Rex at the port from 204 s.

### Torna opening on M5

In one instrumented retail 3.0.1 run at `f5ceac2` (1080p, 60 FPS target, periodic captures), Torna New Game passed difficulty confirmation with automatic arena sizing. The AV1 decoder finalized after 2,396 decoded pictures. The game advanced without a skip to an in-engine scene with changing shots and subtitled dialogue.

At film end the decoder discarded 49 queued chunks from the [movie timing track](MEDIA.md#the-audio-track-is-a-clock) and signaled end of stream. SDL reported no underruns or drops. Neither counter establishes audible sync. After the transition, pipeline creation accounted for 10.36 s of a 10.46 s frame. Presentation then resumed.

The run exited normally after 324 s, before player control was confirmed. The temporary save directory contained only account metadata and the base and Torna options files. There was no progress save to reload.

### Layered cube rendering on M5

Revision `169b125` completed the same 225-second route with a warm cache, native 1920×1080 scene and HDR10 swapchain, immediate presentation and a 60 FPS target. The production build ran without validation or per-pass GPU probes. Screen captures fell outside the four timing windows. Rex and King Crustip were visible in combat, and Rex reached Goldmouth Return Port.

| Scene | Time (s) | Intervals | Mean FPS | P95 (ms) | P99 (ms) |
|---|---:|---:|---:|---:|---:|
| Title cloud sea | 12–26 | 547 | 39.11 | 31.47 | 35.88 |
| Opening cutscene | 40–58 | 669 | 37.25 | 33.25 | 35.57 |
| Rex and King Crustip | 125–145 | 1,095 | 54.81 | 26.90 | 43.95 |
| Goldmouth Return Port | 212–222 | 475 | 47.55 | 28.05 | 39.54 |

An earlier 62-second run with cube grouping enabled, before the final sampler-alias guard, averaged 53.29 FPS in the title and 53.86 FPS in the opening. Desktop workload varied independently of the benchmark. During the 225-second route macOS showed the battle window as a thumbnail while the renderer continued at 1920×1080. The source of the whole-frame difference remains unresolved.

In a separate retail run, GPU timestamps covered the same 36 cube-array draws, including attachment loads and writeback, with the original and grouped paths alternating every 20 submissions. The grouped path kept the first draw in its original pass and rendered the remaining 35 in one pass. Mean GPU time for the group fell from 0.359 to 0.224 ms in the title and from 0.530 to 0.130 ms in the opening. Opening P95 fell from 2.716 to 0.283 ms. All four production timing windows exceeded the 16.67 ms budget at P99.

### Arm64 native lifter and multi-range inline dispatch on M5

Revision `1113d56` lifted all seven retail 3.0.1 modules with zero untranslated instructions. The Release `-O3` build used 247 shards, down from 1,016 in the archived pre-Plan B build. The lifts occupied 44.26 s of the 301.01 s build through final link. Linked Mach-O `__TEXT,__text` shrank from 112.47 to 87.06 MiB (22.60%). The seven lifted archives went from 106.17 to 80.65 MiB of text, or 4.31× to 3.27× the 24.66 MiB of guest NSO text. The sampled 149-slot SIMD-heavy function went from 4,814 to 411 host instructions.

The 225-second route used a warm cache, native 1920×1080 scene and HDR10 swapchain, immediate presentation and a 60 FPS target. Validation and per-pass GPU probes were disabled, and the run took zero screenshots. A first launch had a 53.57 s gap between presents during pipeline-cache startup. The freshly staged repeat completed the route with zero logged traps, crashes, audio underruns, or Vulkan and Metal error messages. Pipeline prewarm reported four failed entries. Each row uses complete intervals between successive present returns within the specified time since launch.

| Scene | Time (s) | Intervals | Mean FPS | P95 (ms) | P99 (ms) |
|---|---:|---:|---:|---:|---:|
| Title cloud sea | 12–26 | 840 | 60.09 | 16.89 | 17.48 |
| Opening cutscene | 40–58 | 1,038 | 57.74 | 19.31 | 19.85 |
| Rex and King Crustip | 125–145 | 1,200 | 60.03 | 17.17 | 17.45 |
| Goldmouth Return Port | 212–222 | 600 | 60.08 | 17.42 | 18.09 |

In the Goldmouth telemetry windows ending near 201 and 211 s, the presenting guest thread recorded 21,207 and 22,051 NVN records per frame in 5.28 and 5.47 ms/frame. The corresponding recording times were 7.18 and 8.25 ms/frame at `7439de5`, and 13.47 and 12.13 ms/frame at `169b125`. In the window ending near 221 s, recording took 4.21 ms/frame with 17,931 records per frame, compared with 6.62 and 12.17 ms/frame at about 19,550–19,580 records per frame in the earlier runs. All four Plan B timing windows exceeded the 16.67 ms budget at P99.

### Pipeline diagnostics on M5

Run `NXRT_NVN_PIPELINE_DIAGNOSTICS=1 ./xc2-play` to log pipeline lookup outcomes at exit. The diagnostic is off by default. It records up to 32 rejected keys and separates asynchronous deferrals from final lookup failures.

In a 225-second retail 3.0.1 run on Apple M5 with MoltenVK, four of 686 prewarm keys failed because the fragment shader needed inputs unavailable when bypassing the geometry stage. The earlier 198-key file included two of those keys. Only those two failed during live replay. The other two were single-mip variants with no matching live lookup in this run.

Replay skipped one draw attempt in each interval from present counter 10 through 9,863, for 9,854 skips and zero asynchronous deferrals. The present counter advances before acquisition. These counts alone cannot establish which pixels were affected or whether the output was visible.

Another 375,616 lookups returned a usable pipeline despite unsupported nonzero, non-COPY logic state. This count excludes CLEAR (zero) and reuse without a lookup. The run recorded no transform feedback attempts. These observations apply only to this M5 route.

### Preparing the Metal pipeline cache on M5

The installed player took 53.040 s to restore a 34,034,115-byte pipeline cache on a headless M5 device. The pipeline cache and SPIR-V preload pack retained their SHA-256 hashes. On the next windowed launch, 55.4 ms elapsed from the start of prewarm to the cache-loaded message, and 7.54 ms separated the fourth and fifth present returns. This moves the cold library compilation into setup. Future launches still depend on the Metal system cache.

An independent run through `--prepare-cache` used a test copy of the pipeline cache with whitespace changes to its Metal source to trigger cold compilation. Preparation took 53.334 s. The subsequent windowed launch restored the same test cache in 50.3 ms from the start of driver restoration to completion. During a separate cold launch, the SDL main thread handled a scripted close request in 6.5 ms while restoration was still running.
