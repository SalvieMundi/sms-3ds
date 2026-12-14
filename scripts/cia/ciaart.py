"""Putting the player's own disc art into a ready-built CIA, without makerom or bannertool.

The release's builder carries sms3ds-template.cia: the game built by makerom with plain placeholder
art (package.sh makes it), so it holds no Nintendo art or music. On the player's computer this puts
the HOME Menu icon (an SMDH) and the banner (the title logo and the title theme's first seconds) made
from their disc into it, and recomputes what depends on them: the ExeFS's hashes, the NCCH header's
sizes and hash, the TMD's content record and hashes, and the CIA's sizes and meta icon. Nothing here
runs a native program, so nothing is left for Windows' Smart App Control to block.

Signatures are not remade (makerom's test-target ones are not valid on a retail console either):
the console's custom firmware lets such CIAs install, as it does makerom's.
"""
import hashlib
import struct

MEDIA = 0x200


def align(n, a):
    return (n + a - 1) // a * a


# --- LZ11 (the banner's CGFX is stored compressed) -----------------------------------------------

def lz11_decompress(data):
    assert data[0] == 0x11, 'not LZ11'
    size = int.from_bytes(data[1:4], 'little')
    pos = 4
    if size == 0:
        size = int.from_bytes(data[4:8], 'little')
        pos = 8
    out = bytearray()
    while len(out) < size:
        flags = data[pos]
        pos += 1
        for bit in range(8):
            if len(out) >= size:
                break
            if not flags & (0x80 >> bit):
                out.append(data[pos])
                pos += 1
                continue
            b0 = data[pos]
            ind = b0 >> 4
            if ind == 0:
                length = (((b0 & 0xF) << 4) | (data[pos + 1] >> 4)) + 0x11
                disp = ((data[pos + 1] & 0xF) << 8 | data[pos + 2]) + 1
                pos += 3
            elif ind == 1:
                length = (((b0 & 0xF) << 12) | (data[pos + 1] << 4) | (data[pos + 2] >> 4)) + 0x111
                disp = ((data[pos + 2] & 0xF) << 8 | data[pos + 3]) + 1
                pos += 4
            else:
                length = ind + 1
                disp = ((b0 & 0xF) << 8 | data[pos + 1]) + 1
                pos += 2
            for _ in range(length):
                out.append(out[-disp])
    return bytes(out)


def lz11_compress(data):
    """Greedy LZ11 (window 4096), looking matches up by their first three bytes."""
    n = len(data)
    out = bytearray(b'\x11' + n.to_bytes(3, 'little'))
    heads = {}
    i = 0
    while i < n:
        flag_pos = len(out)
        out.append(0)
        flags = 0
        for bit in range(8):
            if i >= n:
                break
            best_len, best_disp = 0, 0
            if i + 3 <= n:
                key = data[i:i + 3]
                cands = heads.get(key, ())
                for j in reversed(cands[-32:]):
                    if i - j > 4096:
                        break
                    m = 3
                    limit = min(n - i, 0x10110)
                    while m < limit and data[j + m] == data[i + m]:
                        m += 1
                    if m > best_len:
                        best_len, best_disp = m, i - j
                        if m == limit:
                            break
            if best_len >= 3:
                flags |= 0x80 >> bit
                d = best_disp - 1
                if best_len <= 0x10:
                    out += bytes([((best_len - 1) << 4) | (d >> 8), d & 0xFF])
                elif best_len <= 0x110:
                    m = best_len - 0x11
                    out += bytes([m >> 4, ((m & 0xF) << 4) | (d >> 8), d & 0xFF])
                else:
                    m = best_len - 0x111
                    out += bytes([0x10 | (m >> 12), (m >> 4) & 0xFF, ((m & 0xF) << 4) | (d >> 8), d & 0xFF])
                step = best_len
            else:
                out.append(data[i])
                step = 1
            for k in range(i, min(i + step, n - 2)):
                heads.setdefault(data[k:k + 3], []).append(k)
            i += step
        out[flag_pos] = flags
    return bytes(out)


# --- the banner (CBMD: a CGFX picture and a CWAV sound) ------------------------------------------

def tiles4444(rows, w, h):
    """A w x h picture as the 3DS's tiled RGBA4444 (8x8 tiles, Morton order inside each)."""
    out = [0] * (w * h)
    for y in range(h):
        for x in range(w):
            i = (((y >> 3) * (w >> 3) + (x >> 3)) << 6) + ((x & 1) | ((y & 1) << 1) | ((x & 2) << 1) |
                                                           ((y & 2) << 2) | ((x & 4) << 2) | ((y & 4) << 3))
            r, g, b, a = rows[y][x]
            out[i] = ((r & 0xF0) << 8) | ((g & 0xF0) << 4) | (b & 0xF0) | (a >> 4)
    return struct.pack('<%dH' % len(out), *out)


