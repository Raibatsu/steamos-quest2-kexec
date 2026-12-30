#!/bin/bash
# boot_quest2.sh - bring the Quest 2 from Horizon OS into SteamOS (Linux 7.2) with one command.
#
#   1. Power the headset on (Horizon boots), get root, wake the headset (put it on or cover the proximity sensor).
#   2. ./boot_quest2.sh          prepare only: verify the bundle, check root + display, push files, DRY-RUN the memory claim (no jump)
#      ./boot_quest2.sh --go     the same, then the real jump, Stage 1 -> NBD root -> Stage 2, and wait for the services
#
# Everything the headset needs lives in the boot bundle ($Q2_BOOT_DIR, default /mnt/HDD/quest2-boot): kernel Image, stage 1 initramfs,
# quest_kexec.ko, the five boot-<base>-fan.dtb (made by make_claim_dtbs.sh from the kernel's kexec DTB), kxc.sh, helper scripts, MANIFEST.sha256.
# The SteamOS root is /mnt/HDD/q2steamos/disk.img (served over NBD); all rootfs changes live there.
#
# Called by quest2.sh, which also builds the bundle and the disk.
# Any failed check stops the script before the jump.
# Hard rules (HANDOFF.md): never touch enp34s0 / "Wired connection 1"; never write to the headset's UFS; the daemons bind only to 10.42.0.1;
# never edit disk.img while nbd_server.py runs; always stage2_verified=1 shutdown_dsps=1 watchdog_recovery=1 preserve_watchdog=1 execute=1 (kxc.sh does).
set -u
B=${Q2_BOOT_DIR:-/mnt/HDD/quest2-boot}
HOST=10.42.0.1; HEAD=10.42.0.2; CLAIM_MB=${CLAIM_MB:-5120}
GO=0; [ "${1:-}" = "--go" ] && GO=1
# where SteamOS runs from: pc = disk.img on this PC; internal = image file on the headset; install = copy the PC's disk into that file, then start from it
ROOT=${Q2_ROOT:-pc}; IMGFILE=/data/q2linux/steamos.img
case $ROOT in pc|internal|install) ;; *) echo "Q2_ROOT must be pc, internal or install"; exit 1;; esac
TN="python3 -I $B/host/tn.py"
step() { printf '\n== %s\n' "$*"; }
die()  { printf '\nSTOPPED: %s\n' "$*" >&2; exit 1; }
rsu()  { adb shell "su -c '$1'" 2>&1; }            # run as root on Horizon (through su)

step "1/8 verify the boot bundle ($B)"
[ -d "$B" ] || die "no boot bundle at $B"
( cd "$B" && sha256sum --quiet -c MANIFEST.sha256 ) || die "bundle checksum mismatch - rebuild it (see linux72/NOTES.md 'Boot bundle')"
echo "bundle OK: $(ls "$B/dtb" | wc -l) device trees, Image $(stat -c %s "$B/Image-linux72") bytes"

step "2/8 headset connected over adb, and root"
command -v adb >/dev/null || die "adb not installed"
adb devices | grep -q 'device$' || die "no adb device (is Horizon booted? is the headset on USB?)"
rsu id | grep -q 'uid=0' || die "no root on Horizon: get root first"
echo "root OK"

step "3/8 Horizon prep: wake display, stop DSP/tracking services, drop caches, compact memory"
adb shell "su -c 'am broadcast -a com.oculus.vrpowermanager.prox_close'" >/dev/null 2>&1; sleep 2
PW=$(rsu 'dumpsys power | grep -E "mWakefulness=|mScreenState="')
echo "$PW" | tr -s ' ' | head -4
echo "$PW" | grep -q 'mWakefulness=Awake' || die "display not awake (mWakefulness) - put the headset on / cover the proximity sensor and retry"
# this Horizon build has no mScreenState line in `dumpsys power`; the panel state is "Display State=ON" in `dumpsys display`
DS=$(rsu 'dumpsys display | grep -E "Display State=|mScreenState="')
echo "$PW$DS" | grep -q -E 'mScreenState=ON|Display State=ON' || die "display not ON (no 'Display State=ON' / mScreenState=ON) - wake it and retry"
echo "display state: $(echo "$DS" | grep -o -E 'Display State=[A-Z]+|mScreenState=[A-Z]+' | sort | uniq -c | tr '\n' ' ')"
for s in $(rsu 'getprop' | grep -o 'init\.svc\.[^]]*\(adsprpcd\|cdsprpcd\|trackingservice\|trackingfidelityservice\)[^]]*' | sed 's/^init\.svc\.//' | sort -u); do
  echo "stopping $s"; rsu "stop $s" >/dev/null
