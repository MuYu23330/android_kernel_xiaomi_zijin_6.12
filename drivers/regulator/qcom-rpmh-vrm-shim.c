// SPDX-License-Identifier: GPL-2.0-only
/*
 * qcom-rpmh-vrm-shim.c - zijin (SM7325-AE) bring-up shim, PG234T / v23。
 *
 * v20（PG234Q 验证）：匹配 "qcom,rpmh-vrm-regulator"，子节点注册固定轨 ✓。
 * v21/v22（PG234R/S 验证）：+ "qcom,gdsc" 自身轨、+ "qcom,yupik-rpmh-clk"
 * onecell 19.2M 时钟（PG234S 实测 ufsphy clk[0] 已解、rpmhclk 生效）、
 * + CONFIG_SM_GCC_YUPIK=y。PG234S 实测两缺口：
 *   ① gdsc 轨 "unsupportable voltage constraints 2147483647-2147483648uV"
 *      —— core.c：n_voltages=1 且 cmin=0 时约束改写 [1..INT_MAX]，
 *      list_voltage 返回 uv=0 被跳过 → min>max 报错。修复：uv 兜底非 0。
 *   ② gcc(100000.clock-controller) 自身 "wait for supplier
 *      rpmh-regulator-cxlvl/regulator-pm8350c-s2-level"（vdd_cx-supply），
 *      而 cxlvl/ebilvl/gfxlvl/lcxlvl/lmxlvl/msslvl/mxlvl 七个父节点
 *      compatible 是 "qcom,rpmh-arc-regulator"（另一族绑定）→ 未匹配 →
 *      s2/s7-level 子轨悬空 → gcc 一直 deferred → ufsphy/ufshc 等 gcc 时钟。
 *      修复：+ "qcom,rpmh-arc-regulator" 匹配（同款子节点固定轨）。
 * 只求 6.12 开机进系统，功能正确性后修。
 */
#include <linux/clk-provider.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/io.h>
#include <linux/delay.h>
#include <linux/regulator/driver.h>
#include <linux/regulator/machine.h>
#include <linux/slab.h>
#include <linux/unaligned.h>
#include <linux/mutex.h>
#include <soc/qcom/cmd-db.h>
#include <soc/qcom/rpmh.h>
#include <soc/qcom/tcs.h>

#define ZJ_NRPMH_CLKS	8
#define ZJ_CXO_HZ	19200000
#define ZJ_UV_FALLBACK	900000

struct zj_vrm_rail {
	struct zj_arc *arc;
	unsigned int arc_peer;
	struct regulator_desc desc;
	struct regulator_init_data init_data;
	u32 uv;
	u32 vrm_addr;		/* cmd-db VRM 寄存器基址，0=未知 */
	struct device *dev;		/* rpmh_write 用：parent=rsc 设备 */
	bool is_lvl;		/* 资源名 ".lvl" = ARC level 轨，禁走 VRM 命令 */
	const char *res_name;	/* v172：父节点 qcom,resource-name，仅用于诊断日志 */
};

/* init/zijin_diag.c —— v174 纯取证 */
extern void zj_fix(unsigned int key, long val);
#define ZJF_SHIM_RAILS		56
#define ZJF_SHIM_NAMEMASK	57
#define ZJF_SHIM_ADDRMASK	58
#define ZJF_SHIM_L13_MAXMV	59
#define ZJF_SHIM_L12_MAXMV	60
#define ZJF_SHIM_L16_MAXMV	61

static unsigned int zj_shim_rail_cnt;
static long zj_shim_namemask;
static long zj_shim_addrmask;

/* v174：邮箱跨热复位会残留上一轮的值，必须清零。
 * v175 修正 v174 的 bug：zj_rails_probe() 是**每个 qcom,rpmh-vrm-regulator 节点
 * 各调一次**的，v174 在每次开头都清零 ⟹ 最终只剩最后一个节点的轨
 * （实测 shim_rails=19 但 namemask/addrmask 全 0，l12 的 setv-enter 却明明出现过）。
 * 改成整个启动只清一次。 */
