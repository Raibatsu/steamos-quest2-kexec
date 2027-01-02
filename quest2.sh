#!/bin/bash
# quest2.sh - build everything and boot a Quest 2 into SteamOS + SteamVR with one command. Run it as your normal user; it asks for sudo when needed.
#
#   ./quest2.sh          do everything that is still missing, boot SteamOS, start SteamVR
#   ./quest2.sh setup    only download and build (the headset is not needed)
#   ./quest2.sh test     rehearse the boot: copies the files and checks the memory, stays in Quest OS
#   ./quest2.sh install  copy SteamOS to the headset's internal storage, as one 64 GB file next to your Quest data, and start it from there
#                        (from then on ./quest2.sh starts that copy; ./quest2.sh pc starts the one on this PC)
#                        (Q2_DISK_GB=32 chooses another size; it is smaller by itself if the headset has less free space)
#   ./quest2.sh grow     make that file 64 GB (or Q2_DISK_GB) large; everything in SteamOS stays
#   ./quest2.sh app      after install: put an app on the headset that starts SteamOS without the PC
#   ./quest2.sh vr       start SteamVR (SteamOS is already running)
#   ./quest2.sh hz 90    refresh rate of the screen: 72 (the default, the most time per picture) or 90; restarts SteamVR
#   ./quest2.sh sharpen 50   sharpen the picture, 0 (off) to 100
#   ./quest2.sh shell    open a root shell on the headset
#   ./quest2.sh stop     shut the headset down cleanly and stop the servers on this PC
#
# Everything is kept in ~/quest2 (change it with Q2_HOME=/some/folder). Finished steps are skipped the next time; a step runs again when its files in
# this repository change. The SteamOS disk is only created once, so what you install on it stays. On the headset only temporary files in
# /data/local/tmp are written, and with "install" the file /data/q2linux/steamos.img.
set -euo pipefail
REPO=$(cd "$(dirname "$(readlink -f "$0")")" && pwd); L72=$REPO/linux72
W=${Q2_HOME:-$HOME/quest2}
export Q2_BOOT_DIR=$W/boot Q2_DISK_IMG=${Q2_DISK_IMG:-$W/disk.img} Q2_KMSG_LOG=$W/headset-kernel.log
HEAD=10.42.0.2; USB_MAC=02:51:4B:58:00:01; JOBS=${JOBS:-$(nproc)}
KERNEL_419=4.19.325-cip128-st12          # the Quest OS kernel the module is built for
DISK_GB=${Q2_DISK_GB:-64}; case "$DISK_GB" in *[!0-9]*|"") echo "Q2_DISK_GB must be a whole number"; exit 1;; esac    # size of SteamOS on the headset
export GIT_TERMINAL_PROMPT=0

# exact versions of everything that is downloaded
LINUX_URL=https://github.com/overpressure/linux;                     LINUX_REV=a47ef53148a9bcf3e46156bfd15cfaad4b5058cd
PORT_URL=https://github.com/URFAVF3MBOY/quest2-steamos
PORT_KERNEL_REV=cdda29c                  # kernel layer and camera tools
PORT_HMD_REV=6cf7831                     # SteamVR headset driver: the version whose binary the image has
PORT_INIT_REV=6af9f8f                    # boot script the disk preparation is generated from
HORIZON_URL=https://github.com/facebookincubator/oculus-linux-kernel;     HORIZON_REV=6bde5fc06b252c97761bc0963dd13c1abcf377ab
VULKAN_URL=https://github.com/KhronosGroup/Vulkan-Headers;                VULKAN_REV=b379292b2ab6df5771ba9870d53cf8b2c9295daf
BUSYBOX_URL=https://busybox.net/downloads/busybox-1.36.1.tar.bz2;         BUSYBOX_SHA=b8cc24c9574d809e7279c3be349795c5d5ceb6fdf19ca709f80cde50e47de314
PORT_IMG_URL=$PORT_URL/releases/download/v0.1/boot_steamos.img;           PORT_IMG_SHA=9a36770c9292afd9a415ec1bba084bfcf58b3026f61bef573f9c539b89fce137
VALVE_URL=https://steamdeck-images.steamos.cloud/vr/20260921.6090922/deckard-20260921.6090922-0.5.0.raucb
ROOTFS_SHA=5c53ff2ed7dc78f313a19fc9224aa07e7fb63271b811a4ada295441a0361e6a8
CAIBX_SHA=26e3841a5ff5ed6a97eed03ca9379ee3e66420700ec62c7670fe9a8032b3dd5c
WIFI_URL=https://gitlab.com/kernel-firmware/linux-firmware/-/raw/9a2a3333228a853a6e1f0fbb4ce0176335c337df/ath11k/QCA6390/hw2.0
WIFI_SHA="amss.bin=8ab2a06422e3989012df423bb6a156fde2c3feb4cd5db4c5d3588f674dc872ff board-2.bin=4aa9f0fe15e9e2b6f9bb13b7187ed8ce035d9d46fb65fac5d5eba2c4e7edc091 m3.bin=1921d25edb52f90a7a0acc7275861e14399f904d579aae9f7ab1c4d28533fad6"

