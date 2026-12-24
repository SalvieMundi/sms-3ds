#!/usr/bin/env python3
"""The CIA, texture pack and map pack makers behind the setup app (sms3ds_setup.py), which players use.

Not something players run: in the release it sits in the kit's app/ folder with the setup app. The
HOME Menu icon (the HUD's Shine Sprite), banner (the title logo) and banner sound (the title theme's
first seconds) are made from the player's GMSE01.iso, so the release carries no Nintendo art or music.

From the command line it is for development: package.sh makes the release's template CIA with
--make-template, and

    python3 build_cia.py [GMSE01.iso] [--out DIR]

makes what the setup app would (the CIA, the .3dsx with the same icon, the texture and map packs) in
a folder. Needs Python 3.8 or newer (no packages). With sms3ds-template.cia next to this script
nothing else is needed for the CIA; without it, makerom and bannertool: tools/<windows|macos|linux>/
next to this script, else on the PATH. texprep (the texture pack) and mapprep (the maps) are looked
for the same way; without them the game makes those packs itself.
"""
import argparse
import math
import os
import shutil
import struct
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import gcdisc  # noqa: E402

# The HOME Menu's titles when there is no .3dsx to take them from (its SMDH, as the Makefile made it).
TITLE = 'Super Mario Sunshine'
DESCRIPTION = 'Native 3DS port (WIP) - requires your own GMSE01 disc image'
PUBLISHER = 'ikevik'
APP = 'sms3ds'


# --- images: rows of (r, g, b, a) ---------------------------------------------------------------

def resize(rows, w, h):
    """Area-averaged resize (premultiplied alpha)."""
    sh, sw = len(rows), len(rows[0])
    pm = [[(r * a, g * a, b * a, a) for r, g, b, a in row] for row in rows]

    def spans(n_src, n_dst):
        out = []
        for i in range(n_dst):
            lo, hi = i * n_src / n_dst, (i + 1) * n_src / n_dst
            taps = []
            for s in range(int(lo), min(n_src, int(math.ceil(hi)))):
                wgt = min(hi, s + 1) - max(lo, s)
                if wgt > 0:
                    taps.append((s, wgt / (hi - lo)))
            out.append(taps)
        return out

    xs, ys = spans(sw, w), spans(sh, h)
    tmp = [[tuple(sum(row[s][c] * wt for s, wt in taps) for c in range(4)) for taps in xs] for row in pm]
    out = []
    for taps in ys:
        line = []
        for x in range(w):
            r, g, b, a = (sum(tmp[s][x][c] * wt for s, wt in taps) for c in range(4))
            if a > 0:
                line.append((round(r / a), round(g / a), round(b / a), round(a)))
            else:
                line.append((0, 0, 0, 0))
        out.append(line)
    return out


def over(dst, src, x0, y0):
    """src composited over dst at (x0, y0)."""
    for y, row in enumerate(src):
        for x, (r, g, b, a) in enumerate(row):
            if a == 0:
                continue
            dr, dg, db, da = dst[y0 + y][x0 + x]
            k = a / 255
            dst[y0 + y][x0 + x] = (round(r * k + dr * (1 - k)), round(g * k + dg * (1 - k)),
                                   round(b * k + db * (1 - k)), max(a, da))


def mix(c0, c1, t):
    return tuple(round(a + (b - a) * t) for a, b in zip(c0, c1))


