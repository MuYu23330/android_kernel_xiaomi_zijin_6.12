// SPDX-License-Identifier: GPL-2.0-only
// Copyright (c) 2017, 2019-2020, The Linux Foundation. All rights reserved.
// Copyright (c) 2023, Linaro Limited

#include <linux/bitfield.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/regulator/driver.h>
#include <linux/regulator/machine.h>
#include <linux/regulator/of_regulator.h>

/* init/zijin_diag.c —— v174 纯取证 */
extern void zj_fix(unsigned int key, long val);
#define ZJF_REFGEN_ENTER	48
#define ZJF_REFGEN_RET		49
#define ZJF_REFGEN_REG_RET	50
#define ZJF_REFGEN_RAW		51
#define ZJF_REFGEN_EN_CNT	62

/* v174：包一层 enable 计数。sm8250_refgen_desc 用的是通用的 regulator_enable_regmap，
 * 无法从外部观察它有没有被真正调用过；v173 实测 "Ref gen not ready" 依旧，
 * 必须先确认 refgen 到底有没有被使能（而不是猜）。 */
static unsigned long zj_refgen_en_cnt;

static int zj_kona_refgen_enable(struct regulator_dev *rdev)
{
	int ret = regulator_enable_regmap(rdev);

	zj_fix(ZJF_REFGEN_EN_CNT, (long)++zj_refgen_en_cnt);
	return ret;
}

/*
 * v176：v175 实测 refgen_en_cnt=1（PWRDWN_CTRL5 bit0 确实被写过），
 * 但 dsi_phy_7nm.c:915 的 PHY_STATUS BIT(0) 仍然等不到 ⟹ "Ref gen not ready"。
 * 而 key51 refgen_raw=0x01010101（probe 时读到的原值）这种规整模式不像真实
 * 控制寄存器，更像未上电/未时钟的读回值。
 * 假设：v175 的 enable 发生在 refgen probe（很早，MDSS 可能还没上电），
 * 写入没有真正生效，或者在 MDSS 上电后被复位。
 *
 * 这里导出一个读取接口，让 DSI PHY 在**轮询 REFGEN 之前**重读一次 PWRDWN_CTRL5，
 * 就能区分「寄存器还是 1 但 PHY_STATUS 不置位」和「MDSS 上电后寄存器被复位成 0」。
 */
static struct regmap *zj_refgen_regmap;

#define REFGEN_REG_BIAS_EN		0x08
#define REFGEN_BIAS_EN_MASK		GENMASK(2, 0)
 #define REFGEN_BIAS_EN_ENABLE		0x7
 #define REFGEN_BIAS_EN_DISABLE		0x6

#define REFGEN_REG_BG_CTRL		0x14
#define REFGEN_BG_CTRL_MASK		GENMASK(2, 1)
 #define REFGEN_BG_CTRL_ENABLE		0x3
 #define REFGEN_BG_CTRL_DISABLE		0x2

#define REFGEN_REG_PWRDWN_CTRL5		0x80
#define REFGEN_PWRDWN_CTRL5_MASK	BIT(0)
 #define REFGEN_PWRDWN_CTRL5_ENABLE	0x1

u32 zj_refgen_read_ctrl5(void)
{
	u32 val = 0xFFFFFFFF;

	if (zj_refgen_regmap)
		regmap_read(zj_refgen_regmap, REFGEN_REG_PWRDWN_CTRL5, &val);
	return val;
}
EXPORT_SYMBOL_GPL(zj_refgen_read_ctrl5);

static int qcom_sdm845_refgen_enable(struct regulator_dev *rdev)
{
	regmap_update_bits(rdev->regmap, REFGEN_REG_BG_CTRL, REFGEN_BG_CTRL_MASK,
			   FIELD_PREP(REFGEN_BG_CTRL_MASK, REFGEN_BG_CTRL_ENABLE));

	regmap_write(rdev->regmap, REFGEN_REG_BIAS_EN,
		     FIELD_PREP(REFGEN_BIAS_EN_MASK, REFGEN_BIAS_EN_ENABLE));

	return 0;
}

