# Architecture

How a retail Nintendo Switch 2 Edition build of *Xenoblade Chronicles 2* (3.0.1) runs natively on **Apple Silicon (`macos-arm64`)** and **Linux Arm64 (`linux-arm64`)**.

```
ExeFS (NSO modules) ──nxrecomp lift──▶ C++ ──Clang / GCC──▶ 7 module libs ──┐
                                                                             ├──▶ xc2_boot
POSIX / Arm64 Runtime (fefw-recomp: kernel, services, NVN/NVN2 → Vulkan) ────┘
        │
        ├──▶ Vulkan 1.3 / MoltenVK Replay ──▶ Coherent Shadow Staging Fallback (when host import unavailable)
        └──▶ Offline Shader Cache (spirv_harness + append-only .spv / spirv.preload.pack)
```

## 1. Static Recompilation (`nxrecomp`)

The seven retail NSO modules are translated ahead of time to C++ by [nxrecomp](https://github.com/drakolordx7/nxrecomp) with Arm64 patches (`tools/lifter/patches/0003-native-arm64-build.patch`). The 3.0.1 ExeFS lifts with zero untranslated instructions (older development build numbers are documented in [LIFT-REPORT.md](reports/LIFT-REPORT.md)):

| Module | Functions | Instructions | Untranslated |
|---|---:|---:|---:|
| `main` | 48,965 | 3,031,179 | 0 |
| `sdk` | 45,922 | 2,148,015 | 0 |
| `subsdk0` | 2,033 | 97,245 | 0 |
| `subsdk1` | 2,154 | — | 0 |
| `subsdk2` | 9,970 | — | 0 |
| `subsdk3` | 1,533 | — | 0 |
| `rtld` | 46 | 2,408 | 0 |

Game-specific hook addresses (`xc2/sites/`), POSIX startup/HLE glue ([`xc2/src/xc2_boot_posix.cpp`](../xc2/src/xc2_boot_posix.cpp), `xc2/src/xc2_sdk_boot.h`), Opus/audio shims, and CMake build rules ([`xc2/recomp/`](../xc2/recomp/CMakeLists.txt)) link these static libraries into the native `xc2_boot` binary.

## 2. POSIX & Arm64 Runtime (`third_party/fefw-recomp/`)

`third_party/fefw-recomp` (self-contained vendored fork; see [MODIFICATIONS.md](../third_party/fefw-recomp/MODIFICATIONS.md) and [UPSTREAM.md](../third_party/fefw-recomp/UPSTREAM.md)) provides the Switch OS and graphics layers through `runtime/platform/posix/`:

* **Memory & Virtual Address Space**:
  * Guest addresses stay within the 39-bit Horizon range (`< 0x8000000000`) because HIPC A/B/W/X buffer descriptors encode 39-bit pointers.
  * Anonymous shared heaps avoid backing files on disk (`mach_vm_remap(copy = FALSE)` on macOS, `memfd_create` on Linux; `[memory] heap_section = 0` selects private anonymous memory).
  * 4 KiB guest page permissions are tracked independently of Apple Silicon's 16 KiB host page granule (`svcMapPhysicalMemory`/`UnmapPhysicalMemory` and NSO RELRO support).
  * On Apple Silicon, Option 1 reserves `[0x7000000000, 0x8000000000)` via a Mach-O `__NXRT_GUEST` zero-fill segment (with configure-time `try_run` fallback to runtime `vm_allocate`) and reports the usable alias window via `nxrt::mem::alias_size()` ([ARM64.md](ARM64.md)).
* **Execution & OS Services**: POSIX `pthreads`, native AArch64 register-preserving fiber switching (`fiber_context.S`), Horizon kernel sync/arbitration, IPC (`fsp-srv` RomFS + atomic saves, `am`/`vi`, `hid` shared memory, `time`/`timezone`, `pl`, `misc`/`aoc:u`, `network`, `logfault`).
* **Media & Audio**: `dav1d` AV1 + `libvorbis`/`libogg` audio decoding for cutscenes ([MEDIA.md](MEDIA.md)) and software Opus + `nn::audio` over SDL3 stereo/6-channel streams.
* **NVN / NVN2 → Vulkan 1.3 / MoltenVK Replay**:
  * The POSIX write watch hashes 4 KiB pages with XXH3-128 in sparse 64-page chunks. Mirror capture polls at replay start. Binds reuse captured pages until the next poll, explicit invalidation or unmap.
  * Pools use coherent mapped Vulkan shadow buffers when the driver cannot import guest memory with `VK_EXT_external_memory_host`.
  * ASTC textures pass through natively where supported or transcode via NEON `astcenc` + C++ `bc7e`.
  * Apple GPUs batch recorded command buffers into the present submission. A fence wait or synchronous readback flushes pending work earlier.

## 3. Shader Pipeline

Two shader families feed one offline cache:

* **Maxwell** (`.wishp`, control block stride `0x848`) — translated from SASS to SPIR-V by Ryujinx's shader translator.
* **Ampere / NVN2** (control block stride `0xd8`) — translated by the bundled `.NET 10` Ampere front end + Ryujinx backend (`spirv_harness`).

Translation runs offline into an append-only cache (`shader_cache/spirv`: **12,132** from `bf2.ard` + `ndsr.pck`, plus **5** runtime-only shaders collected via `NXRT_NVN_DUMP_MISSING`, totaling **12,137**; see [BUILD.md](BUILD.md)). Drivers only compile Vulkan/Metal pipelines on first encounter at run time.

## 4. Repository Layout

| Path | Contents |
|---|---|
| `xc2/` | Game-specific hooks (`sites/`), POSIX boot & shims (`src/`), 7-module CMake (`recomp/`), CTest verification suite (`tests/`) |
| `third_party/fefw-recomp/` | Vendored Switch OS & NVN → Vulkan runtime (GPL-3.0; `MODIFICATIONS.md`) |
| `tools/` | Arm64 setup (`setup/`), shader packager & cache builders (`shader/`), `nxrecomp` patches (`lifter/`), analysis/mod tools (`analysis/`, `mods/`), repo CI checks (`ci/`) |
| `config/` | Machine-readable runtime config schema (`keys.tsv`) and `nxrt.ini.in` |
| `docs/` | Guides (`ARM64.md`, `QUICKSTART.md`, `BUILD.md`, `COMPATIBILITY.md`, `ENVIRONMENT.md`, `TROUBLESHOOTING.md`, etc.) and [reports](reports/NVN-SERVICE-REPORT.md) |
