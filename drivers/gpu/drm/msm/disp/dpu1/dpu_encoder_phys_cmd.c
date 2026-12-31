// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2015-2018, 2020-2021 The Linux Foundation. All rights reserved.
 */

#define pr_fmt(fmt)	"[drm:%s:%d] " fmt, __func__, __LINE__
#include <linux/delay.h>
#include "dpu_encoder_phys.h"
#include "dpu_hw_interrupts.h"
#include "dpu_hw_pingpong.h"
#include "dpu_core_irq.h"
#include "dpu_formats.h"
#include "dpu_trace.h"
#include "disp/msm_disp_snapshot.h"

#include <drm/drm_managed.h>

#define DPU_DEBUG_CMDENC(e, fmt, ...) DPU_DEBUG("enc%d intf%d " fmt, \
		(e) && (e)->base.parent ? \
		(e)->base.parent->base.id : -1, \
		(e) ? (e)->base.hw_intf->idx - INTF_0 : -1, ##__VA_ARGS__)

#define DPU_ERROR_CMDENC(e, fmt, ...) DPU_ERROR("enc%d intf%d " fmt, \
		(e) && (e)->base.parent ? \
		(e)->base.parent->base.id : -1, \
		(e) ? (e)->base.hw_intf->idx - INTF_0 : -1, ##__VA_ARGS__)

#define to_dpu_encoder_phys_cmd(x) \
	container_of(x, struct dpu_encoder_phys_cmd, base)

#define PP_TIMEOUT_MAX_TRIALS	10

/*
 * Tearcheck sync start and continue thresholds are empirically found
 * based on common panels In the future, may want to allow panels to override
 * these default values
 */
#define DEFAULT_TEARCHECK_SYNC_THRESH_START	4
#define DEFAULT_TEARCHECK_SYNC_THRESH_CONTINUE	4

static void dpu_encoder_phys_cmd_enable_te(struct dpu_encoder_phys *phys_enc);

static bool dpu_encoder_phys_cmd_is_master(struct dpu_encoder_phys *phys_enc)
{
	return (phys_enc->split_role != ENC_ROLE_SLAVE);
}

static void _dpu_encoder_phys_cmd_update_intf_cfg(
		struct dpu_encoder_phys *phys_enc)
{
	struct dpu_encoder_phys_cmd *cmd_enc =
			to_dpu_encoder_phys_cmd(phys_enc);
	struct dpu_hw_ctl *ctl;
	struct dpu_hw_intf_cfg intf_cfg = { 0 };
	struct dpu_hw_intf_cmd_mode_cfg cmd_mode_cfg = {};

	ctl = phys_enc->hw_ctl;
	if (!ctl->ops.setup_intf_cfg)
		return;

	intf_cfg.intf = phys_enc->hw_intf->idx;
	intf_cfg.intf_mode_sel = DPU_CTL_MODE_SEL_CMD;
	intf_cfg.stream_sel = cmd_enc->stream_sel;
	intf_cfg.mode_3d = dpu_encoder_helper_get_3d_blend_mode(phys_enc);
	intf_cfg.dsc = dpu_encoder_helper_get_dsc(phys_enc);
	ctl->ops.setup_intf_cfg(ctl, &intf_cfg);

	/* setup which pp blk will connect to this intf */
	if (test_bit(DPU_CTL_ACTIVE_CFG, &ctl->caps->features) && phys_enc->hw_intf->ops.bind_pingpong_blk)
		phys_enc->hw_intf->ops.bind_pingpong_blk(
				phys_enc->hw_intf,
				phys_enc->hw_pp->idx);

	if (intf_cfg.dsc != 0)
		cmd_mode_cfg.data_compress = true;

	cmd_mode_cfg.wide_bus_en = dpu_encoder_is_widebus_enabled(phys_enc->parent);

	if (phys_enc->hw_intf->ops.program_intf_cmd_cfg)
		phys_enc->hw_intf->ops.program_intf_cmd_cfg(phys_enc->hw_intf, &cmd_mode_cfg);

	/*
	 * zijin v373: CMD 模式下 6.12 从不写 INTF_PANEL_FORMAT(0x090)，
	 * 而 5.4 真机亮屏该值为 0x2100。若为 0 则补写回 0x2100。
	 */
	if (phys_enc->hw_intf) {
		void __iomem *zj_if = phys_enc->hw_intf->hw.blk_addr;

		if (readl_relaxed(zj_if + 0x090) == 0)
			writel_relaxed(0x2100, zj_if + 0x090);
	}
}

/*
 * ═══ zijin v203：本轮专用判据（FIX3 key 144..151）═══
 *
 * 【为什么加】v202 已证 PP0 done 硬件置位了、也被认领了、callback 也调了：
 *   key138=0x100（SSPP_TOP0 bit8，累积 OR）
 *   key137=0x304 含 bit8（status & enable，真正走了 callback）
 *   key44 =0x9 = DPU_IRQ_IDX(0,8) ⟹ callback 注册的正是 reg0/bit8
 *   key46 =0x0 ⟹ hw_pp_idx=0 / hw_ctl_idx=0
 *   kmsg 里**没有** "no registered cb" ⟹ callback 确实在
 * 但 kmsg 仍是 `kickoff timeout 0 cnt 1 koff_cnt 1`
 *   （三个参数依次是：hw_ctl_idx=0 / pp_timeout_report_cnt=1 / pending_kickoff_cnt=1）
 * ⟹ **pending_kickoff_cnt 卡在 1**。
 *
 * 【本轮要证伪/证实的唯一假设：kickoff 与 done 的时序错位】
 *   `dpu_encoder_phys_cmd_pp_tx_done_irq()` 用
 *   `atomic_add_unless(&pending_kickoff_cnt, -1, 0)` 减计数 ——
 *   **计数已经是 0 时它不减**。若 PP done 中断发生在
 *   `dpu_encoder_phys_inc_pending()` 之前，顺序就是：
 *     done 到达(cnt==0) → add_unless 不减 → 之后 kickoff 把 cnt 加到 1
 *     → `wait_for_idle` 等 cnt 归 0 ⟹ 永远等不到。
 *
 * 【判据语义】
 *   key144 = pp_tx_done_irq **进入次数**（证明 callback 被调了几次）
 *   key145 = 进入时 pending_kickoff_cnt 的**累积 OR**（若含 0 说明有 cnt==0 的进入）
 *   key146 = 进入时 pending_kickoff_cnt 的**最小值**（==0 即坐实时序错位）
 *   key147 = atomic_add_unless 返回值 new_cnt 的**累积 OR**
 *   key148 = dpu_encoder_phys_inc_pending() 调用次数
 *   key149 = inc_pending 返回值（kickoff 后 cnt）的**最大值**
 *   key150 = wait_for_idle 入口时的 pending_kickoff_cnt（最后一次）
 *   key151 = wait_for_idle 用的 irq_idx（应等于 key44=0x9）
 *
 * 【怎么读】
 *   key146==0 且 key144>0 ⟹ **done 早于 kickoff**，时序错位坐实
 *   key148>key144 ⟹ kickoff 次数多于 done 次数，方向一致
 *   key151!=0x9 ⟹ 等待的 irq_idx 与 callback 注册的不一致
 *
 * 【清槽】key144..151 落在 128..254，由签名（本轮 0xF1A3FF）自动清零。
 */
extern void zj_fix3(unsigned int key, long val);

/* v207：这三个在 dpu_encoder.c 的 kickoff 侧要按"本次 kickoff 时刻"读取，不能 static */
unsigned long zj_pp_done_enter_cnt;
unsigned long zj_te_irq_cnt;
unsigned long zj_ppdone_unreg_cnt;
static unsigned long zj_pp_done_cnt_or;
static unsigned long zj_pp_done_cnt_min = ~0UL;
static unsigned long zj_pp_done_newcnt_or;
/* 这两个在 dpu_encoder.c 的 kickoff 路径里也要用，不能 static */
unsigned long zj_inc_pending_cnt;
unsigned long zj_inc_pending_max;
static unsigned long zj_wait_idle_cnt;
static unsigned long zj_wait_idle_irq;

