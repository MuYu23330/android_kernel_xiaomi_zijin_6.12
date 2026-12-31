/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Low-level CPU initialisation
 * Based on arch/arm/kernel/head.S
 *
 * Copyright (C) 1994-2002 Russell King
 * Copyright (C) 2003-2012 ARM Ltd.
 * Authors:	Catalin Marinas <catalin.marinas@arm.com>
 *		Will Deacon <will.deacon@arm.com>
 */

#include <linux/linkage.h>
#include <linux/init.h>
#include <linux/pgtable.h>

#include <asm/asm_pointer_auth.h>
#include <asm/assembler.h>
#include <asm/boot.h>
#include <asm/bug.h>
#include <asm/ptrace.h>
#include <asm/asm-offsets.h>
#include <asm/cache.h>
#include <asm/cputype.h>
#include <asm/el2_setup.h>
#include <asm/elf.h>
#include <asm/image.h>
#include <asm/kernel-pgtable.h>
#include <asm/kvm_arm.h>
#include <asm/memory.h>
#include <asm/pgtable-hwdef.h>
#include <asm/page.h>
#include <asm/scs.h>
#include <asm/smp.h>
#include <asm/sysreg.h>
#include <asm/thread_info.h>
#include <asm/virt.h>

#include "efi-header.S"

#if (PAGE_OFFSET & 0x1fffff) != 0
#error PAGE_OFFSET must be at least 2MB aligned
#endif

/*
 * Kernel startup entry point.
 * ---------------------------
 *
 * The requirements are:
 *   MMU = off, D-cache = off, I-cache = on or off,
 *   x0 = physical address to the FDT blob.
 *
 * Note that the callee-saved registers are used for storing variables
 * that are useful before the MMU is enabled. The allocations are described
 * in the entry routines.
 */
	__HEAD
	/*
	 * DO NOT MODIFY. Image header expected by Linux boot-loaders.
	 */
	efi_signature_nop			// special NOP to identity as PE/COFF executable
	b	primary_entry			// branch to kernel start, magic
	.quad	0				// Image load offset from start of RAM, little-endian
	le64sym	_kernel_size_le			// Effective size of kernel image, little-endian
	le64sym	_kernel_flags_le		// Informative flags, little-endian
	.quad	0				// reserved
	.quad	0				// reserved
	.quad	0				// reserved
	.ascii	ARM64_IMAGE_MAGIC		// Magic number
	.long	.Lpe_header_offset		// Offset to the PE header.

	__EFI_PE_HEADER

	.section ".idmap.text","a"

	/*
	 * The following callee saved general purpose registers are used on the
	 * primary lowlevel boot path:
	 *
	 *  Register   Scope                      Purpose
	 *  x19        primary_entry() .. start_kernel()        whether we entered with the MMU on
	 *  x20        primary_entry() .. __primary_switch()    CPU boot mode
	 *  x21        primary_entry() .. start_kernel()        FDT pointer passed at boot in x0
	 */
SYM_CODE_START(primary_entry)
	/* ZIJIN_DEBUG: entry marker to physical 0xa9000000 */
	mov	x9, #0x0001
	movk	x9, #0x5a5a, lsl #16
	ldr	x10, =0xa9000000
	str	x9, [x10]
	bl	record_mmu_state
	bl	preserve_boot_args

	/* ZIJIN_DEBUG stage 2 */
	mov	x9, #0x0002
	movk	x9, #0x5a5a, lsl #16
	ldr	x10, =0xa5000008
	str	x9, [x10]

	adrp	x1, early_init_stack
	mov	sp, x1
	mov	x29, xzr
	adrp	x0, init_idmap_pg_dir
	mov	x1, xzr
	bl	__pi_create_init_idmap
	bl	__pi_map_debug_page

	/* ZIJIN_DEBUG stage 3 */
	mov	x9, #0x0003
	movk	x9, #0x5a5a, lsl #16
	ldr	x10, =0xa5000010
	str	x9, [x10]

	/*
	 * If the page tables have been populated with non-cacheable
	 * accesses (MMU disabled), invalidate those tables again to
	 * remove any speculatively loaded cache lines.
	 */
	cbnz	x19, 0f
	dmb     sy
	mov	x1, x0				// end of used region
	adrp    x0, init_idmap_pg_dir
	adr_l	x2, dcache_inval_poc
	blr	x2
	b	1f

	/*
	 * If we entered with the MMU and caches on, clean the ID mapped part
	 * of the primary boot code to the PoC so we can safely execute it with
	 * the MMU off.
	 */
0:	adrp	x0, __idmap_text_start
	adr_l	x1, __idmap_text_end
	adr_l	x2, dcache_clean_poc
	blr	x2

