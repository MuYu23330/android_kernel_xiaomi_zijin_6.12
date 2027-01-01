/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef ZIJIN_BDF_H
#define ZIJIN_BDF_H
#include <linux/string.h>

/* ICNSS2 ELF selection, limited to files present on this K9E. */
static inline const char *zj_bdf_name(u32 id, bool regdb)
{
	static const char * const boards[] = {
		NULL, "qca6750/bdwlan.e01", "qca6750/bdwlan.e02",
		"qca6750/bdwlan.e03", "qca6750/bdwlan.e04", "qca6750/bdwlan.e05",
		"qca6750/bdwlan.e06", "qca6750/bdwlan.e07",
	};

	if (regdb)
		return "qca6750/regdb_xiaomi.bin";
	if (id == 0xff)
		return "qca6750/bd_k9e.elf";
	return id < ARRAY_SIZE(boards) ? boards[id] : NULL;
}

static inline bool zj_bdf_allowed(const char *name)
{
	int i;

	if (!strcmp(name, zj_bdf_name(0, true)) ||
	    !strcmp(name, zj_bdf_name(0xff, false)))
		return true;
	for (i = 1; i <= 7; i++)
		if (!strcmp(name, zj_bdf_name(i, false)))
			return true;
	return false;
}
#endif
