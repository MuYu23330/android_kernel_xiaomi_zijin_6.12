// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2020, The Linux Foundation. All rights reserved.
 */

#include <linux/clk.h>
#include <linux/delay.h>

/* zijin PG234CI v90：HS PHY probe/init 结果（供 dwc3 core 决定是否应用 PHY 上拉，
 * 作为一个"用户可见"的判据位：host 看得见设备=PHY 成功，看不见=PHY 失败） */
int zj_hsphy_probe_ok;
int zj_hsphy_init_ok;

#include <linux/err.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/phy/phy.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/zijin_udc.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <linux/reset.h>
#include <linux/slab.h>

#define USB2_PHY_USB_PHY_UTMI_CTRL0		(0x3c)
#define SLEEPM					BIT(0)
#define OPMODE_MASK				GENMASK(4, 3)
#define OPMODE_NORMAL				(0x00)
#define OPMODE_NONDRIVING			BIT(3)
#define TERMSEL					BIT(5)

#define USB2_PHY_USB_PHY_UTMI_CTRL1		(0x40)
#define XCVRSEL					BIT(0)

#define USB2_PHY_USB_PHY_UTMI_CTRL5		(0x50)
#define POR					BIT(1)

#define USB2_PHY_USB_PHY_HS_PHY_CTRL_COMMON0	(0x54)
#define SIDDQ					BIT(2)
#define RETENABLEN				BIT(3)
#define FSEL_MASK				GENMASK(6, 4)
#define FSEL_DEFAULT				(0x3 << 4)

#define USB2_PHY_USB_PHY_HS_PHY_CTRL_COMMON1	(0x58)
#define VBUSVLDEXTSEL0				BIT(4)
#define PLLBTUNE				BIT(5)

#define USB2_PHY_USB_PHY_HS_PHY_CTRL_COMMON2	(0x5c)
#define VREGBYPASS				BIT(0)

#define USB2_PHY_USB_PHY_HS_PHY_CTRL1		(0x60)
#define VBUSVLDEXT0				BIT(0)

#define USB2_PHY_USB_PHY_HS_PHY_CTRL2		(0x64)
#define USB2_AUTO_RESUME			BIT(0)
#define USB2_SUSPEND_N				BIT(2)
#define USB2_SUSPEND_N_SEL			BIT(3)

#define USB2_PHY_USB_PHY_HS_PHY_OVERRIDE_X0		(0x6c)
#define USB2_PHY_USB_PHY_HS_PHY_OVERRIDE_X1		(0x70)
#define USB2_PHY_USB_PHY_HS_PHY_OVERRIDE_X2		(0x74)
#define USB2_PHY_USB_PHY_HS_PHY_OVERRIDE_X3		(0x78)
#define PARAM_OVRD_MASK				0xFF

#define USB2_PHY_USB_PHY_CFG0			(0x94)
#define UTMI_PHY_DATAPATH_CTRL_OVERRIDE_EN	BIT(0)
#define UTMI_PHY_CMN_CTRL_OVERRIDE_EN		BIT(1)

#define USB2_PHY_USB_PHY_REFCLK_CTRL		(0xa0)
#define REFCLK_SEL_MASK				GENMASK(1, 0)
#define REFCLK_SEL_DEFAULT			(0x2 << 0)

#define HS_DISCONNECT_MASK			GENMASK(2, 0)
#define SQUELCH_DETECTOR_MASK			GENMASK(7, 5)

#define HS_AMPLITUDE_MASK			GENMASK(3, 0)
#define PREEMPHASIS_DURATION_MASK		BIT(5)
#define PREEMPHASIS_AMPLITUDE_MASK		GENMASK(7, 6)

#define HS_RISE_FALL_MASK			GENMASK(1, 0)
#define HS_CROSSOVER_VOLTAGE_MASK		GENMASK(3, 2)
#define HS_OUTPUT_IMPEDANCE_MASK		GENMASK(5, 4)

#define LS_FS_OUTPUT_IMPEDANCE_MASK		GENMASK(3, 0)

/* zijin PG234CF v87：DT（全部 17 个 DTB 变体实测）只声明 vdd/vdda18/vdda33，
 * 没有 vdda-pll；上游 6.12 列表是 3 路且不含 vdd，v54 加 vdd 后变 4 路导致
 * devm_regulator_bulk_get(-ENODEV)、PHY probe 失败。这里按 DT 实际 3 路修正。 */
static const char * const qcom_snps_hsphy_vreg_names[] = {
	"vdd", "vdda33", "vdda18",
};

#define SNPS_HS_NUM_VREGS		ARRAY_SIZE(qcom_snps_hsphy_vreg_names)

struct override_param {
	s32	value;
	u8	reg_val;
};

struct override_param_map {
	const char *prop_name;
	const struct override_param *param_table;
	u8 table_size;
	u8 reg_offset;
	u8 param_mask;
};

struct phy_override_seq {
	bool	need_update;
	u8	offset;
	u8	value;
	u8	mask;
};

#define NUM_HSPHY_TUNING_PARAMS	(9)

