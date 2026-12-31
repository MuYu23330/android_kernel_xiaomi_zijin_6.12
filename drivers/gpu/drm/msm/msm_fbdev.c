// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2013 Red Hat
 * Author: Rob Clark <robdclark@gmail.com>
 */

#include <linux/fb.h>
#include <linux/workqueue.h>

#include <drm/drm_drv.h>
#include <drm/drm_client.h>
#include <drm/drm_crtc_helper.h>
#include <drm/drm_fb_helper.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_prime.h>

#include "msm_drv.h"
#include "msm_gem.h"
#include "msm_kms.h"

/* zijin v170：固定判据槽（key 定义在 init/zijin_diag.c） */
extern void zj_fix(unsigned int key, long val);
extern void zj_fix3(unsigned int key, long val);
#define ZJF_COMMIT_RET	31
#define ZJF_MS_CONN_ID	32
#define ZJF_MS_CRTC_ID	33
#define ZJF_MS_NUMCONN	37
#define ZJF_VRAM_MB	39
#define ZJF_HOTPLUG_COMMIT	46

/*
 * ═══ zijin v214：周期性把 fb 重填成纯红 ═══
 *
 * 【为什么】Android 用户态（SurfaceFlinger）一旦抢到 DRM master，
 * 就会把 fb 换成它自己的缓冲（开机阶段常是全黑）。
 * 每 500ms 重填一次、连续 120 次（60 秒）：
 *   - 若屏幕出现红色（哪怕闪烁）⟹ **链路全通、时序也没问题**，
 *     黑屏是**用户态**在画 ⟹ 转去查 Android 侧
 *   - 若出现花屏/横线 ⟹ **时序错**（像素时钟 / DSI timing）
 *   - 若始终全黑 ⟹ fb 根本没被扫到
 *
 * 【判据】key215 = 重填次数；key216 = 重填目标物理地址；
 *        key217 = 最后一次重填回读到的像素（应为 0xFFFF0000）；
 *        key218 = 最后一次重填的 jiffies（看是否被中断）。
 */
static struct delayed_work zj_refill_work;
static u32 *zj_refill_p32;
static unsigned int zj_refill_n32;
static unsigned int zj_refill_stride_px;
static unsigned int zj_refill_w;
static unsigned int zj_refill_h;
static unsigned long zj_refill_paddr;
static unsigned long zj_refill_cnt;
static bool zj_refill_inited;

static void zj_refill_work_fn(struct work_struct *w)
{
	unsigned int x, y;

	if (!zj_refill_p32 || zj_refill_cnt >= 120)
		return;

	for (y = 0; y < zj_refill_h && (y * zj_refill_stride_px) < zj_refill_n32; y++) {
		for (x = 0; x < zj_refill_w &&
		     (y * zj_refill_stride_px + x) < zj_refill_n32; x++)
			zj_refill_p32[y * zj_refill_stride_px + x] = 0xFFFF0000U;
	}
	wmb();

	zj_refill_cnt++;
	zj_fix3(215, zj_refill_cnt);
	zj_fix3(216, zj_refill_paddr);
	zj_fix3(217, (long)zj_refill_p32[0]);
	zj_fix3(218, jiffies);

	if (zj_refill_cnt < 120)
		schedule_delayed_work(&zj_refill_work, msecs_to_jiffies(500));
}

static void zj_refill_setup(void *buf, unsigned int n32, unsigned int stride_px,
			    unsigned int w, unsigned int h, unsigned long paddr)
{
	zj_refill_p32 = (u32 *)buf;
	zj_refill_n32 = n32;
	zj_refill_stride_px = stride_px;
	zj_refill_w = w;
	zj_refill_h = h;
	zj_refill_paddr = paddr;
	zj_refill_cnt = 0;

	if (!zj_refill_inited) {
		INIT_DELAYED_WORK(&zj_refill_work, zj_refill_work_fn);
		zj_refill_inited = true;
	}
	schedule_delayed_work(&zj_refill_work, msecs_to_jiffies(500));
}

