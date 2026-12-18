/* Host double for <linux/build_bug.h> (tests/huc). */
#ifndef BSXE_TEST_HUC_LINUX_BUILD_BUG_H
#define BSXE_TEST_HUC_LINUX_BUILD_BUG_H
/* the kernel's static_assert takes an optional message */
#undef static_assert
#define static_assert(e, ...) _Static_assert(e, #e)
#define BUILD_BUG_ON(c) _Static_assert(!(c), #c)
#define BUILD_BUG_ON_INVALID(e) ((void)(sizeof((long)(e))))
#endif
