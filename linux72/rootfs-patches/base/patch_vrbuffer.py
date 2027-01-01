#!/usr/bin/env python3
"""SteamVR's compositor: start its upload buffer over instead of quitting when a window is dragged.

vrcompositor uploads through one 256 MB buffer that it fills from front to back.  At the end the code for pictures waits for the GPU and
starts again at 0; the code for other data (from 64 KB, like the 3D shape of a game window, made again while it is dragged) ends the whole
program with "Vulkan transfer ring buffer overflow", and Steam and the game go with it.  Here the second one does what the first does.
Nothing is changed in a version of the program that is not the known one.    Usage: patch_vrbuffer.py vrcompositor
"""
import struct, sys

AT = 0x2b8428
OLD = '97fac7ec aa1403e6 f0000e45 d0000e41 911c20a5 91348021 52800044 52800023 5282afc2 97fac74d f9429660 17ffffa9'
NEW = ('eb01029f 54fffb68 '            # a single piece larger than the buffer: leave it out
       'd00017c1 f9403e60 f945dc21 f9400021 d63f0020 '   # vkDeviceWaitIdle(device), the same call as in the code for pictures
       'f902967f d2800000 17ffffab d503201f d503201f')   # position = 0, go on with the copy
PICTURES = (0x2ba090, '900017c1 f9403e60 f945dc21 f9400021 d63f0020 f902967f')   # the code for pictures, to be sure of the addresses
words = lambda s: b''.join(struct.pack('<I', int(w, 16)) for w in s.split())

path = sys.argv[1]
data = bytearray(open(path, 'rb').read())
if data[AT:AT + 48] == words(NEW):
    sys.exit(print('upload buffer: already patched'))
if data[AT:AT + 48] != words(OLD) or data[PICTURES[0]:PICTURES[0] + 24] != words(PICTURES[1]):
    sys.exit('upload buffer: unknown SteamVR version, left as it is')
data[AT:AT + 48] = words(NEW)
open(path, 'r+b').write(data)
print('upload buffer: patched')
