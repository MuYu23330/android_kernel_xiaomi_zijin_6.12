/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * zijin v225：ION tracepoint 桩。
 *
 * 5.4 的 include/trace/events/ion.h 用的是旧的 `__assign_str(name, value)` 两参形式，
 * 6.12 的 tracepoint 宏只接受一参（值必须来自 TP_PROTO 里同名的变量），
 * 直接搬过来会报 "too many arguments provided to function-like macro invocation"。
 * ION 的 trace 对功能没有任何影响，这里全部桩成空宏。
 */
#ifndef _TRACE_ION_H
#define _TRACE_ION_H

#define trace_ion_stat(...)				do { } while (0)
#define trace_ion_dma_map_cmo_apply(...)		do { } while (0)
#define trace_ion_dma_map_cmo_skip(...)			do { } while (0)
#define trace_ion_dma_unmap_cmo_apply(...)		do { } while (0)
#define trace_ion_dma_unmap_cmo_skip(...)		do { } while (0)
#define trace_ion_begin_cpu_access_cmo_apply(...)	do { } while (0)
#define trace_ion_begin_cpu_access_cmo_skip(...)	do { } while (0)
#define trace_ion_begin_cpu_access_notmapped(...)	do { } while (0)
#define trace_ion_end_cpu_access_cmo_apply(...)		do { } while (0)
#define trace_ion_end_cpu_access_cmo_skip(...)		do { } while (0)
#define trace_ion_end_cpu_access_notmapped(...)	do { } while (0)

#endif /* _TRACE_ION_H */
