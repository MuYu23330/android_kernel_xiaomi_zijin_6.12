// SPDX-License-Identifier: GPL-2.0+
/*
 * zijin v169：k9e（1080x2400 cmd-mode）panel 驱动 —— 从"空壳"补成"能点亮"。
 *
 * 相对 v168 的唯一主变量：prepare() 上电 + enable() 下发原厂 on-command。
 *
 * 【证据链（每条都有源码/实测出处）】
 *  1) DCS 必须放在 enable()，不能放 prepare()：
 *     dsi_host_transfer()（dsi_host.c:1663）`if (!msg || !msm_host->power_on) return -EINVAL;`
 *     而 power_on 只在 dsi_mgr_bridge_pre_enable() → msm_dsi_host_power_on() 里拉起。
 *     桥序（drm_bridge.c）：pre_enable 用 list_for_each_entry_reverse（panel 先、DSI 后），
 *     enable 用 list_for_each_entry_from（DSI 先、panel 后）⟹ enable() 时 host 已上电。
 *  2) 三条供电轨（5.4 真机亮灭屏 82 条 regulator 全量 diff，只有这三条翻转）：
 *       vdd  3.00V ⟵ pm8350c_l13      vddio 1.80V ⟵ pm8350c_l12
 *       dvdd 1.23V ⟵ pm7325_l16
 *     6.12 能取到电：regulator_get(dev,"pm8350c_l13") 走 regulator_dev_lookup()
 *     （core.c:1970-1997）DT 查不到 → regulator_map_list 空 → regulator_lookup_by_name()
 *     按 rdev_get_name() 匹配（core.c:1922-1927），而 qcom-rpmh-vrm-shim.c 就是用
 *     DT 的 regulator-name 注册的，名字完全对得上。
 *     shim 真的写了 RPMh：v168 实测 kwlog 有
 *       "zj-usb v59 setvol pm7325_l1 mv=912 addr=0x40500 ret=0"
 *     ⟹ cmd_db 拿到非零 vrm_addr，rpmh_write 返回 0。
 *  3) 复位脚 = GPIO 44（qcom,platform-reset-gpio = <&tlmm 44 0>），
 *     序列 qcom,mdss-dsi-reset-sequence = <1 11 0 1 1 11>（高 11ms / 低 1ms / 高 11ms）。
 *     基 DT 有 tlmm 符号（/soc/pinctrl@f000000，qcom,yupik-pinctrl，#gpio-cells=<2>）。
 *  4) 原厂 on-command 1377 字节 / 70 条，off-command 18 字节 / 2 条，
 *     7 字节头 <dtype last vc ack wait_ms dlen:2BE>，逐条解析无截断、语义自洽
 *     （0x11 Sleep Out 等 80ms、0x29 Display On、0xf0 55 aa 52 08 xx 翻页）。
 *  5) v448: on-command 表外另发 PPS。仅 zijin 固定模式使用单路 DSC。
 *  6) EOT：原厂 qcom,mdss-dsi-tx-eot-append 属性**不存在** ⟹ 5.4 不追加 EOT，
 *     对应 dsi_host.c:812 的 `if (!(flags & MIPI_DSI_MODE_NO_EOT_PACKET))` ⟹ 置上该标志。
 *  7) 判据走 init/zijin_diag.c 的 0x12900 固定槽（v169 把 ZJ_FIX_N 16 提到 32）：
 *     key7=panel_probe key8=panel_ret key12=supply_ret key13=supply_ok
 *     key14=reset_ret key15=reset_done key16=prep_ret key17=oncmd_ret
 *     key18=oncmd_idx key19=bright_ret key20=enable_ret key21=disable_ret key22=oncmd_cnt
 *     key23=offcmd_idx
 *     zj_fix() 没有 EXPORT_SYMBOL ⟹ 本驱动必须 built-in（Kconfig 用 bool）。
 */
#include <linux/delay.h>
#include <linux/backlight.h>
#include <linux/completion.h>
#include <linux/fb.h>
#include <linux/errno.h>
#include <linux/gpio/consumer.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/regulator/consumer.h>
#include <linux/zijin_kick.h>

#include <video/mipi_display.h>

#include <drm/display/drm_dsc_helper.h>
#include <drm/drm_mipi_dsi.h>
#include <drm/drm_panel.h>
#include <drm/drm_probe_helper.h>
#include <drm/zijin_k9e.h>

/* init/zijin_diag.c */
extern void zj_fix(unsigned int key, long val);
/* v212：backlight 判据计数器 */
unsigned long zj_bl_update_cnt;
unsigned long zj_bl_last_level;
#define ZJF_PANEL_PROBE		7
#define ZJF_PANEL_RET		8
#define ZJF_SUPPLY_RET		12
#define ZJF_SUPPLY_OK		13
#define ZJF_RESET_RET		14
#define ZJF_RESET_DONE		15
#define ZJF_PREP_RET		16
#define ZJF_ONCMD_RET		17
#define ZJF_ONCMD_IDX		18
#define ZJF_BRIGHT_RET		19
#define ZJF_ENABLE_RET		20
#define ZJF_DISABLE_RET		21
#define ZJF_ONCMD_CNT		22
#define ZJF_OFFCMD_IDX		23
/* v172：供电细分（set_voltage / enable 各自计数），见 k9e_power_on() 注释 */
#define ZJF_SETV_RET		40
#define ZJF_SETV_IDX		41
#define ZJF_EN_RET		42
#define ZJF_EN_IDX		43
#define ZJF_SETV_CNT		44
#define ZJF_EN_CNT		45

/* K9E command descriptors are shared with the built-in DSI host. */