/**
 * struct qcom_snps_hsphy - snps hs phy attributes
 *
 * @dev: device structure
 *
 * @phy: generic phy
 * @base: iomapped memory space for snps hs phy
 *
 * @num_clks: number of clocks
 * @clks: array of clocks
 * @phy_reset: phy reset control
 * @vregs: regulator supplies bulk data
 * @phy_initialized: if PHY has been initialized correctly
 * @mode: contains the current mode the PHY is in
 * @update_seq_cfg: tuning parameters for phy init
 */
struct qcom_snps_hsphy {
	struct device *dev;

	struct phy *phy;
	void __iomem *base;

	int num_clks;
	struct clk_bulk_data *clks;
	struct reset_control *phy_reset;
	struct regulator_bulk_data vregs[SNPS_HS_NUM_VREGS];

	bool phy_initialized;
	enum phy_mode mode;
	struct phy_override_seq update_seq_cfg[NUM_HSPHY_TUNING_PARAMS];
	u32 param_override_seq[16];
	int param_override_seq_cnt;
	int vdd_levels[3]; /* none, low, high —— BSP qcom,vdd-voltage-level */
};

static int qcom_snps_hsphy_clk_init(struct qcom_snps_hsphy *hsphy)
{
	struct device *dev = hsphy->dev;

	hsphy->num_clks = 2;
	hsphy->clks = devm_kcalloc(dev, hsphy->num_clks, sizeof(*hsphy->clks), GFP_KERNEL);
	if (!hsphy->clks)
		return -ENOMEM;

	/*
	 * TODO: Currently no device tree instantiation of the PHY is using the clock.
	 * This needs to be fixed in order for this code to be able to use devm_clk_bulk_get().
	 */
	hsphy->clks[0].id = "cfg_ahb";
	hsphy->clks[0].clk = devm_clk_get_optional(dev, "cfg_ahb");
	if (IS_ERR(hsphy->clks[0].clk))
		return dev_err_probe(dev, PTR_ERR(hsphy->clks[0].clk),
				     "failed to get cfg_ahb clk\n");

	hsphy->clks[1].id = "ref";
	hsphy->clks[1].clk = devm_clk_get(dev, "ref");
	if (IS_ERR(hsphy->clks[1].clk))
		hsphy->clks[1].clk = devm_clk_get(dev, "ref_clk_src"); /* zijin bring-up: 下游 DT 时钟名 */
	if (IS_ERR(hsphy->clks[1].clk))
		return dev_err_probe(dev, PTR_ERR(hsphy->clks[1].clk),
				     "failed to get ref clk\n");

	return 0;
}

static inline void qcom_snps_hsphy_write_mask(void __iomem *base, u32 offset,
						u32 mask, u32 val)
{
	u32 reg;

	reg = readl_relaxed(base + offset);
	reg &= ~mask;
	reg |= val & mask;
	writel_relaxed(reg, base + offset);

	/* Ensure above write is completed */
	readl_relaxed(base + offset);
}

static int qcom_snps_hsphy_suspend(struct qcom_snps_hsphy *hsphy)
{
	dev_dbg(&hsphy->phy->dev, "Suspend QCOM SNPS PHY\n");

	if (hsphy->mode == PHY_MODE_USB_HOST) {
		/* Enable auto-resume to meet remote wakeup timing */
		qcom_snps_hsphy_write_mask(hsphy->base,
					   USB2_PHY_USB_PHY_HS_PHY_CTRL2,
					   USB2_AUTO_RESUME,
					   USB2_AUTO_RESUME);
		usleep_range(500, 1000);
		qcom_snps_hsphy_write_mask(hsphy->base,
					   USB2_PHY_USB_PHY_HS_PHY_CTRL2,
					   0, USB2_AUTO_RESUME);
	}

	return 0;
}

static int qcom_snps_hsphy_resume(struct qcom_snps_hsphy *hsphy)
{
	dev_dbg(&hsphy->phy->dev, "Resume QCOM SNPS PHY, mode\n");

	return 0;
}

static int __maybe_unused qcom_snps_hsphy_runtime_suspend(struct device *dev)
{
	struct qcom_snps_hsphy *hsphy = dev_get_drvdata(dev);

	if (!hsphy->phy_initialized)
		return 0;

	return qcom_snps_hsphy_suspend(hsphy);
}

static int __maybe_unused qcom_snps_hsphy_runtime_resume(struct device *dev)
{
	struct qcom_snps_hsphy *hsphy = dev_get_drvdata(dev);

	if (!hsphy->phy_initialized)
		return 0;

	return qcom_snps_hsphy_resume(hsphy);
}

static int qcom_snps_hsphy_set_mode(struct phy *phy, enum phy_mode mode,
				    int submode)
{
	struct qcom_snps_hsphy *hsphy = phy_get_drvdata(phy);

	hsphy->mode = mode;
	return 0;
}

static const struct override_param hs_disconnect_sc7280[] = {
	{ -272, 0 },
	{ 0, 1 },
	{ 317, 2 },
	{ 630, 3 },
	{ 973, 4 },
	{ 1332, 5 },
	{ 1743, 6 },
	{ 2156, 7 },
};

static const struct override_param squelch_det_threshold_sc7280[] = {
	{ -2090, 7 },
	{ -1560, 6 },
	{ -1030, 5 },
	{ -530, 4 },
	{ 0, 3 },
	{ 530, 2 },
	{ 1060, 1 },
	{ 1590, 0 },
};

