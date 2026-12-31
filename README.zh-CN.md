# 小米 Civi 1S（zijin）· Linux 6.12 内核移植

[English](README.md) · **简体中文**

我正在把 Android Common Kernel `android16-6.12` 移植到运行 Miku UI 的小米 Civi 1S
（`zijin`，骁龙 778G+，SM7325 / Yupik）。目标是让这台原本使用 5.4 内核的手机
在 6.12 上也能正常显示、操作、联网和通话。

**v463 已能启动 Android 16，通过 USB 投屏可以操作桌面。**
但手机本身仍然黑屏，触摸和按键没有可见响应，Wi-Fi 也不可用。
如果你熟悉其中任何一项，或者在相近机型上遇到过类似问题，欢迎分享经验。
即使只指出一处值得对照的代码，也能帮我缩小排查范围。

[编译说明（英文）](zijin/BUILD.md) · [实测内核配置](zijin/v463.config) · [源码来源与许可（英文）](zijin/SOURCES.md)

> **非官方实验项目，不适合日用。** 本仓库提供源码，不提供刷机包。
> 实测时 SELinux 处于宽容模式（Permissive），请勿用此版本处理敏感数据。

## v463 实机测试结果

| 项目 | 测试结果 |
| --- | --- |
| Android 与投屏 | Miku UI Blooming_A2（Android 16）启动完成。通过 scrcpy，可以从电脑端操作桌面。 |
| USB 与 ADB | 可使用 root shell。短测期间 55 次 ADB 检查均成功，手机没有重启。长期稳定性尚未验证。 |
| 重启与恢复 | 刷入 v463 前，**从 v462** 执行 `adb reboot bootloader` 成功进入 fastboot。尚未在 v463 上复测进入 bootloader 和关机，也未验证无人值守故障恢复。 |
| 日志 | 已读到 Android 的 `logcat -b system` 和自定义内核日志镜像 `zijin_klog`。目前不能依赖标准 `dmesg` 或 `/dev/kmsg` 获取启动日志。 |
| 实体显示 | Android 启动完成并处于唤醒状态时，K9E 屏幕仍然全黑。 |
| 触摸屏 | 直接触摸手机屏幕，电脑上的投屏画面没有可见响应。尚未确认内核是否收到了触摸事件。 |
| 实体按键 | 按下手机上的按键，投屏画面同样没有可见响应。尚未逐键确认内核是否上报输入事件。 |
| Wi-Fi | 未发现 `wlan0`，无法使用 Wi-Fi。 |
| 基带与移动网络 | 设置里基带版本显示为“未知”。通话和移动数据尚未验证。 |
| 音频、振动与相机 | 尚未完成实机验证。 |
| SukiSU | SukiSU Nova 管理器 `v3.0.0-r1`（`35100`）显示 `Working`。 |
| DroidSpaces | 应用在 v463 上明确提示**“内核不支持”**。当前构建缺少 PID 和 IPC 命名空间。 |

实测内核为 `6.12.52-4k-v463-timing-r1+ #28`。本仓库是整理后的源码快照，
已通过编译，但未单独刷机测试。编译得到的 `Image` 不是可直接刷入的 Android 启动镜像。

### 目前能读到哪些日志

早期版本中，`dmesg` 和 `/dev/kmsg` 都曾返回空内容，尚未确认它们在 v463 上恢复正常。
在 [printk.c](kernel/printk/printk.c) 中，`vprintk_store()` 默认跳过标准环形缓冲区。
即使启用 `zijin_late_ring`，也只有在 `SYSTEM_RUNNING` 状态下才会写入该缓冲区。

这次排查内核用的是 `/sys/kernel/debug/zijin_klog`。这是需要 `CAP_SYSLOG` 权限的
[只读内存日志镜像](kernel/printk/zijin_log.c)，保留最早的 8192 条记录，
之后滚动保留最近 4096 条，每条最多 255 字节。v463 的一次采样中，序号 1–2939 连续，
`dropped=0`，但仍有 11 条被截断（标记为 `+`）。它不是完整的启动日志，重启后也不会保留。

### DroidSpaces 还缺什么

早先的 5.4.292 配置启用了 PID 和 IPC 命名空间。移植到 6.12 时暂缓了 DroidSpaces 集成，
后续还需核对预编译厂商模块的兼容性。v463 未启用 `CONFIG_PID_NS`，
也未启用 `CONFIG_SYSVIPC` 和 `CONFIG_POSIX_MQUEUE`，因此不满足
[`CONFIG_IPC_NS` 的依赖条件](init/Kconfig)。这些是已确认的配置缺口，应用的兼容性检查
具体卡在哪几项，还需要逐项核对。