static const u8 k9e_on[] = {
	0x90, 0x01, 0x91, 0xa9, 0x28, 0x00, 0x0c, 0xc2, 0x00, 0x03, 0x1c, 0x01, 0x7e, 0x00, 0x0f, 0x08,
	0xbb, 0x04, 0x3d, 0x10, 0xf0, 0x03, 0x01, 0x2c, 0x00, 0x35, 0x00, 0x2a, 0x00, 0x00, 0x04, 0x37,
	0x2b, 0x00, 0x00, 0x09, 0x5f, 0x53, 0x20, 0xf0, 0x55, 0xaa, 0x52, 0x08, 0x00, 0x6f, 0x02, 0xb2,
	0x08, 0x08, 0x51, 0x00, 0x00, 0x2f, 0x01, 0xf0, 0x55, 0xaa, 0x52, 0x08, 0x01, 0xc3, 0x94, 0x01,
	0x8c, 0xd0, 0x22, 0x02, 0x00, 0x6f, 0x01, 0xd2, 0x00, 0x00, 0x11, 0x6f, 0x06, 0xd2, 0x05, 0x6f,
	0x09, 0xd2, 0x00, 0x00, 0x6f, 0x0f, 0xd2, 0x00, 0xce, 0x00, 0xff, 0xaa, 0x55, 0xa5, 0x80, 0x6f,
	0x61, 0xf3, 0x80, 0xf0, 0x55, 0xaa, 0x52, 0x08, 0x00, 0xc0, 0x46, 0xbe, 0x0e, 0x0b, 0x6f, 0x05,
	0xbe, 0x88, 0x6f, 0x08, 0xb5, 0x32, 0x6f, 0x0b, 0xb5, 0x33, 0x23, 0x2b, 0x6f, 0x29, 0xd9, 0x00,
	0x6f, 0x01, 0xd9, 0x80, 0x6f, 0x07, 0xb2, 0x07, 0xff, 0x6f, 0x17, 0xb2, 0x07, 0xff, 0x6f, 0x1f,
	0xb2, 0x00, 0x50, 0xf0, 0x55, 0xaa, 0x52, 0x08, 0x07, 0xc0, 0x05, 0xc1, 0x30, 0x0f, 0x03, 0xc1,
	0x0b, 0xd1, 0xf2, 0xae, 0x3f, 0xfc, 0xdc, 0xaa, 0x3f, 0xf9, 0x27, 0x4a, 0x80, 0x00, 0xa7, 0xe2,
	0x79, 0x00, 0x1a, 0x00, 0x00, 0x85, 0x1f, 0x33, 0xb0, 0x0c, 0xf5, 0x0f, 0xe1, 0x95, 0x00, 0x00,
	0x00, 0x14, 0x18, 0x00, 0x19, 0x1f, 0x00, 0xc2, 0x38, 0x0f, 0x0d, 0x99, 0x02, 0x71, 0xf4, 0x7a,
	0x3f, 0xf9, 0xf8, 0xd6, 0xff, 0xfd, 0xe2, 0x02, 0x00, 0x00, 0x75, 0x80, 0x91, 0x00, 0x00, 0x20,
	0x00, 0x19, 0x8f, 0x33, 0xf0, 0x0a, 0xd7, 0x0f, 0x91, 0xe7, 0x00, 0x00, 0x04, 0x1e, 0x18, 0x04,
	0x23, 0x1f, 0x00, 0xc3, 0x36, 0x00, 0x03, 0xc1, 0x0b, 0xd1, 0x0d, 0x52, 0x00, 0x00, 0x00, 0x00,
	0x3f, 0xf3, 0x96, 0x04, 0x80, 0x00, 0x00, 0x00, 0x00, 0x03, 0xb2, 0x00, 0x04, 0x1d, 0x1f, 0x33,
	0xb0, 0x00, 0x00, 0x03, 0x1f, 0x95, 0x00, 0x00, 0x90, 0x14, 0x40, 0x90, 0x19, 0x47, 0x00, 0xc4,
	0x3e, 0x00, 0x0d, 0x99, 0x02, 0x71, 0x0b, 0x86, 0x00, 0x03, 0x5f, 0x48, 0xff, 0xfc, 0xc1, 0xec,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x04, 0x1e, 0x20, 0x04, 0x37, 0x8f, 0x33, 0xf0, 0x00, 0x00, 0x03,
	0x6f, 0xe7, 0x00, 0x00, 0x94, 0x1e, 0x40, 0x94, 0x23, 0x47, 0x00, 0xc5, 0x2c, 0x00, 0x0d, 0x99,
	0x02, 0x71, 0x0b, 0x86, 0x3f, 0xf4, 0xf9, 0xbc, 0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x80, 0x00, 0xd0, 0x90, 0x19, 0x3f, 0x33, 0xf0, 0x00, 0x00, 0x0c, 0x91, 0x19, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xc6, 0x2c, 0x00, 0x03, 0xc1, 0x0b, 0xd1, 0x0d, 0x52,
	0x3f, 0xfb, 0x3f, 0xbc, 0x00, 0x03, 0xfc, 0x18, 0x00, 0x00, 0x00, 0x00, 0x00, 0x90, 0x1a, 0x40,
	0x90, 0x85, 0x5f, 0x33, 0x30, 0x00, 0x00, 0x0c, 0xe1, 0x6b, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0xc7, 0x2a, 0x0f, 0x03, 0xc1, 0x0b, 0xd1, 0xf2, 0xae, 0x00, 0x01, 0x9c, 0xee,
	0x00, 0x09, 0x8d, 0x5e, 0x7f, 0xfe, 0xab, 0x86, 0x0d, 0x93, 0xb2, 0x40, 0x94, 0x1d, 0x5f, 0x33,
	0x3f, 0xf3, 0x0b, 0x00, 0x1f, 0x6b, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xc8,
	0x2a, 0x0f, 0x0d, 0x99, 0x02, 0x71, 0xf4, 0x7a, 0x00, 0x08, 0x5e, 0x62, 0xc0, 0x01, 0x20, 0x16,
	0x7f, 0xff, 0x0d, 0x95, 0xe5, 0x84, 0x1e, 0xd0, 0x94, 0x37, 0x3f, 0x33, 0xff, 0xf5, 0x29, 0x00,
	0x6f, 0x19, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xc9, 0x21, 0x00, 0x2a, 0x40,
	0x2b, 0xe4, 0x00, 0x00, 0x3f, 0xdd, 0x03, 0x00, 0x3f, 0xdc, 0x56, 0xc0, 0x80, 0x07, 0x3e, 0x61,
	0x00, 0x71, 0xb3, 0xfa, 0x82, 0x1d, 0x62, 0x33, 0xf0, 0x2b, 0x10, 0x0f, 0x98, 0x96, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xca, 0x27, 0x00, 0x2b, 0x11, 0x28, 0xa4, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x3f, 0xde, 0xa9, 0x78, 0x80, 0x00, 0x00, 0x00, 0x00, 0x72, 0x1e, 0xfa,
	0x82, 0x84, 0x63, 0x33, 0xd0, 0x00, 0x00, 0x03, 0x69, 0x9a, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0xcb, 0x2d, 0x00, 0x2a, 0x40, 0x2b, 0x11, 0x00, 0x00, 0x3f, 0xdd, 0x57, 0x80,
	0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x81, 0xb3, 0x63, 0x82, 0x1c, 0xcb, 0x33,
	0x90, 0x00, 0x00, 0x0c, 0x98, 0x69, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xcc,
	0x2b, 0x00, 0x29, 0x71, 0x29, 0x71, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x80, 0x00, 0x00, 0x00,
	0x7f, 0xf9, 0x4a, 0x9c, 0x1f, 0x82, 0x1d, 0x64, 0x82, 0x84, 0xcb, 0x33, 0x8f, 0xd6, 0x8f, 0x00,
	0x67, 0x67, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xcd, 0x2d, 0x00, 0x03, 0xc1,
	0x03, 0xc1, 0x00, 0x00, 0x3f, 0xff, 0x17, 0x42, 0x00, 0x00, 0x00, 0x00, 0x80, 0x00, 0x00, 0x00,
	0x00, 0x01, 0xfc, 0x3f, 0x02, 0x1b, 0x5e, 0x33, 0x50, 0x00, 0x00, 0x0c, 0xe1, 0x1f, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xce, 0x2b, 0x00, 0x03, 0xc1, 0x03, 0xc1, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xff, 0xff, 0xf1, 0xe8, 0x7f, 0x02, 0x1c, 0x3f,
	0x02, 0x3b, 0x5e, 0x33, 0x5f, 0xfc, 0x3f, 0x00, 0x1f, 0x1f, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0xcf, 0x21, 0x00, 0x03, 0xc1, 0x03, 0x84, 0x00, 0x00, 0x3f, 0xff, 0x1e, 0xc4,
	0x3f, 0xff, 0x26, 0x08, 0x00, 0x00, 0x0d, 0x32, 0x84, 0x01, 0xfc, 0x1f, 0x02, 0x1a, 0x3e, 0x33,
	0x80, 0x03, 0xa2, 0x0f, 0xe1, 0xe2, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xd0,
	0x27, 0x00, 0x03, 0xc1, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x3f, 0xff, 0x08, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x1b, 0x1f, 0x02, 0x3b, 0x3e, 0x33, 0x90, 0x00, 0x00, 0x03,
	0x1f, 0xe0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xf0, 0x55, 0xaa, 0x52, 0x08,
	0x01, 0xce, 0x08, 0x00, 0x01, 0x00, 0x04, 0x11, 0x00, 0x29, 0x00, 0xf0, 0x55, 0xaa, 0x52, 0x08,
	0x01, 0xce, 0x00, 0x00, 0x01, 0x00, 0x04,
};