/*
 * zijin v196：只加游标，不改任何行为。FIX3 key 64..109，值 = 0xF19600 + key。
 * v195 已证：initial_config 进了、single_fb_probe 之后那对槽没落盘
 * ⟹ 挂死在 drm_client_modeset_probe() / drm_fb_helper_single_fb_probe() 之内。
 * 本文件负责 msm_fbdev_setup / hotplug / msm_fbdev_create 三段。
 */
extern void zj_fix3(unsigned int key, long val);
#define ZJ196(k) zj_fix3((k), 0xF19600L + (long)(k))

/* zijin v197：粗粒度进度（key 128=跨启动最大 / 129=本次启动），步号 16 = initial_config 返回 */
extern void zj_fix3_max(unsigned int key, long val);
#define ZJ197(s) do { \
		zj_fix3_max(128, 0xF19700L + (long)(s)); \
		zj_fix3(129, 0xF19700L + (long)(s)); \
	} while (0)

/*
 * v170：没有 fbcon（CONFIG_FRAMEBUFFER_CONSOLE 未开）时，register_framebuffer()
 * 之后**没有任何人会 commit** ⟹ CRTC 永远不 enable ⟹ panel 的 prepare()/enable()
 * 永远不被调用（v169 实测 key16 prep_ret=0 / key22 oncmd_cnt=0）。
 * 这里在 initial_config 成功后延迟 3s 显式做一次 drm_client_modeset_commit()，
 * 走真实 atomic modeset ⟹ CRTC enable ⟹ bridge pre_enable ⟹ panel prepare()。
 *
 * 放 delayed work 而不是 probe 同步做：即使 modeset 挂死，心跳（zj_hb_work）
 * 和其它子系统仍然活着，证据通道不会跟着一起死。
 */
static struct delayed_work zj_commit_work;
static struct drm_device *zj_commit_dev;

static void zj_commit_work_fn(struct work_struct *w)
{
	struct drm_fb_helper *helper;
	int ret;

	if (!zj_commit_dev)
		return;
	helper = zj_commit_dev->fb_helper;
	if (!helper) {
		zj_fix(ZJF_COMMIT_RET, -ENODEV);
		return;
	}
	if (!helper->fb) {
		zj_fix(ZJF_COMMIT_RET, -ENOENT);
		return;
	}
	pr_info("zj-usb v373 commit enter fb=%p\n", helper->fb);
	{
		struct msm_drm_private *priv = zj_commit_dev->dev_private;
		struct drm_mode_set *ms = helper->client.modesets;

		if (ms) {
			zj_fix(ZJF_MS_NUMCONN, ms[0].num_connectors);
			if (ms[0].num_connectors > 0 && ms[0].connectors[0])
				zj_fix(ZJF_MS_CONN_ID, ms[0].connectors[0]->base.id);
			if (ms[0].crtc)
				zj_fix(ZJF_MS_CRTC_ID, ms[0].crtc->base.id);
		}
		zj_fix(ZJF_VRAM_MB, priv ? (long)(priv->vram.size >> 20) : -1);
	}
	ret = drm_client_modeset_commit(&helper->client);
	zj_fix(ZJF_COMMIT_RET, ret);
	pr_info("zj-usb v373 commit ret=%d\n", ret);
}

static bool fbdev = true;
MODULE_PARM_DESC(fbdev, "Enable fbdev compat layer");
module_param(fbdev, bool, 0600);

/*
 * fbdev funcs, to implement legacy fbdev interface on top of drm driver
 */

FB_GEN_DEFAULT_DEFERRED_SYSMEM_OPS(msm_fbdev,
				   drm_fb_helper_damage_range,
				   drm_fb_helper_damage_area)

static int msm_fbdev_mmap(struct fb_info *info, struct vm_area_struct *vma)
{
	struct drm_fb_helper *helper = (struct drm_fb_helper *)info->par;
	struct drm_gem_object *bo = msm_framebuffer_bo(helper->fb, 0);

	return drm_gem_prime_mmap(bo, vma);
}

