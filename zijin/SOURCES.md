# Sources and scope of the review snapshot

## What this is based on

- **Linux / Android Common Kernel** — the recorded starting point is
  [android16-6.12, 105b5745](https://android.googlesource.com/kernel/common/+/105b5745f1d771060aa9fb7f75821f69bb2298fd/),
  Linux 6.12.52. The original local Git history starts later, with an already
  modified v337 import. The ACK Makefile, original README, license tree and
  many other objects match that revision, but this is not a continuous upstream
  Git history. The [ACK contribution notes](ACK-README.md) are preserved.
- **Miku UI / Diva-Room** — this project began as a customization of the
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

## What changed for review

The original device build was made from local revision
`64d77797f2d1ab91b81ec43ecd7c130889ab6a5f` (v463, 2027-01-01).
This repository starts with a separate publication snapshot. Its commit IDs
and embedded build metadata will differ from the screenshot. It does not
mirror private development history.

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

## Licensing

See the original [COPYING](../COPYING), [LICENSES](../LICENSES/) and individual
SPDX identifiers and copyright notices. The Linux kernel is GPL-2.0-only with
the Linux syscall exception as described in COPYING. Do not apply a blanket
relicense to independently licensed files. Screenshots document the test
environment; they do not grant rights to third-party artwork, UI or branding.