static const struct k9e_cmd k9e_on_cmds[] = {
	{ 0x15,   0,   2, k9e_on + 0 },
	{ 0x39,   0,  19, k9e_on + 2 },
	{ 0x15,   0,   2, k9e_on + 21 },
	{ 0x05,   0,   2, k9e_on + 23 },
	{ 0x15,   0,   2, k9e_on + 25 },
	{ 0x39,   0,   5, k9e_on + 27 },
	{ 0x39,   0,   5, k9e_on + 32 },
	{ 0x15,   0,   2, k9e_on + 37 },
	{ 0x39,   0,   6, k9e_on + 39 },
	{ 0x39,   0,   2, k9e_on + 45 },
	{ 0x39,   0,   3, k9e_on + 47 },
	{ 0x39,   0,   3, k9e_on + 50 },
	{ 0x15,   0,   2, k9e_on + 53 },
	{ 0x39,   0,   6, k9e_on + 55 },
	{ 0x39,   0,   8, k9e_on + 61 },
	{ 0x39,   0,   2, k9e_on + 69 },
	{ 0x39,   0,   4, k9e_on + 71 },
	{ 0x39,   0,   2, k9e_on + 75 },
	{ 0x39,   0,   2, k9e_on + 77 },
	{ 0x39,   0,   2, k9e_on + 79 },
	{ 0x39,   0,   3, k9e_on + 81 },
	{ 0x39,   0,   2, k9e_on + 84 },
	{ 0x39,   0,   2, k9e_on + 86 },
	{ 0x39,   0,   2, k9e_on + 88 },
	{ 0x39,   0,   5, k9e_on + 90 },
	{ 0x39,   0,   2, k9e_on + 95 },
	{ 0x39,   0,   2, k9e_on + 97 },
	{ 0x39,   0,   6, k9e_on + 99 },
	{ 0x39,   0,   2, k9e_on + 105 },
	{ 0x39,   0,   3, k9e_on + 107 },
	{ 0x39,   0,   2, k9e_on + 110 },
	{ 0x39,   0,   2, k9e_on + 112 },
	{ 0x39,   0,   2, k9e_on + 114 },
	{ 0x39,   0,   2, k9e_on + 116 },
	{ 0x39,   0,   2, k9e_on + 118 },
	{ 0x39,   0,   4, k9e_on + 120 },
	{ 0x39,   0,   2, k9e_on + 124 },
	{ 0x39,   0,   2, k9e_on + 126 },
	{ 0x39,   0,   2, k9e_on + 128 },
	{ 0x39,   0,   2, k9e_on + 130 },
	{ 0x39,   0,   2, k9e_on + 132 },
	{ 0x39,   0,   3, k9e_on + 134 },
	{ 0x39,   0,   2, k9e_on + 137 },
	{ 0x39,   0,   3, k9e_on + 139 },
	{ 0x39,   0,   2, k9e_on + 142 },
	{ 0x39,   0,   3, k9e_on + 144 },
	{ 0x39,   0,   6, k9e_on + 147 },
	{ 0x39,   0,   2, k9e_on + 153 },
	{ 0x39,   0,  44, k9e_on + 155 },
	{ 0x39,   0,  44, k9e_on + 199 },
	{ 0x39,   0,  44, k9e_on + 243 },
	{ 0x39,   0,  44, k9e_on + 287 },
	{ 0x39,   0,  44, k9e_on + 331 },
	{ 0x39,   0,  44, k9e_on + 375 },
	{ 0x39,   0,  44, k9e_on + 419 },
	{ 0x39,   0,  44, k9e_on + 463 },
	{ 0x39,   0,  44, k9e_on + 507 },
	{ 0x39,   0,  44, k9e_on + 551 },
	{ 0x39,   0,  44, k9e_on + 595 },
	{ 0x39,   0,  44, k9e_on + 639 },
	{ 0x39,   0,  44, k9e_on + 683 },
	{ 0x39,   0,  44, k9e_on + 727 },
	{ 0x39,   0,  44, k9e_on + 771 },
	{ 0x39,   0,  44, k9e_on + 815 },
	{ 0x39,   0,   6, k9e_on + 859 },
	{ 0x39,   0,   6, k9e_on + 865 },
	{ 0x05,  80,   2, k9e_on + 871 },
	{ 0x05,   0,   2, k9e_on + 873 },
	{ 0x39,   0,   6, k9e_on + 875 },
	{ 0x39,   0,   6, k9e_on + 881 },
};

static const u8 k9e_off[] = {
	0x28, 0x00, 0x10, 0x00,
};

static const struct k9e_cmd k9e_off_cmds[] = {
	{ 0x05,  20,   2, k9e_off + 0 },
	{ 0x05,  80,   2, k9e_off + 2 },
};

