// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2013 Red Hat
 * Copyright (c) 2014-2018, The Linux Foundation. All rights reserved.
 * Copyright (c) 2022 Qualcomm Innovation Center, Inc. All rights reserved.
 *
 * Author: Rob Clark <robdclark@gmail.com>
 */

#define pr_fmt(fmt)	"[drm:%s:%d] " fmt, __func__, __LINE__

#include <linux/debugfs.h>
#include <linux/dma-buf.h>
#include <linux/of_irq.h>
#include <linux/pm_opp.h>
#include <linux/io.h>
#include <linux/bitops.h>
#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/delay.h>
#include <linux/seq_buf.h>

#include <drm/drm_crtc.h>
#include <drm/drm_drv.h>
#include <drm/drm_file.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_property.h>
#include <drm/drm_vblank.h>
#include <drm/drm_writeback.h>

#include "msm_drv.h"
#include "msm_mmu.h"
#include "msm_mdss.h"
#include "msm_gem.h"
#include "disp/msm_disp_snapshot.h"

#include "dpu_core_irq.h"
#include "dpu_crtc.h"
#include "dpu_encoder.h"
#include "dpu_formats.h"
#include "dpu_hw_vbif.h"
#include "dpu_kms.h"
#include "dpu_plane.h"
#include "dpu_vbif.h"
#include "dpu_writeback.h"

#define CREATE_TRACE_POINTS
#include "dpu_trace.h"

/*
 * To enable overall DRM driver logging
 * # echo 0x2 > /sys/module/drm/parameters/debug
 *
 * To enable DRM driver h/w logging
 * # echo <mask> > /sys/kernel/debug/dri/0/debug/hw_log_mask
 *
 * See dpu_hw_mdss.h for h/w logging mask definitions (search for DPU_DBG_MASK_)
 */
#define DPU_DEBUGFS_DIR "msm_dpu"
#define DPU_DEBUGFS_HWMASKNAME "hw_log_mask"

static int dpu_kms_hw_init(struct msm_kms *kms);
static void _dpu_kms_mmu_destroy(struct dpu_kms *dpu_kms);

#ifdef CONFIG_DEBUG_FS
static int _dpu_danger_signal_status(struct seq_file *s,
		bool danger_status)
{
	struct dpu_danger_safe_status status;
	struct dpu_kms *kms = s->private;
	int i;

	if (!kms->hw_mdp) {
		DPU_ERROR("invalid arg(s)\n");
		return 0;
	}

	memset(&status, 0, sizeof(struct dpu_danger_safe_status));

	pm_runtime_get_sync(&kms->pdev->dev);
	if (danger_status) {
		seq_puts(s, "\nDanger signal status:\n");
		if (kms->hw_mdp->ops.get_danger_status)
			kms->hw_mdp->ops.get_danger_status(kms->hw_mdp,
					&status);
	} else {
		seq_puts(s, "\nSafe signal status:\n");
		if (kms->hw_mdp->ops.get_safe_status)
			kms->hw_mdp->ops.get_safe_status(kms->hw_mdp,
					&status);
	}
	pm_runtime_put_sync(&kms->pdev->dev);

	seq_printf(s, "MDP     :  0x%x\n", status.mdp);

	for (i = SSPP_VIG0; i < SSPP_MAX; i++)
		seq_printf(s, "SSPP%d   :  0x%x  \n", i - SSPP_VIG0,
				status.sspp[i]);
	seq_puts(s, "\n");

	return 0;
}

static int dpu_debugfs_danger_stats_show(struct seq_file *s, void *v)
{
	return _dpu_danger_signal_status(s, true);
}
DEFINE_SHOW_ATTRIBUTE(dpu_debugfs_danger_stats);

static int dpu_debugfs_safe_stats_show(struct seq_file *s, void *v)
{
	return _dpu_danger_signal_status(s, false);
}
DEFINE_SHOW_ATTRIBUTE(dpu_debugfs_safe_stats);

static ssize_t _dpu_plane_danger_read(struct file *file,
			char __user *buff, size_t count, loff_t *ppos)
{
	struct dpu_kms *kms = file->private_data;
	int len;
	char buf[40];

	len = scnprintf(buf, sizeof(buf), "%d\n", !kms->has_danger_ctrl);

	return simple_read_from_buffer(buff, count, ppos, buf, len);
}

static void _dpu_plane_set_danger_state(struct dpu_kms *kms, bool enable)
{
	struct drm_plane *plane;

	drm_for_each_plane(plane, kms->dev) {
		if (plane->fb && plane->state) {
			dpu_plane_danger_signal_ctrl(plane, enable);
			DPU_DEBUG("plane:%d img:%dx%d ",
				plane->base.id, plane->fb->width,
				plane->fb->height);
			DPU_DEBUG("src[%d,%d,%d,%d] dst[%d,%d,%d,%d]\n",
				plane->state->src_x >> 16,
				plane->state->src_y >> 16,
				plane->state->src_w >> 16,
				plane->state->src_h >> 16,
				plane->state->crtc_x, plane->state->crtc_y,
				plane->state->crtc_w, plane->state->crtc_h);
		} else {
			DPU_DEBUG("Inactive plane:%d\n", plane->base.id);
		}
	}
}

static ssize_t _dpu_plane_danger_write(struct file *file,
		    const char __user *user_buf, size_t count, loff_t *ppos)
{
	struct dpu_kms *kms = file->private_data;
	int disable_panic;
	int ret;

	ret = kstrtouint_from_user(user_buf, count, 0, &disable_panic);
	if (ret)
		return ret;

	if (disable_panic) {
		/* Disable panic signal for all active pipes */
		DPU_DEBUG("Disabling danger:\n");
		_dpu_plane_set_danger_state(kms, false);
		kms->has_danger_ctrl = false;
	} else {
		/* Enable panic signal for all active pipes */
		DPU_DEBUG("Enabling danger:\n");
		kms->has_danger_ctrl = true;
		_dpu_plane_set_danger_state(kms, true);
	}

	return count;
}

static const struct file_operations dpu_plane_danger_enable = {
	.open = simple_open,
	.read = _dpu_plane_danger_read,
	.write = _dpu_plane_danger_write,
};

static void dpu_debugfs_danger_init(struct dpu_kms *dpu_kms,
		struct dentry *parent)
{
	struct dentry *entry = debugfs_create_dir("danger", parent);

	debugfs_create_file("danger_status", 0600, entry,
			dpu_kms, &dpu_debugfs_danger_stats_fops);
	debugfs_create_file("safe_status", 0600, entry,
			dpu_kms, &dpu_debugfs_safe_stats_fops);
	debugfs_create_file("disable_danger", 0600, entry,
			dpu_kms, &dpu_plane_danger_enable);

}

/*
 * Companion structure for dpu_debugfs_create_regset32.
 */
struct dpu_debugfs_regset32 {
	uint32_t offset;
	uint32_t blk_len;
	struct dpu_kms *dpu_kms;
};

static int dpu_regset32_show(struct seq_file *s, void *data)
{
	struct dpu_debugfs_regset32 *regset = s->private;
	struct dpu_kms *dpu_kms = regset->dpu_kms;
	void __iomem *base;
	uint32_t i, addr;

	if (!dpu_kms->mmio)
		return 0;

	base = dpu_kms->mmio + regset->offset;

	/* insert padding spaces, if needed */
	if (regset->offset & 0xF) {
		seq_printf(s, "[%x]", regset->offset & ~0xF);
		for (i = 0; i < (regset->offset & 0xF); i += 4)
			seq_puts(s, "         ");
	}

	pm_runtime_get_sync(&dpu_kms->pdev->dev);

	/* main register output */
	for (i = 0; i < regset->blk_len; i += 4) {
		addr = regset->offset + i;
		if ((addr & 0xF) == 0x0)
			seq_printf(s, i ? "\n[%x]" : "[%x]", addr);
		seq_printf(s, " %08x", readl_relaxed(base + i));
	}
	seq_puts(s, "\n");
	pm_runtime_put_sync(&dpu_kms->pdev->dev);

	return 0;
}
DEFINE_SHOW_ATTRIBUTE(dpu_regset32);

void dpu_debugfs_create_regset32(const char *name, umode_t mode,
		void *parent,
		uint32_t offset, uint32_t length, struct dpu_kms *dpu_kms)
{
	struct dpu_debugfs_regset32 *regset;

	if (WARN_ON(!name || !dpu_kms || !length))
		return;

	regset = devm_kzalloc(&dpu_kms->pdev->dev, sizeof(*regset), GFP_KERNEL);
	if (!regset)
		return;

	/* make sure offset is a multiple of 4 */
	regset->offset = round_down(offset, 4);
	regset->blk_len = length;
	regset->dpu_kms = dpu_kms;

	debugfs_create_file(name, mode, parent, regset, &dpu_regset32_fops);
}

static void dpu_debugfs_sspp_init(struct dpu_kms *dpu_kms, struct dentry *debugfs_root)
{
	struct dentry *entry = debugfs_create_dir("sspp", debugfs_root);
	int i;

	if (IS_ERR(entry))
		return;

	for (i = SSPP_NONE; i < SSPP_MAX; i++) {
		struct dpu_hw_sspp *hw = dpu_rm_get_sspp(&dpu_kms->rm, i);

		if (!hw)
			continue;

		_dpu_hw_sspp_init_debugfs(hw, dpu_kms, entry);
	}
}

static int dpu_kms_debugfs_init(struct msm_kms *kms, struct drm_minor *minor)
{
	struct dpu_kms *dpu_kms = to_dpu_kms(kms);
	void *p = dpu_hw_util_get_log_mask_ptr();
	struct dentry *entry;

	if (!p)
		return -EINVAL;

	/* Only create a set of debugfs for the primary node, ignore render nodes */
	if (minor->type != DRM_MINOR_PRIMARY)
		return 0;

	entry = debugfs_create_dir("debug", minor->debugfs_root);

	debugfs_create_x32(DPU_DEBUGFS_HWMASKNAME, 0600, entry, p);

	dpu_debugfs_danger_init(dpu_kms, entry);
	dpu_debugfs_vbif_init(dpu_kms, entry);
	dpu_debugfs_core_irq_init(dpu_kms, entry);
	dpu_debugfs_sspp_init(dpu_kms, entry);

	return dpu_core_perf_debugfs_init(dpu_kms, entry);
}
#endif

/* Global/shared object state funcs */

/*
 * This is a helper that returns the private state currently in operation.
 * Note that this would return the "old_state" if called in the atomic check
 * path, and the "new_state" after the atomic swap has been done.
 */
struct dpu_global_state *
dpu_kms_get_existing_global_state(struct dpu_kms *dpu_kms)
{
	return to_dpu_global_state(dpu_kms->global_state.state);
}

/*
 * This acquires the modeset lock set aside for global state, creates
 * a new duplicated private object state.
 */
struct dpu_global_state *dpu_kms_get_global_state(struct drm_atomic_state *s)
{
	struct msm_drm_private *priv = s->dev->dev_private;
	struct dpu_kms *dpu_kms = to_dpu_kms(priv->kms);
	struct drm_private_state *priv_state;

