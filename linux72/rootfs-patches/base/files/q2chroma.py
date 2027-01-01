#!/usr/bin/env python3
"""Full lens correction for SteamVR's "achromatic" lens shaders.

Only those shaders can show a picture streamed from a PC (the "se2" ones join its two parts and convert its colours),
but with them all three colours use the place meant for green, which leaves coloured edges away from the centre.  Two
changes bring the correction back, made to the SteamVR files already on the headset (originals: *.q2orig):
  vrcompositor  hands over the places for red, green and blue also in this mode (one instruction)
  the shaders   run three times, once per colour with that colour's place, and keep one colour of each run

With SteamVR's menus on top of the stream the compositor uses the shader for menus over an ordinary picture, and the
stream is pink.  Valve's own headset avoids that with "renderSystemLayerInDistortPass", which crashes the compositor here.
So that case gets a shader of its own, q2stream.spv (from q2stream.frag, must lie next to this script), in the place of
the one that only that setting uses, and the compositor is told to use it (two instructions).  It would also only look
at these shaders with "enableSimplifiedShaders", which makes everything else look worse: now streams always get them, and
everything else never does (three instructions).

The stream also only moved 4 to 5 times per second.  The decoder fills 16 buffers in turn; SteamVR's library always names
the first one as the picture and sends the number of the right one along, for the compositor to copy it over the first.
In the compositor's Vulkan code that copy is an empty function, so 15 of 16 pictures were never seen:
  vrclient.so   names the buffer that holds the new picture (one instruction)

  q2chroma.py STEAMVR           change the files in this SteamVR folder; does nothing when they are done already
  q2chroma.py STEAMVR --undo    put the originals back
"""
import os, struct, sys

NAMES = ("", "_gamma", "_alphaed", "_layered", "_se2", "_dr", "_gamma_dr", "_alphaed_dr")
STREAM = "_se2_dr"     # gets q2stream.spv
LOAD, STORE, VARIABLE, FUNCTION, FUNCTION_END, LABEL, RETURN = 61, 62, 59, 54, 56, 248, 253
TYPE_FLOAT, TYPE_VECTOR, TYPE_POINTER, ENTRY, DECORATE = 22, 23, 32, 15, 71
EXTRACT, CONSTRUCT, CALL = 81, 80, 57
INPUT, OUTPUT, PRIVATE = 1, 3, 6