struct k9e_supply {
	const char *name;
	int uv;
	int load_ua;
	unsigned int post_on_ms;
};

/*
 * Vendor dsi_panel_pwr_supply_k9e order: VDDIO -> DVDD -> VDD,
 * with a 10 ms post-on delay after each rail.
 */
static const struct k9e_supply k9e_supplies[] = {
	{ "pm8350c_l12", 1800000, 60700, 10 },	/* vddio 1.80V */
	{ "pm7325_l16",  1230000, 60700, 10 },	/* dvdd  1.23V */
	{ "pm8350c_l13", 3000000, 10000, 10 },	/* vdd   3.00V */
};

#define K9E_NUM_SUPPLIES	ARRAY_SIZE(k9e_supplies)
#define K9E_POWER_TIMEOUT_MS	200
/* qcom,mdss-dsi-reset-sequence = <1 11 0 1 1 11> */
static const struct {
	int level;
	int delay_ms;
} k9e_reset_seq[] = { { 1, 11 }, { 0, 1 }, { 1, 11 } };

struct k9e_panel {
	struct drm_panel base;
	struct drm_dsc_config dsc;
	struct mipi_dsi_device *link;
	struct regulator *supply[K9E_NUM_SUPPLIES];
	struct gpio_desc *reset_gpio;
	struct mutex table_lock;
	struct work_struct power_work;
	struct completion power_done;
	int power_ret;
	bool rails_on;
};

static inline struct k9e_panel *to_k9e(struct drm_panel *panel)
{
	return container_of(panel, struct k9e_panel, base);
}

/* Singletons use the regular DCS helper. No two-byte long write in
 * the validated K9E 60 Hz table is a singleton.
 */
static ssize_t k9e_xfer_one(struct k9e_panel *ctx, const struct k9e_cmd *cmd)
{
	size_t tx_len = (cmd->dtype == MIPI_DSI_DCS_SHORT_WRITE) ? 1 : cmd->len;

	return mipi_dsi_dcs_write_buffer(ctx->link, cmd->data, tx_len);
}

static int k9e_send_on(struct k9e_panel *ctx, unsigned int ret_key, unsigned int idx_key)
{
	/* One-based inclusive LAST positions from timing@0. */
	static const u8 ends[] = {
		1, 2, 3, 4, 5, 6, 7, 8, 9, 11, 12, 13, 14, 25, 28, 46,
		47, 56, 64, 66, 67, 68, 70,
	};
	int i, first = 0, ret = 0;

	BUILD_BUG_ON(ARRAY_SIZE(k9e_on_cmds) != 70);
	for (i = 0; i < ARRAY_SIZE(ends); i++) {
		if (ends[i] <= first || ends[i] > ARRAY_SIZE(k9e_on_cmds))
			return -EINVAL;
		first = ends[i];
	}
	if (first != ARRAY_SIZE(k9e_on_cmds))
		return -EINVAL;
	first = 0;
	mutex_lock(&ctx->table_lock);
	for (i = 0; i < ARRAY_SIZE(ends); i++) {
		const struct k9e_cmd *cmd = &k9e_on_cmds[first];
		int n = ends[i] - first;

		ret = n == 1 ? k9e_xfer_one(ctx, cmd) :
			       msm_dsi_k9e_batch(ctx->link, cmd, n);
		if (ret < 0) {
			zj_fix(idx_key, first);
			zj_fix(ret_key, ret);
			pr_err("zj-k9e batch %d..%u failed: %d\n", first + 1, ends[i], ret);
			break;
		}
		if (cmd[n - 1].wait_ms)
			msleep(cmd[n - 1].wait_ms);
		first = ends[i];
	}
	mutex_unlock(&ctx->table_lock);
	return ret < 0 ? ret : 0;
}

static int k9e_xfer_seq(struct k9e_panel *ctx, const struct k9e_cmd *cmds,
			size_t n, const char *tag, unsigned int ret_key,
			unsigned int idx_key)
{
	size_t i;

	for (i = 0; i < n; i++) {
		ssize_t ret = k9e_xfer_one(ctx, &cmds[i]);

		if (ret < 0) {
			zj_fix(idx_key, (long)i);
			zj_fix(ret_key, (long)ret);
			pr_err("zj-usb v373 %s fail idx=%zu/%zu dtype=0x%02x len=%u ret=%zd\n",
			       tag, i, n, cmds[i].dtype, cmds[i].len, ret);
			return (int)ret;
		}
		if (cmds[i].wait_ms)
			msleep(cmds[i].wait_ms);
	}

	return 0;
}

static int k9e_power_on(struct k9e_panel *ctx)
{
	size_t i;
	int ret;
	int enabled = 0;
	const char *stage = "none";

	zj_fix(ZJF_SETV_RET, 0);
	zj_fix(ZJF_SETV_IDX, -1);
	zj_fix(ZJF_EN_RET, 0);
	zj_fix(ZJF_EN_IDX, -1);
	zj_fix(ZJF_SETV_CNT, 0);
	zj_fix(ZJF_EN_CNT, 0);
	zj_fix(ZJF_SUPPLY_RET, -EINPROGRESS);
	zj_fix(ZJF_SUPPLY_OK, 0);

	for (i = 0; i < K9E_NUM_SUPPLIES; i++) {
		struct regulator *r = ctx->supply[i];

		stage = "set_load";
		ret = regulator_set_load(r, k9e_supplies[i].load_ua);
		if (ret) {
			pr_err("zj-k9e power %s set_load ret=%d\n",
			       k9e_supplies[i].name, ret);
			goto fail;
		}

		stage = "set_voltage";
		ret = regulator_set_voltage(r, k9e_supplies[i].uv,
					    k9e_supplies[i].uv);
		if (ret) {
			zj_fix(ZJF_SETV_RET, (long)ret);
			zj_fix(ZJF_SETV_IDX, (long)i);
			pr_err("zj-k9e power %s set_voltage ret=%d\n",
			       k9e_supplies[i].name, ret);
			goto fail;
		}

		stage = "enable";
		ret = regulator_enable(r);
		if (ret) {
			zj_fix(ZJF_EN_RET, (long)ret);
			zj_fix(ZJF_EN_IDX, (long)i);
			pr_err("zj-k9e power %s enable ret=%d\n",
			       k9e_supplies[i].name, ret);
			goto fail;
		}
		enabled++;
		zj_fix(ZJF_SETV_CNT, enabled);
		zj_fix(ZJF_EN_CNT, enabled);

		usleep_range(k9e_supplies[i].post_on_ms * 1000,
			     k9e_supplies[i].post_on_ms * 1000 + 10);
		pr_info("zj-k9e power %s uv=%d ready post=%ums\n",
			k9e_supplies[i].name, k9e_supplies[i].uv,
			k9e_supplies[i].post_on_ms);
	}

	zj_fix(ZJF_SUPPLY_RET, 0);
	zj_fix(ZJF_SUPPLY_OK, 1);
	ctx->rails_on = true;
	return 0;

fail:
	zj_fix(ZJF_SUPPLY_RET, (long)ret);
	zj_fix(ZJF_SUPPLY_OK, 0);
	pr_err("zj-k9e power failed rail=%s stage=%s ret=%d enabled=%d\n",
	       k9e_supplies[i].name, stage, ret, enabled);
	while (enabled > 0) {
		enabled--;
		regulator_disable(ctx->supply[enabled]);
	}
	ctx->rails_on = false;
	return ret;
}

