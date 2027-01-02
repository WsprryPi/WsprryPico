"""Behavioral installer failure tests: substitute network and the USB writer."""
import contextlib
import copy
from email.message import Message
import fcntl
import io
import json
import os
import pty
import plistlib
import select
import stat
import shlex
import shutil
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import termios
import time
from types import SimpleNamespace
import unittest
import zlib
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'scripts'))
import usb_installer as installer

SERIAL = '1545B6EFBF78028C'


def encoded(value):
    return json.dumps(value).encode()


def uf2():
    def block(flags, address, number, total, family, payload, extension=bytes(220)):
        return (struct.pack('<8I', 0x0A324655, 0x9E5D5157, flags, address, 256, number, total, family)
                + payload + extension + struct.pack('<I', 0x0AB16F30))
    return (block(0xA000, 0x10FFFF00, 0, 2, 0xE48BFF57, b'\xef' * 256,
                  bytes.fromhex('04e35799') + bytes(216)) +
            block(0x2000, 0x10000000, 0, 2, 0xE48BFF59, b'A' * 256) +
            block(0x2000, 0x10000100, 1, 2, 0xE48BFF59, b'B' * 256))


def fixture(branch='devel', modern=False, version=None, split=False):
    """Real canonical public metadata with clearly synthetic image/license bytes."""
    base = ROOT / 'tests/fixtures/usb-installer'
    manifest = installer.decode((base / 'release-manifest.json').read_bytes())
    proof = installer.decode((base / 'ci-publication.json').read_bytes())
    if modern:
        manifest = installer.decode(encoded(manifest).replace(b'39084514130', b'40000000000'))
        proof = installer.decode(encoded(proof).replace(b'39084514130', b'40000000000'))
        manifest['update'].update(usb_maintenance=1, postboot_verification=1)
    manifest['workflow']['ref'] = 'refs/heads/' + branch
    proof['branch'] = branch
    for artifact in proof['artifacts']:
        artifact['name'] = artifact['name'].replace('-devel-', '-' + branch + '-')
    if version:
        previous = manifest['firmware_version']
        manifest.update(firmware_version=version, intended_tag='v'+version, channel=installer.version_kind(version))
        manifest['workflow'].update(ref='refs/tags/v'+version, event='workflow_dispatch')
        for asset in manifest['assets']:
            asset['path'] = asset['path'].replace(previous,version)
        proof.update(version=version,tag='v'+version,branch='release')
        for artifact in proof['artifacts']:
            artifact['name'] = artifact['name'].replace('-'+branch+'-','-release-')
    files = {a['path']: (uf2() if a['path'].endswith('.uf2') else b'synthetic test license\n')
             for a in manifest['assets']}
    for asset in manifest['assets']:
        asset.update(bytes=len(files[asset['path']]), sha256=installer.sha(files[asset['path']]))
    if split:
        manifest['audit_assets'].append({'path': 'ci-stages.json', 'bytes': 10, 'sha256': 'a'*64})
    files['release-manifest.json'] = encoded(manifest)
    proof.update(manifest_sha256=installer.sha(files['release-manifest.json']),
                 uf2=next(a for a in manifest['assets'] if a['path'].endswith('.uf2')))
    files['ci-publication.json'] = encoded(proof)
    checksums = {a['path']: a['sha256'] for a in manifest['assets']}
    checksums['release-manifest.json'] = installer.sha(files['release-manifest.json'])
    files['SHA256SUMS'] = ''.join(f'{digest}  {name}\n' for name, digest in sorted(checksums.items())).encode()
    return files, manifest, proof


