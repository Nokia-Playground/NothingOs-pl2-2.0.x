# NothingOS 2.0.x PL2 Port — Status & Agent Playbook (`past.md`)

## Setup
- **Port repo:** `Zoro-15/NothingOs-pl2-2.0.x` (branch `main`, remote pushed through `853b616`, local commit `b858335`+)
- **Kernel repo:** `Nokia-Playground/android_kernel_nokia_sdm660` (`lineage-20`, display fix commit `e3ddf484`)
- **Device:** Nokia 6.1 (`PL2` / `PL2_sprout`, SDM630, A/B active slot `_a`, Kernel 4.4, panel `r69338_1080p_video`)
- **Prebuilt boot image:** `prebuilt/boot.img` (Kernel 4.4 `e3ddf484`, header `os=13.0.0, patch=2024-01`, patched recovery ramdisk: `ro.adb.secure=0`, `ro.debuggable=1`, `/adb_keys`, `androidboot.selinux=permissive`)
- **Partitions (active slot `_a`):**
  - `system_a`: `/dev/block/mmcblk0p81` (system-as-root, NothingOS 2.0.2 GSI)
  - `vendor_a`: `/dev/block/mmcblk0p83` (PE13 PL2 vendor)
  - `logdump`: `/dev/block/mmcblk0p79` (64 MB ext4, formatted Kernel 4.4-compatible)

---

## Completed & Verified Fixes
1. **Recovery display & passwordless root ADB (`e3ddf484`, pushed in `853b616`):**
   - `drivers/video/fbdev/msm/mdss_fb.c`: `mdss_fb_var_to_panelinfo()` reverses `pinfo->prg_fet` so `v_front_porch` is not wiped to `0` on `FBIOPUT_VSCREENINFO`.
2. **Persistent `logdump` boot logger (`99-pl2-log.rc` + `pl2_kmsg.sh`, pushed in `853b616`):**
   - Reformatted `/dev/block/mmcblk0p79` with `mke2fs -t ext4 -O ^metadata_csum,^64bit -L logdump -F /dev/block/mmcblk0p79` (earlier `6.18` mainline left `RO_COMPAT` flag `0x10000`, which Kernel 4.4 rejects RDWR).
   - Installed `/system/etc/init/99-pl2-log.rc` (`0644`) and `/system/bin/pl2_kmsg.sh` (`0755`), label `u:object_r:system_file:s0`.
3. **Keymaster-3-0 crash-loop fixed (`ro.build.version.security_patch=2024-01-05`, local commit `b858335`):**
   - `prebuilt/boot.img` header bytes `44..47` declare `os=13.0.0, patch=2024-01`. ABL passes this to QTEE before Linux starts.
   - Original `2023-07-01` (and test `2021-04-01`) caused `keymaster-3-0` to abort with `resp->status: -38` (`KM_ERROR_INVALID_ARGUMENT`), deadlocking `keystore2` → `vold` → `post-fs-data` → `zygote`/`system_server`/`adbd`.
   - Setting `ro.build.version.security_patch=2024-01-05` fixed it: `init.svc.keymaster-3-0=running`, `init.svc.adbd=running`, `post-fs-data` completes, `zygote` starts.
4. **Zygote64 `MediaProfiles` crash fixed on `vendor_a`:**
   - Live logcat caught `F MediaProfiles: MediaProfiles.cpp:1271 CHECK((fp = fopen(xml, "r"))) failed.`
   - Setting `media.settings.xml=/vendor/etc/media_profiles_V1_0.xml` in `system/build.prop` was overridden at boot to `/vendor/etc/media_profiles_vendor.xml` (likely by GSI `rw-system.sh`/init).
   - Copied `/vendor/etc/media_profiles_V1_0.xml` → `/vendor/etc/media_profiles_vendor.xml` on `vendor_a` (`0644`, `root:root`, `u:object_r:vendor_configs_file:s0`). **Verified: device boots to `sys.boot_completed=1`.**
5. **UI/Setup freeze (`NtRefreshRateController` NPE in `WindowManager`) fixed:**
   - Missing `/vendor/etc/display_refresh_rate_config.json` left `NtRefreshRateController.mAppRefreshRateInfo` null, causing unhandled `NullPointerException` in `voteNtPreferredModeId()` during `DisplayContent.lambda$new$8` / `performSurfacePlacement`.
   - Every new window (including `SIMMissingActivity` and the ANR dialog) got stuck in `mDrawState=COMMIT_DRAW_PENDING` / `inputConfig=NOT_VISIBLE` with `FocusedWindows: <none>`.
   - Added `/vendor/etc/display_refresh_rate_config.json` (`0644`, `root:root`, `u:object_r:vendor_configs_file:s0`) with 60 Hz schema (`configs` → `package`, `rate`, `disableSv`). Mirrored in `patches/vendor/etc/display_refresh_rate_config.json`.
   - **Verified after `ctl.restart zygote`:** 0 `NtRefreshRateController` NPEs, 0 ANRs, `FocusedWindows` = `result='OK'`, Setup Wizard advances normally.
6. **`com.android.nfc` persistent crash-loop stopped:**
   - PL2 uses Samsung NFC (`ro.boot.nfc=sec`), while NothingOS `NfcNci.apk` crashed 1,434× on `NoClassDefFoundError: Lcom/android/nfc/NfcService$NxpNfcAdapterService;` (even after `pm disable`, because `android:persistent="true"`).
   - Moved `/system/app/NfcNci` → `/system/NfcNci.bak` on `system_a` (takes full effect on next reboot). Mirrored in `patches/system/delete.txt`.
