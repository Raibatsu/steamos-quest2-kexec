# Linux 7.2 (hollywood) Work Log

## RESOLVED (2026-11-24): random core hangs after kexec = hyp/TZ-protected RAM windows

Every "freeze" in builds #12..#18 (hard core hang that ignores pseudo-NMIs, 0.6 s .. 60 s after boot, or ~9 s after
`vrcompositor` starts) was the new kernel reading a 2 MiB RAM window that Horizon's hypervisor/TrustZone had assigned
away. A plain read of such a window hangs the core; the rest of the system follows within seconds. Which windows are
protected changes on every Horizon boot, so no static reserved-memory list can work. Ruled out: GPU, cpuidle
(`cpuidle.off=1` still froze), `ADRENO_QUIRK_HAS_CACHED_COHERENT`, CPU load, preemption, static memory map mismatch,
stopping adsprpcd/cdsprpcd/trackingservice.

Found with `tools/q2memprobe.c` (static aarch64; run from Stage 1): one forked child per 2 MiB window, each pinned to
its own core, reads one word per page; a child that does not finish in 1.5 s marks the window BAD and retires that core.

**Fix:** `loader/loader.c` module parameter `claim_mb=N` claims extra MIGRATE_MOVABLE pageblocks from Horizon with
`alloc_contig_range` (blocks holding protected or pinned pages refuse and are skipped), and overwrites a 256-entry
placeholder `reg` in the DTB memory node (`tools/make_claim_dtbs.sh`) with the payload destination plus the claimed
ranges. Linux therefore only sees RAM Horizon itself can allocate (~2.4 GB at claim_mb=2560). Use `tools/kxc.sh <MB> dry`
first (stages + logs ranges, releases them), then `tools/kxc.sh <MB>` to jump.

**Verified:** full-RAM sweep of all 2483 MiB = 0 bad windows, 8/8 CPUs alive (earlier boots found 2-5 and died);
`tools/q2exp_stages.sh` (staged SteamVR escalation S0..S8 ending on the original config: vrdirect, async compositor,
hiprio, flushall, CAP_SYS_NICE at 90 Hz) passed all stages; 6+ min SteamVR soak clean.

**Second loader fix:** `native CPU shutdown failed` = `Wakeup pending. Abort CPU freeze` (`pm_wakeup_pending()` vetoing
`freeze_secondary_cpus`). loader.c now clears `events_check_enabled` / `pm_abort_suspend` after `migrate_to_reboot_cpu()`.

**Operational notes:** stop `vendor.adsprpcd*`, `vendor.cdsprpcd`, `trackingservice`, `trackingfidelityservice`, wake the
display (mWakefulness=Awake AND mScreenState=ON), `drop_caches` + `compact_memory` before kexec. Root is
RAM-only and lost on every Horizon reboot; save `/sys/fs/pstore` right after re-rooting (the exploit can panic Horizon and
overwrite it). Stage 1 has no kmsg forwarder; restart `host/kmsg_udp_recv.py` and `host/nbd_server.py` after each boot
(both bind 10.42.0.1). The sections below are the earlier, pre-fix investigation.


## Repo Layout
- `patches/linux-7.2-hollywood-tracked.patch`: changes to upstream files (`psci.c` warm-reset fallback to `msm-poweroff`, `drm/msm` a6xx GMU/preempt/shutdown, `irq-gic-v3.c`, `rpmh-rsc.c`, `spmi-pmic-arb.c`, `dwc3`, `u_ether.c` RX workqueue, `qcom-wdt.c`, `phy-qcom-qmp-ufs.c`).
- `dts/sm8250-oculus-hollywood-kexec.dts`: Quest 2 kexec DTS overlay (6 GiB `/memory`, Horizon OS `no-map` reserved memory, `ramoops@9ba00000` matching Horizon OS `console-size = 0x20000`, SyncBoss `spi19`, PM8150L LCDB).
- `drivers/oculus/` & `include/`: SyncBoss SPI + `miscfifo` + `fw_helpers` port (`/dev/syncboss0`, `/dev/syncboss_stream0`).
- `stage1/init`: Stage 1 initramfs init (USB ECM+ACM gadget `qmult=16`, telnet `10.42.0.2:23`, `a650_zap` copy from `modem_b`/`modem_a` ro, NBD Stage 2 handoff).
- `host/`: `nbd_server.py` (`10.42.0.1:10809`) and `kmsg_udp_recv.py` (`10.42.0.1:6666` live `/dev/kmsg`).
- Bootargs: `rdinit=/init clk_ignore_unused pd_ignore_unused regulator_ignore_unused panic=5 reboot=w irqchip.gicv3_pseudo_nmi=1 nmi_watchdog=panic loglevel=7 printk.devkmsg=on console=tty0 fbcon=font:TER16x32 fbcon=rotate:3 drm_client_lib.active=fbdev`


## MERGED (2026-11-25): upstream's linux72 layer + our kexec changes

Upstream (URFAVF3MBOY/quest2-steamos, `kernel/linux72`) now carries the Android compat layer (binder, ashmem, ION, downstream `fastrpc` ABI),
Qualcomm's Spectra camera drivers from Meta's kernel (`techpack/camera`, ~149k lines) with CCI/CSIPHY/IFE/sensor DT nodes, and a new SyncBoss
driver. They use these to run **Meta's own tracker** (from the headset's stock partitions) for head and controller *position*; their direct
four-camera path (`q2camd`/`q2blobs`/`q2ctltrack`) is built but not started. As of 2026-11-24 no commit shows cameras streaming on 7.2.

