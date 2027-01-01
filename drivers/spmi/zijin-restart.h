/* SPDX-License-Identifier: GPL-2.0-only */
/* Built into the PMIC arbiter only for the zijin review configuration. */
#include <linux/debugfs.h>
#include <linux/input.h>
#include <linux/nvmem-consumer.h>
#include <linux/nvmem-provider.h>
#include <linux/reboot.h>
#include <linux/seq_file.h>
#include "restart-target.h"
#include "restart-window.h"

extern bool zj_restart_graph_ok(struct device_node *arb);
extern void zj_restart_result(u8 target, int rc);
extern void zj_restart_history(struct seq_file *s);

static struct zj_window zj_gate;
static struct nvmem_device *zj_provider;
static int zj_probe_rc = -ENODEV;
static u8 zj_initial;

static int zj_mapping(struct spmi_pmic_arb_bus *bus)
{
	struct spmi_pmic_arb *arb = bus->pmic_arb;
	int i, hits = 0;

	if (readl(arb->core) != 0x50020000 ||
	    (readl(arb->core + PMIC_ARB_FEATURES) & PMIC_ARB_FEATURES_PERIPH_MASK) != 512)
		return -ENODEV;
	for (i = 0; i < 512; i++) {
		u32 map = readl(arb->core + pmic_arb_apid_map_offset_v5(i));

		if (((map >> 8) & PMIC_ARB_PPID_MASK) != 0x71)
			continue;
		if (i != 105 || !PMIC_ARB_CHAN_IS_IRQ_OWNER(map) ||
		    SPMI_OWNERSHIP_PERIPH2OWNER(readl(pmic_arb_apid_owner_v2(bus, i))))
			return -EPERM;
		hits++;
	}
	return hits == 1 ? 0 : -ENODEV;
}

static int zj_read_reason(void *ctrl, u8 *raw)
{
	return pmic_arb_read_cmd(ctrl, SPMI_CMD_EXT_READL, 0, 0x7148, raw, 1);
}

static int zj_write_reason(void *ctrl, u8 raw)
{
	if ((raw >> 1) != 2 && (raw >> 1) != 0x20)
		return -EINVAL;
	return pmic_arb_write_cmd(ctrl, SPMI_CMD_EXT_WRITEL, 0, 0x7148, &raw, 1);
}

static int zj_check_bus(struct spmi_controller *ctrl)
{
	struct spmi_pmic_arb_bus *bus = spmi_controller_get_drvdata(ctrl);
	u8 units;
	int rc = zj_mapping(bus);

	if (rc)
		return rc;
	rc = pmic_arb_read_cmd(ctrl, SPMI_CMD_EXT_READL, 0, 0x7144, &units, 1);
	if (rc)
		return rc;
	return units == 4 ? 0 : -ERANGE;
}

static int zj_notify(struct notifier_block *nb, unsigned long event, void *data)
{
	u8 target;
	int rc;

	if (!zj_target(event, data, &target))
		return NOTIFY_DONE;
	rc = zj_check_bus(zj_gate.backend);
	if (!rc)
		rc = zj_window_run(&zj_gate, zj_provider, event, data);
	zj_restart_result(target, rc);
	pr_notice("zijin-restart: target=%#x verify_rc=%d\n", target, rc);
	return NOTIFY_DONE;
}

static struct notifier_block zj_nb = { .priority = 255, .notifier_call = zj_notify };