static int qcom_sdm845_refgen_disable(struct regulator_dev *rdev)
{
	regmap_write(rdev->regmap, REFGEN_REG_BIAS_EN,
		     FIELD_PREP(REFGEN_BIAS_EN_MASK, REFGEN_BIAS_EN_DISABLE));

	regmap_update_bits(rdev->regmap, REFGEN_REG_BG_CTRL, REFGEN_BG_CTRL_MASK,
			   FIELD_PREP(REFGEN_BG_CTRL_MASK, REFGEN_BG_CTRL_DISABLE));

	return 0;
}

static int qcom_sdm845_refgen_is_enabled(struct regulator_dev *rdev)
{
	u32 val;

	regmap_read(rdev->regmap, REFGEN_REG_BG_CTRL, &val);
	if (FIELD_GET(REFGEN_BG_CTRL_MASK, val) != REFGEN_BG_CTRL_ENABLE)
		return 0;

	regmap_read(rdev->regmap, REFGEN_REG_BIAS_EN, &val);
	if (FIELD_GET(REFGEN_BIAS_EN_MASK, val) != REFGEN_BIAS_EN_ENABLE)
		return 0;

	return 1;
}

static const struct regulator_desc sdm845_refgen_desc = {
	.enable_time = 5,
	.name = "refgen",
	.owner = THIS_MODULE,
	.type = REGULATOR_VOLTAGE,
	.ops = &(const struct regulator_ops) {
		.enable		= qcom_sdm845_refgen_enable,
		.disable	= qcom_sdm845_refgen_disable,
		.is_enabled	= qcom_sdm845_refgen_is_enabled,
	},
};

static const struct regulator_desc sm8250_refgen_desc = {
	.enable_reg = REFGEN_REG_PWRDWN_CTRL5,
	.enable_mask = REFGEN_PWRDWN_CTRL5_MASK,
	.enable_val = REFGEN_PWRDWN_CTRL5_ENABLE,
	.disable_val = 0,
	.enable_time = 5,
	.name = "refgen",
	.owner = THIS_MODULE,
	.type = REGULATOR_VOLTAGE,
	.ops = &(const struct regulator_ops) {
		.enable		= regulator_enable_regmap,
		.disable	= regulator_disable_regmap,
		.is_enabled	= regulator_is_enabled_regmap,
	},
};

static const struct regulator_desc zj_kona_refgen_desc = {
	.enable_reg = REFGEN_REG_PWRDWN_CTRL5,
	.enable_mask = REFGEN_PWRDWN_CTRL5_MASK,
	.enable_val = REFGEN_PWRDWN_CTRL5_ENABLE,
	.disable_val = 0,
	.enable_time = 5,
	.name = "refgen",
	.owner = THIS_MODULE,
	.type = REGULATOR_VOLTAGE,
	.ops = &(const struct regulator_ops) {
		.enable		= zj_kona_refgen_enable,
		.disable	= regulator_disable_regmap,
		.is_enabled	= regulator_is_enabled_regmap,
	},
};

static const struct regmap_config qcom_refgen_regmap_config = {
	.reg_bits = 32,
	.reg_stride = 4,
	.val_bits = 32,
	.fast_io = true,
};

