// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2017-2021, The Linux Foundation. All rights reserved.
 */

#include <linux/err.h>

/*
 * ═══ zijin v232：ION heap 创建统计（v231 判据作废后重做）═══
 *
 * 【背景】v229/v230 实测 `vendor.qti.hardware.display.composer` 与
 * `vendor.camera-provider-2-4` 双双 SIGSEGV。v231 取证时在 5.4 上抓到硬基准：
 *   lsof /dev/ion ⟹ composer-servic 1 个 + provider@2.4-se 2 个 + surfaceflinger 2 个
 *                    + qseecomd 9 个 + system_server 3 个（共 39 个 fd）
 * ⟹ **这两个崩溃进程都在用 /dev/ion**，「ION heap 没建全」是头号嫌疑。
 * 5.4 DT 的 /soc/qcom,ion 声明 **9 个 heap**（@3/@5/@19/@26/@27 = DMA(CMA)、
 * @10 = HYP_CMA、@9 = SYSTEM_SECURE、@14 = SECURE_CARVEOUT、@25 = MSM_SYSTEM）。
 *
 * 【v231 为什么白跑（§49.7，已实测确认）】
 *  ① key246/247/248 **全部已被 dwc3 监视器占用**（core.c:2886 bound iter /
 *     :2855 ev0 / :2856 ev1），而 msm_ion 是 subsys_initcall_sync（早）、
 *     zj_mon_work 是 dwc3 probe 后 2s 起每 2s 一拍共 60 拍（晚）⟹ 必被覆盖。
 *     v231 实测 key246=1，两种解释（dwc3 bound iter=1 / ION 后置自增需 2 次失败）
 *     都成立，**无法区分**。
 *  ② `zj_fix3(246, zj_ion_fail++)` 是**后置**自增 ⟹ 读回 = 实际次数 − 1，
 *     1 次失败写入 0（看着像"没失败"）。
 *
 * 【v232 修法】
 *  ① 换到 **key190/191/222**：本轮脚本普查 FIX3 全树字面 key 后，
 *     扣除表达式区（dpu_kms 29+i/34+i i<5、96+n/104+n/112+n n<8、
 *     arm-smmu 120..127、dpu_encoder base+0..3 base∈{176,180}）后，
 *     >119 的空闲 key 只剩 **190 / 191 / 222**（key255 是签名，不能用）。
 *     **必须 > 119**：`msm_mdss.c:496` 每轮启动都会 `for (zk=0; zk<=119; zk++) zj_fix3(zk,0)`
 *     把 0..119 整段清零，ION 写在 subsys_initcall_sync（早于 mdss probe）会被抹掉。
 *  ② 改**前置**自增 ⟹ 读回值 = 实际次数（1 次失败写 1，0 才是"没失败"）。
 *  ③ 额外加 key222 记 `pdata->nr`（DT 声明数）与 probe 返回值，
 *     这样"DT 声明 9 个、实际建成几个"能一次判读。
 */
static unsigned int zj_ion_ok, zj_ion_fail;
/*
 * zijin v234：只留 DT 声明数一个 FIX3 key；逐 heap 明细改到 0x10A00 独立槽区
 * （v233 的聚合编码实测自相矛盾：cma_null=2 > 成功数 1，已弃用）。
 */
#define ZJ_ION_KEY_DECL		222U
/* v234：每 heap 独立诊断槽（实现在 init/zijin_diag.c） */
extern void zj_ion_diag(unsigned int i, unsigned int id, unsigned int type,
			unsigned int result, unsigned int reason,
			const char *name);
#include <linux/debugfs.h>
#include <linux/file.h>
#include <linux/io.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/of_platform.h>
#include <linux/of_reserved_mem.h>
#include <linux/of_address.h>
#include <linux/cma.h>
#include <linux/cma.h>
#include <linux/msm_ion.h>
#include "msm_ion_priv.h"

#define ION_COMPAT_STR	"qcom,msm-ion"
#define ION_NOT_READY 0
#define ION_INIT_FAILURE 1
#define ION_READY 2