class UsbRoleDiscoveryTests(unittest.TestCase):
    def test_darwin_three_and_four_functions_and_bootsel(self):
        for count in (3, 4):
            children = []
            for role in range(0, count * 2, 2):
                children.extend([
                    {'bInterfaceNumber': role, 'bInterfaceClass': 2, 'bInterfaceSubClass': 2, 'bInterfaceProtocol': 0},
                    {'bInterfaceNumber': role + 1, 'bInterfaceClass': 10,
                     'IORegistryEntryChildren': [{'IOCalloutDevice': '/dev/port-role-' + str(role)}]}])
            parent = {'idVendor': 0xcafe, 'idProduct': 0x4012, 'USB Serial Number': SERIAL,
                      'locationID': 123, 'IORegistryEntryChildren': children}
            with patch.object(installer.subprocess, 'run', return_value=SimpleNamespace(stdout=plistlib.dumps([parent]))):
                self.assertEqual(installer.discover('Darwin')[0]['ports'],
                                 {str(r): '/dev/port-role-' + str(r) for r in range(0, count * 2, 2)})
            children[0]['bInterfaceSubClass'] = 6
            with patch.object(installer.subprocess, 'run', return_value=SimpleNamespace(stdout=plistlib.dumps([parent]))):
                self.assertNotIn('0', installer.discover('Darwin')[0]['ports'])
            parent.update(idVendor=0x2e8a, idProduct=0x000f, IORegistryEntryChildren=[])
            with patch.object(installer.subprocess, 'run', return_value=SimpleNamespace(stdout=plistlib.dumps([parent]))):
                found = installer.discover('Darwin')[0]
                self.assertEqual(found['mode'], 'bootsel')
                self.assertEqual(found['ports'], {})

    def test_linux_role_metadata_with_arbitrary_tty_numbers(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            parent = root / '1-2'
            parent.mkdir()
            for name, value in {'idVendor':'cafe','idProduct':'4012','serial':SERIAL}.items():
                (parent / name).write_text(value)
            for role in (0, 2, 4, 6):
                interface = parent / ('1-2:1.' + str(role))
                (interface / 'tty' / ('ttyACM' + str(90 - role))).mkdir(parents=True)
                (interface / 'bInterfaceNumber').write_text(format(role, '02x'))
                for name, value in {'bInterfaceClass':'02','bInterfaceSubClass':'02','bInterfaceProtocol':'00'}.items():
                    (interface / name).write_text(value)
            actual_path = installer.Path
            def selected_path(value):
                return root if value == '/sys/bus/usb/devices' else actual_path(value)
            with patch.object(installer, 'Path', side_effect=selected_path):
                found = installer.discover('Linux')[0]
                self.assertEqual(found['ports'], {str(r): '/dev/ttyACM' + str(90-r) for r in (0,2,4,6)})
            (parent / '1-2:1.6' / 'bInterfaceSubClass').write_text('06')
            with patch.object(installer, 'Path', side_effect=selected_path):
                self.assertNotIn('6', installer.discover('Linux')[0]['ports'])
            shutil.rmtree(parent / '1-2:1.6')
            with patch.object(installer, 'Path', side_effect=selected_path):
                self.assertEqual(set(installer.discover('Linux')[0]['ports']), {'0','2','4'})


class Network:
    def __init__(self, branch='devel', version=None, split=False):
        self.files, self.manifest, self.proof = fixture(branch, version=version, split=split)
        self.branch, self.calls = branch, []
        self.tag = self.manifest['intended_tag']
        self.index = dict(schema='wsprrypico-ci-index/1', repository=installer.REPOSITORY,
                          branch=branch, tag=self.tag, source=self.proof['source'],
                          version=self.proof['version'], run_id=self.proof['run_id'], attempt=self.proof['attempt'],
                          uf2=self.proof['uf2'], manifest_sha256=self.proof['manifest_sha256'])
        assets = dict(self.files, **{'audit.zip': b'audit', 'deployment.zip': b'deployment'})
        self.release = dict(tag_name=self.tag, draft=False, prerelease=installer.version_kind(self.proof['version']) != 'stable',
                            assets=[dict(name=n, state='uploaded', size=len(d), digest='sha256:' + installer.sha(d),
                                         browser_download_url=installer.release_asset_url(self.tag, n))
                                    for n, d in assets.items()])
        for artifact in self.proof['artifacts']:
            next(a for a in self.release['assets'] if a['name'] == artifact['kind'] + '.zip')['digest'] = 'sha256:' + artifact['archive_sha256']
        self.run = dict(id=self.proof['run_id'],repository={'id':42,'full_name':installer.REPOSITORY},
                        workflow_id=7,workflow_url='https://api.github.com/repos/'+installer.REPOSITORY+'/actions/workflows/7',
                        html_url=self.proof['url'],status='completed', conclusion='success', head_sha=self.proof['source'],
                        head_branch=self.tag if version else branch, path='.github/workflows/software-build.yml',
                        head_repository={'id':42,'full_name': installer.REPOSITORY}, event='workflow_dispatch' if version else 'push', run_attempt=1)
        self.jobs = {'total_count': 2, 'jobs': [dict(name='verify', id=self.proof['verify_job']['id'], status='completed', conclusion='success'),
                                              dict(name='publish', id=2, status='completed', conclusion='success')]}
        if split:
            self.jobs['jobs'].extend(dict(name=name, id=identifier, status='completed', conclusion='success')
                                     for identifier, name in enumerate(('host-tests', 'firmware-build'), 64))
            self.jobs['total_count'] = len(self.jobs['jobs'])
        for job in self.jobs['jobs']:
            job.update(run_id=self.proof['run_id'],run_attempt=1,head_sha=self.proof['source'],
                       head_branch=self.run['head_branch'],
                       run_url='https://api.github.com/repos/'+installer.REPOSITORY+'/actions/runs/'+str(self.proof['run_id']),
                       html_url=self.proof['url']+'/job/'+str(job['id']),
                       check_run_url='https://api.github.com/repos/'+installer.REPOSITORY+'/check-runs/'+str(job['id']))
        self.unavailable_run = False

    def api(self, path):
        self.calls.append(path)
        if path == 'releases/tags/ci-' + self.branch:
            return dict(tag_name='ci-' + self.branch, draft=False,
                        body='<!-- wsprrypico-ci-index/1\n' + json.dumps(self.index) + '\n-->')
        if path.startswith('releases/tags/ci-'):
            raise installer.HttpFailure(404)
        if path == 'releases/tags/' + self.tag:
            return self.release
        if path.startswith('actions/workflows/software-build.yml/runs?'):
            return {'workflow_runs': []}
        if path == 'releases/latest':
            if self.release['prerelease'] is False:
                return self.release
            raise installer.HttpFailure(404)
        if path.startswith('git/ref/tags/'):
            return {'object': {'type': 'commit', 'sha': self.proof['source']}}
        if path.startswith('actions/runs/'):
            if path.endswith('per_page=100'):
                return self.jobs
            if self.unavailable_run:
                raise installer.HttpFailure(404)
            return self.run
        raise AssertionError('Unexpected network request: ' + path)

    def get(self, url, limit):
        self.calls.append(url)
        return self.files[installer.urllib.parse.unquote(url.rsplit('/', 1)[1])]


class ManagementSerialAccessTests(unittest.TestCase):
    board = {'serial': SERIAL, 'parent': '3-8', 'mode': 'application',
             'ports': {'4': '/dev/ttyACM2'}}

    def test_erase_serial_permission_failure_explains_repair_before_any_write(self):
        for terminal, human, json_only in ((False, True, True), (False, True, False),
                                            (True, False, False), (True, True, False)):
            with self.subTest(terminal=terminal, human=human, json_only=json_only):
                output = InteractiveSelectionTests.Terminal() if terminal else io.StringIO()
                messages = InteractiveSelectionTests.Terminal()
                denied = PermissionError(installer.errno.EACCES, 'Permission denied', '/dev/ttyACM2')
                arguments = ['erase', '--software-bootsel', '--device', SERIAL,
                             '--board', 'pico2_w', '--yes']
                if terminal and human:
                    arguments += ['--sudo-picotool']
                if json_only:
                    arguments += ['--json-only']
                with contextlib.redirect_stdout(output), contextlib.redirect_stderr(messages), \
                     patch.object(installer.platform, 'system', return_value='Linux'), \
                     patch.object(installer.os, 'geteuid', return_value=1000), \
                     patch.object(installer, 'discover', return_value=[self.board]), \
                     patch.object(installer, 'device_lock', return_value=contextlib.nullcontext()), \
                     patch.object(installer, 'prepare_standalone_picotool', return_value=None), \
                     patch.object(installer.os, 'open', side_effect=denied) as port_open, \
                     patch.object(installer, 'private_directory') as private, \
                     patch.object(installer.Management, 'exchange') as exchange, \
                     patch.object(installer, 'command') as command, \
                     patch.object(installer, 'finish_erase') as erase, \
                     patch.object(installer, 'continue_with_serial_access',
                                  side_effect=installer.Refusal('Automatic repair unavailable')) as repair:
                    code = installer.main(arguments, human=human)
                self.assertEqual(code, 2)
                if terminal and human:
                    repair.assert_called_once()
                    self.assertEqual(output.getvalue(), '')
                    guidance = ' '.join(messages.getvalue().split())
                    self.assertIn('Unable to continue', guidance)
                else:
                    repair.assert_not_called()
                    result = json.loads(output.getvalue())
                    self.assertFalse(result['ok'])
                    self.assertFalse(result['recovery_required'])
                    guidance = result['error']
                for text in ('/dev/ttyACM2', 'ordinary user', '--sudo-picotool',
                             'sudo usermod -aG dialout "$(id -un)"',
                             'Log out completely and log back in', 'newgrp dialout', 'id -nG',
                             'ls -l /dev/ttyACM2', 'Do not run the installer with sudo'):
                    self.assertIn(text, guidance)
                port_open.assert_called_once_with('/dev/ttyACM2',
                    os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
                private.assert_not_called()
                exchange.assert_not_called()
                command.assert_not_called()
                erase.assert_not_called()

    def test_macos_permission_failure_does_not_recommend_linux_groups(self):
        denied = PermissionError(installer.errno.EACCES, 'Permission denied', '/dev/cu.usbmodem-test')
        board = dict(self.board, ports={'4': '/dev/cu.usbmodem-test'})
        with patch.object(installer, 'selected'), \
             patch.object(installer.platform, 'system', return_value='Darwin'), \
             patch.object(installer.os, 'open', side_effect=denied), \
             self.assertRaises(installer.Refusal) as caught:
            with installer.Management(board):
                self.fail('A denied serial port must not open a session')
        message = str(caught.exception)
        self.assertIn('/dev/cu.usbmodem-test', message)
        self.assertIn('Check this serial device\'s permissions', message)
        self.assertNotIn('dialout', message)
        self.assertNotIn('usermod', message)
        self.assertIs(caught.exception.__cause__, denied)

    def test_other_open_errors_keep_the_original_diagnostic(self):
        missing = FileNotFoundError(installer.errno.ENOENT, 'No such file', '/dev/ttyACM2')
        with patch.object(installer, 'selected'), \
             patch.object(installer.os, 'open', side_effect=missing), \
             self.assertRaises(FileNotFoundError) as caught:
            with installer.Management(self.board):
                self.fail('An unavailable serial port must not open a session')
        self.assertIs(caught.exception, missing)

    def test_protected_usb_lock_permission_failure_uses_same_repair_path(self):
        with patch.object(installer.platform, 'system', return_value='Linux'), \
             patch.object(Path, 'mkdir'), patch.object(Path, 'is_symlink', return_value=False), \
             patch.object(installer, 'selected', return_value=self.board), \
             patch.object(installer, 'open_device_lock', side_effect=PermissionError('lock denied')), \
             self.assertRaises(installer.SerialAccessDenied) as caught:
            with installer.device_lock(SERIAL):
                self.fail('A denied lock cannot authorize device access')
        self.assertEqual(caught.exception.port, '/run/lock/wsprrypico')
        self.assertEqual(caught.exception.device, self.board)
        self.assertIn('sudo usermod -aG dialout', str(caught.exception))


class AutomaticSerialAccessTests(unittest.TestCase):
    def setUp(self):
        self.options = SimpleNamespace(device=SERIAL, selected_parent='3-8', sudo_picotool=False, terminal_ui=True,
                                       picotool='/private tool/picotool', state_dir=Path('/tmp/private state'))
        self.denied = installer.SerialAccessDenied('Serial access denied', '/dev/ttyACM2')
        self.retry = installer.SerialAccessRetry(self.options, {'recovery_required': False}, self.denied)
        self.group = SimpleNamespace(gr_gid=20, gr_mem=[])
        self.port = SimpleNamespace(st_mode=stat.S_IFCHR | 0o660, st_gid=20)
        self.user = SimpleNamespace(pw_name='george', pw_gid=1000)
        self.stack = contextlib.ExitStack()
        self.addCleanup(self.stack.close)
        for module, name, value in ((installer.grp, 'getgrnam', self.group),
                                    (installer.os, 'stat', self.port),
                                    (installer.pwd, 'getpwuid', self.user),
                                    (installer.os, 'getuid', 1000), (installer.os, 'geteuid', 1000),
                                    (installer.os, 'getgid', 1000), (installer.os, 'getegid', 1000),
                                    (installer.os, 'getgroups', [1000])):
            self.stack.enter_context(patch.object(module, name, return_value=value))
        self.stack.enter_context(patch.dict(installer.os.environ, {'WSPRRY_PICO_SERIAL_ACCESS_RETRIED': ''}))
        self.stack.enter_context(patch.object(installer.shutil, 'which', side_effect=lambda name, **kw: '/usr/bin/' + name))
        self.messages = self.stack.enter_context(contextlib.redirect_stderr(io.StringIO()))
        self.run = self.stack.enter_context(patch.object(installer.subprocess, 'run',
                                                       return_value=SimpleNamespace(returncode=0)))

    def test_missing_membership_is_added_then_same_installer_runs_as_user(self):
        arguments = ['erase', '--software-bootsel', '--board', 'pico2_w', '--yes',
                     '--state-dir', '/tmp/state with spaces;$(touch injected)']
        self.assertEqual(installer.continue_with_serial_access(self.retry, arguments), 0)
        calls = self.run.call_args_list
        self.assertEqual(calls[0].args[0], ['/usr/bin/sudo', '-v'])
        self.assertIs(calls[0].kwargs['stdin'], subprocess.DEVNULL)
        self.assertEqual(calls[1].args[0], ['/usr/bin/sudo', '-n', '--', '/usr/bin/usermod',
                                         '-aG', 'dialout', '--', 'george'])
        self.assertEqual(calls[2].args[0][:3], ['/usr/bin/sg', 'dialout', '-c'])
        self.assertEqual(shlex.split(calls[2].args[0][3]),
                         ['exec', sys.executable, str(Path(installer.__file__).resolve()),
                          *arguments, '--device', SERIAL])
        self.assertEqual(calls[2].kwargs['env']['WSPRRY_PICO_SERIAL_ACCESS_RETRIED'], '1')
        self.assertEqual(calls[2].kwargs['env']['WSPRRY_PICO_SERIAL_ACCESS_SERIAL'], SERIAL)
        self.assertEqual(calls[2].kwargs['env']['WSPRRY_PICO_SERIAL_ACCESS_PARENT'], '3-8')
        self.assertNotIn('shell', calls[2].kwargs)
        self.assertIn('your user has been added to that group', ' '.join(self.messages.getvalue().split()))

    def test_existing_membership_refreshes_without_sudo_and_preserves_exit_status(self):
        self.group.gr_mem = ['george']
        self.run.return_value.returncode = 3
        self.assertEqual(installer.continue_with_serial_access(self.retry, ['erase']), 3)
        self.run.assert_called_once()
        self.assertEqual(self.run.call_args.args[0][:3], ['/usr/bin/sg', 'dialout', '-c'])

    def test_pending_transaction_resumes_recovery_instead_of_repeating_erase(self):
        self.group.gr_mem = ['george']
        self.options.sudo_picotool = True
        self.retry.result = {'recovery_required': True, 'transaction': '/tmp/private state/transaction.json',
                             'serial': SERIAL}
        installer.continue_with_serial_access(self.retry, ['erase', '--software-bootsel'])
        launch = shlex.split(self.run.call_args.args[0][3])
        self.assertEqual(launch[3:], ['recover', '--transaction', '/tmp/private state/transaction.json',
            '--device', SERIAL, '--board', 'pico2_w', '--yes', '--picotool=/private tool/picotool',
            '--state-dir', '/tmp/private state', '--tool-cleanup', 'ask', '--sudo-picotool'])

    def test_failed_authorization_or_group_update_never_launches_installer(self):
        for codes in ([1], [0, 1]):
            with self.subTest(codes=codes):
                self.run.reset_mock()
                self.run.side_effect = [SimpleNamespace(returncode=code) for code in codes]
                with self.assertRaises(installer.Refusal):
                    installer.continue_with_serial_access(self.retry, ['erase'])
                self.assertEqual(self.run.call_count, len(codes))

    def test_preflight_failure_reuses_cached_public_or_developer_candidate(self):
        self.group.gr_mem = ['george']
        self.options.operation = 'upgrade'
        self.options.branch = 'devel'
        self.options.tool_cleanup = 'keep'
        self.options.installed_bundle = Path('/tmp/original bundle')
        self.options.require_control_sha256 = 'a' * 64
        self.options.replace_unidentified_application = False
        self.retry.result = {'recovery_required': False, 'branch': 'devel',
                             'transaction': '/tmp/candidate/transaction.json'}
        self.retry.bundle_directory = Path('/tmp/candidate')
        for local in (False, True):
            with self.subTest(local=local), patch.object(Path, 'is_file', return_value=local):
                installer.continue_with_serial_access(self.retry, ['upgrade', '--local-build', '/source',
                                                        '--build-dir', '/already-built'])
                launch = shlex.split(self.run.call_args.args[0][3])
                self.assertEqual(launch[3:6], ['upgrade', '--local-bundle' if local else '--bundle', '/tmp/candidate'])
                self.assertNotIn('--local-build', launch)
                self.assertNotIn('--build-dir', launch)
                self.assertIn('/tmp/original bundle', launch)
                self.assertIn('a' * 64, launch)
                self.assertIn('--tool-cleanup', launch)

    def test_relaunched_main_refuses_changed_physical_port_before_work(self):
        with patch.dict(installer.os.environ, {'WSPRRY_PICO_SERIAL_ACCESS_RETRIED': '1',
                'WSPRRY_PICO_SERIAL_ACCESS_SERIAL': SERIAL, 'WSPRRY_PICO_SERIAL_ACCESS_PARENT': '3-8'}), \
             patch.object(installer, 'discover', return_value=[dict(serial=SERIAL, parent='other-port', mode='application')]), \
             patch.object(installer, 'prepare_standalone_picotool') as tool, \
             patch.object(installer, 'erase_transaction') as erase, \
             contextlib.redirect_stdout(io.StringIO()) as output:
            code = installer.main(['erase', '--device', SERIAL, '--board', 'pico2_w', '--yes'])
        self.assertEqual(code, 2)
        self.assertIn('port', json.loads(output.getvalue())['error'].lower())
        tool.assert_not_called()
        erase.assert_not_called()

    def test_non_dialout_device_and_repeat_failure_do_not_change_account(self):
        for fault in ('wrong-group', 'regular-file', 'already-active', 'retry'):
            with self.subTest(fault=fault), contextlib.ExitStack() as stack:
                self.run.reset_mock()
                port = SimpleNamespace(st_mode=stat.S_IFREG if fault == 'regular-file' else stat.S_IFCHR,
                                       st_gid=30 if fault == 'wrong-group' else 20)
                stack.enter_context(patch.object(installer.os, 'stat', return_value=port))
                if fault == 'already-active':
                    stack.enter_context(patch.object(installer.os, 'getgroups', return_value=[20]))
                if fault == 'retry':
                    stack.enter_context(patch.dict(installer.os.environ, {'WSPRRY_PICO_SERIAL_ACCESS_RETRIED': '1'}))
                with self.assertRaises(installer.Refusal):
                    installer.continue_with_serial_access(self.retry, ['erase'])
                self.run.assert_not_called()

    def test_only_owned_lock_directory_can_trigger_group_repair(self):
        self.group.gr_mem = ['george']
        self.retry.denied.port = '/run/lock/wsprrypico'
        for owner, mode in ((0, 0o3770), (1000, 0o3770), (0, 0o777)):
            with self.subTest(owner=owner, mode=mode), \
                 patch.object(installer.os, 'stat', return_value=SimpleNamespace(
                     st_mode=stat.S_IFDIR | mode, st_gid=20, st_uid=owner)):
                self.run.reset_mock()
                if owner == 0 and mode == 0o3770:
                    self.assertEqual(installer.continue_with_serial_access(self.retry, ['erase']), 0)
                    self.run.assert_called_once()
                else:
                    with self.assertRaises(installer.Refusal):
                        installer.continue_with_serial_access(self.retry, ['erase'])
                    self.run.assert_not_called()

    def test_main_releases_resources_before_relaunch(self):
        events = []
        @contextlib.contextmanager
        def transaction_scope():
            try:
                yield
            finally:
                events.append('released')
        def operation(*args, **kwargs):
            with transaction_scope():
                raise self.retry
        def resume(*args):
            self.assertEqual(events, ['released'])
            return 0
        with patch.object(installer, '_main', side_effect=operation), \
             patch.object(installer, 'continue_with_serial_access', side_effect=resume):
            self.assertEqual(installer.main(['erase'], human=True), 0)

    def test_candidate_survives_relaunch_before_any_transaction_exists(self):
        self.retry.candidate = {'local-build.json': b'verified metadata', 'candidate.uf2': b'verified firmware'}
        observed = []
        def resume(retry, argv):
            directory = retry.bundle_directory
            self.assertTrue(directory.is_dir())
            self.assertEqual((directory / 'candidate.uf2').read_bytes(), b'verified firmware')
            self.assertEqual((directory / 'local-build.json').read_bytes(), b'verified metadata')
            observed.append(directory)
            return 0
        # These mocks concern real temporary storage, not a USB path.
        self.stack.close()
        with patch.object(installer, '_main', side_effect=self.retry), \
             patch.object(installer, 'continue_with_serial_access', side_effect=resume):
            self.assertEqual(installer.main(['upgrade'], human=True), 0)
        self.assertFalse(observed[0].exists())

    def test_preflight_candidate_excludes_journal_files_and_still_passes_closed_validation(self):
        self.stack.close()
        files, manifest, _ = fixture()
        self.retry.candidate = files
        self.retry.result = {'recovery_required': False, 'transaction': '/unused/transaction.json'}
        def resume(retry, argv):
            saved = installer.read_bundle(retry.bundle_directory)
            self.assertEqual(set(saved), set(files))
            self.assertNotIn('transaction.json', saved)
            checked, _ = installer.verify_bundle(saved, 'devel')
            self.assertEqual(checked, manifest)
            return 0
        with patch.object(installer, '_main', side_effect=self.retry), \
             patch.object(installer, 'continue_with_serial_access', side_effect=resume):
            self.assertEqual(installer.main(['upgrade'], human=True), 0)

    def test_transaction_failure_releases_tool_before_resuming_exact_transaction(self):
        events = []
        record = {'stage': 'failed', 'recovery_required': True,
                  'serial': SERIAL, 'transaction': '/tmp/private state/transaction.json'}
        manager = SimpleNamespace(cleanup=lambda *a: events.append('cleanup'),
                                  close=lambda: events.append('close'))
        def transaction(args):
            try:
                raise self.denied
            except installer.SerialAccessDenied as error:
                raise installer.TransactionFailure('Serial access denied', record,
                    Path(record['transaction']), error) from error
        def resume(retry, argv):
            self.assertEqual(events, ['cleanup', 'close'])
            self.assertEqual(retry.result['transaction'], record['transaction'])
            self.assertTrue(retry.result['recovery_required'])
            return 0
        output, messages = InteractiveSelectionTests.Terminal(), InteractiveSelectionTests.Terminal()
        with contextlib.redirect_stdout(output), contextlib.redirect_stderr(messages), \
             patch.object(installer.platform, 'system', return_value='Linux'), \
             patch.object(installer, 'prepare_standalone_picotool', return_value=manager), \
             patch.object(installer, 'erase_transaction', side_effect=transaction), \
             patch.object(installer, 'continue_with_serial_access', side_effect=resume):
            code = installer.main(['erase', '--device', SERIAL, '--board', 'pico2_w', '--yes'], human=True)
        self.assertEqual(code, 0)
        self.assertEqual(output.getvalue(), '')

    def test_persistent_postboot_serial_denial_reaches_repair_at_startup_deadline(self):
        with patch.object(installer, 'discover', return_value=[dict(serial=SERIAL, mode='application', parent='3-8')]), \
             patch.object(installer, 'public_snapshot', side_effect=self.denied), \
             patch.object(installer.time, 'monotonic', side_effect=[0, 0, 39.75, 40]), \
             patch.object(installer.time, 'sleep') as sleep, \
             self.assertRaises(installer.SerialAccessDenied) as caught:
            installer.verify_application(self.options, None, {'serial': SERIAL, 'parent': '3-8'},
                                         Path('/tmp/transaction.json'), {}, None)
        self.assertIs(caught.exception, self.denied)
        self.assertEqual(sleep.call_count, 2)

    def test_postboot_denial_does_not_mask_disappearance_or_port_change(self):
        board = dict(serial=SERIAL, mode='application', parent='3-8')
        for devices, message in [([], 'identity/version'), ([dict(board, parent='3-9')], 'device/port changed')]:
            with self.subTest(devices=devices), \
                 patch.object(installer, 'discover', side_effect=[[board], devices]), \
                 patch.object(installer, 'public_snapshot', side_effect=self.denied) as snapshot, \
                 patch.object(installer.time, 'monotonic', side_effect=[0, 0, 39.75, 40]), \
                 patch.object(installer.time, 'sleep'), self.assertRaisesRegex(installer.Refusal, message):
                installer.verify_application(self.options, None, dict(serial=SERIAL, parent='3-8'),
                                             Path('/tmp/transaction.json'), {}, None)
            snapshot.assert_called_once_with(board)

    def test_recovery_lock_failure_keeps_existing_recovery_requirement(self):
        self.stack.close()
        with tempfile.TemporaryDirectory() as name:
            path = Path(name) / 'transaction.json'
            path.write_text('{}')
            output, messages = InteractiveSelectionTests.Terminal(), InteractiveSelectionTests.Terminal()
            def resume(retry, argv):
                self.assertTrue(retry.result['recovery_required'])
                self.assertEqual(retry.result['transaction'], str(path))
                self.assertEqual(retry.result['serial'], SERIAL)
                return 0
            with contextlib.redirect_stdout(output), contextlib.redirect_stderr(messages), \
                 patch.object(installer.os, 'geteuid', return_value=1000), \
                 patch.object(installer.platform, 'system', return_value='Linux'), \
                 patch.object(installer, 'prepare_standalone_picotool', return_value=None), \
                 patch.object(installer, 'recover_transaction', side_effect=self.denied), \
                 patch.object(installer, 'continue_with_serial_access', side_effect=resume):
                code = installer.main(['recover', '--transaction', str(path), '--device', SERIAL,
                                       '--board', 'pico2_w', '--yes'], human=True)
            self.assertEqual(code, 0)

    def test_cancellation_during_relaunch_keeps_recovery_uncertain(self):
        self.group.gr_mem = ['george']
        self.run.side_effect = KeyboardInterrupt
        with self.assertRaises(KeyboardInterrupt):
            installer.continue_with_serial_access(self.retry, ['erase'])
        self.assertTrue(self.retry.result['recovery_required'])


class HttpFailureTests(unittest.TestCase):
    NOW = 1792350000

    def http_error(self, status, headers=None, message='private upstream detail'):
        fields = Message()
        for name, value in (headers or {}).items():
            fields[name] = value
        return installer.urllib.error.HTTPError(installer.API + 'releases/tags/ci-devel', status,
                                                'upstream failure', fields, io.BytesIO(encoded({'message': message})))

    def refusal(self, status, headers=None, message='private upstream detail'):
        with patch.object(installer.urllib.request, 'urlopen', side_effect=self.http_error(status, headers, message)), \
             patch.object(installer.time, 'time', return_value=self.NOW):
            with self.assertRaises(installer.Refusal) as caught:
                installer.resolve(installer.Https(), 'devel')
        return caught.exception

    def test_primary_limit_survives_cli_without_usb_or_secret_details(self):
        failure = self.http_error(403, {'X-RateLimit-Remaining': '0', 'X-RateLimit-Reset': str(self.NOW + 90)},
                                  'API rate limit exceeded for private address; secret-header-value')
        with patch.object(installer.urllib.request, 'urlopen', side_effect=failure) as network, \
             patch.object(installer.time, 'time', return_value=self.NOW), \
             patch.object(installer, 'Picotool', side_effect=AssertionError('USB writer requested')), \
             patch.object(installer, 'Management', side_effect=AssertionError('USB control requested')), \
             contextlib.redirect_stdout(io.StringIO()) as output:
            code = installer.main(['plan', '--branch', 'devel'])
        result = json.loads(output.getvalue())
        self.assertEqual(code, 2)
        self.assertEqual(result['error_code'], 'github_rate_limited')
        self.assertEqual(result['retry_at'], self.NOW + 91)
        self.assertFalse(result['recovery_required'])
        self.assertIn('anonymous API request limit is exhausted (HTTP 403)', result['error'])
        self.assertIn('UTC', result['error'])
        self.assertNotIn('No verified', result['error'])
        self.assertNotIn('private address', output.getvalue())
        self.assertNotIn('secret-header', output.getvalue())
        self.assertEqual(network.call_count, 1)

    def test_retry_after_seconds_and_http_date_are_honored(self):
        date = installer.datetime.fromtimestamp(self.NOW + 125, installer.timezone.utc)
        for status, headers, deadline in [
                (429, {'Retry-After': '120'}, self.NOW + 121),
                (403, {'Retry-After': date.strftime('%a, %d %b %Y %H:%M:%S GMT')}, self.NOW + 126),
                (403, {'X-RateLimit-Remaining':'0','X-RateLimit-Reset':str(self.NOW + 90),'Retry-After':'120'}, self.NOW + 121)]:
            with self.subTest(status=status, headers=headers):
                error = self.refusal(status, headers)
                self.assertIsInstance(error, installer.GitHubRateLimit)
                self.assertEqual(error.details['retry_at'], deadline)

    def test_secondary_limit_without_usable_headers_has_honest_minimum(self):
        for headers in [{}, {'Retry-After':'invalid'}, {'Retry-After':'9' * 200},
                        {'X-RateLimit-Remaining':'0','X-RateLimit-Reset':'-1'},
                        {'Retry-After':'Wed, 01 Jan 2020 00:00:00 GMT'}]:
            with self.subTest(headers=headers):
                error = self.refusal(403, headers, 'You have exceeded a secondary rate limit.')
                self.assertEqual(error.details['retry_at'], self.NOW + 60)
                self.assertIn('no usable retry time', str(error))
                self.assertIn('at least one minute', str(error))
        self.assertIsInstance(self.refusal(429), installer.GitHubRateLimit)

    def test_missing_bookmark_is_distinct_from_permissions_server_and_connectivity(self):
        self.assertIn('No verified devel', str(self.refusal(404)))
        for status in [401, 403, 500, 503]:
            with self.subTest(status=status):
                error = self.refusal(status)
                self.assertIsInstance(error, installer.HttpFailure)
                self.assertEqual(error.status, status)
                self.assertNotIn('No verified', str(error))
        with patch.object(installer.urllib.request, 'urlopen', side_effect=installer.urllib.error.URLError('private detail')):
            with self.assertRaisesRegex(installer.Refusal, 'check connectivity'):
                installer.resolve(installer.Https(), 'devel')

    def test_limit_at_release_or_live_provenance_is_not_replaced(self):
        for fail_at in ['releases/tags/v', 'actions/runs/']:
            net = Network()
            api = net.api
            error = installer.GitHubRateLimit(403, {'X-RateLimit-Remaining':'0','X-RateLimit-Reset':str(int(installer.time.time()) + 60)})
            def request(path):
                if path.startswith(fail_at):
                    raise error
                return api(path)
            with patch.object(net, 'api', side_effect=request), self.assertRaises(installer.GitHubRateLimit) as caught:
                installer.resolve(net, 'devel')
            self.assertIs(caught.exception, error)

    def test_additional_run_limit_keeps_verified_image_and_retry_guidance(self):
        error = installer.GitHubRateLimit(429, {'Retry-After':'60'})
        with patch.object(Network, 'api', side_effect=error):
            result = installer.recent_ci(Network(), 'devel', {})
        self.assertFalse(result['available'])
        self.assertEqual(result['error_code'], 'github_rate_limited')
        self.assertEqual(result['retry_at'], error.details['retry_at'])
        self.assertEqual(result['reason'], str(error))
        wrapped = installer.TransactionFailure(str(error), {'recovery_required':True}, Path('/private/transaction'), error)
        self.assertEqual(wrapped.details, error.details)


class InstallerTests(unittest.TestCase):
    def test_prepared_release_resolves_after_original_publish_was_skipped(self):
        net = Network()
        net.jobs['jobs'][1]['conclusion'] = 'skipped'
        with self.assertRaises(installer.Refusal):
            installer.resolve(net)
        record = dict(packet_sha256=installer.public_packet_sha(net.release),
                      source=net.proof['source'],build_run=net.proof['run_id'],
                      build_attempt=1,tag=net.tag,
                      publishers=[dict(run_id=90,attempt=1,source='b'*40)])
        net.release['body'] = ('<!-- '+installer.PREPARED_MARKER+'\n'+json.dumps(record)+'\n-->')
        run = copy.deepcopy(net.run)
        run.update(id=90,head_sha='b'*40,head_branch='devel',event='workflow_dispatch',
                   path='.github/workflows/publish-prepared.yml',
                   html_url='https://github.com/'+installer.REPOSITORY+'/actions/runs/90',
                   display_title='Prepared firmware '+record['packet_sha256']+' (publish)')
        jobs=copy.deepcopy(net.jobs)
        for index,job in enumerate(jobs['jobs']):
            job.update(id=90+index,name='validate' if index==0 else 'publish',
                       conclusion='skipped' if index==0 else 'success',
                       run_id=90,head_sha='b'*40,head_branch='devel',
                       run_url='https://api.github.com/repos/'+installer.REPOSITORY+'/actions/runs/90',
                       html_url=run['html_url']+'/job/'+str(90+index),
                       check_run_url='https://api.github.com/repos/'+installer.REPOSITORY+'/check-runs/'+str(90+index))
        original=net.api
        def api(path):
            if path.startswith('actions/runs/90/'):
                return jobs if '/jobs?' in path else run
            return original(path)
        net.api=api
        self.assertEqual(installer.resolve(net)[1]['source']['revision'],net.proof['source'])
        for conclusion in ('failure','skipped'):
            jobs['jobs'][1]['conclusion']=conclusion
            with self.assertRaises(installer.PublicationPending):installer.resolve(net)
        jobs['jobs'][1]['conclusion']='success'
        run['head_repository']['full_name']='foreign/repository'
        with self.assertRaises(installer.Refusal):installer.resolve(net)

    def test_saved_dial_semantics_are_exact_and_independent(self):
        snapshot = dict(config={'config':{'station':{'callsign':'K1ABC'}}},
                        progress={'fields':{},'draft_revision':'17'},
                        hostname={'saved':'pico.local'}, frequency={'frequency_hz':3568737},
                        calibration={'saved':{'manual_ppm':'-3.470'}},
                        status={'standalone':{'watermark_utc_ns':'1800000000000000000','suspended':True}})
        before = installer.saved_semantics(snapshot)
        self.assertEqual(before['frequency'],3568737)
        self.assertEqual(before,installer.saved_semantics(copy.deepcopy(snapshot)))
        for wrong in (3570237,3568737000000000,None):
            changed=copy.deepcopy(snapshot);changed['frequency']['frequency_hz']=wrong
            self.assertNotEqual(before,installer.saved_semantics(changed))

    def test_station_free_drive_settings_remain_upgradeable_without_clearing_stop(self):
        snapshot = dict(config={'config':{'enabled':False,'gpio_drive_ma':8,
                            'station':{'callsign':'','locator':'','power_dbm':0}}},
                        progress={'fields':{},'draft_revision':'0'},hostname={'saved':None},
                        frequency={'frequency_hz':None},calibration={'saved':None},
                        status={'job':dict(state='empty',output_active=False,owner_id=None),
                                'standalone':dict(suspended=True,watermark_utc_ns='0')})
        installer.admit_snapshot(snapshot)
        with self.assertRaisesRegex(installer.Refusal, 'cannot read station-independent'):
            installer.admit_saved_grid_storage(snapshot, b'old firmware')
        installer.admit_saved_grid_storage(snapshot, b'WsprryPico station-independent GPIO drive settings\0')
        before=installer.saved_semantics(snapshot)
        assert before['suspended'] is True
        changed=copy.deepcopy(snapshot); changed['status']['standalone']['suspended']=False
        self.assertNotEqual(before,installer.saved_semantics(changed))
        for mutation in ({'callsign':'AA0NT'}, {'locator':'EM18'}, {'power_dbm':True}, {'power_dbm':1}, {'extra':0}):
            changed=copy.deepcopy(snapshot); changed['config']['config']['station'].update(mutation)
            with self.assertRaises(installer.Refusal):installer.admit_snapshot(changed)
        for mutation in ({'enabled':True}, {'gpio_drive_ma':True}, {'gpio_drive_ma':6}):
            changed=copy.deepcopy(snapshot); changed['config']['config'].update(mutation)
            with self.assertRaises(installer.Refusal):installer.admit_snapshot(changed)
        for mutation in ({'state':'running'},{'output_active':True},{'owner_id':'owned'}):
            changed=copy.deepcopy(snapshot); changed['status']['job'].update(mutation)
            with self.assertRaises(installer.Refusal):installer.admit_snapshot(changed)

    def test_message_schedule_preservation_and_update_admission(self):
        snapshot = dict(config={'config':None},progress={'fields':{},'draft_revision':'0'},
                        hostname={'saved':None},frequency={'frequency_hz':None},calibration={'saved':None},
                        status={'job':dict(state='empty',output_active=False,owner_id=None),
                                'standalone':dict(suspended=False,watermark_utc_ns='0')})
        installer.admit_snapshot(snapshot)  # Legacy firmware has no message profile.
        legacy = installer.saved_semantics(snapshot)
        snapshot['message_schedule'] = dict(schema='transmitter-message-schedule/1',state='paused',
                                           pause_pending=False,saved={'enabled':False,'message':{'message':'E'}})
        installer.admit_snapshot(snapshot)
        self.assertNotEqual(legacy,installer.saved_semantics(snapshot))
        for change in ({'state':'waiting'}, {'pause_pending':True}, {'state':'recovery_required'},
                       {'saved':{'enabled':True}}, {'schema':'future/2'}):
            changed=copy.deepcopy(snapshot);changed['message_schedule'].update(change)
            with self.assertRaises(installer.Refusal):installer.admit_snapshot(changed)

    def test_explicit_beta_final_metadata_and_stable_selection_keep_canonical_provenance(self):
        for version in ('1.0.0-beta.1','1.0.0','1.0.0+build.001'):
            for branch in ('main','devel'):
                with self.subTest(version=version,branch=branch):
                    net=Network(branch,version)
                    _,manifest,image=installer.resolve(net,branch,version)
                    self.assertEqual(manifest['firmware_version'],version)
                    self.assertEqual(len(image),512)
                    self.assertFalse(any('releases/tags/ci-' in c for c in net.calls))
                    self.assertEqual(installer.resolve_installed(net,version)[1]['firmware_version'],version)
                    net.unavailable_run=True
                    self.assertEqual(installer.resolve(net,branch,version)[2],image)
                    if installer.version_kind(version)=='stable':
                        self.assertEqual(installer.resolve(net,branch,stable=True)[1]['firmware_version'],version)

    def test_release_misclassification_tag_swap_preview_and_failed_jobs_refuse_before_usb(self):
        for mutation in ('classification','tag','source','job','skipped','event','event-swap','branch'):
            net=Network(version='1.0.0-beta.1')
            if mutation=='classification':net.release['prerelease']=False
            if mutation=='tag':net.release['tag_name']='v1.0.0'
            if mutation=='source':net.run['head_sha']='a'*40
            if mutation=='job':net.jobs['jobs'][1]['conclusion']='failure'
            if mutation=='skipped':net.jobs['jobs'][1]['conclusion']='skipped'
            if mutation=='event':net.run['event']='pull_request'
            if mutation=='event-swap':net.run['event']='push'
            if mutation=='branch':net.run['head_branch']='devel'
            with self.subTest(mutation=mutation),patch.object(installer,'discover',side_effect=AssertionError('USB opened')):
                with self.assertRaises(installer.Refusal):installer.resolve(net,version='1.0.0-beta.1')

    def test_tag_movement_during_release_download_refuses_before_usb(self):
        net=Network(version='1.0.0-beta.1')
        original=net.api
        reads=0
        def api(path):
            nonlocal reads
            if path=='git/ref/tags/'+net.tag:
                reads+=1
                if reads>1:return {'object':{'type':'commit','sha':'a'*40}}
            return original(path)
        with patch.object(net,'api',side_effect=api),patch.object(installer,'discover',side_effect=AssertionError('USB opened')):
            with self.assertRaisesRegex(installer.Refusal,'tag changed during download'):
                installer.resolve(net,version='1.0.0-beta.1')

    def test_build_metadata_uses_github_encoded_tag_and_asset_components(self):
        version='1.0.0+build.001'
        tag='v'+version
        name=f'WsprryPico-{version}-pico2_w.uf2'
        expected=installer.DOWNLOAD+'v1.0.0%2Bbuild.001/WsprryPico-1.0.0%2Bbuild.001-pico2_w.uf2'
        self.assertEqual(installer.release_asset_url(tag,name),expected)
        net=Network(version=version)
        installer.resolve(net,version=version)
        self.assertIn(expected,net.calls)
        net.release['assets'][0]['browser_download_url']=installer.DOWNLOAD+tag+'/'+net.release['assets'][0]['name']
        with self.assertRaisesRegex(installer.Refusal,'public asset'):
            installer.resolve(net,version=version)

    def test_beta_and_final_preserving_upgrade_and_recovery(self):
        self.upgrade_transaction(version='1.0.0-beta.1',programming_recovery=True)
        self.upgrade_transaction(version='1.0.0',old_version='1.0.0-beta.1',programming_recovery=True)

    def test_public_bundles_on_both_branches(self):
        for branch in ('main', 'devel'):
            for split in (False, True):
                with self.subTest(branch=branch, split=split):
                    net = Network(branch, split=split)
                    files, manifest, image = installer.resolve(net, branch)
                    self.assertEqual(image, b'A' * 256 + b'B' * 256)
                    self.assertEqual(manifest['workflow']['ref'], 'refs/heads/' + branch)
                    self.assertEqual(sum(c.startswith('releases/tags/ci-') for c in net.calls), 1)

    def test_split_publication_refuses_missing_stale_or_skipped_stage_jobs(self):
        for mode in ('missing', 'trimmed', 'stale', 'skipped'):
            net = Network(split=True)
            if mode in ('missing', 'trimmed'):
                del net.jobs['jobs'][-(1 if mode == 'missing' else 2):]
                net.jobs['total_count'] = len(net.jobs['jobs'])
            elif mode == 'stale':
                net.jobs['jobs'][-1]['run_attempt'] += 1
            else:
                net.jobs['jobs'][-1]['conclusion'] = 'skipped'
            with self.subTest(mode=mode), self.assertRaises(installer.Refusal):
                installer.resolve(net, 'devel')

    def test_default_devel_does_not_substitute_main(self):
        net = Network('main')
        with self.assertRaisesRegex(installer.Refusal, 'No verified devel'):
            installer.resolve(net)
        self.assertEqual(net.calls, ['releases/tags/ci-devel'])

    def test_explicit_version_does_not_read_bookmark(self):
        net = Network()
        installer.resolve(net, 'devel', net.proof['version'])
        self.assertFalse(any(c.startswith('releases/tags/ci-') for c in net.calls))

    def test_cross_branch_metadata_refused(self):
        net = Network()
        net.index['branch'] = 'main'
        with self.assertRaises(installer.Refusal):
            installer.resolve(net, 'devel')

    def test_bad_run_jobs_receipt_assets_and_bookmark_refuse(self):
        changes = [lambda n: n.run.update(conclusion='failure'),
                   lambda n: n.run.update(status='in_progress'),
                   lambda n: n.run.update(event='pull_request'),
                   lambda n: n.run.update(head_repository={'full_name': 'attacker/fork'}),
                   lambda n: n.jobs['jobs'][1].update(conclusion='skipped'),
                   lambda n: n.jobs['jobs'][0].update(id=0),
                   lambda n: n.release.update(prerelease=False),
                   lambda n: n.release['assets'].pop(),
                   lambda n: n.release['assets'].append(copy.deepcopy(n.release['assets'][0])),
                   lambda n: n.files.update({'SHA256SUMS': b'partial download'}),
                   lambda n: n.index.update(manifest_sha256='0' * 64),
                   lambda n: n.release['assets'][0].update(browser_download_url='https://attacker.invalid/payload')]
        for change in changes:
            net = Network()
            change(net)
            with self.subTest(change=change), self.assertRaises(installer.Refusal):
                installer.resolve(net, 'devel')

    def test_live_workflow_and_job_provenance_refuse_substitutions(self):
        mutations = [lambda n: n.run.update(id=2), lambda n: n.run.update(workflow_id=True),
                     lambda n: n.run.update(workflow_url='https://attacker.invalid'),
                     lambda n: n.run.update(repository={'id':43,'full_name':installer.REPOSITORY}),
                     lambda n: n.run.update(html_url='https://attacker.invalid')]
        for field, wrong in (('id', True), ('run_id', 2), ('run_attempt', 2), ('head_sha', 'b'*40),
                             ('head_branch', 'main'), ('run_url', 'https://attacker.invalid'),
                             ('html_url', 'https://attacker.invalid'), ('check_run_url', 'https://attacker.invalid')):
            mutations.append(lambda n, field=field, wrong=wrong: n.jobs['jobs'][0].update({field:wrong}))
        mutations.append(lambda n: n.jobs['jobs'][1].update(n.jobs['jobs'][0],name='publish'))
        for change in mutations:
            net = Network()
            change(net)
            with self.subTest(change=change), self.assertRaisesRegex(installer.Refusal, 'provenance'):
                installer.resolve(net, 'devel')

    def test_preserved_receipt_after_actions_expiry(self):
        net = Network()
        net.unavailable_run = True
        _, _, image = installer.resolve(net, 'devel')
        self.assertEqual(len(image), 512)

    def test_malformed_json_and_duplicate_fields(self):
        for data in (b'{"schema":1,"schema":1}', b'{"x":NaN}', b'\xff'):
            with self.assertRaises(installer.Refusal):
                installer.decode(data)

    def test_manifest_canonical_schema_and_storage_versions(self):
        files, manifest, _ = fixture()
        for change in (lambda m: m.update(schema_version=1),
                       lambda m: m['firmware'].update(board='pico_w'),
                       lambda m: m['firmware'].update(role='inhibited'),
                       lambda m: m['update'].update(application_end='10400000'),
                       lambda m: m['checks'].update(failed=1),
                       lambda m: m['source'].update(clean=False),
                       lambda m: m.update(unknown='field')):
            other = copy.deepcopy(manifest)
            change(other)
            with self.assertRaises(installer.Refusal):
                installer.verify_bundle(dict(files, **{'release-manifest.json': encoded(other)}), 'devel')

    def test_uf2_unknown_flags_family_alias_wrap_and_numbering(self):
        payload = uf2()
        for offset, value in ((512 + 8, 0x2001), (512 + 12, 0x103EDFFF),
                              (512 + 12, 0x103EE000), (512 + 12, 0x11300000),
                              (512 + 12, 0xFFFFFF00), (512 + 28, 0xE48BFF56),
                              (1024 + 20, 0), (24, 3), (288, 0)):
            changed = bytearray(payload)
            struct.pack_into('<I', changed, offset, value)
            with self.subTest(offset=offset, value=value), self.assertRaises(installer.Refusal):
                installer.uf2_blocks(changed, 0x103EE000)
        for data in (payload[:-1], payload[512:], b''):
            with self.assertRaises(installer.Refusal):
                installer.uf2_blocks(data, 0x103EE000)

    def test_cli_plan_uses_devel_and_never_usb_or_tool(self):
        net = Network('devel')
        with patch.object(installer, 'Https', return_value=net), \
             patch.object(installer, 'discover', side_effect=AssertionError('USB opened')), \
             patch.object(installer, 'Picotool', side_effect=AssertionError('Tool opened')), \
             contextlib.redirect_stdout(io.StringIO()) as output:
            self.assertEqual(installer.main(['plan']), 0)
        self.assertEqual(json.loads(output.getvalue())['branch'], 'devel')

    def test_programming_requires_device_and_operation_confirmation(self):
        net = Network('devel')
        with patch.object(installer, 'Https', return_value=net), \
             patch.object(installer, 'Picotool', side_effect=AssertionError('Programming attempted')), \
             contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(installer.main(['install']), 2)

    def test_success_and_failure_results_use_public_result_schema(self):
        net = Network('devel')
        record = dict(schema='wsprrypico-usb-transaction/1', stage='failed', recovery_required=True)
        for failure in (False, True):
            with patch.object(installer, 'Https', return_value=net), \
                 patch.object(installer, 'selected', return_value=dict(serial=SERIAL, mode='bootsel', parent='1-1.3')), \
                 patch.object(installer, 'transaction', side_effect=installer.TransactionFailure('fixture', record, Path('/private/fixture')) if failure else None,
                              return_value=dict(record, stage='complete')), \
                 contextlib.redirect_stdout(io.StringIO()) as output:
                code = installer.main(['install', '--device', SERIAL, '--yes', '--board', 'pico2_w'])
            value = json.loads(output.getvalue())
            self.assertEqual(value['schema'], 'wsprrypico-usb-result/1')
            self.assertEqual(value['ok'], not failure)
            self.assertEqual(code, 3 if failure else 0)

    def test_selectors_are_not_silently_ignored(self):
        for choice in (['--version','0.1.0-ci.2.1'], ['--stable'], ['--local-bundle','other']):
            with patch.object(installer, 'Https', side_effect=AssertionError('network requested')), contextlib.redirect_stdout(io.StringIO()) as out:
                self.assertEqual(installer.main(['plan','--bundle','fixture',*choice]),2)
            self.assertIn('cannot be combined', json.loads(out.getvalue())['error'])

    def test_no_stable_release_never_substitutes_ci(self):
        net=Network()
        with self.assertRaises(installer.Refusal): installer.resolve(net,'devel',stable=True)
        self.assertEqual(net.calls,['releases/latest'])

    def test_developer_build_failure_never_selects_an_alternate_image(self):
        with patch.object(installer,'build_local',side_effect=installer.Refusal('compiler failed')), \
             patch.object(installer,'resolve',side_effect=AssertionError('fallback selected')), \
             contextlib.redirect_stdout(io.StringIO()) as out:
            self.assertEqual(installer.main(['plan','--local-build','source','--build-dir','new']),2)
        self.assertIn('compiler failed',json.loads(out.getvalue())['error'])

    def test_modern_upgrade_and_same_boot_recovery_preserve_all_banks(self):
        self.upgrade_transaction()

    def test_first_upgrade_completes_when_reconnected_serial_permissions_settle(self):
        self.upgrade_transaction(reconnect_denials=2)

    def test_postboot_semantic_mismatch_never_releases_maintenance(self):
        self.upgrade_transaction(mismatch=True)

    def test_faulted_postboot_never_releases_maintenance(self):
        self.upgrade_transaction(fault=True)

    def test_explicit_maintenance_decline_needs_no_programming_recovery(self):
        self.upgrade_transaction(declined=True)

    def test_old_provenance_outage_leaves_application_untouched(self):
        self.upgrade_transaction(old_network_failure=True)

    def test_repeated_application_read_failures_remain_recoverable(self):
        self.upgrade_transaction(recovery_retries=True)

    def test_completed_bootsel_recovery_remains_repeatable_in_application(self):
        self.upgrade_transaction(programming_recovery=True)

    def test_legacy_migration_waits_then_preserves_settings_and_finishes(self):
        self.upgrade_transaction(migration=True)

    def test_migration_failure_paths_never_authorize_a_write(self):
        for failure in ('enabled', 'busy', 'not_bootsel', 'wrong_port', 'backup', 'old_image', 'snapshot', 'old_bundle'):
            with self.subTest(failure=failure):
                self.upgrade_transaction(migration=True, migration_failure=failure)

    def test_legacy_migration_semantic_mismatch_keeps_verification_hold(self):
        self.upgrade_transaction(migration=True, mismatch=True)

    def test_legacy_migration_reserved_readback_mismatch_never_boots(self):
        self.upgrade_transaction(migration=True, migration_failure='reserved')

    def test_unchanged_refusals_have_bounded_expiring_history(self):
        with tempfile.TemporaryDirectory() as temporary:
            root=Path(temporary)
            for index in range(10):
                directory=root/(SERIAL+'-'+str(index));directory.mkdir()
                (directory/'transaction.json').write_bytes(encoded(dict(schema='wsprrypico-usb-transaction/1',
                    serial=SERIAL,stage='failed',failure_stage='maintenance_refused',recovery_required=False)))
                os.utime(directory,(1_000_000+index,1_000_000+index))
            with patch.object(installer.time,'time',return_value=1_000_100):installer.prune_transactions(root)
            self.assertEqual({p.name for p in root.iterdir()},{SERIAL+'-'+str(i) for i in range(2,10)})
            with patch.object(installer.time,'time',return_value=2_000_000):installer.prune_transactions(root)
            self.assertEqual(list(root.iterdir()),[])

    def test_unresolved_recovery_is_retained_at_capacity(self):
        with tempfile.TemporaryDirectory() as temporary:
            root=Path(temporary)
            for index in range(8):
                directory=root/(SERIAL+'-'+str(index));directory.mkdir()
                (directory/'transaction.json').write_bytes(encoded(dict(schema='wsprrypico-usb-transaction/1',
                    serial=SERIAL,stage='failed',recovery_required=True)))
                os.utime(directory,(1,1))
            with self.assertRaisesRegex(installer.Refusal,'Eight unresolved'):installer.prune_transactions(root)
            self.assertEqual(len(list(root.iterdir())),8)

    def test_atomic_state_write_failure_preserves_old_record_and_retries(self):
        with tempfile.TemporaryDirectory() as temporary:
            path=Path(temporary)/'transaction.json';path.write_bytes(b'old record')
            with patch.object(installer.os,'replace',side_effect=OSError('disk failure')):
                with self.assertRaises(OSError):installer.save_json(path,{'stage':'new'})
            self.assertEqual(path.read_bytes(),b'old record')
            self.assertEqual(list(path.parent.iterdir()),[path])
            installer.save_json(path,{'stage':'retried'})
            self.assertEqual(json.loads(path.read_bytes()),{'stage':'retried'})

    def test_private_path_traversal_symlink_git_and_web_roots_refuse(self):
        escaped=Path.home()/'.local/state/wsprrypico-usb/../../../outside'
        with self.assertRaisesRegex(installer.Refusal,'traversal'):installer.private_directory(escaped)
        with tempfile.TemporaryDirectory() as temporary:
            home=Path(temporary).resolve()
            with patch.object(Path,'home',return_value=home):
                root=installer.private_directory(home/'.local/state/wsprrypico-usb')
                self.assertEqual(root.stat().st_mode&0o777,0o700)
                (root/'redirect').symlink_to(home,target_is_directory=True)
                with self.assertRaises(installer.Refusal):installer.private_directory(root/'redirect/private')
                with self.assertRaises(installer.Refusal):installer.private_directory(root/'www/private')
                (root/'.git').write_text('fixture')
                with self.assertRaises(installer.Refusal):installer.private_directory(root/'inside')

    def test_exact_selected_and_historical_receipt_preservation_boundaries(self):
        for end,boundary in [('103ec000',0x3ec000),('103ee000',0x3ee000),('103f0000',0x3f0000)]:
            manifest={'update':{'application_end':end}}
            self.assertEqual(installer.preserved_start(manifest),boundary)
            if end!='103ec000':self.assertEqual(installer.preserved_start(manifest,{'installer_version':'0.2.1'}),0x3ee000)
        with self.assertRaises(installer.Refusal):installer.preserved_start({'update':{'application_end':'103ed000'}})

    def test_engineering_linked_identity_is_explicit_and_cannot_be_normal(self):
        tool=SimpleNamespace(path='/fixture/picotool')
        manifest={'developer_variant':'si5351-engineering','firmware_version':'0.0.0-devel',
                  'source':{'revision':'a'*40,'identity':'a'*12}}
        linked=' name: WsprryPico-Si5351Engineering\n version: 0.0.0-devel\n description: Standalone PIO/DMA RF '+('a'*12)+'\n pico_board: pico2_w\n target chip: RP2350\n'
        with patch.object(installer,'command',return_value=linked):
            installer.verify_linked_identity(tool,'firmware.uf2',manifest)
            with self.assertRaises(installer.Refusal):
                installer.verify_linked_identity(tool,'firmware.uf2',{**manifest,'developer_variant':'normal'})

    def test_normal_signal_layout_is_closed(self):
        data = bytearray(uf2())
        data[544:800] = b'WsprryPico USB maintenance 1 postboot verification 1'.ljust(256, b'\0')
        data = bytes(data)
        asset = {'path': 'WsprryPico-0.0.0-devel-pico2_w.uf2', 'bytes': len(data), 'sha256': installer.sha(data)}
        meta = {'schema': 'wsprrypico-local-build/4', 'board': 'pico2_w', 'variant': 'normal',
                'version': '0.0.0-devel', 'usb_update_contract': 4, 'application_end': '103da000',
                'source': {'revision': 'a'*40, 'identity': 'a'*12, 'dirty': False, 'inputs_sha256': 'b'*64},
                'uf2': asset}

        def verify(**changes):
            return installer.verify_local({'local-build.json': encoded({**meta, **changes}), asset['path']: data})

        manifest, _ = verify()
        self.assertEqual(installer.preserved_start(manifest), installer.SIGNAL_START)
        engineering, _ = verify(variant='si5351-engineering')
        self.assertEqual(engineering['developer_variant'], 'si5351-engineering')
        self.assertEqual(installer.preserved_start(engineering), installer.SIGNAL_START)
        inhibited, _ = verify(variant='inhibited')
        self.assertEqual(inhibited['developer_variant'], 'inhibited')
        self.assertEqual(installer.preserved_start(inhibited), installer.SIGNAL_START)
        for variant in ('inhibit', 'si5351-automatic'):
            with self.assertRaises(installer.Refusal):
                verify(variant=variant)
        for key, value in [('schema', 'wsprrypico-local-build/3'), ('schema', 'wsprrypico-local-build/5'),
                           ('usb_update_contract', 3), ('usb_update_contract', 5), ('usb_update_contract', 4.0),
                           ('application_end', '103ea000'), ('extra', True)]:
            with self.subTest(key=key, value=value), self.assertRaises(installer.Refusal):
                verify(**{key: value})

    def test_contract_two_inhibited_bundle_and_closed_shape(self):
        data=bytearray(uf2());tag=b'WsprryPico USB maintenance 1 postboot verification 1'
        data[544:800]=tag.ljust(256,b'\0');data=bytes(data)
        asset={'path':'WsprryPico-0.0.0-devel-pico2_w.uf2','bytes':len(data),'sha256':installer.sha(data)}
        meta={'schema':'wsprrypico-local-build/2','board':'pico2_w','variant':'inhibited','version':'0.0.0-devel',
              'source':{'revision':'a'*40,'identity':'a'*12,'dirty':False,'inputs_sha256':'b'*64},
              'usb_update_contract':2,'application_end':'103ec000','uf2':asset}
        files={'local-build.json':encoded(meta),asset['path']:data}
        self.assertEqual(installer.verify_local(files)[0]['update']['application_end'],'103ec000')
        engineering=copy.deepcopy(meta);engineering['variant']='si5351-engineering'
        self.assertEqual(installer.verify_local({**files,'local-build.json':encoded(engineering)})[0]['developer_variant'],'si5351-engineering')
        engineering['variant']='si5351-automatic'
        with self.assertRaises(installer.Refusal):installer.verify_local({**files,'local-build.json':encoded(engineering)})
        for key,value in [('schema','wsprrypico-local-build/1'),('usb_update_contract',1),('application_end','103ee000'),('extra',True)]:
            bad=dict(meta);bad[key]=value
            with self.assertRaises(installer.Refusal):installer.verify_local({**files,'local-build.json':encoded(bad)})

    def test_developer_metadata_shape_and_types_precede_field_access_for_both_contracts(self):
        for version,end in ((1,'103f0000'),(2,'103ec000')):
            meta={'schema':f'wsprrypico-local-build/{version}','board':'pico2_w','variant':'normal','version':'0.0.0-devel',
                  'source':{'revision':'a'*40,'identity':'a'*12,'dirty':False,'inputs_sha256':'b'*64},
                  'usb_update_contract':version,'application_end':end,
                  'uf2':{'path':'WsprryPico-0.0.0-devel-pico2_w.uf2','bytes':512,'sha256':'c'*64}}
            invalid=[]
            for key,value in (('source',[]),('uf2',None),('extra',True),('usb_update_contract',True)):
                bad=copy.deepcopy(meta);bad[key]=value;invalid.append(bad)
            for key in ('revision','identity','inputs_sha256'):
                bad=copy.deepcopy(meta);bad['source'][key]=7;invalid.append(bad)
            bad=copy.deepcopy(meta);del bad['source']['revision'];invalid.append(bad)
            bad=copy.deepcopy(meta);bad['uf2']['bytes']=True;invalid.append(bad)
            for bad in invalid:
                with self.subTest(contract=version,metadata=bad),self.assertRaises(installer.Refusal):
                    installer.verify_local({'local-build.json':encoded(bad)})

    def test_local_identity_outlives_secret_backup_retention(self):
        data=bytearray(uf2());tag=b'WsprryPico USB maintenance 1 postboot verification 1'
        data[544:800]=tag.ljust(256,b'\0');data=bytes(data)
        asset={'path':'WsprryPico-0.0.0-devel-pico2_w.uf2','bytes':len(data),'sha256':installer.sha(data)}
        meta={'schema':'wsprrypico-local-build/1','board':'pico2_w','variant':'normal','version':'0.0.0-devel',
              'source':{'revision':'a'*40,'identity':'a'*12,'dirty':False,'inputs_sha256':'b'*64},
              'usb_update_contract':1,'application_end':'103f0000','uf2':asset}
        files={'local-build.json':encoded(meta),asset['path']:data}
        manifest,image=installer.verify_local(files)
        with tempfile.TemporaryDirectory() as temporary:
            root=Path(temporary);directory=root/(SERIAL+'-complete');directory.mkdir()
            for name,value in files.items():(directory/name).write_bytes(value)
            record={'schema':'wsprrypico-usb-transaction/1','serial':SERIAL,'uf2_sha256':asset['sha256'],'stage':'complete','recovery_required':False}
            (directory/'transaction.json').write_bytes(encoded(record))
            installer.remember_local(directory,record)
            os.utime(directory,(1,1));installer.prune_transactions(root)
            self.assertFalse(directory.exists())
            flash=image+b'\xff'*(installer.FLASH_SIZE-len(image))
            result=installer.installed_local(root,SERIAL,{'source_revision':'a'*12},flash)
            self.assertEqual(result[2],image)
            with self.assertRaises(installer.Refusal):installer.installed_local(root,'0'*16,{'source_revision':'a'*12},flash)
            self.assertNotIn('backup',next(root.glob('.local-reference-*.json')).read_text())

    def test_direct_upgrade_takes_only_postboot_snapshot(self):
        self.upgrade_transaction(direct="flash")

    def test_direct_upgrade_binds_prior_snapshot_and_releases_verification(self):
        self.upgrade_transaction(direct="retained")

    def test_direct_admission_checks_application_reserved_and_history_independently(self):
        before = bytes(installer.FLASH_SIZE)
        manifest = {'update': {'application_end': '103ea000'}}
        prior = {'protect_history': True}
        installer.save_upgrade_backup(prior, manifest, before)
        installer.check_direct_flash(before, before[:32], manifest, prior)
        for offset in (0, installer.HISTORY_START, installer.HISTORY_END):
            with self.subTest(offset=offset):
                changed = bytearray(before)
                changed[offset] ^= 1
                with self.assertRaises(installer.Refusal):
                    installer.check_direct_flash(bytes(changed), before[:32], manifest, prior)

    def upgrade_transaction(self,mismatch=False,fault=False,declined=False,old_network_failure=False,recovery_retries=False,programming_recovery=False,migration=False,migration_failure=None,version=None,old_version=None,direct=False,reconnect_denials=0):
        files,manifest,_=fixture(modern=True,version=version); image=b'A'*256+b'B'*256
        old_files,old_manifest,_=fixture(modern=True,version=old_version) if old_version else fixture() if migration else (files,manifest,None)
        before=bytearray(b'\xff'*installer.FLASH_SIZE);before[:len(image)]=image
        for offset in range(installer.PERSISTENT_START,installer.FLASH_SIZE,4096):before[offset+17]=71
        original=bytes(before); commands=[]; phase=['application','verification']; snapshots=[0]
        if direct:
            phase[0] = 'bootsel'
            manifest['update']['application_end'] = '103ea000'
        board=lambda:dict(serial=SERIAL,parent='changed' if migration_failure=='wrong_port' and phase[0]=='bootsel' else 'fixed',mode=phase[0],ports={'4':'fixture'})
        def snapshot(_, *, pre_reset_upgrade=False):
            nonlocal reconnect_denials
            if not pre_reset_upgrade and reconnect_denials:
                self.assertEqual(phase, ['application','verification'])
                reconnect_denials -= 1
                raise installer.SerialAccessDenied('tty permissions settling', 'fixture')
            if direct:
                self.assertEqual(phase[0], 'application')
                self.assertFalse(pre_reset_upgrade)
            snapshots[0]+=1
            return dict(serial=SERIAL,parent='fixed',target=dict(scope='member',device_id=installer.device_id(SERIAL),boot_id='b'*32),
                revision='"4"',firmware=('0.1.0-ci.2.1' if old_network_failure else old_manifest['firmware_version']) if snapshots[0]==1 else manifest['firmware_version'],source_revision=manifest['source']['revision'][:12],
                status=dict(job=dict(state='failed' if fault and snapshots[0]>1 else 'running' if migration_failure=='busy' else 'empty',output_active=False,owner_id=None),standalone=dict(suspended=False,watermark_utc_ns='7')),
                config={'config':{'enabled':migration_failure=='enabled'}},progress=dict(fields={'callsign':'AA0NT'},draft_revision='3'),
                hostname={'saved':'changed.local' if mismatch and snapshots[0]>1 else 'fixture.local'},
                frequency={'frequency_hz':None},calibration={'saved':None})
        class Tool:
            path='fixture'; identity={'version':'fixture'}
            reads=0
            def __init__(self,_):pass
            def run(self,serial,*args,**_):
                commands.append(args)
                if '-x' in args:phase[0]='application'
                return ' type: RP2350\n chipid: 0x'+serial.lower()+'\n'
            def read_flash(self,serial,path):
                self.reads+=1
                if migration_failure=='backup':raise installer.Refusal('backup failed')
                data=(b'X'+original[1:]) if migration_failure=='old_image' else original
                if migration_failure=='reserved' and self.reads>1:
                    boundary=installer.preserved_start(manifest)
                    data=data[:boundary]+b'X'+data[boundary+1:]
                path.write_bytes(data);return data
        class Management:
            def __init__(self,_):pass
            def __enter__(self):return self
            def __exit__(self,*_):pass
            def enter_bootsel(self,snapshot):
                if declined:raise installer.MaintenanceDeclined('Firmware refused guarded USB maintenance')
                phase[0]='bootsel'
            def get(self,_):return {'phase':phase[1]}
            def finish_verification(self,_):phase[1]='idle'
        with tempfile.TemporaryDirectory() as temporary:
            args=SimpleNamespace(operation='upgrade',device=SERIAL,board='pico2_w',yes=True,branch='devel',picotool='fixture',state_dir=Path(temporary))
            if direct:
                baseline = tempfile.TemporaryDirectory()
                self.addCleanup(baseline.cleanup)
                args.installed_bundle = Path(baseline.name)
                for name, data in files.items():
                    (args.installed_bundle / name).write_bytes(data)
                verifier = patch.object(installer, 'verify_bundle', return_value=(manifest, image))
                verifier.start()
                self.addCleanup(verifier.stop)
                if direct == "retained":
                    parent = Path(temporary) / (SERIAL + '-parent')
                    parent.mkdir(mode=0o700)
                    for name, data in files.items():
                        installer.save_bytes(parent / name, data)
                    prior = dict(schema='wsprrypico-usb-transaction/1', operation='upgrade',
                                 serial=SERIAL, parent='fixed', version=manifest['firmware_version'],
                                 branch='devel', source=manifest['source']['revision'],
                                 uf2_sha256=installer.candidate_asset(files, manifest)['sha256'],
                                 program_authorized=True, preserved=True, protect_history=True,
                                 stage='failed', failure_stage='launching_verification_boot',
                                 recovery_required=True)
                    installer.save_upgrade_backup(prior, manifest, original)
                    installer.save_bytes(parent / 'before.bin', installer.erased_history(original))
                    phase[0] = 'application'
                    installer.save_json(parent / 'preflight.json', snapshot(board()))
                    snapshots[0] = 0
                    phase[0] = 'bootsel'
                    args.from_transaction = parent / 'transaction.json'
                    args.installed_bundle = None
                    installer.save_json(args.from_transaction, prior)
            info=' name: WsprryPico\n version: '+manifest['firmware_version']+'\n description: Standalone PIO/DMA RF '+manifest['source']['revision'][:12]+'\n pico_board: pico2_w\n target chip: RP2350\n'
            with patch.object(installer,'private_directory',return_value=Path(temporary)), \
                 patch.object(installer,'device_lock',lambda _:contextlib.nullcontext()), \
                 patch.object(installer,'Picotool',Tool),patch.object(installer,'command',return_value=info), \
                 patch.object(installer,'selected',wraps=installer.selected), \
                 patch.object(installer,'discover',side_effect=lambda:[board()]), \
                 patch.object(installer,'public_snapshot',side_effect=snapshot),patch.object(installer,'Management',Management), \
                 patch.object(installer,'resolve_installed',side_effect=installer.Refusal('old network unavailable') if old_network_failure else None,return_value=(old_files,old_manifest,image)):
                if migration:
                    if migration_failure in ('enabled','busy'):
                        with self.assertRaises(installer.TransactionFailure):installer.transaction(args,files,manifest,image,Network())
                        self.assertFalse(commands);return
                    result=installer.transaction(args,files,manifest,image,Network())
                    self.assertEqual(result['stage'],'awaiting_bootsel')
                    self.assertTrue(result['manual_bootsel_required'])
                    self.assertFalse(commands);self.assertFalse(list(Path(temporary).glob('*/before.bin')))
                    args.transaction=Path(result['transaction'])
                    phase[0]='application' if migration_failure=='not_bootsel' else 'bootsel'
                    if migration_failure=='snapshot':(args.transaction.parent/'preflight.json').write_text('{}')
                    if migration_failure=='old_bundle':(args.transaction.parent/'installed/SHA256SUMS').write_text('changed')
                    if migration_failure or mismatch:
                        with self.assertRaises(installer.TransactionFailure):installer.recover_transaction(args)
                        self.assertEqual(phase[1],'verification')
                        if migration_failure:
                            if migration_failure=='reserved':
                                self.assertEqual(len([c for c in commands if c[0]=='load']),1)
                                self.assertFalse(any('-x' in c for c in commands));return
                            self.assertFalse(any(c[0]=='load' for c in commands))
                            if migration_failure=='not_bootsel':
                                migration_failure=None;phase[0]='bootsel'
                                self.assertEqual(installer.recover_transaction(args)['stage'],'complete')
                            return
                    else:
                        result=installer.recover_transaction(args)
                        self.assertEqual(result['stage'],'complete');self.assertEqual(phase[1],'idle')
                        self.assertEqual(installer.recover_transaction(args)['stage'],'complete')
                elif mismatch or fault or declined or old_network_failure:
                    reason='Saved semantic state' if mismatch else 'busy' if fault else 'Firmware refused' if declined else 'old network unavailable'
                    with self.assertRaisesRegex(installer.TransactionFailure,reason):installer.transaction(args,files,manifest,image,Network())
                    self.assertEqual(phase[1],'verification')
                else:
                    result=installer.transaction(args,files,manifest,image,Network())
                    self.assertEqual(result['stage'],'complete');self.assertEqual(phase[1],'idle')
                    args.transaction=Path(result['transaction'])
                    if programming_recovery:
                        record=json.loads(args.transaction.read_text())
                        record.update(stage='failed',failure_stage='programming',recovery_required=True)
                        installer.save_json(args.transaction,record);phase[:]=['bootsel','verification']
                        self.assertEqual(installer.recover_transaction(args)['stage'],'complete')
                    if recovery_retries:
                        record=json.loads(args.transaction.read_text())
                        record.update(stage='failed',failure_stage='launching_verification_boot',recovery_required=True)
                        record.pop('verification_release_boot',None)
                        installer.save_json(args.transaction,record);phase[1]='verification'
                        unread=snapshot(board());unread['firmware']='unconfirmed'
                        for _ in range(2):
                            with patch.object(installer,'public_snapshot',return_value=unread):
                                with self.assertRaisesRegex(installer.TransactionFailure,'identity/version'):
                                    installer.recover_transaction(args)
                            self.assertEqual(json.loads(args.transaction.read_text())['failure_stage'],'launching_verification_boot')
                            self.assertEqual(phase[1],'verification')
                    self.assertEqual(installer.recover_transaction(args)['stage'],'complete')
            if direct:
                self.assertEqual(snapshots[0], 2)  # Upgrade and its explicit recovery replay.
                self.assertEqual(result['saved_baseline'], direct)
                self.assertEqual(phase[1], 'idle')
            record=json.loads((args.transaction if direct else next(Path(temporary).glob('*/transaction.json'))).read_text())
            if declined or old_network_failure:
                self.assertIn('refused' if declined else 'network unavailable', record['failure_reason'])
            self.assertEqual(record['recovery_required'],mismatch or fault)
            self.assertEqual(len([a for a in commands if a[0]=='load']),0 if declined or old_network_failure else 4 if programming_recovery else 2)
            if declined or old_network_failure:
                self.assertEqual(phase[0],'application');self.assertFalse(list(Path(temporary).glob('*/before.bin')));return
            expected = installer.erased_history(original) if direct else original
            self.assertEqual(next(Path(temporary).glob('*/after.bin')).read_bytes()[installer.PERSISTENT_START:],expected[installer.PERSISTENT_START:])

    def test_initial_classification_distinguishes_e10_from_saved_state(self):
        data=bytearray(b'\xff'*installer.FLASH_SIZE)
        self.assertTrue(all(installer.classify_flash(data).values()))
        data[-256:]=b'\xef'*256
        self.assertTrue(all(installer.classify_flash(data).values()))
        data[4096]=1
        self.assertFalse(installer.classify_flash(data)['application_erased'])
        self.assertTrue(installer.classify_flash(data)['saved_state_erased'])
        data[installer.PERSISTENT_START]=1
        self.assertFalse(installer.classify_flash(data)['saved_state_erased'])

    def test_wrong_or_replaced_usb_identity_refuses(self):
        with patch.object(installer, 'discover', return_value=[]):
            with self.assertRaises(installer.Refusal):
                installer.selected(SERIAL)
        devices = [dict(serial=SERIAL, mode='bootsel', parent='changed', ports={})]
        with patch.object(installer, 'discover', return_value=devices):
            with self.assertRaises(installer.Refusal):
                installer.selected(SERIAL, 'bootsel', 'original')

    def test_nonblank_initial_install_does_not_program(self):
        self.transaction_failure('nonblank')

    def test_backup_failure_does_not_program(self):
        self.transaction_failure('backup')

    def test_flash_preservation_failure_leaves_recovery_record(self):
        self.transaction_failure('preservation')

    def transaction_failure(self, failure):
        files, manifest, _ = fixture()
        image = b'A' * 256 + b'B' * 256
        commands = []
        class Tool:
            path = 'fixture'
            identity = {'sha256': '0' * 64, 'version': 'fixture'}
            reads = 0
            def __init__(self, _): pass
            def run(self, serial, *args, **_):
                commands.append(args)
                return ' type: RP2350\n chipid: 0x' + serial.lower() + '\n'
            def read_flash(self, serial, path):
                self.reads += 1
                if failure == 'backup':
                    raise installer.Refusal('backup read failed')
                data = bytearray(b'\xff' * installer.FLASH_SIZE)
                if failure == 'nonblank': data[0] = 1
                if self.reads > 1:
                    data[:len(image)] = image
                    data[installer.PERSISTENT_START] = 0
                path.write_bytes(data)
                return bytes(data)
        with tempfile.TemporaryDirectory() as temporary:
            args = SimpleNamespace(device=SERIAL, board='pico2_w', state_dir=Path(temporary),
                                   operation='install', branch='devel', picotool='fixture')
            with patch.object(installer, 'Picotool', Tool), \
                 patch.object(installer, 'private_directory', return_value=Path(temporary)), \
                 patch.object(installer, 'command', return_value=' name: WsprryPico\n version: ' + manifest['firmware_version'] + '\n description: Standalone PIO/DMA RF ' + manifest['source']['revision'][:12] + '\n pico_board: pico2_w\n target chip: RP2350\n'), \
                 patch.object(installer, 'device_lock', lambda _: contextlib.nullcontext()), \
                 patch.object(installer, 'selected', return_value=dict(serial=SERIAL, mode='bootsel', parent='fixture')):
                with self.assertRaises(installer.Refusal):
                    installer.transaction(args, files, manifest, image)
            record = json.loads(next(Path(temporary).glob('*/transaction.json')).read_text())
            self.assertEqual(record['stage'], 'failed')
            self.assertEqual(record['recovery_required'], failure == 'preservation')
            self.assertEqual(any(c[0] == 'load' for c in commands), failure == 'preservation')
            self.assertFalse(any(c[0] == 'reboot' for c in commands))
            self.assertNotIn('before.bin', json.dumps(record))


class SavedSuspensionSemanticsTests(unittest.TestCase):
    def test_unconfigured_maintenance_runtime_flag_is_not_saved_state(self):
        snapshot={'config':{'config':None},'progress':{'fields':{},'draft_revision':'0'},
                  'hostname':{'saved':'lifecycle-test.local'},'frequency':{'frequency_hz':None},
                  'calibration':{'saved':None},
                  'status':{'standalone':{'watermark_utc_ns':'0','suspended':True}}}
        before=installer.saved_semantics(snapshot)
        snapshot['status']['standalone']['suspended']=False
        self.assertEqual(installer.saved_semantics(snapshot),before)
        snapshot['config']['config']={'enabled':False}
        configured=installer.saved_semantics(snapshot)
        snapshot['status']['standalone']['suspended']=True
        self.assertNotEqual(installer.saved_semantics(snapshot),configured)


class InstalledPublicBundleTests(unittest.TestCase):
    def test_retained_original_bytes_are_independent_of_same_version_candidate(self):
        files, manifest, image = fixture(modern=True)
        snapshot = {'firmware': manifest['firmware_version'],
                    'source_revision': manifest['source']['revision'][:12]}
        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary)
            for name, data in files.items(): (directory/name).write_bytes(data)
            actual = installer.installed_public(directory, snapshot, 'devel')
            self.assertEqual(actual[2], installer.verify_bundle(files, 'devel')[1])
            snapshot['source_revision'] = 'f'*12
            with self.assertRaises(installer.Refusal):
                installer.installed_public(directory, snapshot, 'devel')
            snapshot['source_revision'] = manifest['source']['revision'][:12]
            uf2_name = installer.candidate_asset(files, manifest)['path']
            (directory/uf2_name).write_bytes(files[uf2_name]+b'changed')
            with self.assertRaises(installer.Refusal):
                installer.installed_public(directory, snapshot, 'devel')

    def test_equal_version_changed_source_refuses_before_reset(self):
        files, manifest, _ = fixture(modern=True)
        image = installer.verify_bundle(files, 'devel')[1]
        snapshot = {'firmware': manifest['firmware_version'], 'source_revision': 'f'*12}
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            args = SimpleNamespace(operation='upgrade', device=SERIAL, board='pico2_w',
                                   branch='devel', picotool='fixture', state_dir=root)
            board = {'serial':SERIAL, 'parent':'fixed', 'mode':'application', 'ports':{}}
            with patch.object(installer, 'private_directory', return_value=root), \
                 patch.object(installer, 'device_lock', lambda _:contextlib.nullcontext()), \
                 patch.object(installer, 'selected', return_value=board), \
                 patch.object(installer, 'Picotool', return_value=SimpleNamespace(identity={})), patch.object(installer, 'verify_linked_identity'), \
                 patch.object(installer, 'public_snapshot', return_value=snapshot), \
                 patch.object(installer, 'admit_snapshot'), patch.object(installer, 'Management') as management, \
                 self.assertRaises(installer.TransactionFailure) as caught:
                installer.transaction(args, files, manifest, image, Network())
            management.assert_not_called()
            self.assertIn('tag/source changed', str(caught.exception))
            self.assertFalse(caught.exception.result['recovery_required'])


class InstalledBundleHandoffTests(unittest.TestCase):
    """Exercise a local deployment followed by a public upgrade through the real transaction."""

    def run_upgrade(self, failure=None, retained=True):
        files, manifest, _ = fixture(modern=True)
        data = bytearray(uf2())
        declaration = b'WsprryPico USB maintenance 1 postboot verification 1'
        data[544:800] = declaration.ljust(256, b'\0')
        data = bytes(data)
        asset = {'path': 'WsprryPico-0.0.0-devel-pico2_w.uf2', 'bytes': len(data), 'sha256': installer.sha(data)}
        source = manifest['source']['revision']
        meta = {'schema': 'wsprrypico-local-build/2', 'board': 'pico2_w', 'variant': 'normal',
                'version': '0.0.0-devel', 'source': {'revision': source, 'identity': source[:12],
                'dirty': False, 'inputs_sha256': 'b'*64}, 'usb_update_contract': 2,
                'application_end': '103ec000', 'uf2': asset}
        local_files = {'local-build.json': encoded(meta), asset['path']: data}
        _, old_image = installer.verify_local(local_files)
        new_image = b'A'*256 + b'B'*256
        flash = bytearray(b'\xff'*installer.FLASH_SIZE)
        flash[:len(old_image)] = old_image
        flash[installer.PERSISTENT_START + 17] = 71
        if failure == 'flash':
            flash[0] ^= 1
        original = bytes(flash)
        phase, calls = ['application'], []

        def board(*args, **kwargs):
            return {'serial': SERIAL, 'parent': 'fixed', 'mode': phase[0], 'ports': {'4': 'fixture'}}

        def snapshot(_, *, pre_reset_upgrade=False):
            new = phase[0] == 'verified'
            return {'serial': SERIAL, 'parent': 'fixed', 'target': {'scope': 'member',
                    'device_id': installer.device_id(SERIAL), 'boot_id': 'b'*32}, 'revision': '"1"',
                    'firmware': manifest['firmware_version'] if new or failure == 'public' else '0.0.0-devel',
                    'source_revision': 'f'*12 if failure == 'ancestry' and not new else source[:12], 'status': {'job': {'state': 'empty',
                    'output_active': False, 'owner_id': None}, 'standalone': {'suspended': False, 'watermark_utc_ns': '7'}},
                    'config': {'config': {'enabled': False, **({'gps': {'daylight': 'night_manual'}}
                               if failure == 'saved-grid' else {})}},
                    'progress': {'fields': {}, 'draft_revision': '3'}, 'hostname': {'saved': 'fixture.local'},
                    'frequency': {'frequency_hz': None}, 'calibration': {'saved': None}}

        class Tool:
            path = 'fixture'
            identity = {'version': 'fixture'}
            def __init__(self, _): pass
            def run(self, serial, *args, **kwargs):
                calls.append(args)
                if args[0] == 'load':
                    flash[:len(new_image)] = new_image
                    if '-x' in args:
                        phase[0] = 'verified'
                return ' type: RP2350\n chipid: 0x' + serial.lower() + '\n'
            def read_flash(self, serial, path):
                calls.append(('read_flash',))
                path.write_bytes(flash)
                return bytes(flash)

        class Management:
            def __init__(self, _): pass
            def __enter__(self): return self
            def __exit__(self, *_): pass
            def enter_bootsel(self, _):
                calls.append(('enter_bootsel',))
                phase[0] = 'bootsel'
            def get(self, _): return {'phase': 'verification'}
            def finish_verification(self, _): calls.append(('release',))

        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)/'state'; root.mkdir()
            bundle = Path(temporary)/'original-bundle'; bundle.mkdir()
            for name, value in local_files.items(): (bundle/name).write_bytes(value)
            if failure in ('source', 'ancestry'):
                meta['source'].update(revision='f'*40, identity='f'*12)
                (bundle/'local-build.json').write_bytes(encoded(meta))
            elif failure == 'hash':
                (bundle/asset['path']).write_bytes(data + b'changed')
            reference = root/('.local-reference-'+SERIAL+'.json')
            if retained:
                reference.write_text('stale reference must survive refusal')
            if failure == 'symlink':
                previous = root/'previous.json'
                reference.rename(previous)
                reference.symlink_to(previous)
            args = SimpleNamespace(operation='upgrade', device=SERIAL, board='pico2_w', yes=True,
                    branch='devel', picotool='fixture', state_dir=root, installed_bundle=bundle)
            info = (' name: WsprryPico\n version: '+manifest['firmware_version']+
                    '\n description: Standalone PIO/DMA RF '+source[:12]+
                    '\n pico_board: pico2_w\n target chip: RP2350\n')
            def linked_info(command, **kwargs):
                if Path(command[-1]).name == asset['path']:
                    return info.replace(manifest['firmware_version'], '0.0.0-devel').replace(
                        'pico2_w', 'wrong_board' if failure == 'embedded' else 'pico2_w').replace(
                        source[:12], 'f'*12 if failure == 'ancestry' else source[:12])
                return info
            class BaselineNetwork(Network):
                def api(self, path):
                    if failure == 'ancestry' and path.startswith('compare/'):
                        return {'status': 'diverged', 'merge_base_commit': {'sha': 'c'*40}}
                    return super().api(path)
            with patch.object(installer, 'private_directory', return_value=root), \
                 patch.object(installer, 'device_lock', lambda _: contextlib.nullcontext()), \
                 patch.object(installer, 'Picotool', Tool), patch.object(installer, 'command', side_effect=linked_info), \
                 patch.object(installer, 'selected', side_effect=board), \
                 patch.object(installer, 'discover', side_effect=lambda: [dict(board(), mode='application' if phase[0]=='verified' else phase[0])]), \
                 patch.object(installer, 'public_snapshot', side_effect=snapshot), \
                 patch.object(installer, 'Management', Management):
                if failure:
                    with self.assertRaises((installer.Refusal, installer.TransactionFailure)) as caught:
                        installer.transaction(args, files, manifest, new_image, BaselineNetwork())
                    if failure == 'saved-grid':
                        self.assertIn('cannot read configured GPS and beacon settings', str(caught.exception))
                    self.assertFalse(any(c[0]=='load' for c in calls))
                    self.assertEqual(reference.read_text(), 'stale reference must survive refusal')
                    if failure != 'flash':
                        self.assertFalse(calls)
                        self.assertEqual(phase[0], 'application')
                else:
                    result = installer.transaction(args, files, manifest, new_image, BaselineNetwork())
                    self.assertEqual(result['stage'], 'complete')
                    self.assertTrue(result['installed_reference_repaired'])
                    self.assertEqual(json.loads(reference.read_text())['uf2_sha256'], asset['sha256'])
                    baseline = installer.installed_local(root, SERIAL, {'source_revision': source[:12]}, original)
                    self.assertEqual(baseline[2], old_image)
                    self.assertLess(calls.index(('read_flash',)), next(i for i,c in enumerate(calls) if c[0]=='load'))
                    self.assertIn(('release',), calls)
                self.assertEqual(flash[installer.PERSISTENT_START:], original[installer.PERSISTENT_START:])

    def test_stale_reference_is_reconciled_only_after_exact_same_board_flash_match(self):
        self.run_upgrade()

    def test_new_host_can_import_original_bundle_without_a_retained_reference(self):
        self.run_upgrade(retained=False)

    def test_wrong_source_hash_flash_or_public_baseline_never_programs_or_repairs(self):
        for failure in ('source', 'hash', 'flash', 'public', 'embedded', 'ancestry', 'saved-grid', 'symlink'):
            with self.subTest(failure=failure): self.run_upgrade(failure=failure)

    def test_saved_grid_image_admission_uses_linked_storage_support(self):
        for policy in ('always', 'day', 'night', 'day_manual', 'night_manual'):
            snapshot = {'config': {'config': {'gps': {'daylight': policy}}}}
            with self.assertRaisesRegex(installer.Refusal, 'cannot read configured GPS and beacon settings'):
                installer.admit_saved_grid_storage(snapshot, b'old firmware')
            with self.assertRaisesRegex(installer.Refusal, 'cannot read configured GPS and beacon settings'):
                installer.admit_saved_grid_storage(snapshot, b'WsprryPico saved-grid daylight storage 1\0')
            with self.assertRaisesRegex(installer.Refusal, 'cannot read configured GPS and beacon settings'):
                installer.admit_saved_grid_storage(snapshot, b'WsprryPico saved-grid daylight storage 2\0')
            with self.assertRaisesRegex(installer.Refusal, 'cannot read configured GPS and beacon settings'):
                installer.admit_saved_grid_storage(snapshot, b'WsprryPico saved-grid daylight storage 3\0')
            installer.admit_saved_grid_storage(snapshot, b'WsprryPico GPS and beacon storage 4\0')
        installer.admit_saved_grid_storage({'config': {'config': {}}}, b'old firmware')

    def test_firmware_plan_checks_linked_control_schema_before_publishing_bundle(self):
        files, manifest, _ = fixture(modern=True)
        digest = 'a' * 64
        prefix = b'WsprryPico Control schema sha256 '
        marker = prefix + digest.encode() + b'\0'
        with tempfile.TemporaryDirectory() as temp:
            for i, image in enumerate((b'RC.2', prefix + b'b' * 64 + b'\0', marker * 2, marker[:-1], marker)):
                with self.subTest(image=image):
                    output = Path(temp) / str(i)
                    with patch.object(installer, 'resolve', return_value=(files, manifest, image)), \
                         patch.object(installer, 'recent_ci', return_value={}), \
                         contextlib.redirect_stdout(io.StringIO()) as stream:
                        code = installer.main(['plan', '--output', str(output), '--require-control-sha256', digest])
                    result = json.loads(stream.getvalue())
                    if image == marker:
                        self.assertEqual(code, 0)
                        self.assertEqual(result['control_schema_sha256'], digest)
                        self.assertTrue(output.is_dir())
                    else:
                        self.assertEqual(code, 2)
                        self.assertIn('does not match', result['error'])
                        self.assertFalse(output.exists())

    def test_upgrade_rechecks_linked_control_schema_before_programming(self):
        with patch.object(installer, 'selected', return_value={'serial': SERIAL, 'mode': 'application', 'parent': 'port'}), \
             patch.object(installer, 'resolve', return_value=({}, {}, b'older or replaced image')), \
             patch.object(installer, 'transaction', side_effect=AssertionError('must not reach programming')), \
             contextlib.redirect_stdout(io.StringIO()) as stream:
            code = installer.main(['upgrade', '--device', SERIAL, '--board', 'pico2_w', '--yes',
                                   '--require-control-sha256', 'a' * 64])
        self.assertEqual(code, 2)
        self.assertFalse(json.loads(stream.getvalue())['recovery_required'])

    def test_installed_bundle_is_upgrade_only_before_discovery_or_download(self):
        for operation in ('plan', 'install', 'recover', 'snapshot', 'erase', 'discover'):
            with self.subTest(operation=operation), \
                 patch.object(installer, 'discover', side_effect=AssertionError('device access')), \
                 patch.object(installer, 'resolve', side_effect=AssertionError('download')), \
                 contextlib.redirect_stdout(io.StringIO()) as output:
                self.assertEqual(installer.main([operation, '--installed-bundle', 'bundle']), 2)
                self.assertIn('only supported for upgrade', json.loads(output.getvalue())['error'])

    def test_local_deployment_persists_reference_before_releasing_verification_hold(self):
        _, manifest, _ = fixture(modern=True)
        board = {'serial': SERIAL, 'parent': 'fixed', 'mode': 'application'}
        observed = {'firmware': manifest['firmware_version'], 'source_revision': manifest['source']['revision'][:12],
                    'target': {'boot_id': 'b'*32}, 'config': {'config': None}, 'status': {
                    'job': {'state': 'empty', 'output_active': False, 'owner_id': None},
                    'standalone': {'suspended': False}}}
        for fail in (False, True):
            calls = []
            class Management:
                def __init__(self, _): pass
                def __enter__(self): return self
                def __exit__(self, *_): pass
                def get(self, _): return {'phase': 'verification'}
                def finish_verification(self, _): calls.append('release')
            def remember(*args):
                calls.append('reference')
                if fail: raise OSError('reference storage unavailable')
            with self.subTest(reference_write_fails=fail), tempfile.TemporaryDirectory() as temporary:
                root = Path(temporary)
                (root/'local-build.json').write_text('fixture marker')
                path = root/'transaction.json'
                record = {'serial': SERIAL, 'parent': 'fixed', 'operation': 'install'}
                with patch.object(installer, 'discover', return_value=[board]), \
                     patch.object(installer, 'selected', return_value=board), \
                     patch.object(installer, 'public_snapshot', return_value=observed), \
                     patch.object(installer, 'remember_local', side_effect=remember), \
                     patch.object(installer, 'Management', Management), \
                     patch.object(installer, 'trim_finished_history'):
                    if fail:
                        with self.assertRaisesRegex(OSError, 'reference storage'):
                            installer.verify_application(SimpleNamespace(), None, record, path, manifest, None)
                        self.assertEqual(calls, ['reference'])
                    else:
                        result = installer.verify_application(SimpleNamespace(), None, record, path, manifest, None)
                        self.assertEqual(result['stage'], 'complete')
                        self.assertEqual(calls, ['reference', 'release'])


