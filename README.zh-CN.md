# 小米 Civi 1S（zijin）· Linux 6.12 移植

[English](README.md) · **简体中文**

这是为小米 Civi 1S（`zijin`，骁龙 778G+ / SM7325）移植的实验性 Android 16 内核。项目从 [Miku UI](https://github.com/Miku-UI/) 和 [Diva-Room](https://github.com/Diva-Room/) 的 5.4.292 设备支持起步，当前基于 Android Common Kernel `android16-6.12`，Linux 6.12.52。

**Android 能启动，实体屏仍黑，Wi-Fi 尚不能联网。** 在这台测试机上，可以通过 USB 用 [scrcpy](https://github.com/Genymobile/scrcpy) 查看和操作桌面。投屏走的是 Android 合成画面，不能证明面板或触摸正常。

[构建与工具链](zijin/BUILD.md) · [v482 完整配置](zijin/v482.config) · [调试与日志](zijin/DEBUG.md) · [源码来源与许可](zijin/SOURCES.zh-CN.md)

> 非官方调试内核，不适合日用。测试环境是 [Miku UI Blooming_A2](https://sourceforge.net/projects/divarelease/files/zijin_Blooming_A2/)，使用 root ADB，SELinux 为 Permissive。不要在有敏感数据的主力机上测试。仅有内核不能替代配套系统和厂商分区。

**v482 是怎么编号的？** Linux 6.12 首次成功进入 Android 用户态后，项目从 `v1` 重新编号，当前为 `v482`。截至 2027 年 1 月 2 日，项目历时整整两个月，算上进入用户态之前的早期版本，累计已有 800 多个实验版本。`6.12.52` 是 Linux 内核版本，`#47` 是这次编译的构建号。

## v482 的变化

**v482 debug #47** 去掉了不必要的 QRTR 延迟握手，新增只读的 `zijin_qrtr/wlfw_count`。手动启动一次 WPSS 后，计数从 0 变为 1，连续 7 次采样均为 1。虽然厂商查询工具没有输出，内核已登记 6 个远端服务，包括 WLAN 固件服务。**驱动尚未接管网卡**：原厂设备树上的 [ath11k](drivers/net/wireless/ath/ath11k/ahb.c) 只检查资源，WPSS 默认不自动启动。

`boot_a` 回读的 44,474,368 字节与镜像完全一致。第 25 秒 Windows 短暂报告 ADB 接口异常，第 30–300 秒连续 55 次检查均为同一次启动。正常重启后，控制台日志有 240,094 字节重叠，零差异。WPSS 运行时测试了一次 `adb reboot bootloader`，12.66 秒后电脑识别到 bootloader fastboot。

## 实机状态

以下是同一台手机上的阶段性结果，旧版本的人工测试单独标注。服务在运行不等于硬件可用。

| 项目 | 观察结果与下一步 |
| --- | --- |
| 系统、USB 与 ADB | Android 16 可完成启动。曾出现 ADB 离线、USB 重新枚举；短时通过不代表长期稳定。`adb reboot bootloader` 有成功记录，不保证能无人值守恢复或正常关机。 |
| 显示 | Logo 后曾出现花线，随后黑屏。需对照 5.4 的面板接管、复位和首帧时序。[K9E 历史对照](zijin/DISPLAY.md) |
| 实体按键 | v482 实机测试：电源键、音量加和音量减均正常。 |
| 触摸屏 | Synaptics S3908P 未恢复，v482 的 SE13 初始化返回 `-95`。 |
| Wi-Fi | WCN6750 没有 `wlan0`。下一步核对 QMI 服务、MSI 中断和 CE 数据通道，再决定何时开放正常探测。 |
| 电量与时钟 | 电量读取失败，界面数字不可信。v482 的 RTC 注册返回 `-13`，未确认系统时间偏差的全部原因。 |
| 音频、振动与蓝牙 | 已开启 `CONFIG_SND_SOC_QCOM`，但没检测到声卡。振动未恢复，蓝牙出现 HCI 初始化失败。 |
| 相机与指纹 | 相机服务在 `CSLQueryCameraPlatform+100` 反复崩溃，临时停止服务不等于修复。指纹识别未验证。 |
| 蜂窝网络 | 早期系统页显示基带未知；通话及移动数据未验证。 |
| SukiSU 与 DroidSpaces | v482 上的 SukiSU Nova `v3.0.0-r1`（`35100-6`）显示 **Working**。DroidSpaces 暂不支持：`PID_NS`、`SYSVIPC`、`POSIX_MQUEUE` 关闭，IPC 命名空间依赖不满足；与厂商模块的兼容性仍需验证。 |

## 调试与反馈

使用 Android Clang `r547379`（构建号 `13174946`，LLVM 20）构建 ARM64 `Image`。它不是可直接刷入的 `boot.img`。[构建说明](zijin/BUILD.md)列出了工具链校验值、完整配置和已知警告。

当前调试路径包括 `dmesg`、`logcat`、启动日志镜像 `zijin_klog`、USB 和显示跟踪、动态调试、tracepoints、DWARF5 和跨正常重启的 ramoops 对照。日志有容量和截断限制。可从[双语调试指南](zijin/DEBUG.md)开始；[采集脚本](zijin/collect.py)只读，不自动上传。**不要公开 `PRIVATE/`，分享摘要前也请先检查。**

[Issues](https://github.com/MuYu23330/android_kernel_xiaomi_zijin_6.12/issues) 适合记录可复现的问题，[Discussions](https://github.com/MuYu23330/android_kernel_xiaomi_zijin_6.12/discussions) 可以交流观察或参考提交，[PR](https://github.com/MuYu23330/android_kernel_xiaomi_zijin_6.12/pulls) 请注明测试范围。中英文均可。联系：<3566925816@qq.com>。

## v482 debug #47 实机投屏

<p>
  <img src="zijin/screenshots/launcher.png" width="29%" alt="USB 投屏桌面">
  <img src="zijin/screenshots/sukisu.png" width="29%" alt="v482 上的 SukiSU Nova 显示 Working，提交号 7c554b3f">
  <img src="zijin/screenshots/android.png" width="28%" alt="Android 16 系统信息">
</p>

左起为 v482 的桌面、SukiSU Nova 和 Android 版本页。管理器显示源码提交 [7c554b3f](https://github.com/MuYu23330/android_kernel_xiaomi_zijin_6.12/commit/7c554b3f5eef31559581b2ba8dc8d916b94915d6)，系统页显示 `6.12.52-4k-v482-debug-r1+ #47`。三张图均为 USB 投屏，不是实体屏照片。手机时钟未同步，`OFFICIAL` 指已安装的 ROM，不指本内核。

## 项目背景

最初是为 5.4 替换 KernelSU 并适配 DroidSpaces，后来转向 6.12。本项目有 AI 辅助，在个人设备上测试，不代表小米或 Miku UI，也不是上游仓库的直接 Git fork。感谢 Linux、ACK、Miku UI、Diva-Room、SukiSU、KernelSU 及驱动贡献者。

如果 6.12 的主要硬件趋于稳定，未来可能探索 Linux 6.18、Android 17，以及继续集成 SukiSU 和适配 DroidSpaces。目前没有发布计划或时间表。