static const struct override_param hs_amplitude_sc7280[] = {
	{ -660, 0 },
	{ -440, 1 },
	{ -220, 2 },
	{ 0, 3 },
	{ 230, 4 },
	{ 440, 5 },
	{ 650, 6 },
	{ 890, 7 },
	{ 1110, 8 },
	{ 1330, 9 },
	{ 1560, 10 },
	{ 1780, 11 },
	{ 2000, 12 },
	{ 2220, 13 },
	{ 2430, 14 },
	{ 2670, 15 },
};

static const struct override_param preemphasis_duration_sc7280[] = {
	{ 10000, 1 },
	{ 20000, 0 },
};

static const struct override_param preemphasis_amplitude_sc7280[] = {
	{ 10000, 1 },
	{ 20000, 2 },
	{ 30000, 3 },
	{ 40000, 0 },
};

static const struct override_param hs_rise_fall_time_sc7280[] = {
	{ -4100, 3 },
	{ 0, 2 },
	{ 2810, 1 },
	{ 5430, 0 },
};

static const struct override_param hs_crossover_voltage_sc7280[] = {
	{ -31000, 1 },
	{ 0, 3 },
	{ 28000, 2 },
};

static const struct override_param hs_output_impedance_sc7280[] = {
	{ -2300000, 3 },
	{ 0, 2 },
	{ 2600000, 1 },
	{ 6100000, 0 },
};

static const struct override_param ls_fs_output_impedance_sc7280[] = {
	{ -1053, 15 },
	{ -557, 7 },
	{ 0, 3 },
	{ 612, 1 },
	{ 1310, 0 },
};

static const struct override_param_map sc7280_snps_7nm_phy[] = {
	{
		"qcom,hs-disconnect-bp",
		hs_disconnect_sc7280,
		ARRAY_SIZE(hs_disconnect_sc7280),
		USB2_PHY_USB_PHY_HS_PHY_OVERRIDE_X0,
		HS_DISCONNECT_MASK
	},
	{
		"qcom,squelch-detector-bp",
		squelch_det_threshold_sc7280,
		ARRAY_SIZE(squelch_det_threshold_sc7280),
		USB2_PHY_USB_PHY_HS_PHY_OVERRIDE_X0,
		SQUELCH_DETECTOR_MASK
	},
	{
		"qcom,hs-amplitude-bp",
		hs_amplitude_sc7280,
		ARRAY_SIZE(hs_amplitude_sc7280),
		USB2_PHY_USB_PHY_HS_PHY_OVERRIDE_X1,
		HS_AMPLITUDE_MASK
	},
	{
		"qcom,pre-emphasis-duration-bp",
		preemphasis_duration_sc7280,
		ARRAY_SIZE(preemphasis_duration_sc7280),
		USB2_PHY_USB_PHY_HS_PHY_OVERRIDE_X1,
		PREEMPHASIS_DURATION_MASK,
	},
	{
		"qcom,pre-emphasis-amplitude-bp",
		preemphasis_amplitude_sc7280,
		ARRAY_SIZE(preemphasis_amplitude_sc7280),
		USB2_PHY_USB_PHY_HS_PHY_OVERRIDE_X1,
		PREEMPHASIS_AMPLITUDE_MASK,
	},
	{
		"qcom,hs-rise-fall-time-bp",
		hs_rise_fall_time_sc7280,
		ARRAY_SIZE(hs_rise_fall_time_sc7280),
		USB2_PHY_USB_PHY_HS_PHY_OVERRIDE_X2,
		HS_RISE_FALL_MASK
	},
	{
		"qcom,hs-crossover-voltage-microvolt",
		hs_crossover_voltage_sc7280,
		ARRAY_SIZE(hs_crossover_voltage_sc7280),
		USB2_PHY_USB_PHY_HS_PHY_OVERRIDE_X2,
		HS_CROSSOVER_VOLTAGE_MASK
	},
	{
		"qcom,hs-output-impedance-micro-ohms",
		hs_output_impedance_sc7280,
		ARRAY_SIZE(hs_output_impedance_sc7280),
		USB2_PHY_USB_PHY_HS_PHY_OVERRIDE_X2,
		HS_OUTPUT_IMPEDANCE_MASK,
	},
	{
		"qcom,ls-fs-output-impedance-bp",
		ls_fs_output_impedance_sc7280,
		ARRAY_SIZE(ls_fs_output_impedance_sc7280),
		USB2_PHY_USB_PHY_HS_PHY_OVERRIDE_X3,
		LS_FS_OUTPUT_IMPEDANCE_MASK,
	},
	{},
};