Recipe (all scripted): clean worktree at the base commit -> `tools/apply_upstream_layer.sh <tree> <upstream checkout>` (mirrors their
`build-linux72.yml`: DTS, patches/*.patch, panel, `drivers/oculus`, `drivers/android` -> `drivers/misc/q2android`, `camera` -> `techpack/camera`)
-> `git apply patches/kexec-over-upstream.patch` (our psci/gic/rpmh/spmi/dwc3/u_ether/wdt/aoss/a6xx-gmu/memblock changes; hunks upstream already
has are dropped) -> copy `dts/sm8250-oculus-hollywood-kexec.dts`, `hollywood-kexec.config`, `drivers/qcom-pm8150l-lcdb.c`.
Config: `gabe_defconfig` + upstream `hollywood.config` + our `hollywood-kexec.config` (which now records the CPU errata, pseudo-NMI and
hard-lockup options that used to be set by hand). The merged kernel boots, and head/controller/fan/button services all pass a regression check.

Things that needed care:
- **Do not overlay our SyncBoss node**: upstream's new driver uses `oculus,syncboss-*-gpios` and its own pin states; our overlay no longer defines one.
  Upstream independently has `regulator-always-on` on L7C/L8C (our reopen-wedge fix).
- **Panel**: upstream's panel driver only toggles enable/reset and assumes the bootloader left rails on and the backlight lit; after a kexec the
  panel is dark (`panel off at probe`) and it has no backlight device. We keep **our** `panel-oculus-hollywood-jdi.c` (init sequence, backlight,
  vddio/lcdb/blu-mcu supplies) plus the overlay's `&apps_rsc` L14A/L11C nodes, the LCDB node and the `&mdss_dsi0 panel@0` supplies.
- UFS PHY: upstream patch 0001 replaces ours; applying both gives a duplicate `hollywood_ufsphy_cfg`.
- `ife_dsp_clk` / `DSI PLL lock failed` messages are benign. Camera probe shows ISP + both CCI controllers; sensor probing is not exercised yet.
- Iterate with Linux->Linux kexec: `tools/make_q2kexec_dtb.py` + `q2kexec -B`.

## FIXED (2026-11-25): controllers and the SyncBoss reopen wedge

1. **Beacon payload.** The MCU's radio only enters beacon mode when `0x85` carries a payload byte: `[0x85, seq, 1, 0x01]`
   (frame = type, seq, len, data). Empty `0x85` is acked with status 0 but `GET_DATA 0xd2` stays `0`; with payload `01` it reads `2` and
   0x8f controller packets flow at ~500/s per controller. `/usr/bin/q2headtrack` line `bytes([0x85, 2, 0])` -> `bytes([0x85, 2, 1, 1])`.
   (Backup: `q2headtrack.orig`.) The pairing list (`GET_DATA 0x7c`, 193 bytes, count 2 = left+right) was already on the MCU: no pairing needed.
2. **`SET_DATA 0xd5` does not exist on the Quest 2 MCU** (replies -22, MCU log: `Unknown item set requested (item 213)`): Quest 1 only; do not send it.
3. **Command replies come on `/dev/syncboss_control0`** (not the stream, not `/dev/syncboss0`), and MCU text logs arrive as type `0x92`
   (`tools/sbprobe.py`, `tools/sbprobe2.py`).
4. **Reopen wedge:** after the first close of `/dev/syncboss0` the MCU acked everything but never streamed IMU again until a Horizon boot.
   Cause: the vendor driver's close drops the IMU (L7C 3.0 V) and mag (L8C 1.8 V) rails; in Quest OS other consumers keep them up, here
   nothing does, so the next open pin-resets the MCU onto a cold IMU. Fix in the DTS: `regulator-always-on` + `regulator-boot-on` on both.
   Verified: tracker restarted repeatedly and SteamVR stop/start no longer wedge it. (Driver unbind/rebind is still broken: the nsync misc
   device is not removed, `-EEXIST` on rebind.)
5. Headset battery/prox: unchanged. Controller firmware/pairing are untouched; nothing here pairs, unpairs or updates anything.

## UPDATE (2026-11-24 night): Linux->Linux kexec works; controller radio diagnosis

- **Linux->Linux kexec (no Horizon, no new root session) works.** The old `q2kexec` unbound the USB gadget and *then* called `sync()`; with the
  Stage 2 root on NBD over that same USB link, btrfs commit blocked forever (`nbd0: Possible stuck request`) until hung-task reset.
  Fixed: sync first, then unbind. New option `-B <hex base>` places the kernel inside RAM claimed by the loader. Flow: fetch the running
  kernel's `/sys/firmware/fdt`, `tools/make_q2kexec_dtb.py live.dtb kexec.dtb Image initrd out.dtb` (prints the base), then
  `q2kexec -l -B <base> -D out.dtb Image initrd` (load-only check) and `q2kexec -B <base> -D out.dtb Image initrd`. New kernel is back in ~4 s.
- **DT fan verified:** `pwmfan` hwmon, pwm1=255, tach ~9500 RPM, with the PM8150L GPIO controller on SID 4 and pads 2/9/12 reserved.
- **Controllers (still open).** Reference (nicolas-riera/quest1-steamos controllers-native.md, Quest 1 static analysis): the pairing list is
  on the MCU (get_data 0x7c), beacon mode state is get_data 0xd2 (2 = beacon), and the vendor `input_start` first does set_data 0xd5 = 0,
  then beacon cmd 0x85; data only decodes in beacon mode, and controller packets are dropped silently if the controller firmware does not match
  the library's expectation (LCON app 1.17.2 / SPL 1.13.0 for Quest 1). Frames on /dev/syncboss0: {type, seq, len, data}; GET_DATA=2, SET_DATA=3.
  `tools/sbprobe.py` reads 0xd2/0x7c, sets 0xd5=0, starts beacon and dumps non-IMU records. Never sends pair/unpair (0xd1).
  Tested so far: leaving Horizon's trackingservice running before the jump does NOT make controllers appear.
- **SyncBoss wedge:** after stopping SteamVR + the tracker, every later open gets an MCU that acknowledges transactions (spi/ready IRQs rise,
  stats show only empty transactions) but streams no IMU records, even on a fresh kernel (kexec) and with `control/reset`. Driver unbind/rebind is
  broken (`failed to register nsync misc device, error -17`: nsync misc device not removed on unbind). Only a Horizon boot has recovered the MCU
  so far. Run `sbprobe.py` FIRST after a Horizon->Linux jump, before SteamVR or the tracker have touched the MCU.

## UPDATE (2026-11-24 evening): RAM size, fan, buttons, controllers

- **RAM:** `kxc.sh <MB> dry` first. With Horizon's apps killed and caches dropped, 4 MiB-granular claims (`claim_step_kb=4096`,
  `claim_relax=1`) reached ~3.7 GB in dry runs (167 ranges); the real jump gave Linux ~3.0 GB. 2 MiB steps are *worse*: once
  the first half of a pageblock is claimed, `alloc_contig_range` refuses the second. Needs the kernel patch
  `INIT_MEMBLOCK_REGIONS 9216` (mm/memblock.c): arm64 only enables memblock resizing in `paging_init()`, after the DTB memory
  node is parsed, so >128 memory ranges were silently dropped. That patch grows the Image header size, so `rd` moves
  (0x33a0000 -> 0x33b0000): `make_claim_dtbs.sh` reads it from the Image. Further RAM is limited by ~450 pageblocks holding
  pinned/unmovable pages in Horizon's kernel; stopping Android's framework gained <100 MB.
- **Fan:** PM8150L PWM fan, LPG channel index 4 (`0xbd00`, Quest OS `pm8150l_pwm 1`), pad gpio10 `func1`, tach gpio64. The PM8150L
  GPIO controller is on **SID 4** (LPG on SID 5): putting it on SID 5 gives `read 0x4 failed` and the `pwm-fan` stays deferred.
  Stopgap that works with no DT change: `echo 4 > /sys/class/pwm/pwmchip0/export; echo 40000 > pwm4/period; echo 40000 > pwm4/duty_cycle; echo 1 > pwm4/enable`
  (the pad mux Horizon left in the PMIC survives kexec). The DTS now also reserves gpio pads 2/9/12 (Quest OS `gpios-disallowed`);
  the SID 4 version is built but not yet booted.
- **Thermals:** `performance` governor + `cpuidle.off=1` (diagnostic settings) reached 90 C and a UFS/SError panic. Use `schedutil`
  and normal idle states, keep the fan at 100 %.
- **Headset buttons:** the NBD Stage 2 setup masks `q2-buttons.service` and sets `/var/lib/q2/nobuttons`. To enable: remove the flag,
  install the unit text from `stage2_prep.sh`, add `HandlePowerKey=ignore` in `logind.conf.d`, and extend `q2buttons`' device match
  with `pm8941_pwrkey` / `pm8941_resin` (this kernel names them so; volume-down arrives as `pm8941_resin`). Volume has no effect
  until audio works.
- **Controllers (open):** the tracker sends beacon command `0x85` every 20 s and gets only IMU packets (types 01/50), never `0x8f`
  controller packets. Linux's SyncBoss driver pin-resets the MCU when first opened, and the services that Horizon's pairing may
  depend on (`trackingservice`) were stopped before the jump (no longer needed since the claim approach). Next test: jump without
  stopping Horizon's tracking services and compare.
- **Rootfs gotchas:** unit fixes written in Stage 2 land in a RAM overlay of `/etc`; fix on-disk files from Stage 1 while the NBD root
  is mounted. `q2-headtrack.service` is `->/dev/null` on disk from an earlier mask and must be restored from the text in
  `stage2_prep.sh`.

---

## Verified Working on Mainline Linux 7.2
- **Warm-reboot `pstore` retention**: `reboot=w` + `psci.c` returning `NOTIFY_DONE` on `REBOOT_WARM` (`psci: warm reset refused: -2`) falls through to `qcom,pshold` (`msm-poweroff`) and preserves `/sys/fs/pstore/console-ramoops-0` across panics.
- **Hardware GICv3 Pseudo-NMIs & PMU NMI Watchdog**: `CONFIG_ARM64_PSEUDO_NMI=y` + `irqchip.gicv3_pseudo_nmi=1` initializes cleanly (`GICv3: Pseudo-NMIs enabled using forced ICC_PMR_EL1 synchronisation`, `hw perfevents: armv8_pmuv3 ... using NMIs`, `NMI watchdog: Enabled`).
- **Stage 1 + Stage 2 SteamOS over NBD**: `qmult=16` is stable (avoid `qmult=64`, which caused NBD request stalls on `#13`). Wait for `/sys/block/nbd0/size != 0` before `mount -t btrfs /dev/nbd0 /mnt/newroot`.
- **3DoF Head Tracking (`q2-headtrack`)**: SyncBoss SPI runs reliably at `~1,011–1,012 samples/s`, 0 SPI errors, `/dev/shm/q2pose` updating at `~342 Hz`.
- **Standalone GPU (`q2gputest`)**: All 7 hardware tests pass (Turnip Adreno 650, `VK_EXT_physical_device_drm`, GBM, EGL Mesa, Freedreno `FD650` GL draw/readback, `dma-buf` `EXPORT_SYNC_FILE`/`IMPORT_SYNC_FILE`, KMS `PRIME` import + `ADDFB2`).
- **Desktop (`q2-desktop`)**: `Xvfb` + `q2kmsd` + `q2blit` + `openbox` runs stably for 8+ minutes (uses `llvmpipe` software GL).
- **SteamVR Rendering**: `vrserver` + `vrcompositor` actually rendered the default SteamVR mountains & aurora scene on the Quest 2 panel via Turnip Adreno 650 + KMS (`#16`), before hitting the freeze below.

---

## Build-by-Build Forensic Log (#12..#16)

### #12 (Baseline: `PSEUDO_NMI=n`, `DEBUG_SPINLOCK=n`, `qmult=16`)
- Stage 2, `q2-headtrack`, `q2gputest`, and `q2-desktop` ran cleanly for 474 s (~8 min).
- ~2 s after `vrcompositor` started: `watchdog: CPU7: Watchdog detected hard LOCKUP on cpu 0`, then `CPU2: Watchdog detected hard LOCKUP on cpu 3`, `rcu_preempt` stall on CPU 3 (`idle=2e84/1/... softirq=23794/23795`), `After 10 seconds, these CPUS still haven't responded to the NMI: 0`.

### #13 (`PSEUDO_NMI=y`, `DEBUG_SPINLOCK=y`, `qmult=64`)
- Verified `pstore` warm-reboot retention (`79 KB` `console-ramoops-0` preserved) and verified `GICv3: Pseudo-NMIs` + `NMI watchdog` work on Quest 2.
- Stalled on `nbd0` (`Possible stuck request ... Runtime 60 seconds` -> `hung_task` panic on `btrfs-transacti`) due to `qmult=64` (128 requests per endpoint against DWC3's 256-TRB ring).
- Fixed `workqueue: u_ether_rx is using neither WQ_PERCPU or WQ_UNBOUND` warning by adding `WQ_PERCPU`.

### #14 (`PSEUDO_NMI=n`, `DEBUG_SPINLOCK=y`, `qmult=16`, `WQ_PERCPU`)
- Mounted `/dev/nbd0` cleanly (`mount_rc=0`), switched root at `29.70s`.
- At `~30.3s` (0.6 s after `switch_root`, before `systemd` printed its first line, with **no GPU/SteamVR/SyncBoss running**): **CPU 7** (`Cortex-A77 r1p0`) hard-locked (`watchdog: CPU6: Watchdog detected hard LOCKUP on cpu 7` at `44.01s`, `qcom_wdt` bark `watchdog pretimeout event` at `44.34s`, `SMP: failed to stop secondary CPUs 6-7`).
- **Ruled out**: contended kernel `spin_lock` (`CONFIG_DEBUG_SPINLOCK=y` printed zero spinlock lockup warnings over 14 s) and NBD stall (`Send-Q=0`).

### #15 (`PSEUDO_NMI=y`, `CSD_LOCK_WAIT_DEBUG=y`, `DEBUG_SPINLOCK=y`, `qmult=16`, `cpuidle state1` disabled live)
- Booted cleanly into Stage 2; disabled `cpuidle state1` (`silver/gold-rail-power-collapse`) on all 8 CPUs via sysfs before starting `q2-desktop` + `q2-vr`.
- `vrserver` + `vrcompositor` + `q2-headtrack` ran ~14 s before **CPU 5** (`0x411fd0d0` = Cortex-A77 r1p0) froze while holding `sk_lock` on the NBD TCP socket (`sync:2813` blocked in `__lock_sock`, causing NBD `Send-Q=209960` and `hung_task` panic at `302.8s`).
- **Critical finding from `ramoops_15.log`**:
  - Hardware GICv3 Pseudo-NMIs worked (`CPU 0` answered CPU 6's NMI instantly), **yet CPU 5 and CPU 3 ignored both their own PMU NMIs and GICv3 Pseudo-NMI SGIs** (`After 10 seconds, these CPUS still haven't responded to the NMI: 5`; `SMP: retry stop with NMI for CPUs 3,5` -> `failed to stop secondary CPUs 3,5`).
  - **Ruled out**: `cpuidle state1` (`rail-power-collapse`) and normal `DAIF.I=1` / `spin_lock` hangs (which Pseudo-NMI preempts).

### #16 (Enabled Cortex-A77/A55 CPU errata + Fixed Horizon OS Reserved Memory)
- **Fix 1 — Missing ARM64 Silicon Errata**: Base config had disabled upstream `default y` errata, including:
  - `CONFIG_ARM64_ERRATUM_1508412=y` (**Cortex-A77 r0p0–r1p0 silicon deadlock** on Device/NC load + `STXR`/PAR; CPUs 4–7 are `0x411fd0d0` = Cortex-A77 r1p0)
  - `CONFIG_ARM64_ERRATUM_1530923=y`, `1024718=y`, `2441007=y` (CPUs 0–3 are `0x51df805e` = Kryo 4xx/5xx Silver / Cortex-A55)
  - `CONFIG_ARM64_ERRATUM_1542419=y`, `1286807=y`, `1463225=y`, `843419=y`
  - Verified active in `dmesg`: `ARM erratum 1508412 (kernel portion)` and `ARM errata 1165522, 1319367, or 1530923`.
- **Fix 2 — Missing Horizon OS Reserved Memory (`no-map`)**:
  - Live Horizon OS `/proc/iomem` + `dmesg` showed `0xec800000..0xffc1ffff` (`308 MiB`, contiguous) is reserved for `secure_display_region` (164M), `user_contig_region` (16M), `sdsp_region` (8M), `qseecom_ta_region` (16M), **`cnss_wlan_region` (20M, XPU-locked to `VMID_WLAN`)**, `sp_region` (16M), `cdsp_region` (4M), `adsp_region` (12M), `qseecom_region` (20M), `linux,cma` (32M), and `mailbox_region` (128K). Previously Linux 7.2's SWIOTLB (`0xf4400000..0xf8400000`) overlapped `sdsp_region`/`secure_display_region`, and `cnss_wlan_region` was unreserved.
  - Added `horizon_tz_cma_region@ec800000` (`reg = <0x0 0xec800000 0x0 0x13420000>; no-map;`) in `sm8250-oculus-hollywood-kexec.dts`. Verified SWIOTLB relocated cleanly to `0xe8800000..0xec800000`.
- **Fix 3 — Stage 1 `init` cleanup**:
  - Updated lines 59–60 of `stage1/init` (`while [ -x /bin/dmesg ]` and `while [ -x /bin/sh ]`) so background loops exit cleanly after `switch_root` instead of spamming `dmesg: not found` on the console. Rebuilt `initramfs-linux72.cpio.gz` (`1,851,127` bytes) and repacked boot DTBs.
- **Test Results on #16 (both before and after `horizon_tz_cma_region@ec800000`)**:
  - Boot, `q2-headtrack` (`1,012 samples/s`), and `q2-desktop` are 100% stable (8+ min, zero boot/idle lockups).
  - **Still reproduces on `vrcompositor`**: ~6–9 s after `vrcompositor` starts rendering the SteamVR mountains & aurora scene, the display freezes and `usb0` stops responding (`NBD` queues `0/0` on the second run, `qcom_wdt` still petted by a live CPU so it does not auto-reboot).

---

## Current Root-Cause Narrowing & Next Steps
Everything ruled out for the `vrcompositor` freeze:
- NOT NBD stalls (`Send-Q=0, Recv-Q=0` on `#16` run 2)
- NOT `cpuidle state1` (reproduced with `state1` disabled on `#15`)
- NOT contended `spin_lock` (`DEBUG_SPINLOCK=y` silent, and Pseudo-NMI preempts `spin_lock`)
- NOT missing Cortex-A77/A55 errata (`1508412`/`1530923` active on `#16`)
- NOT unreserved Horizon OS memory (`0xec800000..0xffc1ffff` `no-map` active on `#16` run 2)

Only **Adreno 650 GPU / `vrcompositor`** (`3d00000.gpu`, `3d6a000.gmu`, `3da0000.iommu` `adreno_smmu`, `vrdirect=1`, `TU_DEBUG=nobin,hiprio,flushall`, `compositor async`, `CAP_SYS_NICE`) is exercised by `vrcompositor` and not by `q2-desktop` (`llvmpipe`).

### Next Single-Boot Isolation Plan
1. Push updated `initramfs-linux72.cpio.gz` + repacked `boot-*-linux72.dtb` (`horizon_tz_cma_region@ec800000`, `rd=0x33a0000`) and `sync`.
2. In Stage 1 before `switch_root`, install persistent Stage 2 `q2-telnet.service` on port **`2323`** (no collision with Stage 1 port `23`) and `sync`.
3. Run a **sustained standalone Adreno 650 Vulkan stress test** (`q2gputest` loop, 15+ iterations) *before* starting `vrcompositor` to separate a kernel `a6xx_gpu`/`gmu`/`adreno_smmu` bug from a `vrcompositor`-specific flag.
4. If standalone GPU passes, test `q2-vr` with `echo 0 > /var/lib/q2/vrdirect` and/or without `TU_DEBUG=hiprio` / `CAP_SYS_NICE` / `compositor async` to pinpoint the exact trigger.
5. Once stable, set up Linux→Linux `/bin/q2kexec` (eliminate Horizon OS reboots for kernel iteration) and proceed to 6DoF OV7251 (`cci0`/`cci1`/`camss`) bring-up.

---

## Operational Notes
- `quest_kexec.ko` parameters: `image=`, `dtb=`, `initrd=`, `payload_base=` (`0x100000000`/`0x130000000`/`0x140000000`/`0x160000000`/`0x180000000`), `stage2_verified=1 shutdown_dsps=1 watchdog_recovery=1 preserve_watchdog=1 execute=1`.
- Always recompute `rd = PAGE_ALIGN(offset + memory)` from the `Image` header when repacking `boot-*-linux72.dtb` (`initrd-start = base + rd`, `initrd-end = initrd-start + initramfs_size`).
- Always `sync` after pushing files to `/data/local/tmp/`, and verify `mWakefulness=Awake` + `mScreenState=ON` (`am broadcast -a com.oculus.vrpowermanager.prox_close`) before kexec.

## Eye alignment and hardware check (2026-11-25)

Eye tuning on the merged kernel (SteamVR, slider position 2 = stock):
- `/var/lib/q2/eyeshift` (px, + = pictures toward the nose) **does** work in SteamVR's zero-copy path, but only read at VR start. Findings by eye:
  +275 = two separate screens, +130/+90 worse than +40, +20/0/-20 look the same. **+40 is the current best**; try 40-90 to refine.
- `/var/lib/q2/ipdmm` (virtual eye separation, mm) is live in SteamVR but the driver ignores anything below **50 mm** (min applied was 50).
- `Q2VR_LENSADJ` (read by driver_q2hmd) is in **tenths of a mm** (30 = +3 mm toward the nose). It was never set by the launcher; `rootfs-patches/eyes/patch_lens3.py`
  adds `export Q2VR_LENSADJ=$(awk ...)` from `/var/lib/q2/lensadj`. Gotcha: q2vrtest writes /tmp/q2vr-run.sh from an *unquoted* heredoc, so a
  `[ -n "$VAR" ] || VAR=0` fallback expands at write time and always zeroes the value. Lens +3 mm at slider 3 fixed black outer edges there;
  at slider 2 the stock lens has no black edges.
- Reproducible instant-feedback tool: `tools/q2calib.c` (static crosshair + 0..18 ruler per eye, shift read live from /var/lib/q2/eyeshift). Its
  ruler gave the measurement (left eye hides ~200 px on its outer side, right ~140 px, so ~85 px / ~2.9 mm toward the nose, ~29 px per mm).
  After running it the display must be re-established with a kexec: restarting q2-kmsd while it owns the panel breaks SteamVR output
  ("KMS: the display was taken over but q2kmsd is gone - reboot to get the picture back").
- SteamVR supervisor: after `q2vr stop` the next `q2vr start` is often dropped until `systemctl restart q2-vr`. Never `kill -9` the VR processes.
- `rootfs-patches/eyes/*.py` are the on-device patch scripts for /usr/bin/q2buttons (volume keys) and /usr/bin/q2vrtest, in order of use. The rootfs is RAM-only,
  so these must be re-applied after a Horizon reboot (the rootfs image is on the host and keeps them while the NBD disk is reused).

`tools/hwcheck.sh` is the read-only hardware check. Results on the merged kernel:
| Block | Result | Cause |
|---|---|---|
| Audio | **still missing** | the speakers and mics sit behind an AKM AK4331 (headphone DAC) and a C-Media CM710x DSP codec (I2C 0x2c, needs `CM710X.bin`); neither has a mainline driver. Upstream's own notes say there is no 7.2 driver either |
| Wi-Fi | **works** | QCA6390 on PCIe0 via ath11k (`qca6390 hw2.0`, fw 0x10121492); scans find real networks |
| Bluetooth | **works** | QCA6390 on UART6 via hci_qca; controller `02:51:4B:58:00:B7` (set in the DT), scan finds devices |
| Battery | **works (gauge only)** | TI BQ27Z561 on i2c4 @0x55: charge, voltage, temperature. The SMB5 charger has no mainline driver, so no charger status |
| Sensors | only the PMIC ADC (iio) | IMU, magnetometer and proximity come through SyncBoss (`oculus,syncboss-has-prox`), which works |

### Wi-Fi, Bluetooth and battery bring-up (2026-11-25)
- Device tree (`dts/sm8250-oculus-hollywood-kexec.dts`): `qca6390-pmu` power sequencer (WLAN_EN gpio20, BT_EN gpio21; supplies S6A 0.95 V, S4A 1.8 V,
  S5A 1.9 V, S8C 1.35 V; pins and rails read from Horizon's tree), `&pcie0` + `&pcie0_phy` + `wifi@0` (`pci17cb,1101`), `&uart6` + `bluetooth` (`qcom,qca6390-bt`),
  `serial1 = &uart6` (without the alias qcom_geni_serial refuses the port: "Invalid line -19"), `local-bd-address` (without it BlueZ treats the chip as
  unconfigured and shows no controller), and `&i2c4` with the gauge. `&gpi_dma0` and `&qupv3_id_0` must be enabled for i2c4.
- Config: `PCI_PWRCTRL_PWRSEQ=y` (was `m`), `ATH11K=y`, `ATH11K_PCI=y`, `BATTERY_BQ27XXX(_I2C)=y`.
- Firmware is not in the repo. Wi-Fi: copy `amss.bin`, `m3.bin`, `board-2.bin` from linux-firmware `ath11k/QCA6390/hw2.0/` to the rootfs. Bluetooth: `qca/htbtfw20.tlv`
  and `qca/htnv20.bin` were already on the rootfs.
- Stage 1's initramfs has no firmware, so both drivers fail there. `rootfs-patches/radios/q2radios` + `q2-radios.service` re-probe them once Stage 2 is up
  (unbind/bind `0000:01:00.0` from ath11k_pci, and `serial0-0` from hci_uart_qca). Gotcha: do not order that unit Before=bluetooth.service and then
  `systemctl restart bluetooth` from inside it; use `--no-block`, or it deadlocks.
- The clk warnings at ~2.2 s (clk_core_disable/unprepare, deferred_probe_work_func) are from the remoteproc/cdsp probe, not from these changes.

## Camera bring-up on 7.2 (2026-11-25)

Tools are upstream's `image/src/q2cam/*` (URFAVF3MBOY/quest2-steamos), built from source here with
`aarch64-linux-gnu-gcc -O2 -ffreestanding -nostdlib -static -fno-stack-protector -fno-builtin -I inc -w` (freestanding, raw syscalls only; reviewed before running).

| Stage | Result |
|---|---|
| ISP test pattern (`q2cam_tpg`: CSID TPG -> IFE fastpath RDI0, no sensor) | **works**: a 640x480 frame in 63 ms, clean teardown (one `CSID halt failed -110` at stop) |
| Sensor subdevs | 4x `cam-sensor-driver`, 6x `cam-csiphy-driver`, `cam-isp`, `cam-isp-fastpath`, `cam-cpas`, 13 subdevs, `/dev/media0,1`, `/dev/video0,1` |
| Sensor power (`q2camlive`) | slots 0,1,2 **power up** (L10C 3.0 V vana, S4A 1.8 V vio, MCLK0-2 at 19.2 MHz, verified in clk_summary/regulator_summary); **slot 3 fails EINVAL**: gpio95 (its MCLK pin) is held as a plain GPIO ("f100000.pinctrl:629") instead of cam_mclk |
| Frames | **works**: 3 sensors x ~59.8 fps, ~880 frames each in 15 s, hardware timestamps 16.7 ms apart, real images (640x481 incl. one metadata row) |

**RESOLVED (2026-11-25): the camera command sequence.** The MCU was rejecting upstream's strings because they carry no camera mask and skip `init`. Meta's own
`libsyncboss.so` (`odm_a/lib64`, read from the stock partitions) builds every camera start/stop/init call through one helper: command byte, then a **4-byte
little-endian camera bitmask** as payload (timeout 125). `camera_v2_start_streaming` = `0x2c`, `stop_streaming` = `0x2d`, **`init` = `0x2e`**, `deinit` = `0x2f`;
`init` then loads gamma tables and sends them with `0x25`, and `set_frame_config_v2` uses `0xb1` (not needed for streaming). The working sequence is
`2d 00 04 <mask>`, `2e 00 04 <mask>`, `2c 00 04 <mask>` ... capture ... `2d 00 04 <mask>` with mask `07000000` (slots 0-2; use `0f000000` once slot 3 powers up).
The old `0x28` probe and `0xdd` set_metadata_mode steps are not needed. `tools/q2camlive-mask-init.patch` applies that change to upstream's `q2camlive_main.c`;
`rootfs-patches/camera/patch_wl.py` adds `0x2e`/`0x2f` to q2headtrack's camera-command whitelist (it already forwarded 0x2a/0x2c/0x2d/0x28 and 0x03..0xdd).
Verified through the live tracker: 2643 images in 15 s, controllers kept streaming. The earlier notes below (command rejections) describe the old, incomplete sequence.

**Slot 3 fixed (2026-11-25):** `sm8250-oculus-hollywood.dts` had the clock pin-mux states of sensors 1 and 3 swapped (sensor1 pinctrl gpio97 + gpio request 95; sensor3 pinctrl gpio95 + request 97), so
sensor 3's gpio97 request collided with sensor 1's mux (`pin-97 EINVAL`). Swapping them fixed it (first as our own patch; the quest2-steamos version used now has the fix). All four sensors now stream ~59.8 fps (3512 images in 15 s, mask `0f000000`).

Still open: turning frames into tracking (`q2blobs`/`q2ctltrack`, or Meta's tracker).

### Meta's stock userspace, extracted for building native replacements (2026-11-25)
`tools/q2stockmount.py mount|umount` mounts the stock partitions of `super` (vendor_a, odm_a, product_a, system_ext_a, system_a, all ext4) **read-only** (dm --readonly, ro,noload,
a 1 MiB margin after the last extent because vendor_a's ext4 block count is 15 blocks larger than its LP extents, which makes ext4 refuse the mount otherwise). It was used to copy
vendor_a and odm_a whole plus the oculus/sensor/ossdk/tracking libraries of system_ext_a to the host (458 MB, 1122 files, kept OUT of git under `quest2-linux72/meta-extract/files/`):
- SyncBoss/camera: `libsyncboss.so`, `libsyncbossmanager.so`, `syncboss.bin` (MCU firmware) + `syncboss-unwind.bin`, `syncboss_consumers_ctl`, the four `com.qti.sensormodule.liteon_ov7251_*_syncboss_cam_N.bin`,
  `chicamera/com.qti.tuned.default.bin`, `firmware/CAMERA_ICP.elf`, `libfastpathcamerahal.so`, `libcamxcsl.so`, `libcamerahal.so`, `libxrcameratal.so`, `cameramuxmode/configv2.json`
- Sensors/OS SDK: `vendor.oculus.hardware.sensors@1.0-service`, `vrsensorsctl`, `libvrsensors-*`, `libsensor*`, `libossdk.oculus.so`, `allowedOSSDKEvents.json`
- Tracking: `trackingservice` + `trackingservice.cfg`, `libtrackingengines.so` (44 MB), `libhzos_tracking*`, hand/face/body/passive-tracking models under `odm_a/etc`
- DSP/audio: `vendor_a/dsp`, `lib/rfsa/adsp` skeleton libs, `cdsprpcd`/`adsprpcd`, `libacdb*`, `etc/acdbdata/*`, `audio_policy*.xml`
Nothing there is committed (firmware and vendor binaries, and the persist partition was never copied). Absolute-path symlinks were skipped on extraction (tarfile data filter).
Why no frames: the SyncBoss MCU starts the sensors, and it **rejects the command strings q2camlive sends** (found with `tools/sbcamprobe.py` / `tools/sbproxy.py`, which print the MCU's
own log records, type 0x92 and 0xd8, while the tracker is stopped):
- `2c0000` / `2d0400` (start / stop, no payload) -> `general_cam_mgr.c: Invalid camera ids provided: 0x0, num_cams: 4`
- With a one-byte camera mask (`2c0001ff`, `2d0401ff`): the MCU walks `ov7251[0x1] [0x2] [0x4] [0x8]` and says `not yet initialized` (start) / `not configured` (stop)
- `030004dd000101` (register 0xdd, 3 data bytes) -> `{HIFH}: set_metadata_mode: bad data_size=3`; sizes 1 and 2 are also rejected (4 or more not tried)
- `280000` / `280001ff` (camera probe) -> a type 0x46 stream packet with `00`, no log line; the cameras stay "not initialized"
- Same replies with the sensors powered by the AP, so it is not a power-sequencing problem.
Frame format is {type, seq, len, data}: `2c 00 01 ff` = type 0x2c, seq 0, len 1, data ff.
Hypothesis: this MCU firmware wants explicit payloads (camera mask, init/config data) that upstream's strings, written against Quest OS 4.19, omit. Next: read Meta's `libsyncboss`/sensors
service in the stock partitions (read-only, `q2stockcam.py` parses the super partition) to get the real camera init command, or run Meta's own tracker as upstream does.
Gotchas: `q2camlive` needs `/run/q2headtrack.pid`; `sbproxy.py` removes it on exit, so restart `q2-headtrack` afterwards. The camera commands briefly stall the MCU link
("bad magic from MCU" x10, IMU pauses ~5 s, controllers drop) and recover on their own.

### Camera sessions: why the second one failed, and the fix (2026-11-25)
Symptom: the first camera session after a q2-headtrack restart streamed ~59 fps x 4, every later one got 0 frames (also after `q2camlive daemon` was killed). The MCU log (read passively with
`tools/mculog.py` next to the live tracker) shows why: when the process dies the kernel powers the sensors down, the MCU can no longer stop them (`Failed writing I2C, reg=0x0100 ... Failed to stop streaming`),
and the next `init` hits `ov7251.c: OV7251 already initialized` / `Camera ov7251[0x1] is not yet initialized`. A tracker restart resets the SPI link and the MCU's state, which is why that "fixed" it,
and why a fresh stand-in process (sbproxy) always worked.
Fix (all in place): every session is `2d`, `2f` (deinit), `2e`, `2c` and ends with `2d`, `2f`, each with mask `0f000000` (`tools/q2camlive-mask-init.patch`); the tracker's forwarder waits
after the slow commands (`rootfs-patches/camera/patch_delay.py`: init 1.5 s, stop/deinit 0.4 s, start 0.3 s, others 0.05 s, because the MCU reads every sensor's chip ID over I2C during init);
`rootfs-patches/camera/q2-camd.service` stops the sensors with `ExecStop` (before the daemon is killed). Verified: daemon, abrupt kill, daemon, clean stop, daemon, and systemd start/stop/start all give 57-60 fps on 4 cameras.
In `daemon` mode the "fps per camera" log line is always 0 (the counters live in the forked readers); use `tools/shmcheck.py` (reads the published-frame counters of /dev/shm/q2cam) instead.

### Cameras start by themselves at boot (2026-11-25)
`q2-camd` (q2camlive daemon, all four sensors -> /dev/shm/q2cam, 60 fps) and `q2-ctltrack` (/dev/shm/q2cam -> /dev/shm/q2ctlpos) are enabled; `q2-radios` (Wi-Fi/BT re-probe) too.
Opt out with `touch /var/lib/q2/nocameras`. Verified over two reboots (kexec): after Stage 2 comes up all four cameras publish 60 fps with no manual step.
**Gotcha that cost a reboot:** the rootfs mounts `/etc` as an overlay (`lowerdir=/etc, upperdir=/var/lib/overlays/etc/upper`) AFTER systemd has read its units. Unit files and `*.wants` links written to the
running `/etc` land in the upper layer: they persist on the btrfs root and `systemctl is-enabled` says "enabled", but systemd does not start them at boot. Put them in the LOWER layer instead:
`mount --bind / /mnt/rb` (non-recursive, shows the underlying /etc), copy the unit to `/mnt/rb/etc/systemd/system/` and symlink `../<unit>` in `/mnt/rb/etc/systemd/system/multi-user.target.wants/`, `umount /mnt/rb`.
q2-headtrack and q2-buttons were already installed that way. Units: `rootfs-patches/camera/q2-camd.service`, `q2-ctltrack.service`, `rootfs-patches/radios/q2-radios.service`.
Source-built binaries in /usr/bin: q2camlive (patched, see tools/q2camlive-mask-init.patch), q2blobs, q2ctltrack (upstream sources, unmodified); originals saved as `*.upstream-prebuilt`.

### Controller tracking status (updated 2026-11-25)
**Native camera tracking works end to end, no Meta runtime involved.** With both controllers held 30-60 cm in front of the headset, `q2ctltrack` locks both hands: e.g. LEFT at x 0.27 y 0.03 z -0.66 m
from 17 LEDs seen by cameras 0x14, 0.84 px reprojection error; RIGHT found in the same window. SteamVR's q2hmd picks it up per hand ("left hand: position from the cameras", "controller orientation: controller IMU,
heading from the cameras") and falls back to the arm model after 1.5 s without camera data ("cameras lost it for 1.5 s, arm model"), so running q2-ctltrack at boot is safe. SteamVR + 4 cameras + solver: 49 C, fan 9.4k RPM.
- Camera order is right as is: `/var/lib/q2/cam_mirror` = 1 (mirrored slot -> calibration mapping) gave NO lock; leave the file absent.
- No LED sync was needed: the controllers' LEDs are visible and lock without us sending any NICE schedule or LED config.
- Weak point is lock *stability*: frames are very dark (max ~40/255 indoors, default exposure) and the solver loses hands often ("few dots"); in a 40 s window with the controllers held up the left locked in 6 of 40 one-second
  windows, the right in 3 (hand placement was not controlled). More exposure/gain, i.e. a NICE schedule, is the lever.

What is decoded of Meta's NICE (camera scheduler) protocol (2026-11-25; libsyncboss.so static analysis + the MCU's own log strings and replies as the oracle):
- **Framing:** the MCU's other "commands" are registers of the generic **SET_DATA (type 3)** message: `{0x03, seq, len, reg, payload...}`. Sending 0x27/0x49/0xef/0x64 as raw message types is rejected with status `0x0102`
  (that is also what the MCU console, reg 0x27 "shell", returns: it is disabled in this production firmware build, so no text console). Camera start/stop/init/deinit (0x2c/0x2d/0x2e/0x2f) ARE raw types.
- **Schedule = SET_DATA reg 0xc7**, one 147-byte block per camera set, then **SET_DATA reg 0x64** (no payload) to commit; the MCU applies it at camera start. Block: `[0]=camera set id, [1]=n slots (<=8), [2]=n sets,
  [3 + 17*i]= slot i, [139:143]=u32 frame period us (8333 = the NICE tick, firmware rounds to 8332), rest zero`. Slot (17 bytes, little endian): `u8 tag, u32 PERIOD us, u32 0, u32 CAPABILITY mask, u16 gain, u16 exposure us (<0x800)`.
  Capability bits (firmware print order): 0 Depth, 1 Constellation, 2 Hand LED, 3 **Unused** (setting it, e.g. mask 0x0f, makes the MCU assert "No slots available to schedule without the unused capability set"), 4 Droppable, 5 ETFT, 6 Eye LED, 7 Eye2 LED, 8 Face LED, 9 Body LED.
- **Valid camera sets are 1 and 3** ("No NICE handles found with camera_set 0 / 2" otherwise). Constraints reported by the MCU: each slot period >= 9139 us (independent of exposure), and the SUM of slot periods must be a multiple of the 8332 us tick
  ("Composite period 9266us is not aligned on nice period 8332us"), so at 60 Hz only a single 16664 us slot is possible at full resolution (Meta's table pairs 9266+7400 and 5200+11466 are for other frame configs). Exposure above ~500-1000 us makes the slot "unused" (assert) - 500 us accepted, 1000 us rejected; gain 128 accepted.
- Library helper `syncboss_nice_get_exposure_range` = GET_DATA-style reg 0x49 (request 0x0c + camera id): returns 0x0102 here. Table (type -> period class, slot period): 1: 8333/9266, 2: 8333/7400, 3: 16666/5200, 4: 16666/11466.
- Not decoded: controller LED config (`syncboss_input_set_led_config`, `..._set_led_ontime_us`, command-queue layer at 0x5aca0/0x68ca4), per-camera exposure/gain registers, the frame config (reg 0xb1) that sets the minimum slot period.
- **Result of the A/B controller test (controllers held steady ~40 cm in front, 60 s each):** default MCU schedule: LEFT locked 14 s, RIGHT 18 s (196 LED frames/s, 1.2 search tries/s); my single 16664 us slot with Depth|Constellation, exposure 500, gain 16:
  LEFT 0 s, RIGHT 0 s (0.1 tries/s). The schedule is accepted but makes tracking WORSE, and brightness (mean ~3-4/255, dominated by the sensor black level in a dark room) did not change with gain 128. So the NICE switch (`/var/lib/q2/nice`,
  read by q2camlive, off by default) stays OFF. In real VR use the hands locked only ~3% of the time, versus 23-30% when held still in front of the cameras, so camera field of view / hand placement during play is probably the bigger problem.
- Tools: `tools/sbproxy_nice.py` (stand-in forwarder that injects extra frames before camera start), `tools/nicetest.sh`, `tools/sbshell.py` (shell attempt, rejected), `tools/abtest.py` (lock statistics), `tools/pgmstats.py`.

### Boot bundle (2026-11-25)
`/mnt/HDD/quest2-boot/` (not in git) holds everything the Horizon-side jump needs: `Image-linux72` (byte-identical to the 7.2 build that ran all of 2026-11-25), `initramfs-linux72.cpio.gz` (stage 1: the repo's
`linux72/stage1/init` + busybox; pushed as `initramfs-probe.cpio.gz` because kxc.sh expects that name), `quest_kexec.ko`, `q2kexec`, `dtb/boot-{100,130,140,160,180}-fan.dtb`, `kxc.sh`, `host/` (nbd_server.py, kmsg_udp_recv.py, tn.py,
make_q2kexec_dtb.py) and `MANIFEST.sha256`. The DTBs are generated by `tools/make_claim_dtbs.sh <kexec dtb> <Image> <initramfs> <outdir> fan` and bake in the initramfs address, so regenerate them whenever the Image or the
initramfs changes. `tools/boot_quest2.sh [--go]` automates the whole Horizon -> Stage 2 sequence; see `BOOT_NEXT_TIME.md`. The rootfs itself is `/mnt/HDD/q2steamos/disk.img` (btrfs, generation 1226 at the last shutdown).
Clean shutdown: `q2vr stop`, `systemctl stop q2-ctltrack q2-camd` (deinitializes the MCU cameras), `sync`, `systemctl poweroff`; the headset then sits in its stock charging identity on USB (2833:0083, no adb).

### Charging and the controller LED protocol (2026-11-26)
**Charger (PM8150B, Qualcomm SMB5; no mainline driver).** The overlay now declares `pmic@2`/`pmic@3` (PM8150B) with its ADC (`usb_in_v_div_16`, `usb_in_i_uv`, `vbat_sns`, `vph_pwr` in
`/sys/bus/iio/devices/`) and the PMIC registers are readable in `/sys/kernel/debug/regmap/0-02/registers` (register map: Meta's `kernel-src/drivers/power/supply/qcom/smb5-reg.h`). Measured with the headset
on the PC-VR 2-in-1 cable (charger + PC): `CHGR_STATUS_1`(0x1006)=0x47 -> state 7 DISABLE_CHARGE, `CHARGING_ENABLE_CMD`(0x1042)=0x00 (charging is OFF, a setting inherited from Horizon), POWER_PATH(0x110B)=0xb5
(valid input, USB path, not suspended), APSD(0x1308)=0x04 (CDP), TYPE_C_SNK_STATUS(0x1506)=0x08 (partner advertises standard USB Rp, not 1.5/3 A), ICL(0x1370)=0x1e = 1.5 A, AICL done. USB input 5.0 V (no PD contract),
input current 0.7-1.3 A (amps = ADC uV * 5 / 1e6, Meta's PM8150B buck scale), battery 4.067 V flat, VPH_PWR 4.18 V (above VBAT: the input is powering the system, the battery is idle). Fuel gauge note: the BQ27Z561 on i2c4
reports 0 mA and a 1324 mAh "full" capacity, so its percentage is wrong (Horizon's healthd showed 74% / 3701 mAh at the same voltage). No PD stack is running under Linux (`pd_ignore_unused`, no typec node).
**Controller LED setting (decoded from libsyncboss, not yet tried on hardware):** controller register 0x28, 12 bytes = three u32 {A (global), B = LED on-time in us (per controller, `syncboss_input_set_led_ontime_us`), C (global)}.
Controller register write = MCU SET_DATA register **0xe2** (address type 1/2) or **0x8f** (other), payload `[u64 controller id][8 zero bytes][u16 timeout (2400)][1 pad][u8 reg][data...]` (length = data + 20, <= 255);
register read = GET_DATA register 0x8f with the same 20-byte header (reg at offset 19) answered in place. Camera NICE schedule: see above. Frame config (reg 0xb1) is not decoded yet.
**Scripts:** `tools/kexec_l2l.sh` does the whole Linux->Linux kexec + NBD re-attach + service wait (about 3 minutes); gotcha fixed: its web server must be started with `exec` and any stale listener on port 8000 killed,
otherwise a leaked server serving a deleted directory makes the headset download nothing and the load check fails (harmlessly: the kernel is not replaced).


## Charger driver and LED tools (2026-11-25) - status
- `linux72/drivers/quest2_charger.c` (+ DT node `charger@1000` in dts/sm8250-oculus-hollywood-kexec.dts, Kconfig `CHARGER_QUEST2`) **works on hardware**: it exposes `quest2-usb` (online, V/I from the ADC, ICL, USB type) and `quest2-charger` (status, charge type, VBAT, float voltage, fast-charge current, `charge_behaviour` auto/inhibit-charge, `voltage_max` 4.0-4.4 V).
- What it took to charge under Linux (all found by reading registers, none are in mainline): (1) Horizon leaves the USB input suspended (USBIN_CMD_IL 0x1340 bit0) across the kexec; (2) the charger sits in state 7 (DISABLE) even with CHARGING_ENABLE_CMD=1 until the enable bit sees a rising edge; (3) the charger watchdog (WD_CFG 0x1651 bit1, BITE_WDOG_DISABLE_CHARGING in 0x1653) disables charging about a minute after the last pet, so the driver pets BARK_BITE_WDOG_PET 0x1643 every 2 s (if the driver or kernel dies, charging stops by itself). The driver also refuses to enable charging unless FCC <= 1.9 A, float <= 4.40 V, no BAT_OV, no temperature flags.
- Verified: after a Linux->Linux kexec the charger goes to state 3 (fast) by itself and stayed there for the 3 minutes watched. Float voltage left by Horizon is 4.10 V, fast charge 1.8 A, ICL 1.5 A (CDP, no PD contract): ADC input reads ~5.4 V and ~375 mA; the headset draws part of that.
- `kexec_l2l.sh` gotcha found the hard way: the first two Linux->Linux attempts never jumped: `sync` over NBD+btrfs blocked > 30 s with camera/tracker daemons writing and the OLD kernel's hung-task panic rebooted the headset. The script now stops q2-camd/q2-ctltrack/q2-headtrack, sets hung_task_panic=0 and waits for the sync first. Separately, Horizon->Linux with payload base 130 hangs 0.3 s into boot (first time that window was free); `kxc.sh` now tries base 120 first.
- LED sync: `rootfs-patches/led/{patch_led.py,q2ledctl,q2ledscan}`; register 0x28 read/write verified on hardware; the offset scan has not been run (needs controllers held in view).

## Audio bring-up (2026-11-25) - status: SPEAKER PLAYBACK WORKS (confirmed by ear)
- Path: ADSP (APR v2) -> primary MI2S (gpio138 SCK, 139 SD0 = TX, 140 SD1 = RX, 141 WS, 136 MCLK; DSP is clock master, 48 kHz S16) -> C-Media CM710x DSP codec (I2C 0x2c on i2c8, firmware `CM710X.bin` over SPI on spi2) + AKM AK4331 (I2C 0x10) on one dai link; MAX98502 speaker amp is an enable pin (gpio145) toggled by cm710x.c. Board variant `cm710x_p1_1`: LDO enable gpio147, reset gpio148, package select gpio144.
- ADSP firmware lives in the headset's `modem_a` partition (read-only mount of /dev/sde4, `/image/adsp.*`); copy `adsp.*`, `adspr.jsn`, `adspua.jsn` to `/lib/firmware/qcom/sm8250/hollywood/` and `CM710X.bin` to `/lib/firmware/` (done on the current rootfs; never commit). The kernel asks for the ADSP firmware before the NBD root exists, so start it after boot: `echo start > /sys/class/remoteproc/remoteproc1/state` (TODO: systemd unit). Then the card `Quest2` appears and the CM710x DSP firmware downloads over SPI.
- The bug that cost hours: Quest OS's `qcom,codec-lpass-clk-id = <0x300>` is `Q6AFE_LPASS_CLK_ID_MCLK_1` (0x300) in Meta's headers, NOT INT_MCLK_0 (0x305). With MCLK_1 the AFE accepts the clock request. `qcom,instance-id-support` on `&q6afe` (Horizon's mixer `Instance ID Support` = On) makes mainline send the clock-set as AFE_SVC_CMD_SET_PARAM_V2 with an instance-id header (patched in q6afe.c; the old format was not the cause but matches Horizon).
- Use: `amixer -c 0 cset name="PRI_MI2S_RX Audio Mixer MultiMedia1" 1`, then `aplay -D hw:0,0 file.wav` (48 kHz S16 stereo). A -24 dBFS 1 kHz tone is LOUD: the CM710x speaker path has no attenuation set yet (look at its SPK/EQ/volume controls and Horizon's `tinymix_full` for the values Horizon uses). Not done: capture (PRI_MI2S_TX / mic DSP), headphones (AK4331 `Headphone Switch`), UCM/pipewire profile, volume buttons, the ADSP autostart unit.
- Code: `linux72/drivers/audio/{cm710x*,ak4331*,q6afe.c}` (cm710x/ak4331 are Meta's 4.19 drivers ported to 7.2), DT at the end of `dts/sm8250-oculus-hollywood-kexec.dts`. Kernel config: SND_SOC_SM8250, SND_SOC_CM710X, SND_SOC_AK4331.

## Horizon vs Linux capture tooling (2026-11-25)
`linux72/tools/q2_snapshot.sh` (POSIX sh, runs as root on Horizon or on our Linux) and `horizon_probe.sh` (host wrapper: `horizon|linux snapshot|audio|ctl|dyndbg`, plus `compare <horizon-dir> <linux-dir>`). Output lands in `/mnt/HDD/quest2-probe/` (outside git). `snapshot` = dmesg, logcat, props, clocks, regulators, gpios, pinctrl, power supplies, remoteprocs, ALSA/ASoC, PMIC regmaps, syncboss sysfs and users; `audio` turns on dynamic debug for Meta's q6afe/q6adm/q6asm/q6core/kona/cm710x/ak4331 and plays a tone; `ctl` straces (or ftraces) every process that has /dev/syncboss* open plus logcat and syncboss dynamic debug. Tested end to end on our Linux; the Horizon side needs a rooted Horizon boot.

## What Horizon actually does (strace of Horizon, 2026-11-25; raw traces in /mnt/HDD/quest2-probe/, never commit)
Tool: static aarch64 strace 6.12 (built from the official release, kept in /mnt/HDD/quest2-boot/tools/), pushed by `horizon_probe.sh horizon trace <secs> "<proc,proc>"`. Horizon has no debugfs and no syscall trace events, so strace is the only way to see its traffic.
- **Controllers / SyncBoss** (`vendor.oculus.hardware.sensors@1.0-service` owns /dev/syncboss, `trackingservice` solves poses and talks to it over a socket): Horizon never SETs controller register 0x28 (LED sync); it only GETs it (right controller) - the controllers run their built-in 39996/34/29830 schedule under Horizon too, so our LED-sync experiments changed something Horizon leaves alone. It does write controller registers we never touch: 0x97 = 00 (both, when tracking starts), 0x06 = 01 (both, at (re)connect), and 0x9b = `19 00 32 32 32 32 32 ...` / `01 00 ...` pairs sent every ~1 s per controller (looks like a haptics/keepalive; unverified). MCU registers used: 0xe2 (other address type) for 0x97/0x9b, 0x8f for 0x06/0x28; type-2 GET of register 0x7c polled periodically; camera commands 0x2d then 0x2f with mask 0x0f about 11 s after tracking starts, like ours.
- **Audio** (`android.hardware.audio.service`/`audioserver`): Horizon's mixer differs from idle only by `PRI_MI2S_RX Audio Mixer MultiMedia1` = On and `Playback Channel Map0` = 1 2; the CM710x/AK4331 controls (EQ, volumes) are untouched, so the speaker volume is applied in software. The mixer readbacks for the SPK/MIC EQ bands are noise (the codec returns different values each read). Horizon `Instance ID Support` = On.
- Not yet checked: what 0x06/0x9b/0x97 do (decode from jedi-app), the sensors service's other fds (stream reads), `trackingservice`'s shared-memory pose format.
- **Haptics (Horizon strace, controller register 0x9b, via MCU register 0xe2):** data = `<cmd u8><5 channel bytes>...` padded to 32 bytes. Seen: `19 00 32 32 32 32 32` (cmd 0x19, five channels at 0x32) alternating with `01 00...` about once a second per controller (a keepalive/idle pattern), `19 00 5d 5d 5d 5d 5d` (all five at 0x5d: a stronger buzz), `14 00 6f 91 85 6f 6f` (per-channel values: a UI haptic), `02 81 81` and `19 00 00...` (stop). Register 0x97 = `00` at start (and `66` on one controller). Both controllers answered ("felt buzzes"). So a Linux haptics driver is: write 0x9b with the pattern above through the existing 0xe2 request header (see "Controller register access" above); amplitude units still unmeasured.
- **Charger under Horizon** (snapshot): input 5 V, 1.47 A (limit 1.5 A, `input_current_settled`), no PD (`pd_active=0`), float 4.4 V with step charging on, battery 24%: charging at ~0.7 A into the battery, ~5 W system. So the ~7.5 W ceiling is the same under Horizon; our driver left the float voltage at 4.1 V (Horizon's hold value from its last shutdown).
- **Microphone:** in Horizon, Horizon "doesn't hear" the user (user report, headset on a desk). Its HAL does open capture (device `handset-mic-aec-ns`, 3071 capture reads) and sets `MIC DSP Skip AEC`. Horizon has an off-body mute setting (`obtain_mute_when_off_body=1`), so this may just be the proximity sensor. To settle it, test PRI_MI2S_TX capture under Linux (arecord level) with the headset worn/near the mouth.

## Microphone (2026-11-25): capture path runs, the mic delivers digital zeros - in Horizon too
**Outdated: the microphone works since the CM710x reset fix, see "Microphone" near the end of this file.**
- Horizon: the user speaks and Horizon "doesn't hear" them, also through a 3.5 mm headset mic. Its HAL does open the capture PCM (`handset-mic-aec-ns`).
- Linux: after patching `sound/soc/qcom/sm8250.c` to set the I2S bit clock for `PRIMARY_MI2S_TX` too (capture-only streams had no clock: `arecord` died with EIO; patch in `drivers/audio/sm8250.c`), `arecord -D hw:0,1 -f S16_LE -r 48000 -c 2` runs and records, but every sample is exactly 0 (2.1 M frames, both channels, through claps and speech), also with Meta's complete mic path (`mixer_paths.xml` default-mic + handset-mic-aec-ns: Mic Switch 1 1, Mic DSP Enable 1, Bypass 0, AEC 1, NR values; `q2audio capture` applies it) and PRIM_MI2S_TX Channels still stereo (Meta uses One).
- The CM710x answers on I2C (codec id 0x0231, DSP fw 0x00210204) and its firmware downloads. A working mic would show at least a noise floor, so the CM710x is not putting data on SD0 (gpio139). Same symptom under Horizon points at the headset's mic hardware / the CM710x mic front end, not at our port. Untested: mono capture (`PRIM_MI2S_TX Channels` = One), the 3.5 mm headset mic under Linux (AMIC path), measuring gpio139 activity.
- **Mic status (parked, low priority):** the mic worked in Horizon before this project (user played online games with it). After our sessions both internal mics AND a known-good 3.5 mm headset mic are silent in Horizon, also after a hard reset (all cables unplugged, power held ~15 s, 30 s wait). Linux captures exact digital zeros. PMIC baseline of the Linux state: `/mnt/HDD/quest2-probe/baseline/pmic_after_our_sessions.txt` (compare against a Linux boot taken after a hard reset to find persistent PMIC changes; the hard reset did not fix the mic, so PMIC state is not the cause). Remaining ideas: storage/state in Horizon's userdata (audio settings), the `mic` calibration file in persist (`/calibration/audio/mic`, read-only so far), CM710x firmware download state, Horizon's off-body/proximity gating.

## Controller registers, lock rate, and Horizon's camera auto-exposure (2026-11-26)
- `rootfs-patches/led/patch_ctlreg.py` + `q2ledctl reg|init`: generic whitelisted controller register writes (0x06, 0x28, 0x97, 0x9b) with the MCU register Horizon uses for each (0x8f for 0x06/0x28, 0xe2 for 0x97/0x9b). **Haptics confirmed on both controllers**: `q2ledctl reg left 9b 19 00 5d 5d 5d 5d 5d` buzzes, `... 9b 01 00` stops.
- Writing 0x06=01 and 0x97=00 (what Horizon sends at connect / tracking start) does NOT improve our lock: over 68 s with both controllers held still in view, LEFT tracked in 3% of seconds, RIGHT in 1% (found 6/5, 12188 LED frames, "seen by 2+ cameras" = 0). Every failure is "lost: few dots" (LEFT 138, RIGHT 68), none "bad fit" - the solver rarely gets enough LED blobs in a frame, never from two cameras at once. `tools/lockstat.py` / `lockwhy.py` summarize `journalctl -u q2-ctltrack` windows.
- Horizon never SETs LED sync register 0x28 (only GET). It runs a host-side **auto-exposure loop through MCU register 0xa1** (SET_DATA, 211-byte payload, ~25 writes/s): `<u32 group (1 or 4)><u32 camera id (0x11 or 0x13)><u16 exposure><u16 gain>...`; in the traced window exposure ramped 5000 -> 6500 and gain 48 -> 240 (0x30 -> 0xf0) in about one second, then held. The tail of the payload (offset 100..) carries a further 4-field block that changes with the same values. Unknown units (exposure probably 0.1 us: 500 -> 650 us). Our q2camlive uses a fixed setting: the likely cause of "few dots". Next: read q2camlive's exposure setup, send 0xa1 updates like Horizon (decode the rest of the 211 bytes from /mnt/HDD/quest2-probe/horizon-trace-20261125-225656/strace_987, `tools/a1.py`/`a1b.py`).
- Horizon's camera init (NICE schedule 0xc7, frame config 0xb1, commit 0x64) happened before strace attached, so it is not in the traces; the next Horizon session should start the trace before Horizon's tracking starts (restart `vendor.oculus.hardware.sensors@1.0-service` and `trackingservice` under strace, or capture at boot).

## Horizon's camera init, captured from process start (strace of the restarted sensors HAL, 2026-11-26)
Tool: `horizon_probe.sh horizon rtstart camerainit` ... `stop` (restarts `vendor.oculus.sensors-hal-1-0` and `trackingservice` under strace; decoders `tools/sbdecode.py`, `sbseq.py`, `ef.py`, `a1full.py`). Horizon's camera mode is NOT our NICE schedule (no 0xc7 / 0xb1 at all):
1. start: GETs of 0x40, 0x7c, 0xd2, 0xd3, then four `GET 0xe1 <u32 4|4|2|1|8>`.
2. `SET_DATA 0xef` (68 bytes = 4 x 17: `<u32 camera id 0x10..0x13><u32 0><u8 0><u32 exposure 5000><u32 gain 48>`) then commit `SET_DATA 0x64`. A second variant (ids 0..3: `0xffff,0xffff` for even ids, `38, 0x20030` for odd) is sent when the tracking mode changes; mode A = cameras 0x11/0x13 active (0x10/0x12 `0xffff` = off), mode B = ids 0..3.
3. tracking start: `6e 00` (IMU), `74 01 00`, camera `2e 0f 00 00 00` (init), `SET_DATA 0xa3 = {u32 mask 0x0f, u32 20000}` + commit 0x64, `GET 0xe1`, camera `2c 0f 00 00 00` (start), `GET 0x4e`.
4. then `SET_DATA 0xa1` at ~25 Hz (host auto-exposure): 210-byte payload = two 105-byte records, each `{u32 set mask, u32 camera id, u16 exposure, u16 gain, zeros..., @20 u32 1}`; record 2 starts at byte 105 with the paired mask (1<->8, 4<->2 pairing seen). In a dark scene exposure ramps 5000 -> 6500 (cap) and gain 48 -> 240 (0x30 -> 0xf0) within ~1 s. Our frames are dark (max ~40/255) with default exposure: this loop is the missing piece for LED detection.
5. controllers: `SET 0x8f` reg 0x06 = 01, `SET 0xe2` reg 0x9b haptics/keepalive, `GET 0x8f`.

## Horizon-style camera exposure on Linux: frames 5-10x brighter, lock rate 4-8x (2026-11-26)
- Whitelist in /usr/bin/q2headtrack (`sbcam` trigger) now also allows SET_DATA 0xa1, 0xa3, 0xef (`sed` on `b[3] in (0xdd, 0xc7, 0x64)`; backup `.prea1`). Scripts: `rootfs-patches/cam/hzmode.py` (sends Horizon's `0xef` per-camera exposure 5000/gain 48 + commit and `0xa3 {mask 0x0f, 20000}` + commit) and `hzexp.py set EXPOSURE GAIN` (the 0xa1 per-camera update; `hzexp.py measure` prints per-camera brightness from /dev/shm/q2cam).
- Order matters: `0xa1` alone did nothing; after `hzmode.py all` (0xef + 0xa3) then `hzexp.py set 6500 240` the frames went from mean ~4/255 (99% of pixels <= 8) to means 16-54 with p99 up to 255, and stayed bright for the next minute with no further messages.
- Lock rate, controllers held still ~40 cm in front for 66 s: before LEFT 3% / RIGHT 1% of seconds (found 6/5, "seen by 2+ cameras" 0, every loss "few dots"); with Horizon-style exposure LEFT 12% / RIGHT 8% (found 14/10, tracked frames 22/11, seen by 2+ cameras 13, losses now "bad fit" 19/13 and "few dots" 26/16, "out of reach" 1062 search tries). The bottleneck moved from detection to pose fitting. Brightness is now saturating in places (cam3 p99 255): a proper auto-exposure loop (Horizon's 25 Hz 0xa1 ramp, capped 6500 / gain 240) is the next step, plus persisting hzmode at boot (q2-camd runs the old MCU-default start `2d 2f 2e 2c`).
- Pitfall: `q2-ctltrack` must be running when measuring (a window with it stopped reads 0 seconds). Linux boot reliability: `kxc.sh` now tries only payload base 120 by default (other bases hang 0.3 s into the boot and reboot Horizon).

## Camera exposure tuning, final (2026-11-26): fixed exposure 1500 / gain 16 -> controllers tracked ~35-39% of solver steps
- `rootfs-patches/cam/q2camae` + `install_cam.sh` (installs the sbcam whitelist change, the daemon and `q2-camae.service` in the lower layer; verified: it starts at boot, re-sends Horizon's `0xef`/`0xa3` setup when q2-camd (re)starts, then applies the exposure). `/var/lib/q2/ae.conf` = `EXPOSURE GAIN` (default `1500 16`) or `auto`.
- a1 mask pairs select CAMERAS, not frame types: masks (1,8) control cameras 2-3, (4,2) control cameras 0-1 (the camera-id field did not matter in the test). The 4-frame brightness ripple seen at first was our own exposure updates, not a frame cycle.
- The MCU accepts exposure far below Horizon's 5000 start (200..6500 tested): at 5000/48 each camera sees ONE large saturated blob (~900-1500 px at 255: the controller LED ring blooming, plus a room lamp), which is why the solver reported "few dots"; at 1500/16 the saturation is ~20 px and the LEDs separate.
- Measured (tracked frames / solver steps, controllers held still ~40 cm in front, 60-70 s windows; `tools/lockfrac.py`): default MCU exposure ~0-1%; Horizon-style max (6500/240) 0.9% / 0.4%; first adaptive loop (mean target) 5.8% / 6.5%; **fixed 1500/16: LEFT 39.0% / RIGHT 35.3%**; 3000/32: 36.9% / 25.9%; 800/16: 33.7% / 33.0%. A saturation-driven adaptive loop failed (a lamp keeps pixels saturated at any exposure, so it drove exposure to 200 where the LEDs fall under the tracker's fixed blob threshold of 64: 0% tracked). q2ctltrack's blob threshold is hard-coded (`find_blobs(frame, 64, ...)` in image/src/q2cam/q2ctltrack.c).
- **Final run, everything started automatically at boot (fixed 1500/16, 70 s, controllers held still):** LEFT tracked 39.0% / RIGHT 41.4% of solver steps (3594 steps, 13292 LED frames, "seen by 2+ cameras" 1566, 163/200 re-acquisitions). Failure breakdown (step 3): "few dots" (<4 LEDs matched) ~1620-1670 per hand (~45% of steps) dominates; "bad fit" is only ~100-116 (3%), tilt mismatch 194, unclear 127. So the pose fit is not the bottleneck any more: roughly half the steps simply do not see enough LED dots. Most likely cause: the controllers' LED pulses (34 us every 39996 us by default, never synced by Horizon either) are not inside the cameras' short exposure window in every frame (exposure 1500 is ~150 us if units are 0.1 us). Next experiment: re-run the LED sync scan (`q2ledscan`, register 0x28: period 16664/33328 to match the camera frame period, on-time ~100-200 us, offset sweep) now that frames are dark and the dots are separate, and compare tracked fraction with `tools/lockfrac.py`.

## LED sync scan with the new exposure, and the speaker static (2026-11-26)
- Frame-pair scan (`rootfs-patches/led/ledscan2.py`: per offset one frame per camera with the LED pulse off (1 us) and on (150 us), analysed on the host as pixels with on-off > 25), period 16664, offsets every 1000 us: the LED appears at only 5 of 17 offsets (0, 7000, 10000, 11000, 15000; 147/331/197/27/190 px) and only in cameras 1 and 2 - no single clean offset window, which looks like the controller clock and the camera frame clock drifting against each other. Horizon never changes this setting, so the controllers stay on their built-in 39996/34/29830 schedule (nothing saved). Untested: longer pulses, shorter LED period. The old pixel-count scan (`q2ledscan`) cannot see the LEDs (lamp/bloom pixels dominate).
- Speaker static after every restart = the ADSP/CM710x/AK4331 are not initialised until `q2audio start` (the kernel requests the ADSP firmware before the NBD root exists). `rootfs-patches/audio/install_audio.sh` installs `q2-audio.service` (oneshot, lower layer) that runs it at boot; confirmed by ear that the static stops once audio is up; the boot-time start itself is not yet verified.

## Payload window hang: it is base 130, not "every window but 120" (2026-11-26)
- Evidence: base 120 boots (about a dozen times), **base 140 boots** (2026-11-26, with `initcall_debug ignore_loglevel`, kernel at 0x140000000), **base 130 hangs** 0.31 s into the boot in both crashes we have a log for (`/sys/fs/pstore/console-ramoops-0` ends at `[ 0.310] [drm] Initialized simpledrm`, just after `Freeing initrd memory` at 0.28 s and before the fbcon switch at ~0.36 s; no panic text = a core stalled): in both cases the claim of 130 succeeded, then Linux hung. Both crashes happened because the old order tried 130 first, or fell through to it when 120 was busy. Bases 100/110/150/160/170/180/190/1a0 are untested or were refused (-16) by Horizon. On a fresh Horizon even 130 and 110 answered -16: which windows can be claimed changes from boot to boot.
- Nothing in Horizon's `/proc/iomem` is special at 0x130000000 (plain System RAM), and the hyp/TZ-protected 2 MB windows move on every Horizon boot, so the most likely cause is a protected window inside the freed part of the payload window (the initrd/DTB pages freed at 0.28 s are reused by the next big allocation). Not proven.
- Fix in place: `kxc.sh` defaults to `BASES="120 140"` (known-good windows only); `boot_quest2.sh` passes `Q2_BASES` (default `120 140`) and, if both windows answer -16 and nothing jumped, stops with "reboot Horizon, get root, run this script again right away" instead of trying unknown windows (each hang costs a new root session).
- To learn more at no extra cost: during a normal session, once, run `Q2_BASES="150" ./boot_quest2.sh --go` (or another untested base) on a fresh Horizon; if it hangs, build DTBs with `make_claim_dtbs.sh ... "initcall_debug ignore_loglevel"` as the 6th argument to see the last initcall in pstore. Record each result here.

## Maximum RAM from the kexec (2026-11-26): Linux 3.4 GB -> 4.05 GiB described (+18%), stable
Measured with dry runs (`tools/claim_sweep.sh`, `claim_one.sh`: claim, log, release, nothing jumps) and one real jump:
- **The claim granularity is the 4 MiB pageblock, finer steps are worse.** Horizon's 4.19 `alloc_contig_range` isolates whole pageblocks and counts the part we already hold as unmovable, so only ONE claim per pageblock ever succeeds: step 4096 KiB 3720 MiB (160 ranges), 2048 KiB 1898 MiB (949 ranges), 1024 KiB 950 MiB: ~950 successful claims whatever the step. Use `STEP=4096`.
- On a fresh Horizon the block claim already takes ~97% of what is free (3720 MiB of 3.85 GB free); the rest of Horizon's RAM is memory it really uses (kernel slab/page tables, apps, graphics buffers). Refusals are all `busy` (pinned/in-use pages), never ENOMEM. Extra passes add only ~60 MiB.
- **Harvest (new in loader.c, `harvest_min_order=6`, `harvest_keep_mb=96`)**: after the block claim, free chunks of 256 KiB and up that sit inside blocks the claim had to refuse are taken straight from the buddy free lists (GFP_NOWAIT, `split_page`), merged with the claimed blocks, sorted into the DTB memory node. +130-510 MiB depending on how much is free. Chunks below 256 KiB are not worth it (thousands of DTB ranges; ~400 MiB stay unclaimed).
- **Stop only zygote** (`stop zygote; stop zygote_secondary`, STOPFW=2): the Java framework and apps (1+ GB) go, SurfaceFlinger and the composer keep the panel lit (DSI dpms On, brightness 255 verified from `/sys/class/drm/card0-DSI-1/dpms` and `/sys/class/backlight/panel0-backlight/brightness`). **Stopping the whole framework (`stop`, STOPFW=1) frees ~470 MiB more for Linux but turns the panel off, and both jump attempts made that way reset the headset (hard cold reset, empty pstore)**; `kxc.sh` now checks the panel from sysfs after stopping and aborts (restarting zygote) if it is not On.
- Result of the real jump (STOPFW=2, harvest on, 3 passes, claim_mb 5120, step 4096, base 140): `Memory: 3893144K/4249344K available` (was 3,592,192K total with the old settings), MemTotal 3.9 GB (was 3.4), 630 System RAM ranges, normal boot; a pattern test over 2816 MiB of the new RAM (`tools`-style python write/verify of every 4 KiB page) found 0 bad pages. zram swap (3.7 GB zstd, priority 100) was already configured by SteamOS; zswap is not in use.
- Defaults now (`boot_quest2.sh`): `Q2_STEP 4096`, `Q2_PASSES 3`, `Q2_STOPFW 2`, `Q2_HARVEST 6`, claim 5120 MiB, windows `120 140`. `loader/loader.c` keeps `loader.c.pre-claim-v2`. Still open: a long soak (SteamVR) on the larger map; raising the DTB/memblock limits to harvest small chunks (another ~400 MiB) is possible but not tried.
- **Soak on the larger map (2026-11-26):** after a Linux->Linux restart (`kexec_l2l.sh`, 630 RAM ranges, MemTotal unchanged 3.9 GB): `q2-audio` brought the Quest2 card up by itself at boot, `q2-camae` applied Horizon's camera setup + fixed exposure, tracker/cameras/solver active. Full-RAM write/verify pattern test (2816 MiB, 6 repetitions, services running): 0 bad pages. SteamVR (`systemctl start q2-desktop; systemctl start q2-vr; q2vr start`, the q2-vr unit is not started at boot) ran ~9 minutes with vrserver + vrcompositor up, MemAvailable steady at ~2.2 GB, no swap used, no oom/hung-task/lockup/SError lines in dmesg.

## Start order, 64 GB file, menu sharpness, more RAM (2026-12-30)
- **Start order:** Meta's tracker, then Wi-Fi/Bluetooth, then the sound hardware (`drivers/q2late.c`, `q2radios`, `q2audio`). Sound on at boot: the QCA6390 refuses its firmware (0 of 11 starts).
  S5A/S6A/S8C as Linux regulators with Wi-Fi already running: the compute DSP crashed when the tracker started. Causes unknown. The order also works by itself from a cold start.
- **Size:** `quest2.sh grow` (`q2pin grow`) enlarges the pinned file in Quest OS (48 GB took about 3 minutes; start SteamOS after a fresh restart, not straight after growing: the boot memory
  is taken by then). The block map changes, so the old seal no longer matches: `q2dm grown` in Stage 1 writes a new one only if the old seal is there and the old part has not moved. `q2swap` then
  enlarges the file system, except for the last MiB, where the seal is. Files written from Quest OS look random from Linux (Quest OS encrypts them), so Quest OS cannot write the seal itself.
- **Blurry menus:** the port sets SteamVR's `overlayRenderQuality_2` to 1 (low). 3 (high) was measured at 0.3 ms of GPU time, which was wrong, see 2026-12-31. `vrsysdistort` crashes vrcompositor. Stop Steam before restarting SteamVR:
  vrcompositor crashed at start with an older Steam still running.
- **72 Hz:** second mode in the panel driver (6144 lines instead of 4916, Quest OS' own timing); `q2kms hz 72` switches to it.
- **120 Hz:** third mode, from Quest OS' `hollywood-dsi-panel-jdi-dsc-4k-120Hz-video.dtsi`: the same clock and line time, 3686 lines, back porch 7, and panel commands F1/BE plus its own values for
  B9 and C0. A mode change restarts the panel, so the driver sends the commands for the new rate then.
  Tried on 2026-12-31: **black screen.** Vblanks and page flips went on, but the DSI video engine had stopped ("wait for video done timed out"). It is not known whether
  going back to 72 Hz was enough or a restart was needed. The first warning is `low vbp+vfp may lead to perf issues`: 22 lines between frames, the display engine wants 24 to fetch ahead. Whether that is the cause is not proven.
  The panel commands and the backlight formula match Meta's. `q2picture` refuses 120 for now. The menu needs 8.6 ms of GPU time at 670 MHz and 120 Hz allows 8.3.
- **Brightness:** in VR, Steam's slider changes SteamVR's setting `steamvr/analogGain`, and only if the headset has `Prop_DisplaySupportsAnalogGain_Bool`; setting the screen is then the headset driver's job. `rootfs-patches/q2bright` is a small driver of its own for both:
  100 % = backlight level 1000 as before, never below 20. `SteamClient.System.Display.SetBrightness` answers OK but opens nothing in `/sys/class/backlight` here. Steam runs as steamos, so `71-q2-backlight.rules` lets the group `video` write. The `BLU 0xB9 ... -110` errors at 72 Hz are gone with the present kernel.
- **Refresh rate slider:** the headset driver offers 72 and 90 (`q2hmd/lens-centres.patch`), Steam stores the choice as SteamVR's `preferredRefreshRate`, `q2-hzwatch.path` sees the change and `q2hzwatch` restarts SteamVR with it. While a game runs it only counts from the next start. SteamVR leaves the setting out of its file when it is 90, its default.
  90 Hz with 75 % picture: no late frames in the menu or with Celeste loaded (5.7-7.1 ms of 11.1). Off: `/var/lib/q2/nohzwatch`.
  The restart looked like a crash at first: Steam vanished, a second Steam came up and was killed, and the bare desktop showed for about two minutes. `q2steam stop` did not exist (it stopped Steam and started it again), and every SteamVR start waited
  60 s for a `q2blit -G` that is no longer used (`patches/q2steam-stop.patch`, `patches/q2vrd.patch`). Now about 40 s, with a message on the screen.
  While SteamVR restarts, `/run/q2busy` exists and the headset does not fall asleep; the power button is kept until Steam is back. A file older than 5 minutes does not count.
  `q2picture restart` waits until `q2vrd` reports `stopped`: a start requested while it still cleans up was thrown away, and SteamVR came back 2.5 minutes later.
- **Smaller picture, enlarged by the screen hardware** (`/var/lib/q2/panelscale`, percent): never worked before, because this kernel comes from Valve's for the Steam Frame and keeps all four layers that can
  enlarge (VIG0-3) for its lens colour correction. `msm.dpu_use_planar_cac=0` on the command line frees them. 72 Hz, GPU time of the compositor: 8.7 ms at 100 %, 7.2 ms at 75 %.
  `patches/dpu-sharpen.patch`: the same hardware has a sharpener ("detail enhancer"), settings in `/sys/module/msm/parameters/dpu_sharpen`, off by default, good values not found yet.
  Do not try to read the scaled picture back through the writeback connector on the second CRTC while SteamVR runs: the headset froze at once.
- **Sharpening** (`q2picture sharpen 0..100`, `patches/steamvr-layer-sharpen.patch`): a contrast-adaptive pass inside the shader that copies the finished picture to the screen buffer, so there is no extra
  pass over memory. It works on green only with gathers, as Snapdragon GSR does. Reading all colours of all neighbours cost 20 more dropped frames out of 128. `Q2VR_TW=2` is now the default.
- **RAM Quest OS still uses at the jump** (`inherit=1`, `qkx_inherit()` in loader.c): only pages whose type proves that they are ordinary memory, checked again
  right before the jump. Measured on a fresh start: 763 MiB in 4527 pieces on top of 3899 MiB. The first real start hung before Linux' first log line: the kernel only takes `INIT_MEMBLOCK_REGIONS`
  pieces that early and panics beyond that. Reproduced and fixed in QEMU (2048 -> 9216). Confirmed on the headset on 2026-12-31 (4335 and 4340 MB), now the default; 0 in that file switches it off.
- **MGLRU** is on (`CONFIG_LRU_GEN`).

## Games, menu speed, lens position (2026-12-31)
- **Games:** Steam passed its `/opt/q2gpu` driver settings (needed by the 4.19 kernel) on to games; that folder does not exist in the box they run in ("Couldn't find matching GLX visual").
  `q2launchwrap` now removes them. With the newer Steam, `~/.steam/sdkarm64` is a link to `linuxarm64`, so the hook takes the place of Steam's own `steam-launch-wrapper` there (kept as `.q2real`).
  Steam decides at its start whether it can use that file; if not, it falls back to the x86 one and games end with code 126.
- **Menu speed, 72 Hz, dropped frames out of 90:** overlay quality 3 + sharpening 50: 35-39; 2 + 50: 15-16; 2 + 0: 0-1. Compositor GPU time: 12.1 ms with quality 3, 9.5 ms with 2 or 1.
  No measurable difference: render scale 1.27 or 1.0, achromatic distortion, `renderSystemLayerInDistortPass`, `flushall` in the compositor's TU_DEBUG.
- **Lens position:** an AS5510 magnetic sensor at 0x56 on i2c13 (a94000), powered by L10A at 2.96 V (Meta: `hollywood-evt.dtsi`, `drivers/staging/oculus/as5510.c`, `ro.iad.sysfs_nodes`).
  The other sensor Meta lists, `ipd_sensor` on the PM8150B, is not connected on this headset (about 16 mV at every position). Readings here: 283, 515 and 749 for positions 1, 2 and 3. `q2lens` turns them into `ipdpos` and `ipdmm`.
- **Never read `/sys/bus/nvmem/devices/qfprom*/nvmem`:** parts of the fuse area are locked, and reading them crashes the kernel at once.
- **GPU above 587 MHz** (`q2gpu`, `patches/gpu-undervolt.patch`): Quest OS stops at 587 MHz (`gpu_available_frequencies`); 670 MHz is Qualcomm's next step for the Adreno 650. KonaBess-style tools flash the boot partition
  and need an unlocked bootloader; here the device tree is ours, so nothing is flashed. In Steam's menu: compositor 9.5-9.6 -> 8.6 ms, 1-3 C warmer, about 0.05 W more. `gpu_undervolt` lowers the GPU core voltage by whole
  levels (670 MHz: level 256 instead of 320). One step lower: 8.7-8.8 W for the whole headset instead of 8.9-9.0, one SteamVR start each, so the saving is not certain. No GPU errors within a few minutes in the menu; games are untested.
  Default: 587 MHz, normal voltage. `q2gpu keep` stores another choice.
- **Speakers:** the CM710x level went back to 67 at every start; Quest OS uses 87 (15 dB louder). Now 87, with the volume at 60 % the first time. 
- **Microphone:** works since the CM710x is reset at the start (next point). `q2audio capture` uses the direct path (`Mic DSP Bypass`); the chip's voice-processing path still gives silence. Noise -58 dBFS, speech about -42 dBFS
  before the +15 dB that `q2audio` adds. SteamOS uses it as the default input.
- **Steam's menu reacted seconds late:** 94-97 % of the time of Steam's drawing process (steamwebhelper, `--type=gpu-process`) went into `find_next_res`. Every GPU buffer allocation calls `dma_max_mapping_size` ->
  `dma_direct_all_ram_mapped`, which walks all pieces of RAM and starts from the beginning of the list for each one. After the kexec there are over 4000 pieces (`grep -c 'System RAM' /proc/iomem`).
  `patches/dma-ram-check.patch` first checks whether one range covers all of the RAM. The process then needed 13 s of CPU time in the first minute instead of 46 s in about 80 s.
- **Steam's menu disappeared for seconds:** Chromium ends its GPU process when `vkQueuePresentKHR` returns OUT_OF_DATE (`cef_log.txt`: `failed: -1000001004`), and gamescope's WSI layer returns that when a window changes its size.
  Our SteamVR layer turns it into SUBOPTIMAL for steamwebhelper only. Three crashes in five minutes before; none in the eight minutes after, with one conversion logged (`/tmp/q2vrdisplay-<pid>.log`).
- **Processor time (`q2perf`):** `q2blit` (hidden flat desktop, 40 % of a core) is paused while SteamVR runs, two helper loops look less often, and SteamVR's compositor and Meta's tracker get a higher CPU weight. Idle in the menu: processor 48 % -> 38 % busy.
- **Memory is the limit for games.** All swap is zram already (zstd, 1.44 GB in 313 MB); the swap file stays empty and zswap is off. In a session with the menu and Celeste, 6.7 million pages of program files were dropped and read again (`workingset_refault_file`).
  Tried and taken back: swappiness 180 together with MemoryLow and MemorySwapMax=0 for SteamVR and the tracker. Celeste hung while loading, with far more pages read again than before. The two were not tested apart; MemorySwapMax=0 also keeps
  SteamVR's idle graphics buffers from being compressed. Graphics buffers take 1.5-1.8 GB in total. Two of them were 256 MB each: one block of host-visible memory in vrcompositor and one in SteamVR's vrwebhelper, each with a single buffer
  over all of it, filled from the bottom. With Celeste running 83 MB and 0 MB held data (read with gdb through a pipe). Our SteamVR layer now puts 32 MB of real memory behind vrwebhelper's, 224 MB less (the compositor had 160 MB for a while, see the crash below); the rest of the addresses
  is ordinary memory that is only used when written. The GPU cannot see that part, so a thread watches it (`/tmp/q2vr-pool-overrun-*`) and the next SteamVR start uses the full size again. Off: `/var/lib/q2/nopoolcut`.
- **SteamVR, Steam and the game gone when a window is dragged (2027-01-01, twice):** a bug in vrcompositor ("Vulkan transfer ring buffer overflow"). It fills one 256 MB upload buffer from front to back; at the end the code for pictures
  waits for the GPU and starts at 0 again, the code for other data calls abort. A game window has a 3D shape of about 2.5 MB (2.3 MB corners, 174 KB indices in the crash dump, position 255.9 of 256 MB), made again while the window moves.
  `patch_vrbuffer.py` makes the second one start over too. The position only ever goes up, so 160 MB of real memory was never enough for vrcompositor: it has the full 256 MB again. vrwebhelper keeps 32 MB, it has not uploaded anything so far.
- **Flat games at 49 instead of 72 frames a second, and GPU faults at iova ...0c006980:** both came from the light a game window throws on SteamVR's floor (`enableLTCReflections`, section `dashboard`). With Celeste open: compositor 12.4 -> 7.5 ms of GPU time a frame,
  late frames 63 -> 0-6 of 128, and not one fault since, before about 180 a second. Switched off in the settings q2vrtest writes. No difference: `overlayRenderQuality_2` 0/1/2, `theaterModeReflection` 0 (only dims it), `theaterModeSharpness` 0, `environmentMode`, `enableSpatialize` (that is sound).
  A game keeps running, and keeps its memory, when Steam is stopped under it.
- **No sound at all, although every switch, clock and pin looked right:** Quest OS leaves the CM710x in DSP mode, where registers 0-4 are a
  window into its DSP's memory. The driver's set-up is written for a chip fresh out of reset, so after the kexec it went to the wrong place and
  the chip stayed as Quest OS left it. `cm710x_codec_probe` now pulls the reset line (gpio148) first. Confirmed by ear on the first start with it.
  Do not unbind/rebind the sound drivers by hand: a failed probe leaves its PM notifier registered and the next bind crashes the kernel.
- **Sleep (`q2sleep`):** not the kernel's suspend, but everything stopped while the kernel keeps running. Whole headset, USB cable in, Steam's menu: 7.8 W awake; 2.7 W with the
  screen off (`q2kms panel 0`, CRTC ACTIVE=0), programs frozen (cgroup freezer) and the tracker on standby; 1.85 W with the tracker on "sleep now" and frozen and the fan off; about 1.3 W with Wi-Fi off too.
  Meta's `IDomainPowerGate/trackingserver`: call 2 leaves the cameras and the 1 kHz SyncBoss stream running, call 4 stops both, call 1 starts them again (`q2islandhost gate <n>`).
  `q2island-inner` holds `/dev/cpu_dma_latency` at 0 (no idle states); `q2sleep` borrows that file with `pidfd_getfd` and changes the same request. cpu0 still never uses its deep idle state.
  PipeWire's devices are suspended first, otherwise the last bit of sound could repeat. Processor cores stay on: taking them offline would drop the affinities set by `q2vraffinity`.
- **Controllers after sleep:** the tracker drops them when it sleeps and takes them again only from a new source ("Received controller status from new source before old source death").
  So a process of its own (`q2islandhost hands`) holds them: `q2sleep` ends it first, the tracker unregisters both, and `q2island-inner` starts it again 3 s after waking up.
- **Clock after a long sleep:** SyncBoss's clock drifts about 9 us per second against the headset's. `shim.c` follows it by at most 1 us per packet (1 ms per second), so after 11 h of sleep
  the tracking data was 350 ms old at first and took 6 minutes to catch up ("Can't extrapolate more than a second", no controllers). It now measures the offset again whenever the packets had stopped for over a second.
  To check: `state age avg` in `/var/log/q2/metapose.txt` is about 2.6 ms.
- **Proximity sensor:** silent until the driver got its calibration (`PROX_PS_*` in Meta's persist partition, asked for as firmware files). `q2island-inner` copies them before the sensors service starts.
  `/dev/syncboss_powerstate0`, 11 bytes per message, byte 7: 2 = on the head, 3 = off.
- **`-16` at the start is not always memory:** `freeze_processes` returns -EBUSY within 1-3 ms when a wakeup event arrived ("Freezing of tasks aborted"). The loader now tries up to 10 times.

## Nearly all RAM: 4375 MB -> 5458 MB (2027-01-01)
Measured step by step on the headset (MemTotal). Horizon itself has 5832 MB; the other ~310 MB belong to firmware.
- **4409:** `swiotlb=2048`. The 64 MiB bounce buffer was never used beyond 4 slots.
- **4726:** `inherit_more=3`: CMA areas in which no driver has allocated anything (secure_display, user_contig, sdsp, qseecom_ta: ~200 MiB), and Horizon's `struct page` array (~90 MiB). Pieces from 16 KiB.
- **4855:** three no-map nodes deleted in the DTS. Upstream's `cdsp_secure_heap` (70 MiB at 8bf00000) does not exist in Horizon, where it is ordinary RAM; the splash and dfps areas (36 MiB) are only used by the bootloader.
- **5458:** late RAM (`/q2-late-ram`, `drivers/q2ram.c`, `patches/late-ram.patch`, service `q2-ram`): pages of Horizon's kernel and drivers stay reserved, get a checksum early in the boot, and are released
  once SteamVR runs if they have not changed. In the first run none of ~156000 pages changed (SteamVR, Wi-Fi, storage, sound, sleep). 1300 MiB of patterns held for 50 s with disk load and a sleep cycle: no error.
- **Owners** (`loader/owners.c`): protected pages look like any other raw allocation. Horizon's KGSL and ION lists say which buffers are ordinary (217 MiB) and which are protected (37 MiB, never listed).
  What nobody lists (161 MiB, mostly 2 MiB blocks) is step 8: reported, never touched.
- **What crashed:** reading all raw pages without knowing the owner (CPU hangs, watchdog restart). Asking the hypervisor does not work either: `qcom_scm_assign_mem` HLOS->HLOS is always refused (-22), and sharing
  a page with the CDSP and taking it back works for single pages but hung when done on many.
- ramoops lies in a region that Horizon reserves without no-map, so it showed up as "reserved" RAM: `q2ram_reserve()` skips everything in `/reserved-memory`.
- Thousands of reserved pieces make `reserve_memblock_reserved_regions()` quadratic (13 s in QEMU): skipped. `INIT_MEMBLOCK_REGIONS` is 28672 now.
- The claim of the payload window is retried for 5 s: one busy page used to refuse the whole start with -16.

## Less processor time for SteamVR, newer Mesa (2027-01-01)
- SteamOS uses Mesa (Turnip) for everything; Qualcomm's closed driver only exists in Quest OS. Measured awake in Steam's menu, percent of one core:
- **vrcompositor 76 % -> 19 %.** Two loops that only waited:
  - Mesa's `wait_for_available` (`tu_query_pool.cc`) reads the clock without a pause, and the compositor waits there for its timestamps in every frame: about 50 %. Our SteamVR layer now asks without `VK_QUERY_RESULT_WAIT_BIT`
    and sleeps 50 us in between, so no change to Mesa is needed. Off: `Q2VR_QUERYSLEEP=0`.
  - The layer's own thread for semaphores shared between programs asked the kernel for each of them every 250 us (about 15000 calls a second): 23 %, and 8 % more in vrwebhelper. Now only when the other side moved the counter or one of our
    submits has yet to signal, and all of them every 4 ms as a safety net (the log says when only that found a change). Off: `Q2VR_SEMLAZY=0`.
- Helper scripts started over 40 programs a second (`sleep`, `cat`, `renice` once per thread, `pgrep`); about half now. The firmware watchdog in `q2island-inner` is unchanged.
- **Mesa 26.3.3** (Mesa's own release, no changes) instead of a development version of 2026-10-07: same GPU time in the menu (6.1 ms per frame both), so the reason to update is fixes, not speed. `tools/build_mesa.sh` builds it; to update, give it a
  version and checksum. `quest2.sh` does not do this yet and still installs the older one.
- No gain: processor clocks chosen by the kernel (`schedutil`) instead of always the highest: 7.3 W against 7.2-7.8 W for the whole headset, and a few slower frames.
- **The bar below Steam's menu turned into a thin strip and did not react to the controllers.** gamescope (`handle_desktop_window`) stretches every window to 1920x1080 unless it already carries `STEAM_GAMESCOPE_VROVERLAY_TARGET` or belongs to a
  process named exactly `steamwebhelper`. Ours was `steamwebhelper.q2real`, so it was a race. SteamVR kept 1800x120 for the pointer, and Steam recomputes the cut-out only when the content changes, not the window. Steam's program now keeps its name and
  `steamwebhelper.sh` starts `steamwebhelper.q2wrap` first. A link with the right name is not enough: Chromium renames itself after `/proc/self/exe`.
- **VR games: sound, but SteamVR's empty room instead of the picture (2027-01-01).** First try with a VR game (Keep Talking and Nobody Explodes, Unity 2017, Proton 11 ARM64). Its SteamVR log: `vkImportSemaphoreFdKHR failed with error -13`,
  `Failed to create sync texture`. Our layer emulated shared timeline semaphores (needed on KGSL) with a memfd that only programs with the layer understand; games run without it. On the msm driver, Turnip shares them itself (DRM syncobj), tested in both
  directions between Mesa 26.3.3 (compositor) and SteamOS's 26.3.0-devel (games). The layer now leaves them to the driver; `Q2VR_SEMNATIVE=0` brings the emulation back. The `ImportVulkanImage Invalid texture 0x0` lines are six skybox pictures, not the game's.
- **VR games: laggy head tracking.** The game's GPU work kept the compositor from its turn (no preemption on this chip): 27 screen updates per second in the first try, 43 with the picture fixed. Turnip drew this game (4x MSAA, 1620x1932 per eye) without tiles; with `gmem` in
  `TU_DEBUG_FILE` (read while the game runs): 27 -> 17.5 ms per frame, 146 -> 3 dropped, 72 updates per second, the game itself at 36 fps. `q2launchwrap` sets it for every game; `/var/lib/q2/nogmem` switches it off. For 72 fps the game needs fewer pixels or less anti-aliasing.
  Untried: `msm.enable_preemption=1` (this kernel switches only between submits on a650) and `msm.num_hw_submissions` below 8. `steam://rungameid/` starts the flat version of this game, `steam://launch/341800/vr` the VR one.
- **No buttons in a VR game, controllers fine in Steam's menu.** SteamVR opens `config/legacy_actions.json` and `input/remapping_*.json` relative to its start folder (`bin/linuxarm64`; seen with strace), so every game without its own SteamVR layout got "Error loading action
  manifest ... FileNotFound" and no input. `finish.sh` links both folders there. The controllers present themselves as `frame_controller` because this SteamVR is made for it; SteamVR shows them as `oculus_touch` to games that have a layout for that. Its translation turns
  X into `dpad_down` and Y into the other D-pad directions; `q2vrtest` fed `x`/`y` instead (on the Frame, those are on the right hand): X and Y were dead and the right A and B pressed two buttons. Flat games are not affected, Steam reads the kernel's input devices.
- **Steam's Performance tab did not work.** steamos-manager only offers performance profiles to devices it has a file for; the port's `quest-2.toml` matched `qcom,kona`, the 7.2 device tree says `oculus,hollywood`. With `files/quest-2.toml`: three profiles (they change the CPU and
  GPU limits, read back) and a manual GPU clock, 305-670 MHz. gamescope also needs `--mangoapp`, as in the Steam Frame's gamescope-session: then Steam knows about the overlay. This gamescope starts mangoapp only while the overlay is on and a game is running (tested with Celeste).
  It is drawn on gamescope's windows (flat games); for VR the tab has its own switch. "TDP limiting is disabled" stays: this chip has no power limit to set.
  That was not what broke the tab: "Cannot read properties of undefined (reading 'toString')" came from the refresh rate slider, whose list (`Prop_DisplayAvailableFrameRates_Float_Array`) was empty. `q2hmd/lens-centres.patch` makes the headset driver fill it.
  Patched in the binary because the port's driver source is newer than its binary (different head prediction). Checked by opening the tab through Steam's debug port (`.cef-enable-remote-debugging`, removed again).
- **Wrong battery values.** UPower listed two batteries: the gauge (`bq27z561-0`) and our charger driver `quest2-charger` with 0 %. The port hid the charger from UPower under its 4.19 name; now under the new one (`upower.service.d/q2-onebattery.conf`).
- **Sound but no picture in ordinary games (Owlboy):** gamescope had crashed twice while Steam started, and q2steam then runs Steam in `--backend headless` until the next boot (`/tmp/q2gsheadless`): Steam's menu still works, game windows are shown nowhere.
  The crash is a bug in gamescope 3.16.29: `MouseCursor::getTexture` reads the pointer's picture with `row * height` instead of `row * width`, far past the end for a 9x16 pointer. `patch_gamescope.py` corrects it, and `q2picture restart` removes the marker.

## Streaming from a PC: the chip's video decoder (2027-01-01)
- SteamVR's streaming program (`tools/vrlink/bin/linuxarm64/vrlink`) decodes HEVC only through V4L2 and quits after about 15 s without a decoder. It needs the `venus` driver: only that one has the DISPLAY_DELAY controls, `iris` does not.
- `drivers/q2video`: Linux' own venus driver as modules, plus `q2videoon`, which switches the device tree node on. The firmware is the headset's own (`venus.mdt`, signed by Oculus). `q2-video.service` loads them; off: `/var/lib/q2/novideo`.
  Tested: 3840x2048 HEVC at about 200 frames per second (450 frames in 2.3 s), the first 40 pictures identical to the PC's decoding.
- **The firmware started but never answered (probe -110).** The hypervisor keeps eight SMMU context banks for protected streams and silently ignores it when one of them is given to another device: bank 28 left the decoder without translation (S2CR stayed 0x49).
  Three of the compute DSP's contexts had the same problem. `patches/smmu-secure-banks.patch` finds these banks when the SMMU starts and never hands them out. `venus.patch` checks the SMMU and refuses to start the decoder without translation.
- `q2desktop` closes `/dev/video*` at every start, because Steam's browser probing the decoder without its firmware killed the old kernel. The decoder is now left out (`patches/q2desktop-decoder.patch`, `72-q2-video-decoder.rules`).
- SteamOS mounts an overlay over `/etc` after systemd has read its units. Units added on the running system therefore do not start at boot; put them into the lower layer (`mount --bind / /mnt`, then `/mnt/etc/...`). `finish.sh` writes there anyway.

## Lenses, eyes and controllers exactly where Quest OS has them (2027-01-01)

Measured in Quest OS with a small OpenXR app next to Meta's raw tracking records (same memory format the island reads), then compared sample by sample.

- **Head:** Meta's head pose is the point midway between the eyes (0.0 mm, 0.00 degrees off). The old 7 cm upward offset in `q2metapose` was wrong; the default is now none (`island/metapose-eyes.patch`, `/var/lib/q2/meta_eye_offset`).
- **Controllers:** grip = raw pose turned 60 degrees about x, moved (0, -30, +40) mm; aim = raw pose moved (0, 0, -55) mm. Fit error 0.03 mm / 0.01 degrees, both hands.
  With the grip and aim points in SteamVR's `oculus_quest2_controller_*` models this gives `meta_ctl_offset` = `39.4 0 0 -0.007 0.03612 -0.03762` (left hand, mirrored for the right). Before, the grip was 68 mm and 39 degrees off.
- **Lenses:** the lens curve and scale in the driver are Meta's own, only the lens centres were a guess. Every headset has its real ones in `/persist` (`IPD_*`, `IPD_*_ADC`, `calibration/display/screen_offset.json`, which also holds serial numbers: never commit it).
  The island copies them to `/var/lib/q2/factory`, `q2lens` works out the centres with Quest OS's formula (its log line `SetLensPositions`; checked at 13 lens distances) and writes `/var/lib/q2/lensgeo`:
  lens distance, then toward the nose and up for the left and the right eye, in mm. The driver (`q2hmd/lens-centres.patch`) reads it at the start and follows changes. No teaching with `q2lens set` any more; `eyeshift` and `lensadj` stay 0.
- **The eyes were swapped:** the panel's upper half (rows 0-1831) is in front of the right eye (see `tools/stereo_test.c`; it also follows from the driver's own rotation, where "right" is toward row 0), but SteamVR put the left eye there.
  Near things looked double, and every lens value acted on the wrong eye in the wrong direction, so the by-eye values of 2026-11-25 (`eyeshift` +40, `lensadj`) do not count any more. `/var/lib/q2/eyeswap` = 1 is now the default.
