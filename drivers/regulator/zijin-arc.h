/* SPDX-License-Identifier: GPL-2.0-only */
/* Included only by the zijin regulator shim. Selectors index the ARC LUT,
 * not microvolts. Keep the vendor proxy floor until all users are ported.
 */
struct zj_arc {
	struct mutex lock;
	unsigned int levels[16], count, floor;
	unsigned int normal, ao;
	bool failed;
};

static int zj_arc_commit(struct zj_vrm_rail *rail, unsigned int corner)
{
	struct zj_arc *arc = rail->arc;
	unsigned int normal, ao;
	struct tcs_cmd cmd = { .addr = rail->vrm_addr, .wait = 1 };
	int ret;

	if (!corner || corner >= arc->count ||
	    (!rail->arc_peer && corner < arc->floor))
		return -EINVAL;
	if (!rail->dev->parent || !dev_get_drvdata(rail->dev->parent))
		return -ENODEV;

	guard(mutex)(&arc->lock);
	if (arc->failed)
		return -EIO;
	normal = rail->arc_peer ? arc->normal : corner;
	ao = rail->arc_peer ? corner : arc->ao;
	/* rpmh.c caches ACTIVE as WAKE too. SLEEP is the normal vote only.
	 * Do not cache a lower sleep vote before active is acknowledged.
	 */
	cmd.data = max(normal, ao);
	ret = rpmh_write(rail->dev, RPMH_ACTIVE_ONLY_STATE, &cmd, 1);
	if (!ret) {
		cmd.data = normal;
		ret = rpmh_write(rail->dev, RPMH_SLEEP_STATE, &cmd, 1);
	}
	if (ret) {
		/* A timeout can leave the controller's state indeterminate.
		 * Never attempt a blind rollback of shared CX/MX to zero.
		 */
		arc->failed = true;
		dev_err(rail->dev, "zj-arc: %s vote failed rc=%d\n", rail->res_name, ret);
		return ret;
	}
	arc->normal = normal;
	arc->ao = ao;
	rail->uv = arc->levels[corner];
	dev_info(rail->dev, "zj-arc: %s active=%u sleep=%u\n",
		 rail->res_name, max(normal, ao), normal);
	return 0;
}

static int zj_arc_set(struct regulator_dev *rdev, unsigned int sel)
{
	return zj_arc_commit(zj_rdev_rail(rdev), sel);
}

static const struct regulator_ops zj_arc_ops = {
	.is_enabled = zj_vrm_is_enabled,
	.get_voltage = zj_vrm_get_voltage,
	.list_voltage = regulator_list_voltage_table,
	.set_voltage_sel = zj_arc_set,
	.set_load = zj_vrm_set_load,
};

static bool zj_arc_lut(struct zj_arc *arc, const u8 *buf, size_t len, bool cx)
{
	unsigned int i, level;

	if (len != sizeof(arc->levels) / 2 || get_unaligned_le16(buf))
		return false;
	arc->count = 1;
	for (i = 1; i < len / 2; i++) {
		level = get_unaligned_le16(buf + 2 * i);
		if (!level)
			continue;
		if (i != arc->count || level <= arc->levels[i - 1])
			return false;
		arc->levels[i] = level;
		arc->count++;
		if (level == 384)
			arc->floor = i;
	}
	return arc->levels[1] == 16 && arc->floor == (cx ? 6 : 8) &&
		arc->count == (cx ? 8 : 11) && arc->levels[arc->count - 1] == (cx ? 416 : 432);
}

