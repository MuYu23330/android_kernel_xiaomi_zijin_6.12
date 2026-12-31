// SPDX-License-Identifier: GPL-2.0-only
/*
 * Boot-time feature registration and build information.
 * Included by core/init.c; not a standalone translation unit.
 */
// track backports and other quirks here
// ref: kernel_compat.h, Makefile
// yes looks nasty
#if defined(CONFIG_KSU_DEBUG)
	#define FEAT_1 " +debug"
#else
	#define FEAT_1 ""
#endif
#if defined(CONFIG_KSU_EXTRAS)
	#define FEAT_2 " +extras"
#else
	#define FEAT_2 ""
#endif
#if defined(CONFIG_KSU_TAMPER_SYSCALL_TABLE)
	#define FEAT_3 " +syscall_table_hook"
#else
	#define FEAT_3 ""
#endif
#if !defined(CONFIG_KSU_LSM_SECURITY_HOOKS)
	#define FEAT_4 " -lsm_hooks"
#else
	#define FEAT_4 ""
#endif
#if defined(CONFIG_KSU_HACK_ARM64_BRANCH_LINK)
	#define FEAT_5 " +arm64_branch_link"
#else
	#define FEAT_5 ""
#endif
#if defined(KSU_COMPAT_HAS_EXPORTED_POLICY_RWLOCK)
	#define FEAT_6 " +policy_rwlock"
#else
	#define FEAT_6 ""
#endif
#if defined(MODULE)
	#define FEAT_7 " +lkm"
#else
	#define FEAT_7 ""
#endif
#if defined(CONFIG_KSU_SUSFS_INLINE_HOOK)
	#define FEAT_8 " +susfs_inline_hook"
#else
	#define FEAT_8 ""
#endif

#define EXTRA_FEATURES FEAT_1 FEAT_2 FEAT_3 FEAT_4 FEAT_5 FEAT_6 FEAT_7 FEAT_8

static inline void ksu_print_build_info(void)
{
	pr_info("Initialized on: %s (%s)%s\n", UTS_RELEASE, UTS_MACHINE, EXTRA_FEATURES);

#if defined(__VERSION__) && defined(__STDC_VERSION__)
#if defined(__clang_version__)
	pr_info("Built with: Clang %d.%d.%d w/ stdc: %ld\n", __clang_major__, __clang_minor__, __clang_patchlevel__, __STDC_VERSION__);
#else
	pr_info("Built with: GCC %s w/ stdc: %ld\n", __VERSION__, __STDC_VERSION__);
#endif
#endif

}

static char *spoof_version = NULL;
static char *spoof_release = NULL;

