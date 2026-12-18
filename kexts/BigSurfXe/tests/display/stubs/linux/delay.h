/* Host double of <linux/delay.h> and <linux/ktime.h> for the iopoll test: a fake monotonic clock that sleeps and
 * busy-waits advance; the test may also advance it from the poll callback (a poller delayed by the scheduler). */
#ifndef BSXE_TEST_LINUX_DELAY_H
#define BSXE_TEST_LINUX_DELAY_H
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>

typedef int64_t ktime_t;
extern int64_t fake_now_ns;
extern int sleeps, sleep_min_total, busy_waits;

static inline ktime_t ktime_get(void) { return fake_now_ns; }
static inline ktime_t ktime_add_us(ktime_t t, uint64_t us) { return t + (int64_t)us * 1000; }
static inline int ktime_compare(ktime_t a, ktime_t b) { return a < b ? -1 : a > b ? 1 : 0; }
static inline void usleep_range(unsigned long min, unsigned long max)
{
	(void)max;
	sleeps++;
	sleep_min_total += (int)min;
	fake_now_ns += (int64_t)max * 1000;	/* worst case: the scheduler wakes the poller at max */
}
static inline void udelay(unsigned long us) { busy_waits++; fake_now_ns += (int64_t)us * 1000; }
#define DELAY(us) udelay(us)
#endif
