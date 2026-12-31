/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * zijin v253：6.12 没有 include/linux/mailbox/qmp.h。
 *
 * 5.4 有 drivers/mailbox/qcom-qmp.c —— 一个**mailbox controller**，别的驱动
 * （这里是 adreno_a6xx_gmu.c 的 `a6xx_gmu_aop_send_acd_state()`）可以
 * `mbox_request_channel()` 然后 `mbox_send_message(chan, &struct qmp_pkt)`。
 *
 * 6.12 把 AOSS QMP 改成了 `drivers/soc/qcom/qcom_aoss.c`（CONFIG_QCOM_AOSS_QMP），
 * 它**不是 mailbox controller**（只用自己的 mbox_chan 敲门铃），所以：
 *   - 头文件里只需要把 `struct qmp_pkt` 这个结构体定义补回来，让 gmu 能编译；
 *   - 运行时 `a6xx_gmu_aop_mailbox_init()` 会拿不到 channel，
 *     `a6xx_gmu_aop_send_acd_state()` 开头 `IS_ERR_OR_NULL(gmu->mailbox.channel)`
 *     就 return，调用方（adreno_a6xx_gmu.c:2483）只打一条 dev_err，**不致命**。
 *   ⚠ 代价：GPU 的 ACD（Adaptive Clock Distribution）状态同步不到 AOP，
 *     只影响功耗/频率协同，不影响渲染。
 */
#ifndef _QMP_H_
#define _QMP_H_

#include <linux/types.h>

/**
 * struct qmp_pkt - Packet structure to be used for TX and RX with QMP
 * @size	size of data
 * @data	Buffer holding data of this packet
 */
struct qmp_pkt {
	u32 size;
	void *data;
};

#endif /* _QMP_H_ */
