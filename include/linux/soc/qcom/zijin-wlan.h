/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef ZIJIN_WLAN_H
#define ZIJIN_WLAN_H
#include <linux/of_address.h>
#include <linux/soc/qcom/zijin-edge.h>

/* Resolve only the stock trusted-firmware layout. Never synthesize a CE
 * mapping from IPA IOVA, the WPSS image carveout or another board's DT.
 * No MMIO, IRQ requests, remote boot, or retained device_node references.
 */
struct zj_wlan_resources {
	phandle wpss;
	struct resource msa;
};

/* Stock PIL describes the ready and proxy-unvote signals in a different
 * order from upstream. Validate the named endpoints, not just the count.
 * No IRQ mapping, SMEM allocation or power request is performed here.
 */
static inline int zj_wpss_signals(struct device_node *pil)
{
	static const char * const names[] = {
		"qcom,err-fatal", "qcom,proxy-unvote", "qcom,err-ready",
		"qcom,stop-ack", "qcom,shutdown-ack",
	};
	static const u32 bits[] = { 0, 2, 1, 3, 7 };
	struct device_node *smp, *in, *out, *qmp;
	struct of_phandle_args a;
	bool matches;
	u32 pid;
	int i, rc = -EINVAL;

	if (!pil || !of_device_is_available(pil) ||
	    of_property_count_strings(pil, "interrupt-names") != 6 ||
	    of_count_phandle_with_args(pil, "interrupts-extended", "#interrupt-cells") != 6)
		return -EINVAL;
	smp = of_find_node_by_path("/soc/qcom,smp2p-wpss");
	if (!smp)
		return -ENODEV;
	in = of_get_child_by_name(smp, "slave-kernel");
	out = of_get_child_by_name(smp, "master-kernel");
	qmp = of_find_node_by_path("/soc/qcom,qmp-aop@c300000");
	if (!in || !out || !qmp || !of_device_is_available(smp) ||
	    !of_device_is_available(in) || !of_device_is_available(out) ||
	    !of_device_is_available(qmp) || !of_device_is_compatible(qmp, "qcom,qmp-mbox") ||
	    !of_device_is_compatible(smp, "qcom,smp2p") ||
	    of_property_read_u32(smp, "qcom,remote-pid", &pid) || pid != 13 ||
	    of_property_match_string(pil, "interrupt-names", "qcom,wdog") != 0 ||
	    of_property_match_string(pil, "mbox-names", "wpss-pil") != 0 ||
	    of_property_match_string(pil, "qcom,smem-state-names", "qcom,force-stop") != 0)
		goto done;
	if (of_parse_phandle_with_args(pil, "interrupts-extended", "#interrupt-cells", 0, &a))
		goto done;
	matches = of_device_is_available(a.np) && of_device_is_compatible(a.np, "arm,gic-v3");
	of_node_put(a.np);
	if (!matches || a.args_count != 3 || a.args[0] || a.args[1] != 587 || a.args[2] != 4)
		goto done;
	for (i = 0; i < ARRAY_SIZE(names); i++) {
		int idx = of_property_match_string(pil, "interrupt-names", names[i]);

		if (idx <= 0 || of_parse_phandle_with_args(pil, "interrupts-extended",
							 "#interrupt-cells", idx, &a))
			goto done;
		matches = a.np == in;
		of_node_put(a.np);
		if (!matches || a.args_count != 2 || a.args[0] != bits[i] || a.args[1])
			goto done;
	}
	if (of_parse_phandle_with_args(pil, "qcom,smem-states",
				       "#qcom,smem-state-cells", 0, &a))
		goto done;
	matches = a.np == out;
	of_node_put(a.np);
	if (!matches || a.args_count != 1 || a.args[0])
		goto done;
	if (of_parse_phandle_with_args(pil, "mboxes", "#mbox-cells", 0, &a))
		goto done;
	matches = a.np == qmp;
	of_node_put(a.np);
	if (matches && a.args_count == 1 && !a.args[0])
		rc = 0;
done:
	of_node_put(qmp);
	of_node_put(out);
	of_node_put(in);
	of_node_put(smp);
	return rc;
}

static inline int zj_wlan_resolve(struct device_node *np, struct zj_wlan_resources *out)
{
	struct device_node *pil, *edge, *msa, *fw, *child;
	struct resource image, mem;
	u32 irq[32 * 3], reg[2], sid[3];
	int i, ret = -EINVAL;

	if (!np || !of_device_is_available(np) ||
	    !of_device_is_compatible(np, "qcom,wcn6750"))
		return -ENODEV;
	child = of_get_child_by_name(np, "wifi-firmware");
	if (child) {
		of_node_put(child);
		return -EOPNOTSUPP;
	}
	if (of_property_present(np, "memory-region") ||
	    of_property_present(np, "qcom,rproc") ||
	    of_property_match_string(np, "reg-names", "msi_addr") != 0 ||
	    of_property_read_u32_array(np, "reg", reg, 2) ||
	    reg[0] != 0x17a10040 || reg[1] ||
	    of_property_count_u32_elems(np, "iommus") != 3 ||
	    of_property_read_u32_array(np, "iommus", sid, 3) ||
	    sid[1] != 0x1c00 || sid[2] != 1 ||
	    of_property_count_u32_elems(np, "interrupts") != ARRAY_SIZE(irq) ||
	    of_property_read_u32_array(np, "interrupts", irq, ARRAY_SIZE(irq)) ||
	    of_property_match_string(np, "qcom,smem-state-names", "wlan-smp2p-out") != 0)
		return -EINVAL;
	for (i = 0; i < 32; i++)
		if (irq[3 * i] || irq[3 * i + 1] != 768 + i || irq[3 * i + 2] != 1)
			return -EINVAL;

	pil = of_find_node_by_path("/soc/qcom,wpss@8a00000");
	edge = zj_stock_edge(pil, 13);
	if (!edge || !pil->phandle)
		goto put;
	msa = of_parse_phandle(np, "qcom,wlan-msa-fixed-region", 0);
	fw = of_parse_phandle(pil, "memory-region", 0);
	if (msa && fw && of_property_present(msa, "no-map") &&
	    of_property_present(fw, "no-map") &&
	    !of_address_to_resource(msa, 0, &mem) &&
	    !of_address_to_resource(fw, 0, &image) &&
	    mem.start == 0x80c00000 && resource_size(&mem) == 0xc00000 &&
	    image.start == 0x9ae00000 && resource_size(&image) == 0x1900000) {
		out->wpss = pil->phandle;
		out->msa.start = mem.start;
		out->msa.end = mem.end;
		ret = 0;
	}
	of_node_put(fw);
	of_node_put(msa);
put:
	of_node_put(edge);
	of_node_put(pil);
	return ret;
}
#endif