static void zj_shim_diag_reset(void)
{
	static bool done;

	if (done)
		return;
	done = true;
	zj_shim_rail_cnt = 0;
	zj_shim_namemask = 0;
	zj_shim_addrmask = 0;
	zj_fix(ZJF_SHIM_RAILS, 0);
	zj_fix(ZJF_SHIM_NAMEMASK, 0);
	zj_fix(ZJF_SHIM_ADDRMASK, 0);
	zj_fix(ZJF_SHIM_L13_MAXMV, -1);
	zj_fix(ZJF_SHIM_L12_MAXMV, -1);
	zj_fix(ZJF_SHIM_L16_MAXMV, -1);
}

static struct zj_vrm_rail *zj_rdev_rail(struct regulator_dev *rdev)
{
	return (struct zj_vrm_rail *)rdev_get_drvdata(rdev);
}

static int zj_vrm_enable_common(struct regulator_dev *rdev, bool strict)
{
	struct zj_vrm_rail *rail = zj_rdev_rail(rdev);

	/* v58: 经 rpmh_write 下发 VRM_ENABLE@+0x4 + VRM_MODE@+0x8(HPM/PWM=7)。
	 * v57 教训（新 71）：cmd-db 地址是 TCS 命令地址，不是 CPU 物理地址，
	 * ioremap+writel 直写 = synchronous external abort 内核 panic。 */
	struct tcs_cmd cmd[2] = {};
	int ret;

	if (!rail->vrm_addr || rail->is_lvl) {
		if (strict)
			return -ENODEV;
		pr_info("zj-usb v59 lvl-stub %s addr=0x%x\n",
			rail->desc.name, rail->vrm_addr);
		return 0;
	}
	if (!rail->dev->parent || !dev_get_drvdata(rail->dev->parent)) {
		if (strict)
			return -EPROBE_DEFER;
		pr_info("zj-usb v59 rsc-nodata %s\n", rail->desc.name);
		return 0;	/* 假成功保 boot，v56 风格可追溯 */
	}
	cmd[0].addr = rail->vrm_addr + 0x4;
	cmd[0].data = 1;
	cmd[0].wait = 1;
	cmd[1].addr = rail->vrm_addr + 0x8;
	cmd[1].data = 7;
	cmd[1].wait = 1;
	ret = rpmh_write(rail->dev, RPMH_ACTIVE_ONLY_STATE, cmd, 2);
	pr_info("zj-usb v59 enable %s addr=0x%x ret=%d\n",
		rail->desc.name, rail->vrm_addr, ret);
	/* Machine constraints ignore -EINVAL from _regulator_do_enable(). */
	if (strict && ret == -EINVAL)
		return -EIO;
	return ret;
}

static int zj_vrm_enable(struct regulator_dev *rdev)
{
	return zj_vrm_enable_common(rdev, false);
}

static int se13_vrm_enable(struct regulator_dev *rdev)
{
	return zj_vrm_enable_common(rdev, true);
}

static int zj_vrm_disable(struct regulator_dev *rdev)
{
	return 0;
}

static int zj_vrm_is_enabled(struct regulator_dev *rdev)
{
	return 1;
}

static int zj_vrm_get_voltage(struct regulator_dev *rdev)
{
	struct zj_vrm_rail *rail = zj_rdev_rail(rdev);

	/* v58: RPMH 无直接读回通路，返回缓存值（教训 69 口径）。 */
	return (int)rail->uv;
}

static int zj_vrm_list_voltage(struct regulator_dev *rdev, unsigned int selector)
{
	struct zj_vrm_rail *rail = zj_rdev_rail(rdev);

	if (selector != 0)
		return -EINVAL;
	return (int)rail->uv;
}