say()  { printf '\n\033[1m== %s\033[0m\n' "$*"; }
note() { printf '   %s\n' "$*"; }
die()  { printf '\n\033[1;31mSTOPPED:\033[0m %s\n' "$*" >&2; exit 1; }
# quiet LOGNAME command...: long builds go to a log file; on failure the end of it is shown
quiet() { local log=$W/logs/$1.log; shift; "$@" >> "$log" 2>&1 || { tail -n 25 "$log" >&2; die "that step failed; full log: $log"; }; }
key()  { (cd "$REPO" && find "$@" -type f ! -name '*.o' ! -name '*.ko' ! -name '*.cmd' ! -name '*.mod*' ! -name 'Module.symvers' ! -name 'modules.order' ! -path '*/__pycache__/*' -print0 | sort -z | xargs -0 sha256sum | sha256sum | cut -c1-16); }
headset_files() { [ ! -d "$W/firmware/headset" ] || echo +headset; }
fresh() { [ "$(cat "$W/done/$1" 2>/dev/null)" = "$2" ]; }      # fresh STEP KEY: finished before, with the same input files?
finished() { echo "$2" > "$W/done/$1"; }
download() { # URL FILE SHA256
  [ -f "$2" ] && echo "$3  $2" | sha256sum --quiet -c - >/dev/null 2>&1 && return 0
  note "downloading ${2##*/}"; mkdir -p "$(dirname "$2")"
  curl -fL --retry 5 --retry-delay 3 -C - --progress-bar -o "$2.part" "$1" || { rm -f "$2.part"; curl -fL --retry 5 --progress-bar -o "$2.part" "$1"; } || die "could not download $1"
  echo "$3  $2.part" | sha256sum --quiet -c - || { rm -f "$2.part"; die "$1 is not the expected file (checksum differs)"; }
  mv "$2.part" "$2"
}
source_tree() { # DIR URL REVISION: a clean checkout of exactly that revision
  if [ ! -e "$1/.git" ]; then git init -q "$1"; git -C "$1" remote add origin "$2"; fi
  if ! git -C "$1" cat-file -e "$3^{commit}" 2>/dev/null; then note "downloading ${1##*/} (source code)"; git -C "$1" fetch --progress --depth 1 origin "$3" || die "could not download $2 at $3"; fi
  git -C "$1" checkout -q -f "$3" && git -C "$1" clean -q -fdx
}

# ---------------------------------------------------------------- build steps
step_tools() {
  local miss=() c
  for c in git make gcc bc bison flex cpio dtc fdtput python3 curl patch clang ld.lld llvm-nm glslangValidator aarch64-linux-gnu-gcc unsquashfs btrfs unshare adb nmcli telnet perl; do command -v $c >/dev/null || miss+=($c); done
  echo '#include <openssl/opensslv.h>' | gcc -E - >/dev/null 2>&1 || miss+=(openssl-headers)
  echo '#include <libelf.h>' | gcc -E - >/dev/null 2>&1 || miss+=(libelf-headers)
  python3 -c 'from compression import zstd' 2>/dev/null || python3 -c 'import zstandard' 2>/dev/null || miss+=(python-zstandard)
  [ ${#miss[@]} = 0 ] && return 0
  say "Installing missing tools: ${miss[*]}"
  if command -v pacman >/dev/null; then sudo pacman -S --needed base-devel git bc cpio dtc python python-zstandard openssl libelf perl curl patch clang lld llvm glslang aarch64-linux-gnu-gcc squashfs-tools btrfs-progs android-tools networkmanager inetutils
  elif command -v apt-get >/dev/null; then sudo apt-get update && sudo apt-get install build-essential git bc bison flex cpio device-tree-compiler python3 python3-zstandard libssl-dev libelf-dev perl curl patch clang lld llvm glslang-tools gcc-aarch64-linux-gnu libc6-dev-arm64-cross squashfs-tools btrfs-progs adb network-manager telnet
  else die "please install these with your package manager, then run this again: ${miss[*]}"; fi || die "the tools were not installed"
  hash -r; for c in "${miss[@]}"; do case $c in *-headers|python-*) ;; *) command -v "$c" >/dev/null || die "$c is still missing";; esac; done
}

step_port() { # programs of the quest2-steamos project: its published boot image, plus two versions of its source
  download "$PORT_IMG_URL" "$W/downloads/boot_steamos.img" "$PORT_IMG_SHA"
  local k; k=$(key linux72/host/unpack_ramdisk.py)
  fresh ramdisk "$k" || { rm -rf "$W/ramdisk"; quiet ramdisk python3 -I "$L72/host/unpack_ramdisk.py" "$W/downloads/boot_steamos.img" "$W/ramdisk"; finished ramdisk "$k"; }
  local r; for r in "$PORT_KERNEL_REV" "$PORT_INIT_REV" "$PORT_HMD_REV"; do
    [ -e "$W/src/port-$r/.complete" ] && continue
    note "downloading quest2-steamos ($r)"
    [ -d "$W/src/port.git" ] || git clone -q --bare --filter=blob:none "$PORT_URL" "$W/src/port.git" || die "could not download $PORT_URL"
    rm -rf "$W/src/port-$r"; mkdir -p "$W/src/port-$r"
    git -C "$W/src/port.git" archive "$r" kernel image/src steamos-install | tar -x -C "$W/src/port-$r" || die "could not read quest2-steamos $r"
    touch "$W/src/port-$r/.complete"
  done
}