7. **Old `/data` mismatch (`android.process.acore` crash-loop):**
   - Fixed by wiping userdata from recovery (0 crashes since).

### Known Remaining Items
- **`GmsCore` Chimera `No usable modules` (OPEN — not yet fixed):**
  - Even after wiping `/data/user_de/0/com.google.android.gms/app_chimera/*` and rebooting cleanly, `GmsCore` (`/system/product/priv-app/GmsCore/GmsCore.apk`, v23.10.15) rejects its module set (`InvalidConfigException: No usable modules`), never creates `current_config.fb`, and causes `GoogleServicesActivity` to return `RESULT_CANCELED` in a loop.
  - Definitive Setup Wizard bypass in repo: removed `system/system_ext/priv-app/SetupWizard` and `system/system_ext/priv-app/NothingSetupWizardOverlay` in `patches/system/delete.txt` (because `/system/product/etc/build.prop` sets `ro.setupwizard.mode=OPTIONAL`, overriding `/system/build.prop`). Live device also bypassed via `device_provisioned=1`, `user_setup_complete=1`, and `pm disable-user`.
- `com.android.phone` occasionally throws `SecurityException: getImsFeatureState: Neither user 1001 nor current process has android.permission.READ_PHONE_STATE` (via `org.codeaurora.ims` / `ScbmHandler`). Only happened 1–2× per boot (down from 36×).

---

## Agent Playbook: Debugging Short-Window ADB + Fast Recovery Loop

### 1. Capture live logs when ADB only stays up for 5–30 seconds
Run a single blocking command immediately (do not probe first with `adb devices`):
```powershell
$dir = "<scratch>\live"
New-Item -ItemType Directory -Force -Path $dir | Out-Null
adb wait-for-device
adb shell "getprop | grep -iE 'media\.settings|security_patch|init\.svc\.(zygote|system_server|surfaceflinger|bootanim|keymaster|adbd)|sys\.boot_completed'" | Out-File "$dir\props.txt" -Encoding utf8
adb shell "logcat -b all -v threadtime" > "$dir\logcat_live.txt"
```
- `logcat -b all -v threadtime` keeps streaming until the device reboots/drops ADB.
- Always check `props.txt` first (`init.svc.*`, `media.settings.xml`, `ro.build.version.security_patch`, `persist.sys.boot.reason.history`) to see how far boot got.
- Search `logcat_live.txt` for: `FATAL|Abort message|Runtime aborting|Fatal signal|CHECK\(|MediaProfiles|Cmdline:|zycold|Exception`.

### 2. Fallback: pull persistent logs from `logdump` in recovery
If ADB never comes up (or cuts out before the crash):
```sh
adb shell "mkdir -p /tmp/ld && mount -o ro /dev/block/mmcblk0p79 /tmp/ld && ls -lh /tmp/ld"
adb pull /tmp/ld/kmsg_44.log .
adb pull /tmp/ld/logcat_44.log .
adb shell "umount /tmp/ld"
```
Note: `99-pl2-log.rc` appends across boots until `logcat_44.log` rotates at 4 MB (`logcat_44.log.1`). Last resort if `logdump` fails: `adb pull /sys/fs/pstore/console-ramoops .`.

### 3. Patch props/files directly from recovery (10 seconds, no CI rebuild)
1. Mount target partition `rw`:
   - `system_a`: `mkdir -p /tmp/sa && mount -o rw /dev/block/mmcblk0p81 /tmp/sa`
   - `vendor_a`: `mkdir -p /tmp/va && mount -o rw /dev/block/mmcblk0p83 /tmp/va`
2. Always back up before editing (`cp -a file file.bak`), edit/copy cleanly, and preserve mode/owner/SELinux label:
   - System files/props: `0644`, `root:root`, `u:object_r:system_file:s0` (scripts: `0755`)
   - Vendor XML/configs: `0644`, `root:root`, `u:object_r:vendor_configs_file:s0`
3. Always verify with `grep`/`ls -laZ`, then `sync && umount /tmp/sa` (or `/tmp/va`) before asking the user to reboot.
4. Watch out for runtime prop overrides (e.g. `media.settings.xml` overridden by GSI `rw-system.sh`): always verify effective value in `props.txt` from a live boot, not just inside `build.prop`.

### 4. Keep the repo in sync simultaneously
- Every change made in recovery should be mirrored in the port repo (`device/pl2/system.prop`, `device/pl2/vendor.prop`, `device/pl2/init/`, or build patches) and committed locally (`git add <exact files> && git commit -m "PL2: ..."`).
- Never stage `android_kernel_nokia_sdm660/` or unrelated dirty files.
- Push to `origin/main` once verified (note: `prebuilt/boot.img` is ~40 MB so pushes take ~30s).
- Useful header check for any new `boot.img`:
  ```sh
  python -c "import struct; d=open('prebuilt/boot.img','rb').read(64); v=struct.unpack_from('<I',d,44)[0]; os=v>>11; p=v&0x7ff; print(f'os={os>>14}.{(os>>7)&0x7f}.{os&0x7f} patch={2000+(p>>4):04d}-{p&0xf:02d}')"
  ```
  `ro.build.version.security_patch` in `system/build.prop` **must** match this `patch=YYYY-MM` or QTEE `keymaster-3-0` will abort with `-38`.
