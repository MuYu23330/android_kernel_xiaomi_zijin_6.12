/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef ZIJIN_EDGE_H
#define ZIJIN_EDGE_H
#include <linux/of.h>

/* Resolve stock PIL siblings without allocating SMEM or touching a remote.
 * The caller owns one reference on success. Never select modem/CDSP.
 */
static inline struct device_node *zj_stock_edge(struct device_node *pil, u32 pid)
{
	struct device_node *edge, *ipcc;
	const char *model, *name, *str;
	u32 irq[3], mbox[3], pas, remote, client;
	bool ok;

	if (!pil || (pid != 2 && pid != 13) ||
	    of_property_read_string(of_root, "model", &model) ||
	    strcmp(model, "zijin based Qualcomm Technologies, Inc. SM7325") ||
	    !of_device_is_available(pil) ||
	    !of_device_is_compatible(pil, "qcom,pil-tz-generic") ||
	    !of_node_name_eq(pil, pid == 2 ? "qcom,lpass" : "qcom,wpss"))
		return NULL;
	name = pid == 2 ? "adsp" : "wpss";
	client = pid == 2 ? 3 : 24;
	if (of_property_read_u32(pil, "qcom,pas-id", &pas) ||
	    pas != (pid == 2 ? 1 : 6) ||
	    of_property_read_string(pil, "qcom,firmware-name", &str) ||
	    strcmp(str, name))
		return NULL;
	edge = of_find_node_by_path(pid == 2 ? "/soc/qcom,glink/adsp" :
					       "/soc/qcom,glink/wpss");
	if (!edge)
		return NULL;
	ipcc = of_parse_phandle(edge, "interrupt-parent", 0);
	ok = ipcc && of_device_is_available(ipcc) && of_device_is_available(edge) &&
	     of_device_is_compatible(ipcc, "qcom,ipcc") &&
	     !of_property_read_u32(edge, "qcom,remote-pid", &remote) && remote == pid &&
	     !of_property_read_string(edge, "transport", &str) && !strcmp(str, "smem") &&
	     of_property_count_u32_elems(edge, "interrupts") == 3 &&
	     !of_property_read_u32_array(edge, "interrupts", irq, 3) &&
	     irq[0] == client && !irq[1] && irq[2] == 1 &&
	     of_property_count_u32_elems(edge, "mboxes") == 3 &&
	     !of_property_read_u32_array(edge, "mboxes", mbox, 3) &&
	     mbox[0] == ipcc->phandle && mbox[1] == client && !mbox[2];
	of_node_put(ipcc);
	if (ok)
		return edge;
	of_node_put(edge);
	return NULL;
}
#endif
