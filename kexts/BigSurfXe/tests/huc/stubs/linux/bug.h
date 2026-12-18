/* Host double for <linux/bug.h> (tests/huc): WARN_ON counts instead of printing a backtrace. */
#ifndef BSXE_TEST_HUC_LINUX_BUG_H
#define BSXE_TEST_HUC_LINUX_BUG_H
extern unsigned warn_count;
#define WARN_ON(c) ({ int __c = !!(c); if (__c) ++warn_count; __c; })
#endif
