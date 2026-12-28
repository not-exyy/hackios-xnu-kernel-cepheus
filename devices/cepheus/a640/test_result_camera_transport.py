"""Offline RX2 camera transfer and legacy Metal transport checks."""
import json
from pathlib import Path
import unittest
import zlib

from result import check_transport, checked


# Transfer lines from mi9-camera-main-movie-af-20261227, with paths shortened.
BOARD = "board: cepheus\n"
READ = "Uploading '/run/resident-crc.txt' OKAY [  0.001s]\n"
PIECE = "Sending '/tmp/piece' (4096 KB) OKAY [  0.097s]\n"
PARTS = PIECE * 12 + "Sending '/tmp/piece' (2224 KB) OKAY [  0.054s]\n"
XNUP = "Sending '/run/run.xnup' (48661 KB) OKAY [  1.286s]\n"
LIVE = BOARD + READ + PARTS + READ + XNUP
LEGACY = BOARD + "Sending '/kit/flashboot.apfs' (51376 KB) OKAY [  1.220s]\n" + XNUP
RESIDENT = b'ramdisk crc: 52609024 bytes at 108000000\nramdisk crc 0: 723a745e\n'
CRC = 0x723a745e
PROFILE = {
    'stage': 'native-ca', 'camera_probe': 'camera-live', 'bootargs': 'cam=5 cam_rear=1 ufs_write=0',
    'files': {'flashboot.apfs': {'bytes': 52609024,
                                 'sha256': '650fe26913d7f53852de723d12b232a532f51b821bc7f66408657be27ddd94b2'}},
}


class CameraTransport(unittest.TestCase):
    def test_archived_logs_with_actual_kit(self):
        root = Path(__file__).resolve().parents[3] / 'build/cepheus-nabu'
        kit = root / 'a640-camera-rear-manual-ro-kit-20261227'
        movie = root / 'mi9-camera-main-movie-af-20261227'
        older = root / 'mi9-interactive-retry-20261224'
        if not all(p.is_dir() for p in (kit, movie, older)):
            self.skipTest('Local RX2 captures and camera kit unavailable')
        profile = json.loads((kit / 'manifest.json').read_text())
        crc = zlib.crc32(checked(kit / 'flashboot.apfs', profile['files']['flashboot.apfs']))
        check_transport((movie / 'transport.log').read_text(), profile, (movie / 'resident-crc.txt').read_bytes(), crc)
        check_transport((older / 'transport.log').read_text(), json.loads((older / 'kit-manifest.json').read_text()))

    def test_complete_and_resumed(self):
        check_transport(LIVE, PROFILE, RESIDENT, CRC)
        check_transport(LIVE.replace(PIECE, PIECE + READ, 1), PROFILE, RESIDENT, CRC)
        check_transport(LEGACY, {})

    def test_transfer_must_finish_before_boot(self):
        for log in (LEGACY, LIVE.replace(BOARD, ''), LIVE.replace(PIECE, '', 1),
                    LIVE.replace('2224 KB', '2223 KB'), LIVE.replace(READ, '', 1),
                    LIVE.replace(READ + XNUP, XNUP + READ), LIVE.replace(XNUP, ''),
                    LIVE.replace(XNUP, XNUP.replace('OKAY', 'FAILED'))):
            with self.subTest(log=log), self.assertRaises(ValueError):
                check_transport(log, PROFILE, RESIDENT, CRC)

    def test_complete_crc_must_match_image(self):
        for data in (b'', RESIDENT * 2, RESIDENT.replace(b'52609024', b'52428800'),
                     RESIDENT.replace(b'723a745e', b'723a745f')):
            with self.subTest(data=data), self.assertRaises(ValueError):
                check_transport(LIVE, PROFILE, data, CRC)
        with self.assertRaises(ValueError):
            check_transport(LIVE, PROFILE, RESIDENT, CRC ^ 1)

    def test_no_chunked_fallback_for_other_profiles(self):
        for changes in ({'camera_probe': 'camera-app'}, {'stage': 'camera'}, {'storage_write': {}},
                        {'bootargs': 'cam=5 ufs_write=0'}, {'files': {'flashboot.apfs': {'sha256': 'unknown'}}}):
            with self.subTest(changes=changes), self.assertRaises(ValueError):
                check_transport(LIVE, {**PROFILE, **changes}, RESIDENT, CRC)
        with self.assertRaises(ValueError):
            check_transport(BOARD + XNUP, {})


if __name__ == '__main__':
    unittest.main()