/* v57: 真实写 RPMH VRM —— VRM_VOLTAGE@+0x0 毫伏直写（BSP 同款 DIV_ROUND_UP(uV,1000)） */
static int zj_vrm_set_voltage(struct regulator_dev *rdev, int min_uV, int max_uV,
			      unsigned int *selector)
{
	struct zj_vrm_rail *rail = zj_rdev_rail(rdev);
	struct tcs_cmd cmd = { .wait = 1 };
	u32 mv;
	int ret;

	/* v173：v172 实测 pm7325_l16 的 set_voltage 报
	 *   "unsupportable voltage range: 1230000-1100000uV"
	 * ⟹ regulator_check_voltage()（core.c:435-441）把 max clamp 到了
	 *   rdev->constraints->max_uV = 1,100,000。
	 * 但本文件 zj_register_one_rail() 写的是 cons->max_uV = DT 的
	 *   regulator-max-microvolt = 0x0013D620 = 1,300,000（已逐行核对过），
	 * 1.23V 本该落在 [1.10V, 1.30V] 内。所以 constraints 一定在注册后被别处改过，
	 * 或者面板拿到的根本不是本 shim 的轨。这里把真值打出来，下轮直接定性。 */
	pr_info("zj-usb v373 setv-enter name=%s rail=%s req=%d..%d cons=%d..%d vrm_addr=0x%x\n",
		rdev_get_name(rdev), rail ? rail->desc.name : "(null)",
		min_uV, max_uV,
		rdev->constraints ? rdev->constraints->min_uV : -1,
		rdev->constraints ? rdev->constraints->max_uV : -1,
		rail ? rail->vrm_addr : 0);

	if (!rail->vrm_addr) {
		/* v172：v171 实测面板第一轨 pm8350c_l13 的 set_voltage 返回 -EINVAL，
		 * 而本函数在打日志**之前**就 return 了，所以 kwlog 里什么都没有。
		 * 这里补一条日志，下一轮就能直接区分：
		 *   出现本行 ⟹ 轨已注册，是 cmd_db 查不到父节点 qcom,resource-name；
		 *   不出现本行 ⟹ 轨根本没注册，regulator_get() 拿到的是 dummy。 */
		pr_err("zj-usb v373 vrm-nodata %s res=%s\n", rail->desc.name,
		       rail->res_name ? rail->res_name : "(null)");
		return -EINVAL;
	}
	if (rail->is_lvl) {
		pr_info("zj-usb v59 lvl-stub %s addr=0x%x\n",
			rail->desc.name, rail->vrm_addr);
		return 0;
	}
	if (!dev_get_drvdata(rail->dev->parent)) {
		pr_info("zj-usb v59 rsc-nodata %s\n", rail->desc.name);
		return 0;
	}
	mv = (u32)((min_uV + 999) / 1000);	/* BSP：毫伏直写 */
	cmd.addr = rail->vrm_addr + 0x0;
	cmd.data = mv;
	ret = rpmh_write(rail->dev, RPMH_ACTIVE_ONLY_STATE, &cmd, 1);
	pr_info("zj-usb v59 setvol %s mv=%u addr=0x%x ret=%d\n",
		rail->desc.name, mv, rail->vrm_addr, ret);
	return ret;
}

static int zj_vrm_set_voltage_sel(struct regulator_dev *rdev, unsigned int selector)
{
	struct zj_vrm_rail *rail = zj_rdev_rail(rdev);

	return zj_vrm_set_voltage(rdev, (int)rail->uv, (int)rail->uv, NULL);
}

static int zj_vrm_set_load(struct regulator_dev *rdev, int load_uA)
{
	return 0;
}

static const struct regulator_ops zj_vrm_ops = {
	.enable = zj_vrm_enable,
	.disable = zj_vrm_disable,
	.is_enabled = zj_vrm_is_enabled,
	.get_voltage = zj_vrm_get_voltage,
	.list_voltage = zj_vrm_list_voltage,
	.set_voltage = zj_vrm_set_voltage,
	.set_voltage_sel = zj_vrm_set_voltage_sel,
	.set_load = zj_vrm_set_load,
};

static const unsigned int se13_l2_uv[] = { 1620000, 1800000 };
static const unsigned int se13_l7_uv[] = { 3000000, 3200000 };

