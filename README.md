# SteamOS on a locked Meta Quest 2 (Linux 7.2 via kexec)

Run mainline Linux 7.2, SteamOS and SteamVR on a retail Quest 2 **without unlocking the bootloader and without flashing anything**. A kernel module loaded from a rooted Quest OS ("Horizon") replaces the running kernel in RAM. Shut the headset down, turn it on again, and you are back in normal Quest OS.

SteamOS can run from a disk file on your PC, or from one large file on the headset's own storage, next to your Quest data. With that file you can start it from an app, without a PC.

> [!WARNING]
> This is an experimental project. Failed attempts normally end in a reboot to Quest OS, but you use it at your own risk.

> [!NOTE]
> Most of the code and notes here were written with an AI coding agent, and tested on one headset.

## Quick start

With a Quest 2 that already has root on Quest OS, connected to a Linux PC by USB:

```bash
git clone https://github.com/Raibatsu/steamos-quest2-kexec
cd steamos-quest2-kexec
./quest2.sh
```

That one command installs the tools it needs, downloads and builds everything, boots SteamOS and starts SteamVR. The first run takes a while, mostly for the downloads (about 5 GB). After that it goes straight to booting.

### Put SteamOS on the headset

Once the quick start works, you can move SteamOS to the headset. Shut SteamOS down with `./quest2.sh stop`, start Quest OS and get root, then:

```bash
./quest2.sh install   # copies SteamOS to the headset (a 64 GB file) and starts it from there
```

After the headset has been off, with root again:

```bash
./quest2.sh app       # installs the app "SteamOS", which starts it without the PC
```

Open the app from the App Library, under Unknown Sources, and allow root if you are asked. **Start SteamOS within the first minutes after a restart of Quest OS.** Later, Quest OS often uses the memory Linux needs, and the start stops with error `-16`. SteamVR and Steam then open by themselves after about two minutes. To shut down without a PC, hold the power button for 3 seconds.

If the headset has less space free, the file gets smaller by itself. `Q2_DISK_GB=32 ./quest2.sh install` chooses a size. `install` was tested on an existing setup; a complete run from an empty folder has not been repeated since.

### All commands

| Command | What it does |
| :--- | :--- |
| `./quest2.sh` | Build whatever is missing, boot SteamOS, start SteamVR. After `install`, it starts the copy on the headset |
| `./quest2.sh setup` | Only download and build; the headset is not needed |
| `./quest2.sh test` | Rehearse the boot without leaving Quest OS |
| `./quest2.sh install` | Copy SteamOS to the headset's storage and start it from there |
| `./quest2.sh app` | After `install`: put the app on the headset that starts SteamOS without the PC |
| `./quest2.sh grow` | Make an existing SteamOS file on the headset 64 GB (or `Q2_DISK_GB`) large; everything in it stays |
| `./quest2.sh pc` | Start the copy on the PC, even after `install` |
| `./quest2.sh vr` | Start SteamVR again |
| `./quest2.sh hz 72` | Refresh rate of the screen: 72 (the default) or 90. Restarts SteamVR |
| `./quest2.sh sharpen 50` | Sharpen the picture, from 0 (off) to 100; new installations start at 40. Takes effect within seconds |
| `./quest2.sh shell` | Open a root shell on the headset |
| `./quest2.sh stop` | Shut down cleanly. Use this rather than pulling the cable |

