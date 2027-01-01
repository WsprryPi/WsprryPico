"""Exercise installer readbacks against the production UMP1 endpoint on simulated flash."""
from pathlib import Path
import json
import socket
import subprocess
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'scripts'))
import usb_installer as installer

DRIVER = sys.argv.pop(1)
DEVICE = dict(serial='1' * 16, parent='fixture', mode='application')


class Session(installer.Management):
    mode = '--legacy-readback'

    def __enter__(self):
        self.sock, child = socket.socketpair()
        with child:
            self.process = subprocess.Popen([DRIVER, self.mode], stdin=child, stdout=child)
        self.fd = self.sock.fileno()
        try:
            self.hello = self.exchange({'operation': 'hello'})
        except Exception:
            self.__exit__()
            raise
        return self

    def get(self, path, **kwargs):
        if path == '/api/usb/v1/maintenance':
            return {'phase': 'verification'}
        return super().get(path, **kwargs)

    def __exit__(self, *args):
        self.sock.close()
        self.process.wait(timeout=5)


class Migration(unittest.TestCase):
    def read(self, mode):
        Session.mode = mode
        snapshot = installer.public_snapshot(DEVICE)
        installer.admit_signal_transition(snapshot)
        with Session(DEVICE) as session:
            resources = {name: session.get('/api/control/v1/' + name) for name in
                         ('gps', 'ntp-timeout', 'amplifier-timing', 'si5351', 'filter-selector')}
        return snapshot, resources

    def test_recovery_journal_validation(self):
        media = subprocess.check_output([DRIVER, '--migration-media'])
        self.assertEqual(len(media), 114688)
        installer.check_migration_append(media[:8192], media[32768:40960])
        installer.check_first_signal(media[49152:])
        for offset in (0, 4096, 4352, 61444, 61447, 61448, 61695, 61696):
            damaged = bytearray(media[49152:])
            damaged[offset] ^= 1
            with self.assertRaises(installer.Refusal):
                installer.check_first_signal(damaged)

    @patch.object(installer, 'Management', Session)
    def test_readback(self):
        before, old = self.read('--legacy-readback')
        after, new = self.read('--migrated-readback')
        self.assertEqual(before['calibration']['saved'], {'manual_ppm': '0.000', 'mode': 'manual'})
        self.assertEqual(old['ntp-timeout']['saved_timeout_s'], 86400)
        self.assertTrue(old['gps']['saved']['enabled'])
        self.assertEqual(old['si5351']['saved']['loopback_output'], 2)
        self.assertEqual(old['amplifier-timing']['saved'], {'lead_ms': 321, 'tail_ms': 456})
        self.assertIn({'gp': 7, 'role': 'loopback'}, old['filter-selector']['reserved'])
        for resource, key in [('gps', 'saved'), ('ntp-timeout', 'saved_timeout_s'),
                              ('amplifier-timing', 'saved'), ('si5351', 'saved'),
                              ('filter-selector', 'reserved')]:
            with self.subTest(resource=resource):
                self.assertEqual(new[resource][key], old[resource][key])
        self.assertFalse(after['frequency']['configured'])
        self.assertFalse(after['config']['config']['enabled'])
        self.assertEqual(installer.signal_transition_v1(installer.saved_semantics(before)),
                         installer.saved_semantics(after))

        with Session(DEVICE) as session:
            plan = dict(contract='Wsprry-Control/1', callsign='AA0NT', locator='EM18', power_dbm=37)
            reply = session.exchange(dict(operation='request', method='POST',
                                          path='/api/control/v1/wspr-plan',
                                          body=json.dumps(plan), if_match=after['revision']))
            session.exchange(dict(operation='ack'), repeat=True)
            self.assertEqual(reply['status'], 409, reply)
            self.assertIn('gps_position_unavailable', reply['body'])
            for name, fields, status in [('hardware', {'pins': {}}, 409),
                                         ('station', {'station': {}}, 400),
                                         ('schedules', {'schedules': []}, 400)]:
                body = dict(contract='Wsprry-Control/1', **fields)
                if name != 'schedules':
                    body.update(schema=name, target=session.hello['target'])
                reply = session.exchange(dict(operation='request', method='PUT',
                                              path='/api/control/v1/' + name,
                                              body=json.dumps(body), if_match=after['revision']))
                session.exchange(dict(operation='ack'), repeat=True)
                self.assertEqual(reply['status'], status, (name, reply))
                if name == 'station':
                    self.assertEqual(json.loads(reply['body'])['error']['code'], 'invalid_config')
            self.assertEqual(session.get('/api/control/v1/config'), after['config'])

            # This legacy fixture has Wi-Fi fields but no provisioning profile.
            # Explicit Wi-Fi setup is required before adopting those credentials.
            station = dict(callsign='K1ABC', locator='EM18IG', power_dbm=20)
            body = dict(contract='Wsprry-Control/1', schema='station',
                        target=session.hello['target'], station=station)
            reply = session.exchange(dict(operation='request', method='PUT',
                                          path='/api/control/v1/station',
                                          body=json.dumps(body), if_match=after['revision']))
            session.exchange(dict(operation='ack'), repeat=True)
            self.assertEqual(reply['status'], 409, reply)
            self.assertEqual(json.loads(reply['body'])['error']['code'], 'use_usb_wifi_resource')
            self.assertEqual(session.get('/api/control/v1/config'), after['config'])
            self.assertEqual(session.etags['/api/control/v1/config'], after['revision'])
            self.assertIsNone(session.get('/api/usb/v1/wifi')['wifi'])

        manifest = dict(firmware_version=after['firmware'],
                        source=dict(revision=after['source_revision'], identity=after['source_revision']),
                        update=dict(application_end='103da000', postboot_verification=1))
        record = dict(DEVICE, operation='upgrade', signal_transition='legacy-to-signal/1',
                      recovery_required=True)
        with tempfile.TemporaryDirectory() as tmp, patch.object(installer, 'discover', return_value=[DEVICE]), \
                patch.object(installer, 'selected', return_value=DEVICE), \
                patch.object(installer, 'trim_finished_history'), patch.object(Session, 'finish_verification') as finish:
            args = SimpleNamespace(), None, record, Path(tmp) / 'transaction.json', manifest
            altered = dict(before, calibration={'saved': None})
            with self.assertRaisesRegex(installer.Refusal, 'Saved semantic state differs'):
                installer.verify_application(*args, altered)
            finish.assert_not_called()
            self.assertTrue(record['recovery_required'])
            result = installer.verify_application(*args, before)
            finish.assert_called_once()
            self.assertEqual(result['stage'], 'complete')


if __name__ == '__main__':
    unittest.main()
