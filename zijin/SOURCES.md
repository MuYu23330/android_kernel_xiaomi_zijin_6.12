# Source provenance and licensing

[简体中文](SOURCES.zh-CN.md) · [Build](BUILD.md) · [Debug](DEBUG.md)

## What this is based on

- **Linux / Android Common Kernel** — the recorded starting point is
  [android16-6.12, 105b5745](https://android.googlesource.com/kernel/common/+/105b5745f1d771060aa9fb7f75821f69bb2298fd/),
  Linux 6.12.52. The original local Git history starts later, with an already
  modified v337 import. The ACK Makefile, original README, license tree and
  many other objects match that revision, but this is not a continuous upstream
  Git history. The [ACK contribution notes](ACK-README.md) are preserved.
- **[Miku UI](https://github.com/Miku-UI/) / [Diva-Room](https://github.com/Diva-Room/)** — this project began as a customization of the
  [5.4.292 modina kernel](https://github.com/Diva-Room/Miku_kernel_xiaomi_modina/tree/8096b7f67029e88ebab416cbd882416090c475bc)
  for the Civi 1S, initially to replace KernelSU with SukiSU and meet the
  kernel requirements for DroidSpaces. The 6.12 port builds on that device
  support. For example, the [Qualcomm secure buffer driver](../drivers/soc/qcom/secure_buffer.c)
  and its [`QCOM_SECURE_BUFFER` configuration](../drivers/soc/qcom/Kconfig)
  were ported from the 5.4 tree. The driver was adapted for the 6.12 SCM
  interface and a different initialization order. The
  [zijin device configuration](https://github.com/Diva-Room/Miku_device_xiaomi_zijin/tree/9792a5e25e4cd2aabfe0d968521f9728922c7895)
  describes the Android board and dependencies; it is not a complete set of
  kernel drivers. This is not a direct Git fork of either repository.
  Thanks to both teams for the ROM, kernel and device support.
  [Miku UI project wiki](https://github.com/Miku-UI/manifesto/wiki).
- **SukiSU / KernelSU** — the local import records SukiSU builtin `ff3502b1`
  (abbreviated importer reference, not independently mapped to a full upstream
  commit). See [the in-tree code](../KernelSU/), [its license](../KernelSU/LICENSE)
  and [kernel license](../KernelSU/kernel/LICENSE). The hash shown by the
  manager in the screenshot identifies the *phone kernel checkout*, not the
  upstream SukiSU revision.
- Thanks also to the Qualcomm, Linux, Xiaomi and Synaptics contributors whose
  work appears in the driver sources. Original attribution and file-level
  notices remain in place. The [K70 6.18 port](https://github.com/Yawn719/k70-kernel-6.18)
  provided additional reading, not a hardware-equivalent baseline.

## Publication history

The original v463 snapshot on `old` was prepared from local revision
`64d77797f2d1ab91b81ec43ecd7c130889ab6a5f` without private development history.
The current screenshots show v482 built from public source commit
`7c554b3f5eef31559581b2ba8dc8d916b94915d6`. Subsequent documentation and
screenshot updates do not change that build.

- Omitted 224 old source copies and a disused diagnostic font. Shortened
  a local path in an overlay comment. Supplied the effective kernel config,
  editable display overlay, checks and USB screenshots.
- Restored 13 unrelated driver files to the ACK revision above after
  identifying accidental substitutions in model numbers and identifiers.
  The affected areas were Radeon, VersaClock, Exar GPIO, Wistron keyboard,
  DVB/USB video, PCI V3 and an unrelated LCD driver. These are publication
  cleanups, **not fixes for the K9E panel**.
- The project includes experimental diagnostics, device-specific workarounds
  and AI-assisted changes. The snapshot is intended for source review.
  Please report missing attribution with a file path and upstream reference.

The v482 kernel continues that public snapshot. Its [full config](v482.config),
[display overlay](zj_disp_overlay.dts), [collector](collect.py) and
[offline tests](test_collect.py) are tracked. The kernel source does not
include the installed Android system, vendor firmware, the SukiSU manager,
proprietary camera libraries or a copy of the test phone's data. The
[Blooming_A2 distribution](https://sourceforge.net/projects/divarelease/files/zijin_Blooming_A2/)
is a separate project. Building `Image` does not recreate its boot ramdisk.

For WLAN, the [ath11k driver](../drivers/net/wireless/ath/ath11k/) and
[QRTR namespace](../net/qrtr/ns.c) are in this tree. The
[MiCode](https://github.com/MiCode/vendor_qcom_opensource_wlan/tree/popsicle-w-oss)
and [OnePlus](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8975/tree/oneplus/sm8975_c_17.0_oneplus_16/vendor/qcom/opensource/wlan)
trees are reference material, not build dependencies or a claim of board compatibility.

## Licensing

See the original [COPYING](../COPYING), [LICENSES](../LICENSES/) and individual
SPDX identifiers and copyright notices. The Linux kernel is GPL-2.0-only with
the Linux syscall exception as described in COPYING. Do not apply a blanket
relicense to independently licensed files. Screenshots document the test
environment; they do not grant rights to third-party artwork, UI or branding.