static void msm_fbdev_fb_destroy(struct fb_info *info)
{
	struct drm_fb_helper *helper = (struct drm_fb_helper *)info->par;
	struct drm_framebuffer *fb = helper->fb;
	struct drm_gem_object *bo = msm_framebuffer_bo(fb, 0);

	DBG();

	drm_fb_helper_fini(helper);

	/* this will free the backing object */
	msm_gem_put_vaddr(bo);
	drm_framebuffer_remove(fb);

	drm_client_release(&helper->client);
	drm_fb_helper_unprepare(helper);
	kfree(helper);
}

static const struct fb_ops msm_fb_ops = {
	.owner = THIS_MODULE,
	__FB_DEFAULT_DEFERRED_OPS_RDWR(msm_fbdev),
	DRM_FB_HELPER_DEFAULT_OPS,
	__FB_DEFAULT_DEFERRED_OPS_DRAW(msm_fbdev),
	.fb_mmap = msm_fbdev_mmap,
	.fb_destroy = msm_fbdev_fb_destroy,
};

static int msm_fbdev_create(struct drm_fb_helper *helper,
		struct drm_fb_helper_surface_size *sizes)
{
	struct drm_device *dev = helper->dev;
	struct msm_drm_private *priv = dev->dev_private;
	struct drm_framebuffer *fb = NULL;
	struct drm_gem_object *bo;
	struct fb_info *fbi = NULL;
	uint64_t paddr;
	uint32_t format;
	int ret, pitch;

	format = drm_mode_legacy_fb_format(sizes->surface_bpp, sizes->surface_depth);

	DBG("create fbdev: %dx%d@%d (%dx%d)", sizes->surface_width,
			sizes->surface_height, sizes->surface_bpp,
			sizes->fb_width, sizes->fb_height);

	pitch = align_pitch(sizes->surface_width, sizes->surface_bpp);
	ZJ196(87);				/* v196：msm_fbdev_create 入口 */
	fb = msm_alloc_stolen_fb(dev, sizes->surface_width,
			sizes->surface_height, pitch, format);
	ZJ196(88);				/* v196：msm_alloc_stolen_fb 返回 */

	if (IS_ERR(fb)) {
		DRM_DEV_ERROR(dev->dev, "failed to allocate fb\n");
		return PTR_ERR(fb);
	}

	bo = msm_framebuffer_bo(fb, 0);

	/*
	 * NOTE: if we can be guaranteed to be able to map buffer
	 * in panic (ie. lock-safe, etc) we could avoid pinning the
	 * buffer now:
	 */
	ZJ196(89);				/* v196：第一次 IOMMU map 之前 */
	ret = msm_gem_get_and_pin_iova(bo, priv->kms->aspace, &paddr);
	ZJ196(90);				/* v196：get_and_pin_iova 返回 */
	zj_fix3(91, (long)ret);
	zj_fix3(92, (long)paddr);
	if (ret) {
		DRM_DEV_ERROR(dev->dev, "failed to get buffer obj iova: %d\n", ret);
		goto fail;
	}

	fbi = drm_fb_helper_alloc_info(helper);
	ZJ196(93);				/* v196：alloc_info 返回 */
	if (IS_ERR(fbi)) {
		DRM_DEV_ERROR(dev->dev, "failed to allocate fb info\n");
		ret = PTR_ERR(fbi);
		goto fail;
	}

	DBG("fbi=%p, dev=%p", fbi, dev);

	helper->fb = fb;

	fbi->fbops = &msm_fb_ops;

	drm_fb_helper_fill_info(fbi, helper, sizes);

	ZJ196(94);				/* v196：msm_gem_get_vaddr 之前 */
	fbi->screen_buffer = msm_gem_get_vaddr(bo);
	ZJ196(95);				/* v196：msm_gem_get_vaddr 返回 */
	if (IS_ERR(fbi->screen_buffer)) {
		ret = PTR_ERR(fbi->screen_buffer);
		goto fail;
	}
	fbi->screen_size = bo->size;
	fbi->fix.smem_start = paddr;
	fbi->fix.smem_len = bo->size;

