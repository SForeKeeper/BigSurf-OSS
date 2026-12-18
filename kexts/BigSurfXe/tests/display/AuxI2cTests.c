/*
 * #107 S1: I2C over DP AUX as the display code runs it on this shim. The runner pastes LinuxKPI's i2c_transfer
 * (linux/i2c.h: adapter structs, do_i2c_transfer, i2c_transfer) at ACTUAL_LKPI_I2C and drm_dp_helper.c's I2C-over-
 * AUX algorithm with drm_dp_aux_init at ACTUAL_DP_I2C. The AUX channel double is a sink with a 256-byte EDID
 * EEPROM at 0x50 answering with the replies a real sink gives: ACK, I2C DEFER while busy, native DEFER, I2C NACK
 * for an absent address, short ACKs, and no reply at all (cable pulled: the AUX hardware times out).
 */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <linux/bits.h>
#define __packed __attribute__((packed))
#include <drm/display/drm_dp.h>

#define EREMOTEIO EIO	/* as the kext build has it: drm-kmod drm_os_freebsd.h:21 */
#define __read_mostly
#define module_param_unsafe(n, t, p)
#define MODULE_PARM_DESC(n, d)
#define EXPORT_SYMBOL(x)
#define DIV_ROUND_UP(n, d) (((n) + (d) - 1) / (d))
#define min(a, b) ((a) < (b) ? (a) : (b))
#define max(a, b) ((a) > (b) ? (a) : (b))
#define clamp(v, lo, hi) min(max(v, lo), hi)
#define container_of(p, t, m) ((t *)((char *)(p) - offsetof(t, m)))
#define AUX_RETRY_INTERVAL 500 /* us, drm_dp_helper.c:494 */
static int sleeps;
static void usleep_range(unsigned long a, unsigned long b) { (void)a; (void)b; sleeps++; }

struct module;
struct device { int unused; };
struct mutex { int held; };
static void mutex_init(struct mutex *m) { m->held = 0; }
static void mutex_lock(struct mutex *m) { assert(!m->held); m->held = 1; }
static void mutex_unlock(struct mutex *m) { assert(m->held); m->held = 0; }
static int mutex_trylock(struct mutex *m) { if (m->held) return 0; m->held = 1; return 1; }
struct work_struct { void (*fn)(struct work_struct *); };
#define INIT_WORK(w, f) ((w)->fn = (f))
static int bitbang_calls;
int lkpi_i2cbb_transfer(void *adapter, void *msgs, int nmsgs) { (void)adapter; (void)msgs; (void)nmsgs; bitbang_calls++; return -EIO; }
#define lkpi_i2cbb_transfer(a, m, n) lkpi_i2cbb_transfer((void *)(a), (void *)(m), (n))

// ACTUAL_LKPI_I2C

struct drm_dp_aux_msg { unsigned int address; u8 request; u8 reply; void *buffer; size_t size; };
struct drm_dp_aux {
	const char *name;
	struct i2c_adapter ddc;
	struct device *dev;
	void *drm_dev;
	struct mutex hw_mutex;
	struct work_struct crc_work;
	ssize_t (*transfer)(struct drm_dp_aux *aux, struct drm_dp_aux_msg *msg);
	unsigned i2c_nack_count, i2c_defer_count;
	bool powered_down;
	struct { struct mutex lock; } cec;
};
static int dbgs, errs;
#define drm_dbg_kms(dev, ...) ((void)(dev), dbgs++)
#define drm_err(dev, ...) ((void)(dev), errs++)
#define drm_dbg_kms_ratelimited(dev, ...) ((void)(dev), dbgs++)
static void drm_dp_aux_crc_work(struct work_struct *work) { (void)work; }

// ACTUAL_DP_I2C

/* ---- the sink ---- */
static u8 eeprom[256];
static unsigned offset;
enum fault { NONE, I2C_DEFER, NATIVE_DEFER, I2C_NACK_ADDR, SHORT_ACK, NO_REPLY };
static enum fault fault;
static int fault_left, transfers;