static void dpu_encoder_phys_cmd_pp_tx_done_irq(void *arg)
{
	struct dpu_encoder_phys *phys_enc = arg;
	unsigned long lock_flags;
	int new_cnt;
	int cur_cnt;
	u32 event = DPU_ENCODER_FRAME_EVENT_DONE;

	if (!phys_enc->hw_pp)
		return;

	/* v203：进入时的计数必须记在 dpu_encoder_frame_done_callback() 之前，
	 * 否则那个回调可能自己就改了计数。 */
	zj_kick(phys_enc, ZJ_PP_CB, &phys_enc->pending_kickoff_cnt);
	cur_cnt = atomic_read(&phys_enc->pending_kickoff_cnt);
	zj_pp_done_enter_cnt++;
	zj_pp_done_cnt_or |= (unsigned long)cur_cnt;
	if ((unsigned long)cur_cnt < zj_pp_done_cnt_min)
		zj_pp_done_cnt_min = (unsigned long)cur_cnt;
	zj_fix3(144, zj_pp_done_enter_cnt);
	zj_fix3(145, zj_pp_done_cnt_or);
	zj_fix3(146, zj_pp_done_cnt_min);

	/*
	 * v208：量化"PP done 来得有多晚"。
	 * v207 已证 K#1/K#2 时刻 pp_tx_done_irq 累计都是 0、全程只来 1 次且在 K#2 之后
	 * ⟹ 不是"不来"而是"太晚"（KICKOFF_TIMEOUT_MS 只有 84ms）。
	 *   key186 = 进入时刻 jiffies
	 *   key187 = 距最近一次 trigger_flush 的 jiffies 差（= 实际延迟）
	 *   key188 = 换算成 ms（除以 HZ 再 *1000）
	 * 判读：key188 远大于 84 ⟹ PP done 延迟超出 wait_for_idle 的超时窗口，
	 *       这就解释了为什么两次 wait_for_idle 都超时。
	 */
	{
		extern unsigned long zj_last_trigger_flush_jiffies;
		extern unsigned long zj_pp_done_jiffies;
		extern unsigned long zj_pp_done_latency_jiffies;
		extern unsigned long zj_pp_done_latency_ms;

		zj_pp_done_jiffies = jiffies;
		if (zj_last_trigger_flush_jiffies &&
		    time_after_eq(jiffies, zj_last_trigger_flush_jiffies))
			zj_pp_done_latency_jiffies =
				jiffies - zj_last_trigger_flush_jiffies;
		else
			zj_pp_done_latency_jiffies = 0;
		zj_pp_done_latency_ms =
			zj_pp_done_latency_jiffies * 1000UL / HZ;
		zj_fix3(186, zj_pp_done_jiffies);
		zj_fix3(187, zj_pp_done_latency_jiffies);
		zj_fix3(188, zj_pp_done_latency_ms);
	}

	DPU_ATRACE_BEGIN("pp_done_irq");
	/* notify all synchronous clients first, then asynchronous clients */
	dpu_encoder_frame_done_callback(phys_enc->parent, phys_enc, event);

	spin_lock_irqsave(phys_enc->enc_spinlock, lock_flags);
	new_cnt = atomic_add_unless(&phys_enc->pending_kickoff_cnt, -1, 0);
	spin_unlock_irqrestore(phys_enc->enc_spinlock, lock_flags);

	/* v203：add_unless 在 cnt 已为 0 时返回 0 且不减 */
	zj_pp_done_newcnt_or |= (unsigned long)new_cnt;
	zj_fix3(147, zj_pp_done_newcnt_or);

	trace_dpu_enc_phys_cmd_pp_tx_done(DRMID(phys_enc->parent),
					  phys_enc->hw_pp->idx - PINGPONG_0,
					  new_cnt, event);

	/* Signal any waiting atomic commit thread */
	wake_up_all(&phys_enc->pending_kickoff_wq);
	DPU_ATRACE_END("pp_done_irq");
}

/*
 * ═══ zijin v206：本轮专用判据（FIX3 key 168..175）═══
 *
 * 【为什么加】v205 已把上层全链路排除（硬件触发 key159=2、CTL reset key152=1/153=0、
 * enable_state=ENABLED、split_role=SOLO、frame_busy_mask key164=2/165=1），
 * 唯一剩下的事实是 key148=2（两次 kickoff）但 key144=1（pp_tx_done_irq 只 1 次）
 * ⟹ **第 2 次 kickoff 之后 DPU 硬件不再产生 PP done**。
 *
 * 【本轮假设：TE/rdptr callback 被超时路径"裸注销"后再也回不来】
 * 逐字 diff 6.12 vs 5.4 的 `_dpu_encoder_phys_cmd_handle_ppdone_timeout()`：
 *   5.4 ：`dpu_encoder_helper_unregister_irq(phys_enc, INTR_IDX_RDPTR);`
 *         该 helper（5.4 dpu_encoder.c:363）除了 unregister，还会
 *         `dpu_core_irq_disable()` 并把 `irq->irq_idx` 置 -1。
 *   6.12：`dpu_core_irq_unregister_callback(phys_enc->dpu_kms,
 *              phys_enc->irq[INTR_IDX_RDPTR]);`
 *         **6.12 里 `dpu_encoder_helper_unregister_irq` 完全不存在**（已 grep 确认）。
 *
 * 而 6.12 的 `dpu_encoder_phys_cmd_control_vblank_irq()` 用 refcount 管理：
 *   enable  分支：**只有 `vblank_refcount == 0` 才 register_callback**，然后 ++
 *   disable 分支：只有 `vblank_refcount == 1` 才 unregister，然后 --
 * ⟹ 超时路径**裸注销却没减 refcount** ⟹ 之后 `control_vblank_irq(true)` 因
 *   refcount != 0 **不会重新注册** ⟹ 第 2 次 kickoff 时 TE/rdptr 无人处理
 *   ⟹ 命令模式面板收不到 TE ⟹ 不完成一帧 ⟹ 硬件等不到 pp_done。
 *
 * 【判据语义】
 *   key168 = has_intf_te（0=用 hw_pp->caps->intr_rdptr，1=用 intf tear_rd_ptr）
 *   key169 = irq[INTR_IDX_RDPTR] 的 DPU_IRQ_IDX 值
 *   key170 = vblank_refcount（最后一次）
 *   key171 = te_rd_ptr_irq 进入次数（**回调还活着的话应该 >0**）
 *   key172 = _handle_ppdone_timeout 里裸 unregister(RDPTR) 的次数
 *   key173 = control_vblank_irq(enable=1) 调用次数
 *   key174 = control_vblank_irq(enable=0) 调用次数
 *   key175 = control_vblank_irq(enable=1) 里**真正 register_callback** 的次数
 *
 * 【怎么读】
 *   key172>0 且 key175==0 且 key171==0 ⟹ **坐实：裸注销后 refcount 没减，
 *     再也没重新注册，TE/rdptr 回调永久丢失**
 *   key173>0 但 key175==0 ⟹ enable 被调用但没真注册（refcount != 0）
 *
 * 【清槽】key168..175 落在 128..254，由签名（本轮 0xF1A6FF）自动清零。
 */
extern void zj_fix3(unsigned int key, long val);

/* zj_te_irq_cnt / zj_ppdone_unreg_cnt 已在上方改成非 static（v207 kickoff 侧要读） */
static unsigned long zj_vblank_enable_cnt;
static unsigned long zj_vblank_disable_cnt;
static unsigned long zj_vblank_real_reg_cnt;
static unsigned long zj_vblank_refcnt_last;

static void dpu_encoder_phys_cmd_te_rd_ptr_irq(void *arg)
{
	struct dpu_encoder_phys *phys_enc = arg;
	struct dpu_encoder_phys_cmd *cmd_enc;

	/* v206：回调还活着的话这里会 >0 */
	zj_kick(phys_enc, ZJ_RDPTR_CB, &phys_enc->pending_kickoff_cnt);
	zj_te_irq_cnt++;
	zj_fix3(171, zj_te_irq_cnt);
	/* zijin v373: 记最后一次 rd_ptr/TE 中断的 jiffies，配合 key134 判断 TE 是否停了 */
	zj_fix3(57, jiffies);

	DPU_ATRACE_BEGIN("rd_ptr_irq");
	cmd_enc = to_dpu_encoder_phys_cmd(phys_enc);

	dpu_encoder_vblank_callback(phys_enc->parent, phys_enc);

	atomic_add_unless(&cmd_enc->pending_vblank_cnt, -1, 0);
	wake_up_all(&cmd_enc->pending_vblank_wq);
	DPU_ATRACE_END("rd_ptr_irq");
}

static void dpu_encoder_phys_cmd_ctl_start_irq(void *arg)
{
	struct dpu_encoder_phys *phys_enc = arg;

	zj_kick(phys_enc, ZJ_CTL_CB, &phys_enc->pending_kickoff_cnt);
	DPU_ATRACE_BEGIN("ctl_start_irq");

	zj_ctl_callback(phys_enc,
			atomic_add_unless(&phys_enc->pending_ctlstart_cnt, -1, 0));

	/* Signal any waiting ctl start interrupt */
	wake_up_all(&phys_enc->pending_kickoff_wq);
	DPU_ATRACE_END("ctl_start_irq");
}

static void dpu_encoder_phys_cmd_underrun_irq(void *arg)
{
	struct dpu_encoder_phys *phys_enc = arg;

	dpu_encoder_underrun_callback(phys_enc->parent, phys_enc);
}

static void dpu_encoder_phys_cmd_atomic_mode_set(
		struct dpu_encoder_phys *phys_enc,
		struct drm_crtc_state *crtc_state,
		struct drm_connector_state *conn_state)
{
	phys_enc->irq[INTR_IDX_CTL_START] = phys_enc->hw_ctl->caps->intr_start;

	phys_enc->irq[INTR_IDX_PINGPONG] = phys_enc->hw_pp->caps->intr_done;

	if (phys_enc->has_intf_te)
		phys_enc->irq[INTR_IDX_RDPTR] = phys_enc->hw_intf->cap->intr_tear_rd_ptr;
	else
		phys_enc->irq[INTR_IDX_RDPTR] = phys_enc->hw_pp->caps->intr_rdptr;