static bool zijin_touch_supply(struct device_node *node, const char *name)
{
	struct device_node *touch __free(device_node) =
		of_find_node_by_path("/soc/spi@a94000/xiaomi_k9e_touch@0");
	struct device_node *supply __free(device_node) = NULL;
	const char *model, *prop;

	if (!IS_ENABLED(CONFIG_ZIJIN_RESTART_ONLY) || !touch ||
	    !of_device_is_available(touch) || !of_device_is_available(touch->parent) ||
	    !of_device_is_compatible(touch, "xiaomi,k9e-spi") ||
	    of_property_read_string(of_root, "model", &model) ||
	    strcmp(model, "zijin based Qualcomm Technologies, Inc. SM7325"))
		return false;
	if (!strcmp(name, "pm8350c_l2"))
		prop = "iovdd-supply";
	else if (!strcmp(name, "pm8350c_l7"))
		prop = "avdd-supply";
	else
		return false;
	supply = of_parse_phandle(touch, prop, 0);
	return supply == node;
}

static int se13_set_sel(struct regulator_dev *rdev, unsigned int sel)
{
	struct zj_vrm_rail *rail = zj_rdev_rail(rdev);
	struct tcs_cmd cmd = { .wait = 1 };
	int uv = regulator_list_voltage_table(rdev, sel);
	int ret;

	if (uv <= 0 || !rail->vrm_addr || rail->is_lvl)
		return -EINVAL;
	if (!rail->dev->parent || !dev_get_drvdata(rail->dev->parent))
		return -ENODEV;
	/* The legacy setter reports success when the RSC is unavailable. */
	cmd.addr = rail->vrm_addr;
	cmd.data = DIV_ROUND_UP(uv, 1000);
	ret = rpmh_write(rail->dev, RPMH_ACTIVE_ONLY_STATE, &cmd, 1);
	if (!ret)
		rail->uv = uv;
	return ret;
}

static const struct regulator_ops se13_vrm_ops = {
	.enable = se13_vrm_enable,
	.disable = zj_vrm_disable,
	.is_enabled = zj_vrm_is_enabled,
	.get_voltage = zj_vrm_get_voltage,
	.list_voltage = regulator_list_voltage_table,
	.set_voltage_sel = se13_set_sel,
	.set_load = zj_vrm_set_load,
};

/* Only the boot vote and the exact K9E request, never a continuous range. */
static const unsigned int k9e_l16_uv[] = { 1100000, 1230000 };
static const unsigned int k9e_l13_uv[] = { 2700000, 3000000 };

static int k9e_set_sel(struct regulator_dev *rdev, unsigned int sel)
{
	struct zj_vrm_rail *rail = zj_rdev_rail(rdev);
	int uv = regulator_list_voltage_table(rdev, sel);
	int ret;

	if (uv <= 0)
		return -EINVAL;

	/* Shared table setter uses an acknowledged RPMh vote and only updates
	 * the cached value on success. It does not measure the physical rail.
	 */
	ret = se13_set_sel(rdev, sel);
	pr_info("zj-k9e vote %s res=%s sel=%u uv=%d rc=%d cached=%u\n",
		rail->desc.name, rail->res_name, sel, uv, ret, rail->uv);
	return ret;
}

static const struct regulator_ops k9e_vrm_ops = {
	.enable = zj_vrm_enable,
	.disable = zj_vrm_disable,
	.is_enabled = zj_vrm_is_enabled,
	.get_voltage = zj_vrm_get_voltage,
	.list_voltage = regulator_list_voltage_table,
	.set_voltage_sel = k9e_set_sel,
	.set_load = zj_vrm_set_load,
};

