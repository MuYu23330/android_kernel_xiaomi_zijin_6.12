// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2015,2019 The Linux Foundation. All rights reserved.
 */

#include <linux/cleanup.h>
#include <linux/io.h>
#include <linux/errno.h>
#include <linux/delay.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/types.h>
#include <linux/firmware/qcom/qcom_scm.h>
#include <linux/firmware/qcom/qcom_tzmem.h>
#include <linux/arm-smccc.h>
#include <linux/dma-mapping.h>
#include <linux/qtee_shmbridge.h>	/* zijin v228 */

#include "qcom_scm.h"

/**
 * struct arm_smccc_args
 * @args:	The array of values used in registers in smc instruction
 */
struct arm_smccc_args {
	unsigned long args[8];
};

static DEFINE_MUTEX(qcom_scm_lock);

#define QCOM_SCM_EBUSY_WAIT_MS 30
#define QCOM_SCM_EBUSY_MAX_RETRY 20

#define SCM_SMC_N_REG_ARGS	4
#define SCM_SMC_FIRST_EXT_IDX	(SCM_SMC_N_REG_ARGS - 1)
#define SCM_SMC_N_EXT_ARGS	(MAX_QCOM_SCM_ARGS - SCM_SMC_N_REG_ARGS + 1)
#define SCM_SMC_FIRST_REG_IDX	2
#define SCM_SMC_LAST_REG_IDX	(SCM_SMC_FIRST_REG_IDX + SCM_SMC_N_REG_ARGS - 1)

static void __scm_smc_do_quirk(const struct arm_smccc_args *smc,
			       struct arm_smccc_res *res)
{
	unsigned long a0 = smc->args[0];
	struct arm_smccc_quirk quirk = { .id = ARM_SMCCC_QUIRK_QCOM_A6 };

	quirk.state.a6 = 0;

	do {
		arm_smccc_smc_quirk(a0, smc->args[1], smc->args[2],
				    smc->args[3], smc->args[4], smc->args[5],
				    quirk.state.a6, smc->args[7], res, &quirk);

		if (res->a0 == QCOM_SCM_INTERRUPTED)
			a0 = res->a0;

	} while (res->a0 == QCOM_SCM_INTERRUPTED);
}

static void fill_wq_resume_args(struct arm_smccc_args *resume, u32 smc_call_ctx)
{
	memset(resume->args, 0, sizeof(resume->args[0]) * ARRAY_SIZE(resume->args));

	resume->args[0] = ARM_SMCCC_CALL_VAL(ARM_SMCCC_STD_CALL,
					ARM_SMCCC_SMC_64, ARM_SMCCC_OWNER_SIP,
					SCM_SMC_FNID(QCOM_SCM_SVC_WAITQ, QCOM_SCM_WAITQ_RESUME));

	resume->args[1] = QCOM_SCM_ARGS(1);

	resume->args[2] = smc_call_ctx;
}

int scm_get_wq_ctx(u32 *wq_ctx, u32 *flags, u32 *more_pending)
{
	int ret;
	struct arm_smccc_res get_wq_res;
	struct arm_smccc_args get_wq_ctx = {0};

	get_wq_ctx.args[0] = ARM_SMCCC_CALL_VAL(ARM_SMCCC_FAST_CALL,
				ARM_SMCCC_SMC_64, ARM_SMCCC_OWNER_SIP,
				SCM_SMC_FNID(QCOM_SCM_SVC_WAITQ, QCOM_SCM_WAITQ_GET_WQ_CTX));

	/* Guaranteed to return only success or error, no WAITQ_* */
	__scm_smc_do_quirk(&get_wq_ctx, &get_wq_res);
	ret = get_wq_res.a0;
	if (ret)
		return ret;

	*wq_ctx = get_wq_res.a1;
	*flags  = get_wq_res.a2;
	*more_pending = get_wq_res.a3;

	return 0;
}

static int __scm_smc_do_quirk_handle_waitq(struct device *dev, struct arm_smccc_args *waitq,
					   struct arm_smccc_res *res)
{
	int ret;
	u32 wq_ctx, smc_call_ctx;
	struct arm_smccc_args resume;
	struct arm_smccc_args *smc = waitq;

