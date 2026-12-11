#!/usr/bin/env python3
import importlib.util
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('build_info', ROOT / 'tools/generate_nn_build_info.py')
module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(module)


class BuildIdentityTests(unittest.TestCase):
    def test_revision_and_uncommitted_sources(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            def git(*args):
                return subprocess.check_output(['git', '-C', directory, *args], stderr=subprocess.DEVNULL, text=True).strip()
            git('init')
            git('config', 'user.name', 'Build Test')
            git('config', 'user.email', 'build@example.invalid')
            (root / 'source').write_text('first')
            git('add', '.')
            git('commit', '-m', 'first')
            first = git('rev-parse', '--short=9', 'HEAD')
            self.assertEqual(module.build_info(root, 0), ('19700101-000000Z-g'+first, 'g'+first))
            (root / 'source').write_text('modified')
            self.assertTrue(module.build_info(root, 0)[0].endswith('-dirty'))
            git('add', '.')
            self.assertTrue(module.build_info(root, 0)[0].endswith('-dirty'))
            git('commit', '-m', 'second')
            self.assertNotEqual(module.build_info(root, 0)[1], 'g'+first)
            self.assertFalse(module.build_info(root, 0)[1].endswith('-dirty'))
            (root / 'new-source').write_text('untracked')
            self.assertTrue(module.build_info(root, 0)[1].endswith('-dirty'))

    def test_source_archive_has_no_invented_revision(self):
        with tempfile.TemporaryDirectory() as directory:
            self.assertEqual(module.build_info(Path(directory), 0), ('19700101-000000Z-nogit', 'nogit'))

    def test_reproducible_header_and_separate_build_directories(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            env = dict(os.environ, SOURCE_DATE_EPOCH='0')
            outputs = [root / name / 'nn_build_info.h' for name in ['native', 'wasm']]
            for output in outputs:
                command = ['python3', str(ROOT / 'tools/generate_nn_build_info.py'), '--source-root', directory, '--output', str(output)]
                subprocess.run(command, env=env, check=True)
                before = output.stat().st_mtime_ns
                subprocess.run(command, env=env, check=True)
                self.assertEqual(before, output.stat().st_mtime_ns)
            self.assertEqual(outputs[0].read_bytes(), outputs[1].read_bytes())
            self.assertIn('19700101-000000Z-nogit', outputs[0].read_text())


if __name__ == '__main__':
    unittest.main()