static int qcom_refgen_probe(struct platform_device *pdev)
{
	struct regulator_init_data *init_data;
	struct regulator_config config = {};
	const struct regulator_desc *rdesc;
	struct device *dev = &pdev->dev;
	struct regulator_dev *rdev;
	struct regmap *regmap;
	void __iomem *base;
	int ret;
	u32 raw = 0;

	zj_fix(ZJF_REFGEN_ENTER, 1);
	zj_fix(ZJF_REFGEN_RET, -999);		/* 覆盖上一轮残留 */

	rdesc = of_device_get_match_data(dev);
	if (!rdesc) {
		zj_fix(ZJF_REFGEN_RET, -ENODATA);
		return -ENODATA;
	}

	base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(base)) {
		zj_fix(ZJF_REFGEN_RET, PTR_ERR(base));
		return PTR_ERR(base);
	}

	regmap = devm_regmap_init_mmio(dev, base, &qcom_refgen_regmap_config);
	if (IS_ERR(regmap)) {
		zj_fix(ZJF_REFGEN_RET, PTR_ERR(regmap));
		return PTR_ERR(regmap);
	}
	zj_refgen_regmap = regmap;	/* v176：供 zj_refgen_read_ctrl5() 用 */

	/* v174：probe 时读一下 PWRDWN_CTRL5(0x80) 原值 —— bootloader 可能已经开过 REFGEN */
	regmap_read(regmap, REFGEN_REG_PWRDWN_CTRL5, &raw);
	zj_fix(ZJF_REFGEN_RAW, (long)raw);

	init_data = of_get_regulator_init_data(dev, dev->of_node, rdesc);
	if (!init_data) {
		zj_fix(ZJF_REFGEN_RET, -ENOMEM);
		return -ENOMEM;
	}

	config.dev = dev;
	config.init_data = init_data;
	config.of_node = dev->of_node;
	config.regmap = regmap;

	rdev = devm_regulator_register(dev, rdesc, &config);
	ret = IS_ERR(rdev) ? PTR_ERR(rdev) : 0;
	zj_fix(ZJF_REFGEN_REG_RET, ret);
	zj_fix(ZJF_REFGEN_RET, ret);
	if (ret)
		return ret;

	/*
	 * v175 【本轮唯一的根因修复】
	 *
	 * v174 实测（判据槽，key48-55/62）：
	 *   refgen_enter=1  refgen_ret=0  refgen_reg_ret=0   -> refgen regulator 注册成功
	 *   dsi_cfg_hasrefgen=1  dsi_numreg=2  dsi_bulkget_ret=0
	 *                                                    -> DSI host 确实要了 "refgen"
	 *   refgen_en_cnt=0                                 -> 但 enable() 从未被调用
	 *
	 * 为什么永远不会调用 —— 6.12 上游的使能顺序是个死结：
	 *   dsi_manager.c:223  dsi_mgr_phy_enable()        <- 先开 PHY
	 *   dsi_manager.c:227  msm_dsi_host_power_on()     <- 后开 host
	 *   dsi_host.c:2420    regulator_bulk_enable(...)  <- refgen 在这里才被使能
	 * 而 dsi_7nm_phy_enable() 第一步就是等 REFGEN READY（dsi_phy_7nm.c:915
	 * 等 PHY_STATUS BIT(0)，超时打 "Ref gen not ready. Aborting"），
	 * 它早于 dsi_host.c:2420 ⟹ PHY 等 REFGEN 时 refgen 还没开 ⟹ 永远等不到
	 * ⟹ dsi_phy_enable 返回 -EINVAL ⟹ 整个 power_on 失败 ⟹ bulk_enable 从未执行。
	 *
	 * 5.4 为什么没这个问题：
	 *   基 DT /soc/refgen-regulator@88e7000 带 **qcom,proxy-consumer-enable**
	 *   （vndbt_dts/000_00000000.dts:14152），而 5.4 的 refgen.c:208 有
	 *     devm_regulator_proxy_consumer_register(dev, dev->of_node);
	 *   proxy consumer 会在 probe 时就自己把 refgen 使能，不等任何 consumer。
	 *   6.12 树里 **没有** drivers/regulator/proxy-consumer.c，也没有
	 *   include/linux/regulator/proxy-consumer.h（已确认两个文件都不存在）
	 *   ⟹ 这个属性被完全忽略，refgen 退化成"必须等 consumer 来 enable"。
	 *
	 * 修法：等价复刻 5.4 的 proxy consumer 行为 —— 只要 DT 声明了
	 * qcom,proxy-consumer-enable，注册成功后立刻 enable 一次。
	 * 走 rdev->desc->ops->enable()（即 zj_kona_refgen_enable）而不是 consumer API，
	 * 因为这里手上只有 regulator_dev；这样 refgen_en_cnt 也能被观测到。
	 */
	if (of_property_read_bool(dev->of_node, "qcom,proxy-consumer-enable")) {
		ret = rdev->desc->ops->enable(rdev);
		pr_info("zj-usb v373 refgen proxy-consumer-enable -> enable ret=%d\n",
			ret);
	}

	return 0;
}

