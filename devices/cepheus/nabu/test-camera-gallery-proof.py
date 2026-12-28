#!/usr/bin/env python3
"""Offline two-generation fixtures. No phone or personal image library needed."""
from contextlib import closing
import hashlib
from pathlib import Path
import runpy
import sqlite3
import struct
import tempfile
import unittest
from unittest.mock import patch
import zlib

API = runpy.run_path(str(Path(__file__).with_name("camera-gallery-proof.py")))
slot, compare = API["slot"], API["compare"]
DB = API["DB"]
DCIM = b"mobile/Media/DCIM/100APPLE/"
OLD, JPEG, MOV = [DCIM + name for name in (b"IMG_0001.HEIC", b"IMG_0002.JPG", b"IMG_0003.MOV")]


def archive(entries, generation=263):
    body = bytearray()
    for path, kind, payload in entries:
        xattr = struct.pack("<II", 3, 5) + b"keyvalue"
        body.extend(struct.pack("<8IqQ", kind, 0o600, 501, 501, 0, len(path), 1, 0, 0, len(payload)))
        body.extend(path + xattr + payload)
        body.extend(bytes(-len(body) % 8))
    head = struct.pack("<8sIIQQQQI", b"RDWVAR\0\0", 1, 1 - generation % 2, generation, len(body),
                       len(entries), 1234567, zlib.crc32(body))
    head += struct.pack("<I", zlib.crc32(head + bytes(4)))
    return head.ljust(4096, b"\0") + body + bytes(-len(body) % 4096)


def photos_db(root, rows, originals=()):
    db = root / "Photos.sqlite"
    with closing(sqlite3.connect(db)) as conn:
        conn.execute("PRAGMA journal_mode=WAL")
        conn.execute("CREATE TABLE ZASSET (Z_PK INTEGER PRIMARY KEY, ZDIRECTORY, ZFILENAME, ZKIND, ZTRASHEDSTATE, ZHIDDEN)")
        conn.execute("CREATE TABLE ZADDITIONALASSETATTRIBUTES (ZASSET, ZORIGINALFILESIZE)")
        conn.execute("PRAGMA wal_checkpoint(TRUNCATE)")
        conn.executemany("INSERT INTO ZASSET VALUES (NULL, ?, ?, ?, ?, ?)", rows)
        conn.executemany("INSERT INTO ZADDITIONALASSETATTRIBUTES VALUES (?, ?)", originals)
        conn.commit()
        # The asset rows are still in WAL. Ignore the originating device's SHM.
        return [(DB, 2, db.read_bytes()), (DB + b"-wal", 2, (root / "Photos.sqlite-wal").read_bytes()),
                (DB + b"-shm", 2, b"stale shared-memory index")]


def log(info):
    return ("var_store: slot {slot}: generation {generation} of {epoch} seconds, {entries} entries, {bytes} bytes\n"
            "var_store: 78 directories, 43 files (1204 bytes), 0 links back in /private/var\n").format(**info)


