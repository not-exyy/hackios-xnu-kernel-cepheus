#!/usr/bin/env python3
"""Add Face ID's userland, and the front camera's table, to the RAM root image staged by prepare-bt.py."""
import argparse
import hashlib
import json
from pathlib import Path
import runpy
import struct
import tempfile

TOP = Path(__file__).resolve().parents[3]
OUT = TOP / "build/cepheus-nabu"
OBJ = TOP / "firmware/ios27-24B156/obj"
# The front camera's table (Samsung S5K3T1, RWCTAB02), as components/camera/tools/camsensor.py makes it of the
# phone's vendor module file (com.qti.sensormodule.*_s5k3t1.bin, all three the same table): kept in fw-camera/,
# never in the repository.
CAMERA = "/fw/camera-s5k3t1.tab"
CAMERA_SRC = TOP / "fw-camera/camera-s5k3t1.tab"
CAMERA_ID = 0x3141

# The three new files, and the Metal plug-in rebuilt with faceunlockd in HM_SHOWN (HakiosMetalCA.m).
BINARIES = {
    "/bin/faceunlockd": "faceunlockd",
    "/lib/libhakios-faceid.dylib": "libhakios-faceid.dylib",
    "/lib/libhakios-passcode.dylib": "libhakios-passcode.dylib",
}
REPLACED = {"/lib/HakiosMetal.bundle/HakiosMetal": "HakiosMetal"}
INJECT = ("/hakios/lib/libhakios-passcode.dylib SpringBoard Preferences",
          "/hakios/lib/libhakios-faceid.dylib SpringBoard Preferences")
RC = "/hakios/bin/faceunlockd &"
BRIGHTNESS = "/hakios/lib/libhakios-brightness.dylib "
CA_LOAD = "/hakios/bin/cepheus-ca-load "


def sha(data):
    return hashlib.sha256(data).hexdigest()


def binaries(obj=OBJ):
    result = {}
    for path, name in {**BINARIES, **REPLACED}.items():
        data = (obj / name).read_bytes()
        if not data:
            raise ValueError(f"Empty {name} in {obj}")
        result[path] = data
    return result


def camera_table(path=CAMERA_SRC):
    data = Path(path).read_bytes()
    if len(data) < 40 or data[:8] != b"RWCTAB02":
        raise ValueError(f"{path} is not an RWCTAB02 camera table")
    slave, ab, db, id_addr, chip, mask, lanes, modes = struct.unpack_from("<8I", data, 8)
    if chip != CAMERA_ID or not 1 <= modes <= 16:
        raise ValueError(f"{path}: chip {chip:#x}, {modes} modes: not the S5K3T1 table")
    return data


def apply(entries, obj=OBJ):
    """Add the Face ID files and lines, and the camera table, to entries (path -> Entry); return what was added."""
    files = binaries(obj)
    files[CAMERA] = camera_table()
    for path in BINARIES:
        if path in entries:
            raise ValueError(f"Unexpected existing {path} in the RAM root")
        # the image's own permissions: root's programs and libraries, 0755
        entries[path] = type(entries["/bin"])(0o100755, 0, 0, files[path])
    for path in REPLACED:
        if path not in entries or entries[path].data is None:
            raise ValueError(f"Missing {path} in the RAM root")
        entries[path] = entries[path]._replace(data=files[path])
    if CAMERA in entries:
        if entries[CAMERA].data != files[CAMERA] or entries[CAMERA].mode != 0o100644:
            raise ValueError(f"Unexpected existing {CAMERA} in the RAM root")
    else:
        entries[CAMERA] = type(entries["/fw"])(0o100644, 0, 0, files[CAMERA])
    conf = entries["/etc/inject.conf"]
    lines = conf.data.decode().splitlines(keepends=True)
    if not lines or not lines[-1].endswith("\n"):
        raise ValueError("Unexpected /etc/inject.conf")
    wanted = [line + "\n" for line in INJECT]
    present = [line for line in wanted if line in lines]
    if len(present) not in (0, len(wanted)):
        raise ValueError("Partly present Face ID lines in /etc/inject.conf")
    if not present:
        at = next((i for i, line in enumerate(lines) if line.startswith(BRIGHTNESS)), None)
        if at is None:
            raise ValueError("No brightness line in /etc/inject.conf")
        lines[at + 1:at + 1] = wanted
    entries["/etc/inject.conf"] = conf._replace(data="".join(lines).encode())
    rc = entries["/etc/rc"]
    rlines = rc.data.decode().splitlines(keepends=True)
    if not rlines or not rlines[-1].endswith("\n"):
        raise ValueError("Unexpected /etc/rc")
    if RC + "\n" not in rlines:
        at = next((i for i, line in enumerate(rlines) if line.startswith(CA_LOAD)), None)
        if at is None:
            raise ValueError("No ca-load line in /etc/rc")
        rlines.insert(at + 1, RC + "\n")
    entries["/etc/rc"] = rc._replace(data="".join(rlines).encode())
    return {"added": {path: sha(files[path]) for path in sorted(list(BINARIES) + [CAMERA])},
            "replaced": {path: sha(files[path]) for path in sorted(REPLACED)},
            "inject_conf_sha256": sha(entries["/etc/inject.conf"].data),
            "rc_sha256": sha(entries["/etc/rc"].data),
            "entries": len(entries)}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=Path, default=OUT)
    args = parser.parse_args()
    out = args.out.resolve()
    root = out / "root.apfs"
    bt = json.loads((out / "bt-root.json").read_text())
    if sha(root.read_bytes()) != bt["root_sha256"]:
        raise ValueError("root.apfs is not the BT-staged image: run prepare-bt.py first")
    api = runpy.run_path(str(TOP / "devices/cepheus/prepare-clock-root.py"))
    entries = api["read_root"](root)
    report = apply(entries)
    with tempfile.TemporaryDirectory(dir=out) as tmp:
        temp = Path(tmp)
        new = temp / "root.apfs"
        api["write_root"](entries, temp, new)
        if api["read_root"](new) != entries:
            raise ValueError("RAM root readback mismatch")
        report.update(source_sha256=bt["root_sha256"], root_sha256=sha(new.read_bytes()))
        (temp / "faceid-root.json").write_text(json.dumps(report, indent=2) + "\n")
        for name in ("root.apfs", "faceid-root.json"):
            (temp / name).replace(out / name)
    print(f"{out}/root.apfs: {len(entries)} verified entries, Face ID and the camera table added")


if __name__ == "__main__":
    main()
