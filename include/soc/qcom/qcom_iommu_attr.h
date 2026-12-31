/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * zijin v253：Qualcomm IOMMU domain attr（kgsl_iommu.c 强依赖）
 *
 * 【为什么需要】
 *   6.12 上游把 `iommu_domain_get_attr()` / `iommu_domain_set_attr()` 和
 *   `enum iommu_attr` 整个删掉了（include/linux/iommu.h 里零命中）。
 *   但 5.4 的 `kgsl_iommu.c::_init_global_pt()`（:1126-1157）**拿不到就
 *   直接 goto done 失败**，必须要：
 *     DOMAIN_ATTR_CONTEXT_BANK  —— SMMU context bank 号（给
 *                                  qcom_scm_kgsl_set_smmu_aperture() 用）
 *     DOMAIN_ATTR_TTBR0          —— 页表基址（kgsl 用它反查进程）
 *     DOMAIN_ATTR_CONTEXTIDR     —— CONTEXTIDR（procid）
 *     DOMAIN_ATTR_PROCID         —— 设置 procid（per-process 页表）
 *   另外 `_enable_gpuhtw_llc()` / `check_split_tables()` 用
 *     DOMAIN_ATTR_USE_LLC_NWA / DOMAIN_ATTR_USE_UPSTREAM_HINT /
 *     DOMAIN_ATTR_SPLIT_TABLES（这三个失败不致命）。
 *
 * 【做法】
 *   不改 iommu 核心（避免影响其它驱动），而是在 arm-smmu 里加两个导出函数
 *   `qcom_iommu_domain_get_attr()` / `qcom_iommu_domain_set_attr()`，
 *   数值沿用 5.4 `include/linux/iommu.h:164-207` 的定义，保证 kgsl 源码
 *   不用改语义。
 *
 * 【实现位置】
 *   drivers/iommu/arm/arm-smmu/arm-smmu.c（v2/v3 两条路径都能拿到
 *   `arm_smmu_domain->cfg.cbndx`）。
 */
#ifndef __QCOM_IOMMU_ATTR_H
#define __QCOM_IOMMU_ATTR_H

#include <linux/types.h>
#include <linux/iommu.h>

/* 5.4 的 enum iommu_attr 只有 9 个值（0..8），EXTENDED_ATTR_BASE = 9 + 16 */
#define QCOM_EXTENDED_ATTR_BASE			(9 + 16)

#define DOMAIN_ATTR_PT_BASE_ADDR		(QCOM_EXTENDED_ATTR_BASE + 0)
#define DOMAIN_ATTR_CONTEXT_BANK		(QCOM_EXTENDED_ATTR_BASE + 1)
#define DOMAIN_ATTR_DYNAMIC			(QCOM_EXTENDED_ATTR_BASE + 2)
#define DOMAIN_ATTR_TTBR0			(QCOM_EXTENDED_ATTR_BASE + 3)
#define DOMAIN_ATTR_CONTEXTIDR			(QCOM_EXTENDED_ATTR_BASE + 4)
#define DOMAIN_ATTR_PROCID			(QCOM_EXTENDED_ATTR_BASE + 5)
#define DOMAIN_ATTR_NON_FATAL_FAULTS		(QCOM_EXTENDED_ATTR_BASE + 6)
#define DOMAIN_ATTR_S1_BYPASS			(QCOM_EXTENDED_ATTR_BASE + 7)
#define DOMAIN_ATTR_ATOMIC			(QCOM_EXTENDED_ATTR_BASE + 8)
#define DOMAIN_ATTR_SECURE_VMID			(QCOM_EXTENDED_ATTR_BASE + 9)
#define DOMAIN_ATTR_FAST			(QCOM_EXTENDED_ATTR_BASE + 10)
#define DOMAIN_ATTR_PGTBL_INFO			(QCOM_EXTENDED_ATTR_BASE + 11)
#define DOMAIN_ATTR_USE_UPSTREAM_HINT		(QCOM_EXTENDED_ATTR_BASE + 12)
#define DOMAIN_ATTR_EARLY_MAP			(QCOM_EXTENDED_ATTR_BASE + 13)
#define DOMAIN_ATTR_PAGE_TABLE_IS_COHERENT	(QCOM_EXTENDED_ATTR_BASE + 14)
#define DOMAIN_ATTR_PAGE_TABLE_FORCE_COHERENT	(QCOM_EXTENDED_ATTR_BASE + 15)
#define DOMAIN_ATTR_USE_LLC_NWA			(QCOM_EXTENDED_ATTR_BASE + 16)
#define DOMAIN_ATTR_SPLIT_TABLES		(QCOM_EXTENDED_ATTR_BASE + 17)
#define DOMAIN_ATTR_FAULT_MODEL_NO_CFRE		(QCOM_EXTENDED_ATTR_BASE + 18)
#define DOMAIN_ATTR_FAULT_MODEL_NO_STALL	(QCOM_EXTENDED_ATTR_BASE + 19)
#define DOMAIN_ATTR_FAULT_MODEL_HUPCF		(QCOM_EXTENDED_ATTR_BASE + 20)

