#!/bin/bash
# Second half of preparing the SteamOS root: this project's own changes on top of quest2-steamos (runs through run_isolated.sh, after the generated prep script).
#   /mnt/newroot  the SteamOS root        /patches  staging folder made by quest2.sh: rootfs-patches/ + bin/ + firmware/
# Safe to run again: the prep script reinstalls the unpatched programs first.
set -euo pipefail
R=/mnt/newroot; P=/patches/rootfs-patches; B=/patches/bin; F=/patches/firmware; U=$R/etc/systemd/system
echo "installing the Linux 7.2 changes"

for p in "$P"/base/patches/*.patch; do patch -s -N -d "$R" -p1 < "$p"; done
rm -f "$R"/usr/bin/*.orig "$R"/usr/bin/*.rej

install -m 755 "$B"/q2camlive "$B"/q2blobs "$B"/q2ctltrack "$B"/q2kexec "$R/usr/bin/"
for d in usr/local/bin/busybox usr/bin/busybox-q2 usr/bin/q2busybox usr/lib/q2/busybox; do install -D -m 755 "$B/busybox" "$R/$d"; done
install -m 755 "$P"/base/files/{q2kmsg-udp,q2autovr,q2picture,q2ram,q2sleep,q2swap,q2lens,q2gpu,q2perf,q2power,q2hzwatch,q2video} "$P"/audio/q2audio "$P"/cam/q2camae "$P"/radios/q2radios "$P"/led/q2ledctl "$R/usr/bin/"
# two helper loops took 12 % of a core together; they only look for new processes and Android containers
sed -i 's/^  sleep 5$/  sleep 15/' "$R/usr/bin/q2vraffinity"; sed -i 's/^  sleep 2$/  sleep 10/' "$R/usr/bin/q2leptonlog"
# the loop that waits for SteamVR to end searched all processes every second; now it looks at the one it knows
sed -i 's/^  pgrep -u \$U -x vrserver >\/dev\/null || {/  [ "$(cat "\/proc\/${VSP:-0}\/comm" 2>\/dev\/null)" = vrserver ] || VSP=$(pgrep -o -u $U -x vrserver) || {/' "$R/usr/bin/q2vrtest"
install -m 755 "$B/libq2vrdisplay.so" "$R/usr/share/q2vr/"    # with sharpening (q2picture)
# the chip's video decoder, for streaming from a PC
install -D -m 644 -t "$R/usr/lib/q2video" "$B"/q2video/*.ko; install -m 644 "$P/base/units/q2-video.service" "$U/"; ln -sfn ../q2-video.service "$U/multi-user.target.wants/q2-video.service"
install -D -m 644 "$P/base/files/72-q2-video-decoder.rules" "$R/etc/udev/rules.d/72-q2-video-decoder.rules"
# "Restart" starts SteamOS again: q2restart needs the boot files inside SteamOS
install -m 755 "$P/base/files/q2restart" "$R/usr/bin/"; install -D -m 755 "$P/base/files/q2restart-jump" "$R/usr/lib/systemd/system-shutdown/q2restart"
install -D -m 644 -t "$R/usr/share/q2vr/boot" "$B"/boot/{Image,initramfs.cpio.gz,rootmap.slot}
mkdir -p "$U/reboot.target.wants"; ln -sfn ../q2-restart.service "$U/reboot.target.wants/q2-restart.service"
install -D -m 644 "$P/base/files/session-stop.conf" "$U/session-.scope.d/q2.conf"
# Steam's brightness slider in VR
install -D -m 755 "$B/driver_q2bright.so" "$R/opt/steamvr/drivers/q2bright/bin/linuxarm64/driver_q2bright.so"; install -m 644 "$P/q2bright/driver.vrdrivermanifest" "$R/opt/steamvr/drivers/q2bright/"
# SteamVR menus in medium quality. In the Steam menu the compositor needs 9.5 ms of GPU time per frame with 1 or 2 and 12.1 ms with 3, which drops every third frame at 72 Hz
mkdir -p "$R/var/lib/q2"; [ -e "$R/var/lib/q2/overlayq" ] || echo 2 > "$R/var/lib/q2/overlayq"
# 72 Hz gives the GPU 13.9 ms per frame, which leaves room for a sharper picture: 1620x1736 per eye instead of 1440x1542 costs about 0.6 ms
[ -e "$R/var/lib/q2/vrhz" ] || echo 72 > "$R/var/lib/q2/vrhz"; [ -e "$R/var/lib/q2/vrscale" ] || echo 1.27 > "$R/var/lib/q2/vrscale"
# the last step to the screen at 75 % size, enlarged by the screen hardware (needs msm.dpu_use_planar_cac=0): 7.1 instead of 8.7 ms per frame; sharpening makes up for the softness
[ -e "$R/var/lib/q2/panelscale" ] || echo 75 > "$R/var/lib/q2/panelscale"; [ -e "$R/var/lib/q2/sharpen" ] || echo 40 > "$R/var/lib/q2/sharpen"

install -D -m 644 "$P/base/files/50-q2-volume.conf" "$R/etc/wireplumber/wireplumber.conf.d/50-q2-volume.conf"

# Meta's own tracker (head and controllers), run from the headset's own partitions: island/
I=$R/usr/share/q2vr/island; mkdir -p "$I"
install -m 755 "$B"/{libq2island.so,q2islandhost,q2metapose} "$P"/island/{q2ctlhands,q2ctlver,q2vintf}.py "$I/"
install -m 755 "$P/island/q2island-inner.sh" "$R/usr/bin/q2island-inner"
install -D -m 644 "$P/island/q2-island.conf" "$U/q2-island.service.d/q2.conf"
for f in q2islandmount q2islandapex; do install -m 755 "$P/island/$f.py" "$R/usr/bin/$f"; done

mkdir -p "$U/multi-user.target.wants" "$U/sysinit.target.wants"
for f in "$P"/base/units/*.service "$P"/camera/*.service "$P"/radios/*.service; do rm -f "$U/${f##*/}"; install -m 644 "$f" "$U/"; done
for u in audio camae camd ctltrack radios telnet usb0 kmsgudp acm-shell buttons headtrack autovr swap lens gpu perf power sleep ram; do ln -sfn "../q2-$u.service" "$U/multi-user.target.wants/q2-$u.service"; done
for u in usb0 kmsgudp acm-shell; do ln -sfn "../q2-$u.service" "$U/sysinit.target.wants/q2-$u.service"; done
install -m 644 "$P/base/units/q2-hzwatch.path" "$U/"; ln -sfn ../q2-hzwatch.path "$U/multi-user.target.wants/q2-hzwatch.path"
install -D -m 644 "$P/base/files/71-q2-backlight.rules" "$R/etc/udev/rules.d/71-q2-backlight.rules"
install -D -m 644 "$P/base/files/72-q2-meta-gamepads.rules" "$R/etc/udev/rules.d/72-q2-meta-gamepads.rules"
rm -f "$U"/multi-user.target.wants/q2-{vr,desktop}.service    # started by quest2.sh or q2-autovr