	/* v206：记 TE 走哪条路 + 用的是哪个 DPU_IRQ_IDX */
	zj_fix3(168, phys_enc->has_intf_te ? 1 : 0);
	zj_fix3(169, phys_enc->irq[INTR_IDX_RDPTR]);

	phys_enc->irq[INTR_IDX_UNDERRUN] = phys_enc->hw_intf->cap->intr_underrun;
}

static int _dpu_encoder_phys_cmd_handle_ppdone_timeout(
		struct dpu_encoder_phys *phys_enc)
{
	struct dpu_encoder_phys_cmd *cmd_enc =
			to_dpu_encoder_phys_cmd(phys_enc);
	u32 frame_event = DPU_ENCODER_FRAME_EVENT_ERROR;
	bool do_log = false;
	struct drm_encoder *drm_enc;

	if (!phys_enc->hw_pp)
		return -EINVAL;

	drm_enc = phys_enc->parent;

	zj_ctl_point(phys_enc, &phys_enc->pending_ctlstart_cnt, ZJ_PP_FAIL, 0);
	zj_kick(phys_enc, ZJ_PP_TIMEOUT, &phys_enc->pending_kickoff_cnt);
	cmd_enc->pp_timeout_report_cnt++;
	if (cmd_enc->pp_timeout_report_cnt == PP_TIMEOUT_MAX_TRIALS) {
		frame_event |= DPU_ENCODER_FRAME_EVENT_PANEL_DEAD;
		do_log = true;
	} else if (cmd_enc->pp_timeout_report_cnt == 1) {
		do_log = true;
	}

	trace_dpu_enc_phys_cmd_pdone_timeout(DRMID(drm_enc),
		     phys_enc->hw_pp->idx - PINGPONG_0,
		     cmd_enc->pp_timeout_report_cnt,
		     atomic_read(&phys_enc->pending_kickoff_cnt),
		     frame_event);

	/* to avoid flooding, only log first time, and "dead" time */
	{
		static int zj_dump_n;

		if (do_log && zj_dump_n >= 3)
			do_log = false;
		if (do_log)
			zj_dump_n++;
	}
	if (do_log) {
		extern int zj_pipe_timeout(const u32 *sample);
		extern void zj_dsi_state_dump(int n);
		u32 pipe[17] = {
			(u32)jiffies, phys_enc->hw_pp->idx - PINGPONG_0,
			phys_enc->hw_ctl->idx - CTL_0, U32_MAX,
		};

		DRM_ERROR("id:%d pp:%d kickoff timeout %d cnt %d koff_cnt %d\n",
			  DRMID(drm_enc),
			  phys_enc->hw_pp->idx - PINGPONG_0,
			  phys_enc->hw_ctl->idx - CTL_0,
			  cmd_enc->pp_timeout_report_cnt,
			  atomic_read(&phys_enc->pending_kickoff_cnt));
		msm_disp_snapshot_state(drm_enc->dev);
		/*
		 * ═══ zijin v337：超时现场读回，定位流水线死在哪一级 ═══
		 *
		 * v311 修完 catalog 偏移、v312 绕开 SMMU、v337 让 encoder 用上 CTL_0，
		 * pp_done 仍是 0（key138=0 ⟹ 硬件从未置任何 SSPP_TOP0 中断）。
		 * 这里把 CTL / INTF / PP 的关键寄存器读回来：
		 *   ctl_start     = CTL_START(0x1c)          ⟹ kickoff 有没有真发出去
		 *   intf_en       = INTF_TIMING_ENGINE_EN    ⟹ INTF 时序引擎有没有开
		 *   intf_cfg      = INTF_CONFIG              ⟹ INTF 模式/位宽
		 *   pp_out_line   = PP_OUT_LINE_COUNT(0x28)  ⟹ PP 输出了多少行
		 *   pp_line       = PP_LINE_COUNT(0x2c)      ⟹ PP 目标行数
		 * 纯读，不改任何寄存器。
		 */
		{
			u32 zj_ctl_start = 0, zj_intf_en = 0, zj_intf_cfg = 0;
			u32 zj_pp_out = 0, zj_pp_line = 0;

			if (phys_enc->hw_ctl)
				zj_ctl_start = DPU_REG_READ(&phys_enc->hw_ctl->hw, 0x1c);
			if (phys_enc->hw_intf) {
				zj_intf_en = DPU_REG_READ(&phys_enc->hw_intf->hw, 0x000);
				zj_intf_cfg = DPU_REG_READ(&phys_enc->hw_intf->hw, 0x004);
			}
			if (phys_enc->hw_pp) {
				zj_pp_out = DPU_REG_READ(&phys_enc->hw_pp->hw, 0x028);
				zj_pp_line = DPU_REG_READ(&phys_enc->hw_pp->hw, 0x02c);
			}
			pipe[4] = zj_ctl_start;
			pipe[5] = zj_pp_out;
			pipe[6] = zj_pp_line;
			pipe[7] = zj_intf_cfg;
			DRM_ERROR("zj-usb v373 pipe: ctl_start=0x%x intf_en=0x%x intf_cfg=0x%x pp_out_line=0x%x pp_line=0x%x\n",
				  zj_ctl_start, zj_intf_en, zj_intf_cfg, zj_pp_out, zj_pp_line);

			/*
			 * ═══ zijin v337：取数侧 + CTL 地址双读判据（纯读）═══
			 *
			 * v311～v337 已排除 catalog 偏移（实际用 SC7280 catalog，偏移本就对）、
			 * SMMU、CTL 分配、FETCH_ACTIVE、DSI 链路时钟，但仍是
			 * `ctl_start=0 pp_out_line=0`。这里补三件事：
			 *  1) SSPP_0(VIG0，base 0x4000) 的取数寄存器：
			 *     SRC0_ADDR(0x14) 应等于 fb 物理地址 0xEAE00000；
			 *     SRC_SIZE(0x00)/SRC_FORMAT(0x30) 看有没有真配起来
			 *  2) top 块 VIG0 的时钟控制位（reg 0x2ac bit0）：
			 *     dpu_hw_clk_force_ctrl() 语义是 **0=强制常开，1=交给硬件门控**
			 *  3) CTL 的 CTL_TOP(0x00)/CTL_START(0x1c) 在 base 与 base+0x1000
			 *     两个地址各读一次 —— 排除"地址差 0x1000"这类可能
			 */
			if (phys_enc->dpu_kms && phys_enc->dpu_kms->mmio) {
				void __iomem *zj_mmio = phys_enc->dpu_kms->mmio;
				void __iomem *zj_sspp = zj_mmio + 0x4000;
				void __iomem *zj_ctl_a = phys_enc->hw_ctl ?
					phys_enc->hw_ctl->hw.blk_addr : NULL;
				u32 zj_src_addr = readl_relaxed(zj_sspp + 0x14);
				u32 zj_src_size = readl_relaxed(zj_sspp + 0x00);
				u32 zj_src_fmt = readl_relaxed(zj_sspp + 0x30);
				u32 zj_out_size = readl_relaxed(zj_sspp + 0x0c);
				u32 zj_clk = readl_relaxed(zj_mmio + 0x2ac);
				u32 zj_top_a = zj_ctl_a ? readl_relaxed(zj_ctl_a + 0x00) : 0;
				u32 zj_st_a = zj_ctl_a ? readl_relaxed(zj_ctl_a + 0x1c) : 0;
				u32 zj_top_b = zj_ctl_a ? readl_relaxed(zj_ctl_a + 0x1000) : 0;

				pipe[8] = zj_top_a;
				pipe[9] = zj_ctl_a ? readl_relaxed(zj_ctl_a + 0x014) : 0;
				pipe[10] = zj_ctl_a ? readl_relaxed(zj_ctl_a + 0x0f4) : 0;
				pipe[11] = zj_ctl_a ? readl_relaxed(zj_ctl_a + 0x0fc) : 0;
				pipe[12] = zj_src_size;
				pipe[13] = zj_out_size;

				DRM_ERROR("zj-usb v373 sspp: src0_addr=0x%x src_size=0x%x out_size=0x%x fmt=0x%x | vig0_clk_reg=0x%x\n",
					  zj_src_addr, zj_src_size, zj_out_size,
					  zj_src_fmt, zj_clk);
				/*
				 * v337 读错了：CTL_TOP 的偏移是 **0x014**，0x000 是 CTL_LAYER(0)。
				 * v337 改读 0x014(CTL_TOP，BIT(17)=CMD 模式选择) /
				 * 0x0F4(CTL_INTF_ACTIVE) / 0x0FC(CTL_FETCH_PIPE_ACTIVE)，
				 * 并把 cached_mode 的时序打出来（v337 实测 SSPP src 宽只有 540，
				 * 是 panel 1080 的一半，怀疑被当成 split 两管道）。
				 */
				DRM_ERROR("zj-usb v373 ctl: top=0x%x intf_active=0x%x fetch_active=0x%x | layer0=0x%x start=0x%x | @+0x1000 top=0x%x\n",
					  pipe[9], pipe[10], pipe[11],
					  zj_top_a, zj_st_a, zj_top_b);
				if (phys_enc->cached_mode.hdisplay)
					DRM_ERROR("zj-usb v373 mode: %ux%u htotal=%u vtotal=%u flags=0x%x\n",
						  phys_enc->cached_mode.hdisplay,
						  phys_enc->cached_mode.vdisplay,
						  phys_enc->cached_mode.htotal,
						  phys_enc->cached_mode.vtotal,
						  phys_enc->cached_mode.flags);
			}
		}
		/*
		 * zijin v373: INTF1 / DSI 全量判据（超时路径，KWLOG 尾部一定保得住）
		 * 对照 5.4 真机亮屏 dump（workbuddy_evidence/dump54c/）：
		 *   INTF1 golden: cfg=0x800000 cfg2=0x1111 fmt=0x2100 mux=0xf0000
		 *                 en=0x0 tearlc=0x0 ar=0x0
		 */
		if (phys_enc->hw_intf) {
			void __iomem *zj_i = phys_enc->hw_intf->hw.blk_addr;

			pipe[3] = phys_enc->hw_intf->idx - INTF_0;
			pipe[14] = readl_relaxed(zj_i + 0x060);
			pipe[15] = readl_relaxed(zj_i + 0x090);
			pipe[16] = readl_relaxed(zj_i + 0x25c);
			DRM_ERROR("zj-usb v373 intf: cfg=0x%x cfg2=0x%x fmt=0x%x mux=0x%x trig=0x%x flcen=0x%x fc=0x%x lc=0x%x\n",
				  readl_relaxed(zj_i + 0x004),
				  pipe[14], pipe[15], pipe[16],
				  readl_relaxed(zj_i + 0x084),
				  readl_relaxed(zj_i + 0x0a8),
				  readl_relaxed(zj_i + 0x0ac),
				  readl_relaxed(zj_i + 0x0b0));
			DRM_ERROR("zj-usb v373 intf2: en=0x%x pfs=0x%x st=0x%x wrirq=0x%x tearlc=0x%x ar=0x%x misr=0x%x\n",
				  readl_relaxed(zj_i + 0x000),
				  readl_relaxed(zj_i + 0x170),
				  readl_relaxed(zj_i + 0x26c),
				  readl_relaxed(zj_i + 0x2a8),
				  readl_relaxed(zj_i + 0x2b0),
				  readl_relaxed(zj_i + 0x2b4),
				  readl_relaxed(zj_i + 0x180));
		}
		zj_dsi_state_dump(zj_pipe_timeout(pipe));
		/* v187：把「pp_done 中断为什么没来」的现场一次性转储到固定槽
		 * （纯读，见 dpu_kms.c 的 zj_dpu_timeout_dump）。必须放在下面
		 * unregister 之前，保证记到的是回调还在的状态。 */
		{
			extern void zj_fix3(unsigned int key, long val);
			extern void zj_dpu_timeout_dump(struct dpu_kms *dpu_kms);

			zj_fix3(44, phys_enc->irq[INTR_IDX_PINGPONG]);
			zj_fix3(45, phys_enc->irq[INTR_IDX_CTL_START]);
			/* zijin v373: 超时时刻 jiffies + 此刻 TE 计数（与 key57 对比） */
			zj_fix3(134, jiffies);
			zj_fix3(135, zj_te_irq_cnt);
			zj_fix3(46,
				((unsigned long)(phys_enc->hw_pp->idx - PINGPONG_0) << 16) |
				(unsigned long)(phys_enc->hw_ctl->idx - CTL_0));
			zj_dpu_timeout_dump(phys_enc->dpu_kms);
		}
		/* Keep RDPTR owned by control_vblank_irq(). Dropping its
		 * callback here leaves active vblank users without an IRQ.
		 */
		zj_fix3(172, zj_ppdone_unreg_cnt);
		zj_fix3(170, READ_ONCE(phys_enc->vblank_refcount));
	}