#ifdef CONFIG_PANIC_ON_MSM_ION_HEAPS_FAILURE
#define MSM_ION_WARN(fmt...) panic(fmt)
#else /* CONFIG_PANIC_ON_MSM_ION_HEAPS_FAILURE */
#define MSM_ION_WARN(fmt...) WARN(1, fmt)
#endif /* CONFIG_PANIC_ON_MSM_ION_HEAPS_FAILURE */

static int num_heaps;
static int status = ION_NOT_READY;
static struct ion_heap **heaps;

struct ion_heap_desc {
	unsigned int id;
	enum ion_heap_type type;
	const char *name;
};

static struct ion_heap_desc ion_heap_meta[] = {
	{
		.id	= ION_SYSTEM_HEAP_ID,
		.name	= ION_SYSTEM_HEAP_NAME,
	},
	{
		.id	= ION_SECURE_HEAP_ID,
		.name	= ION_SECURE_HEAP_NAME,
	},
	{
		.id	= ION_CP_MM_HEAP_ID,
		.name	= ION_MM_HEAP_NAME,
	},
	{
		.id	= ION_USER_CONTIG_HEAP_ID,
		.name	= ION_USER_CONTIG_HEAP_NAME,
	},
	{
		.id	= ION_QSECOM_HEAP_ID,
		.name	= ION_QSECOM_HEAP_NAME,
	},
	{
		.id	= ION_QSECOM_TA_HEAP_ID,
		.name	= ION_QSECOM_TA_HEAP_NAME,
	},
	{
		.id	= ION_SPSS_HEAP_ID,
		.name	= ION_SPSS_HEAP_NAME,
	},
	{
		.id	= ION_ADSP_HEAP_ID,
		.name	= ION_ADSP_HEAP_NAME,
	},
	{
		.id	= ION_SECURE_DISPLAY_HEAP_ID,
		.name	= ION_SECURE_DISPLAY_HEAP_NAME,
	},
	{
		.id     = ION_AUDIO_HEAP_ID,
		.name   = ION_AUDIO_HEAP_NAME,
	},
	{
		.id	= ION_SECURE_CARVEOUT_HEAP_ID,
		.name	= ION_SECURE_CARVEOUT_HEAP_NAME,
	},
	{
		.id	= ION_TUI_CARVEOUT_HEAP_ID,
		.name	= ION_TUI_CARVEOUT_HEAP_NAME,
	},
	{
		.id	= ION_DISPLAY_HEAP_ID,
		.name	= ION_DISPLAY_HEAP_NAME,
	},
	{
		.id	= ION_AUDIO_ML_HEAP_ID,
		.name	= ION_AUDIO_ML_HEAP_NAME,
	},
	{
		.id	= ION_AUDIO_CARVEOUT_HEAP_ID,
		.name	= ION_AUDIO_CARVEOUT_HEAP_NAME,
	},
};

#define MAKE_HEAP_TYPE_MAPPING(h) { .name = #h, \
			.heap_type = ION_HEAP_TYPE_##h, }

static struct heap_types_info {
	const char *name;
	int heap_type;
} heap_types_info[] = {
	MAKE_HEAP_TYPE_MAPPING(MSM_SYSTEM),
	MAKE_HEAP_TYPE_MAPPING(MSM_CARVEOUT),
	MAKE_HEAP_TYPE_MAPPING(SECURE_CARVEOUT),
	MAKE_HEAP_TYPE_MAPPING(DMA),
	MAKE_HEAP_TYPE_MAPPING(SYSTEM_SECURE),
	MAKE_HEAP_TYPE_MAPPING(HYP_CMA),
};

static int msm_ion_debug_heap_show(struct seq_file *s, void *unused)
{
	struct msm_ion_heap *msm_heap = s->private;

	if (msm_heap && msm_heap->msm_heap_ops &&
	    msm_heap->msm_heap_ops->debug_show)
		msm_heap->msm_heap_ops->debug_show(&msm_heap->ion_heap, s,
						   unused);

	return 0;
}

static int msm_ion_debug_heap_open(struct inode *inode, struct file *file)
{
	return single_open(file, msm_ion_debug_heap_show, inode->i_private);
}

