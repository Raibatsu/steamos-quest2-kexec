# The chip's video decoder as modules: Linux' own drivers (copied here by quest2.sh), venus.patch, q2videoon which switches the decoder on, and q2dspoff for restarts
obj-m := videocc-sm8250.o v4l2-mem2mem.o videobuf2-dma-contig.o venus-core.o venus-dec.o q2videoon.o q2dspoff.o
venus-core-objs := core.o helpers.o firmware.o hfi_venus.o hfi_msgs.o hfi_cmds.o hfi.o hfi_parser.o pm_helpers.o dbgfs.o hfi_platform.o hfi_platform_v4.o hfi_platform_v6.o hfi_plat_bufs_v6.o
venus-dec-objs := vdec.o vdec_ctrls.o
ccflags-y := -I$(src)
CFLAGS_videocc-sm8250.o := -I$(srctree)/drivers/clk/qcom