**Contents:** [What works](#what-works) · [How it works](#how-it-works) · [What you need](#what-you-need) · [Safety rules](#safety-rules) · [What the script does](#what-the-script-does) · [Troubleshooting](#troubleshooting) · [Working on the code](#working-on-the-code)

## What works

Status: 2027-01-02, tested on one headset. Steam's menu works in VR, Celeste and Owlboy run on the headset at a stable 60 fps, and No Man's Sky streams very well from a PC.

| Part | Status |
| :--- | :--- |
| Boot from Quest OS into SteamOS | ✅ From the PC, or from the app on the headset. A start sometimes fails and the headset goes back to Quest OS; try again |
| SteamOS on the headset's storage, without a PC | ✅ |
| SteamVR and Steam's menu | 🔄 Usable at 72 Hz, but it still stutters, mostly when memory runs short. The picture is drawn at 75% size and enlarged by the screen hardware |
| Games | ✅ Celeste and Owlboy play at a stable 60 fps, also over long sessions. 🔄 The VR game Keep Talking and Nobody Explodes runs, but at a low frame rate. Others are untested |
| Brightness | ✅ With the slider in Steam's menu |
| Refresh rate | ✅ 72 and 90 Hz, also with the slider in Steam's Performance tab; SteamVR restarts for it (about 40 seconds). ❌ 120 Hz: the screen stays black, so it is switched off for now |
| GPU, all 8 CPU cores, fan | ✅ The GPU can run at 670 MHz instead of Quest OS' limit of 587: `q2gpu mhz 670` in `./quest2.sh shell` (`q2gpu` shows all choices) |
| Head and controller tracking | ✅ Position and rotation, by Meta's own tracker, which runs from the headset's own system partitions |
| Lens distance | ✅ The picture follows the lenses, with the lens centres measured for your headset in the factory, as in Quest OS. Nothing to set up. After moving the lenses, the edges of the picture are only exact from the next SteamVR start |
| Speakers | ✅ Working |
| Volume and power buttons | ✅ The volume buttons change the volume. Power: a short press is sleep or wake up, holding it for 3 seconds shuts down |
| Wi-Fi | ✅ Reconnects by itself after a restart |
| Restart and shut down | ✅ "Restart" in Steam starts SteamOS again, without Quest OS or root. After "Shut down" the headset is off, and the next start is Quest OS. `q2restart quest` on the headset restarts into Quest OS |
| Bluetooth | ✅ Starts; pairing is untested |
| Battery life | 🔄 The menu uses about 6 W instead of 7.3: slow while nothing happens, full speed in games and after a button press, fan by temperature (`q2power`). Steam's Performance tab has the profiles Balanced, Powersave and Performance |
| Charging and battery level | ✅ Charging works; the battery percentage is inaccurate |
| Memory | 5.4 GB of the headset's 6 GB, plus a swap file. About 0.6 GB of that arrives shortly after SteamVR has started (`q2ram` shows it) |
| Sleep | ✅ The headset sleeps one minute after you take it off (`q2sleep after <seconds>`, 0 = never) and wakes up when you put it on. Steam, SteamVR and games are paused where they are, downloads too. It uses about 1.3 W instead of 8 W. Head and controller tracking continue after waking up. Not yet tested with a game |
| Microphone | ✅ Working, without echo cancelling |
| Streaming from a PC | ✅ No Man's Sky streamed from a PC works really well, over Wi-Fi or the USB cable. The headset's own video decoder is used. Leave the bandwidth and the encoded video size on automatic in SteamVR's settings |

## How it works

```text
Quest OS (rooted) ──quest_kexec.ko──▶ Stage 1 ─────────────▶ Stage 2
Android, 4.19 kernel                  Linux 7.2 + tiny       SteamOS, from the headset's
                                      shell, all in RAM      storage or from your PC
```

1. `quest_kexec.ko` reserves free memory from Quest OS, copies in the new kernel and jumps to it.
2. **Stage 1** is a minimal system in memory. It finds the SteamOS disk and brings up a network over the USB cable, if one is connected. The headset is `10.42.0.2` and your PC is `10.42.0.1`.
3. **Stage 2** is SteamOS:
   - **On the headset**, it lives in one file, `/data/q2linux/steamos.img`. Quest OS fixes that file in place and hands Linux the list of its blocks. Linux writes only to those blocks, and checks a seal at the end of the file before using it.
   - **On the PC**, it is `disk.img`, which the headset mounts over the USB network with NBD (network block device).

## What you need

- **A Quest 2 with root on Quest OS.** `adb shell "su -c id"` must print `uid=0`. How to get there is up to you; this project does not cover it.
- **Kernel `4.19.325-cip128-st12` on the headset** (firmware build `52242990024200150`). `adb shell uname -r` shows yours. The script checks this and stops on any other version.
- **A Linux PC** (x86_64) with NetworkManager, sudo and 40 GB of free space. Arch-based systems are tested. Debian and Ubuntu should work, but are untested. On other systems the script lists the tools to install.
- **For SteamOS on the headset:** 74 GB of free space there for the normal 64 GB file; with less, the file is smaller (at least 16 GB).
- **A USB data cable.**

## Safety rules

- **Never flash, format or repartition the headset's internal storage.** Nothing here needs it: `install` only creates an ordinary file.
- **Do not move, edit or restore `/data/q2linux/steamos.img`.** Linux relies on its exact place on the storage. Use `./quest2.sh grow` to enlarge it.
- **Never run Meta's `hotplugd` under Linux.** It can update the firmware of the controller chip.
- **Never edit or mount `disk.img` on the PC while the headset is using it.** That corrupts the file system.
- **Never publish** device logs, serial numbers, device trees dumped from your headset, or firmware files.
- The PC servers have **no password or encryption**. They listen only on `10.42.0.1`; keep it that way.

## What the script does

Everything goes into `~/quest2`; set `Q2_HOME` to use another folder. Each step is skipped when it is already done, and repeated when its files in this repository change.

| Step | Result |
| :--- | :--- |
| 1. Check the headset | Model, kernel version and root. Copies the audio and GPU firmware from your headset to your PC |
| 2. Build Linux 7.2 | Valve's Steam Frame kernel plus the Quest 2 changes in `linux72/` |
| 3. Build the boot module | `quest_kexec.ko`, compiled against Meta's published kernel source |
| 4. Build Stage 1 | A small RAM disk with BusyBox |
| 5. Create the SteamOS disk | Downloads SteamOS from Valve and installs the Quest 2 programs, drivers and settings in it. Uses sudo to mount the disk file |
| 6. Set up the USB network | A NetworkManager profile named `quest2-usb`. Your internet connection is not touched |
| 7. Boot | Copies the files to the headset's temporary folder, reserves memory, switches to Linux 7.2 and starts SteamVR |

`install` then also creates the file on the headset and copies the SteamOS disk into it. `app` builds the app and puts the boot files next to that file.

All downloads are pinned to exact versions, and downloaded files are checked against known checksums.

The SteamOS disk, `~/quest2/disk.img`, is created only once, so what you install on it stays. The same goes for the file on the headset. To start over with the disk on the PC, run `./quest2.sh stop`, delete that file and run the script again.

To do things by hand, read [`quest2.sh`](quest2.sh) (one function per step) and [`BOOT_NEXT_TIME.md`](BOOT_NEXT_TIME.md).

## Troubleshooting

Logs are in `~/quest2/logs`, and the headset's kernel log is `~/quest2/headset-kernel.log`.

| Problem | What to do |
| :--- | :--- |
| `a root shell (su) is needed on Quest OS` | Root is usually lost when the headset restarts |
| `this headset runs kernel ...` | Your firmware is a different version. The boot module would have to be ported to it |
| `that step failed; full log: ...` | The end of the log is shown above the message. Fix the cause and run the script again; it continues from there |
| `display not awake` or `display not ON` | Cover the sensor between the lenses and retry |
| `no known-good payload window` or error `-16` | Quest OS is using the memory we need. Restart the headset, get root, and run the script straight away |
| `Stage 1 did not come up` | Check that `ip addr` on the PC shows `10.42.0.1`. If the headset went back to Quest OS, save `/sys/fs/pstore` as root; it may hold the crash log |
| `could not mount the NBD root` | Read `/tmp/q2_nbd_server.log`. A firewall may be blocking TCP port 10809 on the USB network |
| `SteamVR did not start` | Run `./quest2.sh vr` again |
| The picture goes dark and Quest OS starts again | The start failed. Get root and try again soon after the restart |
| SteamOS hangs | Hold the power button for about 10 seconds. The headset restarts into Quest OS |

## Working on the code

**Testing a new kernel is quicker without Quest OS.** While SteamOS is running, this replaces the kernel directly, with no reboot and no new root. It takes about 3 minutes:

```bash
cd ~/quest2
export Q2_BOOT_DIR=$PWD/boot Q2_DISK_IMG=$PWD/disk.img Q2_KMSG_LOG=$PWD/headset-kernel.log
boot/kexec_l2l.sh build/linux/arch/arm64/boot/dts/qcom/sm8250-oculus-hollywood-kexec.dtb build/linux/arch/arm64/boot/Image
```

The kernel source is in `src/linux` and its build folder is `build/linux`. The script resets `src/linux` when it rebuilds the kernel, so keep your own changes in `linux72/` in this repository.

| Path | Contents |
| :--- | :--- |
| `quest2.sh` | The script that does everything |
| `loader/` | `quest_kexec.ko`, the module that jumps out of Quest OS |
| `linux72/dts/`, `drivers/`, `patches/`, `*.config` | Linux 7.2 changes for the Quest 2 |
| `linux72/stage1/`, `linux72/host/` | Stage 1 `init`, and the servers that run on the PC |
| `linux72/rootfs-patches/` | Changes to SteamOS: tracking, cameras, audio, radios, lens alignment |
| `app/` | The Android app that starts SteamOS from the headset |
| `linux72/tools/` | Boot scripts, tests and hardware probes |
| `backends/`, `patches/`, `HANDOFF_STAGE5.md` | Earlier work, including the 4.19 test kernel |

| Document | Read it for |
| :--- | :--- |
| [`linux72/NOTES.md`](linux72/NOTES.md) | How each piece of hardware was made to work, with measurements |
| [`BOOT_NEXT_TIME.md`](BOOT_NEXT_TIME.md) | Booting by hand, step by step |
| [`DEVLOG.md`](DEVLOG.md) | The full history, including what failed |

**Good places to help:** testing games and performance.

<details>
<summary><b>Technical background: why kexec was hard on this headset</b></summary>

**Protected memory.** Quest OS's hypervisor locks random 2 MiB blocks of memory, different on every boot, and merely reading one hangs a CPU core. The loader therefore gives Linux only memory that Quest OS was able to hand over (`claim_mb`) or whose owner it can identify. Memory of Quest OS's kernel and drivers stays reserved at first; `q2ram` releases it once SteamVR runs, after checking that no device has written to it.

Other problems and their fixes:

Booting a fresh kernel via `kexec` from Meta's running Horizon OS (Android 12L / Linux 4.19.157) without going through `abl`/`xbl` cold reset hits several hardware traps on Qualcomm SM8250 (`kona`):

1. **Hyp / QSEE / PIL Locked CMA (`0xfdd00000` XPU Violation):**
   - Horizon OS loads the signed GPU zap shader (`a650_zap`, `pas_id=13`) into `linux,cma` (`0xfdc00000..0xffffffff`) and locks those physical pages in the hypervisor Stage-2 page tables.
   - If the kexec loader does not call `subsystem_put()` on `a650_zap` (alongside `adsp`, `cdsp`, and `slpi`) before jumping, the target kernel's buddy allocator hands out `0xfdd00000` and triggers an instant **Hyp XPU violation / watchdog reset** the first time the target kernel touches that page.
   - **Fix:** [`loader/loader.c`](loader/loader.c) explicitly shuts down `adsp`, `cdsp`, `slpi`, and `a650_zap` prior to DMA teardown, and the target DTB marks Horizon OS's active `qseecom_region` (`0xfc800000`, `20 MiB`) and `qseecom_ta_region` (`0xf8400000`, `16 MiB`) as `no-map`.

2. **Adreno 650 GMU `GPU_PDC_SEQ_START_ADDR` Stale Across Kexec:**
   - When Horizon OS's KGSL driver runs before kexec, it leaves the GPU RSC sequencer's `PDC_GPU_SEQ_START_ADDR` non-zero.
   - Mainline Linux 7.2's `a6xx_gmu_rpmh_init()` in `drivers/gpu/drm/msm/adreno/a6xx_gmu.c` skips programming the PDC sequence if the register is already non-zero, leaving GPU RSC microcode uninitialized so `RSCC_SEQ_BUSY_DRV0` times out (`-ETIMEDOUT`).
   - **Fix:** Clear `GPU_PDC_SEQ_START_ADDR` (`0`) before calling `a6xx_gmu_rpmh_init()` in [`patches/linux72-hollywood-kexec.diff`](patches/linux72-hollywood-kexec.diff).

3. **Cold Display & Backlight Rails After Horizon OS Screen-Off:**
   - When Horizon OS turns the screen off before kexec, it powers down three critical panel supplies:
     - `vreg_l14a_1p8` (`pm8150` LDO14 `1.8 V` VDDIO)
     - `pm8150l_lcdb` (`pm8150l` SPMI USID 5 `lcdb@ec00` `±5.7 V` LDO/NCP + `5.85 V` boost)
     - `vreg_l11c_3p3` (`pm8150l` LDO11 `3.3 V` Backlight Unit MCU rail)
   - **Fix:** Added a dedicated mainline PM8150L LCDB regulator driver ([`linux72/drivers/qcom-pm8150l-lcdb.c`](linux72/drivers/qcom-pm8150l-lcdb.c)) and wired the full power-up sequence + JDI `0xB9` DCS backlight brightness control into [`linux72/drivers/panel-oculus-hollywood-jdi.c`](linux72/drivers/panel-oculus-hollywood-jdi.c) and [`linux72/dts/sm8250-oculus-hollywood-kexec.dts`](linux72/dts/sm8250-oculus-hollywood-kexec.dts).

4. **Fast 6.4s Linux 7.2 → Linux 7.2 Self-Kexec (`dwc3` SMMU Fault & AOSS QMP Ack):**
   - Mainline `platform/dwc3` (`a600000.usb`, attached to `15000000.iommu`) and `platform/dwc3-qcom-legacy` (`a6f8800.usb`) had **no `.shutdown` callbacks**, leaving USB gadget DMA rings active while `arm_smmu_device_shutdown()` disabled SMMU translation (`CLIENTPD=1`).
   - **Fix:** Added `dwc3_shutdown()` and deadlock-free `dwc3_qcom_shutdown()` + AOSS QMP link-down ack wait in [`patches/linux72-hollywood-kexec.diff`](patches/linux72-hollywood-kexec.diff), plus `/bin/q2kexec` ([`linux72/tools/q2kexec.c`](linux72/tools/q2kexec.c)) supporting both `kexec_file_load` and `-D <dtb>` `SYS_kexec_load` with a 40-byte ARM64 DTB-override trampoline.

</details>

## Credits

- **[`URFAVF3MBOY/quest2-steamos`](https://github.com/URFAVF3MBOY/quest2-steamos)** — For the incredible Quest 2 SteamOS port, `panel-oculus-hollywood-jdi.c`, `sm8250-oculus-hollywood.dts`, and Stage 2 SteamOS infrastructure.
- **[`overpressure/linux`](https://github.com/overpressure/linux)** — Mainline Linux 7.2 SM8250 kernel tree.
