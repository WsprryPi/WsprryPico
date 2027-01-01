"""Freshness failures prevent shipping stale generated browser scripts."""
import pathlib
import runpy
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

ROOT = pathlib.Path(__file__).resolve().parents[1]


class OperatorAssets(unittest.TestCase):
    def setUp(self):
        self.scratch = tempfile.TemporaryDirectory(prefix='operator-assets-')
        self.addCleanup(self.scratch.cleanup)
        self.root = pathlib.Path(self.scratch.name)
        (self.root / 'scripts').mkdir()
        shutil.copy2(ROOT / 'scripts/build_operator_assets.mjs', self.root / 'scripts/build_operator_assets.mjs')
        for directory in ('web', 'bootstrap_web'):
            target = self.root / 'src/network' / directory
            target.mkdir(parents=True)
            for source in (ROOT / 'src/network' / directory).iterdir():
                if source.is_file():
                    shutil.copy2(source, target / source.name)

    def generate(self, version=None, documentation=None):
        return subprocess.run(
            [sys.executable, str(ROOT / 'scripts/generate_web_assets.py'),
             str(self.root), str(self.root / 'assets.cpp')] + ([] if version is None else [version]) + ([] if documentation is None else [documentation]),
            text=True, capture_output=True, check=False)

    def test_shared_icon_identity_and_binary_embedding(self):
        import hashlib
        import re
        import struct
        icon = (self.root / 'src/network/web/favicon.ico').read_bytes()
        # Unmodified WsprryPi-Docs asset, provenance retained in THIRD_PARTY_NOTICES.
        self.assertEqual(hashlib.sha256(icon).hexdigest(),
                         '1b783462a82fc344b01efbc79f168f1075986d8d5b88d0d28540ad1cc8acb3cc')
        reserved, kind, count = struct.unpack_from('<HHH', icon)
        self.assertEqual((reserved, kind), (0, 1))
        self.assertGreater(count, 0)
        for entry in range(count):
            size, offset = struct.unpack_from('<II', icon, 6 + entry * 16 + 8)
            self.assertGreater(size, 0)
            self.assertGreaterEqual(offset, 6 + count * 16)
            self.assertLessEqual(offset + size, len(icon))
        result = self.generate()
        self.assertEqual(result.returncode, 0, result.stderr)
        generated = (self.root / 'assets.cpp').read_text()
        binary = generated.split('constexpr char favicon_bytes[] = "', 1)[1].split('";', 1)[0]
        self.assertEqual(bytes(int(value, 16) for value in re.findall(r'\\x([0-9a-f]{2})', binary)), icon)
        self.assertEqual(generated.count('constexpr char favicon_bytes[]'), 1)
        self.assertIn('img-src \'self\' data:', generated)

    def test_invalid_icon_refused(self):
        (self.root / 'src/network/web/favicon.ico').write_bytes(b'<html>fallback</html>')
        self.assertNotEqual(self.generate().returncode, 0)

    def test_fresh_assets_embed(self):
        result = self.generate()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('radio_parts', (self.root / 'assets.cpp').read_text())

    def test_footer_embeds_selected_firmware_version(self):
        result = self.generate('0.2.0-beta.7')
        self.assertEqual(result.returncode, 0, result.stderr)
        generated = (self.root / 'assets.cpp').read_text()
        self.assertEqual(generated.count('id="firmware-version">v0.2.0-beta.7</span> · Commit unknown'), 2)
        self.assertNotIn('Browser API v1', generated)
        self.assertNotIn('@WSPRRY_PICO_BUILD_SOURCE@', generated)
        self.assertNotIn('@WSPRRY_PICO_FIRMWARE_VERSION@', generated)

    def test_footer_tag_and_revision(self):
        # A worktree may have a .git file. Simulate local ref changes without
        # creating or modifying a repository.
        (self.root / '.git').touch()
        output = self.root / 'assets.cpp'
        script = ROOT / 'scripts/generate_web_assets.py'
        for distance, dirty, expected in [
            (0, 0, 'Tag v1.0.0-rc.4 · Commit abcdef123456'),
            (3, 1, 'Base tag v1.0.0-rc.4 · Commit abcdef123456-dirty'),
            (None, 0, 'Commit abcdef123456'),
        ]:
            replies = [
                subprocess.CompletedProcess([], 0, 'abcdef123456\n'),
                subprocess.CompletedProcess([], dirty),
                subprocess.CompletedProcess([], int(distance is None), f'v1.0.0-rc.4-{distance}-gabcdef1'),
            ]
            with mock.patch.object(sys, 'argv', [str(script), str(self.root), str(output)]), \
                    mock.patch.object(subprocess, 'run', side_effect=replies):
                runpy.run_path(str(script))
            self.assertEqual(output.read_text().count('0.0.0-devel</span> · ' + expected + '</footer>'), 2)

    def test_firmware_version_is_html_escaped(self):
        result = self.generate('<script>alert("version")</script>')
        self.assertEqual(result.returncode, 0, result.stderr)
        generated = (self.root / 'assets.cpp').read_text()
        self.assertIn('&lt;script&gt;alert(&quot;version&quot;)&lt;/script&gt;', generated)

    def test_main_manual_is_explicit_and_unsupported_versions_fail(self):
        result = self.generate('0.1.0-ci.123.1', 'main')
        self.assertEqual(result.returncode, 0, result.stderr)
        generated = (self.root / 'assets.cpp').read_text()
        self.assertIn('https://wsprrypico.readthedocs.io/en/main/configure.html#station-identity', generated)
        self.assertNotIn('https://wsprrypico.readthedocs.io/en/devel/', generated)
        result = self.generate('0.1.0-ci.123.1', '../unknown')
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('Operator manual version must be main or devel', result.stderr)

    def test_large_html_streams_all_literals(self):
        document = self.root / 'src/network/web/index.html'
        document.write_text(document.read_text().replace('<main ', '<!--' + '界' * 25000 + '--><main ', 1))
        result = self.generate()
        self.assertEqual(result.returncode, 0, result.stderr)
        generated = (self.root / 'assets.cpp').read_text()
        self.assertIn('html_0, html_1', generated)
        self.assertIn('radio_html_0, radio_html_1', generated)
        self.assertNotIn('WebAsset{radio_html,', generated)
        self.assertNotIn('WebAsset{html,', generated)
        self.assertNotIn('</html_', generated)
        self.assertIn('</html>', generated)

    def test_source_edit_requires_regeneration(self):
        source = self.root / 'src/network/web/app.js'
        source.write_text(source.read_text() + '\n// changed source\n')
        result = self.generate()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('Stale operator assets', result.stderr)

    def test_recipe_change_requires_regeneration(self):
        recipe = self.root / 'scripts/build_operator_assets.mjs'
        recipe.write_text(recipe.read_text() + '\n// changed recipe\n')
        result = self.generate()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('Invalid operator asset manifest', result.stderr)

    def test_modified_output_is_rejected(self):
        output = self.root / 'src/network/web/app.min.js'
        output.write_text(output.read_text() + '\n')
        result = self.generate()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('Stale operator assets', result.stderr)


if __name__ == '__main__':
    unittest.main()