done
rsu 'am kill-all; sync; for i in 1 2 3; do echo 3 > /proc/sys/vm/drop_caches; echo 1 > /proc/sys/vm/compact_memory; sleep 2; done' >/dev/null

step "4/8 push the bundle to /data/local/tmp (kxc.sh expects these names)"
adb push "$B/Image-linux72"             /data/local/tmp/Image-linux72 >/dev/null || die "push Image"
adb push "$B/initramfs-linux72.cpio.gz" /data/local/tmp/initramfs-probe.cpio.gz >/dev/null || die "push initramfs"
adb push "$B/quest_kexec.ko"            /data/local/tmp/quest_kexec.ko >/dev/null || die "push module"
adb push "$B/kxc.sh"                    /data/local/tmp/kxc.sh >/dev/null || die "push kxc.sh"
for f in "$B"/dtb/boot-*-fan.dtb; do adb push "$f" /data/local/tmp/ >/dev/null || die "push $f"; done
rsu 'sync'
echo "verifying checksums on the headset..."
for n in Image-linux72 quest_kexec.ko; do
  want=$(grep " $n\$" "$B/MANIFEST.sha256" | cut -d' ' -f1); got=$(rsu "sha256sum /data/local/tmp/$n" | cut -d' ' -f1)
  [ "$want" = "$got" ] || die "checksum mismatch on the headset for $n"
done
want=$(grep ' initramfs-linux72.cpio.gz$' "$B/MANIFEST.sha256" | cut -d' ' -f1); got=$(rsu 'sha256sum /data/local/tmp/initramfs-probe.cpio.gz' | cut -d' ' -f1)
[ "$want" = "$got" ] || die "checksum mismatch on the headset for the initramfs"
echo "files on the headset match the bundle"
if [ "$ROOT" != pc ]; then
  # the map is made fresh for every boot and written into the empty 64 KiB slot at the end of the RAM disk
  adb push "$B/q2pin" /data/local/tmp/q2pin >/dev/null || die "push q2pin"
  SLOT=$(cat "$B/rootmap.slot"); rsu 'chmod 755 /data/local/tmp/q2pin'
  rsu "/data/local/tmp/q2pin export $IMGFILE /data/local/tmp/q2.map && echo MAP_OK" | tee /tmp/q2_map.out | grep -q MAP_OK || { cat /tmp/q2_map.out; die "the SteamOS image on the headset cannot be used. Nothing was jumped"; }
  grep exported /tmp/q2_map.out
  # the last 8 bytes of the slot are not part of the map: INSTALL makes Stage 1 wait instead of starting what is in the file
  [ "$ROOT" = install ] && rsu 'printf INSTALL | dd of=/data/local/tmp/q2.map bs=1 seek=65528 conv=notrunc 2>/dev/null'
  rsu "dd if=/data/local/tmp/q2.map of=/data/local/tmp/initramfs-probe.cpio.gz bs=4096 seek=$SLOT conv=notrunc 2>/dev/null; sync; dd if=/data/local/tmp/initramfs-probe.cpio.gz bs=4096 skip=$SLOT count=16 2>/dev/null | cmp - /data/local/tmp/q2.map && echo SLOT_OK" | grep -q SLOT_OK || die "could not store the block map"
fi

step "5/8 dry run: claim $CLAIM_MB MB from Horizon, log the ranges, release them (no jump)"
echo "(note: the dry run does NOT claim the 56 MiB payload window, so it can pass while the real jump fails with -16; kxc.sh then tries more windows)"
rsu "sh /data/local/tmp/kxc.sh $CLAIM_MB dry fan" | tail -12
if [ "$GO" != 1 ]; then
  echo; echo "Prepared and dry-run done. Check the claimed ranges above (expect ~2.4-3 GB claimed), then run:  $0 --go"; exit 0
fi

step "6/8 host daemons (bound to $HOST only)"
[ "$ROOT" = internal ] || pgrep -f 'nbd_server.py'      >/dev/null || { ( cd "$B/host" && nohup python3 -I nbd_server.py      > /tmp/q2_nbd_server.log 2>&1 & ); echo "started nbd_server.py"; }
pgrep -f 'kmsg_udp_recv.py'   >/dev/null || { ( cd "$B/host" && nohup python3 -I kmsg_udp_recv.py   > /tmp/q2_kmsg_recv.log 2>&1 & ); echo "started kmsg_udp_recv.py"; }
sleep 2; ss -ltnu 2>/dev/null | grep -E "$HOST:(10809|6666)" | sed 's/  */ /g'

