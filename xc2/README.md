# xc2ns301 — Xenoblade Chronicles 2 (Switch 2 Edition), the game-specific half

This directory holds everything that is specific to this game: the boot glue, the module table and the lift
configuration. The build, link and shader scripts live in `../tools/`. The general runtime lives in `../third_party/fefw-recomp`; the recompiler
in `../third_party/nxrecomp`. Use the pinned source archive and checksum in the [build guide](../docs/BUILD.md).

## Windows x86-64 reference build

```powershell
# lift the seven 3.0.1 modules (from the checkout root)
.\tools\build\build.ps1 -Exefs xc2\game\xc2ns301 -Run:$false -LiftOnly -Modules main,sdk,subsdk0,subsdk1,subsdk2,subsdk3,rtld

# link the release split the launcher runs: xc2_rt.dll + the Zig-linked xc2_boot.exe
.\tools\build\build-release.ps1
```

For Linux and macOS Arm64 development, start with the [host ABI check and port milestones](../docs/ARM64.md).

## Layout

| path | what |
|---|---|
| `src/` | POSIX Arm64 boot & runtime glue (`xc2_boot_posix.cpp`, `xc2_sdk_boot.h`, `xc2_hooks_301.h`, `xc2_play_posix.h`, `xc2_press_posix.h`), Windows reference boot harness (`xc2_boot.cpp`), Opus and `nn::audio` shims (`x2_opus301.cpp`, `x2_audio301.cpp`), ABI stubs (`xc2_stub.cpp`), and smoke stubs (`stub_main.cpp`, `rt_stub.cpp`) |
| `sites/` | hook/patch/inline site tables (`sites-main.txt`, `sites-sdk.txt`, `sites-rtld.txt`) |
| `release/` | CMake build & `.def` exports for the split `xc2_rt.dll` package runtime |
| `recomp/xc2ns2/config.py` | the module table and build ids the lifter reads |
| `tests/` | input scripts for the game smoke test and `host_abi.cpp` for the standalone host ABI check |

## Input

The ExeFS of the 3.0.1 program, from your own dump, in `game/xc2ns301/` (`main`, `sdk`, `subsdk0..3`, `rtld`,
`main.npdm`). `-Exefs` or `$env:XC2_EXEFS` overrides the path. Nothing from the game is committed.

## Licence

GPL-3.0-or-later; see `LICENSE` and `PROVENANCE.md`.
