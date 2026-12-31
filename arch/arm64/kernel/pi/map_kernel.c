// SPDX-License-Identifier: GPL-2.0-only
// Copyright 2023 Google LLC
// Author: Ard Biesheuvel <ardb@google.com>

#include <linux/init.h>
#include <linux/libfdt.h>
#include <linux/linkage.h>
#include <linux/types.h>
#include <linux/sizes.h>
#include <linux/string.h>

#include <asm/memory.h>
#include <asm/pgalloc.h>
#include <asm/pgtable.h>
#include <asm/tlbflush.h>

#include "pi.h"

extern const u8 __eh_frame_start[], __eh_frame_end[];

static u64 zijin_at_s1e1r(u64 va)
{
	u64 par;

	asm volatile("at s1e1r, %1\n\tisb\n\tmrs %0, par_el1"
		     : "=r" (par) : "r" (va));
	return par;
}




extern void idmap_cpu_replace_ttbr1(void *pgdir);
extern void zijin_enter_kernel(u64 pa, u64 fdt, u64 boot_status) __noreturn;

static void __init map_segment(pgd_t *pg_dir, u64 *pgd, u64 va_offset,
			       void *start, void *end, pgprot_t prot,
			       bool may_use_cont, int root_level)
{
	map_range(pgd, ((u64)start + va_offset) & ~PAGE_OFFSET,
		  ((u64)end + va_offset) & ~PAGE_OFFSET, (u64)start,
		  prot, root_level, (pte_t *)pg_dir, may_use_cont, 0);
}

static void __init unmap_segment(pgd_t *pg_dir, u64 va_offset, void *start,
				 void *end, int root_level)
{
	map_segment(pg_dir, NULL, va_offset, start, end, __pgprot(0),
		    false, root_level);
}

static void __init map_kernel(u64 kaslr_offset, u64 va_offset, int root_level)
{
	bool enable_scs = IS_ENABLED(CONFIG_UNWIND_PATCH_PAC_INTO_SCS);
	bool twopass = IS_ENABLED(CONFIG_RELOCATABLE);
	u64 pgdp = (u64)init_pg_dir + PAGE_SIZE;

	*(volatile u64 *)0xa50003c0 = 0x5a5a0040UL;
	asm volatile("dsb sy" ::: "memory");
	pgprot_t text_prot = PAGE_KERNEL_EXEC;
	pgprot_t data_prot = PAGE_KERNEL_EXEC;
	pgprot_t prot;

	/*
	 * External debuggers may need to write directly to the text mapping to
	 * install SW breakpoints. Allow this (only) when explicitly requested
	 * with rodata=off.
	 */
	if (arm64_test_sw_feature_override(ARM64_SW_FEATURE_OVERRIDE_RODATA_OFF))
		text_prot = PAGE_KERNEL_EXEC;

	/*
	 * We only enable the shadow call stack dynamically if we are running
	 * on a system that does not implement PAC or BTI. PAC and SCS provide
	 * roughly the same level of protection, and BTI relies on the PACIASP
	 * instructions serving as landing pads, preventing us from patching
	 * those instructions into something else.
	 */
	if (IS_ENABLED(CONFIG_ARM64_PTR_AUTH_KERNEL) && cpu_has_pac())
		enable_scs = false;

	if (IS_ENABLED(CONFIG_ARM64_BTI_KERNEL) && cpu_has_bti()) {
		enable_scs = false;

		/*
		 * If we have a CPU that supports BTI and a kernel built for
		 * BTI then mark the kernel executable text as guarded pages
		 * now so we don't have to rewrite the page tables later.
		 */
		text_prot = __pgprot_modify(text_prot, PTE_GP, PTE_GP);
	}

	/* Map all code read-write on the first pass if needed */
	twopass |= enable_scs;
	prot = twopass ? data_prot : text_prot;

	/*
	 * [_stext, _text) isn't executed after boot and contains some
	 * non-executable, unpredictable data, so map it non-executable.
	 */
	map_segment(init_pg_dir, &pgdp, va_offset, _text, _stext, data_prot,
		    false, root_level);
	map_segment(init_pg_dir, &pgdp, va_offset, _stext, _etext, prot,
		    !twopass, root_level);
	map_segment(init_pg_dir, &pgdp, va_offset, __start_rodata,
		    __inittext_begin, data_prot, false, root_level);
	map_segment(init_pg_dir, &pgdp, va_offset, __inittext_begin,
		    __inittext_end, prot, false, root_level);
	map_segment(init_pg_dir, &pgdp, va_offset, __initdata_begin,
		    __initdata_end, data_prot, false, root_level);
	map_segment(init_pg_dir, &pgdp, va_offset, _data, _end, data_prot,
		    true, root_level);
	dsb(ishst);
	*(volatile u64 *)0xa50003c8 = 0x5a5a0041UL;
	asm volatile("dsb sy" ::: "memory");

	idmap_cpu_replace_ttbr1(init_pg_dir);
	*(volatile u64 *)0xa50003d0 = 0x5a5a0042UL;
	asm volatile("dsb sy" ::: "memory");

	if (twopass) {
		if (IS_ENABLED(CONFIG_RELOCATABLE))
			relocate_kernel(kaslr_offset);

	*(volatile u64 *)0xa50003d8 = 0x5a5a0043UL;
	asm volatile("dsb sy" ::: "memory");

		if (enable_scs) {
			scs_patch(__eh_frame_start + va_offset,
				  __eh_frame_end - __eh_frame_start);
			asm("ic ialluis");

			dynamic_scs_is_enabled = true;
		}

		/*
		 * Unmap the text region before remapping it, to avoid
		 * potential TLB conflicts when creating the contiguous
		 * descriptors.
		 */
		unmap_segment(init_pg_dir, va_offset, _stext, _etext,
			      root_level);
		dsb(ishst);
		isb();
		__tlbi(vmalle1);
		isb();

		/*
		 * Remap these segments with different permissions
		 * No new page table allocations should be needed
		 */
		map_segment(init_pg_dir, NULL, va_offset, _stext, _etext,
			    text_prot, true, root_level);
		map_segment(init_pg_dir, NULL, va_offset, __inittext_begin,
			    __inittext_end, text_prot, false, root_level);
	}

	/* Copy the root page table to its final location */
	*(volatile u64 *)0xa50003e0 = 0x5a5a0044UL;
	asm volatile("dsb sy" ::: "memory");
	memcpy((void *)swapper_pg_dir + va_offset, init_pg_dir, PAGE_SIZE);
	dsb(ishst);
	idmap_cpu_replace_ttbr1(swapper_pg_dir);
	*(volatile u64 *)0xa50003e8 = 0x5a5a0045UL;
	asm volatile("dsb sy" ::: "memory");
}

