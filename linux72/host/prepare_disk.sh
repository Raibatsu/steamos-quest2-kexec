#!/bin/bash
# Mount a SteamOS disk image and install the Quest 2 port on it. Called by quest2.sh through sudo.
# usage: prepare_disk.sh <disk.img> <ramdisk dir> <prep script> <staging dir>
set -euo pipefail
IMG=$(realpath "$1"); RD=$2; PREP=$3; STAGE=$4; HERE=$(dirname "$(realpath "$0")"); RUN=$HERE/../rootfs-patches/base/run_isolated.sh
[ -f "$IMG" ] || { echo "$IMG is not a file"; exit 1; }
[ -z "$(losetup -j "$IMG")" ] || { echo "$IMG is already in use:"; losetup -j "$IMG"; exit 1; }
M=$(mktemp -d /tmp/q2disk.XXXXXX); LOOP=
cleanup() { mountpoint -q "$M" && umount "$M"; [ -n "$LOOP" ] && losetup -d "$LOOP"; rmdir "$M"; }
trap cleanup EXIT
LOOP=$(losetup --find --show --offset 1048576 "$IMG")
mount -t btrfs -o rw "$LOOP" "$M"
btrfs property set -f -t subvol "$M" ro false      # Valve ships the root marked read-only
touch "$M/.q2-write-test" && rm "$M/.q2-write-test" || { echo "the SteamOS disk cannot be written to"; exit 1; }
grep -q steamos "$M/etc/os-release" "$M/usr/lib/os-release" 2>/dev/null || { echo "this is not a SteamOS disk"; exit 1; }
bash "$RUN" "$M" "$RD" "$PREP" "$STAGE"
bash "$RUN" "$M" "$RD" "$STAGE/rootfs-patches/base/finish.sh" "$STAGE"
sync -f "$M"
