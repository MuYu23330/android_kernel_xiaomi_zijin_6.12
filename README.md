# Xiaomi Civi 1S (zijin) · Linux 6.12 bring-up

**English** · [简体中文](README.zh-CN.md)

I'm porting Android Common Kernel `android16-6.12` to the Xiaomi Civi 1S
(`zijin`, Snapdragon 778G+, SM7325 / Yupik) running Miku UI. The goal is to
move this phone from Linux 5.4 to 6.12 while keeping the display, controls,
networking and phone calls usable.

**v463 boots Android 16, and I can control the launcher over USB.**
The phone's screen stays black, touching the screen or pressing buttons
produces no visible response, and Wi-Fi is unavailable. If you've worked on
any of these areas or seen a similar problem on another device, I'd love to
hear from you. Even a pointer to a piece of code worth comparing would help.

[Build instructions](zijin/BUILD.md) · [Tested kernel config](zijin/v463.config) · [Sources and licensing](zijin/SOURCES.md)

> **Unofficial and experimental. Not for daily use.** This repository contains
> source code, not a flashable release. SELinux was permissive during testing.
> Do not use this build with sensitive data.

## What was observed on v463

| Area | Result on the test phone |
| --- | --- |
| Android and mirroring | Miku UI Blooming_A2 (Android 16) finished booting. I could control the launcher from a PC using scrcpy. |
| USB and ADB | A root shell was available. All 55 ADB checks during a short test reached the same boot. Long-term stability is unverified. |
| Reboot and recovery | `adb reboot bootloader` worked **from v462** before installing v463. Bootloader entry and power-off from v463 have not been retested. Unattended recovery is unverified. |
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

### What's missing for DroidSpaces

The earlier 5.4.292 configuration enabled PID and IPC namespaces. DroidSpaces
integration was deferred on 6.12. Compatibility with prebuilt vendor modules
is one of the checks still needed.
In v463, `CONFIG_PID_NS` is off. Both `CONFIG_SYSVIPC` and `CONFIG_POSIX_MQUEUE`
are off too, so [the dependency for `CONFIG_IPC_NS`](init/Kconfig) is unmet.
These are concrete gaps, not a complete diagnosis of the app's compatibility check.

## Where you can help

My priorities are the display, physical input and Wi-Fi. Work on other
subsystems can proceed in parallel, even while the screen is black.
These are starting points for investigation, not confirmed causes.

| Area | Questions worth investigating |
| --- | --- |
| Display · K9E / DSI | The host reports completed transfers, but the panel stays black. Does the working 5.4 driver preserve the bootloader's panel state or perform a full reset? See the [K9E investigation](zijin/DISPLAY.md). |
| Touch · Synaptics S3908P | The legacy SE13 device tree path in the [GENI SPI driver](drivers/spi/spi-geni-qcom.c) has a `diagnostic_stop` before DMA. How can we tell how far probe gets and whether the [touch driver](drivers/input/touchscreen/synaptics_s3908p/) registers and reports events? |
| Power and volume buttons | The 5.4 input paths include PMIC PON and [GPIO keys](drivers/input/keyboard/gpio_keys.c). Which IRQ and pin control checks would distinguish missing kernel events from events Android ignores? |
| Wi-Fi · WCN6750 | `ath11k` is built in, but no Wi-Fi interface appears. How can we verify WPSS firmware startup and compare the vendor device tree's memory regions with what the [ath11k AHB driver](drivers/net/wireless/ath/ath11k/ahb.c) expects? |
| Audio | `CONFIG_SND_SOC_QCOM` is disabled. Is there a working [Qualcomm ASoC](sound/soc/qcom/) reference for the sound card, codecs and audio DSP on SM7325? |
| Kernel logs | How can we restore standard `printk` logging without regressing early boot? A way to compare the ring and mirror for missing records would help. |
| DroidSpaces | Which checks fail on the installed version? A minimal 6.12 config change and a way to check vendor module compatibility would be useful. |

Advice and patches for the modem, calls, USB reliability, reboot and
power-off, vibration and camera are welcome too. You don't need to own
this phone or flash anything to contribute.

Feel free to open an **Issue** in English or Chinese with a file to look at,
a reference commit or a suggestion for which logs I should collect next.
For a **Pull Request**, please focus on one problem and describe the change
and any testing. It's fine to say you haven't tested on hardware. Redact device
identifiers from logs; don't post credentials, private partitions or full dumps.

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