static const struct of_device_id qcom_refgen_match_table[] = {
	{ .compatible = "qcom,sdm845-refgen-regulator", .data = &sdm845_refgen_desc },
	{ .compatible = "qcom,sm8250-refgen-regulator", .data = &sm8250_refgen_desc },
	/*
	 * zijin v173：本板（SM7325 / MikuUI）基 DT 的 /soc/refgen-regulator@88e7000
	 * 用的是厂商 compatible "qcom,refgen-kona-regulator"，上游 6.12 树里没有这一条，
	 * 导致该节点没有任何驱动绑定 ⟹ refgen regulator 从未注册。
	 *
	 * 【为什么这会卡死显示】
	 *   DSI host 的 cfg 由硬件版本寄存器决定（dsi_host.c:215-221 → msm_dsi_cfg_get()），
	 *   V2_4_x / V2_6_0 → sdm845_dsi_cfg、V2_5_0 → sc7280_dsi_cfg，
	 *   这两个的 supply 列表都含 { .supply = "refgen" }（dsi_cfg.c:163 / :210）。
	 *   dsi_host.c:1921 的 devm_regulator_bulk_get_const() 于是会 regulator_get(dev,"refgen")。
	 *   本板 overlay 的 dsi@ae94000 没有 refgen-supply，于是走
	 *   regulator_dev_lookup() 的 regulator_lookup_by_name("refgen") 退路（core.c）。
	 *   refgen 没注册 ⟹ 名字查不到 ⟹ probe 时 have_full_constraints=false
	 *   ⟹ regulator_get() 静默返回 dummy ⟹ regulator_bulk_enable() 是 no-op
	 *   ⟹ REFGEN 从未使能 ⟹ dsi_phy_7nm.c:915 等 PHY_STATUS BIT(0) 超时
	 *   ⟹ "Ref gen not ready. Aborting" / dsi_7nm_phy_enable 返回 -EINVAL。
	 *
	 * 【为什么复用 sm8250_refgen_desc 是对的，不是猜的】
	 *   5.4 原厂 drivers/regulator/refgen.c 的 refgen_kona_ops：
	 *     masked_writel(REFGEN_PWRDWN_CTRL5_ENABLE, REFGEN_PWRDWN_CTRL5_MASK,
	 *                   addr + REFGEN_REG_PWRDWN_CTRL5);
	 *   6.12 的 sm8250_refgen_desc：
	 *     .enable_reg = REFGEN_REG_PWRDWN_CTRL5(0x80)
	 *     .enable_mask = BIT(0) / .enable_val = 0x1  （regulator_enable_regmap）
	 *   寄存器、掩码、值三者完全一致。
	 *   v174 起改用 zj_kona_refgen_desc：寄存器序列与 sm8250_refgen_desc 完全相同，
	 *   只把 enable 换成带计数器的 zj_kona_refgen_enable，用来确认它有没有被真正调用。
	 */
	{ .compatible = "qcom,refgen-kona-regulator", .data = &zj_kona_refgen_desc },
	{ }
};
MODULE_DEVICE_TABLE(of, qcom_refgen_match_table);

static struct platform_driver qcom_refgen_driver = {
	.probe = qcom_refgen_probe,
	.driver = {
		.name = "qcom-refgen-regulator",
		.of_match_table = qcom_refgen_match_table,
	},
};
module_platform_driver(qcom_refgen_driver);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Qualcomm REFGEN regulator driver");
