# NothingOS 2.0.x PL2 Port — Status & Debugging Guide (`past.md`)

## Setup
- **Port repo:** `Zoro-15/NothingOs-pl2-2.0.x`
- **Kernel repo:** `Nokia-Playground/android_kernel_nokia_sdm660` (`lineage-20`, fix commit `e3ddf484`)
- **Device:** Nokia 6.1 (`PL2` / `PL2_sprout`, SDM630, A/B, Kernel 4.4, panel `r69338_1080p_video`)
- **Prebuilt boot image:** `prebuilt/boot.img` (Kernel 4.4 `e3ddf484` + patched recovery ramdisk: `ro.adb.secure=0`, `ro.debuggable=1`, `/adb_keys`, `androidboot.selinux=permissive`)
- **Base images:** PE13 `vendor.img` + NothingOS 2.0.2 GSI `system.img` (`ext4`)

---

## Working Now
1. **Recovery display & root ADB:**
   - Fixed blank recovery display in `drivers/video/fbdev/msm/mdss_fb.c` (`e3ddf484`): `mdss_fb_var_to_panelinfo()` now reverses the `prg_fet` porch shift performed by `mdss_panelinfo_to_fb_var()`, preventing `v_front_porch` from being wiped to `0` on `FBIOPUT_VSCREENINFO`.
   - Passwordless root ADB works in recovery (`adb devices` → `recovery`).
2. **Persistent boot logging to `logdump` (`/dev/block/mmcblk0p79`):**
   - Earlier `logdump` had ext4 `RO_COMPAT` flag `0x10000` (from mainline `6.18`), which Kernel 4.4 could not mount RDWR. Reformatted with `mke2fs -t ext4 -O ^metadata_csum,^64bit -L logdump -F /dev/block/mmcblk0p79`.
   - Replaced the old `pl2_diag_init.c` wrapper with two tiny files:
     - `device/pl2/init/99-pl2-log.rc` → `/system/etc/init/99-pl2-log.rc`
     - `device/pl2/init/pl2_kmsg.sh` → `/system/bin/pl2_kmsg.sh`
   - Confirmed capturing full `kmsg_44.log` and `logcat_44.log` from `t=0.000s` on every boot.

---

## How to Pull Logs from Recovery
```sh
adb shell "mkdir -p /tmp/ld && mount -o ro /dev/block/mmcblk0p79 /tmp/ld && ls -lh /tmp/ld"
adb pull /tmp/ld/kmsg_44.log .
adb pull /tmp/ld/logcat_44.log .
adb shell "umount /tmp/ld"
```
(Fallback if `logdump` didn't mount: `adb pull /sys/fs/pstore/console-ramoops .`)

---

## How to Test Changes Quickly (No Full ROM Rebuild)
Because we have root ADB in recovery, most userspace experiments take ~10 seconds instead of a CI rebuild:
1. Mount `system_a` (`/dev/block/mmcblk0p81`) or `vendor_a` (`/dev/block/mmcblk0p83`) `rw` in recovery.
2. Back up the file, edit/push your change, keep proper mode + SELinux label (`u:object_r:system_file:s0`), `sync`, and `umount`.
3. Reboot normally for 30–60s, then reboot back to recovery and pull `kmsg_44.log` + `logcat_44.log` from `logdump`.
4. Only commit/rebuild via CI once a fix is verified on device.

---

## Current Blocker: Boot Animation Hang
Captured from `logcat_44.log` (full boot trace on Kernel 4.4):
1. `keymaster-3-0` (`/vendor/bin/hw/android.hardware.keymaster@3.0-service-qti`) connects to QTEE TA (`TA API 3.0, TA 3.120`) and crash-loops every 5s:
   ```
   E KeyMasterHalDevice: configure
   E KeyMasterHalDevice: ret: 0
   E KeyMasterHalDevice: resp->status: -38
   F android.hardware.keymaster@3.0-impl: Configure failed
   ```
   (`gatekeeper-1-0` connects to the same TA and registers fine.)
2. `keystore2` blocks forever waiting for `android.hardware.keymaster@3.0::IKeymasterDevice/default`.
3. `init` (`post-fs-data`) blocks forever on `vdc --wait cryptfs enablefilecrypto` (`vold` waits on `keystore2` for `/data/unencrypted/key`).
4. Because `post-fs-data` never completes, `zygote`, `system_server`, and `adbd` never start, while `surfaceflinger` + `bootanim` loop `part2` indefinitely.

### Current Experiment
- `system_a/system/build.prop` had `ro.build.version.security_patch=2023-07-01` while `vendor_a/build.prop` has `ro.vendor.build.security_patch=2021-04-01`.
- Patched `ro.build.version.security_patch=2021-04-01` on device (backup at `/system/build.prop.bak`) and in `device/pl2/system.prop`.
- If `resp->status: -38` persists, capture QTEE's internal log (`/sys/kernel/debug/tzdbg/qsee_log`) during boot to see the exact TA rejection reason.