static const struct file_operations msm_ion_debug_heap_fops = {
	.open = msm_ion_debug_heap_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = single_release,
};

static void msm_ion_debugfs_create_file(struct msm_ion_heap *msm_heap)
{
	char debug_name[64];
	struct dentry *debugfs_root;
	struct ion_heap *heap;

	if (msm_heap && msm_heap->msm_heap_ops &&
	    msm_heap->msm_heap_ops->debug_show &&
	    msm_heap->ion_heap.debugfs_dir) {
		heap = &msm_heap->ion_heap;
		debugfs_root = heap->debugfs_dir;
		scnprintf(debug_name, 64, "%s_stats", heap->name);
		if (!debugfs_create_file(debug_name, 0664, debugfs_root,
					 msm_heap, &msm_ion_debug_heap_fops))
			dev_err(msm_heap->dev,
				"Failed to create %s debugfs entry\n",
				debug_name);
	}
}

static struct ion_heap *ion_heap_create(struct ion_platform_heap *heap_data)
{
	struct ion_heap *heap = NULL;
	int heap_type = heap_data->type;
	/*
	 * ═══ zijin v233：逐 heap 精确诊断 ═══
	 *
	 * v232 实测：DT 声明 9 个 heap（key222=9）、只建成 1 个（key191=1）、
	 * 失败 8 个（key190=8）。但 v232 的判据**只能给计数**，无法回答
	 * "哪个 heap、为什么失败"，且 kwlog 已滚动、pr_err 看不到。
	 *
	 * 排查已知（v232 逐行核对）：
	 *  - `msm_ion_parse_dt()` 里 `msm_ion_get_heap_dt_data()` 失败会
	 *    `goto free_heaps` ⟹ 整个 probe 失败。但 key222=9 说明 parse_dt
	 *    **成功**了 ⟹ `init_reserved_memory()` 对 6 个 CMA heap 都返回了 0
	 *    ⟹ `of_reserved_mem_lookup()` **找到了** rmem（6.12 与 5.4 共用
	 *    同一份 DTB，dtb_idx=13，reserved-memory 节点本来就在）。
	 *  - `ion_cma_heap_create()` / `ion_cma_secure_heap_create()`
	 *    （ion_cma_heap.c:183/253）只做 kzalloc + `cma = dev->cma_area`，
	 *    **不检查 cma_area 是否为 NULL，永远返回成功** ⟹ 5 个 DMA + 1 个
	 *    HYP_CMA **不应该在这里失败**。
	 *  - 真正会失败的是另外三个：
	 *      `ion_msm_system_heap_create()`（MSM_SYSTEM，@25）
	 *      `ion_system_secure_heap_create()`（SYSTEM_SECURE，@9）——
	 *          要求 `get_ion_heap(ION_SYSTEM_HEAP_ID)` 非空，**顺序依赖**：
	 *          system heap 必须先建好，否则 `pr_err("Sys heap missing…")`
	 *      `ion_secure_carveout_heap_create()`（SECURE_CARVEOUT，@14）——
	 *          要遍历 `dev->of_node` 的子节点建 child pool
	 *
	 * ⟹ 8 个失败里至少有几个是**非 CMA 原因**（顺序/子节点），不能一概归给 CMA。
	 * 所以这里把每个 heap 的 (id, type, 结果) 编码进 FIX3，v233 就能逐个判读。
	 *
	 * 编码：key190 的高 32 位存"失败原因码"，低 32 位存失败计数。
	 *   原因码：1=kzalloc/ENOMEM 2=cma_area 为 NULL 3=sys heap 缺失
	 *           4=carveout child pool 失败 5=未知/其它 6=type 不认识
	 */
	long zj_reason = 0;
	struct device *zj_dev = (struct device *)heap_data->priv;