	atomic_add_unless(&phys_enc->pending_kickoff_cnt, -1, 0);

	/* request a ctl reset before the next kickoff */
	phys_enc->enable_state = DPU_ENC_ERR_NEEDS_HW_RESET;

	dpu_encoder_frame_done_callback(phys_enc->parent, phys_enc, frame_event);

	return -ETIMEDOUT;
}

static void zj_sample_intf_te(struct dpu_encoder_phys *phys, unsigned int seq,
			      bool end)
{
	u32 rd, wr;

	if (!seq || !phys->has_intf_te || !phys->hw_intf)
		return;
	rd = DPU_REG_READ(&phys->hw_intf->hw, 0x298);
	wr = DPU_REG_READ(&phys->hw_intf->hw, 0x2b0);
	zj_te_sample(seq, end, rd, wr);
}

static int _dpu_encoder_phys_cmd_wait_for_idle(
		struct dpu_encoder_phys *phys_enc, bool prepare)
{
	struct dpu_encoder_phys_cmd *cmd_enc =
			to_dpu_encoder_phys_cmd(phys_enc);
	struct dpu_encoder_wait_info wait_info = {};
	unsigned int seq;
	int ret;

	seq = zj_idle_begin(phys_enc, prepare, &phys_enc->pending_kickoff_cnt);
	zj_sample_intf_te(phys_enc, seq, false);
	wait_info.wq = &phys_enc->pending_kickoff_wq;
	wait_info.atomic_cnt = &phys_enc->pending_kickoff_cnt;
	wait_info.timeout_ms = KICKOFF_TIMEOUT_MS;

	/* v203：等待入口的计数 + 等待用的 irq_idx（应等于 key44=0x9） */
	zj_wait_idle_cnt++;
	zj_wait_idle_irq = phys_enc->irq[INTR_IDX_PINGPONG];
	zj_fix3(150, atomic_read(&phys_enc->pending_kickoff_cnt));
	zj_fix3(151, zj_wait_idle_irq);

	ret = dpu_encoder_helper_wait_for_irq(phys_enc,
			phys_enc->irq[INTR_IDX_PINGPONG],
			dpu_encoder_phys_cmd_pp_tx_done_irq,
			&wait_info);
	zj_idle_end(seq, ret, wait_info.zj_poll);
	zj_sample_intf_te(phys_enc, seq, true);
	if (ret == -ETIMEDOUT)
		_dpu_encoder_phys_cmd_handle_ppdone_timeout(phys_enc);
	else if (!ret)
		cmd_enc->pp_timeout_report_cnt = 0;

	return ret;
}

static int dpu_encoder_phys_cmd_control_vblank_irq(
		struct dpu_encoder_phys *phys_enc,
		bool enable)
{
	int ret = 0;
	int refcount;

	if (!phys_enc->hw_pp) {
		DPU_ERROR("invalid encoder\n");
		return -EINVAL;
	}

	mutex_lock(&phys_enc->vblank_ctl_lock);
	refcount = phys_enc->vblank_refcount;

	/* Slave encoders don't report vblank */
	if (!dpu_encoder_phys_cmd_is_master(phys_enc))
		goto end;

	/* protect against negative */
	if (!enable && refcount == 0) {
		ret = -EINVAL;
		goto end;
	}

	DRM_DEBUG_KMS("id:%u pp:%d enable=%s/%d\n", DRMID(phys_enc->parent),
		      phys_enc->hw_pp->idx - PINGPONG_0,
		      enable ? "true" : "false", refcount);

	if (enable) {
		zj_vblank_enable_cnt++;
		zj_fix3(173, zj_vblank_enable_cnt);
		if (phys_enc->vblank_refcount == 0) {
			ret = dpu_core_irq_register_callback(phys_enc->dpu_kms,
					phys_enc->irq[INTR_IDX_RDPTR],
					dpu_encoder_phys_cmd_te_rd_ptr_irq,
					phys_enc);
			/* v206：**真正**注册成功的次数（refcount!=0 时这里不会进来） */
			zj_vblank_real_reg_cnt++;
			zj_fix3(175, zj_vblank_real_reg_cnt);
		}
		if (!ret)
			phys_enc->vblank_refcount++;
	} else if (!enable) {
		zj_vblank_disable_cnt++;
		zj_fix3(174, zj_vblank_disable_cnt);
		if (phys_enc->vblank_refcount == 1)
			ret = dpu_core_irq_unregister_callback(phys_enc->dpu_kms,
					phys_enc->irq[INTR_IDX_RDPTR]);
		if (!ret)
			phys_enc->vblank_refcount--;
	}

end:
	/* v206：refcount 最终值（裸注销不会让它变，这里就能看出脱节） */
	zj_vblank_refcnt_last = phys_enc->vblank_refcount;
	zj_fix3(170, zj_vblank_refcnt_last);
	mutex_unlock(&phys_enc->vblank_ctl_lock);
	if (ret) {
		DRM_ERROR("vblank irq err id:%u pp:%d ret:%d, enable %s/%d\n",
			  DRMID(phys_enc->parent),
			  phys_enc->hw_pp->idx - PINGPONG_0, ret,
			  enable ? "true" : "false", refcount);
	}

	return ret;
}

