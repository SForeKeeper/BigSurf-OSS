/*
 * #107 S0b: the LinuxKPI iosys_map macros (linux/iosys-map.h, with the build's fork edits applied by the runner)
 * driving xe's own DSB buffer accessors (xe/display/xe_dsb_buffer.c, pasted by the runner at ACTUAL_DSB_BUFFER)
 * over system memory and over an MMIO double. A DSB command word must reach the buffer exactly as written.
 */
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <linux/io.h>
#include <linux/iosys-map.h>

struct mmio_access mmio_log[64];
int mmio_count;

typedef uint32_t u32;
typedef uint64_t u64;
#define WARN_ON(x) assert(!(x))

struct xe_device { int l2_flushes; };
struct xe_tile { struct xe_device *xe; };
struct xe_bo { struct xe_tile *tile; struct iosys_map vmap; u32 ggtt; };
struct i915_vma { struct xe_bo *bo; };
struct intel_dsb_buffer { u32 *cmd_buf; struct i915_vma *vma; size_t buf_size; };
static void xe_device_l2_flush(struct xe_device *xe) { xe->l2_flushes++; }
static u32 xe_bo_ggtt_addr(struct xe_bo *bo) { return bo->ggtt; }

// ACTUAL_DSB_BUFFER

/* A struct the *_field forms address; `s` is the caller's own pointer (the temporary the pristine macro shadowed). */
struct pair { u32 a; u64 b; };

static int run(bool iomem)
{
	static u32 storage[16];
	struct xe_device xe = {0};
	struct xe_tile tile = {&xe};
	struct xe_bo bo = {&tile, {{0}}, 0x1000};
	struct i915_vma vma = {&bo};
	struct intel_dsb_buffer dsb = {storage, &vma, sizeof(storage)};

	memset(storage, 0xa5, sizeof(storage));
	bo.vmap.vaddr = storage;
	bo.vmap.is_iomem = iomem;
	mmio_count = 0;

	/* DSB opcodes as intel_dsb.c emits them: a register write is (value, opcode|reg) */
	intel_dsb_buffer_write(&dsb, 0, 0x12345678);
	intel_dsb_buffer_write(&dsb, 1, 0x01000000 | 0x70180);
	intel_dsb_buffer_write(&dsb, 7, 0);
	assert(storage[0] == 0x12345678 && storage[1] == 0x01070180 && storage[7] == 0);
	assert(intel_dsb_buffer_read(&dsb, 1) == 0x01070180);
	assert(xe.l2_flushes == 3);
	if (iomem) {
		assert(mmio_count == 4);
		assert(mmio_log[0].op == 'w' && mmio_log[0].width == 4 && mmio_log[0].addr == &storage[0] &&
		       mmio_log[0].value == 0x12345678);
		assert(mmio_log[3].op == 'r' && mmio_log[3].addr == &storage[1]);
	} else {
		assert(mmio_count == 0);
	}
	intel_dsb_buffer_memset(&dsb, 8, 0, 8 * sizeof(u32));
	assert(storage[8] == 0 && storage[15] == 0 && storage[7] == 0);
	assert(intel_dsb_buffer_ggtt_offset(&dsb) == 0x1000);

	/* arguments named like the macros' temporaries */
	{
		u32 val = 0xdeadbeef, addr = 0x0badf00d;
		struct pair p = {7, 9}, *s = &p;
		iosys_map_wr(&bo.vmap, 0, u32, val);
		iosys_map_wr(&bo.vmap, 4, u32, addr);
		iosys_map_wr(&bo.vmap, 8, u32, s->a);
		assert(storage[0] == 0xdeadbeef && storage[1] == 0x0badf00d && storage[2] == 7);
		struct iosys_map m = bo.vmap;
		iosys_map_wr_field(&m, 16, struct pair, b, s->b);
		assert(iosys_map_rd_field(&m, 16, struct pair, b) == 9);
	}
	return 0;
}

int main(void)
{
	run(false);
	run(true);
	printf("iosys map PASS\n");
	return 0;
}
