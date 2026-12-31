// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2011 Google, Inc
 * Copyright (c) 2011-2020, The Linux Foundation. All rights reserved.
 */

#include <linux/highmem.h>
#include <linux/kernel.h>
#include <linux/kref.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>
#include <linux/dma-mapping.h>
#include <linux/platform_device.h>
#include <linux/module.h>
#include <linux/of.h>
/* zijin v235：5.4 是 <linux/qcom_scm.h>，6.12 在 <linux/firmware/qcom/qcom_scm.h> */
#include <linux/firmware/qcom/qcom_scm.h>
#include <soc/qcom/secure_buffer.h>
#include <linux/qtee_shmbridge.h>	/* zijin v243 */

#define CREATE_TRACE_POINTS
#include "trace_secure_buffer.h"

#define BATCH_MAX_SIZE SZ_2M
#define BATCH_MAX_SECTIONS 32

static struct device *qcom_secure_buffer_dev;
static bool vmid_cp_camera_preview_ro;

/* zijin v252：回归 5.4 语义，`hyp_assign_table()` 重新调用本函数
 * （kzalloc 保证 `unused` 字段全零 + dma_map_single 做 cache clean）。 */
static struct qcom_scm_current_perm_info *
populate_dest_info(int *dest_vmids, int nelements, int *dest_perms,
		   size_t *size_in_bytes)
{
	struct qcom_scm_current_perm_info *dest_info;
	int i;
	size_t size;

	/* Ensure allocated size is less than PAGE_ALLOC_COSTLY_ORDER */
	size = nelements * sizeof(*dest_info);
	if (size > PAGE_SIZE)
		return NULL;

	dest_info = kzalloc(size, GFP_KERNEL);
	if (!dest_info)
		return NULL;

	for (i = 0; i < nelements; i++)
		qcom_scm_populate_vmperm_info(&dest_info[i], dest_vmids[i],
					      dest_perms[i]);

	*size_in_bytes = size;
	return dest_info;
}

static unsigned int get_batches_from_sgl(struct qcom_scm_mem_map_info *sgt_copy,
					 struct scatterlist *sgl,
					 struct scatterlist **next_sgl)
{
	u64 batch_size = 0;
	unsigned int i = 0;
	struct scatterlist *curr_sgl = sgl;

	/* Ensure no zero size batches */
	do {
		qcom_scm_populate_mem_map_info(&sgt_copy[i],
					       page_to_phys(sg_page(curr_sgl)),
					       curr_sgl->length);
		batch_size += curr_sgl->length;
		curr_sgl = sg_next(curr_sgl);
		i++;
	} while (curr_sgl && i < BATCH_MAX_SECTIONS &&
		 curr_sgl->length + batch_size < BATCH_MAX_SIZE);

	*next_sgl = curr_sgl;
	return i;
}

/*
 * ═══ zijin v252：签名与内存来源回归 5.4 语义 ═══
 *
 * 【v252 实测（决定性）】
 *   arginfo 从 7 改 6 后，**a0 从 -2 (EINVAL_ARG) 变成 -5 (ENOMEM)** —
 *   12 轮以来第一次错误码改变 ⟹ TZ 确实解析 arginfo，6 是它能接受的格式，
 *   失败点已经推进到「TZ 侧内存不够」。
 *
 * 【本轮假设】TZ 报 ENOMEM 是因为 **v243/v244 换上的 shmbridge 内存
 *   从未做 cache flush**：
 *   `include/linux/qtee_shmbridge.h:80-84` 明确要求
 *     "This will allocate a **cached** buffer, so after a client allocates
 *      a bridge buffer, it need to first **flush cache with
 *      qtee_shmbridge_flush_shm_buf** before invoke scm_call to TZ"
 *   而 v243/v244 改用 shmbridge 后 **从未调用 `qtee_shmbridge_flush_shm_buf()`**
 *   （grep 确认该函数只在 drivers/misc/qseecom.c 里被调用，secure_buffer.c
 *    和 qcom_scm-smc.c 都是零命中）。
 *
 * 【5.4 为什么不需要显式 flush】5.4 的三块都是
 *   `kcalloc`/`kmemdup`/`populate_dest_info`（kzalloc）+ `dma_map_single(
 *    qcom_secure_buffer_dev, vaddr, size, DMA_TO_DEVICE)`，
 *   `dma_map_single(DMA_TO_DEVICE)` **本身就做 cache clean**，
 *   然后把 **`virt_to_phys()` 的真实物理地址**传给 SCM。
 *
 * 【本轮】三块 + ext 区全部回归 5.4 语义（kcalloc/kmemdup/kzalloc +
 *   dma_map_single cache clean + virt_to_phys），arginfo 保持 v252 的 6。
 *   **单变量实验**：只改内存来源，不动 arginfo。
 *
 * 【判据】slot10 a0 应从 -5 → **0**；slot2 应从 4 → **0x600D**；
 *   ION slot2 result 应从 3 → **1**。
 *   若仍 -5 ⟹ 排除「shmbridge 缺 flush」，ENOMEM 来自 TZ 侧资源。
 */
