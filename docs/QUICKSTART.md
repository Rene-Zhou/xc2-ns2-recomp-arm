# Quickstart (Arm64)

Run or build *Xenoblade Chronicles 2 – Nintendo Switch 2 Edition* (retail **3.0.1**) natively on **Apple Silicon (`macos-arm64`)** or **Linux Arm64 (`linux-arm64`)**.

If you hit a build or runtime failure, check [Common failures](#common-failures) below and [TROUBLESHOOTING.md](TROUBLESHOOTING.md). For architectural background on Apple Silicon memory constraints and M1–M5 status, see [ARM64.md](ARM64.md).

## Before you start

| Requirement | Notes |
|---|---|
| **Your own retail 3.0.1 dump** (`exefs/` + `romfs/`, or `.nup` unpacked via `tools/analysis/nup_extract.py`) | Zero game code, assets, or keys ship with this repository. Read-only `romfs/` is ~25.6 GB; DLC is optional |
| **Arm64 host OS** | Apple Silicon **macOS** (with MoltenVK) or **Linux Arm64** (Vulkan 1.3 driver / Mesa) |
| **Memory & disk** | 16 GB+ RAM recommended; keep ~60 GB free for `romfs/` plus locally generated C++/objects and shader cache |
| **Toolchain** | `cmake` >= 3.25, C++20 compiler (`clang++` recommended, or `g++`), `python3` >= 3.12, `patch`, `pkg-config`, and Make/Ninja |

---

## Path A: Install from the Arm64 CI Toolkit (Recommended)

The CI artifact (`xc2-arm64-tools-macos-arm64` or `xc2-arm64-tools-linux-arm64`) bundles the prebuilt `.NET 10` `spirv_harness` shader translator, runtime sources, setup script, and cache tools.

### 1. Download and verify the toolkit

Download the matching archive from [branch CI](https://github.com/Rene-Zhou/xc2-ns2-recomp-arm/actions/workflows/ci.yml?query=branch%3Amain), verify its SHA-256 digest, and extract it:

```bash
shasum -a 256 -c xc2-arm64-tools-*.tar.gz.sha256
kit=$(mktemp -d)
tar -xzf xc2-arm64-tools-*.tar.gz --strip-components=1 -C "$kit"
```

### 2. Install host Vulkan and media dependencies

* **macOS (Apple Silicon)**:
  ```bash
  brew install molten-vk vulkan-loader vulkan-validationlayers pkgconf dav1d libvorbis libogg
  export VK_DRIVER_FILES="$(brew list molten-vk | awk '/MoltenVK_icd.json$/ {print; exit}')"
  export DYLD_FALLBACK_LIBRARY_PATH="$(brew --prefix molten-vk)/lib:$(brew --prefix vulkan-loader)/lib:$(brew --prefix)/lib:/usr/local/lib:/usr/lib"
  ```
* **Linux Arm64 (Ubuntu / Debian)**:
  ```bash
  sudo apt-get update
  sudo apt-get install -y pkg-config libdav1d-dev libvorbis-dev libogg-dev \
      libvulkan1 mesa-vulkan-drivers \
      libx11-dev libxext-dev libxrandr-dev libxinerama-dev libxcursor-dev libxi-dev libxss-dev libxtst-dev
  ```

### 3. Install and prepare shaders

Using absolute paths to your target install directory (`XC2_INSTALL`) and extracted 3.0.1 dump (`XC2_EXEFS`, `XC2_ROMFS`):

```bash
python3 "$kit/tools/setup/xc2_setup.py" --install-arm64 \
    --install "$XC2_INSTALL" \
    --exefs "$XC2_EXEFS" \
    --romfs "$XC2_ROMFS"
```

This creates a local Python virtualenv, fetches and patches `nxrecomp`, lifts and compiles the 7 modules into `xc2_boot`, extracts & translates **12,132** archive shaders from `bf2.ard` / `ndsr.pck`, and launches headless prefill to collect the **5** runtime-generated shaders (**12,137** total). Stop prefill with `Ctrl+C` once instructed; you can resume shader preparation any time with `--prepare-cache --install "$XC2_INSTALL"`.

For [optional add-ons](BUILD.md#optional-add-ons), put the extracted title-ID folders in `dlc/` next to `romfs/` or append `--dlc "$XC2_DLC"` to the install command. You can also pass `--dlc "$XC2_DLC"` to `xc2-play` for one launch.

### 4. Launch

```bash
"$XC2_INSTALL/xc2-play"
```

Press **Select + Start** (Minus + Plus) or **F1** for [controller layout and language settings](SETTINGS.md#handheld-controls-and-language).

Passes `--gfx window` by default (use `--gfx headless` for headless testing). Saves land in `$XC2_INSTALL/save/` and logs in `$XC2_INSTALL/logs/player.log`.

---

## Path B: Build & Verify from Source

Keep all build directories outside the repository checkout (for example inside `mktemp -d`):

```bash
repo=$(git rev-parse --show-toplevel)
out=$(mktemp -d)
python3 -m venv "$out/venv"
source "$out/venv/bin/activate"

# 1. Run the full lift, runtime, audio, media, input & Vulkan test suite
cmake -S "$repo/xc2/tests/lift" -B "$out/lift" -DCMAKE_CXX_COMPILER=clang++ \
    -DNXRT_BUILD_AUDIO=ON -DNXRT_BUILD_MEDIA=ON -DNXRT_BUILD_INPUT=ON -DNXRT_BUILD_GRAPHICS=ON
python -m pip install -r "$out/lift/_deps/xc2_nxrecomp-src/recomp/requirements.txt" ziglang==0.14.1
cmake --build "$out/lift" --parallel
ctest --test-dir "$out/lift" --output-on-failure

# 2. Build and install the seven-module player from your 3.0.1 ExeFS
cmake -S "$repo/xc2/recomp" -B "$out/recomp" -DXC2_EXEFS="$XC2_EXEFS"
cmake --build "$out/recomp" --target xc2_boot --parallel
cmake --install "$out/recomp" --prefix "$XC2_INSTALL"
```

See [BUILD.md](BUILD.md) for building `spirv_harness` (`.NET 10` SDK) and regenerating the shader cache manually.

---

## Common failures

| Symptom | Cause & Fix |
|---|---|
| `No MoltenVK ICD / Vulkan loader found` on macOS | Export `VK_DRIVER_FILES` and `DYLD_FALLBACK_LIBRARY_PATH` (including `vulkan-validationlayers` if validation is enabled) in your shell |
| `ModuleNotFoundError: No module named 'capstone'` or `'lz4'` | Install `requirements.txt` from `_deps/xc2_nxrecomp-src/recomp/requirements.txt` inside the active Python environment |
| `Missing dav1d / vorbis / ogg` during CMake configure | Install `pkg-config`/`pkgconf` + `dav1d`, `libvorbis`, and `libogg` development packages |
| CMake complains SDL3 found no Linux video backend | Install X11 or Wayland dev headers (`libx11-dev ...`), or configure headless with `-DSDL_UNIX_CONSOLE_BUILD=ON` / `-DNXRT_BUILD_GRAPHICS=OFF` |
| Missing `NXRT_FS_ROMFS` / immediate exit | Pass `--romfs <dir>` or verify `$XC2_INSTALL/romfs` contains `bf2.ard` and `bf2.arh` |
| Black title screen or missing effects | Shader cache stopped at archive-only (**12,132** or **12,104**); run `--prepare-cache` so all **12,137** shaders (including the 5 runtime-generated blocks) are present |

## Where to go next

* [ARM64.md](ARM64.md) — M1–M5 status and the Apple Silicon Option 1 VA layout decision
* [BUILD.md](BUILD.md) — Full Arm64 build and shader pipeline reference
* [COMPATIBILITY.md](COMPATIBILITY.md) — macOS & Linux Arm64 platform support matrix and known limits
* [ENVIRONMENT.md](ENVIRONMENT.md) — Toolchains, environment variables, and diagnostic switches
* [TROUBLESHOOTING.md](TROUBLESHOOTING.md) — Runtime log inspection, MoltenVK validation, and device diagnostics
