"""Apply the patches to disposable copies, compile the patched routines and run them."""
from pathlib import Path
import os
import shlex
import shutil
import subprocess
import sys
import tempfile

here = Path(__file__).resolve().parent
src = Path("drivers/iokit/MiniIOMobileFramebuffer.cpp")
if len(sys.argv) != 3:
    raise SystemExit("test.py COMMON_TREE DARWIN_TREE")

with tempfile.TemporaryDirectory() as folder:
    tmp = Path(folder)
    (tmp / src).parent.mkdir(parents=True)
    tested = []
    for label, root in zip(("common", "darwin"), sys.argv[1:]):
        shutil.copyfile(Path(root) / src, tmp / src)
        if "struct CepheusTint {" not in (tmp / src).read_text():
            with (here / (label + ".patch")).open() as patch:
                subprocess.run(["patch", "-s", "-F0", "-p1"], stdin=patch, cwd=tmp, check=True)
        text = (tmp / src).read_text()
        assert 'gCepheusWarmth, "fb_warmth", 0' in text
        tint = text.split("struct CepheusTint {", 1)[1].split("\n};", 1)[0]
        method = text.split("IOMobileFramebuffer::copyCepheusShare(", 1)[1].split("\n}", 1)[0]
        tested.append("struct CepheusTint {" + tint + "\n};\nstruct Frame {\n"
                      "uint8_t *fBase, *fBackBuffer; uint32_t fPanelHeight, fRowBytes, fScanLate;\n"
                      "CepheusTint fTint; void copyCepheusShare(" + method + "\n}\n};\n")
    assert tested[0] == tested[1]
    test = (here / "test.cpp.in").read_text().replace("// @PATCH@", tested[0])
    (tmp / "test.cpp").write_text(test)
    cc = shlex.split(os.environ.get("CC", "cc"))
    subprocess.run(cc + ["-O2", "-Wall", "-Wextra", "-Werror", "-fno-exceptions", "-fno-rtti",
                         "-c", "test.cpp", "-o", "test.o"], cwd=tmp, check=True)
    subprocess.run(cc + ["test.o", "-o", "test"], cwd=tmp, check=True)
    subprocess.run(["./test"], cwd=tmp, check=True)
    print("OK common + darwin, Q15, BGRA, 1080x2340, 1..8 workers, fallback")