1:	mov	x0, x19
	bl	init_kernel_el			// w0=cpu_boot_mode

	/* ZIJIN_DEBUG stage 4 */
	mov	x9, #0x0004
	movk	x9, #0x5a5a, lsl #16
	ldr	x10, =0xa5000018
	str	x9, [x10]
	mov	x20, x0

	/*
	 * The following calls CPU setup code, see arch/arm64/mm/proc.S for
	 * details.
	 * On return, the CPU will be ready for the MMU to be turned on and
	 * the TCR will have been set.
	 */
	bl	__cpu_setup			// initialise processor

	/* ZIJIN_DEBUG stage 5 */
	mov	x9, #0x0005
	movk	x9, #0x5a5a, lsl #16
	ldr	x10, =0xa5000020
	str	x9, [x10]
	b	__primary_switch
SYM_CODE_END(primary_entry)

	__INIT
SYM_CODE_START_LOCAL(record_mmu_state)
	mrs	x19, CurrentEL
	cmp	x19, #CurrentEL_EL2
	mrs	x19, sctlr_el1
	b.ne	0f
	mrs	x19, sctlr_el2
0:
CPU_LE( tbnz	x19, #SCTLR_ELx_EE_SHIFT, 1f	)
CPU_BE( tbz	x19, #SCTLR_ELx_EE_SHIFT, 1f	)
	tst	x19, #SCTLR_ELx_C		// Z := (C == 0)
	and	x19, x19, #SCTLR_ELx_M		// isolate M bit
	csel	x19, xzr, x19, eq		// clear x19 if Z
	ret

	/*
	 * Set the correct endianness early so all memory accesses issued
	 * before init_kernel_el() occur in the correct byte order. Note that
	 * this means the MMU must be disabled, or the active ID map will end
	 * up getting interpreted with the wrong byte order.
	 */
1:	eor	x19, x19, #SCTLR_ELx_EE
	bic	x19, x19, #SCTLR_ELx_M
	b.ne	2f
	pre_disable_mmu_workaround
	msr	sctlr_el2, x19
	b	3f
2:	pre_disable_mmu_workaround
	msr	sctlr_el1, x19
3:	isb
	mov	x19, xzr
	ret
SYM_CODE_END(record_mmu_state)

/*
 * Preserve the arguments passed by the bootloader in x0 .. x3
 */
SYM_CODE_START_LOCAL(preserve_boot_args)
	mov	x21, x0				// x21=FDT

	adr_l	x0, boot_args			// record the contents of
	stp	x21, x1, [x0]			// x0 .. x3 at kernel entry
	stp	x2, x3, [x0, #16]

	cbnz	x19, 0f				// skip cache invalidation if MMU is on
	dmb	sy				// needed before dc ivac with
						// MMU off

	add	x1, x0, #0x20			// 4 x 8 bytes
	b	dcache_inval_poc		// tail call
0:	str_l   x19, mmu_enabled_at_boot, x0
	ret
SYM_CODE_END(preserve_boot_args)

	/*
	 * Initialize CPU registers with task-specific and cpu-specific context.
	 *
	 * Create a final frame record at task_pt_regs(current)->stackframe, so
	 * that the unwinder can identify the final frame record of any task by
	 * its location in the task stack. We reserve the entire pt_regs space
	 * for consistency with user tasks and kthreads.
	 */
	.macro	init_cpu_task tsk, tmp1, tmp2
	msr	sp_el0, \tsk

	ldr	\tmp1, [\tsk, #TSK_STACK]
	add	sp, \tmp1, #THREAD_SIZE
	sub	sp, sp, #PT_REGS_SIZE

	stp	xzr, xzr, [sp, #S_STACKFRAME]
	add	x29, sp, #S_STACKFRAME

	scs_load_current

	adr_l	\tmp1, __per_cpu_offset
	ldr	w\tmp2, [\tsk, #TSK_TI_CPU]
	ldr	\tmp1, [\tmp1, \tmp2, lsl #3]
	set_this_cpu_offset \tmp1
	.endm

	.macro	ZIJIN_MARK off, val
	/* M153: MMU 切到高地址后不再写物理地址 */
	.endm

	.macro	ZIJIN_FB blk, isodd
	/* M153: 关闭物理地址画屏 */
	.endm

/*
 * The following fragment of code is executed with the MMU enabled.
 *
 *   x0 = __pa(KERNEL_START)
 */
	.section .rodata.text, "ax"
SYM_FUNC_START_LOCAL(__zijin_rodata_probe)
	mov	x9, #0xa9000000
	mov	x10, #0x1800
	lsl	x10, x10, #8
	add	x10, x10, #0x200
	add	x10, x10, #0x30
	movz	x11, #0x4304
	movk	x11, #0x5a5a, lsl #16
	str	x11, [x10]
	dc	civac, x10
	dsb	sy
	ret
SYM_FUNC_END(__zijin_rodata_probe)

	.section .text, "ax"
SYM_FUNC_START_LOCAL(__primary_switched)
	msr	daifset, #0xf
	/* ZIJIN_DEBUG M57: entered __primary_switched (.text) */
	mov	x9, #0x5701
	movk	x9, #0x5a5a, lsl #16
	mov	x10, #0x3e
	lsl	x10, x10, #12
	ldr	x11, =0xa9000000
	add	x10, x11, x10
	str	x9, [x10, #0x48]
	dc	civac, x10
	dsb	ish
	/* ZIJIN_DEBUG stage 10: entered __primary_switched */
	mov	x9, #0x0025
	movk	x9, #0x5a5a, lsl #16
	ldr	x10, =0xa9000000
	str	x9, [x10, #0xd0]
	str	x9, [x10, #0xd0]
	ZIJIN_MARK 0x380, 0x25
	adr_l	x4, init_task
	msr	sp_el0, x4
	ZIJIN_MARK 0x388, 0x2c
	ldr	x5, [x4, #0x38]
	ZIJIN_MARK 0x390, 0x2d
	add	sp, x5, #0x4000
	sub	sp, sp, #0x150
	ZIJIN_MARK 0x398, 0x2e
	stp	xzr, xzr, [sp, #0x130]
	add	x29, sp, #0x130
	ZIJIN_MARK 0x3a0, 0x2f
	scs_load_current
	ZIJIN_MARK 0x3a8, 0x30
	adr_l	x5, __per_cpu_offset
	ldr	w6, [x4, #0x28]
	ldr	x5, [x5, x6, lsl #3]
	msr	tpidr_el1, x5
	ZIJIN_MARK 0x3b0, 0x31
	/* ZIJIN_DEBUG stage 11: init_cpu_task done */
	mov	x9, #0x0026
	movk	x9, #0x5a5a, lsl #16
	ldr	x10, =0xa9000000
	str	x9, [x10, #0x358]

	adr_l	x8, vectors			// load VBAR_EL1 with virtual
	msr	vbar_el1, x8			// vector table address
	isb
	ZIJIN_MARK 768, 0x6100
	ZIJIN_MARK 776, 0x6200
	ZIJIN_FB 0, 0

	stp	x29, x30, [sp, #-16]!
	ZIJIN_MARK 784, 0x6300
	mov	x29, sp

	str_l	x21, __fdt_pointer, x5		// Save FDT pointer
	ZIJIN_MARK 792, 0x6400

	adrp	x4, _text			// Save the offset between
	sub	x4, x4, x0			// the kernel virtual and
	ZIJIN_MARK 800, 0x6500
	ZIJIN_MARK 1024, 0x80
	str_l	x4, kimage_voffset, x5		// physical mappings
	ZIJIN_MARK 1032, 0x81
	ZIJIN_MARK 808, 0x6600

	mov	x0, x20
	bl	set_cpu_boot_mode_flag
	ZIJIN_MARK 1040, 0x82
	ZIJIN_MARK 816, 0x6700
	/* ZIJIN_DEBUG stage 12: set_cpu_boot_mode_flag done */
	mov	x9, #0x0027
	movk	x9, #0x5a5a, lsl #16
	ldr	x10, =0xa9000000
	str	x9, [x10, #0x360]

#if defined(CONFIG_KASAN_GENERIC) || defined(CONFIG_KASAN_SW_TAGS)
	bl	kasan_early_init
#endif
	mov	x0, x20
	bl	finalise_el2			// Prefer VHE if possible
	ZIJIN_MARK 1048, 0x83
	ZIJIN_MARK 824, 0x6800
	/* ZIJIN_DEBUG stage 13: finalise_el2 done */
	mov	x9, #0x0028
	movk	x9, #0x5a5a, lsl #16
	ldr	x10, =0xa9000000
	str	x9, [x10, #0x368]
	ldp	x29, x30, [sp], #16
	ZIJIN_MARK 832, 0x6900
	ZIJIN_MARK 1056, 0x84
	/* ZIJIN_DEBUG stage 14: before start_kernel */
	mov	x9, #0x0029
	movk	x9, #0x5a5a, lsl #16
	ldr	x10, =0xa9000000
	str	x9, [x10, #0x370]
	mov	x10, #0x3e
	lsl	x10, x10, #12
	ldr	x11, =0xa9000000
	add	x10, x11, x10
	mov	x9, #0x5900
	movk	x9, #0x5a5a, lsl #16
	str	x9, [x10, #0x80]
	str	x9, [x10, #0x88]
	str	x9, [x10, #0x90]
	dc	civac, x10
	dsb	ish
	ZIJIN_FB 1, 1
	bl	start_kernel
	ASM_BUG()
SYM_FUNC_END(__primary_switched)
	.section .rodata.text, "ax"
	.section .init.text, "ax"

/*
 * ZIJIN_DEBUG: enter the high-VA kernel directly from early_map_kernel,
 * bypassing the return to __primary_switch (which lives in .rodata.text).
 * x0 = physical _text, x1 = FDT, x2 = boot status.
 */
SYM_FUNC_START(__pi_zijin_enter_kernel)
	mov	x21, x1
	mov	x20, x2
	/* ZIJIN M150: 跳到内核的链接虚拟地址，而不是物理地址 */
	adr_l	x8, __primary_switched
	adr_l	x9, _text
	mov_q	x10, 0xffffffc080000000
	sub	x10, x10, x9
	add	x8, x8, x10
	br	x8
SYM_FUNC_END(__pi_zijin_enter_kernel)

/*
 * end early head section, begin head code that is also used for
 * hotplug and needs to have the same protections as the text region
 */
	.section ".idmap.text","a"

/*
 * Starting from EL2 or EL1, configure the CPU to execute at the highest
 * reachable EL supported by the kernel in a chosen default state. If dropping
 * from EL2 to EL1, configure EL2 before configuring EL1.
 *
 * Since we cannot always rely on ERET synchronizing writes to sysregs (e.g. if
 * SCTLR_ELx.EOS is clear), we place an ISB prior to ERET.
 *
 * Returns either BOOT_CPU_MODE_EL1 or BOOT_CPU_MODE_EL2 in x0 if
 * booted in EL1 or EL2 respectively, with the top 32 bits containing
 * potential context flags. These flags are *not* stored in __boot_cpu_mode.
 *
 * x0: whether we are being called from the primary boot path with the MMU on
 */
SYM_FUNC_START(init_kernel_el)
	mrs	x1, CurrentEL
	cmp	x1, #CurrentEL_EL2
	b.eq	init_el2

SYM_INNER_LABEL(init_el1, SYM_L_LOCAL)
	mov_q	x0, INIT_SCTLR_EL1_MMU_OFF
	pre_disable_mmu_workaround
	msr	sctlr_el1, x0
	isb
	mov_q	x0, INIT_PSTATE_EL1
	msr	spsr_el1, x0
	msr	elr_el1, lr
	mov	w0, #BOOT_CPU_MODE_EL1
	eret

SYM_INNER_LABEL(init_el2, SYM_L_LOCAL)
	msr	elr_el2, lr

	// clean all HYP code to the PoC if we booted at EL2 with the MMU on
	cbz	x0, 0f
	adrp	x0, __hyp_idmap_text_start
	adr_l	x1, __hyp_text_end
	adr_l	x2, dcache_clean_poc
	blr	x2

	mov_q	x0, INIT_SCTLR_EL2_MMU_OFF
	pre_disable_mmu_workaround
	msr	sctlr_el2, x0
	isb
0:
	mov_q	x0, HCR_HOST_NVHE_FLAGS | HCR_ATA

	/*
	 * Compliant CPUs advertise their VHE-onlyness with
	 * ID_AA64MMFR4_EL1.E2H0 < 0. HCR_EL2.E2H can be
	 * RES1 in that case. Publish the E2H bit early so that
	 * it can be picked up by the init_el2_state macro.
	 *
	 * Fruity CPUs seem to have HCR_EL2.E2H set to RAO/WI, but
	 * don't advertise it (they predate this relaxation).
	 */
	mrs_s	x1, SYS_ID_AA64MMFR4_EL1
	tbz	x1, #(ID_AA64MMFR4_EL1_E2H0_SHIFT + ID_AA64MMFR4_EL1_E2H0_WIDTH - 1), 1f

	orr	x0, x0, #HCR_E2H
1:
	msr	hcr_el2, x0
	isb

	init_el2_state

	/* Hypervisor stub */
	adr_l	x0, __hyp_stub_vectors
	msr	vbar_el2, x0
	isb

	mov_q	x1, INIT_SCTLR_EL1_MMU_OFF

	mrs	x0, hcr_el2
	and	x0, x0, #HCR_E2H
	cbz	x0, 2f

	/* Set a sane SCTLR_EL1, the VHE way */
	msr_s	SYS_SCTLR_EL12, x1
	mov	x2, #BOOT_CPU_FLAG_E2H
	b	3f

2:
	msr	sctlr_el1, x1
	mov	x2, xzr
3:
	__init_el2_nvhe_prepare_eret

	mov	w0, #BOOT_CPU_MODE_EL2
	orr	x0, x0, x2
	eret
SYM_FUNC_END(init_kernel_el)

	/*
	 * This provides a "holding pen" for platforms to hold all secondary
	 * cores are held until we're ready for them to initialise.
	 */
SYM_FUNC_START(secondary_holding_pen)
	mov	x0, xzr
	bl	init_kernel_el			// w0=cpu_boot_mode
	mrs	x2, mpidr_el1
	mov_q	x1, MPIDR_HWID_BITMASK
	and	x2, x2, x1
	adr_l	x3, secondary_holding_pen_release
pen:	ldr	x4, [x3]
	cmp	x4, x2
	b.eq	secondary_startup
	wfe
	b	pen
SYM_FUNC_END(secondary_holding_pen)

	/*
	 * Secondary entry point that jumps straight into the kernel. Only to
	 * be used where CPUs are brought online dynamically by the kernel.
	 */
SYM_FUNC_START(secondary_entry)
	mov	x0, xzr
	bl	init_kernel_el			// w0=cpu_boot_mode
	b	secondary_startup
SYM_FUNC_END(secondary_entry)

SYM_FUNC_START_LOCAL(secondary_startup)
	/*
	 * Common entry point for secondary CPUs.
	 */
	mov	x20, x0				// preserve boot mode

#ifdef CONFIG_ARM64_VA_BITS_52
alternative_if ARM64_HAS_VA52
	bl	__cpu_secondary_check52bitva
alternative_else_nop_endif
#endif

	bl	__cpu_setup			// initialise processor
	adrp	x1, swapper_pg_dir
	adrp	x2, idmap_pg_dir
	bl	__enable_mmu

	ldr	x8, =__secondary_switched
	br	x8
SYM_FUNC_END(secondary_startup)

	.text
SYM_FUNC_START_LOCAL(__secondary_switched)
	mov	x0, x20
	bl	set_cpu_boot_mode_flag

	mov	x0, x20
	bl	finalise_el2

	str_l	xzr, __early_cpu_boot_status, x3
	adr_l	x5, vectors
	msr	vbar_el1, x5
	isb

	adr_l	x0, secondary_data
	ldr	x2, [x0, #CPU_BOOT_TASK]
	cbz	x2, __secondary_too_slow

	init_cpu_task x2, x1, x3

#ifdef CONFIG_ARM64_PTR_AUTH
	ptrauth_keys_init_cpu x2, x3, x4, x5
#endif

	bl	secondary_start_kernel
	ASM_BUG()
SYM_FUNC_END(__secondary_switched)

SYM_FUNC_START_LOCAL(__secondary_too_slow)
	wfe
	wfi
	b	__secondary_too_slow
SYM_FUNC_END(__secondary_too_slow)

/*
 * Sets the __boot_cpu_mode flag depending on the CPU boot mode passed
 * in w0. See arch/arm64/include/asm/virt.h for more info.
 */
SYM_FUNC_START_LOCAL(set_cpu_boot_mode_flag)
	adr_l	x1, __boot_cpu_mode
	cmp	w0, #BOOT_CPU_MODE_EL2
	b.ne	1f
	add	x1, x1, #4
1:	str	w0, [x1]			// Save CPU boot mode
	ret
SYM_FUNC_END(set_cpu_boot_mode_flag)

/*
 * The booting CPU updates the failed status @__early_cpu_boot_status,
 * with MMU turned off.
 *
 * update_early_cpu_boot_status tmp, status
 *  - Corrupts tmp1, tmp2
 *  - Writes 'status' to __early_cpu_boot_status and makes sure
 *    it is committed to memory.
 */

	.macro	update_early_cpu_boot_status status, tmp1, tmp2
	mov	\tmp2, #\status
	adr_l	\tmp1, __early_cpu_boot_status
	str	\tmp2, [\tmp1]
	dmb	sy
	dc	ivac, \tmp1			// Invalidate potentially stale cache line
	.endm

/*
 * Enable the MMU.
 *
 *  x0  = SCTLR_EL1 value for turning on the MMU.
 *  x1  = TTBR1_EL1 value
 *  x2  = ID map root table address
 *
 * Returns to the caller via x30/lr. This requires the caller to be covered
 * by the .idmap.text section.
 *
 * Checks if the selected granule size is supported by the CPU.
 * If it isn't, park the CPU
 */
	.section ".idmap.text","a"
SYM_FUNC_START(__enable_mmu)
	mrs	x3, ID_AA64MMFR0_EL1
	ubfx	x3, x3, #ID_AA64MMFR0_EL1_TGRAN_SHIFT, 4
	cmp     x3, #ID_AA64MMFR0_EL1_TGRAN_SUPPORTED_MIN
	b.lt    __no_granule_support
	cmp     x3, #ID_AA64MMFR0_EL1_TGRAN_SUPPORTED_MAX
	b.gt    __no_granule_support
	phys_to_ttbr x2, x2
	msr	ttbr0_el1, x2			// load TTBR0
	load_ttbr1 x1, x1, x3

	/* ZIJIN_DEBUG 7.0A: after TTBR programming */
	mov	x9, #0x0020
	movk	x9, #0x5a5a, lsl #16
	ldr	x10, =0xa9000000
	str	x9, [x10, #0x80]

	/* ZIJIN_DEBUG stage 7 */
	mov	x9, #0x0007
	movk	x9, #0x5a5a, lsl #16
	ldr	x10, =0xa5000030
	str	x9, [x10]

	/* ZIJIN_DEBUG 7.0P: pre-MMU checkpoint before set_sctlr */
	mov	x9, #0x0023
	movk	x9, #0x5a5a, lsl #16
	ldr	x10, =0xa9000000
	str	x9, [x10, #0x90]

	/* ZIJIN_DEBUG 7.0D: pre-MMU probe in reserved scratch page */
	mov	x9, #0x0024
	movk	x9, #0x5a5a, lsl #16
	ldr	x10, =0xa9000000
	str	x9, [x10, #0xB0]

	/* ZIJIN_DEBUG: probe idmap translation for 0xA5000000 before MMU */
	ldr	x10, =0xa9000000
	at	s1e1r, x10
	isb
	mrs	x9, par_el1
	str	x9, [x10, #0x1F0]
	at	s1e1w, x10
	isb
	mrs	x9, par_el1
	str	x9, [x10, #0x1F8]
	mrs	x9, CurrentEL
	str	x9, [x10, #0x1D8]

	/* ZIJIN_DEBUG 7.0B: dump translation config */
	ldr	x10, =0xa9000000
	mrs	x9, tcr_el1
	str	x9, [x10, #0x100]
	mrs	x9, mair_el1
	str	x9, [x10, #0x108]
	mrs	x9, ttbr0_el1
	str	x9, [x10, #0x110]
	mrs	x9, ttbr1_el1
	str	x9, [x10, #0x118]
	mrs	x9, sctlr_el1
	str	x9, [x10, #0x120]
	str	x0, [x10, #0x128]
	mov	x9, #0x0021
	movk	x9, #0x5a5a, lsl #16
	str	x9, [x10, #0x98]

	set_sctlr_el1	x0

	/* ZIJIN M155: 7.0C marker removed -- post-set_sctlr physical
	 * writes to 0xa9000000 L2-fault on cpu_resume (idmap_pg_dir
	 * has no debug page) = PG234K/PG234L Oops root cause */

	ret
SYM_FUNC_END(__enable_mmu)

#ifdef CONFIG_ARM64_VA_BITS_52
SYM_FUNC_START(__cpu_secondary_check52bitva)
#ifndef CONFIG_ARM64_LPA2
	mrs_s	x0, SYS_ID_AA64MMFR2_EL1
	and	x0, x0, ID_AA64MMFR2_EL1_VARange_MASK
	cbnz	x0, 2f
#else
	mrs	x0, id_aa64mmfr0_el1
	sbfx	x0, x0, #ID_AA64MMFR0_EL1_TGRAN_SHIFT, 4
	cmp	x0, #ID_AA64MMFR0_EL1_TGRAN_LPA2
	b.ge	2f
#endif

	update_early_cpu_boot_status \
		CPU_STUCK_IN_KERNEL | CPU_STUCK_REASON_52_BIT_VA, x0, x1
1:	wfe
	wfi
	b	1b

2:	ret
SYM_FUNC_END(__cpu_secondary_check52bitva)
#endif

SYM_FUNC_START_LOCAL(__no_granule_support)

	/* ZIJIN_DEBUG stage x */
	mov	x9, #0xdead
	movk	x9, #0x5a5a, lsl #16
	ldr	x10, =0xa5000038
	str	x9, [x10]
	/* Indicate that this CPU can't boot and is stuck in the kernel */
	update_early_cpu_boot_status \
		CPU_STUCK_IN_KERNEL | CPU_STUCK_REASON_NO_GRAN, x1, x2
1:
	wfe
	wfi
	b	1b
SYM_FUNC_END(__no_granule_support)

SYM_FUNC_START_LOCAL(__primary_switch)

	/* ZIJIN_DEBUG stage 6 */
	mov	x9, #0x0006
	movk	x9, #0x5a5a, lsl #16
	ldr	x10, =0xa5000028
	str	x9, [x10]
	adrp	x1, reserved_pg_dir
	adrp	x2, init_idmap_pg_dir
	bl	__enable_mmu

	/* ZIJIN_DEBUG 7.5S: MMU returned to __primary_switch */
	mov	x9, #0x0011
	movk	x9, #0x5a5a, lsl #16
	ldr	x10, =0xa9000000
	str	x9, [x10, #0xC0]

	/* ZIJIN_DEBUG 7.5T: before early_map_kernel */
	mov	x9, #0x0015
	movk	x9, #0x5a5a, lsl #16
	str	x9, [x10, #0xC8]





	adrp	x1, early_init_stack
	mov	sp, x1
	mov	x29, xzr
	mov	x0, x20				// pass the full boot status
	mov	x1, x21				// pass the FDT
	bl	__pi_early_map_kernel		// Map and relocate the kernel
	mov	x9, #0x0016
	movk	x9, #0x5a5a, lsl #16
	ldr	x10, =0xa9000000
	str	x9, [x10, #0xD0]


	/* ZIJIN M151: 显式跳到链接虚拟地址 */
	adr_l	x8, __primary_switched
	adr_l	x9, _text
	mov_q	x10, 0xffffffc080000000
	sub	x10, x10, x9
	add	x8, x8, x10
	/* ZIJIN_DEBUG 16.1: branch target */
	ldr	x10, =0xa9000000
	str	x8, [x10, #0xd8]
	/* ZIJIN_DEBUG M20: clear real SCTLR_EL1.BT0/BT1 and invalidate TLB */
	mrs	x9, sctlr_el1
	str	x9, [x10, #0x440]
	bic	x9, x9, #0x4000000000
	bic	x9, x9, #0x8000000000
	msr	sctlr_el1, x9
	isb
	str	x9, [x10, #0x448]
	bic	x9, x9, #0x80000
	bic	x9, x9, #0x800000
	msr	sctlr_el1, x9
	isb
	adrp	x0, KERNEL_START		// __pa(KERNEL_START)
	str	x0, [x10, #0xe0]
	at	s1e1r, x8
	isb
	mrs	x9, par_el1
	str	x9, [x10, #0x130]
	tlbi	vmalle1
	dsb	ish
	isb

	/* M43: 链入口标记 a500+0x8000 */
	mov	x9, #0xa9000000
	mov	x10, #0x1800
	lsl	x10, x10, #8
	add	x10, x9, x10
	add	x10, x10, #0x200
	movz	x11, #0x4300
	movk	x11, #0x5a5a, lsl #16
	str	x11, [x10]
	movz	x12, #0x4301
	movk	x12, #0x5a5a, lsl #16
	str	x12, [x10, #8]
	movz	x12, #0x4302
	movk	x12, #0x5a5a, lsl #16
	str	x12, [x10, #16]

	movz	x12, #0x4400
	movk	x12, #0x5a5a, lsl #16
	str	x12, [x10, #0x30]
	dc	civac, x10
	dsb	ish
	movz	x12, #0x4408
	movk	x12, #0x5a5a, lsl #16
	str	x12, [x10, #0x38]

	/* M51: PAR / SCTLR / TTBR1 采样 */
	adrp	x8, __zijin_entry_page_probe
	add	x8, x8, :lo12:__zijin_entry_page_probe
	at	s1e1r, x8
	isb
	mrs	x9, PAR_EL1
	str	x9, [x10, #0x40]

	adrp	x8, __primary_switch
	add	x8, x8, :lo12:__primary_switch
	at	s1e1r, x8
	isb
	mrs	x9, PAR_EL1
	str	x9, [x10, #0x48]

	mrs	x9, SCTLR_EL1
	str	x9, [x10, #0x50]
	mrs	x9, TTBR1_EL1
	str	x9, [x10, #0x58]

	add	x11, x10, #0x40
	dc	civac, x11
	dsb	ish

	/* M54: 分支前标记 +0x180218 = 0x5a5a4700 */
	mov	x9, #0xa9000000
	mov	x10, #0x1800
	lsl	x10, x10, #8
	add	x10, x9, x10
	add	x10, x10, #0x200
	movz	x12, #0x4700
	movk	x12, #0x5a5a, lsl #16
	str	x12, [x10, #0x18]
	dc	civac, x10
	dsb	ish

	/* M56: 切到 ramoops record 区 a900+0x3E000（跨重启可靠） */
	mov	x10, #0x3e
	lsl	x10, x10, #12
	add	x10, x9, x10
	movz	x12, #0x4800
	movk	x12, #0x5a5a, lsl #16
	str	x12, [x10]
	dc	civac, x10
	dsb	ish

	/* dc 之后还能不能继续执行 */
	movz	x12, #0x4801
	movk	x12, #0x5a5a, lsl #16
	str	x12, [x10, #8]

	adr	x13, .
	str	x13, [x10, #0x10]
	mov	x13, sp
	str	x13, [x10, #0x18]
	mrs	x13, CurrentEL
	str	x13, [x10, #0x20]
	mrs	x13, TTBR0_EL1
	str	x13, [x10, #0x28]
	mrs	x13, TTBR1_EL1
	str	x13, [x10, #0x30]
	mrs	x13, SCTLR_EL1
	str	x13, [x10, #0x38]

	movz	x12, #0x5700
	movk	x12, #0x5a5a, lsl #16
	str	x12, [x10, #0x40]
	dc	civac, x10
	dsb	ish
	/* ZIJIN M152/M154: 求 VA 目标,先探测映射再决定是否跳 */
	adr_l	x8, __primary_switched
	adr_l	x9, _text
	mov_q	x10, 0xffffffc080000000
	sub	x10, x10, x9
	add	x8, x8, x10
	br	x8
	b	.

	/* M52: 删除 bl，直接内联写 0x5a5a4500 后停机 */
	mov	x10, #0xa9000000
	mov	x12, #0x1800
	lsl	x12, x12, #8
	add	x10, x10, x12
	add	x10, x10, #0x200
	movz	x12, #0x4500
	movk	x12, #0x5a5a, lsl #16
	str	x12, [x10, #0x18]
	dc	civac, x10
	dsb	ish
	b	.
SYM_FUNC_END(__primary_switch)

SYM_CODE_START_LOCAL(__zijin_entry_page_probe)
	mov	x9, #0xa9000000
	mov	x10, #0x1800
	lsl	x10, x10, #8
	add	x10, x10, #0x200
	add	x10, x10, #0x8
	movz	x11, #0x4701
	movk	x11, #0x5a5a, lsl #16
	str	x11, [x10]
	dc	civac, x10
	dsb	ish
	b	.
SYM_CODE_END(__zijin_entry_page_probe)

	.section .init.text, "ax"
	.global __zijin_entry_probe
	.type __zijin_entry_probe, %function
__zijin_entry_probe:
	mov	x9, #0x003a
	movk	x9, #0x5a5a, lsl #16
	ldr	x10, =0xa9000000
	str	x9, [x10, #0xd0]
	str	x9, [x10, #0xd0]
	str	x9, [x10, #0xd0]
	add	x11, x10, #0xd0
	dc	civac, x11
	dc	civac, x11
	dc	civac, x11
	dsb	sy
	bl	__primary_switched
	b	.
	.size __zijin_entry_probe, . - __zijin_entry_probe

SYM_FUNC_START_LOCAL(__zijin_init_probe)
	mov	x9, #0xa9000000
	mov	x10, #0x1800
	lsl	x10, x10, #8
	add	x10, x10, #0x200
	add	x10, x10, #0x38
	movz	x11, #0x4305
	movk	x11, #0x5a5a, lsl #16
	str	x11, [x10]
	dc	civac, x10
	dsb	sy
	ret
SYM_FUNC_END(__zijin_init_probe)

	.align 12
__zijin_vectors:
	.rept 16
	b	__zijin_fault
	.space 124, 0
	.endr

	.align 11
SYM_CODE_START(zj_minvec)
	.rept 16
	b	zj_minfault
	.space 124, 0
	.endr
SYM_CODE_END(zj_minvec)

SYM_CODE_START_LOCAL(zj_minfault)
	stp	x13, x14, [sp, #-16]!
	stp	x9, x10, [sp, #-16]!
	stp	x11, x12, [sp, #-16]!
	movz	x9, #0xE100
	lsl	x9, x9, #16
	movz	x10, #0xFFFF
	movk	x10, #0xFFFF, lsl #16
	movz	x11, #0x1C2
	lsl	x11, x11, #12
	add	x13, x9, x11
	mov	x12, #32
1:
	str	w10, [x9, x11]
	add	x11, x11, #4
	subs	x12, x12, #1
	b.ne	1b
	dc	civac, x13
	dsb	sy
	ldp	x11, x12, [sp], #16
	ldp	x9, x10, [sp], #16
	ldp	x13, x14, [sp], #16
	msr	daifset, #0xf
	eret
SYM_CODE_END(zj_minfault)

__zijin_fault:
	/* PG87: BRK(EC=0x3C) 放行 */
	/* PG101: ESR==0 视为 IRQ/FIQ/SError（这三类不写 ESR），关中断后直接返回，不再转储 */
	stp	x5, x6, [sp, #-16]!
	mrs	x5, esr_el1
	cbz	x5, __zijin_fault_irq
	ubfx	x6, x5, #26, #6
	cmp	x6, #0x3c
	b.ne	__zijin_fault_die
	adr_l	x5, zijin_brk_cnt
	ldr	x6, [x5]
	add	x6, x6, #1
	str	x6, [x5]
	cmp	x6, #64
	b.hi	__zijin_fault_die
	mrs	x5, elr_el1
	add	x5, x5, #4
	msr	elr_el1, x5
	ldp	x5, x6, [sp], #16
	eret

__zijin_fault_irq:
	ldp	x5, x6, [sp], #16
	msr	daifset, #0xf
	eret

__zijin_fault_die:
	ldp	x5, x6, [sp], #16
	/* ZIJIN M143: 打印异常寄存器后再停住 */
	mrs	x0, far_el1
	mrs	x1, elr_el1
	mov	x2, x30
	adr_l	x3, zijin_fault_dump
	mov	x4, sp
	bl	zijin_fault_dump
	b	.

SYM_FUNC_START_LOCAL(__zijin_handler_page_probe)
	mov	x9, #0xa9000000
	mov	x10, #0x1800
	lsl	x10, x10, #8
	add	x10, x9, x10
	add	x10, x10, #0x200
	add	x10, x10, #0x20
	movz	x11, #0x4302
	movk	x11, #0x5a5a, lsl #16
	str	x11, [x10]
	dc	civac, x10
	dsb	sy
	ret
SYM_FUNC_END(__zijin_handler_page_probe)


	.section .text, "ax"
SYM_FUNC_START_LOCAL(__zijin_text_probe)
	mov	x9, #0xa9000000
	mov	x10, #0x1800
	lsl	x10, x10, #8
	add	x10, x10, #0x200
	add	x10, x10, #0x28
	movz	x11, #0x4303
	movk	x11, #0x5a5a, lsl #16
	str	x11, [x10]
	dc	civac, x10
	dsb	sy
	ret
SYM_FUNC_END(__zijin_text_probe)