/*
 * 由 drivers/iommu/arm/arm-smmu/arm-smmu.c 实现并导出。
 * 语义与 5.4 的 `iommu_domain_get_attr()` / `iommu_domain_set_attr()` 一致：
 *   - 成功返回 0，结果写进 @data
 *   - domain 没 attach（`smmu_domain->smmu == NULL`）时返回 -ENODEV
 *   - 不认识的 attr 返回 -ENODEV
 */
int qcom_iommu_domain_get_attr(struct iommu_domain *domain, int attr,
			       void *data);
int qcom_iommu_domain_set_attr(struct iommu_domain *domain, int attr,
			       void *data);

/*
 * ═══ zijin v253：6.12 删掉了 5.4 的 iommu fault reason 位和两个 prot 位 ═══
 *
 * 5.4（include/linux/iommu.h:40-60）：
 *   IOMMU_USE_UPSTREAM_HINT        (1 << 7)
 *   IOMMU_USE_LLC_NWA              (1 << 8)
 *   IOMMU_FAULT_READ               (1 << 0)
 *   IOMMU_FAULT_WRITE              (1 << 1)
 *   IOMMU_FAULT_TRANSLATION        (1 << 2)
 *   IOMMU_FAULT_PERMISSION         (1 << 3)
 *   IOMMU_FAULT_EXTERNAL           (1 << 4)
 *   IOMMU_FAULT_TRANSACTION_STALLED (1 << 5)
 *
 * 6.12（include/linux/iommu.h:19-33, 153-157）：
 *   prot 只有 READ/WRITE/CACHE/NOEXEC/MMIO/PRIV（到 bit5）；
 *   iommu_fault_handler_t 的 flags 只有 IOMMU_FAULT_READ(0x0) /
 *   IOMMU_FAULT_WRITE(0x1)，**不再传 fault reason**。
 *
 * 【为什么定义成 0 而不是 5.4 的位值】
 *   6.12 的 arm_smmu_context_fault()（arm-smmu.c:457-480）只调
 *   report_iommu_fault(..., WNR ? IOMMU_FAULT_WRITE : IOMMU_FAULT_READ)，
 *   而且**返回后无条件清 FSR**，也从不设 SCTLR.CFCFG ⟹ 硬件默认是
 *   「terminate on fault」而不是 5.4 依赖的「stall」。
 *   所以：
 *     - fault_type 只能是 "unknown"（拿不到 reason）；
 *     - kgsl 的 GPUHALT 路径（kgsl_iommu.c:646 / :748，
 *       `flags & IOMMU_FAULT_TRANSACTION_STALLED`）本来是给「stall 住的 fault」
 *       用的（关 CFIE + 返回 -EBUSY 触发 snapshot），6.12 上 fault 已经被硬件
 *       终止，**不该**再走那条路 ⟹ 置 0 把它关掉。
 *   ⚠ 代价：6.12 上 GPU page fault 不会触发 kgsl 的 snapshot。
 *     IOMMU_USE_* 两个位同理：arm-smmu 没接 LLCC，永远不会置上。
 *
 * 使用者：kgsl_iommu.c、adreno_a6xx_gmu.c。
 */
#define IOMMU_USE_UPSTREAM_HINT		0
#define IOMMU_USE_LLC_NWA		0
#define IOMMU_FAULT_TRANSLATION		0
#define IOMMU_FAULT_PERMISSION		0
#define IOMMU_FAULT_EXTERNAL		0
#define IOMMU_FAULT_TRANSACTION_STALLED	0

#endif /* __QCOM_IOMMU_ATTR_H */
