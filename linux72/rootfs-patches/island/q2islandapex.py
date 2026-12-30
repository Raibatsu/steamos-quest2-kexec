#!/usr/bin/env python3
# q2islandapex <android root> - mounts the packed .apex files the tracker needs at <root>/apex/<name>, read-only.
# An .apex is a zip whose apex_payload.img (a file system) is stored uncompressed, so it can be loop-mounted in place.
import glob, os, struct, subprocess, sys, zipfile

WANT = ("com.android.runtime", "com.android.i18n", "com.android.art", "com.android.os.statsd", "com.android.tzdata",
        "com.android.media", "com.android.media.swcodec", "com.android.neuralnetworks", "com.android.conscrypt", "com.meta.hzos", "com.android.vndk.current")
root = sys.argv[1]
vndk = ""
for line in open(root + "/vendor/build.prop", errors="replace"):
    if line.startswith("ro.vndk.version="):
        vndk = line.strip().split("=", 1)[1]
bad = 0
for f in sorted(sum((glob.glob(root + d + "/apex/*.apex") for d in ("/system", "/system_ext", "/vendor", "/odm", "/product")), [])):
    name = os.path.basename(f)[:-5].replace(".on_vendor", "")
    if name not in WANT:
        continue
    if name == "com.android.vndk.current":
        name = "com.android.vndk.v" + vndk
    try:
        i = zipfile.ZipFile(f).getinfo("apex_payload.img")
        if i.compress_type != 0:
            raise ValueError("payload is compressed")
        with open(f, "rb") as h:
            h.seek(i.header_offset + 26)
            a, b = struct.unpack("<HH", h.read(4))
        off = i.header_offset + 30 + a + b
        to = "%s/apex/%s" % (root, name)
        os.makedirs(to, exist_ok=True)
        r = subprocess.run(["mount", "-o", "loop,ro,offset=%d,sizelimit=%d" % (off, i.file_size), f, to], capture_output=True, text=True)
        if r.returncode:
            raise ValueError(r.stderr.strip().split("\n")[0])
        print("  apex %s mounted" % name)
    except Exception as e:
        bad = 1
        print("  apex %s FAILED: %s" % (name, e))
sys.exit(bad)
