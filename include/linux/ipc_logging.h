/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * zijin v253：6.12 没有 include/linux/ipc_logging.h（5.4 的 Qualcomm IPC
 * 环形日志框架）。
 *
 * 使用者只有从 5.4 移植进来的 drivers/mailbox/msm_qmp.c（QMP mailbox
 * controller，kgsl 的 apb_pclk 时钟 provider 依赖它）：
 *   - `ipc_log_context_create()`（msm_qmp.c:1001）
 *   - `ipc_log_string()`（通过 QMP_ERR / QMP_INFO / QMP_LOG 宏，40+ 处）
 *   - `ipc_log_context_destroy()`
 *
 * 纯调试日志，全部做成空实现。只影响日志，不影响 QMP 通信。
 * 签名与 5.4 的 include/linux/ipc_logging.h:50/122/222 逐字一致。
 */
#ifndef __IPC_LOGGING_H
#define __IPC_LOGGING_H

#include <linux/types.h>

static inline void *ipc_log_context_create(int max_num_pages,
					   const char *modname, uint16_t userid)
{
	return NULL;
}

static inline int ipc_log_string(void *ilctxt, const char *fmt, ...)
{
	return 0;
}

static inline int ipc_log_context_destroy(void *ctxt)
{
	return 0;
}

#endif /* __IPC_LOGGING_H */
