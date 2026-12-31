/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_ZIJIN_IRQ_DIAG_H
#define _LINUX_ZIJIN_IRQ_DIAG_H

#include <linux/kernel.h>

extern int zj_guard_arm;

/* Keep entry breadcrumbs during bring-up and non-running transitions. */
static __always_inline bool zj_irq_verbose(void)
{
	return READ_ONCE(system_state) != SYSTEM_RUNNING || READ_ONCE(zj_guard_arm);
}

#endif
