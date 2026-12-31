// SPDX-License-Identifier: GPL-2.0-only
/*
 * zijin v253：上游 Adreno DRM 后端的空实现桩。
 *
 * 【为什么需要】
 *   6.12 的 `drivers/gpu/drm/msm/adreno/`（上游 freedreno 系 Adreno DRM 驱动）
 *   和我们从 5.4 移植进来的 `drivers/gpu/msm/`（Qualcomm 下游 kgsl/adreno）
 *   **驱动的是同一颗 GPU**，而且符号名撞车，链接直接报 duplicate symbol：
 *     adreno_zap_shader_load / adreno_idle / a6xx_gmu_gx_is_on /
 *     a6xx_gmu_sptprac_is_on / a6xx_gmu_wait_for_idle / a6xx_gmu_remove /
 *     a6xx_hfi_init / a6xx_hfi_start / a6xx_hfi_stop
 *   （b253.log 实测 9 条 ld.lld duplicate symbol）
 *
 * 【本机情况】
 *   GPU 节点是 `qcom,kgsl-3d0`（compatible = "qcom,kgsl-3d0",
 *   "qcom,adreno-gpu-a642l"），只有下游 kgsl 会 bind。
 *   上游 adreno 的 `msm_gpu_match[]`（msm_drv.c:1093-1096）只认
 *   `qcom,adreno` / `qcom,adreno-3xx`，**在本机永远不会 bind**，
 *   纯粹是白占代码 + 抢符号。
 *
 * 【处理】
 *   从 `msm-y` 里去掉 `$(adreno-y)`（见 Makefile），这里给 `msm_drv.c`
 *   仍然要调的三个入口提供空实现：
 *     - adreno_load_gpu()  恒返回 NULL ⟹ `priv->gpu` 保持 NULL，
 *       msm_gpu_create_private_address_space()（msm_gpu.c:833-837）本身
 *       就处理 NULL；
 *     - adreno_register() / adreno_unregister() 空实现。
 *   显示链路（DPU / DSI / panel / DP / HDMI）一行没动。
 */
#include <linux/init.h>

#include <drm/drm_drv.h>

#include "msm_drv.h"
#include "msm_gpu.h"

struct msm_gpu *adreno_load_gpu(struct drm_device *dev)
{
	return NULL;
}

void __init adreno_register(void)
{
}

void __exit adreno_unregister(void)
{
}