static void k9e_power_off(struct k9e_panel *ctx)
{
	int i;

	for (i = K9E_NUM_SUPPLIES - 1; i >= 0; i--)
		regulator_disable(ctx->supply[i]);
	ctx->rails_on = false;
}

static int k9e_reset(struct k9e_panel *ctx)
{
	size_t i;
	int ret, samples[ARRAY_SIZE(k9e_reset_seq)];

	/*
	 * v170：GPIOD_ASIS 拿到的脚方向未定，gpiod_set_value() 对输入脚可能不驱动。
	 * 这里先把方向定成输出并给高（复位低有效 → 高=不在复位），
	 * 再按原厂 <1 11 0 1 1 11> 序列翻转。
	 */
	zj_fix(ZJF_RESET_DONE, 0);
	ret = gpiod_direction_output(ctx->reset_gpio, 1);
	zj_fix(ZJF_RESET_RET, ret);
	if (ret)
		return ret;

	for (i = 0; i < ARRAY_SIZE(k9e_reset_seq); i++) {
		gpiod_set_value_cansleep(ctx->reset_gpio,
					 k9e_reset_seq[i].level);
		msleep(k9e_reset_seq[i].delay_ms);
		samples[i] = gpiod_get_raw_value_cansleep(ctx->reset_gpio);
	}
	pr_info("zj-k9e reset: active_low=%d raw=%d/%d/%d\n",
		gpiod_is_active_low(ctx->reset_gpio), samples[0], samples[1], samples[2]);

	zj_fix(ZJF_RESET_RET, 0);
	zj_fix(ZJF_RESET_DONE, 1);
	return 0;
}

/*
 * ═══ zijin v274：panel 上电改成 workqueue 异步 ═══
 *
 * 【三轮因果链（实测）】
 *   v271（只跳过 `set_voltage` 失败的 supply）⟹ 卡在 L12 的 set_load/enable
 *   v272（跳过**所有** enable）⟹ 不卡，但 **panel 没上电** ⟹
 *        `arm-smmu 15000000.apps-smmu: Unhandled context fault:
 *         fsr=0x402, iova=0xe1000000, SID=0x900`
 *   v273（跳过 set_load、保留 enable）⟹ **卡在 L13 的 `regulator_enable()`**
 *
 * ⟹ **所有 supply 的 `regulator_enable()` 都会死等（RPMh 通信）**，
 *   但 **panel 必须上电**（否则 DPU 的 fb 访问撞 SMMU Translation Fault）。
 *   同步做必然卡死，跳过必然 SMMU fault ⟹ **唯一出路是异步**。
 *
 * 【本轮】`k9e_power_on()` 丢给 workqueue（死等只占一个 worker，不阻塞
 *   `k9e_prepare()`），`k9e_prepare()` 立即返回，让 `fbdev_setup` 能完成。
 *   shim 轨带 `boot_on`/`always_on`，注册时就已上电，所以复位不依赖
 *   这个 enable 完成。
 */
static struct workqueue_struct *k9e_power_wq;

static void k9e_power_work_fn(struct work_struct *work)
{
	struct k9e_panel *ctx = container_of(work, struct k9e_panel, power_work);
	int ret = k9e_power_on(ctx);

	ctx->power_ret = ret;
	complete(&ctx->power_done);
}

/*
 * prepare() queues the vendor-ordered power sequence without blocking DRM
 * registration. enable() waits for this work with a bounded timeout before
 * resetting the panel or sending any DCS command.
 */
static int k9e_prepare(struct drm_panel *panel)
{
	struct k9e_panel *ctx = to_k9e(panel);
	int ret = 0;

	zj_fix(ZJF_PREP_RET, -EINPROGRESS);

	cancel_work_sync(&ctx->power_work);
	if (ctx->rails_on && ctx->power_ret == 0) {
		zj_fix(ZJF_PREP_RET, 0);
		return 0;
	}

	if (!k9e_power_wq)
		k9e_power_wq = alloc_workqueue("k9e_power", WQ_UNBOUND, 1);
	if (!k9e_power_wq) {
		ret = -ENOMEM;
		zj_fix(ZJF_PREP_RET, ret);
		return ret;
	}

	reinit_completion(&ctx->power_done);
	ctx->power_ret = -EINPROGRESS;
	ctx->rails_on = false;
	if (!queue_work(k9e_power_wq, &ctx->power_work)) {
		ret = -EBUSY;
		ctx->power_ret = ret;
		complete(&ctx->power_done);
	}

	zj_fix(ZJF_PREP_RET, ret);
	return ret;
}

static int k9e_unprepare(struct drm_panel *panel)
{
	struct k9e_panel *ctx = to_k9e(panel);

	cancel_work_sync(&ctx->power_work);
	if (ctx->rails_on) {
		k9e_power_off(ctx);
	}

	return 0;
}

/* Vendor timing@0: DSC 1.1, SCR0, one full-width slice per line.
 * Populate once before attach. DPU and the LP PPS must use the same RC table.
 */
static int k9e_init_dsc(struct drm_dsc_config *dsc)
{
	int ret;

	*dsc = (struct drm_dsc_config) {
		.dsc_version_major = 1, .dsc_version_minor = 1,
		.bits_per_component = 10, .bits_per_pixel = 8 << 4,
		.pic_width = 1080, .pic_height = 2400,
		.slice_width = 1080, .slice_height = 12, .slice_count = 1,
		.block_pred_enable = true, .convert_rgb = true,
		.line_buf_depth = 11,
	};
	drm_dsc_set_const_params(dsc);
	drm_dsc_set_rc_buf_thresh(dsc);
	ret = drm_dsc_setup_rc_params(dsc, DRM_DSC_1_1_PRE_SCR);
	if (ret)
		return ret;

	/* 5.4 sde_dsc_helper: K9E uses the NT 10bpc / 8bpp table. */
	dsc->rc_range_params[0].range_max_qp = 8;
	dsc->initial_scale_value = drm_dsc_initial_scale_value(dsc);
	return drm_dsc_compute_rc_parameters(dsc);
}

