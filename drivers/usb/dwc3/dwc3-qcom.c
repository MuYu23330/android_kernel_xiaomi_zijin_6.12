// SPDX-License-Identifier: GPL-2.0
/* Copyright (c) 2018, The Linux Foundation. All rights reserved.
 *
 * Inspired by dwc3-of-simple.c
 */

#include <linux/cleanup.h>
#include <linux/io.h>
#include <linux/of.h>
#include <linux/clk.h>
#include <linux/irq.h>
#include <linux/of_clk.h>
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/extcon.h>
#include <linux/interconnect.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/phy/phy.h>
#include <linux/usb/of.h>
#include <linux/reset.h>
#include <linux/iopoll.h>
#include <linux/usb/hcd.h>
#include <linux/usb.h>
#include <linux/zijin_udc.h>
#include "core.h"

/* zijin PG234BI v64: 邮箱页固定槽写入器（init/zijin_diag.c） */
extern void zj_slot_kv(unsigned long i, unsigned long v);

/* USB QSCRATCH Hardware registers */
#define QSCRATCH_HS_PHY_CTRL			0x10
#define UTMI_OTG_VBUS_VALID			BIT(20)
#define SW_SESSVLD_SEL				BIT(28)

#define QSCRATCH_SS_PHY_CTRL			0x30
#define LANE0_PWR_PRESENT			BIT(24)

#define QSCRATCH_GENERAL_CFG			0x08
#define PIPE_UTMI_CLK_SEL			BIT(0)
#define PIPE3_PHYSTATUS_SW			BIT(3)
#define PIPE_UTMI_CLK_DIS			BIT(8)

#define PWR_EVNT_LPM_IN_L2_MASK			BIT(4)
#define PWR_EVNT_LPM_OUT_L2_MASK		BIT(5)

#define SDM845_QSCRATCH_BASE_OFFSET		0xf8800
#define SDM845_QSCRATCH_SIZE			0x400
#define SDM845_DWC3_CORE_SIZE			0xcd00

/* Interconnect path bandwidths in MBps */
#define USB_MEMORY_AVG_HS_BW MBps_to_icc(240)
#define USB_MEMORY_PEAK_HS_BW MBps_to_icc(700)
#define USB_MEMORY_AVG_SS_BW  MBps_to_icc(1000)
#define USB_MEMORY_PEAK_SS_BW MBps_to_icc(2500)
#define APPS_USB_AVG_BW 0
#define APPS_USB_PEAK_BW MBps_to_icc(40)

/* Qualcomm SoCs with multiport support has up to 4 ports */
#define DWC3_QCOM_MAX_PORTS	4

static const u32 pwr_evnt_irq_stat_reg[DWC3_QCOM_MAX_PORTS] = {
	0x58,
	0x1dc,
	0x228,
	0x238,
};

struct dwc3_qcom_port {
	int			qusb2_phy_irq;
	int			dp_hs_phy_irq;
	int			dm_hs_phy_irq;
	int			ss_phy_irq;
	enum usb_device_speed	usb2_speed;
};

struct dwc3_qcom {
	struct device		*dev;
	void __iomem		*qscratch_base;
	struct platform_device	*dwc3;
	struct clk		**clks;
	int			num_clocks;
	struct reset_control	*resets;
	struct dwc3_qcom_port	ports[DWC3_QCOM_MAX_PORTS];
	u8			num_ports;

	struct extcon_dev	*edev;
	struct extcon_dev	*host_edev;
	struct notifier_block	vbus_nb;
	struct notifier_block	host_nb;

	enum usb_dr_mode	mode;
	bool			is_suspended;
	bool			pm_suspended;
	struct icc_path		*icc_path_ddr;
	struct icc_path		*icc_path_apps;
	struct icc_path		*icc_path_ipa;
};

static inline void dwc3_qcom_setbits(void __iomem *base, u32 offset, u32 val)
{
	u32 reg;

	reg = readl(base + offset);
	reg |= val;
	writel(reg, base + offset);

	/* ensure that above write is through */
	reg = readl(base + offset);
	if (offset == QSCRATCH_HS_PHY_CTRL)
		zj_qs_write(1, reg);
}

static inline void dwc3_qcom_clrbits(void __iomem *base, u32 offset, u32 val)
{
	u32 reg;

	reg = readl(base + offset);
	reg &= ~val;
	writel(reg, base + offset);

	/* ensure that above write is through */
	reg = readl(base + offset);
	if (offset == QSCRATCH_HS_PHY_CTRL)
		zj_qs_write(0, reg);
}

static void dwc3_qcom_vbus_override_enable(struct dwc3_qcom *qcom, bool enable)
{
	if (enable) {
		dwc3_qcom_setbits(qcom->qscratch_base, QSCRATCH_SS_PHY_CTRL,
				  LANE0_PWR_PRESENT);
		dwc3_qcom_setbits(qcom->qscratch_base, QSCRATCH_HS_PHY_CTRL,
				  UTMI_OTG_VBUS_VALID | SW_SESSVLD_SEL);
	} else {
		dwc3_qcom_clrbits(qcom->qscratch_base, QSCRATCH_SS_PHY_CTRL,
				  LANE0_PWR_PRESENT);
		dwc3_qcom_clrbits(qcom->qscratch_base, QSCRATCH_HS_PHY_CTRL,
				  UTMI_OTG_VBUS_VALID | SW_SESSVLD_SEL);
	}
}

static int dwc3_qcom_vbus_notifier(struct notifier_block *nb,
				   unsigned long event, void *ptr)
{
	struct dwc3_qcom *qcom = container_of(nb, struct dwc3_qcom, vbus_nb);

	/* enable vbus override for device mode */
	dwc3_qcom_vbus_override_enable(qcom, event);
	qcom->mode = event ? USB_DR_MODE_PERIPHERAL : USB_DR_MODE_HOST;

	return NOTIFY_DONE;
}

static int dwc3_qcom_host_notifier(struct notifier_block *nb,
				   unsigned long event, void *ptr)
{
	struct dwc3_qcom *qcom = container_of(nb, struct dwc3_qcom, host_nb);

	/* disable vbus override in host mode */
	dwc3_qcom_vbus_override_enable(qcom, !event);
	qcom->mode = event ? USB_DR_MODE_HOST : USB_DR_MODE_PERIPHERAL;

	return NOTIFY_DONE;
}

