/*
 * #107 S0b: LinuxKPI read_poll_timeout (linux/iopoll.h with the build's fork edits, written by the runner) under
 * drm_dp_helper.c's own drm_dp_dpcd_poll_act_handled (pasted at ACTUAL_ACT_POLL), with an AUX double for
 * DP_PAYLOAD_TABLE_UPDATE_STATUS and a fake monotonic clock. Faults injected are those a sink produces: ACT
 * never set, an AUX transfer failing (hub unplugged), and the poller itself delayed past the deadline.
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <linux/delay.h>
#include <linux/iopoll.h>

int64_t fake_now_ns;
int sleeps, sleep_min_total, busy_waits;

#define USEC_PER_MSEC 1000L
#define DP_PAYLOAD_ACT_HANDLED (1 << 1)
#define EXPORT_SYMBOL(x)
struct drm_dp_aux { void *drm_dev; };
static int errors, debugs;
#define drm_err(dev, ...) ((void)(dev), errors++)
#define drm_dbg_kms(dev, ...) ((void)(dev), debugs++)

/* AUX double: the status byte the sink reports on each read; after the script ends, the last entry repeats */
static int script[8], script_len, reads;
static int64_t delay_on_read_ns[8];
static int read_payload_update_status(struct drm_dp_aux *aux)
{
	(void)aux;
	int i = reads < script_len ? reads : script_len - 1;
	fake_now_ns += delay_on_read_ns[i];
	reads++;
	return script[i];
}

// ACTUAL_ACT_POLL

static void reset(const int *s, int n)
{
	memcpy(script, s, n * sizeof(int));
	memset(delay_on_read_ns, 0, sizeof(delay_on_read_ns));
	script_len = n;
	reads = sleeps = sleep_min_total = busy_waits = errors = debugs = 0;
	fake_now_ns = 1000000000;
}

int main(void)
{
	struct drm_dp_aux aux = {0};

	/* ACT on the first read: no sleep */
	reset((int[]){DP_PAYLOAD_ACT_HANDLED}, 1);
	assert(drm_dp_dpcd_poll_act_handled(&aux, 10) == 0 && reads == 1 && sleeps == 0);

	/* ACT after three reads, 200 us apart */
	reset((int[]){0, 0, 0, DP_PAYLOAD_ACT_HANDLED}, 4);
	assert(drm_dp_dpcd_poll_act_handled(&aux, 10) == 0 && reads == 4 && sleeps == 3);
	assert(sleep_min_total == 3 * ((200 >> 2) + 1));

	/* sink never sets ACT: -EINVAL after the deadline (10 ms at 200 us per sleep: 51 sleeps until now > deadline, then the final read) */
	reset((int[]){0}, 1);
	assert(drm_dp_dpcd_poll_act_handled(&aux, 10) == -EINVAL && errors == 1);
	assert(sleeps == 51 && reads == 53);

	/* AUX fails (hub unplugged): the status error is returned at once */
	reset((int[]){0, -EIO}, 2);
	assert(drm_dp_dpcd_poll_act_handled(&aux, 10) == -EIO && reads == 2 && debugs == 1);

	/* poller delayed 20 ms inside the read just before the sink set ACT: Linux reads once more after the
	 * deadline and reports success, not a timeout */
	reset((int[]){0, DP_PAYLOAD_ACT_HANDLED}, 2);
	delay_on_read_ns[0] = 20 * 1000 * 1000;
	assert(drm_dp_dpcd_poll_act_handled(&aux, 10) == 0 && reads == 2 && errors == 0);

	/* atomic form: busy-waits instead of sleeping, same deadline */
	reset((int[]){0}, 1);
	{
		int v, ret = read_poll_timeout_atomic(read_payload_update_status, v, v & DP_PAYLOAD_ACT_HANDLED, 10,
						      100, false, &aux);
		assert(ret == -ETIMEDOUT && sleeps == 0 && busy_waits == 11 && reads == 13);
	}
	printf("iopoll PASS\n");
	return 0;
}
