# Changelog

Arm64 port changelog for `Rene-Zhou/xc2-ns2-recomp-arm` (forked from [`weile10000/xc2-ns2-recomp`](https://github.com/weile10000/xc2-ns2-recomp) at `b8d3c1e`).

## Unreleased — `port/arm64`

### Port Foundation & Runtime (M1–M5)
* **Host ABI & lifter integration**: Integrated pinned `nxrecomp` with native AArch64 patches (`tools/lifter/patches/0003-native-arm64-build.patch`) and added `xc2/tests/host_abi.cpp` for Linux Arm64 and Apple Silicon.
* **POSIX platform layer (`third_party/fefw-recomp/runtime/platform/posix/`)**: Implemented guest threads, AArch64 context-switching fibers (`fiber_context.S`), 4 KiB-on-16 KiB guest protection tracking, RomFS/save volume hosts, clock/timezone services, `dav1d`/Vorbis movie decoding, SDL3 stereo/6-channel audio, and SDL3 HID controller sampling.
* **Retail 7-module native player (`xc2_boot`) & `xc2-arm64-tools`**: Built CMake targets `xc2/recomp` and `tools/shader`, packaging `.NET 10` `spirv_harness` alongside POSIX runtime sources and `tools/setup/xc2_setup.py --install-arm64` / `tools/run/play-arm64.py` (`xc2-play`).
* **Vulkan 1.3 & MoltenVK replay**: Built Vulkan clear/present passes, ASTC → BC7 transcoding via `astcenc` + C++ `bc7e`, and coherent mapped Vulkan shadow-buffer fallback (`VK_EXT_external_memory_host`-free path) plus single-shot unsupported feature diagnostics in `nvn_replay.cpp`.

### Retail Boot Blockers & Performance Hardening
* **Darwin VA layout (Option 1)**: Reserved `[0x7000000000, 0x8000000000)` via Mach-O `__NXRT_GUEST` with a configure-time `try_run` probe that falls back cleanly to runtime `vm_allocate` on older Xcode toolchains, and exposed usable alias spans through `nxrt::mem::alias_size()`.
* **Physical memory SVCs & startup parity**: Added POSIX `svcMapPhysicalMemory (0x2C)` and `svcUnmapPhysicalMemory (0x2D)`, enabled `pl`/`misc`/`network`/`logfault` services, loaded `nxrt.ini` ahead of `mem::init()`, and defaulted `[nvn] gob_switch1 = 1`.
* **POSIX `write_watch` & anonymous heap**: Replaced per-page heap snapshot maps with sparse 64-page 128-bit MurmurHash3 chunks and batched `read_mapped()` scans; replaced `std::tmpfile()` backing with `mach_vm_remap` (macOS) and `memfd_create` (Linux), selectable via `[memory] heap_section`.
* **CI stabilization**: Fixed 39-bit HIPC guest buffer allocations across all POSIX service tests, relaxed Darwin post-shutdown fallback test assertions when `__NXRT_GUEST` is absent, and added bounded `apt-get` mirror retries on Linux Arm64 CI jobs.
