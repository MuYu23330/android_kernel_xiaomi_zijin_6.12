// SPDX-License-Identifier: GPL-2.0-only
#include <linux/init.h>
#include <linux/of.h>

/* Before platform population and GPI registration. Only add missing runtime
 * properties; the existing SPI/GPI drivers independently check both domains,
 * channel ownership and clocks. Never alter the bootloader's stored DT.
 */
#if IS_ENABLED(CONFIG_OF_DYNAMIC) && IS_BUILTIN(CONFIG_SPI_QCOM_GENI)
static int __init zj_se13_route(void)
{
	static const char * const names[] = { "qup-core", "qup-config", "qup-memory" };
	static const char * const peers[] = {
		"qcom,yupik-clk_virt", "qcom,yupik-clk_virt",
		"qcom,yupik-gem_noc", "qcom,yupik-cnoc2",
		"qcom,yupik-aggre1_noc", "qcom,yupik-mc_virt",
	};
	u32 paths[] = { 0, 33, 0, 582, 0, 2, 0, 550, 0, 9, 0, 512 };
	struct device_node *spi, *gpi, *tp, *i2c, *p;
	struct of_changeset cs;
	const char *model;
	u32 dmas[12], cells, mask;
	int i, ret = -EINVAL;

	if (of_property_read_string(of_root, "model", &model) ||
	    strcmp(model, "zijin based Qualcomm Technologies, Inc. SM7325") ||
	    !of_machine_is_compatible("qcom,yupik-idp"))
		return 0;
	spi = of_find_node_by_path("/soc/spi@a94000");
	gpi = of_find_node_by_path("/soc/qcom,gpi-dma@a00000");
	tp = of_find_node_by_path("/soc/spi@a94000/xiaomi_k9e_touch@0");
	i2c = of_find_node_by_path("/soc/i2c@a94000");
	if (!spi || !gpi || !tp || !gpi->phandle ||
	    !of_device_is_available(spi) || !of_device_is_available(gpi) ||
	    !of_device_is_available(tp) || (i2c && of_device_is_available(i2c)) ||
	    !of_device_is_compatible(spi, "qcom,spi-geni") ||
	    !of_device_is_compatible(gpi, "qcom,gpi-dma") ||
	    !of_device_is_compatible(tp, "xiaomi,k9e-spi") ||
	    of_property_present(spi, "interconnects") ||
	    of_property_present(spi, "interconnect-names") ||
	    of_property_present(spi, "xiaomi,se13-review-guard") ||
	    of_property_present(gpi, "xiaomi,se13-review-route") ||
	    of_property_read_u32(gpi, "qcom,static-gpii-mask", &mask) || mask != 1 ||
	    of_property_read_u32(gpi, "qcom,gpii-mask", &mask) || mask != 0x1e ||
	    of_property_count_u32_elems(spi, "dmas") != ARRAY_SIZE(dmas) ||
	    of_property_read_u32_array(spi, "dmas", dmas, ARRAY_SIZE(dmas)))
		goto out;
	for (i = 0; i < 2; i++) {
		u32 expected[] = { gpi->phandle, i, 5, 1, 64, 2 };

		if (memcmp(dmas + 6 * i, expected, sizeof(expected)))
			goto out;
	}
	for (i = 0; i < ARRAY_SIZE(peers); i++) {
		p = of_find_compatible_node(NULL, NULL, peers[i]);
		if (p && of_device_is_available(p) &&
		    !of_property_read_u32(p, "#interconnect-cells", &cells) && cells == 1)
			paths[2 * i] = p->phandle;
		of_node_put(p);
		if (!paths[2 * i])
			goto out;
	}
	of_changeset_init(&cs);
	ret = of_changeset_add_prop_string_array(&cs, spi, "interconnect-names",
						  names, ARRAY_SIZE(names));
	if (!ret)
		ret = of_changeset_add_prop_u32_array(&cs, spi, "interconnects",
						       paths, ARRAY_SIZE(paths));
	if (!ret)
		ret = of_changeset_add_prop_bool(&cs, gpi, "xiaomi,se13-review-route");
	if (!ret)
		ret = of_changeset_add_prop_bool(&cs, spi, "xiaomi,se13-review-guard");
	if (!ret)
		ret = of_changeset_apply(&cs);
	of_changeset_destroy(&cs);
out:
	of_node_put(i2c);
	of_node_put(tp);
	of_node_put(gpi);
	of_node_put(spi);
	pr_info("zj-se13: guarded route rc=%d\n", ret);
	return 0;
}
arch_initcall(zj_se13_route);
#endif