step_kernel() {
  local k; k=$(key linux72/dts linux72/drivers linux72/patches linux72/hollywood-kexec.config linux72/tools/apply_upstream_layer.sh)$LINUX_REV$PORT_KERNEL_REV
  fresh kernel "$k" && return 0
  say "Building Linux 7.2 (the longest step)"
  local S=$W/src/linux O=$W/build/linux Q=arch/arm64/boot/dts/qcom; rm -f "$W/logs/kernel.log"
  source_tree "$S" "$LINUX_URL" "$LINUX_REV"; cd "$S"
  quiet kernel bash "$L72/tools/apply_upstream_layer.sh" "$S" "$W/src/port-$PORT_KERNEL_REV"
  quiet kernel git apply "$L72/patches/kexec-over-upstream.patch"
  quiet kernel git apply "$L72/patches/audio-charger-kbuild.patch"
  quiet kernel git apply "$L72/patches/cdsp-bus-vote.patch"
  quiet kernel git apply "$L72/patches/adc5-lens-position.patch"
  quiet kernel git apply "$L72/patches/gpu-undervolt.patch"
  quiet kernel git apply "$L72/patches/dpu-sharpen.patch"
  quiet kernel git apply "$L72/patches/dma-ram-check.patch"
  quiet kernel git apply "$L72/patches/late-ram.patch"
  quiet kernel git apply "$L72/patches/smmu-secure-banks.patch"
  quiet kernel git apply "$L72/patches/dpu-vig-first.patch"
  cp "$L72"/dts/* $Q/
  cp "$L72/hollywood-kexec.config" arch/arm64/configs/
  cp "$L72/drivers/panel-oculus-hollywood-jdi.c" drivers/gpu/drm/panel/
  cp "$L72/drivers/qcom-pm8150l-lcdb.c" drivers/regulator/
  cp "$L72/drivers/quest2_charger.c" drivers/power/supply/
  cp "$L72/drivers/q2late.c" drivers/misc/; grep -q q2late drivers/misc/Makefile || echo 'obj-y += q2late.o' >> drivers/misc/Makefile
  cp "$L72/drivers/q2ram.c" drivers/misc/; grep -q q2ram drivers/misc/Makefile || echo 'obj-y += q2ram.o' >> drivers/misc/Makefile
  cp "$L72"/drivers/audio/{ak4331,cm710x}* sound/soc/codecs/
  cp "$L72/drivers/audio/q6afe.c" sound/soc/qcom/qdsp6/
  cp "$L72/drivers/audio/sm8250.c" sound/soc/qcom/
  mkdir -p "$O"; cp arch/arm64/configs/gabe_defconfig "$O/.config"
  local M=(make "O=$O" ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu-)
  quiet kernel env ARCH=arm64 scripts/kconfig/merge_config.sh -m -O "$O" "$O/.config" arch/arm64/configs/hollywood.config arch/arm64/configs/hollywood-kexec.config
  quiet kernel "${M[@]}" olddefconfig
  local o; for o in CHARGER_QUEST2 SND_SOC_CM710X ATH11K_PCI BLK_DEV_NBD BTRFS_FS REGULATOR_QCOM_PM8150L_LCDB; do grep -q "^CONFIG_$o=y" "$O/.config" || die "kernel option $o is missing from the configuration"; done
  quiet kernel "${M[@]}" -j"$JOBS" Image qcom/sm8250-oculus-hollywood-kexec.dtb
  cp "$O/arch/arm64/boot/Image" "$Q2_BOOT_DIR/Image-linux72"; cp "$O/$Q/sm8250-oculus-hollywood-kexec.dtb" "$Q2_BOOT_DIR/"
  quiet kernel "${M[@]}" modules_prepare
  quiet kernel env JOBS="$JOBS" bash "$L72/drivers/q2video/build.sh" "$S" "$O" "$W/build/q2video" "$W/tools/q2video"
  cd "$W"; finished kernel "$k"
}

step_module() {
  local k; k=$(key loader patches/horizon-extract-cert.patch)$HORIZON_REV
  fresh module "$k" && return 0
  local S=$W/src/horizon O=$W/build/horizon; rm -f "$W/logs/module.log"
  local M=(make -C "$S" "O=$O" LOCALVERSION= ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- CLANG_TRIPLE=aarch64-linux-gnu- CC=clang LD=ld.lld AR=llvm-ar NM=llvm-nm OBJCOPY=llvm-objcopy OBJDUMP=llvm-objdump STRIP=llvm-strip)
  local kk; kk=$(key loader/horizon.config patches/horizon-extract-cert.patch)$HORIZON_REV
  if ! fresh horizon "$kk"; then
    say "Building Meta's kernel source (needed to compile the boot module)"
    source_tree "$S" "$HORIZON_URL" "$HORIZON_REV"
    quiet module patch -d "$S" -p1 -i "$REPO/patches/horizon-extract-cert.patch"
    rm -rf "$O"; mkdir -p "$O"; cp "$REPO/loader/horizon.config" "$O/.config"
    quiet module "${M[@]}" olddefconfig
    quiet module "${M[@]}" -j"$JOBS" vmlinux modules_prepare
    quiet module env -C "$O" scripts/mod/modpost -m -o Module.symvers vmlinux
    [ "$(wc -l < "$O/Module.symvers")" -gt 10000 ] || die "the symbol list of Meta's kernel is incomplete"
    finished horizon "$kk"
  fi
  say "Building the boot module"
  rm -rf "$W/build/loader"; mkdir -p "$W/build/loader"; cp "$REPO"/loader/{Makefile,*.c,*.h,*.S} "$W/build/loader/"
  quiet module "${M[@]}" "M=$W/build/loader" modules
  modinfo -F vermagic "$W/build/loader/quest_kexec.ko" | grep -q "^$KERNEL_419 " || die "the module was built for the wrong kernel"
  cp "$W/build/loader/quest_kexec.ko" "$Q2_BOOT_DIR/"; finished module "$k"
}

step_stage1() { # busybox, the small ARM tools and the RAM disk
  local k; k=$(key linux72/stage1/init linux72/tools/q2kexec.c linux72/tools/q2dm.c linux72/tools/q2pin.c linux72/tools/q2map.h linux72/tools/q2camlive-mask-init.patch linux72/rootfs-patches/island/host.c linux72/rootfs-patches/island/shim.c linux72/rootfs-patches/q2bright/driver_q2bright.cpp linux72/rootfs-patches/q2hmd/lens-centres.patch linux72/rootfs-patches/island/metapose-eyes.patch linux72/patches/steamvr-layer-sharpen.patch)$PORT_HMD_REV$BUSYBOX_SHA$(headset_files)
  fresh stage1 "$k" && return 0
  say "Building the start-up RAM disk and tools"; rm -f "$W/logs/stage1.log"
  local BB=$W/build/busybox T=$W/tools S=$W/build/stage1 C=$W/build/q2cam p
  download "$BUSYBOX_URL" "$W/downloads/busybox-1.36.1.tar.bz2" "$BUSYBOX_SHA"
  rm -rf "$BB" "$S" "$C"; mkdir -p "$BB" "$T" "$S"/{bin,sbin,etc,lib/firmware/qcom/sm8250/hollywood} "$C"
  tar -xjf "$W/downloads/busybox-1.36.1.tar.bz2" -C "$BB" --strip-components=1
  quiet stage1 make -C "$BB" defconfig
  sed -i 's/^# CONFIG_STATIC is not set/CONFIG_STATIC=y/; s/^CONFIG_TC=y/# CONFIG_TC is not set/' "$BB/.config"    # tc does not build with current kernel headers
  quiet stage1 make -C "$BB" -j"$JOBS" ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- busybox
  install -m 755 "$BB/busybox" "$T/busybox"
  quiet stage1 aarch64-linux-gnu-gcc -O2 -static -o "$T/q2kexec" "$L72/tools/q2kexec.c"
  for p in q2dm q2pin; do quiet stage1 aarch64-linux-gnu-gcc -O2 -static -o "$T/$p" "$L72/tools/$p.c"; done
  mkdir -p "$C/image/src"; cp -r "$W/src/port-$PORT_KERNEL_REV/image/src/q2cam" "$C/image/src/"
  quiet stage1 patch -d "$C" -p1 -i "$L72/tools/q2camlive-mask-init.patch"
  for p in q2camlive_main:q2camlive q2blobs:q2blobs q2ctltrack:q2ctltrack; do
    quiet stage1 env -C "$C/image" aarch64-linux-gnu-gcc -O2 -static -nostdlib -ffreestanding -fno-stack-protector -fno-builtin -nostdinc \
      -isystem "$(aarch64-linux-gnu-gcc -print-file-name=include)" -Isrc/q2cam/inc -Isrc/q2cam -w -o "$T/${p##*:}" "src/q2cam/${p%%:*}.c"
  done
  # three small programs around Meta's tracker (see rootfs-patches/island); no Android SDK needed, upstream has link stubs for its C library
  local I=$W/src/port-$PORT_KERNEL_REV/image/src/island P=$L72/rootfs-patches/island
  local A=(clang --target=aarch64-linux-android30 -O2 -ffreestanding -fno-builtin -fno-stack-protector -nostdlib -fuse-ld=lld)
  quiet stage1 "${A[@]}" -shared -fPIC -Wl,-soname,libq2island.so -o "$T/libq2island.so" "$P/shim.c" "$I/stub/libc.so" "$I/stub/libdl.so"
  quiet stage1 "${A[@]}" -fPIE -pie -Wl,-z,now -Wl,--dynamic-linker=/system/bin/linker64 -o "$T/q2islandhost" "$P/host.c" "$I/stub/libc.so" "$I/stub/libdl.so"
  rm -rf "$W/build/metapose"; mkdir -p "$W/build/metapose/src/island"; cp "$I/metapose.c" "$W/build/metapose/src/island/"; quiet stage1 patch -d "$W/build/metapose" -p1 -i "$P/metapose-eyes.patch"
  quiet stage1 clang --target=aarch64-linux-gnu -O2 -static -nostdlib -ffreestanding -fno-builtin -fno-math-errno -fno-stack-protector -fuse-ld=lld -Wl,-z,noexecstack -o "$T/q2metapose" "$W/build/metapose/src/island/metapose.c"
  # the headset driver, with the lens centres from the headset's own factory data
  local D=$W/build/hmd; rm -rf "$D"; mkdir -p "$D/src"; cp -r "$W/src/port-$PORT_HMD_REV/image/src/hmd" "$D/src/"; quiet stage1 patch -d "$D" -p1 -i "$L72/rootfs-patches/q2hmd/lens-centres.patch"
  quiet stage1 clang --target=aarch64-linux-gnu -w -shared -nostdlib -fuse-ld=lld -Wl,-soname,libc.so.6 -o "$D/libc.so.6" "$D/src/hmd/libcstub.c"
  quiet stage1 clang++ --target=aarch64-linux-gnu -O2 -fPIC -shared -nostdlib -ffreestanding -fno-exceptions -fno-rtti -fno-threadsafe-statics -fno-math-errno -fno-stack-protector -fvisibility=hidden -std=c++17 \
    -isystem "$D/src/hmd/stub" -I"$D/src/hmd" -fuse-ld=lld -Wl,--version-script="$D/src/hmd/exports.map" -Wl,--no-undefined -Wl,-soname,driver_q2hmd.so -o "$T/driver_q2hmd.so" "$D/src/hmd/driver_q2hmd.cpp" "$D/libc.so.6"
  # the display layer for SteamVR, with sharpening added
  local V=$W/build/layer; rm -rf "$V"; cp -r "$W/src/port-$PORT_KERNEL_REV/image/src/layer" "$V"; quiet stage1 patch -d "$V" -p1 -i "$L72/patches/steamvr-layer-sharpen.patch"
  source_tree "$W/src/vulkan-headers" "$VULKAN_URL" "$VULKAN_REV"
  quiet stage1 glslangValidator -V --target-env vulkan1.1 --vn q2warp_spv -o "$V/q2warp_spv.h" "$V/q2warp.comp"
  A=(clang --target=aarch64-linux-gnu -O2 -mno-outline-atomics -fPIC -shared -nostdlib -ffreestanding -fno-stack-protector -fvisibility=hidden -fuse-ld=lld -Wl,-s)
  quiet stage1 "${A[@]}" -Wl,-soname,libc.so.6 -o "$V/libc.so.6" "$V/libcstub.c"
  quiet stage1 "${A[@]}" -I"$W/src/vulkan-headers/include" -Wl,-soname,libq2vrdisplay.so -o "$T/libq2vrdisplay.so" "$V/q2vrdisplay.c" "$V/libc.so.6"
  # the small SteamVR driver behind Steam's brightness slider
  local H=$W/src/port-$PORT_KERNEL_REV/image/src/hmd
  echo 'void strcmp(){} void vsnprintf(){} void open(){} void close(){} void write(){} void nanosleep(){} void pthread_create(){} void memcpy(){} void memset(){}' > "$V/brightstub.c"
  quiet stage1 "${A[@]}" -w -Wl,-soname,libc.so.6 -o "$V/brightstub.so" "$V/brightstub.c"
  quiet stage1 "${A[@]}" -x c++ -std=c++17 -fno-exceptions -fno-rtti -fno-threadsafe-statics -I"$H/stub" -I"$H" -Wl,-soname,driver_q2bright.so -o "$T/driver_q2bright.so" "$L72/rootfs-patches/q2bright/driver_q2bright.cpp" -x none "$V/brightstub.so"
  cp "$T/busybox" "$T/q2kexec" "$T/q2dm" "$S/bin/"; cp "$W"/ramdisk/usr/share/q2fw/a650_{sqe.fw,gmu.bin} "$S/lib/firmware/qcom/"
  if [ -d "$W/firmware/headset" ]; then     # better: the versions this headset came with
    cp "$W"/firmware/headset/a650_{sqe.fw,gmu.bin} "$S/lib/firmware/qcom/"; cp "$W"/firmware/headset/a650_zap.* "$S/lib/firmware/qcom/sm8250/hollywood/"
  fi
  install -m 755 "$L72/stage1/init" "$S/init"
  echo 'root::0:0:root:/root:/bin/sh' > "$S/etc/passwd"; echo 'root:x:0:' > "$S/etc/group"
  (cd "$S" && find . | LC_ALL=C sort | cpio -o -H newc --owner=0:0 --quiet | gzip -9n) > "$Q2_BOOT_DIR/initramfs-linux72.cpio.gz"
  # second archive with one file, /rootmap: an empty 64 KiB slot at a 4 KiB boundary that boot_quest2.sh fills in on the headset (see q2map.h)
  python3 -I - "$Q2_BOOT_DIR/initramfs-linux72.cpio.gz" "$Q2_BOOT_DIR/rootmap.slot" <<'PY'
import sys
def entry(name, data, mode):
    n = name.encode() + b"\0"
    h = b"070701" + b"".join(b"%08x" % v for v in (1, mode, 0, 0, 1, 0, len(data), 0, 0, 0, 0, len(n), 0)) + n
    return h + b"\0" * (-len(h) % 4) + data + b"\0" * (-len(data) % 4)
f = open(sys.argv[1], "r+b"); size = f.seek(0, 2); head = len(entry("rootmap", b"", 0))
f.write(b"\0" * (-(size + head) % 4096)); slot = f.tell() + head
f.write(entry("rootmap", bytes(65536), 0o100600) + entry("TRAILER!!!", b"", 0))
open(sys.argv[2], "w").write(str(slot // 4096))
PY
  cp "$T/q2kexec" "$T/q2pin" "$Q2_BOOT_DIR/"; finished stage1 "$k"
}

step_bundle() {
  local k; k=$(cat "$Q2_BOOT_DIR"/{Image-linux72,initramfs-linux72.cpio.gz,quest_kexec.ko,q2kexec,q2pin} | sha256sum | cut -c1-16)$(key linux72/tools linux72/host)
  fresh bundle "$k" && return 0
  say "Putting the boot files together"
  cp "$L72"/tools/{boot_quest2.sh,kexec_l2l.sh,kxc.sh,make_claim_dtbs.sh} "$Q2_BOOT_DIR/"
  cp "$L72"/host/{nbd_server,kmsg_udp_recv,tn}.py "$L72/tools/make_q2kexec_dtb.py" "$Q2_BOOT_DIR/host/"
  cd "$Q2_BOOT_DIR"; rm -rf dtb
  BASES="120 130 140" quiet bundle bash make_claim_dtbs.sh sm8250-oculus-hollywood-kexec.dtb Image-linux72 initramfs-linux72.cpio.gz dtb fan
  sha256sum Image-linux72 initramfs-linux72.cpio.gz quest_kexec.ko q2kexec q2pin rootmap.slot sm8250-oculus-hollywood-kexec.dtb kxc.sh dtb/*.dtb > MANIFEST.sha256
  cd "$W"; finished bundle "$k"
}

servers_running() { pgrep -f 'nbd_server\.py' >/dev/null; }

step_disk() {
  local k e; k=$(key linux72/rootfs-patches)$(cat "$W/done/stage1" "$W/done/kernel" | tr -d "\n")
  [ -f "$Q2_DISK_IMG" ] && fresh disk "$k" && return 0
  servers_running && die "the headset may be using the SteamOS disk. Run '$0 stop' first"
  if [ ! -f "$Q2_DISK_IMG" ]; then
    say "Downloading SteamOS from Valve (several GB; this can take an hour)"
    if ! echo "$CAIBX_SHA  $W/downloads/rootfs.img.caibx" | sha256sum --quiet -c - >/dev/null 2>&1; then
      note "downloading Valve's file list"; curl -fL --retry 5 --progress-bar -o "$W/downloads/valve.raucb" "$VALVE_URL" || die "could not download $VALVE_URL"
      rm -rf "$W/downloads/valve"; quiet disk unsquashfs -no-xattrs -d "$W/downloads/valve" "$W/downloads/valve.raucb"
      for e in $(find "$W/downloads/valve" -name '*.caibx'); do echo "$CAIBX_SHA  $e" | sha256sum --quiet -c - >/dev/null 2>&1 && cp "$e" "$W/downloads/rootfs.img.caibx"; done
      echo "$CAIBX_SHA  $W/downloads/rootfs.img.caibx" | sha256sum --quiet -c - || die "Valve's bundle does not contain the expected SteamOS version"
      rm -rf "$W/downloads/valve" "$W/downloads/valve.raucb"
    fi
    python3 -I "$L72/host/fetch_steamos.py" "$W/src/port-$PORT_KERNEL_REV/steamos-install" "$W/downloads/rootfs.img.caibx" "$W/downloads/disk.new" "$ROOTFS_SHA" || die "the SteamOS download did not finish; run this again to continue it"
    mv "$W/downloads/disk.new" "$Q2_DISK_IMG"
  fi
  say "Preparing the SteamOS disk for the Quest 2 (needs sudo to mount it)"
  for e in $WIFI_SHA; do download "$WIFI_URL/${e%%=*}" "$W/firmware/ath11k/${e%%=*}" "${e#*=}"; done
  python3 -I "$L72/rootfs-patches/base/make_prep.py" "$W/src/port-$PORT_INIT_REV/image/src/init/init" "$W/build/prep.sh" || die "could not create the disk preparation script"
  rm -rf "$W/build/stage"; mkdir -p "$W/build/stage"
  cp -r "$L72/rootfs-patches" "$W/firmware" "$W/build/stage/"; cp -r "$W/tools" "$W/build/stage/bin"
  mkdir -p "$W/build/stage/bin/boot"; cp "$Q2_BOOT_DIR/Image-linux72" "$W/build/stage/bin/boot/Image"; cp "$Q2_BOOT_DIR/initramfs-linux72.cpio.gz" "$W/build/stage/bin/boot/initramfs.cpio.gz"; cp "$Q2_BOOT_DIR/rootmap.slot" "$W/build/stage/bin/boot/"
  sudo bash "$L72/host/prepare_disk.sh" "$Q2_DISK_IMG" "$W/ramdisk" "$W/build/prep.sh" "$W/build/stage" > "$W/logs/prepare.log" 2>&1 || { tail -n 25 "$W/logs/prepare.log" >&2; die "preparing the disk failed; full log: $W/logs/prepare.log"; }
  finished disk "$k"
}

step_network() { # a fixed address for the headset's USB network; it never becomes the default route
  local c
  while IFS= read -r c; do [ "$(nmcli -g 802-3-ethernet.mac-address connection show uuid "$c" 2>/dev/null | tr -d '\\' | tr a-f A-F)" = "$USB_MAC" ] && return 0; done < <(nmcli -g UUID connection show)
  say "Setting up the USB network"
  nmcli connection add type ethernet con-name quest2-usb ifname '*' ethernet.mac-address $USB_MAC ipv4.method manual ipv4.addresses 10.42.0.1/24 ipv4.never-default yes ipv6.method disabled >/dev/null || die "NetworkManager did not accept the USB network"
  if systemctl is-active -q firewalld 2>/dev/null; then nmcli connection modify quest2-usb connection.zone trusted; fi
  if systemctl is-active -q ufw 2>/dev/null; then sudo ufw allow from $HEAD to 10.42.0.1 port 10809 proto tcp; sudo ufw allow from $HEAD to 10.42.0.1 port 6666 proto udp; fi
}

# ---------------------------------------------------------------- headset
on_headset() { adb shell "su -c '$1'" 2>/dev/null; }

check_headset() {
  say "Checking the headset"
  adb start-server >/dev/null 2>&1 || true
  [ "$(adb devices | grep -c 'device$')" = 1 ] || die "connect exactly one headset by USB, with Quest OS running and USB debugging allowed"
  local m v; m=$(adb shell getprop ro.product.device | tr -d '\r'); v=$(adb shell uname -r | tr -d '\r')
  [ "$m" = hollywood ] || die "this is not a Quest 2 (it reports '$m')"
  case "$v" in "$KERNEL_419"*) ;; *) die "this headset runs kernel $v, but this project supports only $KERNEL_419. Nothing was changed";; esac
  on_headset id | grep -q 'uid=0' || die "a root shell (su) is needed on Quest OS"
  note "Quest 2, kernel $v"
  if [ ! -e "$W/firmware/headset/.complete" ]; then
    note "copying audio and GPU firmware from this headset (kept on this PC)"
    local d=$W/firmware/headset f; rm -rf "$d"; mkdir -p "$d.new"
    for f in $(on_headset 'ls /vendor/firmware_mnt/image/' | tr -d '\r' | grep -E '^(adsp\.(mdt|b[0-9]+)|adspr\.jsn|adspua\.jsn|a650_zap\.(mdt|b[0-9]+))$'); do
      adb exec-out "su -c 'cat /vendor/firmware_mnt/image/$f'" > "$d.new/$f"; [ "$(on_headset "sha256sum /vendor/firmware_mnt/image/$f" | cut -d' ' -f1)" = "$(sha256sum "$d.new/$f" | cut -d' ' -f1)" ] || die "copying $f from the headset failed"
    done
    adb exec-out "su -c 'cat /vendor/firmware/CM710X.bin'" > "$d.new/CM710X.bin"
    for f in a650_sqe.fw a650_gmu.bin; do adb exec-out "su -c 'cat /vendor/firmware/$f'" > "$d.new/$f"; done
    [ -s "$d.new/a650_sqe.fw" ] && [ -s "$d.new/a650_gmu.bin" ] && [ -s "$d.new/adsp.mdt" ] && [ -s "$d.new/a650_zap.mdt" ] && [ -s "$d.new/CM710X.bin" ] || die "the headset's firmware files were not found"
    touch "$d.new/.complete"; mv "$d.new" "$d"
  fi
}

step_headset() { check_headset; }

step_app() { # a small Android app, built with Google's command line tools
  local k t miss=0; k=$(key app); fresh app "$k" && return 0
  for t in javac keytool unzip; do command -v $t >/dev/null || miss=1; done
  if [ $miss = 1 ]; then
    say "Installing Java"
    if command -v pacman >/dev/null; then sudo pacman -S --needed jdk-openjdk unzip; elif command -v apt-get >/dev/null; then sudo apt-get install default-jdk-headless unzip
    else die "please install a Java development kit (javac, keytool) and unzip, then run this again"; fi || die "Java was not installed"
  fi
  say "Building the headset app"; rm -f "$W/logs/app.log"
  download https://dl.google.com/android/repository/build-tools_r35_linux.zip "$W/downloads/build-tools.zip" bd3a4966912eb8b30ed0d00b0cda6b6543b949d5ffe00bea54c04c81e1561d88
  download https://dl.google.com/android/repository/platform-34-ext7_r03.zip "$W/downloads/platform.zip" 16fdb74c55e59ae3ef52def135aec713508467bd56d7dabcd8c9be31fa8b20f3
  if [ ! -e "$W/build/sdk/.complete" ]; then
    rm -rf "$W/build/sdk"; mkdir -p "$W/build/sdk"
    for t in build-tools platform; do quiet app unzip -qo "$W/downloads/$t.zip" -d "$W/build/sdk"; done; touch "$W/build/sdk/.complete"
  fi
  quiet app bash "$REPO/app/build.sh" "$W/build/sdk" "$W/app-key.jks" "$W/SteamOS.apk"; finished app "$k"
}

install_app() { # the boot files go next to the SteamOS file, where only root can change them
  say "Installing the app on the headset"
  local S=$W/build/app-files R=/data/q2linux; rm -rf "$S"; mkdir -p "$S"
  cp "$Q2_BOOT_DIR"/{Image-linux72,initramfs-linux72.cpio.gz,rootmap.slot,quest_kexec.ko,q2pin,kxc.sh} "$Q2_BOOT_DIR"/dtb/boot-*-fan.dtb "$REPO/app/headset/start.sh" "$S/"
  (cd "$S" && sha256sum -- * > MANIFEST.sha256)
  on_headset "[ -f $R/steamos.img ] && echo YES" | grep -q YES || die "SteamOS is not on the headset yet. Run '$0 install' first"
  on_headset 'rm -rf /data/local/tmp/q2app' || true; adb push "$S" /data/local/tmp/q2app >/dev/null || die "could not copy the boot files"
  on_headset "rm -rf $R/boot.new && cp -r /data/local/tmp/q2app $R/boot.new && rm -rf /data/local/tmp/q2app && chown -R root:root $R/boot.new && chmod 700 $R/boot.new $R/boot.new/q2pin && cd $R/boot.new && sha256sum -c MANIFEST.sha256 >/dev/null && rm -rf $R/boot && mv $R/boot.new $R/boot && sync && echo COPIED" | grep -q COPIED || die "the boot files were not copied correctly"
  adb install -r "$W/SteamOS.apk" >/dev/null || die "the app could not be installed"
  on_headset "sh $R/boot/start.sh check" | sed 's/^/   /'
}

make_image() { # the pinned file on the headset; q2pin refuses to touch an existing one and always leaves 4 GB free
  push_pin
  if on_headset '[ -e /data/q2linux/steamos.img ] && echo YES' | grep -q YES; then note "using the SteamOS file that is already on the headset"; return 0; fi
  local free size=$DISK_GB; free=$(free_gb)
  while [ "$size" -gt 16 ] && [ $((size + 10)) -gt "$free" ]; do size=$((size / 2)); done; [ "$size" -ge 16 ] || size=16
  [ "$size" = "$DISK_GB" ] || note "only $free GB is free on the headset, so SteamOS gets $size GB instead of $DISK_GB GB"
  say "Creating a $size GB file on the headset (one to a few minutes)"
  adb shell "su -c '/data/local/tmp/q2pin create /data/q2linux/steamos.img $((size * 1024)) >/dev/null && echo CREATED'" | tee "$W/logs/image.log" | grep -q CREATED || { cat "$W/logs/image.log"; die "the file could not be created on the headset"; }
}

push_pin() { adb push "$Q2_BOOT_DIR/q2pin" /data/local/tmp/q2pin >/dev/null; on_headset 'chmod 755 /data/local/tmp/q2pin; mkdir -p /data/q2linux; chmod 700 /data/q2linux'; }
free_gb() { on_headset 'df -k /data' | tr -d '\r' | awk 'END {print int($4/1048576)}'; }

grow_image() { # make the SteamOS file larger; everything in it stays. SteamOS uses the new space from its next start
  push_pin; on_headset '[ -f /data/q2linux/steamos.img ] && echo YES' | grep -q YES || die "SteamOS is not on the headset yet. Run '$0 install' first"
  say "Making the SteamOS file $DISK_GB GB large ($(free_gb) GB is free on the headset; this can take a few minutes)"
  adb shell "su -c '/data/local/tmp/q2pin grow /data/q2linux/steamos.img $((DISK_GB * 1024))'" 2>&1 | tee "$W/logs/grow.log" | grep -qE '^(GROWN|already)' || { cat "$W/logs/grow.log"; die "the file could not be made larger; SteamOS and your files are unchanged"; }
  note "$(tail -n 1 "$W/logs/grow.log" | tr -d '\r'). SteamOS uses the new space from its next start."
}

linux_up() { timeout 3 python3 -I -c "import socket; socket.create_connection(('$HEAD', 2323), timeout=2)" 2>/dev/null; }
run_linux() { python3 -I "$Q2_BOOT_DIR/host/tn.py" $HEAD 2323 "$1" "$2"; }

setup() {
  [ "$(id -u)" != 0 ] || die "run this as your normal user, not with sudo"
  mkdir -p "$W"/{src,build,downloads,logs,done,firmware,tools} "$Q2_BOOT_DIR"/{host,dtb}
  case "$W" in *[[:space:]]*) die "the folder name must not contain spaces: $W";; esac
  if [ ! -f "$W/done/disk" ] && [ "$(df -Pk "$W" | awk 'NR==2 {print int($4/1048576)}')" -lt 40 ]; then die "about 40 GB of free space is needed in $W (or set Q2_HOME)"; fi
  exec 9> "$W/.lock"; flock -n 9 || die "quest2.sh is already running"
  step_tools; step_port; step_kernel; step_module; step_stage1; step_bundle; [ "$Q2_ROOT" = internal ] || step_disk; step_network
}

start_vr() {
  say "Starting SteamVR (one to two minutes)"
  linux_up || die "SteamOS is not running on the headset"
  run_linux 'systemctl start q2-desktop q2-vr; sleep 3; q2vr start' 8 >/dev/null
  local i; for i in $(seq 1 45); do
    run_linux 'printf "__VR_%s__\n" $(pgrep -c vrcompositor)' 2 2>/dev/null | grep -qE '__VR_[1-9]' && { note "SteamVR is running. Put the headset on."; return 0; }
    [ "$i" = 24 ] && run_linux 'systemctl restart q2-vr; sleep 3; q2vr start' 6 >/dev/null     # not earlier: q2vrd itself waits up to 60 s before it launches SteamVR
    sleep 3
  done
  die "SteamVR did not start. Try '$0 vr' again, or look around with '$0 shell'"
}

# where SteamOS runs from: the headset once "install" has finished there, otherwise this PC
if [ -z "${Q2_ROOT:-}" ]; then if [ -e "$W/done/internal" ]; then Q2_ROOT=internal; else Q2_ROOT=pc; fi; fi
export Q2_ROOT
main() {  # a function, so that the whole script is read before anything runs
case "${1:-all}" in
  pc)    Q2_ROOT=pc main all ;;
  install)
         linux_up && die "SteamOS is running. Shut it down first with '$0 stop', then start Quest OS and get root"
         export Q2_ROOT=pc; mkdir -p "$W"/{firmware,logs,done}; command -v adb >/dev/null || step_tools
         check_headset; pkill -f 'nbd_server\.py' || true; pkill -f 'kmsg_udp_recv\.py' || true
         setup; check_headset; make_image; rm -f "$W/done/internal"
         say "Copying SteamOS to the headset"; Q2_ROOT=install bash "$Q2_BOOT_DIR/boot_quest2.sh" --go 9>&- ; touch "$W/done/internal"
         pkill -f 'nbd_server\.py' || true; start_vr
         note "SteamOS now runs from the headset's internal storage. From now on '$0' starts this copy." ;;
  grow)  linux_up && die "SteamOS is running. Shut it down, start Quest OS and get root first"
         mkdir -p "$W"/logs; [ -x "$Q2_BOOT_DIR/q2pin" ] || die "run '$0 setup' first"; check_headset; grow_image ;;
  app)   linux_up && die "SteamOS is running. Shut it down, start Quest OS and get root first"
         export Q2_ROOT=internal; mkdir -p "$W"/{firmware,logs,done}; command -v adb >/dev/null || step_tools
         check_headset; setup; step_app; install_app
         note "In the headset, open the app 'SteamOS' (App Library, Unknown Sources). It needs root, so allow it if you are asked." ;;
  all)   if [ -d "$Q2_BOOT_DIR/host" ] && linux_up; then note "SteamOS is already running"; start_vr; exit 0; fi
         mkdir -p "$W"/{firmware,logs,done}; command -v adb >/dev/null || step_tools
         check_headset
         pkill -f 'nbd_server\.py' || true; pkill -f 'kmsg_udp_recv\.py' || true     # the headset is in Quest OS, so nothing uses servers left from last time
         setup; check_headset     # again: the first setup takes long, and the headset may have restarted meanwhile
         say "Booting SteamOS"; bash "$Q2_BOOT_DIR/boot_quest2.sh" --go 9>&- ; start_vr
         note "Shell: $0 shell     Shut down: $0 stop" ;;
  setup) setup; say "Everything is built. Connect the headset and run: $0" ;;
  test)  mkdir -p "$W"/{firmware,logs,done}; command -v adb >/dev/null || step_tools; check_headset; setup; bash "$Q2_BOOT_DIR/boot_quest2.sh" 9>&- ;;
  vr)    start_vr ;;
  hz|sharpen) linux_up || die "SteamOS is not running"; case "${2:-}" in ""|*[!0-9]*) die "give a number, for example: $0 hz 90, or $0 sharpen 50" ;; esac
         run_linux "q2picture $1 $2" 4 | tr -d '\r' | grep -E '^(refresh|sharp|choose|restart)' ;;
  shell) exec telnet $HEAD 2323 ;;
  stop)  if linux_up; then
           say "Shutting the headset down"
           run_linux 'q2vr stop; sleep 5; systemctl stop q2-ctltrack q2-camd; sync; printf "__DOWN_%s__\n" OK; systemctl poweroff' 20 >/dev/null || true
           for i in $(seq 1 60); do ping -c1 -W1 $HEAD >/dev/null 2>&1 || break; sleep 2; done
         fi
         ping -c1 -W1 $HEAD >/dev/null 2>&1 && die "the headset is still on the network; its disk stays connected. Try again in a minute"
         pkill -f 'nbd_server\.py' || true; pkill -f 'kmsg_udp_recv\.py' || true
         note "The headset is off and the servers are stopped." ;;
  step)  mkdir -p "$W"/{src,build,downloads,logs,done,firmware,tools} "$Q2_BOOT_DIR"/{host,dtb}; "step_$2" ;;     # for development: one build step
  -h|--help|help) sed -n '2,20p' "$0" | sed 's/^# \{0,1\}//' ;;
  *) die "unknown command '$1' (see $0 --help)" ;;
esac
}
main "$@"; exit
