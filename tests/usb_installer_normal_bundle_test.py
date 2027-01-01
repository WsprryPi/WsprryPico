# SPDX-License-Identifier: MIT
"""Offline integration test. Requires the pinned firmware tools and a fresh output path."""
import json
from pathlib import Path
import subprocess
import sys
from types import SimpleNamespace

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'scripts'))
import usb_installer as installer


def plan(*args):
    result = subprocess.run([sys.executable, '-B', str(ROOT / 'scripts/usb_installer.py'),
                             'plan', '--json-only', *args], check=True, stdout=subprocess.PIPE)
    return json.loads(result.stdout)


def main(output):
    output.mkdir(mode=0o700)
    build = output / 'build'
    bundle = output / 'bundle'
    built = plan('--local-build', ROOT, '--local-variant', 'normal', '--allow-dirty',
                 '--build-dir', build, '--output', bundle)
    files = installer.read_bundle(bundle)
    meta = installer.decode(files['local-build.json'])
    layout = (meta['schema'], meta['usb_update_contract'], meta['application_end'], meta['variant'])
    if layout != ('wsprrypico-local-build/4', 4, '103da000', 'normal'):
        raise AssertionError(layout)
    manifest, image = installer.verify_local(files)
    asset = bundle / meta['uf2']['path']
    binary = (build / 'firmware/WsprryPico.bin').read_bytes()
    if not binary or not image.startswith(binary) or installer.preserved_start(manifest) != installer.SIGNAL_START:
        raise AssertionError('UF2 does not match the normal linked binary and Signal boundary')
    installer.verify_linked_identity(SimpleNamespace(path=str(build / '_deps/picotool/picotool')),
                                     str(asset), manifest)
    reopened = plan('--local-bundle', bundle)
    for result in (built, reopened):
        if not result['ok'] or result['stage'] != 'planned' or result['uf2'] != meta['uf2']:
            raise AssertionError('Developer plan changed the verified asset')
    print('PASS normal RF-capable v4 developer build, linked identity, UF2 and offline reload', meta['uf2']['sha256'])


if __name__ == '__main__':
    main(Path(sys.argv[1]).absolute())