static void dpu_encoder_phys_cmd_irq_enable(struct dpu_encoder_phys *phys_enc)
{
	trace_dpu_enc_phys_cmd_irq_enable(DRMID(phys_enc->parent),
					  phys_enc->hw_pp->idx - PINGPONG_0,
					  phys_enc->vblank_refcount);

	dpu_core_irq_register_callback(phys_enc->dpu_kms,
				       phys_enc->irq[INTR_IDX_PINGPONG],
				       dpu_encoder_phys_cmd_pp_tx_done_irq,
				       phys_enc);
	dpu_core_irq_register_callback(phys_enc->dpu_kms,
				       phys_enc->irq[INTR_IDX_UNDERRUN],
				       dpu_encoder_phys_cmd_underrun_irq,
				       phys_enc);
	dpu_encoder_phys_cmd_control_vblank_irq(phys_enc, true);

	if (dpu_encoder_phys_cmd_is_master(phys_enc) && phys_enc->irq[INTR_IDX_CTL_START])
		dpu_core_irq_register_callback(phys_enc->dpu_kms,
					       phys_enc->irq[INTR_IDX_CTL_START],
					       dpu_encoder_phys_cmd_ctl_start_irq,
					       phys_enc);
}

static void dpu_encoder_phys_cmd_irq_disable(struct dpu_encoder_phys *phys_enc)
{
	trace_dpu_enc_phys_cmd_irq_disable(DRMID(phys_enc->parent),
					   phys_enc->hw_pp->idx - PINGPONG_0,
					   phys_enc->vblank_refcount);

	if (dpu_encoder_phys_cmd_is_master(phys_enc) && phys_enc->irq[INTR_IDX_CTL_START])
		dpu_core_irq_unregister_callback(phys_enc->dpu_kms,
						 phys_enc->irq[INTR_IDX_CTL_START]);

	dpu_core_irq_unregister_callback(phys_enc->dpu_kms, phys_enc->irq[INTR_IDX_UNDERRUN]);
	dpu_encoder_phys_cmd_control_vblank_irq(phys_enc, false);
	dpu_core_irq_unregister_callback(phys_enc->dpu_kms, phys_enc->irq[INTR_IDX_PINGPONG]);
}

static void dpu_encoder_phys_cmd_tearcheck_config(
		struct dpu_encoder_phys *phys_enc)
{
	struct dpu_encoder_phys_cmd *cmd_enc =
		to_dpu_encoder_phys_cmd(phys_enc);
	struct dpu_hw_tear_check tc_cfg = { 0 };
	struct drm_display_mode *mode;
	bool tc_enable = true;
	unsigned long vsync_hz;
	struct dpu_kms *dpu_kms;

	/*
	 * TODO: if/when resource allocation is refactored, move this to a
	 * place where the driver can actually return an error.
	 */
	if (!phys_enc->has_intf_te &&
	    (!phys_enc->hw_pp ||
	     !phys_enc->hw_pp->ops.enable_tearcheck)) {
		DPU_DEBUG_CMDENC(cmd_enc, "tearcheck not supported\n");
		return;
	}

	DPU_DEBUG_CMDENC(cmd_enc, "intf %d pp %d\n",
			 phys_enc->hw_intf ? phys_enc->hw_intf->idx - INTF_0 : -1,
			 phys_enc->hw_pp ? phys_enc->hw_pp->idx - PINGPONG_0 : -1);

	mode = &phys_enc->cached_mode;

	dpu_kms = phys_enc->dpu_kms;

	/*
	 * TE default: dsi byte clock calculated base on 70 fps;
	 * around 14 ms to complete a kickoff cycle if te disabled;
	 * vclk_line base on 60 fps; write is faster than read;
	 * init == start == rdptr;
	 *
	 * vsync_count is ratio of MDP VSYNC clock frequency to LCD panel
	 * frequency divided by the no. of rows (lines) in the LCDpanel.
	 */
	vsync_hz = dpu_kms_get_clk_rate(dpu_kms, "vsync");
	if (!vsync_hz) {
		DPU_DEBUG_CMDENC(cmd_enc, "invalid - no vsync clock\n");
		return;
	}

	tc_cfg.vsync_count = vsync_hz /
				(mode->vtotal * drm_mode_vrefresh(mode));

	/*
	 * zijin v373: 对齐 5.4 真机亮屏配置（dump54c INTF1 0x288/0x28c）：
	 *   SYNC_CONFIG_HEIGHT(0x28c)=0xFFF0、SYNC_CONFIG_VSYNC(0x288)=0x0018003f
	 *   bit20 为外部 TE 连接位。配置时先断开，kickoff 后再连接；
	 *   0xFFF0 延后内部计数器回绕。欠载与 TE 的因果关系尚未验证。
	 */
	tc_cfg.hw_vsync_mode = 0;
	tc_cfg.sync_cfg_height = 0xFFF0;
	tc_cfg.vsync_init_val = mode->vdisplay;
	tc_cfg.sync_threshold_start = DEFAULT_TEARCHECK_SYNC_THRESH_START;
	tc_cfg.sync_threshold_continue = DEFAULT_TEARCHECK_SYNC_THRESH_CONTINUE;
	tc_cfg.start_pos = mode->vdisplay;
	tc_cfg.rd_ptr_irq = mode->vdisplay + 1;

	DPU_DEBUG_CMDENC(cmd_enc,
		"tc vsync_clk_speed_hz %lu vtotal %u vrefresh %u\n",
		vsync_hz, mode->vtotal, drm_mode_vrefresh(mode));
	DPU_DEBUG_CMDENC(cmd_enc,
		"tc enable %u start_pos %u rd_ptr_irq %u\n",
		tc_enable, tc_cfg.start_pos, tc_cfg.rd_ptr_irq);
	DPU_DEBUG_CMDENC(cmd_enc,
		"tc hw_vsync_mode %u vsync_count %u vsync_init_val %u\n",
		tc_cfg.hw_vsync_mode, tc_cfg.vsync_count,
		tc_cfg.vsync_init_val);
	DPU_DEBUG_CMDENC(cmd_enc,
		"tc cfgheight %u thresh_start %u thresh_cont %u\n",
		tc_cfg.sync_cfg_height, tc_cfg.sync_threshold_start,
		tc_cfg.sync_threshold_continue);

	{
		extern void zj_fix3(unsigned int key, long val);

		zj_fix3(49, tc_cfg.sync_cfg_height);
		zj_fix3(50, tc_cfg.hw_vsync_mode);
		zj_fix3(51, tc_cfg.vsync_count);
	}

	if (phys_enc->has_intf_te)
		phys_enc->hw_intf->ops.enable_tearcheck(phys_enc->hw_intf, &tc_cfg);
	else
		phys_enc->hw_pp->ops.enable_tearcheck(phys_enc->hw_pp, &tc_cfg);
}

static void _dpu_encoder_phys_cmd_pingpong_config(
		struct dpu_encoder_phys *phys_enc)
{
	struct dpu_encoder_phys_cmd *cmd_enc =
		to_dpu_encoder_phys_cmd(phys_enc);

	if (!phys_enc->hw_pp || !phys_enc->hw_ctl->ops.setup_intf_cfg) {
		DPU_ERROR("invalid arg(s), enc %d\n", phys_enc != NULL);
		return;
	}

	DPU_DEBUG_CMDENC(cmd_enc, "pp %d, enabling mode:\n",
			phys_enc->hw_pp->idx - PINGPONG_0);
	drm_mode_debug_printmodeline(&phys_enc->cached_mode);

	_dpu_encoder_phys_cmd_update_intf_cfg(phys_enc);
	dpu_encoder_phys_cmd_tearcheck_config(phys_enc);
}

static bool dpu_encoder_phys_cmd_needs_single_flush(
		struct dpu_encoder_phys *phys_enc)
{
	/**
	 * we do separate flush for each CTL and let
	 * CTL_START synchronize them
	 */
	return false;
}

static void dpu_encoder_phys_cmd_enable_helper(
		struct dpu_encoder_phys *phys_enc)
{
	struct dpu_hw_ctl *ctl;

	if (!phys_enc->hw_pp) {
		DPU_ERROR("invalid arg(s), encoder %d\n", phys_enc != NULL);
		return;
	}

	dpu_encoder_helper_split_config(phys_enc, phys_enc->hw_intf->idx);

	_dpu_encoder_phys_cmd_pingpong_config(phys_enc);

	ctl = phys_enc->hw_ctl;
	ctl->ops.update_pending_flush_intf(ctl, phys_enc->hw_intf->idx);
}

static void dpu_encoder_phys_cmd_enable(struct dpu_encoder_phys *phys_enc)
{
	struct dpu_encoder_phys_cmd *cmd_enc =
		to_dpu_encoder_phys_cmd(phys_enc);

	if (!phys_enc->hw_pp) {
		DPU_ERROR("invalid phys encoder\n");
		return;
	}

	DPU_DEBUG_CMDENC(cmd_enc, "pp %d\n", phys_enc->hw_pp->idx - PINGPONG_0);

	if (phys_enc->enable_state == DPU_ENC_ENABLED) {
		DPU_ERROR("already enabled\n");
		return;
	}

	dpu_encoder_phys_cmd_enable_helper(phys_enc);
	phys_enc->enable_state = DPU_ENC_ENABLED;
}