step "7/8 THE JUMP: Horizon -> Linux 7.2 (kxc.sh tries each payload base until one jumps; the adb session dies)"
# Q2_BASES="130 110" overrides the payload windows kxc.sh tries (default: 120 140, the windows known to boot; 130 hangs)
timeout 150 adb shell "su -c 'BASES=\"${Q2_BASES:-120 140}\" STEP=${Q2_STEP:-4096} PASSES=${Q2_PASSES:-3} STOPFW=${Q2_STOPFW:-2} HARVEST=${Q2_HARVEST:-6} sh /data/local/tmp/kxc.sh $CLAIM_MB'" > /tmp/q2_kxc.out 2>&1 &
for i in $(seq 1 90); do ping -c1 -W1 $HEAD >/dev/null 2>&1 && { echo "Stage 1 answers on $HEAD after ~${i}s"; break; }; sleep 2; done
ping -c1 -W2 $HEAD >/dev/null 2>&1 || { tail -5 /tmp/q2_kxc.out; if grep -q "failed: -16" /tmp/q2_kxc.out 2>/dev/null && ! grep -q "base .*: .*executing\|jump" /tmp/q2_kxc.out 2>/dev/null && adb devices | grep -q "device$" && adb shell "su -c id" 2>/dev/null | grep -q uid=0; then die "no known-good payload window (120, 140) could be claimed: Horizon memory is too busy. Nothing was jumped; reboot Horizon, get root, and run this script again right away."; fi; die "Stage 1 did not come up. Headset probably still in Horizon or crashed: check /sys/fs/pstore after getting root again, see NOTES.md"; }
sleep 8

if [ "$ROOT" = internal ]; then
step "8/8 Stage 1 -> SteamOS on internal storage"
$TN $HEAD 23 'cat /run/q2dm.log' 2 2>/dev/null | grep -E '^q2dm:' && die "Stage 1 refused the internal storage (see above); it was not written to"
elif [ "$ROOT" = install ]; then
step "8/8 copy SteamOS from this PC to the internal storage"
$TN $HEAD 23 'ls -l /dev/mapper/q2root && printf "__TAG_%s__\n" MAPPED; cat /run/q2dm.log' 3 | tee /tmp/q2_inst.out | grep -q '__TAG_MAPPED__' || { cat /tmp/q2_inst.out; die "Stage 1 could not open the image file; nothing was written"; }
echo "checking the disk on this PC"
WANT=$(python3 -I - "${Q2_DISK_IMG:-/mnt/HDD/q2steamos/disk.img}" <<'PY'
import hashlib,sys
f=open(sys.argv[1],'rb'); f.seek(1<<20); h=hashlib.sha256(); n=10<<30
while n:
    b=f.read(min(n,8<<20)); assert b,'disk.img is too short'; h.update(b); n-=len(b)
print(h.hexdigest())
PY
) || die "cannot read the disk image"
$TN $HEAD 23 'cat > /run/inst.sh <<"EOS"
busybox nbd-client 10.42.0.1 10809 /dev/nbd0
i=0; while [ "$(cat /sys/block/nbd0/size)" = 0 ] && [ $i -lt 30 ]; do sleep 1; i=$((i+1)); done
[ "$(cat /sys/block/nbd0/size)" = 20971520 ] || { echo FAILED size; exit; }
# remove an old seal first, so that a half finished copy can never be started
dd if=/dev/zero of=/dev/mapper/q2root bs=4096 count=1 seek=$(( $(blockdev --getsize64 /dev/mapper/q2root) / 4096 - 256 )) conv=notrunc,fsync 2>/dev/null || { echo FAILED unseal; exit; }
dd if=/dev/nbd0 of=/dev/mapper/q2root bs=4M conv=fsync 2>&1 || { echo FAILED copy; exit; }
busybox nbd-client -d /dev/nbd0
echo 3 > /proc/sys/vm/drop_caches
echo HASH $(dd if=/dev/mapper/q2root bs=4M count=2560 2>/dev/null | sha256sum)
EOS
setsid sh /run/inst.sh > /run/inst.log 2>&1 &' 3 >/dev/null
T0=$SECONDS; R=
while [ $((SECONDS-T0)) -lt 2400 ]; do
  sleep 5; R=$($TN $HEAD 23 'grep -E "^(HASH|FAILED)" /run/inst.log; echo SECT $(cut -d" " -f7 /sys/block/dm-0/stat | tr -d " ") $(awk "{print \$7}" /sys/block/dm-0/stat)' 2 2>/dev/null)
  echo "$R" | grep -qE '^(HASH [0-9a-f]|FAILED)' && break
  printf '\r   %s MiB written   ' "$(echo "$R" | grep -oE '^SECT.*' | awk '{print int($NF/2048)}')"
