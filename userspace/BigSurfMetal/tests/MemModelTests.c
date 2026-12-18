#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include "../plugin/nvmtl_mem_model.h"

#define DISCRETE 2u   // VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU

int main(void) {
    {   // An integrated GPU makes a Managed buffer one host-visible allocation; a discrete one keeps the shadow.
        const nvmtl_mem_model i = nvmtl_mm_decide(NVMTL_MM_VK_INTEGRATED_GPU, NULL, NULL, NULL, "keepsyms=1 bigsurfxe=1");
        const nvmtl_mem_model d = nvmtl_mm_decide(DISCRETE, NULL, NULL, NULL, "keepsyms=1");
        assert(i.integrated && i.managed_single);
        assert(!d.integrated && !d.managed_single);
        assert(nvmtl_mm_buffer_hv(NVMTL_MM_MANAGED, &i) == 1 && nvmtl_mm_buffer_hv(NVMTL_MM_MANAGED, &d) == 0);
        // Shared and Private do not depend on the device.
        assert(nvmtl_mm_buffer_hv(NVMTL_MM_SHARED, &i) == 2 && nvmtl_mm_buffer_hv(NVMTL_MM_SHARED, &d) == 2);
        assert(nvmtl_mm_buffer_hv(2, &i) == 0 && nvmtl_mm_buffer_hv(2, &d) == 0);   // Private
        assert(nvmtl_mm_buffer_hv(3, &i) == 0);                                     // Memoryless
    }
    {   // NVMTL_MANAGED_SYSMEM keeps making Managed single on a discrete GPU, with any value.
        assert(nvmtl_mm_decide(DISCRETE, NULL, NULL, "", NULL).managed_single);
        assert(nvmtl_mm_decide(DISCRETE, NULL, NULL, "1", NULL).managed_single);
    }
    {   // The comparison switch: the environment or a whole boot-arg token brings the shadow back.
        assert(!nvmtl_mm_decide(NVMTL_MM_VK_INTEGRATED_GPU, "1", NULL, NULL, NULL).managed_single);
        assert(nvmtl_mm_decide(NVMTL_MM_VK_INTEGRATED_GPU, "0", NULL, NULL, NULL).managed_single);
        assert(!nvmtl_mm_decide(NVMTL_MM_VK_INTEGRATED_GPU, NULL, NULL, NULL, "a=1 bigsurf-metal-shadow=1 b=2").managed_single);
        assert(!nvmtl_mm_decide(NVMTL_MM_VK_INTEGRATED_GPU, NULL, NULL, NULL, "bigsurf-metal-shadow=1").managed_single);
        assert(nvmtl_mm_decide(NVMTL_MM_VK_INTEGRATED_GPU, NULL, NULL, NULL, "bigsurf-metal-shadow=10").managed_single);
        assert(nvmtl_mm_decide(NVMTL_MM_VK_INTEGRATED_GPU, NULL, NULL, NULL, "xbigsurf-metal-shadow=1").managed_single);
        assert(nvmtl_mm_decide(NVMTL_MM_VK_INTEGRATED_GPU, NULL, NULL, NULL, "bigsurf-metal-shadow=0").managed_single);
        // NVMTL_MANAGED_SYSMEM is the older switch and wins over the shadow request.
        assert(nvmtl_mm_decide(NVMTL_MM_VK_INTEGRATED_GPU, "1", NULL, "1", NULL).managed_single);
    }
    {   // hasUnifiedMemory: YES on an integrated GPU only; NVMTL_UNIFIED=0 or bigsurf-metal-unified=0 answer NO.
        assert(nvmtl_mm_decide(NVMTL_MM_VK_INTEGRATED_GPU, NULL, NULL, NULL, NULL).unified);
        assert(!nvmtl_mm_decide(DISCRETE, NULL, NULL, NULL, NULL).unified);
        assert(!nvmtl_mm_decide(DISCRETE, NULL, "1", NULL, NULL).unified);
        assert(!nvmtl_mm_decide(NVMTL_MM_VK_INTEGRATED_GPU, NULL, "0", NULL, NULL).unified);
        assert(nvmtl_mm_decide(NVMTL_MM_VK_INTEGRATED_GPU, NULL, "1", NULL, NULL).unified);
        assert(!nvmtl_mm_decide(NVMTL_MM_VK_INTEGRATED_GPU, NULL, NULL, NULL, "a=1 bigsurf-metal-unified=0").unified);
        assert(nvmtl_mm_decide(NVMTL_MM_VK_INTEGRATED_GPU, NULL, NULL, NULL, "bigsurf-metal-unified=00").unified);
        // The two switches are independent.
        const nvmtl_mem_model a = nvmtl_mm_decide(NVMTL_MM_VK_INTEGRATED_GPU, NULL, "0", NULL, NULL);
        const nvmtl_mem_model b = nvmtl_mm_decide(NVMTL_MM_VK_INTEGRATED_GPU, "1", NULL, NULL, NULL);
        assert(a.managed_single && !a.unified && !b.managed_single && b.unified);
    }
    {   // Spill with one heap: ANV on Lunar Lake (xe, no LLC): 0 DEVICE_LOCAL, 1 +HOST_VISIBLE|COHERENT, 2 +CACHED,
        // all in heap 0. A refused allocation goes to the first device-local type it allows, in the same heap.
        const uint32_t lnl[3] = { 0x1, 0x7, 0xf };
        int same = -1;
        assert(nvmtl_mm_spill_type(lnl, 3, 1, 0x7, &same) == 0 && same == 1);
        assert(nvmtl_mm_spill_type(lnl, 3, 1, 0x6, &same) == 1 && same == 1);   // an image that excludes type 0
        assert(nvmtl_mm_spill_type(lnl, 3, 1, 0x0, &same) == -1 && same == 0);
        // drirc fake_nonlocal_mem duplicates types without DEVICE_LOCAL in the one heap: still the same heap.
        const uint32_t fake[6] = { 0x0, 0x6, 0xe, 0x1, 0x7, 0xf };
        assert(nvmtl_mm_spill_type(fake, 6, 1, 0x3f, &same) == 3 && same == 1);
    }
    {   // Spill with more heaps: ANV on a discrete xe card (0 compressed DL, 1 DL, 2 HV|HC|CACHED in heap 1, 3 DL|HV|HC):
        // the first type without DEVICE_LOCAL, as before #117.
        const uint32_t dg[4] = { 0x1, 0x1, 0xe, 0x7 };
        int same = -1;
        assert(nvmtl_mm_spill_type(dg, 4, 2, 0xf, &same) == 2 && same == 0);
        assert(nvmtl_mm_spill_type(dg, 4, 3, 0xb, &same) == -1 && same == 0);   // no system type allowed: refused
        assert(nvmtl_mm_spill_type(dg, 4, 2, 0xf, NULL) == 2);
    }
    {   // Texture park: a Private render target always; a Shared or Managed one on unified memory only, so the comparison
        // switch (unified=0) and a discrete GPU keep the old Private-only park. Never a texture that is no render target.
        const nvmtl_mem_model u = nvmtl_mm_decide(NVMTL_MM_VK_INTEGRATED_GPU, NULL, NULL, NULL, NULL);
        const nvmtl_mem_model off = nvmtl_mm_decide(NVMTL_MM_VK_INTEGRATED_GPU, NULL, NULL, NULL, "bigsurf-metal-unified=0");
        const nvmtl_mem_model d = nvmtl_mm_decide(DISCRETE, NULL, NULL, NULL, NULL);
        const uint32_t rt = NVMTL_MM_USAGE_RT, rt_read = NVMTL_MM_USAGE_RT | 1u, read = 1u;
        assert(u.unified && !off.unified && !d.unified);
        assert(nvmtl_mm_tex_parkable(NVMTL_MM_PRIVATE, rt, &u) && nvmtl_mm_tex_parkable(NVMTL_MM_PRIVATE, rt_read, &off)
               && nvmtl_mm_tex_parkable(NVMTL_MM_PRIVATE, rt, &d));
        assert(nvmtl_mm_tex_parkable(NVMTL_MM_SHARED, rt_read, &u) && nvmtl_mm_tex_parkable(NVMTL_MM_MANAGED, rt, &u));
        assert(!nvmtl_mm_tex_parkable(NVMTL_MM_SHARED, rt, &off) && !nvmtl_mm_tex_parkable(NVMTL_MM_MANAGED, rt, &off));
        assert(!nvmtl_mm_tex_parkable(NVMTL_MM_SHARED, rt, &d));
        assert(!nvmtl_mm_tex_parkable(NVMTL_MM_PRIVATE, read, &u) && !nvmtl_mm_tex_parkable(NVMTL_MM_SHARED, read, &u));
        assert(!nvmtl_mm_tex_parkable(3u, rt, &u));   // Memoryless
        // Heap placement: Private in Private always; Shared in Shared on unified memory; mixed modes never.
        assert(nvmtl_mm_heap_tex_place(NVMTL_MM_PRIVATE, NVMTL_MM_PRIVATE, &u) && nvmtl_mm_heap_tex_place(NVMTL_MM_PRIVATE, NVMTL_MM_PRIVATE, &d));
        assert(nvmtl_mm_heap_tex_place(NVMTL_MM_SHARED, NVMTL_MM_SHARED, &u));
        assert(!nvmtl_mm_heap_tex_place(NVMTL_MM_SHARED, NVMTL_MM_SHARED, &off) && !nvmtl_mm_heap_tex_place(NVMTL_MM_SHARED, NVMTL_MM_SHARED, &d));
        assert(!nvmtl_mm_heap_tex_place(NVMTL_MM_SHARED, NVMTL_MM_PRIVATE, &u) && !nvmtl_mm_heap_tex_place(NVMTL_MM_PRIVATE, NVMTL_MM_SHARED, &u));
        assert(!nvmtl_mm_heap_tex_place(NVMTL_MM_MANAGED, NVMTL_MM_MANAGED, &u));   // Metal has no Managed heap
    }
    {   // Boot-arg tokens: a later whole match after a partial one is found; empty inputs match nothing.
        assert(nvmtl_mm_boot_has("x=10 x=1", "x=1"));
        assert(nvmtl_mm_boot_has("x=1\n", "x=1"));
        assert(!nvmtl_mm_boot_has("x=10", "x=1"));
        assert(!nvmtl_mm_boot_has(NULL, "x=1") && !nvmtl_mm_boot_has("x=1", "") && !nvmtl_mm_boot_has("", "x=1"));
    }
    {   // Working set and dedicated memory: unified takes the measured budget of the one heap and has no dedicated
        // memory; without unified (a discrete GPU, or bigsurf-metal-unified=0) the discrete figures come back.
        const nvmtl_mem_model u = nvmtl_mm_decide(NVMTL_MM_VK_INTEGRATED_GPU, NULL, NULL, NULL, "bigsurfxe=1");
        const nvmtl_mem_model off = nvmtl_mm_decide(NVMTL_MM_VK_INTEGRATED_GPU, NULL, NULL, NULL, "bigsurf-metal-unified=0");
        const nvmtl_mem_model d = nvmtl_mm_decide(DISCRETE, NULL, NULL, NULL, NULL);
        const uint64_t MB = 1ull << 20, heap = 16384 * MB, discrete = 10210 * MB;
        assert(nvmtl_mm_working_set(&u, heap, 14777 * MB, 1, discrete) == 14777 * MB);   // the Surface's budget, no reserves
        assert(nvmtl_mm_working_set(&u, heap, 0, 0, discrete) == heap / 10 * 7);          // unmeasured: 70 % of the heap
        assert(nvmtl_mm_working_set(&u, heap, heap * 2, 1, discrete) == heap);            // never above the heap
        assert(nvmtl_mm_working_set(&u, 1024 * MB, 512 * MB, 1, discrete) == 1024 * MB);  // never under 1 GB
        assert(nvmtl_mm_working_set(&off, heap, 14777 * MB, 1, discrete) == discrete);
        assert(nvmtl_mm_working_set(&d, heap, 14777 * MB, 1, discrete) == discrete);
        assert(nvmtl_mm_dedicated(&u, heap) == 0 && nvmtl_mm_dedicated(&off, heap) == heap && nvmtl_mm_dedicated(&d, heap) == heap);
    }
    {   // Xe2 compression (#716): an Intel integrated GPU asks for it; the switch and any other device do not.
        nvmtl_mem_model i = nvmtl_mm_decide(NVMTL_MM_VK_INTEGRATED_GPU, NULL, NULL, NULL, NULL);
        const nvmtl_mem_model d = nvmtl_mm_decide(DISCRETE, NULL, NULL, NULL, NULL);
        assert(!i.ccs);   // decided apart, with the vendor
        assert(nvmtl_mm_decide_ccs(&i, NVMTL_MM_VK_VENDOR_INTEL, NULL, NULL));
        assert(nvmtl_mm_decide_ccs(&i, NVMTL_MM_VK_VENDOR_INTEL, "1", "keepsyms=1 bigsurf-metal-ccs=1"));
        assert(!nvmtl_mm_decide_ccs(&i, NVMTL_MM_VK_VENDOR_INTEL, "0", NULL));
        assert(!nvmtl_mm_decide_ccs(&i, NVMTL_MM_VK_VENDOR_INTEL, NULL, "keepsyms=1 bigsurf-metal-ccs=0"));
        assert(nvmtl_mm_decide_ccs(&i, NVMTL_MM_VK_VENDOR_INTEL, NULL, "bigsurf-metal-ccs=00"));   // not the token
        assert(!nvmtl_mm_decide_ccs(&i, 0x10de, NULL, NULL));                                      // another vendor's layout
        assert(!nvmtl_mm_decide_ccs(&d, NVMTL_MM_VK_VENDOR_INTEL, NULL, NULL));
        // Which textures ask: a parkable single-sample render target without ShaderWrite, and only with ccs on.
        nvmtl_mem_model off = i;
        i.ccs = 1;
        assert(nvmtl_mm_tex_compressed(&i, 1, 0, 0));
        assert(!nvmtl_mm_tex_compressed(&i, 0, 0, 0));     // no render target, or a storage mode that is not parked
        assert(!nvmtl_mm_tex_compressed(&i, 1, 1, 0));     // multisample
        assert(!nvmtl_mm_tex_compressed(&i, 1, 0, 1));     // ShaderWrite
        assert(!nvmtl_mm_tex_compressed(&off, 1, 0, 0));
        // A Private render target is parkable and asks; a Private texture that is no render target does not.
        assert(nvmtl_mm_tex_compressed(&i, nvmtl_mm_tex_parkable(NVMTL_MM_PRIVATE, NVMTL_MM_USAGE_RT | 1u, &i), 0, 0));
        assert(!nvmtl_mm_tex_compressed(&i, nvmtl_mm_tex_parkable(NVMTL_MM_PRIVATE, 1u, &i), 0, 0));
    }
    {   // The image memory type. ANV on Lunar Lake with the compressed type (Mesa patch 9012), as bsxe-vkprobe prints
        // it over the xe shim: plain, compressed, host-visible, host-visible cached, then the dynamic-visible copies
        // of the three uncompressed ones. An image ANV can compress has bits 0xf, one it cannot 0xd.
        const uint32_t flags[7] = { 1, 1, 7, 15, 1, 7, 15 }, heaps[7] = { 0, 0, 0, 0, 0, 0, 0 };
        assert(nvmtl_mm_image_type(flags, heaps, 7, 0xf, 1) == 1);
        assert(nvmtl_mm_image_type(flags, heaps, 7, 0xf, 0) == 0);     // depth, multisample, ShaderWrite, unparked
        assert(nvmtl_mm_image_type(flags, heaps, 7, 0xd, 1) == 0);     // ANV left the compressed type out
        assert(nvmtl_mm_image_type(flags, heaps, 7, 0xc, 1) == 2);     // a host-transfer image: host-visible types only
        assert(nvmtl_mm_image_type(flags, heaps, 7, 0xc, 0) == 2);
        assert(nvmtl_mm_image_type(flags, heaps, 7, 0, 1) == -1);
        // ANV without the compressed type: the only other DEVICE_LOCAL-only type is the dynamic-visible copy at 3,
        // which an image's bits (0x7) never hold, so the image stays on plain memory.
        const uint32_t without[6] = { 1, 7, 15, 1, 7, 15 };
        assert(nvmtl_mm_image_type(without, heaps, 6, 0x7, 1) == 0);
        // A discrete card: device-local types in heap 0 and one in a second device-local heap is not the compressed
        // type of the first; system memory (no DEVICE_LOCAL) is never an image's own type here.
        const uint32_t card[4] = { 0, 1, 1, 6 }, card_heaps[4] = { 1, 0, 2, 1 };
        assert(nvmtl_mm_image_type(card, card_heaps, 4, 0xf, 1) == 1);
        assert(nvmtl_mm_image_type(card, card_heaps, 4, 0x9, 1) == -1);
    }
    return 0;
}