	priv_state = drm_atomic_get_private_obj_state(s,
						&dpu_kms->global_state);
	if (IS_ERR(priv_state))
		return ERR_CAST(priv_state);

	return to_dpu_global_state(priv_state);
}

static struct drm_private_state *
dpu_kms_global_duplicate_state(struct drm_private_obj *obj)
{
	struct dpu_global_state *state;

	state = kmemdup(obj->state, sizeof(*state), GFP_KERNEL);
	if (!state)
		return NULL;

	__drm_atomic_helper_private_obj_duplicate_state(obj, &state->base);

	return &state->base;
}

static void dpu_kms_global_destroy_state(struct drm_private_obj *obj,
				      struct drm_private_state *state)
{
	struct dpu_global_state *dpu_state = to_dpu_global_state(state);

	kfree(dpu_state);
}

static void dpu_kms_global_print_state(struct drm_printer *p,
				       const struct drm_private_state *state)
{
	const struct dpu_global_state *global_state = to_dpu_global_state(state);

	dpu_rm_print_state(p, global_state);
}

static const struct drm_private_state_funcs dpu_kms_global_state_funcs = {
	.atomic_duplicate_state = dpu_kms_global_duplicate_state,
	.atomic_destroy_state = dpu_kms_global_destroy_state,
	.atomic_print_state = dpu_kms_global_print_state,
};

static int dpu_kms_global_obj_init(struct dpu_kms *dpu_kms)
{
	struct dpu_global_state *state;

	state = kzalloc(sizeof(*state), GFP_KERNEL);
	if (!state)
		return -ENOMEM;

	drm_atomic_private_obj_init(dpu_kms->dev, &dpu_kms->global_state,
				    &state->base,
				    &dpu_kms_global_state_funcs);

	state->rm = &dpu_kms->rm;

	return 0;
}

static void dpu_kms_global_obj_fini(struct dpu_kms *dpu_kms)
{
	drm_atomic_private_obj_fini(&dpu_kms->global_state);
}

static int dpu_kms_parse_data_bus_icc_path(struct dpu_kms *dpu_kms)
{
	struct icc_path *path0;
	struct icc_path *path1;
	struct device *dpu_dev = &dpu_kms->pdev->dev;

	path0 = msm_icc_get(dpu_dev, "mdp0-mem");
	path1 = msm_icc_get(dpu_dev, "mdp1-mem");

	if (IS_ERR_OR_NULL(path0))
		return PTR_ERR_OR_ZERO(path0);

	dpu_kms->path[0] = path0;
	dpu_kms->num_paths = 1;

	if (!IS_ERR_OR_NULL(path1)) {
		dpu_kms->path[1] = path1;
		dpu_kms->num_paths++;
	}
	return 0;
}

static int dpu_kms_enable_vblank(struct msm_kms *kms, struct drm_crtc *crtc)
{
	return dpu_crtc_vblank(crtc, true);
}

static void dpu_kms_disable_vblank(struct msm_kms *kms, struct drm_crtc *crtc)
{
	dpu_crtc_vblank(crtc, false);
}

static void dpu_kms_enable_commit(struct msm_kms *kms)
{
	struct dpu_kms *dpu_kms = to_dpu_kms(kms);
	pm_runtime_get_sync(&dpu_kms->pdev->dev);
}

static void dpu_kms_disable_commit(struct msm_kms *kms)
{
	struct dpu_kms *dpu_kms = to_dpu_kms(kms);
	pm_runtime_put_sync(&dpu_kms->pdev->dev);
}

static void dpu_kms_flush_commit(struct msm_kms *kms, unsigned crtc_mask)
{
	struct dpu_kms *dpu_kms = to_dpu_kms(kms);
	struct drm_crtc *crtc;

	for_each_crtc_mask(dpu_kms->dev, crtc, crtc_mask) {
		if (!crtc->state->active)
			continue;

		trace_dpu_kms_commit(DRMID(crtc));
		dpu_crtc_commit_kickoff(crtc);
	}
}

static void dpu_kms_complete_commit(struct msm_kms *kms, unsigned crtc_mask)
{
	struct dpu_kms *dpu_kms = to_dpu_kms(kms);
	struct drm_crtc *crtc;

	DPU_ATRACE_BEGIN("kms_complete_commit");

	for_each_crtc_mask(dpu_kms->dev, crtc, crtc_mask)
		dpu_crtc_complete_commit(crtc);

	DPU_ATRACE_END("kms_complete_commit");
}

static void dpu_kms_wait_for_commit_done(struct msm_kms *kms,
		struct drm_crtc *crtc)
{
	struct drm_encoder *encoder;
	struct drm_device *dev;
	int ret;

	if (!kms || !crtc || !crtc->state) {
		DPU_ERROR("invalid params\n");
		return;
	}

	dev = crtc->dev;

	if (!crtc->state->enable) {
		DPU_DEBUG("[crtc:%d] not enable\n", crtc->base.id);
		return;
	}

	if (!drm_atomic_crtc_effectively_active(crtc->state)) {
		DPU_DEBUG("[crtc:%d] not active\n", crtc->base.id);
		return;
	}

	list_for_each_entry(encoder, &dev->mode_config.encoder_list, head) {
		if (encoder->crtc != crtc)
			continue;
		/*
		 * Wait for post-flush if necessary to delay before
		 * plane_cleanup. For example, wait for vsync in case of video
		 * mode panels. This may be a no-op for command mode panels.
		 */
		trace_dpu_kms_wait_for_commit_done(DRMID(crtc));
		ret = dpu_encoder_wait_for_commit_done(encoder);
		if (ret && ret != -EWOULDBLOCK) {
			DPU_ERROR("wait for commit done returned %d\n", ret);
			break;
		}
	}
}

static void dpu_kms_wait_flush(struct msm_kms *kms, unsigned crtc_mask)
{
	struct dpu_kms *dpu_kms = to_dpu_kms(kms);
	struct drm_crtc *crtc;

	for_each_crtc_mask(dpu_kms->dev, crtc, crtc_mask)
		dpu_kms_wait_for_commit_done(kms, crtc);
}

static const char *dpu_vsync_sources[] = {
	[DPU_VSYNC_SOURCE_GPIO_0] = "mdp_vsync_p",
	[DPU_VSYNC_SOURCE_GPIO_1] = "mdp_vsync_s",
	[DPU_VSYNC_SOURCE_GPIO_2] = "mdp_vsync_e",
	[DPU_VSYNC_SOURCE_INTF_0] = "mdp_intf0",
	[DPU_VSYNC_SOURCE_INTF_1] = "mdp_intf1",
	[DPU_VSYNC_SOURCE_INTF_2] = "mdp_intf2",
	[DPU_VSYNC_SOURCE_INTF_3] = "mdp_intf3",
	[DPU_VSYNC_SOURCE_WD_TIMER_0] = "timer0",
	[DPU_VSYNC_SOURCE_WD_TIMER_1] = "timer1",
	[DPU_VSYNC_SOURCE_WD_TIMER_2] = "timer2",
	[DPU_VSYNC_SOURCE_WD_TIMER_3] = "timer3",
	[DPU_VSYNC_SOURCE_WD_TIMER_4] = "timer4",
};

static int dpu_kms_dsi_set_te_source(struct msm_display_info *info,
				     struct msm_dsi *dsi)
{
	const char *te_source = msm_dsi_get_te_source(dsi);
	int i;

	if (!te_source) {
		info->vsync_source = DPU_VSYNC_SOURCE_GPIO_0;
		return 0;
	}

	/* we can not use match_string since dpu_vsync_sources is a sparse array */
	for (i = 0; i < ARRAY_SIZE(dpu_vsync_sources); i++) {
		if (dpu_vsync_sources[i] &&
		    !strcmp(dpu_vsync_sources[i], te_source)) {
			info->vsync_source = i;
			return 0;
		}
	}

	return -EINVAL;
}

static int _dpu_kms_initialize_dsi(struct drm_device *dev,
				    struct msm_drm_private *priv,
				    struct dpu_kms *dpu_kms)
{
	struct drm_encoder *encoder = NULL;
	struct msm_display_info info;
	int i, rc = 0;

	/* zijin v168：key11 —— DSI 是否真的 bind 进了 priv->dsi[]。
	 * 只有 aggregate 绑上之后才会走到这里，所以 key11=1 同时证明
	 * msm_drm_bind 成功且 dsi_bind() 返回 0。 */
	{
		extern void zj_fix(unsigned int key, long val);
		zj_fix(11, (priv->dsi[0] || priv->dsi[1]) ? 1 : 0);
	}

	if (!(priv->dsi[0] || priv->dsi[1]))
		return rc;

	/*
	 * We support following confiurations:
	 * - Single DSI host (dsi0 or dsi1)
	 * - Two independent DSI hosts
	 * - Bonded DSI0 and DSI1 hosts
	 *
	 * TODO: Support swapping DSI0 and DSI1 in the bonded setup.
	 */
	for (i = 0; i < ARRAY_SIZE(priv->dsi); i++) {
		int other = (i + 1) % 2;

		if (!priv->dsi[i])
			continue;

		if (msm_dsi_is_bonded_dsi(priv->dsi[i]) &&
		    !msm_dsi_is_master_dsi(priv->dsi[i]))
			continue;

		memset(&info, 0, sizeof(info));
		info.intf_type = INTF_DSI;

		info.h_tile_instance[info.num_of_h_tiles++] = i;
		if (msm_dsi_is_bonded_dsi(priv->dsi[i]))
			info.h_tile_instance[info.num_of_h_tiles++] = other;

		info.is_cmd_mode = msm_dsi_is_cmd_mode(priv->dsi[i]);

		rc = dpu_kms_dsi_set_te_source(&info, priv->dsi[i]);
		if (rc) {
			DPU_ERROR("failed to identify TE source for dsi display\n");
			return rc;
		}

		encoder = dpu_encoder_init(dev, DRM_MODE_ENCODER_DSI, &info);
		if (IS_ERR(encoder)) {
			DPU_ERROR("encoder init failed for dsi display\n");
			return PTR_ERR(encoder);
		}

		rc = msm_dsi_modeset_init(priv->dsi[i], dev, encoder);
		if (rc) {
			DPU_ERROR("modeset_init failed for dsi[%d], rc = %d\n",
				i, rc);
			break;
		}

		if (msm_dsi_is_bonded_dsi(priv->dsi[i]) && priv->dsi[other]) {
			rc = msm_dsi_modeset_init(priv->dsi[other], dev, encoder);
			if (rc) {
				DPU_ERROR("modeset_init failed for dsi[%d], rc = %d\n",
					other, rc);
				break;
			}
		}
	}

	return rc;
}

static int _dpu_kms_initialize_displayport(struct drm_device *dev,
					    struct msm_drm_private *priv,
					    struct dpu_kms *dpu_kms)
{
	struct drm_encoder *encoder = NULL;
	struct msm_display_info info;
	bool yuv_supported;
	int rc;
	int i;