def convert(data):
    w = list(struct.unpack("<%dI" % (len(data) // 4), data))
    if w[0] != 0x07230203 or w[1] > 0x10300:
        raise ValueError("not a shader this tool knows (SPIR-V %#x)" % w[1])
    ops, i = [], 5
    while i < len(w):
        n = w[i] >> 16
        if not n:
            raise ValueError("broken file")
        ops.append((w[i] & 0xffff, w[i + 1:i + n])); i += n
    bound = w[3]

    def new():
        nonlocal bound
        bound += 1
        return bound - 1

    loc = {a[0]: a[2] for o, a in ops if o == DECORATE and a[1] == 30}
    var = {a[1]: (a[0], a[2]) for o, a in ops if o == VARIABLE}
    ptr = {a[0]: (a[1], a[2]) for o, a in ops if o == TYPE_POINTER}
    vec = {a[0]: (a[1], a[2]) for o, a in ops if o == TYPE_VECTOR}
    flt = next(a[0] for o, a in ops if o == TYPE_FLOAT and a[1] == 32)
    ins = {loc[v]: v for v in var if v in loc and var[v][1] == INPUT}
    outs = [v for v in var if v in loc and var[v][1] == OUTPUT]
    entries = [a for o, a in ops if o == ENTRY]
    if len(entries) != 1 or len(outs) != 1 or not {0, 1, 2} <= set(ins):
        raise ValueError("other inputs or outputs than expected")
    main, out = entries[0][1], outs[0]
    kind = {l: ptr[var[ins[l]][0]][1] for l in (0, 1, 2)}
    outkind = ptr[var[out][0]][1]
    if any(k not in vec or vec[k][0] != flt for k in kind.values()) or vec.get(outkind) != (flt, 4):
        raise ValueError("other types than expected")
    for o, a in ops:    # the shader may only read the green place as a whole and only write its result
        if o == 65 and a[2] in (ins[0], ins[1], ins[2], out):
            raise ValueError("reads its inputs in another way")

    place, result, p_place, p_result, body = new(), new(), new(), new(), new()
    fn = next(k for k, (o, a) in enumerate(ops) if o == FUNCTION and a[1] == main)
    void, fntype = ops[fn][1][0], ops[fn][1][3]
    res, first = [], True
    for k, (o, a) in enumerate(ops):
        a = list(a)
        if o == FUNCTION and first:
            res += [(TYPE_POINTER, [p_place, PRIVATE, kind[1]]), (TYPE_POINTER, [p_result, PRIVATE, outkind]),
                    (VARIABLE, [p_place, place, PRIVATE]), (VARIABLE, [p_result, result, PRIVATE])]
            first = False
        if k == fn:
            a[1] = body
        if o == LOAD and a[2] == ins[1]:
            a[2] = place
        elif o == LOAD and a[2] == out:
            a[2] = result
        elif o == STORE and a[0] == out:
            a[0] = result
        res.append((o, a))

    m = [(FUNCTION, [void, main, 0, fntype]), (LABEL, [new()])]
    got = {}
    for l in (1, 0, 2):
        got[l] = new(); m.append((LOAD, [kind[l], got[l], ins[l]]))
    rest = []
    for c in range(2, vec[kind[1]][1]):
        x = new(); m.append((EXTRACT, [flt, x, got[1], c])); rest.append(x)
    colour, alpha = [], None
    for l in (0, 1, 2):
        xy = []
        for c in (0, 1):
            x = new(); m.append((EXTRACT, [flt, x, got[l], c])); xy.append(x)
        at, r, q, c1 = new(), new(), new(), new()
        m += [(CONSTRUCT, [kind[1], at] + xy + rest), (STORE, [place, at]), (CALL, [void, r, body]),
              (LOAD, [outkind, q, result]), (EXTRACT, [flt, c1, q, l])]
        colour.append(c1)
        if l == 1:
            alpha = new(); m.append((EXTRACT, [flt, alpha, q, 3]))
    end = new()
    m += [(CONSTRUCT, [outkind, end] + colour + [alpha]), (STORE, [out, end]), (RETURN, []), (FUNCTION_END, [])]
    w = w[:3] + [bound, w[4]]
    for o, a in res + m:
        w += [(len(a) + 1) << 16 | o] + a
    return struct.pack("<%dI" % len(w), *w)


# vrcompositor, where it calls the code that makes the lens mesh: ldrb w5, [sp, #200] is the "achromatic" setting
MESH = (0x394323e5, 0x91006369, 0x9100436a, 0xd100236b)
MESH_NEW = (0x52800005,) + MESH[1:]     # mov w5, #0: always all three colours
# where it finds menus on top of a stream: a call that only reports "must not happen", then shader 18, menus over a picture
MENUS = (0x9403b8e8, 0xf0001de5, 0xb0001de1, 0x910720a5, 0x9135e021, 0x52800024,
         0x52800003, 0x528995a2, 0x9403b84a, 0x396112c1, 0x17ffffb6)
MENUS_NEW = (0x528002e0, 0x17ffffc0) + MENUS[2:]    # mov w0, #23 (the "_se2_dr" shader); b to where the number is stored
# where it decides between the ordinary and the "achromatic" shaders: the setting enableSimplifiedShaders, which is off here
GATE = (0x3942f2e1, 0xb94083e3, 0x52000021, 0x39597042, 0x2a010061, 0x72001c3f)
# instead: is this frame a stream (bit 15 of its flags)?  ldrb w1, [x23, #169]; eor w1, w1, #0x80; orr w1, w3, w1, lsr #7
GATE_NEW = (0x3942a6e1, GATE[1], 0x52190021, GATE[3], 0x2a411c61, GATE[5])

# vrclient.so, where a picture from a set of buffers is handed over: ldr x0, [x23] takes the first buffer of the set
BUFFER = (0xa9421c06, 0xa9021f66, 0xf94002e0, 0xa9007ca0, 0xaa1303e0)
BUFFER_NEW = BUFFER[:2] + (0xf8785ae0,) + BUFFER[3:]    # ldr x0, [x23, w24, uxtw #3]: the one with the new picture


def program(data, changes=((MESH, MESH_NEW), (MENUS, MENUS_NEW), (GATE, GATE_NEW))):
    for old, new in changes:
        old, new = (struct.pack("<%dI" % len(x), *x) for x in (old, new))
        if data.count(old) + data.count(new) != 1:
            raise ValueError("not a SteamVR version this tool knows")
        data = data.replace(old, new)
    return data


def library(data):
    return program(data, ((BUFFER, BUFFER_NEW),))


def stream(data):
    if data[:4] != struct.pack("<I", 0x07230203):
        raise ValueError("not a shader")
    with open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "q2stream.spv"), "rb") as f:
        return f.read()


def put(path, data, like):
    with open(path + ".q2new", "wb") as f:
        f.write(data)
    st = os.stat(like)
    if os.geteuid() == 0:
        os.chown(path + ".q2new", st.st_uid, st.st_gid)
        for a in os.listxattr(like):    # the compositor may hold a permission for real-time priority there
            os.setxattr(path + ".q2new", a, os.getxattr(like, a))
    os.chmod(path + ".q2new", st.st_mode & 0o7777)
    os.replace(path + ".q2new", path)


def main():
    d, undo = sys.argv[1], "--undo" in sys.argv[2:]
    todo = [(os.path.join(d, "bin/linuxarm64/vrcompositor"), program),
            (os.path.join(d, "bin/linuxarm64/vrclient.so"), library)]
    todo += [(os.path.join(d, "resources/shaders/vulkan/distort_ps_achromatic%s.spv" % n), convert) for n in NAMES]
    todo += [(os.path.join(d, "resources/shaders/vulkan/distort_ps_achromatic%s.spv" % STREAM), stream)]
    files, bad = [], 0
    for p, change in todo:
        o = p + ".q2orig"
        if undo:
            if os.path.exists(o):
                os.replace(o, p); print("original back:", os.path.basename(p))
            continue
        try:
            cur = open(p, "rb").read()
            # a SteamVR update replaces the file: then the file, not the old copy, is the original
            if os.path.exists(o) and change(open(o, "rb").read()) == cur:
                continue
            files.append((p, o, cur, change(cur)))
        except (OSError, ValueError, StopIteration, struct.error) as e:
            print("%s: %s" % (os.path.basename(p), e), file=sys.stderr); bad = 1
    if bad:
        print("nothing changed", file=sys.stderr); return 1
    for p, o, cur, new in files:
        put(o, cur, p); put(p, new, o)
    if not undo:
        print("lens correction: %d files changed, %d already done" % (len(files), len(todo) - len(files)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