static int dwc3_qcom_register_extcon(struct dwc3_qcom *qcom)
{
	struct device		*dev = qcom->dev;
	struct extcon_dev	*host_edev;
	int			ret;

	if (!of_property_read_bool(dev->of_node, "extcon"))
		return 0;

	qcom->edev = extcon_get_edev_by_phandle(dev, 0);
	if (IS_ERR(qcom->edev)) {
		/* zijin bring-up: extcon 提供方无驱动，跳过；无 edev 时 dwc3 自动 peripheral */
		dev_warn(dev, "extcon unavailable (%ld), skip extcon registration\n",
			 PTR_ERR(qcom->edev));
		qcom->edev = NULL;
		return 0;
	}

	qcom->vbus_nb.notifier_call = dwc3_qcom_vbus_notifier;

	qcom->host_edev = extcon_get_edev_by_phandle(dev, 1);
	if (IS_ERR(qcom->host_edev))
		qcom->host_edev = NULL;

	ret = devm_extcon_register_notifier(dev, qcom->edev, EXTCON_USB,
					    &qcom->vbus_nb);
	if (ret < 0) {
		dev_err(dev, "VBUS notifier register failed\n");
		return ret;
	}

	if (qcom->host_edev)
		host_edev = qcom->host_edev;
	else
		host_edev = qcom->edev;

	qcom->host_nb.notifier_call = dwc3_qcom_host_notifier;
	ret = devm_extcon_register_notifier(dev, host_edev, EXTCON_USB_HOST,
					    &qcom->host_nb);
	if (ret < 0) {
		dev_err(dev, "Host notifier register failed\n");
		return ret;
	}

	/* Update initial VBUS override based on extcon state */
	if (extcon_get_state(qcom->edev, EXTCON_USB) ||
	    !extcon_get_state(host_edev, EXTCON_USB_HOST))
		dwc3_qcom_vbus_notifier(&qcom->vbus_nb, true, qcom->edev);
	else
		dwc3_qcom_vbus_notifier(&qcom->vbus_nb, false, qcom->edev);

	return 0;
}

static int dwc3_qcom_interconnect_enable(struct dwc3_qcom *qcom)
{
	int ret;

	ret = icc_enable(qcom->icc_path_ddr);
	if (ret)
		return ret;

	ret = icc_enable(qcom->icc_path_apps);
	if (ret)
		icc_disable(qcom->icc_path_ddr);

	return ret;
}

static int dwc3_qcom_interconnect_disable(struct dwc3_qcom *qcom)
{
	int ret;

	ret = icc_disable(qcom->icc_path_ddr);
	if (ret)
		return ret;

	ret = icc_disable(qcom->icc_path_apps);
	if (ret)
		icc_enable(qcom->icc_path_ddr);

	return ret;
}

/**
 * dwc3_qcom_interconnect_init() - Get interconnect path handles
 * and set bandwidth.
 * @qcom:			Pointer to the concerned usb core.
 *
 */
static int dwc3_qcom_interconnect_init(struct dwc3_qcom *qcom)
{
	/* zijin PG234BK v66：icc 三路带宽投票补全（行为变量，照 BSP）。
	 * BSP 5.4 三路 icc_path_names[]="usb-ddr","usb-ipa","ddr-usb"（dwc3-msm.c:4946
	 * 逐路 of_icc_get）+ dwc3_msm_update_bus_bw 逐路 icc_set_bw（:3181，单路失败仅
	 * 报错继续、不整体跳过）；device 模式稳态投 default_bus_vote=BUS_VOTE_NOMINAL
	 * （:4936；resume :3466-3468 佐证 HS-host 才降 SVS），bus_vote_values
	 * [BUS_VOTE_NOMINAL]（:340）= usb_ddr{1000000,1250000}/usb_ipa{0,2400}/
	 * ddr_usb{0,40000}。6.12 原文只取 "usb-ddr"+"apps-usb"（后者与 DT
	 * interconnect-names="usb-ddr","usb-ipa","ddr-usb" 不符）且任一失败整体跳过
	 * ⟹ 实际零投票。本轮按 DT 实名三路获取、逐路容错、按 BSP NOMINAL 实值投票；
	 * get/set_bw 返回值写固定槽 14-19（教训 75）。 */
	{
		static const struct { const char *name; unsigned int avg, peak; } zj_v[3] = {
			{ "usb-ddr", 1000000, 1250000 },
			{ "usb-ipa", 0, 2400 },
			{ "ddr-usb", 0, 40000 },
		};
		struct device *dev = qcom->dev;
		struct icc_path *zj_p[3];
		int zj_i, zj_r;
		extern void zj_slot_kv(unsigned long i, unsigned long v);

		zj_p[0] = of_icc_get(dev, zj_v[0].name);
		zj_p[1] = of_icc_get(dev, zj_v[1].name);
		zj_p[2] = of_icc_get(dev, zj_v[2].name);
		qcom->icc_path_ddr = IS_ERR(zj_p[0]) ? NULL : zj_p[0];
		qcom->icc_path_ipa = IS_ERR(zj_p[1]) ? NULL : zj_p[1];
		qcom->icc_path_apps = IS_ERR(zj_p[2]) ? NULL : zj_p[2];
		for (zj_i = 0; zj_i < 3; zj_i++) {
			long zj_g = IS_ERR(zj_p[zj_i]) ? PTR_ERR(zj_p[zj_i]) : 0;

			zj_slot_kv(14 + zj_i, (unsigned long)zj_g);
			if (zj_g) {
				dev_warn(dev, "zj-usb v66 icc %s get failed %ld\n",
					 zj_v[zj_i].name, zj_g);
				zj_slot_kv(17 + zj_i, 0xdead0010UL + zj_i);
				continue;
			}
			zj_r = icc_set_bw(zj_p[zj_i], zj_v[zj_i].avg, zj_v[zj_i].peak);
			zj_slot_kv(17 + zj_i, (unsigned long)(long)zj_r);
			if (zj_r)
				dev_warn(dev, "zj-usb v66 icc %s set_bw(%u,%u) failed %d\n",
					 zj_v[zj_i].name, zj_v[zj_i].avg, zj_v[zj_i].peak, zj_r);
			else
				dev_info(dev, "zj-usb v66 icc %s set_bw(%u,%u) ok\n",
					 zj_v[zj_i].name, zj_v[zj_i].avg, zj_v[zj_i].peak);
		}
	}
	return 0;
}

/**
 * dwc3_qcom_interconnect_exit() - Release interconnect path handles
 * @qcom:			Pointer to the concerned usb core.
 *
 * This function is used to release interconnect path handle.
 */
static void dwc3_qcom_interconnect_exit(struct dwc3_qcom *qcom)
{
	icc_put(qcom->icc_path_ddr);
	icc_put(qcom->icc_path_apps);
}

/* Only usable in contexts where the role can not change. */
static bool dwc3_qcom_is_host(struct dwc3_qcom *qcom)
{
	struct dwc3 *dwc;

	/*
	 * FIXME: Fix this layering violation.
	 */
	dwc = platform_get_drvdata(qcom->dwc3);

	/* Core driver may not have probed yet. */
	if (!dwc)
		return false;

	return dwc->xhci;
}