	for (i = 0; i < ARRAY_SIZE(priv->dp); i++) {
		if (!priv->dp[i])
			continue;

		memset(&info, 0, sizeof(info));
		info.num_of_h_tiles = 1;
		info.h_tile_instance[0] = i;
		info.intf_type = INTF_DP;

		encoder = dpu_encoder_init(dev, DRM_MODE_ENCODER_TMDS, &info);
		if (IS_ERR(encoder)) {
			DPU_ERROR("encoder init failed for dsi display\n");
			return PTR_ERR(encoder);
		}

		yuv_supported = !!dpu_kms->catalog->cdm;
		rc = msm_dp_modeset_init(priv->dp[i], dev, encoder, yuv_supported);
		if (rc) {
			DPU_ERROR("modeset_init failed for DP, rc = %d\n", rc);
			return rc;
		}
	}

	return 0;
}

static int _dpu_kms_initialize_hdmi(struct drm_device *dev,
				    struct msm_drm_private *priv,
				    struct dpu_kms *dpu_kms)
{
	struct drm_encoder *encoder = NULL;
	struct msm_display_info info;
	int rc;

	if (!priv->hdmi)
		return 0;

	memset(&info, 0, sizeof(info));
	info.num_of_h_tiles = 1;
	info.h_tile_instance[0] = 0;
	info.intf_type = INTF_HDMI;

	encoder = dpu_encoder_init(dev, DRM_MODE_ENCODER_TMDS, &info);
	if (IS_ERR(encoder)) {
		DPU_ERROR("encoder init failed for HDMI display\n");
		return PTR_ERR(encoder);
	}

	rc = msm_hdmi_modeset_init(priv->hdmi, dev, encoder);
	if (rc) {
		DPU_ERROR("modeset_init failed for DP, rc = %d\n", rc);
		return rc;
	}

	return 0;
}

static int _dpu_kms_initialize_writeback(struct drm_device *dev,
		struct msm_drm_private *priv, struct dpu_kms *dpu_kms,
		const u32 *wb_formats, int n_formats)
{
	struct drm_encoder *encoder = NULL;
	struct msm_display_info info;
	const enum dpu_wb wb_idx = WB_2;
	u32 maxlinewidth;
	int rc;

	memset(&info, 0, sizeof(info));

	info.num_of_h_tiles = 1;
	/* use only WB idx 2 instance for DPU */
	info.h_tile_instance[0] = wb_idx;
	info.intf_type = INTF_WB;

	maxlinewidth = dpu_rm_get_wb(&dpu_kms->rm, info.h_tile_instance[0])->caps->maxlinewidth;

	encoder = dpu_encoder_init(dev, DRM_MODE_ENCODER_VIRTUAL, &info);
	if (IS_ERR(encoder)) {
		DPU_ERROR("encoder init failed for dsi display\n");
		return PTR_ERR(encoder);
	}

	rc = dpu_writeback_init(dev, encoder, wb_formats, n_formats, maxlinewidth);
	if (rc) {
		DPU_ERROR("dpu_writeback_init, rc = %d\n", rc);
		return rc;
	}

	return 0;
}

/**
 * _dpu_kms_setup_displays - create encoders, bridges and connectors
 *                           for underlying displays
 * @dev:        Pointer to drm device structure
 * @priv:       Pointer to private drm device data
 * @dpu_kms:    Pointer to dpu kms structure
 * Returns:     Zero on success
 */
static int _dpu_kms_setup_displays(struct drm_device *dev,
				    struct msm_drm_private *priv,
				    struct dpu_kms *dpu_kms)
{
	int rc = 0;
	int i;

	rc = _dpu_kms_initialize_dsi(dev, priv, dpu_kms);
	if (rc) {
		DPU_ERROR("initialize_dsi failed, rc = %d\n", rc);
		return rc;
	}

	rc = _dpu_kms_initialize_displayport(dev, priv, dpu_kms);
	if (rc) {
		DPU_ERROR("initialize_DP failed, rc = %d\n", rc);
		return rc;
	}

	rc = _dpu_kms_initialize_hdmi(dev, priv, dpu_kms);
	if (rc) {
		DPU_ERROR("initialize HDMI failed, rc = %d\n", rc);
		return rc;
	}

	/* Since WB isn't a driver check the catalog before initializing */
	if (dpu_kms->catalog->wb_count) {
		for (i = 0; i < dpu_kms->catalog->wb_count; i++) {
			if (dpu_kms->catalog->wb[i].id == WB_2) {
				rc = _dpu_kms_initialize_writeback(dev, priv, dpu_kms,
						dpu_kms->catalog->wb[i].format_list,
						dpu_kms->catalog->wb[i].num_formats);
				if (rc) {
					DPU_ERROR("initialize_WB failed, rc = %d\n", rc);
					return rc;
				}
			}
		}
	}

	return rc;
}

/* The vendor DRMPlane::GetTypeInfo reads this immutable SDE text blob
 * before the first commit. Use the same format checks as IN_FORMATS.
 */
