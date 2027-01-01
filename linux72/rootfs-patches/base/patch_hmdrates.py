#!/usr/bin/env python3
"""Headset driver (driver_q2hmd.so): tell SteamVR the refresh rates to choose from.

Steam's Performance tab has a slider for them and crashes ("Cannot read properties of undefined") when the list is empty.  The list
gets one entry, the rate SteamVR was started with (Q2VR_HZ): Steam cannot switch the panel, `q2picture hz` does.
Q2Hmd::Activate writes Prop_DisplayFrequency (2002); right after it, the same value is now written to
Prop_DisplayAvailableFrameRates_Float_Array (2080).  The code for it takes the place of a write that did nothing
(Prop_UserHeadToEyeDepthMeters = 0, the default).  Nothing else changes.    Usage: patch_hmdrates.py driver_q2hmd.so
"""
import struct, sys

JUMP = (0x2b10, '5280c4a9', '14000064')    # file offset, old, new
CAVE = (0x2c98, '6f00e401 d0ffff68 910073b5 fd458d00 f942aae0 910023e2 aa1403e1 52800023 b9001fbf fd0007e0 ad0087e1 f9000ff5 fd0013e8',
        '910073b5 1400000f 52810409 f90007e9 f942aae0 910023e2 aa1403e1 52800023 f9400008 f9400508 d63f0100 5280c4a9 17ffff93')
words = lambda s: b''.join(struct.pack('<I', int(w, 16)) for w in s.split())

path = sys.argv[1]
data = bytearray(open(path, 'rb').read())
at = lambda o, w: data[o:o + len(w)] == w
if all(at(o, words(new)) for o, _, new in (JUMP, CAVE)):
    sys.exit(print('refresh rates: already in the driver'))
if not all(at(o, words(old)) for o, old, _ in (JUMP, CAVE)):
    sys.exit('refresh rates: unknown driver version, left as it is')
for o, _, new in (JUMP, CAVE):
    data[o:o + len(words(new))] = words(new)
open(path, 'wb').write(data)
print('refresh rates: added to the driver')