static int batched_hyp_assign(struct sg_table *table, u32 *source_vmids,
			      size_t source_size,
			      struct qcom_scm_current_perm_info *destvms,
			      size_t destvms_size)
{
	unsigned int batch_start = 0;
	unsigned int batches_processed;
	unsigned int i = 0;
	u64 total_delta;
	struct scatterlist *curr_sgl = table->sgl;
	struct scatterlist *next_sgl;
	int ret = 0;
	ktime_t batch_assign_start_ts;
	ktime_t first_assign_ts;
	struct qcom_scm_mem_map_info *mem_regions_buf =
		kcalloc(BATCH_MAX_SECTIONS, sizeof(*mem_regions_buf),
			GFP_KERNEL);
	dma_addr_t entries_dma_addr;
	size_t mem_regions_buf_size;

	if (!mem_regions_buf)
		return -ENOMEM;

	first_assign_ts = ktime_get();
	/*
	 * ═══ zijin v238：区分两个 -EADDRNOTAVAIL(-99) 来源 ═══
	 *
	 * 【v237 实测】`hyp_assign_table()` 返回 **-99**，且
	 * `qcom_secure_buffer_dev` **已就绪**（0x10A50 = 0x600D0001）⟹
	 * probe 跑了、不是时序问题。但这个函数里有**两个** `ret = -EADDRNOTAVAIL`：
	 *   ① `dma_mapping_error()` 失败（:113）
	 *   ② `qcom_scm_assign_mem_regions()` 返回非 0（:138，**真实错误码被吃掉**）
	 * v237 分不清是哪个，且 ② 会把 SCM/TZ 的真实返回码改写成 -99。
	 *
	 * 【本轮】用 0x10A70..0x10A87 三个新槽（0x10A68 之后仍空）记录：
	 *   slot3 = 0xD0000001 = 走了 ①dma_mapping_error / 0xD0000002 = 走了 ②SCM 失败
	 *   slot4 = `qcom_scm_assign_mem_regions()` 的**真实**返回码
	 *   slot5 = 传入的 base/size（对照 5.4 的 0x81800000）
	 */
	extern void zj_sc_diag(unsigned int i, unsigned long v);

	while (batch_start < table->nents) {
		batches_processed = get_batches_from_sgl(mem_regions_buf,
							 curr_sgl, &next_sgl);
		curr_sgl = next_sgl;
		mem_regions_buf_size = batches_processed *
				       sizeof(*mem_regions_buf);
		/*
		 * ★v252：回归 5.4 的 `dma_map_single(..., DMA_TO_DEVICE)`，
		 * 这一步**同时做 cache clean**（v243/v244 的 shmbridge 路径
		 * 完全没有 flush，TZ 读到的是 cache 里的旧数据）。
		 */
		entries_dma_addr = dma_map_single(qcom_secure_buffer_dev,
						  mem_regions_buf,
						  mem_regions_buf_size,
						  DMA_TO_DEVICE);
		if (dma_mapping_error(qcom_secure_buffer_dev,
				      entries_dma_addr)) {
			ret = -EADDRNOTAVAIL;
			zj_sc_diag(3, 0xD0000001UL);	/* ★来源① */
			break;
		}

		trace_hyp_assign_batch_start(mem_regions_buf,
					     batches_processed);
		batch_assign_start_ts = ktime_get();
		/* v238：记下实际传给 SCM 的 base/size（低 32 位 = base>>12，高 32 位 = size>>12） */
		zj_sc_diag(5, ((unsigned long)(mem_regions_buf[0].mem_addr >> 12) << 32) |
				  (unsigned long)(mem_regions_buf[0].mem_size >> 12));
		/*
		 * ★v252：回归 5.4 的 `qcom_scm_assign_mem_regions()`（内部
		 * `virt_to_phys()` 传真实物理地址），不再用 `_phys` 版本。
		 */
		ret = qcom_scm_assign_mem_regions(mem_regions_buf,
						  mem_regions_buf_size,
						  source_vmids, source_size,
						  destvms, destvms_size);
		/* ★关键：记下 SCM 的真实返回码（v237 只能看到被改写的 -99） */
		zj_sc_diag(4, (unsigned long)(long)ret);
		if (ret)
			zj_sc_diag(3, 0xD0000002UL);	/* ★来源② */

		trace_hyp_assign_batch_end(ret, ktime_us_delta(ktime_get(),
					   batch_assign_start_ts));
		dma_unmap_single(qcom_secure_buffer_dev, entries_dma_addr,
				 mem_regions_buf_size, DMA_TO_DEVICE);
		i++;

		if (ret) {
			pr_info("%s: Failed to assign memory protection, ret = %d\n",
				__func__, ret);
			/*
			 * Make it clear to clients that the memory may no
			 * longer be in a usable state.
			 */
			ret = -EADDRNOTAVAIL;
			break;
		}

		batch_start += batches_processed;
	}
	total_delta = ktime_us_delta(ktime_get(), first_assign_ts);
	trace_hyp_assign_end(total_delta, div64_u64(total_delta, i));
	/* v252：回归 5.4 的 kfree */
	kfree(mem_regions_buf);
	return ret;
}

