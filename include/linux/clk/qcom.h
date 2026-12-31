/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * zijin v253：6.12 没有 include/linux/clk/qcom.h（5.4 的下游 AOSS 时钟
 * retain/handshake 接口）。
 *
 * 使用者只有 5.4 的 kgsl/adreno 三个文件：
 *   adreno_a3xx.c / adreno_a5xx.c / adreno_a6xx.c
 *   - qcom_clk_set_flags(clk, CLKFLAG_*)  —— 设置 AOSS handshake 的
 *     retain peripheral / retain mem 标志（影响 GPU 时钟在 power collapse
 *     期间是否保持）
 *   - qcom_clk_dump(clk, regulator, calltrace) —— adreno_a6xx.c:388 的
 *     gmu fault 时 dump 时钟/regulator 状态
 *
 * 6.12 的 common clk 框架没有对应能力（`clk_set_flags()` 也早被删了）。
 * 这里给**空实现**：
 *   - 编译能过；
 *   - 行为差异只影响 GPU 时钟在 power collapse 期间的 retain 语义，
 *     不影响 GPU 正常工作（本机 GPU 的 cx/gx gdsc 由 gpu_cc 自己管）。
 *
 * 枚举值与 5.4 的 include/linux/clk/qcom.h:12-19 逐字一致。
 */
#ifndef __LINUX_CLK_QCOM_H_
#define __LINUX_CLK_QCOM_H_

#include <linux/clk.h>
#include <linux/regulator/consumer.h>

enum branch_mem_flags {
	CLKFLAG_RETAIN_PERIPH,
	CLKFLAG_NORETAIN_PERIPH,
	CLKFLAG_RETAIN_MEM,
	CLKFLAG_NORETAIN_MEM,
	CLKFLAG_PERIPH_OFF_SET,
	CLKFLAG_PERIPH_OFF_CLEAR,
};

static inline int qcom_clk_get_voltage(struct clk *clk, unsigned long rate)
{
	return -ENOTSUPP;
}

static inline int qcom_clk_set_flags(struct clk *clk, unsigned long flags)
{
	return 0;
}

static inline void qcom_clk_dump(struct clk *clk, struct regulator *regulator,
				 bool calltrace)
{
}

static inline void qcom_clk_bulk_dump(int num_clks, struct clk_bulk_data *clks,
				      struct regulator *regulator,
				      bool calltrace)
{
}

#endif  /* __LINUX_CLK_QCOM_H_ */