def make_banner(template_bnr, picture, rate, left, right):
    """The template's banner with picture (256x128 rows of RGBA) and the sound (16-bit samples) put in.
    The sound must have the template's rate and length (the template was made for this disc's)."""
    t = template_bnr
    assert t[:4] == b'CBMD', 'the template banner is not a CBMD'
    cgfx_off = struct.unpack_from('<I', t, 8)[0]
    cwav_off = struct.unpack_from('<I', t, 0x84)[0]
    cgfx = lz11_decompress(t[cgfx_off:cwav_off])
    pixels = 256 * 128 * 2
    new_cgfx = lz11_compress(cgfx[:len(cgfx) - pixels] + tiles4444(picture, 256, 128))

    cwav = bytearray(t[cwav_off:])
    assert cwav[:4] == b'CWAV'
    info = struct.unpack_from('<I', cwav, 0x18)[0]
    data = struct.unpack_from('<I', cwav, 0x24)[0]
    enc = cwav[info + 8]
    t_rate, _, t_end = struct.unpack_from('<III', cwav, info + 12)
    if enc != 1 or t_rate != rate or t_end != len(left) or len(right) != len(left):
        raise ValueError('the banner sound (%d Hz, %d samples) does not fit the template (%d Hz, %d)'
                         % (rate, len(left), t_rate, t_end))
    for ch, samples in enumerate((left, right)):
        ref = info + 0x1C + struct.unpack_from('<I', cwav, info + 0x20 + 8 * ch + 4)[0]
        at = data + 8 + struct.unpack_from('<I', cwav, ref + 4)[0]
        cwav[at:at + 2 * len(samples)] = struct.pack('<%dh' % len(samples), *samples)

    head = bytearray(t[:cgfx_off])  # the CBMD header (0x88), offsets fixed below
    body = new_cgfx
    new_cwav_off = align(cgfx_off + len(body), 0x10)
    struct.pack_into('<I', head, 0x84, new_cwav_off)
    return bytes(head) + body + bytes(new_cwav_off - cgfx_off - len(body)) + bytes(cwav)


# --- the CIA -------------------------------------------------------------------------------------

def _exefs_files(exefs):
    files = []
    for i in range(10):
        name, off, size = struct.unpack_from('<8sII', exefs, 16 * i)
        name = name.rstrip(b'\0').decode('ascii')
        if name:
            files.append([name, exefs[0x200 + off:0x200 + off + size]])
    return files


def _exefs_build(files):
    head = bytearray(0x200)
    body = bytearray()
    for i, (name, data) in enumerate(files):
        struct.pack_into('<8sII', head, 16 * i, name.encode('ascii'), len(body), len(data))
        head[0x200 - 0x20 * (i + 1):0x200 - 0x20 * i] = hashlib.sha256(data).digest()
        body += data + bytes(align(len(data), MEDIA) - len(data))
    return bytes(head + body)


