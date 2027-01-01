import re
import struct
import sys
from pathlib import Path
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'scripts'))
from check_standalone_image import CURRENT_APPLICATION_END, validate_uf2


def block(address, workaround=False):
    data = bytearray(512)
    struct.pack_into('<8I', data, 0, 0x0A324655, 0x9E5D5157,
                     0xA000 if workaround else 0x2000, address, 256, 0, 2,
                     0xE48BFF57 if workaround else 0xE48BFF59)
    struct.pack_into('<I', data, 508, 0x0AB16F30)
    if workaround:
        data[32:288] = bytes([0xEF]) * 256
        struct.pack_into('<I', data, 288, 0x9957E304)
    return data


class ImageTests(unittest.TestCase):
    def test_current_linker_regions_end_at_signal(self):
        cmake = Path(__file__).resolve().parents[1] / 'cmake'
        for layout in ('standalone_link', 'gp14_robustness_link'):
            with self.subTest(layout=layout):
                text = (cmake / layout / 'memory_flash.incl').read_text()
                regions = re.findall(r'FLASH\(rx\)\s*:\s*ORIGIN\s*=\s*(0x[0-9a-fA-F]+),\s*LENGTH\s*=\s*(0x[0-9a-fA-F]+)', text)
                self.assertEqual(len(regions), 1)
                origin, length = (int(value, 16) for value in regions[0])
                self.assertEqual(origin, 0x10000000)
                self.assertEqual(origin + length, CURRENT_APPLICATION_END)

    def test_ntp_reservation(self):
        validate_uf2(block(0x103edf00), application_end=0x103ee000)
        for address in (0x103ee000, 0x103eef00, 0x103eff00):
            with self.assertRaises(ValueError):
                validate_uf2(block(address), application_end=0x103ee000)
        with self.assertRaises(ValueError):
            validate_uf2(block(0x103edf80), application_end=0x103ee000)

    def test_saved_progress_reservation_is_enforced_when_selected(self):
        validate_uf2(block(0x103EFF00), application_end=0x103F0000)
        for address in (0x103F0000,0x103F1000,0x103F2000):
            with self.assertRaises(ValueError):
                validate_uf2(block(address), application_end=0x103F0000)

    def test_separate_application_journal_and_boot_regions(self):
        validate_uf2(block(0x103D9F00) + block(0x10FFFF00, True))
        # Reject boundary crossings, writes to reserved storage, and relocated boot blocks.
        for address in (0x103D9F01, 0x103DA000, 0x103E9F01, 0x103EA000, 0x103EB000, 0x103EC000, 0x103EE000,
                        0x103F0000, 0x103F2000, 0x103F3000, 0x103F4000, 0x103F5000, 0x103F6000,
                        0x103F7000, 0x103F8000,
                        0x103FB000, 0x103FC000,
                        0x103FEF00, 0x103FFF00):
            for workaround in (False, True):
                with self.assertRaises(ValueError):
                    validate_uf2(block(address, workaround))
        for sector in range(0x103DA000, 0x103EA000, 4096):
            with self.subTest(sector=hex(sector)), self.assertRaises(ValueError):
                validate_uf2(block(0x103D9F00) + block(sector))
        bad = block(0x10FFFF00, True)
        bad[32] ^= 1
        with self.assertRaises(ValueError):
            validate_uf2(bad)
        for malformed in (b'', bytes(512), block(0x10000000)[:-1]):
            with self.assertRaises(ValueError):
                validate_uf2(malformed)


if __name__ == '__main__':
    unittest.main()
