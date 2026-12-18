/* SPDX-License-Identifier: MIT */
/*
 * Build-compatibility fixes for the BigSurfXe kext build (PLAN.md section 2, X4; build-plan.md 9 item 2).
 *
 * Only declarations that a vendored unit needs and that neither LinuxKPI (freebsd-src c01c0a27), drm-kmod
 * (c16de0f), the NullMoth shim nor the pinned MacKernelSDK provides belong here. Vendored files are never edited;
 * a fix that changes behaviour is a fork edit (kexts/BigSurfXe/fork_edits.py, X2), not an entry here.
 *
 * This header is not force-included. tools/build-xe.py generates wrapper headers in <work>/gen/compat/{c,cxx}/
 * from build-config.json `compat_headers`; a wrapper defines BSXE_COMPAT_<SECTION> (and, for a wrapper that
 * stands in front of a real header, includes this file once with BSXE_COMPAT_<SECTION>_BEFORE defined, then
 * #include_next's the real header, then includes this file again with BSXE_COMPAT_<SECTION>_AFTER). So each
 * section below is visible only to units that include the header it stands for. Sections have their own guards.
 *
 * Most of these exist because NullMoth built against the Xcode SDK's Kernel.framework headers, while BigSurf
 * builds against the hash-pinned MacKernelSDK (build-plan.md 3.1-3.2), which is older in places.
 */

/*
 * PAGEWALK - <linux/pagewalk.h> (C). Linux 6.14 xe_pt_walk.h:8 includes it for `enum page_walk_action` only
 * (the action a struct xe_pt_walk_ops callback leaves in its `action` argument, xe_pt_walk.h:60). LinuxKPI has no
 * pagewalk.h and xe uses nothing else from it (no walk_page_range, struct mm_walk or mm_walk_ops). The values are
 * the Linux ABI values (include/linux/pagewalk.h:98-105 at v6.14), which xe_pt_walk.c compares against.
 * (PLAN-ADDENDA A20.)
 */
#if defined(BSXE_COMPAT_PAGEWALK) && !defined(BSXE_COMPAT_PAGEWALK_DONE)
#define BSXE_COMPAT_PAGEWALK_DONE
enum page_walk_action {
	ACTION_SUBTREE = 0,	/* descend to the next level */
	ACTION_CONTINUE = 1,	/* continue with the next entry at this level */
	ACTION_AGAIN = 2	/* call again for this entry */
};
#endif

/*
 * STRING - <string.h> (C units only). MacKernelSDK Headers/string.h:90 declares the old XNU prototype
 * `char *strnstr(char *s, const char *find, size_t slen)`; current XNU (Xcode 27 Kernel.framework string.h:718)
 * and FreeBSD take `const char *s`, and NullMoth's bsdcompat/src/nmx_misc.c:610 defines that form, which is a
 * hard "conflicting types" error against MacKernelSDK. The MacKernelSDK declaration is renamed away while
 * string.h is read and the current prototype is declared instead. strnstr is exported by the 25G241 kernel only
 * in the Private symbolset (T-SHADOW), so with SHADOW active the shim's definition and every C caller use
 * nmx_strnstr, and nothing binds to or shadows the kernel's strnstr.
 */
#if defined(BSXE_COMPAT_STRING_BEFORE) && !defined(BSXE_COMPAT_STRING_BEFORE_DONE)
#define BSXE_COMPAT_STRING_BEFORE_DONE
#undef strnstr
#define strnstr bsxe_mksdk_strnstr_old_prototype
#endif
#if defined(BSXE_COMPAT_STRING_AFTER) && !defined(BSXE_COMPAT_STRING_AFTER_DONE)
#define BSXE_COMPAT_STRING_AFTER_DONE
#undef strnstr
#if defined(BSXE_COMPAT_SHADOW_DONE)
#define strnstr nmx_strnstr
#endif
char *strnstr(const char *s, const char *find, size_t slen);
#endif

