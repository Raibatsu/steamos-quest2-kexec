#!/system/bin/sh
# Runs on the headset, as root, from the app: starts SteamOS from internal storage. The same steps as quest2.sh + boot_quest2.sh on a PC.
#   start.sh check   look at everything, change nothing
#   start.sh go      start in the background (this survives the app being closed); progress goes to ../start.log
#   start.sh rehearse  everything except the jump: loads the module, claims the memory and gives it back
#   start.sh log     print the log of the last start
D=/data/q2linux/boot; W=/data/q2linux; IMG=$W/steamos.img; LOG=$W/start.log; LOCK=/dev/q2linux.lock; T=/data/local/tmp; KERNEL=4.19.325-cip128-st12
# also give Linux the RAM that Quest OS still used at the jump (see qkx_inherit in loader.c), unless this file says 0
INHERIT=$(cat $W/inherit 2>/dev/null); [ "$INHERIT" = 0 ] || INHERIT=1
say() { echo "$*"; }
die() { echo "STOPPED: $*"; exit 1; }

checks() {
  [ "$(id -u)" = 0 ] || die "no root"
  [ "$(getprop ro.product.device)" = hollywood ] || die "this is not a Quest 2"
  case "$(uname -r)" in $KERNEL*) ;; *) die "this Quest OS version is not supported (kernel $(uname -r))";; esac
  cd $D 2>/dev/null || die "the boot files are missing: run ./quest2.sh app on the PC"
  [ "$(getprop sys.boot_completed)" = 1 ] || die "Quest OS is still starting"
  say "Quest 2, supported Quest OS version"
  B=$(cat /sys/class/power_supply/battery/capacity 2>/dev/null); [ "${B:-100}" -ge 15 ] || die "battery is at $B%, charge the headset first"
  sha256sum -c MANIFEST.sha256 >/dev/null 2>&1 || die "the boot files are damaged: run ./quest2.sh app on the PC"
  say "Boot files are complete"
  ./q2pin export $IMG $W/root.map > $W/pin.log 2>&1 || { cat $W/pin.log; die "the SteamOS file cannot be used: run ./quest2.sh install on the PC"; }
  say "SteamOS file is in place ($(cat $W/pin.log | tail -n 1))"
  say "Battery $B%, Quest OS running for $(( $(cut -d. -f1 /proc/uptime) / 60 )) min"
}

# Linux starts at a fixed place in memory, and one kernel allocation of Quest OS there blocks it. This reserves each place we know works and gives it back
places() {
  for pb in 120 140; do
    insmod $T/quest_kexec.ko validate_ram=1 stage2_verified=1 ram_base=0x${pb}000000 ram_bytes=0x4000000 2>/dev/null; rmmod quest_kexec 2>/dev/null
    dmesg | grep 'quest_kexec: RAM validation' | tail -n 2 | grep -q 'released destination' && echo "$pb free" || echo "$pb in use"
  done | paste -sd, -
}

go() {
  # not in the group of processes that ends with the Quest interface
  for g in /sys/fs/cgroup/cgroup.procs /acct/cgroup.procs; do { echo $$ > $g; } 2>/dev/null; done
  echo -1000 > /proc/$$/oom_score_adj 2>/dev/null
  checks
  case "$(dumpsys power 2>/dev/null)" in *mWakefulness=Awake*) ;; *) false;; esac || die "the display is asleep: keep the headset on"
  # the boot module only accepts files in $T, so put fresh copies there under the names kxc.sh uses, and check those copies
  F="Image-linux72 initramfs-linux72.cpio.gz quest_kexec.ko kxc.sh $(ls boot-*-fan.dtb)"
  for f in $F; do rm -f $T/$f; cp $f $T/$f && chmod 600 $T/$f || die "cannot copy the boot files"; done
  for f in $F; do grep " $f\$" MANIFEST.sha256; done > $W/copied.sha256
  ( cd $T && sha256sum -c $W/copied.sha256 >/dev/null 2>&1 ) || die "the boot files were not copied correctly"
  SLOT=$(cat rootmap.slot); P=$T/initramfs-probe.cpio.gz; rm -f $P; mv $T/initramfs-linux72.cpio.gz $P
  dd if=$W/root.map of=$P bs=4096 seek=$SLOT conv=notrunc 2>/dev/null
  dd if=$P bs=4096 skip=$SLOT count=16 2>/dev/null | cmp -s - $W/root.map || die "could not store the block map"
  say "Freeing memory"
  am broadcast -a com.oculus.vrpowermanager.prox_close >/dev/null 2>&1
  S=$(getprop | grep -o 'init\.svc\.[^]]*\(adsprpcd\|cdsprpcd\|trackingservice\|trackingfidelityservice\)[^]]*' | sed 's/^init\.svc\.//' | sort -u)
  for s in $S; do stop $s; done
  am kill-all; sync
  for i in 1 2 3; do echo 3 > /proc/sys/vm/drop_caches; echo 1 > /proc/sys/vm/compact_memory; sleep 2; done
  say "Places for Linux: $(places)"
  # The rehearsal claims nearly all memory, which can make Quest OS put kernel data into those places. So it is not done before a real start
  if [ "$1" = rehearse ]; then
    OUT=$(INHERIT=$INHERIT sh $T/kxc.sh 5120 dry fan 2>&1); echo "$OUT" | grep -E 'extra claim|insmod|released'
    dmesg | grep -E "quest_kexec: (RAM by type|usable leftovers|inherit)" | tail -n 3 | sed "s/.*quest_kexec: //"
    case "$OUT" in *released*) ;; *) for s in $S; do start $s; done; dmesg | grep quest_kexec | tail -n 3; die "the boot module could not be loaded";; esac
    for s in $S; do start $s; done; say "Rehearsal passed: everything up to the jump works"; return
  fi
  say "Starting Linux. The picture goes dark for a while; SteamVR appears after about two minutes."; sync
  OUT=$(BASES="120 140" STEP=4096 PASSES=3 STOPFW=2 HARVEST=6 INHERIT=$INHERIT sh $T/kxc.sh 5120 2>&1)
  # still here: no jump happened. Bring the Quest interface back.
  echo "$OUT"
  for s in $S; do start $s; done
  start zygote; start zygote_secondary 2>/dev/null
  case "$OUT$(dmesg | grep quest_kexec | tail -n 3 | grep 'PHASE 08')" in
    *"freeze_processes returned -16"*) say "STOPPED: Quest OS could not be paused (something kept waking it up). Restart the headset and try again." ;;
    *"failed: -16"*) say "STOPPED: Quest OS is using the memory that Linux needs. Restart the headset, get root, and start SteamOS first thing." ;;
    *) say "STOPPED: Linux could not be started (see above)" ;;
  esac
}

case "$1" in
  check) checks; say "Ready to start SteamOS" ;;
  go) mkdir $LOCK 2>/dev/null || die "a start is already in progress"
      echo "Starting" > $LOG; setsid sh $0 run </dev/null >/dev/null 2>&1 & ;;
  run) ( go ) >> $LOG 2>&1; sync; rmdir $LOCK ;;
  rehearse) go rehearse ;;
  log) cat $LOG 2>/dev/null || echo "SteamOS has not been started from here yet" ;;
esac
