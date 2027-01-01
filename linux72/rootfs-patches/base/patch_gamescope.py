#!/usr/bin/env python3
"""gamescope: do not crash on a mouse pointer that is not square.

MouseCursor::getTexture copies the pointer's picture (XFixesCursorImage) and finds a row in it with the HEIGHT instead of the width.  With
a 9x16 pointer it reads far past the end; now and then that memory does not exist and gamescope crashes while Steam starts.  After two such
crashes q2steam runs Steam on an invisible screen, and ordinary games have sound but no picture.  The right index (row * width + column)
is already there, in w1, for the copy's destination: both reads now use it.
Nothing is changed in a version of the program that is not the known one.    Usage: patch_gamescope.py gamescope
"""
import struct, sys

# file offset, instructions around it, which of them changes, its new value
SPOTS = ((0x259f04, 'f9400e62 1b047c63 1b017c81 f8637843 eb01001f', 3, 0xf8617843),    # ldr x3, [x2, x1, lsl #3]
         (0x259f24, 'f9400e65 1b040863 1b040821 f86378a3 eb00003f', 3, 0xf86178a3))    # ldr x3, [x5, x1, lsl #3]

path = sys.argv[1]
data = bytearray(open(path, 'rb').read())
done = 0
for at, old, i, new in SPOTS:
    old = [int(w, 16) for w in old.split()]; want = old[:i] + [new] + old[i + 1:]
    have = list(struct.unpack_from('<%dI' % len(old), data, at)) if at + 4 * len(old) <= len(data) else []
    if have == want: done += 1
    elif have != old: sys.exit('mouse pointer: unknown gamescope version, left as it is')
    struct.pack_into('<I', data, at + 4 * i, new)
if done == len(SPOTS): sys.exit(print('mouse pointer: already patched'))
open(path, 'r+b').write(data)
print('mouse pointer: patched')
