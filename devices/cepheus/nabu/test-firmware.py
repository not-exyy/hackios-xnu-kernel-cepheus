"""Feed actual MIUI TLVs to the C parsers, without writing the files out."""
import runpy
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

here = Path(__file__).resolve().parent
api = runpy.run_path(str(here / "prepare-bt.py"))
files = api["extract"](api["BTFM"].read_bytes())
data = b"".join(struct.pack("<I", len(blob)) + blob for blob in files.values())
for tree in sys.argv[1:] or [here.parents[2]]:
    with tempfile.TemporaryDirectory() as work:
        binary = Path(work) / "check"
        subprocess.run(["cc", "-Wall", "-Wextra", "-Werror", "-I", Path(tree) / "drivers/board",
                        here / "test-firmware.c", "-o", binary], check=True)
        subprocess.run([binary], check=True, input=data)