- **A right controller that is not there:** the driver lets a USB mouse stand in for the right hand (`/dev/shm/q2ptr` from `q2input`) and showed it whenever the real one was off, mouse or not. Now only from the first use of a mouse or key until 60 s after the last (also in `q2hmd/lens-centres.patch`).
- The driver is now built from source, from the version whose binary the image has (`PORT_HMD_REV`). Newer versions predict the head pose differently.

## Battery life and the Performance tab (2027-01-01)

Whole headset in Steam's menu at 72 Hz, USB input plus battery current; the test headset's battery holds 2.5 of 3.6 Ah.

- **Measured one at a time, from 7.2-7.3 W:** fan 100 % -> 35 % (9600 -> 4900 rpm, same as off) -0.7 W; processor at most about 1.06 GHz -0.55 W; `schedutil` alone 0; GPU 441 instead of 670 MHz about 0, with the slow processor -0.15 W; GPU 305 MHz -0.65 W but dropped frames;
  one busy Steam page frozen -0.65 W; screen brightness 349 -> 100 -0.1 W; deep idle states allowed 0.
- **`q2power`** does this by itself: no game: low speed, full speed for 8 s after a button or stick; game: full speed; fan 35 % up to 56 C, 100 % from 75 C. The menu went from 7.3 to about 5.7-6.3 W without dropped frames. Off: `/var/lib/q2/nopower`.
- **The Store page never stops:** its front page plays a trailer and an endless banner animation, and Steam does not hide the page after it was left: 110-180 % of a core until Steam restarts. `q2power` stops (SIGSTOP) busy web pages when no controller was touched for a minute, and in games until the Steam button is pressed. Pages are the processes with a `Compositor` thread, and the oldest
  is Steam's own menu, which must go on (the first version, 9ca9888, could pause that one instead).