static void noinline __section(".idmap.text") set_ttbr0_for_lpa2(u64 ttbr)
{
	u64 sctlr = read_sysreg(sctlr_el1);
	u64 tcr = read_sysreg(tcr_el1) | TCR_DS;
	u64 mmfr0 = read_sysreg(id_aa64mmfr0_el1);
	u64 parange = cpuid_feature_extract_unsigned_field(mmfr0,
							   ID_AA64MMFR0_EL1_PARANGE_SHIFT);

	tcr &= ~TCR_IPS_MASK;
	tcr |= parange << TCR_IPS_SHIFT;

	asm("	msr	sctlr_el1, %0		;"
	    "	isb				;"
	    "   msr     ttbr0_el1, %1		;"
	    "   msr     tcr_el1, %2		;"
	    "	isb				;"
	    "	tlbi    vmalle1			;"
	    "	dsb     nsh			;"
	    "	isb				;"
	    "	msr     sctlr_el1, %3		;"
	    "	isb				;"
	    ::	"r"(sctlr & ~SCTLR_ELx_M), "r"(ttbr), "r"(tcr), "r"(sctlr));
}

static void __init remap_idmap_for_lpa2(void)
{
	/* clear the bits that change meaning once LPA2 is turned on */
	pteval_t mask = PTE_SHARED;

	/*
	 * We have to clear bits [9:8] in all block or page descriptors in the
	 * initial ID map, as otherwise they will be (mis)interpreted as
	 * physical address bits once we flick the LPA2 switch (TCR.DS). Since
	 * we cannot manipulate live descriptors in that way without creating
	 * potential TLB conflicts, let's create another temporary ID map in a
	 * LPA2 compatible fashion, and update the initial ID map while running
	 * from that.
	 */
	create_init_idmap(init_pg_dir, mask);
	dsb(ishst);
	set_ttbr0_for_lpa2((u64)init_pg_dir);

	/*
	 * Recreate the initial ID map with the same granularity as before.
	 * Don't bother with the FDT, we no longer need it after this.
	 */
	memset(init_idmap_pg_dir, 0,
	       (u64)init_idmap_pg_end - (u64)init_idmap_pg_dir);

	create_init_idmap(init_idmap_pg_dir, mask);
	dsb(ishst);

	/* switch back to the updated initial ID map */
	set_ttbr0_for_lpa2((u64)init_idmap_pg_dir);

	/* wipe the temporary ID map from memory */
	memset(init_pg_dir, 0, (u64)init_pg_end - (u64)init_pg_dir);
}

static void __init map_fdt(u64 fdt)
{
	static u8 ptes[INIT_IDMAP_FDT_SIZE] __initdata __aligned(PAGE_SIZE);
	u64 efdt = fdt + MAX_FDT_SIZE;
	u64 ptep = (u64)ptes;

	/*
	 * Map up to MAX_FDT_SIZE bytes, but avoid overlap with
	 * the kernel image.
	 */
	map_range(&ptep, fdt, (u64)_text > fdt ? min((u64)_text, efdt) : efdt,
		  fdt, PAGE_KERNEL, IDMAP_ROOT_LEVEL,
		  (pte_t *)init_idmap_pg_dir, false, 0);
	dsb(ishst);
}

