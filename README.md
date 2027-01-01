# Xiaomi Civi 1S (zijin) · Linux 6.12 bring-up

**English** · [简体中文](README.zh-CN.md)

An experimental Android 16 kernel for the Xiaomi Civi 1S (`zijin`, Snapdragon 778G+ / SM7325). It builds on [Miku UI](https://github.com/Miku-UI/) and [Diva-Room](https://github.com/Diva-Room/)'s 5.4.292 device support, now on Android Common Kernel `android16-6.12`, Linux 6.12.52.

**Android boots. The physical panel stays black and Wi-Fi is unavailable.** On the test phone, [scrcpy](https://github.com/Genymobile/scrcpy) over USB has provided a usable desktop. Mirroring captures Android's composed frames; it does not verify the panel or touchscreen.

[Build & toolchain](zijin/BUILD.md) · [Full v482 config](zijin/v482.config) · [Debugging & logs](zijin/DEBUG.md) · [Sources & licensing](zijin/SOURCES.md)

> Unofficial debug kernel. Not for daily use. The test setup runs [Miku UI Blooming_A2](https://sourceforge.net/projects/divarelease/files/zijin_Blooming_A2/) with root ADB and permissive SELinux. Keep sensitive data off the test device. A kernel alone does not replace the matching system and vendor partitions.

**What does v482 mean?** We restarted the project numbering at `v1` once Linux 6.12 first reached Android userspace. `v482` is the current revision in that series. As of January 2, 2027, the project had been running for exactly two months, with over 800 experimental revisions including the earlier boot work. `6.12.52` is the Linux kernel version and `#47` is the build number.

## What changed in v482

**v482 debug #47** removes an unnecessary delayed QRTR handshake and adds a read-only `zijin_qrtr/wlfw_count`. After one manual WPSS start, the count went from 0 to 1 and stayed at 1 for seven samples. The kernel registered six remote services, including WLAN firmware, despite an empty vendor lookup result. **The Wi-Fi driver is not attached.** On the stock device tree [ath11k](drivers/net/wireless/ath/ath11k/ahb.c) only checks resources. WPSS does not start automatically.

The `boot_a` image matched all 44,474,368 bytes on readback. Windows briefly reported an ADB interface error at 25 s; all 55 checks from 30–300 s reached the same boot. After a normal restart, 240,094 overlapping console bytes matched. With WPSS running, `adb reboot bootloader` reached bootloader fastboot in 12.66 s on one attempt.

## Hardware status

These are observations from one phone across builds. Earlier hands-on tests are marked separately. A running service is not proof that the hardware works.

| Area | Observations and next checks |
| --- | --- |
| System, USB & ADB | Android 16 reaches boot completion. ADB has gone offline and USB has re-enumerated in the past. Short tests do not establish long-term stability. `adb reboot bootloader` has worked; unattended recovery and power-off are not guaranteed. |
| Display | Brief artifacts have appeared after the logo, followed by black. Compare panel handoff, reset and first-frame timing with 5.4. [Historical K9E measurements](zijin/DISPLAY.md) |
| Hardware buttons | The power, volume up and volume down buttons all worked in hands-on testing on v482. |
| Touchscreen | Synaptics S3908P remains unavailable. SE13 initialization returned `-95` on v482. |
| Wi-Fi | No `wlan0` on WCN6750. Check QMI discovery, MSI interrupts and CE data paths before enabling normal probe. |
| Battery & clock | Capacity reads failed; the displayed percentage is unreliable. RTC registration returned `-13` on v482. Clock drift is not fully explained. |
| Audio, vibration & Bluetooth | `CONFIG_SND_SOC_QCOM` is enabled but no sound card was detected. Vibration is unavailable. Bluetooth HCI initialization failures were observed. |
| Camera & fingerprint | The camera provider repeatedly crashes at `CSLQueryCameraPlatform+100`. Temporarily stopping it is not a fix. Fingerprint recognition is unverified. |
| Cellular | An earlier Settings screen showed an unknown baseband. Calls and mobile data are unverified. |
| SukiSU & DroidSpaces | SukiSU Nova `v3.0.0-r1` (`35100-6`) reports **Working** on v482. DroidSpaces is unsupported: `PID_NS`, `SYSVIPC` and `POSIX_MQUEUE` are off, leaving IPC namespace dependencies unmet. Vendor module compatibility still needs testing. |

## Debugging and feedback

Android Clang `r547379` (build `13174946`, LLVM 20) produces an ARM64 `Image`, not a flashable `boot.img`. The [build guide](zijin/BUILD.md) includes toolchain checksums, the full configuration and known warnings.

Diagnostics include `dmesg`, `logcat`, the `zijin_klog` boot mirror, USB and display traces, dynamic debug, tracepoints, DWARF5 and ramoops comparisons across normal restarts. Buffers can wrap or truncate. Start with the [bilingual debug guide](zijin/DEBUG.md). The [collector](zijin/collect.py) is read-only and does not upload data. **Never publish `PRIVATE/`. Review summaries before sharing.**

Use [Issues](https://github.com/MuYu23330/android_kernel_xiaomi_zijin_6.12/issues) for reproducible problems or [Discussions](https://github.com/MuYu23330/android_kernel_xiaomi_zijin_6.12/discussions) for observations and relevant commits. For [pull requests](https://github.com/MuYu23330/android_kernel_xiaomi_zijin_6.12/pulls), note what you tested. English and Chinese are both welcome. Contact: <3566925816@qq.com>.

## USB mirror · v482 debug #47

<p>
  <img src="zijin/screenshots/launcher.png" width="29%" alt="Launcher over USB">
  <img src="zijin/screenshots/sukisu.png" width="29%" alt="SukiSU Nova reporting Working on v482, commit 7c554b3f">
  <img src="zijin/screenshots/android.png" width="28%" alt="Android 16 system information">
</p>

Left to right: launcher, SukiSU Nova and Android version, captured over USB on v482. The manager shows [7c554b3f](https://github.com/MuYu23330/android_kernel_xiaomi_zijin_6.12/commit/7c554b3f5eef31559581b2ba8dc8d916b94915d6); Settings shows `6.12.52-4k-v482-debug-r1+ #47`. These are not photos of the panel. The phone clock was unsynchronized. `OFFICIAL` refers to the ROM, not this kernel.

## Background

The project began with replacing KernelSU and preparing DroidSpaces support on 5.4 before moving to 6.12. This is a personal, AI-assisted project tested on my own phone. It is not affiliated with Xiaomi or Miku UI and is not a direct Git fork of the upstream repositories. Thanks to the Linux, ACK, Miku UI, Diva-Room, SukiSU, KernelSU and driver contributors.

Once the main hardware paths on 6.12 are stable, possible next steps include Linux 6.18, Android 17, continued SukiSU integration and DroidSpaces support. There is no release commitment or timetable.