- **Profiles and manual GPU clock jumped back:** steamos-manager 26.4.1 always reports the first value to Steam. Fixed upstream ("Query ... value from root"); `tools/build_steamos_manager.sh` builds that version. Its device files have a new layout (`quest-2.toml`; `quest-2-old.toml` is for the image's version).
  The old Powersave profile also pinned the GPU at 525 MHz, which cost power.
- **Frame limit works**, but only as a divisor of the refresh rate: 30 gives 36 at 72 Hz, 15 gives 18. gamescope takes it through its Wayland protocol; the old X property `GAMESCOPE_FPS_LIMIT` is overwritten at once. Test: `gamescopectl debug_set_fps_limit 30`.
- No hardware or driver behind them here: TDP limit, variable refresh rate, tearing, half-rate shading.
- **Not done: memory runs at its highest speed all the time.** `fw_devlink.sync_state=strict` waits for `1dfa000.crypto`, which never gets a driver, so the interconnect keeps its INT_MAX start votes (`interconnect_summary`). Writing 1 to `state_synced` of `163d000.interconnect` and `1700000.interconnect` would
  drop them all at once; a driver without a vote of its own could then hang the headset.
- **None of this reached Steam at first:** the port starts Steam on a private message bus (`dbus-run-session`), where steamos-manager does not exist. finish.sh puts it on the user's normal bus. In VR, Steam's tab then has "Manual GPU Clock"; "System Profile" also needs the SteamVR
  settings `performanceSteamOSManagerCustomProfile` and `powersaveSteamOSManagerCustomProfile`, which `q2bright` fills in (Performance = Balanced, Playtime = Powersave). Test in the tab itself, not with `steamosctl`.
- steamos-manager runs its jobs as root and outside of Steam's own view of the system, so `platform.toml` is empty: no factory reset, formatting, BIOS or dock updates from Steam.

## "Desktop" and streaming from a PC (2027-01-01)

- **"Desktop" in Steam's list of programs did nothing:** `WAYLAND_DISPLAY` was set but empty, KWin then looks for a Wayland screen and ends at once. Its wrapper in q2steam now removes the empty variable; KWin runs on the GPU.
- **Streaming with Steam's VR link stopped after 15 s** ("Timed out getting information from the server" on the headset; on the PC, `vrserver.txt` repeats "Re-requesting static props: ... chaperone: 0"): our headset had no play area, and the PC does not start
  without one. `q2bright` now gives it one of 2 x 2 m with the floor at 0 (`Prop_DriverProvidedChaperoneJson_String`, `Prop_CurrentUniverseId_Uint64`). No "seated" entry: it would shift seated games. Heights before and after: 1.65 m.
- **The stream was pink, with two pictures in one:** the decoder is right (a frame copied from it and read with Turnip looks perfect: 1088x4352, compressed NV12, per eye a sharp centre and a wide surround). SteamVR's
  compositor asks the GPU for the raw video values and leaves colours and joining to one shader, `distort_ps_achromatic_se2`, which it only uses with `enableAchromaticDistortion`; ours was off. On, it would cost the lens colour
  correction for everything (measured in the picture on the display: red/blue against green at the edge 2.5/5.3 px before, 0/0 after). `q2chroma.py` keeps it: one instruction in vrcompositor, so the lens mesh has all three
  colours also in this mode, and the achromatic shaders run once per colour. Measured with it: 2.6/5.4 px, same brightness, same GPU time (6.7 ms at full speed).
- **It was still pink, for two more reasons** (seen with uprobes in the running compositor): (1) the setting alone does nothing, vrcompositor only looks at those shaders with `enableSimplifiedShaders` too, which makes everything else look worse.
  `q2chroma.py` changes that check: frames marked as a stream get them, nothing else does. (2) With a menu or overlay on top it takes the shader for menus over an ordinary picture (`_layered`). Valve's Frame avoids that with
  `renderSystemLayerInDistortPass`, which crashes the compositor here at every start (`/var/lib/q2/vrsysdistort`, leave it at 0). `q2chroma.py` sends this case, where vrcompositor only reported "must not happen", to shader 23 (`_se2_dr`,
  otherwise only used with that setting), and puts our own `q2stream.spv` there: stream, menus and lens colours in one. Tested: same result as Valve's shader with the same inputs on the PC and the headset; with the compositor forced to use
  it for everything, the headset's own menu is drawn correctly. With a real stream (No Man's Sky) the colours are right.
