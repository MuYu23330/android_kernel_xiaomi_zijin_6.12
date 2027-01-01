/* SPDX-License-Identifier: GPL-2.0-only */
/* Read-only fallback for the restricted arbiter. No reset, pin or IRQ writes.
 * Polling is for awake input only, not suspend wakeup.
 */
#include <linux/zijin_flight.h>
struct zj_keys {
	struct spmi_controller *ctrl;
	u8 last, stable;
	bool up, up_failed, stopped, armed;
};

static int zj_keys_open(struct input_dev *input)
{
	struct zj_keys *k = input_get_drvdata(input);

	k->last = 0xff;
	k->stable = 0;
	k->armed = false;
	return 0;
}

static bool zj_key_owner(struct spmi_controller *ctrl, u16 ppid, int expected)
{
	struct spmi_pmic_arb_bus *bus = spmi_controller_get_drvdata(ctrl);
	int i, hits = 0, apid = pmic_arb_ppid_to_apid_v5(bus, ppid);

	if (apid < 0 || apid >= bus->apid_count || (expected >= 0 && apid != expected))
		return false;
	for (i = 0; i < bus->apid_count; i++) {
		u32 map = readl(bus->pmic_arb->core + pmic_arb_apid_map_offset_v5(i));

		if (((map >> 8) & PMIC_ARB_PPID_MASK) == ppid)
			hits++;
	}
	return hits == 1 && bus->apid_data[apid].ppid == ppid &&
	       !bus->apid_data[apid].write_ee && !bus->apid_data[apid].irq_ee;
}

static void zj_keys_poll(struct input_dev *input)
{
	struct zj_keys *k = input_get_drvdata(input);
	u8 pon, gpio, state;
	int rc;

	if (k->stopped)
		return;
	rc = pmic_arb_read_cmd(k->ctrl, SPMI_CMD_EXT_READL, 0, 0x1310, &pon, 1);
	if (rc)
		goto stop;
	state = pon & (BIT(7) | BIT(6));
	if (k->up && !k->up_failed) {
		rc = pmic_arb_read_cmd(k->ctrl, SPMI_CMD_EXT_READL, 1, 0x8d10, &gpio, 1);
		if (rc) {
			k->up_failed = true;
			dev_warn(input->dev.parent, "zj-keys: GPIO6 disabled rc=%d\n", rc);
			if (k->stable & BIT(0)) {
				k->stable &= ~BIT(0);
				input_report_key(input, KEY_VOLUMEUP, 0);
				input_sync(input);
			}
		} else if (!(gpio & BIT(0)))
			state |= BIT(0);
	}
	/* Require two idle samples before accepting a press, including when
	 * a boot key was held. Debounce both directions over two polls.
	 */
	if (state != k->last) {
		k->last = state;
		return;
	}
	if (!state)
		k->armed = true;
	if (!k->armed || state == k->stable)
		return;
report:
	if ((k->stable ^ state) & BIT(7))
		zj_flight_mark(ZJM_POWER, !!(state & BIT(7)));
	k->stable = state;
	input_report_key(input, KEY_POWER, !!(state & BIT(7)));
	input_report_key(input, KEY_VOLUMEDOWN, !!(state & BIT(6)));
	if (k->up)
		input_report_key(input, KEY_VOLUMEUP, !!(state & BIT(0)));
	input_sync(input);
	return;
stop:
	/* No retry after a failed transaction. Never leave a key held. */
	k->stopped = true;
	dev_warn(input->dev.parent, "zj-keys: polling stopped rc=%d\n", rc);
	state = 0;
	goto report;
}

static bool zj_volume_up_ready(struct spmi_controller *ctrl)
{
	struct device_node *key __free(device_node) =
		of_find_node_by_path("/soc/gpio_keys/vol_up");
	struct device_node *gpio __free(device_node) = of_find_node_by_path(
		"/soc/qcom,spmi@c440000/qcom,pm7325@1/pinctrl@8800");
	u32 spec[3], code, reg;
	u8 mode, en, value;

	if (!gpio || !key || !of_device_is_available(gpio) || !of_device_is_available(key) ||
	    !of_device_is_compatible(gpio, "qcom,pm7325-gpio") ||
	    of_property_read_u32(gpio, "reg", &reg) || reg != 0x8800 ||
	    of_property_read_u32(key, "linux,code", &code) || code != KEY_VOLUMEUP ||
	    of_property_read_u32_array(key, "gpios", spec, 3) ||
	    spec[0] != gpio->phandle || spec[1] != 6 || spec[2] != 1 ||
	    !zj_key_owner(ctrl, 0x18d, -1))
		return false;
	/* PM7325 GPIO6: require enabled input, idle high. Never configure it. */
	return !pmic_arb_read_cmd(ctrl, SPMI_CMD_EXT_READL, 1, 0x8d46, &en, 1) &&
	       (en & BIT(7)) &&
	       !pmic_arb_read_cmd(ctrl, SPMI_CMD_EXT_READL, 1, 0x8d40, &mode, 1) &&
	       !(mode & 0x73) &&
	       !pmic_arb_read_cmd(ctrl, SPMI_CMD_EXT_READL, 1, 0x8d10, &value, 1) &&
	       (value & BIT(0));
}

static int zj_keys_init(struct device *dev, struct spmi_controller *ctrl)
{
	struct device_node *pon __free(device_node) = of_find_node_by_path(
		"/soc/qcom,spmi@c440000/qcom,pmk8350@0/pon_hlos@1300");
	struct input_dev *input;
	struct zj_keys *k;
	u32 reg, irqs[8];
	const char *model;
	int rc;

	if (of_property_read_string(of_root, "model", &model) || strncmp(model, "zijin ", 6) ||
	    !pon || !of_device_is_available(pon) ||
	    !of_device_is_compatible(pon, "qcom,qpnp-power-on") ||
	    of_property_read_u32(pon, "reg", &reg) || reg != 0x1300 ||
	    of_property_read_u32_array(pon, "interrupts", irqs, 8) ||
	    irqs[0] || irqs[1] != 0x13 || irqs[2] != 7 ||
	    irqs[4] || irqs[5] != 0x13 || irqs[6] != 6 ||
	    !zj_key_owner(ctrl, 0x13, 100))
		return -ENODEV;
	k = devm_kzalloc(dev, sizeof(*k), GFP_KERNEL);
	input = devm_input_allocate_device(dev);
	if (!k || !input)
		return -ENOMEM;
	k->ctrl = ctrl;
	k->last = 0xff;
	k->up = zj_volume_up_ready(ctrl);
	input->name = "qpnp_pon";
	input->open = zj_keys_open;
	input->phys = "qpnp_pon/input0";
	input->id.bustype = BUS_HOST;
	input_set_drvdata(input, k);
	input_set_capability(input, EV_KEY, KEY_POWER);
	input_set_capability(input, EV_KEY, KEY_VOLUMEDOWN);
	if (k->up)
		input_set_capability(input, EV_KEY, KEY_VOLUMEUP);
	dev_info(dev, "zj-keys: PON observer, GPIO6 ready=%d\n", k->up);
	rc = input_setup_polling(input, zj_keys_poll);
	if (rc)
		return rc;
	input_set_poll_interval(input, 16);
	input_set_min_poll_interval(input, 16);
	input_set_max_poll_interval(input, 32);
	return input_register_device(input);
}
