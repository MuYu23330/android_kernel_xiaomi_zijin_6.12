/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __ZIJIN_K9E_H__
#define __ZIJIN_K9E_H__
#include <linux/types.h>
#include <linux/errno.h>

struct mipi_dsi_device;
struct k9e_cmd {
	u8 dtype;
	u8 wait_ms;
	u16 len;
	const u8 *data;
};

#if IS_BUILTIN(CONFIG_DRM_MSM) && IS_BUILTIN(CONFIG_DRM_MSM_DSI)
int msm_dsi_k9e_batch(struct mipi_dsi_device *dsi, const struct k9e_cmd *cmd, size_t n);
#else
static inline int msm_dsi_k9e_batch(struct mipi_dsi_device *dsi, const struct k9e_cmd *cmd, size_t n)
{
	return -EOPNOTSUPP;
}
#endif
#endif