static void k9e_select_table(struct zj_vrm_rail *rail, struct device_node *node,
			     u32 init_uv, u32 min_uv, u32 max_uv)
{
	const unsigned int *table;
	const char *supply, *model;
	struct device_node *display, *provider;
	bool matches;

	if (!rail->vrm_addr || rail->is_lvl || !rail->res_name)
		return;
	if (!strcmp(rail->desc.name, "pm7325_l16") &&
	    !strcmp(rail->res_name, "ldob16")) {
		table = k9e_l16_uv;
		supply = "dvdd-supply";
	} else if (!strcmp(rail->desc.name, "pm8350c_l13") &&
		   !strcmp(rail->res_name, "ldoc13")) {
		table = k9e_l13_uv;
		supply = "vdd-supply";
	} else {
		return;
	}

	if (of_property_read_string(of_root, "model", &model) ||
	    strcmp(model, "zijin based Qualcomm Technologies, Inc. SM7325") ||
	    !of_device_is_compatible(rail->dev->of_node, "qcom,rpmh-vrm-regulator") ||
	    init_uv != table[0] || min_uv > table[0] || max_uv < table[1])
		return;

	display = of_find_node_by_path("/soc/qcom,dsi-display-primary");
	if (!display)
		return;
	provider = of_parse_phandle(display, supply, 0);
	matches = provider == node;
	of_node_put(provider);
	of_node_put(display);
	if (!matches)
		return;

	rail->desc.volt_table = table;
	rail->desc.n_voltages = 2;
	rail->desc.ops = &k9e_vrm_ops;
}

#include "zijin-arc.h"