	do {
		__scm_smc_do_quirk(smc, res);

		if (res->a0 == QCOM_SCM_WAITQ_SLEEP) {
			wq_ctx = res->a1;
			smc_call_ctx = res->a2;

			ret = qcom_scm_wait_for_wq_completion(wq_ctx);
			if (ret)
				return ret;

			fill_wq_resume_args(&resume, smc_call_ctx);
			smc = &resume;
		}
	} while (res->a0 == QCOM_SCM_WAITQ_SLEEP);

	return 0;
}

static int __scm_smc_do(struct device *dev, struct arm_smccc_args *smc,
			struct arm_smccc_res *res, bool atomic)
{
	int ret, retry_count = 0;

	if (atomic) {
		__scm_smc_do_quirk(smc, res);
		return 0;
	}

	do {
		mutex_lock(&qcom_scm_lock);

		ret = __scm_smc_do_quirk_handle_waitq(dev, smc, res);

		mutex_unlock(&qcom_scm_lock);

		if (ret)
			return ret;

		if (res->a0 == QCOM_SCM_V2_EBUSY) {
			if (retry_count++ > QCOM_SCM_EBUSY_MAX_RETRY)
				break;
			msleep(QCOM_SCM_EBUSY_WAIT_MS);
		}
	}  while (res->a0 == QCOM_SCM_V2_EBUSY);

	return 0;
}


int __scm_smc_call(struct device *dev, const struct qcom_scm_desc *desc,
		   enum qcom_scm_convention qcom_convention,
		   struct qcom_scm_res *res, bool atomic)
{
	struct qcom_tzmem_pool *mempool = qcom_scm_get_tzmem_pool();
	int arglen = desc->arginfo & 0xf;
	int i, ret;
	void *args_virt = NULL;
	phys_addr_t args_phys = 0;
	int args_kind = 0;	/* 1=shmbridge 2=tzmem 3=kzalloc 4=dma_map_single(v240) */
	size_t alloc_len_kept = 0;	/* v240：dma_unmap_single 要用 */
	struct qtee_shm zshm = {0};
	gfp_t flag = atomic ? GFP_ATOMIC : GFP_KERNEL;
	u32 smccc_call_type = atomic ? ARM_SMCCC_FAST_CALL : ARM_SMCCC_STD_CALL;
	u32 qcom_smccc_convention = (qcom_convention == SMC_CONVENTION_ARM_32) ?
				    ARM_SMCCC_SMC_32 : ARM_SMCCC_SMC_64;
	struct arm_smccc_res smc_res;
	struct arm_smccc_args smc = {0};

	smc.args[0] = ARM_SMCCC_CALL_VAL(
		smccc_call_type,
		qcom_smccc_convention,
		desc->owner,
		SCM_SMC_FNID(desc->svc, desc->cmd));
	smc.args[1] = desc->arginfo;
	for (i = 0; i < SCM_SMC_N_REG_ARGS; i++)
		smc.args[i + SCM_SMC_FIRST_REG_IDX] = desc->args[i];