static int qcom_snps_hsphy_init(struct phy *phy)
{
	struct qcom_snps_hsphy *hsphy = phy_get_drvdata(phy);
	int ret, i;

	dev_vdbg(&phy->dev, "%s(): Initializing SNPS HS phy\n", __func__);

	/* zijin bring-up: PG234AY v54 — 照 BSP msm_hsphy_enable_power 设置供电轨。
	 * 背景：femto-v2 vreg 表原本缺 "vdd"，HS PHY 核心电压轨从未被请求/设置
	 * （BSP：vdd set_load(30mA)+set_voltage(vdd_levels[1..2]=0.88V)；
	 *  vdda18 set_load(19mA)+1704000-1800000uV；vdda33 set_load(16mA)+3050000-3300000uV）。
	 * 错误不阻断（取证优先），全部打面包屑。 */
	{
		struct regulator *r_vdd = hsphy->vregs[0].consumer;
		struct regulator *r_33 = hsphy->vregs[1].consumer;
		struct regulator *r_18 = hsphy->vregs[2].consumer;
		int lo = hsphy->vdd_levels[1] ? hsphy->vdd_levels[1] : 880000;
		int hi = hsphy->vdd_levels[2] ? hsphy->vdd_levels[2] : 880000;
		int e1, e2, e3;

		e1 = regulator_set_load(r_vdd, 30000);
		e2 = regulator_set_voltage(r_vdd, lo, hi);
		regulator_set_load(r_18, 19000);
		regulator_set_voltage(r_18, 1704000, 1800000);
		regulator_set_load(r_33, 16000);
		e3 = regulator_set_voltage(r_33, 3050000, 3300000);
		dev_info(&phy->dev,
			 "zj-usb v54 rails set vdd(load=%d,vol=%d) v33=%d want %d..%d\n",
			 e1, e2, e3, lo, hi);
	}

	ret = regulator_bulk_enable(ARRAY_SIZE(hsphy->vregs), hsphy->vregs);
	if (ret)
		return ret;

	dev_info(&phy->dev,
		 "zj-usb v54 rails vdd=%d v18=%d v33=%d\n",
		 regulator_get_voltage(hsphy->vregs[0].consumer),
		 regulator_get_voltage(hsphy->vregs[2].consumer),
		 regulator_get_voltage(hsphy->vregs[1].consumer));

	ret = clk_bulk_prepare_enable(hsphy->num_clks, hsphy->clks);
	if (ret) {
		dev_err(&phy->dev, "failed to enable clocks, %d\n", ret);
		goto poweroff_phy;
	}

	ret = reset_control_assert(hsphy->phy_reset);
	if (ret) {
		dev_err(&phy->dev, "failed to assert phy_reset, %d\n", ret);
		goto disable_clks;
	}

	usleep_range(100, 150);

	ret = reset_control_deassert(hsphy->phy_reset);
	if (ret) {
		dev_err(&phy->dev, "failed to de-assert phy_reset, %d\n", ret);
		goto disable_clks;
	}

	qcom_snps_hsphy_write_mask(hsphy->base, USB2_PHY_USB_PHY_CFG0,
					UTMI_PHY_CMN_CTRL_OVERRIDE_EN,
					UTMI_PHY_CMN_CTRL_OVERRIDE_EN);
	qcom_snps_hsphy_write_mask(hsphy->base, USB2_PHY_USB_PHY_UTMI_CTRL5,
							POR, POR);
	qcom_snps_hsphy_write_mask(hsphy->base,
					USB2_PHY_USB_PHY_HS_PHY_CTRL_COMMON0,
					FSEL_MASK, 0);
	qcom_snps_hsphy_write_mask(hsphy->base,
					USB2_PHY_USB_PHY_HS_PHY_CTRL_COMMON1,
					PLLBTUNE, PLLBTUNE);
	qcom_snps_hsphy_write_mask(hsphy->base, USB2_PHY_USB_PHY_REFCLK_CTRL,
					REFCLK_SEL_DEFAULT, REFCLK_SEL_MASK);
	qcom_snps_hsphy_write_mask(hsphy->base,
					USB2_PHY_USB_PHY_HS_PHY_CTRL_COMMON1,
					VBUSVLDEXTSEL0, VBUSVLDEXTSEL0);
	qcom_snps_hsphy_write_mask(hsphy->base, USB2_PHY_USB_PHY_HS_PHY_CTRL1,
					VBUSVLDEXT0, VBUSVLDEXT0);

	/* zijin bring-up: PG234AW v52 — 应用 qcom,param-override-seq（BSP hsusb_phy_write_seq 语义：seq[i]=值, seq[i+1]=偏移），带写后读回落盘验证 */
	for (i = 0; i + 1 < hsphy->param_override_seq_cnt; i += 2) {
		writel_relaxed(hsphy->param_override_seq[i],
			       hsphy->base + hsphy->param_override_seq[i + 1]);
		dev_info(&phy->dev,
			 "zj-usb v52 param-ovrd w=0x%02x@0x%02x rb=0x%02x\n",
			 hsphy->param_override_seq[i],
			 hsphy->param_override_seq[i + 1],
			 readl_relaxed(hsphy->base + hsphy->param_override_seq[i + 1]) & 0xff);
	}

	for (i = 0; i < ARRAY_SIZE(hsphy->update_seq_cfg); i++) {
		if (hsphy->update_seq_cfg[i].need_update)
			qcom_snps_hsphy_write_mask(hsphy->base,
					hsphy->update_seq_cfg[i].offset,
					hsphy->update_seq_cfg[i].mask,
					hsphy->update_seq_cfg[i].value);
	}

	qcom_snps_hsphy_write_mask(hsphy->base,
					USB2_PHY_USB_PHY_HS_PHY_CTRL_COMMON2,
					VREGBYPASS, VREGBYPASS);

	qcom_snps_hsphy_write_mask(hsphy->base, USB2_PHY_USB_PHY_HS_PHY_CTRL2,
					USB2_SUSPEND_N_SEL | USB2_SUSPEND_N,
					USB2_SUSPEND_N_SEL | USB2_SUSPEND_N);

	qcom_snps_hsphy_write_mask(hsphy->base, USB2_PHY_USB_PHY_UTMI_CTRL0,
					SLEEPM, SLEEPM);

	qcom_snps_hsphy_write_mask(hsphy->base, USB2_PHY_USB_PHY_HS_PHY_CTRL_COMMON0,
				   SIDDQ, 0);

	qcom_snps_hsphy_write_mask(hsphy->base, USB2_PHY_USB_PHY_UTMI_CTRL5,
					POR, 0);

	qcom_snps_hsphy_write_mask(hsphy->base, USB2_PHY_USB_PHY_HS_PHY_CTRL2,
					USB2_SUSPEND_N_SEL, 0);

	/* Keep the v423 UTMI settings while handing suspend control to the core. */
	qcom_snps_hsphy_write_mask(hsphy->base, USB2_PHY_USB_PHY_UTMI_CTRL0,
					OPMODE_MASK | TERMSEL | SLEEPM,
					OPMODE_NORMAL | TERMSEL | SLEEPM);
	/*
	 * ═══ zijin v218：删掉 v80 的 XCVRSEL 与 DATAPATH override 两次写 ═══
	 *
	 * 【对照 5.4 的 drivers/usb/phy/phy-msm-snps-hs.c:566-620】
	 *   5.4 只在"DP 脉冲做充电检测"那 200ms 里临时开 CMN+DATAPATH override 并置 XCVRSEL，
	 *   脉冲发完就把 override 和 XCVRSEL **全部清掉**；正常枚举时 PHY 处于**普通模式**。
	 *   6.12 的 v80 却把 XCVRSEL(=FS) + DATAPATH override **常开**。
	 *
	 * 【为什么这会坏事】
	 *   1) v73 在 dwc3 侧把 DCFG.SPEED 定成 HIGHSPEED，而 v80 在 PHY 侧把 XCVRSEL 定成 FS
	 *      ⟹ 控制器按 60MHz UTMI 走、PHY 按 48MHz FS 走，**两边对不上**。
	 *      v73 自己的注释就写着"FS 需要 UTMI 48MHz 而本机 HS PHY 走 60MHz"。
	 *   2) DATAPATH override 常开 ⟹ 核无法自己切档（v98 注释原话），永远停在被强制的档位。
	 *   3) 5.4 驱动里 `XCVRSEL = BIT(0)` 且注释"set xcvrsel to fs"是**置位**，
	 *      而 dwc3 侧 zj_hsphy_apply() 的注释写"XCVRSEL 改成 FS(0)"是**清位**
	 *      ⟹ 两处 zj 代码一个置位一个清位，本来就在互相打架。
	 *
	 * v424: keep SUSPEND_N high but leave SUSPEND_N_SEL cleared after POR.
	 */
	qcom_snps_hsphy_write_mask(hsphy->base, USB2_PHY_USB_PHY_HS_PHY_CTRL2,
					USB2_SUSPEND_N_SEL | USB2_SUSPEND_N,
					USB2_SUSPEND_N);
	{
		extern void zj_slot_kv(unsigned long i, unsigned long v);

		zj_slot_kv(428, (unsigned long)readl_relaxed(hsphy->base + USB2_PHY_USB_PHY_HS_PHY_CTRL2));
		zj_slot_kv(429, (unsigned long)readl_relaxed(hsphy->base + USB2_PHY_USB_PHY_UTMI_CTRL0));
	}
	dev_info(&phy->dev, "zj-usb v373 phy-awake cfg0=0x%x c0=0x%x c1=0x%x ctrl2=0x%x\n",
		 readl_relaxed(hsphy->base + USB2_PHY_USB_PHY_CFG0),
		 readl_relaxed(hsphy->base + USB2_PHY_USB_PHY_UTMI_CTRL0),
		 readl_relaxed(hsphy->base + USB2_PHY_USB_PHY_UTMI_CTRL1),
		 readl_relaxed(hsphy->base + USB2_PHY_USB_PHY_HS_PHY_CTRL2));

	qcom_snps_hsphy_write_mask(hsphy->base, USB2_PHY_USB_PHY_CFG0,
					UTMI_PHY_CMN_CTRL_OVERRIDE_EN, 0);

hsphy->phy_initialized = true;
	zj_hsphy_init_ok = 1;
	/*
	 * ═══ zijin v220：PHY init 取证落槽（v219 复盘发现这些日志全被 0xE000 kwlog
	 * 卷走了 —— kwlog 只留最新 4KB，而 PHY init 在 probe 期，0x12B00 KLOG 又早就写满
	 * ⟹ v217/v219 两轮**完全看不到 PHY init 的任何读回值**）═══
	 * slot437 = init_ok  slot438/439/440 = vdd/vdda33/vdda18 实际电压
	 * slot441 = param_override_seq 条数  slot442 = init 后 0x64  slot443 = init 后 0x94
	 * slot446 = num_clks  slot447 = clks[0] 速率
	 */
	{
		extern void zj_slot_kv(unsigned long i, unsigned long v);
		unsigned long zj_en = 0, zj_sv = 0;
		int zj_i2;

		for (zj_i2 = 0; zj_i2 < 3; zj_i2++) {
			if (hsphy->vregs[zj_i2].consumer &&
			    regulator_is_enabled(hsphy->vregs[zj_i2].consumer))
				zj_en |= (1UL << zj_i2);
			if (hsphy->vregs[zj_i2].consumer &&
			    regulator_get_voltage(hsphy->vregs[zj_i2].consumer))
				zj_sv |= (1UL << zj_i2);
		}
		/*
		 * v222 实测：vdd=879mV（正常），但 **vdda33 / vdda18 读回 0V**
		 * （slot347/348 = 0）⟹ PHY 模拟前端（收发器 + PLL）很可能没电
		 * ⟹ 没有 UTMI 时钟 ⟹ DEPCMD 命令引擎挂死、GEVNTCOUNT 恒 0。
		 * v223：把"三路各自 is_enabled / get_voltage 是否非 0"也带上，
		 * 用来区分"真没电"还是"这个 regulator 不实现 get_voltage"。
		 */
		zj_slot_kv(343, (unsigned long)zj_hsphy_init_ok |
			   ((unsigned long)hsphy->param_override_seq_cnt << 8) |
			   (zj_en << 16) | (zj_sv << 24));
		zj_slot_kv(345, (unsigned long)regulator_get_voltage(hsphy->vregs[0].consumer));
		zj_slot_kv(347, (unsigned long)regulator_get_voltage(hsphy->vregs[1].consumer));
		zj_slot_kv(348, (unsigned long)regulator_get_voltage(hsphy->vregs[2].consumer));
		zj_slot_kv(349, ((unsigned long)readl_relaxed(hsphy->base + USB2_PHY_USB_PHY_CFG0) << 32) |
				 readl_relaxed(hsphy->base + USB2_PHY_USB_PHY_HS_PHY_CTRL2));
	}

	return 0;

disable_clks:
	clk_bulk_disable_unprepare(hsphy->num_clks, hsphy->clks);
poweroff_phy:
	regulator_bulk_disable(ARRAY_SIZE(hsphy->vregs), hsphy->vregs);

	return ret;
}