static struct zj_arc *zj_arc_init(struct platform_device *pdev,
				  const char *res, u32 addr)
{
	struct device_node *parent = pdev->dev.of_node;
	struct device_node *pil __free(device_node) = NULL;
	struct device_node *normal __free(device_node) = NULL;
	struct zj_arc *arc;
	const char *model;
	const u8 *buf;
	size_t len;
	bool cx;
	unsigned int seen = 0;

	if (!IS_ENABLED(CONFIG_ZIJIN_RESTART_ONLY) || !res ||
	    (strcmp(res, "cx.lvl") && strcmp(res, "mx.lvl")) ||
	    !of_device_is_compatible(parent, "qcom,rpmh-arc-regulator") ||
	    of_property_read_string(of_root, "model", &model) ||
	    strcmp(model, "zijin based Qualcomm Technologies, Inc. SM7325"))
		return NULL;
	cx = !strcmp(res, "cx.lvl");
	pil = of_find_node_by_path("/soc/qcom,wpss@8a00000");
	if (!pil || !of_device_is_available(pil) ||
	    !of_device_is_compatible(pil, "qcom,pil-tz-generic") ||
	    !pdev->dev.parent || !dev_get_drvdata(pdev->dev.parent) ||
	    cmd_db_ready() || cmd_db_read_slave_id(res) != CMD_DB_HW_ARC ||
	    addr != (cx ? 0x30000 : 0x30010))
		goto fallback;
	normal = of_parse_phandle(pil, cx ? "vdd_cx-supply" : "vdd_mx-supply", 0);
	if (!normal || normal->parent != parent)
		goto fallback;
	for_each_available_child_of_node_scoped(parent, child) {
		bool ao = child != normal;
		const char *name, *expected;
		u32 set, init, low, high, proxy[2];

		expected = cx ? (ao ? "pm8350c_s2_level_ao" : "pm8350c_s2_level") :
				(ao ? "pm8350c_s10_level_ao" : "pm8350c_s10_level");
		if ((seen & BIT(ao)) || of_property_read_string(child, "regulator-name", &name) ||
		    strcmp(name, expected) ||
		    of_property_read_u32(child, "qcom,set", &set) || set != (ao ? 1 : 3) ||
		    of_property_read_u32(child, "qcom,init-voltage-level", &init) ||
		    init != (ao ? 16 : 384) ||
		    of_property_read_u32(child, "regulator-min-microvolt", &low) || low != 16 ||
		    of_property_read_u32(child, "regulator-max-microvolt", &high) || high != 65535)
			goto fallback;
		if (!ao && (!of_property_read_bool(child, "qcom,proxy-consumer-enable") ||
			    of_property_read_u32_array(child, "qcom,proxy-consumer-voltage", proxy, 2) ||
			    proxy[0] != 384 || proxy[1] != 65535))
			goto fallback;
		seen |= BIT(ao);
	}
	if (seen != 3)
		goto fallback;
	buf = cmd_db_read_aux_data(res, &len);
	if (IS_ERR_OR_NULL(buf))
		goto fallback;
	arc = devm_kzalloc(&pdev->dev, sizeof(*arc), GFP_KERNEL);
	if (!arc)
		return ERR_PTR(-ENOMEM);
	if (!zj_arc_lut(arc, buf, len, cx))
		goto fallback;
	mutex_init(&arc->lock);
	arc->normal = arc->floor;
	arc->ao = 1;
	dev_info(&pdev->dev, "zj-arc: %s ready floor=%u count=%u\n",
		 res, arc->floor, arc->count);
	return arc;
fallback:
	dev_warn(&pdev->dev, "zj-arc: %s validation failed, retaining fixed shim\n", res);
	return NULL;
}

static void zj_arc_attach(struct zj_vrm_rail *rail, struct device_node *node,
			  struct zj_arc *arc)
{
	u32 set;

	if (of_property_read_u32(node, "qcom,set", &set))
		return;
	rail->arc = arc;
	rail->arc_peer = set == 1;
	rail->desc.ops = &zj_arc_ops;
	rail->desc.n_voltages = arc->count;
	rail->desc.volt_table = arc->levels;
	rail->init_data.constraints.min_uV = rail->arc_peer ? 16 : 384;
	rail->init_data.constraints.max_uV = arc->levels[arc->count - 1];
	rail->init_data.constraints.valid_ops_mask = REGULATOR_CHANGE_VOLTAGE;
	/* No enable callback or apply_uV: registration itself must not vote. */
	rail->uv = rail->init_data.constraints.min_uV;
}
