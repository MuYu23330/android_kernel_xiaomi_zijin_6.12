// SPDX-License-Identifier: GPL-2.0
/* zijin_diag.c - zijin boot diagnosis scratch driver (PG234C / v8).
 * v8 rebuild: restore the full v5.1 helper surface (zj156 log writers,
 * bringup hooks, early fault dumper) that v7 accidentally dropped, keep
 * PG234B/C additions: release-IRQ chain support, tick guard with REASON
 * bytes, early panic hook, bootcount v2.
 *
 * Mailbox page 0x200000000 layout:
 *   +0x0000 sig "PG230A_1"
 *   +0x0100 sysreg dump (15 x u64)
 *   +0x0F00 CP markers p[0x0F00+id] = 0xC0+id (id 0..31; 8..15 clash w/ count)
 *   +0x0F08 bootcount v1 (u64)
 *   +0x0F20 reset REASON byte ('T' tick-guard, 'P' panic, 'F' early fault)
 *   +0x0F28 u64 jiffies elapsed since first tick at event
 *   +0x0F30 u64 tick count at event
 *   +0x0F38 u64 misc
 *   +0x0F40 bootcount v2 (u64)
 *   +0x1000 zj156 text log A: u32 alen + bytes
 *   +0x6000 zj156 text log B
 *   +0xB000 EXC1 line, +0xB080 EXC2 line
 *   +0xB800 PANIC marker
 */
#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/sched.h>	/* zijin v285：进程普查要 for_each_process / tasklist_lock */
#include <linux/sched/task.h>	/* zijin v285：for_each_process */
#include <linux/sched/cputime.h>
#include <linux/memblock.h>
#include <linux/pgtable.h>
#include <linux/notifier.h>
#include <linux/kmsg_dump.h>
#include <linux/kdebug.h>
#include <linux/reboot.h>
#include <linux/io.h>
#include <linux/seq_file.h>
#include <linux/random.h>
#include <linux/panic.h>
#include <linux/jiffies.h>
#include <linux/timer.h>
#include <linux/ktime.h>
#include <linux/zijin_kick.h>
#include <linux/zijin_irq_diag.h>
#include <linux/zijin_udc.h>
#include <linux/arm-smccc.h>
#include <linux/string.h>
#include <linux/fs.h>
#include <linux/file.h>
#include <linux/slab.h>
#include <asm/fixmap.h>

#define ZJ_PBASE 0x200000000UL

extern struct atomic_notifier_head panic_notifier_list;

extern void early_ioremap_init(void);

/* ---------------- page helpers ---------------- */

static int zj_va_mapped(unsigned long va)
{
	unsigned long par;
	asm volatile("at s1e1r, %1\n\tisb\n\tmrs %0, par_el1" : "=r"(par) : "r"(va));
	return !(par & 1UL);
}

static void zj_mb_sync(unsigned long a)
{
	asm volatile("dc civac, %0" :: "r"(a & ~63UL) : "memory");
	asm volatile("dsb sy" ::: "memory");
}

static void zj_flush_range(unsigned long start, unsigned long end)
{
	unsigned long a;

	for (a = start & ~63UL; a < end; a += 64UL)
		asm volatile("dc civac, %0" :: "r"(a) : "memory");
	asm volatile("dsb sy" ::: "memory");
}

static int zj_va_ok;

static unsigned long zj_page(void)
{
	if (zj_va_mapped(ZJ_PBASE))
		return ZJ_PBASE;
	if (zj_va_ok)
		return (unsigned long)__va(ZJ_PBASE);
	return 0UL;
}

unsigned long zijin_init_sp;
unsigned long zijin_irqn;

/* ---------------- text log (zj156 A segment) ---------------- */

static void zj_log_raw(const char *s, unsigned int n)
{
	unsigned long base = zj_page();
	volatile unsigned int *alen;
	char *q;
	unsigned int i;

	if (!base)
		return;
	alen = (volatile unsigned int *)(base + 0x1000UL);
	q = (char *)(base + 0x1004UL);
	/* v9: mailbox survives warm resets; stale/legacy layout can leave a
	 * garbage alen (e.g. old text bytes "IRQ " = 0x20515249).  A huge alen
	 * would both drop all writes and make zj_flush_range walk ~500MB of
	 * unmapped VA (dc civac translation fault).  Sanitize hard. */
	if (*alen > 0x4000U)
		*alen = 0;
	for (i = 0; i < n; i++) {
		if (*alen >= 0x4000U)
			*alen = 0;
		q[*alen] = s[i];
		(*alen)++;
	}
	if (*alen >= 0x4000U)
		*alen = 0;
	q[*alen] = '\n';
	(*alen)++;
	zj_flush_range(base + 0x1000UL, base + 0x1004UL + (unsigned long)*alen);
}

static int zj_spam_raw(const char *s)
{
	static const char * const tl[] = {
		"H0 irqn", "BAR", "EXC", "V0 hpp", "V1 vec", "V2 cfg", "V3 ha",
		"F0 ent", "F1 flags", "F2 idle", "F3 ct-ok", "F4 tr-ok",
		"F5 nonidle", "F6 rct-ok", "F7 done", "G0 entok", "IRQ enter",
		"G1 irqeok", "K0 stk", "K1 pc", "GIC iar", "WIC iar", "K2 doih-ok",
		"G2 irqok", "G2 iruok", "G3 irqxok", "G4 pmok", "G4 poo",
		"G4 rmok", "G5 exitok", "G5 exit",
	};
	static unsigned zj_spam2;
	unsigned int j;

	for (j = 0; j < sizeof(tl) / sizeof(tl[0]); j++) {
		const char *x = tl[j], *y = s;

		while (*x && *y && *x == *y) {
			x++;
			y++;
		}
		if (!*x && !*y) {
			zj_spam2++;
			if (zj_spam2 > 48 && (zj_spam2 & 255U))
				return 1;
			return 0;
		}
	}
	return 0;
}

static void zj_log_str(const char *s)
{
	unsigned int n = 0;

	if (zj_spam_raw(s))
		return;

	while (s[n])
		n++;
	zj_log_raw(s, n);
}

static void zj_log_hex(const char *tag, unsigned long a, unsigned long b,
		       unsigned long c)
{
	char buf[96];
	static const char hx[] = "0123456789abcdef";
	static unsigned zj_spam;
	unsigned int n = 0;
	int i;
	{
		static const char * const tl[] = {
			"H0 irqn", "BAR", "EXC", "V0 hpp", "V1 vec", "V2 cfg", "V3 ha",
			"F0 ent", "F1 flags", "F2 idle", "F3 ct-ok", "F4 tr-ok",
			"F5 nonidle", "F6 rct-ok", "F7 done", "G0 entok", "IRQ enter",
			"G1 irqeok", "K0 stk", "K1 pc", "GIC iar", "WIC iar", "K2 doih-ok",
			"G2 irqok", "G2 iruok", "G3 irqxok", "G4 pmok", "G4 poo",
			"G4 rmok", "G5 exitok", "G5 exit",
		};
		unsigned hit = 0, j;
		for (j = 0; !hit && j < sizeof(tl) / sizeof(tl[0]); j++) {
			const char *x = tl[j], *y = tag;
			while (*x && *y && *x == *y) { x++; y++; }
			if (!*x && !*y)
				hit = 1;
		}
		if (!hit && tag[0] == 'C' && tag[1] == 'P' && !tag[2] && a == 7)
			hit = 1;
		if (hit) {
			zj_spam++;
			if (zj_spam > 48 && (zj_spam & 255U))
				return;
		}
	}

	while (tag[n] && n < 32) {
		buf[n] = tag[n];
		n++;
	}
	buf[n++] = ' ';
	{
		unsigned long v[3] = { a, b, c };
		int k;

		for (k = 0; k < 3; k++) {
			int bit;
			for (bit = 60; bit >= 0; bit -= 4)
				buf[n++] = hx[(v[k] >> bit) & 0xF];
			buf[n++] = ' ';
		}
	}
	zj_log_raw(buf, n);
	(void)i;
}

void zj156_w(const char *s, unsigned long a, unsigned long b, unsigned long c)
{
	zj_log_hex(s, a, b, c);
}

void zj156_raw(const char *s, unsigned int len)
{
	zj_log_raw(s, len);
}

/* ZIJIN M157: v17 printk mirror -- copy every formatted printk record
 * into mailbox 0xC000 region (u32 klen + text, cap 0x3FF0, wrap keeps
 * the tail). Purpose: capture init's /dev/kmsg PLOG/FATAL text verbatim
 * so PG234N can name the exact reason init exits 127. Whole-region
 * cache flush per call: 256 civac + 1 dsb, cheap at boot volume. */
/* ZIJIN M158 v30: USB/keyword token capture.
 * Region 0xE000: u32 tlen + text (cap 0x1FF0, append-only, keeps FIRST hits; v31 moved here).
 * Deep-boot rounds lose kernel early dmesg to the 16KB rolling kmsg mirror;
 * this preserves every line matching the bring-up keywords across the whole boot. */
static int zj_tok_hit(const char *s, unsigned int n)
{
	/* zijin v99：USB 排查告一段落，关键词改为"显示 + Wi-Fi"方向，
	 * 一次开机把这两块的失败原因抓进邮箱 0xE000 文本区（首命中，8KB）。 */
	static const char * const kw[] = {
		/* zijin v131：去掉 "failed"/"deferred"（会被 UFS devfreq 等刷屏行占满 8KB 窗口），
		 * 只留我们的标记前缀与明确的子系统名。 */
		/* zijin v253：去掉 "qmi" —— 它会命中 init 的 `ssgqmigd` 服务名，
		 * 设备跑几分钟后把 0xE000 刷满回卷（v253h 实测）。 */
		"zj-", "ath11k", "wcn6750", "wlan", "remoteproc",
		/* v151：补 dispcc/dsi/panel（v150 实测 zj-dispcc 一次都没落盘） */
		/* zijin v253：去掉 "drm" —— 它会命中 audit 的
		 * `path="/dev/__properties__/u:object_r:drm_config_prop:s0"` /
		 * `drm_forcel3_prop` / `drm_service_config_prop`，设备跑几分钟后
		 * 把 0xE000 刷满并回卷，开机早期的证据全丢（v253c 实测只剩
		 * 299s~398s 的 audit 行）。显示侧的证据本来就靠 FIX3 key，
		 * 不依赖这个关键词。 */
		"dispcc", "disp_cc", "dsi", "panel",
		/* v159：抓 clk 使能失败现场 —— v158 实测 "Failed to enable clk 'lut': -16"
		 * 只出现在 0xC000 滚动镜像里（被卷走），kwlog 关键词表漏了它。
		 * 这 4 个词都很窄（"failed" 单字已在 v131 去掉），不会像 v131 那样刷屏。 */
		"stuck at", "rcg didn't", "failed to enable", "drivers/clk",
		/* zijin v253：GPU 方向。v253 实测 kwlog 里一条 kgsl/adreno 都没有
		 * （关键词表漏了这两个词），导致分不清 kgsl 是没 bind 还是 GPU 起不来。
		 * 这两个词都很窄（GPU 驱动自己的日志），不会像 "drm" 那样被
		 * audit 的 `drm_config_prop` 刷屏。 */
		"kgsl", "adreno",
		/* zijin v253：kgsl 被 fw_devlink defer 的 supplier 名字 */
		"supplier", "probe deferral", "qfprom", "nvmem",
		/*
		 * ═══ zijin v291：v289 加的 13 个用户态关键词已回退 ═══
		 *
		 * 【为什么回退】v288 是 31 轮以来唯一成功的版本
		 *   （deferred probe 跑完 108 个设备、init 存活、266 进程、
		 *    audio/bluetooth/power/sensors/thermal/neuralnetworks 等 HAL
		 *    全部启动成功）。而 v289 / v290 **连续两轮退回 v287 状态**
		 *   （[13]=58 卡在 a600000、dwc3 步号从未写入、
		 *    0x10D00 哨兵是垃圾 ⟹ 判据区从未被写过）。
		 *
		 *   v289/v290 相对 v288 只改了 `zijin_diag.c`：kwlog 关键词
		 *   + 普查 work 里的 3 个 `filp_open()`。v290 还额外 touch 重编了
		 *   dwc3-qcom.o（确认不是"漏编"问题，b290.log 有 CC 行）。
		 *
		 *   ⟹ 两次失败都指向本文件的改动，嫌疑最大的是这 13 个关键词：
		 *     "/data" 会命中**每一条**含该路径的 audit / init 日志；
		 *     "device-mapper" / "vold" / "zygote" 同样高频。
		 *   一旦 kwlog 被刷满，`zj_tok_append()` 会重置 pos 并
		 *   `zj_flush_range()` 整块回写 —— 在 deferred probe 正在
		 *   跑 MMIO 的窗口里，这可能改变时序。
		 *
		 * 【本轮】先回退到 v288 的关键词表（已实证能跑通），把
		 *   "vold 依赖链" 的取证改由 0x10D00 固定槽承担（不依赖文本日志）。
		 */
	};
	unsigned int k, i, j;

	for (k = 0; k < sizeof(kw) / sizeof(kw[0]); k++) {
		const char *w = kw[k];
		unsigned int wl = 0;

		while (w[wl])
			wl++;
		if (wl > n)
			continue;
		for (i = 0; i + wl <= n; i++) {
			for (j = 0; j < wl; j++) {
				char a = s[i + j], b = w[j];

				if (a >= 'A' && a <= 'Z')
					a = a - 'A' + 'a';
				if (a != b)
					break;
			}
			if (j == wl)
				return 1;
		}
	}
	return 0;
}

static void zj_tok_append(const char *s, unsigned int n)
{
	unsigned long base = zj_page();
	volatile unsigned int *tlen;
	volatile unsigned char *q;
	unsigned int pos, i;

	if (!base)
		return;
	tlen = (volatile unsigned int *)(base + 0xE000UL);
	q = (volatile unsigned char *)(base + 0xE004UL);
	pos = *tlen;
	/* v31: 垃圾即归零（教训 55，v9 alen 同型）；区域迁入已验证布局 0xE000-0xFFFF */
	if (pos > 0x1FF0U) {
		*tlen = 0;
		pos = 0;
	}
	/* zijin v100：滚动采集（保留最新的行）。缓冲区满时把后半段（最新 ~4KB）
	 * 搬到开头，丢掉前半段，再继续追加——这样一次开机留下的是"最新的"匹配行，
	 * 而不是启动早期的噪声（v99 首命中的教训）。 */
	if (pos + n + 2U > 0x1FF0U) {
		unsigned int keep = 0x0FF8U, st, j2;

		st = (pos > keep) ? (pos - keep) : 0;
		keep = pos - st;
		for (j2 = 0; j2 < keep; j2++)
			q[j2] = q[st + j2];
		pos = keep;
	}
	for (i = 0; i < n && pos < 0x1FF0U; i++)
		q[pos++] = (unsigned char)s[i];
	if (pos < 0x1FF0U)
		q[pos++] = (unsigned char)'\n';
	*tlen = pos;
	zj_flush_range(base + 0xE000UL, base + 0xE004UL + (unsigned long)pos);
}

static void zj_tok_line(const char *s, unsigned int n)
{
	if (zj_tok_hit(s, n))
		zj_tok_append(s, n);
}

/* ---------------- v221：关键日志过滤区（0x6000，cap 0x5000） ----------------
 * 动机：0xC000 镜像只有 8KB 且被 vold 的 android.security.maintenance 重试刷屏，
 * 真正有用的行（v218 实测 gatekeeper-1-0 反复 "received signal 6"、system_server 起不来）
 * 全被挤掉。本区只收"值得看"的行、丢掉刷屏行；满了保留最新的 0x2800 字节。
 * 区域 0x6000..0xB000 此前一直是空的（0xB000 是 EXC1）。
 */
#define ZJ_ULOG_OFF	0x6000UL
#define ZJ_ULOG_CAP	0x2E00U	/* zijin v231: 0x6004+0x2E00=0x8E04，绝不能够到 0x9000 */

static int zj_ulog_keep(const char *s, unsigned int n)
{
	static const char * const drop[] = {
		"android.security.maintenance",
		"Waited one second for",
		"could not be found trying to start it",
		"as a lazy service, but was unable to",
		/*
		 * ═══ zijin v303：丢 audit 刷屏行 ═══
		 *
		 * 【v302 实测】ULOG len=11144（cap 0x2E00=11776，已接近满），
		 *   且日志里实测 `audit: audit_lost=1767 audit_backlog_limit=64`
		 *   + `backlog limit exceeded` ⟹ **audit 把 ULOG 刷爆了**，
		 *   vold 的启动日志（`init: starting service 'vold'` / vold 自己的
		 *   报错）被挤掉。
		 *
		 * 【v302 的关键缺口】`/data` 已挂载（sda33）、zygote 已存活、
		 *   init 存活、305 进程，但 **vold 从未启动**（0x10C00[19] 依赖链
		 *   vold/vdc/storaged/keystore 全 0），且 init 在不断
		 *   `Sending signal 9 to service 'vendor.per_mgr'/'audioserver'/
		 *   'cameraserver'/'media'` ⟹ 服务启动后崩溃、init 重启循环。
		 *
		 * 【本轮】丢掉 audit 的三种刷屏行，把 ULOG 窗口让给 vold/init 关键行：
		 *   - `avc:  denied`  每条 SELinux 拒绝都打一行（v302 实测几十条）
		 *   - `audit_lost` / `backlog limit exceeded`  audit 自身溢出告警
		 *   这三个都是"窄词"，不会误伤 vold 的日志。
		 *
		 * 【注意】v291 曾加过 13 个用户态关键词到 kwlog 后又回退（怀疑刷屏）。
		 *   本轮只动 ULOG 的 drop 表（丢行），不动 kwlog 的关键词表（收行），
		 *   两者机制不同 —— 丢 audit 行不会减少证据，只会腾出窗口。
		 */
		"avc:  denied",
		"audit_lost",
		"backlog limit exceeded",
	};
	unsigned int k, i, j, wl;

	for (k = 0; k < sizeof(drop) / sizeof(drop[0]); k++) {
		const char *w = drop[k];

		wl = 0;
		while (w[wl])
			wl++;
		if (wl > n)
			continue;
		for (i = 0; i + wl <= n; i++) {
			for (j = 0; j < wl; j++)
				if (s[i + j] != w[j])
					break;
			if (j == wl)
				return 0;	/* 刷屏行，丢 */
		}
	}
	/* v223：v222 实测 254s 只落盘 341 字节（5 行）⟹ /dev/kmsg 每轮本来就只有十几行，
	 * 再做"白名单"过滤等于把有用信息也丢了。改成"只丢刷屏行，其余全留"。 */
	return 1;
}

static void zj_ulog_line(const char *s, unsigned int n)
{
	unsigned long base = zj_page();
	volatile unsigned int *len;
	volatile unsigned char *q;
	unsigned int pos, i;

	if (!base || !zj_ulog_keep(s, n))
		return;
	len = (volatile unsigned int *)(base + ZJ_ULOG_OFF);
	q = (volatile unsigned char *)(base + ZJ_ULOG_OFF + 4UL);
	pos = *len;
	if (pos > ZJ_ULOG_CAP)
		pos = 0;
	if (pos + n + 2U > ZJ_ULOG_CAP) {
		unsigned int keepn = 0x2800U, st, j2;

		st = (pos > keepn) ? (pos - keepn) : 0;
		keepn = pos - st;
		for (j2 = 0; j2 < keepn; j2++)
			q[j2] = q[st + j2];
		pos = keepn;
	}
	for (i = 0; i < n && pos < ZJ_ULOG_CAP; i++)
		q[pos++] = (unsigned char)s[i];
	if (pos < ZJ_ULOG_CAP)
		q[pos++] = (unsigned char)'\n';
	*len = pos;
	zj_flush_range(base + ZJ_ULOG_OFF, base + ZJ_ULOG_OFF + 4UL + (unsigned long)pos);
}

void zj_kmsg_mirror(const char *s, unsigned int n)
{
	zj_tok_line(s, n);
	zj_ulog_line(s, n);
	unsigned long base = zj_page();
	volatile unsigned int *klen;
	volatile unsigned char *q;
	unsigned int pos, i;

	if (!base)
		return;
	klen = (volatile unsigned int *)(base + 0xC000UL);
	q = (volatile unsigned char *)(base + 0xC004UL);
	pos = *klen;
	if (pos > 0x1FF0U)
		pos = 0;
	for (i = 0; i < n; i++) {
		if (pos >= 0x1FF0U)
			pos = 0;
		q[pos] = s[i];
		pos++;
	}
	if (pos >= 0x1FF0U)
		pos = 0;
	q[pos] = '\n';
	pos++;
	*klen = pos;
	zj_flush_range(base + 0xC000UL, base + 0xC004UL + 0x1FF0UL);
}

/* ---------------- v170: 内核期专用日志区（0x12B00）----------------
 * 动机（v169 教训）：0xC000 完整日志镜像（cap 0x1FF0）会被 Android 用户态
 * init 日志挤爆 —— v169 只剩 20 行用户态日志，内核期 dmesg 彻底断档。
 * 本区只收 **facility != LOG_USER(1)** 的记录（即内核自己发的 printk），
 * 与 0xC000 完全独立：本区即使写坏，也不影响已有证据通道。
 *
 * v171 修正（v170 实测教训）：**本区绝对不能回卷**。v170 里它回卷了，
 * 结果开机早期的日志（正是最需要的）被后来的 audit/EXT4 日志挤掉。
 * 改成"写满即停、保留最早的日志"，并把 cap 扩到 0x14F0（末址 0x13FF8）。
 *
 * 布局：+0x12B00 u32 magic 'KLOG'，+0x12B04 u32 len，+0x12B08 文本（cap 0x14F0） */
#define ZJ_KLOG_OFF	0x12B00UL
#define ZJ_KLOG_MAGIC	0x474F4C4BUL	/* "KLOG" */
#define ZJ_KLOG_CAP	0x14F0UL

void zj_kmsg_kernel_only(const char *s, unsigned int n)
{
	unsigned long base = zj_page();
	volatile unsigned int *hdr;
	volatile unsigned char *q;
	unsigned int pos, i;

	if (!base)
		return;

	/* v173：v172 的过滤完全没生效（klen 仍 = cap，前 20 行全是 reserved mem）。
	 * 原因：printk 镜像传进来的 s 开头是 KERN_SOH('\001') + level 字符
	 * （parse 出来就是 "5Linux version" / "6Reserved memory"），
	 * v172 从第 0 字节开始比前缀，永远匹配不上。这里先剥掉前缀再比。 */
	{
		static const char * const drop[] = {
			"OF: reserved mem", "Reserved memory:",
			"OF: mem ", "OF: fdt", "Memory: ",
		};
		const char *t = s;
		unsigned int tn = n;
		unsigned int k;

		if (tn && t[0] == '\001') {
			t++;
			tn--;
		}
		/* level 字符：'0'..'7' 或 'c'(CONT) */
		if (tn && (t[0] == 'c' || (t[0] >= '0' && t[0] <= '7'))) {
			t++;
			tn--;
		}

		for (k = 0; k < sizeof(drop) / sizeof(drop[0]); k++) {
			const char *p = drop[k];
			unsigned int m = 0;

			while (p[m] && m < tn && p[m] == t[m])
				m++;
			if (!p[m])
				return;
		}
	}

	hdr = (volatile unsigned int *)(base + ZJ_KLOG_OFF);
	q = (volatile unsigned char *)(base + ZJ_KLOG_OFF + 8UL);
	if (hdr[0] != ZJ_KLOG_MAGIC) {
		hdr[0] = ZJ_KLOG_MAGIC;
		hdr[1] = 0;
	}
	pos = hdr[1];
	if (pos > ZJ_KLOG_CAP)
		pos = ZJ_KLOG_CAP;
	if (pos + n + 1 > ZJ_KLOG_CAP)
		return;			/* v171：写满即停，保留最早的日志 */
	for (i = 0; i < n; i++) {
		q[pos] = s[i];
		pos++;
	}
	q[pos] = '\n';
	pos++;
	hdr[1] = pos;
	zj_flush_range(base + ZJ_KLOG_OFF, base + ZJ_KLOG_OFF + 8UL + pos);
}

void zj156_mark(void)
{
	zj_log_str("ZJ156-MARK");
}
void zijin_status(const char *s)
{
	zj_log_str(s);
}

void zijin_status2(const char *s, unsigned long a, unsigned long b)
{
	zj_log_hex(s, a, b, 0UL);
}

void zijin_bigline2(int w, const char *s)
{
	(void)w;
	zj_log_str(s);
}

void zijin_bar(int v)
{
	zj_log_hex("BAR", (unsigned long)v, 0UL, 0UL);
}

void zjlog_kv(const char *k, unsigned long v1, unsigned long v2, unsigned long v3)
{
	zj_log_hex(k, v1, v2, v3);
}

/* ZIJIN v64 (PG234BI): 邮箱页固定槽 - 写 0x200 起 u32 magic + 16 x u64。
 * 动机（教训 74）：kmsg 16KB 滚动镜像（0xC000）与 token 区（0xE000，append-only
 * keeps-first）都会丢掉 probe 期面包屑（v62/v63 连续零命中）；固定槽不滚不丢，
 * 从 dd 读回的偏移直接可读。idx 0..15；首写校验 magic 并一次性清槽。
 *
 * ═══ zijin v232：0x200 → 0x11000 ═══
 *
 * 【为什么必须搬】v231 收工复盘（§49.6）发现：ZJ_SLOT_OFF=0x200 + ZJ_SLOT_N=432
 * ⟹ 数组覆盖 [0x208, 0xF88)，而 CP markers / bootcount v1·v2 / REASON / stage /
 * nonce / 心跳（HB_JIFF/HB_CNT/HB_MISC）全住在 0x0F00..0x0F70 —— **完全落在数组内部**：
 *   slot415=0x0F00(CP)  slot416=0x0F08(bootcount v1)  slot419=0x0F20(REASON)
 *   slot423=0x0F40(bootcount v2)  slot424=0x0F48(STAGE)  slot425=0x0F50(NONCE)
 *   slot426=0x0F58(HB_JIFF)  slot427=0x0F60(HB_CNT)  slot428=0x0F68(HB_MISC)
 * 而这些 slot 都有 USB 取证写者（zj_gcc_probe / dwc3-qcom / gadget.c / core.c），
 * 于是「bootcount 恒 1/32/13」困扰了 8 轮 —— 真凶不是 ABL，是**本数组自己**：
 *   1  = readl(GCC+0x058) 门控 bit0    32 = dwc->num_eps
 *   13 = QSCRATCH GENERAL_CFG=0xd
 * 连带 hb_cnt / stage / REASON 全部不可信（v195 的 stage=0x71、v200 的 hb_cnt=79
 * 等历史结论都需要重新验证）。
 *
 * 【搬到哪里】0x11000：v231 已用脚本全树 grep 确认 0x11xxx 无主（init/ 与
 * drivers/usb/dwc3/ 下零命中），且 0x11000+8+432*8 = 0x11D88 < PD_DESC 0x12000 ✓。
 * 搬完之后 0x200..0xF88 整段释放，0x0F00 区不再被任何 slot 写者覆盖。
 *
 * 【为什么不选"ZJ_SLOT_N 砍到 414"】那样要改 slot415..431 的 17 个写者的下标，
 * 改动面大且容易漏；整体搬迁只动这一个宏，语义完全等价。 */
#define ZJ_SLOT_OFF	0x11000UL
#define ZJ_SLOT_MAGIC	0x5A4A3634U
#define ZJ_SLOT_N	432

void zj_slot_kv(unsigned long i, unsigned long v)
{
	unsigned long base = zj_page();
	volatile unsigned int *m;
	volatile unsigned long *p;

	if (!base)
		return;
	m = (volatile unsigned int *)(base + ZJ_SLOT_OFF);
	p = (volatile unsigned long *)(base + ZJ_SLOT_OFF + 8UL);
	if (*m != ZJ_SLOT_MAGIC) {
		unsigned int k;

		*m = ZJ_SLOT_MAGIC;
		for (k = 0; k < ZJ_SLOT_N; k++)
			p[k] = 0;
	}
	if (i < ZJ_SLOT_N)
		p[i] = v;
	zj_flush_range(base + ZJ_SLOT_OFF, base + ZJ_SLOT_OFF + 8UL + ZJ_SLOT_N * 8UL);
}


int zj_irq_block;
unsigned long zijin_brk_cnt;

void zijin_puts(const char *s)
{
	zj_log_str(s);
}

void zijin_fbfreeze(void)
{
	zj_log_str("FBFREEZE");
}

static void zj_cp_boot(void);

void zj_bringup_after_setup_arch(void)
{
	zj_va_ok = 1;
	/* v38: 认领邮箱页 0x200000000+0x14000（= 读回 dd 的 20 页 81920B）。
	 * 本钩子早于 mm_core_init()->memblock_free_all()，此处 memblock_reserve
	 * 后该区间永不进 buddy，杜绝 PG234AH 实锤的踩踏（A-log 混入页缓存碎片、
	 * tlen 被清、token 时有时无）。 */
	memblock_reserve(0x200000000UL, 0x14000UL);
	/*
	 * ═══ zijin v217：bootcount + 清日志**必须**挪到这里 ═══
	 *
	 * 【为什么】v216 复盘时发现 v208..v216 八轮转储的
	 *   0x0F08 bootcount v1 = 1、0x0F40 bootcount v2 = 32、0x0F50 nonce = 13
	 * **八轮一模一样**，而且 0x1000 文本区首行是**半条记录**（= 回卷，不是清零）。
	 * 原因：zj_bringup_start_kernel() 跑在 start_kernel 最开头，那时
	 *   zj_page() 恒返回 0 —— VA 0x200000000 还没映射、zj_va_ok 也还是 0
	 *   （zj_va_ok 在本函数里才置 1）⟹ zj_cp_boot() 一直是**空操作**。
	 * 后果：① "设备到底重启过没有"完全无法判读（bootcount 不动）；
	 *       ② 四个日志区从不按启动清零，证据里混着上一轮的内容。
	 * 这里（setup_arch 之后）zj_page() 已经可用，计数与清零才真正生效。
	 */
	zj_cp_boot();
	zj_log_str("SETUP-ARCH-OK");
	zj_log_str("PAGE-CLAIM-14000");
}

