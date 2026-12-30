# Linux 7.2 + NBD over USB-C NCM (usb0 = 10.42.0.2/24) protections & symlinks:
log "Configuring Linux 7.2 NBD over USB0 protections, DRM card0 symlink, and /opt/q2gl -> /opt/q2gpu..."
mkdir -p $NR/etc/udev/rules.d $NR/etc/NetworkManager/conf.d $NR/etc/systemd/system/multi-user.target.wants $NR/var/lib/q2
[ -e $NR/opt/q2gl ] || ln -s /opt/q2gpu $NR/opt/q2gl
echo 'KERNEL=="card1", SUBSYSTEM=="drm", SYMLINK+="dri/card0"' > $NR/etc/udev/rules.d/70-q2-drm-card0.rules
printf '[keyfile]\nunmanaged-devices=interface-name:usb0;interface-name:p2p*;interface-name:wifi-aware*\n' > $NR/etc/NetworkManager/conf.d/90-q2-wifi.conf
for u in usb-gadget.service usb-gadget-init.service usb-gadget.target usb-ncm-gadget@.service usb-ncm-dnsmasq@.service adbd.service adbd-pre.service adbd-post.service q2-growfs.service q2-autopc.service q2-vrbench.service q2-buttons.service firewalld.service; do
  ln -sfn /dev/null $NR/etc/systemd/system/$u
  rm -f $NR/etc/systemd/system/multi-user.target.wants/$u
done
printf '#!/bin/sh\necho "q2usbpc disabled in NBD mode to preserve usb0" > /dev/kmsg\nexit 0\n' > $NR/usr/bin/q2usbpc
chmod 755 $NR/usr/bin/q2usbpc
echo 1 > $NR/var/lib/q2/nobuttons
echo 1 > $NR/var/lib/q2/vrasync
mkdir -p $NR/home/steamos/.local/share/Steam/config
[ -e $NR/home/steamos/.local/share/Steam/config/legacy_actions.json ] || ln -sf /opt/steamvr/resources/config/legacy_actions.json $NR/home/steamos/.local/share/Steam/config/legacy_actions.json
log "Stage 2 setup complete!"
