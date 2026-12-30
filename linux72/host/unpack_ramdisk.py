#!/usr/bin/env python3
"""Unpack the ramdisk of an Android boot image (header v0-v2) into a directory, as a normal user.

usage: unpack_ramdisk.py boot.img outdir
Handles several gzip members and several cpio (newc) archives back to back; later files replace earlier ones, as in the kernel.
Device nodes are skipped. Refuses paths that would leave outdir.
"""
import os, stat, struct, sys, zlib


def ramdisk(img):
    if img[:8] != b"ANDROID!":
        return img
    ksz, _, rsz, _, _, _, _, page = struct.unpack_from("<8I", img, 8)
    off = page + (ksz + page - 1) // page * page
    return img[off:off + rsz]


def gunzip_all(b):
    out = b""
    while b:
        b = b.lstrip(b"\0")
        if b[:2] == b"\x1f\x8b":
            d = zlib.decompressobj(31)
            out += d.decompress(b) + d.flush()
            b = d.unused_data
        else:
            return out + b
    return out


def unpack(cpio, out):
    out = os.path.realpath(out)
    os.makedirs(out, exist_ok=True)
    o = n = 0
    while True:
        while o < len(cpio) and cpio[o] == 0:   # padding between archives
            o += 1
        if o + 110 > len(cpio):
            return n
        if cpio[o:o + 6] not in (b"070701", b"070702"):
            sys.exit("bad cpio header at %#x" % o)
        f = [int(cpio[o + 6 + 8 * i:o + 14 + 8 * i], 16) for i in range(13)]
        mode, size, nsz = f[1], f[6], f[11]
        name = cpio[o + 110:o + 109 + nsz].decode()
        d = (o + 110 + nsz + 3) & ~3
        data = cpio[d:d + size]
        o = (d + size + 3) & ~3
        if name == "TRAILER!!!":
            continue
        p = os.path.normpath(os.path.join(out, name.lstrip("/")))
        if p == out:
            continue
        if os.path.commonpath([out, os.path.realpath(os.path.dirname(p))]) != out:
            sys.exit("unsafe path in ramdisk: " + name)
        os.makedirs(os.path.dirname(p), exist_ok=True)
        if stat.S_ISDIR(mode):
            os.makedirs(p, exist_ok=True)
        elif stat.S_ISLNK(mode) or stat.S_ISREG(mode):
            if os.path.lexists(p):
                os.remove(p)
            if stat.S_ISLNK(mode):
                os.symlink(data.decode(), p)
            else:
                with open(p, "wb") as fh:
                    fh.write(data)
                os.chmod(p, (mode & 0o777) | 0o600)
            n += 1


if __name__ == "__main__":
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    with open(sys.argv[1], "rb") as fh:
        print(unpack(gunzip_all(ramdisk(fh.read())), sys.argv[2]), "files")