/* ---------------- reset / halt ---------------- */

void zj_reset(void)
{
	struct arm_smccc_res res;

	asm volatile("isb; dsb sy" ::: "memory");
	arm_smccc_smc(0x84000009UL, 0, 0, 0, 0, 0, 0, 0, &res);
	arm_smccc_hvc(0x84000009UL, 0, 0, 0, 0, 0, 0, 0, &res);
	asm volatile("dsb sy; isb" ::: "memory");
	for (;;)
		asm volatile("nop");
}

void zijin_reset(void)
{
	zj_reset();
}

void zijin_halt(void)
{
	for (;;)
		asm volatile("nop");
}

unsigned long zj_reset_sp;

void zj_reboot(void)
{
	__asm__ volatile("mov sp, %0; b zj_reset" :: "r"(zj_reset_sp) : "memory");
	for (;;)
		asm volatile("nop");
}

/* ---------------- probes / snapshots ---------------- */

static int zijin_probe_addr(unsigned long addr, unsigned long *out)
{
	unsigned long par;

	asm volatile("at s1e1r, %1\n\tisb\n\tmrs %0, par_el1" : "=r"(par) : "r"(addr));
	if (par & 1UL)
		return 0;
	*out = *(volatile unsigned long *)addr;
	return 1;
}

unsigned long zijin_deref(unsigned long ptr, int walk)
{
	unsigned long v = 0UL;

	if (walk) {
		if (zijin_probe_addr(ptr, &v))
			return v;
	}
	return *(volatile unsigned long *)ptr;
}

unsigned long zj_probe_at_sp;
unsigned long zj_probe_at_addr;
unsigned long zj_probe_at_par;

void zj_probe_at(unsigned long va)
{
	unsigned long par = 0;

	asm volatile("dsb sy; isb" ::: "memory");
	asm volatile("at s1e1r, %0" :: "r"(va) : "memory");
	asm volatile("isb; mrs %0, par_el1" : "=r"(par));
	zj_probe_at_addr = va;
	zj_probe_at_par = par;
}

void zj_watchdog_off(void)
{
	asm volatile("msr daifset, #0xf" ::: "memory");
	asm volatile("msr daifclr, #0xf" ::: "memory");
}

static void zj_sysreg_dump(void)
{
	unsigned long base = zj_page();
	volatile unsigned long *p;
	unsigned long v;

	if (!base)
		return;
	p = (volatile unsigned long *)(base + 0x100UL);
	asm volatile("mrs %0, ttbr0_el1" : "=r"(v)); p[0] = v;
	asm volatile("mrs %0, par_el1" : "=r"(v)); p[1] = v;
	asm volatile("mrs %0, tcr_el1" : "=r"(v)); p[2] = v;
	asm volatile("mrs %0, vbar_el1" : "=r"(v)); p[3] = v;
	asm volatile("mrs %0, sctlr_el1" : "=r"(v)); p[4] = v;
	zj_log_str("SD-IN");
	/*
	 * PG234E: hcr_el2 is an EL2-only register. An MRS of it from EL1 is
	 * UNDEFINED on platforms where EL2 is not enabled -> it was the prime
	 * suspect for the "Oops - Undefined instruction" at zj_cp(2). Only
	 * read it when actually running at EL2 or above.
	 */
	{
		unsigned long el;

		asm volatile("mrs %0, CurrentEL" : "=r"(el));
		if ((el & 0xcUL) >= 0x8UL) {
			asm volatile("mrs %0, hcr_el2" : "=r"(v));
			p[5] = v;
		} else {
			p[5] = 0x454c312dUL; /* "-EL1": skipped marker */
		}
	}
	asm volatile("mrs %0, cntfrq_el0" : "=r"(v)); p[6] = v;
	asm volatile("mrs %0, CurrentEL" : "=r"(v)); p[7] = v;
	asm volatile("mrs %0, mpidr_el1" : "=r"(v)); p[8] = v;
	asm volatile("mrs %0, midr_el1" : "=r"(v)); p[9] = v;
	asm volatile("mrs %0, id_aa64pfr0_el1" : "=r"(v)); p[10] = v;
	asm volatile("mrs %0, id_aa64mmfr0_el1" : "=r"(v)); p[11] = v;
	asm volatile("mrs %0, id_aa64isar0_el1" : "=r"(v)); p[12] = v;
	asm volatile("mrs %0, S3_0_C0_C0_0" : "=r"(v)); p[13] = v;
	p[14] = 0UL;
	zj_log_str("SD-OUT");
	zj_flush_range(base + 0x100UL, base + 0x100UL + 15 * 8);
}

void zj_exc_dump(unsigned long esr, unsigned long far, unsigned long pc,
		 unsigned long lr, unsigned long sp, unsigned long hp0,
		 unsigned long hp1, unsigned long ctlr, unsigned long ig1,
		 unsigned long vec, unsigned long pstate)
{
	unsigned long base = zj_page();
	static const char hexd[] = "0123456789abcdef";
	unsigned long ins1 = 0, ins2 = 0;
	char *s;
	int i;

	if (!base)
		return;
	if (zj_va_mapped(pc))
		ins1 = *(volatile unsigned long *)pc;
	if (zj_va_mapped(pc + 4))
		ins2 = *(volatile unsigned long *)(pc + 4);

	s = (char *)(base + 0xB000UL);
	*s++ = 'E'; *s++ = 'X'; *s++ = 'C'; *s++ = '1'; *s++ = ' ';
	{
		unsigned long v[7] = { esr, far, pc, lr, sp, ins1, ins2 };

		for (i = 0; i < 7; i++) {
			int b;
			for (b = 60; b >= 0; b -= 4)
				*s++ = hexd[(v[i] >> b) & 0xF];
			*s++ = ' ';
		}
	}
	*s++ = '\n';
	*s = 0;

	s = (char *)(base + 0xB080UL);
	*s++ = 'E'; *s++ = 'X'; *s++ = 'C'; *s++ = '2'; *s++ = ' ';
	{
		unsigned long v[6] = { vec, hp0, hp1, ctlr, ig1, pstate };

		for (i = 0; i < 6; i++) {
			int b;
			for (b = 60; b >= 0; b -= 4)
				*s++ = hexd[(v[i] >> b) & 0xF];
			*s++ = ' ';
		}
	}
	*s++ = '\n';
	*s = 0;
	zj_flush_range(base + 0xB000UL, base + 0xB080UL + 0x80UL);
}

void zijin_fault_dump(unsigned long a, unsigned long b, unsigned long c,
		      unsigned long d)
{
	unsigned long base = zj_page();
	volatile unsigned long *p;

	if (!base)
		return;
	p = (volatile unsigned long *)base;
	p[0xB100 / 8] = 0x544C4146UL; /* "FLAT" LE marker slot */
	p[0xB108 / 8] = a;
	p[0xB110 / 8] = b;
	p[0xB118 / 8] = c;
	p[0xB120 / 8] = d;
	zj_flush_range(base + 0xB100UL, base + 0xB128UL);
	{
		volatile unsigned char *r = (volatile unsigned char *)(base + 0x0F20UL);
		*r = 'F';
	}
}

/* ---------------- checkpoints / boot counter ---------------- */

static void zj_cp_boot(void)
{
	unsigned long base = zj_page();
	volatile unsigned long *c;
	int i;

	if (!base)
		return;
	for (i = 0; i < 8; i++)
		((volatile char *)base)[i] = "PG230A_1"[i];
	/*
	 * ═══ zijin v233：bootcount 必须先校验再 +1 ═══
	 *
	 * 【v232 实测】slot 数组搬到 0x11000 之后，0x0F00..0x0F70 不再被 USB
	 * 取证代码覆盖（v231 的 1/32/13 谜团已解），但读回来的仍是垃圾：
	 *   0x0F08 = 14974132088694818047   0x0F40 = 7271981205628516983
	 *   0x0F50 = 7271981205628516983（nonce，与 v2 同值）
	 * 原因就在下面这两行：`*c = *c + 1` 是**读-改-写**，而这块 DRAM 跨重启
	 * 不清零，初值是**上一轮遗留的垃圾** ⟹ 垃圾 +1 还是垃圾。v217 只修了
	 * "zj_cp_boot() 没执行"（当时 zj_page() 恒 0），**没修"初值是垃圾"**。
	 *
	 * 【修法】加合法性上界：真实 bootcount 不可能超过 0xFFFF（6.12 每轮
	 * bootloop 5~7 次，跑一万轮也才 7 万）。超界就当"初值不可信"，从 1 重新
	 * 起算；正常范围内才 +1。这样既保住跨重启计数，又不会被垃圾污染。
	 */
	c = (volatile unsigned long *)(base + 0x0F08UL);
	*c = (*c < 0xFFFFUL) ? (*c + 1) : 1UL;
	c = (volatile unsigned long *)(base + 0x0F40UL);
	*c = (*c < 0xFFFFUL) ? (*c + 1) : 1UL;
	/* nonce（0x0F50）同样可能是垃圾，一并归一 */
	c = (volatile unsigned long *)(base + 0x0F50UL);
	if (*c > 0xFFFFUL)
		*c = *(volatile unsigned long *)(base + 0x0F40UL);
	/* v10: per-boot fresh log. The 0x9E00 cap (was 0x4E00, v12 extends into B seg) silently dropped every later
	 * write once the log filled (PG234E lost 6 of 7 boots' text and the
	 * death point). Resetting at boot start keeps the last boot's full
	 * trace visible. */
	{
		volatile unsigned int *alen = (volatile unsigned int *)(base + 0x1000UL);

		*alen = 0;
	}
	{
		volatile unsigned int *klen = (volatile unsigned int *)(base + 0xC000UL);

		*klen = 0;
	}
	{
		volatile unsigned int *tlen = (volatile unsigned int *)(base + 0xE000UL);

		*tlen = 0;
	}
	{
		/* v170：内核期专用日志区每次开机清零（否则上一轮的内容会混进来） */
		volatile unsigned int *kl = (volatile unsigned int *)(base + 0x12B00UL);

		kl[0] = 0x474F4C4BUL;	/* "KLOG" */
		kl[1] = 0;
	}
	{
		/*
		 * ═══ zijin v286：撤掉 v285 的 FIX3 key120..127 清理 ═══
		 *
		 * 【为什么撤】v285 的进程普查判据放 FIX3 key120..127，被
		 *   `arm-smmu.c` 的 `zj_smmu_cur()`（**间接**写 `zj_fix3(key,val)`，
		 *   字面量 grep 查不到）覆盖 ⟹ 实测读到 0xA11CE101 等陌生值，
		 *   判据全废。v286 已把普查搬到独立的 0x10C00 区（自带"首次写入前
		 *   整区清零 + 落哨兵"），这里不再需要动 FIX3。
		 *
		 * 【教训（铁律 11 补强）】普查判据 key 占用时，**必须同时**查
		 *   `zj_fix3(数字` 的字面量写法 **和** 所有间接写法（宏包装、
		 *   `zj_fix3(key, val)` / `zj_fix3(i, 0)` / `zj_fix3(base + n)`）。
		 *   v284/v285 两轮都只查了字面量，连续踩坑。
		 */
	}
	zj156_w("BOOT", (unsigned long)*(volatile unsigned long *)(base + 0x0F40UL), 0, 0);
	/* v9: flush every cache line we touched (0x0F08/0x0F40 lines were
	 * previously never written back and got lost on warm reset). */
	zj_flush_range(base, base + 0x48UL);
	zj_flush_range(base + 0x0F00UL, base + 0x0F48UL);
	zj_flush_range(base + 0x1000UL, base + 0x1008UL);
}

static unsigned long zj_tick_t0;
static unsigned long zj_tick_n;
static unsigned long zj_prog_j;
int zj_guard_arm = 1;

void zj_cp(int id)
{
	unsigned long base;
	volatile unsigned char *p;
	unsigned long tmp = 0UL;

	/*
	 * EL1 IRQ/FIQ entry repeats CP7. The text throttle runs only after
	 * the mailbox translation, store and dc civac + dsb sy. Leave the
	 * early progress guard and non-running states on the original path;
	 * the independent heartbeat and zj_tick_guard() still run.
	 */
	if (id == 7 && !zj_irq_verbose())
		return;

	base = zj_page();
	if (!base)
		return;
	p = (volatile unsigned char *)(base + 0x0F00UL + id);
	*p = (unsigned char)(0xC0 + id);
	zj_mb_sync(base + 0x0F00UL + (unsigned long)id);
	zj156_w("CP", (unsigned long)id, 0, 0);
	if (id == 2) {
		zj_va_ok = 1;
		zj_sysreg_dump();
		asm volatile("mov %0, sp" : "=r"(tmp));
		zijin_init_sp = tmp;
	}
	/* v9: checkpoint = progress heartbeat for the stall guard. */
	zj_prog_j = jiffies ? jiffies : 1;
	if (id == 3)
		WRITE_ONCE(zj_guard_arm, 0);
}

void zj_reason(char r)
{
	unsigned long base = zj_page();
	volatile unsigned long *p;

	if (!base)
		return;
	p = (volatile unsigned long *)base;
	*(volatile unsigned char *)(base + 0x0F20UL) = (unsigned char)r;
	if (zj_tick_t0)
		p[0x0F28 / 8] = (unsigned long)(jiffies - zj_tick_t0);
	p[0x0F30 / 8] = zj_tick_n;
	zj_flush_range(base + 0x0F20UL, base + 0x0F38UL);
}

/* ---------------- v141: 每启动 nonce + 阶段标记 ----------------
 * 邮箱页跨重启不清，0xB800/0x12000 的历史值会把新鲜证据污染掉。
 * 每次启动在 hook 安装时写 nonce 并清掉 panic 证据区：
 *   0x0F50 u64 boot nonce（= 安装时的 bootcount）
 *   0x0F48 u64 stage（阶段标记，逐点覆盖）
 *   0x12000/0x12200 置 0xDEAD 表示"已清空、本次未 dump"
 */
#define ZJ_NONCE_OFF	0x0F50UL
#define ZJ_BUILD_SIG	0xF29000UL
#define ZJ_STAGE_OFF	0x0F48UL
#define ZJ_PD_DESC	0x12000UL
#define ZJ_PD_LOG	0x12200UL
#define ZJ_PD_LOGCAP	0x1D00UL
#define ZJ_PD_CLEARED	0xDEADBEEFUL

void zj_stage(unsigned long v)
{
	unsigned long base = zj_page();

	if (!base)
		return;
	*(volatile unsigned long *)(base + ZJ_STAGE_OFF) = v;
	zj_flush_range(base + ZJ_STAGE_OFF, base + ZJ_STAGE_OFF + 8UL);
}

unsigned long zj_nonce_get(void)
{
	unsigned long base = zj_page();

	if (!base)
		return 0;
	return *(volatile unsigned long *)(base + ZJ_NONCE_OFF);
}

void zj_panic_mark(void)
{
	unsigned long base = zj_page();

	if (base) {
		*(volatile unsigned long *)(base + 0xB800UL) = 0x43494E4150UL;
		zj_flush_range(base + 0xB800UL, base + 0xB808UL);
	}
	zj_reason('P');
}

/* ---------------- tick guard / panic hook ---------------- */

void zj_tick_guard(void)
{
	zj_tick_n++;
	/* v14: liveness heartbeat, 1 line per 256 ticks */
	if ((zj_tick_n & 255U) == 0)
		zj156_w("HB", zj_tick_n, (unsigned long)jiffies, 0);
	if (!zj_tick_t0)
		zj_tick_t0 = jiffies ? jiffies : 1;
	if (!zj_prog_j)
		zj_prog_j = zj_tick_t0;
	/* v9: stall detector. v8's guard compared against the *first* tick,
	 * i.e. it unconditionally reset 30s after boot; v9 tracks the last
	 * checkpoint (progress heartbeat) instead, so only a real stall (no
	 * CP progress for 60s) resets. Disarmed at zj_cp(3) (past the death
	 * window) so a healthy long-running boot is never reset. 60s covers
	 * slow calibrate_delay. */
	if (READ_ONCE(zj_guard_arm) && zj_prog_j &&
	    (long)(jiffies - zj_prog_j) > 60L * (long)HZ) {
		zj_reason('T');
		zj_reset();
	}
}

/* ---------------- v140: panic 现场搬运（kmsg_dumper） ----------------
 * panic() 的顺序是：panic_notifier_list → kmsg_dump(KMSG_DUMP_PANIC)。
 * 所以 notifier 里绝不能立刻 reset（旧版就是这么把 oops 文本丢掉的）。
 * 这里注册一个 kmsg dumper，在 dump 回调里把 log buffer 抄进邮箱页：
 *   +0x12000 u32 desc_len, +0x12004 desc 字符串（panic 的 description）
 *   +0x12200 u32 log_len,  +0x12204 日志文本（最多 0x1D00 字节）
 * 抄完再 reset。
 */
#define ZJ_PD_DESC	0x12000UL
#define ZJ_PD_LOG	0x12200UL
#define ZJ_PD_LOGCAP	0x1D00UL

static struct kmsg_dumper zj_kdumper;
int zj_kdumper_ok;

static void zj_kdumper_dump(struct kmsg_dumper *d,
			    struct kmsg_dump_detail *detail)
{
	unsigned long base = zj_page();
	struct kmsg_dump_iter iter;
	const char *desc = detail ? detail->description : NULL;
	size_t dl = 0, out = 0, n;
	char line[1024];

	if (!base) {
		zj_reset();
		return;
	}

	if (desc) {
		dl = strlen(desc);
		if (dl > 0xFCUL)
			dl = 0xFCUL;
		memcpy((void *)(base + ZJ_PD_DESC + 4UL), desc, dl);
	}
	*(volatile unsigned int *)(base + ZJ_PD_DESC) = (unsigned int)dl;

	kmsg_dump_rewind(&iter);
	while (kmsg_dump_get_line(&iter, true, line, sizeof(line), &n)) {
		if (!n)
			continue;
		if (out + n > ZJ_PD_LOGCAP)
			break;
		memcpy((void *)(base + ZJ_PD_LOG + 4UL + out), line, n);
		out += n;
	}
	*(volatile unsigned int *)(base + ZJ_PD_LOG) = (unsigned int)out;

	*(volatile unsigned long *)(base + 0x0F38UL) =
		(unsigned long)(detail ? detail->reason : 0);
	*(volatile unsigned long *)(base + 0xB800UL) = 0x43494E4150UL;

	zj_flush_range(base + ZJ_PD_DESC, base + ZJ_PD_DESC + 4UL + dl);
	zj_flush_range(base + ZJ_PD_LOG, base + ZJ_PD_LOG + 4UL + out);
	zj_flush_range(base + 0xB800UL, base + 0xB808UL);
	zj_flush_range(base + 0x0F38UL, base + 0x0F40UL);
	zj_reason('P');
	zj_reset();
}

/* ---------------- v143: arm64 die notifier（不依赖 kmsg_dump 抓现场） ----------------
 * oops/panic 时把异常现场抄进邮箱页 0x12400：
 *   +0x00 u64 magic "ZDIE"
 *   +0x08 u64 die val(通知值)
 *   +0x10 u64 pc / +0x18 lr / +0x20 sp / +0x28 fp / +0x30 pstate
 *   +0x38 u64 trapnr | (err<<32)
 *   +0x40.. x0..x30（31 个）
 *   +0x140.. 内核栈 96 个 u64（从 sp 起）
 * 事后用 System.map 把 pc/lr 和栈里落在内核代码段的地址反解成符号。
 */
#define ZJ_DIE_OFF	0x12400UL
#define ZJ_DIE_WORDS	(96 + 40)

static int zj_die_nb(struct notifier_block *nb, unsigned long val, void *data)
{
	struct die_args *args = data;
	struct pt_regs *regs = args ? args->regs : NULL;
	unsigned long base = zj_page();
	unsigned long *p;
	int i;

	(void)nb;
	if (!base || !regs)
		return NOTIFY_DONE;

	p = (unsigned long *)(base + ZJ_DIE_OFF);
	p[0] = 0x5a444945UL;
	p[1] = val;
	p[2] = (unsigned long)regs->pc;
	p[3] = (unsigned long)regs->regs[30];
	p[4] = (unsigned long)regs->sp;
	p[5] = (unsigned long)regs->regs[29];
	p[6] = (unsigned long)regs->pstate;
	p[7] = (unsigned long)(args->trapnr & 0xffffffff) |
	       ((unsigned long)args->err << 32);
	for (i = 0; i < 31; i++)
		p[8 + i] = (unsigned long)regs->regs[i];
	/* The spare word before the stack survives clearing p[0] on reboot. */
	p[39] = (ZJ_BUILD_SIG << 32) |
		(*(volatile unsigned long *)(base + ZJ_NONCE_OFF) & 0xffffffffUL);

	if (regs->sp && zj_va_mapped((unsigned long)regs->sp)) {
		unsigned long *sp = (unsigned long *)regs->sp;

		for (i = 0; i < 96; i++)
			p[40 + i] = sp[i];
	}
	zj_flush_range(base + ZJ_DIE_OFF, base + ZJ_DIE_OFF + ZJ_DIE_WORDS * 8UL);
	return NOTIFY_DONE;
}

static struct notifier_block zj_die_blk = {
	.notifier_call = zj_die_nb,
	.priority = 0x7fffffff,
};

/* ---------------- v145: 心跳（判断卡死时刻） ----------------
 * 每 2s 覆盖写：0x0F58 = jiffies，0x0F60 = 计数，0x0F68 = system_state|online cpus
 * 复位后最后值 = 内核最后一次活着的时刻。
 */
#define ZJ_HB_JIFF	0x0F58UL
#define ZJ_HB_CNT	0x0F60UL
#define ZJ_HB_MISC	0x0F68UL

static unsigned long zj_hb_cnt;

/* v146: 心跳时顺便采样 APCS WDT（0x17c10000）寄存器，判断"2 分钟复位"是不是它咬的 */
#define ZJ_WDT_PHYS	0x17c10000UL
#define ZJ_WDT_OFF	0x12600UL

static void zj_hb_work(struct work_struct *w)
{
	unsigned long base = zj_page();

	zj_hb_cnt++;
	if (base) {
		*(volatile unsigned long *)(base + ZJ_HB_JIFF) = jiffies;
		*(volatile unsigned long *)(base + ZJ_HB_CNT) = zj_hb_cnt;
		*(volatile unsigned long *)(base + ZJ_HB_MISC) =
			((unsigned long)system_state << 8) |
			(unsigned long)num_online_cpus();
		zj_flush_range(base + ZJ_HB_JIFF, base + ZJ_HB_JIFF + 24UL);

		/* v149: 删掉 v146 的 APCS WDT 采样 —— 实测 readl(0x17c10000)
		 * 会把该 CPU 静默挂死（心跳只跑 1 次、无 abort 无 panic）。
		 * 那个块在本板未被任何驱动 claim，读它是给自己挖坑。
		 */
	}
	schedule_delayed_work((struct delayed_work *)w, msecs_to_jiffies(2000));
}

static DECLARE_DELAYED_WORK(zj_hb_wq, zj_hb_work);

/* ---------------- v151: 固定判据槽（不滚动，防早拍证据被挤掉） ----------------
 * 教训：0xE000 kwlog 是**滚动**的（满 0x1FF0 丢前半段）。dispcc probe 发生在
 * device_initcall，很早；之后 dwc3 的 v117 心跳行把窗口刷满，那行就没了
 * （v150 实测：dispcc_bound=1 但 kwlog 里 zj-dispcc 出现 0 次）。
 * 所以关键判据必须落在固定槽：
 *   0x12900 u64 magic 'FIXD'
 *   0x12908.. 每项 (u32 key, u32 val) 共 32 项；key 见 zj_fix_key
 *   （v169 从 16 提到 32：panel 点亮需要 supply/reset/oncmd/bright 等 12 个新判据，
 *     旧的 16 个槽只剩 0/10/12-15 空闲。区域末尾 0x12900+(1+32)*8 = 0x12A08，
 *     仍在 20 页邮箱内，且 0x12800 的 RST! 区只到 0x12870，不会重叠。）
 */
#define ZJ_FIX_OFF	0x12900UL
#define ZJ_FIX_MAGIC	0x46495844UL	/* "FIXD" */
/* v172：40 -> 48。区域末尾 0x12900+(1+48)*8 = 0x12A88 < 0x12B00(KLOG)，不重叠。
 * v174：48 -> 63（硬上限）。0x12900+(1+62)*8 = 0x12AF8 < 0x12B00；
 *       key=63 会正好落到 0x12B00 撞上 KLOG 头，所以 ZJ_FIX_N 最大只能是 63。 */
#define ZJ_FIX_N	63

/* key 编码：避免依赖字符串 */
#define ZJF_DISPCC_PROBE	1	/* val=1 表示 probe 被调用 */
#define ZJF_DISPCC_RET		2	/* val=probe 返回值 */
#define ZJF_DSI_CTRL_PROBE	3
#define ZJF_DSI_CTRL_RET	4
#define ZJF_DSI_PHY_PROBE	5
#define ZJF_DSI_PHY_RET		6
#define ZJF_PANEL_PROBE		7
#define ZJF_PANEL_RET		8
#define ZJF_HDMI_PROBE		9
#define ZJF_HDMI_RET		10
#define ZJF_RESERVED11		11
/* v169 panel 点亮链路（panel-xiaomi-k9e.c） */
#define ZJF_SUPPLY_RET		12	/* 首条失败的 regulator 调用返回值；0=三条轨全 OK */
#define ZJF_SUPPLY_OK		13	/* 1=三条轨全部 set_voltage+enable 成功 */
#define ZJF_RESET_RET		14	/* reset-gpios 获取返回值 */
#define ZJF_RESET_DONE		15	/* 1=复位序列跑完 */
#define ZJF_PREP_RET		16	/* drm_panel prepare() 返回值 */
#define ZJF_ONCMD_RET		17	/* on-command 下发返回值；0=70 条全发完 */
#define ZJF_ONCMD_IDX		18	/* on-command 失败的那条序号；-1=无失败 */
#define ZJF_BRIGHT_RET		19	/* DCS 0x51 亮度返回值 */
#define ZJF_ENABLE_RET		20	/* drm_panel enable() 返回值 */
#define ZJF_DISABLE_RET		21	/* drm_panel disable() 返回值 */
#define ZJF_ONCMD_CNT		22	/* on-command 条数（应为 70） */
#define ZJF_OFFCMD_IDX		23	/* off-command 失败的那条序号 */

/* v170 fbdev / modeset 链路（drm_fb_helper.c + msm_fbdev.c）
 * 背景：v169 实测 k9e_prepare()/enable() 一次都没被调用；追下去发现
 * CONFIG_DRM_FBDEV_EMULATION 未开 ⟹ msm_fbdev_setup() 是空 inline，
 * 内核侧根本没有任何东西会做初始 modeset。v170 打开该选项并显式 commit，
 * 这 8 个槽用来定位这条新链路走到哪一步。 */
#define ZJF_FBCFG_ENTER		24	/* 1=drm_fb_helper_initial_config() 被调用 */
#define ZJF_FBCFG_RET		25	/* initial_config() 返回值 */
#define ZJF_FBPROBE_RET		26	/* single_fb_probe()（=msm_fbdev_create）返回值 */
#define ZJF_FBREG_RET		27	/* register_framebuffer() 返回值 */
#define ZJF_FBDEFERRED		28	/* 1=deferred_setup（-EAGAIN，等下一次 hotplug） */
#define ZJF_FBNUMCONN		29	/* dev->mode_config.num_connector */
#define ZJF_FBHASFB		30	/* 1=fb_helper->fb 非空 */
#define ZJF_COMMIT_RET		31	/* v170 显式 drm_client_modeset_commit() 返回值 */

/* v171：commit 之后的下一段（modeset 真正开始点灯） */
#define ZJF_MS_CONN_ID		32	/* client->modeset[0].connector->base.id */
#define ZJF_MS_CRTC_ID		33	/* client->modeset[0].crtc->base.id */
#define ZJF_PLANE_ADDR0		34	/* DPU 拿到的 plane0 基址（iova 或物理地址） */
#define ZJF_ASPACE_NULL		35	/* 1=aspace 为 NULL（无 IOMMU，走物理地址分支） */
#define ZJF_MS_NUMCONN		37	/* client->modesets[0].num_connectors */
#define ZJF_CRTC_ENABLE		36	/* 1=dpu_crtc_enable() 被调用 */
#define ZJF_PANEL_BRIDGE	38	/* 1=drm_panel_bridge_pre_enable() 被调用 */
#define ZJF_VRAM_MB		39	/* priv->vram.size（MB），0=没有 VRAM carveout */

/* v172：面板供电细分。v171 实测 key12 supply_ret=-22(-EINVAL) 且 kwlog 明确是
 * "setvolt pm8350c_l13 ret=-22"，但无法区分是
 *   (A) shim 轨注册成功、但 cmd_db 查不到资源名 ⟹ vrm_addr==0 ⟹ zj_vrm_set_voltage 直接 -EINVAL；
 *   (B) 轨根本没注册 ⟹ regulator_get() 拿到 dummy ⟹ regulator_set_voltage_unlocked 在
 *       "没有 set_voltage/set_voltage_sel op" 处 -EINVAL（core.c:3815-3819）。
 * 两条路径都不打任何日志，所以本轮把 set_voltage / enable 拆成独立槽并继续往下走。 */
#define ZJF_SETV_RET		40	/* 首个失败的 regulator_set_voltage() 返回值；0=三条全 OK */
#define ZJF_SETV_IDX		41	/* set_voltage 失败的那条轨序号；-1=无失败 */
#define ZJF_EN_RET		42	/* 首个失败的 regulator_enable() 返回值；0=三条全 OK */
#define ZJF_EN_IDX		43	/* enable 失败的那条轨序号；-1=无失败 */
#define ZJF_SETV_CNT		44	/* set_voltage 成功的条数（应为 3） */
#define ZJF_EN_CNT		45	/* enable 成功的条数（应为 3） */
#define ZJF_HOTPLUG_COMMIT	46	/* 1=drm_fb_helper_hotplug_event() 触发的 commit 被记录到 */
#define ZJF_RESERVED47		47