static inline void set_each_page_of_sg(struct sg_table *table, u64 flag)
{
	struct scatterlist *sg;
	int npages;
	int i = 0;

	for_each_sg(table->sgl, sg, table->nents, i) {
		npages = sg->length / PAGE_SIZE;
		if (sg->length % PAGE_SIZE)
			npages++;
		while (npages--)
			set_page_private(nth_page(sg_page(sg), npages), flag);
	}
}

#define SECURE_PAGE_MAGIC 0xEEEEEEEE
int page_accessible(unsigned long pfn)
{
	struct page *page = pfn_to_page(pfn);

	if (page->private == SECURE_PAGE_MAGIC)
		return 0;
	else
		return 1;
}

/*
 *  When -EADDRNOTAVAIL is returned the memory may no longer be in
 *  a usable state and should no longer be accessed by the HLOS.
 */
int hyp_assign_table(struct sg_table *table,
			u32 *source_vm_list, int source_nelems,
			int *dest_vmids, int *dest_perms,
			int dest_nelems)
{
	int ret = 0;
	u32 *source_vm_copy;
	size_t source_vm_copy_size;
	struct qcom_scm_current_perm_info *dest_vm_copy;
	size_t dest_vm_copy_size;
	dma_addr_t source_dma_addr, dest_dma_addr;

	if (!qcom_secure_buffer_dev)
		return -EPROBE_DEFER;

	if (!table || !table->sgl || !source_vm_list || !source_nelems ||
	    !dest_vmids || !dest_perms || !dest_nelems || !table->nents)
		return -EINVAL;

	/*
	 * ═══ zijin v252：两块内存回归 5.4 语义 ═══
	 *
	 * 5.4 的 `hyp_assign_table()`：
	 *   source_vm_copy = kmemdup(source_vm_list, ...)
	 *   source_dma_addr = dma_map_single(qcom_secure_buffer_dev, source_vm_copy, ...)
	 *   dest_vm_copy = populate_dest_info(dest_vmids, dest_nelems, dest_perms, ...)
	 *   dest_dma_addr = dma_map_single(qcom_secure_buffer_dev, dest_vm_copy, ...)
	 *
	 * `dma_map_single(..., DMA_TO_DEVICE)` 同时做 cache clean，
	 * `batched_hyp_assign` 传虚拟指针（内部 `qcom_scm_assign_mem_regions`
	 * 用 `virt_to_phys()` 取真实物理地址传给 SCM）。
	 */
	source_vm_copy_size = sizeof(*source_vm_copy) * source_nelems;
	source_vm_copy = kmemdup(source_vm_list, source_vm_copy_size,
				 GFP_KERNEL);
	if (!source_vm_copy)
		return -ENOMEM;

	source_dma_addr = dma_map_single(qcom_secure_buffer_dev, source_vm_copy,
					 source_vm_copy_size, DMA_TO_DEVICE);
	if (dma_mapping_error(qcom_secure_buffer_dev, source_dma_addr)) {
		ret = -ENOMEM;
		goto out_free_source;
	}

	dest_vm_copy = populate_dest_info(dest_vmids, dest_nelems, dest_perms,
					  &dest_vm_copy_size);
	if (!dest_vm_copy) {
		ret = -ENOMEM;
		goto out_unmap_source;
	}

	dest_dma_addr = dma_map_single(qcom_secure_buffer_dev, dest_vm_copy,
				       dest_vm_copy_size, DMA_TO_DEVICE);
	if (dma_mapping_error(qcom_secure_buffer_dev, dest_dma_addr)) {
		ret = -ENOMEM;
		goto out_free_dest;
	}

	trace_hyp_assign_info(source_vm_list, source_nelems, dest_vmids,
			      dest_perms, dest_nelems);


	ret = batched_hyp_assign(table, source_vm_copy, source_vm_copy_size,
				 dest_vm_copy, dest_vm_copy_size);

	if (!ret) {
		while (dest_nelems--) {
			if (dest_vmids[dest_nelems] == VMID_HLOS)
				break;
		}

		if (dest_nelems == -1)
			set_each_page_of_sg(table, SECURE_PAGE_MAGIC);
		else
			set_each_page_of_sg(table, 0);
	}


	dma_unmap_single(qcom_secure_buffer_dev, dest_dma_addr,
			 dest_vm_copy_size, DMA_TO_DEVICE);
out_free_dest:
	kfree(dest_vm_copy);
out_unmap_source:
	dma_unmap_single(qcom_secure_buffer_dev, source_dma_addr,
			 source_vm_copy_size, DMA_TO_DEVICE);
out_free_source:
	kfree(source_vm_copy);
	return ret;
}
EXPORT_SYMBOL(hyp_assign_table);

