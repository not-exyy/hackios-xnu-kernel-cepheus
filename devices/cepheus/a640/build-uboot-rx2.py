#!/usr/bin/env python3
"""Package or verify the pinned Desktop U-Boot and buttons-v2 RX2, entirely offline."""
import argparse
import hashlib
import json
import struct
import zlib
from pathlib import Path

DONOR = Path.home() / "Desktop/ios-16.5-cepheus/hakios-xnu-kernel"
REPO = Path(__file__).resolve().parents[3]
KIT = REPO / "build/cepheus-24B156-ufs-buttons-v2"
DONOR_IMG = "07ce1cee5db1e753cb5f113642fc7557c188b57f593b442c84cef229bafbf66b"
KIT_IMG = "27d652603643e268575ee6cfd3c6d5581151223a38663a5fa7e83256f7a718f6"
U_BOOT = "e40afc5a0963a2ccb69e75d4da5039fc740f4deb66f655048a36762fe2fcb7b0"
CONTROL = "61271bcdd271dae178bb24f81ebd2339a0bba6ef7c1a9bd9c7d29541e35f6841"
ABL_DTB = "e354559c247071f8b787bd1e59705e150ad7535f93ba03d7824f8b9dab6ad7ae"
RX2 = "addae68fe5ac1d0f7c0ebb7b81269553c088c355686a561bae57fa6fad996dce"
PLATFORM = "f6b6086ac52685f1198140229f3574d15e54a2bb157c97f5a0a0a9393c483202"
PAGE = 2048


def check(ok, why):
    if not ok:
        raise ValueError(why)


def digest(data):
    return hashlib.sha256(data).hexdigest()


def pinned(data, expected, name):
    check(digest(data) == expected, f"SHA-256 mismatch for {name}")
    return data


def padded(data, alignment):
    return data + bytes(-len(data) % alignment)


def u32(data, offset):
    return struct.unpack_from("<I", data, offset)[0]


def unpack_kernel(blob):
    stream = zlib.decompressobj(31)
    unpacked = stream.decompress(blob)
    check(stream.eof, "Incomplete Android kernel gzip")
    return unpacked, stream.unused_data


def boot_id(kernel, ramdisk):
    sha = hashlib.sha1()
    for item in (kernel, ramdisk, b"", b""):
        sha.update(item)
        sha.update(struct.pack("<I", len(item)))
    return sha.digest() + bytes(12)


def boot_parts(blob):
    check(blob[:8] == b"ANDROID!" and u32(blob, 36) == PAGE and u32(blob, 40) == 1, "Android v1 header")
    check((u32(blob, 24), u32(blob, 28)) == (0, 0) and
          struct.unpack_from("<IQI", blob, 1632) == (0, 0, 1648), "Unexpected extra boot section")
    size = u32(blob, 8)
    kernel = blob[PAGE:PAGE + size]
    offset = PAGE + len(padded(kernel, PAGE))
    ramdisk = blob[offset:offset + u32(blob, 16)]
    check(len(ramdisk) == u32(blob, 16) and blob[PAGE:] == padded(kernel, PAGE) + padded(ramdisk, PAGE),
          "Malformed boot image length or padding")
    check(blob[576:608] == boot_id(kernel, ramdisk), "Android v1 image ID mismatch")
    return kernel, ramdisk


def parse_xnup(data):
    check(data[:4] == b"XNUP" and u32(data, 4) == len(data) - 8, "XNUP length")
    entries = {}
    at = 8
    while at + 24 <= len(data):
        name, size, reserved = struct.unpack_from("<16sII", data, at)
        if name == bytes(16):
            check(data[at:] == bytes(24), "XNUP terminator")
            return entries
        key = name.rstrip(b"\0").decode("ascii")
        end = at + 24 + size
        stop = end + (-size % 16)
        check(key not in entries and not reserved and stop <= len(data) and
              data[end:stop] == bytes(stop - end), "XNUP entry")
        entries[key] = data[at + 24:end]
        at = stop
    raise ValueError("Missing XNUP terminator")


