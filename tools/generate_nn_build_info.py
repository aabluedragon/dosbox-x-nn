#!/usr/bin/env python3
"""Stamp the current build, without modifying release metadata or tracked files."""
import argparse
from datetime import datetime, timezone
import os
from pathlib import Path
import subprocess
import tempfile


def build_info(root, epoch=None):
    revision = 'nogit'
    if (root / '.git').exists():
        def git(*args):
            return subprocess.check_output(
                ['git', '-C', str(root), *args], stderr=subprocess.DEVNULL,
                text=True).strip()
        try:
            revision = 'g' + git('rev-parse', '--short=9', 'HEAD')
            if git('status', '--porcelain', '--untracked-files=normal'):
                revision += '-dirty'
        except (OSError, subprocess.CalledProcessError):
            revision = 'nogit'
    when = (datetime.fromtimestamp(int(epoch), timezone.utc) if epoch is not None
            else datetime.now(timezone.utc))
    return when.strftime('%Y%m%d-%H%M%SZ') + '-' + revision, revision


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--source-root', type=Path,
                        default=Path(__file__).resolve().parents[1])
    args = parser.parse_args()
    version, revision = build_info(args.source_root, os.environ.get('SOURCE_DATE_EPOCH'))
    content = ('/* Generated at build time; do not commit. */\n'
               '#define NN_BUILD_ID "' + version + '"\n'
               '#define NN_BUILD_REVISION "' + revision + '"\n')
    args.output.parent.mkdir(parents=True, exist_ok=True)
    if args.output.exists() and args.output.read_text() == content:
        return
    # Separate MSVC configurations and out-of-tree builds get separate outputs.
    with tempfile.NamedTemporaryFile(mode='w', dir=args.output.parent,
                                     delete=False) as output:
        output.write(content)
        temporary = output.name
    os.replace(temporary, args.output)


if __name__ == '__main__':
    main()
