// SPDX-License-Identifier: GPL-2.0-only
/* Bounded, RAM-only fallback while the early console/ring is unreliable. */
#include <linux/atomic.h>
#include <linux/capability.h>
#include <linux/debugfs.h>
#include <linux/init.h>
#include <linux/jiffies.h>
#include <linux/seq_file.h>

/* Keep the first UDC bind even when a delayed boot floods the tail. */
#define ZJ_HEAD 8192
#define ZJ_TAIL 4096

struct zj_line {
	u64 seq;
	u32 tick;
	u16 len;
	bool truncated;
	char text[255];
};

static struct zj_slot {
	atomic_t busy;
	struct zj_line line;
} slots[ZJ_HEAD + ZJ_TAIL];
static atomic64_t issued, dropped;

static struct zj_slot *zj_slot_at(u64 seq)
{
	u64 index = seq - 1;

	if (index >= ZJ_HEAD)
		index = ZJ_HEAD + (index - ZJ_HEAD) % ZJ_TAIL;
	return &slots[index];
}

/* Called with already formatted text. Never wait, allocate or printk here. */
void zj_log_store(const char *text, unsigned int len, bool truncated);
void zj_log_store(const char *text, unsigned int len, bool truncated)
{
	u64 seq = atomic64_inc_return(&issued);
	struct zj_slot *slot = zj_slot_at(seq);
	struct zj_line *line = &slot->line;

	if (atomic_cmpxchg_acquire(&slot->busy, 0, 1)) {
		atomic64_inc(&dropped);
		return;
	}
	/* A preempted writer may have been overtaken by an entire wrap. */
	if (seq > line->seq) {
		line->seq = seq;
		line->tick = (u32)jiffies;
		line->len = min_t(unsigned int, len, sizeof(line->text));
		line->truncated = truncated || len != line->len;
		memcpy(line->text, text, line->len);
	} else {
		atomic64_inc(&dropped);
	}
	atomic_set_release(&slot->busy, 0);
}

struct zj_window {
	u64 end, lost;
};

static void *zj_start(struct seq_file *s, loff_t *pos)
{
	struct zj_window *w = s->private;

	if (*pos > min_t(u64, w->end, ARRAY_SIZE(slots)))
		return NULL;
	return pos;
}

static void *zj_next(struct seq_file *s, void *v, loff_t *pos)
{
	++*pos;
	return zj_start(s, pos);
}

static void zj_stop(struct seq_file *s, void *v) {}

static int zj_show(struct seq_file *s, void *v)
{
	struct zj_window *w = s->private;
	u64 seq = *(loff_t *)v;
	struct zj_slot *slot;
	struct zj_line copy;

	if (!seq) {
		seq_printf(s, "v=1 hz=%d end=%llu dropped=%llu head=%d tail=%d\n",
			   HZ, w->end, w->lost, ZJ_HEAD, ZJ_TAIL);
		return 0;
	}
	if (seq > ZJ_HEAD && w->end > ARRAY_SIZE(slots))
		seq += w->end - ARRAY_SIZE(slots);
	slot = zj_slot_at(seq);
	if (atomic_cmpxchg_acquire(&slot->busy, 0, 1)) {
		seq_printf(s, "%llu busy\n", seq);
		return 0;
	}
	copy = slot->line;
	atomic_set_release(&slot->busy, 0);
	if (copy.seq != seq) {
		seq_printf(s, "%llu unavailable\n", seq);
		return 0;
	}
	seq_printf(s, "%llu %u %c ", seq, copy.tick, copy.truncated ? '+' : '-');
	seq_write(s, copy.text, copy.len);
	if (!copy.len || copy.text[copy.len - 1] != '\n')
		seq_putc(s, '\n');
	return 0;
}

static const struct seq_operations zj_ops = {
	.start = zj_start, .next = zj_next, .stop = zj_stop, .show = zj_show,
};

static int zj_open(struct inode *inode, struct file *file)
{
	struct zj_window *w;

	if (!capable(CAP_SYSLOG))
		return -EPERM;
	w = __seq_open_private(file, &zj_ops, sizeof(*w));
	if (!w)
		return -ENOMEM;
	w->end = atomic64_read(&issued);
	w->lost = atomic64_read(&dropped);
	return 0;
}

static const struct file_operations zj_fops = {
	.open = zj_open, .read = seq_read, .llseek = seq_lseek,
	.release = seq_release_private,
};

static int __init zj_log_init(void)
{
	debugfs_create_file("zijin_klog", 0400, NULL, NULL, &zj_fops);
	return 0;
}
late_initcall(zj_log_init);