static int k9e_disable(struct drm_panel *panel);

/* enable()：host 已上电，这里才下发原厂 on-command、PPS 和亮度。 */
#include <linux/zijin_flight.h>
static int k9e_enable(struct drm_panel *panel)
{
	struct k9e_panel *ctx = to_k9e(panel);
	u8 level[2];
	int ret;
	unsigned long left;

	zj_flight_mark(ZJM_ON_START, 0);
	pr_info("zj-usb v373 panel: k9e_enable enter\n");
	left = wait_for_completion_timeout(&ctx->power_done,
					   msecs_to_jiffies(K9E_POWER_TIMEOUT_MS));
	if (!left) {
		ret = -ETIMEDOUT;
		zj_fix(ZJF_SUPPLY_RET, ret);
		zj_fix(ZJF_SUPPLY_OK, 0);
		zj_fix(ZJF_ENABLE_RET, ret);
		pr_err("zj-usb v373 panel: k9e power timeout\n");
		zj_flight_mark(ZJM_ON_END, ret);
		return ret;
	}
	if (ctx->power_ret) {
		ret = ctx->power_ret;
		zj_fix(ZJF_ENABLE_RET, ret);
		pr_err("zj-usb v373 panel: k9e power failed ret=%d\n", ret);
		zj_flight_mark(ZJM_ON_END, ret);
		return ret;
	}
	pr_info("zj-usb v373 panel: k9e power ready\n");

	zj_fix(ZJF_ONCMD_CNT, (long)ARRAY_SIZE(k9e_on_cmds));

	ret = k9e_reset(ctx);
	if (ret) {
		zj_flight_mark(ZJM_ON_END, ret);
		zj_fix(ZJF_ENABLE_RET, ret);
		return ret;
	}

	if (ctx->link->dsc)
		ret = k9e_send_on(ctx, ZJF_ONCMD_RET, ZJF_ONCMD_IDX);
	else
		ret = k9e_xfer_seq(ctx, k9e_on_cmds, ARRAY_SIZE(k9e_on_cmds),
				   "on", ZJF_ONCMD_RET, ZJF_ONCMD_IDX);
	if (ret)
		goto rollback;
	zj_fix(ZJF_ONCMD_RET, 0);
	zj_fix(ZJF_ONCMD_IDX, -1);

	if (ctx->link->dsc) {
		struct drm_dsc_picture_parameter_set pps;

		drm_dsc_pps_payload_pack(&pps, ctx->link->dsc);
		ret = mipi_dsi_picture_parameter_set(ctx->link, &pps);
		pr_info("zj-dsc k9e PPS bytes=%zu rc=%d\n", sizeof(pps), ret);
		if (ret)
			goto rollback;
	}

	/*
	 * 亮度：原厂用 0x39 载荷 "51 hi lo"（见 on-command 里的 51 00 00），
	 * mipi_dsi_dcs_write() 对 len=2 正好生成 0x39 / 3 字节，格式一致。
	 * qcom,mdss-dsi-bl-max-level = 4095，bl-min = 3。
	 */
	level[0] = 0x0f;
	level[1] = 0xff;
	ret = mipi_dsi_dcs_write(ctx->link, 0x51, level, sizeof(level));
	if (ret < 0) {
		zj_fix(ZJF_BRIGHT_RET, (long)ret);
		goto rollback;
	}
	/* msm host 的 transfer 成功时返回 DMA 字节数，不是 0 */
	ret = 0;
	zj_fix(ZJF_BRIGHT_RET, 0);
	/* Keep enable write-only. On this host a timed-out DCS read retires
	 * the shared TX page until reboot, blocking subsequent brightness I/O.
	 */

	/*
	 * v211：**显式把背光拉到最亮**，不等用户态。
	 *
	 * 理由：6.12 上 adb 不通（USB 枚举失败），Android 用户态即使起来也
	 * 未必会来设置亮度；而 `drm_panel_enable()` 的 `backlight_enable()`
	 * 只按 `props.brightness` 的**现值**点亮，若现值是 0 就仍然全黑。
	 * 这里直接把 brightness 设成 max，再 enable 一次，**不依赖用户态**。
	 *
	 * 判据：key209 = 设置后的 props.brightness，key210 = backlight_update 返回值。
	 */
	if (panel->backlight) {
		extern void zj_fix3(unsigned int key, long val);
		struct backlight_device *bd = panel->backlight;
		int bl_rc;

		bd->props.brightness = bd->props.max_brightness;
		bl_rc = backlight_update_status(bd);
		zj_fix3(209, bd->props.brightness);
		zj_fix3(210, bl_rc);
		pr_info("zj-usb v373 backlight forced on: max=%u cur=%u rc=%d power=%d\n",
			bd->props.max_brightness, bd->props.brightness, bl_rc,
			bd->props.power);
	} else {
		pr_err("zj-usb v373 backlight is NULL, screen will stay dark\n");
	}
	goto out;
rollback:
	/* drm_panel_disable() skips panels whose enable failed. */
	if (ctx->link->dsc) {
		int off_ret = k9e_disable(panel);

		pr_err("zj-dsc k9e enable rc=%d off rc=%d\n", ret, off_ret);
	}
out:
	zj_flight_mark(ZJM_ON_END, ret);
	zj_fix(ZJF_ENABLE_RET, ret);
	return ret;
}

static int k9e_disable(struct drm_panel *panel)
{
	struct k9e_panel *ctx = to_k9e(panel);
	int ret;

	zj_flight_mark(ZJM_OFF_START, 0);
	mutex_lock(&ctx->table_lock);
	ret = k9e_xfer_seq(ctx, k9e_off_cmds, ARRAY_SIZE(k9e_off_cmds),
			   "off", ZJF_DISABLE_RET, ZJF_OFFCMD_IDX);
	mutex_unlock(&ctx->table_lock);
	zj_fix(ZJF_DISABLE_RET, ret);
	zj_flight_mark(ZJM_OFF_END, ret);
	return ret;
}

/*
 * 原厂 timing@0：1080x2400@60，h-fp/h-bp/h-pw 全 32，
 * v-fp 0x537(1335) / v-bp 0x514(1300) / v-pw 0x20(32)。
 * cmd 模式下这些 porches 不会被写进 DSI 时序寄存器，只参与 pclk 推导
 * （dsi_get_pclk_rate()，dsi_host.c:548-561）。
 */
