#!/usr/bin/env python3
"""WsprryPico's shared USB installer. Python 3.10+, no third-party modules.

Network inputs are data. Programming uses only validated private transaction
copies and an explicitly selected USB serial. Full-flash erase is a separate,
explicitly confirmed operation; install and upgrade preserve saved state.
"""
from __future__ import annotations

import sys

if sys.version_info < (3, 10):
    sys.stderr.write('Python ' + sys.version.split()[0] + ' is unsupported; install Python 3.10 or newer from '
                     'https://www.python.org/downloads/ or your OS package manager, then rerun.\n')
    raise SystemExit(2)
if sys.platform not in ('linux', 'darwin'):
    sys.stderr.write('This USB installer supports macOS and Linux. Native Windows and Git Bash are unsupported; '
                     'use a supported host.\n')
    raise SystemExit(2)

import argparse
import contextlib
from datetime import datetime, timezone
from email.utils import parsedate_to_datetime
import errno
import fcntl
import grp
import hashlib
import io
import json
import os
from pathlib import Path
import platform
import plistlib
import pwd
import re
import select
import shlex
import shutil
import stat
import struct
import zlib
import subprocess
import tarfile
import tempfile
import termios
import textwrap
import time
import urllib.error
import urllib.parse
import urllib.request
import uuid
import zipfile

INSTALLER_VERSION = '0.3.0'
CI_VERIFICATION_JOBS = ('host-tests', 'firmware-build', 'verify')
CONTROL_RESOURCE_ABSENT = object()  # Explicit acknowledged 404, never JSON null.
REPOSITORY = 'WsprryPi/WsprryPico'
API = 'https://api.github.com/repos/' + REPOSITORY + '/'
DOWNLOAD = 'https://github.com/' + REPOSITORY + '/releases/download/'
FIRMWARE_MANIFEST_SCHEMA = 2
SCHEMA = Path(__file__).parent / 'ci/release-manifest-2.schema.json'
SCHEMA_BYTES = None  # A deployed adapter may supply its verified immutable bytes.
HISTORY_START = 0x3EA000
HISTORY_END = 0x3EC000
HISTORY_ERASED = b'\xff' * (HISTORY_END - HISTORY_START)
SIGNAL_START = 0x3DA000
PERSISTENT_START = SIGNAL_START
FLASH_SIZE = 0x400000
PICOTOOL_MIN_VERSION = (2, 3, 0)
PICOTOOL_OPTIONS = {
    'info': ('-a', '--ser'),
    'save': ('-r', '-v', '-t', '--ser'),
    'load': ('--ignore-partitions', '-v', '-u', '-x', '--ser'),
    'verify': ('-t', '-o', '--ser'),
    'erase': ('-r', '--ser'),
}
TOOL_RELEASE = 'v2.3.1-0'
TOOL_DOWNLOADS = {
    'mac': ('picotool-2.3.1-mac.zip', 1894547,
            '7bb3cea5d9f1b000fc758cf4b54774fda5c16a9899d342ef6b0c30138988793b'),
    'aarch64-lin': ('picotool-2.3.1-aarch64-lin.tar.gz', 970927,
                    '8cce5579c92e77c0439f34d4f49d37b1dc7d1e7c455233398f2e7b49599f67aa'),
    'x86_64-lin': ('picotool-2.3.1-x86_64-lin.tar.gz', 1027494,
                   '878a1a1e7d8336b8be60300c7218f366d9790c0d3a211b181d6d172e80b1248e'),
}
TOOL_ORIGIN = 'https://github.com/raspberrypi/pico-sdk-tools/releases/download/'
MAX_DOWNLOAD = 16 * 1024 * 1024
HEX40 = r'[0-9a-f]{40}'
HEX64 = r'[0-9a-f]{64}'
SERIAL = r'[0-9A-F]{16}'
VERSION = r'0\.1\.0-ci\.([1-9][0-9]{0,19})\.([1-9][0-9]{0,5})'
# Shared with CI through this standalone, standard-library-only module. Keeping
# the policy here preserves the three-file deployed installer contract.
SEMVER = (r'(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)'
          r'(?:-((?:0|[1-9][0-9]*|[0-9]*[A-Za-z-][0-9A-Za-z-]*)'
          r'(?:\.(?:0|[1-9][0-9]*|[0-9]*[A-Za-z-][0-9A-Za-z-]*))*))?'
          r'(?:\+([0-9A-Za-z-]+(?:\.[0-9A-Za-z-]+)*))?')
MAX_VERSION = 128


class Refusal(ValueError):
    """An unsafe, unsupported, or incomplete operation; never a fallback."""


class PicotoolFailure(Refusal):
    def __init__(self, message, result):
        super().__init__(message)
        self.usb_access_error = any(marker in (result.stderr + result.stdout).decode('utf-8', errors='replace').lower()
                                    for marker in ('libusb_error_access', 'permission denied',
                                                   'insufficient permissions', 'no accessible rp'))


def version_kind(version):
    """Classify bounded SemVer independently of publication authorization."""
    match = re.fullmatch(SEMVER, version) if isinstance(version, str) and len(version) <= MAX_VERSION else None
    if not match:
        raise Refusal('Invalid semantic firmware version')
    if re.fullmatch(VERSION, version):
        return 'ci'
    if re.fullmatch(r'0\.1\.0-testing\.[1-9][0-9]{0,5}', version):
        return 'testing'
    if match[4] and match[4].split('.')[0] in ('ci', 'testing'):
        raise Refusal('Reserved CI/testing version identity')
    return 'prerelease' if match[4] is not None else 'stable'


def validation_ref(event, ref):
    """Manual Codex feature builds are previews, never deployment candidates."""
    return event == 'workflow_dispatch' and isinstance(ref, str) and re.fullmatch(
        r'refs/heads/codex/[A-Za-z0-9][A-Za-z0-9._/-]{0,150}', ref) is not None


def firmware_channel(version, workflow):
    """Bind version kind to the actual workflow ref, never its display name."""
    kind = version_kind(version)
    event, ref = workflow['event'], workflow['ref']
    if kind in ('prerelease', 'stable'):
        require(event in ('push', 'workflow_dispatch') and ref == 'refs/tags/v' + version,
                'Release version requires its exact tag ref')
        return 'release', kind, True
    require(event in ('push', 'workflow_dispatch', 'pull_request'), 'Unsupported build event')
    if event == 'pull_request':
        require(kind == 'ci' and re.fullmatch(r'refs/pull/[1-9][0-9]*/merge', ref), 'Invalid preview identity')
        stream = 'pull-request'
    elif validation_ref(event, ref):
        stream = 'validation'
    else:
        require(ref in ('refs/heads/main', 'refs/heads/devel'), 'Unsupported CI branch')
        stream = ref.removeprefix('refs/heads/')
    if kind == 'testing':
        require(event == 'workflow_dispatch' and stream == 'devel', 'Testing version requires manual devel dispatch')
    else:
        require(version == f"0.1.0-ci.{workflow['run_id']}.{workflow['attempt']}", 'CI version/run mismatch')
    return stream, 'ci-testing', stream not in ('pull-request', 'validation') and kind != 'testing'


def release_asset_url(tag, name):
    """GitHub's API encodes each tag/asset path component, including plus."""
    return DOWNLOAD + urllib.parse.quote(tag, safe='') + '/' + urllib.parse.quote(name, safe='')


class HttpFailure(Refusal):
    def __init__(self, status):
        self.status = status
        super().__init__('Public download unavailable (HTTP %s); device unchanged' % status)


class GitHubRateLimit(Refusal):
    def __init__(self, status, headers):
        now = int(time.time())
        deadlines = []
        primary = headers.get('X-RateLimit-Remaining') == '0'
        if primary:
            reset = headers.get('X-RateLimit-Reset', '')
            if re.fullmatch(r'[0-9]{1,12}', reset) and now <= int(reset) <= now + 7 * 86400:
                deadlines.append(int(reset) + 1)
        retry = headers.get('Retry-After', '')
        if re.fullmatch(r'[0-9]{1,6}', retry):
            if int(retry) <= 7 * 86400:
                deadlines.append(now + int(retry) + 1)
        elif retry:
            try:
                date = parsedate_to_datetime(retry)
                if date.tzinfo is not None and now <= date.timestamp() <= now + 7 * 86400:
                    deadlines.append(int(date.timestamp()) + 1)
            except (TypeError, ValueError, OverflowError):
                pass
        # Without usable server guidance, GitHub requires at least one minute.
        deadline = max(deadlines) if deadlines else now + 60
        when = datetime.fromtimestamp(deadline, timezone.utc).strftime('%Y-%m-%d %H:%M:%S UTC')
        reason = "GitHub's anonymous API request limit is exhausted" if primary else 'GitHub temporarily rate-limited this API request'
        guidance = '' if deadlines else ' GitHub provided no usable retry time; wait at least one minute.'
        super().__init__(f'{reason} (HTTP {status}). Retry after {when}.{guidance}')
        self.details = {'error_code': 'github_rate_limited', 'retry_at': deadline}


class TransactionFailure(Refusal):
    def __init__(self, message, record, path, cause=None):
        super().__init__(message)
        self.result = dict(record, transaction=str(path))
        self.details = getattr(cause, 'details', {})


class MaintenanceDeclined(Refusal):
    """An explicit error response, with no ACK-authorized BOOTSEL request."""


class SerialAccessDenied(Refusal):
    def __init__(self, message, port, device=None):
        super().__init__(message)
        self.port = port
        self.device = device


class SerialAccessRetry(Exception):
    """Unwind sessions, device locks, and tool-cache ownership before relaunch."""
    def __init__(self, args, result, denied, candidate=None):
        self.options, self.result, self.denied = args, result, denied
        self.candidate = candidate
        self.bundle_directory = None


def require(condition, message):
    if not condition:
        raise Refusal(message)


def verify_actions_provenance(run, jobs, run_id, attempt, source, branch,
                              workflow_path='.github/workflows/software-build.yml'):
    """Bind trusted Actions API records; uploaded producer names are insufficient."""
    base = f'https://api.github.com/repos/{REPOSITORY}'
    run_url = f'{base}/actions/runs/{run_id}'
    require(type(run_id) is int and run_id > 0 and type(attempt) is int and attempt > 0 and
            isinstance(run, dict) and type(run.get('id')) is int and run['id'] == run_id and
            type(run.get('run_attempt')) is int and run['run_attempt'] == attempt and
            run.get('head_sha') == source and run.get('head_branch') == branch and
            run.get('path') == workflow_path and
            type(run.get('workflow_id')) is int and run['workflow_id'] > 0 and
            run.get('workflow_url') == f"{base}/actions/workflows/{run['workflow_id']}" and
            run.get('html_url') == f'https://github.com/{REPOSITORY}/actions/runs/{run_id}',
            'Actions workflow/run provenance mismatch')
    repository = run.get('repository', {})
    peer = run.get('head_repository', {})
    require(isinstance(repository, dict) and isinstance(peer, dict) and
            repository.get('full_name') == peer.get('full_name') == REPOSITORY and
            type(repository.get('id')) is int and repository['id'] > 0 and
            type(peer.get('id')) is int and peer['id'] == repository['id'],
            'Actions repository provenance mismatch')
    identifiers = set()
    for job in jobs:
        require(isinstance(job, dict) and type(job.get('id')) is int and job['id'] > 0 and
                job['id'] not in identifiers and type(job.get('run_id')) is int and job['run_id'] == run_id and
                type(job.get('run_attempt')) is int and job['run_attempt'] == attempt and
                job.get('head_sha') == source and job.get('head_branch') == branch and
                job.get('run_url') == run_url and
                job.get('html_url') == f"https://github.com/{REPOSITORY}/actions/runs/{run_id}/job/{job['id']}" and
                job.get('check_run_url') == f"{base}/check-runs/{job['id']}",
                'Actions job provenance mismatch')
        identifiers.add(job['id'])


def sha(data):
    return hashlib.sha256(data).hexdigest()


def unique(pairs):
    result = {}
    for key, value in pairs:
        require(key not in result, 'Duplicate JSON member')
        result[key] = value
    return result


def decode(data):
    def invalid(_):
        raise Refusal('Nonfinite JSON')
    try:
        return json.loads(data, object_pairs_hook=unique, parse_constant=invalid)
    except (UnicodeError, RecursionError, json.JSONDecodeError) as error:
        raise Refusal('Invalid JSON data') from error


def schema_check(value, schema):
    """Evaluate the keywords in the canonical firmware manifests."""
    supported = {'$schema', '$id', 'title', 'type', 'const', 'enum', 'required',
                 'properties', 'additionalProperties', 'minProperties', 'maxProperties',
                 'pattern', 'minLength', 'maxLength', 'minimum', 'maximum',
                 'items', 'minItems', 'maxItems', 'uniqueItems', 'oneOf'}
    require(not set(schema) - supported, 'Unsupported canonical schema keyword')
    if 'oneOf' in schema:
        matches = 0
        for branch in schema['oneOf']:
            try:
                schema_check(value, branch)
            except Refusal:
                continue
            matches += 1
        require(matches == 1, 'Manifest layout binding mismatch')
    kinds = {'object': dict, 'array': list, 'string': str, 'integer': int,
             'boolean': bool, 'null': type(None)}
    if 'type' in schema:
        options = schema['type'] if isinstance(schema['type'], list) else [schema['type']]
        require(any(type(value) is kinds[t] for t in options), 'Manifest field type mismatch')
    if 'const' in schema:
        require(type(value) is type(schema['const']) and value == schema['const'],
                'Manifest constant mismatch')
    if 'enum' in schema:
        require(value in schema['enum'], 'Manifest enumeration mismatch')
    if isinstance(value, dict):
        require(set(schema.get('required', [])) <= set(value), 'Missing manifest field')
        require(schema.get('minProperties', 0) <= len(value) <= schema.get('maxProperties', 100000),
                'Manifest property count')
        props = schema.get('properties', {})
        extra = schema.get('additionalProperties', True)
        for key, item in value.items():
            if key in props:
                schema_check(item, props[key])
            else:
                require(extra is not False, 'Unknown manifest field')
                if isinstance(extra, dict):
                    schema_check(item, extra)
    if isinstance(value, list):
        require(schema.get('minItems', 0) <= len(value) <= schema.get('maxItems', 100000),
                'Manifest array size')
        if schema.get('uniqueItems'):
            require(len({json.dumps(x, sort_keys=True) for x in value}) == len(value),
                    'Duplicate manifest array member')
        for item in value:
            schema_check(item, schema.get('items', {}))
    if isinstance(value, str):
        require(schema.get('minLength', 0) <= len(value) <= schema.get('maxLength', 2000000),
                'Manifest string length')
        require('pattern' not in schema or re.search(schema['pattern'], value),
                'Manifest string pattern')
    if type(value) is int:
        require(schema.get('minimum', value) <= value <= schema.get('maximum', value),
                'Manifest integer bounds')


class Https:
    """Anonymous, bounded HTTPS. Never loads credentials from gh or the shell."""
    def get(self, url, limit=2 * 1024 * 1024):
        require(0 < limit <= MAX_DOWNLOAD and urllib.parse.urlsplit(url).scheme == 'https',
                'Invalid download URL/limit')
        started = time.monotonic()
        request = urllib.request.Request(url, headers={'User-Agent': 'WsprryPico-USB/' + INSTALLER_VERSION,
                                                       'Accept': 'application/vnd.github+json'})
        try:
            with urllib.request.urlopen(request, timeout=20) as response:
                require(urllib.parse.urlsplit(response.url).scheme == 'https', 'Insecure redirect')
                content = bytearray()
                while True:
                    require(time.monotonic() - started < 90, 'Download deadline exceeded')
                    chunk = response.read(min(65536, limit + 1 - len(content)))
                    if not chunk:
                        break
                    content.extend(chunk)
                    require(len(content) <= limit, 'Download exceeds size limit')
                length = response.headers.get('Content-Length')
                require(length is None or int(length) == len(content), 'Partial download')
                return bytes(content)
        except urllib.error.HTTPError as error:
            with error:
                headers = error.headers or {}
                if urllib.parse.urlsplit(url).hostname == 'api.github.com' and error.code in (403, 429):
                    try:
                        body = decode(error.read(8192))
                    except (Refusal, OSError):
                        body = {}
                    message = body.get('message', '') if isinstance(body, dict) else ''
                    limited = (error.code == 429 or headers.get('X-RateLimit-Remaining') == '0' or
                               headers.get('Retry-After') is not None or
                               isinstance(message, str) and ('rate limit' in message.lower() or 'abuse detection' in message.lower()))
                    if limited:
                        raise GitHubRateLimit(error.code, headers) from error
                raise HttpFailure(error.code) from error
        except (OSError, urllib.error.URLError) as error:
            raise Refusal('HTTPS download failed; check connectivity or use a verified offline bundle') from error

    def api(self, path):
        return decode(self.get(API + path))


def index_identity(record, branch):
    require(record['schema'] == 'wsprrypico-ci-index/1' and
            record['repository'] == REPOSITORY and record['branch'] == branch and
            re.fullmatch(HEX40, record['source']) and
            type(record['run_id']) is int and record['run_id'] > 0 and
            type(record['attempt']) is int and record['attempt'] > 0 and
            record['version'] == f"0.1.0-ci.{record['run_id']}.{record['attempt']}" and
            record['tag'] == 'v' + record['version'] and
            record['uf2']['path'] == f"WsprryPico-{record['version']}-pico2_w.uf2" and
            re.fullmatch(HEX64, record['uf2']['sha256']) and
            type(record['uf2']['bytes']) is int and 0 < record['uf2']['bytes'] <= MAX_DOWNLOAD and
            re.fullmatch(HEX64, record['manifest_sha256']), 'Invalid branch download index')
    return record


def parse_index(body, branch):
    require(isinstance(body, str) and len(body) <= 16000, 'Invalid branch bookmark')
    matches = re.findall(r'<!-- wsprrypico-ci-index/1\n(.*?)\n-->', body, re.S)
    require(len(matches) == 1, 'Missing or ambiguous branch bookmark')
    return index_identity(decode(matches[0]), branch)


def uf2_blocks(data, application_end):
    """Exact RP2350 ARM-S blocks plus the pinned E10 absolute block only.

    The E10 address aliases the last page of a 4 MiB flash in the ROM UF2
    workflow. Pinned picotool's SUPPORT_RP2350_A2 reader recognizes and skips
    this exact absolute-family block. Programming uses that identified reader;
    all persistent sectors, including the final sector, must read back unchanged.
    """
    require(application_end in (0x103DA000, 0x103EA000, 0x103EC000, 0x103EE000, 0x103F0000), 'Unsupported application/storage layout')
    require(data and len(data) % 512 == 0 and len(data) <= MAX_DOWNLOAD, 'Invalid UF2 length')
    count = len(data) // 512
    blocks, workaround = {}, 0
    for index in range(count):
        block = data[index * 512:(index + 1) * 512]
        m0, m1, flags, address, size, number, total, family = struct.unpack_from('<8I', block)
        require((m0, m1, struct.unpack_from('<I', block, 508)[0]) ==
                (0x0A324655, 0x9E5D5157, 0x0AB16F30), 'Invalid UF2 magic')
        require(size == 256, 'UF2 payload size')
        if address == 0x10FFFF00:
            require(index == 0 and number == 0 and total == 2 and
                    flags == 0xA000 and family == 0xE48BFF57 and
                    block[32:288] == b'\xef' * 256 and
                    block[288:292] == bytes.fromhex('04e35799') and block[292:508] == bytes(216),
                    'Invalid RP2350 E10 workaround')
            workaround += 1
            continue
        require(number == index - 1 and total == count - 1 and
                flags == 0x2000 and family == 0xE48BFF59 and address % 256 == 0 and
                0x10000000 <= address < address + size <= application_end and
                address not in blocks and block[288:508] == bytes(220), 'Unsafe UF2 block/flash extent')
        blocks[address] = block[32:288]
    require(workaround == 1 and blocks and min(blocks) == 0x10000000, 'Missing application/E10 block')
    addresses = sorted(blocks)
    require(addresses == list(range(addresses[0], addresses[-1] + 256, 256)),
            'Sparse UF2 application is unsupported')
    # Page erasure is sector-rounded, including the padded tail of the image.
    require((addresses[-1] + 256 + 4095) // 4096 * 4096 <= application_end,
            'UF2 erase extent overlaps durable state')
    return b''.join(blocks[a] for a in addresses)


def verify_bundle(files, branch, schema_path=SCHEMA):
    require('release-manifest.json' in files and 'ci-publication.json' in files and
            'SHA256SUMS' in files, 'Incomplete verified bundle')
    manifest = decode(files['release-manifest.json'])
    schema_check(manifest, decode(
        SCHEMA_BYTES if schema_path == SCHEMA and SCHEMA_BYTES is not None else schema_path.read_bytes()))
    proof = decode(files['ci-publication.json'])
    source, workflow = manifest['source'], manifest['workflow']
    version = manifest['firmware_version']
    stream, channel, eligible = firmware_channel(version, workflow)
    tagged = stream == 'release'
    require(eligible and (tagged or stream == branch), 'Unsupported version/download stream')
    require(manifest['deployment_candidate'] is True and source['clean'] is True and
            manifest['channel'] == channel and
            workflow['event'] in ('push', 'workflow_dispatch') and
            workflow['revision'] == source['revision'] and
            workflow['url'] == f"https://github.com/{REPOSITORY}/actions/runs/{workflow['run_id']}" and
            manifest['intended_tag'] == 'v' + version, 'Untrusted firmware provenance')
    checks = manifest['checks']
    require(checks['registered'] > 0 and checks['registered'] == checks['passed'] and
            checks['failed'] == checks['skipped'] == 0 and
            len(checks['test_names']) == len(set(checks['test_names'])) == checks['registered'],
            'Required CI checks did not all pass')
    require(proof['schema'] == 'wsprrypico-ci-publication/1' and proof['repository'] == REPOSITORY and
            proof['branch'] == stream and proof['source'] == source['revision'] and
            proof['version'] == version and proof['tag'] == manifest['intended_tag'] == 'v' + version and
            proof['run_id'] == workflow['run_id'] and proof['attempt'] == workflow['attempt'] and
            proof['url'] == workflow['url'] and
            proof['verified'] is True and proof['verification'] == 'accepted-verify-job-and-payload' and
            proof['verify_job']['status'] == 'completed' and proof['verify_job']['conclusion'] == 'success' and
            type(proof['verify_job']['id']) is int and proof['verify_job']['id'] > 0 and
            proof['manifest_sha256'] == sha(files['release-manifest.json']), 'Invalid preserved CI receipt')
    artifacts = proof['artifacts']
    require(len(artifacts) == 2 and {a['kind'] for a in artifacts} == {'deployment', 'audit'} and
            all(type(a['id']) is int and a['id'] > 0 and re.fullmatch(HEX64, a['archive_sha256'])
                for a in artifacts), 'Invalid original artifact identities')
    for artifact in artifacts:
        prefix = 'firmware' if artifact['kind'] == 'deployment' else 'audit'
        require(artifact['name'] == f"WsprryPico-{prefix}-{stream}-{workflow['run_id']}-{workflow['attempt']}-consumer",
                'Original artifact belongs to another branch/run/attempt')
    require(manifest['update']['ordinary_update_erases_settings'] is False and
            manifest['update']['whole_flash_erase_required'] is False and
            manifest['firmware']['credentials_in_image'] is False and
            manifest['firmware']['schedules_enabled_by_image'] is False,
            'Incompatible update behavior')
    assets = manifest['assets']
    names = [a['path'] for a in assets]
    uf2_name = f'WsprryPico-{version}-pico2_w.uf2'
    require(len(names) == len(set(names)) and set(names) ==
            {uf2_name, 'LICENSE.md', 'THIRD_PARTY_NOTICES.md', 'DEPENDENCY-LICENSES.txt'} and
            set(files) == set(names) | {'release-manifest.json', 'SHA256SUMS', 'ci-publication.json'},
            'Unexpected deployment asset inventory')
    for asset in assets:
        require(asset['bytes'] == len(files[asset['path']]) and sha(files[asset['path']]) == asset['sha256'],
                'Deployment size/SHA-256 mismatch')
    lines = files['SHA256SUMS'].decode('ascii').splitlines()
    expected = {**{a['path']: a['sha256'] for a in assets},
                'release-manifest.json': sha(files['release-manifest.json'])}
    checks = {}
    for line in lines:
        match = re.fullmatch(r'([0-9a-f]{64})  ([A-Za-z0-9][A-Za-z0-9._+-]*)', line)
        require(match and match[2] not in checks, 'Malformed/duplicate checksum inventory')
        checks[match[2]] = match[1]
    require(checks == expected and proof['uf2'] == next(a for a in assets if a['path'] == uf2_name),
            'Checksum/receipt payload inventory mismatch')
    image = uf2_blocks(files[uf2_name], int(manifest['update']['application_end'], 16))
    return manifest, image