	/*
	 * ═══ zijin v209：把 fb 显存填成棋盘格 ═══
	 *
	 * 【为什么做这个】v200~v208 八轮判据已把软件路径查空：
	 *   - K#1 kickoff 失败 → `enable_state=ERR_NEEDS_HW_RESET`
	 *   - K#2 前 `dpu_encoder_helper_hw_reset()` → `ctl->ops.reset()` 成功（key152=1/153=0）
	 *   - K#2 kickoff 后 **48ms** PP done 正常到来（key187=12jiffies / key188=48ms，
	 *     远小于 KICKOFF_TIMEOUT_MS=84ms）
	 *   - `FIX k36 CRTC_ENABLE=1` / `k30 FBHASFB=1` / `k46 HOTPLUG_COMMIT=1`
	 * ⟹ **DPU 确实完成了一帧、CRTC 已使能、fb 存在**。
	 *
	 * 【要回答的问题】显示链路到底通不通？屏幕黑是因为"没人画"还是"扫描有问题"？
	 *
	 * 【为什么用棋盘格而不是纯色】
	 *   纯白容易被误认成"背光亮了但没数据"；而**规则棋盘格能证明扫描时序正确**
	 *   —— 若时序/同步错，看到的会是花屏而不是整齐图案。
	 *   块大小 64x64，按 32bpp 写 0xFFFFFFFF / 0x00000000，与具体格式无关。
	 *
	 * 【怎么读结果】
	 *   屏幕出现整齐棋盘格 ⟹ **显示链路完全正常**，屏幕黑纯粹是"没人往 fb 画"
	 *     ⟹ 转去解决"谁来画"（fbcon 已被 v201 证伪、USB/adb 不通导致用户态驱动不了）
	 *   仍全黑 / 仍是花屏 ⟹ 扫描侧真有问题，回到 DPU/DSI。
	 *
	 * 【判据】key192=fb iova key193=fb 字节数 key194=填充像素数 key195=bpp
	 *        key196=填完后回读的第一个像素 key197=width key198=height
	 *
	 * 【清槽】key192..199 落在 128..254，由签名（本轮 0xF1A9FF）自动清零。
	 */
	{
		extern void zj_fix3(unsigned int key, long val);
		u32 *p32 = (u32 *)fbi->screen_buffer;
		unsigned int n32 = (unsigned int)(bo->size / sizeof(u32));
		unsigned int stride_px = pitch / sizeof(u32);
		unsigned int fw = sizes->surface_width;
		unsigned int fh = sizes->surface_height;
		unsigned int x, y;
		unsigned long filled = 0;

		zj_fix3(192, (long)paddr);
		zj_fix3(193, (long)bo->size);
		zj_fix3(195, (long)sizes->surface_bpp);
		zj_fix3(197, (long)fw);
		zj_fix3(198, (long)fh);

		/*
		 * ═══ zijin v214：改成**纯红**（v209 的棋盘格是设计错误）═══
		 *
		 * 【为什么改】v209 用棋盘格是**诊断工具选错了**：
		 *   棋盘格对时序误差**极其敏感**，DSI 时序/像素时钟一旦不对，
		 *   棋盘格就会显示成**横线杂纹** —— 而用户看到的正是「小花屏/花屏横线」。
		 *   ⟹ **棋盘格根本无法区分「fb 没被扫到」和「时序错了」**。
		 *
		 * 【纯色的价值】纯色对时序误差**不敏感**：就算时序错，
		 *   纯红扫出来仍是纯红（可能偏移/拉伸/重复），不会变成杂纹。
		 *   一次就能三分：
		 *     屏幕红     ⟹ 链路全通、时序也没问题 ⟹ 黑屏是**用户态**覆盖
		 *     花屏/横线  ⟹ **时序错**（像素时钟 / DSI timing）
		 *     全黑       ⟹ fb 根本没被扫到
		 *
		 * 【为什么还要周期重填】Android 用户态（SurfaceFlinger）一旦抢到
		 *   DRM master 就会把 fb 换成它自己的缓冲（开机常是全黑）。
		 *   每 500ms 重填一次、连续 120 次（60 秒），即使被覆盖也能看出来。
		 */
		for (y = 0; y < fh && (y * stride_px) < n32; y++) {
			for (x = 0; x < fw && (y * stride_px + x) < n32; x++) {
				p32[y * stride_px + x] = 0xFFFF0000U;	/* 纯红 */
				filled++;
			}
		}
		zj_fix3(194, (long)filled);

		/* 回读验证：写入真的落到显存了吗（不是只进了 cache） */
		wmb();
		zj_fix3(196, (long)p32[0]);
		if (stride_px > 64 && n32 > 64)
			zj_fix3(199, (long)p32[64]);
		pr_info("zj-usb v373 fb filled SOLID RED: iova=0x%lx size=%lu bpp=%u %ux%u stride_px=%u filled=%lu first=%08x\n",
			(unsigned long)paddr, (unsigned long)bo->size,
			sizes->surface_bpp, fw, fh, stride_px, filled, p32[0]);

		/* 交给周期性重填 work（防 Android 用户态覆盖） */
		zj_refill_setup(fbi->screen_buffer, n32, stride_px, fw, fh,
				(unsigned long)paddr);
	}

