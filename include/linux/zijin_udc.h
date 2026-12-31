/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_ZIJIN_UDC_H
#define _LINUX_ZIJIN_UDC_H

enum zj_ffs_step {
	ZJF_ENABLE, ZJF_DISABLE, ZJF_SUSPEND, ZJF_RESUME,
	ZJF_QUEUE_IN, ZJF_QUEUE_OUT, ZJF_DONE_IN, ZJF_DONE_OUT, ZJF_COUNT
};
void zj_ffs_event(enum zj_ffs_step step, int status);
void zj_init_usb_message(const char *line);

enum zj_ep_step {
	ZJE_CLEAR_HOST, ZJE_CLEAR_GADGET, ZJE_CLEAR_DISABLE,
	ZJE_DEQUEUE_PENDING, ZJE_DEQUEUE_STARTED, ZJE_BUSERR_PROGRESS,
	ZJE_BUSERR_COMPLETE, ZJE_COUNT
};
void zj_ep_event(enum zj_ep_step step, unsigned int ep);

enum zj_udc_step {
	ZJU_MISS, ZJU_MATCH, ZJU_PROBE, ZJU_BIND, ZJU_START,
	ZJU_CONNECT, ZJU_FLAGS, ZJU_REGISTER, ZJU_STORE,
};

void zj_udc_begin(const void *driver, const char *name);
void zj_udc_step(const void *driver, enum zj_udc_step step, int value);
void zj_udc_remove(void);

enum zj_bus_step {
	ZJB_IRQ, ZJB_SUSPENDED, ZJB_PENDING, ZJB_EMPTY, ZJB_INVALID, ZJB_BATCH,
	ZJB_DISCONNECT, ZJB_RESET, ZJB_DONE, ZJB_SETUP, ZJB_REJECT,
	ZJB_DESCRIPTOR, ZJB_ADDRESS, ZJB_CONFIG, ZJB_STALL, ZJB_SAMPLE,
	ZJB_COUNT
};
void zj_bus_event(enum zj_bus_step step, unsigned int value, int result);
struct zj_dwc_sample {
	unsigned int tick, iter, packed, dctl, dsts, devten, gcnt, dalepena;
};
struct zj_evt_sample {
	unsigned int tick, iter, dsts, gcnt, dma_lo, dma_hi, adr_lo, adr_hi;
	unsigned int size, ev0, ev1, lpos, irq, hwirq, state, flags;
};
void zj_irq_request(int irq, int ret);
enum zj_dma_phase { ZJD_SETUP, ZJD_RUN, ZJD_START, ZJD_IRQ, ZJD_COUNT };
struct zj_dma_shot {
	unsigned int tick, gsts, err_lo, err_hi, dma_lo, dma_hi, adr_lo, adr_hi;
	unsigned int size, count, dsts, dctl, lpos, flags;
};
void zj_dma_record(enum zj_dma_phase phase, const struct zj_dma_shot *shot);
void zj_dma_dispatch(unsigned int raw, unsigned int lpos);
void zj_dma_device(unsigned int parent, unsigned int domain,
		   unsigned long long mask, unsigned long long coherent,
		   unsigned long long dma);
void zj_dwc_sample_record(const struct zj_dwc_sample *sample,
			  const struct zj_evt_sample *evt);
void zj_qs_resource(unsigned int start, unsigned int size);
void zj_qs_write(int enable, unsigned int readback);
void zj_qs_sample(unsigned int tick, unsigned int hs);
enum zj_link_step {
	ZJL_ADBD, ZJL_FFS, ZJL_MON_FIRST, ZJL_MON_LAST, ZJL_STORE_OK,
	ZJL_PULL, ZJL_PM, ZJL_RESET, ZJL_RUN, ZJL_START, ZJL_RETRY,
	ZJL_PULL_OUT, ZJL_SKIP_RUN, ZJL_PHY_STATUS, ZJL_UTMI0, ZJL_CTRL2,
	ZJL_ADB_CONFIG, ZJL_ADB_LINK, ZJL_ADB_LINK_RET, ZJL_UDC_ENTER,
	ZJL_UDC_NONE,
	ZJL_COUNT
};
void zj_link_event(enum zj_link_step step, int value);
struct phy;
int zj_femto_snapshot(struct phy *phy, unsigned int *utmi, unsigned int *ctrl);
#endif