def new_payload(platform):
    body = bytearray()
    for name, value in ((b"platform", platform), (b"usb", b"1\0")):
        body.extend(struct.pack("<16sII", name, len(value), 0))
        body.extend(padded(value, 16))
    body.extend(bytes(24))
    return struct.pack("<4sI", b"XNUP", len(body)) + body


def new_container(payload, loader):
    head = bytearray(struct.pack("<4sIII", b"HKUB", 1, 2, 80))
    body = bytearray()
    for name, data in ((b"payload", payload), (b"loader", loader)):
        head.extend(struct.pack("<16sIIII", name, 4096 + len(body), len(data), zlib.crc32(data), 0))
        body.extend(padded(data, 4096))
    return padded(head, 4096) + body


def verify_container(raw, platform, loader_sha=RX2):
    check(struct.unpack_from("<4sIII", raw) == (b"HKUB", 1, 2, 80) and raw[80:4096] == bytes(4016),
          "Unexpected HKUB structure")
    pos = 4096
    for i, expected in enumerate((b"payload", b"loader")):
        name, off, size, crc, reserved = struct.unpack_from("<16sIIII", raw, 16 + i * 32)
        check(name == expected.ljust(16, b"\0") and reserved == 0 and off == pos and size > 0, "HKUB entry")
        data = raw[off:off + size]
        check(len(data) == size and zlib.crc32(data) == crc, "HKUB checksum")
        pos = off + len(padded(data, 4096))
        check(raw[off + size:pos] == bytes(pos - off - size), "HKUB padding")
        if name.startswith(b"payload"):
            check(parse_xnup(data) == {"platform": platform, "usb": b"1\0"}, "Unexpected RX2 startup entries")
        else:
            pinned(data, loader_sha, "output EFI")
    check(pos == len(raw), "Trailing HKUB data")


def gzip_kernel(data):
    # Fixed ten-byte gzip header; the zlib payload and footer are independent of the host clock.
    compressor = zlib.compressobj(6, zlib.DEFLATED, -15)
    compressed = compressor.compress(data) + compressor.flush()
    return bytes.fromhex("1f8b08000000000000ff") + compressed + struct.pack("<II", zlib.crc32(data), len(data))