rm -f "$R/usr/bin/q2offbutton" "$U/q2-offbutton.service" "$U/multi-user.target.wants/q2-offbutton.service"    # now part of q2sleep

# the root disk is on the USB network: nothing may reconfigure usb0
mkdir -p "$R/etc/systemd/network" "$R/etc/sysctl.d"
printf '[Match]\nName=usb0\n\n[Link]\nUnmanaged=yes\nRequiredForOnline=no\n' > "$R/etc/systemd/network/10-usb0-unmanaged.network"
printf 'vm.min_free_kbytes = 65536\nkernel.hung_task_timeout_secs = 30\n' > "$R/etc/sysctl.d/90-q2-nbd.conf"
ln -sfn /dev/null "$R/etc/systemd/network/99-default.link"    # never rename usb0 or change its address
# not useful here, or in the way: SteamOS's own access point would take over the Wi-Fi chip
rm -f "$U"/multi-user.target.wants/{softapmanager,iris-driver-rebind,avahi-daemon}.service "$U/sockets.target.wants/avahi-daemon.socket"
for u in systemd-networkd.service systemd-networkd.socket softapmanager.service iris-driver-rebind.service avahi-daemon.service avahi-daemon.socket; do ln -sfn /dev/null "$U/$u"; done
echo 1 > "$R/etc/q2-nosteam"

