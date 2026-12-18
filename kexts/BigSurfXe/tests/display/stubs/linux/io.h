/* Host double of <linux/io.h> for the iosys-map test: MMIO accessors record each access in a log. */
#ifndef BSXE_TEST_LINUX_IO_H
#define BSXE_TEST_LINUX_IO_H
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

struct mmio_access { char op; unsigned width; void *addr; uint64_t value; };
extern struct mmio_access mmio_log[64];
extern int mmio_count;

static inline void mmio_record(char op, unsigned width, void *addr, uint64_t value)
{
	if (mmio_count < 64)
		mmio_log[mmio_count] = (struct mmio_access){op, width, addr, value};
	mmio_count++;
}
#define DEFINE_ACCESSORS(w, t)                                                  \
	static inline t read##w(const volatile void *a)                         \
	{ t v; memcpy(&v, (const void *)a, sizeof(v)); mmio_record('r', sizeof(t), (void *)a, v); return v; } \
	static inline void write##w(t v, volatile void *a)                      \
	{ memcpy((void *)a, &v, sizeof(v)); mmio_record('w', sizeof(t), (void *)a, v); }
DEFINE_ACCESSORS(b, uint8_t)
DEFINE_ACCESSORS(w, uint16_t)
DEFINE_ACCESSORS(l, uint32_t)
DEFINE_ACCESSORS(q, uint64_t)
#define memcpy_toio(d, s, n) memcpy((void *)(d), (s), (n))
#define memcpy_fromio(d, s, n) memcpy((d), (const void *)(s), (n))
#define memset_io(d, v, n) memset((void *)(d), (v), (n))
#define READ_ONCE(x) (*(volatile __typeof(x) *)&(x))
#define WRITE_ONCE(x, v) (*(volatile __typeof(x) *)&(x) = (v))
#endif