def read_provider(manifest_path, expected_sha):
    manifest = json.loads(pinned(manifest_path.read_bytes(), expected_sha, "read-only provider manifest"))
    check(manifest.get("policy", {}).get("mode") == "read-only", "Expected a read-only U-Boot provider")
    files = manifest["files"]

    def artifact(name):
        info = files[name]
        path = manifest_path.parent / name
        data = pinned(path.read_bytes(), info["sha256"], name)
        check(len(data) == info["bytes"], f"{name}: manifest size mismatch")
        return data

    uboot = artifact("out/u-boot.bin")
    dtb = pinned(artifact("out/u-boot.dtb"), CONTROL, "read-only provider control DTB")
    config = set(artifact("out/.config").decode().splitlines())
    check({"CONFIG_ENV_IS_NOWHERE=y", "CONFIG_EFI_VARIABLE_NO_STORE=y"}.issubset(config) and
          "CONFIG_EFI_VARIABLE_FILE_STORE=y" not in config,
          "Read-only provider config permits persistent EFI/environment storage")
    check(digest(uboot) != U_BOOT and uboot[0x38:0x3c] == b"ARM\x64", "Expected rebuilt arm64 U-Boot")
    check(uboot.endswith(dtb) and uboot.count(dtb) == 1, "Control DTB not the unique U-Boot suffix")
    return uboot


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("image", type=Path, help="new image path or existing image with --verify")
    ap.add_argument("--donor", type=Path, default=DONOR)
    ap.add_argument("--kit", type=Path, default=KIT)
    ap.add_argument("--provider-manifest", type=Path, help="signed-off read-only provider build manifest")
    ap.add_argument("--provider-manifest-sha256", help="independently supplied SHA-256 of the approved manifest")
    ap.add_argument("--rx2", type=Path, help="optional diagnostic RX2 EFI application")
    ap.add_argument("--rx2-sha256", help="independently supplied SHA-256 of the diagnostic RX2 application")
    ap.add_argument("--historical-control", action="store_true", help="pack the original donor for offline comparison")
    ap.add_argument("--verify", action="store_true")
    args = ap.parse_args()
    if bool(args.rx2) != bool(args.rx2_sha256) or (args.rx2 and args.historical_control):
        ap.error("a diagnostic RX2 needs its SHA-256 and a read-only provider")
    if args.historical_control:
        if args.provider_manifest or args.provider_manifest_sha256:
            ap.error("--historical-control and --provider-manifest select different providers")
    elif not (args.provider_manifest and args.provider_manifest_sha256):
        ap.error("read-only mode requires --provider-manifest and --provider-manifest-sha256")
    donor = pinned((args.donor / "xnu-usb.img").read_bytes(), DONOR_IMG, "Desktop reference image")
    kernel, _ = boot_parts(donor)
    uboot, appended = unpack_kernel(kernel)
    pinned(uboot, U_BOOT, "U-Boot")
    pinned(uboot[1400912:], CONTROL, "U-Boot control DTB")
    pinned(appended, ABL_DTB, "ABL device tree")
    if not args.historical_control:
        uboot = read_provider(args.provider_manifest, args.provider_manifest_sha256)
        kernel = gzip_kernel(uboot) + appended
        unpacked, tail = unpack_kernel(kernel)
        check(unpacked == uboot and tail == appended, "Read-only provider gzip round trip")
    original = pinned((args.kit / "cepheus-ufs-loader.img").read_bytes(), KIT_IMG, "buttons-v2 image")
    buttons_kernel, _ = boot_parts(original)
    buttons_raw, _ = unpack_kernel(buttons_kernel)
    # buttons-v2 BootShim (176) and FD (3145728) precede the XNUP; image SHA fixed above.
    seed = buttons_raw[176 + 3145728:]
    seed_end = 8 + u32(seed, 4)
    check(not any(seed[seed_end:]), "Unexpected trailing data after RX2 payload")
    entries = parse_xnup(seed[:seed_end])
    check(set(entries) == {"loader.efi", "platform", "usb"} and entries["usb"] == b"1\0", "buttons-v2 payload")
    loader = pinned(entries["loader.efi"], RX2, "buttons-v2 RX2")
    loader_sha = RX2
    if args.rx2:
        loader_sha = args.rx2_sha256
        loader = pinned(args.rx2.read_bytes(), loader_sha, "diagnostic RX2")
    check(loader[:2] == b"MZ" and loader[u32(loader, 60):u32(loader, 60) + 6] ==
          b"PE\0\0\x64\xaa", "EFI machine type")
    platform = pinned((args.kit / "platform.bin").read_bytes(), PLATFORM, "buttons-v2 platform")
    check(platform == entries["platform"] == b"cepheus\0", "Platform mismatch")
    ramdisk = new_container(new_payload(platform), loader)
    header = bytearray(PAGE)
    struct.pack_into("<8s10I", header, 0, b"ANDROID!", len(kernel), 0x10008000, len(ramdisk),
                     0x11000000, 0, 0, 0x10000100, PAGE, 1, 0)
    header[576:608] = boot_id(kernel, ramdisk)
    struct.pack_into("<I", header, 1644, 1648)
    expected = header + padded(kernel, PAGE) + padded(ramdisk, PAGE)
    image = args.image.read_bytes() if args.verify else expected
    decoded, actual_ramdisk = boot_parts(image)
    check(decoded == kernel and image == expected, "Image differs from deterministic reconstruction")
    verify_container(actual_ramdisk, platform, loader_sha)
    if not args.verify:
        args.image.parent.mkdir(parents=True, exist_ok=True)
        with args.image.open("xb") as f:
            f.write(image)
    print(f"{digest(image)}  {args.image} ({len(image)} bytes)")
    print(f"U-Boot {digest(uboot)}\ncontrol DTB {CONTROL}\nABL DTB {ABL_DTB}\nRX2 {loader_sha}\nplatform {PLATFORM}")
    print("Android v1 ID, two HKUB CRC32s and embedded XNUP checked. Startup entries: platform, usb.")


if __name__ == "__main__":
    main()
