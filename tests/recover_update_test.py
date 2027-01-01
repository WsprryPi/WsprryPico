# SPDX-License-Identifier: MIT
"""Offline recovery rehearsal with two real normal v4 bundles and simulated UMP1/flash."""
import contextlib
import copy
import io
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
import zlib
from unittest.mock import patch

import signal_migration_readback_tests as pair
from signal_migration_readback_tests import installer as usb

OLD, NEW = Path(sys.argv.pop(1)), Path(sys.argv.pop(1))
SERIAL = '1234567890ABCDEF'


class Recovery(unittest.TestCase):
    def test_correct_held_migration(self):
        files = usb.read_bundle(OLD)
        previous, installed = usb.verify_local(files)
        candidate, replacement = usb.verify_local(usb.read_bundle(NEW))
        self.assertNotEqual(installed, replacement)
        media = subprocess.check_output([pair.DRIVER, '--migration-media'])
        with patch.object(usb, 'Management', pair.Session):
            original, _ = pair.Migration().read('--legacy-readback')
            migrated, _ = pair.Migration().read('--migrated-readback')
        for view in (original, migrated):
            view.update(serial=SERIAL, firmware=previous['firmware_version'],
                        source_revision=previous['source']['identity'])
            view['target'].update(device_id=usb.device_id(SERIAL))
        for view in (original, migrated):
            self.assertIsNone(view['progress']['fields']['wifi']['password'])
        live = copy.deepcopy(migrated)
        live['calibration']['saved'] = None
        board = dict(serial=SERIAL, parent='fixture', mode='application')
        flash = bytearray(b'\xff' * usb.FLASH_SIZE)
        flash[0x3fb000:0x3ff000] = media[:16384]
        flash[0x3f0000:0x3f2000] = media[16384:24576]
        flash[usb.HISTORY_START:usb.HISTORY_START+4] = b'keys'
        record = dict(schema='wsprrypico-usb-transaction/1', operation='upgrade',
                      serial=SERIAL, parent='fixture', program_authorized=True, preserved=True,
                      stage='failed', failure_stage='launching_verification_boot', recovery_required=True,
                      protect_history=True, signal_transition='legacy-to-signal/1',
                      source=previous['source']['revision'], version=previous['firmware_version'],
                      uf2_sha256=usb.candidate_asset(files, previous)['sha256'])
        usb.save_upgrade_backup(record, previous, bytes(flash))
        writes = []
        phase = ['verification']
        lost_ack = [True]
        interrupt = [True]

        class Tool:
            identity = {}
            def run(self, serial, *argv, **kwargs):
                if argv[0] == 'info':
                    return ' type: RP2350\n chipid: 0x' + serial.lower() + '\n'
                if argv[0] == 'load':
                    if '-x' in argv:
                        board['mode'] = 'application'
                        live.update(copy.deepcopy(migrated))
                        live['target']['boot_id'] = 'c'*32
                        live['source_revision'] = candidate['source']['identity']
                        live['firmware'] = candidate['firmware_version']
                    else:
                        if interrupt:
                            interrupt.pop()
                            flash[:256] = replacement[:256]
                            raise OSError('interrupted application write')
                        writes.append(argv)
                        flash[:len(replacement)] = replacement
                elif argv[0] != 'verify':
                    raise AssertionError(argv)

            def read_flash(self, serial, path):
                return bytes(flash)

        class Management:
            def __init__(self, device):
                self.hello = dict(target=live['target'])
            def __enter__(self): return self
            def __exit__(self, *args): pass
            def get(self, path): return dict(phase=phase[0])
            def finish_verification(self, snapshot):
                phase[0] = 'idle'
                if lost_ack.pop():
                    raise OSError('lost delivery acknowledgement')

        with tempfile.TemporaryDirectory() as tmp, contextlib.ExitStack() as stack:
            root = Path(tmp)
            old = root / (SERIAL + '-original')
            old.mkdir(mode=0o700)
            parent = old / 'transaction.json'
            for name, data in files.items():
                usb.save_bytes(old / name, data)
            usb.save_json(parent, record)
            usb.save_json(old/'preflight.json', original)
            usb.save_bytes(old/'before.bin', usb.erased_history(bytes(flash)))
            flash[:len(installed)] = installed
            usb.save_bytes(old/'after.bin', usb.erased_history(bytes(flash)))
            flash[0x3f0000:0x3f2000] = media[24576:32768]
            flash[0x3fb000:0x3ff000] = media[32768:49152]
            flash[usb.SIGNAL_START:usb.HISTORY_START] = media[49152:]
            reserved = bytes(flash[usb.SIGNAL_START:])
            evidence = usb.recovery_evidence(parent)
            for name, value in dict(private_directory=lambda p: Path(p), device_lock=lambda s: contextlib.nullcontext(),
                                    programming_picotool=lambda args: Tool(), discover=lambda: [board],
                                    public_snapshot=lambda device: copy.deepcopy(live), Management=Management,
                                    verify_linked_identity=lambda *args: None).items():
                stack.enter_context(patch.object(usb, name, value))

            def run(operation, path, *extra):
                output = io.StringIO()
                with contextlib.redirect_stdout(output):
                    code = usb.main([operation, '--transaction', str(path), '--board', 'pico2_w',
                                     '--device', SERIAL, '--state-dir', tmp, '--yes', '--json-only', *extra])
                self.assertNotIn('draft-test-password', output.getvalue())
                result = json.loads(output.getvalue())
                self.assertEqual(result['ok'], code == 0, result)
                return result

            def update(bundle=NEW):
                return run('recover-update', parent, '--local-bundle', str(bundle))

            self.assertFalse(update(OLD)['ok'])
            phase[0] = 'idle'
            self.assertFalse(update()['ok'])
            phase[0] = 'verification'
            live['config']['config']['enabled'] = True
            self.assertFalse(update()['ok'])
            live['config']['config']['enabled'] = False
            checkpoint = update()
            self.assertEqual(checkpoint.get('stage'), 'correction_awaiting_bootsel', checkpoint)
            board['mode'] = 'bootsel'
            board['parent'] = 'wrong'
            self.assertFalse(update()['ok'])
            board['parent'] = 'fixture'
            for offset in (0, usb.HISTORY_START, usb.SIGNAL_START+4096, 0x3fb001, 0x3f3000):
                flash[offset] ^= 1
                self.assertFalse(update()['ok'])
                flash[offset] ^= 1
            # A consistent CRC is insufficient if hardware settings changed.
            base = usb.SIGNAL_START + 13*4096
            commit = base + 8192
            length = int.from_bytes(flash[base+16:base+18], 'little')
            offset = flash.index(b'86400', base, base+256+length)
            flash[offset] = ord('7')
            crc = zlib.crc32(flash[base:base+256+length+(-length % 256)])
            flash[commit+104:commit+108] = crc.to_bytes(4,'little')
            flash[commit+252:commit+256] = zlib.crc32(flash[commit:commit+252]).to_bytes(4,'little')
            self.assertIn('hardware', update()['error'])
            flash[usb.SIGNAL_START:] = reserved
            self.assertFalse(writes)
            interrupted = update()
            self.assertFalse(interrupted['ok'])
            self.assertTrue(interrupted['recovery_required'])
            self.assertFalse(update()['ok'])
            held = run('recover', Path(interrupted['transaction']))
            self.assertEqual(held.get('stage'), 'application_verified_maintenance_held', held)
            self.assertTrue(held['recovery_required'])
            self.assertEqual(bytes(flash[usb.SIGNAL_START:]), reserved)
            child = Path(held['transaction'])
            self.assertNotEqual(parent, child)
            self.assertEqual(usb.history_region((child.parent/'before.bin').read_bytes()), usb.HISTORY_ERASED)
            self.assertFalse(run('recover', parent)['ok'])
            self.assertTrue(run('recover', child)['recovery_required'])
            live['revision'] = 'stale'
            self.assertFalse(run('recover', child, '--finish-verification')['ok'])
            live['revision'] = migrated['revision']
            baseline = (old/'preflight.json').read_bytes()
            usb.save_bytes(old/'preflight.json', baseline + b' ')
            self.assertFalse(run('recover', child, '--finish-verification')['ok'])
            usb.save_bytes(old/'preflight.json', baseline)
            live['target']['boot_id'] = 'd'*32
            self.assertFalse(run('recover', child, '--finish-verification')['ok'])
            live['target']['boot_id'] = 'c'*32
            live['calibration']['saved'] = None
            self.assertFalse(run('recover', child, '--finish-verification')['ok'])
            live['calibration'] = migrated['calibration']
            self.assertEqual(phase[0], 'verification')
            ambiguous = run('recover', child, '--finish-verification')
            self.assertFalse(ambiguous['ok'])
            self.assertTrue(ambiguous['recovery_required'])
            self.assertEqual(phase[0], 'idle')
            released = run('recover', child, '--finish-verification')
            self.assertEqual(released.get('stage'), 'complete', released)
            self.assertEqual(phase[0], 'idle')
            self.assertEqual(len(writes), 1)
            self.assertEqual(usb.recovery_evidence(parent), evidence)


if __name__ == '__main__':
    unittest.main()