static int zj_state_show(struct seq_file *s, void *unused)
{
	int rc = smp_load_acquire(&zj_probe_rc);

	seq_printf(s, "v=445 ready=%u rc=%d", !rc, rc);
	if (!rc)
		seq_printf(s, " apid=105 initial=%#x bit0=%u", zj_initial >> 1, zj_initial & 1);
	seq_putc(s, '\n');
	zj_restart_history(s);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(zj_state);

static int __init zj_state_init(void)
{
	debugfs_create_file("zijin_reboot", 0400, NULL, NULL, &zj_state_fops);
	return 0;
}
late_initcall(zj_state_init);

static void zj_drop_parent(void *parent)
{
	root_device_unregister(parent);
}

static int zj_setup(struct platform_device *pdev)
{
	static const struct {
		const char *name;
		resource_size_t start, size;
	} regions[] = {
		{ "core", 0xc440000, 0x1100 }, { "cnfg", 0xc40a000, 0x26000 },
		{ "obsrvr", 0xe600000, 0x100000 }, { "chnls", 0xc600000, 0x2000000 },
	};
	struct device *dev = &pdev->dev;
	struct device_node *np = dev->of_node;
	struct device_node *expected;
	struct nvmem_config cfg = {
		.name = "zijin-restart", .id = NVMEM_DEVID_NONE,
		.priv = &zj_gate, .size = 0x49, .word_size = 1, .stride = 1,
		.root_only = true, .ignore_wp = true,
		.reg_read = zj_window_read, .reg_write = zj_window_write,
	};
	struct spmi_pmic_arb *arb;
	struct spmi_pmic_arb_bus *bus;
	struct spmi_controller *ctrl;
	u32 ee, channel;
	int i, rc;

	expected = of_find_node_by_path("/soc/qcom,spmi@c440000");
	if (!expected)
		return -ENODEV;
	rc = np == expected ? 0 : -ENODEV;
	of_node_put(expected);
	if (rc || !of_machine_is_compatible("qcom,yupik-idp") ||
	    !of_device_is_compatible(np, "qcom,spmi-pmic-arb") ||
	    !of_device_is_available(np) || !zj_restart_graph_ok(np) ||
	    of_property_read_u32(np, "qcom,ee", &ee) || ee ||
	    of_property_read_u32(np, "qcom,channel", &channel) || channel)
		return -ENODEV;
	for (i = 0; i < ARRAY_SIZE(regions); i++) {
		struct resource *r = platform_get_resource_byname(pdev, IORESOURCE_MEM,
								 regions[i].name);
		if (!r || r->start != regions[i].start || resource_size(r) != regions[i].size)
			return -EINVAL;
	}
	arb = devm_kzalloc(dev, sizeof(*arb), GFP_KERNEL);
	if (!arb)
		return -ENOMEM;
	platform_set_drvdata(pdev, arb);
	arb->ver_ops = &pmic_arb_v5;
	arb->core_size = 0x1100;
	arb->core = devm_platform_ioremap_resource_byname(pdev, "core");
	if (IS_ERR(arb->core))
		return PTR_ERR(arb->core);
	rc = pmic_arb_get_core_resources_v2(pdev, arb->core);
	if (rc)
		return rc;
	/* Private controller: never add it to the SPMI bus or install an IRQ. */
	ctrl = devm_spmi_controller_alloc(dev, sizeof(*bus));
	if (IS_ERR(ctrl))
		return PTR_ERR(ctrl);
	bus = spmi_controller_get_drvdata(ctrl);
	bus->pmic_arb = arb;
	bus->spmic = ctrl;
	raw_spin_lock_init(&bus->lock);
	bus->cnfg = devm_platform_ioremap_resource_byname(pdev, "cnfg");
	if (IS_ERR(bus->cnfg))
		return PTR_ERR(bus->cnfg);
	bus->ppid_to_apid = devm_kcalloc(dev, PMIC_ARB_MAX_PPID,
					 sizeof(*bus->ppid_to_apid), GFP_KERNEL);
	bus->apid_data = devm_kcalloc(dev, 512, sizeof(*bus->apid_data), GFP_KERNEL);
	if (!bus->ppid_to_apid || !bus->apid_data)
		return -ENOMEM;
	rc = zj_mapping(bus);
	if (rc)
		return rc;
	rc = pmic_arb_init_apid_v5(bus, 0);
	if (rc)
		return rc;
	if (pmic_arb_offset_v5(bus, 0, 0x7148, PMIC_ARB_CHANNEL_OBS) != 105 * 0x80 ||
	    pmic_arb_offset_v5(bus, 0, 0x7148, PMIC_ARB_CHANNEL_RW) != 105 * 0x10000)
		return -EPERM;
	rc = zj_check_bus(ctrl);
	if (!rc)
		rc = zj_read_reason(ctrl, &zj_initial);
	if (rc)
		return rc;
	zj_gate.backend = ctrl;
	zj_gate.read_byte = zj_read_reason;
	zj_gate.write_byte = zj_write_reason;
	/* Do not publish the arbiter's OF node as an NVMEM supplier. */
	cfg.dev = root_device_register("zijin-restart-private");
	if (IS_ERR(cfg.dev))
		return PTR_ERR(cfg.dev);
	rc = devm_add_action_or_reset(dev, zj_drop_parent, cfg.dev);
	if (rc)
		return rc;
	zj_provider = devm_nvmem_register(dev, &cfg);
	if (IS_ERR(zj_provider))
		return PTR_ERR(zj_provider);
	return devm_register_reboot_notifier(dev, &zj_nb);
}

#if IS_BUILTIN(CONFIG_INPUT)
#include "zijin-keys.h"
#endif
#ifdef CONFIG_ZIJIN_RTC_OBSERVER
#include "zijin-rtc.h"
#endif

static int zj_only_probe(struct platform_device *pdev)
{
	int rc = zj_setup(pdev);

	smp_store_release(&zj_probe_rc, rc);
	dev_info(&pdev->dev, "zijin-restart: restricted probe rc=%d\n", rc);
#if IS_BUILTIN(CONFIG_INPUT)
	if (!rc) {
		int keys = zj_keys_init(&pdev->dev, zj_gate.backend);

		dev_info(&pdev->dev, "zj-keys: observer input rc=%d\n", keys);
	}
#endif
#ifdef CONFIG_ZIJIN_RTC_OBSERVER
	if (!rc) {
		int status = zj_rtc_init(&pdev->dev, zj_gate.backend);

		dev_info(&pdev->dev, "zj-rtc: observer registration rc=%d\n", status);
	}
#endif
	return rc;
}