int hyp_assign_phys(phys_addr_t addr, u64 size, u32 *source_vm_list,
			int source_nelems, int *dest_vmids,
			int *dest_perms, int dest_nelems)
{
	struct sg_table table;
	int ret;
	/*
	 * ═══ zijin v237：诊断 hyp_assign_phys 的失败点 ═══
	 *
	 * v235/v236 实测 SECURE_CARVEOUT 连续两轮失败，且 v236 已经把
	 * `subsys_initcall` 提到 `arch_initcall`（System.map 里
	 * `__initcall__kmod_secure_buffer__..._init3`）**仍未解决**。
	 * 所以要区分：
	 *   - `qcom_secure_buffer_dev == NULL`（probe 真的没跑）
	 *   - `sg_alloc_table()` 失败
	 *   - `hyp_assign_table()` 失败（里面走 qcom_scm_assign_mem_regions
	 *     → __qcom_scm_assign_mem，TZ 可能拒绝）
	 *
	 * 写 0x10A50 的独立诊断槽（`zj_sc_diag()`，定义在 init/zijin_diag.c）。
	 * 不用 slot 数组的 14/15：那两个被 dwc3-qcom.c:284 的 `14 + zj_i` 占用。
	 */
	extern void zj_sc_diag(unsigned int i, unsigned long v);

	/*
	 * ═══ zijin v252：验证「6.12 是否把 0x81800000（no-map）当可用内存」═══
	 *
	 * 【已完全排除的（v244~v252 四轮矩阵）】
	 *   - arginfo 决定错误码（7 ⟹ -2，6 ⟹ -5），但两种都不成功
	 *   - 内存来源（shmbridge / dma_alloc_coherent / kmalloc）**完全不影响**
	 *   - cache flush（有无）**完全不影响**
	 *   - 宏 / 结构体 / fnid / convention / VMID / ION flag / DT token 全部逐项一致
	 *   - ION initcall 级别两边都是 `subsys_initcall_sync`
	 *   - 6.12 跑的是 **5.4 的 DTB**（pack 脚本用 `boot_54_devmem.img` 作模板
	 *     只替换 kernel）⟹ DT 本身逐字节一致
	 *
	 * 【本轮唯一剩下的运行时差异】**6.12 解析同一份 DT 的方式可能不同**。
	 *   `cdsp_secure_heap@81800000` 带 `no-map`，正常应该：
	 *     - `memblock_is_region_reserved()` = 1（保留，不进线性映射）
	 *     - `memblock_is_region_free()`      = 0
	 *   如果 6.12 的 `of_reserved_mem`/`memblock` 没把它保留住，Linux 侧就
	 *   可能已经占用这块内存 ⟹ **TZ 侧对它的 ownership 认知与 HLOS 不一致**
	 *   ⟹ `MP_ASSIGN` 拒绝（-2 EINVAL_ARG）。
	 *
	 * 【判据】
	 *   slot18 `memblock_is_region_reserved` = 1 ⟹ 正常（no-map 生效）
	 *                                          = 0 ⟹ ★异常：6.12 没保留它
	 *   slot19 `memblock_is_region_memory`    = 0 ⟹ 正常（no-map 不进内存管理）
	 *                                          = 1 ⟹ ★异常：Linux 把它当普通内存
	 *   slot20 `src_sz`（补齐 v231~v252 从未记录的第 4 个参数，应 = 4）
	 *
	 * 【6.12 的 memblock API】`memblock_is_region_free` 在 6.12 已移除，
	 * 用 `memblock_is_region_memory` 代替；两个函数都返回 `bool`
	 * （5.4 的 `memblock_is_region_reserved` 也已是 bool）。
	 */
	{
		extern bool memblock_is_region_reserved(phys_addr_t base,
							phys_addr_t size);
		extern bool memblock_is_region_memory(phys_addr_t base,
						       phys_addr_t size);

		zj_sc_diag(18, (unsigned long)memblock_is_region_reserved(addr, size));
		zj_sc_diag(19, (unsigned long)memblock_is_region_memory(addr, size));
		zj_sc_diag(20, (unsigned long)(sizeof(*source_vm_list) * source_nelems));
	}

	if (!qcom_secure_buffer_dev) {
		zj_sc_diag(0, 0xDEAD0001UL);	/* dev 未赋值（probe 没跑） */
		return -EPROBE_DEFER;
	}
	zj_sc_diag(0, 0x600D0001UL);	/* dev 已就绪 */

	ret = sg_alloc_table(&table, 1, GFP_KERNEL);
	if (ret) {
		zj_sc_diag(1, 0xDEAD0000UL | (unsigned long)(-ret));
		return ret;
	}

	sg_set_page(table.sgl, phys_to_page(addr), size, 0);

	ret = hyp_assign_table(&table, source_vm_list, source_nelems,
			       dest_vmids, dest_perms, dest_nelems);
	/* 记 hyp_assign_table 的返回码（0=成功，负=TZ/SCM 拒绝） */
	zj_sc_diag(1, (unsigned long)(long)ret);

	sg_free_table(&table);
	return ret;
}
EXPORT_SYMBOL(hyp_assign_phys);