	switch (heap_type) {
	case ION_HEAP_TYPE_MSM_SYSTEM:
		heap = ion_msm_system_heap_create(heap_data);
		break;
	case ION_HEAP_TYPE_MSM_CARVEOUT:
		heap = ion_carveout_heap_create(heap_data);
		break;
#ifdef CONFIG_CMA
	case ION_HEAP_TYPE_DMA:
		heap = ion_cma_heap_create(heap_data);
		/* v233：cma_area 为 NULL 时上游不报错，这里补记（不是失败） */
		if (!IS_ERR_OR_NULL(heap) && zj_dev && !zj_dev->cma_area)
			zj_reason = 2;
		break;
	case (enum ion_heap_type)ION_HEAP_TYPE_HYP_CMA:
		heap = ion_cma_secure_heap_create(heap_data);
		if (!IS_ERR_OR_NULL(heap) && zj_dev && !zj_dev->cma_area)
			zj_reason = 2;
		break;
#endif
	case (enum ion_heap_type)ION_HEAP_TYPE_SYSTEM_SECURE:
		if (!get_ion_heap(ION_SYSTEM_HEAP_ID))
			zj_reason = 3;	/* sys heap 还没建好（顺序依赖） */
		heap = ion_system_secure_heap_create(heap_data);
		break;
	case (enum ion_heap_type)ION_HEAP_TYPE_SECURE_CARVEOUT:
		heap = ion_secure_carveout_heap_create(heap_data);
		if (IS_ERR_OR_NULL(heap))
			zj_reason = 4;
		break;
	default:
		pr_err("%s: Invalid heap type %d\n", __func__,
		       heap_data->type);
		return ERR_PTR(-EINVAL);
	}

	if (IS_ERR_OR_NULL(heap)) {
		pr_err("%s: error creating heap %s type %d base %pa size %zu\n",
		       __func__, heap_data->name, heap_data->type,
		       &heap_data->base, heap_data->size);
		if (!zj_reason)
			zj_reason = 5;
		heap_data->zj_fail_reason = zj_reason;
		return ERR_PTR(-EINVAL);
	}

	/* v233：建成了，但 cma_area 是 NULL ⟹ 运行时分配必崩（composer 就是这么挂的） */
	heap_data->zj_fail_reason = zj_reason;
	heap->name = heap_data->name;
	heap->id = heap_data->id;
	return heap;
}

struct device *msm_ion_heap_device(struct ion_heap *heap)
{
	if (!heap)
		return ERR_PTR(-EINVAL);

	if (status == ION_NOT_READY)
		return ERR_PTR(-EPROBE_DEFER);
	else if (status == ION_INIT_FAILURE)
		return ERR_PTR(-ENODEV);

	return to_msm_ion_heap(heap)->dev;
}

static struct ion_heap *ion_heap_by_id(int heap_id)
{
	struct ion_heap *heap;

	if (status == ION_NOT_READY)
		return ERR_PTR(-EPROBE_DEFER);
	else if (status == ION_INIT_FAILURE)
		return ERR_PTR(-ENODEV);

	heap = get_ion_heap(heap_id);
	if (!heap)
		return ERR_PTR(-EINVAL);
	return heap;
}

struct device *msm_ion_heap_device_by_id(int heap_id)
{
	struct ion_heap *heap;

	heap = ion_heap_by_id(heap_id);
	if (IS_ERR(heap))
		return ERR_CAST(heap);

	return to_msm_ion_heap(heap)->dev;
}
EXPORT_SYMBOL(msm_ion_heap_device_by_id);

bool msm_ion_heap_is_secure(int heap_id)
{
	struct ion_heap *heap = ion_heap_by_id(heap_id);

	if (IS_ERR(heap) ||
	    !(heap->type == (enum ion_heap_type)ION_HEAP_TYPE_SECURE_CARVEOUT ||
	      heap->type == (enum ion_heap_type)ION_HEAP_TYPE_SYSTEM_SECURE ||
	      heap->type == (enum ion_heap_type)ION_HEAP_TYPE_HYP_CMA))
		return false;

	return true;
}
EXPORT_SYMBOL(msm_ion_heap_is_secure);