PREPARED_MARKER = 'wsprrypico-prepared-publication/1'


class PublicationPending(Refusal):
    """Exact public bytes exist but no trusted delayed publisher has completed."""


def prepared_body_record(body):
    require(isinstance(body, str) and len(body) <= 32000, 'Invalid release body')
    matches = re.findall(r'<!-- ' + re.escape(PREPARED_MARKER) + r'\n(.*?)\n-->', body, re.S)
    require(len(matches) == 1, 'Missing or ambiguous prepared publication receipt')
    value = decode(matches[0].encode())
    require(isinstance(value, dict) and set(value) == {
        'packet_sha256', 'source', 'build_run', 'build_attempt', 'tag', 'publishers'},
        'Invalid prepared publication receipt shape')
    require(isinstance(value['packet_sha256'], str) and
            re.fullmatch(HEX64, value['packet_sha256']) and
            isinstance(value['source'], str) and re.fullmatch(HEX40, value['source']) and
            type(value['build_run']) is int and value['build_run'] > 0 and
            type(value['build_attempt']) is int and value['build_attempt'] > 0 and
            isinstance(value['tag'], str) and value['tag'].startswith('v') and
            isinstance(value['publishers'], list) and 0 < len(value['publishers']) <= 16,
            'Invalid prepared publication identity')
    seen = set()
    for item in value['publishers']:
        require(isinstance(item, dict) and set(item) == {'run_id', 'attempt', 'source'} and
                type(item['run_id']) is int and item['run_id'] > 0 and
                type(item['attempt']) is int and item['attempt'] > 0 and
                isinstance(item['source'], str) and re.fullmatch(HEX40, item['source']) and
                (item['run_id'], item['attempt']) not in seen, 'Invalid publisher attempt')
        seen.add((item['run_id'], item['attempt']))
    return value


def public_packet_sha(release):
    records = {}
    for a in release['assets']:
        require(a['name'] not in records and a['state'] == 'uploaded' and
                type(a['size']) is int and a['size'] > 0 and
                isinstance(a.get('digest'), str) and re.fullmatch('sha256:' + HEX64, a['digest']),
                'Invalid public packet inventory')
        records[a['name']] = {'bytes': a['size'], 'sha256': a['digest'][7:]}
    require(len(records) == 9, 'Incomplete prepared packet')
    return sha(json.dumps(records, sort_keys=True, separators=(',', ':')).encode())


def verify_prepared_publication(client, release, manifest):
    value = prepared_body_record(release['body'])
    workflow = manifest['workflow']
    require(value['source'] == manifest['source']['revision'] and
            value['build_run'] == workflow['run_id'] and
            value['build_attempt'] == workflow['attempt'] and
            value['tag'] == manifest['intended_tag'] == release['tag_name'] and
            value['packet_sha256'] == public_packet_sha(release),
            'Prepared publication receipt belongs to another packet')
    for item in value['publishers']:
        run_id, attempt, source = item['run_id'], item['attempt'], item['source']
        try:
            run = client.api(f'actions/runs/{run_id}/attempts/{attempt}')
            jobs = client.api(f'actions/runs/{run_id}/attempts/{attempt}/jobs?per_page=100')
        except HttpFailure as error:
            if error.status in (404, 410):
                continue
            raise
        # Reuse all repository, URL, source and job identity checks, substituting
        # only the expected workflow path for this separate canonical publisher.
        require(run.get('path') == '.github/workflows/publish-prepared.yml' and
                run.get('event') == 'workflow_dispatch' and
                run.get('display_title') == 'Prepared firmware ' + value['packet_sha256'] + ' (publish)',
                'Noncanonical prepared publisher')
        verify_actions_provenance(run, jobs['jobs'], run_id, attempt, source, 'devel',
                                  '.github/workflows/publish-prepared.yml')
        by_name = {j['name']: j for j in jobs['jobs']}
        require(jobs['total_count'] == len(jobs['jobs']) == len(by_name) and
                set(by_name) == {'validate', 'publish'}, 'Unexpected prepared publisher jobs')
        if (run.get('status') == 'completed' and run.get('conclusion') == 'success' and
                by_name['publish']['status'] == 'completed' and
                by_name['publish']['conclusion'] == 'success' and
                by_name['validate']['status'] == 'completed' and
                by_name['validate']['conclusion'] == 'skipped'):
            return value
    raise PublicationPending('Prepared bytes await a successful canonical publisher; inspect its run and resume')


def resolve(client, branch='devel', version=None, stable=False):
    """Resolve once through the maintained source-ordered branch bookmark."""
    require(branch in ('main', 'devel'), 'Unsupported branch')
    if stable:
        require(not version, 'Choose either stable or an explicit version')
        release = client.api('releases/latest')
        require(release.get('draft') is False and release.get('prerelease') is False, 'No stable release is available')
        require(isinstance(release.get('tag_name'), str) and release['tag_name'].startswith('v'),
                'Invalid stable release tag')
        version = release['tag_name'][1:]
        require(version_kind(version) == 'stable', 'Stable selection requires a final semantic version')
    if version:
        require(version_kind(version) != 'testing', 'Historical testing releases are not installer candidates')
        tag = 'v' + version
        index = None
    else:
        try:
            bookmark = client.api('releases/tags/ci-' + branch)
        except HttpFailure as error:
            if error.status != 404:
                raise
            raise Refusal(f'No verified {branch} CI download is available; its published branch bookmark is missing.') from error
        require(bookmark['tag_name'] == 'ci-' + branch and not bookmark['draft'], 'Invalid bookmark release')
        index = parse_index(bookmark['body'], branch)
        tag = index['tag']
    release = client.api('releases/tags/' + tag)
    kind = version_kind(tag[1:])
    require(release['tag_name'] == tag and release['prerelease'] is (kind != 'stable') and release['draft'] is False,
            'Release classification/version mismatch')
    tag_source = release_tag_source(client, tag)
    inventory = {a['name']: a for a in release['assets']}
    version = tag[1:]
    names = {'release-manifest.json', 'ci-publication.json', 'SHA256SUMS', 'LICENSE.md',
             'THIRD_PARTY_NOTICES.md', 'DEPENDENCY-LICENSES.txt', f'WsprryPico-{version}-pico2_w.uf2'}
    require(len(inventory) == len(release['assets']) and set(inventory) == names | {'deployment.zip', 'audit.zip'},
            'Incomplete or ambiguous public assets')
    files = {}
    for name in sorted(names):
        asset = inventory[name]
        url = release_asset_url(tag, name)
        require(asset['state'] == 'uploaded' and type(asset['size']) is int and
                0 < asset['size'] <= MAX_DOWNLOAD and re.fullmatch('sha256:' + HEX64, asset['digest']) and
                asset['browser_download_url'] == url, 'Invalid public asset')
        data = client.get(url, asset['size'])
        require(len(data) == asset['size'] and 'sha256:' + sha(data) == asset['digest'], 'Public asset mismatch')
        files[name] = data
    manifest, image = verify_bundle(files, branch)
    require(manifest['firmware_version'] == version and manifest['intended_tag'] == tag and
            tag_source == manifest['source']['revision'], 'Version tag/source mismatch')
    for artifact in decode(files['ci-publication.json'])['artifacts']:
        archive = inventory[artifact['kind'] + '.zip']
        require(archive['state'] == 'uploaded' and
                archive['digest'] == 'sha256:' + artifact['archive_sha256'],
                'Preserved CI archive/publication identity mismatch')
    if index:
        require(index['manifest_sha256'] == sha(files['release-manifest.json']) and
                index['source'] == manifest['source']['revision'] and
                index['uf2'] == decode(files['ci-publication.json'])['uf2'], 'Branch metadata swap')
    delayed = PREPARED_MARKER in release.get('body', '')
    if delayed:
        verify_prepared_publication(client, release, manifest)
    # A retained successful verification receipt remains usable after Actions
    # expiration. If live run metadata exists, require the whole run to pass.
    try:
        run = client.api(f"actions/runs/{manifest['workflow']['run_id']}/attempts/{manifest['workflow']['attempt']}")
    except HttpFailure as error:
        if error.status not in (404, 410):
            raise
    else:
        expected_branch = tag if kind in ('stable', 'prerelease') else branch
        require(run['status'] == 'completed' and run['conclusion'] == 'success' and
                run['head_sha'] == manifest['source']['revision'] and run['head_branch'] == expected_branch and
                run['path'] == '.github/workflows/software-build.yml' and
                run['head_repository']['full_name'] == REPOSITORY and
                run['event'] == manifest['workflow']['event'] and
                run['run_attempt'] == manifest['workflow']['attempt'], 'CI run is not a canonical success')
        jobs = client.api(f"actions/runs/{manifest['workflow']['run_id']}/attempts/{manifest['workflow']['attempt']}/jobs?per_page=100")
        verify_actions_provenance(run, jobs['jobs'], manifest['workflow']['run_id'],
                                  manifest['workflow']['attempt'], manifest['source']['revision'], expected_branch)
        by_name = {job['name']: job for job in jobs['jobs']}
        verified_jobs = (set(CI_VERIFICATION_JOBS)
                         if any(asset['path'] == 'ci-stages.json' for asset in manifest['audit_assets'])
                         else {'verify'})
        require(jobs['total_count'] == len(jobs['jobs']) == len(by_name) and
                set(by_name) == verified_jobs | {'publish'} and
                all(by_name[name]['status'] == 'completed' and by_name[name]['conclusion'] == 'success'
                    for name in verified_jobs) and
                by_name['publish']['status'] == 'completed' and
                by_name['publish']['conclusion'] in (('success', 'skipped') if delayed else ('success',)) and
                by_name['verify']['id'] == decode(files['ci-publication.json'])['verify_job']['id'],
                'Required CI jobs or verification receipt disagree')
    require(release_tag_source(client, tag) == tag_source, 'Version tag changed during download')
    return files, manifest, image


def release_tag_source(client, tag):
    obj = client.api('git/ref/tags/' + tag)['object']
    for _ in range(4):
        if obj['type'] == 'commit':
            break
        require(obj['type'] == 'tag', 'Unsupported version tag object')
        obj = client.api('git/tags/' + obj['sha'])['object']
    require(obj['type'] == 'commit' and re.fullmatch(HEX40, obj['sha']), 'Invalid version tag')
    return obj['sha']


def command(arguments, timeout=30, *, picotool_errors=False):
    """No shell or inherited stdin; only picotool failures include tool output."""
    result = subprocess.run([str(x) for x in arguments], stdin=subprocess.DEVNULL,
                            capture_output=True, timeout=timeout)
    if result.returncode != 0:
        if picotool_errors:
            message = f'Picotool failed (exit status {result.returncode}): ' + shlex.join([str(x) for x in arguments])
            for label, output in (('stderr', result.stderr), ('stdout', result.stdout)):
                if output:
                    # Preserve useful diagnostics without terminal control sequences
                    # or unbounded output in terminal/JSON errors and private records.
                    diagnostic = output[:4096].decode('utf-8', errors='replace')
                    diagnostic = ''.join(c if c.isprintable() or c in '\n\t' else '?' for c in diagnostic).strip()
                    if len(output) > 4096:
                        diagnostic += '\n[output truncated]'
                    message += '\n\n' + label + ':\n' + diagnostic
            raise PicotoolFailure(message, result)
        raise Refusal('Command failed: ' + str(arguments[0]) +
                      ' (check USB permissions, device connection, and picotool installation)')
    require(len(result.stdout) < 4 * 1024 * 1024, 'Oversized tool response')
    return result.stdout.decode('utf-8')


def recent_ci(client, branch, manifest):
    """Additional status only; never changes the pinned bookmark selection."""
    try:
        runs = client.api('actions/workflows/software-build.yml/runs?branch=' + branch + '&per_page=10')
        for run in runs['workflow_runs'][:10]:
            if (run.get('head_repository', {}).get('full_name') != REPOSITORY or
                    run.get('head_branch') != branch or run.get('event') not in ('push', 'workflow_dispatch') or
                    not re.fullmatch(HEX40, run.get('head_sha', ''))):
                continue
            if run['head_sha'] == manifest['source']['revision']:
                newer = (run['id'], run['run_attempt']) > (manifest['workflow']['run_id'], manifest['workflow']['attempt'])
            else:
                compare = client.api('compare/' + manifest['source']['revision'] + '...' + run['head_sha'])
                newer = compare['status'] == 'ahead' and compare['merge_base_commit']['sha'] == manifest['source']['revision']
            if newer:
                return {'available': True, 'newer_run': {'run_id': run['id'], 'attempt': run['run_attempt'],
                        'source': run['head_sha'], 'status': run['status'], 'conclusion': run['conclusion']},
                        'selection': 'Pinned published image remains selected; additional run is not substituted'}
        return {'available': True, 'newer_run': None}
    except GitHubRateLimit as error:
        return {'available': False, 'reason': str(error), **error.details}
    except (Refusal, KeyError, TypeError, ValueError):
        return {'available': False, 'reason': 'Additional CI run status is unavailable; selected public receipt was verified'}


def read_bundle(directory):
    files = {}
    require(directory.is_dir() and not directory.is_symlink(), 'Unsafe bundle directory')
    for member in directory.iterdir():
        require(member.is_file() and not member.is_symlink() and member.stat().st_size <= MAX_DOWNLOAD,
                'Unsafe bundle member')
        files[member.name] = member.read_bytes()
    return files


def preserved_start(manifest, record=None):
    # Receipts from the historical installer hashed its NTP-inclusive superset.
    # New transactions preserve the exact validated layout they are installing.
    if record is not None and record.get('installer_version') in ('0.2.0', '0.2.1'):
        return 0x3ee000
    end = manifest['update']['application_end']
    require(end in ('103da000','103ea000','103ec000','103ee000','103f0000'), 'Unsupported preserved storage layout')
    return int(end,16)-0x10000000


def require_storage_transition(previous, candidate):
    old = preserved_start(previous)
    new = preserved_start(candidate)
    require(old != SIGNAL_START or new == SIGNAL_START,
            'Rollback would expose Signal profiles to application writes')
    require(old > HISTORY_START or new <= HISTORY_START,
            'Rollback would expose the History enrollment journal to application writes')
    require(old > HISTORY_END or new <= HISTORY_END,
            'Rollback would expose the UDP logging journal to application writes')


def history_region(data):
    return data[HISTORY_START:HISTORY_END]


def erased_history(data):
    return data[:HISTORY_START] + HISTORY_ERASED + data[HISTORY_END:]


def read_transaction_flash(tool, serial, path, record):
    if record.get('protect_history') is not True:
        return tool.read_flash(serial, path)
    # Keep the raw picotool readback in the private temporary directory and
    # retain only the redacted image. Recovery compares the live journal hash.
    with tempfile.TemporaryDirectory(prefix='wsprrypico-flash-check-') as scratch:
        flash = tool.read_flash(serial, Path(scratch) / 'flash.bin')
    save_bytes(path, erased_history(flash))
    return flash


def authorize_storage_migration(record, previous, candidate, before):
    require_storage_transition(previous, candidate)
    old, new = preserved_start(previous), preserved_start(candidate)
    if new == SIGNAL_START and old > SIGNAL_START:
        require(before[SIGNAL_START:HISTORY_START] == b'\xff' * (HISTORY_START - SIGNAL_START),
                'Signal journal area is not erased; migration is unsupported')
        record['signal_transition'] = 'legacy-to-signal/1'
    if new <= HISTORY_START and old > HISTORY_START:
        require(record.get('initialize_history') is True,
                'The first History layout upgrade requires --initialize-history-storage')
        require(before[HISTORY_END:old] == b'\xff' * (old - HISTORY_END),
                'Other newly reserved storage is not erased; migration is unsupported')
        record['initialize_history_pending'] = True
    elif old > new:
        require(before[new:old] == b'\xff' * (old - new),
                'Newly reserved storage is not erased; migration is unsupported')
    else:
        require(record.get('initialize_history') is not True,
                'History initialization applies only to a verified legacy layout')


def save_upgrade_backup(record, manifest, before):
    protected = record.get('protect_history') is True
    backup = erased_history(before) if protected else before
    record['backup_sha256'] = sha(backup)
    record['persistent_sha256'] = sha(backup[preserved_start(manifest, record):])
    if protected:
        record['history_sha256'] = sha(history_region(before))


def candidate_asset(files, manifest):
    return (decode(files['local-build.json'])['uf2'] if 'local-build.json' in files else
            decode(files['ci-publication.json'])['uf2'])


def verify_linked_identity(tool, filename, manifest):
    linked = command([tool.path, 'info', '-a', filename], picotool_errors=True)
    variant = manifest.get('developer_variant', 'normal')
    inhibited = variant == 'inhibited'
    image_name = {'normal':'WsprryPico','inhibited':'WsprryPico-Inhibited',
                  'si5351-engineering':'WsprryPico-Si5351Engineering'}.get(variant)
    require(image_name is not None, 'Unsupported linked developer variant')
    for field, expected in (('name', image_name), ('version', manifest['firmware_version']),
                            ('description', ('Standalone RF-inhibited ' if inhibited else 'Standalone PIO/DMA RF ') + manifest['source'].get('identity', manifest['source']['revision'][:12])),
                            ('pico_board', 'pico2_w'), ('target chip', 'RP2350')):
        require(re.search(r'^ ' + re.escape(field) + r':\s+' + re.escape(expected) + r'$', linked, re.M),
                'Embedded image identity mismatch: ' + field)


def installed_local(root, serial, snapshot, flash=None, *, bundle=None):
    """A local version string alone is not an image identity."""
    if bundle is not None:
        files = read_bundle(bundle)
        manifest, image = verify_local(files)
        require(manifest['source']['identity'] == snapshot['source_revision'],
                'Supplied installed bundle does not identify the running local firmware')
        require(flash is None or flash[:len(image)] == image,
                'Supplied installed bundle does not match this Pico flash')
        return files, manifest, image
    matches = []
    reference = root / ('.local-reference-' + serial + '.json')
    if reference.exists():
        image_path = root / ('.local-image-' + serial + '.uf2')
        require(not reference.is_symlink() and not image_path.is_symlink() and
                reference.stat().st_size <= 65536 and image_path.stat().st_size <= MAX_DOWNLOAD,
                'Unsafe retained local image reference')
        identity = decode(reference.read_bytes())
        require(identity['schema'] == 'wsprrypico-local-reference/1' and identity['serial'] == serial,
                'Wrong-board local image reference')
        files = {'local-build.json': json.dumps(identity['manifest'], sort_keys=True).encode(),
                 'WsprryPico-0.0.0-devel-pico2_w.uf2': image_path.read_bytes()}
        manifest, image = verify_local(files)
        require(candidate_asset(files, manifest)['sha256'] == identity['uf2_sha256'] and
                manifest['source']['identity'] == snapshot['source_revision'] and
                (flash is None or flash[:len(image)] == image),
                'Installed local image differs from its same-board reference. Obtain its original developer bundle '
                'and retry upgrade with --installed-bundle DIRECTORY; the installer must verify this Pico flash '
                'before repairing the reference. Do not delete the reference or erase saved settings.')
        return files, manifest, image
    for directory in root.glob(serial + '-*'):
        if directory.is_symlink() or not (directory / 'local-build.json').is_file():
            continue
        try:
            for name in ('transaction.json', 'local-build.json', 'WsprryPico-0.0.0-devel-pico2_w.uf2'):
                member = directory / name
                require(member.is_file() and not member.is_symlink() and member.stat().st_size <= MAX_DOWNLOAD,
                        'Unsafe retained local candidate')
            record = decode((directory / 'transaction.json').read_bytes())
            require(record['serial'] == serial and record['stage'] == 'complete', 'Not an accepted local transaction')
            files = {name: (directory / name).read_bytes() for name in
                     ('local-build.json', 'WsprryPico-0.0.0-devel-pico2_w.uf2')}
            manifest, image = verify_local(files)
            if (manifest['source']['identity'] == snapshot['source_revision'] and
                    (flash is None or flash[:len(image)] == image) and candidate_asset(files, manifest)['sha256'] == record['uf2_sha256']):
                matches.append((files, manifest, image))
        except (OSError, Refusal, KeyError, ValueError):
            continue
    require(matches, 'Installed local image has no retained same-board verified transaction. Obtain its original '
            'developer bundle and retry upgrade with --installed-bundle DIRECTORY; a version string alone is insufficient.')
    require(len({candidate_asset(f, m)['sha256'] for f, m, _ in matches}) == 1, 'Ambiguous installed local image')
    return matches[0]


def remember_local(directory, record, *, root=None):
    """Retain generic image identity separately from expiring secret backups."""
    root, serial = root if root is not None else directory.parent, record['serial']
    reference = root / ('.local-reference-' + serial + '.json')
    require(reference.exists() or len(list(root.glob('.local-reference-*.json'))) < 32,
            'Local image references are full; retire an unused board reference explicitly')
    files = {name: (directory / name).read_bytes() for name in
             ('local-build.json', 'WsprryPico-0.0.0-devel-pico2_w.uf2')}
    manifest, _ = verify_local(files)
    require(candidate_asset(files, manifest)['sha256'] == record['uf2_sha256'], 'Local reference image changed')
    image_path = root / ('.local-image-' + serial + '.uf2')
    require(not image_path.is_symlink() and not reference.is_symlink(), 'Unsafe local reference destination')
    save_bytes(image_path, files['WsprryPico-0.0.0-devel-pico2_w.uf2'])
    save_json(reference, {'schema': 'wsprrypico-local-reference/1', 'serial': serial,
                         'uf2_sha256': record['uf2_sha256'], 'manifest': decode(files['local-build.json'])})


def installed_public(directory, snapshot, branch):
    """A retained verified bundle identifies old bytes independently of editable tags."""
    files = read_bundle(directory)
    require('local-build.json' not in files, 'A public baseline needs its original verified public bundle')
    manifest, image = verify_bundle(files, branch)
    require(manifest['firmware_version'] == snapshot['firmware'] and
            manifest['source']['revision'][:12] == snapshot['source_revision'],
            'Supplied installed public bundle does not identify the running firmware')
    return files, manifest, image


def resolve_installed(client, version):
    """An installed image keeps its own original branch provenance."""
    kind = version_kind(version)
    require(kind != 'testing', 'Unsupported installed testing firmware identity')
    if kind in ('stable', 'prerelease'):
        return resolve(client, version=version)
    release = client.api('releases/tags/v' + version)
    metadata = [a for a in release['assets'] if a['name'] == 'release-manifest.json']
    url = release_asset_url('v' + version, 'release-manifest.json')
    require(len(metadata) == 1 and metadata[0]['browser_download_url'] == url,
            'Installed image provenance is unavailable')
    manifest = decode(client.get(url, 2 * 1024 * 1024))
    ref = manifest['workflow']['ref']
    require(ref in ('refs/heads/main', 'refs/heads/devel'), 'Unsupported installed firmware branch')
    return resolve(client, ref.rsplit('/', 1)[1], version)