static ssize_t sink_transfer(struct drm_dp_aux *aux, struct drm_dp_aux_msg *msg)
{
	transfers++;
	assert(aux->hw_mutex.held);		/* drm_dp_i2c_xfer holds it (lock_bus) */
	assert(msg->size <= DP_AUX_MAX_PAYLOAD_BYTES);
	if (fault == NO_REPLY)
		return -ETIMEDOUT;
	if (fault_left > 0 && (fault == I2C_DEFER || fault == NATIVE_DEFER)) {
		fault_left--;
		msg->reply = fault == I2C_DEFER ? DP_AUX_I2C_REPLY_DEFER : DP_AUX_NATIVE_REPLY_DEFER;
		return 0;
	}
	if (msg->address != 0x50) {
		msg->reply = DP_AUX_I2C_REPLY_NACK;
		return 0;
	}
	u8 req = msg->request & ~DP_AUX_I2C_MOT;
	size_t n = msg->size;
	if (fault == SHORT_ACK && fault_left > 0 && n > 1 && req == DP_AUX_I2C_READ) {
		fault_left--;
		n = n / 2;
	}
	if (req == DP_AUX_I2C_WRITE) {
		if (n >= 1)
			offset = ((u8 *)msg->buffer)[0];
	} else if (req == DP_AUX_I2C_READ) {
		for (size_t i = 0; i < n; i++)
			((u8 *)msg->buffer)[i] = eeprom[(offset++) & 0xff];
	}
	msg->reply = DP_AUX_I2C_REPLY_ACK;
	return (ssize_t)n;
}

/* drm_edid's block read: write the offset, then read 128 bytes, in one i2c_transfer */
static int edid_block(struct drm_dp_aux *aux, u16 addr, u8 start, u8 *buf)
{
	struct i2c_msg msgs[] = {
		{.addr = addr, .flags = 0, .len = 1, .buf = &start},
		{.addr = addr, .flags = I2C_M_RD, .len = 128, .buf = buf},
	};
	return i2c_transfer(&aux->ddc, msgs, 2);
}

static void reset(enum fault f, int n) { fault = f; fault_left = n; transfers = sleeps = dbgs = errs = 0; }

int main(void)
{
	struct drm_dp_aux aux = {.name = "AUX A/DDI A/PHY A", .transfer = sink_transfer};
	u8 buf[128];

	for (int i = 0; i < 256; i++)
		eeprom[i] = (u8)(i * 7 + 3);
	drm_dp_aux_init(&aux);
	assert(aux.ddc.algo == &drm_dp_i2c_algo && aux.ddc.algo_data == &aux && aux.ddc.retries == 3);

	/* clean read: 1 write + 8 x 16-byte reads, then the read is closed without MOT */
	reset(NONE, 0);
	assert(edid_block(&aux, 0x50, 0, buf) == 2 && memcmp(buf, eeprom, 128) == 0);
	assert(bitbang_calls == 0 && !aux.hw_mutex.held);

	/* extension block at offset 128 */
	reset(NONE, 0);
	assert(edid_block(&aux, 0x50, 128, buf) == 2 && memcmp(buf, eeprom + 128, 128) == 0);

	/* sink busy: I2C DEFER and native DEFER a few times, each retried after AUX_RETRY_INTERVAL */
	reset(I2C_DEFER, 5);
	assert(edid_block(&aux, 0x50, 0, buf) == 2 && memcmp(buf, eeprom, 128) == 0);
	assert(aux.i2c_defer_count >= 5 && sleeps >= 5);
	reset(NATIVE_DEFER, 3);
	assert(edid_block(&aux, 0x50, 0, buf) == 2 && memcmp(buf, eeprom, 128) == 0);

	/* short ACKs: the reads are continued until all 128 bytes arrived */
	reset(SHORT_ACK, 4);
	assert(edid_block(&aux, 0x50, 0, buf) == 2 && memcmp(buf, eeprom, 128) == 0);

	/* no device at 0x37 (DDC/CI absent): I2C NACK, -EREMOTEIO, no retries beyond the AUX rules */
	reset(NONE, 0);
	assert(edid_block(&aux, 0x37, 0, buf) == -EREMOTEIO && aux.i2c_nack_count > 0);

	/* sink keeps deferring: the transfer gives up instead of spinning */
	reset(I2C_DEFER, 1000);
	assert(edid_block(&aux, 0x50, 0, buf) < 0 && transfers < 1000);

	/* cable pulled: every AUX transfer times out; the error comes back, the bus lock is released */
	reset(NO_REPLY, 0);
	assert(edid_block(&aux, 0x50, 0, buf) < 0 && !aux.hw_mutex.held);
	assert(bitbang_calls == 0);
	printf("aux i2c PASS\n");
	return 0;
}