int msm_ion_heap_prefetch(int heap_id, struct ion_prefetch_region *regions,
			  int nr_regions)
{
	struct ion_heap *heap = ion_heap_by_id(heap_id);
	struct msm_ion_heap *msm_heap;

	if (IS_ERR(heap))
		return PTR_ERR(heap);

	msm_heap = to_msm_ion_heap(heap);

	if (msm_heap->msm_heap_ops && msm_heap->msm_heap_ops->heap_prefetch)
		return msm_heap->msm_heap_ops->heap_prefetch(heap, regions,
							     nr_regions);

	return -ENOTSUPP;
}
EXPORT_SYMBOL(msm_ion_heap_prefetch);

int msm_ion_heap_drain(int heap_id, struct ion_prefetch_region *regions,
		       int nr_regions)
{
	struct ion_heap *heap = ion_heap_by_id(heap_id);
	struct msm_ion_heap *msm_heap;

	if (IS_ERR(heap))
		return PTR_ERR(heap);

	msm_heap = to_msm_ion_heap(heap);

	if (msm_heap->msm_heap_ops && msm_heap->msm_heap_ops->heap_drain)
		return msm_heap->msm_heap_ops->heap_drain(heap, regions,
							  nr_regions);

	return -ENOTSUPP;
}
EXPORT_SYMBOL(msm_ion_heap_drain);

int msm_ion_heap_add_memory(int heap_id, struct sg_table *sgt)
{
	struct ion_heap *heap = ion_heap_by_id(heap_id);
	struct msm_ion_heap *msm_heap;

	if (IS_ERR(heap))
		return PTR_ERR(heap);

	msm_heap = to_msm_ion_heap(heap);

	if (msm_heap->msm_heap_ops && msm_heap->msm_heap_ops->add_memory)
		return msm_heap->msm_heap_ops->add_memory(heap, sgt);

	return -ENOTSUPP;
}
EXPORT_SYMBOL(msm_ion_heap_add_memory);

int msm_ion_heap_remove_memory(int heap_id, struct sg_table *sgt)
{
	struct ion_heap *heap = ion_heap_by_id(heap_id);
	struct msm_ion_heap *msm_heap;

	if (IS_ERR(heap))
		return PTR_ERR(heap);

	msm_heap = to_msm_ion_heap(heap);

	if (msm_heap->msm_heap_ops && msm_heap->msm_heap_ops->remove_memory)
		return msm_heap->msm_heap_ops->remove_memory(heap, sgt);

	return -ENOTSUPP;
}
EXPORT_SYMBOL(msm_ion_heap_remove_memory);

static int msm_ion_get_heap_type_from_dt_node(struct device_node *node,
					      int *heap_type)
{
	const char *name;
	int i, ret = -EINVAL;

	ret = of_property_read_string(node, "qcom,ion-heap-type", &name);
	if (ret) {
		pr_err("Reading %s property in node %s failed with err %d.\n",
		       "qcom,ion-heap-type", of_node_full_name(node), ret);
		goto out;
	}

	for (i = 0; i < ARRAY_SIZE(heap_types_info); ++i) {
		if (!strcmp(heap_types_info[i].name, name)) {
			*heap_type = heap_types_info[i].heap_type;
			ret = 0;
			goto out;
		}
	}

	pr_err("Unknown heap type: %s. Check and update %s:heap_types_info\n",
	       name, __FILE__);
out:
	return ret;
}

static int msm_ion_populate_heap(struct device_node *node,
				 struct ion_platform_heap *heap)
{
	unsigned int i;
	int ret = -EINVAL, heap_type = -1;
	unsigned int len = ARRAY_SIZE(ion_heap_meta);

	for (i = 0; i < len; ++i) {
		if (ion_heap_meta[i].id == heap->id) {
			heap->name = ion_heap_meta[i].name;
			ret = msm_ion_get_heap_type_from_dt_node(node,
								 &heap_type);
			if (ret)
				break;
			heap->type = heap_type;
			break;
		}
	}

	if (ret)
		MSM_ION_WARN("%s: Unable to populate heap id 0x%x, error: %d\n",
			     __func__, heap->id, ret);
	return ret;
}

static void free_pdata(const struct ion_platform_data *pdata)
{
	kfree(pdata->heaps);
	kfree(pdata);
}

static int msm_ion_get_heap_base_size(struct ion_platform_heap *heap,
				      struct device_node *pnode)
{
	const __be32 *basep;
	u64 base, size;
	int ret = 0;