/* 为 node 注册一条固定轨（of_node=node），返回 0 成功 */
static int zj_register_one_rail(struct platform_device *pdev,
				struct device_node *node, u32 vrm_addr,
				bool is_lvl, const char *res_name, struct zj_arc *arc)
{
	struct zj_vrm_rail *rail;
	struct regulator_config config = {};
	struct regulation_constraints *cons;
	const char *name = NULL;
	u32 uv = 0, min_uv = 0, max_uv = 0;

	rail = devm_kzalloc(&pdev->dev, sizeof(*rail), GFP_KERNEL);
	if (!rail)
		return -ENOMEM;

	of_property_read_string(node, "regulator-name", &name);
	if (!name)
		name = node->name;

	of_property_read_u32(node, "qcom,init-voltage", &uv);
	of_property_read_u32(node, "regulator-min-microvolt", &min_uv);
	of_property_read_u32(node, "regulator-max-microvolt", &max_uv);
	if (!uv)
		uv = min_uv ? min_uv : max_uv;
	if (!uv)
		uv = ZJ_UV_FALLBACK;	/* gdsc 类节点无电压属性，兜底非 0 */
	if (!min_uv)
		min_uv = uv;
	if (!max_uv)
		max_uv = uv;

	rail->desc.name = name;
	rail->desc.type = REGULATOR_VOLTAGE;
	rail->desc.owner = THIS_MODULE;
	rail->desc.ops = &zj_vrm_ops;
	rail->desc.n_voltages = 1;
	if (of_property_read_bool(node, "xiaomi,se13-review-supply") ||
	    zijin_touch_supply(node, name)) {
		const unsigned int *table;

		if (!vrm_addr || is_lvl || !res_name)
			return -EINVAL;
		if (!strcmp(name, "pm8350c_l2") && !strcmp(res_name, "ldoc2"))
			table = se13_l2_uv;
		else if (!strcmp(name, "pm8350c_l7") && !strcmp(res_name, "ldoc7"))
			table = se13_l7_uv;
		else
			return -EINVAL;
		if (uv != table[0] || min_uv > table[0] || max_uv < table[1])
			return -EINVAL;
		rail->desc.volt_table = table;
		rail->desc.n_voltages = 2;
		rail->desc.ops = &se13_vrm_ops;
	}

	cons = &rail->init_data.constraints;
	cons->min_uV = min_uv;
	cons->max_uV = max_uv;
	cons->valid_ops_mask = REGULATOR_CHANGE_STATUS |
			       REGULATOR_CHANGE_VOLTAGE;
	cons->boot_on = 1;
	cons->always_on = 1;

	config.dev = &pdev->dev;
	config.init_data = &rail->init_data;
	config.of_node = node;
	rail->uv = uv;
	rail->vrm_addr = vrm_addr;
	rail->is_lvl = is_lvl;
	rail->res_name = res_name;	/* v172：诊断用 */
	rail->dev = &pdev->dev;
	if (arc)
		zj_arc_attach(rail, node, arc);
	if (rail->desc.ops == &zj_vrm_ops)
		k9e_select_table(rail, node, uv, min_uv, max_uv);
	dev_info(&pdev->dev, "zj-usb v59 rail %pOFn addr=0x%x\n",
		 node, vrm_addr);
	config.driver_data = rail;

	/* v174 纯取证：v173 实测面板的 pm8350c_l13 / pm7325_l16 **完全没有** setv-enter 行
	 * ⟹ 面板 regulator_get() 拿到的不是本 shim 注册的轨。
	 * 这里把「本 shim 到底注册了哪几条、vrm_addr 有没有、注册后 constraints 真值」
	 * 直接写进固定槽（v173 文本日志已取不到这些行）。 */
	{
		struct regulator_dev *rdev;
		int bit = 0;

		zj_shim_rail_cnt++;
		zj_fix(ZJF_SHIM_RAILS, (long)zj_shim_rail_cnt);
		if (!strcmp(name, "pm8350c_l13"))
			bit = 1;
		else if (!strcmp(name, "pm8350c_l12"))
			bit = 2;
		else if (!strcmp(name, "pm7325_l16"))
			bit = 4;
		if (bit) {
			zj_shim_namemask |= bit;
			if (vrm_addr)
				zj_shim_addrmask |= bit;
			zj_fix(ZJF_SHIM_NAMEMASK, zj_shim_namemask);
			zj_fix(ZJF_SHIM_ADDRMASK, zj_shim_addrmask);
		}

		rdev = devm_regulator_register(&pdev->dev, &rail->desc, &config);
		if (IS_ERR(rdev)) {
			dev_err(&pdev->dev, "zj_vrm_shim: rail %pOFn register failed\n",
				node);
			if (rail->desc.ops == &se13_vrm_ops)
				return PTR_ERR(rdev);
			return -EIO;
		}
		/* v176：把「DT 读到的 regulator-max-microvolt」和「注册后
		 * rdev->constraints->max_uV」打包进同一个槽（低16位=DT，高16位=注册后）。
		 * v175 实测 l16 注册后 max=1.1V，而 DT 写的是 1.3V；
		 * l13 注册后 2.7V，DT 写的是 3.0V —— 两个都正好等于 qcom,init-voltage，
		 * 对应上面 `if (!max_uv) max_uv = uv;` ⟹ 怀疑 of_property_read_u32()
		 * 读 regulator-max-microvolt 失败。这一槽直接定性。 */
		if (rdev->constraints) {
			long dt_mv = (long)(max_uv / 1000);
			long reg_mv = (long)(rdev->constraints->max_uV / 1000);
			long packed = (dt_mv & 0xFFFF) | ((reg_mv & 0xFFFF) << 16);

			if (bit == 1)
				zj_fix(ZJF_SHIM_L13_MAXMV, packed);
			else if (bit == 2)
				zj_fix(ZJF_SHIM_L12_MAXMV, packed);
			else if (bit == 4)
				zj_fix(ZJF_SHIM_L16_MAXMV, packed);
		}
	}
	dev_info(&pdev->dev, "zj_vrm_shim: rail %s (%pOFn) uV=%u ok\n",
		 name, node, uv);
	return 0;
}