- **The stream moved at 4 to 5 pictures per second in the headset, smoothly on the PC:** everything before the lens correction ran at 72 (the game: 43,002 frames, 264 dropped; network, decoder and display too). The decoder fills 16 buffers in turn.
  `vrclient.so` (`SubmitTextureSetInfo`) always names buffer 0 as the picture and sends the number of the right one along; vrcompositor (`UpdateCachedTextures`) then copies that one over buffer 0. In its Vulkan renderer this copy is an
  empty function, so only every 16th picture was seen: 72 / 16 = 4.5. `q2chroma.py` changes one instruction in `vrclient.so`: it names the buffer with the new picture, which the compositor draws directly. Measured in the running
  stream: 1 buffer drawn before, all 16 in turn after, the right one each time; GPU time the same (4.5 ms), no dropped frames.
- **The cable only ran at USB 2 speed (480 Mbit/s):** streaming over it worked (SteamVR sends the stream over the cable, `10.42.0.x`, and Wi-Fi at the same time, about 130 Mbit/s each), but under Quest OS the same cable and port have USB 3.
  Nothing told the USB 3 PHY (`phy-qcom-qmp-combo`) which way round the plug is, and it assumes "normal". The PMIC knows (register 0x150b of `0-02`, bit 0 = attached, bit 1 = reversed). `quest2_charger.c` now passes it on (`orientation-switch`
  in the device tree), at the start and with the PMIC's attach interrupt. Tested as a module in the running system: USB switched off and on without it 480, with it 5000 Mbit/s; plug turned over and back: 5000 both times.
  569 Mbit/s of data to the headset, round trip 0.17 ms (Wi-Fi 2.7). Built into the kernel, but not started from it yet.
  The stream is not quicker with it so far: SteamVR took Wi-Fi as its main link, 88 % of the pictures were completed by the copy from there, and each picture has a fixed time slot anyway (97 ms at the start of that connection). Not tried: a shorter slot.