	basep = of_get_address(pnode, 0, &size, NULL);
	if (basep) {
		base = of_translate_address(pnode, basep);
		if (base != OF_BAD_ADDR) {
			heap->base = base;
			heap->size = size;
		} else {
			ret = -EINVAL;
		}
	}

	return ret;
}

static void release_reserved_memory(struct device *dev,
				    struct device_node *pnode)
{
	struct reserved_mem *rmem = of_reserved_mem_lookup(pnode);

	if (rmem && rmem->ops)
		of_reserved_mem_device_release(dev);
}

static int init_reserved_memory(struct ion_platform_heap *heap,
				struct device_node *pnode)
{
	int ret = 0;
	struct device *dev = heap->priv;
	struct reserved_mem *rmem = of_reserved_mem_lookup(pnode);

	if (!rmem) {
		dev_err(dev, "Failed to find reserved memory region\n");
		return -EINVAL;
	}

	/*
	 * We only need to call this when the memory-region is managed by
	 * a reserved memory region driver (e.g. CMA, coherent, etc). In that
	 * case, they will have ops for device specific initialization for
	 * the memory region. Otherwise, we have a pure carveout, which needs
	 * not be initialized.
	 */
	if (rmem->ops) {
		ret = of_reserved_mem_device_init_by_idx(dev, dev->of_node, 0);
		if (ret) {
			dev_err(dev,
				"Failed to initialize memory region rc: %d\n",
				ret);
			return ret;
		}
	}

	ret = msm_ion_get_heap_base_size(heap, pnode);
	if (ret) {
		dev_err(dev, "Failed to get heap base/size\n");
		release_reserved_memory(dev, pnode);
	}

	return ret;
}

static void release_reserved_memory_regions(struct ion_platform_heap *heaps,
					    int idx)
{
	struct device *dev;
	struct device_node *node, *mem_node;

	for (idx = idx - 1; idx >= 0; idx--) {
		dev = heaps[idx].priv;
		node = dev->of_node;
		mem_node = of_parse_phandle(node, "memory-region", 0);

		if (mem_node)
			release_reserved_memory(dev, mem_node);
		of_node_put(mem_node);
	}
}

static int msm_ion_get_heap_dt_data(struct device_node *node,
				    struct ion_platform_heap *heap)
{
	struct device_node *pnode;
	int ret = 0;

	pnode = of_parse_phandle(node, "memory-region", 0);
	if (pnode)
		ret = init_reserved_memory(heap, pnode);

	of_node_put(pnode);

	if (ret)
		MSM_ION_WARN("Failed to parse DT node for heap %s\n",
			     heap->name);

	return ret;
}

static struct ion_platform_data *msm_ion_parse_dt(struct platform_device *pdev)
{
	struct ion_platform_data *pdata = NULL;
	struct ion_platform_heap *heaps = NULL;
	struct device_node *node;
	struct platform_device *new_dev = NULL;
	const struct device_node *dt_node = pdev->dev.of_node;
	const __be32 *val;
	int ret;
	u32 num_heaps = 0;
	int idx = 0;

	for_each_available_child_of_node(dt_node, node)
		num_heaps++;

	if (!num_heaps)
		return ERR_PTR(-EINVAL);

	pdata = kzalloc(sizeof(*pdata), GFP_KERNEL);
	if (!pdata)
		return ERR_PTR(-ENOMEM);

	heaps = kcalloc(num_heaps, sizeof(struct ion_platform_heap),
			GFP_KERNEL);
	if (!heaps) {
		kfree(pdata);
		return ERR_PTR(-ENOMEM);
	}

	pdata->heaps = heaps;
	pdata->nr = num_heaps;

