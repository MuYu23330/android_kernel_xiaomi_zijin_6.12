# Xiaomi Civi 1S (zijin) · Linux 6.12 bring-up

**English** · [简体中文](README.zh-CN.md)

**Unofficial · Experimental · Source for review, not a daily driver**

Android 16 boots on a Xiaomi Civi 1S (SM7325 / Yupik) running this experimental
6.12 kernel. I can use the launcher over USB mirroring, but **the phone's own
K9E display stays black**. I would appreciate a second pair of eyes on the
[DSI handoff and panel initialization](zijin/DISPLAY.md).

I tested this independent, AI-assisted port on my own phone. It is based on
Android Common Kernel `android16-6.12`. The Miku UI / Diva-Room 5.4 kernel
and device configuration were [references](zijin/SOURCES.md). This project
is not a direct fork of either repository or an official Miku UI or Xiaomi release.

## What was observed on v463

| Area | Result on the test phone |
| --- | --- |
| Android | Miku UI Blooming_A2, Android 16; boot completed and the launcher was accessible via USB. |
| USB and debugging | Root ADB, logs and mirroring worked during testing. Long-term reliability and unattended recovery are unverified. |
| Display and input | The physical panel stayed black. Remote input worked; physical touch and keys have not passed end-to-end testing. |
| Wi-Fi and cellular | No `wlan0` observed. Settings reported an unknown baseband. Neither is ready for use. |
| Other hardware | Audio, vibration and camera are not validated. |
| Security | SukiSU Nova reported Working; SELinux was **permissive**. Do not use this build with sensitive data. |

These results refer to the **original test build**, `6.12.52-4k-v463-timing-r1+ #28`.
The [review snapshot](zijin/SOURCES.md) builds successfully but has not itself
been boot-tested. No boot image, firmware, partition dump or ROM is distributed
here. The compiled kernel `Image` is not a flashable Android boot image.

## USB mirror captures

<p>
  <img src="zijin/screenshots/launcher.png" width="29%" alt="Launcher over USB, not a photo of the panel">
  <img src="zijin/screenshots/sukisu.png" width="30%" alt="SukiSU Nova showing Working, the v463 kernel and original revision 64d77797">
  <img src="zijin/screenshots/android.png" width="28%" alt="Android 16 and Miku UI version screen showing v463 build 28 and unknown baseband">
</p>

The device clock was not synchronized. The displayed dates are not a test
timeline. “OFFICIAL” describes the installed ROM, **not** this kernel.
The screenshots show Android rendering in a USB window, not light from the panel.

## How to help

The most useful starting point is [the K9E investigation](zijin/DISPLAY.md).
On a working 5.4 boot, does the driver preserve the bootloader's panel state
or fully reset and initialize the panel? Which code path or timing value
would distinguish a handoff problem from a DSI host timing mismatch?
A pointer to the relevant code or a brief review would help. No flashing is
needed. Please redact identifiers and do not
post private partition data, credentials or full device dumps.

See [build notes](zijin/BUILD.md) and [sources, changes and licensing](zijin/SOURCES.md).
Thanks to Linux and Android Common Kernel contributors, Miku UI and Diva-Room
maintainers, and the SukiSU, KernelSU and device driver developers.