/*
 * SHADOW - force-included first into every C unit (build-config.json force_includes.c, via the generated
 * gen/compat/c/bsxe_shadow.h). NullMoth's FreeBSD-on-XNU layer defines FreeBSD kernel names that the 25G241
 * kernel also exports (T-SHADOW on BigSurfXe_all.o, first X4 build): bsdcompat/src/nmx_kernel.c (hz, osrelease),
 * nmx_page.c (kmem_free), nmx_time.c (microuptime, nanotime, nanouptime), nmx_misc.c (priv_check_cred, strnstr,
 * strrchr, strsep), nmx_sleep.c (tsleep), nmx_malloc.c (zfree), nmx_sysctl.c (the FreeBSD sysctl tree roots
 * sysctl__children, sysctl__kern_children, sysctl__debug_children, sysctl__vm_children). Renaming the identifier
 * renames the definition, the shim headers' declarations (bsdcompat sys/param.h, sys/kernel.h, sys/systm.h,
 * sys/time.h, sys/sysctl.h), the XNU declarations those headers #include_next, every C caller, and the names
 * that macros produce: getnanotime()/getnanouptime()/getmicrouptime() (sys/time.h:38-44), rindex() (sys/libkern.h:39),
 * tsleep_sbt() (sys/proc.h:82), and the SYSCTL_DECL/SYSCTL_STATIC_CHILDREN/SYSCTL_NODE token pastes
 * (sys/sysctl.h:176-179), whose pasted identifiers are rescanned and so renamed too. The other roots nmx_sysctl.c
 * defines (hw, sys, compat, dev) do not collide. No C++ unit references any of these names (nm of the first
 * build's xnu/ and glue/ objects), so C++ units are not renamed and keep XNU's own functions.
 */
#if defined(BSXE_COMPAT_SHADOW) && !defined(BSXE_COMPAT_SHADOW_DONE)
#define BSXE_COMPAT_SHADOW_DONE
#define hz nmx_hz
#define kmem_free nmx_kmem_free
#define microuptime nmx_microuptime
#define nanotime nmx_nanotime
#define nanouptime nmx_nanouptime
#define osrelease nmx_osrelease
#define priv_check_cred nmx_priv_check_cred
#define strnstr nmx_strnstr
#define strrchr nmx_strrchr
#define strsep nmx_strsep
#define sysctl__children nmx_sysctl__children
#define sysctl__debug_children nmx_sysctl__debug_children
#define sysctl__kern_children nmx_sysctl__kern_children
#define sysctl__vm_children nmx_sysctl__vm_children
#define tsleep nmx_tsleep
#define zfree nmx_zfree
#endif

/*
 * TASK_REF - <kern/task_ref.h> (C++ units). NullMoth xnu/nmx_mm.cpp:20 includes it for task_reference() and
 * task_deallocate() (Xcode 27 Kernel.framework kern/task_ref.h). The pinned MacKernelSDK predates that header
 * and declares both in kern/task.h:104,133; both are com.apple.kpi.mach exports on 25G241.
 */
#if defined(BSXE_COMPAT_TASK_REF) && !defined(BSXE_COMPAT_TASK_REF_DONE)
#define BSXE_COMPAT_TASK_REF_DONE
#include <kern/task.h>
#endif

/*
 * INTEL_ACPI - "intel_acpi.h" (C, xe group). NullMoth override/xe/nmx_xe_glue.c:10 includes the i915 display
 * header for the prototypes of the two empty functions it defines (intel_register_dsm_handler,
 * intel_unregister_dsm_handler, drm-kmod drivers/gpu/drm/i915/display/intel_acpi.h). With display off
 * (PLAN.md, CONFIG_DRM_XE_DISPLAY off) the i915 display tree is neither vendored nor searched, and nothing else
 * from that header is used.
 */
#if defined(BSXE_COMPAT_INTEL_ACPI) && !defined(BSXE_COMPAT_INTEL_ACPI_DONE)
#define BSXE_COMPAT_INTEL_ACPI_DONE
void intel_register_dsm_handler(void);
void intel_unregister_dsm_handler(void);
#endif
