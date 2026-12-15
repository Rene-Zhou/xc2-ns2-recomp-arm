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

The seven retail NSO modules are translated ahead of time to C++ by [nxrecomp](https://github.com/drakolordx7/nxrecomp) with the Arm64 patch series in [`tools/lifter/patches/`](../tools/lifter/patches) applied deterministically via [`tools/lifter/apply_patches.cmake`](../tools/lifter/apply_patches.cmake). The 3.0.1 ExeFS lifts with zero untranslated instructions (older development build numbers are documented in [LIFT-REPORT.md](reports/LIFT-REPORT.md)):

| Module | Functions | Instructions | Untranslated |
|---|---:|---:|---:|
| `main` | 48,965 | 3,031,179 | 0 |
| `sdk` | 45,922 | 2,148,015 | 0 |
| `subsdk0` | 2,033 | 97,245 | 0 |
| `subsdk1` | 2,154 | — | 0 |
| `subsdk2` | 9,970 | — | 0 |
| `subsdk3` | 1,533 | — | 0 |
| `rtld` | 46 | 2,408 | 0 |

### Arm64 Native Codegen Pipeline (Plan B)

Because upstream `nxrecomp` originally targeted cross-ISA AArch64-to-x86-64 translation (scalarized `V128` loops, x86 default-NaN branch guards, per-instruction `c->x[i]` / `c->x[31]` memory traffic, unconditional 4-flag `NZCV` materialization, and `main`-only inline indirect dispatch), unmodified `-O3` builds expanded the seven retail NSO modules by ~`4.98x` overall and up to ~`32x` in NEON-heavy functions. On **Apple Silicon (`macos-arm64`)** and **Linux Arm64 (`linux-arm64`)**, the Arm64 Plan B pipeline adapts the C++ lifter and dispatch layer natively to AArch64 hosts while preserving the `void(Ctx*)` external runtime/hook/exception ABI:

1. **Native AArch64 NEON & Hardware FP Lowering (`0004-arm64-native-simd-fp.patch`)**: Maps `V128` vector arithmetic, fused multiply-add, `FMAX`/`FMIN`/`FMAXNM`/`FMINNM`, reciprocal/rsqrt estimates (`FRECPE`/`FRSQRTE`/`FRECPS`/`FRSQRTS`), FP16 conversions, `RBIT`, and `CRC32` directly to `<arm_neon.h>` and AArch64 hardware intrinsics under `#ifdef __aarch64__`, bypassing x86-specific software NaN branching and lookup tables.
2. **Intra-Function Register Localization & Dead-Flag Elimination (`0005-arm64-reg-local-flags.patch`)**: Caches referenced scalar registers and guest `SP` (`x[0..31]`) in unaddressed C++ SSA local variables across basic blocks—eliminating pointer-aliasing reloads across guest memory stores and synchronizing with `Ctx` only at call, hook, landing-pad, and return boundaries—and fuses dead-flag compare/branch or conditional-select pairs (`CMP`/`SUBS`/`ADDS`/`ANDS` into `B.cond`/`CSEL`) without materializing dead `c->n/z/c/v` fields.
3. **Multi-Range Inline Indirect Dispatch & Bounded Sharding ([`flat_dispatch.h`](../third_party/fefw-recomp/runtime/include/nxrt/flat_dispatch.h), [`Xc2Lifter.cmake`](../xc2/recomp/cmake/Xc2Lifter.cmake))**: Extends lifted `BLR` call sites to inline module-aware flat-table lookups (`main` at `0x7100000000` and `sdk` at `0x7500000000`) plus lock-free HLE fast-table dispatch (`0x7400000000` / `mem::kHleBase`, covering ~20,000+ NVN command calls per frame) so each call site retains an independent host indirect branch predictor entry, paired with bounded translation-unit sharding and optional ThinLTO (`XC2_LIFT_LTO`).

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
  * On devices without `VK_EXT_external_memory_host`, `QueueSubmitCommands` waits for the render thread to capture guest inputs. This includes descriptor-handle words, CPU-converted indices, texture source data and referenced buffer ranges. XC2 can then queue one present ahead. Registering an eligible large pool starts background allocation of up to two blank, coherent chunk buffers for first use. The first bind assigns the allocation to a guest range. An idle pool shadow takes a direct copy. When an earlier submission still uses it, up to three 32 MiB transfer buffers hold immutable versions until their serials retire. A full ring or oversized transfer waits for the prior shadow user.
  * Large staged submissions use up to four command-buffer parts. Up to three early parts start at render-pass boundaries before the final part signals completion. Later parts upload only newly referenced bytes and preserve GPU writes through overlapping chunks. A private timeline tracks those parts. On shadow-only devices an asynchronous submit can release its caller once it has captured the inputs. For a writer, the render thread keeps the submitted bytes in bounded scratch, waits for the GPU fence, publishes changed bytes, then publishes event words and signals the guest timeline. For an unsynchronized guest store to the same byte, the GPU value wins if the GPU changed that byte, while unchanged GPU bytes preserve the guest store. Aliased, oversized or incompletely captured writers use blocking readback. While a writer retires, one following submitter can retain nested command handles, classify query windows, and capture up to 2 MiB of buffer inputs. Inline-only state lists can return after that preparation. Draws and transfers wait for replay to capture remaining inputs. A queued callback or possible heap alias requires a byte comparison at replay before an early copy can be used. Query reports and event words are published after ordinary writer bytes. Diagnostic builds can enable `NXRT_NVN_CAPTURE_COUNTERS` to count staged input preparation, accepted bytes and prefetched chunks. The graphics test build enables these counters.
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