static enum usb_device_speed dwc3_qcom_read_usb2_speed(struct dwc3_qcom *qcom, int port_index)
{
	struct dwc3 *dwc = platform_get_drvdata(qcom->dwc3);
	struct usb_device *udev;
	struct usb_hcd __maybe_unused *hcd;

	/*
	 * FIXME: Fix this layering violation.
	 */
	hcd = platform_get_drvdata(dwc->xhci);

#ifdef CONFIG_USB
	udev = usb_hub_find_child(hcd->self.root_hub, port_index + 1);
#else
	udev = NULL;
#endif
	if (!udev)
		return USB_SPEED_UNKNOWN;

	return udev->speed;
}

static void dwc3_qcom_enable_wakeup_irq(int irq, unsigned int polarity)
{
	if (!irq)
		return;

	if (polarity)
		irq_set_irq_type(irq, polarity);

	enable_irq(irq);
	enable_irq_wake(irq);
}

static void dwc3_qcom_disable_wakeup_irq(int irq)
{
	if (!irq)
		return;

	disable_irq_wake(irq);
	disable_irq_nosync(irq);
}

static void dwc3_qcom_disable_port_interrupts(struct dwc3_qcom_port *port)
{
	dwc3_qcom_disable_wakeup_irq(port->qusb2_phy_irq);

	if (port->usb2_speed == USB_SPEED_LOW) {
		dwc3_qcom_disable_wakeup_irq(port->dm_hs_phy_irq);
	} else if ((port->usb2_speed == USB_SPEED_HIGH) ||
			(port->usb2_speed == USB_SPEED_FULL)) {
		dwc3_qcom_disable_wakeup_irq(port->dp_hs_phy_irq);
	} else {
		dwc3_qcom_disable_wakeup_irq(port->dp_hs_phy_irq);
		dwc3_qcom_disable_wakeup_irq(port->dm_hs_phy_irq);
	}

	dwc3_qcom_disable_wakeup_irq(port->ss_phy_irq);
}

static void dwc3_qcom_enable_port_interrupts(struct dwc3_qcom_port *port)
{
	dwc3_qcom_enable_wakeup_irq(port->qusb2_phy_irq, 0);

	/*
	 * Configure DP/DM line interrupts based on the USB2 device attached to
	 * the root hub port. When HS/FS device is connected, configure the DP line
	 * as falling edge to detect both disconnect and remote wakeup scenarios. When
	 * LS device is connected, configure DM line as falling edge to detect both
	 * disconnect and remote wakeup. When no device is connected, configure both
	 * DP and DM lines as rising edge to detect HS/HS/LS device connect scenario.
	 */

	if (port->usb2_speed == USB_SPEED_LOW) {
		dwc3_qcom_enable_wakeup_irq(port->dm_hs_phy_irq,
					    IRQ_TYPE_EDGE_FALLING);
	} else if ((port->usb2_speed == USB_SPEED_HIGH) ||
			(port->usb2_speed == USB_SPEED_FULL)) {
		dwc3_qcom_enable_wakeup_irq(port->dp_hs_phy_irq,
					    IRQ_TYPE_EDGE_FALLING);
	} else {
		dwc3_qcom_enable_wakeup_irq(port->dp_hs_phy_irq,
					    IRQ_TYPE_EDGE_RISING);
		dwc3_qcom_enable_wakeup_irq(port->dm_hs_phy_irq,
					    IRQ_TYPE_EDGE_RISING);
	}

	dwc3_qcom_enable_wakeup_irq(port->ss_phy_irq, 0);
}

static void dwc3_qcom_disable_interrupts(struct dwc3_qcom *qcom)
{
	int i;

	for (i = 0; i < qcom->num_ports; i++)
		dwc3_qcom_disable_port_interrupts(&qcom->ports[i]);
}

static void dwc3_qcom_enable_interrupts(struct dwc3_qcom *qcom)
{
	int i;

	for (i = 0; i < qcom->num_ports; i++)
		dwc3_qcom_enable_port_interrupts(&qcom->ports[i]);
}

static int dwc3_qcom_suspend(struct dwc3_qcom *qcom, bool wakeup)
{
	u32 val;
	int i, ret;

	if (qcom->is_suspended)
		return 0;

	for (i = 0; i < qcom->num_ports; i++) {
		val = readl(qcom->qscratch_base + pwr_evnt_irq_stat_reg[i]);
		if (!(val & PWR_EVNT_LPM_IN_L2_MASK))
			dev_err(qcom->dev, "port-%d HS-PHY not in L2\n", i + 1);
	}

	for (i = qcom->num_clocks - 1; i >= 0; i--)
		clk_disable_unprepare(qcom->clks[i]);

	ret = dwc3_qcom_interconnect_disable(qcom);
	if (ret)
		dev_warn(qcom->dev, "failed to disable interconnect: %d\n", ret);

	/*
	 * The role is stable during suspend as role switching is done from a
	 * freezable workqueue.
	 */
	if (dwc3_qcom_is_host(qcom) && wakeup) {
		for (i = 0; i < qcom->num_ports; i++)
			qcom->ports[i].usb2_speed = dwc3_qcom_read_usb2_speed(qcom, i);
		dwc3_qcom_enable_interrupts(qcom);
	}

	qcom->is_suspended = true;

	return 0;
}

static int dwc3_qcom_resume(struct dwc3_qcom *qcom, bool wakeup)
{
	int ret;
	int i;

	if (!qcom->is_suspended)
		return 0;

	if (dwc3_qcom_is_host(qcom) && wakeup)
		dwc3_qcom_disable_interrupts(qcom);

	for (i = 0; i < qcom->num_clocks; i++) {
		ret = clk_prepare_enable(qcom->clks[i]);
		if (ret < 0) {
			while (--i >= 0)
				clk_disable_unprepare(qcom->clks[i]);
			return ret;
		}
	}

	ret = dwc3_qcom_interconnect_enable(qcom);
	if (ret)
		dev_warn(qcom->dev, "failed to enable interconnect: %d\n", ret);

	/* Clear existing events from PHY related to L2 in/out */
	for (i = 0; i < qcom->num_ports; i++) {
		dwc3_qcom_setbits(qcom->qscratch_base,
				  pwr_evnt_irq_stat_reg[i],
				  PWR_EVNT_LPM_IN_L2_MASK | PWR_EVNT_LPM_OUT_L2_MASK);
	}

	qcom->is_suspended = false;

	return 0;
}

