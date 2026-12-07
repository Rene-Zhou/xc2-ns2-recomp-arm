# SPDX-License-Identifier: GPL-3.0-or-later
"""List / verify / extract the packages of a .nup (Switch 2 package).

Layout (per github.com/a55uka/nup): 0x80 superblock, TOC (package 0x40, dir 0x18, file 0x50,
u32 children, string pool), absolute file extents.

    package record (0x40 B): +0x00 u32 title-id low, +0x04 u32 title-id high,
        +0x08 u32 ROOT dir (its children are `exefs/` and/or `romfs/`), +0x0c u32 control dir,
        +0x10 u32 romfs dir, +0x14 u32 version, +0x18 u8 kind (0 = base, 2 = add-on content)
    file record (0x50 B): +0x00 u32 name offset, +0x04 u32 name length (into the string pool),
        +0x08 u64 size (decompressed), +0x10 u64 file offset, +0x18 u64 stored (compressed) size,
        +0x20 32 B SHA-256 of the DECOMPRESSED content, +0x40 u8 codec (0 = stored, 1 = zstd)

NOTE: the exefs lives under the ROOT dir (+0x08), not under the romfs dir (+0x10). Reading +0x10
only is what made an earlier pass report that the nup carried no exefs at all.

    python tools\\analysis\\nup_extract.py --nup FILE --list
    python tools\\analysis\\nup_extract.py --nup FILE --files 0
    python tools\\analysis\\nup_extract.py --nup FILE --verify [--pkg 7] [--only bf2.]
    python tools\\analysis\\nup_extract.py --nup FILE --pkg 0 --part exefs --out DIR
    python tools\\analysis\\nup_extract.py --nup FILE --pkg 7 --out DIR [--only bf2.arh] [--max-gb N]

--verify checks every extent (offset + stored inside the file) and every SHA-256, so a truncated
or bit-rotted archive is caught before the game is blamed. The zstd backend is loaded only for compressed files.
"""
import os
import sys

# Direct script execution puts the sibling dis.py ahead of the standard library.
if (__name__ == '__main__' and sys.path
        and os.path.realpath(sys.path[0]) == os.path.dirname(os.path.realpath(__file__))):
    sys.path.pop(0)

import argparse
import hashlib
import struct
import tempfile
import time
from contextlib import suppress

CHUNK = 8 << 20


def load(f):
    sb = f.read(0x80)
    if sb[:4] != b"NUP\x01":
        sys.exit("not a .nup: %r" % sb[:4])
    toc_off, toc_size = struct.unpack_from("<QQ", sb, 0x08)
    f.seek(toc_off)
    t = f.read(toc_size)
    if t[:4] != b"TOC\x01":
        sys.exit("bad TOC")
    pkgs = struct.unpack_from("<I", t, 4)[0]
    dirs, files = struct.unpack_from("<QQ", t, 8)
    pool_at, pool_n = struct.unpack_from("<QQ", t, 0x18)
    dir_at = 0x30 + 0x40 * pkgs
    file_at = dir_at + 0x18 * dirs
    child_at = file_at + 0x50 * files
    return dict(f=f, t=t, pkgs=pkgs, dirs=dirs, files=files, pool_at=pool_at, dir_at=dir_at,
                file_at=file_at, child_at=child_at)


def name(m, rec):
    off, ln = struct.unpack_from("<II", m["t"], rec)
    return m["t"][m["pool_at"] + off: m["pool_at"] + off + ln].decode("utf-8", "replace")


def kids(m, d):
    rec = m['dir_at'] + 0x18 * d
    first, cnt = struct.unpack_from("<II", m["t"], rec + 8)
    return [struct.unpack_from("<I", m["t"], m["child_at"] + 4 * s)[0] for s in range(first, first + cnt)]


def pkg_rec(m, i):
    r = 0x30 + 0x40 * i
    lo, hi, root, ctl, rom, ver = struct.unpack_from("<IIIIII", m["t"], r)
    return dict(lo=lo, hi=hi, root=root, ctl=ctl, romfs=rom, ver=ver, kind=m["t"][r + 0x18])


