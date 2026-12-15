"""Check POSIX font selection without an installed font, game or graphics device."""
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

GFX = Path(__file__).resolve().parents[2] / "third_party/fefw-recomp/runtime/src/gfx"


@unittest.skipUnless(sys.platform in ("linux", "darwin") and shutil.which("c++"), "needs a POSIX C++ compiler")
class OverlayFontTest(unittest.TestCase):
    def test_face_selection(self):
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "font-probe"
            libs = ["-ldl"] if sys.platform == "linux" else []
            subprocess.run(["c++", "-std=c++20", "-I", str(GFX), "-x", "c++", "-", "-o", str(exe), *libs],
                           input=PROBE, text=True, check=True)
            subprocess.run([str(exe)], check=True)


PROBE = r"""
#include "linux_overlay_font.h"
#include <cassert>
#include <string_view>

int main() {
    using namespace nxrt::gfx::detail;
    int attempts = 0;
    const OverlayFace custom{"custom.ttc", 4};
    assert(load_linux_overlay_face(custom, [&](std::string_view file, int face) {
        ++attempts;
        return file == custom.file && face == custom.index;
    }));
    assert(attempts == 1);

    // An unreadable preferred font still permits the distribution fallback.
    auto fedora = [](std::string_view file, int face) {
        return file == "/usr/share/fonts/google-noto-sans-cjk-fonts/NotoSansCJK-Regular.ttc" && face == 2;
    };
    assert(load_linux_overlay_face(custom, fedora));
    const auto missing = match_overlay_face("./no-such-libfontconfig.so.1");
    assert(missing.file.empty());
    assert(load_linux_overlay_face(missing, fedora));
    assert(load_linux_overlay_face(missing, [](std::string_view file, int face) {
        return file == "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc" && face == 2;
    }));
    assert(!load_linux_overlay_face(missing, [](const char*, int) { return false; }));
}
"""
