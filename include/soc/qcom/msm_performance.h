/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * zijin v253：6.12 没有 include/soc/qcom/msm_performance.h（5.4 的
 * CONFIG_MSM_PERFORMANCE / CONFIG_MSM_PERFORMANCE_QGKI 下游框架）。
 *
 * 使用者只有 adreno_dispatch.c（4 处 `msm_perf_events_update()`，
 * 分别在 :302 / :702 / :1228 / :2356），用途是给 Qualcomm 的性能
 * 事件框架上报 GPU 队列/提交/退休事件。
 *
 * 6.12 没有这套框架 ⟹ 照抄 5.4 头文件里「CONFIG 没开」的那个分支：
 * 保留两个枚举（保证调用点能编译），函数做成空实现。
 * 只影响性能统计，不影响 GPU 渲染。
 */
#ifndef __MSM_PERFORMANCE_H
#define __MSM_PERFORMANCE_H

#include <linux/types.h>

enum gfx_evt_t {
	MSM_PERF_INVAL,
	MSM_PERF_QUEUE,
	MSM_PERF_SUBMIT,
	MSM_PERF_RETIRED
};

enum evt_update_t {
	MSM_PERF_GFX,
};

static inline void msm_perf_events_update(enum evt_update_t update_typ,
					  enum gfx_evt_t evt_typ, pid_t pid,
					  uint32_t ctx_id, uint32_t timestamp,
					  bool end_of_frame)
{
}

#endif