class Gallery(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.before = self.root / "archive-1.bin"
        self.after = self.root / "archive-0.bin"
        self.next_log = self.root / "kernel.log"
        self.old = [(OLD, 2, b"old photo")]
        self.before.write_bytes(archive(self.old, 262))
        self.rows = [("DCIM/100APPLE", "IMG_0002.JPG", 0, 0, 0), ("DCIM/100APPLE", "IMG_0003.MOV", 1, 0, 0)]
        self.media = [(JPEG, 2, b"new photo"), (MOV, 2, b"new movie")]
        # Keep tests portable. The actual macOS decoders have independent fixtures.
        helpers = patch.dict(compare.__globals__, {
            "decoded_photo": lambda path, temp: dict(decoded=path.read_bytes() == b"new photo"),
            "decoded_movie": lambda path, temp: dict(decoded=True, audio_verified=path.read_bytes() == b"new movie")
        })
        helpers.start()
        self.addCleanup(helpers.stop)

    def save(self, originals=()):
        blob = archive(self.old + self.media + photos_db(self.root, self.rows, originals))
        self.after.write_bytes(blob)
        info, _ = slot(blob)
        hashes = "".join(f"camera-store: 15s original {name.split(b'/')[-1].decode()} {len(data)} "
                         f"{hashlib.sha256(data).hexdigest()}\n"
                         for name, kind, data in self.media if kind == 2 and name in (JPEG, MOV))
        self.next_log.write_text(log(info) + hashes)
        self.capture_log = self.root / "capture.log"
        self.capture_log.write_text(log(slot(self.before.read_bytes())[0]) + hashes)

    def test_only_new_assets_in_wal(self):
        self.media += [(b"mobile/Media/RWCAM-TST1.MOV", 2, b"handoff"),
                       (b"mobile/Media/DCIM/100APPLE/../../other", 2, b"unrelated"),
                       (DCIM + b"IMG_0004.JPG", 3, b"/host/file"),
                       (b"mobile/Media/PhotoData/cache", 2, b"thumbnail")]
        self.save()
        out = self.root / "new"
        report = compare(self.before, self.after, self.next_log, out, self.capture_log)
        self.assertTrue(report["archive_verified"])
        self.assertTrue(report["reboot_loaded"])
        self.assertTrue(report["capture_loaded"])
        self.assertTrue(report["capture_hashes_match"])
        self.assertTrue(report["reboot_hashes_match"])
        self.assertIsNone(report["photos_ui_verified"])
        self.assertGreater(report["photos_database"]["wal_bytes"], 0)
        self.assertEqual(len(report["new_assets"]), 2)
        self.assertEqual(report["new_assets"][0]["sha256"], hashlib.sha256(b"new photo").hexdigest())
        self.assertEqual(sorted(p.name for p in out.rglob("*") if p.is_file()), ["IMG_0002.JPG", "IMG_0003.MOV"])
        with self.assertRaises(FileExistsError):
            compare(self.before, self.after, export=out)

    def test_hidden_and_deleted_not_counted(self):
        self.rows = [("DCIM/100APPLE", "IMG_0002.JPG", 0, 1, 0), ("DCIM/100APPLE", "IMG_0003.MOV", 1, 0, 1)]
        self.save()
        out = self.root / "new"
        result = compare(self.before, self.after, export=out)
        self.assertFalse(any(out.iterdir()))
        self.assertFalse(result["archive_verified"])
        self.assertFalse(any(a["indexed"] for a in result["new_assets"]))

    def test_wrong_directory_and_wrong_kind(self):
        self.rows = [("DCIM/101APPLE", "IMG_0002.JPG", 0, 0, 0), ("DCIM/100APPLE", "IMG_0003.MOV", 0, 0, 0)]
        self.save()
        self.assertFalse(any(a["indexed"] for a in compare(self.before, self.after)["new_assets"]))

    def test_missing_audio(self):
        self.media[1] = (MOV, 2, b"silent")
        self.save()
        self.assertFalse(compare(self.before, self.after)["archive_verified"])

    def test_inconsistent_original_size(self):
        self.save([(1, 123), (2, len(b"new movie"))])
        report = compare(self.before, self.after)
        self.assertFalse(report["archive_verified"])
        self.assertFalse(report["new_assets"][0]["verified"])
        self.assertTrue(report["new_assets"][1]["verified"])

    def test_only_a_photo(self):
        self.media.pop()
        self.save()
        self.assertFalse(compare(self.before, self.after)["archive_verified"])

    def test_no_database(self):
        self.after.write_bytes(archive(self.old + self.media))
        self.assertFalse(compare(self.before, self.after)["archive_verified"])

    def test_old_generation(self):
        with self.assertRaises(ValueError):
            compare(self.before, self.before)

    def test_bad_log(self):
        self.save()
        text = self.next_log.read_text()
        for bad in (text.replace("263", "262"), text.splitlines()[0],
                    text + "var_store: slot 1 is good after all: generation 262\n",
                    text + "var_store: 1 files did not fit: 5 bytes of them are not there\n"):
            self.next_log.write_text(bad)
            self.assertFalse(compare(self.before, self.after, self.next_log)["reboot_loaded"])

    def test_restored_bytes_mismatch(self):
        self.save()
        good = self.next_log.read_text()
        sha = hashlib.sha256(b"new movie").hexdigest()
        for bad in (good.replace(sha, "0" * 64), good.replace("MOV 9", "MOV 8"), good.rsplit("camera-store:", 1)[0],
                    good + "camera-store: 16s original IMG_0003.MOV 9 " + "1" * 64 + "\n"):
            self.next_log.write_text(bad)
            report = compare(self.before, self.after, self.next_log, capture_log=self.capture_log)
            self.assertTrue(report["reboot_loaded"])
            self.assertTrue(report["capture_hashes_match"])
            self.assertFalse(report["reboot_hashes_match"])

    def test_invalid_archive(self):
        blob = archive(self.old)
        for offset in (10, 4097):
            changed = bytearray(blob)
            changed[offset] ^= 1
            with self.assertRaises(ValueError):
                slot(changed)
        for bad in (blob[:4096], archive([(OLD, 9, b"")]), archive(self.old * 2)):
            with self.assertRaises(ValueError):
                slot(bad)

    def test_old_photo_alias_not_extracted(self):
        self.media.extend([(DCIM + b"IMG_0001.heic", 2, b"old photo"),
                           (DCIM + b"IMG_0004.JPG", 4, OLD)])
        self.save()
        self.assertEqual(len(compare(self.before, self.after)["new_assets"]), 2)

    def test_media_hardlink(self):
        target = b"mobile/Media/DCIM/100APPLE/link"
        data = archive([(target, 2, b"new photo"), (JPEG, 4, target)])
        _, files = slot(data)
        pos, n = files[JPEG]
        self.assertEqual(data[pos:pos+n], b"new photo")


if __name__ == "__main__":
    unittest.main()