static int qcom_snps_hsphy_exit(struct phy *phy)
{
	struct qcom_snps_hsphy *hsphy = phy_get_drvdata(phy);

	reset_control_assert(hsphy->phy_reset);
	clk_bulk_disable_unprepare(hsphy->num_clks, hsphy->clks);
	regulator_bulk_disable(ARRAY_SIZE(hsphy->vregs), hsphy->vregs);
	hsphy->phy_initialized = false;

	return 0;
}

static const struct phy_ops qcom_snps_hsphy_gen_ops = {
	.init		= qcom_snps_hsphy_init,
	.exit		= qcom_snps_hsphy_exit,
	.set_mode	= qcom_snps_hsphy_set_mode,
	.owner		= THIS_MODULE,
};

/* The PHY mutex excludes .exit, which drops the clocks and supplies. */
int zj_femto_snapshot(struct phy *phy, u32 *utmi, u32 *ctrl)
{
	struct qcom_snps_hsphy *hsphy;
	int ret = -EHOSTDOWN;

	if (IS_ERR_OR_NULL(phy) || phy->ops != &qcom_snps_hsphy_gen_ops)
		return -ENODEV;
	if (!mutex_trylock(&phy->mutex))
		return -EBUSY;
	hsphy = phy_get_drvdata(phy);
	if (hsphy && hsphy->phy_initialized && phy->init_count > 0 &&
	    phy->power_count > 0 && pm_runtime_active(phy->dev.parent)) {
		*utmi = readl(hsphy->base + USB2_PHY_USB_PHY_UTMI_CTRL0);
		*ctrl = readl(hsphy->base + USB2_PHY_USB_PHY_HS_PHY_CTRL2);
		ret = (*utmi == U32_MAX || *ctrl == U32_MAX) ? -EIO : 0;
	}
	mutex_unlock(&phy->mutex);
	return ret;
}