const char *msm_secure_vmid_to_string(int secure_vmid)
{
	switch (secure_vmid) {
	case VMID_HLOS:
		return "VMID_HLOS";
	case VMID_CP_TOUCH:
		return "VMID_CP_TOUCH";
	case VMID_CP_BITSTREAM:
		return "VMID_CP_BITSTREAM";
	case VMID_CP_PIXEL:
		return "VMID_CP_PIXEL";
	case VMID_CP_NON_PIXEL:
		return "VMID_CP_NON_PIXEL";
	case VMID_CP_CAMERA:
		return "VMID_CP_CAMERA";
	case VMID_HLOS_FREE:
		return "VMID_HLOS_FREE";
	case VMID_MSS_MSA:
		return "VMID_MSS_MSA";
	case VMID_MSS_NONMSA:
		return "VMID_MSS_NONMSA";
	case VMID_CP_SEC_DISPLAY:
		return "VMID_CP_SEC_DISPLAY";
	case VMID_CP_APP:
		return "VMID_CP_APP";
	case VMID_LPASS:
		return "VMID_LPASS";
	case VMID_WLAN:
		return "VMID_WLAN";
	case VMID_WLAN_CE:
		return "VMID_WLAN_CE";
	case VMID_CP_CAMERA_PREVIEW:
		return "VMID_CP_CAMERA_PREVIEW";
	case VMID_CP_SPSS_SP:
		return "VMID_CP_SPSS_SP";
	case VMID_CP_SPSS_SP_SHARED:
		return "VMID_CP_SPSS_SP_SHARED";
	case VMID_CP_SPSS_HLOS_SHARED:
		return "VMID_CP_SPSS_HLOS_SHARED";
	case VMID_ADSP_HEAP:
		return "VMID_ADSP_HEAP";
	case VMID_INVAL:
		return "VMID_INVAL";
	case VMID_NAV:
		return "VMID_NAV";
	default:
		return "Unknown VMID";
	}
}
EXPORT_SYMBOL(msm_secure_vmid_to_string);