## 可以从哪里帮忙

我会优先排查显示、实体输入和 Wi-Fi。其他方向可以并行开展，不用等屏幕点亮。
下面是一些值得核对的线索，具体原因还需要实机验证。

| 方向 | 值得先看的问题 |
| --- | --- |
| 显示 · K9E / DSI | 主机报告传输完成，但面板仍黑屏。正常亮屏的 5.4 驱动是沿用引导程序留下的面板状态，还是完整复位？见 [K9E 排查记录（英文）](zijin/DISPLAY.md)。 |
| 触摸 · Synaptics S3908P | [GENI SPI 驱动](drivers/spi/spi-geni-qcom.c)的 SE13 旧版设备树路径在 DMA 前设有 `diagnostic_stop`。如何核实实际走到哪一步，以及[触摸驱动](drivers/input/touchscreen/synaptics_s3908p/)能否完成探测并上报事件？ |
| 电源键与音量键 | 5.4 上的输入路径涉及 PMIC PON 和 [GPIO 按键](drivers/input/keyboard/gpio_keys.c)。如何检查中断和引脚配置，并区分内核没上报事件与 Android 没有响应？ |
| Wi-Fi · WCN6750 | 已编入 `ath11k`，但没有网卡。如何核对 WPSS 固件启动情况，以及厂商设备树提供的内存区域与 [ath11k AHB 驱动](drivers/net/wireless/ath/ath11k/ahb.c)的要求是否一致？ |
| 音频 | 当前配置未启用 `CONFIG_SND_SOC_QCOM`。有没有适合 SM7325 的[高通 ASoC](sound/soc/qcom/)声卡、编解码器和音频 DSP 适配实例可供对照？ |
| 内核日志 | 如何在不影响早期启动的前提下恢复标准 `printk` 日志？也欢迎提供比对环形缓冲区和日志镜像、查找缺失记录的方法。 |
| DroidSpaces | 已安装版本的哪些检查没有通过？欢迎提供适用于 6.12 的最小配置改动，以及核对厂商模块兼容性的方法。 |

也欢迎提供基带、通话、USB 稳定性、重启与关机、振动和相机方面的建议或补丁。
不需要拥有同款手机，也不用专门刷机。

可以用中文或英文开 **Issue**，附上相关文件、参考提交，或告诉我下一步该采集哪段日志。
如果已有改动，欢迎提交 **Pull Request**，尽量一次聚焦一个问题，说明改了什么、测过什么。
没有真机也可以注明“未实测”。分享日志前请隐去设备标识，不要上传凭据、私有分区或完整设备转储。

## USB 投屏截图

<p>
  <img src="zijin/screenshots/launcher.png" width="29%" alt="通过 USB 投屏看到的 Android 桌面，并非手机实体屏照片">
  <img src="zijin/screenshots/sukisu.png" width="30%" alt="SukiSU Nova 显示 Working、v463 内核和原始提交号 64d77797">
  <img src="zijin/screenshots/android.png" width="28%" alt="Android 16 与 Miku UI 版本页，显示 v463 第 28 次构建，基带版本未知">
</p>

从左到右依次是桌面、SukiSU Nova 和系统版本页。这些图截自电脑上的 USB 投屏窗口，
说明 Android 能渲染界面，**不代表实体屏已经点亮**。
截图时手机时钟未同步，请勿用画面中的日期判断测试时间。
版本页上的 `OFFICIAL` 指已安装的 ROM，不是这份实验内核。

## 项目起源与致谢

最初，我定制 Miku UI 的 Linux 5.4.292 内核，是为了把原有的 KernelSU 换成 SukiSU，
并满足 DroidSpaces 的内核运行要求。后来，项目逐步转向 Linux 6.12 移植。
移植沿用了 Miku UI 和 Diva-Room 团队的设备适配成果，也从 5.4 移植了高通安全缓冲区驱动等代码。

这是我在 AI 辅助下开发、在自己手机上测试的个人项目，与 Miku UI 团队或小米没有隶属关系。
本仓库不是 Miku UI 内核仓库或设备配置仓库的直接 Git fork。
各文件的许可和版权声明见[源码来源说明（英文）](zijin/SOURCES.md)及 [COPYING](COPYING)。

感谢 Linux 和 Android Common Kernel 的贡献者、Miku UI 和 Diva-Room 的维护者，
以及 SukiSU、KernelSU 和各设备驱动的开发者。