/* "qcom,gdsc" 节点：为节点自身注册固定轨（如 gcc_ufs_phy_gdsc → vdd-hba） */
static int zj_gdsc_probe(struct platform_device *pdev)
{
	extern void zj_slot_kv(unsigned long i, unsigned long v);
	int ret = zj_register_one_rail(pdev, pdev->dev.of_node, 0, false,
				       NULL, NULL);

	/* zijin: 对照 gcc-msm8953 usb30_gdsc ALWAYS_ON 旁注修法——GDSC 真正固定常开。
	 * 清 SW_COLLAPSE(bit0) 让域上电，清 HW_CONTROL(bit1) 禁止硬件在时钟门控后
	 * 自动塌缩电源域（dwc3 "failed to enable ep0out" 同症状的上游根因）。 */
	{
		struct resource *res = platform_get_resource(pdev, IORESOURCE_MEM, 0);

		if (!res)
			dev_info(&pdev->dev, "zj-usb gdsc force-on NORES %pOFn\n",
				 pdev->dev.of_node);
		/* zijin v157：v156 实验证明"去掉 MDSS GDSC 裸写"对 DPU 卡死**无效**
		 * （卡点完全不变：hw-init entry 仍是最后一行、stage=0xffffffff、hb_cnt=0）。
		 * 但实验得到一个新事实：v156 只读不写时读到 0xf822f802（bit1 HW_CONTROL=1），
		 * 而 v153 时 shim 写成 0xf822f000（bit1=0）。dispcc 的 disp_cc_mdss_core_gdsc
		 * 带 flags = HW_CTRL ⟹ 它**要求** HW_CONTROL=1，与 shim 的"清 bit1"语义相反。
		 * v157 恢复原行为（继续清 bit1 让域常开），保持与 v153 一致，
		 * 避免同时改两个变量。 */
		if (res) {
			void __iomem *g = devm_ioremap(&pdev->dev, res->start, 4);

			if (g) {
				u32 v0 = readl(g);
				u32 v1, st = 0;
				int i;

				/* GMU owns GX power sequencing. Keep the regulator
				 * registered but leave the bootloader state intact.
				 */
				if (res->start == 0x3d9100cUL) {
					pr_info("zj-usb v378 GX handoff gdsc=%08x\n", v0);
					return ret;
				}
				writel(v0 & ~(BIT(0) | BIT(1)), g);
				for (i = 0; i < 1500; i++) {
					v1 = readl(g);
					if (v1 & BIT(31)) {
						st = 1;
						break;
					}
					udelay(1);
				}
				v1 = readl(g);
				/* zijin v373: vendor gdsc-regulator sets RETAIN_FF_ENABLE
				 * (bit11) after power-up for qcom,retain-regs domains.
				 * 5.4 active CX/GX GDSC have bit11 set; 6.12 lacked it.
				 */
				if (st && (res->start == 0x3d9106cUL ||
					   res->start == 0x3d9100cUL) &&
				    of_property_read_bool(pdev->dev.of_node,
							  "qcom,retain-regs")) {
					u32 zj_v2;

					writel(v1 | BIT(11), g);
					wmb();
					udelay(1);
					zj_v2 = readl(g);
					pr_err("zj-usb v373 gdsc retain phys=0x%lx set=0x%x read=0x%x\n",
					       (unsigned long)res->start,
					       (u32)(v1 | BIT(11)),
					       zj_v2);
					if (zj_v2 & BIT(11))
						v1 = zj_v2;
				}
				dev_info(&pdev->dev, "zj-usb gdsc force-on phys=0x%lx before=0x%x after=0x%x pwr_st=%d\n",
					 (unsigned long)res->start, v0, v1, st);
				zj_slot_kv(150, (unsigned long)res->start);
				zj_slot_kv(151, v0);
				zj_slot_kv(152, v1);
				zj_slot_kv(153, st);
				{
					void __iomem *zj_hw =
						ioremap(0x3d91540UL, 4);

					if (zj_hw) {
						zj_slot_kv(155, readl(zj_hw));
						iounmap(zj_hw);
					}
				}
			}
		}
	}

	dev_info(&pdev->dev, "zj_vrm_shim: gdsc rail %s\n",
		 ret ? "FAILED" : "ok");
	return ret;
}

