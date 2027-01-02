#!/bin/bash
# build.sh <linux source> <linux build folder> <work folder> <output folder>
set -e; H=$(cd "$(dirname "$0")" && pwd); K=$1 O=$2 B=$3 T=$4
rm -rf "$B"; mkdir -p "$B" "$T"; cp "$K"/drivers/media/platform/qcom/venus/*.[ch] "$K/drivers/clk/qcom/videocc-sm8250.c" "$K/drivers/media/v4l2-core/v4l2-mem2mem.c" "$K/drivers/media/common/videobuf2/videobuf2-dma-contig.c" "$B/"
patch -s -d "$B" -p1 -i "$H/venus.patch"; cp "$H"/{q2videoon.c,q2dspoff.c,Makefile} "$B/"
M=(make -C "$K" "O=$O" ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu-)
# the kernel is built without a symbol list, so missing ones are only warnings here; loading checks them again
"${M[@]}" "M=$B" KBUILD_MODPOST_WARN=1 "-j${JOBS:-$(nproc)}" modules
for m in videocc-sm8250 v4l2-mem2mem videobuf2-dma-contig venus-core venus-dec q2videoon q2dspoff; do aarch64-linux-gnu-strip -g -o "$T/$m.ko" "$B/$m.ko"; done
