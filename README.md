# Xiaomi Civi 1S (zijin) · Linux 6.12 bring-up

**Unofficial · Experimental · Source for review, not a daily driver**

Android 16 boots on a Xiaomi Civi 1S (SM7325 / Yupik) running this experimental
6.12 kernel. I can use the launcher over USB mirroring, but **the phone's own
K9E display stays black**. I would appreciate a second pair of eyes on the
[DSI handoff and panel initialization](zijin/DISPLAY.md).

This is an independent, AI-assisted port tested on real hardware by the device
owner. It is not a Miku UI release, an official Xiaomi kernel, or a request
for upstream maintainers to support this configuration.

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
The [review snapshot](zijin/SOURCES.md) is cleaned up for publication and has
not itself been boot-tested. No boot image, firmware, partition dump or ROM
is distributed here. A compiled kernel alone is not a flashable phone image.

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
Which observation on a working 5.4 boot would distinguish a splash handoff
problem from a host timing mismatch? A source pointer or a small review is
useful; no device flashing is requested. Please redact identifiers and do not
post private partition data, credentials or full device dumps.

See [build notes](zijin/BUILD.md) and [sources, changes and licensing](zijin/SOURCES.md).
Thanks to Linux and Android Common Kernel contributors, Miku UI and Diva-Room
maintainers, and the SukiSU, KernelSU and device driver developers.

**中文简述：** 这是小米 Civi 1S 的非官方 6.12 实验移植。实测 Android 能启动，USB
投屏可以操作桌面，实体屏仍然全黑。希望熟悉高通 DSI、K9E 面板或 5.4 显示交接的朋友帮忙看代码。
本仓库不提供刷机包，请勿用于日常设备。