/* v174：纯取证。v173 的文本日志已到容量极限（klog 5360B 写满、0xC000/0xE000
 * 各只留十几行），shim 的 "zj-usb v59 rail ..." 行和 refgen 的 probe 结果全被冲掉，
 * 所以这一轮把关键事实直接写进固定槽，不依赖文本日志。 */
#define ZJF_PHY_RESREG		0	/* 低16位=dsi_phy_enable_resource() ret，高16位=PHY regulator_bulk_enable() ret */
#define ZJF_PHY_STATUS		10	/* dsi_7nm_phy_enable() 轮询 REFGEN 时读到的 PHY_STATUS 完整值 */
#define ZJF_REFGEN_CTRL5_PRE	47	/* 轮询 REFGEN 之前重读的 PWRDWN_CTRL5(0x80) 原值 */
#define ZJF_REFGEN_ENTER	48	/* 1=qcom_refgen_probe() 被调用 */
#define ZJF_REFGEN_RET		49	/* qcom_refgen_probe() 返回码；-999=从未进入 */
#define ZJF_REFGEN_REG_RET	50	/* devm_regulator_register() 返回码；0=成功 */
#define ZJF_REFGEN_RAW		51	/* probe 时读到的 REFGEN_REG_PWRDWN_CTRL5(0x80) 原值 */
#define ZJF_DSI_VER		52	/* DSI 硬件版本 (major<<8)|minor */
#define ZJF_DSI_CFG_HASREFGEN	53	/* 选中的 cfg 的 regulator_data 里有没有 "refgen" */
#define ZJF_DSI_NUMREG		54	/* 选中的 cfg->num_regulators */
#define ZJF_DSI_BULKGET_RET	55	/* devm_regulator_bulk_get_const() 返回码 */
#define ZJF_SHIM_RAILS		56	/* zj_rails_probe() 成功注册的轨数 */
#define ZJF_SHIM_NAMEMASK	57	/* bit0=有 pm8350c_l13 bit1=有 pm8350c_l12 bit2=有 pm7325_l16 */
#define ZJF_SHIM_ADDRMASK	58	/* 同上，但要求 vrm_addr!=0 */
#define ZJF_SHIM_L13_MAXMV	59	/* 低16位=DT regulator-max-microvolt(mV)，高16位=注册后 constraints->max_uV(mV) */
#define ZJF_SHIM_L12_MAXMV	60
#define ZJF_SHIM_L16_MAXMV	61
#define ZJF_REFGEN_EN_CNT	62	/* refgen enable() 被调用的次数 */

/* ---------------- v177：FIX2 区域（key 0..22）----------------
 * FIX 区（0x12900，ZJ_FIX_N=63 已是硬上限）已经满了，v177 的取证放不下。
 * 邮箱里 0x12840..0x12900 这 192 字节是空的：
 *   ZJ_DIE_OFF=0x12400 + ZJ_DIE_WORDS(136)*8 = 0x12840（die 区末尾）
 *   ZJ_FIX_OFF=0x12900
 * ⟹ 空隙正好 0xC0 = 192B = 24 个 u64，零风险，不动 die / FIX / KLOG 任何区域。
 * 布局与 FIX 区一致：+0 = magic "FIX2"，+8*(1+key) = 槽值。
 */
#define ZJ_FIX2_OFF	0x12840UL
#define ZJ_FIX2_MAGIC	0x32584946UL	/* "FIX2" */
#define ZJ_FIX2_N	23

/* v177：方向已修正。v176 实测 key10 phy_status=0（PHY_STATUS 读出来全 0），
 * 但已排除「映射错位」：
 *   - REG_DSI_7nm_PHY_CMN_PHY_STATUS = 0x140 < overlay 的 dsi_phy 段 size 0x200
 *     ⟹ 0xae94400+0x140 在映射范围内，地址没错；
 *   - cfg.io_start = {0xae94400, 0xae96400} 只在 dsi_phy_get_id()（dsi_phy.c:615）
 *     里用来判 PHY index，io_start[1] 是**第二个 PHY 的基址**，不是 lane 基址
 *     ⟹ overlay 的 dsi_phy_lane=0xae94600 不是笔误。
 * 新怀疑：**MDSS PHY 的电源域（GDSC）没开**。
 *   - dsi_phy_5nm_8350_cfgs 的 ops 里**没有 .power_on**（dsi_phy_7nm.c:1262-1269）
 *     ⟹ dsi_phy_runtime_resume() 什么都不做；
 *   - 而基 DT 的真实 PHY 节点有 gdsc_base 段（0xaf01004 size 0x08），
 *     overlay 重建的 PHY 节点**没有这一段**。
 * 这一轮把这几件事一次钉死。 */
#define ZJF2_PHY_BASE		0	/* phy->base 物理地址 */
#define ZJF2_PHY_BASE_SIZE	1	/* phy->base_size */
#define ZJF2_PHY_LANE_BASE	2	/* phy->lane_base 物理地址 */
#define ZJF2_PHY_LANE_SIZE	3
#define ZJF2_PHY_PLL_BASE	4	/* phy->pll_base 物理地址 */
#define ZJF2_PHY_PLL_SIZE	5
#define ZJF2_PHY_ID		6	/* dsi_phy_get_id() 返回值 */
#define ZJF2_PM_STATUS		7	/* pm_runtime_status(&phy->pdev->dev) */
#define ZJF2_AHB_RATE		8	/* phy->ahb_clk 的 clk_get_rate() */
#define ZJF2_AHB_ENABLED	9	/* __clk_is_enabled(phy->ahb_clk) */
#define ZJF2_CMN_000		10	/* base + 0x000 读值 */
#define ZJF2_CMN_140		11	/* base + 0x140（= PHY_STATUS）读值 */
#define ZJF2_CMN_1FC		12	/* base + 0x1fc 读值（映射区最后一个 word） */
#define ZJF2_CMN_200		13	/* base + 0x200 读值（**故意越过映射边界**） */
#define ZJF2_LANE_000		14	/* lane_base + 0x000 读值 */
#define ZJF2_GDSC_AF01004	15	/* 基 DT gdsc_base(0xaf01004) 读值 */
#define ZJF2_GDSC_AF01000	16	/* 0xaf01000 读值（对照） */
#define ZJF2_NUM_REG		17	/* phy->cfg->num_regulators */
#define ZJF2_NUM_DSI_PHY	18	/* phy->cfg->num_dsi_phy */
#define ZJF2_QUIRKS		19	/* phy->cfg->quirks */
#define ZJF2_HAS_PHY_LANE	20	/* phy->cfg->has_phy_lane */
#define ZJF2_REG_EN_RET		21	/* PHY regulator_bulk_enable() 之后重读的 ret */
#define ZJF2_PHY_STATUS2	22	/* 轮询失败后**再等 1ms** 读的 PHY_STATUS */

void zj_fix(unsigned int key, long val)
{
	unsigned long base = zj_page();
	unsigned long *p;
	unsigned int i;

	if (!base || key >= ZJ_FIX_N)
		return;
	p = (unsigned long *)(base + ZJ_FIX_OFF);
	if (p[0] != ZJ_FIX_MAGIC) {
		p[0] = ZJ_FIX_MAGIC;
		for (i = 1; i <= ZJ_FIX_N; i++)
			p[i] = 0;
	}
	p[1 + key] = (unsigned long)val;
	zj_flush_range(base + ZJ_FIX_OFF, base + ZJ_FIX_OFF + (1 + ZJ_FIX_N) * 8UL);
}

void zj_fix2(unsigned int key, long val)
{
	unsigned long base = zj_page();
	unsigned long *p;
	unsigned int i;

	if (!base || key >= ZJ_FIX2_N)
		return;
	p = (unsigned long *)(base + ZJ_FIX2_OFF);
	if (p[0] != ZJ_FIX2_MAGIC) {
		p[0] = ZJ_FIX2_MAGIC;
		for (i = 1; i <= ZJ_FIX2_N; i++)
			p[i] = 0;
	}
	p[1 + key] = (unsigned long)val;
	zj_flush_range(base + ZJ_FIX2_OFF, base + ZJ_FIX2_OFF + (1 + ZJ_FIX2_N) * 8UL);
}

/* ---------------- v188：FIX3 区域（key 0..63）----------------
 * v187 的 48 个判据槽（100..147）整段被 USB 的
 *   zj_dwc3_regdump() -> zj_slot_blob(ZJ_SNAP_BASE(38) + id*ZJ_SNAP_SLOTS(152), ...)
 * 覆盖（id=0 占 38..189，id=1 占 190..341），48/48 静默丢失、白跑一轮。
 * slot 数组（0x200，ZJ_SLOT_N=432）已被 USB/zj_overlay 占到 34..341、393..431，
 * 没有足够大的无主连续段，所以新开一个独立区。
 *
 * 位置 0x10000：已实测确认无主（v187.bin 里 0xFFF4..0x12000 非零 8170/8204 字节，
 * 但内容是高熵 DRAM 垃圾、无 ASCII 无结构；所有 ZJ_*_OFF 宏与硬编码偏移
 * （0x200/0x1000/0xB000/0xB100/0xB800/0xC000/0xE000/0xF48/0xF50/0xF58/
 *  0x12000/0x12200/0x12400/0x12600/0x12700/0x12800/0x12840/0x12900/0x12B00）
 * 都不落在这里；全树 grep 0x10xxx/0x11xxx 在 init/ 与 drivers/usb/dwc3/ 下零命中）。
 * 占用 0x10000..0x10208，离 0x12000 的 panic 区还有 7KB 余量。
 * 布局与 FIX/FIX2 一致：+0 = magic "FIX3"，+8*(1+key) = 槽值。
 */
#define ZJ_FIX3_OFF	0x10000UL
#define ZJ_FIX3_MAGIC	0x33584946UL	/* "FIX3" */
/* v197：128 -> 256。key 128..255 此前无主（本轮之前全树最大只用到 127），
 * 占用 0x10000..0x10808，离 0x12000 的 panic 区还有 6KB 余量。 */
#define ZJ_FIX3_N	256

void zj_fix3(unsigned int key, long val)
{
	unsigned long base = zj_page();
	unsigned long *p;
	unsigned int i;

	if (!base || key >= ZJ_FIX3_N)
		return;
	p = (unsigned long *)(base + ZJ_FIX3_OFF);
	if (p[0] != ZJ_FIX3_MAGIC) {
		p[0] = ZJ_FIX3_MAGIC;
		/*
		 * ═══ zijin v233：自愈清零**不能碰 key255（签名）**═══
		 *
		 * 【v232 实测】转储里 key190/191/222 有正确值（8/1/9）但
		 * **key255 = 0**（期望 0xF1C0FF）。原因就在下面这个循环：
		 * 原来写的是 `i <= ZJ_FIX3_N`，而 ZJ_FIX3_N=256 ⟹ 循环到
		 * p[256] = **key255**，把 `zj_panic_hook_install()` 刚写进去的
		 * 签名抹掉了。
		 *
		 * key255 是"换版本才清 key128..254"的判据，签名丢了就意味着
		 * 下一轮换版本时**不会**清 128..254 ⟹ 跨启动取最大的语义失效。
		 *
		 * 【修法】只清到 p[255]（= key254），签名 p[256] 保留。
		 */
		for (i = 1; i < ZJ_FIX3_N; i++)
			p[i] = 0;
	}
	p[1 + key] = (unsigned long)val;
	zj_flush_range(base + ZJ_FIX3_OFF, base + ZJ_FIX3_OFF + (1 + ZJ_FIX3_N) * 8UL);
}

/*
 * v197：跨多次启动取最大值。
 * 实测 v195/v196 的 hang 点不同（v195 死在 fbdev initial_config，v196 死在
 * drm_dev_register 内部），而 bootcount 显示 6.12 每轮会**连续启动 5~7 次**
 * （ABL 的 bootloop 检测把它送进 fastboot）。也就是说单次转储只是随机抽样。
 * 用"保留最大值"记录粗粒度进度，一次转储就能看到**所有**启动里走到的最远处。
 * 步号必须单调递增，值 = 0xF19700 + 步号。
 */
void zj_fix3_max(unsigned int key, long val)
{
	unsigned long base = zj_page();
	unsigned long *p;
	unsigned int i;

	if (!base || key >= ZJ_FIX3_N)
		return;
	p = (unsigned long *)(base + ZJ_FIX3_OFF);
	if (p[0] != ZJ_FIX3_MAGIC) {
		p[0] = ZJ_FIX3_MAGIC;
		/* zijin v233：同 zj_fix3，自愈不能抹掉 key255 签名 */
		for (i = 1; i < ZJ_FIX3_N; i++)
			p[i] = 0;
	}
	if ((unsigned long)val > p[1 + key])
		p[1 + key] = (unsigned long)val;
	zj_flush_range(base + ZJ_FIX3_OFF, base + ZJ_FIX3_OFF + (1 + ZJ_FIX3_N) * 8UL);
}

/* ---------------- v147: 记录 cmdline 的 PON 复位原因 ----------------
 * ABL 把 bootinfo.pureason / bootinfo.pdreason 放进 cmdline。
 * 每次启动把当前值写到 0x12700，把上一次的值轮转到 0x12710 ——
 * 连跑两次 6.12 后，0x12710 里就是"上一次（含崩溃那次）启动"的 reason。
 */
#define ZJ_PUR_NOW	0x12700UL
#define ZJ_PUR_PREV	0x12710UL

extern char *saved_command_line;

static unsigned long zj_find_hex(const char *s, const char *key)
{
	const char *p = strstr(s, key);

	if (!p)
		return 0xFFFFFFFFFFFFFFFFUL;
	return simple_strtoul(p + strlen(key), NULL, 16);
}

/* ---------------- v148: 谁让内核复位的？----------------
 * register_restart_handler 会在 kernel_restart()/emergency_restart() 时被调用，
 * data 是重启命令字符串（用户态 reboot(2)/init 写 sys.powerctl 都走这里）。
 * 命中就写 0x12800：magic 'RST!' + 命令字符串（最多 96 字节）+ jiffies。
 * 复位后读到 magic => 是软件要求重启；读不到 => 硬件复位。
 */
#ifdef CONFIG_ZIJIN_RESTART_ONLY
/* Keep clear of both the old RST!/die overlap and the USB event block. */
#define ZJ_RESULT_OFF 0x11dc0UL
#define ZJ_RESULT_MAGIC 0x5a4a343435525354ULL
struct zj_result {
	u64 magic, cookie, target;
	s64 rc;
	u64 tick, check;
};
static struct zj_result zj_previous;
static u64 zj_cookie;

static u64 zj_check_result(const struct zj_result *r)
{
	return ~(r->magic ^ r->cookie ^ r->target ^ r->rc ^ r->tick);
}

void zj_restart_result(u8 target, int rc);
void zj_restart_result(u8 target, int rc)
{
	unsigned long base = zj_page();
	struct zj_result r = { ZJ_RESULT_MAGIC, zj_cookie, target, rc, jiffies, 0 };

	if (!base || !zj_cookie)
		return;
	r.check = zj_check_result(&r);
	memcpy((void *)(base + ZJ_RESULT_OFF), &r, sizeof(r));
	zj_flush_range(base + ZJ_RESULT_OFF, base + ZJ_RESULT_OFF + sizeof(r));
}

void zj_restart_history(struct seq_file *s);
void zj_restart_history(struct seq_file *s)
{
	const struct zj_result *r = &zj_previous;

	seq_printf(s, "cookie=%016llx", zj_cookie);
	if (r->magic == ZJ_RESULT_MAGIC && r->cookie && r->check == zj_check_result(r))
		seq_printf(s, " prior=%016llx target=%#llx verify_rc=%lld tick=%llu",
			   r->cookie, r->target, r->rc, r->tick);
	else
		seq_puts(s, " prior=missing");
	seq_putc(s, '\n');
}

static int __init zj_rst_init(void)
{
	unsigned long base = zj_page();

	BUILD_BUG_ON(ZJ_SLOT_OFF + 8 + 8 * ZJ_SLOT_N > ZJ_RESULT_OFF);
	BUILD_BUG_ON(ZJ_RESULT_OFF + sizeof(zj_previous) > 0x11e00);
	if (base) {
		memcpy(&zj_previous, (void *)(base + ZJ_RESULT_OFF), sizeof(zj_previous));
		WRITE_ONCE(*(u64 *)(base + ZJ_RESULT_OFF), 0);
		zj_flush_range(base + ZJ_RESULT_OFF, base + ZJ_RESULT_OFF + 8);
		zj_cookie = get_random_u64() ?: 1;
	}
	return 0;
}
#else
#define ZJ_RST_OFF	0x12800UL
#define ZJ_RST_MAGIC	0x52535421UL	/* "RST!" */

static int zj_restart_nb(struct notifier_block *nb, unsigned long action,
			 void *data)
{
	unsigned long base = zj_page();
	const char *cmd = data;
	size_t n = 0;

	(void)nb;
	(void)action;
	if (!base)
		return NOTIFY_DONE;

	*(volatile unsigned long *)(base + ZJ_RST_OFF) = ZJ_RST_MAGIC;
	*(volatile unsigned long *)(base + ZJ_RST_OFF + 8UL) = jiffies;
	if (cmd) {
		while (n < 96 && cmd[n])
			n++;
		memcpy((void *)(base + ZJ_RST_OFF + 16UL), cmd, n);
	}
	*(volatile unsigned long *)(base + ZJ_RST_OFF + 120UL) = n;
	zj_flush_range(base + ZJ_RST_OFF, base + ZJ_RST_OFF + 128UL);
	pr_info("zj-rst restart-handler cmd=%s\n", cmd ? cmd : "(null)");
	return NOTIFY_DONE;
}

static struct notifier_block zj_restart_blk = {
	.notifier_call = zj_restart_nb,
	.priority = 0x7fffffff,
};

static int __init zj_rst_init(void)
{
	register_restart_handler(&zj_restart_blk);
	return 0;
}
#endif
late_initcall(zj_rst_init);

/* ---------------- v217：haven 虚拟看门狗（qcom,hh-watchdog） ----------------
 *
 * 【为什么怀疑它】
 *   5.4 跑的是 drivers/virt/haven/hh_virt_wdt.c（compatible "qcom,hh-watchdog"，
 *   实测设备挂在 hypervisor 总线上：hypervisor:qcom,hh-watchdog），它用 SMCCC 喂狗；
 *   5.4 的 /proc/config.gz 里 CONFIG_QCOM_WDT_CORE=y + CONFIG_QCOM_SOC_WATCHDOG=y。
 *   6.12 整棵树**没有** haven（drivers/virt 下只有 gunyah），CONFIG_QCOM_WDT 也没开
 *   ⟹ 没有任何人喂这只狗。
 *
 * 【v216 的复位证据（全部实测）】
 *   bootinfo.pureason：v216 本次 = 0x80011（bit19 = 热复位），PREV = 0x800001（bit23 = 冷启动）
 *   ⟹ 本轮**确实发生过一次没人认领的热复位**（冷启动 → 热复位 → 再启动）。
 *   同时：0x12800 RST! 区 magic = 0xa6711722 ≠ 0x52535421 ⟹ 不是内核/用户态 restart；
 *         0x0F20 REASON = 0x00、0xB800 PANIC 空、0x12400 无 die ⟹ 不是 panic/oops。
 *   ⟹ 只剩"硬件/虚拟看门狗咬"这一类。
 *
 * 【SMCCC ID】照抄 5.4 hh_virt_wdt.c 的宏：
 *   ARM_SMCCC_CALL_VAL(ARM_SMCCC_FAST_CALL, ARM_SMCCC_SMC_32,
 *                      ARM_SMCCC_OWNER_VENDOR_HYPERVISOR, n)
 *   = (1<<31) | (0<<30) | (3<<24) | n
 *   ⟹ CONTROL=0x83000005  STATUS=0x83000006  PET=0x83000007  SET_TIME=0x83000008
 *   本轮只做 STATUS（只读）+ PET（喂狗），**不改** bark/bite 时间。
 *
 * 【判据】key240 = status.a1（bit0 = 已使能，bit31 = 已超时）
 *        key241 = status.a2（上次喂狗之后经过的 ms）
 *        key242 = 喂狗次数        key243 = PET 返回的 a0（0 = 成功）
 */
#define ZJ_HH_WDT_STATUS	0x83000006UL
#define ZJ_HH_WDT_PET		0x83000007UL

static void zj_hh_wdt_query(const char *tag)
{
	struct arm_smccc_res res;

	arm_smccc_1_1_smc(ZJ_HH_WDT_STATUS, 0, &res);
	zj_fix3(241, (long)res.a1);
	zj_fix3(242, (long)res.a2);
	pr_info("zj-hhwdt v231 %s status a0=0x%lx a1=0x%lx a2=0x%lx ctl=%lu tslp=%lu expired=%lu\n",
		tag, res.a0, res.a1, res.a2,
		res.a1 & 1UL, res.a2, (res.a1 >> 31) & 1UL);
}

static int __init zj_hh_wdt_init(void)
{
	if (!zj_page())
		return 0;

	/*
	 * v217 实测：status.a1 = 0（**没使能**）、PET 返回 -1（hypervisor 不认）。
	 * ⟹ 这只狗不是"38s 重启"的原因（那其实是用户手动重启），
	 *   继续每 1s 喂只会把 0xE000 kwlog 刷满（v217 实测 141 行全是 pet 日志，
	 *   把 USB 的关键行全挤掉了）。v218 只保留一次状态查询，不喂狗。
	 */
	zj_hh_wdt_query("late");
	return 0;
}
late_initcall(zj_hh_wdt_init);

static int __init zj_purreason_init(void)
{
	unsigned long base = zj_page();
	unsigned long pr, pd, old_pr, old_pd;

	if (!base)
		return 0;

	if (!saved_command_line) {
		pr_info("zj-pur no cmdline\n");
		return 0;
	}

	pr = zj_find_hex(saved_command_line, "bootinfo.pureason=");
	pd = zj_find_hex(saved_command_line, "bootinfo.pdreason=");

	old_pr = *(volatile unsigned long *)(base + ZJ_PUR_NOW);
	old_pd = *(volatile unsigned long *)(base + ZJ_PUR_NOW + 8UL);
	*(volatile unsigned long *)(base + ZJ_PUR_PREV) = old_pr;
	*(volatile unsigned long *)(base + ZJ_PUR_PREV + 8UL) = old_pd;
	*(volatile unsigned long *)(base + ZJ_PUR_NOW) = pr;
	*(volatile unsigned long *)(base + ZJ_PUR_NOW + 8UL) = pd;
	zj_flush_range(base + ZJ_PUR_NOW, base + ZJ_PUR_NOW + 32UL);

	pr_info("zj-pur now pureason=0x%lx pdreason=0x%lx prev=0x%lx/0x%lx\n",
		pr, pd, old_pr, old_pd);
	return 0;
}
late_initcall(zj_purreason_init);

static int __init zj_hb_init(void)
{
	schedule_delayed_work(&zj_hb_wq, msecs_to_jiffies(2000));
	return 0;
}
late_initcall(zj_hb_init);

static int zj_panic_nb(struct notifier_block *nb, unsigned long action, void *data)
{
	unsigned long base = zj_page();

	(void)nb;
	(void)action;
	(void)data;
	if (base) {
		*(volatile unsigned long *)(base + 0xB800UL) = 0x43494E4150UL;
		zj_flush_range(base + 0xB800UL, base + 0xB808UL);
	}
	zj_reason('P');
	/* dumper 已注册就交给它搬完日志再 reset（它自己会 reset） */
	if (!zj_kdumper_ok)
		zj_reset();
	return NOTIFY_DONE;
}

static struct notifier_block zj_panic_blk = {
	.notifier_call = zj_panic_nb,
	.priority = 0x7fffffff,
};

/* ---------------- v223：读 /data/tombstones（gatekeeper SIGABRT 的现场） ----------------
 *
 * 【为什么】v222 的过滤日志只有 5 行，且 0xC000 镜像证实 /dev/kmsg 每轮只有十几行
 * ⟹ 用户态的 abort 原因**根本不进 /dev/kmsg**（只有 logcat / crash_dump 有）。
 *
 * 【v222 实测的黑屏链条】
 *   - init 起 `gatekeeper-1-0`（= /vendor/bin/hw/android.hardware.gatekeeper@1.0-service-qti，
 *     class early_hal）后立刻 "received signal 6"（SIGABRT）并被 signal 9 杀掉，反复重启；
 *   - `android.security.maintenance`（5.4 上由 **keystore2** 注册，接口 IKeystoreMaintenance）
 *     在 6.12 上从未注册 ⟹ vold 无限重试 ⟹ **system_server 从未启动** ⟹ 黑屏；
 *   - gatekeeper HAL（android.hardware.gatekeeper@1.0-impl-qti.so）里明确调用
 *     keymasterutils::KeymasterUtils::qseecom_dev_init() ⟹ 它要 /dev/qseecom 这个节点；
 *   - 5.4：CONFIG_QSEECOM=y + CONFIG_QCOM_SMCINVOKE=y + CONFIG_CRYPTO_DEV_QCEDEV=y，
 *     /dev/qseecom 与 /dev/smcinvoke 都在；
 *   - 6.12：整棵树只有 120 行的 drivers/firmware/qcom/qcom_qseecom.c（辅助总线，
 *     不建 /dev/qseecom），CONFIG_QCOM_QSEECOM 也没开 ⟹ gatekeeper / keystore2 起来就挂。
 *
 * 这里把 tombstone（abort 原因 + 栈）读进邮箱 0xA000（cap 0xF00）。
 */
#define ZJ_TOMB_OFF	0x9000UL	/* zijin v229: 原 0xA000 被 0x6000 的过滤日志（cap 0x5000）压住 */
#define ZJ_TOMB_CAP	0x1000U	/* reserve 0xa100..0xaeff for SDM */

static struct delayed_work zj_tomb_w;

static unsigned int zj_tomb_round;

static void zj_tomb_work(struct work_struct *w)
{
	static const char * const names[] = {
		"/data/tombstones/tombstone_00", "/data/tombstones/tombstone_01",
		"/data/tombstones/tombstone_02", "/data/tombstones/tombstone_03",
		"/data/tombstones/tombstone_04", "/data/tombstones/tombstone_05",
		"/data/tombstones/tombstone_06", "/data/tombstones/tombstone_07",
		"/data/tombstones/tombstone_08", "/data/tombstones/tombstone_09",
	};
	unsigned long base = zj_page();
	volatile unsigned int *len;
	volatile unsigned char *q;
	unsigned int pos = 0, k;
	bool composer_detail = false;

	if (!base)
		return;
	len = (volatile unsigned int *)(base + ZJ_TOMB_OFF);
	q = (volatile unsigned char *)(base + ZJ_TOMB_OFF + 4UL);
	*len = 0;

	for (k = 0; k < ARRAY_SIZE(names); k++) {
		struct file *f;
		loff_t ppos = 0;
		char *fbuf;
		ssize_t n;
		unsigned int t, bt = 0;
		unsigned int trace_len = 360;

		f = filp_open(names[k], O_RDONLY, 0);
		if (IS_ERR(f))
			continue;
		fbuf = kmalloc(16385, GFP_KERNEL);
		if (!fbuf) {
			filp_close(f, NULL);
			continue;
		}
		n = kernel_read(f, fbuf, 16384, &ppos);
		filp_close(f, NULL);
		if (n <= 0) {
			kfree(fbuf);
			continue;
		}
		fbuf[n] = '\0';
		for (t = 0; names[k][t] && pos < ZJ_TOMB_CAP; t++)
			q[pos++] = (unsigned char)names[k][t];
		if (pos + 1 < ZJ_TOMB_CAP)
			q[pos++] = '\n';
		/* zijin v373：头部 260 字节（cmdline/pid/signal/Abort message）+
		 * 定位 "backtrace:" 抄 360 字节栈帧（v231 只抄前 700 字节，栈被截掉）。 */
		for (t = 0; t < (unsigned int)n && t < 260 && pos < ZJ_TOMB_CAP; t++)
			q[pos++] = (unsigned char)fbuf[t];
		if (strstr(fbuf, "vendor.qti.hardware.display.composer-service")) {
			const char *sig = strstr(fbuf, "\nsignal ");
			const char *msg = strstr(fbuf, "\nAbort message:");

			if (sig)
				for (t = 0; t < 120 && sig[t] && pos < ZJ_TOMB_CAP; t++) {
					if (t && sig[t] == '\n')
						break;
					q[pos++] = sig[t];
				}
			/* Keep the caller beyond libc++'s abort helper for one crash. */
			if (!composer_detail) {
				if (msg)
					for (t = 0; t < 200 && msg[t] && pos < ZJ_TOMB_CAP; t++) {
						if (t && msg[t] == '\n')
							break;
						q[pos++] = msg[t];
					}
				trace_len = 1200;
				composer_detail = true;
			}
		}
		for (t = 0; t + 10 < (unsigned int)n; t++) {
			if (!memcmp(fbuf + t, "backtrace:", 10)) {
				bt = t;
				break;
			}
		}
		if (bt) {
			if (pos + 1 < ZJ_TOMB_CAP)
				q[pos++] = '\n';
			for (t = bt; t < (unsigned int)n && t < bt + trace_len && pos < ZJ_TOMB_CAP; t++)
				q[pos++] = (unsigned char)fbuf[t];
		}
		if (pos + 1 < ZJ_TOMB_CAP)
			q[pos++] = '\n';
		kfree(fbuf);
		if (pos + 8 >= ZJ_TOMB_CAP)
			break;
	}
	*len = pos;
	zj_flush_range(base + ZJ_TOMB_OFF, base + ZJ_TOMB_OFF + 4UL + (unsigned long)pos);
	pr_info("zj-tomb v229 round=%u len=%u\n", zj_tomb_round, pos);

	/* zijin v229：v228 实测 SurfaceFlinger 在 ~580s 才崩，75s 那一次读不到任何 tombstone。
	 * 改成每 20s 重读一次（只覆盖前 2 个槽，避免把前面读到的内容冲掉），共 30 轮。 */
	zj_tomb_round++;
	if (zj_tomb_round < 30)
		schedule_delayed_work(&zj_tomb_w, msecs_to_jiffies(20000));
}