static int zijin_plane_caps(struct drm_plane *plane, struct drm_property *prop,
			    const struct dpu_sspp_cfg *pipe, u32 linewidth)
{
	struct drm_property_blob *blob;
	struct seq_buf info;
	unsigned int i, j, idx;
	bool first = true;
	char *buf;

	if (pipe->type == SSPP_TYPE_VIG)
		idx = pipe->id - SSPP_VIG0;
	else if (pipe->type == SSPP_TYPE_DMA)
		idx = pipe->id - SSPP_DMA0;
	else
		return -EINVAL;

	buf = kmalloc(PAGE_SIZE, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	seq_buf_init(&info, buf, PAGE_SIZE);
	seq_buf_printf(&info, "pixel_formats=");
	for (i = 0; i < plane->format_count; i++) {
		u32 fmt = plane->format_types[i];

		for (j = 0; j < plane->modifier_count; j++) {
			u64 mod = plane->modifiers[j];

			if (!drm_plane_has_format(plane, fmt, mod))
				continue;
			seq_buf_printf(&info, "%s%c%c%c%c", first ? "" : " ",
				       fmt & 0xff, (fmt >> 8) & 0xff,
				       (fmt >> 16) & 0xff, fmt >> 24);
			if (mod != DRM_FORMAT_MOD_LINEAR)
				seq_buf_printf(&info, "/%llX/%llX", mod >> 56,
					       mod & GENMASK_ULL(55, 0));
			first = false;
		}
	}
	/* SDE publishes the global Yupik scaler revision on each plane.
	 * Its DT encoding (0x3000) differs from DPU's SSPP_SCALER_VER(3, 0).
	 */
	seq_buf_printf(&info, "\nscaler_step_ver=%u\n", 0x3000U);
	seq_buf_printf(&info, "max_linewidth=%u\nmax_upscale=%u\nmax_downscale=%u\n",
		       linewidth, pipe->sblk->maxupscale, pipe->sblk->maxdwnscale);
	seq_buf_printf(&info, "max_horizontal_deci=0\nmax_vertical_deci=0\npipe_idx=%u\n",
		       idx);
	/* Yupik's VIG and three DMA pipes have identical limits in both
	 * bandwidth modes. Convert the vendor DT's kB/s to SDE blob B/s.
	 */
	seq_buf_printf(&info, "max_per_pipe_bw=%llu\nmax_per_pipe_bw_high=%llu\n",
		       4300000ULL * 1000, 4300000ULL * 1000);
	if (first || seq_buf_has_overflowed(&info)) {
		kfree(buf);
		return first ? -EINVAL : -EOVERFLOW;
	}

	/* As for IN_FORMATS, mode_config cleanup releases the blob. */
	blob = drm_property_create_blob(plane->dev, seq_buf_used(&info), buf);
	kfree(buf);
	if (IS_ERR(blob))
		return PTR_ERR(blob);
	drm_object_attach_property(&plane->base, prop, blob->base.id);
	drm_info(plane->dev, "zj-usb v387 plane bandwidth id=%u blob=%u bytes=%zu\n",
		 plane->base.id, blob->base.id, blob->length);
	return 0;
}

/* SDE reports bandwidth in bytes/s and clock in Hz. Use the limits
 * of the active DPU configuration and the revision read at bring-up.
 */
static int zijin_crtc_caps(struct dpu_kms *kms, struct drm_crtc *crtc,
			   struct drm_property *prop, u32 rev)
{
	const struct dpu_caps *caps = kms->catalog->caps;
	const struct dpu_perf_cfg *p = kms->catalog->perf;
	struct drm_property_blob *blob;
	char buf[512];
	int len;

	len = snprintf(buf, sizeof(buf),
		       "hw_version=%u\nmax_linewidth=%u\nmax_blendstages=%u\n"
		       "qseed_type=qseed3lite\n"
		       "max_bandwidth_low=%llu\nmax_bandwidth_high=%llu\n"
		       "min_core_ib=%llu\nmin_dram_ib=%llu\nmax_mdp_clk=%llu\n"
		       "min_prefill_lines=%u\ncore_clk_ff=%u.%02u\ncore_ib_ff=%u.%02u\n",
		       rev, caps->max_mixer_width, caps->max_mixer_blendstages,
		       p->max_bw_low * 1000ULL, p->max_bw_high * 1000ULL,
		       p->min_core_ib * 1000ULL, p->min_dram_ib * 1000ULL,
		       kms->perf.max_core_clk_rate, p->min_prefill_lines,
		       p->clk_inefficiency_factor / 100, p->clk_inefficiency_factor % 100,
		       p->bw_inefficiency_factor / 100, p->bw_inefficiency_factor % 100);
	if (len < 0 || len >= sizeof(buf))
		return -EOVERFLOW;
	blob = drm_property_create_blob(crtc->dev, len, buf);
	if (IS_ERR(blob))
		return PTR_ERR(blob);
	drm_object_attach_property(&crtc->base, prop, blob->base.id);
	drm_info(crtc->dev, "zj-usb v389 qseed3lite id=%u blob=%u clk=%llu\n",
		 crtc->base.id, blob->base.id, kms->perf.max_core_clk_rate);
	return 0;
}

#define MAX_PLANES 20
static int _dpu_kms_drm_obj_init(struct dpu_kms *dpu_kms, u32 core_rev)
{
	struct drm_device *dev;
	struct drm_plane *primary_planes[MAX_PLANES], *plane;
	struct drm_plane *cursor_planes[MAX_PLANES] = { NULL };
	struct drm_property *plane_caps = NULL;
	struct drm_crtc *crtc;
	struct drm_encoder *encoder;
	unsigned int num_encoders;

	struct msm_drm_private *priv;
	const struct dpu_mdss_cfg *catalog;

	int primary_planes_idx = 0, cursor_planes_idx = 0, i, ret;
	int max_crtc_count;
	dev = dpu_kms->dev;
	priv = dev->dev_private;
	catalog = dpu_kms->catalog;

	/*
	 * Create encoder and query display drivers to create
	 * bridges and connectors
	 */
	ret = _dpu_kms_setup_displays(dev, priv, dpu_kms);
	if (ret)
		return ret;

	num_encoders = 0;
	drm_for_each_encoder(encoder, dev)
		num_encoders++;

	max_crtc_count = min(catalog->mixer_count, num_encoders);

	if (!strcmp(dev->driver->name, "msm_drm")) {
		plane_caps = drm_property_create(dev, DRM_MODE_PROP_BLOB |
						 DRM_MODE_PROP_IMMUTABLE, "capabilities", 0);
		if (!plane_caps)
			return -ENOMEM;
	}

	/* Create the planes, keeping track of one primary/cursor per crtc */
	for (i = 0; i < catalog->sspp_count; i++) {
		enum drm_plane_type type;

		if ((catalog->sspp[i].features & BIT(DPU_SSPP_CURSOR))
			&& cursor_planes_idx < max_crtc_count)
			type = DRM_PLANE_TYPE_CURSOR;
		else if (primary_planes_idx < max_crtc_count)
			type = DRM_PLANE_TYPE_PRIMARY;
		else
			type = DRM_PLANE_TYPE_OVERLAY;

		DPU_DEBUG("Create plane type %d with features %lx (cur %lx)\n",
			  type, catalog->sspp[i].features,
			  catalog->sspp[i].features & BIT(DPU_SSPP_CURSOR));

		plane = dpu_plane_init(dev, catalog->sspp[i].id, type,
				       (1UL << max_crtc_count) - 1);
		if (IS_ERR(plane)) {
			DPU_ERROR("dpu_plane_init failed\n");
			ret = PTR_ERR(plane);
			return ret;
		}

		if (plane_caps) {
			ret = zijin_plane_caps(plane, plane_caps, &catalog->sspp[i],
					       catalog->caps->max_linewidth);
			if (ret)
				return ret;
		}

		if (type == DRM_PLANE_TYPE_CURSOR)
			cursor_planes[cursor_planes_idx++] = plane;
		else if (type == DRM_PLANE_TYPE_PRIMARY)
			primary_planes[primary_planes_idx++] = plane;
	}

	max_crtc_count = min(max_crtc_count, primary_planes_idx);

	/* Create one CRTC per encoder */
	for (i = 0; i < max_crtc_count; i++) {
		crtc = dpu_crtc_init(dev, primary_planes[i], cursor_planes[i]);
		if (IS_ERR(crtc)) {
			ret = PTR_ERR(crtc);
			return ret;
		}
		/* The immutable property is shared, each object has its own blob. */
		if (plane_caps) {
			ret = zijin_crtc_caps(dpu_kms, crtc, plane_caps, core_rev);
			if (ret)
				return ret;
		}
		priv->num_crtcs++;
	}

	/* All CRTCs are compatible with all encoders */
	drm_for_each_encoder(encoder, dev)
		encoder->possible_crtcs = (1 << priv->num_crtcs) - 1;

	return 0;
}

static void _dpu_kms_hw_destroy(struct dpu_kms *dpu_kms)
{
	int i;

	/* Drain K9E software transfers before tearing down the display domain. */
	if (dpu_kms->base.aspace) {
		struct msm_drm_private *priv = dpu_kms->dev->dev_private;

		msm_dsi_k9e_tx_quiesce(priv->dsi[0]);
	}

	dpu_kms->hw_intr = NULL;

	/* safe to call these more than once during shutdown */
	_dpu_kms_mmu_destroy(dpu_kms);

	for (i = 0; i < ARRAY_SIZE(dpu_kms->hw_vbif); i++) {
		dpu_kms->hw_vbif[i] = NULL;
	}

	dpu_kms_global_obj_fini(dpu_kms);

	dpu_kms->catalog = NULL;

	dpu_kms->hw_mdp = NULL;
}

static void dpu_kms_destroy(struct msm_kms *kms)
{
	struct dpu_kms *dpu_kms;

	if (!kms) {
		DPU_ERROR("invalid kms\n");
		return;
	}

	dpu_kms = to_dpu_kms(kms);

	_dpu_kms_hw_destroy(dpu_kms);

	msm_kms_destroy(&dpu_kms->base);

	if (dpu_kms->rpm_enabled)
		pm_runtime_disable(&dpu_kms->pdev->dev);
}

static int dpu_irq_postinstall(struct msm_kms *kms)
{
	struct msm_drm_private *priv;
	struct dpu_kms *dpu_kms = to_dpu_kms(kms);

	if (!dpu_kms || !dpu_kms->dev)
		return -EINVAL;

	priv = dpu_kms->dev->dev_private;
	if (!priv)
		return -EINVAL;

	return 0;
}

static void dpu_kms_mdp_snapshot(struct msm_disp_state *disp_state, struct msm_kms *kms)
{
	int i;
	struct dpu_kms *dpu_kms;
	const struct dpu_mdss_cfg *cat;
	void __iomem *base;

	dpu_kms = to_dpu_kms(kms);

	cat = dpu_kms->catalog;

	pm_runtime_get_sync(&dpu_kms->pdev->dev);

	/* dump CTL sub-blocks HW regs info */
	for (i = 0; i < cat->ctl_count; i++)
		msm_disp_snapshot_add_block(disp_state, cat->ctl[i].len,
				dpu_kms->mmio + cat->ctl[i].base, cat->ctl[i].name);

	/* dump DSPP sub-blocks HW regs info */
	for (i = 0; i < cat->dspp_count; i++) {
		base = dpu_kms->mmio + cat->dspp[i].base;
		msm_disp_snapshot_add_block(disp_state, cat->dspp[i].len, base, cat->dspp[i].name);

		if (cat->dspp[i].sblk && cat->dspp[i].sblk->pcc.len > 0)
			msm_disp_snapshot_add_block(disp_state, cat->dspp[i].sblk->pcc.len,
						    base + cat->dspp[i].sblk->pcc.base, "%s_%s",
						    cat->dspp[i].name,
						    cat->dspp[i].sblk->pcc.name);
	}

	/* dump INTF sub-blocks HW regs info */
	for (i = 0; i < cat->intf_count; i++)
		msm_disp_snapshot_add_block(disp_state, cat->intf[i].len,
				dpu_kms->mmio + cat->intf[i].base, cat->intf[i].name);

	/* dump PP sub-blocks HW regs info */
	for (i = 0; i < cat->pingpong_count; i++) {
		base = dpu_kms->mmio + cat->pingpong[i].base;
		msm_disp_snapshot_add_block(disp_state, cat->pingpong[i].len, base,
					    cat->pingpong[i].name);

		/* TE2 sub-block has length of 0, so will not print it */

		if (cat->pingpong[i].sblk && cat->pingpong[i].sblk->dither.len > 0)
			msm_disp_snapshot_add_block(disp_state, cat->pingpong[i].sblk->dither.len,
						    base + cat->pingpong[i].sblk->dither.base,
						    "%s_%s", cat->pingpong[i].name,
						    cat->pingpong[i].sblk->dither.name);
	}

	/* dump SSPP sub-blocks HW regs info */
	for (i = 0; i < cat->sspp_count; i++) {
		base = dpu_kms->mmio + cat->sspp[i].base;
		msm_disp_snapshot_add_block(disp_state, cat->sspp[i].len, base, cat->sspp[i].name);

		if (cat->sspp[i].sblk && cat->sspp[i].sblk->scaler_blk.len > 0)
			msm_disp_snapshot_add_block(disp_state, cat->sspp[i].sblk->scaler_blk.len,
						    base + cat->sspp[i].sblk->scaler_blk.base,
						    "%s_%s", cat->sspp[i].name,
						    cat->sspp[i].sblk->scaler_blk.name);

		if (cat->sspp[i].sblk && cat->sspp[i].sblk->csc_blk.len > 0)
			msm_disp_snapshot_add_block(disp_state, cat->sspp[i].sblk->csc_blk.len,
						    base + cat->sspp[i].sblk->csc_blk.base,
						    "%s_%s", cat->sspp[i].name,
						    cat->sspp[i].sblk->csc_blk.name);
	}

	/* dump LM sub-blocks HW regs info */
	for (i = 0; i < cat->mixer_count; i++)
		msm_disp_snapshot_add_block(disp_state, cat->mixer[i].len,
				dpu_kms->mmio + cat->mixer[i].base, cat->mixer[i].name);

	/* dump WB sub-blocks HW regs info */
	for (i = 0; i < cat->wb_count; i++)
		msm_disp_snapshot_add_block(disp_state, cat->wb[i].len,
				dpu_kms->mmio + cat->wb[i].base, cat->wb[i].name);

	if (cat->mdp[0].features & BIT(DPU_MDP_PERIPH_0_REMOVED)) {
		msm_disp_snapshot_add_block(disp_state, MDP_PERIPH_TOP0,
				dpu_kms->mmio + cat->mdp[0].base, "top");
		msm_disp_snapshot_add_block(disp_state, cat->mdp[0].len - MDP_PERIPH_TOP0_END,
				dpu_kms->mmio + cat->mdp[0].base + MDP_PERIPH_TOP0_END, "top_2");
	} else {
		msm_disp_snapshot_add_block(disp_state, cat->mdp[0].len,
				dpu_kms->mmio + cat->mdp[0].base, "top");
	}

	/* dump DSC sub-blocks HW regs info */
	for (i = 0; i < cat->dsc_count; i++) {
		base = dpu_kms->mmio + cat->dsc[i].base;
		msm_disp_snapshot_add_block(disp_state, cat->dsc[i].len, base, cat->dsc[i].name);

		if (cat->dsc[i].features & BIT(DPU_DSC_HW_REV_1_2)) {
			struct dpu_dsc_blk enc = cat->dsc[i].sblk->enc;
			struct dpu_dsc_blk ctl = cat->dsc[i].sblk->ctl;

			msm_disp_snapshot_add_block(disp_state, enc.len, base + enc.base, "%s_%s",
						    cat->dsc[i].name, enc.name);
			msm_disp_snapshot_add_block(disp_state, ctl.len, base + ctl.base, "%s_%s",
						    cat->dsc[i].name, ctl.name);
		}
	}

	if (cat->cdm)
		msm_disp_snapshot_add_block(disp_state, cat->cdm->len,
					    dpu_kms->mmio + cat->cdm->base, cat->cdm->name);

	pm_runtime_put_sync(&dpu_kms->pdev->dev);
}

static const struct msm_kms_funcs kms_funcs = {
	.hw_init         = dpu_kms_hw_init,
	.irq_preinstall  = dpu_core_irq_preinstall,
	.irq_postinstall = dpu_irq_postinstall,
	.irq_uninstall   = dpu_core_irq_uninstall,
	.irq             = dpu_core_irq,
	.enable_commit   = dpu_kms_enable_commit,
	.disable_commit  = dpu_kms_disable_commit,
	.flush_commit    = dpu_kms_flush_commit,
	.wait_flush      = dpu_kms_wait_flush,
	.complete_commit = dpu_kms_complete_commit,
	.enable_vblank   = dpu_kms_enable_vblank,
	.disable_vblank  = dpu_kms_disable_vblank,
	.check_modified_format = dpu_format_check_modified_format,
	.destroy         = dpu_kms_destroy,
	.snapshot        = dpu_kms_mdp_snapshot,
#ifdef CONFIG_DEBUG_FS
	.debugfs_init    = dpu_kms_debugfs_init,
#endif
};

static void _dpu_kms_mmu_destroy(struct dpu_kms *dpu_kms)
{
	struct msm_mmu *mmu;

	if (!dpu_kms->base.aspace)
		return;

	mmu = dpu_kms->base.aspace->mmu;

	mmu->funcs->detach(mmu);
	msm_gem_address_space_put(dpu_kms->base.aspace);

	dpu_kms->base.aspace = NULL;
}

static int _dpu_kms_mmu_init(struct dpu_kms *dpu_kms)
{
	struct msm_drm_private *priv = dpu_kms->dev->dev_private;
	struct msm_gem_address_space *aspace;

	/* A new KMS allocator could otherwise reuse the old command IOVA. */
	if (priv->dsi[0] && msm_dsi_k9e_tx_reserved())
		return -EBUSY;

	aspace = msm_kms_init_aspace(dpu_kms->dev);
	if (IS_ERR(aspace))
		return PTR_ERR(aspace);

	dpu_kms->base.aspace = aspace;

	return 0;
}

unsigned long dpu_kms_get_clk_rate(struct dpu_kms *dpu_kms, char *clock_name)
{
	struct clk *clk;

	clk = msm_clk_bulk_get_clock(dpu_kms->clocks, dpu_kms->num_clocks, clock_name);
	if (!clk)
		return 0;

	return clk_get_rate(clk);
}

#define	DPU_PERF_DEFAULT_MAX_CORE_CLK_RATE	412500000

/* zijin: DPU 起步进度记账，20s 后由 init/zj_overlay.c 统一回读（避免日志滚动丢证据） */
int zj_dpu_step;
int zj_dpu_err;

/*
 * ═══ zijin v266：把 step/err 实时写进 0x10B00 ═══
 *
 * v217 起 `zj_dpu_step` / `zj_dpu_err` 覆盖 dpu_dev_probe（step 1~5）与
 * dpu_kms_hw_init（step 7~17），但**只在 `init/zj_overlay.c:620` 被读取** ——
 * 那是 1s 定时的 `zj_ov_late_work`。而 DPU 卡住时这个 work 根本不跑
 * （v265 实测 ULOG 停在 `zj-usb v373 dpu-probe entry` 之后就没日志了）
 * ⟹ **这两个值一直拿不到**，无法定位卡在第几步。
 *
 * 本轮改为每步实时写进固定槽：
 *   slot20 = zj_dpu_step（1~5 = dpu_dev_probe，7~17 = dpu_kms_hw_init）
 *   slot21 = zj_dpu_err（该步的返回码）
 */
static inline void zj_dpu_mark(int step, int err)
{
	extern void zj_kgsl_diag(unsigned int i, unsigned long v);

	zj_dpu_step = step;
	zj_dpu_err = err;
	zj_kgsl_diag(20, (unsigned long)step);
	zj_kgsl_diag(21, (unsigned long)(long)err);
}

static int dpu_kms_hw_init(struct msm_kms *kms)
{
	struct dpu_kms *dpu_kms;
	struct drm_device *dev;
	int i, rc = -EINVAL;
	unsigned long max_core_clk_rate;
	u32 core_rev;

	if (!kms) {
		DPU_ERROR("invalid kms\n");
		return rc;
	}

	dpu_kms = to_dpu_kms(kms);
	dev = dpu_kms->dev;

	extern void zj_stage(unsigned long v);

	pr_info("zj-dpu hw-init entry\n");
	zj_stage(0xA0);
	dev->mode_config.cursor_width = 512;
	dev->mode_config.cursor_height = 512;

	zj_stage(0xA1);
	rc = dpu_kms_global_obj_init(dpu_kms);
	zj_stage(0xA2);
	if (rc)
		return rc;

	atomic_set(&dpu_kms->bandwidth_ref, 0);

	zj_dpu_mark(7, 0);
	zj_stage(0xA3);
	rc = pm_runtime_resume_and_get(&dpu_kms->pdev->dev);
	zj_dpu_mark(zj_dpu_step, rc);
	if (rc < 0)
		goto error;

	zj_dpu_mark(8, 0);
	zj_stage(0xA4);
	core_rev = readl_relaxed(dpu_kms->mmio + 0x0);
	zj_stage(0xA5);
	zj_dpu_mark(zj_dpu_step, (int)core_rev);

	pr_info("zj-dpu hw rev=0x%x\n", core_rev);

	dpu_kms->catalog = of_device_get_match_data(dev->dev);
	pr_info("zj-dpu hw catalog=%s\n", dpu_kms->catalog ? "ok" : "NULL");
	if (!dpu_kms->catalog) {
		DPU_ERROR("device config not known!\n");
		rc = -EINVAL;
		goto err_pm_put;
	}

	/*
	 * Now we need to read the HW catalog and initialize resources such as
	 * clocks, regulators, GDSC/MMAGIC, ioremap the register ranges etc
	 */
	zj_dpu_mark(9, 0);
	rc = _dpu_kms_mmu_init(dpu_kms);
	zj_dpu_mark(zj_dpu_step, rc);
	if (rc) {
		DPU_ERROR("dpu_kms_mmu_init failed: %d\n", rc);
		goto err_pm_put;
	}

	zj_dpu_mark(10, 0);
	dpu_kms->mdss = msm_mdss_get_mdss_data(dpu_kms->pdev->dev.parent);
	zj_dpu_mark(zj_dpu_step, IS_ERR(dpu_kms->mdss) ? (int)PTR_ERR(dpu_kms->mdss) : 0);
	pr_info("zj-dpu hw mdss=%d parent=%s\n",
		IS_ERR(dpu_kms->mdss) ? (int)PTR_ERR(dpu_kms->mdss) : (dpu_kms->mdss ? 1 : 0),
		dpu_kms->pdev->dev.parent ? "set" : "NULL");
	if (IS_ERR(dpu_kms->mdss)) {
		rc = PTR_ERR(dpu_kms->mdss);
		DPU_ERROR("failed to get MDSS data: %d\n", rc);
		goto err_pm_put;
	}

	if (!dpu_kms->mdss) {
		rc = -EINVAL;
		DPU_ERROR("NULL MDSS data\n");
		goto err_pm_put;
	}

	zj_dpu_mark(11, 0);
	rc = dpu_rm_init(dev, &dpu_kms->rm, dpu_kms->catalog, dpu_kms->mdss, dpu_kms->mmio);
	zj_dpu_mark(zj_dpu_step, rc);
	if (rc) {
		DPU_ERROR("rm init failed: %d\n", rc);
		goto err_pm_put;
	}

	zj_dpu_mark(12, 0);
	dpu_kms->hw_mdp = dpu_hw_mdptop_init(dev,
					     dpu_kms->catalog->mdp,
					     dpu_kms->mmio,
					     dpu_kms->catalog->mdss_ver);
	zj_dpu_mark(zj_dpu_step, IS_ERR(dpu_kms->hw_mdp) ? (int)PTR_ERR(dpu_kms->hw_mdp) : 0);
	if (IS_ERR(dpu_kms->hw_mdp)) {
		rc = PTR_ERR(dpu_kms->hw_mdp);
		DPU_ERROR("failed to get hw_mdp: %d\n", rc);
		dpu_kms->hw_mdp = NULL;
		goto err_pm_put;
	}

	zj_dpu_mark(13, 0);
	for (i = 0; i < dpu_kms->catalog->vbif_count; i++) {
		struct dpu_hw_vbif *hw;
		const struct dpu_vbif_cfg *vbif = &dpu_kms->catalog->vbif[i];

		hw = dpu_hw_vbif_init(dev, vbif, dpu_kms->vbif[vbif->id]);
		zj_dpu_mark(zj_dpu_step, IS_ERR(hw) ? (int)PTR_ERR(hw) : 0);
		if (IS_ERR(hw)) {
			rc = PTR_ERR(hw);
			DPU_ERROR("failed to init vbif %d: %d\n", vbif->id, rc);
			goto err_pm_put;
		}

		dpu_kms->hw_vbif[vbif->id] = hw;
	}

	/*
	 * ═══ zijin v337：先把 core 时钟升到 OPP 最高档再读 ═══
	 *
	 * 【为什么】上游这里（注释里自己写着 TODO）读的是 **当前速率**：
	 *   `dpu_kms_get_clk_rate(dpu_kms, "core")` = `clk_get_rate(core)`，
	 * 而 bootloader 留下的是 200MHz。于是 `kms->perf.max_core_clk_rate`
	 * 恒为 200MHz ⟹ `dpu_plane.c:874` 的
	 *   `_dpu_plane_calc_clk(...) > max_mdp_clk_rate`
	 * 恒成立（1080x2400@60 要 ~357.5MHz）⟹ 平面**永远**被拆成两个 540 的
	 * multirect 管道。v337 把 overlay 的 opp-hz 改成 400MHz 没效果，就是这个原因。
	 *
	 * 【做法】先按 OPP 表（v337 已把最高档改成 400MHz）把 core 时钟升上去，
	 * 再读速率。后面 perf 层会按每帧需要再调。
	 */
	{
		struct clk *zj_core = msm_clk_bulk_get_clock(dpu_kms->clocks,
					dpu_kms->num_clocks, "core");

		if (zj_core) {
			int zj_rc = clk_set_rate(zj_core, 400000000);

			pr_info("zj-usb v373 core clk set_rate(400M) rc=%d now=%lu\n",
				zj_rc, clk_get_rate(zj_core));
		} else {
			pr_info("zj-usb v373 core clk not found\n");
		}
	}

	/* TODO: use the same max_freq as in dpu_kms_hw_init */
	max_core_clk_rate = dpu_kms_get_clk_rate(dpu_kms, "core");
	if (!max_core_clk_rate) {
		DPU_DEBUG("max core clk rate not determined, using default\n");
		max_core_clk_rate = DPU_PERF_DEFAULT_MAX_CORE_CLK_RATE;
	}

	zj_dpu_mark(14, 0);
	rc = dpu_core_perf_init(&dpu_kms->perf, dpu_kms->catalog->perf, max_core_clk_rate);
	zj_dpu_mark(zj_dpu_step, rc);
	if (rc) {
		DPU_ERROR("failed to init perf %d\n", rc);
		goto err_pm_put;
	}

	/*
	 * We need to program DP <-> PHY relationship only for SC8180X since it
	 * has fewer DP controllers than DP PHYs.
	 * If any other platform requires the same kind of programming, or if
	 * the INTF <->DP relationship isn't static anymore, this needs to be
	 * configured through the DT.
	 */
	if (of_device_is_compatible(dpu_kms->pdev->dev.of_node, "qcom,sc8180x-dpu"))
		dpu_kms->hw_mdp->ops.dp_phy_intf_sel(dpu_kms->hw_mdp, (unsigned int[]){ 1, 2, });

	zj_dpu_mark(15, 0);
	dpu_kms->hw_intr = dpu_hw_intr_init(dev, dpu_kms->mmio, dpu_kms->catalog);
	zj_dpu_mark(zj_dpu_step, IS_ERR(dpu_kms->hw_intr) ? (int)PTR_ERR(dpu_kms->hw_intr) : 0);
	if (IS_ERR(dpu_kms->hw_intr)) {
		rc = PTR_ERR(dpu_kms->hw_intr);
		DPU_ERROR("hw_intr init failed: %d\n", rc);
		dpu_kms->hw_intr = NULL;
		goto err_pm_put;
	}

	dev->mode_config.min_width = 0;
	dev->mode_config.min_height = 0;

	/*
	 * max crtc width is equal to the max mixer width * 2 and max height is
	 * is 4K
	 */
	dev->mode_config.max_width =
			dpu_kms->catalog->caps->max_mixer_width * 2;
	dev->mode_config.max_height = 4096;

	dev->max_vblank_count = 0xffffffff;
	/* Disable vblank irqs aggressively for power-saving */
	dev->vblank_disable_immediate = true;

	/*
	 * _dpu_kms_drm_obj_init should create the DRM related objects
	 * i.e. CRTCs, planes, encoders, connectors and so forth
	 */
	zj_dpu_mark(16, 0);
	rc = _dpu_kms_drm_obj_init(dpu_kms, core_rev);
	zj_dpu_mark(zj_dpu_step, rc);
	if (rc) {
		DPU_ERROR("modeset init failed: %d\n", rc);
		goto err_pm_put;
	}

	dpu_vbif_init_memtypes(dpu_kms);

	pm_runtime_put_sync(&dpu_kms->pdev->dev);
	zj_dpu_mark(17, 0);
	pr_info("zj-dpu hw-init DONE rev=0x%x\n", core_rev);

	return 0;

err_pm_put:
	pm_runtime_put_sync(&dpu_kms->pdev->dev);
error:
	_dpu_kms_hw_destroy(dpu_kms);

	return rc;
}

static int dpu_kms_init(struct drm_device *ddev)
{
	struct msm_drm_private *priv = ddev->dev_private;
	struct device *dev = ddev->dev;
	struct platform_device *pdev = to_platform_device(dev);
	struct dpu_kms *dpu_kms = to_dpu_kms(priv->kms);
	struct dev_pm_opp *opp;
	int ret = 0;
	unsigned long max_freq = ULONG_MAX;

	opp = dev_pm_opp_find_freq_floor(dev, &max_freq);
	if (!IS_ERR(opp))
		dev_pm_opp_put(opp);

	{
		/* v159 取证：OPP 表为空时 dev_pm_opp_set_rate() 退化成裸 clk_set_rate()，
		 * max_freq 若是 ULONG_MAX 会直接打到 core 时钟上。记录它。
		 * v160 判据：此行应变成 set_rate(200000000) 且 core_rate=200000000。 */
		int zj_rc = dev_pm_opp_set_rate(dev, max_freq);

		pr_info("zj-opp init set_rate(%lu) rc=%d core_rate=%lu\n",
			max_freq, zj_rc, dpu_kms_get_clk_rate(dpu_kms, "core"));
	}

	ret = msm_kms_init(&dpu_kms->base, &kms_funcs);
	if (ret) {
		DPU_ERROR("failed to init kms, ret=%d\n", ret);
		return ret;
	}
	dpu_kms->dev = ddev;

	pm_runtime_enable(&pdev->dev);
	dpu_kms->rpm_enabled = true;

	return 0;
}

static int dpu_kms_mmap_mdp5(struct dpu_kms *dpu_kms)
{
	struct platform_device *pdev = dpu_kms->pdev;
	struct platform_device *mdss_dev;
	int ret;

	if (!dev_is_platform(dpu_kms->pdev->dev.parent))
		return -EINVAL;

	mdss_dev = to_platform_device(dpu_kms->pdev->dev.parent);

	dpu_kms->mmio = msm_ioremap(pdev, "mdp_phys");
	if (IS_ERR(dpu_kms->mmio)) {
		ret = PTR_ERR(dpu_kms->mmio);
		DPU_ERROR("mdp register memory map failed: %d\n", ret);
		dpu_kms->mmio = NULL;
		return ret;
	}
	DRM_DEBUG("mapped dpu address space @%pK\n", dpu_kms->mmio);

	dpu_kms->vbif[VBIF_RT] = msm_ioremap_mdss(mdss_dev,
						  dpu_kms->pdev,
						  "vbif_phys");
	if (IS_ERR(dpu_kms->vbif[VBIF_RT])) {
		ret = PTR_ERR(dpu_kms->vbif[VBIF_RT]);
		DPU_ERROR("vbif register memory map failed: %d\n", ret);
		dpu_kms->vbif[VBIF_RT] = NULL;
		return ret;
	}

	dpu_kms->vbif[VBIF_NRT] = msm_ioremap_mdss(mdss_dev,
						   dpu_kms->pdev,
						   "vbif_nrt_phys");
	if (IS_ERR(dpu_kms->vbif[VBIF_NRT])) {
		dpu_kms->vbif[VBIF_NRT] = NULL;
		DPU_DEBUG("VBIF NRT is not defined");
	}

	return 0;
}

static int dpu_kms_mmap_dpu(struct dpu_kms *dpu_kms)
{
	struct platform_device *pdev = dpu_kms->pdev;
	int ret;

	dpu_kms->mmio = msm_ioremap(pdev, "mdp");
	if (IS_ERR(dpu_kms->mmio)) {
		ret = PTR_ERR(dpu_kms->mmio);
		DPU_ERROR("mdp register memory map failed: %d\n", ret);
		dpu_kms->mmio = NULL;
		return ret;
	}
	DRM_DEBUG("mapped dpu address space @%pK\n", dpu_kms->mmio);

	dpu_kms->vbif[VBIF_RT] = msm_ioremap(pdev, "vbif");
	if (IS_ERR(dpu_kms->vbif[VBIF_RT])) {
		ret = PTR_ERR(dpu_kms->vbif[VBIF_RT]);
		DPU_ERROR("vbif register memory map failed: %d\n", ret);
		dpu_kms->vbif[VBIF_RT] = NULL;
		return ret;
	}

	dpu_kms->vbif[VBIF_NRT] = msm_ioremap_quiet(pdev, "vbif_nrt");
	if (IS_ERR(dpu_kms->vbif[VBIF_NRT])) {
		dpu_kms->vbif[VBIF_NRT] = NULL;
		DPU_DEBUG("VBIF NRT is not defined");
	}

	return 0;
}

static int dpu_dev_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	extern void zj_kgsl_diag(unsigned int i, unsigned long v);
	/* v254：slot19 = dpu_dev_probe 进入标记。
	 * v253l 实测：Image 里有这行字符串但日志 0 次 ⟹ DPU 子设备从未 probe，
	 * 这是回归的最直接判据。 */
	zj_kgsl_diag(19, 0x600D0254UL);
	pr_info("zj-usb v373 dpu-probe entry %pOF\n", dev->of_node);
	struct dpu_kms *dpu_kms;
	int irq;
	int ret = 0;

	if (!msm_disp_drv_should_bind(&pdev->dev, true))
		return -ENODEV;

	dpu_kms = devm_kzalloc(dev, sizeof(*dpu_kms), GFP_KERNEL);
	if (!dpu_kms)
		return -ENOMEM;

	dpu_kms->pdev = pdev;

	zj_dpu_mark(1, 0);
	ret = devm_pm_opp_set_clkname(dev, "core");
	zj_dpu_mark(zj_dpu_step, ret);
	if (ret)
		return ret;
	/* OPP table is optional */
	zj_dpu_mark(2, 0);
	ret = devm_pm_opp_of_add_table(dev);
	zj_dpu_mark(zj_dpu_step, ret);
	if (ret && ret != -ENODEV)
		return dev_err_probe(dev, ret, "invalid OPP table in device tree\n");

	zj_dpu_mark(3, 0);
	ret = devm_clk_bulk_get_all(&pdev->dev, &dpu_kms->clocks);
	zj_dpu_mark(zj_dpu_step, ret);
	if (ret < 0)
		return dev_err_probe(dev, ret, "failed to parse clocks\n");

	dpu_kms->num_clocks = ret;

	zj_dpu_mark(4, 0);
	irq = platform_get_irq(pdev, 0);
	zj_dpu_mark(zj_dpu_step, irq);
	if (irq < 0)
		return dev_err_probe(dev, irq, "failed to get irq\n");

	dpu_kms->base.irq = irq;

	zj_dpu_mark(5, 0);
	if (of_device_is_compatible(dpu_kms->pdev->dev.of_node, "qcom,mdp5"))
		ret = dpu_kms_mmap_mdp5(dpu_kms);
	else
		ret = dpu_kms_mmap_dpu(dpu_kms);
	zj_dpu_mark(zj_dpu_step, ret);
	if (ret)
		return ret;

	ret = dpu_kms_parse_data_bus_icc_path(dpu_kms);
	if (ret)
		return ret;

	return msm_drv_probe(&pdev->dev, dpu_kms_init, &dpu_kms->base);
}

