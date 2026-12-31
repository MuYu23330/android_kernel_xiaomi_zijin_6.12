# 小米 Civi 1S（zijin）· Linux 6.12 内核移植

[English](README.md) · **简体中文**

**非官方实验项目 · 仅供源码审阅和开发交流 · 不建议日用**

在我的小米 Civi 1S（SM7325 / Yupik）上，这份 6.12 内核已经能启动 Android 16。
通过 USB 投屏，我可以在电脑上操作手机桌面，但**手机的 K9E 实体屏仍然全黑**。
如果你熟悉高通显示驱动，想请你帮忙看看 [DSI 启动交接与面板初始化](zijin/DISPLAY.md)。

这是我在 AI 辅助下进行的个人移植项目，基于 Android Common Kernel `android16-6.12`。
移植时参考了 Miku UI / Diva-Room 的 5.4 内核和设备配置，并非直接从这两个仓库 fork 而来。
这不是 Miku UI 或小米的官方版本。详见[源码来源说明（英文）](zijin/SOURCES.md)。

## v463 实机测试结果

| 项目 | 测试结果 |
| --- | --- |
| Android | Miku UI Blooming_A2，Android 16。系统启动完成，可通过 USB 投屏进入桌面。 |
| USB 与调试 | 测试期间可使用 root ADB、采集日志和投屏。长期连接稳定性和无人值守故障恢复尚未验证。 |
| 显示与输入 | 实体屏全黑。电脑端可以操作投屏，但尚未完整验证手机触摸屏和实体按键。 |
| Wi-Fi 与移动网络 | 未发现 `wlan0`，系统设置中的基带版本显示为“未知”。两者均未达到可用状态。 |
| 其他硬件 | 音频、振动和相机尚未完成验证。 |
| 安全状态 | SukiSU Nova 显示 `Working`，SELinux 处于 **Permissive（宽容）模式**。请勿用此版本处理敏感数据。 |

以上结果来自**原始实测版本** `6.12.52-4k-v463-timing-r1+ #28`。
为方便公开审阅，本仓库的源码快照经过整理，已通过编译，但未单独刷机验证。
本仓库不提供启动镜像、固件、分区备份或 ROM。编译得到的内核 `Image` 不能直接当作手机启动镜像刷入。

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

## 如何参与

建议先看 [K9E 黑屏排查记录（英文）](zijin/DISPLAY.md)。目前最想请教的是：
在能正常亮屏的 5.4 内核上，显示驱动会沿用引导程序留下的画面和面板状态，还是会完整复位并重新初始化面板？
要区分启动交接异常和 DSI 主机时序不匹配，最值得先对照哪段代码或哪项时序？

指出相关代码位置或帮忙审阅一小段逻辑就很有帮助，不需要刷机。
分享日志前请隐去设备标识，不要公开私有分区数据、凭据或完整设备转储。

更多资料：[编译说明（英文）](zijin/BUILD.md) · [源码来源、整理改动与许可证（英文）](zijin/SOURCES.md)

感谢 Linux 和 Android Common Kernel 的贡献者、Miku UI 和 Diva-Room 的维护者，
以及 SukiSU、KernelSU 和各设备驱动的开发者。
