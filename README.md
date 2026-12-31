# Xiaomi Civi 1S (zijin) · Linux 6.12 bring-up

**English** · [简体中文](README.zh-CN.md)

An experimental port of Android Common Kernel `android16-6.12` to the Xiaomi
Civi 1S (`zijin`, Snapdragon 778G+, SM7325 / Yupik) running Miku UI. It builds
on the device support from Miku UI and Diva-Room's Linux 5.4 work.

**v463 boots Android 16. The launcher is usable over USB with scrcpy.**
The physical screen stays black, touch and button presses produce no visible
response in the mirror, and Wi-Fi is unavailable.

[Build instructions](zijin/BUILD.md) · [Tested kernel config](zijin/v463.config) · [Sources and licensing](zijin/SOURCES.md)

Tested toolchain: Android Clang `r547379` (build `13174946`, Clang/LLD 20.0.0)
on Linux x86-64, targeting ARM64. The build guide pins the AOSP revision and includes checksums.

> **Unofficial and experimental. Not for daily use.** This repository contains
> source code, not a flashable release. SELinux was permissive during testing.
> Do not use this build with sensitive data.

## What was observed on v463

| Area | Result on the test phone |
| --- | --- |
| Android and mirroring | Miku UI Blooming_A2 (Android 16) finished booting. I could control the launcher from a PC using scrcpy. |
| USB and ADB | A root shell was available. All 55 ADB checks during a short test reached the same boot. Long-term stability is unverified. |
| Reboot and recovery | `adb reboot bootloader` reached fastboot from v462 before the upgrade. The phone owner also confirmed one successful test **from v463**. Repeatability, power-off and unattended recovery remain unverified. |
| Logs | I could read Android's `logcat -b system` and the custom `zijin_klog` mirror. Standard `dmesg` and `/dev/kmsg` are not reliable sources of boot logs here. |
| Physical display | The K9E panel stayed black even after Android finished booting and reported that it was awake. |
| Touchscreen | Touching the phone's screen produced no visible response in the mirrored UI. I haven't confirmed whether the kernel received touch events. |
| Hardware buttons | Pressing buttons on the phone also produced no visible response in the mirror. Kernel input events have not been checked for each button. |
| Wi-Fi | No `wlan0` interface appeared. Wi-Fi was unavailable. |
| Modem and cellular | Settings reported an unknown baseband. Calls and mobile data have not been verified. |
| Audio, vibration and camera | Device testing is incomplete. |
| SukiSU | SukiSU Nova manager `v3.0.0-r1` (`35100`) reported `Working`. |
| DroidSpaces | The app reported **“Kernel not supported”** on v463. PID and IPC namespaces are missing from this build. |

The phone ran `6.12.52-4k-v463-timing-r1+ #28`. This cleaned-up source snapshot
builds successfully but has not itself been boot-tested. The resulting `Image`
is not a flashable Android boot image.

### What the logs cover

Earlier builds returned no data from `dmesg` or `/dev/kmsg`. I haven't
confirmed that either works on v463. In [printk.c](kernel/printk/printk.c),
`vprintk_store()` skips the standard ring buffer by default. Even with
`zijin_late_ring` enabled, it only writes to that ring in `SYSTEM_RUNNING`.

For kernel diagnostics I used `/sys/kernel/debug/zijin_klog`, a read-only
[RAM log mirror](kernel/printk/zijin_log.c) that requires `CAP_SYSLOG`.
It keeps the first 8,192 records and a rolling tail of 4,096. Each record
holds at most 255 bytes. One v463 sample had consecutive IDs 1–2939 and
`dropped=0`, yet 11 records were truncated (marked `+`). This is not a
complete boot log, and it does not survive a reboot.

Before ADB was usable, the kernel recorded boot checkpoints, heartbeats and
fault markers in an [80 KiB reserved RAM mailbox](init/zijin_diag.c).
Some records can survive a warm reset, but may be stale. This is separate
from `zijin_klog` and is not persistent storage across power loss.

After returning to the 5.4.292 diagnostic kernel via fastboot, repeated reads
of all 80 KiB matched. The restart record passed its checksum, but the legacy
slot header was invalid. The last boot's cookie was not captured before
reboot, so the record cannot be tied to a specific v463 boot.