	if (unlikely(arglen > SCM_SMC_N_REG_ARGS)) {
		size_t alloc_len = SCM_SMC_N_EXT_ARGS * sizeof(u64);

		alloc_len_kept = alloc_len;

		/*
		 * ═══ zijin v252：MP_ASSIGN 的扩展参数区回归 5.4 的
		 *     `kzalloc` + `dma_map_single(dev, …, DMA_TO_DEVICE)` ═══
		 *
		 * 【v252 实测（决定性）】arginfo 从 7 改 6 后，
		 *   slot10 a0 从 **-2 (EINVAL_ARG)** 变成 **-5 (QCOM_SCM_ENOMEM)**
		 *   ⟹ 12 轮以来第一次错误码改变，TZ 已经接受参数格式，
		 *     失败点推进到「TZ 侧内存不够」。
		 *
		 * 【本轮假设】ENOMEM 来自 **v228/v244 的 shmbridge 扩展参数区
		 *   从未做 cache flush**：
		 *   `include/linux/qtee_shmbridge.h:80-84` 明确要求
		 *     "This will allocate a **cached** buffer, so after a client
		 *      allocates a bridge buffer, it need to first **flush cache
		 *      with qtee_shmbridge_flush_shm_buf** before invoke scm_call
		 *      to TZ"
		 *   而 v228/v244 改用 shmbridge 后 **从未调用
		 *   `qtee_shmbridge_flush_shm_buf()`**（grep 确认该函数只在
		 *   drivers/misc/qseecom.c 里被调用，本文件零命中）。
		 *   ⟹ TZ 读到 ext[] 里的**旧 cache 数据**（src_sz / dest /
		 *     dest_sz 全是垃圾）⟹ 按垃圾大小分配 ⟹ **ENOMEM**。
		 *
		 * 【5.4 为什么不需要显式 flush】5.4 的
		 *     shm.vaddr = kzalloc(alloc_len, flag);
		 *     shm.paddr = dma_map_single(dev, shm.vaddr, alloc_len,
		 *                                DMA_TO_DEVICE);
		 *   `dma_map_single(DMA_TO_DEVICE)` **本身就做 cache clean**。
		 *
		 * 【本轮】MP_ASSIGN 走 5.4 的 `kzalloc` + `dma_map_single`
		 *   （与本轮 secure_buffer.c 三块的回归一致），
		 *   **其余调用仍走 v228 的 shmbridge**（v228 实测让 gatekeeper
		 *   崩溃 42→0，不能破坏）。
		 */
		if (desc->svc == QCOM_SCM_SVC_MP &&
		    desc->cmd == QCOM_SCM_MP_ASSIGN) {
			/*
			 * ═══ zijin v252：MP_ASSIGN 走 6.12 上游原生的
			 *     `qcom_tzmem`（真实 PA + TZ 可访问）═══
			 *
			 * 【v252 实测（决定性）】
			 *   补回 5.4 的 `dma_set_mask_and_coherent(64)` 后
			 *   **args_phys 从 `0xDB701800`（3.4GB）变成 `0x015A0080`（21.6MB）**
			 *   ⟹ DMA mask 改动确实生效了，但 **slot10 a0 仍 = -2**。
			 *
			 *   `0x015A0080` 只有 21.6MB，**不像真实物理地址，更像 IOMMU 的 IOVA**。
			 *   【5.4 侧实测】`/sys/kernel/iommu_groups/` 下各组的
			 *   `devices/` 里 grep `scm` = **0 条** ⟹ 5.4 的 `qcom,scm`
			 *   设备**不在任何 IOMMU 组里** ⟹ 5.4 的 `dma_map_single()`
			 *   返回**真实 PA** ⟹ TZ 能读到正确内容。
			 *   而 6.12 上 `dma_map_single(dev, …)` 可能返回 IOVA
			 *   ⟹ TZ 读到错误内容 ⟹ **a0 = -2 (EINVAL_ARG)**。
			 *
			 * 【6.12 上游的原生机制】`qcom_scm_probe()`（qcom_scm.c:2092-2111）
			 *   会做 `of_reserved_mem_device_init()` + `qcom_tzmem_enable()`
			 *   + `devm_qcom_tzmem_pool_new()`，建出**专门给 TZ 传参的内存池**，
			 *   `qcom_tzmem_to_phys()` 返回**真实物理地址**。
			 *   这正对应 K70 移植图说的
			 *   「`qtee_shmbridge` → `mm-buf` → `gen_pool` + GFP_DMA32」。
			 *
			 * 【v246~v252 为什么没走这条】v246 给 MP_ASSIGN 加的特判是
			 *   `kzalloc + dma_map_single`（args_kind=4），把 mempool 分支
			 *   挤到了最后 ⟹ **`qcom_tzmem_alloc`（args_kind=2）从未被测过**。
			 *
			 * 【判据】slot10 a0 应从 -2 → **0**；slot14 低32 `args_phys`
			 *   应变成 `qcom_tzmem` 池的地址；slot2 `0x4` → `0x600D`；
			 *   ION 8+1 → **9 建成 0 失败**。
			 */
			if (mempool) {
				args_virt = qcom_tzmem_alloc(mempool, alloc_len, flag);
				if (!args_virt)
					return -ENOMEM;
				args_phys = qcom_tzmem_to_phys(args_virt);
				args_kind = 2;
			} else {
				/* 兜底：kzalloc + virt_to_phys（真实 PA，不用 dma_map_single） */
				args_virt = kzalloc(alloc_len, flag);
				if (!args_virt)
					return -ENOMEM;
				args_phys = virt_to_phys(args_virt);
				args_kind = 3;
			}
		} else if (qtee_shmbridge_is_enabled()) {
			ret = qtee_shmbridge_allocate_shm(alloc_len, &zshm);
			if (ret)
				return ret;
			args_virt = zshm.vaddr;
			args_phys = zshm.paddr;
			args_kind = 1;
		} else if (dev) {
			/* 5.4 的做法：kzalloc + dma_map_single(dev, …) */
			args_virt = kzalloc(alloc_len, flag);
			if (!args_virt)
				return -ENOMEM;
			args_phys = dma_map_single(dev, args_virt, alloc_len,
						   DMA_TO_DEVICE);
			if (dma_mapping_error(dev, args_phys)) {
				kfree(args_virt);
				return -ENOMEM;
			}
			args_kind = 4;	/* v240：dma_map_single 路径 */
		} else if (mempool) {
			args_virt = qcom_tzmem_alloc(mempool, alloc_len, flag);
			if (!args_virt)
				return -ENOMEM;
			args_phys = qcom_tzmem_to_phys(args_virt);
			args_kind = 2;
		} else {
			/* 6.12 上游没有 tzmem pool 时直接 return -EINVAL；这里给个兜底 */
			args_virt = kzalloc(alloc_len, flag);
			if (!args_virt)
				return -ENOMEM;
			args_phys = virt_to_phys(args_virt);
			args_kind = 3;
		}

		if (qcom_smccc_convention == ARM_SMCCC_SMC_32) {
			__le32 *args = args_virt;

			for (i = 0; i < SCM_SMC_N_EXT_ARGS; i++)
				args[i] = cpu_to_le32(desc->args[i +
						      SCM_SMC_FIRST_EXT_IDX]);
		} else {
			__le64 *args = args_virt;

			for (i = 0; i < SCM_SMC_N_EXT_ARGS; i++)
				args[i] = cpu_to_le64(desc->args[i +
						      SCM_SMC_FIRST_EXT_IDX]);
		}

		/*
		 * ★v252：shmbridge 的扩展参数区**必须** flush cache。
		 *
		 * `include/linux/qtee_shmbridge.h:80-84` 明确要求：
		 *   "This will allocate a **cached** buffer, so after a client
		 *    allocates a bridge buffer, it need to first **flush cache
		 *    with qtee_shmbridge_flush_shm_buf** before invoke scm_call
		 *    to TZ, and then invalidate cache with
		 *    qtee_shmbridge_inv_shm_buf after scm_call return."
		 *
		 * v228 把扩展参数区从 5.4 的 `kzalloc + dma_map_single`（后者
		 * 天然做 cache clean）改成 `qtee_shmbridge_allocate_shm()` 后
		 * **从未调用 flush**，而 qseecom 每次用自己的 shmbridge 都调
		 * （drivers/misc/qseecom.c 有 20 处调用）。
		 *
		 * 【v246 实测的回归证据】`v246.bin` 的 ULOG 第 41 行：
		 *   `QSEECOM: __qseecom_send_cmd: scm_call() failed with err: -22
		 *    (app_id = 15)`
		 * 而 **5.4 侧实测 `dmesg | grep -c "scm_call() failed"` = 0**。
		 * qseecom 的 `TZ_APP_QSAPP_SEND_DATA_ID` 用 5 个参数 ⟹ **走扩展
		 * 参数区** ⟹ 正好命中这个缺失 flush 的分支。
		 */
		if (args_kind == 1)
			qtee_shmbridge_flush_shm_buf(&zshm);

		smc.args[SCM_SMC_LAST_REG_IDX] = args_phys;
	}