asmlinkage void __init early_map_kernel(u64 boot_status, void *fdt)
{
	/* ZIJIN_DEBUG M5: entry, fdt identity, FDT magic */
	*(volatile u64 *)0xa5000300 = 0x5a5a0012UL;
	*(volatile u64 *)0xa5000340 = (u64)fdt;
	*(volatile u64 *)0xa5000348 = boot_status;
	asm volatile("dsb sy" ::: "memory");

	static char const chosen_str[] __initconst = "/chosen";
	u64 va_base, pa_base = (u64)&_text;
	u64 kaslr_offset = 0; /* ZIJIN M155: 镜像未 2MB 对齐时上游会映射到错误 VA,强制按链接基址映射 */
	u64 at_text, at_sw, ttbr1, tcr, sctlr;
	int root_level = 4 - CONFIG_PGTABLE_LEVELS;
	int va_bits = VA_BITS;
	int chosen;

	map_fdt((u64)fdt);
	*(volatile u64 *)0xa5000310 = 0x5a5a0013UL;
	*(volatile u64 *)0xa5000350 = *(volatile u32 *)fdt;
	asm volatile("dsb sy" ::: "memory");

	/*
	 * ZIJIN_DEBUG M5: keep init_idmap_pg_dir so the a500 debug mapping
	 * and the map_fdt() PTE array survive; upstream clears it with BSS.
	 */
	memset(__bss_start, 0, (u64)init_pg_dir - (u64)__bss_start);
	memset(init_pg_dir, 0, (u64)init_pg_end - (u64)init_pg_dir);
	*(volatile u64 *)0xa5000318 = 0x5a5a0014UL;
	asm volatile("dsb sy" ::: "memory");

	chosen = fdt_path_offset(fdt, chosen_str);
	*(volatile u64 *)0xa5000320 = 0x5a5a0017UL;
	*(volatile u64 *)0xa5000358 = (u64)(s64)chosen;
	asm volatile("dsb sy" ::: "memory");

	init_feature_override(boot_status, fdt, chosen);
	*(volatile u64 *)0xa5000328 = 0x5a5a0018UL;
	asm volatile("dsb sy" ::: "memory");

	if (IS_ENABLED(CONFIG_ARM64_64K_PAGES) && !cpu_has_lva()) {
		va_bits = VA_BITS_MIN;
	} else if (IS_ENABLED(CONFIG_ARM64_LPA2) && !cpu_has_lpa2()) {
		va_bits = VA_BITS_MIN;
		root_level++;
	}

	if (va_bits > VA_BITS_MIN)
		sysreg_clear_set(tcr_el1, TCR_T1SZ_MASK, TCR_T1SZ(va_bits));

	if (IS_ENABLED(CONFIG_RANDOMIZE_BASE)) {
		u64 kaslr_seed = kaslr_early_init(fdt, chosen);

		if (kaslr_seed && kaslr_requires_kpti())
			arm64_use_ng_mappings = true;

		kaslr_offset |= kaslr_seed & ~(MIN_KIMG_ALIGN - 1);
	}

	if (IS_ENABLED(CONFIG_ARM64_LPA2) && va_bits > VA_BITS_MIN)
		remap_idmap_for_lpa2();

	va_base = KIMAGE_VADDR + kaslr_offset;
	*(volatile u64 *)0xa5000330 = 0x5a5a0019UL;
	asm volatile("dsb sy" ::: "memory");
	map_kernel(kaslr_offset, va_base - pa_base, root_level);
	*(volatile u64 *)0xa5000338 = 0x5a5a001aUL;
	asm volatile("dsb sy" ::: "memory");

	/* M10: verify high-VA translation before the branch. */
	at_text = zijin_at_s1e1r(va_base);
	at_sw = zijin_at_s1e1r(0xffffffc081a4af6cULL);
	ttbr1 = read_sysreg(ttbr1_el1);
	tcr = read_sysreg(tcr_el1);
	sctlr = read_sysreg(sctlr_el1);
	*(volatile u64 *)0xa50003f0 = va_base;
	*(volatile u64 *)0xa50003f8 = pa_base;
	*(volatile u64 *)0xa5000400 = kaslr_offset;
	*(volatile u64 *)0xa5000408 = va_base - pa_base;
	*(volatile u64 *)0xa5000410 = at_text;
	*(volatile u64 *)0xa5000418 = at_sw;
	*(volatile u64 *)0xa5000420 = ttbr1;
	*(volatile u64 *)0xa5000428 = tcr;
	*(volatile u64 *)0xa5000430 = sctlr;
	asm volatile("dsb sy" ::: "memory");

	/* M10: return to __primary_switch and let it attempt the high-VA branch. */
}
