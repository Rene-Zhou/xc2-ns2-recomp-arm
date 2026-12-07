# Changelog

Arm64 port changelog for `Rene-Zhou/xc2-ns2-recomp-arm` (forked from [`weile10000/xc2-ns2-recomp`](https://github.com/weile10000/xc2-ns2-recomp) at `b8d3c1e`).

## Unreleased — `main` (Arm64 Port)

### Port Foundation & Runtime (M1–M5)
* **Host ABI & lifter integration**: Integrated pinned `nxrecomp` with native AArch64 patches (`tools/lifter/patches/0003-native-arm64-build.patch`) and added `xc2/tests/host_abi.cpp` for Linux Arm64 and Apple Silicon.
* **POSIX platform layer (`third_party/fefw-recomp/runtime/platform/posix/`)**: Implemented guest threads, AArch64 context-switching fibers (`fiber_context.S`), 4 KiB-on-16 KiB guest protection tracking, RomFS/save volume hosts, clock/timezone services, `dav1d`/Vorbis movie decoding, SDL3 stereo/6-channel audio, and SDL3 HID controller sampling.
* **Retail 7-module native player (`xc2_boot`) & `xc2-arm64-tools`**: Built CMake targets `xc2/recomp` and `tools/shader`, packaging `.NET 10` `spirv_harness` alongside POSIX runtime sources and `tools/setup/xc2_setup.py --install-arm64` / `tools/run/play-arm64.py` (`xc2-play`).
* **Vulkan 1.3 & MoltenVK replay**: Built Vulkan clear/present passes, ASTC → BC7 transcoding via `astcenc` + C++ `bc7e`, and coherent mapped Vulkan shadow-buffer fallback (`VK_EXT_external_memory_host`-free path) plus single-shot unsupported feature diagnostics in `nvn_replay.cpp`.

### Retail Boot Blockers & Performance Hardening
* **Darwin VA layout (Option 1)**: Reserved `[0x7000000000, 0x8000000000)` via Mach-O `__NXRT_GUEST` with a configure-time `try_run` probe that falls back cleanly to runtime `vm_allocate` on older Xcode toolchains, and exposed usable alias spans through `nxrt::mem::alias_size()`.
* **Physical memory SVCs & startup parity**: Added POSIX `svcMapPhysicalMemory (0x2C)` and `svcUnmapPhysicalMemory (0x2D)`, enabled `pl`/`misc`/`network`/`logfault` services, loaded `nxrt.ini` ahead of `mem::init()`, and defaulted `[nvn] gob_switch1 = 1`.
* **POSIX `write_watch` & anonymous heap**: Replaced per-page heap snapshot maps with sparse 64-page 128-bit digest chunks and batched page scans; replaced `std::tmpfile()` backing with `mach_vm_remap` (macOS) and `memfd_create` (Linux), selectable via `[memory] heap_section`.
* **CI stabilization**: Fixed 39-bit HIPC guest buffer allocations across all POSIX service tests, relaxed Darwin post-shutdown fallback test assertions when `__NXRT_GUEST` is absent, and added bounded `apt-get` mirror retries on Linux Arm64 CI jobs.

### PR #1 (`f8c699a`, including `7ad2206`) — Retail 3.0.1 Arm64 Bring-Up, Audio & Play Mode
* **Retail 3.0.1 VAMM clamping & audio services**: Fixed Option 1 `VammManager` region clamping (`xc2/src/xc2_sdk_boot.h`), enabled POSIX Horizon audio services (`aud:u`, `audren:u`, `audout:u`, `audin:u`) with Apple QoS `ThreadBoost.h` support and `x2_audio301.cpp`, and fixed headless `SIGINT` / idle gamepad defaults.
* **Play overlay, input & display hooks**: Wired the 7-module boot path, F1 Dear ImGui overlay, `controls.ini` keyboard/mouse bridge (`xc2/src/xc2_play_posix.h`), adaptive 16:10 / ultrawide Hor+ hooks (`xc2/src/xc2_hooks_301.h`), and movie EOS fixes.

### PR #2 (`3dfaee7`) — Scripted Input, Window Signals, Streaming NUP & UMA Defaults
* **POSIX scripted input & timed actions (`b921ec7`)**: Ported `XC2_PRESS`, `XC2_NO_INPUT=1`, synthetic `F1` ImGui toggle, and `QUIT` timed shutdown to POSIX (`xc2/src/xc2_press_posix.h`, `xc2/src/xc2_play_posix.h`).
* **Window quit signals & Retina HiDPI sizing (`8c8ac4e`)**: Added POSIX windowed `SIGINT`/`SIGTERM` graceful exit (`WindowSignalHandler`) and automatic physical-pixel drawable sizing in `xc2/src/xc2_boot_posix.cpp`.
* **Streaming `.nup` extraction (`d89a891`)**: Upgraded `tools/analysis/nup_extract.py` to stream `compression.zstd` (Python 3.14+) / `zstandard` with extent/SHA-256 verification and atomic replacement.
* **UMA `pool_mirror` cap & auto `res_class` (`2102dfc`)**: Enabled conservative automatic `pool_mirror` cap (`min(4096 MiB, vram / 8)`) on 16+ GiB unified-memory integrated GPUs (`nvn_mirror_cap.h`), and auto-matched XC2 docked `res_class` (`3` <= 1080p, `2` <= 1440p) + `native_res=2` (`xc2/src/xc2_hooks_301.h`).

### PR #3 (`be759c5` / `0b3bd66`) — XXH3-128 Write-Watch, Apple GPU Batching & MoltenVK Validation
* **XXH3-128 `write_watch` & bind reuse**: Replaced MurmurHash3 in `third_party/fefw-recomp/runtime/platform/posix/write_watch.cpp` with pinned **XXH3-128** (`xxhash` in `tools/setup/deps.lock.json`), reads registered guest memory under the mapping lock (with kernel-checked reads for external mappings), and reuses sparse page-valid bits per submission across repeated binds (reducing `write_watch` CPU samples on `nvn-render` from `83.62%` to `7.88%` and bind path from `50.88%` to `0.33%`).
* **Apple GPU frame batching & TBDR optimizations**: Enabled automatic frame-level `[nvn] submit_batch = frame` on Apple GPUs (`nvn_gpu.cpp`) with early flush on fence waits, readbacks, and submission pressure; folded eligible full clears into attachment `loadOp`, omitted read-only depth/stencil writebacks (`STORE_OP_NONE`), and skipped unneeded attachments on compatible rasterizer-discard passes (`nvn_replay.cpp`).
* **Vulkan / MoltenVK portability & validation fixes**: Enabled supported `VK_KHR_portability_subset` features (`vk_device.cpp`), aligned RO compute storage bindings, preserved raw register bits for unsigned fragment outputs on mixed render targets (`nvn_pipeline.cpp`, `nvn_spirv_patch.*`), and linked vertex/tessellation stages directly to the fragment shader when interfaces match — reducing retail validation log errors from 60 Vulkan errors + 6 Metal pipeline compile errors to **0** (skipping 2 incompatible prewarm pipelines).