static void _dpu_encoder_phys_cmd_connect_te(
		struct dpu_encoder_phys *phys_enc, bool enable)
{
	if (phys_enc->has_intf_te) {
		if (!phys_enc->hw_intf || !phys_enc->hw_intf->ops.connect_external_te)
			return;

		trace_dpu_enc_phys_cmd_connect_te(DRMID(phys_enc->parent), enable);
		phys_enc->hw_intf->ops.connect_external_te(phys_enc->hw_intf, enable);
	} else {
		if (!phys_enc->hw_pp || !phys_enc->hw_pp->ops.connect_external_te)
			return;

		trace_dpu_enc_phys_cmd_connect_te(DRMID(phys_enc->parent), enable);
		phys_enc->hw_pp->ops.connect_external_te(phys_enc->hw_pp, enable);
	}
}

static void dpu_encoder_phys_cmd_prepare_idle_pc(
		struct dpu_encoder_phys *phys_enc)
{
	_dpu_encoder_phys_cmd_connect_te(phys_enc, false);
}

static int dpu_encoder_phys_cmd_get_line_count(
		struct dpu_encoder_phys *phys_enc)
{
	struct dpu_hw_pingpong *hw_pp;
	struct dpu_hw_intf *hw_intf;

	if (!dpu_encoder_phys_cmd_is_master(phys_enc))
		return -EINVAL;

	if (phys_enc->has_intf_te) {
		hw_intf = phys_enc->hw_intf;
		if (!hw_intf || !hw_intf->ops.get_line_count)
			return -EINVAL;
		return hw_intf->ops.get_line_count(hw_intf);
	}

	hw_pp = phys_enc->hw_pp;
	if (!hw_pp || !hw_pp->ops.get_line_count)
		return -EINVAL;
	return hw_pp->ops.get_line_count(hw_pp);
}

static void dpu_encoder_phys_cmd_disable(struct dpu_encoder_phys *phys_enc)
{
	struct dpu_encoder_phys_cmd *cmd_enc =
		to_dpu_encoder_phys_cmd(phys_enc);
	struct dpu_hw_ctl *ctl;

	if (phys_enc->enable_state == DPU_ENC_DISABLED) {
		DPU_ERROR_CMDENC(cmd_enc, "already disabled\n");
		return;
	}

	if (phys_enc->has_intf_te) {
		DRM_DEBUG_KMS("id:%u intf:%d state:%d\n", DRMID(phys_enc->parent),
			      phys_enc->hw_intf->idx - INTF_0,
			      phys_enc->enable_state);

		if (phys_enc->hw_intf->ops.disable_tearcheck)
			phys_enc->hw_intf->ops.disable_tearcheck(phys_enc->hw_intf);
	} else {
		if (!phys_enc->hw_pp) {
			DPU_ERROR("invalid encoder\n");
			return;
		}

		DRM_DEBUG_KMS("id:%u pp:%d state:%d\n", DRMID(phys_enc->parent),
			      phys_enc->hw_pp->idx - PINGPONG_0,
			      phys_enc->enable_state);

		if (phys_enc->hw_pp->ops.disable_tearcheck)
			phys_enc->hw_pp->ops.disable_tearcheck(phys_enc->hw_pp);
	}

	if (phys_enc->hw_intf->ops.bind_pingpong_blk) {
		phys_enc->hw_intf->ops.bind_pingpong_blk(
				phys_enc->hw_intf,
				PINGPONG_NONE);

		ctl = phys_enc->hw_ctl;
		ctl->ops.update_pending_flush_intf(ctl, phys_enc->hw_intf->idx);
	}

	phys_enc->enable_state = DPU_ENC_DISABLED;
}

static void dpu_encoder_phys_cmd_prepare_for_kickoff(
		struct dpu_encoder_phys *phys_enc)
{
	struct dpu_encoder_phys_cmd *cmd_enc =
			to_dpu_encoder_phys_cmd(phys_enc);
	int ret;

	if (!phys_enc->hw_pp) {
		DPU_ERROR("invalid encoder\n");
		return;
	}
	DRM_DEBUG_KMS("id:%u pp:%d pending_cnt:%d\n", DRMID(phys_enc->parent),
		      phys_enc->hw_pp->idx - PINGPONG_0,
		      atomic_read(&phys_enc->pending_kickoff_cnt));

