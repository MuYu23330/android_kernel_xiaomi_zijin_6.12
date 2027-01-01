/* SPDX-License-Identifier: GPL-2.0-only */
/* PMK8350 RTC only. The vendor daemon owns the epoch correction. */
#include <linux/rtc.h>

/* OBS has a separate per-EE read aperture. IRQ ownership and the RW
 * aperture are not used by this read-only RTC. Reject ambiguous mappings
 * and never retry a denied transaction through another channel.
 */
static int zj_rtc_observer(struct spmi_controller *ctrl)
{
	struct spmi_pmic_arb_bus *bus = spmi_controller_get_drvdata(ctrl);
	struct spmi_pmic_arb *arb = bus->pmic_arb;
	int i, local_hits = 0, mappings = 0, apid;
	bool selected_local = false;

	if (arb->ee || arb->ver_ops != &pmic_arb_v5 || bus->base_apid ||
	    bus->apid_count != 512 || arb->core_size < 0x1100)
		return -EINVAL;
	apid = pmic_arb_ppid_to_apid_v5(bus, 0x61);
	if (apid < 0 || apid >= bus->apid_count || bus->apid_data[apid].ppid != 0x61)
		return -ENXIO;
	/* v5 shares PPIDs across EEs. Validate the arbiter's selection,
	 * never substitute an alternate APID or change the routing table.
	 */
	for (i = 0; i < bus->apid_count; i++) {
		u32 map = readl(arb->core + pmic_arb_apid_map_offset_v5(i));
		u32 owner;

		if (((map >> 8) & PMIC_ARB_PPID_MASK) != 0x61)
			continue;
		owner = SPMI_OWNERSHIP_PERIPH2OWNER(readl(pmic_arb_apid_owner_v2(bus, i)));
		if (bus->apid_data[i].ppid != 0x61 || bus->apid_data[i].write_ee != owner)
			return -ESTALE;
		mappings++;
		if (owner == arb->ee) {
			local_hits++;
			if (i == apid)
				selected_local = true;
		}
	}
	dev_info(&ctrl->dev, "zj-rtc: mappings=%d local=%d\n", mappings, local_hits);
	if (!selected_local)
		return -EACCES;
	if (local_hits != 1)
		return -ENOTUNIQ;
	if (pmic_arb_offset_v5(bus, 0, 0x6146, PMIC_ARB_CHANNEL_OBS) != apid * 0x80 ||
	    pmic_arb_offset_v5(bus, 0, 0x6148, PMIC_ARB_CHANNEL_OBS) != apid * 0x80)
		return -ERANGE;
	return 0;
}

static int zj_rtc_read(struct device *dev, struct rtc_time *tm)
{
	struct spmi_controller *ctrl = zj_gate.backend;
	__le32 data;
	u8 low, control;
	int rc, attempt;

	rc = pmic_arb_read_cmd(ctrl, SPMI_CMD_EXT_READL, 0, 0x6146, &control, 1);
	if (rc)
		return rc;
	if (!(control & BIT(7)))
		return -ENODATA;

	/* As in rtc-pm8xxx, check for a low-byte carry during the read. */
	for (attempt = 0; attempt < 2; attempt++) {
		rc = pmic_arb_read_cmd(ctrl, SPMI_CMD_EXT_READL, 0, 0x6148,
				       (u8 *)&data, sizeof(data));
		if (rc)
			return rc;
		rc = pmic_arb_read_cmd(ctrl, SPMI_CMD_EXT_READL, 0, 0x6148, &low, 1);
		if (rc)
			return rc;
		if (low >= (u8)le32_to_cpu(data)) {
			rtc_time64_to_tm(le32_to_cpu(data), tm);
			return 0;
		}
	}
	return -EAGAIN;
}

static const struct rtc_class_ops zj_rtc_ops = {
	.read_time = zj_rtc_read,
};

static int zj_rtc_init(struct device *dev, struct spmi_controller *ctrl)
{
	struct device_node *pmic, *node;
	struct rtc_device *rtc;
	struct rtc_time tm;
	u32 reg[2];
	int rc = -ENODEV;

	pmic = of_find_node_by_path("/soc/qcom,spmi@c440000/qcom,pmk8350@0");
	if (!pmic)
		return rc;
	node = of_get_child_by_name(pmic, "rtc");
	if (pmic->parent == dev->of_node && node &&
	    of_device_is_available(pmic) && of_device_is_available(node) &&
	    of_device_is_compatible(pmic, "qcom,spmi-pmic") &&
	    of_device_is_compatible(node, "qcom,pmk8350-rtc") &&
	    of_property_count_u32_elems(pmic, "reg") == 2 &&
	    !of_property_read_u32_array(pmic, "reg", reg, 2) && !reg[0] && !reg[1] &&
	    of_property_count_u32_elems(node, "reg") == 2 &&
	    !of_property_read_u32_array(node, "reg", reg, 2) &&
	    reg[0] == 0x6100 && reg[1] == 0x6200)
		rc = 0;
	of_node_put(node);
	of_node_put(pmic);
	if (rc)
		return rc;
	rc = zj_rtc_observer(ctrl);
	dev_info(dev, "zj-rtc: observer map rc=%d\n", rc);
	if (rc)
		return rc;
	rc = zj_rtc_read(dev, &tm);
	dev_info(dev, "zj-rtc: initial read rc=%d\n", rc);
	if (rc)
		return rc;
	rtc = devm_rtc_allocate_device(dev);
	if (IS_ERR(rtc))
		return PTR_ERR(rtc);
	rtc->ops = &zj_rtc_ops;
	rtc->range_max = U32_MAX;
	clear_bit(RTC_FEATURE_UPDATE_INTERRUPT, rtc->features);
	return devm_rtc_register_device(rtc);
}