static const struct of_device_id qcom_snps_hsphy_of_match_table[] = {
	{ .compatible	= "qcom,sm8150-usb-hs-phy", },
	{ .compatible	= "qcom,usb-snps-hs-5nm-phy", },
	{
		.compatible	= "qcom,usb-snps-hs-7nm-phy",
		.data		= &sc7280_snps_7nm_phy,
	},
	{
		.compatible	= "qcom,usb-hsphy-snps-femto", /* zijin bring-up: 下游 v1 名 */
		.data		= &sc7280_snps_7nm_phy,
	},
	{ .compatible	= "qcom,usb-snps-femto-v2-phy",	},
	{ }
};
MODULE_DEVICE_TABLE(of, qcom_snps_hsphy_of_match_table);

static const struct dev_pm_ops qcom_snps_hsphy_pm_ops = {
	SET_RUNTIME_PM_OPS(qcom_snps_hsphy_runtime_suspend,
			   qcom_snps_hsphy_runtime_resume, NULL)
};

static void qcom_snps_hsphy_override_param_update_val(
			const struct override_param_map map,
			s32 dt_val, struct phy_override_seq *seq_entry)
{
	int i;

	/*
	 * Param table for each param is in increasing order
	 * of dt values. We need to iterate over the list to
	 * select the entry that matches the dt value and pick
	 * up the corresponding register value.
	 */
	for (i = 0; i < map.table_size - 1; i++) {
		if (map.param_table[i].value == dt_val)
			break;
	}

	seq_entry->need_update = true;
	seq_entry->offset = map.reg_offset;
	seq_entry->mask = map.param_mask;
	seq_entry->value = map.param_table[i].reg_val << __ffs(map.param_mask);
}

