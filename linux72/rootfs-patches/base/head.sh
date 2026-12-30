#!/bin/sh
export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
export HOME=/root
export TERM=xterm-256color
log() { echo "q2-stage2: $*" > /dev/kmsg 2>/dev/null; echo "q2-stage2: $*"; }
getarg() { for w in $(cat /proc/cmdline) q2_root=rw qs_rot=270; do case "$w" in "$1="*) echo "${w#*=}"; return 0;; esac; done; return 1; }
ROOTDEV=/dev/nbd0
ROOTMODE=rw
NR=/mnt/newroot
R=/mnt/newroot

log "Applying SteamOS /etc overlay and sysusers..."
UP=$R/var/lib/overlays/etc/upper
if [ -d "$UP" ] && [ ! -e $R/etc/.q2-etc-merged ]; then
  cp -a "$UP/." "$R/etc/" 2>/dev/null
  ( cd "$UP" && find . -type c ) | while IFS= read -r f; do rm -rf "$R/etc/$f"; done
  date > $R/etc/.q2-etc-merged; log "folded SteamOS /etc overlay into /etc"
fi
for n in systemd-resolve systemd-timesync systemd-network; do
  grep -q "^$n:" $R/etc/group 2>/dev/null && continue
  id=$(grep -hE "^[ug][[:space:]]+$n[[:space:]]" $R/usr/lib/sysusers.d/*.conf 2>/dev/null | head -n 1 | awk "{print \$3}" | cut -d: -f1 | tr -cd 0-9)
  [ -n "$id" ] || continue
  echo "$n:x:$id:" >> $R/etc/group; grep -q "^$n:" $R/etc/gshadow 2>/dev/null || echo "$n:!*::" >> $R/etc/gshadow
  grep -q "^$n:" $R/etc/passwd || { echo "$n:x:$id:$id:$n:/:/usr/bin/nologin" >> $R/etc/passwd; grep -q "^$n:" $R/etc/shadow 2>/dev/null || echo "$n:!*:::::::" >> $R/etc/shadow; }
  log "added missing system user/group $n ($id)"
done