static int __init kernelsu_init(void)
{
	pr_info("welcome to KernelSU version " __stringify(KERNEL_SU_VERSION) ", package name " KSU_PACKAGE_NAME "\n");
	ksu_print_build_info();

#ifdef CONFIG_KSU_DEBUG
	pr_alert("*************************************************************");
	pr_alert("**     NOTICE NOTICE NOTICE NOTICE NOTICE NOTICE NOTICE    **");
	pr_alert("**                                                         **");
	pr_alert("**         You are running KernelSU in DEBUG mode          **");
	pr_alert("**                                                         **");
	pr_alert("**     NOTICE NOTICE NOTICE NOTICE NOTICE NOTICE NOTICE    **");
	pr_alert("*************************************************************");
#endif
	if (allow_shell)
		pr_alert("shell is allowed at init!");

	/*
	 * ═══ zijin v276：定位 kernelsu_init 卡在哪一步 ═══
	 *
	 * 【v275 实测】SMMU fault=0、`fbdev_setup done` ✅，ULOG 推进到
	 *   `KernelSU: selinux_hide: hook_site: ...`（第 113 行 ksu_selinux_hide_init）
	 *   之后就没日志了；FIX3 key51/52/53（`kernel_init_freeable()` /
	 *   `SYSTEM_RUNNING` / `run_init_process`）**全 = 0** ⟹ 内核卡在
	 *   KernelSU 的 device_initcall 里。
	 *
	 * 【本轮】每个 `ksu_*_init()` 之后写 0x10C00 区 index18 = 0x4B530000 + 步号，
	 *   一次定位卡在哪一步。
	 */
	{
		extern void zj_v286(unsigned int i, unsigned long v);

		zj_v286(18, 0x4B530000UL);
	}

	ksu_cred = prepare_creds();
	if (!ksu_cred) {
		pr_err("prepare cred failed!\n");
		return -ENOSYS;
	}

	if (spoof_release || spoof_version) {
        ksu_spoof_version(spoof_release, spoof_version);
    }

#ifdef CONFIG_KSU_SUSFS
	// prepare susfs_extra_works and the sdcard monitor state before any
	// inline hook can reach us
	susfs_init();
#endif

	// register features
	ksu_feature_init();
	{ extern void zj_v286(unsigned int i, unsigned long v); zj_v286(18, 0x4B530000UL + 1); }
	ksu_extension_init();
	{ extern void zj_v286(unsigned int i, unsigned long v); zj_v286(18, 0x4B530000UL + 2); }
	ksu_extension_register_all();
	ksu_sucompat_init();
	{ extern void zj_v286(unsigned int i, unsigned long v); zj_v286(18, 0x4B530000UL + 3); }
	ksu_kernel_umount_init();
	{ extern void zj_v286(unsigned int i, unsigned long v); zj_v286(18, 0x4B530000UL + 4); }
	ksu_mount_hide_init();
	{ extern void zj_v286(unsigned int i, unsigned long v); zj_v286(18, 0x4B530000UL + 5); }
	ksu_sulog_init();
	{ extern void zj_v286(unsigned int i, unsigned long v); zj_v286(18, 0x4B530000UL + 6); }
#ifdef CONFIG_KSU_FEATURE_ADBROOT
	ksu_adb_root_init();
	{ extern void zj_v286(unsigned int i, unsigned long v); zj_v286(18, 0x4B530000UL + 7); }
#endif
	ksu_selinux_hide_init();
	{ extern void zj_v286(unsigned int i, unsigned long v); zj_v286(18, 0x4B530000UL + 8); }
	ksu_avc_spoof_init();
	{ extern void zj_v286(unsigned int i, unsigned long v); zj_v286(18, 0x4B530000UL + 9); }
	ksu_shell_su_adb_only_init();
	{ extern void zj_v286(unsigned int i, unsigned long v); zj_v286(18, 0x4B530000UL + 10); }
	ksu_supercalls_init();
	{ extern void zj_v286(unsigned int i, unsigned long v); zj_v286(18, 0x4B530000UL + 11); }
	ksu_allowlist_init();
	{ extern void zj_v286(unsigned int i, unsigned long v); zj_v286(18, 0x4B530000UL + 12); }
	// dynamic manager must be loaded before throne tracker, as throne tracker may depend on it
	ksu_dynamic_manager_load();
	ksu_sig_fallback_init();
	{ extern void zj_v286(unsigned int i, unsigned long v); zj_v286(18, 0x4B530000UL + 13); }
	ksu_throne_tracker_init();
	{ extern void zj_v286(unsigned int i, unsigned long v); zj_v286(18, 0x4B530000UL + 14); }
	ksu_ksud_init();
	{ extern void zj_v286(unsigned int i, unsigned long v); zj_v286(18, 0x4B530000UL + 15); }
	ksu_file_wrapper_init();
	{ extern void zj_v286(unsigned int i, unsigned long v); zj_v286(18, 0x4B530000UL + 16); }
	ksu_preinit_init();
	{ extern void zj_v286(unsigned int i, unsigned long v); zj_v286(18, 0x4B530000UL + 17); }
#ifdef CONFIG_KSU_TAMPER_SYSCALL_TABLE
	ksu_syscall_table_hook_init();
	{ extern void zj_v286(unsigned int i, unsigned long v); zj_v286(18, 0x4B530000UL + 18); }
#endif

#ifdef CONFIG_KSU_HACK_ARM64_BRANCH_LINK
	ksu_branch_link_patch_init();
	{ extern void zj_v286(unsigned int i, unsigned long v); zj_v286(18, 0x4B530000UL + 19); }
#endif

#ifdef KSU_CAN_USE_MODULE_BLACKLIST
	ksu_module_blacklist_init(); // Block modules early, before vendor modules are loaded in second stage.
#endif

	ksu_lsm_hook_init();
	{ extern void zj_v286(unsigned int i, unsigned long v); zj_v286(18, 0x4B530000UL + 20); }
	return 0;
}

#if !defined(MODULE)
device_initcall(kernelsu_init);
#endif