static void qcom_snps_hsphy_read_override_param_seq(struct device *dev)
{
	struct device_node *node = dev->of_node;
	s32 val;
	int ret, i;
	struct qcom_snps_hsphy *hsphy;
	const struct override_param_map *cfg = of_device_get_match_data(dev);

	if (!cfg)
		return;

	hsphy = dev_get_drvdata(dev);

	for (i = 0; cfg[i].prop_name != NULL; i++) {
		ret = of_property_read_s32(node, cfg[i].prop_name, &val);
		if (ret)
			continue;

		qcom_snps_hsphy_override_param_update_val(cfg[i], val,
					&hsphy->update_seq_cfg[i]);
		dev_dbg(&hsphy->phy->dev, "Read param: %s dt_val: %d reg_val: 0x%x\n",
			cfg[i].prop_name, val, hsphy->update_seq_cfg[i].value);

	}
}

struct phy *zijin_usb_hsphy;
EXPORT_SYMBOL(zijin_usb_hsphy);

static int qcom_snps_hsphy_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct qcom_snps_hsphy *hsphy;
	struct phy_provider *phy_provider;
	struct phy *generic_phy;
	int ret, i;
	int num;

	hsphy = devm_kzalloc(dev, sizeof(*hsphy), GFP_KERNEL);
	if (!hsphy)
		return -ENOMEM;

	hsphy->dev = dev;

	hsphy->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(hsphy->base))
		return PTR_ERR(hsphy->base);

	ret = qcom_snps_hsphy_clk_init(hsphy);
	if (ret)
		return dev_err_probe(dev, ret, "failed to initialize clocks\n");

	hsphy->phy_reset = devm_reset_control_get_exclusive(&pdev->dev, NULL);
	if (IS_ERR(hsphy->phy_reset)) {
		dev_err(dev, "failed to get phy core reset\n");
		return PTR_ERR(hsphy->phy_reset);
	}

	/* zijin bring-up: PG234AW v52 — 下游 qcom,param-override-seq（值,偏移 对）解析 */
	hsphy->param_override_seq_cnt = of_property_count_elems_of_size(dev->of_node,
			"qcom,param-override-seq", sizeof(*hsphy->param_override_seq));
	if (hsphy->param_override_seq_cnt > 0) {
		if (hsphy->param_override_seq_cnt > 16 ||
		    (hsphy->param_override_seq_cnt & 1)) {
			dev_err(dev, "bad qcom,param-override-seq len %d\n",
				hsphy->param_override_seq_cnt);
			hsphy->param_override_seq_cnt = 0;
		} else if (of_property_read_u32_array(dev->of_node,
				"qcom,param-override-seq",
				hsphy->param_override_seq,
				hsphy->param_override_seq_cnt)) {
			dev_err(dev, "qcom,param-override-seq read failed\n");
			hsphy->param_override_seq_cnt = 0;
		}
	}
	dev_info(dev, "zj-usb v52 param-ovrd cnt=%d\n",
		 hsphy->param_override_seq_cnt);

	/* zijin bring-up: PG234AY v54 — BSP 同款 vdd 电压档解析 */
	if (of_property_read_u32_array(dev->of_node, "qcom,vdd-voltage-level",
				       (u32 *) hsphy->vdd_levels, 3))
		dev_err(dev, "qcom,vdd-voltage-level read failed\n");
	dev_info(dev, "zj-usb v54 vdd-levels %d %d %d\n",
		 hsphy->vdd_levels[0], hsphy->vdd_levels[1], hsphy->vdd_levels[2]);

	num = ARRAY_SIZE(hsphy->vregs);
	for (i = 0; i < num; i++)
		hsphy->vregs[i].supply = qcom_snps_hsphy_vreg_names[i];

	ret = devm_regulator_bulk_get(dev, num, hsphy->vregs);
	if (ret) {
		/* zijin PG234CI v90：4 路失败自动回退 DT 实际存在的 3 路（vdd/vdda33/vdda18） */
		dev_info(dev, "zj-usb v90 bulk_get ret=%d, retry with 3 supplies\n", ret);
		hsphy->vregs[0].supply = "vdd";
		hsphy->vregs[1].supply = "vdda33";
		hsphy->vregs[2].supply = "vdda18";
		ret = devm_regulator_bulk_get(dev, 3, hsphy->vregs);
	}
	/* zijin PG234CE v86 取证：PHY 驱动到底有没有拿到 regulator（num/ret/缺哪路） */
	{
		extern void zj_slot_kv(unsigned long i, unsigned long v);
		int zj_k, zj_missing = 0;

		for (zj_k = 0; zj_k < num; zj_k++)
			if (!hsphy->vregs[zj_k].consumer)
				zj_missing |= (1 << zj_k);
		zj_slot_kv(425, (unsigned long)(long)ret);
		zj_slot_kv(426, (unsigned long)num);
		zj_slot_kv(427, (unsigned long)zj_missing);
		/* 冗余三份（抗邮箱字节腐蚀） */
		zj_slot_kv(340, (unsigned long)(long)ret);
		zj_slot_kv(344, (unsigned long)(long)ret);
		zj_slot_kv(396, (unsigned long)(long)ret);
	}
	if (ret)
		return dev_err_probe(dev, ret,
				     "failed to get regulator supplies\n");

	zj_hsphy_probe_ok = 1;
	pm_runtime_set_active(dev);
	pm_runtime_enable(dev);
	/*
	 * Prevent runtime pm from being ON by default. Users can enable
	 * it using power/control in sysfs.
	 */
	pm_runtime_forbid(dev);

	generic_phy = devm_phy_create(dev, NULL, &qcom_snps_hsphy_gen_ops);
	/* zijin: 导出 PHY 句柄供 dwc3 core 兜底绑定（dwc3 节点无 "phys" 属性） */
	{
		extern struct phy *zijin_usb_hsphy;

		zijin_usb_hsphy = generic_phy;
	}
	if (IS_ERR(generic_phy)) {
		ret = PTR_ERR(generic_phy);
		dev_err(dev, "failed to create phy, %d\n", ret);
		return ret;
	}
	hsphy->phy = generic_phy;

	dev_set_drvdata(dev, hsphy);
	phy_set_drvdata(generic_phy, hsphy);
	qcom_snps_hsphy_read_override_param_seq(dev);

	phy_provider = devm_of_phy_provider_register(dev, of_phy_simple_xlate);
	if (!IS_ERR(phy_provider))
		dev_dbg(dev, "Registered Qcom-SNPS HS phy\n");
	else
		pm_runtime_disable(dev);

	/* zijin bring-up: 下游 DT 无消费者引用本 phy，probe 时自初始化点亮 HS 模拟层 */
	if (!IS_ERR(phy_provider)) {
		phy_set_mode(generic_phy, PHY_MODE_USB_DEVICE);
	dev_info(dev, "zj-usb femto self-init done\n");
		phy_init(generic_phy);
		phy_power_on(generic_phy);
		/* v50: 移植 BSP(phy-msm-snps-hs msm_hsphy_init) 的 HS PHY 点亮序列 */
		{
			void __iomem *b = hsphy->base;
			u32 v;

			v = readl(b + 0x94); v |= BIT(1); writel(v, b + 0x94);
			v = readl(b + 0x50); v |= BIT(1); writel(v, b + 0x50);
			v = readl(b + 0x54); v &= ~(0x7 << 4); writel(v, b + 0x54);
			v = readl(b + 0x58); v |= BIT(5); writel(v, b + 0x58);
			v = readl(b + 0xa0); v = (v & ~0x3) | 0x2; writel(v, b + 0xa0);
			v = readl(b + 0x58); v |= BIT(4); writel(v, b + 0x58);
			v = readl(b + 0x60); v |= BIT(0); writel(v, b + 0x60);
			v = readl(b + 0x5c); v |= BIT(0); writel(v, b + 0x5c);
			v = readl(b + 0x64); v |= BIT(3) | BIT(2); writel(v, b + 0x64);
			v = readl(b + 0x3c); v |= BIT(0); writel(v, b + 0x3c);
			v = readl(b + 0x54); v &= ~BIT(2); writel(v, b + 0x54);
			usleep_range(100, 200);
			v = readl(b + 0x50); v &= ~BIT(1); writel(v, b + 0x50);
			v = readl(b + 0x64); v &= ~BIT(3); writel(v, b + 0x64);
			v = readl(b + 0x94); v &= ~BIT(1); writel(v, b + 0x94);
			dev_info(dev, "zj-usb v50 hsphy BSP seq cfg0=0x%x c0=0x%x c5=0x%x c2=0x%x\n",
				 readl(b + 0x94), readl(b + 0x54),
				 readl(b + 0x50), readl(b + 0x64));
		}
	}

	return PTR_ERR_OR_ZERO(phy_provider);
}

static struct platform_driver qcom_snps_hsphy_driver = {
	.probe		= qcom_snps_hsphy_probe,
	.driver = {
		.name	= "qcom-snps-hs-femto-v2-phy",
		.pm = &qcom_snps_hsphy_pm_ops,
		.of_match_table = qcom_snps_hsphy_of_match_table,
	},
};

module_platform_driver(qcom_snps_hsphy_driver);

MODULE_DESCRIPTION("Qualcomm SNPS FEMTO USB HS PHY V2 driver");
MODULE_LICENSE("GPL v2");
