#!/usr/bin/env python3
"""Publishes what build-nx.sh made as a release of Firefox Ounce on GitHub.

    python scripts/release.py              # makes gx/dist-release, then publishes v<version>
    python scripts/release.py --dry-run    # makes gx/dist-release only
    python scripts/release.py --local DIR  # lays a release out in DIR as GitHub does, to
                                           # serve to a launcher built with UPDATE_RELEASES

A release has the program, Firefox's image and manifest.txt (what the
launcher reads: gx/launcher/update.c):

    firefox-ounce.nro        the program (SWITCH2=1 build-nx.sh, gx/dist-nx2)
    firefox-full.ext4        Firefox's image (firefox/build-firefox.sh)

The Switch 2 only. --zip adds a zip of the SD card's folder. The version is
gx/version.h's. Publishing needs gh, logged in to GitHub.
"""
import argparse
import hashlib
import os
import re
import shutil
import subprocess
import sys
import zipfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
REPO = 'shodowlo/firefox-ounce'
OUT = os.path.join(ROOT, 'gx', 'dist-release')
APP = os.path.join(ROOT, 'gx', 'dist-nx2', 'switch', 'firefox-ounce')
PROGRAM = 'firefox-ounce.nro'
IMAGE = 'firefox-full.ext4'
# The release's files: its name there, and where it is made.
FILES = [
    (PROGRAM, os.path.join(APP, PROGRAM)),
    (IMAGE, os.path.join(ROOT, 'firefox', IMAGE)),
]


def version():
    if os.environ.get('GX_VERSION'):   # as build-nx.sh takes it, for a test
        return os.environ['GX_VERSION']
    text = open(os.path.join(ROOT, 'gx', 'version.h')).read()
    return re.search(r'#define GX_VERSION "([^"]+)"', text).group(1)


def sha256(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        for block in iter(lambda: f.read(1 << 20), b''):
            h.update(block)
    return h.hexdigest()


def main():
    p = argparse.ArgumentParser()
    p.add_argument('--dry-run', action='store_true')
    p.add_argument('--local')
    p.add_argument('--notes', default='', help='what is new, for the release page')
    p.add_argument('--notes-file', help='the same, from a file (Markdown)')
    p.add_argument('--zip', action='store_true')
    a = p.parse_args()
    if a.notes_file:   # read now: it may be in OUT, which is made again below
        a.notes = open(a.notes_file, encoding='utf-8').read()

    v = version()
    tag = 'v' + v
    for name, src in FILES:
        if not os.path.exists(src):
            sys.exit('%s is missing: run SWITCH2=1 build-nx.sh (and firefox/build-firefox.sh) first' % src)

    shutil.rmtree(OUT, ignore_errors=True)
    os.makedirs(OUT)
    lines = ['version=' + v, 'tag=' + tag]
    hashes = {}
    for name, src in FILES:
        print('hashing', name)
        hashes[name] = sha256(src)
        lines.append('file=%s %d %s' % (name, os.path.getsize(src), hashes[name]))
    manifest = os.path.join(OUT, 'manifest.txt')
    open(manifest, 'w', newline='\n').write('\n'.join(lines) + '\n')
    print(open(manifest).read())

    if a.local:
        # As GitHub has it: releases/latest/download/<name> is the newest
        # release's, releases/download/<tag>/<name> any release's.
        latest = os.path.join(a.local, 'latest', 'download')
        tagged = os.path.join(a.local, 'download', tag)
        os.makedirs(latest, exist_ok=True)
        os.makedirs(tagged, exist_ok=True)
        shutil.copy(manifest, latest)
        shutil.copy(manifest, tagged)
        for name, src in FILES:
            shutil.copy(src, os.path.join(tagged, name))
        print('laid out in', a.local)
        return

    # Copies under their names in the release (gh names an asset after its
    # file).
    assets = [manifest]
    for name, src in FILES:
        dst = os.path.join(OUT, name)
        shutil.copy(src, dst)
        assets.append(dst)
    if a.zip:
        z = os.path.join(OUT, 'firefox-ounce-%s.zip' % v)
        print('zipping', z)
        with zipfile.ZipFile(z, 'w', zipfile.ZIP_STORED) as f:
            f.write(os.path.join(OUT, PROGRAM), 'switch/firefox-ounce/' + PROGRAM)
            f.write(os.path.join(OUT, IMAGE), 'switch/firefox-ounce/' + IMAGE)
        assets.append(z)
    if a.dry_run:
        print('dry run: nothing published (it would go to %s)' % REPO)
        return

    if subprocess.run(['gh', 'release', 'view', tag, '-R', REPO], capture_output=True).returncode == 0:
        sys.exit('%s exists already on %s: change GX_VERSION in gx/version.h' % (tag, REPO))
    notes = a.notes or (
        'Copy firefox-ounce.nro and firefox-full.ext4 to /switch/firefox-ounce/ '
        'on the SD card, then start hbmenu from Mario Kart World (games tested: '
        'https://github.com/shodowlo/firefox-ounce/discussions/1).\n\n'
        'Already installed: the launcher offers the update itself.')
    # Through a file: a long text of several lines on the command line is
    # lost on the way to gh on Windows.
    notes_path = os.path.join(OUT, 'notes.md')
    open(notes_path, 'w', encoding='utf-8', newline='\n').write(notes)
    subprocess.run(['gh', 'release', 'create', tag, '-R', REPO, '--title', 'Firefox Ounce ' + v,
                    '--notes-file', notes_path] + assets, check=True)


if __name__ == '__main__':
    main()