def put_art(template_cia, smdh, banner):
    """The template CIA with the icon (an SMDH) and banner (a CBMD) put in its ExeFS and meta."""
    c = template_cia
    hdr_size, _, _, cert, tik, tmd_size, meta, content = struct.unpack_from('<IHHIIIIQ', c, 0)
    o_cert = align(hdr_size, 64)
    o_tik = align(o_cert + cert, 64)
    o_tmd = align(o_tik + tik, 64)
    o_content = align(o_tmd + tmd_size, 64)
    o_meta = align(o_content + content, 64)

    tmd = bytearray(c[o_tmd:o_tmd + tmd_size])
    sig_type = struct.unpack_from('>I', tmd, 0)[0]
    th = {0x10003: 0x240, 0x10004: 0x140, 0x10005: 0x80}[sig_type]  # the header after the signature
    if struct.unpack_from('>H', tmd, th + 0x9E)[0] != 1:
        raise ValueError('the template CIA has more than one content')
    chunk = th + 0xC4 + 64 * 0x24

    ncch = bytearray(c[o_content:o_content + content])
    assert ncch[0x100:0x104] == b'NCCH'
    exefs_off = struct.unpack_from('<I', ncch, 0x1A0)[0] * MEDIA
    exefs_size = struct.unpack_from('<I', ncch, 0x1A4)[0] * MEDIA
    hash_units = struct.unpack_from('<I', ncch, 0x1A8)[0]
    if struct.unpack_from('<I', ncch, 0x1B4)[0] or exefs_off + exefs_size != len(ncch):
        raise ValueError('the template CIA has something after its ExeFS (a RomFS?)')
    files = _exefs_files(ncch[exefs_off:exefs_off + exefs_size])
    for f in files:
        if f[0] == 'icon':
            f[1] = smdh
        elif f[0] == 'banner':
            f[1] = banner
    exefs = _exefs_build(files)
    if hash_units * MEDIA >= exefs_size:  # (the hash covered all of it: it still does)
        hash_units = len(exefs) // MEDIA
    ncch = ncch[:exefs_off] + exefs
    struct.pack_into('<I', ncch, 0x104, len(ncch) // MEDIA)
    struct.pack_into('<I', ncch, 0x1A4, len(exefs) // MEDIA)
    struct.pack_into('<I', ncch, 0x1A8, hash_units)
    ncch[0x1C0:0x1E0] = hashlib.sha256(exefs[:hash_units * MEDIA]).digest()
    ncch = bytes(ncch)

    struct.pack_into('>Q', tmd, chunk + 8, len(ncch))
    tmd[chunk + 0x10:chunk + 0x30] = hashlib.sha256(ncch).digest()
    tmd[th + 0xC4 + 4:th + 0xC4 + 0x24] = hashlib.sha256(tmd[chunk:chunk + 0x30]).digest()
    tmd[th + 0xA4:th + 0xC4] = hashlib.sha256(tmd[th + 0xC4:chunk]).digest()

    meta_data = bytearray(c[o_meta:o_meta + meta])
    if meta >= 0x400 + len(smdh):
        meta_data[0x400:0x400 + len(smdh)] = smdh

    head = bytearray(c[:o_content])
    struct.pack_into('<Q', head, 0x18, len(ncch))
    head[o_tmd:o_tmd + tmd_size] = tmd
    out = bytearray(head)
    out += ncch
    out += bytes(align(len(out), 64) - len(out))
    out += meta_data
    return bytes(out)


def check(cia):
    """Every hash the CIA holds, recomputed: a list of what does not match (empty: all good)."""
    bad = []
    hdr_size, _, _, cert, tik, tmd_size, meta, content = struct.unpack_from('<IHHIIIIQ', cia, 0)
    o_tmd = align(align(align(hdr_size, 64) + cert, 64) + tik, 64)
    o_content = align(o_tmd + tmd_size, 64)
    tmd = cia[o_tmd:o_tmd + tmd_size]
    th = {0x10003: 0x240, 0x10004: 0x140, 0x10005: 0x80}[struct.unpack_from('>I', tmd, 0)[0]]
    chunk = th + 0xC4 + 64 * 0x24
    ncch = cia[o_content:o_content + content]
    if struct.unpack_from('>Q', tmd, chunk + 8)[0] != len(ncch):
        bad.append('TMD content size')
    if tmd[chunk + 0x10:chunk + 0x30] != hashlib.sha256(ncch).digest():
        bad.append('TMD content hash')
    if tmd[th + 0xC4 + 4:th + 0xC4 + 0x24] != hashlib.sha256(tmd[chunk:chunk + 0x30]).digest():
        bad.append('TMD content info hash')
    if tmd[th + 0xA4:th + 0xC4] != hashlib.sha256(tmd[th + 0xC4:chunk]).digest():
        bad.append('TMD info records hash')
    if struct.unpack_from('<I', ncch, 0x104)[0] * MEDIA != len(ncch):
        bad.append('NCCH size')
    exh = ncch[0x200:0x200 + struct.unpack_from('<I', ncch, 0x180)[0]]
    if ncch[0x160:0x180] != hashlib.sha256(exh).digest():
        bad.append('NCCH exheader hash')
    e_off = struct.unpack_from('<I', ncch, 0x1A0)[0] * MEDIA
    e_size = struct.unpack_from('<I', ncch, 0x1A4)[0] * MEDIA
    units = struct.unpack_from('<I', ncch, 0x1A8)[0]
    exefs = ncch[e_off:e_off + e_size]
    if ncch[0x1C0:0x1E0] != hashlib.sha256(exefs[:units * MEDIA]).digest():
        bad.append('NCCH ExeFS hash')
    for i in range(10):
        name, off, size = struct.unpack_from('<8sII', exefs, 16 * i)
        if name.rstrip(b'\0') and exefs[0x200 - 0x20 * (i + 1):0x200 - 0x20 * i] != \
                hashlib.sha256(exefs[0x200 + off:0x200 + off + size]).digest():
            bad.append('ExeFS %s hash' % name.rstrip(b'\0').decode())
    return bad
