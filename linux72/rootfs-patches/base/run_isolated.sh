#!/bin/bash
# Run a script against a SteamOS root without giving it any access to the rest of this computer.
# usage (as root): run_isolated.sh <root dir> <ramdisk dir> <script> [dir shown as /patches]
# The script sees the root at /mnt/newroot, the ramdisk's Quest 2 files in /usr/share and this computer's programs read-only. SteamOS is full of absolute
# symlinks; without this, writing through one of them would change the PC's own files.
set -euo pipefail
[ "$(id -u)" = 0 ] || { echo "run_isolated.sh must run as root" >&2; exit 1; }
if [ "${Q2_ISOLATED:-}" != 1 ]; then exec env -i Q2_ISOLATED=1 PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin unshare --mount --pid --fork --kill-child --propagation private bash "$0" "$@"; fi
ROOT=$(realpath "$1"); RD=$(realpath "$2"); SCRIPT=$(realpath "$3"); PATCHES=$(realpath "${4:-$(dirname "$3")}")
case "$ROOT" in /|/usr|/etc|/home) echo "refusing to use $ROOT as the SteamOS root" >&2; exit 1;; esac
[ -d "$ROOT/etc" ] && [ -d "$RD/usr/share/q2vr" ] || { echo "not a SteamOS root or ramdisk: $ROOT $RD" >&2; exit 1; }
J=$(mktemp -d /tmp/q2jail.XXXXXX); mount -t tmpfs -o mode=755 q2jail "$J"
mkdir -p "$J"/{usr,etc,proc,dev,tmp,run,patches,mnt/newroot,var,root,layer/usr/bin,layer/usr/lib/q2,layer/usr/share}
# only the port's files from the ramdisk: its other programs are ARM and must not shadow the PC's
cp -a "$RD"/usr/share/q2* "$J/layer/usr/share/"; cp -a "$RD"/usr/lib/q2/. "$J/layer/usr/lib/q2/"; cp -a "$RD"/usr/bin/q2* "$J/layer/usr/bin/"
cp -aL "$RD/bin/busybox" "$J/layer/usr/bin/busybox"
mount -t overlay -o "ro,lowerdir=$J/layer/usr:/usr" overlay "$J/usr"
for d in bin sbin lib lib64; do if [ -L "/$d" ]; then ln -s "$(readlink "/$d")" "$J/$d"; elif [ -d "/$d" ]; then mkdir "$J/$d"; mount --bind "/$d" "$J/$d"; mount -o remount,bind,ro "$J/$d"; fi; done
for f in ld.so.cache ld.so.conf; do [ -e "/etc/$f" ] && cp "/etc/$f" "$J/etc/"; done
[ -d /etc/alternatives ] && cp -a /etc/alternatives "$J/etc/"   # Debian, Ubuntu: awk and others are links through here
echo 'root:x:0:0:root:/root:/bin/sh' > "$J/etc/passwd"; echo 'root:x:0:' > "$J/etc/group"
mount -t proc proc "$J/proc"
echo 'rdinit=/init clk_ignore_unused pd_ignore_unused regulator_ignore_unused' > "$J/tmp/cmdline"; mount --bind "$J/tmp/cmdline" "$J/proc/cmdline"
for n in null zero urandom random; do : > "$J/dev/$n"; mount --bind "/dev/$n" "$J/dev/$n"; done
: > "$J/dev/kmsg"; ln -s /proc/self/fd "$J/dev/fd"
mount --bind "$PATCHES" "$J/patches"; mount -o remount,bind,ro "$J/patches"
cp "$SCRIPT" "$J/tmp/run.sh"
mount --bind "$ROOT" "$J/mnt/newroot"
# GNU tar would otherwise replace /lib -> usr/lib with a folder when an archive contains lib/
rc=0; TAR_OPTIONS=--keep-directory-symlink chroot "$J" /bin/bash /tmp/run.sh || rc=$?
umount -R "$J" 2>/dev/null || umount -Rl "$J" 2>/dev/null || true; rmdir "$J" 2>/dev/null || true
exit $rc