	DBG("par=%p, %dx%d", fbi->par, fbi->var.xres, fbi->var.yres);
	DBG("allocated %dx%d fb", fb->width, fb->height);

	ZJ196(96);				/* v196：msm_fbdev_create 正常返回 */
	return 0;

fail:
	drm_framebuffer_remove(fb);
	return ret;
}

static int msm_fbdev_fb_dirty(struct drm_fb_helper *helper,
			      struct drm_clip_rect *clip)
{
	struct drm_device *dev = helper->dev;
	int ret;

	/* Call damage handlers only if necessary */
	if (!(clip->x1 < clip->x2 && clip->y1 < clip->y2))
		return 0;

	if (helper->fb->funcs->dirty) {
		ret = helper->fb->funcs->dirty(helper->fb, NULL, 0, 0, clip, 1);
		if (drm_WARN_ONCE(dev, ret, "Dirty helper failed: ret=%d\n", ret))
			return ret;
	}

	return 0;
}

static const struct drm_fb_helper_funcs msm_fb_helper_funcs = {
	.fb_probe = msm_fbdev_create,
	.fb_dirty = msm_fbdev_fb_dirty,
};

/*
 * struct drm_client
 */

static void msm_fbdev_client_unregister(struct drm_client_dev *client)
{
	struct drm_fb_helper *fb_helper = drm_fb_helper_from_client(client);

	if (fb_helper->info) {
		drm_fb_helper_unregister_info(fb_helper);
	} else {
		drm_client_release(&fb_helper->client);
		drm_fb_helper_unprepare(fb_helper);
		kfree(fb_helper);
	}
}

static int msm_fbdev_client_restore(struct drm_client_dev *client)
{
	drm_fb_helper_lastclose(client->dev);

	return 0;
}