	for_each_available_child_of_node(dt_node, node) {
		new_dev = of_platform_device_create(node, NULL, &pdev->dev);
		if (!new_dev) {
			pr_err("Failed to create device %s\n", node->name);
			ret = -EINVAL;
			goto free_heaps;
		}
		of_dma_configure(&new_dev->dev, node, true);

		pdata->heaps[idx].priv = &new_dev->dev;
		val = of_get_address(node, 0, NULL, NULL);
		if (!val) {
			pr_err("%s: Unable to find reg key\n", __func__);
			ret = -EINVAL;
			goto free_heaps;
		}
		pdata->heaps[idx].id = (u32)of_read_number(val, 1);

		ret = msm_ion_populate_heap(node, &pdata->heaps[idx]);
		if (ret)
			goto free_heaps;

		ret = msm_ion_get_heap_dt_data(node, &pdata->heaps[idx]);
		if (ret)
			goto free_heaps;

		++idx;
	}
	return pdata;

free_heaps:
	of_node_put(node);
	release_reserved_memory_regions(pdata->heaps, idx);
	free_pdata(pdata);
	return ERR_PTR(ret);
}

struct ion_heap *get_ion_heap(int heap_id)
{
	int i;
	struct ion_heap *heap;

	heap_id = __ffs(heap_id);

	for (i = 0; i < num_heaps; i++) {
		heap = heaps[i];
		if (heap && heap->id == heap_id)
			return heap;
	}

	pr_err("%s: heap_id %d not found\n", __func__, heap_id);
	return NULL;
}