class PicotoolDiagnosticTests(unittest.TestCase):
    def failure(self, script):
        # Execute a real failing process through the production Picotool path;
        # substitute only USB discovery, never open a physical device.
        tool = installer.Picotool.__new__(installer.Picotool)
        tool.path = Path(sys.executable)
        with patch.object(installer, 'selected'), self.assertRaises(installer.Refusal) as caught:
            tool.run(SERIAL, '-c', script)
        return str(caught.exception)

    def test_usb_failure_reports_command_exit_status_and_both_streams(self):
        message = self.failure("import sys; print('Device found'); print('LIBUSB_ERROR_ACCESS', file=sys.stderr); sys.exit(7)")
        for detail in ('exit status 7', '--ser ' + SERIAL, 'stderr:\nLIBUSB_ERROR_ACCESS', 'stdout:\nDevice found'):
            self.assertIn(detail, message)
        for terminal in (False, True):
            output, errors = io.StringIO(), io.StringIO()
            with contextlib.redirect_stdout(output), contextlib.redirect_stderr(errors):
                installer.emit_result(SimpleNamespace(terminal_ui=terminal), dict(ok=False, error=message))
            if terminal:
                self.assertIn('LIBUSB_ERROR_ACCESS', errors.getvalue())
                self.assertEqual(output.getvalue(), '')
            else:
                self.assertEqual(json.loads(output.getvalue())['error'], message)
                self.assertEqual(errors.getvalue(), '')

    def test_stdout_only_and_empty_failures_remain_useful(self):
        self.assertIn('stdout:\nNo accessible device', self.failure("print('No accessible device'); raise SystemExit(1)"))
        message = self.failure('raise SystemExit(2)')
        self.assertIn('exit status 2', message)
        self.assertIn('--ser ' + SERIAL, message)
        self.assertNotIn('stderr:', message)

    def test_diagnostics_are_bounded_and_safe_for_terminal_and_json(self):
        message = self.failure("import sys; sys.stderr.buffer.write(b'\\x1b[31mUSB\\xff\\x00\\n' + b'x' * 5000); sys.exit(1)")
        self.assertNotIn('\x1b', message)
        self.assertNotIn('\x00', message)
        self.assertIn('USB\ufffd?', message)
        self.assertIn('[output truncated]', message)
        self.assertLess(len(message), 5000)

    def test_version_check_preserves_original_diagnostic(self):
        with tempfile.TemporaryDirectory() as temporary:
            binary = Path(temporary) / 'picotool'
            binary.write_text('#!' + sys.executable + "\nimport sys\nprint('loader failed', file=sys.stderr)\nsys.exit(9)\n")
            binary.chmod(0o700)
            with self.assertRaisesRegex(installer.Refusal, 'loader failed'):
                installer.Picotool(binary)

    def test_successful_stdout_and_other_command_failures_keep_existing_behavior(self):
        self.assertEqual(installer.command([sys.executable, '-c', "print('valid response')"], picotool_errors=True), 'valid response\n')
        with self.assertRaises(installer.Refusal) as caught:
            installer.command([sys.executable, '-c', "import sys; print('private output'); sys.exit(1)"])
        self.assertNotIn('private output', str(caught.exception))


class PicotoolSudoTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name).resolve()
        self.log = self.root / 'calls.jsonl'
        tool = self.root / 'picotool'
        sudo = self.root / 'sudo'
        tool.write_text('#!' + sys.executable + '''
import json, os, pathlib, sys
args = sys.argv[1:]
with open(os.environ['FIXTURE_LOG'], 'a') as log:
    log.write(json.dumps(['tool', bool(os.environ.get('FIXTURE_SUDO')), args]) + '\\n')
if args == ['version']:
    print('picotool v2.3.1 (fixture)')
elif args[0] == 'help':
    print('-a -r -v -t -u -x -o --ser --ignore-partitions')
elif args[0] == 'info':
    if os.environ.get('FIXTURE_SUDO') and os.environ.get('FIXTURE_ROOT_ERROR'):
        print('No accessible RP-series devices in BOOTSEL mode', file=sys.stderr)
        sys.exit(1)
    if not os.environ.get('FIXTURE_SUDO') and os.environ.get('FIXTURE_ACCESS') != 'user':
        print(os.environ.get('FIXTURE_ERROR', 'No accessible RP-series devices in BOOTSEL mode'), file=sys.stderr)
        sys.exit(1)
    print(' type: RP2350\\n chipid: 0x' + os.environ.get('FIXTURE_CHIP', args[-1].lower()))
elif args[0] == 'save':
    path = pathlib.Path(args[5])
    assert path.exists() and path.stat().st_uid == os.geteuid()
    assert path.stat().st_mode & 0o777 == 0o600
    path.write_bytes(b'F' * 0x400000)
elif args[0] == 'verify':
    assert pathlib.Path(args[1]).read_bytes() == b'F' * 0x400000
elif args[0] == 'load':
    print('LIBUSB_ERROR_ACCESS during load', file=sys.stderr)
    sys.exit(5)
else:
    raise AssertionError(args)
''')
        sudo.write_text('#!' + sys.executable + '''
import json, os, sys
with open(os.environ['FIXTURE_LOG'], 'a') as log:
    log.write(json.dumps(['sudo', sys.argv[1:]]) + '\\n')
if sys.argv[1:] == ['-v']:
    sys.exit(int(os.environ.get('FIXTURE_AUTH_FAILURE', '0')))
assert sys.argv[1:3] == ['-n', '--']
os.environ['FIXTURE_SUDO'] = '1'
os.execv(sys.argv[3], sys.argv[3:])
''')
        tool.chmod(0o700)
        sudo.chmod(0o700)
        self.args = SimpleNamespace(picotool=str(tool), sudo_picotool=False, sudo_prompt=True,
                                    state_dir=self.root, operation='install')
        original_which = shutil.which
        self.selected_calls = []
        def selected(serial, mode=None, parent=None):
            self.selected_calls.append((serial, mode, parent))
            return dict(serial=serial, mode='bootsel', parent='3-8')
        for mocked in (patch.dict(os.environ, {'FIXTURE_LOG':str(self.log)}),
                       patch.object(installer, 'selected', side_effect=selected),
                       patch.object(installer, 'terminal_confirm', return_value=True),
                       patch.object(installer, 'terminal_paragraph'),
                       patch.object(installer.shutil, 'which', side_effect=lambda name:
                           str(sudo) if name == 'sudo' else original_which(name))):
            mocked.start()
            self.addCleanup(mocked.stop)

    def tool(self):
        return installer.programming_picotool(self.args)

    def calls(self):
        return [json.loads(line) for line in self.log.read_text().splitlines()]

    def test_permission_probe_elevates_only_usb_commands_and_preserves_backup(self):
        tool = self.tool()
        tool.run(SERIAL, 'info', '-a')
        backup = self.root / 'before.bin'
        self.assertEqual(tool.read_flash(SERIAL, backup), b'F' * installer.FLASH_SIZE)
        self.assertEqual(backup.stat().st_uid, os.geteuid())
        self.assertEqual(backup.stat().st_mode & 0o777, 0o600)
        calls = self.calls()
        self.assertTrue(all(not row[1] for row in calls if row[0]=='tool' and row[2][0] in ('version','help')))
        self.assertEqual([row[2][0] for row in calls if row[0]=='tool' and row[1]], ['info','save','verify'])
        self.assertIn((SERIAL, 'bootsel', '3-8'), self.selected_calls)
        self.assertTrue(self.args.sudo_picotool)

    def test_available_user_access_never_runs_sudo_or_asks(self):
        self.args.sudo_picotool = True
        with patch.dict(os.environ, {'FIXTURE_ACCESS':'user'}), patch.object(installer, 'terminal_confirm') as confirm:
            self.tool().run(SERIAL, 'info', '-a')
        confirm.assert_not_called()
        self.assertFalse(any(row[0]=='sudo' for row in self.calls()))

    def test_declined_consent_and_failed_authentication_never_write(self):
        for refused in ('consent','authentication'):
            with self.subTest(refused=refused):
                self.log.write_text('')
                with patch.object(installer, 'terminal_confirm', return_value=refused!='consent'), \
                     patch.dict(os.environ, {'FIXTURE_AUTH_FAILURE':'1'}), self.assertRaises(installer.Refusal):
                    self.tool().run(SERIAL, 'load', 'image.uf2')
                self.assertFalse(any(row[0]=='tool' and row[2][0]=='load' for row in self.calls()))

    def test_explicit_permission_choice_still_requires_sudo_authentication(self):
        self.args.sudo_picotool = True
        with patch.object(installer, 'terminal_confirm', side_effect=AssertionError('duplicate consent')):
            self.tool().run(SERIAL, 'info', '-a')
        self.assertIn(['sudo',['-v']], self.calls())

    def test_supported_picotool_access_diagnostics_can_offer_sudo(self):
        for message in ('LIBUSB_ERROR_ACCESS','Permission denied','No accessible RP2040/RP2350 devices in BOOTSEL mode'):
            with self.subTest(message=message), patch.dict(os.environ, {'FIXTURE_ERROR':message}):
                self.args.sudo_picotool = False
                tool = self.tool()
                tool.run(SERIAL,'info','-a')
                self.assertTrue(tool.sudo_active)

    def test_unrelated_read_error_never_requests_sudo(self):
        with patch.dict(os.environ, {'FIXTURE_ERROR':'flash geometry unsupported'}), self.assertRaises(installer.Refusal):
            self.tool().run(SERIAL, 'load', 'image.uf2')
        self.assertFalse(any(row[0]=='sudo' for row in self.calls()))

    def test_missing_sudo_and_failed_privileged_probe_never_write(self):
        for failure in ('missing','probe'):
            with self.subTest(failure=failure):
                self.args.sudo_picotool = False
                tool = self.tool()
                self.log.write_text('')
                if failure == 'missing':
                    with patch.object(installer.shutil,'which',return_value=None), self.assertRaisesRegex(installer.Refusal,'Sudo is unavailable'):
                        tool.run(SERIAL,'load','image.uf2')
                else:
                    with patch.dict(os.environ,{'FIXTURE_ROOT_ERROR':'1'}), self.assertRaises(installer.Refusal):
                        tool.run(SERIAL,'load','image.uf2')
                self.assertFalse(any(row[0]=='tool' and row[2][0]=='load' for row in self.calls()))

    def test_root_macos_and_nonterminal_cli_cannot_select_sudo(self):
        for system, uid, terminal in (('Linux',0,True),('Darwin',1000,True),('Linux',1000,False)):
            messages = io.StringIO()
            with self.subTest(system=system,uid=uid,terminal=terminal), \
                 patch.object(installer.platform,'system',return_value=system), \
                 patch.object(installer.os,'geteuid',return_value=uid), \
                 contextlib.redirect_stdout(io.StringIO()) as output, contextlib.redirect_stderr(messages), \
                 patch.object(messages,'isatty',return_value=terminal):
                code=installer.main(['install','--sudo-picotool'],human=True)
            self.assertEqual(code,2)
            self.assertIn('Linux terminal',json.loads(output.getvalue())['error'])

    def test_failed_write_is_not_retried_or_reauthenticated(self):
        tool = self.tool()
        with self.assertRaisesRegex(installer.Refusal, 'during load'):
            tool.run(SERIAL, 'load', 'image.uf2')
        self.assertEqual(sum(row[0]=='tool' and row[2][0]=='load' for row in self.calls()), 1)
        self.assertEqual(self.calls().count(['sudo',['-v']]), 1)

    def test_later_write_access_error_does_not_elevate_after_user_probe_succeeds(self):
        with patch.dict(os.environ, {'FIXTURE_ACCESS':'user'}), self.assertRaisesRegex(installer.Refusal,'during load'):
            self.tool().run(SERIAL,'load','image.uf2')
        self.assertFalse(any(row[0]=='sudo' for row in self.calls()))
        self.assertEqual(sum(row[0]=='tool' and row[2][0]=='load' for row in self.calls()),1)

    def test_privileged_backup_still_refuses_existing_saved_state_before_programming(self):
        files, manifest, _ = fixture()
        self.args.device, self.args.board, self.args.yes = SERIAL, 'pico2_w', True
        self.args.branch, self.args.state_dir = 'devel', self.root / '.local/state/wsprrypico-usb'
        with patch.object(installer,'verify_linked_identity'), \
             patch.object(installer,'device_lock',lambda _:contextlib.nullcontext()), \
             patch.object(Path,'home',return_value=self.root), \
             self.assertRaises(installer.TransactionFailure) as caught:
            installer.transaction(self.args,files,manifest,b'candidate image')
        self.assertIn('existing saved state',str(caught.exception))
        record_path = Path(caught.exception.result['transaction'])
        backup = record_path.parent / 'before.bin'
        self.assertEqual(backup.read_bytes(), installer.erased_history(b'F' * installer.FLASH_SIZE))
        self.assertEqual(backup.stat().st_uid,os.geteuid())
        self.assertEqual(backup.stat().st_mode & 0o777,0o600)
        self.assertEqual(installer.decode(record_path.read_bytes())['backup_sha256'],installer.sha(backup.read_bytes()))
        self.assertFalse(any(row[0]=='tool' and row[2][0]=='load' for row in self.calls()))

    @unittest.skipIf(os.geteuid() == 0, 'Standalone installer requires an ordinary user')
    def test_standalone_linux_terminal_offers_sudo_without_a_flag(self):
        class Terminal(io.StringIO):
            def isatty(self):
                return True
        with patch.object(installer.platform,'system',return_value='Linux'), \
             patch.object(Path,'home',return_value=self.root), \
             patch.object(installer,'Https',return_value=Network('devel')), \
             patch.object(installer,'verify_linked_identity'), \
             patch.object(installer,'device_lock',lambda _:contextlib.nullcontext()), \
             contextlib.redirect_stdout(io.StringIO()) as output, contextlib.redirect_stderr(Terminal()):
            code=installer.main(['install','--device',SERIAL,'--board','pico2_w','--yes',
                                 '--picotool',self.args.picotool,'--state-dir',str(self.root/'.local/state/wsprrypico-usb')],human=True)
        self.assertEqual(code,2)
        self.assertIn('existing saved state',json.loads(output.getvalue())['error'])
        self.assertIn(['sudo',['-v']],self.calls())
        self.assertFalse(any(row[0]=='tool' and row[2][0]=='load' for row in self.calls()))

    def test_changed_parent_and_wrong_chip_refuse_before_write(self):
        for mismatch in ('port','chip'):
            with self.subTest(mismatch=mismatch):
                self.args.sudo_picotool = False
                tool = self.tool()
                self.log.write_text('')
                def selected(serial, mode=None, parent=None):
                    if mismatch=='port' and parent is not None:
                        raise installer.Refusal('Physical USB port changed')
                    return dict(serial=serial, mode='bootsel', parent='3-8')
                with patch.object(installer, 'selected', side_effect=selected), \
                     patch.dict(os.environ, {'FIXTURE_CHIP':'0'*16}), self.assertRaises(installer.Refusal):
                    tool.run(SERIAL, 'load', 'image.uf2')
                self.assertFalse(any(row[0]=='tool' and row[2][0]=='load' for row in self.calls()))

    def test_symlink_backup_is_refused_before_privileged_save(self):
        tool = self.tool()
        destination = self.root / 'backup.bin'
        destination.symlink_to(self.root / 'elsewhere')
        with self.assertRaises(OSError):
            tool.read_flash(SERIAL, destination)
        self.assertFalse(any(row[0]=='tool' and row[2][0]=='save' for row in self.calls()))

    def test_imported_and_nonterminal_paths_cannot_opt_into_sudo(self):
        self.args.sudo_prompt = False
        self.args.sudo_picotool = True
        with self.assertRaisesRegex(installer.Refusal, 'imported callers'):
            self.tool()
        for human, extra in ((False,[]),(True,['--json-only'])):
            with self.subTest(human=human), contextlib.redirect_stdout(io.StringIO()) as output:
                code = installer.main(['install','--sudo-picotool',*extra],human=human)
            self.assertEqual(code,2)
            self.assertIn('Linux terminal',json.loads(output.getvalue())['error'])

    def test_recovery_command_preserves_sudo_choice_without_elevating_installer(self):
        self.args.sudo_picotool = True
        command = shlex.split(installer.continuation_command(self.args, {'serial':SERIAL,'transaction':str(self.root/'transaction.json')}))
        self.assertEqual(command[0],sys.executable)
        self.assertIn('--sudo-picotool',command)
        self.assertNotEqual(command[0],'sudo')


