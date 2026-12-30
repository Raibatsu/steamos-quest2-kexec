#!/usr/bin/env python3
"""Download SteamOS from Valve into a disk image; can be interrupted and continued.

Uses the download code of quest2-steamos (steamos_fetch.py). Every chunk already in the image is checked by its hash and only missing ones are fetched.
usage: fetch_steamos.py <folder with steamos_fetch.py> <rootfs.img.caibx> <disk image> <sha256 of the rootfs>
"""
import hashlib, os, sys, time
from concurrent.futures import ThreadPoolExecutor

sys.path.insert(0, sys.argv[1])
import steamos_fetch as sf

caibx, out, want = sys.argv[2:5]
WORKERS = 32
if sf.sha512_256(b"") is None:
    sys.exit("this Python has no sha512_256 support (OpenSSL too old)")
total, chunks = sf.parse_caibx(caibx)
where = {}
for start, length, cid in chunks:
    where.setdefault(cid, []).append((sf.MBR_OFFSET + start, length))
fd = os.open(out, os.O_RDWR | os.O_CREAT, 0o644)
os.ftruncate(fd, sf.MBR_OFFSET + total)
os.pwrite(fd, sf.make_mbr(total), 0)


def get(item):
    cid, places = item
    if all(sf.sha512_256(os.pread(fd, n, pos)) == cid for pos, n in places):
        return 0
    raw = sf.fetch_chunk(cid, sf.DEFAULT_STORES)
    for pos, n in places:
        if len(raw) != n:
            raise ValueError(f"chunk {cid} has the wrong size")
        os.pwrite(fd, raw, pos)
    return len(raw)


t0 = last = time.time()
got = 0
ex = ThreadPoolExecutor(WORKERS)
try:
    for i, n in enumerate(ex.map(get, where.items()), 1):
        got += n
        now = time.time()
        if now - last > 1 or i == len(where):
            last = now
            print(f"\r   {100 * i / len(where):5.1f}%  downloaded {got / 2**20:.0f} MiB, {got / 2**20 / (now - t0):.1f} MiB/s   ", end="", flush=True)
except KeyboardInterrupt:
    ex.shutdown(wait=False, cancel_futures=True)
    sys.exit("\ninterrupted; run it again to continue")
except Exception as e:
    ex.shutdown(wait=False, cancel_futures=True)
    sys.exit(f"\n{e}; run it again to continue")
print("\n   checking the whole image", flush=True)
os.fsync(fd)
h = hashlib.sha256()
pos, end = sf.MBR_OFFSET, sf.MBR_OFFSET + total
while pos < end:
    b = os.pread(fd, min(8 << 20, end - pos), pos)
    h.update(b)
    pos += len(b)
if h.hexdigest() != want:
    sys.exit("the finished image has the wrong checksum")
