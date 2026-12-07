# Environment and Toolchain (Arm64)

Everything needed to lift, compile, package, and diagnose *Xenoblade Chronicles 2 – Nintendo Switch 2 Edition* (3.0.1) on **Apple Silicon (`macos-arm64`)** and **Linux Arm64 (`linux-arm64`)**.

---

## 1. Host Toolchains

### Apple Silicon (`macos-arm64`)

* **Xcode Command Line Tools / AppleClang** (`clang++` with C++20 support)
* **CMake** (>= 3.25) and **Ninja** / GNU Make
* **Python** (>= 3.12)
* **Homebrew packages**:
  ```bash
  brew install molten-vk vulkan-loader vulkan-validationlayers pkgconf dav1d libvorbis libogg
  ```
* **.NET 10 SDK** *(only required when building `tools/shader` / `spirv_harness` from source)*

Export Vulkan / MoltenVK environment variables in shells running `xc2_boot`, `xc2-play`, or `ctest`:

```bash
export VK_DRIVER_FILES="$(brew list molten-vk | awk '/MoltenVK_icd.json$/ {print; exit}')"
export DYLD_FALLBACK_LIBRARY_PATH="$(brew --prefix molten-vk)/lib:$(brew --prefix vulkan-loader)/lib:$(brew --prefix)/lib:/usr/local/lib:/usr/lib"

# Add Khronos validation layer when debugging graphics or running Vulkan CTest:
export VK_LAYER_PATH="$(brew --prefix vulkan-validationlayers)/share/vulkan/explicit_layer.d"
export VK_LOADER_DEBUG=error,warn
```

### Linux Arm64 (`linux-arm64`)

* **Clang** (`clang++` tested in CI) or **GCC** (`g++`) with C++20 support + `libatomic`
* **CMake** (>= 3.25), **Ninja** / Make, `patch`, `python3` (>= 3.12)
* **Ubuntu / Debian packages**:
  ```bash
  sudo apt-get install -y pkg-config libdav1d-dev libvorbis-dev libogg-dev \
      libvulkan1 mesa-vulkan-drivers \
      libx11-dev libxext-dev libxrandr-dev libxinerama-dev libxcursor-dev libxi-dev libxss-dev libxtst-dev
  ```
  *(On headless CI without X11/Wayland, configure with `-DSDL_UNIX_CONSOLE_BUILD=ON` or `-DNXRT_BUILD_GRAPHICS=OFF`, and point `VK_DRIVER_FILES` at `/usr/share/vulkan/icd.d/lvp_icd*.json` for `lavapipe` software rendering.)*
* **.NET 10 SDK** *(optional; only to build `tools/shader` from source)*

---

## 2. Python Packages

| Package | Needed by |
|---|---|
| `lz4`, `capstone` | `nxrecomp` NSO/jump-table lifting (`pip install -r _deps/xc2_nxrecomp-src/recomp/requirements.txt`) |
| `ziglang==0.14.1` | Synthetic AArch64 ELF test fixture in `xc2/tests/lift` (`zig cc`) |
| `zstandard` (Python 3.13 and earlier) | Verify or extract compressed `.nup` files with `tools/analysis/nup_extract.py`. Python 3.14+ uses the built-in `compression.zstd`. |
| `torch`, `transformers`, `av` | Optional local ASR subtitle tools (`tools/voice/`; see [VOICE-SUBTITLES.md](VOICE-SUBTITLES.md)) |

---

## 3. Data & Output Layout (Never Committed)

| Path / Variable | Purpose |
|---|---|
| `XC2_EXEFS` / `--exefs` | Extracted 3.0.1 ExeFS directory (`main`, `sdk`, `subsdk0..3`, `rtld`, `main.npdm`) |
| `XC2_ROMFS` / `--romfs` / `NXRT_FS_ROMFS` | Extracted 3.0.1 RomFS (~25.6 GB: `bf2.ard`, `bf2.arh`, `stream/`) |
| `NXRT_AOC_DIR` | Optional add-on content directory |
| `NXRT_NVN_SHADER_CACHE` | Translated `.spv` and `spirv.preload.pack` directory (append-only) |
| `NXRT_FS_SAVE_DIR` | Save directory (defaults to `<install>/save` when launched via `xc2-play`) |
| `NXRT_INI` | Override path to `nxrt.ini` |

Keep all CMake builds, downloads, and temporary test directories **outside the repository checkout** (e.g. `mktemp -d`).

---

## 4. Analysis Tools

| Task | Tool |
|---|---|
| `.nup` list / verify / unpack | `python3 tools/analysis/nup_extract.py --list / --verify / --pkg N --out DIR` |
| Address → symbol | `python3 tools/analysis/symat.py --dump <module>` |
| NSO segment table | `python3 tools/analysis/nso_seg.py <module>` |
| Read `bf2.ard` entries | `python3 tools/analysis/ard_get.py` |
| Inspect replay timing logs | `python3 tools/analysis/replay_stats.py` |
| Session census / trace summaries | `python3 tools/analysis/session_census.py` |

---

## 5. Runtime Switches & Diagnostics

All runtime switches live in `nxrt.ini` next to the player working directory, or as `NXRT_*` environment variables (which take precedence over `nxrt.ini`). See [SETTINGS.md](SETTINGS.md) for the full schema.

| Switch | Effect |
|---|---|
| `[gfx] validation = 1` (`NXRT_GFX_VALIDATION=1`) | Enables Vulkan/MoltenVK validation layers and prints VUIDs. **First step for any rendering issue** |
| `[gfx] log_fps = 1` | Logs per-second mean / 1% low / worst frame times and present pass GPU time |
| `[nvn] replay_stats = 60` | Prints replay phase breakdown every 60 frames |
| `[nvn] gpl = 0` | Disables `VK_EXT_graphics_pipeline_library` (first workaround to try on driver/device-lost faults) |
| `[nvn] async_submit = 0` | Serializes Vulkan submissions to isolate multi-frame sync issues |
| `[memory] heap_section = 0` | Selects private anonymous memory instead of `mach_vm_remap`/`memfd_create` shared heap views |
| `XC2_301_VAMM=1` | Enables the `sdk+0x16dcc0` `VammManager` initializer hook |
| `XC2_301_BOOTPARAM=1` | Writes adopted main-thread handle into the 3.0.1 boot parameter block (`sdk+0x170030`) |
| `NXRT_NVN_DUMP_MISSING=<dir>` | Captures missing runtime-generated shader blocks during prefill |

The top of `player.log` logs Vulkan device capabilities once at startup:

```text
gfx: features: geometry 0 float64 0 ... hostMemImport 0 pushDesc 1 uboRobustness 0
gfx: swapchain 1280x720, 3 images, format 44, color space 0, present mode fifo
```

---

## 6. Pitfalls

1. **Pure-ASCII site tables**: `xc2/sites/*.txt` and `xc2/build/sites-*.txt` must remain pure ASCII; after editing a site table, remove the `.base` stamp in the build directory so `nxrecomp` re-lifts that module.
2. **Stale `spirv.preload.pack`**: `spirv.preload.pack` is read before loose `.spv` files; any shader patch/rebuild must refresh or drop `spirv.preload.pack` via `tools/shader/cache/pack.py`.
3. **Apple Silicon alias window**: Never ignore `alias_size()` diagnostics on macOS — see [ARM64.md](ARM64.md) for Option 1 VA constraints.
4. **Do not break the single-instance lock**: `xc2-play` and `xc2_setup.py` hold `setup/prepare-cache.lock` across the install directory.
