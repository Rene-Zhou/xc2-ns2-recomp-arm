# Arm64 Port Guide (Apple Silicon & Linux Arm64)

Both targets run natively without emulation, using the same **Xenoblade Chronicles 2 – Nintendo Switch 2 Edition** (retail **3.0.1**) profile to lift all seven NSO modules to C++ (`linux-arm64` ELF and Apple Silicon `macos-arm64` Mach-O). This fork (`Rene-Zhou/xc2-ns2-recomp-arm`, branch `main`) branched from [`weile10000/xc2-ns2-recomp`](https://github.com/weile10000/xc2-ns2-recomp) at `b8d3c1e`.

## Current Progress

| Milestone | Verified Results | Pending Acceptance |
|---|---|---|
| **1 · Minimal lift loop** | Synthetic AArch64 integer, float, NEON vector, and 128-bit exclusive operations lifted, compiled, and executed in CI on both `linux-arm64` and `macos-arm64` | — |
| **2 · Headless POSIX runtime** | Loads ELF/NSO from read-only filesystem volumes, executes in guest threads/fibers with isolated TLS, performs alias read/write, 4 KiB-on-16 KiB permission changes, unmap, and clean exit; sync, IPC, volume, `svcMapPhysicalMemory`/`UnmapPhysicalMemory`, and `write_watch` tests pass (**34/34** media-only headless CTest). Verified on Apple M5 retail 3.0.1 through opening cutscene (`0` live-pool escapes); Odin 3 used the full 128 GiB guest alias window | — |
| **3 · Retail 7-module boot chain** | Seven-module ABI/relocation registration, synthetic `rtld` → `main` jump via system tick hooks, retail SDK boot parameter, arena sizing, thread priority & affinity, and RomFS/save commit recovery pass. Earlier retail builds booted on Apple M5 and Odin 3. Apple M5 reached [in-engine dialogue after the Torna opening](COMPATIBILITY.md#torna-opening-on-m5) with the revised arena limits | Torna New Game on Linux Arm64 |
| **4 · Graphics, audio & input** | NVN → Vulkan 1.3 / MoltenVK replay with coherent shadow-buffer fallback; [graphics test results for MoltenVK, Turnip and lavapipe](COMPATIBILITY.md#platform--driver-matrix). Apple M5 retail 3.0.1 title cloud sea (**60.09 FPS**) & opening cutscene (**57.74 FPS**), `controls.ini`, F1 ImGui overlay, `XC2_PRESS`, and `0` audio underruns verified | Later areas, boss encounters, and sustained 60 FPS at 1080p |
| **5 · Arm64 toolkit & packaging** | Standalone `xc2-arm64-tools` tarballs, clean-dir seven-module install (`xc2_setup.py --install-arm64`), archive shader translation (`spirv_harness`), runtime prefill entrypoint, and append-only SPIR-V cache reuse pass CI. Full **12,137**-shader prefill and second launch verified on Apple M5 retail 3.0.1; Odin 3 loaded the verified cache and retail dump | — |

Download `xc2-arm64-tools-linux-arm64` or `xc2-arm64-tools-macos-arm64` from the Artifacts section of a passing [branch CI run](https://github.com/Rene-Zhou/xc2-ns2-recomp-arm/actions/workflows/ci.yml?query=branch%3Amain). Every archive ships with a `.sha256` checksum. Retail verification on Apple M5 and AYN Odin 3 reaches King Crustip and Goldmouth Return Port. The Odin 3 ran at 1080p and handheld 720p under Gamescope Wayland using Mesa Turnip 26.2.8, the spatial upscale bypass, and staged submissions with submit-time input capture. On the Adreno 830, compact RG sampling and cube-array mip grouping reduced the title GPU submission from 24.04 to 23.62 ms. [Hardware measurements](COMPATIBILITY.md#retail-performance-on-ayn-odin-3)

---

## Apple Silicon Virtual Address Space Decision

Horizon HIPC buffer descriptors can only encode **39-bit guest addresses** (`< 0x8000000000`). The seven lifted modules (`main` at `0x7100000000` through `rtld` at `0x7700000000`), primary heap (`0x7800000000`), guest stacks (`0x7C00000000`), and kernel region (`0x7E00000000`) all reside in `[0x7000000000, 0x8000000000)`.

On tested Apple Silicon macOS hosts, `libmalloc` allocates regions inside that high 39-bit range by default and can preempt fixed guest addresses. Earlier in process startup, XNU permanently reserves the 1 GiB commpage region `[0x0fc0000000, 0x1000000000)` and the 384 GiB Apple GPU carve-out `[0x1000000000, 0x7000000000)`. The largest contiguous free region below commpage typically measures **49–57 GiB**. Meanwhile, retail 3.0.1's `VammManager` runs initialization twice (`nninitStartup` and `nnMain`), each requesting `0xF00000000` (**60 GiB**) inside the alias window — already exceeding the low-address free space on a single call, and shifting the identity map above `0x8000000000` would truncate HIPC buffer pointers.

**Current choice: Option 1.** The Darwin linker places a 64 GiB Mach-O `__NXRT_GUEST` zero-fill segment at `0x7000000000`. Even with ASLR slide applied, the segment covers `[0x7100000000, 0x8000000000)` so `libmalloc` cannot claim guest addresses first. (At CMake configure time, a `try_run` probe selects compatible linker flags such as `-no_huge` + `-segprot` and falls back cleanly to runtime `vm_allocate` when an older host linker/kernel rejects large `__NXRT_GUEST` segments.) The POSIX memory layer tracks allocations within the segment by runtime load address, restoring anonymous `PROT_NONE` pages on unmap. For the alias region, the runtime prefers the full 128 GiB window (`[0x2000000000, 0x4000000000)`) and, when blocked by XNU's GPU carve-out, selects the largest contiguous span below commpage while preserving headroom for host allocations. `nxrt::mem::alias_size()` reports the usable window; oversized physical or alias mapping requests fail explicitly with a diagnostic.

**Virtual arena sizing.** With `XC2_301_VAMM=1`, [the boot hooks](../xc2/src/xc2_sdk_boot.h) limit each 60 GiB request on a reduced window to one third of `alias_size()`, rounded down to 2 MiB. The remaining third accommodates the SDK's 1,022 MiB metadata region, 4 KiB guards, alignment gaps and smaller reservations, including the 64 MiB reserve. Automatic sizing leaves other requests and the full 128 GiB window used on Linux Arm64 unchanged. [Explicit overrides](ENVIRONMENT.md) still take precedence. The physical memory budget and SDK containment checks are unchanged.

Both startup paths enter `main+0xb78f80`. The entry hook adjusts `x1` before the initializer saves the span, passes it to the SDK and records it at `arena+0x20` on success. The `sdk+0x16dcc0` hook initializes the manager as needed and applies the same policy to `x2`. Re-lift `main` with the updated [site list](../xc2/sites/sites-main.txt) when rebuilding an existing installation.

**Regression coverage.** On Apple M5 the earlier SDK-only cap allowed boot but left the arena limit at 60 GiB. During Torna New Game a 640 MiB pool advanced the virtual cursor by 1 GiB. After reuse of an earlier block, a fresh 256 KiB block needed 14,507.5 MiB of span, exceeding the 14,412 MiB reservation by 95.5 MiB. [`retail_sdk_boot`](../xc2/tests/lift/retail_sdk_boot.cpp) models that transition and placement in 49 GiB, measured, 57 GiB and full windows. It checks argument agreement and models SDK acceptance at the exact end and rejection one byte beyond.

**Retail check on Apple M5.** An instrumented 3.0.1 Release build with a fresh main lift and automatic sizing reserved 19,222 MiB per arena in this launch. Both retained limits matched their SDK registrations. The 64 MiB reserve and physical memory probe limit were unchanged. After confirming Normal difficulty in Torna, the same 256 KiB block mapped successfully at the previously rejected offset. Initialization used the returned address and playback reached the opening movie. The available alias window varies between launches.

Apple Silicon synthetic tests have verified physical mappings inside the reported window, rejection of out-of-window 60 GiB requests, protection of guest stack addresses across repeated `shutdown()`/`init()` cycles, 10 consecutive ASLR stress launches across 19 fixed-address tests, and 5 consecutive 7-module launches reaching `main` and returning `23`.

---

## Arm64 Native Recompilation Architecture (Plan B)

Profiling retail 3.0.1 beyond title/opening cutscenes (e.g. Goldmouth Return Port with ~20,000+ NVN records/frame) showed that portable cross-ISA C++ code generation in `nxrecomp` expanded guest AArch64 `.text` by **4.98x** overall (**32.3x** in NEON-heavy functions) and spent **6.6–13.5 ms/frame** in command-recording intervals on the presenting guest thread.

Rather than discarding the verified `void(Ctx*)` hook, cooperative fiber, and DWARF-CFI `nx_catch_call` exception ABI (or hitting AArch64 `ADRP` ±4 GiB cross-segment limits in raw binary rewriting), **Plan B** upgrades `nxrecomp` and `nxrt` into an Arm64-aware AOT C++ pipeline shared identically across **Apple Silicon (`macos-arm64`)** and **Linux Arm64 (`linux-arm64`)**:

| Track | Scope | Target Bottleneck Addressed |
|---|---|---|
| **B1 · Native AArch64 NEON & FP (`0004`)** | `<arm_neon.h>` vector & lane-broadcast fast paths in `neon.h` / `fpexact.h` / `cxx_fp.h` / `cxx_neon*.h`; hardware `FRECPE`, `FRSQRTE`, `FRECPS`, `FRSQRTS`, `FMAX`/`FMIN`/`FMAXNM`/`FMINNM`, `FCVT`, `RBIT`, `CRC32` under `#ifdef __aarch64__` | Reduced a sampled SIMD-heavy retail function from 4,814 to 411 host instructions |
| **B2 · Register Localization & Dead-Flag Elimination (`0005`)** | Unaddressed local SSA variables for `x[0..31]` (including guest `SP`) inside lifted functions with exact sync at calls, hooks (`entryhook`/`midhook`/`inline`), landing pads (`rp`), and returns; CFG flag-liveness elimination for dead `NZCV` writes | Removes repeated guest stack-pointer loads across consecutive stores and reduces a synthetic compare-and-branch sequence to two host instructions |
| **B3 · Multi-Range Inline Indirect Dispatch & Sharding** | Inline `HLE` (`0x7400000000` / `mem::kHleBase`) and module-local `sdk` (`0x7500000000`) + `main` (`0x7100000000`) flat-table lookups at lifted `BLR` sites in [`flat_dispatch.h`](../third_party/fefw-recomp/runtime/include/nxrt/flat_dispatch.h); bounded shard counts (`XC2_LIFT_MAX_SHARDS`, default `64`) and optional `XC2_LIFT_LTO` ThinLTO in [`xc2/recomp/`](../xc2/recomp/CMakeLists.txt) | Gives every NVN HLE and SDK indirect call site an independent host BTB entry and reduces I-cache fragmentation across 1,000+ shards |
| **T · Arm64 ISA & Codegen Verification Suite** | Expanded [`host_abi.cpp`](../xc2/tests/host_abi.cpp) (2.65M+ checks) and lifted AArch64 assembly hardware-oracle CTest ([`plan_b_isa.S`](../xc2/tests/lift/plan_b_isa.S), 126k+ byte-for-byte checks) covering NaN/denormal NEON edge cases, all 14 `NZCV` condition codes + live carry chains, stack-aliasing stores, hooks, and multi-range `BLR` targets | Checks the covered instruction and dispatch cases on `macos-arm64` and `linux-arm64` |

Patches `0003` and above in [`tools/lifter/patches/`](../tools/lifter/patches) are applied idempotently during configure by [`tools/lifter/apply_patches.cmake`](../tools/lifter/apply_patches.cmake).

---

## Reproducible Local Checks

### 1. Lift and run the full CTest suite

From the repository root (requires CMake 3.25+, C++20 compiler, Python 3.12+, `patch`, Make/Ninja). The first configure downloads pinned `nxrecomp` from `tools/setup/deps.lock.json` and verifies SHA-256; all build outputs stay inside a temporary directory. Zig only compiles the synthetic AArch64 ELF test fixture on both macOS and Linux.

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

* Audio (`-DNXRT_BUILD_AUDIO=ON`): builds pinned SDL3 and tests stereo and 6-channel PCM output (add `-DSDL_UNIX_CONSOLE_BUILD=ON` on headless Linux CI).
* Media (`-DNXRT_BUILD_MEDIA=ON`): requires `dav1d`, `vorbis`, `ogg`, and `pkg-config` (`brew install pkgconf dav1d libvorbis libogg` on macOS; `apt-get install pkg-config libdav1d-dev libvorbis-dev libogg-dev` on Ubuntu/Debian).
* Input (`-DNXRT_BUILD_INPUT=ON`): tests SDL3 controller connection, buttons, sticks, and disconnect cleanup.
* Graphics (`-DNXRT_BUILD_GRAPHICS=ON`): builds the Vulkan 1.3 device layer, NVN mask-clear/present/scene passes, and pixel readback tests (needs Vulkan 1.3 + Khronos validation layer).

See [AArch64 test fixture](../xc2/tests/lift/guest.S) and [host test driver](../xc2/tests/lift/host.cpp).

### 2. Build the seven-module executable locally

Set `XC2_EXEFS` to the absolute path of your extracted 3.0.1 ExeFS and `XC2_INSTALL` to an empty installation directory. Using the same Python virtualenv:

```bash
repo=$(git rev-parse --show-toplevel)
out=$(mktemp -d)
cmake -S "$repo/xc2/recomp" -B "$out" -DXC2_EXEFS="$XC2_EXEFS"
python -m pip install -r "$out/_deps/xc2_nxrecomp-src/recomp/requirements.txt"
cmake --build "$out" --target xc2_boot --parallel
cmake --install "$out" --prefix "$XC2_INSTALL"
```

Run `"$XC2_INSTALL/xc2_boot" --exefs "$XC2_EXEFS" --romfs "$XC2_ROMFS" --log "$XC2_INSTALL/boot.log"` to inspect module registration, relocation, and `rtld` execution (`--gfx headless` is default; pass `--gfx window` to open an SDL Vulkan swapchain). Use `--target xc2_modules` to compile only the static libraries.

### 3. Install from the Arm64 CI toolkit archive

Download `xc2-arm64-tools-linux-arm64` or `xc2-arm64-tools-macos-arm64` from [branch CI](https://github.com/Rene-Zhou/xc2-ns2-recomp-arm/actions/workflows/ci.yml?query=branch%3Amain), verify its checksum, and unpack:

```bash
shasum -a 256 -c xc2-arm64-tools-*.tar.gz.sha256
kit=$(mktemp -d)
tar -xzf xc2-arm64-tools-*.tar.gz --strip-components=1 -C "$kit"
```

#### Host packages

* **Linux (Ubuntu/Debian)**:
  ```bash
  sudo apt-get install -y pkg-config libdav1d-dev libvorbis-dev libogg-dev \
      libvulkan1 mesa-vulkan-drivers \
      libx11-dev libxext-dev libxrandr-dev libxinerama-dev libxcursor-dev libxi-dev libxss-dev libxtst-dev
  ```
  *(Or install Wayland dev packages if building with Wayland; pass `-DSDL_UNIX_CONSOLE_BUILD=ON` or `-DNXRT_BUILD_GRAPHICS=OFF` for headless-only builds.)*
* **macOS (Apple Silicon)**:
  ```bash
  brew install molten-vk vulkan-loader vulkan-validationlayers pkgconf dav1d libvorbis libogg
  export VK_DRIVER_FILES="$(brew list molten-vk | awk '/MoltenVK_icd.json$/ {print; exit}')"
  export DYLD_FALLBACK_LIBRARY_PATH="$(brew --prefix molten-vk)/lib:$(brew --prefix vulkan-loader)/lib:$(brew --prefix)/lib:/usr/local/lib:/usr/lib"
  ```

#### Setup and shader cache preparation

```bash
python3 "$kit/tools/setup/xc2_setup.py" --install-arm64 \
    --install "$XC2_INSTALL" \
    --exefs "$XC2_EXEFS" \
    --romfs "$XC2_ROMFS"
```

The installer links your dump paths, creates a local Python environment for `nxrecomp`, builds `xc2_boot`, extracts & translates archive shaders from `romfs/bf2.ard`, and starts runtime shader prefill (`setup/status.json` tracks progress). See [tools/setup/README.md](../tools/setup/README.md) for packaging details.

The shader cache is **append-only**: a complete retail 3.0.1 install reaches **12,137** SPIR-V shaders (**12,132** from `bf2.ard` + `ndsr.pck` archive blocks, plus **5** runtime-generated shaders captured via `NXRT_NVN_DUMP_MISSING`). Updating an existing installation preserves previously captured shaders when rebuilding `spirv.preload.pack` (and ignores failed partial re-packs).

Launch the player (`--gfx window` by default, or pass `--gfx headless`):

```bash
"$XC2_INSTALL/xc2-play"
```

### 4. Standalone Host ABI Check

```bash
repo=$(git rev-parse --show-toplevel)
out=$(mktemp -d)
libs=()
if [[ $(uname -s) == Linux ]]; then libs+=(-latomic); fi
clang++ -std=c++20 -I"$repo/third_party/fefw-recomp/recomp/include" \
    "$repo/xc2/tests/host_abi.cpp" "$repo/xc2/src/rt_stub.cpp" \
    "${libs[@]}" -o "$out/xc2-host-abi" && "$out/xc2-host-abi"
```

Exit code `0` confirms vector layouts and 128-bit atomic operations match the lifted code ABI on the current host.
