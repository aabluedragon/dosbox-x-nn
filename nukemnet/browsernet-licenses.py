#!/usr/bin/env python3
"""Writes the license notices of the browser transport library's Rust crates.

    python3 nukemnet/browsernet-licenses.py

Run it after changing src/browsernet/Cargo.lock and commit nukemnet/linux/licenses/browsernet.txt: every package
carries that file. Its first line holds the checksum of the Cargo.lock it was written for; `check()` compares it, and
the packaging scripts stop when they differ.
"""
import hashlib
import json
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
CRATE = 'src/browsernet'
NOTICES = Path(__file__).parent / 'linux/licenses/browsernet.txt'


def first_line(lock):
    return 'Rust crates of the browser transport library; Cargo.lock ' + hashlib.sha256(lock.read_bytes().replace(b'\r\n', b'\n')).hexdigest()


def check(notices, lock):
    if notices.read_text(encoding='utf-8').splitlines()[0] != first_line(lock):
        sys.exit(f'{notices} is older than {lock}: run nukemnet/browsernet-licenses.py')


def main():
    metadata = json.loads(subprocess.check_output(['cargo', 'metadata', '--locked', '--format-version', '1',
                                                   '--manifest-path', str(ROOT / CRATE / 'Cargo.toml')]))
    crates, texts = [], {}
    for package in sorted(metadata['packages'], key=lambda p: (p['name'], p['version'])):
        if not package['source']:
            continue  # DOSBox-X-NN's own code: COPYING
        name = f"{package['name']} {package['version']}"
        crates.append(f"{name}: {package['license']}, {package['repository'] or 'https://crates.io/crates/' + package['name']}")
        folder = Path(package['manifest_path']).parent
        files = [path for path in sorted(folder.rglob('*')) if path.is_file()
                 and path.name.upper().startswith(('LICENSE', 'LICENCE', 'COPYING', 'COPYRIGHT', 'NOTICE', 'UNLICENSE'))
                 and path.suffix.lower() not in ('.rs', '.html', '.json')]
        for path in files:
            text = '\n'.join(line.rstrip() for line in path.read_text(encoding='utf-8', errors='replace').strip().splitlines())
            texts.setdefault(text, []).append(name)
    parts = [first_line(ROOT / CRATE / 'Cargo.lock'), '', *crates]
    for text, names in texts.items():
        parts += ['', '=' * 100, ', '.join(dict.fromkeys(names)), '=' * 100, '', text]
    NOTICES.write_text('\n'.join(parts) + '\n', encoding='utf-8')
    print(f'{NOTICES}: {len(crates)} crates, {len(texts)} texts, {NOTICES.stat().st_size} bytes')


if __name__ == '__main__':
    main()