class PicotoolCompatibilityTests(unittest.TestCase):
    def tool(self, version, *, missing=None, usb=True):
        with tempfile.TemporaryDirectory() as temporary:
            binary = Path(temporary)/'picotool'
            binary.write_bytes(b'fixture executable')
            def command(arguments, **kwargs):
                if arguments[1:] == ['version']:
                    return 'picotool v'+version+' (Linux, fixture)'+('' if usb else ' (without USB support)')
                self.assertEqual(arguments[1], 'help')
                operation = arguments[2]
                options = {'info': '-a --ser', 'save': '-r -v -t --ser',
                           'load': '--ignore-partitions -v -u -x --ser',
                           'verify': '-t -o --ser', 'erase': '-r --ser'}[operation]
                return options.replace(missing[1], '') if missing and operation == missing[0] else options
            with patch.object(installer.shutil, 'which', return_value=str(binary)), \
                 patch.object(installer, 'command', side_effect=command):
                return installer.Picotool().identity

    def test_current_and_future_compatible_2x_releases_are_accepted(self):
        for version in ('2.3.0', '2.3.1', '2.3.8', '2.4.0', '2.99.12'):
            with self.subTest(version=version):
                identity = self.tool(version)
                self.assertTrue(identity['version'].startswith('picotool v'+version+' '))
                self.assertEqual(identity['sha256'], installer.sha(b'fixture executable'))

    def test_old_major_new_major_prerelease_and_usb_less_builds_refuse(self):
        for version in ('1.5.0', '2.2.9', '3.0.0', '2.3.1-rc1', 'not-a-version'):
            with self.subTest(version=version), self.assertRaises(installer.Refusal):
                self.tool(version)
        with self.assertRaisesRegex(installer.Refusal, 'USB support'):
            self.tool('2.3.1', usb=False)

    def test_each_required_usb_operation_refuses_missing_options(self):
        for operation, option in (('info', '-a'), ('info', '--ser'), ('save', '-r'), ('save', '-v'),
                                 ('load', '--ignore-partitions'), ('load', '-x'), ('load', '-u'),
                                 ('verify', '-o'), ('verify', '-t'), ('erase', '-r')):
            with self.subTest(operation=operation, option=option), self.assertRaisesRegex(installer.Refusal, operation):
                self.tool('2.4.0', missing=(operation, option))