u32 msm_secure_get_vmid_perms(u32 vmid)
{
	if (vmid == VMID_CP_SEC_DISPLAY || (vmid == VMID_CP_CAMERA_PREVIEW &&
					    vmid_cp_camera_preview_ro))
		return PERM_READ;
	else if (vmid == VMID_CP_CDSP)
		return PERM_READ | PERM_WRITE | PERM_EXEC;
	else
		return PERM_READ | PERM_WRITE;
}
EXPORT_SYMBOL(msm_secure_get_vmid_perms);

static int qcom_secure_buffer_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	int ret;

	if (IS_ENABLED(CONFIG_ARM64)) {
		/*
		 * ═══ zijin v252：改回 5.4 的 `DMA_BIT_MASK(64)` ═══
		 *
		 * 【5.4】`drivers/soc/qcom/secure_buffer.c:355`：
		 *     ret = dma_set_mask(dev, DMA_BIT_MASK(64));
		 *
		 * 【v242 为什么改成 32】当时误判「地址 > 4GB 是根因」，想用
		 *   `DMA_BIT_MASK(32)` 强制 `dma_alloc_coherent` 的 `dma_handle`
		 *   < 4GB。但 v242/v243/v244 三轮实测都证明**地址范围不是根因**
		 *   （压到 4GB 以下 a0 仍 -2），且 v249 已查明真根因是
		 *   6.12 的 `no-map` 用 `memblock_mark_nomap()` 而非 5.4 的
		 *   `memblock_remove()`（v252 已改回）。
		 *
		 * 【本轮】与 5.4 对齐改回 64 位。`qcom_secure_buffer_dev` 的
		 *   DMA mask 决定 `hyp_assign_table()` 里三块内存的
		 *   `dma_map_single()` 返回真实 PA 还是 IOVA。
		 *
		 * 【注】6.12 的 `DMA_BIT_MASK(n)` = `(((n)==64) ? ~0ULL : …)`
		 *   ⟹ `DMA_BIT_MASK(64)` 安全。
		 */
		ret = dma_set_mask(dev, DMA_BIT_MASK(64));
		if (ret)
			return ret;
	}

	qcom_secure_buffer_dev = dev;
	vmid_cp_camera_preview_ro = of_property_read_bool(dev->of_node,
					"qcom,vmid-cp-camera-preview-ro");
	return 0;
}

static const struct of_device_id qcom_secure_buffer_of_match[] = {
	{.compatible = "qcom,secure-buffer"},
	{}
};
MODULE_DEVICE_TABLE(of, qcom_secure_buffer_of_match);

static struct platform_driver qcom_secure_buffer_driver = {
	.probe = qcom_secure_buffer_probe,
	.driver = {
		.name = "qcom_secure_buffer",
		.of_match_table = qcom_secure_buffer_of_match,
	},
};

static int __init qcom_secure_buffer_init(void)
{
	return platform_driver_register(&qcom_secure_buffer_driver);
}
/*
 * ═══ zijin v235：subsys_initcall → arch_initcall ═══
 *
 * 【v235 实测】移植后 SECURE_CARVEOUT heap（id=32768）**仍然创建失败**
 * （0x10A00 槽 2 结果=3 / 原因码=4），尽管 `hyp_assign_phys` 已经是真实现
 * （System.map 里 `T hyp_assign_phys`）。
 *
 * 【根因】时序：
 *   - `qcom_secure_buffer_init()` 原来是 `subsys_initcall`（级别 4）；
 *   - ION 是 `subsys_initcall_sync`（级别 4s，同级但**更晚**）；
 *   - `hyp_assign_phys()` 开头是 `if (!qcom_secure_buffer_dev) return -EPROBE_DEFER;`
 *     ⟹ ION probe 时 `qcom_secure_buffer_probe()` 可能还没跑
 *     ⟹ `qcom_secure_buffer_dev == NULL` ⟹ **返回 -EPROBE_DEFER**
 *     ⟹ `ion_sc_get_dt_token()` 失败 ⟹ `ion_sc_add_child()` 失败
 *     ⟹ `ion_secure_carveout_heap_create()` 失败。
 *
 * 【修法】提到 `arch_initcall`（级别 3，早于所有 subsys_initcall），
 * 保证 `qcom_secure_buffer_dev` 在 ION probe 之前就赋值。
 * DT 节点 `/soc/qcom-secure-buffer` 已在（6.12 与 5.4 共用 dtb_idx=13）。
 */
arch_initcall(qcom_secure_buffer_init);

static void __exit qcom_secure_buffer_exit(void)
{
	return platform_driver_unregister(&qcom_secure_buffer_driver);
}
module_exit(qcom_secure_buffer_exit);

MODULE_LICENSE("GPL v2");