	/*
	 * ═══ zijin v337：首次 kickoff 就打一次现场（不等超时）═══
	 *
	 * v337 实测系统死得早，帧超时读回那段代码根本没跑到，CTL_TOP 到底有没有
	 * 置 CMD 模式位(BIT17)仍然不知道。这里在**第一次** prepare_for_kickoff
	 * 就把 CTL / SSPP / PP 的关键寄存器读一遍（纯读，一次性）。
	 */
	{
		static bool zj_ko_dumped;

		if (!zj_ko_dumped && phys_enc->dpu_kms &&
		    phys_enc->dpu_kms->mmio && phys_enc->hw_ctl) {
			void __iomem *zj_m = phys_enc->dpu_kms->mmio;
			void __iomem *zj_c = phys_enc->hw_ctl->hw.blk_addr;

			zj_ko_dumped = true;
			DRM_ERROR("zj-usb v373 kickoff#1 ctl: top=0x%x intf_act=0x%x fetch_act=0x%x start=0x%x\n",
				  readl_relaxed(zj_c + 0x014),
				  readl_relaxed(zj_c + 0x0f4),
				  readl_relaxed(zj_c + 0x0fc),
				  readl_relaxed(zj_c + 0x01c));
			DRM_ERROR("zj-usb v373 kickoff#1 sspp0: src0=0x%x src_size=0x%x fmt=0x%x | pp: out_line=0x%x line=0x%x | intf: en=0x%x cfg=0x%x\n",
				  readl_relaxed(zj_m + 0x4000 + 0x14),
				  readl_relaxed(zj_m + 0x4000 + 0x00),
				  readl_relaxed(zj_m + 0x4000 + 0x30),
				  phys_enc->hw_pp ?
					readl_relaxed(phys_enc->hw_pp->hw.blk_addr + 0x28) : 0,
				  phys_enc->hw_pp ?
					readl_relaxed(phys_enc->hw_pp->hw.blk_addr + 0x2c) : 0,
				  phys_enc->hw_intf ?
					readl_relaxed(phys_enc->hw_intf->hw.blk_addr + 0x000) : 0,
				  phys_enc->hw_intf ?
					readl_relaxed(phys_enc->hw_intf->hw.blk_addr + 0x004) : 0);
			if (phys_enc->cached_mode.hdisplay)
				DRM_ERROR("zj-usb v373 kickoff#1 mode: %ux%u htotal=%u vtotal=%u\n",
					  phys_enc->cached_mode.hdisplay,
					  phys_enc->cached_mode.vdisplay,
					  phys_enc->cached_mode.htotal,
					  phys_enc->cached_mode.vtotal);
			/*
			 * ═══ zijin v337：补 LM / CTL_LAYER / PP tear-check 读回 ═══
			 * v337 实测 SSPP/CTL/INTF 都对，PP 仍 pp_out_line=0 ⟹ 断在
			 * LM→PP 或 PP 的 tear check（CMD 模式靠 TE 启动帧）。
			 *   CTL_LAYER(lm) = 0x000 + 4*lm  （stage 位）
			 *   LM_0 base = mmio + 0x44000：LM_OP_MODE(0x00) / LM_OUT_SIZE(0x04)
			 *   PP：PP_TEAR_CHECK_EN(0x00) / PP_SYNC_CONFIG_VSYNC(0x04) /
			 *       PP_SYNC_CONFIG_HEIGHT(0x08) / PP_START_POS(0x1c)
			 */
			DRM_ERROR("zj-usb v373 ctl_layer0..3: 0x%x 0x%x 0x%x 0x%x\n",
				  readl_relaxed(zj_c + 0x000),
				  readl_relaxed(zj_c + 0x004),
				  readl_relaxed(zj_c + 0x008),
				  readl_relaxed(zj_c + 0x00c));
			DRM_ERROR("zj-usb v373 lm0: op_mode=0x%x out_size=0x%x border=0x%x\n",
				  readl_relaxed(zj_m + 0x44000 + 0x00),
				  readl_relaxed(zj_m + 0x44000 + 0x04),
				  readl_relaxed(zj_m + 0x44000 + 0x08));
			/*
			 * ═══ zijin v337：读回 INTF 的 tear check 配置 ═══
			 * v326 只读了 PP 的 tear 寄存器（全 0），但 has_intf_te=1 时
			 * tear check 是配在 **INTF** 上的（dpu_encoder_phys_cmd.c:684）。
			 * INTF_TEAR_* 在 dpu_hw_intf.c 里是 INTF 基址 + 0x280..0x2B4；
			 * 真机 `qcom,sde-intf-tear-irq-off` 指向 INTF 基址 + 0x800，
			 * 两个候选偏移都读一遍，看配置到底落在哪。
			 * （另：tear **中断**基址 0x34800+0x1000*intf，intf_1=0x35800
			 *   与真机 DT 一致，无需改；key171 的 TE 计数是真实中断。）
			 */
			if (phys_enc->hw_intf) {
				void __iomem *zj_i = phys_enc->hw_intf->hw.blk_addr;

				DRM_ERROR("zj-usb v373 intf tear@0x280: en=0x%x vsync=0x%x height=0x%x start=0x%x\n",
					  readl_relaxed(zj_i + 0x284),
					  readl_relaxed(zj_i + 0x288),
					  readl_relaxed(zj_i + 0x28c),
					  readl_relaxed(zj_i + 0x2a0));
				DRM_ERROR("zj-usb v373 intf tear@0x800: en=0x%x vsync=0x%x height=0x%x start=0x%x\n",
					  readl_relaxed(zj_i + 0x804),
					  readl_relaxed(zj_i + 0x808),
					  readl_relaxed(zj_i + 0x80c),
					  readl_relaxed(zj_i + 0x820));
			}
			/*
			 * ═══ zijin v337：INTF 侧 vsync 源 / 行计数 / autorefresh ═══
			 * v337 确认 tear check 已使能且参数正确，但 PP 仍 pp_out_line=0。
			 * 补读：
			 *   0x280 INTF_TEAR_MDP_VSYNC_SEL   ⟹ vsync 源选对没有
			 *   0x2AC INTF_TEAR_OUT_LINE_COUNT  ⟹ INTF 输出了多少行
			 *   0x2B0 INTF_TEAR_LINE_COUNT      ⟹ INTF 目标行数
			 *   0x2B4 INTF_TEAR_AUTOREFRESH_CONFIG
			 */
			if (phys_enc->hw_intf) {
				void __iomem *zj_i2 = phys_enc->hw_intf->hw.blk_addr;

				DRM_ERROR("zj-usb v373 intf: vsync_sel=0x%x out_line=0x%x line=0x%x autorefresh=0x%x\n",
					  readl_relaxed(zj_i2 + 0x280),
					  readl_relaxed(zj_i2 + 0x2ac),
					  readl_relaxed(zj_i2 + 0x2b0),
					  readl_relaxed(zj_i2 + 0x2b4));
			}
			/*
			 * ═══ zijin v337：top 块与 PP 的寄存器整段扫描 ═══
			 *
			 * v337 实测 `intf line=0x74`(116) 在走，但 `pp out_line=0`、
			 * 且 FIX3 key138(SSPP_TOP0 status 累积 OR)=0（硬件一个 TOP0 中断都没置）。
			 * 两个可能：① PP 的 0x28/0x2c 不是本机的行计数寄存器；
			 *          ② top 块的中断状态寄存器不在驱动写死的 0x014。
			 * 这里把 top 块 0x00~0x3C 和 PP 0x00~0x3C 各读 16 个字，
			 * 看哪些寄存器有值/在变。
			 */
			{
				void __iomem *zj_t = phys_enc->dpu_kms->mmio;
				void __iomem *zj_p = phys_enc->hw_pp ?
					phys_enc->hw_pp->hw.blk_addr : NULL;
				int zj_k;

				for (zj_k = 0; zj_k < 16; zj_k += 4)
					DRM_ERROR("zj-usb v373 top[%02x]: %08x %08x %08x %08x\n",
						  zj_k * 4,
						  readl_relaxed(zj_t + zj_k * 4),
						  readl_relaxed(zj_t + zj_k * 4 + 4),
						  readl_relaxed(zj_t + zj_k * 4 + 8),
						  readl_relaxed(zj_t + zj_k * 4 + 12));
				if (zj_p)
					for (zj_k = 0; zj_k < 16; zj_k += 4)
						DRM_ERROR("zj-usb v373 pp[%02x]: %08x %08x %08x %08x\n",
							  zj_k * 4,
							  readl_relaxed(zj_p + zj_k * 4),
							  readl_relaxed(zj_p + zj_k * 4 + 4),
							  readl_relaxed(zj_p + zj_k * 4 + 8),
							  readl_relaxed(zj_p + zj_k * 4 + 12));
			}
			if (phys_enc->hw_pp)
				DRM_ERROR("zj-usb v373 pp: tear_en=0x%x sync_vsync=0x%x sync_h=0x%x start_pos=0x%x\n",
					  readl_relaxed(phys_enc->hw_pp->hw.blk_addr + 0x00),
					  readl_relaxed(phys_enc->hw_pp->hw.blk_addr + 0x04),
					  readl_relaxed(phys_enc->hw_pp->hw.blk_addr + 0x08),
					  readl_relaxed(phys_enc->hw_pp->hw.blk_addr + 0x1c));
		}
	}

	/*
	 * ═══ zijin v337：首次 kickoff 前先关掉 bootloader 留下的 INTF autorefresh ═══
	 *
	 * 【v330/v331 实测】kickoff#1 时 `INTF_TEAR_AUTOREFRESH_CONFIG`=0x80000001，
	 *   而驱动里 `disable_autorefresh()` 是排在 `_dpu_encoder_phys_cmd_wait_for_idle()`
	 *   **之后**（`dpu_encoder_phys_cmd_enable_te()`，本文件 1016 行）。
	 *   ⟹ 首次 kickoff 时 autorefresh 还开着（bootloader 显示 mi logo 留下的），
	 *     DPU 不推帧 ⟹ pp_done 永远不来 ⟹ 等待超时之后才去关它。顺序反了。
	 *
	 * 【本轮】首次 kickoff 在 trigger 之前先调一次 `enable_te()`（它内部就是
	 *   connect_external_te(false) → setup_autorefresh_config(0,false) → 轮询 →
	 *   connect_external_te(true) 的标准序列），把 autorefresh 关掉再推第一帧。
	 *   同时打印 kickoff 序号，看关掉之后后续帧有没有走起来。
	 */
	{
		static bool zj_first_ko = true;
		static int zj_ko_cnt;

		zj_ko_cnt++;
		if (zj_ko_cnt <= 5 || zj_ko_cnt % 20 == 0)
			DRM_ERROR("zj-usb v373 kickoff#%d\n", zj_ko_cnt);

		if (zj_first_ko) {
			zj_first_ko = false;
			DRM_ERROR("zj-usb v373 kickoff: pre-disable autorefresh\n");
			dpu_encoder_phys_cmd_enable_te(phys_enc);
			if (phys_enc->hw_intf) {
				void __iomem *zj_ib = phys_enc->hw_intf->hw.blk_addr;

				DRM_ERROR("zj-usb v373 autorefresh now=0x%x\n",
					  readl_relaxed(zj_ib + 0x2b4));
				/*
				 * ═══ zijin v337：CMD 模式也打开 INTF 时序引擎 ═══
				 *
				 * v333 实测：autorefresh 已成功关掉（0x80000001→0x1）、
				 * 后续 kickoff#2/#3 也来了，但 PP 仍 out_line=0、pp_done=0，
				 * 且 kickoff#1 判据里 `intf: en=0x0`——INTF 时序引擎是关的。
				 * INTF 不产生帧时序 ⟹ 整条流水线不推帧。
				 *
				 * 【重要】v324 曾判「开 INTF 时序引擎有害」，但那是在 v330 修掉
				 * msm_dsi_phy_set_continuous_clock() 挂死**之前**测的，
				 * 那次很可能死在同一个挂死点上。系统稳定后重测。
				 * INTF_TIMING_ENGINE_EN 偏移 = 0x000（dpu_hw_intf.c:17）。
				 */
				/* zijin v373: 5.4 亮屏 INTF_TIMING_ENGINE_EN(0x000)=0，
				 * 6.12 CMD 模式本来就不开它，v337 手动打开是多余动作，去掉。 */
				DRM_ERROR("zj-usb v373 intf timing_en now=0x%x (untouched)\n",
					  readl_relaxed(zj_ib + 0x000));
			}
		}
	}

	/*
	 * Mark kickoff request as outstanding. If there are more than one,
	 * outstanding, then we have to wait for the previous one to complete
	 */
	ret = _dpu_encoder_phys_cmd_wait_for_idle(phys_enc, true);
	if (ret) {
		/* force pending_kickoff_cnt 0 to discard failed kickoff */
		atomic_set(&phys_enc->pending_kickoff_cnt, 0);
		DRM_ERROR("failed wait_for_idle: id:%u ret:%d pp:%d\n",
			  DRMID(phys_enc->parent), ret,
			  phys_enc->hw_pp->idx - PINGPONG_0);
	}

	dpu_encoder_phys_cmd_enable_te(phys_enc);

	DPU_DEBUG_CMDENC(cmd_enc, "pp:%d pending_cnt %d\n",
			phys_enc->hw_pp->idx - PINGPONG_0,
			atomic_read(&phys_enc->pending_kickoff_cnt));
}