def subdir(m, root, want):
    """Index of the child dir of `root` whose name is `want`, or None."""
    if root == 0xFFFFFFFF:
        return None
    for k in kids(m, root):
        if k < m['dirs'] and name(m, m['dir_at'] + 0x18 * k) == want:
            return k
    return None


def start_dir(m, i, part):
    rec = pkg_rec(m, i)
    if part == 'root':
        return rec['root']
    if part == 'exefs':
        return subdir(m, rec['root'], 'exefs')
    return subdir(m, rec['root'], 'romfs') if rec['romfs'] == 0xFFFFFFFF else rec['romfs']


def walk(m, d, prefix, out, only):
    for k in kids(m, d):
        if k < m['dirs']:
            sub = prefix + name(m, m['dir_at'] + 0x18 * k) + '/'
            if only and not (sub.startswith(only) or only.startswith(sub)):
                continue
            walk(m, k, sub, out, only)
        else:
            fr = m['file_at'] + 0x50 * (k - m['dirs'])
            p = prefix + name(m, fr)
            if only and not p.startswith(only):
                continue
            size, off, stored = struct.unpack_from("<QQQ", m["t"], fr + 8)
            codec = m["t"][fr + 0x40]
            digest = m["t"][fr + 0x20:fr + 0x40]
            out.append((p, size, off, codec, stored, digest))


def extent_chunks(f, stored):
    left = stored
    while left:
        block = f.read(min(CHUNK, left))
        if not block:
            raise ValueError("short read")
        left -= len(block)
        yield block


def slices(block, limit):
    view = memoryview(block)
    for start in range(0, len(view), limit):
        yield view[start:start + limit]