The [v445 restart diagnostics](drivers/spmi/zijin-restart.h) are still in v463.
In `/sys/kernel/debug/zijin_reboot`, `v=445` identifies that interface, not
the running kernel. Match `prior` to the previous boot's `cookie` before
interpreting `target` and `verify_rc`. These fields alone cannot confirm
that the phone entered fastboot.

### What's missing for DroidSpaces

The earlier 5.4.292 configuration enabled PID and IPC namespaces. DroidSpaces
integration was deferred on 6.12. Compatibility with prebuilt vendor modules
is one of the checks still needed.
In v463, `CONFIG_PID_NS` is off. Both `CONFIG_SYSVIPC` and `CONFIG_POSIX_MQUEUE`
are off too, so [the dependency for `CONFIG_IPC_NS`](init/Kconfig) is unmet.
These are concrete gaps, not a complete diagnosis of the app's compatibility check.

## Development priorities

The display, physical input and Wi-Fi are the current priorities. The notes
below describe what to check next, not confirmed root causes.

| Area | Next checks |
| --- | --- |
| Display · K9E / DSI | Compare bootloader handoff and panel reset order with the working 5.4 driver. Host transfers complete, but panel reception is unconfirmed. See the [K9E investigation](zijin/DISPLAY.md). |
| Touch · Synaptics S3908P | Trace probe through the legacy SE13 path in the [GENI SPI driver](drivers/spi/spi-geni-qcom.c), which has a `diagnostic_stop` before DMA. Check whether the [touch driver](drivers/input/touchscreen/synaptics_s3908p/) registers and reports events. |
| Power and volume buttons | Compare PMIC PON and [GPIO keys](drivers/input/keyboard/gpio_keys.c) with 5.4. Check IRQs, pin control and kernel input events separately from Android's response. |
| Wi-Fi · WCN6750 | `ath11k` is built in. Check WPSS firmware startup and compare vendor device tree memory regions with the [ath11k AHB driver](drivers/net/wireless/ath/ath11k/ahb.c). |
| Audio | `CONFIG_SND_SOC_QCOM` is off. Identify the [Qualcomm ASoC](sound/soc/qcom/) sound card, codec and audio DSP dependencies for SM7325. |
| Kernel logs | Compare the standard `printk` ring with the mirror and check early boot stability as logging is restored. |
| DroidSpaces | Identify failed runtime checks and test the smallest config change against prebuilt vendor modules. |

Other open areas include the modem, calls, USB reliability, reboot and
power-off, vibration and camera.

## Discussion and contact

**Issues** and **Pull Requests** are welcome in English or Chinese. A short
observation or a reference commit from a similar device is enough to start a
discussion. For patches, note what changed and whether it was tested on hardware.
Redact device identifiers from logs and omit credentials, private partitions
and full dumps.

Email: <3566925816@qq.com>

## USB mirror captures

<p>
  <img src="zijin/screenshots/launcher.png" width="29%" alt="Launcher over USB, not a photo of the panel">
  <img src="zijin/screenshots/sukisu.png" width="30%" alt="SukiSU Nova showing Working, the v463 kernel and original revision 64d77797">
  <img src="zijin/screenshots/android.png" width="28%" alt="Android 16 and Miku UI version screen showing v463 build 28 and unknown baseband">
</p>

From left to right: the launcher, SukiSU Nova and the Android version screen.
These USB captures show Android rendering the interface. **They do not show
that the physical panel lit up.** The phone's clock was not synchronized, so
the dates do not indicate when the tests ran. `OFFICIAL` refers to the
installed ROM, not this experimental kernel.

## Project origins and credits

I started by customizing Miku UI's Linux 5.4.292 kernel to replace the bundled
KernelSU with SukiSU and meet the kernel requirements for DroidSpaces. That
work grew into a Linux 6.12 port. It builds on device support from Miku UI
and Diva-Room and adapts code from the 5.4 tree, including Qualcomm's secure
buffer driver.

This is a personal project developed with AI assistance and tested on my own
phone. It is not affiliated with Miku UI or Xiaomi. This repository is not a
direct Git fork of the Miku UI kernel or device configuration repository.
See [source credits and licensing](zijin/SOURCES.md) and [COPYING](COPYING)
for license terms and file-level notices.

Thanks to Linux and Android Common Kernel contributors, Miku UI and Diva-Room
maintainers, and the SukiSU, KernelSU and device driver developers.