static irqreturn_t qcom_dwc3_resume_irq(int irq, void *data)
{
	struct dwc3_qcom *qcom = data;
	struct dwc3	*dwc = platform_get_drvdata(qcom->dwc3);

	/* If pm_suspended then let pm_resume take care of resuming h/w */
	if (qcom->pm_suspended)
		return IRQ_HANDLED;

	/*
	 * This is safe as role switching is done from a freezable workqueue
	 * and the wakeup interrupts are disabled as part of resume.
	 */
	if (dwc3_qcom_is_host(qcom))
		pm_runtime_resume(&dwc->xhci->dev);

	return IRQ_HANDLED;
}

static void dwc3_qcom_select_utmi_clk(struct dwc3_qcom *qcom)
{
	/* Configure dwc3 to use UTMI clock as PIPE clock not present */
	dwc3_qcom_setbits(qcom->qscratch_base, QSCRATCH_GENERAL_CFG,
			  PIPE_UTMI_CLK_DIS);

	usleep_range(100, 1000);

	dwc3_qcom_setbits(qcom->qscratch_base, QSCRATCH_GENERAL_CFG,
			  PIPE_UTMI_CLK_SEL | PIPE3_PHYSTATUS_SW);

	usleep_range(100, 1000);

	dwc3_qcom_clrbits(qcom->qscratch_base, QSCRATCH_GENERAL_CFG,
			  PIPE_UTMI_CLK_DIS);
}

static int dwc3_qcom_request_irq(struct dwc3_qcom *qcom, int irq,
				 const char *name)
{
	int ret;

	/* Keep wakeup interrupts disabled until suspend */
	ret = devm_request_threaded_irq(qcom->dev, irq, NULL,
					qcom_dwc3_resume_irq,
					IRQF_ONESHOT | IRQF_NO_AUTOEN,
					name, qcom);
	if (ret)
		dev_err(qcom->dev, "failed to request irq %s: %d\n", name, ret);

	return ret;
}

static int dwc3_qcom_setup_port_irq(struct platform_device *pdev, int port_index, bool is_multiport)
{
	struct dwc3_qcom *qcom = platform_get_drvdata(pdev);
	const char *irq_name;
	int irq;
	int ret;

	if (is_multiport)
		irq_name = devm_kasprintf(&pdev->dev, GFP_KERNEL, "dp_hs_phy_%d", port_index + 1);
	else
		irq_name = devm_kasprintf(&pdev->dev, GFP_KERNEL, "dp_hs_phy_irq");
	if (!irq_name)
		return -ENOMEM;

	irq = platform_get_irq_byname_optional(pdev, irq_name);
	if (irq > 0) {
		ret = dwc3_qcom_request_irq(qcom, irq, irq_name);
		if (ret)
			return ret;
		qcom->ports[port_index].dp_hs_phy_irq = irq;
	}

	if (is_multiport)
		irq_name = devm_kasprintf(&pdev->dev, GFP_KERNEL, "dm_hs_phy_%d", port_index + 1);
	else
		irq_name = devm_kasprintf(&pdev->dev, GFP_KERNEL, "dm_hs_phy_irq");
	if (!irq_name)
		return -ENOMEM;

	irq = platform_get_irq_byname_optional(pdev, irq_name);
	if (irq > 0) {
		ret = dwc3_qcom_request_irq(qcom, irq, irq_name);
		if (ret)
			return ret;
		qcom->ports[port_index].dm_hs_phy_irq = irq;
	}

	if (is_multiport)
		irq_name = devm_kasprintf(&pdev->dev, GFP_KERNEL, "ss_phy_%d", port_index + 1);
	else
		irq_name = devm_kasprintf(&pdev->dev, GFP_KERNEL, "ss_phy_irq");
	if (!irq_name)
		return -ENOMEM;

	irq = platform_get_irq_byname_optional(pdev, irq_name);
	if (irq > 0) {
		ret = dwc3_qcom_request_irq(qcom, irq, irq_name);
		if (ret)
			return ret;
		qcom->ports[port_index].ss_phy_irq = irq;
	}

	if (is_multiport)
		return 0;

	irq = platform_get_irq_byname_optional(pdev, "qusb2_phy");
	if (irq > 0) {
		ret = dwc3_qcom_request_irq(qcom, irq, "qusb2_phy");
		if (ret)
			return ret;
		qcom->ports[port_index].qusb2_phy_irq = irq;
	}

	return 0;
}

static int dwc3_qcom_find_num_ports(struct platform_device *pdev)
{
	char irq_name[14];
	int port_num;
	int irq;

	irq = platform_get_irq_byname_optional(pdev, "dp_hs_phy_1");
	if (irq <= 0)
		return 1;

	for (port_num = 2; port_num <= DWC3_QCOM_MAX_PORTS; port_num++) {
		sprintf(irq_name, "dp_hs_phy_%d", port_num);

		irq = platform_get_irq_byname_optional(pdev, irq_name);
		if (irq <= 0)
			return port_num - 1;
	}

	return DWC3_QCOM_MAX_PORTS;
}

static int dwc3_qcom_setup_irq(struct platform_device *pdev)
{
	struct dwc3_qcom *qcom = platform_get_drvdata(pdev);
	bool is_multiport;
	int ret;
	int i;

	qcom->num_ports = dwc3_qcom_find_num_ports(pdev);
	is_multiport = (qcom->num_ports > 1);

	for (i = 0; i < qcom->num_ports; i++) {
		ret = dwc3_qcom_setup_port_irq(pdev, i, is_multiport);
		if (ret)
			return ret;
	}

	return 0;
}

static int zj_usb_mmio_on;