static const struct drm_display_mode k9e_mode = {
	.clock = 1176 * 5067 * 60 / 1000,

	.hdisplay = 1080,
	.hsync_start = 1080 + 32,
	.hsync_end = 1080 + 32 + 32,
	.htotal = 1080 + 32 + 32 + 32,

	.vdisplay = 2400,
	.vsync_start = 2400 + 1335,
	.vsync_end = 2400 + 1335 + 32,
	.vtotal = 2400 + 1335 + 32 + 1300,

	/* qcom,mdss-pan-physical-width/height-dimension = 68 / 152 */
	.width_mm = 68,
	.height_mm = 152,

	.type = DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED,
};

static int k9e_get_modes(struct drm_panel *panel,
			 struct drm_connector *connector)
{
	return drm_connector_helper_get_modes_fixed(connector, &k9e_mode);
}

/*
 * ═══ zijin v212：自建 backlight 设备（**修复屏幕黑的根因**）═══
 *
 * 【根因】6.12 上游**删掉了 `drivers/video/backlight/generic_bl.c`**（Kconfig /
 * Makefile / 源文件三处都没有，已 grep 确认）。而 5.4 运行态实测
 * `CONFIG_BACKLIGHT_GENERIC=y` 且 `/sys/class/backlight/panel0-backlight` 存在
 * （parent = `ae00000.qcom,mdss_mdp`，max_brightness=4095，type=raw）。
 * ⟹ 6.12 上**根本没有 backlight 设备** ⟹ `drm_panel_enable()` 末尾的
 *   `backlight_enable(panel->backlight)` 拿到 NULL 空转 ⟹ **没人开背光** ⟹ 屏幕黑。
 *
 * 【v211 的实测印证】`drm_panel_of_backlight()` 返回 **0**（"成功"）但
 * `panel->backlight` 仍是 **NULL**（key205=0 / key206=0），kmsg 打出
 * `backlight is NULL, screen will stay dark`。
 * 原因：`devm_of_find_backlight()` 里 `of_find_backlight_by_node()` 返回 NULL 时
 * `IS_ERR(NULL)` 为假 ⟹ 当成成功返回 0，但赋的是 NULL
 * ⟹ **DT 的 panel 节点里没有 `backlight` 属性**，5.4 那个是挂在 mdp 下的私有实现。
 *
 * 【方案】不依赖 DT、不依赖被删掉的驱动，**本驱动自己注册 backlight**，
 * `update_status` 直接用 DCS `0x51`（set_display_brightness）写面板亮度。
 * 然后手动把 `panel->backlight` 指向它，`drm_panel_enable()` 就会自动点亮。
 *
 * 【判据】key211 = backlight 设备是否注册成功；key212 = 注册时设的 max；
 *        key213 = update_status 被调用次数；key214 = 最后一次写入的亮度值。
 */
static int k9e_bl_update_status(struct backlight_device *bd)
{
	struct k9e_panel *ctx = bl_get_data(bd);
	u8 level[2];
	int brightness = bd->props.brightness;
	int ret;

	if (!ctx || !ctx->link)
		return -ENODEV;

	if (bd->props.power != FB_BLANK_UNBLANK)
		brightness = 0;
	if (bd->props.state & (BL_CORE_SUSPENDED | BL_CORE_FBBLANK))
		brightness = 0;

	level[0] = (u8)((brightness >> 8) & 0xff);
	level[1] = (u8)(brightness & 0xff);

	mutex_lock(&ctx->table_lock);
	ret = mipi_dsi_dcs_write(ctx->link, 0x51, level, sizeof(level));
	mutex_unlock(&ctx->table_lock);
	{
		extern void zj_fix3(unsigned int key, long val);
		extern unsigned long zj_bl_update_cnt;
		extern unsigned long zj_bl_last_level;

		zj_bl_update_cnt++;
		zj_bl_last_level = (unsigned long)brightness;
		zj_fix3(213, zj_bl_update_cnt);
		zj_fix3(214, zj_bl_last_level);
	}
	pr_info("zj-usb v373 bl update: brightness=%d dcs=0x%02x%02x ret=%d\n",
		brightness, level[0], level[1], ret);

	/* msm host 成功时返回 DMA 字节数，不是 0 */
	return (ret < 0) ? ret : 0;
}

static int k9e_bl_get_brightness(struct backlight_device *bd)
{
	return bd->props.brightness;
}

static const struct backlight_ops k9e_bl_ops = {
	.options = BL_CORE_SUSPENDRESUME,
	.update_status = k9e_bl_update_status,
	.get_brightness = k9e_bl_get_brightness,
};

static const struct drm_panel_funcs k9e_funcs = {
	.unprepare = k9e_unprepare,
	.prepare = k9e_prepare,
	.disable = k9e_disable,
	.enable = k9e_enable,
	.get_modes = k9e_get_modes,
};