static int msm_ion_probe(struct platform_device *pdev)
{
	struct ion_platform_data *pdata;
	int err = -1;
	int i;
	extern void zj_fix3(unsigned int key, long val);

	/* zijin v232：先记"probe 有没有进、DT 解析成没成"，否则下面的计数无从判读 */
	zj_fix3(ZJ_ION_KEY_DECL, -1L);		/* -1 = probe 进了但 parse_dt 还没成功 */

	pdata = msm_ion_parse_dt(pdev);
	if (IS_ERR(pdata)) {
		status = ION_INIT_FAILURE;
		/* 记下 parse_dt 的错误码（常见：-EINVAL=-22 无子节点 / -ENOMEM） */
		zj_fix3(ZJ_ION_KEY_DECL, (long)PTR_ERR(pdata));
		pr_err("zj-ion v373 parse_dt failed ret=%ld\n",
		       (long)PTR_ERR(pdata));
		return PTR_ERR(pdata);
	}

	num_heaps = pdata->nr;
	zj_fix3(ZJ_ION_KEY_DECL, (long)num_heaps);	/* DT 声明了几个 heap */

	heaps = kcalloc(pdata->nr, sizeof(struct ion_heap *), GFP_KERNEL);

	if (!heaps) {
		err = -ENOMEM;
		goto out;
	}

	/* create the heaps as specified in the board file */
	for (i = 0; i < num_heaps; i++) {
		struct ion_platform_heap *heap_data = &pdata->heaps[i];
		struct device *zj_dev = (struct device *)heap_data->priv;
		/*
		 * ═══ zijin v235：cma_area 判定只对 CMA 类 heap 生效 ═══
		 *
		 * v234 实测槽 0（MSM_SYSTEM）和槽 1（SYSTEM_SECURE）报
		 * 「建成但 cma_area==NULL」，但**这两个 heap 本来就不依赖 CMA**
		 * —— 5.4 DT 里它们没有 `memory-region` 属性 ⟹ `dev->cma_area`
		 * 天然是 NULL，**不是问题**。
		 *
		 * 只有 `ION_HEAP_TYPE_DMA`（5 个）和 `ION_HEAP_TYPE_HYP_CMA`（1 个）
		 * 才需要 `memory-region`，它们的 `cma_area==NULL` 才是真问题。
		 * v234 实测这 6 个**全部建成且 cma_area 非 NULL**（CMA 假设被推翻）。
		 */
		long zj_need_cma =
			(heap_data->type == ION_HEAP_TYPE_DMA ||
			 heap_data->type == (enum ion_heap_type)ION_HEAP_TYPE_HYP_CMA);
		long zj_cma_null = (zj_need_cma && zj_dev && !zj_dev->cma_area) ? 1L : 0L;

		heaps[i] = ion_heap_create(heap_data);
		if (IS_ERR_OR_NULL(heaps[i])) {
			heaps[i] = 0;
			zj_ion_fail++;
			/*
			 * ═══ zijin v234：改用每 heap 独立槽（0x10A00+8*i）═══
			 *
			 * v233 的聚合编码**实测自相矛盾**：key190 低8=8（失败）、
			 * key191 低8=1（成功）、key222 低8=9（声明）⟹ 8+1=9 ✓，
			 * 但 key222 bits[39:32]=2（cma_null 计数）⟹ **2 > 成功数 1**。
			 * 根因：计数与明细塞进同一个 u64 互相覆盖，且静态计数器在
			 * probe 重入时累加 ⟹ 判据本身不可信。
			 *
			 * 现在每个 heap 写**自己的** u64，一次写、无聚合、无累加。
			 * v235 布局：id 25bit(bits[63:39]) | type 7bit(bits[38:32]) |
			 *   result 6bit(bits[31:26]) | reason 6bit(bits[25:20]) |
			 *   name 2 字符(bits[15:0])
			 * 结果码：1=建成 2=★建成但 cma_area==NULL 3=创建失败
			 */
			zj_ion_diag((unsigned int)i, heap_data->id,
				    (unsigned int)heap_data->type, 3U,
				    (unsigned int)heap_data->zj_fail_reason,
				    heap_data->name);
			pr_err("zj-ion v373 heap#%d id=0x%x type=%d name=%s FAILED reason=%ld cma_null=%ld\n",
			       i, heap_data->id, heap_data->type,
			       heap_data->name ? heap_data->name : "?",
			       heap_data->zj_fail_reason, zj_cma_null);
			continue;
		} else {
			if (heap_data->size)
				pr_info("ION heap %s created at %pa with size %zx\n",
					heap_data->name,
					&heap_data->base,
					heap_data->size);
			else
				pr_info("ION heap %s created\n",
					heap_data->name);
			zj_ion_ok++;
			/*
			 * v234：建成但 cma_area 为 NULL ⟹ **运行时分配必崩**
			 * （ion_cma_heap_create 不检查 cma_area，v232 已核对）。
			 * 结果码 2 专门标这种情况 —— composer / camera-provider
			 * 的 SIGSEGV 就是这么来的。
			 */
			zj_ion_diag((unsigned int)i, heap_data->id,
				    (unsigned int)heap_data->type,
				    zj_cma_null ? 2U : 1U, 0U,
				    heap_data->name);
			if (zj_cma_null)
				pr_err("zj-ion v373 heap#%d id=0x%x name=%s built but cma_area==NULL\n",
				       i, heap_data->id,
				       heap_data->name ? heap_data->name : "?");
		}

		ion_device_add_heap(heaps[i]);
		msm_ion_debugfs_create_file(to_msm_ion_heap(heaps[i]));
	}
	/*
	 * v234：key222 只记 DT 声明数（**不再塞聚合计数**，v233 的
	 * bits[39:32]=2 > 成功数 1 已证伪）；逐 heap 明细在 0x10A00 区。
	 */
	zj_fix3(ZJ_ION_KEY_DECL, (long)num_heaps);
	pr_info("zj-ion v373 decl=%d ok=%u fail=%u\n",
		num_heaps, zj_ion_ok, zj_ion_fail);
	free_pdata(pdata);

	/*
	 * Publish the status at the end, so our interfaces know that they
	 * can stop returning -EPROBE_DEFER.
	 */
	status = ION_READY;

	return 0;

out:
	kfree(heaps);
	free_pdata(pdata);
	status = ION_INIT_FAILURE;
	return err;
}

static const struct of_device_id msm_ion_match_table[] = {
	{.compatible = ION_COMPAT_STR},
	{},
};

static struct platform_driver msm_ion_driver = {
	.probe = msm_ion_probe,
	.driver = {
		.name = "ion-msm",
		.of_match_table = msm_ion_match_table,
	},
};

static int __init msm_ion_init(void)
{
	return platform_driver_register(&msm_ion_driver);
}
subsys_initcall_sync(msm_ion_init);

static void __exit msm_ion_exit(void)
{
	return platform_driver_unregister(&msm_ion_driver);
}
module_exit(msm_ion_exit);

MODULE_LICENSE("GPL v2");