static int dwc3_qcom_clk_init(struct dwc3_qcom *qcom, int count)
{
	struct device		*dev = qcom->dev;
	struct device_node	*np = dev->of_node;
	int			i;
	int			zj_ci;

	if (!np || !count)
		return 0;

	if (count < 0)
		return count;

	qcom->num_clocks = count;

	qcom->clks = devm_kcalloc(dev, qcom->num_clocks,
				  sizeof(struct clk *), GFP_KERNEL);
	if (!qcom->clks)
		return -ENOMEM;

	/* zijin PG234BI v64: core_clk 索引（循环内仅 prepare，末尾统一 enable） */
	zj_ci = of_property_match_string(np, "clock-names", "core_clk");

	for (i = 0; i < qcom->num_clocks; i++) {
		struct clk	*clk;
		int		ret;

		clk = of_clk_get(np, i);
		if (IS_ERR(clk)) {
			while (--i >= 0)
				clk_put(qcom->clks[i]);
			return PTR_ERR(clk);
		}

		if (i == zj_ci) {
			/* zijin PG234BI v64: core_clk 延迟 enable（BSP FSM 依赖） */
			ret = clk_prepare(clk);
		} else {
			ret = clk_prepare_enable(clk);
		}
		if (ret < 0) {
			while (--i >= 0) {
				if (i == zj_ci) {
					clk_unprepare(qcom->clks[i]);
					clk_put(qcom->clks[i]);
				} else {
					clk_disable_unprepare(qcom->clks[i]);
					clk_put(qcom->clks[i]);
				}
			}
			clk_put(clk);

			return ret;
		}

		qcom->clks[i] = clk;
	}

	/* zijin bring-up: PG234BI v64 - 时钟上电次序对齐 BSP（候选⑤，单行为变量）
	 * BSP 5.4 dwc3-msm.c:3495 "Turned ON iface_clk before core_clk due to FSM
	 * depedency."（noc_aggr/north/south 先 enable）。v64 起 core_clk 循环内
	 * 仅 clk_prepare，此处末尾统一 clk_enable（iface/noc 均先于 core 已 enable）。
	 * v63 的 set_rate(core_clk, 133333333) 保持为基线不变量。
	 * 取证加固：邮箱页固定槽 0x200（kmsg 16KB 滚动/0xE000 token 满都会丢 probe 期
	 * 面包屑，教训 74；槽不滚不丢）+ 'zj-usb v64 slot' 早拍。 */
	{
		unsigned long zj_rreq = 133333333UL, zj_rpre = 0, zj_ract = 0;
		int zj_sr = -1;

		if (zj_ci >= 0 && zj_ci < qcom->num_clocks) {
			zj_rpre = clk_get_rate(qcom->clks[zj_ci]);
			clk_enable(qcom->clks[zj_ci]);
			zj_sr = clk_set_rate(qcom->clks[zj_ci], zj_rreq);
			zj_ract = clk_get_rate(qcom->clks[zj_ci]);
		}
		dev_info(dev, "zj-usb v64 slot core_idx=%d req=%lu pre=%lu act=%lu nclk=%d sr=%d\n",
			 zj_ci, zj_rreq, zj_rpre, zj_ract, qcom->num_clocks, zj_sr);
		zj_slot_kv(0, (unsigned long)zj_ci);
		zj_slot_kv(1, zj_rpre);
		zj_slot_kv(2, zj_ract);
		zj_slot_kv(3, (unsigned long)zj_sr);
		zj_slot_kv(4, (unsigned long)qcom->num_clocks);
		zj_slot_kv(5, zj_rreq);
	}

	/* zijin PG234BS v74（单行为变量）：USB3 PIPE 时钟链强制点亮。
	 * SS PHY（qcom,usb-ssphy-qmp-dp-combo）在 6.12 无驱动绑定 ⟹ pipe_clk 源死；
	 * GCC pipe 源 mux@0xf060[1:0] 选 2=bi_tcxo(19.2MHz) 即可给 DWC3 一个真实时钟，
	 * 再打开门控 0xf05c bit0。本轮验证"DWC3 pipe 时钟停摆导致设备控制器 FSM 不起跑"。 */
	if (zj_usb_mmio_on) {
		void __iomem *zj_gcc = ioremap(0x10f000UL, 0x1000);

		if (zj_gcc) {
			u32 zj_mux0 = readl(zj_gcc + 0x060);
			u32 zj_gate0 = readl(zj_gcc + 0x05c);
			u32 zj_mux1, zj_gate1;

			/* zijin PG234DA v108：恢复 v74 的"借 XO"确定性源，并保留门控。
			 * 依据（已验证事实）：v74 借 XO 时命令矩阵 35/35 成功；v83 改回真实
			 * wrapper 源后，run1(v106) 实测 cfg_to=4/cfg_ok=0（命令全超时）——
			 * 即命令引擎能否工作与 pipe 时钟源是否真的在跑强相关。
			 * 待验证：本轮期望命令矩阵回到 0 超时 / 4 成功。 */
			writel((zj_mux0 & ~0x3UL) | 0x2UL, zj_gcc + 0x060);
			writel(zj_gate0 | 0x1UL, zj_gcc + 0x05c);
			zj_mux1 = readl(zj_gcc + 0x060);
			zj_gate1 = readl(zj_gcc + 0x05c);
			iounmap(zj_gcc);
			zj_slot_kv(419, (unsigned long)zj_mux0);
			zj_slot_kv(420, (unsigned long)zj_mux1);
			zj_slot_kv(421, (unsigned long)zj_gate0);
			zj_slot_kv(422, (unsigned long)zj_gate1);
			dev_info(dev, "zj-usb v74 pipeclk mux=0x%x->0x%x gate=0x%x->0x%x\n",
				 zj_mux0, zj_mux1, zj_gate0, zj_gate1);
		}
	}

	return 0;
}

static int dwc3_qcom_of_register_core(struct platform_device *pdev)
{
	struct dwc3_qcom	*qcom = platform_get_drvdata(pdev);
	struct device_node	*np = pdev->dev.of_node;
	struct device		*dev = &pdev->dev;
	int			ret;

	struct device_node *dwc3_np __free(device_node) = of_get_compatible_child(np,
										  "snps,dwc3");
	if (!dwc3_np) {
		dev_err(dev, "failed to find dwc3 core child\n");
		return -ENODEV;
	}

	ret = of_platform_populate(np, NULL, NULL, dev);
	if (ret) {
		dev_err(dev, "failed to register dwc3 core - %d\n", ret);
		return ret;
	}

	qcom->dwc3 = of_find_device_by_node(dwc3_np);
	if (!qcom->dwc3) {
		ret = -ENODEV;
		dev_err(dev, "failed to get dwc3 platform device\n");
		of_platform_depopulate(dev);
	}

	return ret;
}

/*
 * zijin v288：三段裸 MMIO 访问（GDSC / UTMI-as-PIPE / VBUS）的总开关。
 *
 * 【为什么默认 0】v287 实测 deferred probe 卡在 `ssusb@a600000`（dwc3），
 *   该 probe 里的三段 `ioremap()+readl()/writel()` 直读未被 claim 的 MMIO，
 *   与 v149 实测「readl(0x17c10000) 把 CPU 静默挂死」同型。
 *   关掉后 dwc3 probe 能走完 ⟹ deferred probe 不卡 ⟹ 排在后面的设备
 *   （含 UFS 存储）能 probe ⟹ 用户态有机会起来。
 *
 * 【怎么用】v289 起一次只开一段（改成 1/2/3 三个档位），用 0x10C00 区的
 *   步号判据（41-46）定位到底哪一段是元凶，再单独修那一段。
 */
extern void zj_live(unsigned int i, unsigned long v);