- **Delay of the stream, measured while playing at 72 Hz: about 80 ms** from the PC starting a frame to light in the headset. PC and network 7 to 15 ms (`vrlink_aftm_*.csv`, only written in the first seconds of a connection; total there 83.3 or 97.2,
  6 or 7 display periods), received to decoded 12.5 (7 to 22), waiting for its turn 19 (7 to 30), drawing to light about 36 (SteamVR's own figure). 418 of 433 refreshes had a new picture. The fix itself was confirmed by the user.
- **Bandwidth: leave SteamVR's setting on automatic.** Cable only, Wi-Fi off: automatic sends about 210 Mbit/s, decoding takes 14.5 ms, 842 of 866 refreshes had a new picture, 9 to 19 of 1,081 pictures not shown per 15 s. At the maximum (350 set, 320 sent)
  decoding takes 28 ms (up to 43), 60 new pictures per second, about 30 % late. The stream also stopped and restarted twice in that time (decoder stuck; whether the bandwidth was the cause is not known). The time slot was 83 ms after the last restart.
  "Encoded video size" 1344 was saved by SteamVR, but the stream stayed at 1088 per eye. Next: does the decoder (venus) run at its full clock?
- **Open: black after the headset slept in the middle of a stream.** The connection comes back, but the PC's compositor then reported "WaitForAcquire timed out" for every frame (for at least 10 minutes) and the headset stayed black (seen once, 13 minutes later still so). Not tested: whether starting the stream again is enough.
- **Open: the decoder's firmware reset itself 7 times** in the log of that evening ("VCODEC HW is hung due to (CCE 0 VPP 1 VSP 0)"). Cause unknown.
- **The PC went down to 10 pictures per second in the middle of a stream** ("entering standby" in its `vrserver.txt`, "AppSlow"): SteamVR knew nothing about the headset being worn, so sitting still for a few seconds counted as not in use.
  `q2bright` now adds `/proximity` to the headset, always on (when it is taken off, q2sleep puts the whole headset to sleep). Activity level on the headset: 0 (idle) before, 1 (in use) after.
- **No stream picture for the first seconds: a bug in Linux' decoder driver** (venus). Steam Link restarts the decoder's input after it got the picture size and before it starts the output. The driver then went to the state for a size change
  in the middle of a stream, in which starting the output does nothing: "Broken pipe" and no picture until Steam Link gave up and began again. Fixed in `drivers/q2video/venus.patch` (`vdec_start_output`). The same order of calls in a test
  program: 0 pictures before, 108 of 108 after. Still open: how much of the delay (73 to 97 ms, `vrlink_aftm_*.csv` on the PC) came from it. To see more: `echo 3 > /sys/class/video4linux/video2/dev_debug`, dynamic debug for `venus_core`.
- Idle menu: GPU limit 490 instead of 441 MHz. At 441 MHz 8 of 128 frames were lost, at 490 none.

## Restart starts SteamOS again (2027-01-02)
- `q2-restart.service` (wanted by `reboot.target` only) runs `q2restart load` late in the shutdown: kernel and RAM disk from `/usr/share/q2vr/boot`, the running kernel's own device tree unchanged, the same place in
  memory, and the block map rebuilt from `dmsetup table q2root` (same checksum as `q2pin export` gives in Quest OS). systemd's last step (`/usr/lib/systemd/system-shutdown/q2restart`) jumps. Anything that does not fit: normal restart, Quest OS.
- **The DSPs must be off before the jump** (`q2dspoff.ko`, `qcom_scm_pas_shutdown` for 18 and 1). Not through remoteproc: that takes the sound drivers down first. Not tried without it.
- `/usr/share/q2vr/boot` must hold the running kernel (build ID is checked), so after installing another kernel in Quest OS's boot folder copy `Image`, `initramfs.cpio.gz` and `rootmap.slot` there too; otherwise Restart ends in Quest OS.
- Tested 3 times in a row: sound, both DSPs, Wi-Fi, tracker, SteamVR and all 5.6 GB come back. `q2restart check` tests everything but the jump, `q2restart quest` restarts into Quest OS, log in `/var/log/q2/restart.txt`.
- Restart and shutdown waited 90 s for gamescope, which ignores SIGTERM once SteamVR is gone; `session-.scope.d/q2.conf` makes that 12 s. SteamOS answers again 20 s after it went down (was 110 s).
- USB 3 with the plug either way round is confirmed with the built-in driver (5 Gbit/s after each flip).
- **Bluetooth after a restart:** 1 of the first 4 restarts crashed after 2 minutes (`kernel_panic,hung`): the chip had been left on, did not answer the new kernel, and `unbind` in `q2radios` waited over 30 s for the driver's
  retries. Never seen after a start from Quest OS (16 logs). Now `q2restart` unbinds it before the jump (0.1 s), and `q2radios` sets `hung_task_panic=0` while it rebinds. Quest OS keeps the crash log: `adb shell dumpsys dropbox --print SYSTEM_LAST_KMSG`, no root needed.
- **Garbled picture whenever SteamVR was not drawing** (the same small block repeated everywhere; start-up text, fallback desktop, refresh rate changes): a full-size picture (1920x3664, not scaled) went through the DMA pipes
  (sspp_8/9), which underrun in every frame here, at 72 and 90 Hz (99 of 99, `encoder-0/status`), and the DSC stream to the panel breaks. The VIG pipes (sspp_0/1), which SteamVR's scaled picture uses, have none, even at 1920x3662.
  `patches/dpu-vig-first.patch` lets the driver take VIG first. Why the DMA pipes are too slow is unknown. The underrun counter stops about 6 frames after the last new picture, so a still picture shows only a few.
- After a kernel update, `/usr/share/q2vr/boot/also-for` may list build IDs of older kernels with the same device tree; `q2restart` then accepts the newer `Image` from them.
- **Menus that move by themselves in flat games, Owlboy quitting at a tap:** Meta's `trackingservice` makes a gamepad for each Touch controller (`Device 0x...`, 2833:0160, again after every wake-up) whose sticks stay at 0 of 0..65533: fully up and left
  for a game. Owlboy's menu wandered to "Exit game", and the next tap chose it. `72-q2-meta-gamepads.rules` hides them from games; Steam's own "X-Box 360 pad" carries the buttons.
- **Open: gamescope (3.16.29) crashes now and then when a game starts or the headset wakes.** One dump: `handle_presented_for_window` uses a window's `main_surface` after that surface is gone (`info->last_refresh_cycle`, +0x1b2084). Second dump not worked out.

## Risk of Rain 2: what limits a heavy flat game (2027-01-02)

Lowest settings, 1280x720, 30 fps cap, headset at 90 Hz. About 24 fps (43 ms a frame) in the scene measured. Count frames by `dxvk-submit` jobs over 8 ms in `msm_gpu_submit_retired`; mangoapp's jobs miss frames (20 instead of 24).

- **GPU 100 % full at 670 MHz:** 25.5 ms a frame for the game, and with SteamVR's turns 38 ms until it is done; the game hands in the next frame only then. Close behind: the main thread, 52 ms a frame in a heavier scene (then the GPU has time left);
  0.46 instructions per cycle, 31 instruction cache misses and 22 wrong branches per 1000, almost all in FEX's translated code.
- **Gain: plain scaling in gamescope instead of SGSR** (`GAMESCOPE_NEW_SCALING_FILTER` 5 -> 0): gamescope then draws nothing (4.0 ms 25 times a second before). SteamVR 37 -> 51 updates a second, the slowest tenth of frames 48.9 -> 43.5 ms, the game 24.0 -> 24.4. `q2power` does it.
- **No gain:** main thread on the fastest core together with the compositor: far worse; with the compositor moved to 5-6: 24.7 fps but SteamVR 37 -> 34. Huge pages: memory too fragmented to make any. `gmem` drawing: game 25.5 -> 31.7 ms, SteamVR 22.
  Processor clocks by `schedutil`: same power (9.8 against 9.7 W) and no more frames; lower maximum clocks: 24 -> 21-22 fps. The DDR and L3 votes are already at their maximum.
- **VR games need `gmem`, flat games must not have it.** `q2launchwrap` does not get `TU_DEBUG_FILE` from Steam (only the game does), so its setting never arrived. Now `q2power` writes the file while a game runs: `gmem` if a program of the game has SteamVR's `vrclient.so` loaded, else empty.
  Keep Talking and Nobody Explodes, 90 Hz, switched back and forth: 73-75 -> 81-85 frames a second (game 6.0-6.4 -> 4.3-4.8 ms of GPU time a frame, SteamVR 3.8 ms + small jobs; GPU 99 % full both ways). Emptying the file for a flat game after a VR game is not tested yet.
- Not tried: 72 Hz, DXVK options, FEX settings.
