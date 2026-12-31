/* SPDX-License-Identifier: GPL-2.0-only */
/* Synchronous, private NVMEM callbacks. No controller or device registration. */
struct zj_window {
	struct task_struct *owner;
	void *backend;
	int (*read_byte)(void *backend, u8 *raw);
	int (*write_byte)(void *backend, u8 raw);
	enum { ZJ_IDLE, ZJ_FIRST, ZJ_WRITE, ZJ_VERIFY, ZJ_DONE } phase;
	u8 expected;
};

static int zj_window_read(void *priv, unsigned int off, void *buf, size_t len)
{
	struct zj_window *w = priv;
	bool first;
	u8 raw;
	int ret;

	if (smp_load_acquire(&w->owner) != current || !in_task())
		return -EPERM;
	first = w->phase == ZJ_FIRST;
	if (!first && w->phase != ZJ_VERIFY)
		return -EPERM;
	w->phase = ZJ_IDLE;
	if (off != 0x48 || len != 1 || !buf)
		return -EINVAL;
	ret = w->read_byte(w->backend, &raw);
	if (ret)
		return ret;
	if (first)
		w->expected |= raw & 1;
	else if (raw != w->expected)
		return -EIO;
	*(u8 *)buf = raw;
	w->phase = first ? ZJ_WRITE : ZJ_DONE;
	return 0;
}

static int zj_window_write(void *priv, unsigned int off, void *buf, size_t len)
{
	struct zj_window *w = priv;
	int ret;

	if (smp_load_acquire(&w->owner) != current || !in_task() ||
	    w->phase != ZJ_WRITE)
		return -EPERM;
	w->phase = ZJ_IDLE;
	if (off != 0x48 || len != 1 || !buf || *(u8 *)buf != w->expected)
		return -EINVAL;
	ret = w->write_byte(w->backend, w->expected);
	if (!ret)
		w->phase = ZJ_VERIFY;
	return ret;
}

static int zj_window_run(struct zj_window *w, struct nvmem_device *cell,
			 unsigned long event, const char *cmd)
{
	u8 target;
	int ret;

	if (!zj_target(event, cmd, &target))
		return 0;
	if (!in_task() || !cell || !w->read_byte || !w->write_byte)
		return -EINVAL;
	if (cmpxchg(&w->owner, NULL, current))
		return -EBUSY;
	w->expected = target << 1;
	w->phase = ZJ_FIRST;
	ret = zj_write_target(cell, target);
	if (!ret && w->phase != ZJ_DONE)
		ret = -EIO;
	w->phase = ZJ_IDLE;
	w->expected = 0;
	smp_store_release(&w->owner, NULL);
	return ret;
}