static void dpu_dev_remove(struct platform_device *pdev)
{
	component_master_del(&pdev->dev, &msm_drm_ops);
}

/* zijin v159 取证：打印 DPU 全部时钟的名字/速率/父链（只读，不改变任何时钟状态）。
 * 判读目标：v158 实测第二次 runtime_resume 时 clk_bulk_prepare_enable 返回 -16，
 * 且 0xC000 镜像里是 "Failed to enable clk 'lut': -16" —— 需要知道 lut 的父链
 * (disp_cc_mdss_mdp_clk_src -> ?) 在恢复前后是否变化、是否停在 disp_cc_pll0 上。 */
static void zj_dump_dpu_clks(const char *tag, struct dpu_kms *dpu_kms)
{
	int i;

	if (!dpu_kms || !dpu_kms->clocks)
		return;

	for (i = 0; i < dpu_kms->num_clocks; i++) {
		struct clk *c = dpu_kms->clocks[i].clk;
		struct clk *p = c ? clk_get_parent(c) : NULL;
		struct clk *pp = p ? clk_get_parent(p) : NULL;
		struct clk *ppp = pp ? clk_get_parent(pp) : NULL;

		pr_info("zj-clk %s[%d] id=%s clk=%pC rate=%lu p=%pC prate=%lu pp=%pC pprate=%lu ppp=%pC\n",
			tag, i,
			dpu_kms->clocks[i].id ? dpu_kms->clocks[i].id : "-",
			c, c ? clk_get_rate(c) : 0UL,
			p, p ? clk_get_rate(p) : 0UL,
			pp, pp ? clk_get_rate(pp) : 0UL,
			ppp);
	}
}

