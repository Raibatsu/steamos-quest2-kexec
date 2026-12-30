#!/usr/bin/env python3
"""q2ctlver SOURCE_ARCHIVE OUTPUT - version card for the controller firmware check.

Newer Meta sensor libraries drop all controller motion data unless the controllers run the firmware version named in
/odm/firmware/jedi_archive.bin.  That archive holds firmware images, so the launcher hides it.  This writes a stand-in with the
version labels only: same names, types and version numbers, a one-byte placeholder instead of each image, its own checksum.
Meta's own version comparison still runs, against the real numbers; there is nothing in the file that could be flashed.
"""
import io, struct, sys, tarfile, zlib
WANT = {'jedi.bin': 0x01020304, 'jedi-spl-updater.bin': 0xeeddccbb}
HDR = 0x2e
def main(src, dst):
    out = io.BytesIO(); names = []
    with tarfile.open(src, 'r:') as a, tarfile.open(fileobj=out, mode='w', format=tarfile.USTAR_FORMAT) as o:
        for name, kind in WANT.items():
            d = a.extractfile(name).read(); magic, crc, hl, k, n = struct.unpack_from('<4sIIII', d)
            if magic != b'dAeH' or hl != HDR or k != kind or hl + n > len(d) or zlib.crc32(d[8:hl + n]) != crc: sys.exit('q2ctlver: %s: unknown label format' % name)
            body = struct.pack('<III', hl, k, 1) + d[20:hl] + b'\0'
            card = magic + struct.pack('<I', zlib.crc32(body)) + body
            i = tarfile.TarInfo(name); i.size = len(card); o.addfile(i, io.BytesIO(card))
            names.append('%s %d.%d.%d' % ((name,) + struct.unpack_from('<BBH', d, 0x1c)))
    b = out.getvalue()[:len(WANT) * 1024 + 1024]
    if len(b) > 4096: sys.exit('q2ctlver: too large')
    open(dst, 'wb').write(b); print(', '.join(names))
if __name__ == '__main__': main(*sys.argv[1:3])