static const struct of_device_id k9e_of_match[] = {
	{ .compatible = "xiaomi,k9e-42-02-0a" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, k9e_of_match);

static int k9e_probe(struct mipi_dsi_device *dsi)
{
	struct k9e_panel *ctx;
	const char *model;
	size_t i;
	int ret;

	zj_probe_stamp("panel.begin", 0);
	zj_fix(ZJF_PANEL_PROBE, 1);

	ctx = devm_kzalloc(&dsi->dev, sizeof(*ctx), GFP_KERNEL);
	if (!ctx) {
		ret = -ENOMEM;
		zj_fix(ZJF_PANEL_RET, ret);
		return ret;
	}
	mutex_init(&ctx->table_lock);
	INIT_WORK(&ctx->power_work, k9e_power_work_fn);
	init_completion(&ctx->power_done);
	ctx->power_ret = -EINPROGRESS;

	/*
	 * cmd-mode：不带 MIPI_DSI_MODE_VIDEO，否则 msm_dsi_is_cmd_mode() 判成 video。
	 * NO_EOT_PACKET 对应原厂 qcom,mdss-dsi-tx-eot-append 属性不存在。
	 */
	/* zijin v373：5.4 真机 DT 的 k9e 节点**有** qcom,mdss-dsi-tx-eot-append
	 * （fdt54.dts:18879；19160 那条属于 l9，原注释看错了节点）。
	 * 去掉 NO_EOT_PACKET，让 dsi_ctrl_enable() 写 EOT_PACKET_CTRL.TX_EOT_APPEND。 */
	dsi->mode_flags = MIPI_DSI_MODE_LPM;
	dsi->format = MIPI_DSI_FMT_RGB888;
	dsi->lanes = 4;

	ctx->link = dsi;
	mipi_dsi_set_drvdata(dsi, ctx);

	zj_probe_stamp("panel.rails.begin", 0);
	for (i = 0; i < K9E_NUM_SUPPLIES; i++) {
		struct regulator *r;

		r = devm_regulator_get(&dsi->dev, k9e_supplies[i].name);
		zj_probe_stamp(k9e_supplies[i].name, PTR_ERR_OR_ZERO(r));
		if (IS_ERR(r)) {
			ret = PTR_ERR(r);
			zj_fix(ZJF_SUPPLY_RET, ret);
			pr_err("zj-usb v373 get %s ret=%d\n",
			       k9e_supplies[i].name, ret);
			zj_fix(ZJF_PANEL_RET, ret);
			return ret;
		}
		ctx->supply[i] = r;
	}

	/*
	 * v170：不能用 GPIOD_OUT_LOW —— devm_gpiod_get() 的初值**立刻生效**，
	 * 而面板复位是低有效 ⟹ probe 一成功就把面板按进复位态，连 bootloader
	 * 画在屏上的 logo 一起灭掉（v169 实测：比 v168 更黑）。
	 * 改 GPIOD_ASIS：probe 期完全不碰这条脚，方向与电平留给 prepare() 决定。
	 */
	zj_probe_stamp("panel.gpio.begin", 0);
	ctx->reset_gpio = devm_gpiod_get(&dsi->dev, "reset", GPIOD_ASIS);
	zj_probe_stamp("panel.gpio.end", PTR_ERR_OR_ZERO(ctx->reset_gpio));
	if (IS_ERR(ctx->reset_gpio)) {
		ret = PTR_ERR(ctx->reset_gpio);
		zj_fix(ZJF_RESET_RET, ret);
		pr_err("zj-usb v373 get reset-gpios ret=%d\n", ret);
		zj_fix(ZJF_PANEL_RET, ret);
		return ret;
	}

	drm_panel_init(&ctx->base, &dsi->dev, &k9e_funcs, DRM_MODE_CONNECTOR_DSI);
	zj_probe_stamp("panel.init", 0);

	/*
	 * ═══ zijin v211/v212：关联 backlight（**屏幕黑的根因**）═══
	 *
	 * v211 先试 `drm_panel_of_backlight()`，实测 **返回 0 但 backlight 仍是 NULL**
	 * （key205=0 / key206=0）⟹ DT 的 panel 节点里没有 `backlight` 属性。
	 * 而 6.12 上游**删掉了 `generic_bl.c`**（5.4 运行态 `CONFIG_BACKLIGHT_GENERIC=y`
	 * 且 `/sys/class/backlight/panel0-backlight` 存在）⟹ 6.12 上没有 backlight 设备。
	 *
	 * 所以 v212：**本驱动自己注册 backlight**，用 DCS 0x51 控亮度，
	 * 然后手动把 `ctx->base.backlight` 指向它。
	 */
	{
		extern void zj_fix3(unsigned int key, long val);
		extern unsigned long zj_bl_update_cnt;
		extern unsigned long zj_bl_last_level;
		struct backlight_properties props;
		struct backlight_device *bd;
		int bl_ret = drm_panel_of_backlight(&ctx->base);

		zj_probe_stamp("panel.bl.lookup", bl_ret);
		zj_fix3(205, bl_ret);
		zj_fix3(206, ctx->base.backlight ? 1 : 0);

		if (!ctx->base.backlight) {
			memset(&props, 0, sizeof(props));
			props.type = BACKLIGHT_RAW;
			props.max_brightness = 4095;	/* qcom,mdss-dsi-bl-max-level */
			props.brightness = 4095;	/* **默认就最亮**，不等用户态 */
			props.power = FB_BLANK_UNBLANK;

			zj_probe_stamp("panel.bl.begin", 0);
			bd = devm_backlight_device_register(&dsi->dev,
					"panel0-backlight", &dsi->dev, ctx,
					&k9e_bl_ops, &props);
			zj_probe_stamp("panel.bl.end", PTR_ERR_OR_ZERO(bd));
			if (IS_ERR(bd)) {
				pr_err("zj-usb v373 backlight register failed: %ld\n",
					PTR_ERR(bd));
				zj_fix3(211, (long)PTR_ERR(bd));
			} else {
				ctx->base.backlight = bd;
				zj_fix3(211, 0);
				zj_fix3(212, props.max_brightness);
				pr_info("zj-usb v373 backlight registered: %s max=%u cur=%u\n",
					dev_name(&bd->dev), props.max_brightness,
					props.brightness);
			}
		} else {
			zj_fix3(211, 1);	/* 走的是 DT 的 backlight */
			zj_fix3(212, ctx->base.backlight->props.max_brightness);
		}
		zj_fix3(207, ctx->base.backlight ?
				ctx->base.backlight->props.max_brightness : 0);
		zj_fix3(208, ctx->base.backlight ?
				ctx->base.backlight->props.brightness : 0);
	}

	if (of_machine_is_compatible("qcom,yupik-idp") &&
	    !of_property_read_string(of_root, "model", &model) &&
	    !strncmp(model, "zijin ", 6) &&
	    of_device_is_compatible(dsi->dev.of_node, "xiaomi,k9e-42-02-0a")) {
		ret = k9e_init_dsc(&ctx->dsc);
		if (ret)
			return dev_err_probe(&dsi->dev, ret, "K9E DSC setup failed\n");
		dsi->dsc = &ctx->dsc;
	}

	drm_panel_add(&ctx->base);
	zj_probe_stamp("panel.attach.begin", 0);
	ret = mipi_dsi_attach(dsi);
	zj_probe_stamp("panel.attach.end", ret);
	zj_fix(ZJF_PANEL_RET, ret);

	if (ret) {
		drm_panel_remove(&ctx->base);
		dsi->dsc = NULL;
		return ret;
	}

	pr_info("zj-usb v373 panel-probe k9e attached lanes=%u fmt=%u cmds_on=%zu\n",
		dsi->lanes, dsi->format, ARRAY_SIZE(k9e_on_cmds));
	return 0;
}

static void k9e_remove(struct mipi_dsi_device *dsi)
{
	struct k9e_panel *ctx = mipi_dsi_get_drvdata(dsi);

	cancel_work_sync(&ctx->power_work);
	if (ctx->rails_on)
		k9e_power_off(ctx);
	mipi_dsi_detach(dsi);
	dsi->dsc = NULL;
	drm_panel_remove(&ctx->base);
}

static struct mipi_dsi_driver k9e_driver = {
	.driver = {
		.name = "panel-xiaomi-k9e",
		.of_match_table = k9e_of_match,
	},
	.probe = k9e_probe,
	.remove = k9e_remove,
};
module_mipi_dsi_driver(k9e_driver);

MODULE_DESCRIPTION("Xiaomi k9e 1080x2400 command-mode MIPI-DSI panel (zijin v169)");
MODULE_LICENSE("GPL");