/* v161 取证（纯读）：读 disp_cc_mdss_core_gdsc 的 GDSCR。
 * 物理地址 = dispcc 基址 0xaf00000 + .gdscr 0x1004 = 0xaf01004，
 * 与 shim 里 "zj-usb gdsc force-on phys=0xaf01004" 是同一个寄存器。
 * 判读目标：suspend 期间电源域是否被 RPMh/硬件塌缩 —— 能同时解释
 * "与父时钟源无关（v159 PLL0 / v160 GPLL0 都失败）" 和 "只有 branch 卡住"。 */
static void zj_dump_mdss_gdsc(const char *tag)
{
	void __iomem *g = ioremap(0xaf01004UL, 4);
	u32 v;

	if (!g) {
		pr_info("zj-gdsc %s ioremap-FAILED\n", tag);
		return;
	}

	v = readl(g);
	pr_info("zj-gdsc %s gdscr=0x%x sw_collapse=%d hw_ctrl=%d pwr_st=%d\n",
		tag, v, !!(v & BIT(0)), !!(v & BIT(1)), !!(v & BIT(31)));
	iounmap(g);
}

/* v187：把 MDSS GDSC 强制拉起来（幂等）。
 * 序列与 v186 在 dsi_phy_enable_resource() 里已经实测通过的那段完全一致
 * （清 SW_COLLAPSE -> 轮询 PWR_ON，实测 1 次即成功、GDSCR=0xf822f800）。
 * 放到 dpu_runtime_resume() 里：DPU 恢复时电源域必然处于上电态，
 * 不依赖「谁先跑」的执行顺序。before/after/poll 记入key 40/141/142。 */
