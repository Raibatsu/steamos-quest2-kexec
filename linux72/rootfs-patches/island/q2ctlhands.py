#!/usr/bin/env python3
"""q2ctlhands ROOT LIBRARY_PATH - tells q2metapose which controller record is which hand (newer Quest OS).

q2metapose creates /run/q2metactl.need; this asks Meta's tracker (dumpsys, read-only) for its "Right --" / "Left --" poses and
writes the tracked ones to /run/q2metactl.hands as "Right x y z" / "Left x y z".
"""
import os, re, subprocess, sys, time
NEED, OUT = '/run/q2metactl.need', '/run/q2metactl.hands'
SVC = 'oculus.internal.tracking.ITrackingService/default'
POS = re.compile(r'trans=\(\s*(-?[\d.]+),\s*(-?[\d.]+),\s*(-?[\d.]+)\)')
def hands(text):
    who, tracked, res = '', False, {}
    for l in text.splitlines():
        l = l.strip()
        if l in ('Right --', 'Left --'): who, tracked = l[:-3], False
        elif who and 'Tracking Level' in l: tracked = '6DOF' in l
        elif who and l.startswith('Pose:'):
            m = POS.search(l)
            if tracked and m: res[who] = m.groups()
            who = ''
    return res
def main(root, libs):
    env = {'LD_LIBRARY_PATH': libs, 'LD_PRELOAD': '/q2/libq2island.so'}
    while True:
        time.sleep(0.2)
        if not os.path.exists(NEED): continue
        try: t = subprocess.run(['/usr/bin/chroot', root, '/system/bin/dumpsys', '-t', '4', SVC], env=env, capture_output=True, timeout=6).stdout.decode('utf-8', 'replace')
        except (OSError, subprocess.SubprocessError): time.sleep(1); continue
        h = hands(t)
        if not h: time.sleep(0.8); continue
        with open(OUT + '.tmp', 'w') as f: f.writelines('%s %s %s %s\n' % ((k,) + v) for k, v in h.items())
        try: os.unlink(NEED)
        except OSError: pass
        os.rename(OUT + '.tmp', OUT)
if __name__ == '__main__': main(*sys.argv[1:3])
