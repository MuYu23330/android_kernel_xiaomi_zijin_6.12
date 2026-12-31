/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_ZIJIN_KICK_H
#define _LINUX_ZIJIN_KICK_H

#include <linux/atomic.h>

enum zj_kick_event {
	ZJ_FLUSH, ZJ_START_IN, ZJ_START_OUT, ZJ_CTL_CB,
	ZJ_RDPTR_CB, ZJ_PP_CB, ZJ_PP_TIMEOUT, ZJ_KICK_EVENTS
};

/* Separate from the fixed-size legacy mailbox. */
enum zj_frame_event {
	ZJF_TE_SETUP = ZJ_KICK_EVENTS, ZJF_TE_CONNECT, ZJF_WAIT_IN, ZJF_WAIT_OUT,
	ZJF_TIMER, ZJF_RESET_IN, ZJF_RESET_RESULT, ZJF_RESET_OUT,
	ZJF_FIFO, ZJF_DSI_RESET_IN, ZJF_DSI_RESET_OUT, ZJF_IRQ_POLL,
	ZJF_ERR_GATE, ZJF_CMD_IN, ZJF_DMA_SENT, ZJF_DMA_IRQ, ZJF_CMD_OUT,
	ZJF_RESET_HOLD, ZJF_RESET_RELEASE, ZJF_DMA_PENDING,
	ZJF_GUARD, ZJF_WORK_WAIT, ZJF_ACK_RAW,
	ZJF_TE_BEFORE, ZJF_K9E_BEFORE, ZJF_K9E_RELEASED, ZJF_K9E_CTRL,
	ZJF_K9E_W1C, ZJF_K9E_POST, ZJF_K9E_RESTORE, ZJF_K9E_PRE_MASK,
	ZJF_K9E_POST_MASK, ZJF_K9E_PRE_CTRL,
	ZJ_FRAME_COUNT
};
void zj_frame(const void *owner, unsigned int event, int arg, int detail);
/* Built-in, process context only. Pass a string literal, never a device pointer. */
void zj_probe_stamp(const char *stage, int rc);
void zj_tx_note(u32 base, u32 len);
void zj_tx_fault(u32 sid, u32 cb, u64 iova, u32 fsr, u32 fsynr);
void zj_kick(const void *owner, enum zj_kick_event event, atomic_t *pending);
unsigned int zj_kick_irq(bool ctl, bool asserted, bool enabled);
void zj_ctl_dispatch(unsigned int seq, bool early, const u64 stamps[7]);
enum zj_rc_event {
	ZJ_IDLE_IN = 1, ZJ_IDLE_OUT, ZJ_WAKE_IN, ZJ_WAKE_OUT,
	ZJ_PP_OFF, ZJ_PP_ON, ZJ_CTL_OFF, ZJ_CTL_ON,
	ZJ_LATE_TIMEOUT, ZJ_LATE_RESET_IN, ZJ_LATE_RESET_OUT, ZJ_LATE_FLUSH
};
void zj_rc_event(const void *owner, enum zj_rc_event event);
bool zj_kick_capture_active(const void *owner);
void zj_flush_return(const void *owner);
void zj_fix_timing(const void *owner, const u64 stamps[8], u32 snap);
void zj_te_sample(unsigned int seq, bool end, u32 rd, u32 wr);
void zj_kick_regs(const void *owner, u32 event, u32 ctl_start, u32 ctl_top,
		  u32 ctl_active, u32 ctl_fetch, u32 pp_out, u32 pp_line,
		  u32 intf_en, u32 intf_cfg);
unsigned int zj_idle_begin(const void *owner, bool prepare, atomic_t *pending);
void zj_idle_end(unsigned int seq, int ret, u8 poll);
void zj_ctl_flush(const void *owner, atomic_t *pending, u32 candidate, int kickoff);
enum zj_recovery_point { ZJ_PP_FAIL, ZJ_RESET_IN, ZJ_RESET_OUT, ZJ_PRE_INC };
u32 zj_ctl_point(const void *owner, atomic_t *pending, enum zj_recovery_point point,
		 int reset_rc);
void zj_ctl_callback(const void *owner, bool consumed);
unsigned int zj_ctl_enter(const void *owner);
void zj_ctl_exit(unsigned int seq, unsigned int before, unsigned int after,
		 int ret, u8 poll);
#endif
