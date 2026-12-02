# Contributing

Contributions targeting **Apple Silicon (`macos-arm64`)** and **Linux Arm64 (`linux-arm64`)** are welcome.

## Reporting a problem

When opening an issue on [GitHub Issues](https://github.com/Rene-Zhou/xc2-ns2-recomp-arm/issues), please include:

* The commit SHA or CI `xc2-arm64-tools` build you ran.
* Your hardware and OS (`macOS` version + Apple Silicon chip, or Linux distro + kernel + Vulkan driver / Mesa version).
* The player log (`logs/player.log` or the file passed to `--log`).
* For rendering bugs, rerun with `[gfx] validation = 1` in `nxrt.ini` (or `NXRT_GFX_VALIDATION=1`) and attach the Vulkan/MoltenVK validation messages along with the scene/area and expected output.

Do **not** attach game dumps, lifted game C++ files, `.spv` caches, or cryptographic keys to issues or pull requests.

## Building and testing locally

See [docs/QUICKSTART.md](docs/QUICKSTART.md) and [docs/BUILD.md](docs/BUILD.md) for full setup instructions. Always keep CMake build trees outside the repository checkout (for example inside `mktemp -d`).

```bash
out=$(mktemp -d)
python3 -m venv "$out/venv" && source "$out/venv/bin/activate"
cmake -S xc2/tests/lift -B "$out/lift" -DCMAKE_CXX_COMPILER=clang++ \
  -DNXRT_BUILD_AUDIO=ON -DNXRT_BUILD_MEDIA=ON -DNXRT_BUILD_INPUT=ON -DNXRT_BUILD_GRAPHICS=ON
python -m pip install -r "$out/lift/_deps/xc2_nxrecomp-src/recomp/requirements.txt" ziglang==0.14.1
cmake --build "$out/lift" --parallel
ctest --test-dir "$out/lift" --output-on-failure
```

## Before opening a pull request

* Read [docs/INVARIANTS.md](docs/INVARIANTS.md) and ensure no game data, keys, site `patch` lines, or personal/absolute paths appear in code or prose.
* Document any modification under `third_party/fefw-recomp/` in [third_party/fefw-recomp/MODIFICATIONS.md](third_party/fefw-recomp/MODIFICATIONS.md) (required by GPL-3.0).
* Run all repository checks cleanly:

```bash
git diff --check
python3 tools/ci/check_links.py
python3 tools/ci/check_invariants.py
python3 tools/ci/config_table.py --check
python3 tools/ci/check_play_settings.py
python3 tools/ci/check_install_template.py
python3 -m unittest discover -s tools/tests -p "test_*.py" -v
```

* Report exact tested platform, environment, and observed results rather than unverified assumptions.

## Licence

Project code is licensed under **GPL-3.0-or-later** ([LICENSE](LICENSE)). By contributing, you agree to license your changes under the same terms. Third-party components retain their respective licences; see [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