static int dwc3_qcom_probe(struct platform_device *pdev)
{
	struct device_node	*np = pdev->dev.of_node;
	struct device		*dev = &pdev->dev;
	struct dwc3_qcom	*qcom;
	int			ret, i;
	bool			ignore_pipe_clk;
	bool			wakeup_source;

	/*
	 * ═══ zijin v297：dwc3 probe 直接快速失败，先把系统救活 ═══
	 *
	 * 【v296 实测（判据在 0x10C00 独立区，哨兵 0x5A17E286 有效）】
	 *   [9]  = 0x6F000010 = **UFS 步号 16** ⟹ `ufshcd_pltfrm_init()` **全部完成**
	 *          ⟹ **★ UFS 存储控制器修好了**（v294 卡在 ufshcd_init、v295 卡在
	 *            ufshcd_hba_init 之后、v296 跑完）—— 存储可用是 vold 挂 /data
	 *            的前提，也是桌面的前提。
	 *   [12] = 'a600000.'  ⟹ **卡点回到 dwc3**（v288 的 `zj_usb_mmio_on`
	 *          门控只关掉了三段裸 MMIO，**不够** —— 还有别的卡点）。
	 *   [13] = 58           ⟹ 前 58 个设备完成，卡在第 59 个。
	 *   [14] = 0x4B490271   ⟹ 内核走到 `kernel_init_freeable()` 返回。
	 *
	 * 【本轮取舍】与 v287 对 GMU 的处理一致：让 dwc3 probe 立即返回 -ENODEV，
	 *   不阻塞 deferred probe work ⟹ 队列能跑完 ⟹ 系统能活 ⟹
	 *   **vold 有存储可用，/data 有机会挂上，zygote/桌面有机会起来**。
	 *   代价：本轮 **USB 不可用**（adb 不通）。USB 单独一条线后面攻
	 *   （v296 已证明卡点在三段裸 MMIO 之外，需继续定位）。
	 *
	 * 【为什么不继续查 dwc3 卡点】已连续 13 轮（v284~v296），每轮 10 分钟。
	 *   UFS 刚修好、存储刚可用，这是离"进桌面"最近的一次 —— 先把系统救活
	 *   拿到用户态（v288 已证明：deferred probe 跑完时 init 存活、266 进程、
	 *   HAL 全起），再回头攻 USB。
	 */
	{
		extern void zj_v286(unsigned int i, unsigned long v);

		zj_v286(9, 0x6E0000F0UL);	/* 步号 240：dwc3 probe 入口（v373 恢复完整 probe） */
		zj_live(30, 0x10000UL + 1UL);	/* v373: 进入 dwc3_qcom_probe */
	}

	qcom = devm_kzalloc(&pdev->dev, sizeof(*qcom), GFP_KERNEL);
	if (!qcom)
		return -ENOMEM;

	platform_set_drvdata(pdev, qcom);
	qcom->dev = &pdev->dev;

	/*
	 * ═══ zijin v288：dwc3 probe 卡死 = v144 起 adb 不通的根因 ═══
	 *
	 * 【v287 实测（判据在 0x10C00 独立区，哨兵 0x5A17E286 有效）】
	 *   [9]/[10] = gmu 步号 31 / -19(-ENODEV)  ⟹ v287 的 GMU 快速失败**生效**
	 *   [13]     = 0xDD00003A = **58**         ⟹ deferred probe 从 50 推进到 58
	 *   [12]     = 'a600000.'                  ⟹ **卡在新的设备 `ssusb@a600000`**
	 *   [1]~[8]  = 全 0                        ⟹ 进程普查 work 仍未跑 ⟹ 系统仍死
	 *
	 * 【`ssusb@a600000` 是什么】5.4 真机 DT 实测：`compatible = "qcom,dwc-usb3-msm"`
	 *   ⟹ **dwc3 USB 控制器**（本文件 `dwc3_qcom_of_match[]` 处理它）。
	 *   ⟹ **这就是 v144 起 adb 一直不通的根因**：dwc3 的 probe 同样会卡死，
	 *     而它排在 GMU 后面 —— v287 之前被 GMU 挡着，一直看不到。
	 *
	 * 【为什么会卡】本函数里有**三段裸 MMIO 访问**（v88/v89/v115 加的）：
	 *   ① `ioremap(0x10f000)` + readl/writel  ← GCC 的 USB30_PRIM_GDSC
	 *   ② `ioremap(0xa6f8800)` + readl/writel ← QSCRATCH GENERAL_CFG（UTMI-as-PIPE）
	 *   ③ `ioremap(0xa6f8800)` + readl/writel ← QSCRATCH HS_PHY_CTRL（VBUS_VALID）
	 *   全部是**绕过 regulator/clock 框架直读未被 claim 的 MMIO**，
	 *   与 memory 里 v149 实测「readl(0x17c10000) 把 CPU 静默挂死（心跳只跑
	 *   1 次、无 abort 无 panic）」完全同型 —— 也解释了 v286 实测的
	 *   「内核走到 run_init_process 后 2 秒内整个 workqueue 停摆」。
	 *
	 * 【本轮取舍】先救系统：三段 MMIO 全部用 `zj_usb_mmio_on` 门控（默认关），
	 *   每段留一个步号判据。dwc3 probe 能走完 ⟹ deferred probe 不卡 ⟹
	 *   排在后面的设备（**含 UFS 存储**）能 probe ⟹ 用户态有机会起来。
	 *   代价：本轮 USB 不可用（与 v252 基线同状态）。
	 *   v289 再用「一次只开一段」的方式定位到底哪段是元凶。
	 */
	{
		extern void zj_v286(unsigned int i, unsigned long v);

		zj_v286(9, 0x6E000028UL);	/* 步号 40：dwc3_qcom_probe() 入口 */
	}

	/* zijin PG234DG v115：显式打开 USB3 GDSC（USB3 电源域）。
	 * 依据：5.4 vendor 用 devm_regulator_get(dev,"USB3_GDSC")+regulator_enable 抱住它
	 * （DT 里 ssusb 节点有 USB3_GDSC-supply = <&gcc_usb30_prim_gdsc>）；6.12 glue 完全没处理。
	 * GDSC 节点 qcom,gdsc@10f004 非 votable ⟹ SW_COLLAPSE=bit0，清零=开。
	 * v114 实测：pipe 时钟寄存器启动后被清成 0、写不进去 ⟹ 与电源域塌陷一致。
	 * v288：默认关闭（裸 readl 未 claim 的 MMIO 会挂死 CPU，v287 实测卡在 dwc3）。 */
	{
		extern void zj_v286(unsigned int i, unsigned long v);
		void __iomem *zg;
		extern void zj_slot_kv(unsigned long i, unsigned long v);

		zj_v286(9, 0x6E000029UL);	/* 步号 41：到 GDSC 段 */
		if (zj_usb_mmio_on) {
			zg = ioremap(0x10f000UL, 0x1000);
			if (zg) {
				u32 zv = readl(zg + 0x004);

				writel(zv & ~0x1UL, zg + 0x004);
				usleep_range(20, 100);
				zj_slot_kv(307, (unsigned long)zv);
				zj_slot_kv(308, (unsigned long)readl(zg + 0x004));
				dev_info(&pdev->dev, "zj-usb v115 usb3-gdsc 0x%x -> 0x%x\n",
					 zv, readl(zg + 0x004));
				iounmap(zg);
			}
		}
		zj_v286(9, 0x6E00002AUL);	/* 步号 42：GDSC 段结束（跳过则立即到此） */
	}

	qcom->resets = devm_reset_control_array_get_optional_exclusive(dev);
	if (IS_ERR(qcom->resets)) {
		return dev_err_probe(&pdev->dev, PTR_ERR(qcom->resets),
				     "failed to get resets\n");
	}

	zj_live(31, 0x10000UL + 1UL);
	ret = dwc3_qcom_clk_init(qcom, of_clk_get_parent_count(np));
	if (ret) {
		dev_err_probe(dev, ret, "failed to get clocks\n");
		return ret;
	}

	zj_live(32, 0x10000UL + (unsigned long)(long)ret);
	/* zijin PG234DD v111：复位挪到时钟开启之后，对齐 5.4 vendor 的
	 * dwc3_msm_link_clk_reset()（先开时钟 → assert → deassert → 时钟保持）。
	 * 6.12 上游原本在时钟还没开时就打复位，复位可能没真正传播到核内部
	 * （已观测：部分启动里命令引擎从第一条命令起就挂死、GDBGBMU=0）。 */
	ret = reset_control_assert(qcom->resets);
	if (ret) {
		dev_err(&pdev->dev, "failed to assert resets, err=%d\n", ret);
		goto clk_disable;
	}

	zj_live(33, 0x10000UL + (unsigned long)(long)ret);
	usleep_range(100, 2000);

	ret = reset_control_deassert(qcom->resets);
	if (ret) {
		dev_err(&pdev->dev, "failed to deassert resets, err=%d\n", ret);
		goto clk_disable;
	}

	zj_live(34, 0x10000UL + (unsigned long)(long)ret);
	usleep_range(1000, 2000);
	qcom->qscratch_base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(qcom->qscratch_base)) {
		ret = PTR_ERR(qcom->qscratch_base);
		goto clk_disable;
	}

	{
		struct resource *res = platform_get_resource(pdev, IORESOURCE_MEM, 0);

		/* The downstream DT supplies the whole controller instead of
		 * a standalone QSCRATCH resource. Keep the devm mapping intact.
		 */
		if (res && res->start == 0x0a600000 &&
		    of_device_is_compatible(np, "qcom,dwc-usb3-msm") &&
		    of_property_match_string(np, "reg-names", "core_base") == 0) {
			if (resource_size(res) < SDM845_QSCRATCH_BASE_OFFSET +
						 SDM845_QSCRATCH_SIZE) {
				ret = -EINVAL;
				goto clk_disable;
			}
			qcom->qscratch_base += SDM845_QSCRATCH_BASE_OFFSET;
			zj_qs_resource(res->start + SDM845_QSCRATCH_BASE_OFFSET,
				       SDM845_QSCRATCH_SIZE);
		} else if (res && res->end <= U32_MAX) {
			zj_qs_resource(res->start, resource_size(res));
		}
	}
	zj_live(35, 0x10000UL + 1UL);
	ret = dwc3_qcom_setup_irq(pdev);
	if (ret) {
		dev_err(dev, "failed to setup IRQs, err=%d\n", ret);
		goto clk_disable;
	}

	/*
	 * Disable pipe_clk requirement if specified. Used when dwc3
	 * operates without SSPHY and only HS/FS/LS modes are supported.
	 */
	zj_live(36, 0x10000UL + (unsigned long)(long)ret);
	ignore_pipe_clk = device_property_read_bool(dev,
				"qcom,select-utmi-as-pipe-clk");
	if (ignore_pipe_clk)
		dwc3_qcom_select_utmi_clk(qcom);

	/* zijin PG234CG v88：本机只跑 HS（maximum_speed=high），且 SS PHY 的 pipe 时钟
	 * 并不真正可用 —— 按 5.4 下游 dwc3-msm.c:2723（"controller working without
	 * ssphy, only HS/FS supported" 分支）的做法，把 UTMI 时钟选作 PIPE 时钟：
	 *   GENERAL_CFG |= PIPE_UTMI_CLK_DIS; 延时; | PIPE_UTMI_CLK_SEL|PIPE3_PHYSTATUS_SW;
	 *   延时; &= ~PIPE_UTMI_CLK_DIS;
	 * 注意地址：下游 QSCRATCH_REG_OFFSET=0xF8800（相对 core_base），GENERAL_CFG=+0x08；
	 * 6.12 上游把 qscratch 当成 reg[0] 开头，对这个 DT 是错的，故这里直接 ioremap。
	 * v288：默认关闭（裸 MMIO 会挂死 CPU，v287 实测 dwc3 probe 卡死）。 */
	{
		extern void zj_v286(unsigned int i, unsigned long v);

		zj_v286(9, 0x6E00002BUL);	/* 步号 43：到 UTMI-as-PIPE 段 */
		if (zj_usb_mmio_on) {
			void __iomem *zj_qs = ioremap(0xa6f8800UL, 0x1000);

			if (zj_qs) {
				u32 zv = readl(zj_qs + 0x08);

				writel(zv | (1u << 8), zj_qs + 0x08);		/* PIPE_UTMI_CLK_DIS */
				usleep_range(2, 5);
				zv = readl(zj_qs + 0x08);
				writel(zv | 0x1 | 0x8, zj_qs + 0x08);		/* SEL | PHYSTATUS_SW */
				usleep_range(2, 5);
				zv = readl(zj_qs + 0x08);
				writel(zv & ~(1u << 8), zj_qs + 0x08);		/* clear DIS */
				dev_info(dev, "zj-usb v88 utmi-pipe gen_cfg=0x%x\n",
					 readl(zj_qs + 0x08));
				{
					extern void zj_slot_kv(unsigned long i, unsigned long v);

					zj_slot_kv(425, (unsigned long)readl(zj_qs + 0x08));
				}
				iounmap(zj_qs);
			}
		}
		zj_v286(9, 0x6E00002CUL);	/* 步号 44：UTMI-as-PIPE 段结束 */
	}

	/* zijin PG234CH v89：断言 VBUS_VALID + SW_SESSVLD_SEL。
	 * 下游 dwc3-msm.c:5547 dwc3_override_vbus_status() 把 VBUS 状态写进
	 * QSCRATCH HS_PHY_CTRL_REG(0x10) 的 UTMI_OTG_VBUS_VALID(BIT20)；
	 * 6.12 无 charger/extcon 驱动，这个位从没人设 ⟹ 核认为无 VBUS ⟹ 不连接、不应答。
	 * 同时置 SW_SESSVLD_SEL(BIT28)（软件会话有效选择）。
	 * v288：默认关闭（同上）。 */
	{
		extern void zj_v286(unsigned int i, unsigned long v);

		zj_v286(9, 0x6E00002DUL);	/* 步号 45：到 VBUS 段 */
		if (zj_usb_mmio_on) {
			void __iomem *zj_qh = ioremap(0xa6f8800UL, 0x1000);

			if (zj_qh) {
				u32 zv = readl(zj_qh + 0x10);

				writel(zv | (1u << 20) | (1u << 28), zj_qh + 0x10);
				dev_info(dev, "zj-usb v89 vbus hs_phy_ctrl=0x%x\n",
					 readl(zj_qh + 0x10));
				{
					extern void zj_slot_kv(unsigned long i, unsigned long v);

					zj_slot_kv(426, (unsigned long)readl(zj_qh + 0x10));
				}
				iounmap(zj_qh);
			}
		}
		zj_v286(9, 0x6E00002EUL);	/* 步号 46：VBUS 段结束 */
	}

	{
		extern void zj_v286(unsigned int i, unsigned long v);

		zj_v286(9, 0x6E00002FUL);	/* 步号 47：三段 MMIO 全过，进 of_register_core */
	}

	zj_live(37, 0x10000UL + 1UL);
	ret = dwc3_qcom_of_register_core(pdev);
	if (ret) {
		dev_err(dev, "failed to register DWC3 Core, err=%d\n", ret);
		goto clk_disable;
	}

	zj_live(38, 0x10000UL + (unsigned long)(long)ret);
	ret = dwc3_qcom_interconnect_init(qcom);
	if (ret)
		goto depopulate;

	zj_live(39, 0x10000UL + (unsigned long)(long)ret);
	qcom->mode = usb_get_dr_mode(&qcom->dwc3->dev);

	/* enable vbus override for device mode */
	if (qcom->mode != USB_DR_MODE_HOST)
		dwc3_qcom_vbus_override_enable(qcom, true);

	/* register extcon to override sw_vbus on Vbus change later */
	zj_live(40, 0x10000UL + 1UL);
	ret = dwc3_qcom_register_extcon(qcom);
	if (ret)
		goto interconnect_exit;

	zj_live(41, 0x10000UL + (unsigned long)(long)ret);
	wakeup_source = of_property_read_bool(dev->of_node, "wakeup-source");
	device_init_wakeup(&pdev->dev, wakeup_source);
	device_init_wakeup(&qcom->dwc3->dev, wakeup_source);

	qcom->is_suspended = false;
	pm_runtime_set_active(dev);
	pm_runtime_enable(dev);
	pm_runtime_forbid(dev);

	zj_live(42, 0x10000UL + 1UL);
	dev_info(dev, "zj-usb dwc3-qcom probe ok\n");
	return 0;