# These add Android network groups (3003-3005) that only the 4.19 kernel has; here they stop NetworkManager, polkit, resolved and timesyncd from starting
rm -f "$U"/*.service.d/q2-inet.conf
# folders the preparation made as root inside the steamos user's home (uid 1000)
for d in .config .local .local/share .local/share/Steam .local/share/Steam/config; do [ ! -d "$R/home/steamos/$d" ] || chown 1000:1000 "$R/home/steamos/$d"; done

# settings: only defaults, never overwrite what the user changed later
S=$R/var/lib/q2; mkdir -p "$S" "$R/var/log/q2"; rm -f "$S/nobuttons" "$S/novr"
def() { [ -e "$S/$1" ] || printf '%s' "${2:-}" > "$S/$1"; }
[ -e "$S/island72" ] || { rm -f "$S/island_off"; : > "$S/island72"; }    # earlier versions of this script switched Meta's tracker off
for f in island_nopc noaudio nobt noautostart; do def $f; done    # parts of the 4.19 port that this kernel replaces
def stayawake $'1\n'; def q2ht_camera $'0\n'; def vrhz $'90\n'; def eyeshift $'0\n'; def eyeswap $'1\n'; def volkeys $'volume\n'; def volmode $'shift\n'
# eyeswap: the panel's upper half is in front of the RIGHT eye
# Meta's raw controller pose -> SteamVR's controller frame (degrees, metres, left hand; mirrored for the right): measured in Quest OS, see NOTES.md
def meta_ctl_offset $'39.4 0 0 -0.007 0.03612 -0.03762\n'; def ctlmodel $'oculus_quest2_controller_\n'

mkdir -p "$R/usr/lib/firmware/ath11k/QCA6390/hw2.0"
install -m 644 "$F"/ath11k/* "$R/usr/lib/firmware/ath11k/QCA6390/hw2.0/"
if [ -d "$F/headset" ]; then
  mkdir -p "$R/usr/lib/firmware/qcom/sm8250/hollywood"
  install -m 644 "$F"/headset/{adsp,a650_zap}* "$R/usr/lib/firmware/qcom/sm8250/hollywood/"
  install -m 644 "$F"/headset/a650_{sqe.fw,gmu.bin} "$R/usr/lib/firmware/qcom/"
  install -m 644 "$F/headset/CM710X.bin" "$R/usr/lib/firmware/"
else echo "note: no audio firmware from the headset yet"; fi
# SteamVR's menu program needs OpenGL, which the desktop's Xvfb lacks: run it on a small hidden gamescope screen (see files/q2vrwebhelper)
W=$R/opt/steamvr/bin/vrwebhelper/linuxarm64
if [ -f "$W/vrwebhelper" ]; then
  [ "$(head -c 4 "$W/vrwebhelper" | od -An -tx1 | tr -d ' ')" != 7f454c46 ] || mv -f "$W/vrwebhelper" "$W/vrwebhelper.q2real"
  install -m755 "$P/base/files/q2vrwebhelper" "$W/vrwebhelper"
fi
# SteamVR looks for its button layouts for older games (config/legacy_actions.json) and controller translations (input/remapping_*.json) in the folder it
# is started from: without these links, games without their own SteamVR layout get no buttons at all
for d in config input; do [ -e "$R/opt/steamvr/bin/linuxarm64/$d" ] || ln -s "../../resources/$d" "$R/opt/steamvr/bin/linuxarm64/$d"; done
# Steam's Performance tab. The version in the image forgets what was chosen, so the profile and GPU clock switches jump back: a newer one from tools/build_steamos_manager.sh
if [ -f "$B/steamos-manager" ]; then
  install -m755 "$B/steamos-manager" "$R/usr/lib/steamos-manager"; install -m755 "$B/steamosctl" "$R/usr/bin/steamosctl"; install -m644 "$P/base/files/quest-2.toml" "$R/usr/share/steamos-manager/devices/"
else install -m644 "$P/base/files/quest-2-old.toml" "$R/usr/share/steamos-manager/devices/quest-2.toml"; echo "note: profiles in Steam's Performance tab jump back, see tools/build_steamos_manager.sh"; fi
install -m 755 "$B/driver_q2hmd.so" "$R/usr/share/q2vr/"    # lens centres from the factory data, refresh rates to choose from
python3 "$P/base/patch_vrbuffer.py" "$R/opt/steamvr/bin/linuxarm64/vrcompositor" || echo "note: SteamVR can quit when a window is dragged"
# The picture streamed from a PC comes in two parts (sharp centre, wide surround) and in video colours.  Only SteamVR's "achromatic" lens shaders
# handle that, without them it is pink.  q2chroma.py gives them the full lens correction, so they can be used all the time, and adds one for
# SteamVR's menus on top of the stream (q2stream.spv).  It also makes every picture of the stream visible, not only one in 16.
# After patch_vrbuffer.py: both change vrcompositor.
install -m 755 "$P/base/files/q2chroma.py" "$R/usr/share/q2vr/"; install -m 644 "$P/base/files/q2stream.spv" "$R/usr/share/q2vr/"
python3 "$P/base/files/q2chroma.py" "$R/opt/steamvr" && sed -i 's/^ACHRO=false; .*/ACHRO=true   # needed for streaming, full lens correction through q2chroma.py/' "$R/usr/bin/q2vrtest"
grep -q '^ACHRO=true' "$R/usr/bin/q2vrtest" || echo "note: the picture streamed from a PC will be pink"
# one battery in Steam: the charger driver looks like a second one with 0 %, so UPower must not see it (charging is not affected)
mkdir -p "$R/etc/systemd/system/upower.service.d"
printf '[Service]\nInaccessiblePaths=-%s\n' "/sys/devices/platform/soc@0/c440000.spmi/spmi-0/0-02/c440000.spmi:pmic@2:charger@1000/power_supply/quest2-charger" > "$R/etc/systemd/system/upower.service.d/q2-onebattery.conf"
python3 "$P/base/patch_gamescope.py" "$R/usr/bin/gamescope" || echo "note: Steam can crash at the start; games then have no picture until SteamVR restarts"
# starting Steam ends leftover gamescope screens: only its own, not the menu's
sed -i 's|pgrep -u "$U" -x gamescope-wl|pgrep -u "$U" -f "^/tmp/q2gamescope-vr "|' "$R/usr/bin/q2steam"
# Steam on the user's normal message bus: on a private one it never found steamos-manager, so its Performance tab had no profiles and no GPU clock
sed -i 's#^command -v dbus-run-session >/dev/null 2>&1 && RUN="dbus-run-session --"$#if [ -S "/run/user/$UIDN/bus" ]; then RUN="env DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/$UIDN/bus"; else RUN="dbus-run-session --"; fi#' "$R/usr/bin/q2steam"
# "Desktop" in Steam's list of programs: WAYLAND_DISPLAY is there but empty, and KWin then looks for a Wayland screen that does not exist
sed -i 's#^export DISABLE_GAMESCOPE_WSI=1; unset ENABLE_GAMESCOPE_WSI$#[ -n "${WAYLAND_DISPLAY:-}" ] || unset WAYLAND_DISPLAY\n&#' "$R/usr/bin/q2steam"
[ "$(grep -cE '^if \[ -S "/run/user/\$UIDN/bus|^\[ -n "\$\{WAYLAND_DISPLAY' "$R/usr/bin/q2steam")" = 2 ] || { echo "q2steam has changed: bus or Desktop fix does not fit"; exit 1; }
# now that Steam reaches steamos-manager: no factory reset, formatting, BIOS or dock updates from its menu (they run as root; this is not a Steam Deck)
install -m644 "$P/base/files/platform.toml" "$R/usr/share/steamos-manager/platform.toml"
for l in bin lib sbin; do [ -L "$R/$l" ] || { echo "/$l is no longer a link to /usr: this disk would not start"; exit 1; }; done
echo "root filesystem ready"