def zstd_chunks(chunks):
    try:
        from compression import zstd
    except ImportError:
        try:
            import zstandard as zstd
        except ImportError:
            sys.exit("Compressed .nup files require compression.zstd (Python 3.14+) "
                     "or zstandard. Install it with: python3 -m pip install zstandard")
        decoder = zstd.ZstdDecompressor().decompressobj()
        # decompressobj has no output limit. Each 3-byte zstd block header
        # can introduce up to 128 KiB of output (RFC 8878 section 3.1.1.2).
        # Allow for one partially buffered block from the preceding call.
        feed_size = max(1, (CHUNK // (128 << 10) - 1) * 3)
        chunks = (piece for block in chunks for piece in slices(block, feed_size))
        limit_output = False
    else:
        decoder = zstd.ZstdDecompressor()
        limit_output = True

    try:
        for block in chunks:
            if decoder.eof:
                raise ValueError("trailing data after zstd frame")
            if limit_output:
                yield decoder.decompress(block, max_length=CHUNK)
                while not decoder.eof and not decoder.needs_input:
                    yield decoder.decompress(b"", max_length=CHUNK)
            else:
                yield from slices(decoder.decompress(block), CHUNK)
            if decoder.unused_data:
                raise ValueError("trailing data after zstd frame")
    except zstd.ZstdError as e:
        raise ValueError("zstd: %s" % e) from e
    if not decoder.eof:
        raise ValueError("truncated zstd frame")


def verify_file(f, size, off, codec, stored, digest, output=None):
    """Verify one extent and optionally copy its decoded bytes to a staging file."""
    total = os.fstat(f.fileno()).st_size
    if off + stored > total:
        return False, "extent runs past the end (%d + %d > %d)" % (off, stored, total)
    f.seek(off)
    chunks = extent_chunks(f, stored)
    if codec == 1:
        chunks = zstd_chunks(chunks)
    elif codec != 0:
        return False, "unknown codec %d" % codec
    elif stored != size:
        return False, "stored %d != size %d for a stored record" % (stored, size)

    h = hashlib.sha256()
    count = 0
    try:
        for block in chunks:
            count += len(block)
            if count > size:
                return False, "decoded data exceeds size %d" % size
            h.update(block)
            if output is not None:
                output.write(block)
    except ValueError as e:
        return False, str(e)
    if count != size:
        return False, "decoded %d != size %d" % (count, size)
    if h.digest() != digest:
        return False, "sha256 %s != %s" % (h.hexdigest()[:16], digest.hex()[:16])
    return True, "ok"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--nup', required=True)
    ap.add_argument('--pkg', type=int, default=-1)
    ap.add_argument('--part', choices=['romfs', 'exefs', 'root'], default='romfs')
    ap.add_argument('--out')
    ap.add_argument('--only', default='')
    ap.add_argument('--list', action='store_true')
    ap.add_argument('--files', type=int, default=None, metavar='PKG')
    ap.add_argument('--verify', action='store_true')
    ap.add_argument('--max-gb', type=float, default=0.0)
    a = ap.parse_args()
    with open(a.nup, 'rb') as f:
        return run(a, load(f))


def run(a, m):
    if a.list or (a.pkg < 0 and not a.verify and a.files is None):
        print("%-4s %-5s %-14s %-14s %8s %10s %10s" % ("pkg", "kind", "title id", "dirs", "files", "GB", "version"))
        for i in range(m['pkgs']):
            r = pkg_rec(m, i)
            out = []
            if r['root'] != 0xFFFFFFFF:
                walk(m, r["root"], "", out, a.only)
            has = []
            for part in ('exefs', 'romfs'):
                if subdir(m, r['root'], part) is not None:
                    has.append(part)
            tid = "%016X" % ((r["hi"] << 32) | r["lo"])
            print("%-4d %-5d %-14s %-14s %8d %10.2f %10d" % (i, r["kind"], tid, "+".join(has) or "-", len(out),
                  sum(s for _, s, _, _, _, _ in out) / 1e9, r['ver']))
        return 0
    if a.files is not None:
        d = start_dir(m, a.files, a.part)
        if d is None:
            sys.exit("pkg %d has no %s" % (a.files, a.part))
        out = []
        walk(m, d, "", out, a.only)
        for p, s, o, c, st, dg in sorted(out, key=lambda r: -r[1]):
            print("%-70s %14d off 0x%-12x codec %d stored %d" % (p, s, o, c, st))
        print("-- %d file(s), %.2f GB" % (len(out), sum(s for _, s, _, _, _, _ in out) / 1e9))
        return 0
    if a.verify:
        targets = range(m['pkgs']) if a.pkg < 0 else [a.pkg]
        bad = 0
        for i in targets:
            r = pkg_rec(m, i)
            if r['root'] == 0xFFFFFFFF:
                continue
            out = []
            walk(m, r["root"], "", out, a.only)
            t0 = time.time()
            ok = 0
            gb = 0.0
            for p, s, o, c, st, dg in out:
                good, note = verify_file(m['f'], s, o, c, st, dg)
                gb += st / 1e9
                if good:
                    ok += 1
                else:
                    bad += 1
                    print("  FAIL pkg %d %s: %s" % (i, p, note))
            print("pkg %d (kind %d, ver %d): %d/%d ok, %.2f GB read, %.1f s"
                  % (i, r['kind'], r['ver'], ok, len(out), gb, time.time() - t0))
        return 1 if bad else 0
    d = start_dir(m, a.pkg, a.part)
    if d is None or not a.out:
        sys.exit("package %d has no %s, or no --out" % (a.pkg, a.part))
    out = []
    walk(m, d, "", out, a.only)
    total = sum(s for _, s, _, _, _, _ in out)
    print("pkg %d %s: %d files, %.2f GB -> %s" % (a.pkg, a.part, len(out), total / 1e9, a.out))
    f = m['f']
    done = 0
    t0 = time.time()
    for p, size, off, codec, stored, digest in out:
        dst = os.path.join(a.out, p.replace('/', os.sep))
        if os.path.exists(dst) and os.path.getsize(dst) == size:
            done += size
            continue
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        tmp = tempfile.NamedTemporaryFile(dir=os.path.dirname(dst), delete=False)
        try:
            with tmp:
                good, note = verify_file(f, size, off, codec, stored, digest, tmp)
                if not good:
                    sys.exit("%s: %s" % (p, note))
            os.replace(tmp.name, dst)
        finally:
            with suppress(FileNotFoundError):
                os.unlink(tmp.name)
        done += size
        if a.max_gb and done >= a.max_gb * 1e9:
            print("  stop at %.2f GB (--max-gb)" % (done / 1e9))
            break
    print("done %.2f GB in %.1f s" % (done / 1e9, time.time() - t0))
    return 0


if __name__ == '__main__':
    sys.exit(main())