interconnect_exit:
	dwc3_qcom_interconnect_exit(qcom);
depopulate:
	of_platform_depopulate(&pdev->dev);
	platform_device_put(qcom->dwc3);
clk_disable:
	for (i = qcom->num_clocks - 1; i >= 0; i--) {
		clk_disable_unprepare(qcom->clks[i]);
		clk_put(qcom->clks[i]);
	}

	dev_warn(dev, "zj-usb dwc3-qcom probe fail ret=%d\n", ret);
	return ret;
}

static void dwc3_qcom_remove(struct platform_device *pdev)
{
	struct dwc3_qcom *qcom = platform_get_drvdata(pdev);
	struct device *dev = &pdev->dev;
	int i;

	of_platform_depopulate(&pdev->dev);
	platform_device_put(qcom->dwc3);

	for (i = qcom->num_clocks - 1; i >= 0; i--) {
		clk_disable_unprepare(qcom->clks[i]);
		clk_put(qcom->clks[i]);
	}
	qcom->num_clocks = 0;

	dwc3_qcom_interconnect_exit(qcom);
	pm_runtime_allow(dev);
	pm_runtime_disable(dev);
}

static int __maybe_unused dwc3_qcom_pm_suspend(struct device *dev)
{
	struct dwc3_qcom *qcom = dev_get_drvdata(dev);
	bool wakeup = device_may_wakeup(dev);
	int ret;

	ret = dwc3_qcom_suspend(qcom, wakeup);
	if (ret)
		return ret;

	qcom->pm_suspended = true;

	return 0;
}