done
echo; echo "$R" | grep -q "^HASH $WANT" || { $TN $HEAD 23 'cat /run/inst.log; dmesg | tail -5' 3; die "the copy does not match the PC's disk; it was not sealed and will not be started"; }
echo "copy verified in $((SECONDS-T0))s"
$TN $HEAD 23 'q2dm seal /rootmap /dev/mapper/q2root; mkdir -p /mnt/newroot; mount -t btrfs -o rw /dev/mapper/q2root /mnt/newroot && printf "__TAG_%s__\n" ROOTOK' 5 | tee /tmp/q2_inst.out | grep -q '__TAG_ROOTOK__' || { cat /tmp/q2_inst.out; die "could not start from the copy"; }
else
step "8/8 Stage 1 -> NBD root -> Stage 2"
# Stage 1's init runs /run/stage2.sh within a second of it becoming executable, so that file must only appear once the root is really mounted (otherwise
# switch_root fails and the kernel panics). First: attach NBD and mount in the background. A btrfs log replay after an unclean shutdown can take minutes.
$TN $HEAD 23 'busybox nbd-client 10.42.0.1 10809 /dev/nbd0
i=0; while [ "$(cat /sys/block/nbd0/size 2>/dev/null)" = 0 ] && [ $i -lt 30 ]; do sleep 1; i=$((i+1)); done
mkdir -p /mnt/newroot; rm -f /run/rootok /run/stage2.sh
setsid sh -c "mount -t btrfs -o rw /dev/nbd0 /mnt/newroot && : > /run/rootok" > /run/mnt.log 2>&1 &' 3 >/dev/null
ROOTOK=0; T0=$SECONDS
while [ $((SECONDS-T0)) -lt 240 ]; do
  $TN $HEAD 23 '[ -e /run/rootok ] && printf "__TAG_%s__\n" ROOTOK' 2 2>/dev/null | grep -q '__TAG_ROOTOK__' && { ROOTOK=1; echo "NBD root mounted after ~$((SECONDS-T0))s"; break; }
  sleep 1
done
[ "$ROOTOK" = 1 ] || { $TN $HEAD 23 'cat /run/mnt.log; dmesg | tail -5' 3; die "could not mount the NBD root in Stage 1 within 4 min (is nbd_server.py running? did disk.img change? see the log above)"; }
fi
if [ "$ROOT" != internal ]; then
# Second: the root is mounted, hand over. The file is completed under another name and renamed, so init never sees half of it.
$TN $HEAD 23 'cat > /run/stage2.tmp <<"EOS"
#!/bin/sh
mount --move /proc /mnt/newroot/proc
mount --move /sys /mnt/newroot/sys
mount --move /dev /mnt/newroot/dev
mount --move /run /mnt/newroot/run
exec switch_root /mnt/newroot /sbin/init
EOS
chmod +x /run/stage2.tmp && mv /run/stage2.tmp /run/stage2.sh' 2 >/dev/null
fi
UP=0
for i in $(seq 1 40); do timeout 2 python3 -I -c "import socket;socket.create_connection(('$HEAD',2323),timeout=2)" 2>/dev/null && { UP=1; echo "Stage 2 (SteamOS) shell on $HEAD:2323"; break; }; sleep 3; done
[ "$UP" = 1 ] || die "the root was mounted but Stage 2 never answered on $HEAD:2323"
if [ "$ROOT" = install ]; then     # use the whole file except the last MiB, which holds the seal
  $TN $HEAD 2323 'btrfs filesystem resize $(( $(blockdev --getsize64 /dev/mapper/q2root) - 1048576 )) / && df -h /' 5
fi
sleep 50
echo; echo "services (they start by themselves: head tracker, cameras, controller solver, Wi-Fi/Bluetooth):"
$TN $HEAD 2323 'echo HT=$(systemctl is-active q2-headtrack) CAMD=$(systemctl is-active q2-camd) CT=$(systemctl is-active q2-ctltrack) RADIOS=$(systemctl is-active q2-radios) WLAN=$(ip -br link | grep -c wlan0) BT=$(hciconfig 2>/dev/null | grep -c "UP RUNNING")=E' 10 | grep -o 'HT=.*=E'
echo; echo "Done. Shell: telnet $HEAD 2323   |   Start SteamVR:  q2vr start   |   Poweroff cleanly: see BOOT_NEXT_TIME.md"