def verify_local(files):
    """Private developer metadata; never a public release or CI receipt."""
    require(isinstance(files,dict) and 'local-build.json' in files, 'Missing developer bundle metadata')
    meta = decode(files['local-build.json'])
    # The exact (schema, contract, application end) tuples below are the
    # single allowlist for local layouts, independent of release manifests.
    require(isinstance(meta, dict), 'Invalid developer bundle metadata')
    require(set(meta) == {'schema','board','variant','version','source','usb_update_contract','application_end','uf2'} and
            isinstance(meta.get('source'),dict) and set(meta['source']) == {'revision','dirty','identity','inputs_sha256'} and
            isinstance(meta.get('uf2'),dict) and set(meta['uf2']) == {'path','bytes','sha256'}, 'Invalid developer bundle shape')
    source, asset = meta['source'], meta['uf2']
    require(all(isinstance(meta[key],str) for key in ('board','variant','version','application_end')) and
            type(meta['usb_update_contract']) is int and type(source['dirty']) is bool and
            all(isinstance(source[key],str) for key in ('revision','identity','inputs_sha256')) and
            isinstance(asset['path'],str) and isinstance(asset['sha256'],str) and
            type(asset['bytes']) is int and asset['bytes']>0, 'Invalid developer bundle field types')
    require((meta['schema'], meta['usb_update_contract'], meta['application_end']) in
             (('wsprrypico-local-build/1', 1, '103ee000'), ('wsprrypico-local-build/1', 1, '103f0000'),
              ('wsprrypico-local-build/2', 2, '103ec000'), ('wsprrypico-local-build/3', 3, '103ea000'),
              ('wsprrypico-local-build/4', 4, '103da000')) and meta['board'] == 'pico2_w' and
            (meta['variant'] == 'normal' or
             (meta['usb_update_contract'] in (2, 3, 4) and meta['variant'] in ('inhibited', 'si5351-engineering'))) and meta['version'] == '0.0.0-devel' and
            re.fullmatch(HEX40, source['revision']) and type(source['dirty']) is bool and
            re.fullmatch(HEX64, source['inputs_sha256']) and
            source['identity'] in (source['revision'][:12], source['revision'][:12] + '-dirty') and
            asset['path'] == 'WsprryPico-0.0.0-devel-pico2_w.uf2' and
            set(files) == {'local-build.json', asset['path']} and
            asset['bytes'] == len(files[asset['path']]) and asset['sha256'] == sha(files[asset['path']]),
            'Incompatible or changed developer bundle')
    image = uf2_blocks(files[asset['path']], int(meta['application_end'], 16))
    require(b'WsprryPico USB maintenance 1 postboot verification 1' in image,
            'Developer image is missing its linked USB update declaration')
    manifest = {'firmware_version': meta['version'], 'source': source, 'workflow': None, 'developer_variant': meta['variant'],
                'update': {'application_end': meta['application_end'], 'usb_maintenance': 1,
                           'postboot_verification': 1}}
    return manifest, image


def build_local(args):
    source = args.local_build.expanduser().resolve(strict=True)
    output = args.build_dir.expanduser().absolute()
    require(not output.exists() and not output.is_symlink(), 'Developer build directory must be new')
    revision = command(['git', '-C', source, 'rev-parse', 'HEAD']).strip()
    require(re.fullmatch(HEX40, revision) and
            (not args.source_revision or args.source_revision == revision), 'Local source revision mismatch')
    status = command(['git', '-C', source, 'status', '--porcelain', '--untracked-files=normal'])
    require(not status or args.allow_dirty, 'Dirty developer source needs explicit --allow-dirty')
    # Hash actual source inputs, including untracked source. Ignore generated and
    # ignored build outputs; refuse symlink inputs instead of following them.
    names = command(['git', '-C', source, 'ls-files', '-co', '--exclude-standard', '-z']).split('\0')
    inputs = hashlib.sha256()
    for name in sorted(set(names) - {''}):
        member = source / name
        require(not member.is_symlink(), 'Symlink developer source input is unsupported')
        if member.is_file():
            inputs.update(name.encode() + b'\0' + hashlib.sha256(member.read_bytes()).digest())
    before = inputs.hexdigest()
    require(shutil.disk_usage(output.parent).free >= 768 * 1024 * 1024,
            'Need at least 768 MiB free for a fresh developer build')
    variant = getattr(args,'local_variant',None) or 'normal'
    require(variant in ('normal','inhibited','si5351-engineering'), 'Unsupported developer image variant')
    target = {'normal':'WsprryPico','inhibited':'WsprryPico-Inhibited',
              'si5351-engineering':'WsprryPico-Si5351Engineering'}[variant]
    # Existing helper checks exact SDK/submodule/compiler pins and performs the
    # linked engine/storage/USB checks. No package or SDK acquisition is offered.
    log = output.with_name(output.name + '.installer-build.log')
    with log.open('xb') as stream:
        result = subprocess.run(['bash', str(source / 'scripts/build_pico.sh'), target, str(output)],
                                stdin=subprocess.DEVNULL, stdout=stream, stderr=subprocess.STDOUT, timeout=900)
    require(result.returncode == 0, 'Developer compilation failed; inspect ' + str(log) + '; no alternate image was selected')
    require(command(['git', '-C', source, 'rev-parse', 'HEAD']).strip() == revision and
            command(['git', '-C', source, 'status', '--porcelain', '--untracked-files=normal']) == status,
            'Local source changed during compilation; do not use this build')
    after = hashlib.sha256()
    for name in sorted(set(names) - {''}):
        member = source / name
        require(not member.is_symlink(), 'Developer source changed during compilation')
        if member.is_file():
            after.update(name.encode() + b'\0' + hashlib.sha256(member.read_bytes()).digest())
    require(after.hexdigest() == before, 'Developer input bytes changed during compilation')
    cache = (output / 'CMakeCache.txt').read_text()
    require(re.search(r'^PICO_BOARD:STRING=pico2_w$', cache, re.M) and
            re.search(r'^WSPRRY_PICO_NETWORK_PORT:STRING=0$', cache, re.M) and
            re.search(r'^WSPRRY_PICO_NETWORK_CREDENTIAL_DIR:PATH=$', cache, re.M),
            'Developer build must use generic Pico 2 W defaults without credentials')
    require(variant != 'normal' or not re.search(r'^WSPRRY_PICO_SI5351_ENGINEERING:BOOL=ON$', cache, re.M),
            'Engineering-enabled output requires the explicit si5351-engineering variant')
    identity = (output / 'firmware/generated/firmware_identity.hpp').read_text()
    match = re.search(r'kBuildRevision\[\]\s*=\s*"([0-9a-f]{12}(?:-dirty)?)"', identity)
    require(match and match[1].startswith(revision[:12]), 'Developer linked source identity unavailable')
    data = (output / ('firmware/' + target + '.uf2')).read_bytes()
    mapping = (output / ('firmware/' + target + '.elf.map')).read_text()
    end = re.search(r'^FLASH\s+0x10000000\s+0x003(da000|ea000|ec000|ee000|f0000)\s+xr$', mapping, re.M)
    require(end, 'Developer linked storage boundary unavailable')
    storage_contract = {'da000': 4, 'ea000': 3, 'ec000': 2, 'ee000': 1, 'f0000': 1}[end[1]]
    meta = {'schema': f'wsprrypico-local-build/{storage_contract}', 'board': 'pico2_w', 'variant': variant,
            'version': '0.0.0-devel', 'source': {'revision': revision, 'dirty': bool(status),
                'identity': match[1], 'inputs_sha256': before}, 'usb_update_contract': storage_contract,
            'application_end': '103' + end[1],
            'uf2': {'path': 'WsprryPico-0.0.0-devel-pico2_w.uf2', 'bytes': len(data), 'sha256': sha(data)}}
    files = {'local-build.json': json.dumps(meta, sort_keys=True).encode(), meta['uf2']['path']: data}
    manifest, image = verify_local(files)
    return files, manifest, image


def discover(system=None):
    """Metadata only. Interface identity comes from the USB parent, never tty order."""
    system = system or platform.system()
    devices = []
    if system == 'Darwin':
        raw = subprocess.run(['ioreg', '-a', '-r', '-c', 'IOUSBHostDevice', '-l'],
                             capture_output=True, check=True, timeout=10).stdout
        if not raw.strip():
            return []
        for parent in plistlib.loads(raw):
            vendor, product = parent.get('idVendor'), parent.get('idProduct')
            if (vendor, product) not in ((0x2E8A, 0x000F), (0xCAFE, 0x4012)):
                continue
            serial = parent.get('USB Serial Number', '')
            require(re.fullmatch(SERIAL, serial), 'USB serial unavailable/conflicting')
            ports = {}
            interfaces = {n['bInterfaceNumber']: n for n in parent.get('IORegistryEntryChildren', [])
                          if 'bInterfaceNumber' in n}
            def walk(node, role=None):
                if 'bInterfaceNumber' in node:
                    number = node['bInterfaceNumber']
                    # macOS attaches IOSerialBSDClient under the CDC DATA
                    # interface (1/3/5/7), paired with control interface 0/2/4/6.
                    control = interfaces.get(number - 1, {})
                    role = (number - 1 if number in (1, 3, 5, 7) and
                            node.get('bInterfaceClass') == 10 and control.get('bInterfaceClass') == 2 and
                            control.get('bInterfaceSubClass') == 2 and control.get('bInterfaceProtocol') == 0
                            else None)
                if 'IOCalloutDevice' in node and role in (0, 2, 4, 6):
                    require(str(role) not in ports, 'Duplicate USB role')
                    ports[str(role)] = node['IOCalloutDevice']
                for child in node.get('IORegistryEntryChildren', []):
                    walk(child, role)
            walk(parent)
            devices.append({'serial': serial, 'mode': 'bootsel' if vendor == 0x2E8A else 'application',
                            'parent': str(parent['locationID']), 'ports': ports})
    elif system == 'Linux':
        for parent in Path('/sys/bus/usb/devices').iterdir():
            if not (parent / 'idVendor').is_file():
                continue
            vendor = int((parent / 'idVendor').read_text().strip(), 16)
            product = int((parent / 'idProduct').read_text().strip(), 16)
            if (vendor, product) not in ((0x2E8A, 0x000F), (0xCAFE, 0x4012)):
                continue
            serial = (parent / 'serial').read_text().strip()
            require(re.fullmatch(SERIAL, serial), 'Invalid USB serial')
            ports = {}
            for interface in parent.resolve().glob(parent.name + ':*'):
                if not (interface / 'bInterfaceNumber').is_file():
                    continue
                role = int((interface / 'bInterfaceNumber').read_text().strip(), 16)
                if any(not (interface / name).is_file() or
                       int((interface / name).read_text().strip(), 16) != value
                       for name, value in (('bInterfaceClass', 2), ('bInterfaceSubClass', 2), ('bInterfaceProtocol', 0))):
                    continue
                for tty in interface.rglob('ttyACM*'):
                    if tty.parent.name == 'tty' and role in (0, 2, 4, 6):
                        require(str(role) not in ports, 'Duplicate USB role')
                        ports[str(role)] = '/dev/' + tty.name
            devices.append({'serial': serial, 'mode': 'bootsel' if vendor == 0x2E8A else 'application',
                            'parent': parent.name, 'ports': ports})
    else:
        raise Refusal('Supported hosts: macOS and Linux. Windows/WSL USB is not supported.')
    require(len({d['serial'] for d in devices}) == len(devices), 'Duplicate physical USB serial')
    return devices


def selected(serial, mode=None, parent=None):
    require(re.fullmatch(SERIAL, serial), 'Explicit 16-character uppercase USB serial required')
    matches = [d for d in discover() if d['serial'] == serial]
    require(len(matches) == 1, 'Selected Pico missing; connect that board using a USB data cable')
    device = matches[0]
    require(mode is None or device['mode'] == mode,
            'Hold BOOTSEL while reconnecting the selected Pico; automatic reset is not supported')
    require(parent is None or device['parent'] == parent, 'Physical USB port changed; re-plan the operation')
    return device


def require_operation_mode(operation, board, direct=False):
    if direct and operation == 'upgrade' and board['mode'] == 'bootsel':
        return
    if operation == 'erase':
        require(board['mode'] in ('application', 'bootsel'), 'Unsupported Pico mode for erase')
        return
    expected = 'bootsel' if operation == 'install' else 'application'
    if board['mode'] == expected:
        return
    if operation == 'upgrade':
        message = (f"Pico {board['serial']} is in BOOTSEL. An upgrade needs running WsprryPico firmware "
                   'unless --installed-bundle or --from-transaction identifies the direct BOOTSEL upgrade baseline.\n\n'
                   'First installation: rerun with install instead of upgrade, keeping the same firmware options. '
                   'Install checks the flash and refuses existing saved data.\n\n'
                   'Existing firmware: reconnect without holding BOOTSEL, then retry upgrade. '
                   'For an unfinished update, use its printed recover command instead.')
    else:
        message = (f"Pico {board['serial']} is running firmware. Initial installation requires BOOTSEL.\n\n"
                   'To preserve existing settings, rerun with upgrade instead of install. '
                   'For a first installation, hold BOOTSEL while reconnecting the same Pico and retry install.')
    error = Refusal(message)
    error.details = {'error_code': 'device_mode_mismatch', 'serial': board['serial'],
                     'expected_mode': expected, 'observed_mode': board['mode']}
    raise error


def device_id(serial):
    return sha(b'WsprryPico/1' + bytes.fromhex(serial))[:32]