static int __init zj_tomb_init(void)
{
	INIT_DELAYED_WORK(&zj_tomb_w, zj_tomb_work);
	schedule_delayed_work(&zj_tomb_w, msecs_to_jiffies(75000));
	return 0;
}
late_initcall(zj_tomb_init);

/* ---------------- zijin v373：存活/用户态进度判据区（0x10D00） ----------------
 * 【上一轮实测】6.12 在 ~67s 时仍存活（0xF58 心跳 30 次、0xF68 system_state=3），
 *   用户态 58.7s 才走到 post-fs-data，之前被误判为"卡死"。
 *   日志 `smp: Brought up 1 node, 1 CPU` ⟹ **只起了 1 个 CPU**，启动极慢。
 * 【本轮】把每 5s 普查的细节 + 关键时间点落到本区（0x10D00..0x10E7F，48 槽），
 *   与 0x10C00（被 ufshcd/adreno/dd.c 共用）完全隔离。
 *   slot0  = 哨兵 0x4C495645 ("LIVE")
 *   slot1  = 最近一次普查时的 jiffies
 *   slot2  = 普查轮次
 *   slot3  = 进程总数
 *   slot4  = zygote 匹配数
 *   slot5  = surfaceflinger 匹配数
 *   slot6  = adbd 匹配数
 *   slot7  = vold 匹配数
 *   slot8  = composer 匹配数
 *   slot9  = system_server 匹配数
 *   slot10 = init(pid1) 的 __state
 *   slot11 = D 状态（TASK_UNINTERRUPTIBLE）进程数
 *   slot12 = 最大 pid
 *   slot13 = 最大 pid 进程的 comm 前 8 字节
 *   slot14 = GMU component probe deferrals due to missing IOMMU group
 *   slot43 = latest GMU domain attach result + 0x10000
 *   slot15 = kernel_init 调 run_init_process 时的 jiffies
 *   slot16 = 第一条用户态 /dev/kmsg 写入时的 jiffies
 *   slot17 = zj_census_init（late_initcall）时的 jiffies
 */
#define ZJ_LIVE_OFF	0x10D00UL
#define ZJ_LIVE_N	48
#define ZJ_LIVE_SENTINEL	0x4C495645UL	/* "LIVE" */

static int zj_live_cleared;

void zj_live(unsigned int i, unsigned long v)
{
	unsigned long base = zj_page();
	volatile unsigned long *p;

	if (!base || i >= ZJ_LIVE_N)
		return;
	p = (volatile unsigned long *)(base + ZJ_LIVE_OFF);
	if (!zj_live_cleared) {
		unsigned int k;

		for (k = 0; k < ZJ_LIVE_N; k++)
			p[k] = 0;
		p[0] = ZJ_LIVE_SENTINEL;
		zj_flush_range(base + ZJ_LIVE_OFF,
			       base + ZJ_LIVE_OFF + 8UL * ZJ_LIVE_N);
		zj_live_cleared = 1;
	}
	p[i] = v;
	zj_flush_range(base + ZJ_LIVE_OFF + 8UL * i,
		       base + ZJ_LIVE_OFF + 8UL * i + 8UL);
}

/* Keep the latest ZAP attempt across warm resets of the same build.
 * LIVE ends at 0x10e80. A new attempt resets the GPU return marker.
 */
#define ZJ_ZAP_OFF	0x10E80UL

/* One successful non-memstore KGSL mapping per boot, retained on reset. */
void zj_kgsl_mapped(void);
void zj_kgsl_mapped(void)
{
	unsigned long base = zj_page();
	unsigned long addr;

	if (!base)
		return;
	addr = base + ZJ_ZAP_OFF + 5 * 8UL;
	*(volatile unsigned long *)addr = (ZJ_BUILD_SIG << 32) |
		(*(volatile unsigned long *)(base + ZJ_NONCE_OFF) & 0xffffffffUL);
	zj_flush_range(addr, addr + 8UL);
}

void zj_zap_stage(unsigned int stage, int ret);
void zj_zap_stage(unsigned int stage, int ret)
{
	unsigned long base = zj_page();
	volatile unsigned long *p;

	if (!base)
		return;
	p = (volatile unsigned long *)(base + ZJ_ZAP_OFF);
	if (stage == 1) {
		p[0] = ZJ_BUILD_SIG;
		p[1] = *(volatile unsigned long *)(base + ZJ_NONCE_OFF);
		p[4] = 0;
	}
	if (stage == 5) {
		p[4] = 0x10000UL + ret;
	} else {
		if (stage)
			p[2] = stage;
		p[3] = 0x10000UL + ret;
	}
	zj_flush_range(base + ZJ_ZAP_OFF, base + ZJ_ZAP_OFF + 5 * 8UL);
}

/* 0x10eb0..0x10ebf, between the KGSL mmap and DRM owner records.
 * Count rejected imports, including retries. Never retain DMA addresses.
 */
void zj_prime_rejected(bool contiguous, u32 flags);
void zj_prime_rejected(bool contiguous, u32 flags)
{
	static DEFINE_SPINLOCK(lock);
	static u32 total, full;
	unsigned long base = zj_page(), irqflags;
	u32 *p;

	if (!base)
		return;
	p = (u32 *)(base + 0x10eb0);
	spin_lock_irqsave(&lock, irqflags);
	if (total < 0xffffff) {
		total++;
		full += contiguous;
	}
	p[0] = ZJ_BUILD_SIG;
	p[1] = *(volatile u32 *)(base + ZJ_NONCE_OFF);
	p[2] = total | ((flags & 0xff) << 24);
	p[3] = full;
	zj_flush_range((unsigned long)p, (unsigned long)(p + 4));
	spin_unlock_irqrestore(&lock, irqflags);
}

/* First DRM owner's Android SDM diagnostics only. Keep the pid object
 * for this boot so reuse of the numeric TGID cannot select another task.
 */
static struct pid *zj_sdm_pid;
static unsigned long zj_sdm_deadline;

#define ZJ_SDM_STRIDE 80U
#define ZJ_SDM_ROWS 44U
static_assert(0xa120 + ZJ_SDM_STRIDE * ZJ_SDM_ROWS <= 0xaf00);

/* Three timeout samples between SDM and EXC1. Publish the signature last. */
int zj_pipe_timeout(const u32 *sample);
int zj_pipe_timeout(const u32 *sample)
{
	static atomic_t next = ATOMIC_INIT(0);
	unsigned long base = zj_page();
	u32 *p;
	int n;

	if (!base)
		return 0;
	n = atomic_inc_return(&next);
	if (n > 3)
		return 0;
	p = (u32 *)(base + 0xaf00) + (n - 1) * 20;
	WRITE_ONCE(p[0], 0);
	p[1] = READ_ONCE(*(u32 *)(base + ZJ_NONCE_OFF));
	p[2] = n;
	memcpy(p + 3, sample, 17 * sizeof(u32));
	smp_store_release(p, (u32)ZJ_BUILD_SIG);
	zj_flush_range((unsigned long)p, (unsigned long)(p + 20));
	return n;
}

/* Match the pipe slot. Three 84-byte records fit between tomb and SDM. */
static_assert(ZJ_TOMB_OFF + 4 + ZJ_TOMB_CAP <= 0xa004);
static_assert(0xa004 + 3 * 21 * sizeof(u32) <= 0xa100);
void zj_dsi_timeout(int n, const u32 *values);
void zj_dsi_timeout(int n, const u32 *values)
{
	unsigned long base = zj_page();
	u32 *p;

	if (!base || n < 1 || n > 3)
		return;
	p = (u32 *)(base + 0xa004) + (n - 1) * 21;
	WRITE_ONCE(p[0], 0);
	p[1] = READ_ONCE(*(u32 *)(base + ZJ_NONCE_OFF));
	memcpy(p + 2, values, 19 * sizeof(u32));
	smp_store_release(p, (u32)ZJ_BUILD_SIG);
	zj_flush_range((unsigned long)p, (unsigned long)(p + 21));
}

bool zj_composer_owner(void);
bool zj_composer_owner(void)
{
	return smp_load_acquire(&zj_sdm_pid) == task_tgid(current);
}

bool zj_sdm_active(void);
bool zj_sdm_active(void)
{
	return zj_composer_owner() &&
		time_before(jiffies, READ_ONCE(zj_sdm_deadline));
}

void zj_sdm_line(const char *msg, unsigned int len, unsigned int priority);
void zj_sdm_line(const char *msg, unsigned int len, unsigned int priority)
{
	static DEFINE_SPINLOCK(lock);
	static u32 count;
	unsigned long base = zj_page(), flags;
	u32 *hdr;
	char *line;
	unsigned int i;

	if (!base || !len || !zj_sdm_active())
		return;
	hdr = (u32 *)(base + 0xa100);
	spin_lock_irqsave(&lock, flags);
	/* Keep the first pipe discovery messages as well as late failures. */
	line = (char *)(hdr + 8) + (count % ZJ_SDM_ROWS) * ZJ_SDM_STRIDE;
	len = min(len, ZJ_SDM_STRIDE - 4);
	line[0] = '0' + priority;
	line[1] = ' ';
	for (i = 0; i < len && msg[i]; i++)
		line[2 + i] = msg[i] >= ' ' && msg[i] <= '~' ? msg[i] : ' ';
	line[2 + i] = '\n';
	memset(line + 3 + i, 0, ZJ_SDM_STRIDE - 3 - i);
	hdr[0] = ZJ_BUILD_SIG;
	hdr[1] = *(volatile u32 *)(base + ZJ_NONCE_OFF);
	hdr[2] = current->tgid;
	hdr[3] = ++count;
	zj_flush_range((unsigned long)line, (unsigned long)line + ZJ_SDM_STRIDE);
	zj_flush_range((unsigned long)hdr, (unsigned long)(hdr + 8));
	spin_unlock_irqrestore(&lock, flags);
}

/* 0x10ec0..0x10fff: first composer process, consecutive events compressed.
 * Eight u32 header words, then 72 x [repeat:8, signed result:16, nr:8].
 * 0xff indicates open. Only record command numbers, never user buffers.
 */
void zj_composer_drm(unsigned int nr, int ret);
void zj_composer_drm(unsigned int nr, int ret)
{
	static DEFINE_SPINLOCK(lock);
	static pid_t owner;
	static unsigned int used;
	unsigned long base, flags;
	volatile u32 *p;
	u32 event = (nr & 0xff) | ((u32)(u16)ret << 8);
	volatile u32 *counts;

	if (READ_ONCE(owner) != current->tgid) {
		struct file *exe;
		bool match;

		if (nr != 0xff || READ_ONCE(owner))
			return;
		exe = get_task_exe_file(current);
		if (!exe)
			return;
		spin_lock(&exe->f_path.dentry->d_lock);
		match = !strcmp(exe->f_path.dentry->d_name.name,
				"vendor.qti.hardware.display.composer-service");
		spin_unlock(&exe->f_path.dentry->d_lock);
		fput(exe);
		if (!match)
			return;
	}
	base = zj_page();
	if (!base)
		return;
	p = (volatile u32 *)(base + 0x10ec0UL);
	counts = (volatile u32 *)(base + 0xa110UL);
	spin_lock_irqsave(&lock, flags);
	if (!owner) {
		WRITE_ONCE(owner, current->tgid);
		p[0] = ZJ_BUILD_SIG;
		p[1] = *(volatile u32 *)(base + ZJ_NONCE_OFF);
		p[2] = owner;
		p[3] = p[4] = p[5] = p[6] = p[7] = 0;
		WRITE_ONCE(zj_sdm_deadline, jiffies + 30 * HZ);
		smp_store_release(&zj_sdm_pid, get_pid(task_tgid(current)));
		counts[0] = counts[1] = counts[2] = counts[3] = 0;
		zj_flush_range((unsigned long)counts, (unsigned long)(counts + 4));
		pr_info("zj-usb v397 atomic timeline pid=%d ret=%d\n", owner, ret);
	}
	if (owner != current->tgid)
		goto out;
	if (p[3] >= 4096)
		goto out;
	/* Reserved SDM header words, under the same lock as the DRM totals.
	 * PRIME success/error, then ATOMIC success/error (includes test-only).
	 */
	if (nr == 0x2e || nr == 0xbc) {
		counts[(nr == 0xbc ? 2 : 0) + !!ret]++;
		zj_flush_range((unsigned long)counts, (unsigned long)(counts + 4));
	}
	p[3]++;
	if (ret && !p[4])
		p[4] = event;
	p[5] = event;
	if (ret)
		p[6]++;
	if (used && (p[7 + used] & 0xffffff) == event &&
	    (p[7 + used] >> 24) < 255)
		p[7 + used] += 1U << 24;
	else if (used < 72)
		p[8 + used++] = event | (1U << 24);
	p[7] = used;
	zj_flush_range((unsigned long)p, (unsigned long)(p + 8 + used));
out:
	spin_unlock_irqrestore(&lock, flags);
}

/* ---------------- zijin v285：用户态进程普查（固定槽，不回卷）----------------
 *
 * 【为什么必须加】v283/v284 两轮都判不出"用户态到底起没起"：
 *   `ULOG` len=10385/11098 **已超过回卷阈值 0x2800(10240)**，`kmsg` 也是滚动的
 *   ⟹ `run_init_process()` 之后的所有文本证据都被 `zj_dump_dpu_clks()` 刷屏挤掉。
 *   v283 的「zygote=0 / surfaceflinger=0 / vold=0」是**基于回卷后文本的误判**，
 *   不能作为"用户态没起来"的证据。
 *
 * 【本轮】每 5s 扫一遍进程表，把关键进程的存在性写进 FIX3 固定槽。
 *   key120 = 普查轮次 + 是否扫到任何进程
 *   key121 = init 进程（pid 1）存活
 *   key122 = 进程总数
 *   key123 = zygote 存在
 *   key124 = surfaceflinger 存在
 *   key125 = vold 存在
 *   key126 = system_server 存在
 *   key127 = adbd 存在（adb 线的判据）
 *
 * 【为什么用 120-127】mdss probe 只清 key0..119（msm_mdss.c:495），
 *   128..254 由签名清；120..127 是**唯一既不被 mdss 清、也不被签名清的区间**
 *   ⟹ 必须每轮启动自己清一次，否则跨启动残留会被误读（铁律 19）。
 *   本函数在 `zj_cp_boot()` 里清（见下）。
 */
static struct delayed_work zj_census_w;
static atomic_t zj_atomic_counts[5];

void zj_atomic_result(bool test, int result);
void zj_atomic_result(bool test, int result)
{
	if (zj_composer_owner())
		atomic_inc(&zj_atomic_counts[test ? !!result :
			   !result ? 2 : result == -EBUSY ? 3 : 4]);
}

static atomic_t zj_wait_counts[4], zj_busy_counts[4];

static atomic_t zj_tx_counts[8], zj_reset_counts[3];

void zj_display_wait(bool tx, int rc, bool pending, bool reset_needed);
void zj_display_wait(bool tx, int rc, bool pending, bool reset_needed)
{
	atomic_inc(&zj_wait_counts[2 * tx + !!rc]);
	if (tx)
		atomic_inc(&zj_tx_counts[4 * reset_needed + 2 * pending + !!rc]);
}

static struct task_struct *zj_recovery_task;

void zj_track_recovery(bool active);
void zj_track_recovery(bool active)
{
	WRITE_ONCE(zj_recovery_task, active ? current : NULL);
}

static void zj_ctl_poll_result(u32 result);
void zj_display_reset(bool timed_out, bool stuck);
void zj_display_reset(bool timed_out, bool stuck)
{
	zj_frame(NULL, ZJF_RESET_RESULT, timed_out, stuck);
	if (READ_ONCE(zj_recovery_task) == current)
		zj_live(19, timed_out ? 2 + stuck : 1);
	atomic_inc(&zj_reset_counts[timed_out ? 1 + stuck : 0]);
	zj_ctl_poll_result(timed_out ? 2 + stuck : 1);
}

void zj_display_busy(unsigned int source);
void zj_display_busy(unsigned int source)
{
	if (source < ARRAY_SIZE(zj_busy_counts) && zj_composer_owner())
		atomic_inc(&zj_busy_counts[source]);
}

/* First occurrence per flush window, not a hardware transaction ID.
 * Keep mailbox writes and cache maintenance out of the IRQ path.
 */
static DEFINE_RAW_SPINLOCK(zj_kick_lock);
static unsigned int zj_kick_seq;
static const void *zj_kick_owner;
static u64 zj_kick_t0;
static u32 zj_kick_data[2][ZJ_KICK_EVENTS];
static u32 zj_idle_data[2][2];
static struct {
	u32 scans, enabled, asserted, passed, first_scan, first_enabled, first_raw;
} zj_irq_win[2][2];
static struct {
	u32 reset_in, reset_out, next_flush;
	typeof(zj_irq_win[0]) irq;
} zj_late[2];
static struct {
	u32 count, dropped;
	struct { u32 event, stamp; } entries[20];
} zj_rc_log[2];

static u32 zj_long_stamp(void)
{
	u64 us = div_u64(ktime_get_ns() - zj_kick_t0, NSEC_PER_USEC);

	return min_t(u64, us + 1, U32_MAX);
}

/* Called under zj_kick_lock with a valid first or second window. */
static void zj_rc_record(enum zj_rc_event event)
{
	typeof(zj_rc_log[0]) *r = &zj_rc_log[zj_kick_seq - 1];

	if (r->count == ARRAY_SIZE(r->entries)) {
		r->dropped++;
		return;
	}
	r->entries[r->count].event = event;
	r->entries[r->count++].stamp = zj_long_stamp();
}

void zj_rc_event(const void *owner, enum zj_rc_event event)
{
	unsigned int seq = READ_ONCE(zj_kick_seq);
	unsigned long flags;

	if (!seq || seq > 2)
		return;
	raw_spin_lock_irqsave(&zj_kick_lock, flags);
	if (seq == zj_kick_seq && (owner == zj_kick_owner ||
				   (event >= ZJ_PP_OFF && event <= ZJ_CTL_ON)))
		zj_rc_record(event);
	raw_spin_unlock_irqrestore(&zj_kick_lock, flags);
}
struct zj_reg_row {
	u32 seen, v[8];
};
static struct zj_reg_row zj_reg_win[2][2];
static struct {
	u32 flush_return;
	struct {
		u32 stamp, rd, wr;
	} te[2];
} zj_timing[2];
static struct {
	u32 begin, end, ns[7];
} zj_fix_win[2];

/* Local timestamps only until the last write; never log through FIX3 here. */
void zj_fix_timing(const void *owner, const u64 stamps[8], u32 snap)
{
	unsigned long flags;
	unsigned int i;
	typeof(zj_fix_win[0]) *row;

	if (!snap || snap > 2)
		return;
	raw_spin_lock_irqsave(&zj_kick_lock, flags);
	row = &zj_fix_win[snap - 1];
	if (owner == zj_kick_owner && snap == zj_kick_seq && !row->begin) {
		row->begin = min_t(u64, 1 + div_u64(stamps[0] - zj_kick_t0,
						   NSEC_PER_USEC), 0xffffff);
		row->end = min_t(u64, 1 + div_u64(stamps[7] - zj_kick_t0,
						 NSEC_PER_USEC), 0xffffff);
		for (i = 0; i < ARRAY_SIZE(row->ns); i++)
			row->ns[i] = min_t(u64, stamps[i + 1] - stamps[i], U32_MAX);
	}
	raw_spin_unlock_irqrestore(&zj_kick_lock, flags);
}

static u32 zj_idle_stamp(void)
{
	u64 us = div_u64(ktime_get_ns() - zj_kick_t0, NSEC_PER_USEC);

	return min_t(u64, us + 1, 0xffffff);
}

void zj_flush_return(const void *owner)
{
	unsigned int seq = READ_ONCE(zj_kick_seq);
	unsigned long flags;
	u32 stamp;

	if (!seq || seq > 2 || owner != READ_ONCE(zj_kick_owner))
		return;
	stamp = zj_idle_stamp();
	raw_spin_lock_irqsave(&zj_kick_lock, flags);
	if (seq == zj_kick_seq && !zj_timing[seq - 1].flush_return)
		zj_timing[seq - 1].flush_return = stamp;
	raw_spin_unlock_irqrestore(&zj_kick_lock, flags);
}

/* Keep the wait's original token, including returns across a flush. */
void zj_te_sample(unsigned int seq, bool end, u32 rd, u32 wr)
{
	unsigned long flags;

	if (!seq || seq > 2)
		return;
	raw_spin_lock_irqsave(&zj_kick_lock, flags);
	zj_timing[seq - 1].te[end].stamp = zj_idle_stamp();
	zj_timing[seq - 1].te[end].rd = rd;
	zj_timing[seq - 1].te[end].wr = wr;
	raw_spin_unlock_irqrestore(&zj_kick_lock, flags);
}

/* Reuse dispatch reads only. Do not carry a sample across a flush boundary. */
unsigned int zj_kick_irq(bool ctl, bool asserted, bool enabled)
{
	unsigned int seq = READ_ONCE(zj_kick_seq);
	unsigned int capture = 0;
	unsigned long flags;
	typeof(zj_irq_win[0][0]) *r;

	if (!seq || seq > 2)
		return 0;
	raw_spin_lock_irqsave(&zj_kick_lock, flags);
	if (seq != zj_kick_seq)
		goto out;
	if (zj_kick_data[seq - 1][ZJ_PP_TIMEOUT])
		r = &zj_late[seq - 1].irq[ctl];
	else if (zj_kick_data[seq - 1][ZJ_PP_CB])
		goto out;
	else
		r = &zj_irq_win[seq - 1][ctl];
	if (!r->scans++)
		r->first_scan = zj_long_stamp();
	if (enabled && !r->enabled++)
		r->first_enabled = zj_long_stamp();
	if (asserted && !r->asserted++)
		r->first_raw = zj_long_stamp();
	if (ctl && asserted && enabled && !r->passed && r == &zj_irq_win[seq - 1][1])
		capture = seq;
	r->passed += asserted && enabled;
out:
	raw_spin_unlock_irqrestore(&zj_kick_lock, flags);
	return capture;
}

static struct {
	u32 begin, end, early, ns[6];
} zj_dispatch[2];

void zj_ctl_dispatch(unsigned int seq, bool early, const u64 stamps[7])
{
	typeof(zj_dispatch[0]) *row;
	unsigned long flags;
	unsigned int i;

	if (!seq || seq > 2 || !stamps[6])
		return;
	raw_spin_lock_irqsave(&zj_kick_lock, flags);
	row = &zj_dispatch[seq - 1];
	if (seq == zj_kick_seq && !row->begin) {
		row->begin = min_t(u64, 1 + div_u64(stamps[0] - zj_kick_t0, NSEC_PER_USEC), U32_MAX);
		row->end = min_t(u64, 1 + div_u64(stamps[6] - zj_kick_t0, NSEC_PER_USEC), U32_MAX);
		row->early = early;
		for (i = 0; i < ARRAY_SIZE(row->ns); i++)
			row->ns[i] = min_t(u64, stamps[i + 1] - stamps[i], U32_MAX);
	}
	raw_spin_unlock_irqrestore(&zj_kick_lock, flags);
}

bool zj_kick_capture_active(const void *owner)
{
	unsigned int seq = READ_ONCE(zj_kick_seq);

	return seq && seq <= 2 && READ_ONCE(zj_kick_owner) == owner;
}

void zj_kick_regs(const void *owner, u32 event, u32 ctl_start, u32 ctl_top,
		  u32 ctl_active, u32 ctl_fetch, u32 pp_out, u32 pp_line,
		  u32 intf_en, u32 intf_cfg)
{
	unsigned int seq = READ_ONCE(zj_kick_seq);
	unsigned long flags;
	struct zj_reg_row *r;

	if (event > 1 || !seq || seq > 2)
		return;
	raw_spin_lock_irqsave(&zj_kick_lock, flags);
	if (owner != zj_kick_owner || seq != zj_kick_seq ||
	    zj_kick_data[seq - 1][ZJ_PP_CB] ||
	    zj_kick_data[seq - 1][ZJ_PP_TIMEOUT])
		goto out;
	r = &zj_reg_win[seq - 1][event];
	if (!r->seen) {
		r->seen = 1;
		r->v[0] = ctl_start;
		r->v[1] = ctl_top;
		r->v[2] = ctl_active;
		r->v[3] = ctl_fetch;
		r->v[4] = pp_out;
		r->v[5] = pp_line;
		r->v[6] = intf_en;
		r->v[7] = intf_cfg;
	}
out:
	raw_spin_unlock_irqrestore(&zj_kick_lock, flags);
}

/* Pair the first nonempty wait with its own return, even across flushes. */
unsigned int zj_idle_begin(const void *owner, bool prepare, atomic_t *pending)
{
	unsigned long flags;
	unsigned int seq, count, token = 0;

	if (READ_ONCE(zj_kick_seq) > 2)
		return 0;
	raw_spin_lock_irqsave(&zj_kick_lock, flags);
	seq = zj_kick_seq;
	count = atomic_read(pending);
	if (owner == zj_kick_owner && seq && seq <= 2 && count &&
	    !zj_idle_data[seq - 1][0]) {
		zj_idle_data[seq - 1][0] = zj_idle_stamp() |
			(min(count, 127U) << 24) | ((u32)prepare << 31);
		token = seq;
	}
	raw_spin_unlock_irqrestore(&zj_kick_lock, flags);
	return token;
}

void zj_idle_end(unsigned int seq, int ret, u8 poll)
{
	unsigned long flags;
	u32 result = !ret ? 0 : ret == -ETIMEDOUT ? 1 : 2;

	if (!seq || seq > 2)
		return;
	raw_spin_lock_irqsave(&zj_kick_lock, flags);
	zj_idle_data[seq - 1][1] = zj_idle_stamp() | (result << 24) |
		((u32)poll << 26);
	raw_spin_unlock_irqrestore(&zj_kick_lock, flags);
}

/* Window numbers identify observed flushes, not hardware frame IDs.
 * Callbacks (including the fallback poll) may belong to older work.
 */
static DEFINE_RAW_SPINLOCK(zjf_lock);
static const void *zjf_owner;
static u64 zjf_total, zjf_window, zjf_counts[ZJ_FRAME_COUNT];
struct zjf_row {
	u64 ns, window;
	unsigned int event;
	int arg, detail;
};
#define ZJF_HEAD 64
#define ZJF_TAIL 128
static struct zjf_row zjf_rows[ZJF_HEAD + ZJF_TAIL];

static unsigned int zjf_slot(u64 n)
{
	return n < ZJF_HEAD ? n : ZJF_HEAD + ((n - ZJF_HEAD) % ZJF_TAIL);
}

void zj_frame(const void *owner, unsigned int event, int arg, int detail)
{
	unsigned long flags;

	if (event >= ZJ_FRAME_COUNT)
		return;
	raw_spin_lock_irqsave(&zjf_lock, flags);
	if (event == ZJ_FLUSH && !zjf_owner)
		zjf_owner = owner;
	if (owner && owner != zjf_owner)
		goto out;
	if (event == ZJ_FLUSH)
		zjf_window++;
	zjf_counts[event]++;
	zjf_rows[zjf_slot(zjf_total)] = (struct zjf_row) {
		.ns = ktime_get_ns(), .window = zjf_window,
		.event = event, .arg = arg, .detail = detail,
	};
	zjf_total++;
out:
	raw_spin_unlock_irqrestore(&zjf_lock, flags);
}

