#!/usr/bin/env python3
"""A release's title and notes, for the release workflow (.github/workflows/release.yml).

    python3 scripts/cia/release_notes.py v0.2.0-alpha --title       -> SMS-3DS v0.2.0a
    python3 scripts/cia/release_notes.py v0.2.0-alpha > notes.md    -> the notes (Markdown)
    python3 scripts/cia/release_notes.py v0.2.0-alpha --no-macos     -> the notes, the macOS kit to follow

The notes: what the port is, the four downloads, how to start, and the changes since the last release:
the pull requests merged between the previous tag and this one, grouped by their labels (titles and
labels from GitHub through the gh CLI, which needs GH_TOKEN). Without an earlier tag of this
repository's, the changes count from v0.1.2-beta's commit, where this fork split from ikevik's.
"""
import json
import re
import subprocess
import sys

FORK_POINT = 'd043f73'  # v0.1.2-beta, the last release before this fork
REPO = 'SalvieMundi/sms-3ds'

# Sections in order; a PR goes in the first whose label it carries.
SECTIONS = [
    ('Bug fixes', 'PR 🪳 Bugfix'),
    ('Features', 'PR ✨ Feature or Enhancement'),
    ('Speed (exact: nothing looks different)', 'PR 🧠 Optimization (Accurate)'),
    ('Speed (lossy: each has an off switch, see docs/LOSSY.md)', 'PR 👁️ Optimization (Lossy)'),
]


def git(*args):
    return subprocess.run(['git'] + list(args), capture_output=True, text=True, check=True).stdout.strip()


def title(tag):
    """v0.2.0-alpha -> SMS-3DS v0.2.0a (beta: b; a plain version stays as it is)."""
    v = tag.lstrip('v')
    v = re.sub(r'-?alpha$', 'a', v)
    v = re.sub(r'-?beta$', 'b', v)
    return 'SMS-3DS v' + v


def previous(tag):
    try:
        return git('describe', '--tags', '--abbrev=0', tag + '^')
    except subprocess.CalledProcessError:
        return None


def merged_prs(base, tag):
    """The PR numbers merged in base..tag, oldest first (GitHub's merge commits name them)."""
    nums = []
    for s in git('log', '--merges', '--reverse', '--format=%s', '%s..%s' % (base, tag)).splitlines():
        m = re.match(r'Merge pull request #(\d+) ', s)
        if m:
            nums.append(int(m.group(1)))
    return nums


def pr_info():
    out = subprocess.run(['gh', 'pr', 'list', '--repo', REPO, '--state', 'merged', '--limit', '1000',
                          '--json', 'number,title,labels'], capture_output=True, text=True, check=True).stdout
    return {p['number']: (p['title'], [l['name'] for l in p['labels']]) for p in json.loads(out)}


def notes(tag, macos=True):
    version = tag.lstrip('v')
    prev = previous(tag)
    base = prev or FORK_POINT
    since = prev or 'v0.1.2-beta (ikevik\'s last release before this fork)'
    info = pr_info()
    groups = {name: [] for name, _ in SECTIONS}
    other = []
    for n in merged_prs(base, tag):
        t, labels = info.get(n, ('#%d' % n, []))
        line = '- %s (#%d)' % (t, n)
        for name, label in SECTIONS:
            if any(label in l for l in labels):
                groups[name].append(line)
                break
        else:
            other.append(line)
    count = sum(len(v) for v in groups.values()) + len(other)

    o = []
    o.append('Super Mario Sunshine for the New 3DS: an unofficial native port, the game\'s decompiled code '
             'running on the console. It plays your own disc image (USA, GMSE01); no game data, art or music '
             'comes with it.')
    o.append('')
    o.append('## Downloads')
    o.append('')
    o.append('| File | What it is |')
    o.append('|---|---|')
    o.append('| **Plain 3DS app** (`sms3ds.3dsx`) | The game alone, for the Homebrew Launcher. |')
    o.append('| **Windows Setup** (`SMS-3DS-Setup-%s-Windows.zip`) | The setup app: puts everything on your SD '
             'card from your disc image, including the CIA for the HOME Menu. |' % version)
    if macos:
        o.append('| **macOS Setup** (`SMS-3DS-Setup-%s-macOS.zip`) | The same, for macOS 11 or later. |' % version)
    else:  # GitHub had no Mac free for the build: added when its job is run again
        o.append('| **macOS Setup** | The same, for macOS 11 or later: coming shortly. |')
    o.append('| **Linux Setup** (`SMS-3DS-Setup-%s-Linux.zip`) | The same, for Linux. |' % version)
    o.append('')
    o.append('## Getting started')
    o.append('')
    o.append('You need a New 3DS, New 3DS XL or New 2DS XL with custom firmware (Luma3DS); the original 3DS is '
             'too slow. For sound, the DSP firmware dump at `SD:/3ds/dspfirm.cdc` (run DSP1 once if you never '
             'have).')
    o.append('')
    o.append('- **With the setup app** (recommended): unzip your system\'s Setup download and open its launcher '
             '(`SMS-3DS Setup.bat`, `SMS-3DS Setup.command` or `SMS-3DS Setup.sh`; Python 3.8 or newer is '
             'needed, on Linux with `python3-tk`). Choose your disc image and your SD card (in a card reader, '
             'or the 3DS over Wi-Fi with an FTP app); it copies what is missing and makes the texture pack '
             'and maps in seconds. On macOS, the first time: right-click the launcher, Open, then Open.')
    o.append('- **Plain 3DS app**: copy `sms3ds.3dsx` to `SD:/3ds/sms3ds/` and your disc image to '
             '`SD:/sms/GMSE01.iso`, then start it from the Homebrew Launcher. At its first start the game '
             'makes its texture pack (about a minute) and the bottom screen\'s maps (about 5 minutes), once.')
    o.append('')
    o.append('Settings are on the file select screen\'s bottom screen. Please don\'t share a CIA you built: it '
             'carries art and music from your disc.')
    o.append('')
    o.append('## Changes since %s' % since)
    o.append('')
    o.append('%d pull requests merged.' % count)
    for name, _ in SECTIONS:
        if groups[name]:
            o.append('')
            o.append('### %s' % name)
            o.append('')
            o += groups[name]
    if other:
        o.append('')
        o.append('### Other')
        o.append('')
        o += other
    if prev:
        o.append('')
        o.append('Full list of commits: https://github.com/%s/compare/%s...%s' % (REPO, prev, tag))
    return '\n'.join(o) + '\n'


if __name__ == '__main__':
    tag = sys.argv[1]
    print(title(tag) if '--title' in sys.argv[2:] else notes(tag, '--no-macos' not in sys.argv[2:]),
          end='' if '--title' not in sys.argv[2:] else '\n')