def make_icon(disc):
    """48x48: the HUD's Shine Sprite on a sky glow (the HOME Menu icon has no transparency)."""
    _, shine = gcdisc.bti(gcdisc.rarc(disc.file('/data/game_6.szs'))['game_6/timg/shine_icon.bti'])
    icon = []
    for y in range(48):
        line = []
        for x in range(48):
            d = min(1.0, math.hypot(x - 23.5, y - 23.5) / 30)
            line.append(mix((255, 246, 200, 255), (40, 120, 220, 255), d ** 0.8))
        icon.append(line)
    w, h = len(shine[0]), len(shine)
    if w > 46 or h > 46:
        k = 46 / max(w, h)
        w, h = max(1, round(w * k)), max(1, round(h * k))
        shine = resize(shine, w, h)
    over(icon, shine, (48 - w) // 2, (48 - h) // 2)
    return icon


def make_banner(disc):
    """256x128: the title logo on a sky gradient."""
    _, logo = gcdisc.bti(gcdisc.rarc(disc.file('/data/option.szs'))['option/timg/title_logo.bti'])
    k = min(236 / len(logo[0]), 120 / len(logo))
    w, h = round(len(logo[0]) * k), round(len(logo) * k)
    logo = resize(logo, w, h)
    banner = [[mix((70, 150, 235, 255), (190, 230, 250, 255), y / 127)] * 256 for y in range(128)]
    banner = [list(row) for row in banner]
    over(banner, logo, (256 - w) // 2, (128 - h) // 2)
    return banner


def make_jingle(disc, seconds=2.95, fade=0.35):
    """The title theme's first seconds, faded out (a banner's sound: 2 channels, 3 s at most)."""
    data = disc.file('/AudioRes/Streams/title.afc')
    rate = struct.unpack('>H', data[8:10])[0]
    n = int(rate * seconds)
    rate, left, right = gcdisc.afc_stream(data, n)
    fin, fout = int(rate * 0.005), int(rate * fade)
    for i in range(len(left)):
        g = min(1.0, i / fin, (len(left) - i) / fout)
        left[i], right[i] = int(left[i] * g), int(right[i] * g)
    return rate, left, right


# --- tools ----------------------------------------------------------------------------------------

def platform_dir():
    if os.name == 'nt':
        return 'windows'
    return 'macos' if sys.platform == 'darwin' else 'linux'


def make_maps(mapprep, iso, out_dir, run_flags=0):
    """The bottom screen's map pack, out_dir/maps.pak, made with mapprep from the disc: the same pack, byte
    for byte, as the game's first-start pass makes. (the pack's path, a line saying what was made) or
    (None, why not). The setup app and main() both use it."""
    os.makedirs(out_dir, exist_ok=True)
    r = subprocess.run([mapprep, iso, '--pack', out_dir, str(os.cpu_count() or 4)], capture_output=True,
                       text=True, creationflags=run_flags)
    made = os.path.join(out_dir, 'maps.pak')
    lines = (r.stdout + r.stderr).splitlines()
    if r.returncode != 0 or not os.path.isfile(made):
        return None, (lines or ['?'])[-1]
    done = [l for l in lines if l.startswith('pack made')]
    return made, (done[-1] if done else 'made')


def find_tool(name, tools_dir, needed=True):
    exe = name + ('.exe' if os.name == 'nt' else '')
    p = os.path.join(tools_dir, platform_dir(), exe)
    if os.path.isfile(p):
        if os.name != 'nt':
            os.chmod(p, os.stat(p).st_mode | 0o111)
            if sys.platform == 'darwin':  # unzipped downloads are quarantined: Gatekeeper would block them
                subprocess.run(['xattr', '-d', 'com.apple.quarantine', p], capture_output=True)
        return p
    p = shutil.which(name)
    if p:
        return p
    if not needed:
        return None
    sys.exit('error: %s not found (put it in %s or on the PATH)' % (name, os.path.join(tools_dir, platform_dir())))


def run(cmd):
    print('  $ ' + ' '.join(os.path.basename(c) if i == 0 else c for i, c in enumerate(cmd)))
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        sys.stdout.write(r.stdout)
        sys.stderr.write(r.stderr)
        sys.exit('error: %s failed (exit %d)' % (os.path.basename(cmd[0]), r.returncode))


def smdh_range(data, path):
    """Where a .3dsx keeps its SMDH: (offset, size)."""
    if data[:4] != b'3DSX' or struct.unpack('<H', data[4:6])[0] <= 0x20:
        sys.exit('error: %s has no SMDH' % path)
    return struct.unpack('<II', data[0x20:0x28])


def smdh_titles(path):
    """A .3dsx's English short title, long title and publisher."""
    data = open(path, 'rb').read()
    off, _ = smdh_range(data, path)
    entry = data[off + 8 + 0x200:off + 8 + 0x400]  # the second of 16 entries: English

    def text(a, n):
        return entry[a:a + n].decode('utf-16-le', 'replace').split('\0')[0]

    return text(0, 0x80), text(0x80, 0x100), text(0x180, 0x80)


def patch_3dsx_icon(src, dst, smdh_path):
    """A copy of the .3dsx with its SMDH (icon and titles) replaced."""
    data = bytearray(open(src, 'rb').read())
    smdh = open(smdh_path, 'rb').read()
    off, size = smdh_range(data, src)
    if size != len(smdh):
        sys.exit('error: unexpected SMDH size in %s' % src)
    data[off:off + size] = smdh
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    open(dst, 'wb').write(data)


def _tiles565(rows, size):
    """A size x size image as the 3DS's tiled RGB565 (8x8 tiles, Morton order inside each)."""
    out = [0] * (size * size)
    for y in range(size):
        for x in range(size):
            i = (((y >> 3) * (size >> 3) + (x >> 3)) << 6) + ((x & 1) | ((y & 1) << 1) | ((x & 2) << 1) |
                                                             ((y & 2) << 2) | ((x & 4) << 2) | ((y & 4) << 3))
            r, g, b, a = rows[y][x]
            k = a / 255
            out[i] = ((int(r * k) & ~7) << 8) | ((int(g * k) & ~3) << 3) | (int(b * k) >> 3)
    return struct.pack('<%dH' % len(out), *out)


def make_smdh(icon48, title, description, publisher, out):
    """The SMDH (titles and icon) of a 3DS app, without bannertool: the same bytes as its makesmdh with
    -f visible,allow3d,recordusage,new3ds (all regions, no ratings)."""
    def text(t, n):
        return t.encode('utf-16-le')[:2 * (n - 1)].ljust(2 * n, b'\0')

    titles = (text(title, 0x40) + text(description, 0x80) + text(publisher, 0x40)) * 16
    flags = 0x0001 | 0x0004 | 0x0100 | 0x1000  # visible, allow3d, recordusage, new3ds
    settings = bytes(16) + struct.pack('<IIQIHHII', 0x7FFFFFFF, 0, 0, flags, 0, 0, 0, 0)
    small = [[tuple(sum(icon48[2 * y + dy][2 * x + dx][c] for dy in (0, 1) for dx in (0, 1)) // 4
                    for c in range(4)) for x in range(24)] for y in range(24)]
    data = b'SMDH' + bytes(4) + titles + settings + bytes(8) + _tiles565(small, 24) + _tiles565(icon48, 48)
    with open(out, 'wb') as f:
        f.write(data)


def title_version(version=None):
    """(major, minor, micro) from a version as 0.1.0-beta (default: version.txt next to this script)."""
    vfile = os.path.join(HERE, 'version.txt')
    if version is None and os.path.isfile(vfile):
        version = open(vfile).read().strip()
    return tuple(([int(''.join(ch for ch in p if ch.isdigit()) or 0)
                   for p in (version or '0.0.0').split('-')[0].split('.')] + [0, 0, 0])[:3])


def make_art(disc, work, bannertool, tdsx, cia=True):
    """The HOME Menu icon (icon.icn) and, for a CIA, the banner with its sound (banner.bnr), in work.
    The icon needs no bannertool (Windows' Smart App Control may block it); the banner does."""
    os.makedirs(work, exist_ok=True)
    icon = make_icon(disc)
    gcdisc.write_png(os.path.join(work, 'icon.png'), icon)
    title, description, publisher = TITLE, DESCRIPTION, PUBLISHER
    if os.path.isfile(tdsx):
        title, description, publisher = smdh_titles(tdsx)
    icn, bnr = os.path.join(work, 'icon.icn'), os.path.join(work, 'banner.bnr')
    make_smdh(icon, title, description, publisher, icn)
    if cia:
        gcdisc.write_png(os.path.join(work, 'banner.png'), make_banner(disc))
        gcdisc.write_wav(os.path.join(work, 'jingle.wav'), *make_jingle(disc))
        run([bannertool, 'makebanner', '-i', os.path.join(work, 'banner.png'),
             '-a', os.path.join(work, 'jingle.wav'), '-o', bnr])
    return icn, bnr


def make_cia(makerom, elf, rsf, icn, bnr, version, cia):
    major, minor, micro = version
    run([makerom, '-f', 'cia', '-o', cia, '-rsf', rsf, '-target', 't', '-elf', elf,
         '-icon', icn, '-banner', bnr, '-exefslogo',
         '-major', str(major), '-minor', str(minor), '-micro', str(micro)])


# The template CIA (package.sh): the game with plain placeholder art, the banner's sound as long and
# at the rate the disc's will be (make_jingle: the title theme's 32 kHz, 2.95 s), so ciaart can put
# the player's own in without makerom or bannertool.
JINGLE_RATE, JINGLE_SECONDS = 32000, 2.95


def make_template(makerom, bannertool, elf, rsf, tdsx, version, cia, work):
    os.makedirs(work, exist_ok=True)
    icon = [[mix((235, 240, 248, 255), (120, 150, 190, 255), y / 47)] * 48 for y in range(48)]
    picture = [[mix((235, 240, 248, 255), (120, 150, 190, 255), y / 127)] * 256 for y in range(128)]
    gcdisc.write_png(os.path.join(work, 'banner.png'), picture)
    n = int(JINGLE_RATE * JINGLE_SECONDS)
    gcdisc.write_wav(os.path.join(work, 'jingle.wav'), JINGLE_RATE, [0] * n, [0] * n)
    title, description, publisher = smdh_titles(tdsx) if os.path.isfile(tdsx) else (TITLE, DESCRIPTION, PUBLISHER)
    icn, bnr = os.path.join(work, 'icon.icn'), os.path.join(work, 'banner.bnr')
    make_smdh(icon, title, description, publisher, icn)
    run([bannertool, 'makebanner', '-i', os.path.join(work, 'banner.png'),
         '-a', os.path.join(work, 'jingle.wav'), '-o', bnr])
    make_cia(makerom, elf, rsf, icn, bnr, version, cia)


def cia_from_template(template, disc, tdsx, out, work):
    """The CIA with the player's disc art, from the template, in Python only (ciaart)."""
    import ciaart
    os.makedirs(work, exist_ok=True)
    icon = make_icon(disc)
    title, description, publisher = smdh_titles(tdsx) if os.path.isfile(tdsx) else (TITLE, DESCRIPTION, PUBLISHER)
    icn = os.path.join(work, 'icon.icn')
    make_smdh(icon, title, description, publisher, icn)
    with open(template, 'rb') as f:
        cia = f.read()
    t_bnr = template_banner(cia)
    banner = ciaart.make_banner(t_bnr, make_banner(disc), *make_jingle(disc))
    with open(icn, 'rb') as f:
        smdh = f.read()
    data = ciaart.put_art(cia, smdh, banner)
    bad = ciaart.check(data)
    if bad:
        raise ValueError('the CIA came out wrong: ' + ', '.join(bad))
    with open(out, 'wb') as f:
        f.write(data)


def template_banner(cia):
    import ciaart
    hdr_size, _, _, cert, tik, tmd, meta, content = struct.unpack_from('<IHHIIIIQ', cia, 0)
    o = ciaart.align(ciaart.align(ciaart.align(ciaart.align(hdr_size, 64) + cert, 64) + tik, 64) + tmd, 64)
    ncch = cia[o:o + content]
    e_off = struct.unpack_from('<I', ncch, 0x1A0)[0] * 0x200
    for i in range(10):
        name, off, size = struct.unpack_from('<8sII', ncch, e_off + 16 * i)
        if name.rstrip(b'\0') == b'banner':
            return ncch[e_off + 0x200 + off:e_off + 0x200 + off + size]
    raise ValueError('the template CIA has no banner')


def ask_iso():
    found = [f for f in os.listdir(HERE) if f.lower().endswith('.iso')]
    if len(found) == 1:
        return os.path.join(HERE, found[0])
    if os.name == 'nt':
        try:
            import tkinter
            from tkinter import filedialog
            tkinter.Tk().withdraw()
            p = filedialog.askopenfilename(title='Your Super Mario Sunshine disc image (GMSE01)',
                                           filetypes=[('Disc image', '*.iso'), ('All files', '*.*')])
            if p:
                return p
        except Exception:
            pass
    p = input('Path to your Super Mario Sunshine disc image (GMSE01.iso; you can drag it here): ')
    return p.strip().strip('"').strip("'").replace('\\ ', ' ')


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('iso', nargs='?', help='your Super Mario Sunshine (USA, GMSE01) disc image')
    ap.add_argument('--out', default=os.path.join(HERE, 'output'), help='output folder')
    ap.add_argument('--elf', default=os.path.join(HERE, APP + '.elf'))
    ap.add_argument('--3dsx', dest='tdsx', default=os.path.join(HERE, APP + '.3dsx'))
    ap.add_argument('--rsf', default=os.path.join(HERE, APP + '.rsf'))
    ap.add_argument('--tools', default=os.path.join(HERE, 'tools'))
    ap.add_argument('--version', default=None, help='title version, as 0.1.0 (default: version.txt)')
    ap.add_argument('--template', default=os.path.join(HERE, APP + '-template.cia'),
                    help='the release\'s template CIA: with it, no makerom or bannertool is needed')
    ap.add_argument('--make-template', metavar='CIA',
                    help='(for the release) make the template CIA, with placeholder art, and stop')
    ap.add_argument('--no-texture-pack', action='store_true',
                    help='leave the texture pack and the maps to the game (it makes them at its first start)')
    args = ap.parse_args()

    version = title_version(args.version)
    if args.make_template:
        make_template(find_tool('makerom', args.tools), find_tool('bannertool', args.tools), args.elf, args.rsf,
                      args.tdsx, version, args.make_template, os.path.join(os.path.dirname(args.make_template) or '.',
                                                                           'template-art'))
        print('Made ' + args.make_template)
        return

    iso = args.iso or ask_iso()
    if not os.path.isfile(iso):
        sys.exit('error: no disc image at %s' % iso)
    use_template = os.path.isfile(args.template)
    if not use_template and not os.path.isfile(args.elf):
        sys.exit('error: %s is missing' % args.elf)
    makerom = None if use_template else find_tool('makerom', args.tools)
    bannertool = None if use_template else find_tool('bannertool', args.tools)
    texprep = None if args.no_texture_pack else find_tool('texprep', args.tools, needed=False)
    mapprep = None if args.no_texture_pack else find_tool('mapprep', args.tools, needed=False)

    disc = gcdisc.Disc(iso)
    if disc.game_id != 'GMSE01':
        sys.exit('error: %s is %s, not Super Mario Sunshine (USA, GMSE01)' % (iso, disc.game_id or '?'))

    cia = os.path.join(args.out, APP + '.cia')
    work = os.path.join(args.out, 'art')
    print('Making the icon, banner and banner sound from your disc, and the CIA...')
    if use_template:
        cia_from_template(args.template, disc, args.tdsx, cia, work)
        icn = os.path.join(work, 'icon.icn')
    else:
        icn, bnr = make_art(disc, work, bannertool, args.tdsx)
        make_cia(makerom, args.elf, args.rsf, icn, bnr, version, cia)

    sd = os.path.join(args.out, 'sd-card')
    if os.path.isfile(args.tdsx):
        patch_3dsx_icon(args.tdsx, os.path.join(sd, '3ds', APP, APP + '.3dsx'), icn)
    settings = os.path.join(HERE, 'settings.txt')
    if os.path.isfile(settings):
        os.makedirs(os.path.join(sd, 'sms'), exist_ok=True)
        shutil.copyfile(settings, os.path.join(sd, 'sms', 'settings.txt'))
    pack = os.path.join(sd, 'sms', 'etc1')
    if texprep:
        # The same pack, encode for encode, as the game's first-start pass makes from this disc.
        print('Making the texture pack from your disc...')
        os.makedirs(pack, exist_ok=True)
        r = subprocess.run([texprep, iso, pack], capture_output=True, text=True)
        if r.returncode == 0:
            print('  ' + r.stdout.strip().splitlines()[0])
        else:  # the CIA is made all the same: the game can make the pack itself
            sys.stderr.write(r.stderr)
            print('(the texture pack could not be made: the game will make it at its first start)')
    elif not args.no_texture_pack:
        print('(texprep not found: the game will make the texture pack at its first start, in about a minute)')
    maps = os.path.join(sd, 'sms', 'maps')
    if mapprep:
        # The bottom screen's maps: the same pack, byte for byte, as the game's first-start pass makes.
        print('Drawing the bottom screen\'s maps from your disc...')
        made, said = make_maps(mapprep, iso, maps)
        print('  ' + said if made else '(the maps could not be made (%s): the game will draw them at its first start)' % said)
    elif not args.no_texture_pack:
        print('(mapprep not found: the game will draw the maps at its first start, in about 5 minutes)')

    print()
    print('Done:')
    print('  ' + cia)
    if os.path.isdir(sd):
        packs = [name for name, there in (('the texture pack', os.path.isfile(os.path.join(pack, 'etc1.pak'))),
                                          ('the maps', os.path.isfile(os.path.join(maps, 'maps.pak')))) if there]
        print('  ' + sd + '  (for the SD card: the .3dsx with the same icon, the settings%s)'
              % (''.join(', ' + p for p in packs)))
    print()
    print('Next: install %s.cia with FBI, copy the sd-card folder\'s contents to your SD card, and put' % APP)
    print('your disc image there as /sms/GMSE01.iso (the game reads it from there; the CIA holds none of it).')
    print('Please don\'t share the built CIA: its icon, banner and sound come from your disc.')


if __name__ == '__main__':
    main()