static void zj_mdss_gdsc_force_on(void)
{
	extern void zj_fix3(unsigned int key, long val);
	void __iomem *g = ioremap(0xaf01004UL, 8);
	u32 before, after = 0;
	int i;

	if (!g) {
		zj_fix3(40, 0xDEAD0001UL);
		zj_fix3(41, 0xDEAD0001UL);
		zj_fix3(42, 0xDEAD0001UL);
		return;
	}

	before = readl(g);
	writel(before & ~BIT(0), g);	/* 清 SW_COLLAPSE */
	for (i = 0; i < 1000; i++) {
		if (readl(g) & BIT(31))	/* 等 PWR_ON */
			break;
		udelay(10);
	}
	after = readl(g);
	iounmap(g);

	zj_fix3(40, before);
	zj_fix3(41, after);
	zj_fix3(42, i);
}

/* v189：SMMU 流 0x900（DPU/MDP 的 AXI master）状态转储 + 受保护地切到 bypass。
 *
 * 【为什么】v188 实测（§24）：
 *   - 中断链路完全正常（mdss chained 165 次 / dpu_core_irq 94 次 / rc=0）
 *   - 但 DPU 的 INTR_STATUS(0xae01014) 恒为 0 ⟹ 硬件从未产生 pp_done
 *   - 用户口述「短暂 logo + 花屏，之后全黑」⟹ DPU 确实在取数并推出像素，
 *     但内容不对、且取数事务从未完成
 *   - fix5: aspace_null=1 ⟹ overlay 的 DPU 节点没有 iommus，扫描输出退化成
 *     物理地址 0xeaf01000
 * 而基 DT 里 MDP 的 SMMU 是独立 context bank：
 *     qcom,smmu_sde_unsec_cb { iommus = <0x1a 0x900 0x402>; qcom,iommu-earlymap; }
 * 且 6.12 树里**没有任何驱动匹配 `qcom,qsmmu-v500`**（全树 grep 零命中）
 * ⟹ 流 0x900 不会被挂到任何 domain，仍停在 bootloader(earlymap) 建好的**翻译**态
 * ⟹ 我们喂进去的物理地址被硬件当 IOVA 翻译 ⟹ 读错页（花屏）+ 翻译失败 ⟹
 *    取数不完成 ⟹ 无 pp_done。
 *
 * 【寄存器】取自主线 drivers/iommu/arm/arm-smmu/arm-smmu.h（SMMUv2 / MMU-500）：
 *   GR0_sCR0 = 0x000   sCR0.CLIENTPD = BIT(0)
 *   GBPA     = 0x044
 *   GR0_SMR(n)  = 0x800 + 4n   SMR.VALID=BIT(31) SMR.MASK=[30:16] SMR.ID=[15:0]
 *   GR0_S2CR(n) = 0xc00 + 4n   S2CR.TYPE=[17:16]
 *   ⚠ enum arm_smmu_s2cr_type { S2CR_TYPE_TRANS=0, S2CR_TYPE_BYPASS=1, S2CR_TYPE_FAULT=2 }
 *     —— **TYPE=0 是翻译，1 才是 bypass**，写反了会直接废掉取数。
 *
 * 【安全性】只在「找到 VALID 且 (0x900 & MASK) == (ID & MASK) 的 SMR」时
 * 才动那一条对应的 S2CR；找不到就**一个寄存器都不写**，只留转储。
 * 只改 TYPE 字段，保留 CBNDX/PRIVCFG 等其余位。
 *
 * key 48..57：
 *   48 sCR0            49 命中 SMR 索引(-1=没找到)   50 命中 SMR 原始值
 *   51 S2CR 改前       52 S2CR 改后                  53 是否执行了写入
 *   54 GBPA            55 命中条数                   56 VALID SMR 位图
 *   57 第一个 VALID SMR 的原始值
 */
static void zj_smmu_dpu_bypass(void)
{
	extern void zj_fix3(unsigned int key, long val);
	void __iomem *g;
	u32 scr0;
	int n;

	g = ioremap(0x15000000UL, 0x1000);		/* GR0 */
	if (!g) {
		zj_fix3(48, 0xDEAD0001L);
		return;
	}

	/* v191：只碰 GR0。v190 证明访问 TBU（0x151e5000+0x10 / 0x151da210）
	 * 会把内核打死（kwlog 停在 zj-gdsc resume-pre，无 panic 记录，
	 * key 88..95/71..75 全是未写入的 DRAM 垃圾），所以 TBU/TCU 一律不碰。
	 *
	 * v190 崩之前拿到的权威数据：
	 *   SMR0..7 全部 VALID；SMR0/1/2/3/5/6 是 catch-all(MASK=0)，
	 *   SMR4 = 0x84020900 是 stream 0x900 的专属项(MASK=0x4020 ID=0x0900)；
	 *   S2CR0..7 = 0,1,2,3,4,5,5,6 ⟹ **全部 TYPE=0 = TRANS**，CBNDX=0..6。
	 * ⟹ SMMU 处于翻译模式，stream 0x900 取索引最小的 SMR0 → context bank 0
	 *   的页表（bootloader earlymap）⟹ 我们喂的物理地址 0xeaf01000 被当 IOVA
	 *   翻译 ⟹ 读错页（花屏）+ 取数不完成 ⟹ 无 pp_done。
	 *
	 * 【修法】8 条 SMR 全都匹配 0x900，硬件取哪一条不确定，
	 * 所以**把 8 条 S2CR 全部改成 BYPASS**，结果与硬件选哪条无关。
	 * enum arm_smmu_s2cr_type { TRANS=0, BYPASS=1, FAULT=2 }，TYPE=[17:16]。
	 */

	zj_fix3(64, readl(g + 0x020));			/* IDR0 */
	zj_fix3(65, readl(g + 0x024));			/* IDR1 */
	zj_fix3(66, readl(g + 0x028));			/* IDR2 */
	scr0 = readl(g + 0x000);
	zj_fix3(48, scr0);

	/* 改前：全量 SMR0..7 / S2CR0..7 */
	for (n = 0; n < 8; n++) {
		zj_fix3(96 + n, readl(g + 0x800 + 4 * n));
		zj_fix3(104 + n, readl(g + 0xc00 + 4 * n));
	}

	/*
	 * ═══ zijin v200：这里原本是 v189/v191 的实验代码，把 8 条 S2CR 全部强写成
	 * BYPASS（`(s2cr & ~GENMASK(17,16)) | (1U << 16)`），而且它挂在
	 * dpu_runtime_resume() 上 —— **每次 DPU 恢复都会再执行一遍**。
	 *
	 * v199 转储实测（key104..111 改前 / key112..119 改后）：
	 *   S2CR0..7 全部 = 0x20000/0x20001/0x20002/0x20007/0x20008/0x20005/0x20005/0x20006
	 *   ⟹ TYPE = bits[17:16] = **2 = S2CR_TYPE_FAULT**（不是 TRANS！）
	 *   key53 wrote = 0 ⟹ BYPASS 一条都没写成功，硬件把它强制成了 FAULT
	 *     （这正是 v191 记下的「S2CR 写 BYPASS 被强制成 FAULT」，当时没推广成结论）
	 *   而 key124 = 8 ⟹ arm-smmu probe 时（v195 的 handoff）这 8 条 S2CR 还是 TRANS，
	 *     是**这个函数把它们从 TRANS 改成了 FAULT**。
	 *
	 * 后果：DPU 的 stream 0x900（SMR4）每次 DMA 都被 SMMU 中止 ⟹
	 *   - v188 的「pp_done 永不置位」；
	 *   - v196/v197/v198/v199 四轮挂死点**逐次不同**（竞态）的根因；
	 *   - v199 的 cb_handoff 让 arm_smmu_master_install_s2crs() 因为
	 *     「软件 type/cbndx 都对得上」而**跳过写 S2CR**，于是被改坏的 FAULT 再也没人修。
	 *
	 * 【v200 修法】只读转储，**一条寄存器都不写**。
	 */
	for (n = 0; n < 8; n++)
		zj_fix3(112 + n, readl(g + 0xc00 + 4 * n));	/* 只读回读，不写 */
	zj_fix3(53, 0xDEAD0200L);				/* v200：标记"已不再写 S2CR" */

	/* GR0 只读：sCR0 不再置 GCFGFRE（v191 之后这条写也一直无效） */
	zj_fix3(71, scr0);
	zj_fix3(72, scr0);
	zj_fix3(75, 0xDEAD0201L);				/* v200：标记"已不再写 sCR0" */

	/* SMR0 只读 */
	zj_fix3(73, readl(g + 0x800));
	zj_fix3(74, readl(g + 0x800));

	iounmap(g);
}

/* v187：pp_done 超时现场一次性转储（纯读，不改任何硬件状态）。
 * v186 实测：面板 70 条初始化命令全部发出、REFGEN READY、GDSC 上电、
 * commit ret=0，但 enc32 frame done timeout / kickoff timeout ⟹
 * pingpong done 中断从未置位。本函数把「中断链路在哪一段断掉」一次性钉死：
 *   key 18/119  dpu_core_irq / msm_mdss_irq 被调用次数（0 = 中断根本没进 CPU）
 *   key 20..124 DPU 顶层 INTR_EN/INTR_STATUS/INTR2_EN/INTR2_STATUS/首字
 *   key 25      mdss HW_INTR_STATUS（0xae00010，chained handler 读的那个）
 *   key 26      MDSS GDSCR（0xaf01004）
 *   key 27/128  CTL_0 头两个 word
 *   key 29..138 5 个 DPU 时钟的 rate / enabled（顺序 = clock-names：
 *                bus, nrt_bus, iface, core, vsync）
 *   key 39      num_clocks
 *   key 43      已注册回调数（>0 说明 pp_done 回调确实装上了）
 * 只读驱动自己本来就会访问的地址，不新增任何风险地址。 */