class Management:
    """Bounded UMP1 session for reads and explicit USB maintenance only."""
    def __init__(self, device):
        self.device, self.fd, self.id, self.hello = device, None, 0, None
        self.etags = {}

    def __enter__(self):
        require('4' in self.device['ports'], 'USB management role is unavailable')
        selected(self.device['serial'], 'application', self.device['parent'])
        port = self.device['ports']['4']
        try:
            self.fd = os.open(port, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
        except PermissionError as error:
            message = (f'Permission denied opening USB management serial port {port}. '
                       'Your ordinary user needs access to the running firmware\'s USB serial ports '
                       'for settings checks, software BOOTSEL, and postboot verification. '
                       '--sudo-picotool elevates picotool only; it does not grant serial-port access. ')
            if platform.system() == 'Linux':
                message += ('On Raspberry Pi OS, Debian, or Ubuntu, run: '
                            'sudo usermod -aG dialout "$(id -un)". '
                            'Log out completely and log back in, or run newgrp dialout to open a shell '
                            'with serial access immediately. In the new session or shell, run id -nG '
                            'and check for dialout, then retry there. '
                            'Other Linux distributions may use a different serial-port group; '
                            'check the owner and group with: ls -l ' + shlex.quote(port) + '. ')
            else:
                message += 'Check this serial device\'s permissions and your account\'s access. '
            message += ('Retry as your ordinary user; use the printed recovery command if one was provided. '
                        'Do not run the installer with sudo.')
            raise SerialAccessDenied(message, port, self.device) from error
        try:
            fcntl.flock(self.fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
            fcntl.ioctl(self.fd, termios.TIOCEXCL)
            attributes = termios.tcgetattr(self.fd)
            attributes[:4] = [0, 0, termios.CS8 | termios.CREAD | termios.CLOCAL, 0]
            attributes[4:6] = [termios.B115200, termios.B115200]
            attributes[6][termios.VMIN] = attributes[6][termios.VTIME] = 0
            termios.tcsetattr(self.fd, termios.TCSANOW, attributes)
            fcntl.ioctl(self.fd, termios.TIOCMBIC, struct.pack('I', termios.TIOCM_DTR))
            time.sleep(.1)
            termios.tcflush(self.fd, termios.TCIOFLUSH)
            fcntl.ioctl(self.fd, termios.TIOCMBIS, struct.pack('I', termios.TIOCM_DTR))
            self.hello = self.exchange({'operation': 'hello'})
            require(self.hello['status'] == 200 and self.hello['delivery_required'] is False and
                    self.hello['target']['device_id'] == device_id(self.device['serial']) and
                    re.fullmatch(r'[0-9a-f]{32}', self.hello['target']['boot_id']) and
                    re.fullmatch(r'[0-9a-f]{32}', self.hello['session']), 'USB application identity mismatch')
            body = decode(self.hello['body'])
            require(body['schema'] == 'usb-management-discovery/1' and body['product'] == 'WsprryPico',
                    'Unsupported USB management protocol')
            return self
        except BaseException:
            self.__exit__(None, None, None)
            raise

    def __exit__(self, *_):
        if self.fd is not None:
            try:
                try:
                    fcntl.ioctl(self.fd, termios.TIOCMBIC, struct.pack('I', termios.TIOCM_DTR))
                    fcntl.ioctl(self.fd, termios.TIOCNXCL)
                except OSError as error:
                    if error.errno not in (errno.EIO, errno.ENXIO, errno.ENODEV):
                        raise
            finally:
                os.close(self.fd)
                self.fd = None

    def exchange(self, fields, repeat=False):
        if not repeat:
            self.id += 1
        request = dict(schema='usb-management/1', id=self.id, **fields)
        if self.hello:
            request.update(session=self.hello['session'], target=self.hello['target'])
        data = json.dumps(request, separators=(',', ':')).encode()
        outgoing = b'UMP1' + len(data).to_bytes(4, 'big') + data
        incoming = bytearray()
        deadline = time.monotonic() + 10
        while time.monotonic() < deadline:
            readers, writers, _ = select.select([self.fd], [self.fd] if outgoing else [], [], .05)
            if writers:
                outgoing = outgoing[os.write(self.fd, outgoing):]
            if readers:
                part = os.read(self.fd, 65536)
                require(part, 'USB disconnected')
                incoming.extend(part)
                require(len(incoming) <= 65544, 'USB response overflow')
            if len(incoming) >= 8:
                size = int.from_bytes(incoming[4:8], 'big')
                require(incoming[:4] == b'UMP1' and 0 < size <= 65536, 'USB framing mismatch')
                if len(incoming) >= size + 8:
                    require(not outgoing and len(incoming) == size + 8, 'Ambiguous USB response')
                    response = decode(incoming[8:])
                    require(response['schema'] == 'usb-management/1' and response['id'] == self.id,
                            'USB response request mismatch')
                    if self.hello:
                        require(response['target'] == self.hello['target'] and
                                response['session'] == self.hello['session'], 'Stale USB boot/session')
                    return response
        raise Refusal('USB management deadline; delivery is unconfirmed and a requested maintenance change may have occurred')

    def get(self, path, *, absent_ok=False):
        response = self.exchange(dict(operation='request', method='GET', path=path, body='', if_match=''))
        require(response['delivery_required'] is True, 'Missing USB delivery acknowledgement')
        ack = self.exchange(dict(operation='ack'), repeat=True)
        require(ack['status'] == 200 and ack['delivery_required'] is False and
                decode(ack['body']) == {'acknowledged': True}, 'USB ACK failed')
        if absent_ok and response['status'] == 404:
            return CONTROL_RESOURCE_ABSENT
        require(response['status'] == 200, 'Required USB resource unavailable: ' + path)
        self.etags[path] = response['etag']
        return decode(response['body'])

    def enter_bootsel(self, snapshot):
        require(self.hello['target'] == snapshot['target'], 'Application boot changed after preflight')
        body = dict(schema='transmitter-usb-maintenance/1', target=snapshot['target'], confirmed=True,
                    watermark_utc_ns=snapshot['status']['standalone']['watermark_utc_ns'])
        response = self.exchange(dict(operation='request', method='POST', path='/api/usb/v1/maintenance',
                                     body=json.dumps(body, separators=(',', ':')), if_match=snapshot['revision']))
        require(response['delivery_required'] is True, 'Maintenance response is not acknowledgeable')
        if response['status'] != 202:
            try:
                self.exchange(dict(operation='ack'), repeat=True)
            except (OSError, Refusal):
                pass  # Acknowledging an explicit error cannot authorize reset.
            raise MaintenanceDeclined('Firmware refused guarded USB maintenance. Leave jobs/settings unchanged; '
                          'this firmware may require manual recovery with a supported installer image.')
        require(decode(response['body']) == {'requested': True}, 'Invalid maintenance response')
        try:
            ack = self.exchange(dict(operation='ack'), repeat=True)
            require(ack['status'] == 200, 'Maintenance acknowledgement failed')
        except (OSError, Refusal):
            # The target may reset after receiving ACK but before the host sees
            # its reply. Only exact physical BOOTSEL re-identification settles it.
            pass

    def finish_verification(self, snapshot):
        require(self.hello['target'] == snapshot['target'], 'Application boot changed during final verification')
        phase = self.get('/api/usb/v1/maintenance')
        require(phase == {'schema': 'transmitter-usb-maintenance/1', 'phase': 'verification'},
                'Postboot maintenance was not established')
        body = dict(schema='transmitter-usb-maintenance/1', target=snapshot['target'], confirmed=True,
                    watermark_utc_ns=snapshot['status']['standalone']['watermark_utc_ns'])
        response = self.exchange(dict(operation='request', method='POST', path='/api/usb/v1/maintenance/finish',
                                     body=json.dumps(body, separators=(',', ':')), if_match=snapshot['revision']))
        require(response['status'] == 202 and response['delivery_required'] is True,
                'Target refused to finish verified maintenance')
        ack = self.exchange(dict(operation='ack'), repeat=True)
        require(ack['status'] == 200 and self.get('/api/usb/v1/maintenance') ==
                {'schema': 'transmitter-usb-maintenance/1', 'phase': 'idle'},
                'Maintenance release is unconfirmed; keep the Pi member paused')


def public_snapshot(device, *, pre_reset_upgrade=False):
    with Management(device) as management:
        prefix = '/api/control/v1/'
        capabilities = management.get(prefix + 'capabilities', absent_ok=pre_reset_upgrade)
        # One-way installer transition only: capture the installed pre-reset
        # firmware before flash. Postboot and ordinary control never downgrade.
        legacy = capabilities is CONTROL_RESOURCE_ABSENT
        if legacy:
            require(pre_reset_upgrade, 'The installed firmware lacks Control/1')
            prefix = '/api/v1/'
            capabilities = management.get(prefix + 'capabilities')
            require(isinstance(capabilities, dict), 'Malformed installed capabilities')
        else:
            require(isinstance(capabilities, dict), 'Malformed control capabilities')
            require(capabilities.get('contract') == 'Wsprry-Control/1', 'Unknown control contract')
        def read(resource):
            value = management.get(prefix + resource)
            require(isinstance(value, dict), 'Malformed control readback: ' + resource)
            if not legacy:
                require(value.get('contract') == 'Wsprry-Control/1', 'Control readback contract mismatch')
            return value
        status = read('status')
        config_path = 'config/4' if legacy else 'config'
        config = read(config_path)
        progress = read('progress/3' if legacy else 'progress')
        hostname = read('hostname')
        frequency = read('standalone-frequency')
        calibration = read('rf-calibration')
        observation = read('ntp-observations')
        message_schedule = None
        if 'message_schedule' in capabilities:
            capability = capabilities['message_schedule']
            require(isinstance(capability, dict), 'Malformed message-schedule capability')
            expected_schema = 'transmitter-message-schedule/1' if legacy else 'message-schedule'
            require(capability.get('schema') == expected_schema and
                    capability.get('path') == prefix + 'message-schedule',
                    'Unknown saved message-schedule contract; leave the device unchanged')
            message_schedule = read('message-schedule')
            require(message_schedule.get('schema') == expected_schema and
                    message_schedule.get('target') == management.hello['target'],
                    'Saved message schedule identity or schema mismatch')
        return {'serial': device['serial'], 'parent': device['parent'],
                'target': management.hello['target'], 'firmware': decode(management.hello['body'])['firmware'],
                'status': status, 'config': config, 'progress': progress, 'hostname': hostname,
                'frequency': frequency, 'calibration': calibration, 'message_schedule': message_schedule,
                'source_revision': observation['source_revision'], 'captured_at': int(time.time()),
                'revision': management.etags[prefix + config_path]}


class Picotool:
    def __init__(self, path='picotool'):
        resolved = shutil.which(str(path))
        require(resolved, 'Install picotool 2.3 or newer within 2.x, with USB support; see the USB installer guide')
        self.path = Path(resolved).resolve()
        try:
            report = command([self.path, 'version'], picotool_errors=True)
        except (OSError, Refusal, subprocess.SubprocessError) as error:
            raise Refusal('Cannot run picotool at ' + str(self.path) +
                          '; check its CPU architecture and runtime libraries, or use an official package from '
                          'https://github.com/raspberrypi/pico-sdk-tools/releases\n\n' + str(error)) from error
        version = re.match(r'^picotool v([0-9]+)\.([0-9]+)\.([0-9]+) ', report)
        require(version and tuple(map(int, version.groups())) >= PICOTOOL_MIN_VERSION and
                int(version[1]) == 2 and 'without USB support' not in report,
                'picotool 2.3 or newer within 2.x, with USB support, is required')
        for operation, options in PICOTOOL_OPTIONS.items():
            help_text = command([self.path, 'help', operation], picotool_errors=True)
            require(all(re.search(r'(?<![\w-])' + re.escape(option) + r'(?![\w-])', help_text)
                        for option in options), 'picotool lacks required ' + operation + ' command options')
        self.identity = {'version': report.strip(), 'sha256': sha(self.path.read_bytes())}

    def run(self, serial, *args, timeout=60):
        probe = self.check_usb_access(serial)
        selected(serial, 'bootsel', getattr(self, 'sudo_parent', None))
        if probe is not None and args == ('info', '-a'):
            return probe
        prefix = [self.sudo_path, '-n', '--'] if getattr(self, 'sudo_active', False) else []
        # Never retry a failed write, or ask for credentials during programming.
        return command([*prefix, self.path, *args, '--ser', serial], timeout, picotool_errors=True)

    def check_usb_access(self, serial):
        args = getattr(self, 'sudo_args', None)
        if args is None or getattr(self, 'usb_access_checked', False):
            return None
        board = selected(serial, 'bootsel')
        info_command = [self.path, 'info', '-a', '--ser', serial]
        try:
            info = command(info_command, picotool_errors=True)
        except PicotoolFailure as error:
            if not error.usb_access_error:
                raise
            terminal_paragraph(str(error))
            terminal_paragraph('Picotool could not open the selected USB device. Sudo can run only picotool while '
                               'this installer, its backups, and recovery records remain under your login account. '
                               'The next check reads device information; it does not program flash.')
            require(args.sudo_picotool or terminal_confirm('Allow sudo for picotool USB operations?'),
                    'Picotool sudo declined. Use Linux USB permission setup before retrying.')
            sudo = shutil.which('sudo')
            require(sudo, 'Sudo is unavailable. Use a local login account with sudo rights or complete Linux USB permission setup.')
            terminal_paragraph('Sudo may ask for your login password in this terminal. The installer does not read or save it.')
            # Sudo reads its own controlling terminal. Never use -S, capture a
            # password, elevate Python, or change system USB rules here.
            authenticated = subprocess.run([sudo, '-v'], stdin=subprocess.DEVNULL, timeout=120)
            require(authenticated.returncode == 0,
                    'Sudo authorization failed. Sign in with a local user account that has sudo rights, then rerun the installer without sudo.')
            selected(serial, 'bootsel', board['parent'])
            info = command([sudo, '-n', '--', *info_command], picotool_errors=True)
            require(re.search(r'^\s+type:\s+RP2350$', info, re.M) and
                    re.search(r'^\s+chipid:\s+0x' + serial.lower() + '$', info, re.M),
                    'Sudo USB check returned a different chip; no programming was authorized')
            self.sudo_path, self.sudo_parent, self.sudo_active = sudo, board['parent'], True
            args.sudo_picotool = True  # Preserve access choice in recovery guidance.
            terminal_paragraph("USB access confirmed with sudo. Continuing the installer's normal checks.")
        self.usb_access_checked = True
        return info

    def read_flash(self, serial, path):
        self.check_usb_access(serial)
        identity = None
        if getattr(self, 'sudo_active', False):
            # Picotool saves with fopen("wb"): precreate the file as this user
            # so its credentials never become root-owned or world-readable.
            fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_NOFOLLOW, 0o600)
            try:
                metadata = os.fstat(fd)
                require(stat.S_ISREG(metadata.st_mode) and metadata.st_uid == os.geteuid() and metadata.st_nlink == 1,
                        'Unsafe private flash backup destination')
                os.fchmod(fd, 0o600)
                identity = (metadata.st_dev, metadata.st_ino)
            finally:
                os.close(fd)
        self.run(serial, 'save', '-r', '0x10000000', '0x10400000', '-v', path, '-t', 'bin')
        require(path.is_file() and not path.is_symlink() and path.stat().st_size == FLASH_SIZE,
                'Incomplete private flash backup')
        if identity is not None:
            metadata = path.stat()
            require((metadata.st_dev, metadata.st_ino) == identity and metadata.st_uid == os.geteuid() and
                    stat.S_IMODE(metadata.st_mode) == 0o600, 'Private flash backup ownership or permissions changed')
        data = path.read_bytes()
        # A second supported comparison verifies the same-board read, independently
        # of the save command's success/progress output.
        self.run(serial, 'verify', path, '-t', 'bin', '-o', '0x10000000')
        path.chmod(0o600)
        return data


def programming_picotool(args):
    require(not getattr(args, 'sudo_picotool', False) or getattr(args, 'sudo_prompt', False),
            'Picotool sudo requires an ordinary-user Linux terminal; imported callers never request sudo')
    tool = Picotool(args.picotool)
    if getattr(args, 'sudo_prompt', False):
        tool.sudo_args = args
    return tool


def tool_platform():
    system, machine = platform.system(), platform.machine().lower()
    require(system in ('Darwin', 'Linux') and 'microsoft' not in platform.release().lower(),
            'USB flashing supports native macOS and Linux; Windows, Git Bash and WSL are unsupported')
    if system == 'Darwin' and machine in ('arm64', 'x86_64'):
        return 'mac'
    require(sys.maxsize > 2**32 and machine in ('aarch64', 'arm64', 'x86_64', 'amd64'),
            'No official picotool download is supported for this host architecture; install a compatible '
            'USB-enabled picotool 2.3+ within 2.x and pass --picotool /absolute/path/to/picotool')
    return 'aarch64-lin' if machine in ('aarch64', 'arm64') else 'x86_64-lin'


def terminal_confirm(message):
    require(sys.stderr.isatty(), 'An interactive terminal is required; use the explicit unattended options')
    with open('/dev/tty', encoding='utf-8') as terminal:
        require(terminal.isatty(), 'An interactive terminal is required')
        while True:
            print(message + ' [y/N]: ', end='', file=sys.stderr, flush=True)
            answer = terminal.readline().strip().lower()
            if answer in ('', 'n', 'no', 'q'):
                return False
            if answer in ('y', 'yes'):
                return True
            print('Enter y to continue or n to decline.', file=sys.stderr, flush=True)


def owned_tool_path(path, directory=False):
    info = path.lstat()
    require((stat.S_ISDIR(info.st_mode) if directory else stat.S_ISREG(info.st_mode)) and
            info.st_uid == os.getuid() and info.st_mode & 0o077 == 0,
            'Unsafe installer-managed picotool storage; inspect its ownership and permissions')


def tool_inventory(directory):
    files, directories, total = {}, [], 0
    owned_tool_path(directory, True)
    for path in sorted(directory.rglob('*')):
        owned_tool_path(path, path.is_dir())
        name = path.relative_to(directory).as_posix()
        if path.is_dir():
            directories.append(name)
        elif name != '.tool.json':
            total += path.stat().st_size
            require(total <= 32 * 1024 * 1024 and len(files) < 128, 'Oversized managed picotool package')
            files[name] = sha(path.read_bytes())
    return {'files': files, 'directories': directories}


def picotool_archive(data, filename):
    """Validate a bounded archive without allowing links, special files or traversal."""
    entries, total = {}, 0
    def member(name, size, directory, read):
        nonlocal total
        name = name.rstrip('/')
        require(name and re.fullmatch(r'[A-Za-z0-9._/-]+', name) and
                all(part not in ('', '.', '..') for part in name.split('/')) and name not in entries and
                name not in ('.archive', '.tool.json'),
                'Unsafe or duplicate path in picotool archive')
        total += size
        require(size >= 0 and total <= 32 * 1024 * 1024 and len(entries) < 128,
                'Oversized picotool archive')
        if directory:
            entries[name] = None
        else:
            payload = read()
            require(len(payload) == size, 'Incomplete picotool archive member')
            entries[name] = payload
    try:
        if filename.endswith('.zip'):
            with zipfile.ZipFile(io.BytesIO(data)) as archive:
                for item in archive.infolist():
                    kind = stat.S_IFMT(item.external_attr >> 16)
                    require(kind in (0, stat.S_IFDIR, stat.S_IFREG), 'Links or special files in picotool archive')
                    member(item.filename, item.file_size, item.is_dir(), lambda item=item: archive.read(item))
        else:
            with tarfile.open(fileobj=io.BytesIO(data), mode='r:gz') as archive:
                for item in archive:
                    require(item.isfile() or item.isdir(), 'Links or special files in picotool archive')
                    member(item.name, item.size, item.isdir(), lambda item=item: archive.extractfile(item).read())
    except (zipfile.BadZipFile, tarfile.TarError, RuntimeError) as error:
        raise Refusal('Invalid official picotool archive') from error
    require(entries.get('picotool/picotool') is not None, 'Official package has no picotool executable')
    for name in entries:
        require(all(str(parent) not in entries or entries[str(parent)] is None
                    for parent in Path(name).parents if str(parent) != '.'),
                'Conflicting paths in picotool archive')
    return entries


def extract_picotool(data, filename, destination):
    for name, payload in picotool_archive(data, filename).items():
        path = destination / name
        if payload is None:
            path.mkdir(mode=0o700, parents=True, exist_ok=True)
        else:
            path.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
            with path.open('xb') as output:
                output.write(payload)
            path.chmod(0o700 if name == 'picotool/picotool' else 0o600)


class ManagedPicotool:
    """A private, verified package held under one lock through programming/cleanup."""
    def __init__(self):
        require(os.geteuid() != 0, 'Download picotool as your ordinary user, not root')
        self.root = Path.home() / '.cache/wsprrypico-usb/tools'
        self.fd, self.package = None, None
        self.downloaded = False
        for parent in (self.root, *self.root.parents):
            require(not parent.is_symlink(), 'Symlink in managed picotool destination; use --picotool instead')
            require(not (parent / '.git').exists(), 'Managed picotool cannot be stored inside a Git checkout')
        for path in (self.root.parent.parent, self.root.parent, self.root):
            path.mkdir(mode=0o700, exist_ok=True)
        owned_tool_path(self.root.parent, True)
        owned_tool_path(self.root, True)
        self.fd = os.open(self.root / '.lock', os.O_CREAT | os.O_RDWR | os.O_NOFOLLOW, 0o600)
        try:
            owned_tool_path(self.root / '.lock')
            fcntl.flock(self.fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BaseException:
            self.close()
            raise Refusal('Installer-managed picotool is busy or unsafe; retry after the other installer exits')

    def close(self):
        if self.fd is not None:
            descriptor = self.fd
            self.fd = None
            os.close(descriptor)

    def register_state(self, state):
        # Remember every admitted state domain so another run cannot remove a
        # tool needed by a transaction stored outside its own --state-dir.
        allowed = (Path.home() / '.local/state/wsprrypico-usb', Path('/var/lib/wsprrypi/pico-usb'))
        state = private_directory(state)
        domain = next(base for base in allowed if state == base or base in state.parents)
        path = self.root / '.states.json'
        roots = []
        if path.exists():
            owned_tool_path(path)
            require(path.stat().st_size <= 4096, 'Oversized picotool state index')
            roots = decode(path.read_bytes())
            require(isinstance(roots, list) and 0 < len(roots) <= 2 and all(root in map(str, allowed) for root in roots),
                    'Unknown picotool state index; retain tools for administrator review')
        save_json(path, sorted(set(roots) | {str(domain)}))

    def verify(self, package):
        owned_tool_path(package, True)
        sources = [value for value in TOOL_DOWNLOADS.values() if value[2] == package.name]
        require(len(sources) == 1, 'Unknown managed picotool release')
        filename, size, digest = sources[0]
        owned_tool_path(package / '.archive')
        require((package / '.archive').stat().st_size == size, 'Managed picotool archive size changed')
        archive = (package / '.archive').read_bytes()
        require(sha(archive) == digest, 'Managed picotool archive SHA-256 changed')
        entries = picotool_archive(archive, filename)
        files = {name: sha(data) for name, data in entries.items() if data is not None}
        directories = {name for name, data in entries.items() if data is None}
        for name in entries:
            directories.update(str(parent) for parent in Path(name).parents if str(parent) != '.')
        expected = {'files': {**files, '.archive': digest}, 'directories': sorted(directories)}
        owned_tool_path(package / '.tool.json')
        require((package / '.tool.json').stat().st_size <= 65536, 'Oversized picotool receipt')
        receipt = decode((package / '.tool.json').read_bytes())
        require(receipt == {'schema': 'wsprrypico-managed-picotool/1',
                            'archive_sha256': digest, **expected} and tool_inventory(package) == expected,
                'Managed picotool files changed; retain them for administrator review')

    def obtain(self, key):
        filename, size, digest = TOOL_DOWNLOADS[key]
        package = self.root / digest
        if package.exists() or package.is_symlink():
            self.verify(package)
        else:
            require(shutil.disk_usage(self.root).free >= 128 * 1024 * 1024,
                    'Need at least 128 MiB free for picotool and private firmware backups')
            terminal_paragraph(f'Downloading official picotool 2.3.1 for {key} ({size / 1024:.0f} KiB)...')
            data = Https().get(TOOL_ORIGIN + TOOL_RELEASE + '/' + filename, size)
            require(len(data) == size and sha(data) == digest, 'Official picotool download size/SHA-256 mismatch')
            with tempfile.TemporaryDirectory(prefix='.download-', dir=self.root) as temporary:
                staging = Path(temporary)
                extract_picotool(data, filename, staging)
                (staging / '.archive').write_bytes(data)
                (staging / '.archive').chmod(0o600)
                save_json(staging / '.tool.json', {'schema': 'wsprrypico-managed-picotool/1',
                                                 'archive_sha256': digest, **tool_inventory(staging)})
                staging.rename(package)
                self.downloaded = True
        self.package = package
        self.verify(package)
        return package / 'picotool/picotool'

    def cleanup(self, args, recovery_required):
        # Default cleanup applies only to this run's download. An explicit
        # --tool-cleanup remove may still retire a retained managed package.
        if (self.package is None or args.tool_cleanup == 'keep' or
                args.tool_cleanup == 'ask' and not self.downloaded):
            return
        state_index = self.root / '.states.json'
        owned_tool_path(state_index)
        require(state_index.stat().st_size <= 4096, 'Oversized picotool state index')
        roots = decode(state_index.read_bytes())
        allowed = (str(Path.home() / '.local/state/wsprrypico-usb'), '/var/lib/wsprrypi/pico-usb')
        require(isinstance(roots, list) and 0 < len(roots) <= 2 and all(root in allowed for root in roots),
                'Unknown picotool state index; retaining tool')
        for root in map(Path, roots):
            for parent in (root, *root.parents):
                require(not parent.is_symlink(), 'Symlink in private recovery storage; retaining tool')
            require(root.is_dir(), 'Private recovery storage is missing; retaining tool for review')
            def unreadable(error):
                raise error
            for directory, children, names in os.walk(root, onerror=unreadable, followlinks=False):
                require(not any((Path(directory) / child).is_symlink() for child in children),
                        'Symlink in private recovery storage; retaining tool')
                if 'transaction.json' in names or 'transaction.json' in children:
                    path = Path(directory) / 'transaction.json'
                    info = path.lstat()
                    require(stat.S_ISREG(info.st_mode) and info.st_size <= 65536,
                            'Unknown private recovery record; keeping downloaded picotool')
                    record = decode(path.read_bytes())
                    require(isinstance(record, dict) and record.get('schema') == 'wsprrypico-usb-transaction/1' and
                            type(record.get('recovery_required')) is bool,
                            'Unknown private transaction; retaining downloaded picotool')
                    recovery_required = recovery_required or record.get('recovery_required') is not False
        if recovery_required:
            terminal_paragraph('Downloaded picotool retained for unfinished updates. Backups and firmware were kept.')
            return
        remove = args.tool_cleanup == 'remove'
        if args.tool_cleanup == 'ask' and not args.json_only and sys.stderr.isatty():
            terminal_section('Tool cleanup')
            terminal_paragraph('Remove picotool and its support files when finished. Private firmware backups and recovery records will be kept.')
            remove = terminal_confirm('Remove downloaded tools?')
        if remove:
            self.verify(self.package)
            shutil.rmtree(self.package)
            terminal_paragraph('Removed the downloaded picotool and its support files. Private backups were kept.')
        else:
            terminal_paragraph('Downloaded picotool kept for reuse. Private backups were kept.')


def prepare_standalone_picotool(args):
    """No download authority in the imported Fleet entry point or Picotool class."""
    explicit = args.picotool is not None
    args.picotool = args.picotool if explicit else 'picotool'
    manager = None
    root = Path.home() / '.cache/wsprrypico-usb/tools'
    try:
        backup_volume = args.state_dir.expanduser().absolute()
        while not backup_volume.exists():
            backup_volume = backup_volume.parent
        require(shutil.disk_usage(backup_volume).free >= 128 * 1024 * 1024,
                'Need at least 128 MiB free in the private backup destination before a USB update')
        resolved = shutil.which(args.picotool)
        if resolved and root in Path(resolved).resolve().parents:
            manager = ManagedPicotool()
            package = Path(resolved).resolve().parent.parent
            require(package.parent == manager.root and re.fullmatch(HEX64, package.name),
                    'Invalid managed picotool path')
            manager.package = package
            manager.verify(manager.package)
            manager.register_state(args.state_dir)
            args.picotool = str(Path(resolved).resolve())
        try:
            Picotool(args.picotool)
            return manager
        except (Refusal, OSError, subprocess.SubprocessError) as error:
            if explicit or manager is not None:
                raise
            key = tool_platform()
            # Check retained packages under the same lock used for programming
            # before asking for download consent. A declined first download
            # must not create a cache or a private state directory.
            if root.exists() or root.is_symlink():
                manager = ManagedPicotool()
            package = root / TOOL_DOWNLOADS[key][2]
            cached = manager is not None and (package.exists() or package.is_symlink())
            if not cached and not args.download_picotool:
                terminal_paragraph(str(error))
                require(not args.json_only and sys.stderr.isatty(),
                        str(error) + '; install it from https://github.com/raspberrypi/pico-sdk-tools/releases '
                        'or rerun with --download-picotool')
                terminal_paragraph('The official picotool 2.3.1 download will be checked with SHA-256 and kept in a private cache.')
                require(terminal_confirm('Download picotool 2.3.1?'),
                        'Picotool download declined; install a compatible picotool or pass --picotool /absolute/path')
            if manager is None:
                manager = ManagedPicotool()
            manager.register_state(args.state_dir)
            args.picotool = str(manager.obtain(key))
            Picotool(args.picotool)
            terminal_paragraph('Verified official picotool 2.3.1; using the private managed copy.' if manager.downloaded else
                               'Verified retained picotool 2.3.1; reusing the private managed copy.')
            return manager
    except BaseException:
        if manager is not None:
            try:
                manager.cleanup(args, False)
            except (OSError, Refusal, ValueError, KeyError, TypeError, KeyboardInterrupt):
                terminal_message('Tool setup cleanup is unconfirmed; retain the private cache for review. '
                                 'Firmware backups were not removed.')
            finally:
                with contextlib.suppress(OSError):
                    manager.close()
        raise


@contextlib.contextmanager
def device_lock(serial):
    require(re.fullmatch(SERIAL, serial), 'Invalid USB serial')
    root = (Path('/run/lock/wsprrypico') if platform.system() == 'Linux' else
            Path.home() / 'Library/Caches/WsprryPico/locks')
    root.mkdir(mode=0o700, parents=True, exist_ok=True)
    require(not root.is_symlink(), 'Unsafe lock directory')
    try:
        fd = open_device_lock(root / (serial + '.lock'))
    except PermissionError as error:
        if platform.system() != 'Linux':
            raise
        raise SerialAccessDenied(
            'Permission denied opening the Pico USB lock directory ' + str(root) + '. '
            'Your ordinary user needs dialout access. --sudo-picotool does not grant this access. '
            'On Debian, Ubuntu, or Raspberry Pi OS, run: sudo usermod -aG dialout "$(id -un)". '
            'Then log out and back in, or run newgrp dialout and retry in that shell. '
            'Do not run the installer with sudo.', str(root), selected(serial)) from error
    try:
        require(stat.S_ISREG(os.fstat(fd).st_mode), 'Unsafe device lock')
        if os.fstat(fd).st_uid == os.getuid():
            os.fchmod(fd, 0o660 if platform.system() == 'Linux' else 0o600)
        try:
            fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError as error:
            raise Refusal('This Pico already has an installer or runtime owner') from error
        yield
    finally:
        os.close(fd)


def open_device_lock(path):
    # Linux protected_regular refuses O_CREAT on a foreign existing file in a
    # shared sticky directory. Never recreate, unlink, or chmod a foreign lock.
    flags = os.O_RDWR | os.O_NOFOLLOW
    try:
        return os.open(path, flags)
    except FileNotFoundError:
        try:
            return os.open(path, flags | os.O_CREAT | os.O_EXCL, 0o660)
        except FileExistsError:
            return os.open(path, flags)


def private_directory(path):
    path = Path(path).expanduser().absolute()
    require('..' not in path.parts, 'Parent traversal in private state path')
    # Backups contain credentials and bonds. A CLI override is not permission
    # to save them under a checkout, a served directory, or a redirected home.
    allowed = (Path.home() / '.local/state/wsprrypico-usb', Path('/var/lib/wsprrypi/pico-usb'))
    require(any(path == root or root in path.parents for root in allowed),
            'Backups must stay under ~/.local/state/wsprrypico-usb or /var/lib/wsprrypi/pico-usb')
    for ancestor in (path, *path.parents):
        require(not ancestor.is_symlink(), 'Symlink ancestor in private backup destination')
        require(not (ancestor / '.git').exists(), 'Flash backups cannot be stored inside a Git checkout')
    require(not any(part in ('public_html', 'htdocs', 'www', 'wwwroot', 'webroot') for part in path.parts),
            'Flash backups cannot be stored in a web root')
    path.mkdir(mode=0o700, parents=True, exist_ok=True)
    require(path.resolve(strict=True) == path, 'Private state path is not a physical directory')
    require(path.stat().st_uid == os.getuid() and path.stat().st_mode & 0o077 == 0,
            'Private state directory must be owned by you with mode 0700')
    return path


def save_bytes(path, data):
    # Unique names permit retry after host loss without overwriting an unknown
    # temporary. In-process failures remove only this call's owned temporary.
    fd, name = tempfile.mkstemp(prefix='.' + path.name + '-', suffix='.tmp', dir=path.parent)
    temporary = Path(name)
    try:
        with os.fdopen(fd, 'wb') as output:
            output.write(data)
            output.flush()
            os.fsync(output.fileno())
        os.replace(temporary, path)
        directory = os.open(path.parent, os.O_RDONLY)
        try:
            os.fsync(directory)
        finally:
            os.close(directory)
    finally:
        temporary.unlink(missing_ok=True)


def save_json(path, value):
    # Private atomic stage updates; never put flash contents or secret values here.
    save_bytes(path, (json.dumps(value, indent=2, sort_keys=True) + '\n').encode())


def prune_transactions(root, *, retain_history=False, keep=None, admit=True):
    """Bound completed/unchanged history for seven days; never erase recovery."""
    complete, unchanged, unresolved = [], [], []
    for directory in root.iterdir():
        require(not directory.is_symlink(), 'Symlink in private transaction inventory')
        if not directory.is_dir():
            continue
        record = directory / 'transaction.json'
        require(record.is_file() and not record.is_symlink() and record.stat().st_size <= 65536,
                'Unknown private transaction; inspect it before continuing')
        value = decode(record.read_bytes())
        require(value['schema'] == 'wsprrypico-usb-transaction/1' and
                directory.name.startswith(value['serial'] + '-') and re.fullmatch(SERIAL, value['serial']),
                'Unknown private transaction identity')
        if value.get('recover_update') is True and value['stage'] == 'complete':
            continue  # Retain the linked pair as recovery evidence.
        if value['stage'] == 'complete' and value['recovery_required'] is False:
            complete.append(directory)
        elif value['recovery_required'] is False:
            # A refusal before mutation (including an explicit maintenance
            # decline) is diagnostic history, not an outstanding recovery.
            unchanged.append(directory)
        else:
            unresolved.append(directory)
    # Cap retained uncertain operations by refusing new ones, never discarding
    # the only old-image/settings recovery material to make room.
    if admit:
        require(len(unresolved) < 8, 'Eight unresolved transactions retained; reconcile recovery before another update')
    if keep is not None:
        require(keep.parent == root and keep.is_dir() and not keep.is_symlink(), 'Invalid current transaction')
    if retain_history:
        return
    for history, limit in ((complete, 2), (unchanged, 8)):
        for index, directory in enumerate(sorted(history, key=lambda p: (p == keep, p.stat().st_mtime), reverse=True)):
            if directory != keep and (index >= limit or time.time() - directory.stat().st_mtime > 7 * 86400):
                shutil.rmtree(directory)


def trim_finished_history(record, path):
    """Bound finished history without changing the flash result or losing recovery."""
    if record.get('direct_bootsel') or record.get('operation') == 'erase' or record.get('recovery_required') is not False or record.get('record_write_failed'):
        return
    try:
        # An existing operation may finish while eight other records need recovery.
        # Capacity gates new work only; unresolved records are never evicted.
        prune_transactions(path.parent.parent, keep=path.parent, admit=False)
    except (OSError, Refusal):
        record['retention_warning'] = 'Finished history could not be trimmed; retained backups need administrator review.'


def classify_flash(data):
    require(len(data) == FLASH_SIZE, 'Incomplete flash classification')
    boot = data[0x3FF000:]
    known_boot = boot == b'\xff' * 4096 or boot == b'\xff' * 3840 + b'\xef' * 256
    return {'application_erased': data[:PERSISTENT_START] == b'\xff' * PERSISTENT_START,
            'saved_state_erased': data[PERSISTENT_START:0x3FF000] == b'\xff' * (0x3FF000-PERSISTENT_START),
            'boot_sector_known': known_boot}


def finish_erase(args, record, path):
    """Erase and compare every flash byte. Never save the device's old contents."""
    record['erase_verified'] = False
    record.pop('erased_bytes', None)
    try:
        selected(args.device, 'bootsel', record['parent'])
        tool = programming_picotool(args)
        info = tool.run(args.device, 'info', '-a')
        require(re.search(r'^\s+type:\s+RP2350$', info, re.M) and
                re.search(r'^\s+chipid:\s+0x' + args.device.lower() + '$', info, re.M),
                'Erase BOOTSEL chip identity mismatch')
        if getattr(args, 'terminal_ui', False):
            terminal_section('BOOTSEL confirmed')
            terminal_paragraph(f'Pico {args.device} is connected in BOOTSEL on the original USB port.\n\n'
                               'Board identity verified. Continuing with erase and verification.')
            terminal_section('Erasing flash')
        # Pico 2 W's confirmed board geometry defines FLASH_SIZE. picotool's
        # reported size is a content-wrap heuristic and is absent for uniform
        # or erased flash; it is neither geometry evidence nor an erase guard.
        blank = path.parent / 'blank.bin'
        save_bytes(blank, b'\xff' * FLASH_SIZE)
        record.update(stage='erasing', recovery_required=True, manual_bootsel_required=False, erase_verified=False,
                      picotool=tool.identity)
        save_json(path, record)  # Durable intent precedes the first destructive command.
        selected(args.device, 'bootsel', record['parent'])
        terminal_progress(args, 'Erase all 4 MiB of flash. Keep USB connected...')
        tool.run(args.device, 'erase', '-r', '0x10000000', '0x10400000', timeout=120)
        record['stage'] = 'verifying_erase'
        save_json(path, record)
        selected(args.device, 'bootsel', record['parent'])
        terminal_progress(args, 'Verify that every flash byte is blank...')
        # picotool's binary verifier reads and compares the entire 4 MiB range,
        # including diagnostic, access and E10 sectors; no exceptions or masks.
        tool.run(args.device, 'verify', blank, '-t', 'bin', '-o', '0x10000000', timeout=120)
        selected(args.device, 'bootsel', record['parent'])
        record.update(stage='complete', recovery_required=False, erase_verified=True,
                      erased_bytes=FLASH_SIZE, blank_sha256=sha(blank.read_bytes()))
        save_json(path, record)
        return dict(record, transaction=str(path))
    except BaseException as error:
        record.update(failure_stage=record['stage'], stage='failed', recovery_required=True,
                      failure_reason=str(error), erase_verified=False)
        try:
            save_json(path, record)
        except OSError:
            record['record_write_failed'] = True
        raise TransactionFailure(str(error), record, path, error) from error


def erase_transaction(args):
    require(args.device and args.yes and args.board == 'pico2_w',
            'Erasing firmware and all saved data requires --device SERIAL --board pico2_w --yes')
    with device_lock(args.device):
        board = selected(args.device, mode=getattr(args, 'selected_mode', None),
                         parent=getattr(args, 'selected_parent', None))
        # Software maintenance is opt-in. Legacy/manual preparation remains
        # available; neither route stops a job or copies credential-bearing flash.
        if board['mode'] == 'application':
            snapshot = public_snapshot(board)
            admit_snapshot(snapshot)
            require(snapshot['target']['device_id'] == device_id(args.device), 'Erase target identity mismatch')
            require(snapshot['config'].get('config') is None or
                    snapshot['config']['config'].get('enabled') is False,
                    'Disable the saved standalone schedule before preparing erase')
        root = private_directory(args.state_dir)
        prune_transactions(root, retain_history=True)
        directory = Path(tempfile.mkdtemp(prefix=args.device + '-', dir=root))
        root_fd = os.open(root, os.O_RDONLY)
        try:
            os.fsync(root_fd)
        finally:
            os.close(root_fd)
        record = {'schema': 'wsprrypico-usb-transaction/1', 'installer_version': INSTALLER_VERSION,
                  'serial': args.device, 'parent': board['parent'], 'operation': 'erase',
                  'stage': 'awaiting_bootsel', 'recovery_required': True,
                  'manual_bootsel_required': board['mode'] == 'application', 'erase_verified': False}
        path = directory / 'transaction.json'
        save_json(path, record)
        if board['mode'] == 'application':
            if not getattr(args, 'software_bootsel', False):
                return dict(record, transaction=str(path))
            try:
                record.update(stage='entering_bootsel', preflight_target=snapshot['target'],
                              preflight_revision=snapshot['revision'])
                save_json(path, record)  # Reset intent must survive a lost ACK or controller.
                with Management(board) as management:
                    management.enter_bootsel(snapshot)
                deadline = time.monotonic() + 15
                while time.monotonic() < deadline:
                    matches = [d for d in discover() if d['serial'] == args.device and d['mode'] == 'bootsel']
                    if matches:
                        require(len(matches) == 1 and matches[0]['parent'] == board['parent'],
                                'BOOTSEL device/port changed')
                        break
                    time.sleep(.1)
                else:
                    raise Refusal('Guarded BOOTSEL transition unconfirmed; no flash was erased. '
                                  'Inspect the selected board and use the retained recovery transaction; do not repeat reset blindly.')
            except BaseException as error:
                record.update(failure_stage=record['stage'], stage='failed', recovery_required=True,
                              failure_reason=str(error), erase_verified=False)
                try:
                    save_json(path, record)
                except OSError:
                    record['record_write_failed'] = True
                raise TransactionFailure(str(error), record, path, error) from error
        return finish_erase(args, record, path)


def private_input(path, maximum):
    require(path.is_file() and not path.is_symlink() and path.stat().st_uid == os.getuid() and
            path.stat().st_mode & 0o077 == 0 and path.stat().st_size <= maximum,
            'Invalid private transaction input: ' + path.name)
    return path.read_bytes()


def direct_baseline(args, board, candidate, root):
    prior_path = getattr(args, 'from_transaction', None)
    prior = snapshot = None
    if prior_path:
        path = prior_path.expanduser().absolute()
        require(path.name == 'transaction.json' and (path.parent.parent == root or
                (getattr(args, 'recover_update', False) and root.parent.name == 'managed' and
                 path.parent.parent in (root.parent.parent, root.parent / path.parent.parent.name))) and path.parent.is_dir(),
                'Select a retained transaction in the selected state directory')
        private_directory(path.parent)
        require(not successor_link(path).exists() and not successor_link(path).is_symlink(),
                'Use the linked successor for this correction')
        prior = decode(private_input(path, 65536))
        require(prior.get('schema') == 'wsprrypico-usb-transaction/1' and
                prior.get('operation') == 'upgrade' and prior.get('serial') == board['serial'] and
                prior.get('parent') == board['parent'] and prior.get('program_authorized') is True and
                prior.get('preserved') is True and prior.get('protect_history') is True and
                prior.get('stage') == 'failed' and prior.get('failure_stage') in
                ('programmed_and_flash_verified', 'launching_verification_boot',
                 'application_verified_maintenance_held', 'verification_release_requested'),
                'Prior transaction lacks same-board verified programming')
        files, previous, old_image = transaction_bundle(path, prior)
        before = private_input(path.parent / 'before.bin', FLASH_SIZE)
        require(len(before) == FLASH_SIZE and sha(before) == prior.get('backup_sha256') and
                sha(before[preserved_start(previous):]) == prior.get('persistent_sha256') and
                re.fullmatch(HEX64, prior.get('history_sha256', '')),
                'Prior transaction backup or History binding is invalid')
        snapshot = decode(private_input(path.parent / 'preflight.json', MAX_DOWNLOAD))
        require(snapshot['serial'] == board['serial'] and snapshot['parent'] == board['parent'] and
                snapshot['target']['device_id'] == device_id(board['serial']), 'Wrong retained snapshot')
        admit_snapshot(snapshot)
    else:
        files = read_bundle(args.installed_bundle)
        previous, old_image = (verify_local(files) if 'local-build.json' in files else
                               verify_bundle(files, args.branch))
    require(preserved_start(previous) == preserved_start(candidate) <= HISTORY_START and
            not getattr(args, 'initialize_history_storage', False),
            'Direct upgrade requires identical current storage layouts')
    return files, previous, old_image, prior, snapshot


def check_direct_flash(before, old_image, manifest, prior):
    require(len(before) == FLASH_SIZE and before[:len(old_image)] == old_image,
            'Installed application differs from verified bundle')
    if prior:
        require(sha(history_region(before)) == prior['history_sha256'] and
                sha(erased_history(before)[preserved_start(manifest):]) == prior['persistent_sha256'],
                'Live History or other reserved state differs from retained transaction')


def successor_link(path):
    # Keep the original transaction directory byte-for-byte intact.
    return path.parent.parent / ('.successor-' + path.parent.name + '.json')


def recovery_evidence(path):
    """Bind a successor to the immutable private inputs, including the redacted readbacks."""
    files = {name: sha(private_input(path.parent / name, MAX_DOWNLOAD)) for name in
             ('transaction.json', 'preflight.json', 'before.bin', 'after.bin')}
    bundle, _, _ = transaction_bundle(path, decode(private_input(path, 65536)))
    return dict(files, bundle={name: sha(data) for name, data in bundle.items()})


def check_first_signal(data):
    # SignalJournal::commit, first publication only. Reconstruct all metadata,
    # including unused banks and padding, from the six CRC-protected records.
    expected = bytearray(b'\xff' * 65536)
    commit = bytearray(256)
    struct.pack_into('<4s4BQ', commit, 0, b'SIG\x01', 0, 1, 0, 0, 1)
    payloads = []
    for i, sector in enumerate((0, 2, 6, 8, 10, 12)):
        size = 8192 if i == 1 else 4096
        base = sector * 4096 + size
        length = int.from_bytes(data[base+16:base+18], 'little')
        require(length <= size - 256, 'Invalid migrated Signal record size')
        header = bytearray(256)
        struct.pack_into('<4sB3xQH', header, 0, b'SIG\x01', i, 1, length)
        payloads.append(data[base+256:base+256+length])
        record = header + payloads[-1] + bytes(-length % 256)
        expected[base:base+len(record)] = record
        struct.pack_into('<QIHB', commit, 16 + 16*i, 1, zlib.crc32(record), length, 1)
    struct.pack_into('<I', commit, 252, zlib.crc32(commit[:252]))
    expected[61440:61696] = commit
    require(data == expected, 'Expected a healthy first Signal generation with no applied or enabled profile')
    require(payloads[:5] in ([bytes(2), bytes(14), b'', b'', b''], [b'']*5),
            'Unexpected station, Solar or profile data after migration')
    return payloads[5]


def retained_progress(fields):
    removed = {'callsign', 'locator', 'power_dbm', 'enabled', 'schedules', 'expires_utc_s'}
    return {key: value for key, value in fields.items() if key not in removed}


def private_migration_progress(data, public):
    # The legacy wide bank may contain a binary Solar suffix. Progress::fields
    # hides the password, while discard_legacy_signal retains the entire value.
    previous = decode(data.split(b'\0', 1)[0].removeprefix(b'DRF4'))
    require(isinstance(previous, dict) and previous.get('schema') in
            ('saved-progress/1', 'saved-progress/2', 'saved-progress/3') and
            isinstance(previous.get('fields'), dict), 'Invalid previous progress record')
    private = retained_progress(previous['fields'])
    projected = dict(private)
    wifi = private.get('wifi')
    if wifi is not None:
        require(isinstance(wifi, dict) and set(wifi) == {'ssid', 'password'} and
                isinstance(wifi['ssid'], str) and isinstance(wifi['password'], str),
                'Invalid private Wi-Fi progress')
        projected['wifi'] = dict(wifi, password=None)
    require(json.dumps(projected, sort_keys=True) == json.dumps(public, sort_keys=True),
            'Previous progress differs from public preflight')
    return private


def check_migration_append(old, live, fields=None):
    # Reproduce Journal::append on the two legacy banks. Only the next
    # configuration marker or the exact retained progress projection may differ.
    wide = b'WWPSTOR3'
    size = 4096 if any(old[i:i+8] == wide for i in (0, 4096)) else 2048
    sequence, latest = 0, 0
    for bank in (0, 4096):
        width = 4096 if old[bank:bank+8] == wide else 2048
        for pos in range(bank, bank + 4096, width):
            slot = old[pos:pos+width]
            if slot == b'\xff' * width:
                continue
            magic, seq, length = struct.unpack_from('<8sQI', slot)
            require(magic == (wide if width == 4096 else b'WWPSTOR2') and seq and
                    length <= width-64 and zlib.crc32(slot[:-4]) == int.from_bytes(slot[-4:], 'little'),
                    'Invalid previous journal record')
            if seq > sequence:
                sequence, latest = seq, pos
    if fields is not None and not sequence:
        require(live == old and not fields, 'Unexpected progress after migration')
        return
    pos = latest + size if sequence else 0
    expected = bytearray(old)
    if pos >= (latest // 4096 + 1) * 4096:
        pos = 4096 if latest < 4096 else 0
        expected[pos:pos+4096] = b'\xff' * 4096
    data = b'signal-layout/1'
    if fields is not None:
        prior_length = int.from_bytes(old[latest+16:latest+20], 'little')
        fields = private_migration_progress(old[latest+32:latest+32+prior_length], fields)
        length = int.from_bytes(live[pos+16:pos+20], 'little')
        require(length <= size-64, 'Invalid progress length')
        data = live[pos+32:pos+32+length]
        prefix = b'DRF4' if size == 4096 else b''
        require(data.startswith(prefix) and json.dumps(decode(data[len(prefix):]), sort_keys=True) ==
                json.dumps(dict(schema='saved-progress/3', fields=fields, receipt='0'*64, outcomes={}),
                           sort_keys=True), 'Saved non-Signal progress changed')
    slot = bytearray(b'\xff' * size)
    struct.pack_into('<8sQI', slot, 0, wide if size == 4096 else b'WWPSTOR2', sequence+1, len(data))
    slot[32:32+len(data)] = data
    struct.pack_into('<I', slot, size-4, zlib.crc32(slot[:-4]))
    expected[pos:pos+size] = slot
    require(expected == live, 'Unexpected legacy journal changes')
    if sequence:
        length = int.from_bytes(old[latest+16:latest+20], 'little')
        return old[latest+32:latest+32+length].split(b'\0', 1)[0]
    return b''


def migrated_hardware(raw, legacy):
    # Compare the private representation too. Public snapshots omit secrets,
    # filter settings, logging, amplifier timing and the NTP timeout.
    state = decode(raw) if raw else None
    if isinstance(state, dict) and 'schema' in state:
        require(state['schema'] in ('standalone-state/3', 'standalone-state/4', 'standalone-state/5')
                and (legacy or state['message_schedule'] is None), 'Unexpected migrated hardware envelope')
        config = state['config']
        logging = state.get('logging', dict(enabled=False, maximum_severity=6))
        filters = state.get('filter_selector')
    else:
        config, logging, filters = state, dict(enabled=False, maximum_severity=6), None
    if config is not None:
        require(isinstance(config, dict) and config['enabled'] is False, 'Unexpected hardware authority')
        if legacy:
            config.update(station=dict(callsign='', locator='', power_dbm=0), schedules=[], expires_utc_s=0)
            config.pop('gray_line', None)
            config.pop('wspr_dial_frequency_hz', None)
            if 'beacon' in config:
                config['beacon'] = 0
    return json.dumps([config, logging, filters], sort_keys=True)


def check_recovery_flash(before, old_image, manifest, prior, path, snapshot):
    if not prior.get('signal_transition'):
        check_direct_flash(before, old_image, manifest, prior)
        return
    original = private_input(path.parent / 'before.bin', FLASH_SIZE)
    require(len(before) == FLASH_SIZE and before.startswith(old_image) and
            sha(history_region(before)) == prior['history_sha256'] and
            original[SIGNAL_START:HISTORY_START] == b'\xff' * 65536,
            'Installed image, History or original Signal baseline differs')
    hardware = check_first_signal(before[SIGNAL_START:HISTORY_START])
    legacy = check_migration_append(original[0x3fb000:0x3fd000], before[0x3fb000:0x3fd000])
    require(migrated_hardware(hardware, False) == migrated_hardware(legacy, True),
            'Migrated hardware, credentials, logging or filters changed')
    fields = signal_transition_v1(saved_semantics(snapshot))['progress_fields']
    check_migration_append(original[0x3f0000:0x3f2000], before[0x3f0000:0x3f2000], fields)
    for start, end in ((HISTORY_END, 0x3f0000), (0x3f2000, 0x3fb000), (0x3fd000, FLASH_SIZE)):
        require(before[start:end] == original[start:end], 'Reserved state changed outside Signal migration')


def recover_update_checkpoint(args, board, files, manifest, root, client):
    path = args.from_transaction.absolute()
    _, previous, old_image, prior, snapshot = direct_baseline(args, board, manifest, root)
    require(manifest.get('developer_variant', 'normal') == 'normal' and
            previous.get('developer_variant', 'normal') == 'normal', 'Recover and Update requires normal firmware')
    require(prior.get('recovery_required') is True and not prior.get('verification_release_boot') and
            prior['failure_stage'] in ('launching_verification_boot', 'application_verified_maintenance_held') and
            prior.get('signal_transition', '') in ('', 'legacy-to-signal/1') and
            not prior.get('initialize_history_pending') and not prior.get('direct_bootsel') and
            prior['uf2_sha256'] != candidate_asset(files, manifest)['sha256'] and
            previous['update'].get('postboot_verification') == 1, 'Select a different correction for a held upgrade')
    if 'signal_transition' in prior:
        require(preserved_start(manifest) == SIGNAL_START, 'Unexpected migration layout')
    check_direct_source(args, previous, manifest, client)
    after = private_input(path.parent / 'after.bin', FLASH_SIZE)
    require(len(after) == FLASH_SIZE and after.startswith(old_image) and
            sha(after[preserved_start(previous):]) == prior['persistent_sha256'],
            'Original programming evidence differs')
    admit_signal_transition(snapshot)
    binding = dict(parent=board['parent'], serial=board['serial'], predecessor=str(path),
                   evidence=recovery_evidence(path), correction=candidate_asset(files, manifest)['sha256'])
    proof = root / ('.recover-update-' + sha(json.dumps(binding, sort_keys=True).encode()) + '.json')
    if board['mode'] == 'application':
        live = public_snapshot(board)
        admit_signal_transition(live)
        with Management(board) as m:
            require(m.hello['target'] == live['target'] and live['target']['device_id'] == device_id(board['serial'])
                    and live['firmware'] == previous['firmware_version'] and
                    live['source_revision'] == previous['source'].get('identity', previous['source']['revision'][:12])
                    and m.get('/api/usb/v1/maintenance')['phase'] == 'verification',
                    'Original firmware is not in verification hold')
        expected = saved_semantics(snapshot)
        if prior.get('signal_transition'):
            expected = signal_transition_v1(expected)
        observed = saved_semantics(live)
        # The old calibration endpoint hid saved zero on a station-free device.
        # Never use this incomplete response as the successor baseline.
        if (prior.get('signal_transition') and observed['calibration'] is None and
                expected['calibration'] == {'manual_ppm': '0.000', 'mode': 'manual'}):
            observed['calibration'] = expected['calibration']
        require(json.dumps(expected, sort_keys=True) == json.dumps(observed, sort_keys=True),
                'Unexpected saved state differences on held firmware')
        checkpoint = dict(binding=binding, held=live)
        if proof.exists():
            existing = decode(private_input(proof, MAX_DOWNLOAD))
            require(existing['binding'] == binding and existing['held']['target'] == live['target'] and
                    existing['held']['revision'] == live['revision'],
                    'Recovery checkpoint changed')
        else:
            save_json(proof, checkpoint)
        return dict(stage='correction_awaiting_bootsel', recovery_required=True, serial=board['serial'],
                    version=manifest['firmware_version'], source=manifest['source']['revision'],
                    uf2_sha256=binding['correction'], recover_update=True,
                    transaction=str(path), manual_bootsel_required=True,
                    next='Reconnect this Pico in BOOTSEL and repeat Recover and Update with the same image.')
    require(proof.is_file(), 'Recover and Update requires the running verification checkpoint first')
    checkpoint = decode(private_input(proof, MAX_DOWNLOAD))
    require(checkpoint['binding'] == binding and checkpoint['held']['target']['device_id'] == device_id(board['serial']), 'Recovery checkpoint no longer matches')
    args.recovery_checkpoint = checkpoint
    return None


def check_direct_source(args, previous, candidate, client):
    old, new = previous['source']['revision'], candidate['source']['revision']
    if old == new:
        return
    checkout = getattr(args, 'source_checkout', None)
    if checkout:
        require(command(['git', '--no-replace-objects', '-C', checkout, 'merge-base', old, new]).strip() == old,
                'Candidate must descend from the installed source')
    else:
        compare = client.api('compare/' + old + '...' + new)
        require(compare['status'] == 'ahead' and compare['merge_base_commit']['sha'] == old,
                'Downgrade/diverged source is unsupported for saved storage')


def transaction(args, files, manifest, image, client=None):
    serial = args.device
    initialize_history = getattr(args, 'initialize_history_storage', False)
    require(not initialize_history or args.operation == 'upgrade',
            'History storage initialization is allowed only for preserving upgrades')
    if args.operation == 'upgrade':
        require(manifest['update'].get('usb_maintenance') == manifest['update'].get('postboot_verification') == 1,
                'Selected image lacks guarded upgrade/postboot verification; choose a compatible newer CI image')
    with device_lock(serial):
        board = selected(serial, parent=getattr(args, 'selected_parent', None))
        direct = args.operation == 'upgrade' and board['mode'] == 'bootsel'
        require(getattr(args, 'selected_mode', board['mode']) == board['mode'],
                'Selected Pico mode changed; select the same board again before retrying')
        require_operation_mode(args.operation, board, bool(getattr(args, 'from_transaction', None) or
                                                            getattr(args, 'installed_bundle', None)))
        correction = getattr(args, 'recover_update', False)
        if correction:
            result = recover_update_checkpoint(args, board, files, manifest, private_directory(args.state_dir), client)
            if result:
                return result
        require(direct or not (getattr(args, 'from_transaction', None) or getattr(args, 'source_checkout', None)),
                'Direct upgrade requires the selected board in BOOTSEL')
        tool = programming_picotool(args)
        require(args.board == 'pico2_w', 'Explicit --board pico2_w confirmation is required for BOOTSEL hardware')
        root = private_directory(args.state_dir)
        prune_transactions(root, retain_history=direct)
        if 'local-build.json' in files or (getattr(args, 'installed_bundle', None) is not None and
                                         (Path(args.installed_bundle) / 'local-build.json').is_file()):
            require(not (root / ('.local-reference-' + serial + '.json')).is_symlink() and
                    not (root / ('.local-image-' + serial + '.uf2')).is_symlink(),
                    'Unsafe local reference destination')
            require((root / ('.local-reference-' + serial + '.json')).exists() or
                    len(list(root.glob('.local-reference-*.json'))) < 32,
                    'Local image references are full; retire an unused board before installing another')
        require(shutil.disk_usage(root).free >= 128 * 1024 * 1024, 'Need at least 128 MiB for private backup/transaction')
        directory = Path(tempfile.mkdtemp(prefix=serial + '-', dir=root))
        root_fd = os.open(root, os.O_RDONLY)
        try:
            os.fsync(root_fd)
        finally:
            os.close(root_fd)
        record = {'schema': 'wsprrypico-usb-transaction/1', 'installer_version': INSTALLER_VERSION,
                  'serial': serial, 'parent': board['parent'], 'operation': args.operation,
                  'branch': args.branch, 'version': manifest['firmware_version'],
                  'source': manifest['source']['revision'], 'run': manifest['workflow'],
                  'uf2_sha256': candidate_asset(files, manifest)['sha256'],
                  'picotool': tool.identity, 'stage': 'validated', 'recovery_required': False,
                  # A raw BOOTSEL install has no trusted prior manifest. Its
                  # preflight must never export a possible installed key.
                  'protect_history': args.operation == 'install' or preserved_start(manifest) <= HISTORY_START,
                  'initialize_history': initialize_history}
        if direct:
            record['direct_bootsel'] = True
        if correction:
            record.update(recover_update=True,
                          predecessor=args.recovery_checkpoint['binding'],
                          held_boot=args.recovery_checkpoint['held']['target']['boot_id'])
        path = directory / 'transaction.json'
        save_json(path, record)
        try:
            for name, data in files.items():
                save_bytes(directory / name, data)
            candidate = directory / f"WsprryPico-{manifest['firmware_version']}-pico2_w.uf2"
            verify_linked_identity(tool, candidate, manifest)
            snapshot = None
            if direct:
                old_files, old_manifest, old_image, prior, snapshot = direct_baseline(args, board, manifest, root)
                if correction:
                    save_json(directory / 'held.json', args.recovery_checkpoint)
                    record['held_sha256'] = sha((directory / 'held.json').read_bytes())
                    if prior.get('signal_transition'):
                        record['signal_transition'] = prior['signal_transition']
                installed = directory / 'installed'
                installed.mkdir(mode=0o700)
                for name, data in old_files.items():
                    save_bytes(installed / name, data)
                verify_linked_identity(tool, installed / candidate_asset(old_files, old_manifest)['path'], old_manifest)
                check_direct_source(args, old_manifest, manifest, client)
                if snapshot is not None:
                    admit_saved_grid_storage(snapshot, image)
                    save_json(directory / 'preflight.json', snapshot)
                    record['baseline_transaction'] = str(args.from_transaction.absolute())
                    if correction:
                        record['preflight_sha256'] = sha((directory / 'preflight.json').read_bytes())
                else:
                    for marker in (b'WsprryPico station-independent GPIO drive settings\0',
                                   b'WsprryPico GPS and beacon storage 4\0'):
                        require(marker not in old_image or marker in image, 'Candidate lacks installed settings support')
                record['saved_baseline'] = 'retained' if snapshot is not None else 'flash'
            elif args.operation == 'upgrade':
                terminal_progress(args, 'Read saved settings and check upgrade compatibility...')
                require(board['mode'] == 'application',
                        'An ordinary upgrade starts in the running application and requires guarded USB maintenance')
                snapshot = public_snapshot(board, pre_reset_upgrade=True)
                admit_snapshot(snapshot)
                save_json(directory / 'preflight.json', snapshot)
                old_version = snapshot['firmware']
                require(client, 'Missing provenance resolver')
                if old_version == '0.0.0-devel':
                    old_files, old_manifest, old_image = installed_local(
                        root, serial, snapshot, bundle=getattr(args, 'installed_bundle', None))
                    if getattr(args, 'installed_bundle', None) is not None:
                        installed = directory / 'installed'
                        installed.mkdir(mode=0o700)
                        for name, data in old_files.items():
                            save_bytes(installed / name, data)
                        verify_linked_identity(tool, installed / candidate_asset(old_files, old_manifest)['path'], old_manifest)
                else:
                    require(version_kind(old_version) in ('ci', 'prerelease', 'stable'),
                            'Unsupported installed firmware; retain backup and recover deliberately')
                    if getattr(args, 'installed_bundle', None) is not None:
                        old_files, old_manifest, old_image = installed_public(args.installed_bundle, snapshot, args.branch)
                        installed = directory / 'installed'
                        installed.mkdir(mode=0o700)
                        for name, data in old_files.items():
                            save_bytes(installed / name, data)
                        verify_linked_identity(tool, installed / candidate_asset(old_files, old_manifest)['path'], old_manifest)
                    else:
                        old_files, old_manifest, old_image = ((files, manifest, image) if old_version == manifest['firmware_version'] and
                                                            'local-build.json' not in files else resolve_installed(client, old_version))
                    require(old_manifest['source']['revision'][:12] == snapshot['source_revision'],
                            'Installed public tag/source changed; retain the original verified bundle and '
                            'supply it independently with --installed-bundle. No reset or firmware write was requested.')
                require_storage_transition(old_manifest, manifest)
                if preserved_start(manifest) == SIGNAL_START and preserved_start(old_manifest) > SIGNAL_START:
                    admit_signal_transition(snapshot)
                if preserved_start(old_manifest) > HISTORY_START and preserved_start(manifest) <= HISTORY_START:
                    require(initialize_history, 'The first History layout upgrade requires --initialize-history-storage')
                else:
                    require(not initialize_history, 'History initialization requires a verified legacy layout')
                old_source, new_source = old_manifest['source']['revision'], manifest['source']['revision']
                if old_source != new_source:
                    compare = client.api('compare/' + old_source + '...' + new_source)
                    require(compare['status'] == 'ahead' and compare['merge_base_commit']['sha'] == old_source,
                            'Downgrade/diverged source is unsupported for saved storage')
                admit_saved_grid_storage(snapshot, image)
                if old_manifest['update'].get('usb_maintenance') != 1:
                    # Legacy applications cannot hold their writers/scheduler.
                    # The operator performs the physical reset; no reset/STOP
                    # command or flash write is authorized by this preparation.
                    require(snapshot['config'].get('config') is None or
                            snapshot['config']['config'].get('enabled') is False,
                            'Disable the saved standalone schedule deliberately before BOOTSEL migration')
                    require(snapshot['source_revision'] == old_source[:12],
                            'Installed source does not match its verified CI image')
                    installed = directory / 'installed'
                    installed.mkdir(mode=0o700)
                    for name, data in old_files.items():
                        save_bytes(installed / name, data)
                    record.update(stage='awaiting_bootsel', recovery_required=True,
                                  manual_bootsel_required=True, installed_branch=old_manifest['workflow']['ref'].rsplit('/', 1)[-1],
                                  installed_source=old_source, installed_version=old_version,
                                  preflight_sha256=sha((directory / 'preflight.json').read_bytes()))
                    save_json(path, record)
                    return dict(record, transaction=str(path))
                # All network/provenance work completes before requesting reset.
                record.update(stage='entering_bootsel', recovery_required=True)
                save_json(path, record)
                terminal_progress(args, 'Restart the selected Pico in BOOTSEL...')
                with Management(board) as management:
                    try:
                        management.enter_bootsel(snapshot)
                    except MaintenanceDeclined:
                        record.update(stage='maintenance_refused', recovery_required=False)
                        save_json(path, record)
                        raise
                deadline = time.monotonic() + 15
                while time.monotonic() < deadline:
                    matches = [d for d in discover() if d['serial'] == serial and d['mode'] == 'bootsel']
                    if matches:
                        require(len(matches) == 1 and matches[0]['parent'] == board['parent'], 'BOOTSEL device/port changed')
                        break
                    time.sleep(.1)
                else:
                    raise Refusal('Guarded BOOTSEL transition unconfirmed; no firmware was written')
            info = tool.run(serial, 'info', '-a')
            require(re.search(r'^ type:\s+RP2350$', info, re.M), 'Wrong processor')
            require(re.search(r'^ chipid:\s+0x' + serial.lower() + '$', info, re.M), 'BOOTSEL chip identity mismatch')
            terminal_progress(args, 'Back up flash and verify the backup...')
            before = read_transaction_flash(tool, serial, directory / 'before.bin', record)
            with (directory / 'before.bin').open('rb') as backup:
                os.fsync(backup.fileno())
            save_upgrade_backup(record, manifest, before)
            record.update(stage='backup_readback_verified')
            save_json(path, record)
            blank = before == b'\xff' * FLASH_SIZE
            if args.operation == 'install':
                classification = classify_flash(before)
                require(classification['saved_state_erased'] and classification['boot_sector_known'],
                        'Initial installation refused: existing saved state or unknown boot-sector data needs identified recovery')
                require(classification['application_erased'] or getattr(args, 'replace_unidentified_application', False),
                        'Initial installation refused: unidentified application bytes exist. Inspect the private backup; '
                        'explicit --replace-unidentified-application is required to replace them while retaining erased saved state.')
                record['initial_flash'] = classification
            elif direct:
                if correction:
                    check_recovery_flash(before, old_image, manifest, prior, args.from_transaction, snapshot)
                    require(before == read_transaction_flash(tool, serial, directory / 'confirmed.bin', record),
                            'Flash changed between recovery reads')
                    check_successor(record, path, linked=False)
                else:
                    check_direct_flash(before, old_image, manifest, prior)
            else:
                require(not blank, 'Erased board requires explicit install operation')
                require(snapshot['serial'] == serial and snapshot['parent'] == board['parent'] and
                        snapshot['target']['device_id'] == device_id(serial), 'Preflight belongs to a different board')
                require(before[:len(old_image)] == old_image, 'Installed firmware does not match its verified identity')
                authorize_storage_migration(record, old_manifest, manifest, before)
                if old_version == '0.0.0-devel' and getattr(args, 'installed_bundle', None) is not None:
                    for suffix, maximum in (('json', 65536), ('uf2', MAX_DOWNLOAD)):
                        previous = root / (('.local-reference-' if suffix == 'json' else '.local-image-') + serial + '.' + suffix)
                        if previous.exists():
                            require(previous.is_file() and not previous.is_symlink() and previous.stat().st_size <= maximum,
                                    'Unsafe previous local reference')
                            save_bytes(directory / ('reference-before.' + suffix), previous.read_bytes())
                    remember_local(directory / 'installed',
                                   {'serial': serial, 'uf2_sha256': candidate_asset(old_files, old_manifest)['sha256']},
                                   root=root)
                    record['installed_reference_repaired'] = True
            record.update(stage='backed_up', program_authorized=True)
            if correction:
                record.update(recovery_required=True, manual_bootsel_required=False)
            save_json(path, record)
            if correction:
                save_json(successor_link(args.from_transaction), dict(transaction=str(path),
                          uf2_sha256=record['uf2_sha256']))
            return program_verified(args, tool, record, path, manifest, image, before, snapshot)
        except BaseException as error:
            record['failure_stage'] = record['stage']
            record['stage'] = 'failed'
            record['failure_reason'] = str(error)
            try:
                save_json(path, record)
            except OSError:
                record['record_write_failed'] = True
            trim_finished_history(record, path)
            raise TransactionFailure('Interrupted; inspect the retained transaction and use manual BOOTSEL recovery.'
                                     if isinstance(error, KeyboardInterrupt) else str(error), record, path, error) from error


def check_successor(record, path, *, linked=True):
    binding = record['predecessor']
    parent = Path(binding['predecessor'])
    private_directory(parent.parent)
    if linked:
        require(decode(private_input(successor_link(parent), 65536)) ==
                dict(transaction=str(path), uf2_sha256=record['uf2_sha256']), 'Recovery successor link changed')
    if record.get('preserved'):
        require(sha(private_input(path.parent / 'after.bin', FLASH_SIZE)) == record['correction_readback'],
                'Correction readback evidence changed')
    require(sha(private_input(path.parent / 'confirmed.bin', FLASH_SIZE)) == record['backup_sha256'],
            'Correction backup evidence changed')
    require(record.get('direct_bootsel') is True and record.get('saved_baseline') == 'retained' and
            record['operation'] == 'upgrade' and record.get('protect_history') is True and
            not record.get('initialize_history_pending') and
            binding['evidence'] == recovery_evidence(parent) and
            binding['correction'] == record['uf2_sha256'] and binding['parent'] == record['parent'] and
            binding['serial'] == record['serial'] and
            record.get('signal_transition') == decode(private_input(parent, 65536)).get('signal_transition') and
            sha(private_input(path.parent / 'held.json', MAX_DOWNLOAD)) == record['held_sha256'] and
            sha(private_input(path.parent / 'preflight.json', MAX_DOWNLOAD)) == record['preflight_sha256'],
            'Recover and Update evidence changed')


def program_verified(args, tool, record, path, manifest, image, before, snapshot):
    serial, directory = record['serial'], path.parent
    if record.get('recover_update'):
        check_successor(record, path)
    require(record.get('program_authorized') is True or record.get('preserved') is True,
            'Programming was not authorized by completed compatibility checks')
    selected(serial, 'bootsel', record['parent'])
    filename = directory / f"WsprryPico-{manifest['firmware_version']}-pico2_w.uf2"
    require(sha(filename.read_bytes()) == record['uf2_sha256'], 'Private programming image changed')
    record.update(stage='programming', recovery_required=True)
    save_json(path, record)  # Durable ambiguity begins before spawning the writer.
    if record.get('initialize_history_pending') is True:
        require(preserved_start(manifest) <= HISTORY_START and record.get('initialize_history') is True,
                'Invalid History storage initialization authority')
        tool.run(serial, 'erase', '-r', '0x103ea000', '0x103ec000', timeout=120)
        before = erased_history(before)
    terminal_progress(args, 'Program firmware. Keep USB connected...')
    tool.run(serial, 'load', '--ignore-partitions', '-v', filename, timeout=120)
    terminal_progress(args, 'Verify firmware and preserved flash...')
    tool.run(serial, 'verify', filename, timeout=120)
    after = read_transaction_flash(tool, serial, directory / 'after.bin', record)
    require(after[:len(image)] == image and after[preserved_start(manifest, record):] == before[preserved_start(manifest, record):],
            'Program or reserved flash readback mismatch; leave board in BOOTSEL')
    if record.get('initialize_history_pending') is True:
        record.update(initialize_history_pending=False, history_sha256=sha(HISTORY_ERASED))
    if record.get('recover_update'):
        record['correction_readback'] = sha(erased_history(after))
    record.update(stage='programmed_and_flash_verified', preserved=True)
    save_json(path, record)
    record.update(stage='launching_verification_boot')
    save_json(path, record)
    # Pinned -x selects REBOOT_TYPE_FLASH_UPDATE; -u skips the already
    # verified sectors. Supporting firmware holds scheduling on this boot
    # until the final identity/settings verification is acknowledged.
    tool.run(serial, 'load', '--ignore-partitions', '-u', '-v', '-x', filename, timeout=120)
    return verify_application(args, tool, record, path, manifest, snapshot)


def verify_application(args, tool, record, path, manifest, snapshot):
    serial = record['serial']
    terminal_progress(args, 'Wait for firmware startup and verify saved settings...')
    deadline = time.monotonic() + 40
    observed = None
    last_denial = None
    while time.monotonic() < deadline:
        last_denial = None
        try:
            devices = [d for d in discover() if d['serial'] == serial and d['mode'] == 'application']
        except (OSError, plistlib.InvalidFileException):
            time.sleep(.25)
            continue
        if devices:
            require(len(devices) == 1 and devices[0]['parent'] == record['parent'], 'Reconnected device/port changed')
            try:
                observed = public_snapshot(devices[0])
                break
            except SerialAccessDenied as error:
                # A newly enumerated tty can precede its host access rules.
                last_denial = error
            except (OSError, Refusal):
                pass
        time.sleep(.25)
    if last_denial is not None:
        raise last_denial
    require(observed and observed['firmware'] == manifest['firmware_version'] and
            observed['source_revision'] == manifest['source'].get('identity', manifest['source']['revision'][:12]),
            'Application identity/version verification failed; manual BOOTSEL recovery required')
    correction = record.get('recover_update') is True
    if correction:
        check_successor(record, path)
        require(observed['revision'] == record.get('correction_revision', observed['revision']) and
                observed['target']['boot_id'] != record['held_boot'] and
                observed['target']['boot_id'] == record.get('correction_boot', observed['target']['boot_id']),
                'Correction boot changed or old firmware is still running')
        admit_signal_transition(observed)
    releasing = record.get('verification_release_boot') == observed['target']['boot_id']
    if not releasing:
        admit_snapshot(observed)
    if record.get('direct_bootsel'):
        require(observed['target']['device_id'] == device_id(serial) and
                (observed['config'].get('config') or {}).get('enabled', False) is False,
                'Direct upgrade requires identified, disabled schedule before verification release')
    if record['operation'] == 'upgrade' and (correction or not releasing) and not (record.get('direct_bootsel') is True and record.get('saved_baseline') == 'flash'):
        # Only stable saved representations are compared; boot/pending
        # observations are intentionally separate from durable settings.
        expected = saved_semantics(snapshot)
        if 'signal_transition' in record:
            require(record['signal_transition'] == 'legacy-to-signal/1' and
                    preserved_start(manifest) == SIGNAL_START and (correction or not record.get('direct_bootsel')),
                    'Unknown Signal migration boundary')
            admit_signal_transition(snapshot)
            admit_signal_transition(observed)
            expected = signal_transition_v1(expected)
        require(json.dumps(expected, sort_keys=True) == json.dumps(saved_semantics(observed), sort_keys=True),
                'Saved semantic state differs after reboot; keep member in maintenance')
    if correction and not getattr(args, 'finish_verification', False):
        with Management(selected(serial, 'application', record['parent'])) as management:
            require(management.hello['target'] == observed['target'] and
                    management.get('/api/usb/v1/maintenance')['phase'] == 'verification',
                    'Correction verification hold is absent')
        record.update(stage='application_verified_maintenance_held', correction_revision=observed['revision'],
                      correction_boot=observed['target']['boot_id'],
                      target=observed['target'], recovery_required=True)
        save_json(path, record)
        return dict(record, transaction=str(path),
                    next='Correction verified. Keep USB connected. To release the hold, use recover with this transaction and --finish-verification.')
    if correction:
        with Management(selected(serial, 'application', record['parent'])) as management:
            phase = management.get('/api/usb/v1/maintenance')['phase']
            require(management.hello['target'] == observed['target'] and
                    (phase == 'verification' or (releasing and phase == 'idle')),
                    'Correction verification hold changed')
    if (path.parent / 'local-build.json').is_file():
        # A developer deployment is not handed off until the next installer can
        # identify it. Keep the verification hold if persisting that identity fails.
        remember_local(path.parent, record)
    if manifest['update'].get('postboot_verification') == 1:
        record.update(stage='application_verified_maintenance_held', target=observed['target'])
        save_json(path, record)
        with Management(selected(serial, 'application', record['parent'])) as management:
            if correction:
                require(management.hello['target'] == observed['target'], 'Correction target changed before release')
            phase = management.get('/api/usb/v1/maintenance')['phase']
            require(phase == 'verification' or (releasing and phase == 'idle'),
                    'Postboot verification hold is absent or the boot changed; deliberate recovery required')
            if phase == 'verification':
                record.update(stage='verification_release_requested', verification_release_boot=observed['target']['boot_id'])
                save_json(path, record)
                management.finish_verification(observed)
    else:
        require(record['operation'] == 'install' and observed['config'].get('config') is None,
                'Legacy image can only be initially installed with no saved standalone configuration')
    record.update(stage='complete', recovery_required=False,
                  target=observed['target'], preserved=True)
    save_json(path, record)
    trim_finished_history(record, path)
    return dict(record, transaction=str(path))


def saved_semantics(snapshot):
    # Deliberately small and explicit: byte equality before boot covers all
    # banks. Public saved fields independently verify their loaded meaning.
    config = snapshot['config'].get('config')
    if config is not None:
        config = dict(config)
        if 'version' in config:
            require(snapshot['config'].get('contract') is None and type(config['version']) is int and
                    config['version'] in (1, 2), 'Unknown stored configuration projection version')
            del config['version']
    retained_cw = {}
    for group in ('profiles', 'drafts'):
        profiles = (snapshot.get('message_schedule') or {}).get(group)
        if profiles is None:
            continue
        require(isinstance(profiles, dict) and set(profiles) == {'qrss', 'fskcw', 'dfcw'} and
                all(value is None or (isinstance(value, dict) and value.get('enabled') is False and
                    isinstance(value.get('message'), dict) and value['message'].get('mode') == mode)
                    for mode, value in profiles.items()), 'Invalid saved CW profiles')
        if any(profiles.values()):
            retained_cw['cw_' + group] = profiles
    return {'config': config, **retained_cw,
            'progress_fields': snapshot['progress']['fields'],
            'draft_revision': snapshot['progress']['draft_revision'],
            'hostname': snapshot['hostname'].get('saved'),
            'frequency': snapshot['frequency']['frequency_hz'],  # Whole-Hz standalone WSPR dial, unchanged.
            'calibration': snapshot['calibration']['saved'],
            'message_schedule': (snapshot.get('message_schedule') or {}).get('saved'),
            'watermark_utc_ns': snapshot['status']['standalone']['watermark_utc_ns'],
            # With no saved schedule, suspension is a derived startup/maintenance
            # observation, not durable operator state. Configured schedules keep
            # their strict saved suspension comparison.
            'suspended': snapshot['status']['standalone']['suspended'] if config is not None else None}


def signal_transition_v1(saved):
    expected = dict(saved)
    expected.pop('cw_profiles', None)
    expected.pop('cw_drafts', None)
    config = saved['config']
    if config is not None:
        require(config.get('enabled') is False and
                {'station', 'schedules', 'wifi'} <= config.keys(),
                'Incomplete legacy Signal projection')
        config = dict(config, station=dict(callsign='', locator='', power_dbm=0),
                      schedules=[], expires_utc_s=0)
        config.pop('gray_line', None)
        if 'gps' in config:
            require(isinstance(config['gps'], dict) and 'daylight' in config['gps'],
                    'Incomplete GPS projection')
            config['gps'] = dict(config['gps'], daylight='always')
    revision = saved['draft_revision']
    require(isinstance(revision, str) and re.fullmatch('0|[1-9][0-9]{0,19}', revision) and
            int(revision) < 2**64 - 1, 'Invalid legacy draft revision')
    retained = retained_progress(saved['progress_fields'])
    expected.update(config=config, message_schedule=None, frequency=None,
                    progress_fields=retained, draft_revision=str(int(revision) + 1) if revision != '0' else '0')
    return expected


def station_free_drive_settings(config):
    station = config.get('station') if isinstance(config, dict) else None
    return (isinstance(station, dict) and
            set(station) == {'callsign', 'locator', 'power_dbm'} and
            station['callsign'] == station['locator'] == '' and
            type(station['power_dbm']) is int and
            station['power_dbm'] in (0, 3, 7, 10, 13, 17, 20, 23, 27, 30,
                                     33, 37, 40, 43, 47, 50, 53, 57, 60) and
            config.get('enabled') is False and type(config.get('gpio_drive_ma')) is int and
            config['gpio_drive_ma'] in (2, 4, 8, 12))


def admit_saved_grid_storage(snapshot, image):
    config = snapshot['config'].get('config')
    if station_free_drive_settings(config):
        require(b'WsprryPico station-independent GPIO drive settings\0' in image,
                'Selected image cannot read station-independent GPIO drive settings')
    gps = config.get('gps') if config is not None else None
    require(gps is None or isinstance(gps, dict), 'Malformed saved GPS settings')
    if gps is not None:
        require(b'WsprryPico GPS and beacon storage 4\0' in image,
                'Selected image cannot read configured GPS and beacon settings. '
                'Select an image with the current GPS storage support.')


def admit_control_schema(image, expected):
    marker = rb'WsprryPico Control schema sha256 ([0-9a-f]{64})\0'
    require(re.findall(marker, image) == [expected.encode('ascii')],
            'The selected Pico image does not match this WsprryPi build’s settings contract. '
            'Choose a matching Pico image or update WsprryPi.')


def admit_signal_transition(snapshot):
    admit_snapshot(snapshot)
    config = snapshot['config']
    require('config' in config and (config['config'] is None or
            isinstance(config['config'], dict) and config['config'].get('enabled') is False),
            'Disable WSPR and verify the saved permission before Signal migration')
    message = snapshot.get('message_schedule')
    require(isinstance(message, dict) and 'saved' in message and
            ((message['state'] == 'not_configured' and message['saved'] is None) or
             (message['state'] == 'paused' and isinstance(message['saved'], dict) and
              message['saved'].get('enabled') is False)),
            'Verified disabled CW permission is required before Signal migration')


def admit_snapshot(snapshot):
    message = snapshot.get('message_schedule')
    if message is not None:
        require((message.get('schema') == 'transmitter-message-schedule/1' or
                 message.get('schema') == 'message-schedule' and message.get('contract') == 'Wsprry-Control/1') and
                message.get('pause_pending') is False and
                message.get('state') in ('not_configured', 'paused') and
                (message.get('saved') is None or message['saved'].get('enabled') is False),
                'Pause the saved message schedule and resolve pending/recovery state before an update')
    job = snapshot['status']['job']
    require(job['state'] == 'empty' and job['output_active'] is False and job['owner_id'] is None,
            'Pico is busy, owned, stopped/faulted, or uncertain; leave its state unchanged')
    config = snapshot['config'].get('config')
    # Settings-only startup suspension is admitted without clearing it. The exact
    # value remains part of saved_semantics and must survive postboot verification.
    settings_only = station_free_drive_settings(config)
    require(snapshot['status']['standalone']['suspended'] is False or config is None or settings_only,
            'STOP/suspension is active; resolve it deliberately before an update')


def transaction_bundle(path, record):
    names = ({'local-build.json', decode((path.parent / 'local-build.json').read_bytes())['uf2']['path']} if (path.parent / 'local-build.json').exists() else
             {'release-manifest.json', 'SHA256SUMS', 'ci-publication.json', 'LICENSE.md',
             'THIRD_PARTY_NOTICES.md', 'DEPENDENCY-LICENSES.txt', f"WsprryPico-{record['version']}-pico2_w.uf2"})
    files = {}
    for name in names:
        require(Path(name).name == name, 'Invalid bundle member name')
        member = path.parent / name
        require(member.is_file() and not member.is_symlink() and member.stat().st_size <= MAX_DOWNLOAD,
                'Recovery cache is incomplete or unsafe')
        files[name] = member.read_bytes()
    manifest, image = verify_local(files) if 'local-build.json' in files else verify_bundle(files, record['branch'])
    require(manifest['source']['revision'] == record['source'] and
            manifest['firmware_version'] == record['version'] and
            candidate_asset(files, manifest)['sha256'] == record['uf2_sha256'],
            'Recovery bundle differs from original transaction')
    return files, manifest, image


def recover_transaction(args):
    require(args.device and args.yes and args.transaction and args.board == 'pico2_w',
            'Recovery requires --device, --transaction, --board pico2_w and --yes')
    path = Path(args.transaction).expanduser().absolute()
    require(path.name == 'transaction.json' and path.parent.is_dir(), 'Select an existing private transaction.json')
    private_directory(path.parent)
    require(path.is_file() and not path.is_symlink() and path.stat().st_size <= 65536 and
            path.stat().st_uid == os.getuid() and path.stat().st_mode & 0o077 == 0,
            'Unsafe recovery transaction record')
    require(not successor_link(path).exists() and not successor_link(path).is_symlink(),
            'This transaction has a correction. Use the linked successor transaction.')
    record = decode(path.read_bytes())
    if getattr(args, 'finish_verification', False):
        require(record.get('recover_update') is True and record.get('correction_boot') and
                record.get('recovery_required') is True, 'Only a verified correction may be released')
    if record.get('recover_update'):
        check_successor(record, path)
        require(record.get('recovery_required') is True, 'Correction already completed')
    if record.get('operation') == 'erase':
        require(record.get('schema') == 'wsprrypico-usb-transaction/1' and
                record.get('serial') == args.device and record.get('installer_version') == INSTALLER_VERSION and
                isinstance(record.get('parent'), str) and bool(record['parent']),
                'Incompatible or wrong-board erase record')
        with device_lock(args.device):
            return finish_erase(args, record, path)
    require(record['schema'] == 'wsprrypico-usb-transaction/1' and record['serial'] == args.device and
            record['installer_version'] == INSTALLER_VERSION and
            (record['version'] == '0.0.0-devel' or version_kind(record['version']) in ('ci', 'prerelease', 'stable')) and
            record['branch'] in ('main', 'devel') and re.fullmatch(HEX40, record['source']),
            'Incompatible or wrong-board recovery record')
    files, manifest, image = transaction_bundle(path, record)
    protected = record.get('protect_history') is True
    protected_image = preserved_start(manifest) <= HISTORY_START
    unknown_prior = record['operation'] == 'install' and 'protect_history' in record
    require(protected == (protected_image or unknown_prior),
            'Recovery record History storage policy does not match its verified image')
    pending_migration = (record.get('manual_bootsel_required') is True and
                         record.get('operation') == 'upgrade' and
                         record.get('failure_stage', record['stage']) == 'awaiting_bootsel' and
                         not record.get('program_authorized'))
    if pending_migration:
        return continue_migration(args, record, path, manifest, image)
    require(record.get('program_authorized') is True or record.get('preserved') is True,
            'No completed compatibility authorization; inspect the unchanged image and use deliberate recovery')
    backup = path.parent / 'before.bin'
    require(backup.is_file() and not backup.is_symlink() and backup.stat().st_size == FLASH_SIZE,
            'No verified backup was completed; firmware was not authorized for programming in this transaction')
    before = backup.read_bytes()
    require(sha(before) == record.get('backup_sha256') and
            sha(before[preserved_start(manifest, record):]) == record.get('persistent_sha256'), 'Recovery backup integrity mismatch')
    snapshot_path = path.parent / 'preflight.json'
    snapshot = decode(snapshot_path.read_bytes()) if record['operation'] == 'upgrade' and not (record.get('direct_bootsel') is True and record.get('saved_baseline') == 'flash') else None
    tool = programming_picotool(args)
    with device_lock(args.device):
        board = selected(args.device, parent=record['parent'])
        if record.get('recover_update') and (record.get('correction_boot') or getattr(args, 'finish_verification', False)):
            require(board['mode'] == 'application', 'Verified correction requires the same running boot')
        original_stage = record.get('failure_stage', 'failed') if record['stage'] == 'failed' else record['stage']
        record['recovery_attempts'] = record.get('recovery_attempts', 0) + 1
        record['original_failure_stage'] = record.get('original_failure_stage', original_stage)
        try:
            if board['mode'] == 'application':
                require(original_stage in ('programmed_and_flash_verified', 'launching_verification_boot',
                                            'application_verified_maintenance_held', 'verification_release_requested', 'complete'),
                        'Programming was ambiguous. Deliberately reconnect this board in BOOTSEL for readback/recovery.')
                return verify_application(args, tool, record, path, manifest, snapshot)
            current = read_transaction_flash(tool, args.device, path.parent / 'recovery-readback.bin', record)
            if record.get('protect_history') is True:
                require(erased_history(current)[preserved_start(manifest, record):] ==
                        before[preserved_start(manifest, record):], 'Reserved state differs from backup')
                unchanged_history = sha(history_region(current)) == record.get('history_sha256')
                initializing_blank = record.get('initialize_history_pending') is True and history_region(current) == HISTORY_ERASED
                require(unchanged_history or initializing_blank,
                        'History region differs from its verified readback; inspect the board and retire affected authority before recovery')
                before = before[:HISTORY_START] + history_region(current) + before[HISTORY_END:]
            require(current[preserved_start(manifest, record):] == before[preserved_start(manifest, record):],
                    'Reserved state differs from backup; do not overwrite it or restore it blindly')
            return program_verified(args, tool, record, path, manifest, image, before, snapshot)
        except BaseException as error:
            # Admission/read failures can happen before this attempt advances
            # hardware progress. Keep the last durable non-failure stage so
            # another same-boot application verification remains possible.
            if record['stage'] != 'failed':
                record['failure_stage'] = record['stage']
            record.update(stage='failed', recovery_required=True)
            record['failure_reason'] = str(error)
            try:
                save_json(path, record)
            except OSError:
                record['record_write_failed'] = True
            raise TransactionFailure(str(error), record, path, error) from error


def continue_migration(args, record, path, manifest, image):
    """Authorize a legacy migration only after physical same-board BOOTSEL."""
    try:
        require(manifest['update'].get('usb_maintenance') == manifest['update'].get('postboot_verification') == 1,
                'Migration target lacks guarded postboot verification')
        snapshot_path = path.parent / 'preflight.json'
        require(snapshot_path.is_file() and not snapshot_path.is_symlink() and
                snapshot_path.stat().st_size <= MAX_DOWNLOAD and
                sha(snapshot_path.read_bytes()) == record['preflight_sha256'], 'Migration snapshot integrity mismatch')
        snapshot = decode(snapshot_path.read_bytes())
        require(snapshot['serial'] == args.device and snapshot['parent'] == record['parent'] and
                snapshot['target']['device_id'] == device_id(args.device) and
                snapshot['firmware'] == record['installed_version'] and
                snapshot['source_revision'] == record['installed_source'][:12], 'Migration preflight identity mismatch')
        admit_snapshot(snapshot)
        if preserved_start(manifest) == SIGNAL_START:
            admit_signal_transition(snapshot)
        require(snapshot['config'].get('config') is None or snapshot['config']['config'].get('enabled') is False,
                'Migration requires a disabled standalone schedule')
        old_manifest, old_image = verify_bundle(read_bundle(path.parent / 'installed'), record['installed_branch'])
        require(old_manifest['source']['revision'] == record['installed_source'] and
                old_manifest['firmware_version'] == snapshot['firmware'] and
                old_manifest['update'].get('usb_maintenance') != 1, 'Migration installed image identity mismatch')
        with device_lock(args.device):
            selected(args.device, 'bootsel', record['parent'])
            tool = programming_picotool(args)
            info = tool.run(args.device, 'info', '-a')
            require(re.search(r'^ type:\s+RP2350$', info, re.M) and
                    re.search(r'^ chipid:\s+0x' + args.device.lower() + '$', info, re.M), 'Migration BOOTSEL chip identity mismatch')
            require(shutil.disk_usage(path.parent).free >= 128 * 1024 * 1024,
                    'Need at least 128 MiB for private backup/transaction')
            before = read_transaction_flash(tool, args.device, path.parent / 'before.bin', record)
            with (path.parent / 'before.bin').open('rb') as backup:
                os.fsync(backup.fileno())
            require(before[:len(old_image)] == old_image, 'Installed firmware does not match its verified CI image')
            authorize_storage_migration(record, old_manifest, manifest, before)
            save_upgrade_backup(record, manifest, before)
            record.update(stage='backed_up', program_authorized=True, manual_bootsel_required=False)
            save_json(path, record)
            return program_verified(args, tool, record, path, manifest, image, before, snapshot)
    except BaseException as error:
        if record['stage'] != 'failed':
            record['failure_stage'] = record['stage']
        record.update(stage='failed', recovery_required=True)
        record['failure_reason'] = str(error)
        save_json(path, record)
        raise TransactionFailure(str(error), record, path, error) from error


def continuation_command(args, result):
    """Render arguments only; continuation still requires an explicit invocation."""
    picotool = args.picotool
    if '/' in picotool:
        picotool = str(Path(picotool).absolute())
    arguments = ['recover', '--transaction', str(Path(result['transaction']).absolute()),
                 '--device', result['serial'], '--board', 'pico2_w', '--yes',
                 '--picotool=' + picotool, '--state-dir', str(args.state_dir.absolute())]
    if result.get('stage') == 'correction_awaiting_bootsel':
        arguments[0] = 'recover-update'
        arguments += ['--branch', args.branch, '--bundle' if args.bundle else '--local-bundle',
                      str((args.bundle or args.local_bundle).absolute())]
        if args.source_checkout:
            arguments += ['--source-checkout', str(args.source_checkout.absolute())]
        if args.require_control_sha256:
            arguments += ['--require-control-sha256', args.require_control_sha256]
    elif result.get('recover_update') and result.get('stage') == 'application_verified_maintenance_held':
        arguments.append('--finish-verification')
    if getattr(args, 'sudo_picotool', False):
        arguments.append('--sudo-picotool')
    revision = os.environ.get('WSPRRY_PICO_USB_INSTALLER_REVISION', '')
    if re.fullmatch('[0-9a-f]{40}', revision):
        # The bootstrap's temporary Python path disappears on exit. Re-fetch
        # the same bootstrap/core revision, retaining the cached image in the
        # transaction. pipefail also reports a failed bootstrap download.
        download = ['curl', '--fail', '--silent', '--show-error', '--location',
                    '--proto', '=https', '--proto-redir', '=https',
                    '--connect-timeout', '10', '--max-time', '60', '--max-filesize', '1048576',
                    f'https://raw.githubusercontent.com/{REPOSITORY}/{revision}/scripts/install_usb.sh']
        launch = ['env', 'WSPRRY_PICO_USB_INSTALLER_REVISION=' + revision, 'bash', '-s', '--']
        pipeline = shlex.join(download) + ' | ' + shlex.join(launch) + ' "$@"'
        return shlex.join(['bash', '-o', 'pipefail', '-c', pipeline, 'wsprrypico-usb', *arguments])
    return shlex.join([sys.executable, str(Path(__file__).resolve()), *arguments])


def reconnect_instructions(serial):
    return (f'For Pico {serial}:\n\n'
            '  1. Unplug its USB data cable.\n'
            '  2. Hold BOOTSEL while reconnecting it to the same physical USB port.\n'
            '  3. Release BOOTSEL after reconnecting.\n\n')


def wait_for_erase_bootsel(args, result, timeout=180):
    """Wait only in the terminal flow; resume through the guarded transaction."""
    path = Path(result['transaction'])
    terminal_section('Waiting for BOOTSEL')
    terminal_paragraph('Erase is paused; no flash has been erased yet.')
    terminal_message('\n' + reconnect_instructions(result['serial']).rstrip('\n') + '\n')
    terminal_paragraph('This installer is still running. After the same Pico reconnects in BOOTSEL, '
                       'it will automatically erase and verify all flash.\n\nNo second command is needed.\n\n'
                       'Keep USB connected until verification finishes.\n\n'
                       f'Waiting up to {timeout} seconds. Press Ctrl+C to cancel and resume later.')
    deadline = time.monotonic() + timeout
    try:
        while time.monotonic() < deadline:
            matches = [board for board in discover() if board['serial'] == result['serial']]
            require(len(matches) <= 1, 'Duplicate physical USB serial')
            if matches:
                board = matches[0]
                require(board['parent'] == result['parent'],
                        'Physical USB port changed; reconnect the selected Pico to its original port')
                if board['mode'] == 'bootsel':
                    args.transaction = path
                    return recover_transaction(args)
            time.sleep(.5)
        raise Refusal('Timed out waiting for the selected Pico in BOOTSEL; no flash was erased')
    except TransactionFailure:
        raise
    except (Refusal, OSError, KeyError, ValueError, KeyboardInterrupt) as error:
        message = 'BOOTSEL wait cancelled; no flash was erased' if isinstance(error, KeyboardInterrupt) else str(error)
        raise TransactionFailure(message, result, path) from error


def terminal_message(message):
    # A disconnected terminal must not change programming results or emit a
    # second JSON response from the outer exception handler.
    try:
        print(message, file=sys.stderr, flush=True)
    except (OSError, ValueError):
        pass


def terminal_section(title):
    terminal_message('\n' + title + '\n')


def terminal_paragraph(message):
    width = max(32, min(76, shutil.get_terminal_size().columns - 2))
    for index, paragraph in enumerate(str(message).split('\n\n')):
        if index:
            terminal_message('')
        terminal_message(textwrap.fill(paragraph, width=width, initial_indent='  ',
                                       subsequent_indent='  ', break_long_words=False,
                                       break_on_hyphens=False))


def terminal_progress(args, message):
    if getattr(args, 'terminal_ui', False):
        terminal_paragraph(message)


def emit_result(args, result):
    """Keep the imported/redirected JSON contract; format a terminal for people."""
    if not args.terminal_ui:
        print(json.dumps(result, sort_keys=True))
        return
    if not result['ok']:
        terminal_section('Unable to continue')
        terminal_paragraph(result['error'])
    elif result.get('recovery_required'):
        terminal_section('Action required')
    elif result.get('stage') == 'complete':
        terminal_section('Erase verified' if result.get('operation') == 'erase' else 'Firmware verified')
        if result.get('version'):
            terminal_paragraph('Version ' + result['version'])
        if result.get('preserved'):
            terminal_paragraph('Saved flash preserved; firmware startup verified.')
    elif 'devices' in result:
        terminal_section('Connected Picos')
        if not result['devices']:
            terminal_paragraph('No supported Pico found. Check the USB data cable and device permissions.')
        for device in result['devices']:
            mode = 'Running firmware' if device['mode'] == 'application' else 'BOOTSEL'
            terminal_paragraph(device['serial'] + ' / ' + mode + ' / USB port ' + device['parent'])
    elif result.get('stage') == 'planned':
        terminal_section('Firmware checked')
        terminal_paragraph('Version ' + result['version'] + ' / source ' + result['source'][:12])
        terminal_paragraph('No Pico was programmed.')
        if result.get('bundle'):
            terminal_paragraph('Offline bundle: ' + result['bundle'])
        if result.get('recent_ci', {}).get('reason'):
            terminal_paragraph(result['recent_ci']['reason'])
    elif result.get('snapshot'):
        terminal_section('Snapshot saved')
        terminal_paragraph(result['snapshot'])
    if result.get('serial') and result.get('error_code') != 'device_mode_mismatch':
        terminal_paragraph('Pico ' + result['serial'])
    if result.get('transaction') and result.get('recovery_required'):
        terminal_paragraph('Transaction: ' + result['transaction'])
    if result.get('retention_warning'):
        terminal_paragraph(result['retention_warning'])
    terminal_message('')


def select_interactive_device(operation, direct=False):
    """Read a deliberate selection from the terminal, never piped stdin."""
    unavailable = 'Interactive Pico selection needs a terminal; use discover and --device SERIAL for unattended use'
    require(sys.stderr.isatty(), unavailable)
    try:
        terminal = open('/dev/tty', encoding='utf-8')
    except OSError as error:
        raise Refusal(unavailable) from error
    with terminal:
        require(terminal.isatty(), unavailable)
        devices = sorted(discover(), key=lambda device: device['serial'])
        require(devices, 'No supported USB Pico found; connect a Pico with a USB data cable and run discover')
        print('\nSelect the Pico to ' + operation + ':\n', file=sys.stderr, flush=True)
        for number, device in enumerate(devices, 1):
            mode = 'Running firmware' if device['mode'] == 'application' else 'BOOTSEL'
            available = ('Erases firmware and all saved settings' if operation == 'erase' else
                         'Use upgrade to keep settings' if device['mode'] == 'application' else
                         'First installation or recovery')
            print(f"  {number}. USB {device['serial']}\n     {mode}; USB port {device['parent']}",
                  file=sys.stderr, flush=True)
            print('     ' + available + '\n', file=sys.stderr, flush=True)
        while True:
            # Prompt errors must refuse before any transaction or flash write.
            print(f'Choose 1-{len(devices)}, or press Enter to cancel: ', end='', file=sys.stderr, flush=True)
            try:
                answer = terminal.readline().strip()
            except KeyboardInterrupt as error:
                raise Refusal('Pico selection cancelled; no firmware was written') from error
            if not answer or answer.lower() == 'q':
                raise Refusal('Pico selection cancelled; no firmware was written')
            if (re.fullmatch(r'[1-9][0-9]*', answer) and len(answer) <= len(str(len(devices))) and
                    int(answer) <= len(devices)):
                device = devices[int(answer) - 1]
                # A disconnected/moved board never becomes another menu entry.
                selected(device['serial'], device['mode'], device['parent'])
                require_operation_mode(operation, device, direct)
                print('Selected Pico ' + device['serial'] + '.', file=sys.stderr, flush=True)
                return device
            print('Enter one of the listed numbers, or press Enter to cancel.', file=sys.stderr, flush=True)


def bootsel_callout(args, result):
    if result.get('stage') in ('correction_awaiting_bootsel', 'application_verified_maintenance_held') and result.get('next'):
        terminal_paragraph(result['next'])
        terminal_paragraph('Transaction ' + result['transaction'])
        terminal_message('\n  ' + continuation_command(args, result) + '\n')
        return
    if result.get('operation') == 'erase':
        if result.get('stage') == 'complete' and result.get('erase_verified') is True:
            terminal_paragraph('Erase verified: all 4 MiB of flash is blank, including firmware and saved data.\n\n'
                             'The Pico remains in BOOTSEL. Install firmware before using it again.')
        elif result.get('recovery_required'):
            terminal_section('Resume the erase')
            terminal_paragraph('The installer has stopped and returned control to your shell.\n\n'
                             + ('Erase is prepared; no flash has been erased yet.\n'
                              if result.get('stage') == 'awaiting_bootsel' else
                              'Erase is unconfirmed. Do not assume credentials or firmware have been removed.'))
            terminal_message('\n' + reconnect_instructions(result['serial']).rstrip('\n') + '\n')
            terminal_paragraph('After reconnecting in BOOTSEL, copy and run this entire command in your shell '
                               'to continue the same-board erase and verification:')
            terminal_message('\n  ' + continuation_command(args, result) + '\n')
            terminal_paragraph('Keep USB connected until verification finishes.')
        return
    pending = (result.get('manual_bootsel_required') is True and
               result.get('recovery_required') is True and
               result.get('operation') == 'upgrade' and
               (result.get('stage') == 'awaiting_bootsel' or
                result.get('stage') == 'failed' and result.get('failure_stage') == 'awaiting_bootsel') and
               not result.get('program_authorized'))
    if pending:
        terminal_message('BOOTSEL reconnect required. The update is waiting; no firmware has been written.\n'
                         + reconnect_instructions(result['serial']) +
                         'Keep the Pico idle and do not edit its settings. After reconnecting, run:\n\n  '
                         + continuation_command(args, result) +
                         '\n\nKeep USB connected until programming and verification finish.')
    elif result.get('recovery_required') is True and (result.get('program_authorized') is True or
                                                    result.get('preserved') is True):
        stage = result.get('failure_stage', result.get('stage'))
        if stage in ('backed_up', 'programming', 'programmed_and_flash_verified'):
            terminal_message('Installation is incomplete; BOOTSEL recovery is required.\n'
                             'If this Pico is already in BOOTSEL, leave it connected. Otherwise:\n'
                             + reconnect_instructions(result['serial']) +
                             'After reconnecting, run:\n\n  ' + continuation_command(args, result) +
                             '\n\nKeep USB connected until programming and verification finish.')
        elif stage in ('launching_verification_boot', 'application_verified_maintenance_held',
                       'verification_release_requested', 'complete'):
            terminal_message('Firmware verification or its acknowledgement is incomplete.\n'
                             f'Keep Pico {result["serial"]} connected; do not reset it while retrying verification.\n'
                             'Retry verification using the retained transaction:\n\n  '
                             + continuation_command(args, result))


def _main(argv=None, schema_bytes=None, *, human=False):
    global SCHEMA_BYTES
    SCHEMA_BYTES = schema_bytes
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('operation', choices=('discover', 'plan', 'snapshot', 'install', 'upgrade', 'recover', 'recover-update', 'erase'))
    parser.add_argument('--branch', choices=('main', 'devel'), default='devel')
    choice = parser.add_mutually_exclusive_group()
    choice.add_argument('--version', help='Exact beta/final or CI version, without v (never silently falls back)')
    choice.add_argument('--stable', action='store_true', help='Explicit stable selection; refuses when no compatible stable is published')
    choice.add_argument('--local-build', type=Path, help='Explicit developer source checkout to compile with existing pinned tools')
    choice.add_argument('--local-bundle', type=Path, help='Explicit previously built developer bundle')
    parser.add_argument('--installed-bundle', type=Path,
                        help='Original verified public or developer bundle for the running image; upgrade verifies its actual flash independently of editable tags')
    parser.add_argument('--local-variant', choices=('normal','inhibited','si5351-engineering'), help='Explicit developer firmware engine; inhibited never drives RF; si5351-engineering enables unqualified Si5351 output')
    parser.add_argument('--build-dir', type=Path, help='New developer build directory; never reused')
    parser.add_argument('--source-revision', help='Require this exact full local source HEAD')
    parser.add_argument('--allow-dirty', action='store_true', help='Explicitly accept a labelled dirty developer build')
    parser.add_argument('--device', help='Physical USB serial; required for unattended operations')
    parser.add_argument('--board', choices=('pico2_w',), help='Confirm the actual BOOTSEL board is Pico 2 W')
    parser.add_argument('--yes', action='store_true', help='Confirm the explicit install, upgrade, recovery or destructive erase operation')
    parser.add_argument('--software-bootsel', action='store_true',
                        help='Erase only: use guarded idle software maintenance instead of manual BOOTSEL')
    parser.add_argument('--initialize-history-storage', action='store_true',
                        help='Upgrade from a verified legacy image and initialize only the new 8 KiB History region')
    parser.add_argument('--replace-unidentified-application', action='store_true',
                        help='Initial installation only: explicitly replace unknown application bytes, requiring erased saved state')
    parser.add_argument('--picotool', help='Existing executable; an explicit path never triggers a fallback download')
    parser.add_argument('--sudo-picotool', action='store_true',
                        help='Allow a Linux terminal USB-access check to use sudo for picotool only; installer stays unprivileged')
    parser.add_argument('--download-picotool', action='store_true', help='Allow an official verified picotool download when needed (standalone only)')
    parser.add_argument('--tool-cleanup', choices=('ask', 'keep', 'remove'), default='ask',
                        help='Cleanup of installer-managed picotool; backups and unresolved recovery are always retained')
    parser.add_argument('--output', type=Path, help='New private snapshot or verified offline bundle directory')
    parser.add_argument('--bundle', type=Path, help='Previously verified public bundle directory (offline planning/install)')
    parser.add_argument('--require-control-sha256', help='Require the verified image to embed this canonical settings schema SHA-256')
    parser.add_argument('--state-dir', type=Path, default=Path.home() / '.local/state/wsprrypico-usb')
    parser.add_argument('--from-transaction', type=Path, help='Direct BOOTSEL upgrade using a flash-verified failed upgrade and its retained settings')
    parser.add_argument('--source-checkout', type=Path, help='Local Git ancestry proof for a direct BOOTSEL upgrade')
    parser.add_argument('--transaction', type=Path, help='Exact private transaction.json for explicit same-board recovery')
    parser.add_argument('--json-only', action='store_true', help='Emit JSON and disable terminal prompts and guidance (redirected stdout also retains JSON)')
    parser.add_argument('--finish-verification', action='store_true', help='Release a verified Recover and Update hold on the same boot')
    args = parser.parse_args(argv)
    args.recover_update = args.operation == 'recover-update'
    args.terminal_ui = human and not args.json_only and sys.stdout.isatty() and sys.stderr.isatty()
    os.umask(0o077)
    managed_tool, recovery_pending, candidate = None, False, None
    try:
        require(not args.finish_verification or args.operation == 'recover', 'Use recover to finish verification')
        if args.recover_update:
            require(args.transaction and args.device and not args.from_transaction and not args.installed_bundle and
                    not args.initialize_history_storage and (args.bundle or args.local_bundle),
                    'Recover and Update requires a checked --bundle or --local-bundle, --device and --transaction')
            args.operation, args.from_transaction = 'upgrade', args.transaction.expanduser().absolute()
        require(not args.software_bootsel or args.operation == 'erase',
                '--software-bootsel is only supported for erase')
        if args.terminal_ui:
            terminal_section('WsprryPico USB installer')
            terminal_paragraph({'install': 'Install firmware', 'upgrade': 'Upgrade firmware',
                                'recover': 'Recover a saved transaction', 'erase': 'Erase firmware and all saved data',
                                'discover': 'Find connected Picos', 'plan': 'Check firmware',
                                'snapshot': 'Read saved settings'}[args.operation])
            if args.version:
                terminal_paragraph('Requested version: ' + args.version)
        require(platform.system() in ('Darwin', 'Linux') and 'microsoft' not in platform.release().lower(),
                'USB flashing supports native macOS and Linux; Windows, Git Bash and WSL are unsupported')
        args.sudo_prompt = (human and not args.json_only and sys.stderr.isatty() and
                            platform.system() == 'Linux' and os.geteuid() != 0)
        require(not args.sudo_picotool or (args.sudo_prompt and args.operation in ('install', 'upgrade', 'recover', 'erase')),
                '--sudo-picotool requires standalone install, upgrade, recover or erase in a Linux terminal as an ordinary user')
        require(not (args.download_picotool or args.tool_cleanup != 'ask') or
                human and args.operation in ('install', 'upgrade', 'erase', 'recover'),
                'Picotool download/cleanup options are for standalone install, upgrade, erase or recover')
        require(not (args.picotool is not None and args.download_picotool),
                'Choose an existing --picotool or allow --download-picotool; an explicit tool is never replaced')
        require(args.local_variant is None or args.local_build is not None, '--local-variant applies only to --local-build; retained bundles select their own verified engine')
        require(not args.bundle or not (args.version or args.stable or args.local_build or args.local_bundle),
                '--bundle cannot be combined with another image selector')
        require(not args.initialize_history_storage or args.operation == 'upgrade',
                '--initialize-history-storage applies only to a verified legacy upgrade')
        require(not args.replace_unidentified_application or args.operation == 'install',
                'Replacing unidentified application bytes is an explicit initial-install operation only')
        require(args.installed_bundle is None or args.operation == 'upgrade',
                '--installed-bundle is only supported for upgrade')
        require(args.require_control_sha256 is None or
                (args.operation in ('plan', 'upgrade') and re.fullmatch(HEX64, args.require_control_sha256)),
                'A settings schema SHA-256 is supported only for firmware plan or upgrade')
        if args.from_transaction or args.source_checkout:
            require(args.operation == 'upgrade' and args.device and not (args.from_transaction and args.installed_bundle),
                    'Select an explicit upgrade device and one BOOTSEL baseline')
        if os.environ.get('WSPRRY_PICO_SERIAL_ACCESS_RETRIED') == '1':
            serial = os.environ.get('WSPRRY_PICO_SERIAL_ACCESS_SERIAL')
            parent = os.environ.get('WSPRRY_PICO_SERIAL_ACCESS_PARENT')
            require(serial and parent and args.device == serial,
                    'Serial access continuation lost its selected device binding')
            selected(serial, parent=parent)
        if args.operation in ('install', 'upgrade'):
            require(args.yes, 'Programming requires an explicit operation and --yes')
            require(args.board == 'pico2_w', 'Explicit --board pico2_w confirmation is required for BOOTSEL hardware')
            if not args.device:
                require(human and not args.json_only, 'Programming requires explicit --device SERIAL for unattended use')
                device = (select_interactive_device(args.operation, direct=True) if args.installed_bundle else
                          select_interactive_device(args.operation))
            else:
                device = selected(args.device)
                require_operation_mode(args.operation, device, bool(args.from_transaction or args.installed_bundle))
            args.device, args.selected_parent, args.selected_mode = device['serial'], device['parent'], device['mode']
            terminal_progress(args, f"Pico {args.device} / USB port {device['parent']}")
            if human:
                if args.terminal_ui:
                    terminal_section('Check USB programming tools')
                managed_tool = prepare_standalone_picotool(args)
        if args.operation == 'discover':
            result = {'devices': discover()}
        elif args.operation == 'erase':
            require(not (args.version or args.stable or args.local_build or args.local_bundle or args.bundle or
                         args.output or args.transaction or args.build_dir or args.source_revision or args.allow_dirty or
                         args.branch != 'devel'), 'Erase does not accept firmware image selectors, output or transaction options')
            require(args.yes and args.board == 'pico2_w',
                    'Erase requires --board pico2_w --yes')
            if not args.device:
                require(human and not args.json_only, 'Erase requires explicit --device SERIAL for unattended use')
                device = (select_interactive_device(args.operation, direct=True) if args.installed_bundle else
                          select_interactive_device(args.operation))
                args.device, args.selected_parent, args.selected_mode = device['serial'], device['parent'], device['mode']
            if human:
                managed_tool = prepare_standalone_picotool(args)
            args.picotool = args.picotool or 'picotool'
            recovery_pending = True
            result = erase_transaction(args)
            if args.terminal_ui and result.get('stage') == 'awaiting_bootsel':
                result = wait_for_erase_bootsel(args, result)
        elif args.operation == 'recover':
            require(args.device and args.yes and args.transaction and args.board == 'pico2_w',
                    'Recovery requires --device, --transaction, --board pico2_w and --yes')
            require(args.transaction.is_file(), 'Select an existing private transaction.json')
            if human:
                managed_tool = prepare_standalone_picotool(args)
            args.picotool = args.picotool or 'picotool'
            recovery_pending = True
            result = recover_transaction(args)
        elif args.operation == 'snapshot':
            require(args.device and args.output, 'snapshot requires --device and a new private --output file')
            device = selected(args.device, 'application')
            with device_lock(args.device):
                snapshot = public_snapshot(device)
                admit_snapshot(snapshot)
                require(not args.output.exists() and not args.output.is_symlink(), 'Snapshot output already exists')
                args.output.write_text(json.dumps(snapshot, indent=2) + '\n')
                args.output.chmod(0o600)
            result = {'stage': 'preflight', 'serial': args.device, 'snapshot': str(args.output),
                      'next': 'Diagnostic snapshot only. An upgrade takes a fresh snapshot and guarded maintenance itself.'}
        else:
            if args.terminal_ui:
                terminal_section('Check firmware')
                terminal_paragraph('Verify the selected image, checksums and source. This may take a moment...')
            client = Https()
            if args.local_build:
                require(not args.bundle and args.build_dir, 'Local build needs a new --build-dir and no --bundle')
                files, manifest, image = build_local(args)
            elif args.local_bundle:
                require(not args.bundle, 'Choose only one bundle source')
                files = read_bundle(args.local_bundle)
                manifest, image = verify_local(files)
            elif args.bundle:
                files = {}
                for p in args.bundle.iterdir():
                    require(p.is_file() and not p.is_symlink() and p.stat().st_size <= MAX_DOWNLOAD,
                            'Unsafe offline bundle member')
                    files[p.name] = p.read_bytes()
                manifest, image = verify_bundle(files, args.branch)
            else:
                files, manifest, image = resolve(client, args.branch, args.version, args.stable)
            if args.require_control_sha256 is not None:
                admit_control_schema(image, args.require_control_sha256)
            candidate = files
            result = {'stage': 'planned', 'branch': args.branch, 'version': manifest['firmware_version'],
                      'source': manifest['source']['revision'], 'workflow': manifest['workflow'],
                      'uf2': candidate_asset(files, manifest),
                      'source_kind': 'local-development' if 'local-build.json' in files else 'canonical-ci',
                      'preserves': 'all reserved flash bytes; public saved state after boot',
                      'requires': 'Pico 2 W, manual BOOTSEL for initial install/recovery, picotool 2.3+ within 2.x with USB support'}
            if args.require_control_sha256 is not None:
                result['control_schema_sha256'] = args.require_control_sha256
            if not (args.bundle or args.local_build or args.local_bundle or args.stable):
                result['recent_ci'] = recent_ci(client, args.branch, manifest)
            if args.operation == 'plan' and args.output:
                args.output.mkdir(mode=0o700, exist_ok=False)
                for name, data in files.items():
                    (args.output / name).write_bytes(data)
                result['bundle'] = str(args.output)
            if args.operation in ('install', 'upgrade'):
                terminal_progress(args, 'Verified firmware ' + manifest['firmware_version'] +
                                  ' / source ' + manifest['source']['revision'][:12])
                require(args.device and args.yes, 'Programming requires explicit --device, operation and --yes')
                if human and not args.json_only and args.operation == 'install':
                    terminal_section('Install firmware')
                    terminal_paragraph('The selected Pico is in BOOTSEL. Keep USB connected until programming and verification finish.\n\n'
                                       'Check existing flash before installing. Existing saved data will stop this installation.')
                    terminal_message('')
                elif args.terminal_ui:
                    terminal_section('Recover and Update' if args.recover_update else 'Upgrade firmware')
                args.picotool = args.picotool or 'picotool'
                recovery_pending = True
                result = transaction(args, files, manifest, image, client)
        recovery_pending = result.get('recovery_required', False) is not False
        emit_result(args, {**result, 'schema': 'wsprrypico-usb-result/1',
                           'installer_version': INSTALLER_VERSION, 'ok': True})
        if human and not args.json_only:
            # Formatting guidance must not replace an already emitted result.
            with contextlib.suppress(OSError, ValueError):
                bootsel_callout(args, result)
        return 0
    except TransactionFailure as error:
        recovery_pending = error.result.get('recovery_required') is not False
        cause = error
        while cause is not None and not isinstance(cause, SerialAccessDenied):
            cause = cause.__cause__
        if isinstance(cause, SerialAccessDenied) and args.terminal_ui and args.sudo_prompt and schema_bytes is None:
            recovery_pending = True  # Retain the tool until the resumed process owns it.
            raise SerialAccessRetry(args, error.result, cause, candidate) from error
        emit_result(args, {**error.result, 'schema': 'wsprrypico-usb-result/1',
                           'installer_version': INSTALLER_VERSION, 'ok': False,
                           'error': str(error), **error.details})
        if human and not args.json_only:
            with contextlib.suppress(OSError, ValueError):
                bootsel_callout(args, error.result)
        return 3 if error.result['recovery_required'] else 2
    except (Refusal, OSError, KeyError, TypeError, subprocess.SubprocessError, ValueError) as error:
        # Hardware-changing failures carry a TransactionFailure and their
        # durable recovery flag. A preflight refusal has no new recovery work;
        # tool cleanup still checks every retained transaction independently.
        recovery_pending = args.recover_update or args.finish_verification
        if not recovery_pending and isinstance(error, SerialAccessDenied) and args.terminal_ui and args.sudo_prompt and schema_bytes is None:
            recovery_pending = True
            pending = ({'recovery_required': True, 'transaction': str(args.transaction), 'serial': args.device}
                       if args.operation == 'recover' or args.recover_update else {'recovery_required': False})
            raise SerialAccessRetry(args, pending, error, candidate) from error
        emit_result(args, {'schema': 'wsprrypico-usb-result/1', 'installer_version': INSTALLER_VERSION,
                           'ok': False, 'error': str(error), 'recovery_required': recovery_pending,
                           **getattr(error, 'details', {})})
        return 2
    except KeyboardInterrupt:
        emit_result(args, {'schema': 'wsprrypico-usb-result/1', 'ok': False,
                           'installer_version': INSTALLER_VERSION, 'recovery_required': recovery_pending,
                           'error': 'Cancelled; inspect the private transaction before retrying. BOOTSEL recovery may be required.'
                           if recovery_pending else 'Cancelled before firmware work; no firmware was written.'})
        return 130
    finally:
        if managed_tool is not None:
            try:
                managed_tool.cleanup(args, recovery_pending)
            except (OSError, Refusal, ValueError, KeyError, TypeError, KeyboardInterrupt):
                terminal_message('Tool cleanup is unconfirmed; inspect the private tool cache. '
                                 'Firmware backups and recovery records were not removed.')
            finally:
                with contextlib.suppress(OSError):
                    managed_tool.close()


def continue_with_serial_access(retry, argv):
    """Repair dialout access to serial or the owned USB lock directory."""
    require(os.environ.get('WSPRRY_PICO_SERIAL_ACCESS_RETRIED') != '1',
            'Serial access still failed after refreshing group membership; automatic repair was not repeated.')
    args, result = retry.options, retry.result
    binding = retry.denied.device or result
    parent = binding.get('parent') or getattr(args, 'selected_parent', None)
    require(args.device and parent, 'Serial access continuation lost its selected USB port')
    group = grp.getgrnam('dialout')
    port = os.stat(retry.denied.port)
    owned_lock = (retry.denied.port == '/run/lock/wsprrypico' and stat.S_ISDIR(port.st_mode) and
                  port.st_uid == 0 and stat.S_IMODE(port.st_mode) == 0o3770)
    require((stat.S_ISCHR(port.st_mode) or owned_lock) and port.st_gid == group.gr_gid,
            'The USB access path is not a dialout-owned serial device or the protected Pico lock directory; '
            'automatic group repair is unavailable.')
    require(os.getuid() == os.geteuid() and os.getuid() != 0,
            'Automatic serial access setup requires an ordinary login account.')
    require(group.gr_gid not in {*os.getgroups(), os.getgid(), os.getegid()},
            'This process already has dialout access; inspect the serial device permissions.')
    user = pwd.getpwuid(os.getuid()).pw_name
    sg = shutil.which('sg')
    require(sg, 'The sg command is unavailable; refresh group membership with a new login.')
    if user not in group.gr_mem and pwd.getpwuid(os.getuid()).pw_gid != group.gr_gid:
        sudo = shutil.which('sudo')
        usermod = shutil.which('usermod', path='/usr/sbin:/sbin:/usr/bin:/bin')
        require(sudo and usermod, 'Sudo or usermod is unavailable; automatic group repair is unavailable.')
        terminal_paragraph('Serial access requires dialout membership. Sudo may ask for your login password '
                           'to add your account; the installer does not read or save it.')
        authorized = subprocess.run([sudo, '-v'], stdin=subprocess.DEVNULL, timeout=120)
        require(authorized.returncode == 0, 'Sudo authorization failed; group membership was not changed.')
        changed = subprocess.run([sudo, '-n', '--', usermod, '-aG', 'dialout', '--', user], timeout=30)
        require(changed.returncode == 0, 'Unable to add your account to dialout.')
        terminal_paragraph('Group membership in dialout was necessary to continue; your user has been added '
                           'to that group.')
    else:
        terminal_paragraph('Your user already belongs to dialout. Refreshing group access for this installer.')
    if result.get('recovery_required'):
        arguments = ['recover', '--transaction', str(Path(result['transaction']).absolute()),
                     '--device', result['serial'], '--board', 'pico2_w', '--yes',
                     '--picotool=' + str(args.picotool), '--state-dir', str(args.state_dir.absolute()),
                     '--tool-cleanup', getattr(args, 'tool_cleanup', 'ask')]
        if args.sudo_picotool:
            arguments.append('--sudo-picotool')
    elif retry.bundle_directory is not None:
        # Preflight may already have built/resolved and cached the candidate.
        # Reuse those verified bytes rather than rebuilding or selecting a new head.
        directory = retry.bundle_directory
        selector = '--local-bundle' if (directory / 'local-build.json').is_file() else '--bundle'
        arguments = [args.operation, selector, str(directory), '--branch', result.get('branch', args.branch),
                     '--device', args.device, '--board', 'pico2_w', '--yes',
                     '--picotool=' + str(args.picotool), '--state-dir', str(args.state_dir.absolute()),
                     '--tool-cleanup', args.tool_cleanup]
        for option, value in (('--from-transaction', getattr(args, 'from_transaction', None)),
                              ('--source-checkout', getattr(args, 'source_checkout', None)),
                              ('--installed-bundle', args.installed_bundle),
                              ('--require-control-sha256', args.require_control_sha256)):
            if value is not None:
                arguments += [option, str(value)]
        if args.sudo_picotool:
            arguments.append('--sudo-picotool')
        if getattr(args, 'initialize_history_storage', False):
            arguments.append('--initialize-history-storage')
        if args.replace_unidentified_application:
            arguments.append('--replace-unidentified-application')
    else:
        require(not result.get('transaction'), 'The original candidate bundle is unavailable; inspect the retained transaction.')
        arguments = list(sys.argv[1:] if argv is None else argv)
        if args.device and '--device' not in arguments and not any(a.startswith('--device=') for a in arguments):
            arguments += ['--device', args.device]
    environment = dict(os.environ, WSPRRY_PICO_SERIAL_ACCESS_RETRIED='1',
                       WSPRRY_PICO_SERIAL_ACCESS_SERIAL=args.device,
                       WSPRRY_PICO_SERIAL_ACCESS_PARENT=parent)
    launch = 'exec ' + shlex.join([sys.executable, str(Path(__file__).resolve()), *arguments])
    try:
        return subprocess.run([sg, 'dialout', '-c', launch], env=environment).returncode
    except KeyboardInterrupt:
        # The child may have progressed beyond the parent's preflight state.
        retry.result['recovery_required'] = True
        raise


def main(argv=None, schema_bytes=None, *, human=False):
    try:
        return _main(argv, schema_bytes, human=human)
    except SerialAccessRetry as retry:
        try:
            # A lock refusal can occur after compilation but before a durable
            # transaction exists. Keep those exact candidate bytes for the child.
            with contextlib.ExitStack() as lifetime:
                if retry.candidate is not None and not retry.result.get('recovery_required'):
                    directory = Path(lifetime.enter_context(tempfile.TemporaryDirectory(prefix='wsprrypico-access-bundle-')))
                    for name, data in retry.candidate.items():
                        require(name == Path(name).name, 'Unsafe serial-access candidate bundle member')
                        save_bytes(directory / name, data)
                    retry.bundle_directory = directory
                return continue_with_serial_access(retry, argv)
        except (OSError, KeyError, Refusal, subprocess.SubprocessError, KeyboardInterrupt) as error:
            cancelled = isinstance(error, KeyboardInterrupt)
            result = {**retry.result, 'schema': 'wsprrypico-usb-result/1',
                      'installer_version': INSTALLER_VERSION, 'ok': False,
                      'error': ('Cancelled; inspect retained installer transactions before retrying. '
                                'The resumed installer may have progressed beyond the original failure.') if cancelled else
                               str(retry.denied) + '\n\nAutomatic serial access setup failed: ' + str(error)}
            emit_result(retry.options, result)
            with contextlib.suppress(OSError, ValueError):
                bootsel_callout(retry.options, result)
            if cancelled:
                return 130
            return 3 if result['recovery_required'] else 2


if __name__ == '__main__':
    sys.exit(main(human=True))