/* "qcom,yupik-rpmh-clk" 节点：固定 19.2MHz onecell 时钟提供者 */
static int zj_clk_probe(struct platform_device *pdev)
{
	struct clk_hw_onecell_data *data;
	struct clk_hw *hw;
	int i;

	data = devm_kzalloc(&pdev->dev, struct_size(data, hws, ZJ_NRPMH_CLKS),
			    GFP_KERNEL);
	if (!data)
		return -ENOMEM;
	data->num = ZJ_NRPMH_CLKS;

	for (i = 0; i < ZJ_NRPMH_CLKS; i++) {
		char name[24];

		snprintf(name, sizeof(name), "zj_rpmh_clk%d", i);
		hw = devm_clk_hw_register_fixed_rate(&pdev->dev, name, NULL, 0,
						     ZJ_CXO_HZ);
		if (IS_ERR(hw)) {
			dev_err(&pdev->dev, "zj_vrm_shim: clk %d register failed\n",
				i);
			return PTR_ERR(hw);
		}
		data->hws[i] = hw;
	}

	devm_of_clk_add_hw_provider(&pdev->dev, of_clk_hw_onecell_get, data);
	dev_info(&pdev->dev,
		 "zj_vrm_shim: rpmhclk onecell %d x %uHz ok\n",
		 ZJ_NRPMH_CLKS, ZJ_CXO_HZ);
	return 0;
}

/* vrm / arc 父节点：为每个子节点注册固定轨 */
static int zj_rails_probe(struct platform_device *pdev)
{
	struct device_node *parent = pdev->dev.of_node;
	struct device_node *child;
	const char *res_name = NULL;
	u32 vrm_addr = 0;
	bool is_lvl = false;
	struct zj_arc *arc;
	int count = 0;

	/* v174：邮箱跨热复位会残留，先把本轮要用的槽清零 */
	zj_shim_diag_reset();

	/* v57: 父节点 qcom,resource-name -> cmd-db VRM 基址 */
	of_property_read_string(parent, "qcom,resource-name", &res_name);
	if (res_name) {
		is_lvl = strstr(res_name, ".lvl") != NULL;
		vrm_addr = cmd_db_read_addr(res_name);
		dev_info(&pdev->dev, "zj-usb v59 cmdb %s -> 0x%x\n",
			 res_name, vrm_addr);
	}
	arc = zj_arc_init(pdev, res_name, vrm_addr);
	if (IS_ERR(arc))
		return PTR_ERR(arc);
	for_each_available_child_of_node(parent, child) {
		int ret = zj_register_one_rail(pdev, child, vrm_addr, is_lvl,
					       res_name, arc);

		if (!ret)
			count++;
		else if (arc || of_property_read_bool(child, "xiaomi,se13-review-supply")) {
			dev_err_probe(&pdev->dev, ret, "cannot register %pOF\n", child);
			of_node_put(child);
			return ret;
		}
	}

	dev_info(&pdev->dev, "zj_vrm_shim: %d rails registered\n", count);
	return 0;
}

static int zj_vrm_probe(struct platform_device *pdev)
{
	if (of_device_is_compatible(pdev->dev.of_node, "qcom,yupik-rpmh-clk"))
		return zj_clk_probe(pdev);
	if (of_device_is_compatible(pdev->dev.of_node, "qcom,gdsc"))
		return zj_gdsc_probe(pdev);
	return zj_rails_probe(pdev);
}

static const struct of_device_id zj_vrm_of_match[] = {
	{ .compatible = "qcom,rpmh-vrm-regulator" },
	{ .compatible = "qcom,rpmh-arc-regulator" },
	{ .compatible = "qcom,gdsc" },
	{ .compatible = "qcom,yupik-rpmh-clk" },
	{ },
};
MODULE_DEVICE_TABLE(of, zj_vrm_of_match);

static struct platform_driver zj_vrm_driver = {
	.probe = zj_vrm_probe,
	.driver = {
		.name = "qcom-rpmh-vrm-shim",
		.of_match_table = zj_vrm_of_match,
	},
};
module_platform_driver(zj_vrm_driver);

MODULE_DESCRIPTION("zijin shim for rpmh-vrm/arc/gdsc/yupik-rpmh-clk nodes");
MODULE_LICENSE("GPL");
