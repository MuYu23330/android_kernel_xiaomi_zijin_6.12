/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * zijin v253：6.12 整棵树没有 minidump（没有 CONFIG_QCOM_MINIDUMP，
 * include/soc/qcom/ 下没有 minidump.h）。
 *
 * kgsl_snapshot.c 只用到三样东西：`struct md_region`、`msm_minidump_enabled()`、
 * `msm_minidump_add_region()`。这里照抄 5.4 头文件的 `#else` 分支
 * （即 CONFIG_QCOM_MINIDUMP 没开时的桩），保证：
 *   - msm_minidump_enabled() 恒 false ⟹ add_to_minidump() 立刻 return，
 *     kgsl_device_snapshot() 第 747 行的 atomic snapshot 分支也不会走；
 *   - msm_minidump_add_region() 恒返回 0。
 * 只影响崩溃转储，不影响 GPU 正常工作。
 */
#ifndef __MINIDUMP_H
#define __MINIDUMP_H

#include <linux/types.h>

#define MAX_NAME_LENGTH		12

/* md_region -  Minidump table entry（字段与 5.4 逐字一致） */
struct md_region {
	char	name[MAX_NAME_LENGTH];
	u32	id;
	u64	virt_addr;
	u64	phys_addr;
	u64	size;
};

static inline int msm_minidump_add_region(const struct md_region *entry)
{
	return 0;
}

static inline int msm_minidump_remove_region(const struct md_region *entry)
{
	return 0;
}

static inline bool msm_minidump_enabled(void) { return false; }

static inline struct md_region *md_get_region(char *name) { return NULL; }

static inline void dump_stack_minidump(u64 sp) { }
static inline void md_dump_meminfo(void) { }
static inline void md_dump_slabinfo(void) { }

#endif /* __MINIDUMP_H */