static int zj_frames_show(struct seq_file *s, void *unused)
{
	static const char * const name[] = {
		"flush", "start_in", "start_out", "ctl_cb", "rdptr", "pp_cb",
		"pp_timeout", "te_setup", "te_connect", "wait_in", "wait_out",
		"timer", "reset_in", "reset_result", "reset_out",
		"fifo", "dsi_reset_in", "dsi_reset_out", "irq_poll",
		"err_gate", "cmd_in", "dma_sent", "dma_irq", "cmd_out",
		"reset_hold", "reset_release", "dma_pending",
		"guard", "work_wait", "ack_raw", "te_before",
		"k9e_before", "k9e_released", "k9e_ctrl",
		"k9e_w1c", "k9e_post", "k9e_restore", "k9e_pre_mask",
		"k9e_post_mask", "k9e_pre_ctrl"
	};
	struct zjf_row *copy, *r;
	unsigned long flags;
	u64 total, counts[ZJ_FRAME_COUNT], i, gap;

	static_assert(ARRAY_SIZE(name) == ZJ_FRAME_COUNT);
	copy = kmalloc(sizeof(zjf_rows), GFP_KERNEL);
	if (!copy)
		return -ENOMEM;
	raw_spin_lock_irqsave(&zjf_lock, flags);
	total = zjf_total;
	memcpy(counts, zjf_counts, sizeof(counts));
	memcpy(copy, zjf_rows, sizeof(zjf_rows));
	raw_spin_unlock_irqrestore(&zjf_lock, flags);

	gap = total > ARRAY_SIZE(zjf_rows) ? total - ARRAY_SIZE(zjf_rows) : 0;
	seq_printf(s, "v=1 clock=mono_ns total=%llu gap=%llu\n", total, gap);
	for (i = 0; i < ARRAY_SIZE(name); i++)
		seq_printf(s, "%s=%llu ", name[i], counts[i]);
	seq_puts(s, "\nindex ns flush_window event arg detail\n");
	for (i = 0; i < total; i++) {
		if (i == ZJF_HEAD)
			i += gap;
		r = &copy[zjf_slot(i)];
		seq_printf(s, "%llu %llu %llu %s %d %d\n", i, r->ns,
			   r->window, name[r->event], r->arg, r->detail);
	}
	kfree(copy);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(zj_frames);

/* One-shot probe history. No hardware reads, printk or sleeping in the recorder.
 * Compare counters only within one task. A long sample span flags preemption
 * during the measurement itself. Nested intervals are not additive.
 */
struct zj_probe_sample {
	u64 start, end, runtime, delay;
	unsigned long voluntary, involuntary;
	pid_t pid;
	int rc;
	const char *stage;
};

static struct zj_probe_sample zj_probe_log[128];
static atomic_t zj_probe_count = ATOMIC_INIT(0);
static atomic_t zj_probe_lost = ATOMIC_INIT(0);

void zj_probe_stamp(const char *stage, int rc)
{
	struct zj_probe_sample *p;
	int i = atomic_fetch_inc(&zj_probe_count);

	if ((unsigned int)i >= ARRAY_SIZE(zj_probe_log)) {
		atomic_inc(&zj_probe_lost);
		return;
	}
	p = &zj_probe_log[i];
	p->start = ktime_get_ns();
	p->pid = current->pid;
	p->runtime = task_sched_runtime(current);
#ifdef CONFIG_SCHED_INFO
	p->delay = READ_ONCE(current->sched_info.run_delay);
#endif
	p->voluntary = READ_ONCE(current->nvcsw);
	p->involuntary = READ_ONCE(current->nivcsw);
	p->rc = rc;
	p->end = ktime_get_ns();
	smp_store_release(&p->stage, stage);
}

static int zj_probe_times_show(struct seq_file *s, void *unused)
{
	unsigned int i, n = atomic_read(&zj_probe_count);

	seq_printf(s, "v=1 clock=mono_ns reserved=%u lost=%d sched_info=%d\n",
		   n, atomic_read(&zj_probe_lost), IS_ENABLED(CONFIG_SCHED_INFO));
	seq_puts(s, "idx start end pid runtime delay voluntary involuntary rc stage\n");
	for (i = 0; i < min_t(unsigned int, n, ARRAY_SIZE(zj_probe_log)); i++) {
		struct zj_probe_sample *p = &zj_probe_log[i];
		const char *stage = smp_load_acquire(&p->stage);

		if (stage)
			seq_printf(s, "%u %llu %llu %d %llu %llu %lu %lu %d %s\n",
				   i, p->start, p->end, p->pid, p->runtime,
				   p->delay, p->voluntary, p->involuntary, p->rc, stage);
	}
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(zj_probe_times);

/* Software observation order only. A fault can arrive after CMD_OUT.
 * Count generic apps-SMMU handler visits, not individual bus requests.
 * No hardware reads, pointers to live buffers, or logging in IRQ context.
 */
struct zjt_row {
	u64 ns, iova, note, cmd, sent, irq, done;
	u32 base, len, cb, fsr, fsynr;
};
#define ZJT_HEAD 16
#define ZJT_TAIL 16
struct zjt_state {
	u64 notes, cmd, faults, same_page, in_range, during, s900, sd00;
	u64 first_ns, last_ns, pre_cmd, pre_flush, post_pp;
	u32 base, len;
	struct zjt_row rows[ZJT_HEAD + ZJT_TAIL];
};
static struct zjt_state zjt;

static unsigned int zjt_slot(u64 i)
{
	return i < ZJT_HEAD ? i : ZJT_HEAD + (i - ZJT_HEAD) % ZJT_TAIL;
}

void zj_tx_note(u32 base, u32 len)
{
	unsigned long flags;

	raw_spin_lock_irqsave(&zjf_lock, flags);
	zjt.notes++;
	zjt.cmd = zjf_counts[ZJF_CMD_IN];
	zjt.base = base;
	zjt.len = len;
	raw_spin_unlock_irqrestore(&zjf_lock, flags);
}

void zj_tx_fault(u32 sid, u32 cb, u64 iova, u32 fsr, u32 fsynr)
{
	unsigned long flags;
	u64 cmd, done;

	if (sid != 0x902 && sid != 0x900 && sid != 0xd00)
		return;
	raw_spin_lock_irqsave(&zjf_lock, flags);
	if (sid != 0x902) {
		zjt.last_ns = ktime_get_ns();
		if (!zjt.first_ns)
			zjt.first_ns = zjt.last_ns;
		if (!zjf_counts[ZJF_CMD_IN])
			zjt.pre_cmd++;
		if (!zjf_counts[ZJ_FLUSH])
			zjt.pre_flush++;
		if (zjf_counts[ZJ_PP_CB])
			zjt.post_pp++;
		if (sid == 0x900)
			zjt.s900++;
		else
			zjt.sd00++;
		goto out;
	}
	cmd = zjf_counts[ZJF_CMD_IN];
	done = zjf_counts[ZJF_CMD_OUT];
	if (zjt.notes && (iova >> 12) == (zjt.base >> 12)) {
		zjt.same_page++;
		if (iova >= zjt.base && iova - zjt.base < zjt.len) {
			zjt.in_range++;
			if (cmd == zjt.cmd && cmd > done)
				zjt.during++;
		}
	}
	zjt.rows[zjt_slot(zjt.faults++)] = (struct zjt_row) {
		.ns = ktime_get_ns(), .iova = iova, .note = zjt.notes,
		.cmd = cmd, .sent = zjf_counts[ZJF_DMA_SENT],
		.irq = zjf_counts[ZJF_DMA_IRQ], .done = done,
		.base = zjt.base, .len = zjt.len, .cb = cb, .fsr = fsr, .fsynr = fsynr,
	};
out:
	raw_spin_unlock_irqrestore(&zjf_lock, flags);
}

static int zj_tx_faults_show(struct seq_file *s, void *unused)
{
	struct zjt_state *p;
	unsigned long flags;
	u64 i, gap;

	p = kmalloc(sizeof(*p), GFP_KERNEL);
	if (!p)
		return -ENOMEM;
	raw_spin_lock_irqsave(&zjf_lock, flags);
	*p = zjt;
	raw_spin_unlock_irqrestore(&zjf_lock, flags);
	gap = p->faults > ARRAY_SIZE(p->rows) ? p->faults - ARRAY_SIZE(p->rows) : 0;
	seq_printf(s, "v=1 clock=mono_ns notes=%llu base=%#x len=%u sid900=%llu sidd00=%llu sid902=%llu same_page=%llu in_range=%llu during=%llu gap=%llu\n",
		   p->notes, p->base, p->len, p->s900, p->sd00, p->faults,
		   p->same_page, p->in_range, p->during, gap);
	seq_printf(s, "scanout first_ns=%llu last_ns=%llu pre_cmd=%llu pre_flush=%llu post_pp=%llu\n",
		   p->first_ns, p->last_ns, p->pre_cmd, p->pre_flush, p->post_pp);
	seq_puts(s, "index ns iova note cmd sent irq done base len cb fsr fsynr\n");
	for (i = 0; i < p->faults; i++) {
		const struct zjt_row *r;

		if (i == ZJT_HEAD)
			i += gap;
		r = &p->rows[zjt_slot(i)];
		seq_printf(s, "%llu %llu %#llx %llu %llu %llu %llu %llu %#x %u %u %#x %#x\n",
			   i, r->ns, r->iova, r->note, r->cmd, r->sent, r->irq, r->done,
			   r->base, r->len, r->cb, r->fsr, r->fsynr);
	}
	kfree(p);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(zj_tx_faults);

void zj_kick(const void *owner, enum zj_kick_event event, atomic_t *pending)
{
	unsigned long flags;
	u32 *word;
	u64 now, us;

	zj_frame(owner, event, atomic_read(pending), 0);
	if (READ_ONCE(zj_kick_seq) > 2)
		return;
	raw_spin_lock_irqsave(&zj_kick_lock, flags);
	if (zj_kick_owner && owner != zj_kick_owner)
		goto out;
	if (event == ZJ_FLUSH && zj_kick_seq < 3) {
		if (zj_kick_seq) {
			if (zj_kick_data[zj_kick_seq - 1][ZJ_PP_TIMEOUT])
				zj_late[zj_kick_seq - 1].next_flush = zj_long_stamp();
			zj_rc_record(ZJ_LATE_FLUSH);
		}
		zj_kick_owner = owner;
		WRITE_ONCE(zj_kick_seq, zj_kick_seq + 1);
	}
	if (!zj_kick_seq || zj_kick_seq > 2)
		goto out;
	word = &zj_kick_data[zj_kick_seq - 1][event];
	if (!*word) {
		now = ktime_get_ns();
		if (event == ZJ_FLUSH && zj_kick_seq == 1)
			zj_kick_t0 = now;
		us = div_u64(now - zj_kick_t0, NSEC_PER_USEC);
		*word = ((u32)atomic_read(pending) << 24) |
			min_t(u64, us + 1, 0xffffff);
		if (event == ZJ_PP_TIMEOUT)
			zj_rc_record(ZJ_LATE_TIMEOUT);
	}
out:
	raw_spin_unlock_irqrestore(&zj_kick_lock, flags);
}

/* Group completed CTL waits by observed flush, not by hardware frame.
 * Never attribute a wait crossing a flush boundary to either window.
 */
static DEFINE_RAW_SPINLOCK(zj_ctl_lock);
static const void *zj_ctl_owner;
static bool zj_ctl_failed;
/* Kept separate from the fixed 27-word persistent record. */
static struct {
	u32 tick, seq, before, after, poll;
	int rc;
} zj_ctl_error;
/* Subset of ctl.other, outside the fixed persistent layout. */
static u32 zj_ctl_skip_empty;
static struct {
	u32 seq, max_pending, backlog, consumed, empty;
	u32 success, timeout, other, poll_clear, poll_hit;
	u32 distinct, repeated, crossed, success_empty, success_nonzero;
	u32 fail_zero, fail_one, fail_many, fail_unchanged;
	u32 first_seq, first_before, first_after, first_poll;
	u32 last_seq, last_before, last_after, last_poll;
} zj_ctl;

/* Track only complete, ordered paths within one observed flush window.
 * A callback is timestamped by its accounting hook, not its hardware edge.
 */
struct zj_recovery_row {
	u32 seq, count[4], result, callbacks, consumed;
};
static struct zj_recovery_row zj_path;
static struct task_struct *zj_reset_task;
static unsigned int zj_phase;
static unsigned int zj_ctl_waiters;
static int zj_reset_rc;
static struct {
	u32 eligible, retired, bad_reset, changed, zero, many;
	u32 waiting, busy, stale, raced, first, last;
} zj_retire;
static struct {
	u32 starts, skipped, complete, normal, cleared_late, stuck, unknown;
	u32 retained, unchanged_nonzero, changed, cb_windows, consumed_windows;
	struct zj_recovery_row first, last;
} zj_paths;

static void zj_ctl_poll_result(u32 result)
{
	unsigned long flags;

	raw_spin_lock_irqsave(&zj_ctl_lock, flags);
	if (zj_phase == 2 && zj_reset_task == current)
		zj_path.result = result;
	raw_spin_unlock_irqrestore(&zj_ctl_lock, flags);
}

/* Timestamp the existing CTL hooks without nesting the two diagnostic locks. */
static void zj_late_reset(const void *owner, enum zj_recovery_point point)
{
	unsigned int seq = READ_ONCE(zj_kick_seq);
	unsigned long flags;
	u32 *stamp;

	if (!seq || seq > 2)
		return;
	raw_spin_lock_irqsave(&zj_kick_lock, flags);
	if (owner == zj_kick_owner && seq == zj_kick_seq &&
	    zj_kick_data[seq - 1][ZJ_PP_TIMEOUT]) {
		stamp = point == ZJ_RESET_IN ? &zj_late[seq - 1].reset_in :
					       &zj_late[seq - 1].reset_out;
		if (!*stamp) {
			*stamp = zj_long_stamp();
			zj_rc_record(point == ZJ_RESET_IN ? ZJ_LATE_RESET_IN :
							    ZJ_LATE_RESET_OUT);
		}
	}
	raw_spin_unlock_irqrestore(&zj_kick_lock, flags);
}

u32 zj_ctl_point(const void *owner, atomic_t *pending, enum zj_recovery_point point,
		 int reset_rc)
{
	unsigned long flags;
	u32 candidate = 0;

	if (point == ZJ_RESET_IN || point == ZJ_RESET_OUT) {
		zj_late_reset(owner, point);
		zj_frame(owner, point == ZJ_RESET_IN ? ZJF_RESET_IN : ZJF_RESET_OUT,
			 atomic_read(pending), reset_rc);
	}
	raw_spin_lock_irqsave(&zj_ctl_lock, flags);
	if (owner != zj_ctl_owner)
		goto out;
	if (point == ZJ_PP_FAIL) {
		zj_paths.skipped += !!zj_phase;
		zj_paths.starts++;
		zj_path = (struct zj_recovery_row){ .seq = zj_ctl.seq };
		zj_phase = 0;
		zj_reset_task = NULL;
	} else if (!zj_phase) {
		goto out;
	}
	if (point != zj_phase || zj_ctl.seq != zj_path.seq ||
	    (point == ZJ_RESET_OUT && zj_reset_task != current)) {
		zj_paths.skipped++;
		goto finish;
	}
	zj_path.count[point] = atomic_read(pending);
	if (point == ZJ_RESET_IN)
		zj_reset_task = current;
	if (point == ZJ_RESET_OUT) {
		zj_reset_rc = reset_rc;
		zj_reset_task = NULL;
	}
	if (point != ZJ_PRE_INC) {
		zj_phase++;
		goto out;
	}
	if (!zj_paths.complete++)
		zj_paths.first = zj_path;
	zj_paths.last = zj_path;
	zj_paths.normal += zj_path.result == 1;
	zj_paths.cleared_late += zj_path.result == 2;
	zj_paths.stuck += zj_path.result == 3;
	zj_paths.unknown += !zj_path.result;
	zj_paths.cb_windows += !!zj_path.callbacks;
	zj_paths.consumed_windows += !!zj_path.consumed;
	if (zj_path.result == 1) {
		zj_paths.retained += !!zj_path.count[3];
		zj_paths.unchanged_nonzero += zj_path.count[0] &&
			zj_path.count[0] == zj_path.count[1] &&
			zj_path.count[1] == zj_path.count[2] &&
			zj_path.count[2] == zj_path.count[3];
		zj_paths.changed += zj_path.count[0] != zj_path.count[3];
	}
	if (zj_reset_rc || zj_path.result != 1)
		zj_retire.bad_reset++;
	else if (zj_path.callbacks || zj_path.count[0] != zj_path.count[1] ||
		 zj_path.count[1] != zj_path.count[2] ||
		 zj_path.count[2] != zj_path.count[3])
		zj_retire.changed++;
	else if (!zj_path.count[3])
		zj_retire.zero++;
	else if (zj_path.count[3] != 1)
		zj_retire.many++;
	else if (zj_ctl_waiters)
		zj_retire.waiting++;
	else {
		zj_retire.eligible++;
		candidate = zj_path.seq;
	}
finish:
	zj_phase = 0;
	zj_reset_task = NULL;
out:
	raw_spin_unlock_irqrestore(&zj_ctl_lock, flags);
	return candidate;
}

void zj_ctl_flush(const void *owner, atomic_t *pending, u32 candidate, int kickoff)
{
	unsigned long flags;
	u32 count;

	raw_spin_lock_irqsave(&zj_ctl_lock, flags);
	if (!zj_ctl_owner)
		zj_ctl_owner = owner;
	if (owner == zj_ctl_owner) {
		/* The new request has already been counted. Never expose a
		 * transient zero or consume a credit already taken by an IRQ.
		 * Hardware does not tag callbacks arriving after this CAS.
		 */
		if (candidate) {
			if (candidate != zj_ctl.seq || zj_phase)
				zj_retire.stale++;
			else if (zj_ctl_waiters)
				zj_retire.waiting++;
			else if (kickoff != 1)
				zj_retire.busy++;
			else if (atomic_cmpxchg(pending, 2, 1) != 2)
				zj_retire.raced++;
			else {
				if (!zj_retire.retired++)
					zj_retire.first = candidate;
				zj_retire.last = candidate;
			}
		}
		count = atomic_read(pending);
		zj_ctl.seq++;
		zj_ctl.max_pending = max(zj_ctl.max_pending, count);
		zj_ctl.backlog += count > 1;
		zj_ctl_failed = false;
	}
	raw_spin_unlock_irqrestore(&zj_ctl_lock, flags);
}

void zj_ctl_callback(const void *owner, bool consumed)
{
	unsigned long flags;

	raw_spin_lock_irqsave(&zj_ctl_lock, flags);
	if (owner == zj_ctl_owner) {
		if (zj_phase) {
			zj_path.callbacks++;
			zj_path.consumed += consumed;
		}
		if (consumed)
			zj_ctl.consumed++;
		else
			zj_ctl.empty++;
	}
	raw_spin_unlock_irqrestore(&zj_ctl_lock, flags);
}

unsigned int zj_ctl_enter(const void *owner)
{
	unsigned long flags;
	u32 seq;

	raw_spin_lock_irqsave(&zj_ctl_lock, flags);
	seq = owner == zj_ctl_owner ? zj_ctl.seq : 0;
	if (seq)
		zj_ctl_waiters++;
	raw_spin_unlock_irqrestore(&zj_ctl_lock, flags);
	return seq;
}

void zj_ctl_exit(unsigned int seq, unsigned int before, unsigned int after,
		 int ret, u8 poll)
{
	unsigned long flags;

	if (!seq)
		return;
	raw_spin_lock_irqsave(&zj_ctl_lock, flags);
	zj_ctl_waiters--;
	zj_ctl.poll_clear += poll == 1;
	zj_ctl.poll_hit += poll == 2;
	if (!ret) {
		zj_ctl.success++;
		zj_ctl.success_empty += !before;
		zj_ctl.success_nonzero += !!after;
		goto out;
	}
	zj_ctl.timeout += ret == -ETIMEDOUT;
	if (ret == -EWOULDBLOCK && !before && !after && !poll)
		zj_ctl_skip_empty++;
	zj_ctl_error = (typeof(zj_ctl_error)) {
		.tick = (u32)jiffies, .seq = seq, .before = before,
		.after = after, .poll = poll, .rc = ret,
	};
	zj_ctl.other += ret != -ETIMEDOUT;
	zj_ctl.fail_zero += !before;
	zj_ctl.fail_one += before == 1;
	zj_ctl.fail_many += before > 1;
	zj_ctl.fail_unchanged += before == after;
	if (seq != zj_ctl.seq) {
		zj_ctl.crossed++;
		goto out;
	}
	if (zj_ctl_failed)
		zj_ctl.repeated++;
	else
		zj_ctl.distinct++;
	zj_ctl_failed = true;
	if (!zj_ctl.first_seq) {
		zj_ctl.first_seq = seq;
		zj_ctl.first_before = before;
		zj_ctl.first_after = after;
		zj_ctl.first_poll = poll;
	}
	zj_ctl.last_seq = seq;
	zj_ctl.last_before = before;
	zj_ctl.last_after = after;
	zj_ctl.last_poll = poll;
out:
	raw_spin_unlock_irqrestore(&zj_ctl_lock, flags);
}

/* Synchronous g1 configfs stores only. No mailbox flush in USB callbacks. */
struct zj_udc_attempt {
	u32 seq, tick;
	char name[16];
	u32 seen;
	s32 result[ZJU_STORE + 1];
};
static DEFINE_RAW_SPINLOCK(zju_lock);
/* Preserve boot transitions even if Android repeatedly rebinds g1. */
#define ZJ_USB_HEAD 64
#define ZJ_USB_TAIL 160
struct zj_usb_trace {
	u64 total;
	u32 in_ok, out_ok, valid;
	u64 init_seen, init_limited, init_matched;
	struct {
		u32 tick;
		const char *event;
		s32 rc;
		u32 in_ok, out_ok, valid;
	} row[ZJ_USB_HEAD + ZJ_USB_TAIL];
};
static struct zj_usb_trace zj_usb_log;

static unsigned int zj_usb_slot(u64 seq)
{
	return seq < ZJ_USB_HEAD ? seq :
		ZJ_USB_HEAD + (seq - ZJ_USB_HEAD) % ZJ_USB_TAIL;
}

static void zj_usb_record_locked(const char *event, int rc)
{
	unsigned int slot = zj_usb_slot(zj_usb_log.total++);

	zj_usb_log.row[slot].tick = (u32)jiffies;
	zj_usb_log.row[slot].event = event;
	zj_usb_log.row[slot].rc = rc;
	zj_usb_log.row[slot].in_ok = zj_usb_log.in_ok;
	zj_usb_log.row[slot].out_ok = zj_usb_log.out_ok;
	zj_usb_log.row[slot].valid = zj_usb_log.valid;
}

#include <linux/zijin_flight.h>
/* Fixed state transitions only, in the same clock domain as USB completions. */
void zj_flight_mark(enum zj_marker marker, int result)
{
	static const char * const names[ZJM_COUNT] = {
		"power_key", "panel_on_start", "panel_on_end", "panel_off_start",
		"panel_off_end", "touch_probe", "haptic_id", "charger_pd",
	};
	unsigned long flags;

	if ((unsigned int)marker >= ZJM_COUNT)
		return;
	raw_spin_lock_irqsave(&zju_lock, flags);
	zj_usb_record_locked(names[marker], result);
	raw_spin_unlock_irqrestore(&zju_lock, flags);
}
EXPORT_SYMBOL_GPL(zj_flight_mark);

/* For ep_* rows the value is the DWC3 physical endpoint, not an errno. */
void zj_ep_event(enum zj_ep_step step, unsigned int ep)
{
	static const char * const names[ZJE_COUNT] = {
		[ZJE_CLEAR_HOST] = "ep_clear_host",
		[ZJE_CLEAR_GADGET] = "ep_clear_gadget",
		[ZJE_CLEAR_DISABLE] = "ep_clear_disable",
		[ZJE_DEQUEUE_PENDING] = "ep_dequeue_pending",
		[ZJE_DEQUEUE_STARTED] = "ep_dequeue_started",
		[ZJE_BUSERR_PROGRESS] = "ep_buserr_progress",
		[ZJE_BUSERR_COMPLETE] = "ep_buserr_complete",
	};
	unsigned long flags;

	if ((unsigned int)step >= ZJE_COUNT || ep < 2 || ep > 31)
		return;
	raw_spin_lock_irqsave(&zju_lock, flags);
	zj_usb_record_locked(names[step], ep);
	raw_spin_unlock_irqrestore(&zju_lock, flags);
}

/* Only inspect the condition inside "processing action (...)". */
static const char *zj_init_usb_action(const char *p)
{
	int ready = 0, adb = 0, none = 0, usb = 0;

	while (*p && *p != ')' && *p != '\n') {
		size_t len;

		p += strspn(p, " &\t");
		len = strcspn(p, " &\t)\n");
		if (!len)
			break;
		if (len >= 15 && !strncmp(p, "sys.usb.config=", 15)) {
			usb = 1;
			adb = len == 18 && !strncmp(p + 15, "adb", 3);
			none = len == 19 && !strncmp(p + 15, "none", 4);
		} else if (len >= 18 && !strncmp(p, "sys.usb.ffs.ready=", 18)) {
			usb = 1;
			ready = len == 19 && p[18] == '1';
		}
		p += len;
	}
	if (*p != ')')
		return NULL;
	if (ready && adb)
		return "init_action_ffs_adb";
	if (none)
		return "init_action_none";
	return usb ? "init_action_usb" : NULL;
}

/* PID 1 devkmsg only. Store fixed labels, never the message or its values. */
static const char *zj_init_usb_label(const char *line)
{
	static const char action[] = "processing action (";
	const char *p = strstr(line, action);

	if (p)
		return zj_init_usb_action(p + sizeof(action) - 1);
	if (strstr(line, "starting service 'adbd'"))
		return "init_start_adbd";
	if (strstr(line, "starting service 'usbd'"))
		return "init_start_usbd";
	if (strstr(line, "starting service 'vendor.usb-hal'"))
		return "init_start_hal";
	if (strstr(line, "Service 'adbd'") && strstr(line, "exited"))
		return "init_adbd_exit";
	if (strstr(line, "Command '") && strstr(line, "failed") &&
	    strstr(line, "/config/usb_gadget/g1/"))
		return "init_g1_cmd_failed";
	return NULL;
}

void zj_init_usb_message(const char *line)
{
	const char *label = line ? zj_init_usb_label(line) : NULL;
	unsigned long flags;

	raw_spin_lock_irqsave(&zju_lock, flags);
	if (!line)
		zj_usb_log.init_limited++;
	else
		zj_usb_log.init_seen++;
	if (label) {
		zj_usb_log.init_matched++;
		zj_usb_record_locked(label, 0);
	}
	raw_spin_unlock_irqrestore(&zju_lock, flags);
}

static int zj_usb_trace_show(struct seq_file *s, void *unused)
{
	struct zj_usb_trace *snap;
	unsigned long flags;
	u64 seq;
	u32 now;

	snap = kmalloc(sizeof(*snap), GFP_KERNEL);
	if (!snap)
		return -ENOMEM;
	raw_spin_lock_irqsave(&zju_lock, flags);
	now = (u32)jiffies;
	*snap = zj_usb_log;
	raw_spin_unlock_irqrestore(&zju_lock, flags);
	seq_printf(s, "v=3 hz=%d origin=%u now=%u total=%llu head=%d tail=%d init_seen=%llu init_limited=%llu init_matched=%llu\n",
		   HZ, (u32)INITIAL_JIFFIES, now, snap->total, ZJ_USB_HEAD, ZJ_USB_TAIL,
		   snap->init_seen, snap->init_limited, snap->init_matched);
	for (seq = 0; seq < snap->total; seq++) {
		unsigned int slot;

		if (seq == ZJ_USB_HEAD && snap->total > ARRAY_SIZE(snap->row))
			seq = snap->total - ZJ_USB_TAIL;
		slot = zj_usb_slot(seq);
		seq_printf(s, "%llu %u %s %d valid=%u in_ok=%u out_ok=%u\n",
			   seq, snap->row[slot].tick, snap->row[slot].event,
			   snap->row[slot].rc, snap->row[slot].valid,
			   snap->row[slot].in_ok, snap->row[slot].out_ok);
	}
	kfree(snap);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(zj_usb_trace);

static const void *zju_owner;
static struct {
	u32 requests, successes, failures, removes, probes, binds, starts, connects;
	struct zj_udc_attempt first_error, last, active;
} zju;

/* Separate from FIX3 keys shared with DSI. Snapshot under zju_lock. */
static struct {
	struct zj_udc_attempt first_ok;
	u32 count[ZJB_COUNT];
	u32 first_irq, first_reset, first_done, first_setup;
	u32 last_setup, last_config;
	s32 config_ret, address_ret;
	u32 last_sample, sample_events, nonempty_samples, batch_bytes;
} zjb;

static struct {
	u32 seen, pulls;
	struct { u32 tick; s32 value; } event[ZJL_COUNT];
} zjl;

/* First and latest bound samples strictly after the first g1 STORE success.
 * Compare low ticks modulo 2^32 (INITIAL_JIFFIES wraps during slow boots).
 */
static struct zj_dwc_sample zj_post[2];

/* 0x10808..0x1083f including signature, nonce and census round. */
static struct {
	u32 start, size, writes, write_tick, readback;
	struct { u32 tick, hs; } pre, first, last;
} zjqs;

void zj_qs_resource(u32 start, u32 size)
{
	unsigned long flags;

	raw_spin_lock_irqsave(&zju_lock, flags);
	zjqs.start = start;
	zjqs.size = size;
	raw_spin_unlock_irqrestore(&zju_lock, flags);
}

void zj_qs_write(int enable, u32 readback)
{
	unsigned long flags;

	raw_spin_lock_irqsave(&zju_lock, flags);
	zjqs.writes = ((zjqs.writes + 1) & GENMASK(30, 0)) |
		      (enable ? BIT(31) : 0);
	zjqs.write_tick = (u32)jiffies;
	zjqs.readback = readback;
	raw_spin_unlock_irqrestore(&zju_lock, flags);
}

void zj_qs_sample(u32 tick, u32 hs)
{
	unsigned long flags;
	typeof(zjqs.pre) sample = { tick, hs };

	if (!tick)
		return; /* Zero denotes a missing sample. */
	raw_spin_lock_irqsave(&zju_lock, flags);
	if (!(zjl.seen & BIT(ZJL_STORE_OK))) {
		zjqs.pre = sample;
	} else if ((s32)(tick - zjl.event[ZJL_STORE_OK].tick) > 0) {
		if (!zjqs.first.tick)
			zjqs.first = sample;
		zjqs.last = sample;
	}
	raw_spin_unlock_irqrestore(&zju_lock, flags);
}

/* 0x11e00..0x11fff: after the slot array, before panic data. */
static struct {
	u32 requests, irq, ret, changes;
	struct zj_evt_sample pre, first;
	struct zj_dma_shot shot[ZJD_COUNT];
	u32 seen, dispatched, first_tick, first_lpos, raw[4];
	struct zj_evt_sample last;
	u32 device[8];
} zje;

void zj_dma_device(u32 parent, u32 domain, u64 mask, u64 coherent, u64 dma)
{
	unsigned long flags;
	u32 data[] = { BIT(31) | parent, domain, lower_32_bits(mask),
		       upper_32_bits(mask), lower_32_bits(coherent),
		       upper_32_bits(coherent), lower_32_bits(dma), upper_32_bits(dma) };

	raw_spin_lock_irqsave(&zju_lock, flags);
	memcpy(zje.device, data, sizeof(data));
	raw_spin_unlock_irqrestore(&zju_lock, flags);
}

void zj_dma_record(enum zj_dma_phase phase, const struct zj_dma_shot *shot)
{
	unsigned long flags;

	raw_spin_lock_irqsave(&zju_lock, flags);
	if (!(zje.seen & BIT(phase))) {
		zje.shot[phase] = *shot;
		zje.seen |= BIT(phase);
	}
	raw_spin_unlock_irqrestore(&zju_lock, flags);
}

void zj_dma_dispatch(u32 raw, u32 lpos)
{
	unsigned long flags;

	if (READ_ONCE(zje.dispatched) >= ARRAY_SIZE(zje.raw))
		return;
	raw_spin_lock_irqsave(&zju_lock, flags);
	if (!zje.dispatched) {
		zje.first_tick = (u32)jiffies;
		zje.first_lpos = lpos;
	}
	if (zje.dispatched < ARRAY_SIZE(zje.raw)) {
		zje.raw[zje.dispatched] = raw;
		WRITE_ONCE(zje.dispatched, zje.dispatched + 1);
	}
	raw_spin_unlock_irqrestore(&zju_lock, flags);
}

void zj_irq_request(int irq, int ret)
{
	unsigned long flags;

	raw_spin_lock_irqsave(&zju_lock, flags);
	zje.requests++;
	zje.irq = irq;
	zje.ret = ret;
	raw_spin_unlock_irqrestore(&zju_lock, flags);
}

void zj_dwc_sample_record(const struct zj_dwc_sample *sample,
			  const struct zj_evt_sample *evt)
{
	unsigned long flags;

	raw_spin_lock_irqsave(&zju_lock, flags);
	if (!(zjl.seen & BIT(ZJL_STORE_OK))) {
		zje.pre = *evt;
	} else if ((sample->packed & BIT(0)) &&
		   (s32)(sample->tick - zjl.event[ZJL_STORE_OK].tick) > 0) {
		if (!zje.first.iter)
			zje.first = *evt;
		else if ((evt->dsts ^ zje.last.dsts) & (GENMASK(21, 18) | 7))
			zje.changes++;
		zje.last = *evt;
		if (!zj_post[0].iter)
			zj_post[0] = *sample;
		zj_post[1] = *sample;
	}
	raw_spin_unlock_irqrestore(&zju_lock, flags);
}

static void zj_link_locked(enum zj_link_step step, int value)
{
	if (step == ZJL_PULL)
		zjl.pulls++;
	if (step != ZJL_MON_LAST && (zjl.seen & BIT(step)))
		return;
	zjl.seen |= BIT(step);
	zjl.event[step].tick = (u32)jiffies;
	zjl.event[step].value = value;
}

void zj_link_event(enum zj_link_step step, int value)
{
	unsigned long flags;

	raw_spin_lock_irqsave(&zju_lock, flags);
	/* The legacy link census records the first writer only. Keep subsequent
	 * configfs requests in order relative to hardware reset and unbind.
	 * Classify the caller, never export a process name or PID.
	 */
	if (step == ZJL_UDC_NONE || step == ZJL_UDC_ENTER)
		zj_usb_record_locked(step == ZJL_UDC_NONE ? "udc_none" : "udc_bind",
				     value == 1);
	zj_link_locked(step, value);
	raw_spin_unlock_irqrestore(&zju_lock, flags);
}

void zj_bus_event(enum zj_bus_step step, u32 value, int result)
{
	static const char * const events[ZJB_COUNT] = {
		[ZJB_DISCONNECT] = "disconnect", [ZJB_RESET] = "reset",
		[ZJB_DONE] = "connect_done", [ZJB_ADDRESS] = "address",
		[ZJB_CONFIG] = "config", [ZJB_STALL] = "stall",
	};
	unsigned long flags;
	u32 n;

	raw_spin_lock_irqsave(&zju_lock, flags);
	n = ++zjb.count[step];
	if (events[step])
		zj_usb_record_locked(events[step], result);
	switch (step) {
	case ZJB_IRQ: if (n == 1) zjb.first_irq = (u32)jiffies; break;
	case ZJB_RESET: if (n == 1) zjb.first_reset = (u32)jiffies; break;
	case ZJB_DONE: if (n == 1) zjb.first_done = (u32)jiffies; break;
	case ZJB_BATCH: zjb.batch_bytes += value; break;
	case ZJB_SETUP:
		if (n == 1)
			zjb.first_setup = (u32)jiffies;
		zjb.last_setup = value;
		break;
	case ZJB_ADDRESS: zjb.address_ret = result; break;
	case ZJB_CONFIG:
		zjb.last_config = value;
		zjb.config_ret = result;
		break;
	case ZJB_SAMPLE:
		zj_link_locked(ZJL_MON_FIRST, value);
		zj_link_locked(ZJL_MON_LAST, value);
		zjb.last_sample = value;
		zjb.sample_events = result;
		zjb.nonempty_samples += !!result;
		break;
	default: break;
	}
	raw_spin_unlock_irqrestore(&zju_lock, flags);
}

void zj_udc_begin(const void *driver, const char *name)
{
	unsigned long flags;

	raw_spin_lock_irqsave(&zju_lock, flags);
	zju_owner = driver;
	memset(&zju.active, 0, sizeof(zju.active));
	zju.active.seq = ++zju.requests;
	zju.active.tick = (u32)jiffies;
	strscpy(zju.active.name, name, sizeof(zju.active.name));
	raw_spin_unlock_irqrestore(&zju_lock, flags);
}

void zj_udc_step(const void *driver, enum zj_udc_step step, int value)
{
	unsigned long flags;
	struct zj_udc_attempt *a = &zju.active;

	raw_spin_lock_irqsave(&zju_lock, flags);
	if (driver != zju_owner || !zju_owner)
		goto out;
	a->seen |= BIT(step);
	if (step == ZJU_MISS || step == ZJU_MATCH)
		a->result[step]++;
	else
		a->result[step] = value;
	switch (step) {
	case ZJU_PROBE: zju.probes++; break;
	case ZJU_BIND: zju.binds++; break;
	case ZJU_START: zju.starts++; break;
	case ZJU_CONNECT: zju.connects++; break;
	case ZJU_STORE:
		zj_usb_record_locked("g1_store", value);
		if (value) {
			if (!zju.failures++)
				zju.first_error = *a;
		} else {
			if (!zju.successes++) {
				zjb.first_ok = *a;
				zj_link_locked(ZJL_STORE_OK, a->seq);
			}
		}
		zju.last = *a;
		zju_owner = NULL;
		memset(a, 0, sizeof(*a));
		break;
	default: break;
	}
out:
	raw_spin_unlock_irqrestore(&zju_lock, flags);
}

void zj_udc_remove(void)
{
	unsigned long flags;

	raw_spin_lock_irqsave(&zju_lock, flags);
	zju.removes++;
	zj_usb_record_locked("g1_remove", 0);
	raw_spin_unlock_irqrestore(&zju_lock, flags);
}

/* 0xb200..0xb7ff: retain the first eight census rows and latest sixteen. */
static void zj_display_round(unsigned int round, bool system_server)
{
	static const unsigned int keys[] = { 148, 144, 171, 176, 180, 186 };
	unsigned long base = zj_page();
	unsigned long *fix;
	unsigned int i, slot = round <= 8 ? round - 1 : 8 + (round - 9) % 16;
	u32 *p;

	if (!base)
		return;
	fix = (unsigned long *)(base + ZJ_FIX3_OFF + 8);
	p = (u32 *)(base + 0xb200 + slot * 64);
	WRITE_ONCE(p[0], 0);
	p[1] = READ_ONCE(*(u32 *)(base + ZJ_NONCE_OFF));
	p[2] = round;
	p[3] = (u32)jiffies;
	p[4] = system_server;
	for (i = 0; i < ARRAY_SIZE(zj_atomic_counts); i++)
		p[5 + i] = atomic_read(&zj_atomic_counts[i]);
	for (i = 0; i < ARRAY_SIZE(keys); i++)
		p[10 + i] = READ_ONCE(fix[keys[i]]);
	smp_store_release(p, (u32)ZJ_BUILD_SIG);
	zj_flush_range((unsigned long)p, (unsigned long)(p + 16));

	/* Last census only. Match its round to the ring before comparing. */
	p = (u32 *)(base + 0xb1c0);
	WRITE_ONCE(p[0], 0);
	p[1] = READ_ONCE(*(u32 *)(base + ZJ_NONCE_OFF));
	p[2] = round;
	p[3] = (u32)jiffies;
	for (i = 0; i < 4; i++) {
		p[4 + i] = atomic_read(&zj_wait_counts[i]);
		p[8 + i] = atomic_read(&zj_busy_counts[i]);
	}
	smp_store_release(p, (u32)ZJ_BUILD_SIG);
	zj_flush_range((unsigned long)p, (unsigned long)(p + 12));

	/* TX wait entry state and CTL reset outcomes, sampled at census. */
	p = (u32 *)(base + 0xb180);
	WRITE_ONCE(p[0], 0);
	p[1] = READ_ONCE(*(u32 *)(base + ZJ_NONCE_OFF));
	p[2] = round;
	p[3] = (u32)jiffies;
	for (i = 0; i < ARRAY_SIZE(zj_tx_counts); i++)
		p[4 + i] = atomic_read(&zj_tx_counts[i]);
	for (i = 0; i < ARRAY_SIZE(zj_reset_counts); i++)
		p[12 + i] = atomic_read(&zj_reset_counts[i]);
	smp_store_release(p, (u32)ZJ_BUILD_SIG);
	zj_flush_range((unsigned long)p, (unsigned long)(p + 15));
	BUILD_BUG_ON(sizeof(zj_kick_data) != 56);
	BUILD_BUG_ON(sizeof(zj_idle_data) != 16);
	p = (u32 *)(base + 0xb140);
	WRITE_ONCE(p[0], 0);
	p[1] = READ_ONCE(*(u32 *)(base + ZJ_NONCE_OFF));
	raw_spin_lock_irq(&zj_kick_lock);
	memcpy(p + 2, zj_kick_data, sizeof(zj_kick_data));
	memcpy((void *)(base + 0xb1f0), zj_idle_data, sizeof(zj_idle_data));
	BUILD_BUG_ON(sizeof(zj_irq_win) != 28 * sizeof(u32));
	{
		u32 *q = (u32 *)(base + 0xb9c0);

		WRITE_ONCE(q[0], 0);
		q[1] = p[1];
		q[2] = round;
		q[3] = (u32)jiffies;
		memcpy(q + 4, zj_irq_win, sizeof(zj_irq_win));
		smp_store_release(q, (u32)ZJ_BUILD_SIG);
	}
	BUILD_BUG_ON(sizeof(zj_reg_win) != 36 * sizeof(u32));
	{
		u32 *q = (u32 *)(base + 0xba40);

		WRITE_ONCE(q[0], 0);
		q[1] = p[1];
		q[2] = round;
		q[3] = (u32)jiffies;
		memcpy(q + 4, zj_reg_win, sizeof(zj_reg_win));
		smp_store_release(q, (u32)ZJ_BUILD_SIG);
	}
	BUILD_BUG_ON(sizeof(zj_timing) != 14 * sizeof(u32));
	{
		u32 *q = (u32 *)(base + 0xbb00);

		WRITE_ONCE(q[0], 0);
		q[1] = p[1];
		q[2] = round;
		q[3] = (u32)jiffies;
		memcpy(q + 4, zj_timing, sizeof(zj_timing));
		smp_store_release(q, (u32)ZJ_BUILD_SIG);
	}
	BUILD_BUG_ON(sizeof(zj_fix_win) != 18 * sizeof(u32));
	{
		u32 *q = (u32 *)(base + 0xbb80);

		WRITE_ONCE(q[0], 0);
		q[1] = p[1];
		q[2] = round;
		q[3] = (u32)jiffies;
		memcpy(q + 4, zj_fix_win, sizeof(zj_fix_win));
		smp_store_release(q, (u32)ZJ_BUILD_SIG);
	}
	BUILD_BUG_ON(sizeof(zj_late) != 34 * sizeof(u32));
	{
		u32 *q = (u32 *)(base + 0xbc00);

		WRITE_ONCE(q[0], 0);
		q[1] = p[1];
		q[2] = round;
		q[3] = (u32)jiffies;
		memcpy(q + 4, zj_late, sizeof(zj_late));
		smp_store_release(q, (u32)ZJ_BUILD_SIG);
	}
	BUILD_BUG_ON(sizeof(zj_rc_log) != 84 * sizeof(u32));
	{
		u32 *q = (u32 *)(base + 0xbd00);

		WRITE_ONCE(q[0], 0);
		q[1] = p[1];
		q[2] = round;
		q[3] = (u32)jiffies;
		memcpy(q + 4, zj_rc_log, sizeof(zj_rc_log));
		smp_store_release(q, (u32)ZJ_BUILD_SIG);
	}
	BUILD_BUG_ON(sizeof(zj_dispatch) != 18 * sizeof(u32));
	{
		u32 *q = (u32 *)(base + 0xbe80);

		WRITE_ONCE(q[0], 0);
		q[1] = p[1];
		q[2] = round;
		q[3] = (u32)jiffies;
		memcpy(q + 4, zj_dispatch, sizeof(zj_dispatch));
		smp_store_release(q, (u32)ZJ_BUILD_SIG);
	}
	raw_spin_unlock_irq(&zj_kick_lock);
	zj_flush_range(base + 0xbe80, base + 0xbed8);
	zj_flush_range(base + 0xbd00, base + 0xbe60);
	zj_flush_range(base + 0xbc00, base + 0xbc98);
	zj_flush_range(base + 0xbb80, base + 0xbbd8);
	zj_flush_range(base + 0xbb00, base + 0xbb48);
	zj_flush_range(base + 0xb9c0, base + 0xba40);
	zj_flush_range(base + 0xb1f0, base + 0xb200);
	zj_flush_range(base + 0xba40, base + 0xbae0);
	smp_store_release(p, (u32)ZJ_BUILD_SIG);
	zj_flush_range((unsigned long)p, (unsigned long)(p + 16));
	BUILD_BUG_ON(sizeof(zj_ctl) != 27 * sizeof(u32));
	p = (u32 *)(base + 0xb840);
	WRITE_ONCE(p[0], 0);
	p[1] = READ_ONCE(*(u32 *)(base + ZJ_NONCE_OFF));
	p[2] = round;
	p[3] = (u32)jiffies;
	raw_spin_lock_irq(&zj_ctl_lock);
	memcpy(p + 4, &zj_ctl, sizeof(zj_ctl));
	raw_spin_unlock_irq(&zj_ctl_lock);
	smp_store_release(p, (u32)ZJ_BUILD_SIG);
	zj_flush_range((unsigned long)p, (unsigned long)(p + 31));
	BUILD_BUG_ON(sizeof(zj_paths) != 28 * sizeof(u32));
	p = (u32 *)(base + 0xb900);
	WRITE_ONCE(p[0], 0);
	p[1] = READ_ONCE(*(u32 *)(base + ZJ_NONCE_OFF));
	p[2] = round;
	p[3] = (u32)jiffies;
	raw_spin_lock_irq(&zj_ctl_lock);
	memcpy(p + 4, &zj_paths, sizeof(zj_paths));
	raw_spin_unlock_irq(&zj_ctl_lock);
	smp_store_release(p, (u32)ZJ_BUILD_SIG);
	zj_flush_range((unsigned long)p, (unsigned long)(p + 32));
	BUILD_BUG_ON(sizeof(zj_retire) != 12 * sizeof(u32));
	p = (u32 *)(base + 0xb980);
	WRITE_ONCE(p[0], 0);
	p[1] = READ_ONCE(*(u32 *)(base + ZJ_NONCE_OFF));
	p[2] = round;
	p[3] = (u32)jiffies;
	raw_spin_lock_irq(&zj_ctl_lock);
	memcpy(p + 4, &zj_retire, sizeof(zj_retire));
	raw_spin_unlock_irq(&zj_ctl_lock);
	smp_store_release(p, (u32)ZJ_BUILD_SIG);
	zj_flush_range((unsigned long)p, (unsigned long)(p + 16));
	BUILD_BUG_ON(sizeof(zju) != 56 * sizeof(u32));
	p = (u32 *)(base + 0xbf00);
	WRITE_ONCE(p[0], 0);
	p[1] = READ_ONCE(*(u32 *)(base + ZJ_NONCE_OFF));
	p[2] = round;
	p[3] = (u32)jiffies;
	BUILD_BUG_ON(sizeof(zjb) != 44 * sizeof(u32));
	/* 0x10900..0x109ff: bus summary plus two post-STORE samples. */
	{
		u32 *q = (u32 *)(base + 0x10900);
		u32 *r = (u32 *)(base + 0x10840);
		u32 *s = (u32 *)(base + 0x10808);
		u32 *e = (u32 *)(base + 0x11e00);

		BUILD_BUG_ON(sizeof(zje) != 0x1f0);
		WRITE_ONCE(e[0], 0);
		memcpy(e + 1, p + 1, 3 * sizeof(u32));
		BUILD_BUG_ON(sizeof(zjqs) != 11 * sizeof(u32));
		WRITE_ONCE(s[0], 0);
		memcpy(s + 1, p + 1, 2 * sizeof(u32));
		BUILD_BUG_ON(sizeof(zjl) != 44 * sizeof(u32));
		BUILD_BUG_ON(sizeof(zj_post) != 0x40);
		WRITE_ONCE(r[0], 0);
		memcpy(r + 1, p + 1, 3 * sizeof(u32));
		WRITE_ONCE(q[0], 0);
		memcpy(q + 1, p + 1, 3 * sizeof(u32));
		raw_spin_lock_irq(&zju_lock);
		memcpy(p + 4, &zju, sizeof(zju));
		memcpy(e + 4, &zje, sizeof(zje));
		memcpy(q + 4, &zjb, sizeof(zjb));
		memcpy(q + 48, zj_post, sizeof(zj_post));
		memcpy(s + 3, &zjqs, sizeof(zjqs));
		memcpy(r + 4, &zjl, sizeof(zjl));
		raw_spin_unlock_irq(&zju_lock);
		smp_store_release(s, (u32)ZJ_BUILD_SIG);
		smp_store_release(e, (u32)ZJ_BUILD_SIG);
		zj_flush_range(base + 0x11e00, base + 0x12000);
		zj_flush_range(base + 0x10808, base + 0x10840);
		smp_store_release(r, (u32)ZJ_BUILD_SIG);
		zj_flush_range(base + 0x10840, base + 0x10900);
		smp_store_release(q, (u32)ZJ_BUILD_SIG);
		zj_flush_range(base + 0x10900, base + 0x10a00);
	}
	smp_store_release(p, (u32)ZJ_BUILD_SIG);
	zj_flush_range(base + 0xbf00, base + 0xbff0);
	if (round == 1)
		pr_info("zj-usb v440 QCOM hwspinlock candidate online=%u\n", num_online_cpus());
}

static unsigned int zj_census_round;

static void zj_census_work(struct work_struct *w)
{
	extern void zj_v286(unsigned int i, unsigned long v);
	struct task_struct *p;
	unsigned int total = 0;
	unsigned int f_init = 0, f_zygote = 0, f_sf = 0;
	unsigned int f_vold = 0, f_syssrv = 0, f_adbd = 0;
	/* v301：vold 依赖链进程计数 */
	unsigned int f_vdc = 0, f_storaged = 0, f_keystore = 0, f_svc = 0;
	/* v373：存活判据细节（写 0x10D00 独立区） */
	unsigned int j_zy = 0, j_sf = 0, j_adbd = 0, j_vold = 0;
	unsigned int j_comp = 0, j_ss = 0, j_dstate = 0;
	unsigned long j_init_state = 0, j_newest_pid = 0, j_newest_comm = 0;

	read_lock(&tasklist_lock);
	for_each_process(p) {
		const char *c = p->comm;
		unsigned long j_st = (unsigned long)READ_ONCE(p->__state);
		unsigned int j_k;

		total++;
		if (p->pid == 1) {
			f_init = 1;
			j_init_state = j_st;
		}
		if (j_st & TASK_UNINTERRUPTIBLE)
			j_dstate++;
		if ((unsigned long)p->pid > j_newest_pid) {
			j_newest_pid = (unsigned long)p->pid;
			j_newest_comm = 0;
			for (j_k = 0; j_k < 8 && c[j_k]; j_k++)
				j_newest_comm |= (unsigned long)(unsigned char)c[j_k] << (8 * j_k);
		}
		if (strstr(c, "composer"))
			j_comp++;
		if (!strncmp(c, "zygote", 6)) {
			f_zygote = 1;
			j_zy++;
		}
		else if (!strncmp(c, "surfaceflinger", 14)) {
			f_sf = 1;
			j_sf++;
		}
		else if (!strncmp(c, "vold", 4)) {
			f_vold = 1;
			j_vold++;
		}
		else if (!strncmp(c, "system_server", 13)) {
			f_syssrv = 1;
			j_ss++;
		}
		else if (!strncmp(c, "adbd", 4)) {
			f_adbd = 1;
			j_adbd++;
		}
		/*
		 * ═══ zijin v301：记录 vold 依赖链进程的实际 comm ═══
		 *
		 * 【v300 实测】系统终于活了（init=1 / 311 进程 / surfaceflinger=1 /
		 *   `/data` 已挂载 dev=sda33），但 **vold=0**。
		 *   日志有 `vdc: Waited 0ms for vold` + `binder: send failed reply
		 *   for transaction 1382, target dead` + `apexd: Native process
		 *   'vendor.per_mgr' is crashing`。
		 *
		 * 【为什么扩展】`strncmp(c,"vold",4)` 只匹配 comm 前 4 字节。
		 *   如果 vold 的真实 comm 是 `vold` 就能匹配；但 `vdc`（vold 的
		 *   binder 客户端）不会匹配。**先把 vold 依赖链上所有进程的实际
		 *   comm 前 8 字节记下来**，下一轮就能确定"vold 是没启动、
		 *   还是启动后崩溃、还是 comm 不是我以为的那个"。
		 *
		 * 【判据】0x10C00 区 index 19（前 4 个命中的 comm，各 2 字节哈希），
		 *   配合 index 20 之后的原始 comm（这里用 hash 压缩到 1 个 u64）。
		 *   index 19 布局：bits[15:0]=vold命中数 bits[31:16]=vdc命中数
		 *   bits[47:32]=storaged命中数 bits[63:48]=keystore命中数
		 */
		if (!strncmp(c, "vdc", 3))
			f_vdc++;
		else if (!strncmp(c, "storaged", 8))
			f_storaged++;
		else if (!strncmp(c, "keystore", 8) || !strncmp(c, "keymint", 7))
			f_keystore++;
		else if (!strncmp(c, "servicemanager", 14))
			f_svc++;
	}
	read_unlock(&tasklist_lock);

	/* v373：存活判据细节落到 0x10D00 区 */
	zj_live(1, jiffies);
	zj_live(3, (unsigned long)total);
	zj_live(4, (unsigned long)j_zy);
	zj_live(5, (unsigned long)j_sf);
	zj_live(6, (unsigned long)j_adbd);
	zj_live(7, (unsigned long)j_vold);
	zj_live(8, (unsigned long)j_comp);
	zj_live(9, (unsigned long)j_ss);
	zj_live(10, j_init_state);
	zj_live(11, (unsigned long)j_dstate);
	zj_live(12, j_newest_pid);
	zj_live(13, j_newest_comm);

	/* v292：完全回退到 v288 的判据集（v289~v291 三轮连续退回 v287 状态，
	 * 嫌疑集中在 v289 加的 0x10D00 区 + platform.c 判据 + 扩展普查）。
	 * 本轮只保留 v288 已实证能跑通 108 设备 / 266 进程的 6 项。 */
	zj_census_round++;
	if (j_adbd)
		zj_link_event(ZJL_ADBD, zj_census_round);
	zj_display_round(zj_census_round, !!j_ss);
	zj_live(2, (unsigned long)zj_census_round);
	zj_v286(1, ((unsigned long)zj_census_round << 8) | (total ? 1UL : 0UL));
	zj_v286(2, (unsigned long)f_init);
	zj_v286(3, (unsigned long)total);
	zj_v286(4, (unsigned long)f_zygote);
	zj_v286(5, (unsigned long)f_sf);
	zj_v286(6, (unsigned long)f_vold);
	zj_v286(7, (unsigned long)f_syssrv);
	zj_v286(8, (unsigned long)f_adbd);
	/* v301：vold 依赖链进程计数（各占 16 位，饱和到 0xFFFF） */
	zj_v286(19, ((unsigned long)(f_vold ? 1 : 0) << 0) |
		     ((unsigned long)(f_vdc > 0xFFFF ? 0xFFFF : f_vdc) << 16) |
		     ((unsigned long)(f_storaged > 0xFFFF ? 0xFFFF : f_storaged) << 32) |
		     ((unsigned long)(f_keystore > 0xFFFF ? 0xFFFF : f_keystore) << 48));

	/* 最多跑 60 轮（5 分钟），之后不再占 CPU */
	if (zj_census_round < 120)
		schedule_delayed_work(&zj_census_w, msecs_to_jiffies(5000));
}

static int __init zj_census_init(void)
{
	INIT_DELAYED_WORK(&zj_census_w, zj_census_work);
	zj_live(17, jiffies);
	/* 第一轮放在 15s：给 init 留出起服务的时间，但不用等 75s（tombstone） */
	schedule_delayed_work(&zj_census_w, msecs_to_jiffies(15000));
	return 0;
}
late_initcall(zj_census_init);

void zj_panic_hook_install(void)
{
	static int hooked;

	if (!hooked) {
		unsigned long base = zj_page();

		if (base) {
			unsigned long bc = *(volatile unsigned long *)(base + 0x0F40UL);

			*(volatile unsigned long *)(base + ZJ_NONCE_OFF) = bc;
			*(volatile unsigned long *)(base + ZJ_STAGE_OFF) = 0xFFFFFFFFUL;
			*(volatile unsigned long *)(base + 0xB800UL) = 0UL;
			*(volatile unsigned int *)(base + ZJ_PD_DESC) =
				(unsigned int)ZJ_PD_CLEARED;
			*(volatile unsigned int *)(base + ZJ_PD_LOG) =
				(unsigned int)ZJ_PD_CLEARED;
			zj_flush_range(base + ZJ_NONCE_OFF, base + ZJ_NONCE_OFF + 8UL);
			zj_flush_range(base + ZJ_STAGE_OFF, base + ZJ_STAGE_OFF + 8UL);
			zj_flush_range(base + 0xB800UL, base + 0xB808UL);
			zj_flush_range(base + ZJ_PD_DESC, base + ZJ_PD_DESC + 8UL);
			zj_flush_range(base + ZJ_PD_LOG, base + ZJ_PD_LOG + 8UL);
			*(volatile unsigned long *)(base + 0x12400UL) = 0UL;
			zj_flush_range(base + 0x12400UL, base + 0x12408UL);
			*(volatile unsigned long *)(base + ZJ_FIX_OFF) = 0UL;
			zj_flush_range(base + ZJ_FIX_OFF, base + ZJ_FIX_OFF + 8UL);
			/* v221：关键日志过滤区每次启动清零（否则上一轮的混进来） */
			*(volatile unsigned int *)(base + ZJ_ULOG_OFF) = 0U;
			zj_flush_range(base + ZJ_ULOG_OFF, base + ZJ_ULOG_OFF + 8UL);
			/* v197：FIX3 的 key 128..255 是"跨启动取最大"的进度区。
			 * 每轮必须清一次，但不能**每次启动**都清（那就失去跨启动取最大的意义）：
			 * 用 key 255 当签名，签名不符（= 换了一版内核/新的一轮）才清。
			 * 签名带版本号，换版本自动重置。FIX3 的 magic 不能清（清了会把
			 * 0..127 一起重置，那些是其它驱动的判据），所以手工清这一段。 */
			{
				volatile unsigned long *q =
					(volatile unsigned long *)(base + ZJ_FIX3_OFF + 8UL);
				unsigned int k;

				/* zijin v284：签名 0xF1F3FF -> 0xF1F4FF。
				 * 本轮判据挪到 key176-191（全部落在 128..254 区间内
				 * ⟹ 换版本自动清零，不跨轮残留）。 */
				if (q[255] != ZJ_BUILD_SIG) {
					for (k = 128; k < 255; k++)
						q[k] = 0UL;
					q[255] = ZJ_BUILD_SIG;
					zj_flush_range(base + ZJ_FIX3_OFF + 8UL + 8UL * 128UL,
						       base + ZJ_FIX3_OFF + 8UL + 8UL * 256UL);
				}
				/* v284：key191 = 哨兵。key176-191 是本轮判据区，
				 * 拿到转储先确认这个值在，再看其余数据（铁律 7）。 */
				q[191] = 0x5A17E284UL;
				zj_flush_range(base + ZJ_FIX3_OFF + 8UL + 8UL * 191UL,
					       base + ZJ_FIX3_OFF + 8UL + 8UL * 192UL);
			}
		}
		zj_kdumper.dump = zj_kdumper_dump;
		zj_kdumper.max_reason = KMSG_DUMP_PANIC;
		zj_kdumper_ok = (kmsg_dump_register(&zj_kdumper) == 0);
		register_die_notifier(&zj_die_blk);
		pr_info("zj-dpu kmsg_dumper=%d\n", zj_kdumper_ok);
		atomic_notifier_chain_register(&panic_notifier_list, &zj_panic_blk);
		hooked = 1;
	}
}

/* ---------------- zijin v234：ION heap 逐个诊断区（0x10A00）----------------
 *
 * 【为什么新开】v233 用 FIX3 的聚合编码（key190/191/222）记 ION 判据，实测**自相矛盾**：
 *   key190 低8=8（失败 8）、key191 低8=1（成功 1）、key222 低8=9（声明 9）⟹ 8+1=9 ✓
 *   但 key222 bits[39:32]=2（cma_area==NULL 计数）⟹ **2 > 成功数 1，逻辑不可能**。
 * 根因：聚合编码把"计数"和"明细"塞进同一个 u64，多次写互相覆盖，且静态计数器
 * （zj_ion_ok / zj_cma_null_cnt）在 probe 重入时会累加 —— **判据本身不可信**。
 *
 * 【v234 做法】每 heap 一个**独立 u64 槽**，一次写、无聚合、无累加：
 *   0x10A00 + 8*i（i = heap 序号 0..8）
 *   bits[63:40] = heap id（**24 bit**，5.4 DT 的 reg 首格）
 *   bits[39:32] = heap type（8 bit，ion_heap_type 枚举）
 *   bits[31:24] = 结果：0=未处理 1=建成 2=★建成但 cma_area==NULL 3=创建失败
 *   bits[23:16] = 失败原因码（ion_heap_create 写回）
 *   bits[15:0]  = name 的前 2 字符（ASCII，辅助肉眼核对）
 *
 * ═══ zijin v235：两个修正（v234 实测暴露）═══
 *  ① **id 位宽 16 → 26 bit**。v234 用 16 bit、v235 用 25 bit 都**装不下**
 *     `MSM_SYSTEM` 的 id = `33554432` = `0x2000000` = **2^25**
 *     —— 要表示 2^25 需要 **26 bit**（bit0..bit25）。v234/v235 实测槽 0 的
 *     id 都是 0（靠 name='sys' 才认出是 system heap）。
 *     v236 用 bits[63:38]（26 bit，上限 67108863）。
 *  ② **name 只留 2 字符**：给 id 让位。判读主要靠 id + type，name 只是辅助。
 *
 * 【位置】0x10A00：FIX3 末 0x10808 与 slot 数组 0x11000 之间，本轮已用 grep
 * 确认 init/ drivers/usb/dwc3/ drivers/staging/android/ion/ drivers/gpu/drm/msm/
 * drivers/iommu/arm/ security/selinux/ 下零命中（其它目录的 0x10Axx 是无关驱动
 * 的寄存器常量）。9 个 heap 占 0x10A00..0x10A47，离 0x11000 还有 0x7B8 余量。
 */
#define ZJ_ION_DIAG_OFF	0x10A00UL
#define ZJ_ION_DIAG_N	9

void zj_ion_diag(unsigned int i, unsigned int id, unsigned int type,
		 unsigned int result, unsigned int reason, const char *name)
{
	unsigned long base = zj_page();
	volatile unsigned long *p;
	unsigned long v;
	int k;

	if (!base || i >= ZJ_ION_DIAG_N)
		return;
	p = (volatile unsigned long *)(base + ZJ_ION_DIAG_OFF + 8UL * i);
	/*
	 * v236 布局：id **26 bit**（bits[63:38]）| type 6 bit（bits[37:32]）|
	 *            result 6 bit（bits[31:26]）| reason 6 bit（bits[25:20]）|
	 *            name 2 字符（bits[15:0]，各 8 bit）
	 *
	 * v235 用了 25 bit，但 MSM_SYSTEM 的 id = 33554432 = **2^25**，
	 * 要表示 2^25 需要 **26 bit**（bit0..bit25）⟹ v235 实测槽 0 的 id 仍是 0。
	 * 26 bit 上限 = 2^26-1 = 67108863，装得下。
	 */
	v = ((unsigned long)(id & 0x3ffffff) << 38) |
	    ((unsigned long)(type & 0x3f) << 32) |
	    ((unsigned long)(result & 0x3f) << 26) |
	    ((unsigned long)(reason & 0x3f) << 20);
	if (name)
		for (k = 0; k < 2 && name[k]; k++)
			v |= (unsigned long)(unsigned char)name[k] << (8 - 8 * k);
	*p = v;
	zj_flush_range(base + ZJ_ION_DIAG_OFF + 8UL * i,
		       base + ZJ_ION_DIAG_OFF + 8UL * i + 8UL);
}

/* ---------------- zijin v237：secure_carveout / hyp_assign 诊断槽 ----------------
 *
 * 【为什么新开】v235/v236 实测 SECURE_CARVEOUT（id=32768）**连续两轮创建失败**
 * （0x10A00 槽 2 = 创建失败 / 原因码 4），且 v236 把 secure_buffer 从
 * `subsys_initcall` 提到 `arch_initcall`（System.map 里
 * `__initcall__kmod_secure_buffer__..._init3`）**仍未解决**。
 * ⟹ 需要把 `ion_sc_add_child()` 的 4 个失败点、以及 `hyp_assign_phys()`
 * 内部的失败点分开记。
 *
 * 【位置】0x10A50..0x10A67：ION 诊断区（0x10A00..0x10A47）之后、
 * slot 数组（0x11000）之前，184 字节空位里取 3 个 u64。
 * 不用 FIX3 key190/191 的原因：secure_buffer.c 在 `arch_initcall`
 * 阶段跑（级别 3），而 `msm_mdss.c:496` 每轮清 FIX3 key 0..119、
 * 且 FIX3 的自愈会清 128..254（v233 已修成不清 key255，但 128..254
 * 换版本时仍会清）—— 独立槽更稳。
 *
 * 槽位语义：
 *   0x10A50  slot0 = hyp_assign_phys：0xDEAD0001=dev 未赋值 / 0x600D0001=dev 就绪
 *   0x10A58  slot1 = hyp_assign_table 返回码（0=成功，负=TZ/SCM 拒绝）
 *   0x10A60  slot2 = ion_sc_add_child 失败步骤（1=phandle 2=addr_to_res
 *              3=carveout_create 4=token/hyp_assign 0x600D=成功）
 *   ── v238 新增（区分两个 -EADDRNOTAVAIL 来源）──
 *   0x10A68  slot3 = 0xD0000001=走了 dma_mapping_error / 0xD0000002=走了 SCM 失败
 *   0x10A70  slot4 = qcom_scm_assign_mem_regions 的**真实**返回码
 *   0x10A78  slot5 = 传给 SCM 的 base(高32)/size(低32)，各右移 12 位
 */
#define ZJ_SC_DIAG_OFF	0x10A50UL
#define ZJ_SC_DIAG_N	21

void zj_sc_diag(unsigned int i, unsigned long v)
{
	unsigned long base = zj_page();
	volatile unsigned long *p;

	if (!base || i >= ZJ_SC_DIAG_N)
		return;
	p = (volatile unsigned long *)(base + ZJ_SC_DIAG_OFF + 8UL * i);
	*p = v;
	zj_flush_range(base + ZJ_SC_DIAG_OFF + 8UL * i,
		       base + ZJ_SC_DIAG_OFF + 8UL * i + 8UL);
}

/* ---------------- v253：kgsl（GPU）专用诊断区（0x10B00）----------------
 * 【为什么不用 0xE000 kwlog】v253 实测：kwlog 关键词表里的 `"drm"` 会命中
 *   audit 的 `path="...drm_config_prop:s0"` / `drm_forcel3_prop` /
 *   `drm_service_config_prop`，设备跑 400s 后 **0xE000 被这些 audit 行刷满并
 *   回卷**（v253c 实测 kwlog 只剩 299s~398s 的 audit 行）⟹ 开机早期的
 *   kgsl/zj-kgsl 证据全部被卷走，**分不清 kgsl 是没 bind 还是 GPU 起不来**。
 *   同一轮已把 `"drm"` 从关键词表里去掉；这里再加一个**不回卷、不受日志
 *   噪声影响**的固定槽区，作为 kgsl probe 的第一手证据。
 *
 * 【位置】0x10B00..0x10FFF（SC diag 末端 0x10AF8 之后、slot 数组 0x11000 之前，
 *   0x500 字节 = 160 个 u64）。全树 grep `0x10Bxx` 只命中无关驱动常量。
 *
 * 【槽位语义】
 *   slot0 = kgsl_3d_init 进入标记      0x600D0001
 *   slot1 = kgsl_core_init() 返回码
 *   slot2 = platform_driver_register(kgsl-3d) 返回码
 *   slot3 = adreno_probe 进入标记       0x600D0002
 *   slot4 = adreno_add_gmu_components() 有没有匹配到 GMU 组件（0/1）
 *   slot5 = adreno_probe 返回码
 *   slot15 = defer 的 supplier 名字前 8 字节（core.c）
 *   slot16 = 放行标记（v253=0x600D0003 / v254=0x600D0004）
 *   slot17 = zj_kgsl_comp_add() 返回码（v254，zj_overlay.c）
 *   slot18 = component_master_add_with_match() 返回码（v254，adreno.c）
 *   slot19 = dpu_dev_probe 进入标记（v254，dpu_kms.c）0x600D0254
 *   slot20 = DPU 的 device_links_check_suppliers() 返回码（v254，core.c）
 *   slot23 = 启动哨兵 0x600D0254（v254，验证「启动全局清零」真的跑了）
 *
 * 【v254：必须每轮清零（铁律 19）】
 *   v253 实测踩坑：v252 本轮的邮箱里 0x10B00 仍读出 v253l 的
 *   slot3=0x600D0002 / slot5=0 / slot10=1 —— 而 v252 的 Image 里
 *   **根本没有 kgsl 驱动**（`qcom,yupik-gpucc`=0）。
 *   ⟹ 跨启动残留会被误读成本轮数据。这里加「全局只清一次 + 写哨兵」。
 */
#define ZJ_KGSL_DIAG_OFF	0x10B00UL
#define ZJ_KGSL_DIAG_N		24
#define ZJ_KGSL_SENTINEL	0x600D0254UL

static int zj_kgsl_diag_cleared;

void zj_kgsl_diag(unsigned int i, unsigned long v)
{
	unsigned long base = zj_page();
	volatile unsigned long *p;

	if (!base || i >= ZJ_KGSL_DIAG_N)
		return;
	p = (volatile unsigned long *)(base + ZJ_KGSL_DIAG_OFF);

	/* v254：整区只在本轮第一次写入前清零，并落哨兵（铁律 19/铁律 11） */
	if (!zj_kgsl_diag_cleared) {
		unsigned int k;

		for (k = 0; k < ZJ_KGSL_DIAG_N; k++)
			p[k] = 0;
		p[ZJ_KGSL_DIAG_N - 1] = ZJ_KGSL_SENTINEL;
		zj_flush_range(base + ZJ_KGSL_DIAG_OFF,
			       base + ZJ_KGSL_DIAG_OFF + 8UL * ZJ_KGSL_DIAG_N);
		zj_kgsl_diag_cleared = 1;
	}

	p[i] = v;
	zj_flush_range(base + ZJ_KGSL_DIAG_OFF + 8UL * i,
		       base + ZJ_KGSL_DIAG_OFF + 8UL * i + 8UL);
}

/* ---------------- zijin v286：独立判据区（0x10C00，告别 FIX3 撞车）----------------
 *
 * 【为什么必须新开】v284/v285 连续两轮判据被撞：
 *   ① v285 的进程普查放 key120..127 ⟹ 被 `arm-smmu.c` 的 `zj_smmu_cur()`
 *      覆盖（它是**间接**写 `zj_fix3(key, val)`，我的字面量 grep 漏了它）。
 *   ② v284/v285 的 GMU 判据放 key176..183 ⟹ 被 `dpu_encoder.c:1702` 的
 *      `base = (zj_kickoff_snap_cnt == 2) ? 180 : 176` 覆盖。
 *   ③ key222 被 `msm_ion.c` 的 `ZJ_ION_KEY_DECL` 占用。
 *   ⟹ **FIX3 256 个 key 已被 8 个驱动瓜分，任何"看起来空闲"的 key 都不安全**。
 *
 * 【位置】0x10C00..0x10FFF（1024 字节）：
 *   - kgsl 区 0x10B00 + 24*8 = 0x10BC0 ⟹ 0x10C00 在其后
 *   - slot 数组从 0x11000 起 ⟹ 0x10FFF 在其前
 *   - 本项目全树 grep `0x10C[0-9a-fA-F]` 零命中（命中的都是无关驱动的
 *     寄存器常量：cx25821/mixart/ice）
 *
 * 【布局】u64 数组，index 语义见下表；第 0 个槽固定是哨兵（铁律 7/19）。
 *   0  = 哨兵 0x5A17E286（拿到转储先确认它，值不对说明不是本轮）
 *   1  = 普查轮次（高 56 位）| 有进程（低 8 位）
 *   2  = init(pid 1) 存活
 *   3  = 进程总数
 *   4  = zygote
 *   5  = surfaceflinger
 *   6  = vold
 *   7  = system_server
 *   8  = adbd
 *   9  = GMU/adreno 步号（0x6Dxxxxxx=gmu 文件 / 0x6Exxxxxx=adreno.c）
 *   10 = GMU/adreno 该步返回值
 *   11 = iommu_init 返回码
 *   12 = deferred probe 当前设备名（前 8 字节 ASCII）
 *   13 = deferred probe 已完成设备数（bus_probe_device 返回后才 +1）
 *   14 = kernel_init_freeable() 返回标记
 *   15 = SYSTEM_RUNNING
 *   16 = 即将 run_init_process()
 *   17 = 当前 initcall 地址
 *   18 = KernelSU 步号
 *   19 = 保留
 *
 * 【清零策略】同 kgsl 区：整区只在本轮**第一次写入前**清零 + 落哨兵
 *   （铁律 19：判据区不按轮清零会跨启动残留，v253 实测踩过）。
 */
#define ZJ_V286_OFF	0x10C00UL
#define ZJ_V286_N	20
#define ZJ_V286_SENTINEL	0x5A17E286UL

static int zj_v286_cleared;

void zj_v286(unsigned int i, unsigned long v)
{
	unsigned long base = zj_page();
	volatile unsigned long *p;

	if (!base || i >= ZJ_V286_N)
		return;
	p = (volatile unsigned long *)(base + ZJ_V286_OFF);

	if (!zj_v286_cleared) {
		unsigned int k;

		for (k = 0; k < ZJ_V286_N; k++)
			p[k] = 0;
		p[0] = ZJ_V286_SENTINEL;
		zj_flush_range(base + ZJ_V286_OFF,
			       base + ZJ_V286_OFF + 8UL * ZJ_V286_N);
		zj_v286_cleared = 1;
	}

	p[i] = v;
	zj_flush_range(base + ZJ_V286_OFF + 8UL * i,
		       base + ZJ_V286_OFF + 8UL * i + 8UL);
}

/* v292：v289 的 0x10D00 扩展判据区已整段回退。
 * 【为什么】v288 是 31 轮以来唯一成功的版本（deferred probe 跑完 108 个设备、
 *   init 存活、266 进程、audio/bluetooth/power/sensors/thermal/neuralnetworks
 *   等 HAL 全部启动成功、dwc3 步号 47 走完）。
 *   而 v289 / v290 / v291 **连续三轮退回 v287 状态**：
 *     [13]=58 卡在 a600000、[9] 停在 gmu 步号 31（dwc3 probe 从未被调用）、
 *     0x10D00 哨兵是垃圾值（判据区从未被写过）、platform.c 判据 [4]~[7] 全垃圾。
 *   三轮相对 v288 的新增只有：0x10D00 区 + platform.c 判据 + 扩展普查
 *   （kwlog 关键词与 filp_open 已在 v291 回退，仍失败）。
 *   ⟹ 本轮做对照实验：**功能代码完全等于 v288**，只改版本串/签名。
 *   若 v292 复现 v288 的成功 ⟹ 确认是 v289 那批改动引入的回归，
 *   再逐项加回定位；若仍失败 ⟹ 说明 v288 本身是时序侥幸，需换方向。

 */

/* ---------------- software watchdog (legacy) ---------------- */

static struct timer_list zj_wd_timer;
static unsigned long zj_wd_stage;
static unsigned long zj_wd_cnt;

static void zj_wd_cb(struct timer_list *t)
{
	(void)t;
	zj_wd_cnt++;
	if (zj_wd_cnt > 30000UL) {
		zj_wd_stage = 0xE0000000UL | zj_wd_stage;
		zj_reason('W');
		zj_reset();
	}
	mod_timer(&zj_wd_timer, jiffies + 1);
}

static int zj_wd_on;

static void zj_wd_stop(void)
{
	if (zj_wd_on) {
		del_timer_sync(&zj_wd_timer);
		zj_wd_on = 0;
	}
}

void __init zj_bringup_start_kernel(void)
{
	/* v217：zj_cp_boot() 已挪到 zj_bringup_after_setup_arch()（此处 zj_page() 恒 0） */
	zj_cp(0);
	early_fixmap_init();
	early_ioremap_init();
}

void zijin_vbar_patch(unsigned long a);

void __init zj_bringup_after_cgroup_init(void)
{
	zj_cp(3);
	timer_setup(&zj_wd_timer, zj_wd_cb, 0);
	mod_timer(&zj_wd_timer, jiffies + 1);
	zj_wd_on = 1;
	zj_panic_hook_install();
	zj_wd_stop();
	((void (*)(unsigned long))zijin_vbar_patch)(0);
	/* v217：尽早查一次 haven 虚拟看门狗状态（只读）。
	 * v217 实测 status.a1=0（没使能）、PET 返回 -1 ⟹ 不是 38s 重启的原因，v218 不再喂狗。 */
	zj_hh_wdt_query("early");
}

void zijin_vbar_patch(unsigned long a)
{
	(void)a;
}


/* ---------------- v70(PG234BO): 批量写槽（u64 槽数组，一次 flush） ---------------- */
void zj_slot_blob(unsigned long slot0, const void *buf, unsigned long nbytes)
{
	unsigned long base = zj_page();
	volatile unsigned int *m;
	volatile unsigned long *p;
	const unsigned char *b = buf;
	unsigned long i, k, n;

	if (!base || !buf)
		return;
	m = (volatile unsigned int *)(base + ZJ_SLOT_OFF);
	p = (volatile unsigned long *)(base + ZJ_SLOT_OFF + 8UL);
	if (*m != ZJ_SLOT_MAGIC) {
		*m = ZJ_SLOT_MAGIC;
		for (i = 0; i < ZJ_SLOT_N; i++)
			p[i] = 0;
	}
	n = (nbytes + 7UL) / 8UL;
	for (i = 0; i < n; i++) {
		unsigned long v = 0;

		for (k = 0; k < 8UL; k++) {
			unsigned long idx = i * 8UL + k;

			if (idx < nbytes)
				v |= (unsigned long)b[idx] << (8UL * k);
		}
		if (slot0 + i < ZJ_SLOT_N)
			p[slot0 + i] = v;
	}
	zj_flush_range(base + ZJ_SLOT_OFF,
		       base + ZJ_SLOT_OFF + 8UL + ZJ_SLOT_N * 8UL);
}

/* ---------------- v139: kgsl 组件桩 ----------------
 * mainline msm_drm 把 GPU 当必需 component（msm_gpu_match 含 "qcom,kgsl-3d0"）。
 * 原厂 GPU 节点 compatible 正是 qcom,kgsl-3d0，但 6.12 没有任何驱动会 bind 它，
 * 于是 DPU 的 component master 永远等不到全部组件，dpu_kms_hw_init 不执行。
 * v137 试过用 platform_driver 绑定，实测 probe 没跑（kgsl=0）；
 * v139 改为直接从 zj_overlay.c 对 kgsl 平台设备调 component_add()，不走驱动绑定。
 */
#include <linux/component.h>
#include <linux/platform_device.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/mod_devicetable.h>

static int zj_kgsl_comp_bind(struct device *dev, struct device *master,
			     void *data)
{
	pr_info("zj-dpu kgsl-stub bind %s (master=%s)\n",
		dev_name(dev), master ? dev_name(master) : "?");
	return 0;
}

static void zj_kgsl_comp_unbind(struct device *dev, struct device *master,
				void *data)
{
	pr_info("zj-dpu kgsl-stub unbind %s\n", dev_name(dev));
}

const struct component_ops zj_kgsl_comp_ops = {
	.bind = zj_kgsl_comp_bind,
	.unbind = zj_kgsl_comp_unbind,
};

int zj_kgsl_stub_ok;

int zj_kgsl_comp_add(struct device *dev)
{
	extern void zj_kgsl_diag(unsigned int i, unsigned long v);
	int ret;

	if (!dev) {
		zj_kgsl_diag(17, 0xDEAD0017UL);
		return -ENODEV;
	}
	ret = component_add(dev, &zj_kgsl_comp_ops);
	zj_kgsl_stub_ok = (ret == 0) ? 1 : -ret;
	/* v254：slot17 = 返回码（0 = component 注册成功） */
	zj_kgsl_diag(17, (unsigned long)(long)ret);
	pr_info("zj-dpu kgsl component_add=%d (%s)\n", ret, dev_name(dev));
	return ret;
}

/* v433: observe the BSP RIMPS L3 request only on explicit debugfs reads.
 * Do not claim the overlapping CPU domains or write a performance vote.
 */
#include <linux/debugfs.h>
#include <linux/of_address.h>
#include <linux/irqdomain.h>

static int zj_l3_show(struct seq_file *s, void *unused)
{
	struct device_node *np;
	struct resource lut, perf;
	void __iomem *table, *request;
	u32 before, after, row, prev = 0;
	unsigned int i;
	int a, b;

	np = of_find_compatible_node(NULL, NULL, "qcom,rimps-memlat-mon-l3");
	if (!np)
		return -ENODEV;
	a = of_property_match_string(np, "reg-names", "ftbl-base");
	b = of_property_match_string(np, "reg-names", "perf-base");
	if (!of_device_is_available(np) || a < 0 || b < 0 ||
	    of_address_to_resource(np, a, &lut) || of_address_to_resource(np, b, &perf) ||
	    lut.start != 0x18590100 || resource_size(&lut) != 0xa0 ||
	    perf.start != 0x18590340 || resource_size(&perf) != 4 ||
	    (of_property_present(np, "qcom,ftbl-row-size") &&
	     (of_property_read_u32(np, "qcom,ftbl-row-size", &row) || row != 4))) {
		of_node_put(np);
		return -EINVAL;
	}
	of_node_put(np);
	table = ioremap(lut.start, resource_size(&lut));
	if (!table)
		return -ENOMEM;
	request = ioremap(perf.start, resource_size(&perf));
	if (!request) {
		iounmap(table);
		return -ENOMEM;
	}
	before = readl(request);
	for (i = 0; i < 40; i++) {
		u32 raw = readl(table + i * 4);
		u32 khz = (raw >> 30) ? (raw & 0xff) * 19200 : 300000;

		seq_printf(s, "row=%u raw=%08x bsp_khz=%u\n", i, raw, khz);
		if (i && khz == prev)
			break;
		prev = khz;
	}
	after = readl(request);
	iounmap(request);
	iounmap(table);
	seq_printf(s, "v438 rows=%u desired_raw=%08x/%08x index=%u/%u\n",
		   i, before, after, before & 63, after & 63);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(zj_l3);

/* Only explicit reads. No activation, clock, mailbox or bandwidth writes. */
static bool zj_mem_resource(struct device_node *np, const char *name,
			    phys_addr_t start, size_t len)
{
	struct resource r;
	int i = of_property_match_string(np, "reg-names", name);

	return i >= 0 && !of_address_to_resource(np, i, &r) &&
		r.start == start && resource_size(&r) == len;
}

static int zj_llcc_show(struct seq_file *s, void *unused)
{
	struct device_node *np = of_find_compatible_node(NULL, NULL, "qcom,yupik-llcc");
	void __iomem *reg;
	u32 common, banks;
	bool ok = np && of_device_is_available(np) &&
		of_device_is_compatible(np, "qcom,llcc-v2") &&
		zj_mem_resource(np, "llcc_base", 0x9200000, 0xd0000) &&
		zj_mem_resource(np, "llcc_broadcast_base", 0x9600000, 0x50000);

	of_node_put(np);
	if (!ok)
		return -ENODEV;
	reg = ioremap(0x923000c, 4);
	if (!reg)
		return -ENOMEM;
	common = readl(reg);
	iounmap(reg);
	banks = common >> 28;
	seq_printf(s, "v438 common=%08x banks=%u\n", common, banks);
	if (banks != 2)
		return 0;
	/* Same broadcast status words polled by the vendor activation path. */
	reg = ioremap(0x9601004, 0xc004);
	if (!reg)
		return -ENOMEM;
	seq_printf(s, "scid1_status=%08x scid13_status=%08x\n",
		   readl(reg), readl(reg + 0xc000));
	iounmap(reg);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(zj_llcc);

static int zj_ddr_show(struct seq_file *s, void *unused)
{
	struct device_node *np = of_find_compatible_node(NULL, NULL, "qcom,ddr-stats");
	struct resource r;
	void __iomem *reg;
	u32 off, key, count, i;
	bool ok = np && of_device_is_available(np) &&
		zj_mem_resource(np, "phys_addr_base", 0xc300000, 0x1000) &&
		zj_mem_resource(np, "offset_addr", 0xc3f001c, 4);

	of_node_put(np);
	if (!ok)
		return -ENODEV;
	np = of_find_compatible_node(NULL, NULL, "qcom,rpmh-sleep-stats");
	ok = np && of_device_is_available(np) && !of_address_to_resource(np, 0, &r) &&
		r.start == 0xc3f0000 && resource_size(&r) == 0x400;
	of_node_put(np);
	if (!ok)
		return -ENODEV;
	reg = ioremap(r.start, resource_size(&r));
	if (!reg)
		return -ENOMEM;
	off = readl(reg + 0x1c);
	seq_printf(s, "v438 ddr_offset=%08x\n", off);
	/* Never follow a firmware pointer beyond the verified stats SRAM. */
	if (off < 0xf0020 || off > 0xf03f8 || !IS_ALIGNED(off, 8)) {
		seq_puts(s, "table skipped: outside verified window or unaligned\n");
		goto out;
	}
	off -= 0xf0000;
	key = readl(reg + off);
	count = readl(reg + off + 4);
	if (key != 0xa1157a75 || !count || count > 20 || off + 8 + count * 16 > 0x400) {
		seq_puts(s, "table skipped: invalid header or length\n");
		goto out;
	}
	for (i = 0; i < count; i++) {
		void __iomem *entry = reg + off + 8 + i * 16;

		seq_printf(s, "name=%08x count=%u ticks=%llu\n", readl(entry),
			   readl(entry + 4), (unsigned long long)readq(entry + 8));
	}
out:
	iounmap(reg);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(zj_ddr);

/* Only inspect the live OF graph and existing domain; never map an IRQ,
 * request a resource, or transact with the arbiter or NVMEM provider.
 */
static int zj_spmi_show(struct seq_file *s, void *unused)
{
	static const char * const names[] = {
		"core", "chnls", "obsrvr", "intr", "cnfg"
	};
	struct device_node *arb, *reason, *cell = NULL, *sdam = NULL;
	struct of_phandle_args irq;
	struct resource res;
	u32 reg[2], bits[2], base, ee, channel;
	int i, idx, ret;

	seq_puts(s, "v438 SPMI DT audit (metadata only)\n");
	arb = of_find_node_by_path("/soc/qcom,spmi@c440000");
	if (!arb || !of_device_is_compatible(arb, "qcom,spmi-pmic-arb")) {
		seq_puts(s, "arbiter missing or incompatible\n");
		goto put_arb;
	}
	seq_printf(s, "arb=%pOF available=%d\n", arb, of_device_is_available(arb));
	if (!of_property_read_u32(arb, "qcom,ee", &ee) &&
	    !of_property_read_u32(arb, "qcom,channel", &channel))
		seq_printf(s, "ee=%u channel=%u\n", ee, channel);
	else
		seq_puts(s, "missing ee/channel\n");
	for (i = 0; i < ARRAY_SIZE(names); i++) {
		idx = of_property_match_string(arb, "reg-names", names[i]);
		ret = idx < 0 ? idx : of_address_to_resource(arb, idx, &res);
		if (ret)
			seq_printf(s, "%s error=%d\n", names[i], ret);
		else
			seq_printf(s, "%s=%pR\n", names[i], &res);
	}
	idx = of_property_match_string(arb, "interrupt-names", "periph_irq");
	ret = idx < 0 ? idx : of_parse_phandle_with_args(arb, "interrupts-extended",
							"#interrupt-cells", idx, &irq);
	if (!ret) {
		seq_printf(s, "parent=%pOF yupik_pdc=%d domain=%d args=%d",
			   irq.np, !!of_device_is_compatible(irq.np, "qcom,yupik-pdc"),
			   !!irq_find_host(irq.np), irq.args_count);
		for (i = 0; i < irq.args_count; i++)
			seq_printf(s, " %u", irq.args[i]);
		seq_putc(s, '\n');
		of_node_put(irq.np);
	} else {
		seq_printf(s, "periph_irq parse error=%d\n", ret);
	}
put_arb:
	of_node_put(arb);
	reason = of_find_node_by_path("/soc/reboot_reason");
	if (reason && of_device_is_compatible(reason, "qcom,reboot-reason")) {
		idx = of_property_match_string(reason, "nvmem-cell-names", "restart_reason");
		if (idx >= 0)
			cell = of_parse_phandle(reason, "nvmem-cells", idx);
	}
	if (cell)
		sdam = of_get_parent(cell);
	if (sdam && of_device_is_compatible(sdam, "qcom,spmi-sdam") &&
	    !of_property_read_u32(sdam, "reg", &base) &&
	    of_property_count_u32_elems(cell, "reg") == 2 &&
	    of_property_count_u32_elems(cell, "bits") == 2 &&
	    !of_property_read_u32_array(cell, "reg", reg, 2) &&
	    !of_property_read_u32_array(cell, "bits", bits, 2))
		seq_printf(s, "cell=%pOF base=%#x offset=%#x bytes=%u bits=%u:%u\n",
			   cell, base, reg[0], reg[1], bits[0], bits[1]);
	else
		seq_puts(s, "restart_reason missing or malformed\n");
	of_node_put(sdam);
	of_node_put(cell);
	of_node_put(reason);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(zj_spmi);

#include <linux/iopoll.h>

/* Caller holds the exclusive core reservation through command completion.
 * Only EE0/APID100, EXT_READL of one byte at PON_HLOS RT_STS.
 */
static void zj_pon_sample(struct seq_file *s, struct device_node *np)
{
	static bool timed_out;
	struct device_node *pon;
	struct resource obs;
	void __iomem *ch;
	u32 base, status, data;
	int idx, ret;

	if (timed_out) {
		seq_puts(s, "pon blocked after timeout\n");
		return;
	}
	pon = of_find_node_by_path("/soc/qcom,spmi@c440000/qcom,pmk8350@0/pon_hlos@1300");
	if (!pon) {
		seq_puts(s, "pon node missing\n");
		return;
	}
	ret = of_device_is_available(pon) &&
	      of_device_is_compatible(pon, "qcom,qpnp-power-on") &&
	      of_property_match_string(pon, "reg-names", "pon_hlos") == 0 &&
	      !of_property_read_u32(pon, "reg", &base) && base == 0x1300;
	of_node_put(pon);
	idx = of_property_match_string(np, "reg-names", "obsrvr");
	if (!ret || idx < 0 || of_address_to_resource(np, idx, &obs) ||
	    obs.start != 0xe600000 || obs.end != 0xe6fffff) {
		seq_puts(s, "pon descriptor mismatch\n");
		return;
	}
	if (!request_mem_region(obs.start, resource_size(&obs), "zijin-pon-obs")) {
		seq_puts(s, "observer busy\n");
		return;
	}
	ch = ioremap(obs.start + 100 * 0x80, 0x20);
	if (!ch) {
		seq_puts(s, "observer map failed\n");
		goto release;
	}
	/* v5 fmt_cmd_v2: opcode 1, offset 0x10, count minus one = 0. */
	writel(BIT(27) | (0x10 << 4), ch);
	ret = readl_poll_timeout_atomic(ch + 8, status, status & BIT(0), 1, 1000);
	if (ret || (status & GENMASK(3, 1))) {
		timed_out = ret == -ETIMEDOUT;
		seq_printf(s, "pon error status=%08x timeout=%u\n", status, timed_out);
	} else {
		data = readl(ch + 0x18) & 0xff;
		seq_printf(s, "v438 pon status=%08x rt_sts=%02x kpdpwr=%u\n",
			   status, data, !!(data & BIT(7)));
	}
	iounmap(ch);
release:
	release_mem_region(obs.start, resource_size(&obs));
}

enum zj_spmi_request { ZJ_MAP_ONLY, ZJ_PON_STATUS, ZJ_RESTART_CHECK };

/* Only accept the live zijin graph. No phandle number is assumed. */
bool zj_restart_graph_ok(struct device_node *arb);
bool zj_restart_graph_ok(struct device_node *arb)
{
	struct device_node *reason, *pmic, *sdam, *cell, *ref;
	const char *model;
	u32 sid[2], base, reg[2], bits[2];
	bool ok;

	if (of_property_read_string(of_root, "model", &model) ||
	    strcmp(model, "zijin based Qualcomm Technologies, Inc. SM7325") ||
	    of_property_count_u32_elems(arb, "qcom,ee") != 1 ||
	    of_property_count_u32_elems(arb, "qcom,channel") != 1)
		return false;
	reason = of_find_node_by_path("/soc/reboot_reason");
	pmic = of_find_node_by_path("/soc/qcom,spmi@c440000/qcom,pmk8350@0");
	sdam = of_find_node_by_path("/soc/qcom,spmi@c440000/qcom,pmk8350@0/sdam@7100");
	cell = of_find_node_by_path("/soc/qcom,spmi@c440000/qcom,pmk8350@0/sdam@7100/restart@48");
	ref = reason ? of_parse_phandle(reason, "nvmem-cells", 0) : NULL;
	ok = reason && pmic && sdam && cell && ref == cell &&
		of_device_is_available(reason) && of_device_is_available(pmic) &&
		of_device_is_available(sdam) && of_device_is_available(cell) &&
		of_device_is_compatible(reason, "qcom,reboot-reason") &&
		of_property_count_strings(reason, "nvmem-cell-names") == 1 &&
		of_property_match_string(reason, "nvmem-cell-names", "restart_reason") == 0 &&
		of_property_count_u32_elems(reason, "nvmem-cells") == 1 &&
		of_device_is_compatible(pmic, "qcom,spmi-pmic") &&
		of_property_count_u32_elems(pmic, "reg") == 2 &&
		!of_property_read_u32_array(pmic, "reg", sid, 2) && !sid[0] && !sid[1] &&
		of_device_is_compatible(sdam, "qcom,spmi-sdam") &&
		of_property_count_u32_elems(sdam, "reg") == 1 &&
		!of_property_read_u32(sdam, "reg", &base) && base == 0x7100 &&
		of_property_count_u32_elems(cell, "reg") == 2 &&
		!of_property_read_u32_array(cell, "reg", reg, 2) &&
		reg[0] == 0x48 && reg[1] == 1 &&
		of_property_count_u32_elems(cell, "bits") == 2 &&
		!of_property_read_u32_array(cell, "bits", bits, 2) &&
		bits[0] == 1 && bits[1] == 7;
	of_node_put(ref);
	of_node_put(cell);
	of_node_put(sdam);
	of_node_put(pmic);
	of_node_put(reason);
	return ok;
}

/* Caller owns the entire observer and core. No write channel, IRQ or MFD.
 * Two fixed single-byte EXT_READL commands at most, even after errors/seek.
 */
static int zj_restart_observe(void __iomem *ch, u8 *units, u8 *raw)
{
	u32 status;
	int ret;

	writel(BIT(27) | (0x44 << 4), ch);
	ret = readl_poll_timeout_atomic(ch + 8, status, status & BIT(0), 1, 1000);
	if (ret || (status & GENMASK(3, 1)))
		return ret ?: -EIO;
	*units = readl(ch + 0x18) & 0xff;
	/* SDAM starts at 0x40; 6 x 32 bytes is the rest of the page. */
	if (!*units || *units > 6)
		return -ERANGE;

	writel(BIT(27) | (0x48 << 4), ch);
	ret = readl_poll_timeout_atomic(ch + 8, status, status & BIT(0), 1, 1000);
	if (ret || (status & GENMASK(3, 1)))
		return ret ?: -EIO;
	*raw = readl(ch + 0x18) & 0xff;
	return 0;
}

static void zj_restart_sample(struct seq_file *s, struct device_node *arb)
{
	static bool tried;
	static u8 units, raw;
	static int result;
	struct resource obs;
	void __iomem *ch;
	int idx;

	idx = of_property_match_string(arb, "reg-names", "obsrvr");
	if (idx < 0 || of_address_to_resource(arb, idx, &obs) ||
	    obs.start != 0xe600000 || obs.end != 0xe6fffff) {
		seq_puts(s, "restart descriptor mismatch\n");
		return;
	}
	if (!tried) {
		if (!request_mem_region(obs.start, resource_size(&obs), "zijin-restart-obs")) {
			seq_puts(s, "observer busy\n");
			return;
		}
		ch = ioremap(obs.start + 105 * 0x80, 0x20);
		if (ch) {
			tried = true;
			result = zj_restart_observe(ch, &units, &raw);
			iounmap(ch);
		}
		release_mem_region(obs.start, resource_size(&obs));
		if (!tried) {
			seq_puts(s, "observer map failed\n");
			return;
		}
	}
	seq_printf(s, "restart first_sample rc=%d size_units=%u", result, units);
	if (!result)
		seq_printf(s, " logical=%#x bit0=%u", raw >> 1, raw & 1);
	seq_putc(s, '\n');
}

/* The original map file never issues a transaction. */
static int zj_spmi_audit(struct seq_file *s, enum zj_spmi_request request)
{
	bool pon_ok = false, sdam_ok = false;
	struct device_node *np;
	struct resource core, cfg;
	void __iomem *c, *o;
	u32 ee, channel, ver, n, i, val, id, owner, pon = 0, sdam = 0;
	int ci, oi, ret = -ENODEV;

	if (!of_machine_is_compatible("qcom,yupik-idp") ||
	    IS_ENABLED(CONFIG_SPMI_MSM_PMIC_ARB) || IS_ENABLED(CONFIG_MFD_SPMI_PMIC))
		return -ENODEV;
	np = of_find_node_by_path("/soc/qcom,spmi@c440000");
	if (!np)
		return -ENODEV;
	ci = of_property_match_string(np, "reg-names", "core");
	oi = of_property_match_string(np, "reg-names", "cnfg");
	if (!of_device_is_available(np) ||
	    !of_device_is_compatible(np, "qcom,spmi-pmic-arb") ||
	    of_property_read_u32(np, "qcom,ee", &ee) || ee ||
	    of_property_read_u32(np, "qcom,channel", &channel) || channel ||
	    ci < 0 || oi < 0 || of_address_to_resource(np, ci, &core) ||
	    of_address_to_resource(np, oi, &cfg) ||
	    core.start != 0xc440000 || core.end != 0xc4410ff ||
	    cfg.start != 0xc40a000 || cfg.end != 0xc42ffff)
		goto put;
	if (request == ZJ_RESTART_CHECK &&
	    (!zj_restart_graph_ok(np) || !zj_mem_resource(np, "obsrvr", 0xe600000, 0x100000)))
		goto put;

	ret = -EBUSY;
	if (!request_mem_region(core.start, resource_size(&core), "zijin-spmi-core"))
		goto put;
	c = ioremap(core.start, resource_size(&core));
	if (!c) {
		ret = -ENOMEM;
		goto release_core;
	}
	ver = readl(c);
	seq_printf(s, "v438 arb version=%08x ee=0\n", ver);
	ret = 0;
	if (request == ZJ_RESTART_CHECK && ver != 0x50020000) {
		seq_puts(s, "restart arb version mismatch\n");
		goto unmap_core;
	}
	if (ver < 0x50000000 || ver >= 0x70000000) {
		seq_puts(s, "unsupported layout\n");
		goto unmap_core;
	}
	n = readl(c + 4) & GENMASK(10, 0);
	seq_printf(s, "v5 apid_count=%u\n", n);
	if (request == ZJ_RESTART_CHECK && n != 512) {
		seq_puts(s, "restart apid count mismatch\n");
		goto unmap_core;
	}
	if (!n || n > 512 || 0x900 + 4 * n > resource_size(&core) ||
	    0x700 + 4 * n > resource_size(&cfg)) {
		seq_puts(s, "invalid table bounds\n");
		goto unmap_core;
	}
	if (!request_mem_region(cfg.start, resource_size(&cfg), "zijin-spmi-cfg")) {
		ret = -EBUSY;
		goto unmap_core;
	}
	o = ioremap(cfg.start, 0x700 + 4 * n);
	if (!o) {
		ret = -ENOMEM;
		goto release_cfg;
	}
	for (i = 0; i < n; i++) {
		val = readl(c + 0x900 + 4 * i);
		id = (val >> 8) & 0xfff;
		if (id != 0x013 && id != 0x071)
			continue;
		owner = readl(o + 0x700 + 4 * i) & 7;
		if (id == 0x013 && i == 100 && !owner && (val & BIT(24)))
			pon_ok = true;
		if (id == 0x071 && i == 105 && !owner && (val & BIT(24)))
			sdam_ok = true;
		seq_printf(s, "ppid=%03x apid=%u write_ee=%u irq_owner_bit=%u\n",
			   id, i, owner, !!(val & BIT(24)));
		pon += id == 0x013;
		sdam += id == 0x071;
	}
	seq_printf(s, "pon_matches=%u sdam_matches=%u\n", pon, sdam);
	if (request == ZJ_RESTART_CHECK) {
		if (sdam == 1 && sdam_ok)
			zj_restart_sample(s, np);
		else
			seq_puts(s, "restart mapping mismatch\n");
	} else if (request == ZJ_PON_STATUS) {
		if (ver == 0x50020000 && n == 512 && pon == 1 && pon_ok)
			zj_pon_sample(s, np);
		else
			seq_puts(s, "pon mapping mismatch\n");
	}
	iounmap(o);
release_cfg:
	release_mem_region(cfg.start, resource_size(&cfg));
unmap_core:
	iounmap(c);
release_core:
	release_mem_region(core.start, resource_size(&core));
put:
	of_node_put(np);
	return ret;
}
static int zj_spmi_map_show(struct seq_file *s, void *unused)
{
	return zj_spmi_audit(s, ZJ_MAP_ONLY);
}
DEFINE_SHOW_ATTRIBUTE(zj_spmi_map);

static int zj_pon_show(struct seq_file *s, void *unused)
{
	return zj_spmi_audit(s, ZJ_PON_STATUS);
}
DEFINE_SHOW_ATTRIBUTE(zj_pon);

static int zj_restart_show(struct seq_file *s, void *unused)
{
	return zj_spmi_audit(s, ZJ_RESTART_CHECK);
}
DEFINE_SHOW_ATTRIBUTE(zj_restart);

/* Count ADB lifecycle and request outcomes only. Never inspect payloads. */
static struct {
	u64 count, errors;
	u32 first, last;
	s32 last_status, last_error;
} zj_ffs[ZJF_COUNT];

/* Keep the last event of each active second, including the last one before
 * a gap. No timer, wakeup, register reads or ADB payload inspection.
 */
struct zj_flow_row {
	u32 start, last, irq, setup, reset, step;
	s32 status;
	u32 queued[2], done[2], failed[2];
};

static struct {
	u32 next, used;
	struct zj_flow_row row[128];
} zj_flow;

static void zj_flow_locked(enum zj_ffs_step step, int status)
{
	u32 now = zj_ffs[step].last;
	u32 n = ARRAY_SIZE(zj_flow.row);
	struct zj_flow_row *r = &zj_flow.row[(zj_flow.next + n - 1) % n];
	int i;

	if (!zj_flow.used || now - r->start >= HZ ||
	    step <= ZJF_RESUME || r->step <= ZJF_RESUME ||
	    !!status != !!r->status) {
		r = &zj_flow.row[zj_flow.next];
		zj_flow.next = (zj_flow.next + 1) % n;
		zj_flow.used = min(zj_flow.used + 1, n);
		r->start = now;
	}
	r->last = now;
	r->step = step;
	r->status = status;
	r->irq = zjb.count[ZJB_IRQ];
	r->setup = zjb.count[ZJB_SETUP];
	r->reset = zjb.count[ZJB_RESET];
	for (i = 0; i < 2; i++) {
		r->queued[i] = zj_ffs[ZJF_QUEUE_IN + i].count - zj_ffs[ZJF_QUEUE_IN + i].errors;
		r->done[i] = zj_ffs[ZJF_DONE_IN + i].count;
		r->failed[i] = zj_ffs[ZJF_DONE_IN + i].errors;
	}
}

static int zj_flow_show(struct seq_file *s, void *unused)
{
	typeof(zj_flow) *snap;
	unsigned long flags;
	u32 i, n = ARRAY_SIZE(zj_flow.row);

	snap = kmalloc(sizeof(*snap), GFP_KERNEL);
	if (!snap)
		return -ENOMEM;
	raw_spin_lock_irqsave(&zju_lock, flags);
	*snap = zj_flow;
	raw_spin_unlock_irqrestore(&zju_lock, flags);
	seq_printf(s, "v=1 hz=%d origin=%u rows=%u order=in,out\n",
		   HZ, (u32)INITIAL_JIFFIES, snap->used);
	for (i = 0; i < snap->used; i++) {
		struct zj_flow_row *r = &snap->row[(snap->next + n - snap->used + i) % n];

		seq_printf(s, "%u %u step=%u rc=%d irq=%u setup=%u reset=%u q=%u,%u done=%u,%u err=%u,%u\n",
			   r->start, r->last, r->step, r->status, r->irq, r->setup, r->reset,
			   r->queued[0], r->queued[1], r->done[0], r->done[1],
			   r->failed[0], r->failed[1]);
	}
	kfree(snap);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(zj_flow);

/* Preserve pre-recovery counters even after the ordinary flow ring wraps.
 * FFS OUT reads are normally preposted; only queued IN data can arm a gap.
 * No polling timer or unsolicited USB reset. A gap is not proof of a fault.
 */
struct zj_gap {
	u32 start, end, pending, irq, setup, reset, irq_delta, setup_delta, reset_delta;
	int step, status;
};
static struct zj_gap zj_gaps[16];
static u32 zj_gap_head, zj_gap_used;

static void zj_gap_locked(enum zj_ffs_step step, int status, u32 now)
{
	const struct zj_flow_row *prev;
	struct zj_gap *g;
	u32 pending;

	if (!zj_flow.used)
		return;
	prev = &zj_flow.row[(zj_flow.next + ARRAY_SIZE(zj_flow.row) - 1) %
			    ARRAY_SIZE(zj_flow.row)];
	pending = prev->queued[0] - prev->done[0];
	/* A completion can precede the corresponding queue accounting. */
	if (!pending || pending > INT_MAX || now - prev->last < 2 * HZ)
		return;
	g = &zj_gaps[zj_gap_head];
	*g = (struct zj_gap) {
		.start = prev->last, .end = now, .pending = pending,
		.irq = prev->irq, .setup = prev->setup, .reset = prev->reset,
		.irq_delta = zjb.count[ZJB_IRQ] - prev->irq,
		.setup_delta = zjb.count[ZJB_SETUP] - prev->setup,
		.reset_delta = zjb.count[ZJB_RESET] - prev->reset,
		.step = step, .status = status,
	};
	zj_gap_head = (zj_gap_head + 1) % ARRAY_SIZE(zj_gaps);
	zj_gap_used = min_t(u32, zj_gap_used + 1, ARRAY_SIZE(zj_gaps));
}

static int zj_gaps_show(struct seq_file *s, void *unused)
{
	struct zj_gap snapshot[ARRAY_SIZE(zj_gaps)];
	unsigned long flags;
	u32 i, head, used;

	raw_spin_lock_irqsave(&zju_lock, flags);
	memcpy(snapshot, zj_gaps, sizeof(snapshot));
	head = zj_gap_head;
	used = zj_gap_used;
	raw_spin_unlock_irqrestore(&zju_lock, flags);
	seq_printf(s, "v=1 hz=%d origin=%u rows=%u\n", HZ, (u32)INITIAL_JIFFIES, used);
	for (i = 0; i < used; i++) {
		struct zj_gap *g = &snapshot[(head + ARRAY_SIZE(snapshot) - used + i) %
					     ARRAY_SIZE(snapshot)];

		seq_printf(s, "start=%u end=%u ticks=%u pending_in=%u irq=%u setup=%u reset=%u deltas=%u,%u,%u next=%d rc=%d\n",
			   g->start, g->end, g->end - g->start, g->pending,
			   g->irq, g->setup, g->reset, g->irq_delta, g->setup_delta,
			   g->reset_delta, g->step, g->status);
	}
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(zj_gaps);

#include <linux/soc/qcom/zijin-wlan.h>
#include <linux/of_platform.h>
#include <linux/unaligned.h>
#include <soc/qcom/cmd-db.h>

/* Resolve the stock PIL proxy level against the actual ARC table. A matching
 * corner is not evidence of an active vote: the fixed shim does not vote ARC.
 */
static int zj_proxy_corner(struct device_node *pil, const char *supply,
			   const char *levels, const char *resource)
{
	struct device_node *rail, *parent;
	const char *name;
	const u8 *table;
	size_t len, i;
	u32 req[2], level, prev = 0;
	int rc = -EINVAL;

	if (!pil || of_property_count_u32_elems(pil, levels) != 2 ||
	    of_property_read_u32_array(pil, levels, req, 2) || !req[0])
		return -EINVAL;
	rail = of_parse_phandle(pil, supply, 0);
	if (!rail)
		return -ENODEV;
	parent = of_get_parent(rail);
	if (!parent || !of_device_is_available(rail) || !of_device_is_available(parent) ||
	    !of_device_is_compatible(parent, "qcom,rpmh-arc-regulator") ||
	    of_property_read_string(parent, "qcom,resource-name", &name) ||
	    strcmp(name, resource) || cmd_db_ready() ||
	    cmd_db_read_slave_id(name) != CMD_DB_HW_ARC || !cmd_db_read_addr(name))
		goto out;
	table = cmd_db_read_aux_data(name, &len);
	if (IS_ERR_OR_NULL(table) || !len || len > 32 || len % 2 ||
	    get_unaligned_le16(table))
		goto out;
	rc = -ERANGE;
	for (i = 1; i < len / 2; i++) {
		level = get_unaligned_le16(table + 2 * i);
		if (!level)
			break;
		if (level <= prev) {
			rc = -EINVAL;
			break;
		}
		if (level == req[0])
			rc = i;
		prev = level;
	}
out:
	of_node_put(parent);
	of_node_put(rail);
	return rc;
}

static int zj_supplier_bound(const char *path)
{
	struct device_node *np = of_find_node_by_path(path);
	struct platform_device *pdev;
	int bound;

	if (!np)
		return -ENODEV;
	pdev = of_find_device_by_node(np);
	of_node_put(np);
	if (!pdev)
		return -ENXIO;
	device_lock(&pdev->dev);
	bound = device_is_bound(&pdev->dev);
	device_unlock(&pdev->dev);
	put_device(&pdev->dev);
	return bound;
}

static int zj_wlan_show(struct seq_file *s, void *unused)
{
	struct zj_wlan_resources res = {};
	struct device_node *np = of_find_node_by_path("/soc/qcom,wcn6750");
	struct device_node *pil = of_find_node_by_path("/soc/qcom,wpss@8a00000");
	int ret = zj_wlan_resolve(np, &res);

	of_node_put(np);
	seq_printf(s, "v=2 layout_rc=%d wpss_ref=%u msa_kib=%llu pas_built=%u\n",
		   ret, !!res.wpss, ret ? 0ULL : (u64)resource_size(&res.msa) >> 10,
		   IS_ENABLED(CONFIG_QCOM_Q6V5_PAS));
	seq_printf(s, "cx_corner=%d mx_corner=%d genpd_dt=%u\n",
		   zj_proxy_corner(pil, "vdd_cx-supply", "qcom,vdd_cx-uV-uA", "cx.lvl"),
		   zj_proxy_corner(pil, "vdd_mx-supply", "qcom,vdd_mx-uV-uA", "mx.lvl"),
		   pil && of_property_present(pil, "power-domains"));
	seq_printf(s, "signals_rc=%d smp2p_bound=%d qmp_bound=%d rsc_bound=%d\n",
		   zj_wpss_signals(pil), zj_supplier_bound("/soc/qcom,smp2p-wpss"),
		   zj_supplier_bound("/soc/qcom,qmp-aop@c300000"),
		   zj_supplier_bound("/soc/rsc@18200000"));
	of_node_put(pil);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(zj_wlan);

void zj_ffs_event(enum zj_ffs_step step, int status)
{
	static const char * const names[ZJF_COUNT] = {
		"enable", "disable", "suspend", "resume",
		"queue_in", "queue_out", "done_in", "done_out",
	};
	unsigned long flags;
	typeof(zj_ffs[0]) *e = &zj_ffs[step];

	raw_spin_lock_irqsave(&zju_lock, flags);
	e->last = (u32)jiffies;
	if (!status && step == ZJF_DONE_IN) {
		zj_usb_log.in_ok = e->last;
		zj_usb_log.valid |= BIT(0);
	} else if (!status && step == ZJF_DONE_OUT) {
		zj_usb_log.out_ok = e->last;
		zj_usb_log.valid |= BIT(1);
	}
	if (step <= ZJF_RESUME || !e->count || status)
		zj_usb_record_locked(names[step], status);
	if (!e->count++)
		e->first = e->last;
	e->last_status = status;
	if (status) {
		e->errors++;
		e->last_error = status;
	}
	zj_gap_locked(step, status, e->last);
	zj_flow_locked(step, status);
	raw_spin_unlock_irqrestore(&zju_lock, flags);
}

static void zj_usb_store_show(struct seq_file *s, const char *label,
			      const struct zj_udc_attempt *a)
{
	if (!(a->seen & BIT(ZJU_STORE)))
		return;

	seq_printf(s, "udc_%s seq=%u tick=%u seen=%#x store_rc=%d register_rc=",
		   label, a->seq, a->tick, a->seen, a->result[ZJU_STORE]);
	/* A second bind can fail before usb_gadget_register_driver(). */
	if (a->seen & BIT(ZJU_REGISTER))
		seq_printf(s, "%d\n", a->result[ZJU_REGISTER]);
	else
		seq_puts(s, "skipped\n");
}

static int zj_usb_show(struct seq_file *s, void *unused)
{
	static const char * const names[] = {
		"enable", "disable", "suspend", "resume",
		"queue_in", "queue_out", "done_in", "done_out",
	};
	typeof(zj_ffs) f;
	typeof(zjb) b;
	typeof(zju) u;
	typeof(zjl) l;
	unsigned long flags;
	unsigned int i;
	u32 now;

	BUILD_BUG_ON(ARRAY_SIZE(names) != ZJF_COUNT);
	raw_spin_lock_irqsave(&zju_lock, flags);
	now = (u32)jiffies;
	memcpy(f, zj_ffs, sizeof(f));
	b = zjb;
	u = zju;
	l = zjl;
	raw_spin_unlock_irqrestore(&zju_lock, flags);

	seq_printf(s, "v=1 hz=%d tick=%u udc=%u ok=%u fail=%u removes=%u pulls=%u\n",
		   HZ, now, u.requests, u.successes, u.failures, u.removes, l.pulls);
	seq_printf(s, "irq=%u suspended_irq=%u empty=%u batch=%u disconnect=%u reset=%u done=%u setup=%u reject=%u stall=%u\n",
		   b.count[ZJB_IRQ], b.count[ZJB_SUSPENDED], b.count[ZJB_EMPTY],
		   b.count[ZJB_BATCH], b.count[ZJB_DISCONNECT], b.count[ZJB_RESET],
		   b.count[ZJB_DONE], b.count[ZJB_SETUP], b.count[ZJB_REJECT],
		   b.count[ZJB_STALL]);
	seq_printf(s, "address=%u address_rc=%d config=%u value=%u config_rc=%d\n",
		   b.count[ZJB_ADDRESS], b.address_ret, b.count[ZJB_CONFIG],
		   b.last_config, b.config_ret);
	zj_usb_store_show(s, "first_ok", &b.first_ok);
	zj_usb_store_show(s, "first_error", &u.first_error);
	zj_usb_store_show(s, "last", &u.last);
	for (i = 0; i < ZJL_COUNT; i++)
		if (l.seen & BIT(i))
			seq_printf(s, "link[%u] first=%u value=%d\n",
				   i, l.event[i].tick, l.event[i].value);
	for (i = 0; i < ZJF_COUNT; i++)
		seq_printf(s, "adb_%s count=%llu errors=%llu first=%u last=%u rc=%d last_error=%d\n",
			   names[i], f[i].count, f[i].errors, f[i].first,
			   f[i].last, f[i].last_status, f[i].last_error);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(zj_usb);

/* Live software counters only. The atomic groups can advance independently
 * of the CTL snapshot; compare deltas, not equality across groups.
 */
static int zj_display_show(struct seq_file *s, void *unused)
{
	typeof(zj_ctl) ctl;
	typeof(zj_ctl_error) error;
	u32 skip_empty;
	unsigned long flags;
	unsigned int i;

	raw_spin_lock_irqsave(&zj_ctl_lock, flags);
	ctl = zj_ctl;
	error = zj_ctl_error;
	skip_empty = zj_ctl_skip_empty;
	raw_spin_unlock_irqrestore(&zj_ctl_lock, flags);

	seq_printf(s, "v=1 hz=%d tick=%u ctl_seq=%u consumed=%u empty=%u\n",
		   HZ, (u32)jiffies, ctl.seq, ctl.consumed, ctl.empty);
	seq_printf(s, "ctl_wait ok=%u timeout=%u other=%u poll_clear=%u poll_hit=%u\n",
		   ctl.success, ctl.timeout, ctl.other, ctl.poll_clear, ctl.poll_hit);
	seq_printf(s, "ctl_breakdown wouldblock_empty=%u other_remaining=%u\n",
		   skip_empty, ctl.other - skip_empty);
	seq_printf(s, "ctl_last_error rc=%d tick=%u seq=%u before=%u after=%u poll=%u\n",
		   error.rc, error.tick, error.seq, error.before, error.after, error.poll);
	seq_printf(s, "commit_wait ctl_ok=%u ctl_err=%u tx_ok=%u tx_err=%u\n",
		   atomic_read(&zj_wait_counts[0]), atomic_read(&zj_wait_counts[1]),
		   atomic_read(&zj_wait_counts[2]), atomic_read(&zj_wait_counts[3]));
	for (i = 0; i < ARRAY_SIZE(zj_tx_counts); i += 2)
		seq_printf(s, "tx reset_needed=%u pending=%u ok=%u err=%u\n",
			   i >> 2, (i >> 1) & 1, atomic_read(&zj_tx_counts[i]),
			   atomic_read(&zj_tx_counts[i + 1]));
	seq_printf(s, "reset normal=%u cleared_late=%u stuck=%u\n",
		   atomic_read(&zj_reset_counts[0]), atomic_read(&zj_reset_counts[1]),
		   atomic_read(&zj_reset_counts[2]));
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(zj_display);

static int __init zj_l3_init(void)
{
	debugfs_create_file("zijin_usb", 0400, NULL, NULL, &zj_usb_fops);
	debugfs_create_file("zijin_usb_trace", 0400, NULL, NULL, &zj_usb_trace_fops);
	debugfs_create_file("zijin_usb_flow", 0400, NULL, NULL, &zj_flow_fops);
	debugfs_create_file("zijin_usb_gaps", 0400, NULL, NULL, &zj_gaps_fops);
	debugfs_create_file("zijin_wlan", 0400, NULL, NULL, &zj_wlan_fops);
	debugfs_create_file("zijin_display", 0400, NULL, NULL, &zj_display_fops);
	debugfs_create_file("zijin_frames", 0400, NULL, NULL, &zj_frames_fops);
	debugfs_create_file("zijin_probe_times", 0400, NULL, NULL, &zj_probe_times_fops);
	debugfs_create_file("zijin_tx_faults", 0400, NULL, NULL, &zj_tx_faults_fops);
	debugfs_create_file("zijin_l3_request", 0400, NULL, NULL, &zj_l3_fops);
	debugfs_create_file("zijin_llcc_status", 0400, NULL, NULL, &zj_llcc_fops);
	debugfs_create_file("zijin_ddr_residency", 0400, NULL, NULL, &zj_ddr_fops);
	debugfs_create_file("zijin_spmi_dt", 0400, NULL, NULL, &zj_spmi_fops);
	if (!IS_ENABLED(CONFIG_ZIJIN_RESTART_ONLY)) {
		debugfs_create_file("zijin_spmi_map", 0400, NULL, NULL, &zj_spmi_map_fops);
		debugfs_create_file("zijin_pon_status", 0400, NULL, NULL, &zj_pon_fops);
		debugfs_create_file("zijin_restart_check", 0400, NULL, NULL, &zj_restart_fops);
	}
	return 0;
}
late_initcall(zj_l3_init);
