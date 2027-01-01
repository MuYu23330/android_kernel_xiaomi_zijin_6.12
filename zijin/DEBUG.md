# Debugging on zijin · 调试与回读

[English README](../README.md) · [中文说明](../README.zh-CN.md) · [Collector](collect.py) · [Tests](test_collect.py)

Use Python 3.10+ and Android Platform-Tools on a trusted computer. The
collector expects an already authorized `zijin` with a root ADB shell and
readable debugfs. It does not grant root, reboot, clear logs, start firmware
or upload data. Run from the repository root; keep the output outside Git.

在可信电脑上使用 Python 3.10+ 和 Android Platform-Tools。采集需要已经授权的
`zijin`、root ADB shell 和可读的 debugfs。脚本不会提权、重启、清日志、启动固件
或上传数据。以下命令在仓库根目录执行，输出保存在仓库外。

```sh
adb devices -l
adb shell id
adb shell uname -r
python3 -B -m unittest discover -s zijin -p test_collect.py
python3 -B zijin/collect.py --out ..
```

Add `-s SERIAL` to the collector if multiple devices are attached. Exit 0
means the core checks passed **within this boot**. Inspect `probes` for
`failed`, `empty` or `timeout` even on success. Exit 2 can also indicate
invalid arguments. If ADB drops, keep the partial folder; do not combine
samples from different boots.

多台设备时给采集器加 `-s 序列号`。退出码 0 只表示本次启动内核心检查通过，
仍须看 `probes` 中的失败、空结果和超时。退出码 2 也可能是参数错误。
断连时保留不完整目录，不要把两次启动的数据拼成同一次。

| Evidence / 证据 | What to check / 如何解读 |
| --- | --- |
| `adb shell dmesg` · `adb logcat -b crash -d -v monotonic` | Kernel ring and Android crash buffer; both can roll over. 内核环形日志与 Android 崩溃缓冲都会覆盖旧记录。 |
| `/sys/kernel/debug/zijin_klog` | Separate bounded boot mirror. Check dropped and truncated records. 独立的启动日志镜像，注意丢弃与截断。 |
| `zijin_usb`, `zijin_usb_flow`, `zijin_usb_trace`, `zijin_usb_gaps` under `/sys/kernel/debug/` | Compare endpoint errors and traffic gaps with host USB events. 结合电脑端 USB 事件判断，断流不能直接判定为重启。 |
| `zijin_display`, `zijin_frames`, `zijin_tx_faults`, `zijin_wlan` under `/sys/kernel/debug/` | Frame submission is not panel output. Firmware startup is not network access. 提交帧不等于亮屏，固件启动不等于联网。 |
| `/sys/kernel/debug/zijin_reboot` | Match `prior` to the previous `cookie`. `v=445` is the interface revision. 对照上次启动标记，版本字段不是当前内核版本；进入 fastboot 需主机确认。 |

## Across a normal restart · 跨正常重启

Only if a normal restart is already planned and a recovery path is available,
save the first folder, then collect again **after** restarting the same build.
Replace the example path with the first folder printed by the collector.

仅在原本就需要正常重启且能恢复设备时做此项。保留首次目录，**同版重启后**
把下面示例路径换成首次采集打印的目录。

```sh
python3 -B zijin/collect.py --out .. --previous ../zijin-debug-EXAMPLE
```

For v481–v482, require `ram_pair=matched_end`, `ecc_previous.bad=0`, no unexpected
NULs or foreign words, and at least 4,096 overlapping bytes with zero
differences. The usable ramoops console is 346,740 bytes. ECC corrections
are not proof of a clean raw buffer. A sudden reset may omit the end marker.
The older [80 KiB mailbox](../init/zijin_diag.c) is separate and can be stale.

v481–v482 配对要求结束标记匹配、ECC 不可纠正数为零、无异常空字节或外来数据，
至少 4,096 字节重叠且零差异。ramoops 控制台可用 346,740 字节，仅验证重叠段，
不保证完整。异常重启可能没有结束标记。旧版 80 KiB 邮箱独立存在，可能残留旧记录。

## Wi-Fi · 无线网络

`adb shell cat /sys/kernel/debug/zijin_qrtr/wlfw_count` (v482) counts current
QRTR registrations for node 13, service 69, encoded instance 769 (version 1,
instance 3). Zero is expected with WPSS offline. A positive value is not proof
of a working QMI transaction, an attached ath11k driver or a connection.

该计数只表示当前内核登记的 WLAN 固件服务数。WPSS 默认离线，零值正常。
计数大于零不代表 QMI 交互成功、驱动已绑定或已联网。采集器不启动 WPSS。

**Privacy / 隐私：** `PRIVATE/` contains raw logs and identifiers. Never post
it. `share.zip` contains only `report.json`; inspect it before sharing.
不要公开原始目录、分区或完整日志。即使是摘要压缩包，也请先人工检查。