static int __maybe_unused dwc3_qcom_pm_resume(struct device *dev)
{
	struct dwc3_qcom *qcom = dev_get_drvdata(dev);
	bool wakeup = device_may_wakeup(dev);
	int ret;

	ret = dwc3_qcom_resume(qcom, wakeup);
	if (ret)
		return ret;

	qcom->pm_suspended = false;

	return 0;
}

static int __maybe_unused dwc3_qcom_runtime_suspend(struct device *dev)
{
	struct dwc3_qcom *qcom = dev_get_drvdata(dev);

	return dwc3_qcom_suspend(qcom, true);
}

static int __maybe_unused dwc3_qcom_runtime_resume(struct device *dev)
{
	struct dwc3_qcom *qcom = dev_get_drvdata(dev);

	return dwc3_qcom_resume(qcom, true);
}

static const struct dev_pm_ops dwc3_qcom_dev_pm_ops = {
	SET_SYSTEM_SLEEP_PM_OPS(dwc3_qcom_pm_suspend, dwc3_qcom_pm_resume)
	SET_RUNTIME_PM_OPS(dwc3_qcom_runtime_suspend, dwc3_qcom_runtime_resume,
			   NULL)
};

static const struct of_device_id dwc3_qcom_of_match[] = {
	{ .compatible = "qcom,dwc3" },
	{ .compatible = "qcom,dwc-usb3-msm" }, /* zijin bring-up: 下游 DT compatible */
	{ }
};
MODULE_DEVICE_TABLE(of, dwc3_qcom_of_match);

static struct platform_driver dwc3_qcom_driver = {
	.probe		= dwc3_qcom_probe,
	.remove_new	= dwc3_qcom_remove,
	.driver		= {
		.name	= "dwc3-qcom",
		.pm	= &dwc3_qcom_dev_pm_ops,
		.of_match_table	= dwc3_qcom_of_match,
	},
};

module_platform_driver(dwc3_qcom_driver);

MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("DesignWare DWC3 QCOM Glue Driver");