static int msm_fbdev_client_hotplug(struct drm_client_dev *client)
{
	struct drm_fb_helper *fb_helper = drm_fb_helper_from_client(client);
	struct drm_device *dev = client->dev;
	int ret;

	if (dev->fb_helper)
		return drm_fb_helper_hotplug_event(dev->fb_helper);

	ZJ196(69);				/* v196：hotplug 入口 */
	ret = drm_fb_helper_init(dev, fb_helper);
	ZJ196(70);				/* v196：drm_fb_helper_init 返回 */
	if (ret)
		goto err_drm_err;

	if (!drm_drv_uses_atomic_modeset(dev))
		drm_helper_disable_unused_functions(dev);

	ZJ196(71);				/* v196：initial_config 之前 */
	ret = drm_fb_helper_initial_config(fb_helper);
	ZJ196(72);				/* v196：initial_config 返回 */
	ZJ197(16);				/* v197：initial_config 返回（粗粒度） */
	if (ret)
		goto err_drm_fb_helper_fini;

	/* v172：v171 实测真正的 modeset commit 来自 drm_fb_helper_hotplug_event()
	 * （Workqueue: events output_poll_execute），它发生在本函数返回**之后**，
	 * 而 v171 的 3s 延迟 work 在 oops 之前根本没跑到 ⟹ key31/32/33/37/39 全是
	 * "槽位从未被写入"的 0，被误读成"commit 成功"。
	 * 所以把 modeset[0] 的记录点搬到这里（initial_config 刚做完 probe）。 */
	{
		struct msm_drm_private *priv = dev->dev_private;
		struct drm_mode_set *ms = fb_helper->client.modesets;

		zj_fix(ZJF_HOTPLUG_COMMIT, 1);
		if (ms) {
			zj_fix(ZJF_MS_NUMCONN, ms[0].num_connectors);
			if (ms[0].num_connectors > 0 && ms[0].connectors[0])
				zj_fix(ZJF_MS_CONN_ID, ms[0].connectors[0]->base.id);
			if (ms[0].crtc)
				zj_fix(ZJF_MS_CRTC_ID, ms[0].crtc->base.id);
		}
		zj_fix(ZJF_VRAM_MB, priv ? (long)(priv->vram.size >> 20) : -1);
		pr_info("zj-usb v373 initcfg ms=%p nconn=%zu vram=%luMB\n", ms,
			ms ? ms[0].num_connectors : (size_t)0,
			priv ? (unsigned long)(priv->vram.size >> 20) : 0UL);
	}

	/* v170：initial_config 只做了 probe + 分配 fb + register_framebuffer，
	 * 没有 fbcon 就没人 commit ⟹ 显式补一次（延迟 3s，见文件头说明）。
	 * v172：实测 hotplug 事件已经会 commit，这里保留作为兜底。 */
	zj_commit_dev = dev;
	schedule_delayed_work(&zj_commit_work, msecs_to_jiffies(3000));

	return 0;

err_drm_fb_helper_fini:
	drm_fb_helper_fini(fb_helper);
err_drm_err:
	drm_err(dev, "Failed to setup fbdev emulation (ret=%d)\n", ret);
	return ret;
}

static const struct drm_client_funcs msm_fbdev_client_funcs = {
	.owner		= THIS_MODULE,
	.unregister	= msm_fbdev_client_unregister,
	.restore	= msm_fbdev_client_restore,
	.hotplug	= msm_fbdev_client_hotplug,
};

/* initialize fbdev helper */
void msm_fbdev_setup(struct drm_device *dev)
{
	struct drm_fb_helper *helper;
	int ret;

	if (!fbdev)
		return;

	ZJ196(65);				/* v196：msm_fbdev_setup 入口 */
	drm_WARN(dev, !dev->registered, "Device has not been registered.\n");
	drm_WARN(dev, dev->fb_helper, "fb_helper is already set!\n");

	helper = kzalloc(sizeof(*helper), GFP_KERNEL);
	if (!helper)
		return;
	drm_fb_helper_prepare(dev, helper, 32, &msm_fb_helper_funcs);

	INIT_DELAYED_WORK(&zj_commit_work, zj_commit_work_fn);	/* v170 */

	ret = drm_client_init(dev, &helper->client, "fbdev", &msm_fbdev_client_funcs);
	ZJ196(66);				/* v196：drm_client_init 返回 */
	zj_fix3(67, (long)ret);
	if (ret) {
		drm_err(dev, "Failed to register client: %d\n", ret);
		goto err_drm_fb_helper_unprepare;
	}

	drm_client_register(&helper->client);
	ZJ196(68);				/* v196：drm_client_register 返回 */

	return;

err_drm_fb_helper_unprepare:
	drm_fb_helper_unprepare(helper);
	kfree(helper);
}
