// SPDX-License-Identifier: GPL-2.0-only
/* Stock zijin: QUP0 SE4 is a sibling of its wrapper. ID reads only. */
#include <linux/clk.h>
#include <linux/zijin_flight.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/io.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/soc/qcom/geni-se.h>

static int zj_aw_reset_read(struct geni_se *se, struct device_node *motor)
{
	struct device_node *tlmm __free(device_node) =
		of_find_node_by_path("/soc/pinctrl@f000000");
	struct of_phandle_args spec;
	struct gpio_desc *reset;
	int ret;

	if (!tlmm || of_find_property(motor, "reset-gpios", NULL) ||
	    of_count_phandle_with_args(motor, "reset-gpio", "#gpio-cells") != 1)
		return -EINVAL;
	ret = of_parse_phandle_with_args(motor, "reset-gpio", "#gpio-cells", 0, &spec);
	if (ret)
		return ret;
	if (spec.np != tlmm || spec.args_count != 2 || spec.args[0] != 35 || spec.args[1])
		ret = -EINVAL;
	of_node_put(spec.np);
	if (ret)
		return ret;
	reset = devm_fwnode_gpiod_get_index(se->dev, of_fwnode_handle(motor), "reset",
					    0, GPIOD_ASIS, "zijin-aw-reset");
	if (IS_ERR(reset))
		return PTR_ERR(reset);
	if (gpiod_is_active_low(reset) || gpiod_get_direction(reset) != 1 ||
	    gpiod_get_raw_value_cansleep(reset) != 0)
		return -EBUSY;
	ret = gpiod_direction_output_raw(reset, 0);
	if (ret)
		return ret;
	usleep_range(1000, 2000);
	gpiod_set_raw_value_cansleep(reset, 1);
	usleep_range(3500, 4000);
	ret = gpiod_get_raw_value_cansleep(reset);
	dev_info(se->dev, "zj-haptic: GPIO35 release=%d\n", ret);
	ret = ret == 1 ? zj_aw_identify(se) : -EIO;
	/* ID only. Return to the original pulled-down input even on NACK. */
	gpiod_set_raw_value_cansleep(reset, 0);
	if (gpiod_direction_input(reset))
		return -EIO;
	return ret;
}

static int zj_haptic_check(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *np = dev->of_node;
	struct device_node *motor __free(device_node) =
		of_find_node_by_path("/soc/i2c@990000/awinic_haptic@58");
	struct device_node *wrapper __free(device_node) = NULL;
	struct platform_device *supplier;
	struct clk_bulk_data clocks[] = {
		{ .id = "m-ahb" }, { .id = "s-ahb" }, { .id = "se-clk" },
	};
	struct geni_se se = { .dev = dev };
	struct resource *res;
	const char *model;
	u32 addr, alt, proto, off, tx, rx, width;
	int ret;

	if (!np || !motor || motor->parent != np || !of_device_is_available(motor) ||
	    of_property_read_string(of_root, "model", &model) ||
	    strcmp(model, "zijin based Qualcomm Technologies, Inc. SM7325") ||
	    !of_device_is_compatible(np, "qcom,i2c-geni") ||
	    !of_device_is_compatible(motor, "awinic,awinic_haptic") ||
	    of_property_read_u32(motor, "reg", &addr) || addr != 0x5a ||
	    of_property_read_u32(motor, "aw8622x_i2c_addr", &alt) || alt != 0x58)
		return -ENODEV;
	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res || res->start != 0x990000 || resource_size(res) != 0x4000)
		return -ENODEV;
	wrapper = of_parse_phandle(np, "qcom,wrapper-core", 0);
	if (!wrapper || !of_device_is_available(wrapper) ||
	    !of_device_is_compatible(wrapper, "qcom,qupv3-geni-se"))
		return -ENODEV;
	supplier = of_find_device_by_node(wrapper);
	if (!supplier)
		return -EPROBE_DEFER;
	res = platform_get_resource(supplier, IORESOURCE_MEM, 0);
	if (!res || res->start != 0x9c0000 || resource_size(res) != 0x2000)
		ret = -ENODEV;
	else
		ret = geni_se_link_supplier(&se, &supplier->dev);
	put_device(&supplier->dev);
	if (ret)
		return dev_err_probe(dev, ret, "zj-haptic: wrapper\n");
	se.base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(se.base))
		return PTR_ERR(se.base);
	ret = clk_bulk_get(dev, ARRAY_SIZE(clocks), clocks);
	if (ret)
		return dev_err_probe(dev, ret, "zj-haptic: clocks\n");
	ret = clk_bulk_prepare_enable(ARRAY_SIZE(clocks), clocks);
	if (ret) {
		clk_bulk_put(ARRAY_SIZE(clocks), clocks);
		return dev_err_probe(dev, ret, "zj-haptic: enable\n");
	}
	proto = geni_se_read_proto(&se);
	off = readl(se.base + GENI_IF_DISABLE_RO) & FIFO_IF_DISABLE;
	tx = geni_se_get_tx_fifo_depth(&se);
	rx = geni_se_get_rx_fifo_depth(&se);
	width = geni_se_get_tx_fifo_width(&se);
	dev_info(dev, "zj-haptic: proto=%u fifo_off=%u tx=%u rx=%u width=%u\n",
		 proto, off, tx, rx, width);
	se.clk = clocks[2].clk;
	ret = -EOPNOTSUPP;
	if (proto == GENI_SE_I2C && !off && tx == 16 && rx == 16 && width == 32)
		ret = zj_aw_reset_read(&se, motor);
	zj_flight_mark(ZJM_HAPTIC, ret);
	clk_bulk_disable_unprepare(ARRAY_SIZE(clocks), clocks);
	clk_bulk_put(ARRAY_SIZE(clocks), clocks);
	return ret ? dev_err_probe(dev, ret, "zj-haptic: identify\n") : 0;
}

/* Name match only; never match every vendor I2C bus by compatible. */
static struct platform_driver zj_haptic_driver = {
	.driver = { .name = "990000.i2c" },
	.probe = zj_haptic_check,
};
builtin_platform_driver(zj_haptic_driver);
