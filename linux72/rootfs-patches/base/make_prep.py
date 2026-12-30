#!/usr/bin/env python3
"""Turn the boot script (image/src/init/init) of URFAVF3MBOY/quest2-steamos into a script that only prepares a SteamOS root.

usage: make_prep.py <upstream init> <output script>
Keeps the part that installs the Quest 2 programs and services, drops the parts that boot the headset (head.sh and tail.sh
replace them), and adapts two checks to mainline Linux 7.2. Stops if the init is not the version this was written for.
"""
import os, sys

here = os.path.dirname(os.path.abspath(__file__))
src = open(sys.argv[1]).read()


def once(text, what):
    if text.count(what) != 1:
        sys.exit("make_prep.py: this is not the expected upstream init (quest2-steamos commit 6af9f8f): %r" % what[:60])
    return text.index(what)


body = src[once(src, "# desk-196: install the read-only camera"):once(src, "\nINIT=/usr/lib/systemd/systemd\n") + 1]
for old, new in (
    # the panel timing and pin checks describe the bootloader's display setup, not mainline's
    ("    if not en or ht != 432 or vt != 4916: fail('display timing is not the bootloader stock 90 Hz one (htotal %d vtotal %d)' % (ht, vt))",
     "    if not en: P('kmsd: warning: intf en=%d ht=%d vt=%d (mainline dpu1)' % (en, ht, vt))"),
    ("    for l, r in ((58, 80), (58, 83)):", "    for l, r in ((43, 49), (43, 55), (58, 80), (58, 83)):"),
):
    once(body, old)
    body = body.replace(old, new)
with open(sys.argv[2], "w") as fh:
    fh.write(open(os.path.join(here, "head.sh")).read() + body + open(os.path.join(here, "tail.sh")).read())
os.chmod(sys.argv[2], 0o755)