class FinishedHistoryTests(unittest.TestCase):
    def record(self, root, name, *, recovery=False, stage='complete', operation='upgrade'):
        directory = root/(SERIAL+'-'+name)
        directory.mkdir()
        value = dict(schema='wsprrypico-usb-transaction/1', serial=SERIAL, operation=operation,
                     stage=stage, recovery_required=recovery)
        installer.save_json(directory/'transaction.json', value)
        (directory/'before.bin').write_bytes(b'private fixture backup')
        return directory, value

    def test_verified_application_finishes_at_limit_and_keeps_all_pending_backups(self):
        _, manifest, _ = fixture(modern=True)
        snapshot = dict(target=dict(device_id=installer.device_id(SERIAL), boot_id='b'*32),
            firmware=manifest['firmware_version'], source_revision=manifest['source']['revision'][:12],
            status=dict(job=dict(state='empty', output_active=False, owner_id=None),
                        standalone=dict(suspended=False, watermark_utc_ns='7')),
            config={'config': {'enabled': False}}, progress=dict(fields={}, draft_revision='1'),
            hostname={'saved': 'fixture.local'}, frequency={'frequency_hz': None}, calibration={'saved': None})
        board = dict(serial=SERIAL, mode='application', parent='fixed')
        class Management:
            def __init__(self, _): pass
            def __enter__(self): return self
            def __exit__(self, *_): pass
            def get(self, _): return {'phase': 'verification'}
            def finish_verification(self, _): pass
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            old = [self.record(root, str(index))[0] for index in range(2)]
            # Future timestamps must not evict the transaction just verified.
            for index, directory in enumerate(old):
                os.utime(directory, (installer.time.time()+3600+index,)*2)
            pending = [self.record(root, 'pending-'+str(index), recovery=True, stage='failed')[0] for index in range(8)]
            current, record = self.record(root, 'current', recovery=True, stage='launching_verification_boot')
            record['parent'] = 'fixed'
            args = SimpleNamespace(device=SERIAL)
            with patch.object(installer, 'discover', return_value=[board]), \
                 patch.object(installer, 'selected', return_value=board), \
                 patch.object(installer, 'public_snapshot', return_value=snapshot), \
                 patch.object(installer, 'Management', Management):
                result = installer.verify_application(args, None, record, current/'transaction.json', manifest, snapshot)
            self.assertEqual(result['stage'], 'complete')
            self.assertTrue(result['preserved'])
            self.assertNotIn('retention_warning', result)
            self.assertEqual(Path(result['transaction']), current/'transaction.json')
            self.assertEqual((current/'before.bin').read_bytes(), b'private fixture backup')
            complete = [p for p in root.glob('*/transaction.json') if not installer.decode(p.read_bytes())['recovery_required']]
            self.assertEqual(len(complete), 2)
            self.assertFalse(old[0].exists())
            for directory in pending:
                self.assertEqual((directory/'before.bin').read_bytes(), b'private fixture backup')

    def test_completed_refusal_is_trimmed_after_it_is_recorded(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            for index in range(8):
                directory, _ = self.record(root, str(index), stage='failed')
                os.utime(directory, (installer.time.time()+index+1,)*2)
            current, record = self.record(root, 'current', stage='failed')
            installer.trim_finished_history(record, current/'transaction.json')
            self.assertEqual(len(list(root.glob('*/transaction.json'))), 8)
            self.assertTrue(current.exists())

    def test_cleanup_failure_does_not_replace_the_completed_flash_result(self):
        with tempfile.TemporaryDirectory() as temporary:
            directory, record = self.record(Path(temporary), 'current')
            with patch.object(installer, 'prune_transactions', side_effect=PermissionError('/private/path')):
                installer.trim_finished_history(record, directory/'transaction.json')
            self.assertEqual(record['stage'], 'complete')
            self.assertFalse(record['recovery_required'])
            self.assertIn('retention_warning', record)
            self.assertNotIn('/private/path', record['retention_warning'])
            self.assertTrue((directory/'before.bin').exists())

    def test_pending_and_erase_results_never_trigger_finished_cleanup(self):
        for values in (dict(recovery_required=True), dict(operation='erase'), dict(record_write_failed=True)):
            record = dict(operation='upgrade', recovery_required=False)
            record.update(values)
            with self.subTest(values=values), patch.object(installer, 'prune_transactions') as prune:
                installer.trim_finished_history(record, Path('/unused/transaction.json'))
                prune.assert_not_called()


class EraseTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.root = Path(self.temp.name)
        self.board = dict(serial=SERIAL, mode='bootsel', parent='same-port', ports={})
        self.flash = bytearray(b'\x5a' * installer.FLASH_SIZE)
        self.calls = []
        self.fault = None
        test = self

        class Tool:
            identity = {'version': 'fixture', 'sha256': 'a' * 64}
            def __init__(self, _): pass
            def read_flash(self, *_): raise AssertionError('Erase must not copy old credentials')
            def run(self, serial, *args, **_):
                test.assertEqual(serial, SERIAL)
                test.calls.append(args)
                if args[0] == 'info':
                    return (' type: ' + ('RP2040' if test.fault == 'chip' else 'RP2350') +
                            '\n chipid: 0x' + ('0' * 16 if test.fault == 'identity' else serial.lower()) +
                            ('\n' if test.fault == 'unknown_size' else
                             '\n flash size: ' + ('2048K' if test.fault == 'size' else '4096K') + '\n'))
                if args[0] == 'erase':
                    if getattr(test, 'terminal_messages', None) is not None:
                        test.assertIn('BOOTSEL confirmed', test.terminal_messages.getvalue())
                        test.assertIn('Board identity verified.', test.terminal_messages.getvalue())
                    test.assertEqual(args, ('erase', '-r', '0x10000000', '0x10400000'))
                    record = next(value for p in test.root.glob('*/transaction.json')
                                  if (value := installer.decode(p.read_bytes())).get('operation') == 'erase'
                                  and value.get('stage') == 'erasing')
                    test.assertEqual(record['stage'], 'erasing')
                    test.assertTrue(record['recovery_required'])
                    test.flash[:] = b'\xff' * installer.FLASH_SIZE
                    if test.fault == 'partial': test.flash[-1] = 0  # Includes the E10 sector.
                    if test.fault == 'disconnect': raise installer.Refusal('USB disconnected during erase')
                    if test.fault == 'port': test.board['parent'] = 'changed-port'
                    return ''
                if args[0] == 'verify':
                    test.assertEqual(args[2:], ('-t', 'bin', '-o', '0x10000000'))
                    expected = args[1].read_bytes()
                    test.assertEqual(expected, b'\xff' * installer.FLASH_SIZE)
                    if test.fault == 'verify' or expected != test.flash:
                        raise installer.Refusal('Full flash comparison failed')
                    return ''
                raise AssertionError(args)

        self.context = contextlib.ExitStack()
        self.context.enter_context(patch.object(installer, 'Picotool', Tool))
        self.context.enter_context(patch.object(installer, 'discover', side_effect=lambda: [self.board]))
        self.context.enter_context(patch.object(installer, 'device_lock', lambda _: contextlib.nullcontext()))
        self.context.enter_context(patch.object(installer, 'private_directory', return_value=self.root))
        self.context.enter_context(patch.object(installer, 'Https', side_effect=AssertionError('Erase must work offline')))
        self.args = SimpleNamespace(device=SERIAL, yes=True, board='pico2_w', state_dir=self.root, picotool='fixture')

    def tearDown(self):
        self.context.close()
        self.temp.cleanup()

    def cli(self, arguments):
        with contextlib.redirect_stdout(io.StringIO()) as out:
            code = installer.main(arguments)
        return code, json.loads(out.getvalue())

    def test_cli_erases_and_verifies_all_flash_without_network_or_backup(self):
        code, result = self.cli(['erase', '--device', SERIAL, '--board', 'pico2_w', '--yes'])
        self.assertEqual(code, 0)
        self.assertTrue(result['erase_verified'])
        self.assertEqual(result['erased_bytes'], installer.FLASH_SIZE)
        self.assertEqual(result['stage'], 'complete')
        self.assertFalse(result['recovery_required'])
        self.assertEqual(self.flash, b'\xff' * installer.FLASH_SIZE)
        self.assertEqual([c[0] for c in self.calls], ['info', 'erase', 'verify'])
        self.assertEqual({p.name for p in Path(result['transaction']).parent.iterdir()}, {'transaction.json', 'blank.bin'})

    def test_terminal_menu_reaches_verified_erase_for_only_the_chosen_board(self):
        class Terminal(io.StringIO):
            def isatty(self): return True
        other = dict(serial='2545B6EFBF78028C', mode='bootsel', parent='other-port', ports={})
        with patch.object(installer, 'open', return_value=Terminal('1\n'), create=True), \
             patch.object(installer, 'discover', return_value=[other, self.board]), \
             patch.object(installer, 'prepare_standalone_picotool', return_value=None), \
             contextlib.redirect_stdout(io.StringIO()) as out, \
             contextlib.redirect_stderr(Terminal()) as messages:
            code = installer.main(['erase', '--board', 'pico2_w', '--yes'], human=True)
        result = json.loads(out.getvalue())
        self.assertEqual(code, 0)
        self.assertEqual(result['serial'], SERIAL)
        self.assertEqual(result['parent'], self.board['parent'])
        self.assertTrue(result['erase_verified'])
        self.assertFalse(result['recovery_required'])
        self.assertEqual(self.flash, b'\xff' * installer.FLASH_SIZE)
        self.assertIn('Erases firmware and all saved settings', messages.getvalue())

    def test_confirmation_and_image_selectors_refuse_before_usb(self):
        for extra in ([], ['--device', SERIAL], ['--device', SERIAL, '--yes'],
                      ['--device', SERIAL, '--board', 'pico2_w'],
                      ['--device', SERIAL, '--board', 'pico2_w', '--yes', '--version', 'anything'],
                      ['--device', SERIAL, '--board', 'pico2_w', '--yes', '--bundle', '/unused']):
            with self.subTest(extra=extra):
                code, result = self.cli(['erase', *extra])
                self.assertEqual(code, 2)
                self.assertFalse(result['recovery_required'])
                self.assertFalse(self.calls)

    def test_erase_retains_old_host_backups_beyond_normal_retention_limits(self):
        backups=[]
        for index in range(4):
            directory=self.root/(SERIAL+'-old-'+str(index));directory.mkdir()
            (directory/'transaction.json').write_bytes(encoded(dict(schema='wsprrypico-usb-transaction/1',
                serial=SERIAL,stage='complete',recovery_required=False)))
            backup=directory/'before.bin';backup.write_bytes(b'private fixture backup');backups.append(backup)
            os.utime(directory,(1,1))
        code,result=self.cli(['erase','--device',SERIAL,'--board','pico2_w','--yes'])
        self.assertEqual(code,0);self.assertTrue(result['erase_verified'])
        self.assertTrue(all(p.read_bytes()==b'private fixture backup' for p in backups))

    def test_wrong_chip_and_identity_never_erase(self):
        for self.fault in ('chip', 'identity'):
            with self.subTest(fault=self.fault), self.assertRaises(installer.TransactionFailure):
                installer.erase_transaction(self.args)
        self.assertTrue(all(c[0] == 'info' for c in self.calls))
        self.assertEqual(self.flash[0], 0x5a)

    def test_menu_selection_is_rechecked_under_lock_before_erase(self):
        for changed in ([], [dict(self.board, parent='other-port')],
                        [dict(self.board, mode='application')]):
            with self.subTest(changed=changed), \
                 patch.object(installer, 'discover', return_value=changed), \
                 patch.object(installer, 'private_directory') as private:
                self.args.selected_parent = self.board['parent']
                self.args.selected_mode = self.board['mode']
                with self.assertRaises(installer.Refusal):
                    installer.erase_transaction(self.args)
                private.assert_not_called()
                self.assertFalse(self.calls)

    def test_uniform_blank_and_content_size_guesses_do_not_block_confirmed_board_erase(self):
        for initial in (0x5a, 0xff):
            self.flash[:]=bytes([initial])*installer.FLASH_SIZE
            self.fault='unknown_size'
            result=installer.erase_transaction(self.args)
            self.assertTrue(result['erase_verified'])
            self.assertEqual(self.flash,b'\xff'*installer.FLASH_SIZE)
        self.fault='size'  # A content-derived 2048K guess is not geometry.
        self.assertTrue(installer.erase_transaction(self.args)['erase_verified'])

    def test_missing_durable_intent_never_authorizes_erase(self):
        real_save = installer.save_json
        def fail_intent(path, record):
            if record['stage'] == 'erasing': raise OSError('Intent could not be saved')
            return real_save(path, record)
        with patch.object(installer, 'save_json', side_effect=fail_intent), self.assertRaises(installer.TransactionFailure):
            installer.erase_transaction(self.args)
        self.assertEqual([c[0] for c in self.calls], ['info'])
        self.assertEqual(self.flash[0], 0x5a)

    def test_partial_erase_last_byte_and_disconnection_never_report_success(self):
        for self.fault in ('partial', 'disconnect', 'verify', 'port'):
            self.board['parent'] = 'same-port'
            with self.subTest(fault=self.fault):
                code, result = self.cli(['erase', '--device', SERIAL, '--board', 'pico2_w', '--yes'])
                self.assertEqual(code, 3)
                self.assertFalse(result['erase_verified'])
                self.assertTrue(result['recovery_required'])
                self.assertEqual(result['stage'], 'failed')

    def test_failed_erase_recovers_on_same_board_and_port_without_image_or_backup(self):
        self.fault = 'partial'
        with self.assertRaises(installer.TransactionFailure) as caught:
            installer.erase_transaction(self.args)
        self.args.transaction = Path(caught.exception.result['transaction'])
        self.fault = None
        self.board['parent'] = 'other-port'
        with self.assertRaises(installer.TransactionFailure): installer.recover_transaction(self.args)
        self.board['parent'] = 'same-port'
        result = installer.recover_transaction(self.args)
        self.assertTrue(result['erase_verified'])
        self.assertFalse(result['recovery_required'])

    def test_running_application_only_prepares_manual_handoff_and_requires_disabled_schedule(self):
        self.board['mode'] = 'application'
        snapshot = {'target': {'device_id': installer.device_id(SERIAL)}, 'config': {'config': {'enabled': False}}}
        with patch.object(installer, 'public_snapshot', return_value=snapshot), \
             patch.object(installer, 'admit_snapshot') as admission:
            result = installer.erase_transaction(self.args)
            admission.assert_called_once_with(snapshot)
            self.assertTrue(result['manual_bootsel_required'])
            self.assertEqual(result['stage'], 'awaiting_bootsel')
            self.assertFalse(self.calls)
            self.assertFalse(list(self.root.glob('*/blank.bin')))
            snapshot['config']['config']['enabled'] = True
            with self.assertRaises(installer.Refusal): installer.erase_transaction(self.args)
        self.board['mode'] = 'bootsel'
        self.args.transaction = Path(result['transaction'])
        self.assertTrue(installer.recover_transaction(self.args)['erase_verified'])

    def test_software_erase_persists_reset_intent_and_verifies_same_board(self):
        self.board['mode'] = 'application'
        self.args.software_bootsel = True
        snapshot = {'target': {'device_id': installer.device_id(SERIAL)},
                    'revision': 'revision-fixture', 'config': {'config': {'enabled': False}}}
        test = self
        class Maintenance:
            def __init__(self, board): pass
            def __enter__(self): return self
            def __exit__(self, *_): pass
            def enter_bootsel(self, value):
                test.assertEqual(value, snapshot)
                records = [installer.decode(p.read_bytes()) for p in test.root.glob('*/transaction.json')]
                test.assertEqual(records[-1]['stage'], 'entering_bootsel')
                test.assertEqual(records[-1]['preflight_revision'], snapshot['revision'])
                test.board['mode'] = 'bootsel'
        with patch.object(installer, 'public_snapshot', return_value=snapshot), \
             patch.object(installer, 'admit_snapshot'), patch.object(installer, 'Management', Maintenance):
            result = installer.erase_transaction(self.args)
        self.assertTrue(result['erase_verified'])
        self.assertFalse(result['manual_bootsel_required'])
        self.assertEqual(self.flash, b'\xff' * installer.FLASH_SIZE)

    def test_software_erase_reset_intent_failure_never_resets(self):
        self.board['mode'] = 'application'
        self.args.software_bootsel = True
        snapshot = {'target': {'device_id': installer.device_id(SERIAL)},
                    'revision': 'revision-fixture', 'config': {'config': {'enabled': False}}}
        real_save = installer.save_json
        def fail_intent(path, record):
            if record['stage'] == 'entering_bootsel': raise OSError('disk full')
            real_save(path, record)
        with patch.object(installer, 'public_snapshot', return_value=snapshot), \
             patch.object(installer, 'admit_snapshot'), patch.object(installer, 'save_json', side_effect=fail_intent), \
             patch.object(installer, 'Management') as management, self.assertRaises(installer.TransactionFailure):
            installer.erase_transaction(self.args)
        management.assert_not_called()
        self.assertFalse(self.calls)

    def test_software_erase_unconfirmed_reset_retains_recovery_without_flash(self):
        self.board['mode'] = 'application'
        self.args.software_bootsel = True
        snapshot = {'target': {'device_id': installer.device_id(SERIAL)},
                    'revision': 'revision-fixture', 'config': {'config': {'enabled': False}}}
        with patch.object(installer, 'public_snapshot', return_value=snapshot), \
             patch.object(installer, 'admit_snapshot'), patch.object(installer, 'Management'), \
             patch.object(installer.time, 'monotonic', side_effect=[0, 16]), \
             self.assertRaises(installer.TransactionFailure) as caught:
            installer.erase_transaction(self.args)
        self.assertTrue(caught.exception.result['recovery_required'])
        self.assertFalse(self.calls)

    def test_software_erase_wrong_port_and_duplicate_identity_never_flash(self):
        snapshot = {'target': {'device_id': installer.device_id(SERIAL)},
                    'revision': 'revision-fixture', 'config': {'config': {'enabled': False}}}
        for duplicate in (False, True):
            self.board.update(mode='application', parent='same-port')
            self.args.software_bootsel = True
            test = self
            class Maintenance:
                def __init__(self, board): pass
                def __enter__(self): return self
                def __exit__(self, *_): pass
                def enter_bootsel(self, _):
                    test.board['mode'] = 'bootsel'
                    if not duplicate: test.board['parent'] = 'wrong-port'
            def discovery():
                return [self.board, dict(self.board)] if duplicate and self.board['mode']=='bootsel' else [self.board]
            with patch.object(installer, 'public_snapshot', return_value=snapshot), \
                 patch.object(installer, 'admit_snapshot'), patch.object(installer, 'Management', Maintenance), \
                 patch.object(installer, 'discover', side_effect=discovery), self.assertRaises(installer.TransactionFailure):
                installer.erase_transaction(self.args)
            self.assertFalse(self.calls)

    def test_software_bootsel_flag_is_erase_only_json_refusal(self):
        code, result = self.cli(['discover', '--software-bootsel'])
        self.assertEqual(code, 2)
        self.assertFalse(result['ok'])
        self.assertFalse(self.calls)

    def prepare_wait(self):
        self.board['mode'] = 'application'
        snapshot = {'target': {'device_id': installer.device_id(SERIAL)}, 'config': {'config': {'enabled': False}}}
        with patch.object(installer, 'public_snapshot', return_value=snapshot), patch.object(installer, 'admit_snapshot'):
            return installer.erase_transaction(self.args)

    def test_terminal_erase_waits_through_disconnect_and_other_board_then_verifies(self):
        application = dict(self.board, mode='application')
        other = dict(self.board, serial='0' * 16)
        sightings = iter(([application], [application], [], [other], [self.board]))
        snapshot = {'target': {'device_id': installer.device_id(SERIAL)}, 'config': {'config': {'enabled': False}}}
        messages = InteractiveSelectionTests.Terminal()
        self.terminal_messages = messages
        with patch.object(installer, 'discover', side_effect=lambda: next(sightings, [self.board])), \
             patch.object(installer, 'public_snapshot', return_value=snapshot), patch.object(installer, 'admit_snapshot'), \
             patch.object(installer, 'prepare_standalone_picotool'), patch.object(installer.time, 'sleep'), \
             contextlib.redirect_stdout(InteractiveSelectionTests.Terminal()), contextlib.redirect_stderr(messages):
            code = installer.main(['erase', '--device', SERIAL, '--board', 'pico2_w', '--yes'], human=True)
        self.assertEqual(code, 0)
        self.assertEqual([c[0] for c in self.calls], ['info', 'erase', 'verify'])
        self.assertIn('This installer is still running', messages.getvalue())
        self.assertIn('No second command is needed', messages.getvalue())
        self.assertIn(f'For Pico {SERIAL}:\n\n  1.', messages.getvalue())
        self.assertIn('Release BOOTSEL after reconnecting.\n\n', messages.getvalue())
        self.assertIn('\n\nBOOTSEL confirmed\n\n', messages.getvalue())
        self.assertLess(messages.getvalue().index('BOOTSEL confirmed'),
                        messages.getvalue().index('Erase all 4 MiB'))
        self.assertNotIn('recover --transaction', messages.getvalue())
        self.assertNotIn('Transaction:', messages.getvalue())
        self.assertEqual(self.flash, b'\xff' * installer.FLASH_SIZE)

    def test_wait_timeout_cancel_and_changed_port_preserve_transaction_without_erasing(self):
        for failure in ('timeout', 'cancel', 'port'):
            with self.subTest(failure=failure):
                self.board['parent'] = 'same-port'
                result = self.prepare_wait()
                if failure == 'port': self.board['parent'] = 'other-port'
                with patch.object(installer.time, 'monotonic', side_effect=[0, 2] if failure == 'timeout' else [0, 0]), \
                     patch.object(installer.time, 'sleep', side_effect=KeyboardInterrupt), \
                     contextlib.redirect_stderr(io.StringIO()), \
                     self.assertRaises(installer.TransactionFailure) as caught:
                    installer.wait_for_erase_bootsel(self.args, result, timeout=1)
                self.assertTrue(caught.exception.result['recovery_required'])
                self.assertEqual(caught.exception.result['stage'], 'awaiting_bootsel')
                self.assertTrue(Path(result['transaction']).is_file())
                self.assertFalse(self.calls)
                self.assertEqual(self.flash[0], 0x5a)

    def test_terminal_timeout_prints_continuation_and_redirected_output_does_not_wait(self):
        result = self.prepare_wait()
        for terminal in (True, False):
            with self.subTest(terminal=terminal):
                output = InteractiveSelectionTests.Terminal() if terminal else io.StringIO()
                messages = InteractiveSelectionTests.Terminal()
                failure = installer.TransactionFailure('Timed out waiting for BOOTSEL', result, Path(result['transaction']))
                with patch.object(installer, 'erase_transaction', return_value=result), \
                     patch.object(installer, 'prepare_standalone_picotool', return_value=None), \
                     patch.object(installer, 'wait_for_erase_bootsel', side_effect=failure) as wait, \
                     contextlib.redirect_stdout(output), contextlib.redirect_stderr(messages):
                    code = installer.main(['erase', '--device', SERIAL, '--board', 'pico2_w', '--yes'], human=True)
                if terminal:
                    wait.assert_called_once()
                    self.assertEqual(code, 3)
                    self.assertIn('installer has stopped', messages.getvalue())
                    self.assertIn('copy and run this entire command', messages.getvalue())
                    self.assertIn('recover --transaction', messages.getvalue())
                else:
                    wait.assert_not_called()
                    self.assertEqual(code, 0)
                    self.assertEqual(json.loads(output.getvalue())['stage'], 'awaiting_bootsel')
                self.assertFalse(self.calls)


class InteractiveSelectionTests(unittest.TestCase):
    OTHER = '2545B6EFBF78028C'

    class Terminal(io.StringIO):
        def isatty(self):
            return True

    def invoke(self, arguments=None, answer='1\n', fresh=None, human=True, tty=True, open_error=None, boards=None):
        boards = [dict(serial=self.OTHER, mode='bootsel', parent='1-1.4', ports={}),
                  dict(serial=SERIAL, mode='application', parent='1-1.3', ports={})] if boards is None else boards
        terminal = self.Terminal(answer) if isinstance(answer, str) else answer
        messages = self.Terminal() if tty else io.StringIO()
        net = Network('devel')
        def transaction(args, *_):
            return dict(stage='complete', serial=args.device, preserved=True, recovery_required=False)
        with patch.object(installer, 'open', return_value=terminal, side_effect=open_error, create=True) as opened, \
             patch.object(installer, 'discover', side_effect=[boards, boards if fresh is None else fresh]) as discovery, \
             patch.object(installer, 'Https', return_value=net) as network, \
             patch.object(installer, 'prepare_standalone_picotool', return_value=None) as tools, \
             patch.object(installer, 'transaction', side_effect=transaction) as programming, \
             patch.object(installer, 'erase_transaction', side_effect=transaction) as erasing, \
             patch.object(installer, 'Picotool', side_effect=AssertionError('Real USB tool opened')), \
             patch.object(installer, 'public_snapshot', side_effect=AssertionError('Unselected USB device opened')), \
             contextlib.redirect_stdout(io.StringIO()) as output, contextlib.redirect_stderr(messages):
            code = installer.main(['upgrade', '--board', 'pico2_w', '--yes'] if arguments is None else arguments, human=human)
        return SimpleNamespace(code=code, result=json.loads(output.getvalue()), messages=messages.getvalue(),
                               opened=opened, discovery=discovery, network=network, programming=programming,
                               erasing=erasing, tools=tools)

    def refused(self, result):
        self.assertEqual(result.code, 2)
        self.assertFalse(result.result['ok'])
        self.assertFalse(result.result['recovery_required'])
        result.network.assert_not_called()
        result.programming.assert_not_called()
        result.erasing.assert_not_called()

    def test_erase_menu_accepts_running_and_bootsel_boards_with_destructive_guidance(self):
        for answer, serial, mode, parent in (('1\n', SERIAL, 'application', '1-1.3'),
                                            ('2\n', self.OTHER, 'bootsel', '1-1.4')):
            with self.subTest(mode=mode):
                result = self.invoke(['erase', '--board', 'pico2_w', '--yes'], answer=answer)
                self.assertEqual(result.code, 0)
                result.programming.assert_not_called()
                result.network.assert_not_called()
                args = result.erasing.call_args.args[0]
                self.assertEqual((args.device, args.selected_mode, args.selected_parent), (serial, mode, parent))
                self.assertTrue(args.yes)
                self.assertEqual(args.board, 'pico2_w')
                self.assertIn('Select the Pico to erase:', result.messages)
                self.assertIn('Erases firmware and all saved settings', result.messages)
                self.assertNotIn('Use upgrade to keep settings', result.messages)

    def test_erase_menu_refuses_without_confirmation_terminal_or_current_identity(self):
        arguments = ['erase', '--board', 'pico2_w', '--yes']
        cases = [dict(answer='\n'), dict(answer=''), dict(answer='q\n'), dict(tty=False),
                 dict(open_error=OSError('no terminal')), dict(boards=[]), dict(human=False),
                 dict(arguments=arguments + ['--json-only']), dict(arguments=['erase', '--yes']),
                 dict(arguments=['erase', '--board', 'pico2_w']),
                 dict(arguments=arguments + ['--version', 'anything']),
                 dict(fresh=[]), dict(fresh=[dict(serial=SERIAL, mode='bootsel', parent='1-1.3')]),
                 dict(fresh=[dict(serial=SERIAL, mode='application', parent='other-port')])]
        for kwargs in cases:
            with self.subTest(kwargs=kwargs):
                self.refused(self.invoke(**({'arguments': arguments} | kwargs)))

    def test_explicit_erase_device_bypasses_menu_for_all_entry_points(self):
        for human, extra in ((True, []), (False, []), (True, ['--json-only'])):
            result = self.invoke(['erase', '--device', SERIAL, '--board', 'pico2_w', '--yes', *extra], human=human)
            self.assertEqual(result.code, 0)
            result.opened.assert_not_called()
            result.erasing.assert_called_once()

    def test_menu_orders_serials_and_passes_only_chosen_device_to_preserving_transaction(self):
        result = self.invoke()
        self.assertEqual(result.code, 0)
        self.assertTrue(result.result['preserved'])
        self.assertEqual(result.result['serial'], SERIAL)
        self.assertIn('1. USB ' + SERIAL, result.messages)
        self.assertIn('2. USB ' + self.OTHER, result.messages)
        self.assertIn('Running firmware; USB port 1-1.3', result.messages)
        self.assertIn('BOOTSEL; USB port 1-1.4', result.messages)
        self.assertIn('Selected Pico ' + SERIAL, result.messages)
        self.assertEqual(result.discovery.call_count, 2)
        result.opened.assert_called_once_with('/dev/tty', encoding='utf-8')
        args = result.programming.call_args.args[0]
        self.assertEqual((args.operation, args.board, args.yes, args.device), ('upgrade', 'pico2_w', True, SERIAL))
        self.assertEqual(args.selected_parent, '1-1.3')
        self.assertEqual(args.selected_mode, 'application')

    def test_bootsel_upgrade_refuses_before_tool_setup_network_or_transaction(self):
        for arguments, answer in ((None, '2\n'),
                                  (['upgrade', '--device', self.OTHER, '--board', 'pico2_w', '--yes'], '')):
            with self.subTest(arguments=arguments):
                result = self.invoke(arguments, answer=answer)
                self.refused(result)
                result.tools.assert_not_called()
                self.assertEqual(result.result['error_code'], 'device_mode_mismatch')
                self.assertEqual(result.result['observed_mode'], 'bootsel')
                for detail in ('install instead of upgrade', 'existing saved data', 'without holding BOOTSEL', 'recover command'):
                    self.assertIn(detail, result.result['error'])

    def test_invalid_choices_repeat_without_default_selection(self):
        result = self.invoke(answer='0\n99\n-1\nabc\n' + '9' * 5000 + '\n1\n')
        self.assertEqual(result.result['serial'], SERIAL)
        self.assertEqual(result.messages.count('Enter one of the listed numbers'), 5)
        result.programming.assert_called_once()

    def test_install_menu_selects_bootsel_board_and_preserves_existing_guidance(self):
        result = self.invoke(['install', '--board', 'pico2_w', '--yes'], answer='2\n')
        self.assertEqual(result.code, 0)
        self.assertEqual(result.result['serial'], self.OTHER)
        self.assertIn('Select the Pico to install:', result.messages)
        self.assertIn('The selected Pico is in BOOTSEL', result.messages)

    def test_install_on_running_firmware_explains_preserving_upgrade_without_downloading(self):
        result = self.invoke(['install', '--board', 'pico2_w', '--yes'])
        self.refused(result)
        result.tools.assert_not_called()
        self.assertIn('upgrade instead of install', result.result['error'])

    def test_cancel_empty_eof_and_interrupt_never_start_firmware_work(self):
        class Interrupted(self.Terminal):
            def readline(self, *_):
                raise KeyboardInterrupt
        for answer in ('\n', 'q\n', 'Q\n', '', Interrupted()):
            with self.subTest(answer=repr(answer)):
                result = self.invoke(answer=answer)
                self.refused(result)
                self.assertIn('selection cancelled; no firmware was written', result.result['error'])

    def test_missing_terminal_or_boards_refuse_with_actionable_reason(self):
        for kwargs, reason in ((dict(tty=False), '--device SERIAL'),
                               (dict(open_error=OSError('no controlling terminal')), '--device SERIAL'),
                               (dict(boards=[]), 'No supported USB Pico')):
            with self.subTest(kwargs=kwargs):
                result = self.invoke(**kwargs)
                self.refused(result)
                self.assertIn(reason, result.result['error'])

    def test_changed_or_disconnected_choice_never_falls_back_to_another_board(self):
        for fresh in ([dict(serial=self.OTHER, mode='bootsel', parent='1-1.4', ports={})],
                      [dict(serial=SERIAL, mode='application', parent='other-port', ports={})],
                      [dict(serial=SERIAL, mode='bootsel', parent='1-1.3', ports={})]):
            with self.subTest(fresh=fresh):
                self.refused(self.invoke(fresh=fresh))

    def test_device_change_during_image_resolution_refuses_under_lock_before_transaction(self):
        files, manifest, _ = fixture('main', modern=True)
        image = installer.verify_bundle(files, 'main')[1]
        for operation, mode in (('install', 'bootsel'), ('upgrade', 'application')):
            board = dict(serial=SERIAL, mode=mode, parent='1-1.3', ports={})
            other_mode = dict(board, mode='application' if mode == 'bootsel' else 'bootsel')
            for menu_board, changed in ((board, []), (board, [dict(board, parent='1-1.7')]),
                                        (board, [other_mode]), (other_mode, [board])):
                with self.subTest(operation=operation, menu_board=menu_board, changed=changed):
                    state = {'resolved': False, 'locked': False}
                    def resolve(*_):
                        state['resolved'] = True
                        return files, manifest, image
                    @contextlib.contextmanager
                    def lock(serial):
                        self.assertEqual(serial, SERIAL)
                        state['locked'] = True
                        try:
                            yield
                        finally:
                            state['locked'] = False
                    def discover():
                        if state['resolved']:
                            self.assertTrue(state['locked'])
                            return changed
                        return [menu_board]
                    with patch.object(installer, 'open', return_value=self.Terminal('1\n'), create=True), \
                         patch.object(installer, 'discover', side_effect=discover), \
                         patch.object(installer, 'resolve', side_effect=resolve), \
                         patch.object(installer, 'recent_ci', return_value={}), \
                         patch.object(installer, 'device_lock', side_effect=lock), \
                         patch.object(installer, 'Picotool'), \
                         patch.object(installer, 'private_directory', side_effect=AssertionError('Transaction created')) as private, \
                         patch.object(installer, 'public_snapshot', side_effect=AssertionError('USB opened')) as snapshot, \
                         contextlib.redirect_stderr(self.Terminal()), \
                         contextlib.redirect_stdout(io.StringIO()) as output:
                        code = installer.main([operation, '--board', 'pico2_w', '--yes'], human=True)
                    result = json.loads(output.getvalue())
                    self.assertEqual(code, 2)
                    self.assertFalse(result['ok'])
                    self.assertFalse(result['recovery_required'])
                    private.assert_not_called()
                    snapshot.assert_not_called()

    def test_single_board_still_requires_deliberate_selection(self):
        board = dict(serial=SERIAL, mode='application', parent='1-1.3', ports={})
        self.refused(self.invoke(boards=[board], answer='\n'))
        self.assertEqual(self.invoke(boards=[board], answer='1\n').result['serial'], SERIAL)

    def test_imported_and_json_only_entry_points_never_open_terminal(self):
        for kwargs in (dict(human=False), dict(arguments=['upgrade', '--board', 'pico2_w', '--yes', '--json-only'])):
            with self.subTest(kwargs=kwargs):
                result = self.invoke(**kwargs)
                self.refused(result)
                result.opened.assert_not_called()
                result.discovery.assert_not_called()
                self.assertEqual(result.messages, '')

    def test_explicit_device_bypasses_menu_in_all_entry_points(self):
        for human, extra in ((True, []), (False, []), (True, ['--json-only'])):
            with self.subTest(human=human, extra=extra):
                result = self.invoke(['upgrade', '--device', SERIAL, '--board', 'pico2_w', '--yes', *extra], human=human)
                self.assertEqual(result.code, 0)
                self.assertEqual(result.result['serial'], SERIAL)
                result.opened.assert_not_called()
                self.assertEqual(result.discovery.call_count, 1)
                self.assertEqual(result.messages, '')

    def test_board_and_operation_confirmation_are_required_before_menu(self):
        for arguments in (['upgrade', '--board', 'pico2_w'], ['upgrade', '--yes']):
            with self.subTest(arguments=arguments):
                result = self.invoke(arguments)
                self.refused(result)
                result.opened.assert_not_called()

    def test_read_only_and_explicit_recovery_or_erase_commands_never_offer_menu(self):
        for operation in ('discover', 'plan', 'snapshot', 'recover', 'erase'):
            with self.subTest(operation=operation):
                result = self.invoke([operation])
                result.opened.assert_not_called()
                self.assertNotIn('Choose 1-', result.messages)
                result.programming.assert_not_called()
                self.assertEqual(result.code, 0 if operation in ('discover', 'plan') else 2)


class StandaloneGuidanceTests(unittest.TestCase):
    def waiting(self):
        return dict(operation='upgrade', stage='awaiting_bootsel', manual_bootsel_required=True,
                    recovery_required=True, serial=SERIAL, transaction='/private/fixture/transaction.json')

    def invoke(self, record, operation='upgrade', failure=False, human=True, extra=(), messages=None, terminal_output=False):
        messages = io.StringIO() if messages is None else messages
        stdout = InteractiveSelectionTests.Terminal() if terminal_output else io.StringIO()
        with tempfile.NamedTemporaryFile() as transaction, \
             patch.object(installer, 'selected', return_value=dict(serial=SERIAL, mode='bootsel' if operation == 'install' else 'application', parent='1-1.3')), \
             patch.object(installer, 'Https', return_value=Network('devel')), \
             patch.object(installer, 'prepare_standalone_picotool', return_value=None), \
             patch.object(installer, 'transaction', return_value=record,
                          side_effect=installer.TransactionFailure('not ready', record, Path(record['transaction'])) if failure else None), \
             patch.object(installer, 'recover_transaction', return_value=record,
                          side_effect=installer.TransactionFailure('not ready', record, Path(record['transaction'])) if failure else None), \
             contextlib.redirect_stdout(stdout) as output, \
             contextlib.redirect_stderr(messages):
            recovery = ['--transaction', transaction.name] if operation == 'recover' else []
            status = installer.main([operation, '--device', SERIAL, '--board', 'pico2_w', '--yes', *recovery, *extra], human=human)
        expected = {**record, 'schema':'wsprrypico-usb-result/1', 'installer_version':installer.INSTALLER_VERSION,
                    'ok':not failure}
        if failure:
            expected['error'] = 'not ready'
        if terminal_output and human and '--json-only' not in extra and messages.isatty():
            self.assertEqual(output.getvalue(), '')
            self.assertNotIn('wsprrypico-usb-result/1', messages.getvalue())
        else:
            self.assertEqual(output.getvalue(), json.dumps(expected, sort_keys=True) + '\n')
        self.assertEqual(status, 3 if failure else 0)
        return messages.getvalue()

    def test_waiting_upgrade_explains_reconnect_and_continuation(self):
        messages = self.invoke(self.waiting())
        for detail in ('no firmware has been written', SERIAL, 'Unplug', 'Hold BOOTSEL',
                       'same physical USB port', 'Release BOOTSEL', 'do not edit its settings',
                       'recover', '--transaction /private/fixture/transaction.json', '--yes',
                       'Keep USB connected until programming and verification finish'):
            self.assertIn(detail, messages)

    def test_terminal_success_waiting_and_failure_are_distinct_without_raw_json(self):
        cases = ((dict(operation='upgrade', stage='complete', serial=SERIAL, version='1.0.0-beta.1',
                       preserved=True, recovery_required=False), False, 'Firmware verified'),
                 (self.waiting(), False, 'Action required'),
                 (dict(self.waiting(), stage='failed', failure_stage='programming', program_authorized=True),
                  True, 'Unable to continue'))
        for record, failure, expected in cases:
            with self.subTest(stage=record['stage']):
                messages = self.invoke(record, failure=failure, terminal_output=True,
                                       messages=InteractiveSelectionTests.Terminal())
                self.assertIn(expected, messages)
                if record['stage'] != 'complete':
                    self.assertNotIn('Firmware verified', messages)
                    self.assertIn('recover --transaction', messages)
                if failure:
                    self.assertNotIn('no firmware has been written', messages)

    def test_terminal_sections_have_blank_lines_before_and_after_headings(self):
        record = dict(stage='complete', serial=SERIAL, version='1.0.0-beta.1',
                      preserved=True, recovery_required=False)
        messages = self.invoke(record, operation='install', terminal_output=True,
                               messages=InteractiveSelectionTests.Terminal())
        self.assertTrue(messages.startswith('\nWsprryPico USB installer\n\n'))
        for heading in ('Check USB programming tools', 'Check firmware',
                        'Install firmware', 'Firmware verified'):
            with self.subTest(heading=heading):
                self.assertIn('\n\n' + heading + '\n\n', messages)

    def test_json_only_and_imported_results_stay_json_even_when_stdout_is_a_terminal(self):
        for kwargs in (dict(extra=['--json-only']), dict(human=False)):
            with self.subTest(kwargs=kwargs):
                self.assertEqual(self.invoke(self.waiting(), terminal_output=True,
                    messages=InteractiveSelectionTests.Terminal(), **kwargs), '')

    def test_preflight_refusal_does_not_invent_pending_recovery_for_tool_cleanup(self):
        cleanup = []
        manager = SimpleNamespace(cleanup=lambda args, pending: cleanup.append(pending), close=lambda: None)
        with patch.object(installer, 'selected', return_value=dict(serial=SERIAL, mode='application', parent='1-1.3')), \
             patch.object(installer, 'Https', return_value=Network('devel')), \
             patch.object(installer, 'prepare_standalone_picotool', return_value=manager), \
             patch.object(installer, 'transaction', side_effect=installer.Refusal('preflight refused')), \
             contextlib.redirect_stdout(io.StringIO()) as output:
            code = installer.main(['upgrade', '--device', SERIAL, '--board', 'pico2_w', '--yes'], human=True)
        self.assertEqual(code, 2)
        self.assertFalse(json.loads(output.getvalue())['recovery_required'])
        self.assertEqual(cleanup, [False])

    def test_failed_pending_continuation_keeps_retry_guidance(self):
        record = dict(self.waiting(), stage='failed', failure_stage='awaiting_bootsel')
        messages = self.invoke(record, operation='recover', failure=True)
        self.assertIn('BOOTSEL reconnect required', messages)
        self.assertIn('recover --transaction', messages)
        self.assertNotIn('installation complete', messages.lower())

    def test_programming_failure_offers_bootsel_recovery_without_untouched_claim(self):
        record = dict(self.waiting(), stage='failed', failure_stage='programming',
                      program_authorized=True, manual_bootsel_required=False)
        messages = self.invoke(record, failure=True)
        self.assertIn('Installation is incomplete', messages)
        self.assertIn('BOOTSEL recovery is required', messages)
        self.assertIn('Hold BOOTSEL', messages)
        self.assertIn('recover --transaction', messages)
        self.assertNotIn('no firmware has been written', messages)

    def test_verification_failure_preserves_hold_and_offers_retry_without_unplug(self):
        for stage in ('launching_verification_boot', 'application_verified_maintenance_held',
                      'verification_release_requested'):
            with self.subTest(stage=stage):
                record = dict(self.waiting(), stage='failed', failure_stage=stage,
                              program_authorized=True, manual_bootsel_required=False)
                messages = self.invoke(record, operation='recover', failure=True)
                self.assertIn('Keep Pico ' + SERIAL + ' connected', messages)
                self.assertIn('recover --transaction', messages)
                self.assertNotIn('Unplug', messages)
                self.assertNotIn('Hold BOOTSEL', messages)

    def test_imported_main_and_json_only_remain_quiet(self):
        self.assertEqual(self.invoke(self.waiting(), human=False), '')
        self.assertEqual(self.invoke(self.waiting(), extra=['--json-only']), '')
        self.assertEqual(self.invoke(self.waiting(), operation='install', extra=['--json-only']), '')

    def test_modern_complete_and_unrelated_failure_do_not_request_reconnect(self):
        self.assertEqual(self.invoke(dict(stage='complete', serial=SERIAL)), '')
        for record in (dict(self.waiting(), manual_bootsel_required=False),
                       dict(self.waiting(), program_authorized=True),
                       dict(self.waiting(), stage='failed', failure_stage='launching_verification_boot')):
            with self.subTest(record=record):
                self.assertEqual(self.invoke(record), '')

    def test_initial_install_confirms_ready_board_and_keeps_json_result(self):
        messages = self.invoke(dict(stage='complete', serial=SERIAL), operation='install')
        for detail in ('The selected Pico is in BOOTSEL', 'Keep USB connected', 'Existing saved data will stop'):
            self.assertIn(detail, messages)
        self.assertNotIn('Hold BOOTSEL', messages)
        self.assertNotIn('recover --transaction', messages)

    def test_disconnected_stderr_cannot_change_result_or_exit_status(self):
        class Disconnected(io.StringIO):
            def write(self, text):
                raise BrokenPipeError('terminal closed')
        for failure in (False, True):
            with self.subTest(failure=failure):
                record = dict(self.waiting(), stage='failed', failure_stage='awaiting_bootsel') if failure else self.waiting()
                self.invoke(record, failure=failure, messages=Disconnected())

    def test_command_formatting_failure_cannot_replace_json_result(self):
        for failure in (False, True):
            with self.subTest(failure=failure), \
                 patch.object(installer, 'continuation_command', side_effect=OSError('directory unavailable')):
                record = dict(self.waiting(), stage='failed', failure_stage='awaiting_bootsel') if failure else self.waiting()
                self.assertEqual(self.invoke(record, failure=failure), '')

    def test_local_continuation_executes_literal_arguments_and_custom_paths(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary).resolve()
            hostile = "with spaces ' \" $HOME $(touch INJECTED) `touch INJECTED`;"
            script = root / (hostile + '.py')
            script.write_text('import json,sys\nprint(json.dumps(sys.argv[1:]))\n')
            state = root / hostile / 'state'
            transaction = state / 'transaction.json'
            tool = 'tools/' + hostile + '/picotool'
            args = SimpleNamespace(picotool=tool, state_dir=state)
            record = dict(self.waiting(), transaction=str(transaction))
            with patch.object(installer, '__file__', str(script)), \
                 patch.dict(os.environ, {'WSPRRY_PICO_USB_INSTALLER_REVISION':''}):
                command = installer.continuation_command(args, record)
            result = subprocess.run(['bash', '-c', command], cwd=root, text=True, capture_output=True, timeout=10)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(json.loads(result.stdout), ['recover', '--transaction', str(transaction),
                '--device', SERIAL, '--board', 'pico2_w', '--yes', '--picotool=' + str(Path(tool).absolute()),
                '--state-dir', str(state)])
            self.assertFalse((root / 'INJECTED').exists())

    def test_leading_dash_tool_name_reaches_recovery_parser(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            args = SimpleNamespace(picotool='--custom-picotool', state_dir=root)
            record = dict(self.waiting(), transaction=str(root / 'missing' / 'transaction.json'))
            with patch.dict(os.environ, {'WSPRRY_PICO_USB_INSTALLER_REVISION':''}):
                command = installer.continuation_command(args, record)
            result = subprocess.run(['bash', '-c', command], text=True, capture_output=True, timeout=10)
        self.assertEqual(result.returncode, 2)
        self.assertIn('Select an existing private transaction.json', json.loads(result.stdout)['error'])
        self.assertEqual(result.stderr, '')

    def test_unvalidated_bootstrap_revision_cannot_enter_command(self):
        args = SimpleNamespace(picotool='picotool', state_dir=Path('/private/state'))
        with patch.dict(os.environ, {'WSPRRY_PICO_USB_INSTALLER_REVISION':'$(touch INJECTED)'}):
            command = installer.continuation_command(args, self.waiting())
        self.assertNotIn('curl', command)
        self.assertNotIn('INJECTED', command)
        self.assertEqual(shlex.split(command)[:2], [sys.executable, str(Path(installer.__file__).resolve())])

    def bootstrap_fixture(self, root):
        revision = 'a' * 40
        tools = root / 'tools'; tools.mkdir()
        source = root / 'source'; source.mkdir()
        (source / 'install_usb.sh').write_bytes((ROOT / 'scripts/install_usb.sh').read_bytes())
        record = dict(self.waiting(), transaction=str(root / "private ' $HOME $(touch INJECTED) `touch INJECTED`" / 'transaction.json'))
        Path(record['transaction']).parent.mkdir()
        Path(record['transaction']).write_text('{}')
        _, manifest, proof = fixture('main')
        overrides = (f"\n    resolve = lambda *a: ({{'ci-publication.json':{encoded(proof)!r}}}, {manifest!r}, b'')\n"
                     f"    discover = lambda: [dict(serial={SERIAL!r}, mode='application', parent='1-1.3', ports={{}})]\n"
                     "    prepare_standalone_picotool = lambda args: None\n"
                     "    recent_ci = lambda *a: {}\n"
                     f"    transaction = lambda *a: {record!r}\n"
                     "    def recover_transaction(args):\n"
                     "        print(json.dumps(vars(args), default=str), file=sys.stderr)\n"
                     "        return {'stage':'complete'}\n")
        core = (ROOT / 'scripts/usb_installer.py').read_text().replace(
            "if __name__ == '__main__':\n", "if __name__ == '__main__':\n" + overrides)
        (source / 'usb_installer.py').write_text(core)
        (source / 'release-manifest-2.schema.json').write_text('{}')
        curl = tools / 'curl'
        curl.write_text('#!' + sys.executable + '\n' +
            'import json,os,sys\nfrom pathlib import Path\n'
            'url=sys.argv[-1]\n'
            'with open(os.environ["CURL_LOG"],"a") as log: log.write(url+"\\n")\n'
            'if os.environ.get("CURL_FAIL"): sys.exit(22)\n'
            'if url.endswith("commits/devel"): print(json.dumps({"sha":"' + revision + '"}))\n'
            'else: sys.stdout.buffer.write((Path(os.environ["CURL_SOURCE"])/url.rsplit("/",1)[-1]).read_bytes())\n')
        curl.chmod(0o700)
        temporary = root / 'temporary'; temporary.mkdir()
        environment = dict(os.environ, PATH=str(tools) + os.pathsep + os.environ['PATH'],
                           CURL_LOG=str(root / 'curl.log'), CURL_SOURCE=str(source), TMPDIR=str(temporary),
                           WSPRRY_PICO_USB_INSTALLER_REVISION='')
        return environment, revision, record, temporary

    @unittest.skipIf(os.geteuid() == 0, 'Bootstrap requires an ordinary user')
    def test_piped_bootstrap_keeps_exact_temporary_installer_until_group_relaunch_exits(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary).resolve()
            environment, revision, _, downloads = self.bootstrap_fixture(root)
            source = root / 'source'
            overrides = '''
    if os.environ.get('WSPRRY_PICO_SERIAL_ACCESS_RETRIED') == '1':
        print(json.dumps({'installer': __file__, 'uid': os.getuid(),
                          'schema_present': (Path(__file__).parent / 'ci/release-manifest-2.schema.json').is_file(),
                          'revision': os.environ['WSPRRY_PICO_USB_INSTALLER_REVISION']}))
        sys.exit(0)
    from types import SimpleNamespace
    from unittest.mock import patch
    group = SimpleNamespace(gr_gid=999999, gr_mem=[pwd.getpwuid(os.getuid()).pw_name])
    port = SimpleNamespace(st_mode=stat.S_IFCHR | 0o660, st_gid=group.gr_gid)
    original_stat = os.stat
    def fixture_stat(path, *args, **kwargs):
        return port if str(path) == '/dev/fixture-serial' else original_stat(path, *args, **kwargs)
    args = SimpleNamespace(device='1545B6EFBF78028C', selected_parent='1-1.3')
    retry = SerialAccessRetry(args, {'recovery_required': False},
                              SerialAccessDenied('fixture permission denial', '/dev/fixture-serial'))
    with patch.object(grp, 'getgrnam', return_value=group), patch.object(os, 'stat', side_effect=fixture_stat), \\
         patch.object(os, 'getgroups', return_value=[]):
        sys.exit(continue_with_serial_access(retry, ['discover']))
'''
            core = (ROOT / 'scripts/usb_installer.py').read_text().replace(
                "if __name__ == '__main__':\n", "if __name__ == '__main__':\n" + overrides)
            (source / 'usb_installer.py').write_text(core)
            sg = root / 'tools/sg'
            sg.write_text('#!/bin/sh\n[ "$1" = dialout ] && [ "$2" = -c ] || exit 91\nexec /bin/sh -c "$3"\n')
            sg.chmod(0o700)
            result = subprocess.run(['bash', '-s', '--', 'discover'],
                                    input=(source / 'install_usb.sh').read_text(),
                                    env=environment, cwd=root, text=True, capture_output=True, timeout=20)
            self.assertEqual(result.returncode, 0, result.stderr)
            observed = json.loads(result.stdout)
            self.assertTrue(observed['schema_present'])
            self.assertEqual(observed['uid'], os.getuid())
            self.assertEqual(observed['revision'], revision)
            self.assertTrue(str(observed['installer']).startswith(str(downloads)))
            self.assertFalse(Path(observed['installer']).exists())
            self.assertEqual(list(downloads.iterdir()), [])
            urls = (root / 'curl.log').read_text().splitlines()
            self.assertEqual(len(urls), 3)
            self.assertTrue(all('/' + revision + '/' in url for url in urls if not url.endswith('commits/devel')))

    @unittest.skipIf(os.geteuid() == 0, 'Bootstrap requires an ordinary user')
    def test_saved_bootstrap_uses_adjacent_pair_from_another_working_directory(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary).resolve()
            environment, _, _, _ = self.bootstrap_fixture(root)
            source = root / 'source'
            (source / 'ci').mkdir()
            (source / 'ci/release-manifest-2.schema.json').write_text('{}')
            (source / 'usb_installer.py').write_text(
                'import json,os,sys\nfrom pathlib import Path\n'
                'print(json.dumps({"args":sys.argv[1:],"pin":os.environ.get("WSPRRY_PICO_USB_INSTALLER_REVISION"),'
                '"schema":(Path(__file__).parent/"ci/release-manifest-2.schema.json").read_text()}))\n')
            environment['WSPRRY_PICO_USB_INSTALLER_REVISION'] = 'a' * 40
            for arguments in ([], ['erase', '--device', SERIAL, '--board', 'pico2_w', '--yes']):
                with self.subTest(arguments=arguments):
                    result = subprocess.run(['bash', str(source / 'install_usb.sh'), '--local-installer', *arguments],
                                            env=environment, cwd=root, text=True, capture_output=True, timeout=10)
                    self.assertEqual(result.returncode, 0, result.stderr)
                    self.assertTrue(result.stderr.startswith('\nUsing the local USB installer'))
                    actual = json.loads(result.stdout)
                    self.assertEqual(actual['args'], arguments or ['discover'])
                    self.assertIsNone(actual['pin'])
                    self.assertEqual(actual['schema'], '{}')
                    self.assertFalse((root / 'curl.log').exists())
            (source / 'ci/release-manifest-2.schema.json').unlink()
            result = subprocess.run(['bash', str(source / 'install_usb.sh'), '--local-installer'],
                                    env=environment, cwd=root, text=True, capture_output=True, timeout=10)
            self.assertEqual(result.returncode, 2)
            self.assertIn('Local installer is incomplete', result.stderr)
            self.assertFalse((root / 'curl.log').exists())

    @unittest.skipIf(os.geteuid() == 0, 'Bootstrap requires an ordinary user')
    def test_default_downloads_despite_adjacent_pair_and_piped_local_option_refuses(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary).resolve()
            environment, _, _, _ = self.bootstrap_fixture(root)
            source = root / 'source'
            (source / 'ci').mkdir()
            (source / 'ci/release-manifest-2.schema.json').write_text('{}')
            result = subprocess.run(['bash', str(source / 'install_usb.sh'), 'discover'],
                                    env=environment, cwd=root, text=True, capture_output=True, timeout=10)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn('devices', json.loads(result.stdout))
            self.assertNotIn('Using the local', result.stderr)
            self.assertEqual(len((root / 'curl.log').read_text().splitlines()), 3)
            (root / 'curl.log').unlink()
            result = subprocess.run(['bash', '-s', '--', '--local-installer', 'discover'],
                                    input=(source / 'install_usb.sh').read_text(),
                                    env=environment, cwd=root, text=True, capture_output=True, timeout=10)
            self.assertEqual(result.returncode, 2)
            self.assertIn('requires a saved install_usb.sh', result.stderr)
            self.assertFalse((root / 'curl.log').exists())

    @unittest.skipIf(os.geteuid() == 0, 'Bootstrap requires an ordinary user')
    def test_piped_bootstrap_uses_terminal_selection_and_formats_terminal_or_redirected_results(self):
        # Feed Bash's script through stdin while the operator answers /dev/tty.
        # Public downloads and programming are substituted; no USB is opened.
        for columns, answer, stdout_tty in ((100, b'bad\n1\n', False), (40, b'\n', False),
                                            (100, b'1\n', True), (40, b'2\n', True)):
            with self.subTest(columns=columns, stdout_tty=stdout_tty), tempfile.TemporaryDirectory() as temporary:
                root = Path(temporary).resolve()
                environment, _, _, downloads = self.bootstrap_fixture(root)
                core = root / 'source/usb_installer.py'
                devices = [dict(serial=SERIAL, mode='application', parent='1-1.3', ports={}),
                           dict(serial=InteractiveSelectionTests.OTHER, mode='bootsel', parent='1-1.4', ports={})]
                core.write_text(core.read_text().replace('    sys.exit(main(human=True))',
                    f'    discover = lambda: {devices!r}\n'
                    "    transaction = lambda args, *a: dict(stage='complete', serial=args.device, preserved=True, recovery_required=False)\n"
                    '    sys.exit(main(human=True))'))
                master, slave = pty.openpty()
                fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack('4H', 24, columns, 0, 0))
                def claim_terminal():
                    os.setsid()
                    fcntl.ioctl(2, termios.TIOCSCTTY, 0)
                process = None
                try:
                    process = subprocess.Popen(['bash', '-s', '--', 'upgrade', '--board', 'pico2_w', '--yes'],
                        stdin=subprocess.PIPE, stdout=slave if stdout_tty else subprocess.PIPE, stderr=slave,
                        cwd=root, env=environment, preexec_fn=claim_terminal)
                    os.close(slave)
                    slave = None
                    process.stdin.write((ROOT / 'scripts/install_usb.sh').read_bytes())
                    process.stdin.close()
                    process.stdin = None
                    transcript = bytearray()
                    deadline = time.monotonic() + 10
                    while b'press Enter to cancel: ' not in transcript:
                        self.assertLess(time.monotonic(), deadline, transcript.decode(errors='replace'))
                        if select.select([master], [], [], 0.1)[0]:
                            transcript.extend(os.read(master, 4096))
                    os.write(master, answer)
                    output = bytearray()
                    streams = {master: transcript}
                    if not stdout_tty:
                        streams[process.stdout.fileno()] = output
                    deadline = time.monotonic() + 10
                    # Drain both streams before wait(): macOS can hold a session
                    # leader in exit until its controlling PTY has been drained.
                    while streams:
                        self.assertLess(time.monotonic(), deadline, transcript.decode(errors='replace'))
                        for descriptor in select.select(list(streams), [], [], 0.1)[0]:
                            try:
                                data = os.read(descriptor, 4096)
                            except OSError as error:
                                if descriptor != master or error.errno != installer.errno.EIO:
                                    raise
                                data = b''
                            if data:
                                streams[descriptor].extend(data)
                            else:
                                del streams[descriptor]
                    os.close(master)
                    master = None
                    process.wait(timeout=5)
                    if not stdout_tty:
                        process.stdout.close()
                    text = transcript.decode()
                    result = None if stdout_tty else json.loads(output)
                    if stdout_tty:
                        self.assertEqual(output, b'')
                        self.assertNotIn('wsprrypico-usb-result/1', text)
                        self.assertIn('WsprryPico USB installer', text)
                    else:
                        self.assertEqual(len(output.splitlines()), 1)
                    self.assertIn('1. USB ' + SERIAL, text)
                    self.assertIn('2. USB ' + InteractiveSelectionTests.OTHER, text)
                    self.assertIn('Running firmware; USB port 1-1.3', text)
                    self.assertIn('BOOTSEL; USB port 1-1.4', text)
                    self.assertEqual(list(downloads.iterdir()), [])
                    if columns == 100:
                        self.assertEqual(process.returncode, 0, text)
                        if stdout_tty:
                            self.assertIn('Firmware verified', text)
                            self.assertIn('Check firmware', text)
                        else:
                            self.assertEqual(result['serial'], SERIAL)
                            self.assertTrue(result['preserved'])
                            self.assertIn('Enter one of the listed numbers', text)
                    else:
                        self.assertEqual(process.returncode, 2, text)
                        if stdout_tty:
                            self.assertIn('Unable to continue', text)
                            self.assertIn('First installation:', text)
                            self.assertNotIn('Check firmware', text)
                            self.assertNotIn('Firmware verified', text)
                        else:
                            self.assertFalse(result['recovery_required'])
                            self.assertIn('selection cancelled', result['error'])
                finally:
                    if master is not None:
                        os.close(master)
                    if process is not None and process.poll() is None:
                        process.kill()
                        process.communicate(timeout=5)
                    if slave is not None:
                        os.close(slave)

    @unittest.skipIf(os.geteuid() == 0, 'Bootstrap requires an ordinary user')
    def test_piped_bootstrap_continuation_survives_cleanup_and_pins_revision(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary).resolve()
            environment, revision, record, downloads = self.bootstrap_fixture(root)
            first = subprocess.run(['bash', '-s', '--', 'upgrade', '--device', SERIAL, '--board', 'pico2_w',
                                    '--yes', '--picotool', "tools/custom ' picotool", '--state-dir', str(root / 'state')],
                input=(ROOT / 'scripts/install_usb.sh').read_text(), env=environment, cwd=root,
                text=True, capture_output=True, timeout=10)
            self.assertEqual(first.returncode, 0, first.stderr)
            self.assertEqual(json.loads(first.stdout)['stage'], 'awaiting_bootsel')
            self.assertEqual(list(downloads.iterdir()), [])
            command = next(line.strip() for line in first.stderr.splitlines() if line.startswith('  bash '))
            self.assertNotIn('wsprrypico-usb.', command)
            second = subprocess.run(['bash', '-c', command], env=environment, cwd=root,
                                    text=True, capture_output=True, timeout=10)
            self.assertEqual(second.returncode, 0, second.stderr)
            self.assertEqual(json.loads(second.stdout)['stage'], 'complete')
            arguments = json.loads(next(line for line in second.stderr.splitlines() if line.startswith('{')))
            self.assertEqual(arguments['transaction'], record['transaction'])
            self.assertEqual(arguments['device'], SERIAL)
            self.assertEqual(arguments['board'], 'pico2_w')
            self.assertTrue(arguments['yes'])
            self.assertEqual(arguments['picotool'], str(root / "tools/custom ' picotool"))
            self.assertEqual(arguments['state_dir'], str(root / 'state'))
            urls = (root / 'curl.log').read_text().splitlines()
            self.assertEqual(sum(url.endswith('commits/devel') for url in urls), 1)
            self.assertTrue(all('/' + revision + '/' in url for url in urls if not url.endswith('commits/devel')))
            self.assertEqual(list(downloads.iterdir()), [])
            self.assertFalse((root / 'INJECTED').exists())
            failed = subprocess.run(['bash', '-c', command], env=dict(environment, CURL_FAIL='1'), cwd=root,
                                    text=True, capture_output=True, timeout=10)
            self.assertNotEqual(failed.returncode, 0)
            self.assertEqual(failed.stdout, '')

    @unittest.skipIf(os.geteuid() == 0, 'Bootstrap requires an ordinary user')
    def test_bootstrap_rejects_bad_revision_before_network(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary).resolve()
            environment, _, _, downloads = self.bootstrap_fixture(root)
            environment['WSPRRY_PICO_USB_INSTALLER_REVISION'] = '$(touch INJECTED)'
            result = subprocess.run(['bash', '-s'], input=(ROOT / 'scripts/install_usb.sh').read_text(),
                                    env=environment, cwd=root, text=True, capture_output=True, timeout=10)
            self.assertEqual(result.returncode, 2)
            self.assertIn('full lowercase Git commit SHA', result.stderr)
            self.assertFalse((root / 'curl.log').exists())
            self.assertFalse((root / 'INJECTED').exists())
            self.assertEqual(list(downloads.iterdir()), [])


class ControlSnapshotTransitionTests(unittest.TestCase):
    def capture(self, *, old=False, upgrade=False, wrong=False, malformed=None):
        calls = []
        class Management:
            hello = {'target': {'device_id': 'a' * 32, 'boot_id': 'b' * 32},
                     'body': json.dumps({'firmware': '0.0.0-devel'})}
            etags = {}
            def __init__(self, device): pass
            def __enter__(self): return self
            def __exit__(self, *args): pass
            def get(self, path, *, absent_ok=False):
                calls.append(path)
                if malformed and path.endswith('/' + malformed): return []
                if old and path == '/api/control/v1/capabilities':
                    if absent_ok: return installer.CONTROL_RESOURCE_ABSENT
                    raise installer.Refusal('Required current control resource unavailable')
                self.etags[path] = 'revision'
                return {'contract': 'unknown' if wrong else 'Wsprry-Control/1',
                        'source_revision': 'c' * 12}
        with patch.object(installer, 'Management', Management):
            value = installer.public_snapshot({'serial': SERIAL, 'parent': 'physical-parent'},
                                              pre_reset_upgrade=upgrade)
        return value, calls

    def test_reset_compares_saved_settings_across_supported_config_formats(self):
        old = {'config': {'config': {'version': 1, 'enabled': False, 'gpio_drive_ma': 8}},
               'progress': {'fields': {}, 'draft_revision': '1'}, 'hostname': {'saved': None},
               'frequency': {'frequency_hz': None}, 'calibration': {'saved': None},
               'status': {'standalone': {'watermark_utc_ns': '0', 'suspended': False}}}
        current = copy.deepcopy(old)
        current['config']['contract'] = 'Wsprry-Control/1'
        del current['config']['config']['version']
        self.assertEqual(installer.saved_semantics(old), installer.saved_semantics(current))
        current['config']['config']['gpio_drive_ma'] = 12
        self.assertNotEqual(installer.saved_semantics(old), installer.saved_semantics(current))
        old['config']['config']['version'] = 2
        self.assertEqual(installer.saved_semantics(old)['config']['gpio_drive_ma'],8)
        old['config']['config']['version'] = 99
        with self.assertRaises(installer.Refusal): installer.saved_semantics(old)

    def test_malformed_current_documents_do_not_select_legacy_capture(self):
        for resource in ('capabilities','status','config','progress'):
            with self.subTest(resource=resource), self.assertRaisesRegex(installer.Refusal, 'Malformed'):
                self.capture(upgrade=True, malformed=resource)

    def test_current_snapshot_never_uses_old_namespace(self):
        value, calls = self.capture()
        self.assertTrue(all(path.startswith('/api/control/v1/') for path in calls))
        self.assertEqual(value['revision'], 'revision')
        self.assertIn('/api/control/v1/progress', calls)

    def test_only_explicit_pre_reset_upgrade_can_capture_old_settings(self):
        with self.assertRaises(installer.Refusal): self.capture(old=True)
        value, calls = self.capture(old=True, upgrade=True)
        self.assertEqual(calls[0], '/api/control/v1/capabilities')
        self.assertIn('/api/v1/config/4', calls)
        self.assertEqual(value['source_revision'], 'c' * 12)

    def test_unknown_contract_refuses_without_legacy_capture(self):
        with self.assertRaisesRegex(installer.Refusal, 'Unknown control contract'):
            self.capture(upgrade=True, wrong=True)


class SignalLayoutTests(unittest.TestCase):
    def test_all_previous_layouts(self):
        candidate = {'update': {'application_end': '103da000'}}
        for old in ('103ea000', '103ec000', '103ee000', '103f0000'):
            prior = {'update': {'application_end': old}}
            flash = bytearray([255]) * installer.FLASH_SIZE
            record = {'initialize_history': old != '103ea000'}
            installer.authorize_storage_migration(record, prior, candidate, flash)
            for pos in (installer.SIGNAL_START, installer.HISTORY_START - 1):
                flash[pos] = 0
                with self.assertRaisesRegex(installer.Refusal, 'Signal journal area'):
                    installer.authorize_storage_migration(record, prior, candidate, flash)
                flash[pos] = 255
            with self.assertRaisesRegex(installer.Refusal, 'Rollback'):
                installer.require_storage_transition(candidate, prior)
        installer.require_storage_transition(candidate, candidate)

    def test_recovery_private_wifi_and_redacted_progress(self):
        for size in (2048, 4096):
            def slot(seq, fields, tail=b''):
                data = json.dumps(dict(schema='saved-progress/3', fields=fields,
                                       receipt='0'*64, outcomes={})).encode()
                if size == 4096 and not tail:
                    data = b'DRF4' + data
                data += tail
                block = bytearray(b'\xff'*size)
                struct.pack_into('<8sQI', block, 0, b'WWPSTOR3' if size == 4096 else b'WWPSTOR2',
                                 seq, len(data))
                block[32:32+len(data)] = data
                struct.pack_into('<I', block, size-4, zlib.crc32(block[:-4]))
                return bytes(block)

            secret = 'private-test-value'
            wifi = dict(ssid='fixture', password=secret)
            private = dict(ntp_ipv4='pool.ntp.org', wifi=wifi)
            public = dict(private, wifi=dict(wifi, password=None))
            old = slot(15, dict(private, callsign='AA0NT'), b'\0'+bytes(9) if size == 4096 else b'')
            media = old + b'\xff'*(4096-size) + slot(14, dict(private, wifi=dict(wifi, password='older-value'))) + b'\xff'*(4096-size)
            def check(fields, view=public):
                installer.check_migration_append(media, old+slot(16, fields)+media[2*size:], view)
            check(private)
            self.assertIsNone(public['wifi']['password'])
            for changed in ('older-value', '', None, 'different'):
                with self.assertRaises(installer.Refusal) as refused:
                    check(dict(private, wifi=dict(wifi, password=changed)))
                self.assertNotIn(secret, str(refused.exception))
            for view in (private, dict(public, wifi=None), dict(public, ntp_ipv4='changed'),
                         dict(public, wifi=dict(ssid='other', password=None))):
                with self.assertRaises(installer.Refusal):
                    check(private, view)

    def test_signal_projection(self):
        saved = dict(config=dict(enabled=False, station={'callsign':'AA0NT'}, schedules=[1],
                                 wifi={'ssid':'network'}, gps=dict(daylight='night', receiver='gps'),
                                 gray_line={}, gpio_drive_ma=8),
                     progress_fields=dict(callsign='AA0NT', enabled=True, gpio_drive_ma=6),
                     frequency=14095600, message_schedule={'enabled':False}, draft_revision='5',
                     watermark_utc_ns='900')
        result = installer.signal_transition_v1(saved)
        self.assertEqual(result, dict(config=dict(enabled=False, station=dict(callsign='', locator='', power_dbm=0),
            schedules=[], expires_utc_s=0, wifi={'ssid':'network'}, gps=dict(daylight='always', receiver='gps'),
            gpio_drive_ma=8), progress_fields=dict(gpio_drive_ma=6), frequency=None,
            message_schedule=None, draft_revision='6', watermark_utc_ns='900'))
        self.assertEqual(saved['config']['gps']['daylight'], 'night')

    def test_verified_legacy_permissions(self):
        for wspr in (True, False):
            for cw in (True, False):
                snapshot = {'config': {'config': {'enabled': wspr}},
                            'status': {'job': {'state': 'empty', 'output_active': False, 'owner_id': None},
                                       'standalone': {'suspended': False}},
                            'message_schedule': {'schema': 'message-schedule', 'contract': 'Wsprry-Control/1',
                                                 'pause_pending': False, 'state': 'paused', 'saved': {'enabled': cw}}}
                if wspr or cw:
                    with self.assertRaises(installer.Refusal):
                        installer.admit_signal_transition(snapshot)
                else:
                    installer.admit_signal_transition(snapshot)
                    del snapshot['message_schedule']['saved']
                    with self.assertRaises(installer.Refusal):
                        installer.admit_signal_transition(snapshot)
                    del snapshot['message_schedule']
                    with self.assertRaises(installer.Refusal):
                        installer.admit_signal_transition(snapshot)


class HistoryLayoutTests(unittest.TestCase):
    def test_explicit_legacy_migration_and_irreversible_boundary(self):
        prior = {'update': {'application_end': '103ec000'}}
        candidate = {'update': {'application_end': '103ea000'}}
        flash = bytearray(b'\xff' * installer.FLASH_SIZE)
        flash[installer.HISTORY_START:installer.HISTORY_END] = b'v' * (8192)
        flash[installer.HISTORY_END] = 29  # Old UDP settings must survive.
        with self.assertRaisesRegex(installer.Refusal, 'initialize-history-storage'):
            installer.authorize_storage_migration({}, prior, candidate, flash)
        record = {'initialize_history': True, 'protect_history': True}
        installer.authorize_storage_migration(record, prior, candidate, flash)
        self.assertTrue(record['initialize_history_pending'])
        installer.save_upgrade_backup(record, candidate, flash)
        redacted = installer.erased_history(flash)
        self.assertEqual(record['backup_sha256'], installer.sha(redacted))
        self.assertEqual(record['history_sha256'], installer.sha(b'v' * 8192))
        self.assertEqual(redacted[installer.HISTORY_END:], flash[installer.HISTORY_END:])
        self.assertEqual(installer.history_region(redacted), b'\xff' * 8192)
        with self.assertRaisesRegex(installer.Refusal, 'History enrollment journal'):
            installer.require_storage_transition(candidate, prior)
        with self.assertRaisesRegex(installer.Refusal, 'verified legacy layout'):
            installer.authorize_storage_migration({'initialize_history': True}, candidate, candidate, flash)

    def test_programming_readback_redacts_retained_history(self):
        secret = b'commissioned secret'
        flash = b'\xff' * installer.HISTORY_START + secret
        flash = flash.ljust(installer.FLASH_SIZE, b'\xff')
        def read(serial, destination):
            destination.write_bytes(flash)
            return flash
        tool = SimpleNamespace(read_flash=read)
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / 'before.bin'
            observed = installer.read_transaction_flash(tool, SERIAL, path, {'protect_history': True})
            self.assertEqual(observed, flash)
            self.assertNotIn(secret, path.read_bytes())
            self.assertEqual(path.stat().st_mode & 0o777, 0o600)

    def test_manifest_refuses_mixed_contract_and_boundary(self):
        schema = installer.decode(installer.SCHEMA.read_bytes())['properties']['update']
        common = {'ordinary_update_erases_settings': False, 'whole_flash_erase_required': False,
                  'unset_frequency_transmits': False, 'first_frequency_save_enables_schedule': False,
                  'rollback': 'hold'}
        for version, address in ((2, '103ec000'), (3, '103ea000'), (4, '103da000')):
            installer.schema_check(dict(common, storage_contract=version, application_end=address), schema)
            with self.assertRaises(installer.Refusal):
                installer.schema_check(dict(common, storage_contract=5-version, application_end=address), schema)


class SharedDeviceLockTests(unittest.TestCase):
    def test_existing_lock_opens_without_create_and_preserves_inode(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / 'shared.lock'
            path.write_text('foreign owner metadata')
            identity = path.stat().st_ino
            original = os.open
            def protected_open(name, flags, *args):
                if Path(name).exists() and flags & os.O_CREAT:
                    raise PermissionError('protected_regular')
                return original(name, flags, *args)
            with patch.object(installer.os, 'open', side_effect=protected_open):
                fd = installer.open_device_lock(path)
                os.close(fd)
            self.assertEqual(path.stat().st_ino, identity)
            self.assertEqual(path.read_text(), 'foreign owner metadata')

    def test_concurrent_first_creator_reopens_without_replacing_lock(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / 'shared.lock'
            original = os.open
            def raced_open(name, flags, *args):
                if flags & os.O_CREAT:
                    path.write_text('concurrent owner')
                return original(name, flags, *args)
            with patch.object(installer.os, 'open', side_effect=raced_open):
                fd = installer.open_device_lock(path)
                os.close(fd)
            self.assertEqual(path.read_text(), 'concurrent owner')

    def test_symlink_lock_never_opens_or_changes_target(self):
        with tempfile.TemporaryDirectory() as directory:
            target = Path(directory) / 'target'
            target.write_text('retained')
            path = Path(directory) / 'shared.lock'
            path.symlink_to(target)
            with self.assertRaises(OSError):
                installer.open_device_lock(path)
            self.assertEqual(target.read_text(), 'retained')


if __name__ == '__main__':
    unittest.main()