static void dpu_encoder_phys_cmd_enable_te(struct dpu_encoder_phys *phys_enc)
{
	if (!phys_enc)
		return;
	if (!dpu_encoder_phys_cmd_is_master(phys_enc))
		return;

	if (phys_enc->has_intf_te) {
		if (!phys_enc->hw_intf->ops.disable_autorefresh)
			return;

		phys_enc->hw_intf->ops.disable_autorefresh(
				phys_enc->hw_intf,
				DRMID(phys_enc->parent),
				phys_enc->cached_mode.vdisplay);
	} else {
		if (!phys_enc->hw_pp ||
		    !phys_enc->hw_pp->ops.disable_autorefresh)
			return;

		phys_enc->hw_pp->ops.disable_autorefresh(
				phys_enc->hw_pp,
				DRMID(phys_enc->parent),
				phys_enc->cached_mode.vdisplay);
	}
}

static int _dpu_encoder_phys_cmd_wait_for_ctl_start(
		struct dpu_encoder_phys *phys_enc)
{
	struct dpu_encoder_phys_cmd *cmd_enc =
			to_dpu_encoder_phys_cmd(phys_enc);
	struct dpu_encoder_wait_info wait_info = {};
	unsigned int seq, before;
	int ret;

	seq = zj_ctl_enter(phys_enc);
	before = atomic_read(&phys_enc->pending_ctlstart_cnt);
	wait_info.wq = &phys_enc->pending_kickoff_wq;
	wait_info.atomic_cnt = &phys_enc->pending_ctlstart_cnt;
	wait_info.timeout_ms = KICKOFF_TIMEOUT_MS;

	ret = dpu_encoder_helper_wait_for_irq(phys_enc,
			phys_enc->irq[INTR_IDX_CTL_START],
			dpu_encoder_phys_cmd_ctl_start_irq,
			&wait_info);
	zj_ctl_exit(seq, before, atomic_read(wait_info.atomic_cnt),
		    ret, wait_info.zj_poll);
	if (ret == -ETIMEDOUT) {
		DPU_ERROR_CMDENC(cmd_enc, "ctl start interrupt wait failed\n");
		ret = -EINVAL;
	} else if (!ret)
		ret = 0;

	return ret;
}

static int dpu_encoder_phys_cmd_wait_for_tx_complete(
		struct dpu_encoder_phys *phys_enc)
{
	int rc;

	rc = _dpu_encoder_phys_cmd_wait_for_idle(phys_enc, false);
	if (rc) {
		DRM_ERROR("failed wait_for_idle: id:%u ret:%d intf:%d\n",
			  DRMID(phys_enc->parent), rc,
			  phys_enc->hw_intf->idx - INTF_0);
	}

	return rc;
}

static int dpu_encoder_phys_cmd_wait_for_commit_done(
		struct dpu_encoder_phys *phys_enc)
{
	extern void zj_fix3(unsigned int key, long val);
	static unsigned long zj_ctlstart_to_cnt;
	extern void zj_display_wait(bool tx, int rc, bool pending, bool reset_needed);
	bool tx, pending = false, reset_needed = false;
	int rc;

	/* only required for master controller */
	if (!dpu_encoder_phys_cmd_is_master(phys_enc))
		return 0;

	/*
	 * zijin v373: 5.4 这里是无条件等 ctl_start 中断。
	 * 6.12 先读 CTL_START bit0（is_started）决定分支，但 CTL_START 是
	 * 「写 1 触发、硬件启动后自清」的位（5.4 真机亮屏 CTL1 0x01c=0；
	 * v373 日志里 wait_for_idle 打印 ctl_start=0x1 与
	 * "ctl start interrupt wait failed" 并存）。帧一启动该位就回落 0，
	 * is_started() 读到 0 就去等早已被 ctl_start_irq 消费掉的中断
	 * （pending_ctlstart_cnt 已是 0），空等 84ms 超时返回 -EINVAL，
	 * kickoff 失败 → ppdone_timeout → 下次 kickoff 走 hw_reset
	 * （v373 实测 hw_reset 34 次、ctl_start 超时 2 次）。
	 * 5.4 语义下计数为 0 时 wait_event 立即返回成功。
	 */
	zj_fix3(52, phys_enc->hw_ctl->ops.is_started ?
		phys_enc->hw_ctl->ops.is_started(phys_enc->hw_ctl) : 0);

	/* zijin v373: 回 6.12 原版分支（is_started 为真走 wait_for_tx_complete） */
	tx = phys_enc->hw_ctl->ops.is_started(phys_enc->hw_ctl);
	/* detail bit 0: TX path, bit 1: recovery requested. */
	pending = atomic_read(&phys_enc->pending_kickoff_cnt) != 0;
	reset_needed = READ_ONCE(phys_enc->enable_state) == DPU_ENC_ERR_NEEDS_HW_RESET;
	zj_frame(phys_enc, ZJF_WAIT_IN, pending, tx | (reset_needed << 1));
	if (tx) {
		rc = dpu_encoder_phys_cmd_wait_for_tx_complete(phys_enc);
	} else {
		rc = _dpu_encoder_phys_cmd_wait_for_ctl_start(phys_enc);
	}
	zj_frame(phys_enc, ZJF_WAIT_OUT, rc, atomic_read(&phys_enc->pending_kickoff_cnt));
	zj_display_wait(tx, rc, pending, reset_needed);
	if (rc) {
		zj_ctlstart_to_cnt++;
		zj_fix3(54, zj_ctlstart_to_cnt);
	}

	return rc;
}

static void dpu_encoder_phys_cmd_handle_post_kickoff(
		struct dpu_encoder_phys *phys_enc)
{
	/**
	 * re-enable external TE, either for the first time after enabling
	 * or if disabled for Autorefresh
	 */
	_dpu_encoder_phys_cmd_connect_te(phys_enc, true);
}

static void dpu_encoder_phys_cmd_trigger_start(
		struct dpu_encoder_phys *phys_enc)
{
	dpu_encoder_helper_trigger_start(phys_enc);
}

static void dpu_encoder_phys_cmd_init_ops(
		struct dpu_encoder_phys_ops *ops)
{
	ops->is_master = dpu_encoder_phys_cmd_is_master;
	ops->atomic_mode_set = dpu_encoder_phys_cmd_atomic_mode_set;
	ops->enable = dpu_encoder_phys_cmd_enable;
	ops->disable = dpu_encoder_phys_cmd_disable;
	ops->control_vblank_irq = dpu_encoder_phys_cmd_control_vblank_irq;
	ops->wait_for_commit_done = dpu_encoder_phys_cmd_wait_for_commit_done;
	ops->prepare_for_kickoff = dpu_encoder_phys_cmd_prepare_for_kickoff;
	ops->wait_for_tx_complete = dpu_encoder_phys_cmd_wait_for_tx_complete;
	ops->trigger_start = dpu_encoder_phys_cmd_trigger_start;
	ops->needs_single_flush = dpu_encoder_phys_cmd_needs_single_flush;
	ops->irq_enable = dpu_encoder_phys_cmd_irq_enable;
	ops->irq_disable = dpu_encoder_phys_cmd_irq_disable;
	ops->restore = dpu_encoder_phys_cmd_enable_helper;
	ops->prepare_idle_pc = dpu_encoder_phys_cmd_prepare_idle_pc;
	ops->handle_post_kickoff = dpu_encoder_phys_cmd_handle_post_kickoff;
	ops->get_line_count = dpu_encoder_phys_cmd_get_line_count;
}

struct dpu_encoder_phys *dpu_encoder_phys_cmd_init(struct drm_device *dev,
		struct dpu_enc_phys_init_params *p)
{
	struct dpu_encoder_phys *phys_enc = NULL;
	struct dpu_encoder_phys_cmd *cmd_enc = NULL;

	DPU_DEBUG("intf\n");

	cmd_enc = drmm_kzalloc(dev, sizeof(*cmd_enc), GFP_KERNEL);
	if (!cmd_enc) {
		DPU_ERROR("failed to allocate\n");
		return ERR_PTR(-ENOMEM);
	}
	phys_enc = &cmd_enc->base;

	dpu_encoder_phys_init(phys_enc, p);

	mutex_init(&phys_enc->vblank_ctl_lock);
	phys_enc->vblank_refcount = 0;

	dpu_encoder_phys_cmd_init_ops(&phys_enc->ops);
	phys_enc->intf_mode = INTF_MODE_CMD;
	cmd_enc->stream_sel = 0;

	if (!phys_enc->hw_intf) {
		DPU_ERROR_CMDENC(cmd_enc, "no INTF provided\n");
		return ERR_PTR(-EINVAL);
	}

	/* DPU before 5.0 use PINGPONG for TE handling */
	if (phys_enc->dpu_kms->catalog->mdss_ver->core_major_ver >= 5)
		phys_enc->has_intf_te = true;

	if (phys_enc->has_intf_te && !phys_enc->hw_intf->ops.enable_tearcheck) {
		DPU_ERROR_CMDENC(cmd_enc, "tearcheck not supported\n");
		return ERR_PTR(-EINVAL);
	}

	atomic_set(&cmd_enc->pending_vblank_cnt, 0);
	init_waitqueue_head(&cmd_enc->pending_vblank_wq);

	DPU_DEBUG_CMDENC(cmd_enc, "created\n");

	return phys_enc;
}
