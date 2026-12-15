# Troubleshooting (Arm64)

Symptom-first guide for **Apple Silicon (`macos-arm64`)** and **Linux Arm64 (`linux-arm64`)**. For build/CMake setup errors, check [QUICKSTART.md](QUICKSTART.md#common-failures) first.

---

## Read the Log First

Run with `--log /path/to/player.log` (automatically written to `logs/player.log` by `xc2-play`). Check the first ~25 lines:

```text
runtime: nxrt starting (...)
gfx: features: geometry ... float64 ... hostMemImport ... pushDesc ... uboRobustness ...
gfx: swapchain WxH, ... images, format ..., present mode ...
nvn: gpu: ... shader cache ...
```

Enable these switches in `nxrt.ini` or environment variables before reproducing graphics bugs:

```ini
[gfx] validation = 1     ; print Vulkan / MoltenVK validation VUIDs
[gfx] log_fps = 1        ; per-second frame times and present pass GPU time
```

---

## MoltenVK & Vulkan Startup Failures

| Symptom | Cause & Fix |
|---|---|
| `Cannot create a Vulkan device` / loader finds no ICD on macOS | Export `VK_DRIVER_FILES` pointing to Homebrew's `MoltenVK_icd.json` and `DYLD_FALLBACK_LIBRARY_PATH` pointing to `molten-vk/lib` + `vulkan-loader/lib` ([ENVIRONMENT.md](ENVIRONMENT.md)) |
| `[gfx] validation = 1` reports missing validation layer | Export `VK_LAYER_PATH=$(brew --prefix vulkan-validationlayers)/share/vulkan/explicit_layer.d` and prepend its `lib` dir to `DYLD_FALLBACK_LIBRARY_PATH` (or install Khronos validation layer matching your Linux Mesa/driver ABI) |
| Unsupported feature warnings (`logicOp`, `geometryShader`, `transformFeedback`) in log on macOS | Expected single-shot diagnostics on Metal/MoltenVK; for guest geometry pipelines without transform feedback, replay links the preceding vertex/tessellation stage directly to the fragment shader when their interfaces match (skipping 2 incompatible prewarm pipelines on retail 3.0.1, with `0` validation errors on Apple M5), while scenes relying on integer `logicOp` may differ visually |
| `hostMemImport 0` in `gfx: features:` | Normal on MoltenVK and some Linux drivers; NVN pools automatically use coherent mapped Vulkan shadow buffers (`nvn_gpu_pool.cpp`) |
| `VK_ERROR_DEVICE_LOST` or early hang | Try `[nvn] gpl = 0` first, then `[nvn] async_submit = 0`, and capture validation VUIDs with `[gfx] validation = 1` |

---

## Memory, ASLR & Darwin Virtual Address Issues

| Log / Error | Cause & Fix |
|---|---|
| `nxrt_memory: Darwin __NXRT_GUEST disabled on this toolchain/OS; falling back to runtime vm_allocate` | Seen at CMake configure time on older Xcode linkers (e.g. Xcode 16.4) where linker `__NXRT_GUEST` zero-fill corrupts `__PAGEZERO`; runtime falls back to dynamic `vm_allocate` automatically |
| Startup collision at `[0x7100000000, 0x8000000000)` in fallback mode | `libmalloc` + macOS ASLR occasionally occupies a fixed guest address when `__NXRT_GUEST` is disabled; retry launch or build with newer AppleClang/ld supporting `-no_huge` |
| Oversized alias reservation or Torna New Game allocation failure on macOS | Check that `XC2_301_VAMM=1` is active and `XC2_301_VAMM_REGION_GB` is unset or `auto`. On a reduced window both boot reservations should log `VAMM region clamped` with `(main arena)`. If only `(SDK)` appears, re-lift `main` with the current [hook sites](../xc2/sites/sites-main.txt) and rebuild. See [arena sizing and verification status](ARM64.md#apple-silicon-virtual-address-space-decision). |
| `EFAULT` / failed HIPC descriptor (`A/B/W/X address above 39 bits`) | Host stack/heap pointers above `0x7FFFFFFFFF` cannot cross HIPC A/B/W/X descriptors; buffers passed via Horizon IPC must live inside the 39-bit guest address space |

---

## Shader Cache & Black Screen

* **Black title screen after setup**: An archive-only scan stops at **12,132** (or **12,104** without `ndsr.pck`). Run `xc2_setup.py --prepare-cache` so headless prefill captures the **5** runtime-generated shaders (**12,137** total).
* **Edited or patched `.spv` has no effect**: `spirv.preload.pack` takes precedence over loose `.spv` files. Rebuild or drop `spirv.preload.pack` via `tools/shader/cache/pack.py`.
* **Whole screen renders a single flat colour**: Search the log for `no translated shader` and verify `NXRT_NVN_SHADER_CACHE` points at the populated `spirv` directory.
* **Stencil-plane sampler validation warning (`VUID-vkCmdDrawIndexed-format-07753`)**: Run `tools/shader/patch_ds_samplers.py` against your local log/cache.

---

## Audio, Cutscenes & Setup Lock

* **No audio**: Check `audio:` lines in the log and confirm SDL3 playback is not set to `SDL_AUDIO_DRIVER=dummy` outside headless CI tests.
* **Setup / player refuses to start (`in use by another player or setup process`)**: Wait for the existing `xc2-play` or `xc2_setup.py` instance holding `setup/prepare-cache.lock` to exit cleanly.
* **Cutscene or media build missing**: Confirm `NXRT_BUILD_MEDIA=ON` and `pkg-config` finds `dav1d`, `vorbis`, and `ogg`.

---

## Filing a Bug Report

Include your platform (`macOS` + Apple Silicon chip or Linux distro + GPU driver), git commit SHA or `xc2-arm64-tools` build, `player.log`, and validation output (`[gfx] validation = 1`) in a [GitHub Issue](https://github.com/Rene-Zhou/xc2-ns2-recomp-arm/issues). Never attach game files or lifted code.

## Compare Linux Arm64 frame pacing

The examples use an AYN Odin 3 in the xc2-dev container under Gamescope.
Its nominal 120 Hz mode reported about 118.65 Hz at DRM vblank.
The runner sets `DISPLAY=:0`, `WAYLAND_DISPLAY=gamescope-0`, `XDG_RUNTIME_DIR=/run/user/<uid>`
and `SDL_VIDEO_DRIVER=wayland`. Override these with `--env` on other systems.
Run from the checkout with the game closed. The runner expects a prepared
`~/xc2-dev/install`, a comma-separated `XC2_PRESS` route and pipeline seeds (`keys.bin`, `cache.bin`)
under `~/xc2-dev/build/retail-runs/turnip-cache`. Use `--install`, `--route` and `--pipeline` to change
these paths. Choose a fresh output directory outside the checkout.

```bash
out="$HOME/xc2-dev/results/compare"
python3 tools/bench/run.py --a old --a-bin "$HOME/xc2-dev/old/xc2_boot" \
  --b new --b-bin "$HOME/xc2-dev/build/recomp/xc2_boot" --runs 3 --sample \
  --route "$HOME/xc2-dev/build/retail-runs/route-225.txt" --seconds 225 --timeout 240 --out "$out"
python3 tools/bench/analyze.py "$out" --refresh 118.7 --target 60 \
  --window whole --window title:12:26 --window flyover:66:96 --window Goldmouth:212:222
```

The runner reverses each successive pair (AB, BA, AB for three runs per arm) and records the order
in `experiment.json`. It releases the install lock during cooldowns and reports waits every five seconds. Omit both binary flags to compare the installed
binary with different settings. Repeat `--env KEY=VALUE` for shared settings or use `--a-env` and
`--b-env` for individual overrides. The default timeout is 120 seconds with scripted quit at 115.
The default cooldown between runs is 25 seconds. Each run copies saves and caches privately. Use `--mesa DIR` to seed each Mesa cache from the same
`mesa_shader_cache` directory. Keep the output private.

New captures store absolute Linux `CLOCK_MONOTONIC` seconds in `samples.csv`. The runner estimates
the logger origin from the midpoint of the interval in which `boot.log` appeared, polling every 1 ms.
`result.json` records the estimate (`mono_log_origin`) and actual interval width (`log_poll_span_s`).
The analyzer places the first present return at the frame CSV log marker and subtracts the first
`end_ms` to recover frame zero. Allow half the polling interval plus the unmeasured delays from
logger initialization to file creation and from first present return to the marker.

For existing Batch 5 directories, replace the experiment argument with
`--arm old DIR1 DIR2 --arm new DIR3 DIR4 --out "$out"`. The analyzer reads the frame CSV time
origin from each boot log and uses the earlier DRM samples in `render-hw.jsonl` when available.
Legacy captures without a log anchor retain launch-relative samples. Their unknown startup offset
can shift GPU and sensor data across window boundaries. Prefer windows of at least 10 seconds.

Read `summary.md` or `summary.csv` for median and range of run FPS and pooled present-return intervals
(nearest-rank percentiles). A hit is within half a refresh period of the target interval. A stutter
exceeds the target interval by more than `--extra` refresh periods (default one). For native 30 FPS
use `--target 30` and pass the measured display rate separately with `--refresh`. These intervals
measure present returns. They cannot identify which frames reached the display.
DRM engine and soak draw deltas estimate GPU time and
draws per frame over their respective samples inside each window. Blank cells indicate missing data.
With `--sample`, `samples.csv` includes one-second devfreq and thermal readings. The correlations
tables pair each ending reading with GPU ms/frame over the preceding sample interval (Pearson r).