	ret = __scm_smc_do(dev, &smc, &smc_res, atomic);

	/* ★v252：调用返回后 invalidate（头文件要求的第二步） */
	if (args_kind == 1)
		qtee_shmbridge_inv_shm_buf(&zshm);

	if (args_virt) {
		if (args_kind == 1)
			qtee_shmbridge_free_shm(&zshm);
		else if (args_kind == 2)
			qcom_tzmem_free(args_virt);
		else if (args_kind == 4) {
			/* zijin v240：与 dma_map_single 配对释放 */
			dma_unmap_single(dev, args_phys, alloc_len_kept,
					 DMA_TO_DEVICE);
			kfree(args_virt);
		} else
			kfree(args_virt);
	}

	if (ret)
		return ret;

	/*
	 * ═══ zijin v241：记录 a0 原始值 + 全部 smc.args ═══
	 *
	 * 【v240 实验失败】把 `QCOM_SCM_MP_ASSIGN` 单独改回 5.4 的
	 * `kzalloc + dma_map_single(dev, …)` 路径后，**仍然是 -22**
	 * ⟹ v228 的 shmbridge 改动**不是**回归源。
	 *
	 * 【已知事实（v238/v239 实测）】
	 *   - `qcom_scm_remap_error` 两边**逐字一致**（-1→-EIO / -2,-3→-EINVAL /
	 *     -4→-EOPNOTSUPP / QCOM_SCM_ENOMEM / QCOM_SCM_V2_EBUSY）
	 *   - 错误码常量也一致（EINVAL_ARG=-2 / EINVAL_ADDR=-3 / ERROR=-1 / EOPNOTSUPP=-4）
	 *   - convention = ARM_64 ✓  base/size = 0x81800000 / 0x1E00000 ✓ 与 5.4 一致
	 *   - 5.4 的 `__qcom_scm_assign_mem` 与 6.12 逐字一致
	 *
	 * ⟹ 只剩两种可能：
	 *   (1) a0 是**未列入 remap 表的未知码**（默认 `return -EINVAL`）
	 *   (2) a0 = -2/-3（EINVAL_ARG/ADDR），说明某个 args[] TZ 不认
	 *
	 * 【本轮】slot10 = a0 原始值；slot11..13 = smc.args[0..7] 的折叠
	 * （每 2 个 u64 压成 1 个：低 32 位 = args[2k] 的低 32，高 32 位 = args[2k+1] 的低 32）
	 * 这样能看出哪个参数是异常值（比如地址超出 4GB）。
	 */
	if (desc->svc == QCOM_SCM_SVC_MP && desc->cmd == QCOM_SCM_MP_ASSIGN) {
		extern void zj_sc_diag(unsigned int i, unsigned long v);

		zj_sc_diag(10, (unsigned long)smc_res.a0);
		/* TZ 要读的三块内存的**完整 64 位**地址（最可疑） */
		zj_sc_diag(11, smc.args[2]);	/* args[0] = mem_region（描述符数组）*/
		zj_sc_diag(12, smc.args[4]);	/* args[2] = src（source_vm_copy）*/
		zj_sc_diag(13, smc.args[6]);	/* args[4] = dest（dest_vm_copy）*/
		/* 三个 size：mem_sz / src_sz / dest_sz（都应是 16/4/24 之类的小值）*/
		zj_sc_diag(14, ((smc.args[3] & 0xffffffffUL) << 32) |
				    (smc.args[5] & 0xffffffffUL));
		zj_sc_diag(15, smc.args[7]);	/* args[5] = dest_sz */
	}

	if (res) {
		res->result[0] = smc_res.a1;
		res->result[1] = smc_res.a2;
		res->result[2] = smc_res.a3;
	}

	return (long)smc_res.a0 ? qcom_scm_remap_error(smc_res.a0) : 0;

}
