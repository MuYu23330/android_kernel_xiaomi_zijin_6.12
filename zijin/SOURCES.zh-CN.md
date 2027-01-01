# 源码来源与许可

[English](SOURCES.md) · [构建](BUILD.md) · [调试](DEBUG.md)

## 从哪里开始

- **Linux / Android Common Kernel**：记录中的基线是 [android16-6.12，105b5745](https://android.googlesource.com/kernel/common/+/105b5745f1d771060aa9fb7f75821f69bb2298fd/)，Linux 6.12.52。本地 Git 历史从已有改动的 v337 导入开始。Makefile、原 README、许可证目录等与该基线相符，但没有连续的上游提交历史。保留了 [ACK 原说明](ACK-README.md)。
- **[Miku UI](https://github.com/Miku-UI/) / [Diva-Room](https://github.com/Diva-Room/)**：最初为 Civi 1S 定制 [5.4.292 modina 内核](https://github.com/Diva-Room/Miku_kernel_xiaomi_modina/tree/8096b7f67029e88ebab416cbd882416090c475bc)，目标是用 SukiSU 替换 KernelSU，并满足 DroidSpaces 的内核需求。6.12 沿用了部分设备支持，例如 [Qualcomm 安全缓冲区驱动](../drivers/soc/qcom/secure_buffer.c)及其 [Kconfig](../drivers/soc/qcom/Kconfig)，并适配了 SCM 接口和初始化顺序。[zijin 设备配置](https://github.com/Diva-Room/Miku_device_xiaomi_zijin/tree/9792a5e25e4cd2aabfe0d968521f9728922c7895) 描述 Android 板级配置和依赖，不是全部内核驱动。本仓库不是这两个仓库的直接 Git fork。感谢两支团队的系统、内核与设备支持。[项目 Wiki](https://github.com/Miku-UI/manifesto/wiki)。
- **SukiSU / KernelSU**：导入记录为 `ff3502b1`，仅为短标识，尚未独立映射到完整上游提交。参见[仓库内源码](../KernelSU/)、[项目许可](../KernelSU/LICENSE)与[内核部分许可](../KernelSU/kernel/LICENSE)。截图中管理器显示的提交号来自手机所用内核仓库，不是 SukiSU 上游版本。
- 感谢 Qualcomm、Linux、小米和 Synaptics 等贡献者。原有署名及文件许可保留。[K70 的 6.18 移植](https://github.com/Yawn719/k70-kernel-6.18)仅供参考，不视为硬件等同。

## 公开版本的范围

`old` 保留了从本地提交 `64d77797f2d1ab91b81ec43ecd7c130889ab6a5f` 整理出的 v463 公开快照，不包含私人开发历史。当前截图中的 v482 从公开源码提交 `7c554b3f5eef31559581b2ba8dc8d916b94915d6` 构建，后续文档及截图更新不改变这次构建。

初版公开时排除了 224 个旧源码副本和一个弃用的诊断字体，简化了覆盖层注释中的本机路径。另将 13 个误改型号或标识符的无关驱动文件恢复到上述 ACK 基线，涉及 Radeon、VersaClock、Exar GPIO、Wistron 键盘、DVB/USB 视频、PCI V3 与其他 LCD 驱动。这些整理并非 K9E 显示修复。

v482 在该公开快照上继续开发，包含[有效配置](v482.config)、[显示覆盖层](zj_disp_overlay.dts)、[采集器](collect.py)与[离线测试](test_collect.py)。不包含 Android 系统、厂商固件、SukiSU 管理器、专有相机库或手机数据。[Blooming_A2 系统包](https://sourceforge.net/projects/divarelease/files/zijin_Blooming_A2/)独立分发，构建 `Image` 不会生成它的启动 ramdisk。

无线部分使用仓库内的 [ath11k](../drivers/net/wireless/ath/ath11k/) 和 [QRTR](../net/qrtr/ns.c)。[MiCode](https://github.com/MiCode/vendor_qcom_opensource_wlan/tree/popsicle-w-oss) 与 [OnePlus](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8975/tree/oneplus/sm8975_c_17.0_oneplus_16/vendor/qcom/opensource/wlan) 只作参考，不是编译依赖，也不表示硬件兼容。

## 许可

Linux 内核按 [COPYING](../COPYING) 所述采用 GPL-2.0-only，并包含 Linux 系统调用例外。独立许可的文件以各自的 SPDX、版权声明和 [LICENSES](../LICENSES/) 为准。截图仅记录测试环境，不授予第三方图像、界面或品牌的使用权。项目包含实验性诊断、设备适配及 AI 辅助修改。如发现署名遗漏，可附文件路径和上游出处反馈。
