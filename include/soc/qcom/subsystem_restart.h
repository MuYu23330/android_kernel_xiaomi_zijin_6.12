/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * zijin v253：6.12 整棵树没有 PIL / subsystem_restart（drivers/soc/qcom 下
 * 没有 subsystem_restart.c，也没有 subsys-pil-tz 驱动）。
 *
 * 5.4 的 adreno.c 只用到 subsystem_get()，用途是给 `qcom,kgsl-hyp`
 * 子系统做 PIL 上电，从而把 a660_zap.mdt（GPU 的 ZAP 安全着色器）灌进
 * GPU 的安全内存区（5.4 dmesg 实测：
 *   `subsys-pil-tz soc:qcom,kgsl-hyp: a660_zap: Brought out of reset`）。
 *
 * 6.12 上这个子系统不存在 ⟹ 恒返回 -ENODEV。
 * v379 起 A642L 由 KGSL 直接使用 MDT/PAS 认证 ZAP，不经过此桩。
 */
#ifndef __SUBSYS_RESTART_H
#define __SUBSYS_RESTART_H

#include <linux/err.h>

static inline void *subsystem_get(const char *name)
{
	return ERR_PTR(-ENODEV);
}

static inline void subsystem_put(void *subsys) { }

#endif /* __SUBSYS_RESTART_H */