void zj_dpu_timeout_dump(struct dpu_kms *dpu_kms)
{
	extern void zj_fix3(unsigned int key, long val);
	extern unsigned long zj_dpu_irq_n;
	extern unsigned long zj_mdss_irq_n;
	void __iomem *p;
	unsigned int i, ncb = 0;

	if (!dpu_kms)
		return;

	zj_fix3(18, zj_dpu_irq_n);
	zj_fix3(19, zj_mdss_irq_n);

	if (dpu_kms->hw_intr) {
		for (i = 1; i <= DPU_NUM_IRQS; i++)
			if (dpu_kms->hw_intr->irq_tbl[i - 1].cb)
				ncb++;
	}
	zj_fix3(43, ncb);

	p = ioremap(0xae01000UL, 0x100);
	if (p) {
		zj_fix3(20, readl(p + 0x010));	/* INTR_EN */
		zj_fix3(21, readl(p + 0x014));	/* INTR_STATUS */
		zj_fix3(22, readl(p + 0x008));	/* INTR2_EN */
		zj_fix3(23, readl(p + 0x00c));	/* INTR2_STATUS */
		zj_fix3(24, readl(p + 0x000));	/* MDP 顶层首字 */
		iounmap(p);
	} else {
		zj_fix3(20, 0xDEAD0002UL);
		zj_fix3(21, 0xDEAD0002UL);
		zj_fix3(22, 0xDEAD0002UL);
		zj_fix3(23, 0xDEAD0002UL);
		zj_fix3(24, 0xDEAD0002UL);
	}

	p = ioremap(0xae00010UL, 4);
	zj_fix3(25, p ? readl(p) : 0xDEAD0003UL);
	if (p)
		iounmap(p);

	p = ioremap(0xaf01004UL, 4);
	zj_fix3(26, p ? readl(p) : 0xDEAD0004UL);
	if (p)
		iounmap(p);

	p = ioremap(0xae16000UL, 8);
	if (p) {
		zj_fix3(27, readl(p + 0x0));
		zj_fix3(28, readl(p + 0x4));
		iounmap(p);
	} else {
		zj_fix3(27, 0xDEAD0005UL);
		zj_fix3(28, 0xDEAD0005UL);
	}

	zj_fix3(39, dpu_kms->num_clocks);
	for (i = 0; i < 5; i++) {
		struct clk *c = (i < dpu_kms->num_clocks) ?
				dpu_kms->clocks[i].clk : NULL;

		zj_fix3(29 + i, c ? clk_get_rate(c) : 0xDEAD0006UL);
		zj_fix3(34 + i, c ? (unsigned long)__clk_is_enabled(c) :
					0xDEAD0006UL);
	}

	/* v189：超时时刻复查 SMMU —— 确认 resume 里写进去的 bypass 还立着。
	 * key 58 sCR0 / 59 命中流的 S2CR / 60 GBPA / 61 命中索引(-1=没找到) */
	p = ioremap(0x15000000UL, 0x1000);
	if (!p) {
		zj_fix3(58, 0xDEAD0007UL);
		zj_fix3(59, 0xDEAD0007UL);
		zj_fix3(60, 0xDEAD0007UL);
		zj_fix3(61, -1);
		return;
	}
	zj_fix3(58, readl(p + 0x000));
	zj_fix3(60, readl(p + 0x044));
	zj_fix3(59, 0);
	zj_fix3(61, -1);
	for (i = 0; i < 32; i++) {
		u32 smr = readl(p + 0x800 + 4 * i);
		u32 mask, id;

		if (!(smr & BIT(31)))
			continue;
		mask = (smr >> 16) & 0x7fff;
		id = smr & 0xffff;
		if ((0x900u & mask) != (id & mask))
			continue;
		zj_fix3(61, (long)i);
		zj_fix3(59, readl(p + 0xc00 + 4 * i));
		break;
	}
	iounmap(p);
}

static int __maybe_unused dpu_runtime_suspend(struct device *dev)
{
	int i;
	struct platform_device *pdev = to_platform_device(dev);
	struct msm_drm_private *priv = platform_get_drvdata(pdev);
	struct dpu_kms *dpu_kms = to_dpu_kms(priv->kms);

	/* Drop the performance state vote */
	{
		/* v159 取证：我们的 overlay 没有 operating-points-v2，OPP 表是空的；
		 * 此时 dev_pm_opp_set_rate() 会退化成裸 clk_set_rate(core, 0)。记录其返回值。
		 * v160：overlay 已补 operating-points-v2（单档 200MHz），此处走
		 * _set_opp(opp=NULL) -> _disable_opp_table()，不碰时钟，保留本行取证。 */
		int zj_rc = dev_pm_opp_set_rate(dev, 0);

		pr_info("zj-opp suspend set_rate(0) rc=%d core_rate=%lu\n",
			zj_rc, dpu_kms_get_clk_rate(dpu_kms, "core"));
	}
	clk_bulk_disable_unprepare(dpu_kms->num_clocks, dpu_kms->clocks);
	pr_info("zj-opp suspend clks-off core_rate=%lu\n",
		dpu_kms_get_clk_rate(dpu_kms, "core"));
	zj_dump_mdss_gdsc("suspend-off");

	for (i = 0; i < dpu_kms->num_paths; i++)
		icc_set_bw(dpu_kms->path[i], 0, 0);

	return 0;
}

static int __maybe_unused dpu_runtime_resume(struct device *dev)
{
	int rc = -1;
	struct platform_device *pdev = to_platform_device(dev);
	struct msm_drm_private *priv = platform_get_drvdata(pdev);
	struct dpu_kms *dpu_kms = to_dpu_kms(priv->kms);
	struct drm_encoder *encoder;
	struct drm_device *ddev;

	ddev = dpu_kms->dev;

	{
		extern void zj_stage(unsigned long v);

		zj_stage(0xB0);
	}
	zj_dump_dpu_clks("pre", dpu_kms);
	zj_dump_mdss_gdsc("resume-pre");
	/* v187：DPU 恢复时把 MDSS GDSC 拉起来（幂等，key 40/41/42） */
	zj_mdss_gdsc_force_on();
	/* v189：把 DPU 的 SMMU 流 0x900 转储 + 受保护地切到 bypass（key 48..57） */
	zj_smmu_dpu_bypass();
	rc = clk_bulk_prepare_enable(dpu_kms->num_clocks, dpu_kms->clocks);
	if (rc) {
		DPU_ERROR("clock enable failed rc:%d\n", rc);
		zj_dump_dpu_clks("fail", dpu_kms);
		zj_dump_mdss_gdsc("resume-fail");
		return rc;
	}
	zj_dump_mdss_gdsc("resume-ok");
	{
		extern void zj_stage(unsigned long v);

		zj_stage(0xB1);
	}

	dpu_vbif_init_memtypes(dpu_kms);
	{
		extern void zj_stage(unsigned long v);

		zj_stage(0xB2);
	}

	drm_for_each_encoder(encoder, ddev)
		dpu_encoder_virt_runtime_resume(encoder);

	return rc;
}

static const struct dev_pm_ops dpu_pm_ops = {
	SET_RUNTIME_PM_OPS(dpu_runtime_suspend, dpu_runtime_resume, NULL)
	SET_SYSTEM_SLEEP_PM_OPS(pm_runtime_force_suspend,
				pm_runtime_force_resume)
	.prepare = msm_kms_pm_prepare,
	.complete = msm_kms_pm_complete,
};

static const struct of_device_id dpu_dt_match[] = {
	/* zijin: SM7325 的 DPU 寄存器布局与 SC7280(DPU 7.2) 逐块一致
	 * （ctl 0x15000 / intf 0x34000 / lm 0x44000 / pp 0x69000 / sspp 0x4000 /
	 *  dspp 0x54000，均由 vendor qcom,sde-* 偏移 -0x1000 核对）。
	 * 抄 sm8250(6.0) 是错的：它 intf 在 0x6a000，会让 hw_intr 用 legacy 中断表
	 * 写到错误地址把总线写死（v141 实测卡在 dpu_core_irq_preinstall）。
	 * 先用上游 sc7280 catalog；缺的 merge3d/dsc/lm 数量后续按 vendor 补。 */
	{ .compatible = "qcom,sm7325-dpu", .data = &dpu_sc7280_cfg, },
	{ .compatible = "qcom,msm8998-dpu", .data = &dpu_msm8998_cfg, },
	{ .compatible = "qcom,qcm2290-dpu", .data = &dpu_qcm2290_cfg, },
	{ .compatible = "qcom,sdm630-mdp5", .data = &dpu_sdm630_cfg, },
	{ .compatible = "qcom,sdm660-mdp5", .data = &dpu_sdm660_cfg, },
	{ .compatible = "qcom,sdm670-dpu", .data = &dpu_sdm670_cfg, },
	{ .compatible = "qcom,sdm845-dpu", .data = &dpu_sdm845_cfg, },
	{ .compatible = "qcom,sc7180-dpu", .data = &dpu_sc7180_cfg, },
	{ .compatible = "qcom,sc7280-dpu", .data = &dpu_sc7280_cfg, },
	{ .compatible = "qcom,sc8180x-dpu", .data = &dpu_sc8180x_cfg, },
	{ .compatible = "qcom,sc8280xp-dpu", .data = &dpu_sc8280xp_cfg, },
	{ .compatible = "qcom,sm6115-dpu", .data = &dpu_sm6115_cfg, },
	{ .compatible = "qcom,sm6125-dpu", .data = &dpu_sm6125_cfg, },
	{ .compatible = "qcom,sm6350-dpu", .data = &dpu_sm6350_cfg, },
	{ .compatible = "qcom,sm6375-dpu", .data = &dpu_sm6375_cfg, },
	{ .compatible = "qcom,sm7150-dpu", .data = &dpu_sm7150_cfg, },
	{ .compatible = "qcom,sm8150-dpu", .data = &dpu_sm8150_cfg, },
	{ .compatible = "qcom,sm8250-dpu", .data = &dpu_sm8250_cfg, },
	{ .compatible = "qcom,sm8350-dpu", .data = &dpu_sm8350_cfg, },
	{ .compatible = "qcom,sm8450-dpu", .data = &dpu_sm8450_cfg, },
	{ .compatible = "qcom,sm8550-dpu", .data = &dpu_sm8550_cfg, },
	{ .compatible = "qcom,sm8650-dpu", .data = &dpu_sm8650_cfg, },
	{ .compatible = "qcom,x1e80100-dpu", .data = &dpu_x1e80100_cfg, },
	{}
};
MODULE_DEVICE_TABLE(of, dpu_dt_match);

static struct platform_driver dpu_driver = {
	.probe = dpu_dev_probe,
	.remove_new = dpu_dev_remove,
	.shutdown = msm_kms_shutdown,
	.driver = {
		.name = "msm_dpu",
		.of_match_table = dpu_dt_match,
		.pm = &dpu_pm_ops,
	},
};

void __init msm_dpu_register(void)
{
	platform_driver_register(&dpu_driver);
}

void __exit msm_dpu_unregister(void)
{
	platform_driver_unregister(&dpu_driver);
}
