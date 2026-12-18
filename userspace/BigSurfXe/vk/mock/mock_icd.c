/*
 * Host mock Vulkan ICD for bsxe-vk. It exists so bsxe-vk's own logic (ICD
 * loading, object lifetimes, memory-type walk, flush/invalidate, barriers, readback, comparisons, exit codes)
 * runs on the build Mac before the xe noop shim and before hardware. It is never an oracle for GPU behaviour:
 * it executes the three known shaders, identified by their exact SPIR-V words, with C stand-ins, and
 * rasterizes with its own 8-subpixel-bit fixed-point edge functions.
 *
 * Memory types model an integrated GPU with one non-coherent type so bsxe-vk's flush and invalidate are tested
 * and one host-visible type buffers may not use (bsxe-vk must skip it, not fail). Non-coherent memory keeps a separate device copy, mapped pointers see only the host copy, and data moves only on
 * vkFlushMappedMemoryRanges / vkInvalidateMappedMemoryRanges.
 *
 * $BSXE_VK_MOCK, comma-separated: noop (record, signal, execute nothing: the noop drm-shim's behaviour), stale=T:L
 * (fill on memory type T leaves L cache lines unwritten), bigflip=I (corrupt out[I]), pixel=X:Y (corrupt one
 * pixel), timeout (fence waits return VK_TIMEOUT), lost (fence waits return VK_ERROR_DEVICE_LOST), nodevice.
 * On vkDestroyDevice and vkDestroyInstance it prints one "mock-icd:" line to stderr with live-object counts,
 * submits, missing host barriers and API misuse it detected.
 */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan_core.h>

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../shaders/big.comp.spv.h"
#include "../shaders/fill.comp.spv.h"
#include "../shaders/render.frag.spv.h"
#include "../shaders/render.vert.spv.h"

#define EXPORT __attribute__((visibility("default")))
#define LOADER_MAGIC 0x01CDC0DEu
#define MAX_BINDINGS 4u
#define MAX_SETS 4u
#define MAX_CMDBUFS 8u
#define SUBPIXEL 256

static struct {
    int noop, timeout, lost, nodevice;
    int stale_type, stale_lines;
    long bigflip;
    int pixel_x, pixel_y;
    long live_device, live_instance;
    long submits, missing_barrier, misuse;
} g = { .stale_type = -1, .bigflip = -1, .pixel_x = -1 };

static void misuse(const char *what)
{
    g.misuse++;
    fprintf(stderr, "mock-icd: misuse: %s\n", what);
}

static void parse_env(void)
{
    const char *env = getenv("BSXE_VK_MOCK");
    char buf[256];
    if (!env)
        return;
    snprintf(buf, sizeof(buf), "%s", env);
    for (char *tok = strtok(buf, ","); tok; tok = strtok(NULL, ",")) {
        if (strcmp(tok, "noop") == 0)
            g.noop = 1;
        else if (strcmp(tok, "timeout") == 0)
            g.timeout = 1;
        else if (strcmp(tok, "lost") == 0)
            g.lost = 1;
        else if (strcmp(tok, "nodevice") == 0)
            g.nodevice = 1;
        else if (sscanf(tok, "stale=%d:%d", &g.stale_type, &g.stale_lines) == 2)
            ;
        else if (sscanf(tok, "bigflip=%ld", &g.bigflip) == 1)
            ;
        else if (sscanf(tok, "pixel=%d:%d", &g.pixel_x, &g.pixel_y) == 2)
            ;
        else
            fprintf(stderr, "mock-icd: ignoring BSXE_VK_MOCK token %s\n", tok);
    }
}

/* ---- objects ------------------------------------------------------------------------------------------------ */

static const VkMemoryPropertyFlags TYPE_FLAGS[] = {
    VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
    VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
    VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT,
    VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
        VK_MEMORY_PROPERTY_HOST_CACHED_BIT,
};
#define TYPE_COUNT (sizeof(TYPE_FLAGS) / sizeof(TYPE_FLAGS[0]))
/* Type 3 backs images only, as ANV on LNL reports host-visible types that buffers may not use. */
#define BUFFER_TYPE_BITS 0x7u

enum shader_kind { SH_UNKNOWN, SH_FILL, SH_BIG, SH_VERT, SH_FRAG };

struct VkInstance_T {
    uintptr_t magic;
};
struct VkPhysicalDevice_T {
    uintptr_t magic;
};
struct VkQueue_T {
    uintptr_t magic;
};
struct VkDevice_T {
    uintptr_t magic;
    struct VkQueue_T queue;
};
struct VkDeviceMemory_T {
    uint32_t type;
    VkDeviceSize size;
    uint8_t *dev, *host; /* host == dev for coherent types */
    int mapped;
};
struct VkBuffer_T {
    VkDeviceSize size;
    struct VkDeviceMemory_T *mem;
    VkDeviceSize offset;
};
struct VkImage_T {
    uint32_t width, height;
    struct VkDeviceMemory_T *mem;
    VkDeviceSize offset;
};
struct VkImageView_T {
    struct VkImage_T *image;
};
struct VkShaderModule_T {
    enum shader_kind kind;
};
struct VkDescriptorSetLayout_T {
    uint32_t bindings;
};
struct VkPipelineLayout_T {
    int unused;
};
struct VkPipeline_T {
    int graphics;
    enum shader_kind compute;
    uint32_t stride;
};
struct VkDescriptorSet_T {
    struct VkBuffer_T *buffers[MAX_BINDINGS];
};
struct VkDescriptorPool_T {
    struct VkDescriptorSet_T *sets[MAX_SETS];
    uint32_t count, max;
};
struct VkRenderPass_T {
    int unused;
};
struct VkFramebuffer_T {
    struct VkImageView_T *view;
};
struct VkFence_T {
    int signaled;
};

enum op { OP_DISPATCH, OP_DRAW, OP_CLEAR, OP_COPY };
struct cmd {
    enum op op;
    struct VkPipeline_T *pipeline;
    struct VkDescriptorSet_T *set;
    struct VkBuffer_T *buffer;
    VkDeviceSize offset;
    struct VkImage_T *image;
    uint32_t count;
    float clear[4];
};
struct VkCommandBuffer_T {
    uintptr_t magic;
    struct cmd *cmds;
    size_t n, cap;
    struct VkPipeline_T *pipeline;
    struct VkDescriptorSet_T *set;
    struct VkBuffer_T *vertex;
    VkDeviceSize vertex_offset;
    struct VkFramebuffer_T *framebuffer;
    int host_write_pending, recording;
};
struct VkCommandPool_T {
    struct VkCommandBuffer_T *buffers[MAX_CMDBUFS];
    uint32_t count;
};

static void *obj(size_t size)
{
    void *p = calloc(1, size);
    if (p)
        g.live_device++;
    return p;
}

static void unobj(void *p)
{
    if (!p)
        return;
    g.live_device--;
    free(p);
}

#define NEW(ptr) ((ptr) = obj(sizeof(*(ptr))))

/* ---- instance and physical device -------------------------------------------------------------------------- */

static struct VkPhysicalDevice_T physical = { LOADER_MAGIC };

static VKAPI_ATTR VkResult VKAPI_CALL mock_vkEnumerateInstanceVersion(uint32_t *version)
{
    *version = VK_API_VERSION_1_2;
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_vkCreateInstance(const VkInstanceCreateInfo *info,
                                                            const VkAllocationCallbacks *alloc, VkInstance *out)
{
    (void)alloc;
    if (info->sType != VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO)
        misuse("vkCreateInstance sType");
    parse_env();
    struct VkInstance_T *inst = calloc(1, sizeof(*inst));
    if (!inst)
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    inst->magic = LOADER_MAGIC;
    g.live_instance++;
    *out = inst;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mock_vkDestroyInstance(VkInstance inst, const VkAllocationCallbacks *alloc)
{
    (void)alloc;
    if (!inst)
        return;
    free(inst);
    g.live_instance--;
    fprintf(stderr, "mock-icd: instance-destroyed live-instance=%ld live-device-objects=%ld submits=%ld "
                    "missing-host-barrier=%ld misuse=%ld\n",
            g.live_instance, g.live_device, g.submits, g.missing_barrier, g.misuse);
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_vkEnumeratePhysicalDevices(VkInstance inst, uint32_t *count,
                                                                      VkPhysicalDevice *out)
{
    (void)inst;
    uint32_t have = g.nodevice ? 0 : 1;
    if (!out) {
        *count = have;
        return VK_SUCCESS;
    }
    uint32_t n = *count < have ? *count : have;
    if (n)
        out[0] = &physical;
    *count = n;
    return n < have ? VK_INCOMPLETE : VK_SUCCESS;
}

static void fill_properties(VkPhysicalDeviceProperties *p)
{
    memset(p, 0, sizeof(*p));
    p->apiVersion = VK_API_VERSION_1_2;
    p->driverVersion = 1;
    p->deviceType = VK_PHYSICAL_DEVICE_TYPE_CPU;
    snprintf(p->deviceName, sizeof(p->deviceName), "BigSurfXe host mock ICD (not a GPU)");
    p->limits.maxComputeWorkGroupCount[0] = p->limits.maxComputeWorkGroupCount[1] =
        p->limits.maxComputeWorkGroupCount[2] = 65535;
    p->limits.maxComputeWorkGroupInvocations = 1024;
    p->limits.maxComputeWorkGroupSize[0] = p->limits.maxComputeWorkGroupSize[1] = 1024;
    p->limits.maxComputeWorkGroupSize[2] = 64;
    p->limits.maxComputeSharedMemorySize = 65536;
    p->limits.maxStorageBufferRange = UINT32_MAX;
    p->limits.minMemoryMapAlignment = 64;
    p->limits.nonCoherentAtomSize = 64;
    p->limits.maxImageDimension2D = 16384;
    p->limits.subPixelPrecisionBits = 8;
}

static VKAPI_ATTR void VKAPI_CALL mock_vkGetPhysicalDeviceProperties(VkPhysicalDevice pd,
                                                                     VkPhysicalDeviceProperties *p)
{
    (void)pd;
    fill_properties(p);
}

static VKAPI_ATTR void VKAPI_CALL mock_vkGetPhysicalDeviceProperties2(VkPhysicalDevice pd,
                                                                      VkPhysicalDeviceProperties2 *p)
{
    (void)pd;
    fill_properties(&p->properties);
    for (VkBaseOutStructure *s = p->pNext; s; s = s->pNext)
        if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES) {
            VkPhysicalDeviceDriverProperties *d = (VkPhysicalDeviceDriverProperties *)s;
            d->driverID = (VkDriverId)0;
            snprintf(d->driverName, sizeof(d->driverName), "bsxe-vk mock");
            snprintf(d->driverInfo, sizeof(d->driverInfo), "host stand-in, executes nothing on a GPU");
        }
}

static VKAPI_ATTR void VKAPI_CALL mock_vkGetPhysicalDeviceMemoryProperties(VkPhysicalDevice pd,
                                                                           VkPhysicalDeviceMemoryProperties *m)
{
    (void)pd;
    memset(m, 0, sizeof(*m));
    m->memoryTypeCount = TYPE_COUNT;
    for (uint32_t t = 0; t < TYPE_COUNT; t++)
        m->memoryTypes[t] = (VkMemoryType){ TYPE_FLAGS[t], 0 };
    m->memoryHeapCount = 1;
    m->memoryHeaps[0] = (VkMemoryHeap){ 1ull << 30, VK_MEMORY_HEAP_DEVICE_LOCAL_BIT };
}

static VKAPI_ATTR void VKAPI_CALL mock_vkGetPhysicalDeviceQueueFamilyProperties(VkPhysicalDevice pd, uint32_t *count,
                                                                                VkQueueFamilyProperties *out)
{
    (void)pd;
    if (!out) {
        *count = 1;
        return;
    }
    if (*count >= 1) {
        out[0] = (VkQueueFamilyProperties){ .queueFlags = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT |
                                                          VK_QUEUE_TRANSFER_BIT,
                                            .queueCount = 1, .timestampValidBits = 64,
                                            .minImageTransferGranularity = { 1, 1, 1 } };
        *count = 1;
    }
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_vkCreateDevice(VkPhysicalDevice pd, const VkDeviceCreateInfo *info,
                                                          const VkAllocationCallbacks *alloc, VkDevice *out)
{
    (void)pd;
    (void)alloc;
    if (info->queueCreateInfoCount != 1 || info->pQueueCreateInfos[0].queueFamilyIndex != 0)
        misuse("vkCreateDevice queues");
    struct VkDevice_T *d = calloc(1, sizeof(*d));
    if (!d)
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    d->magic = d->queue.magic = LOADER_MAGIC;
    g.live_device = 0;
    *out = d;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mock_vkDestroyDevice(VkDevice d, const VkAllocationCallbacks *alloc)
{
    (void)alloc;
    if (!d)
        return;
    free(d);
    fprintf(stderr, "mock-icd: device-destroyed live-device-objects=%ld\n", g.live_device);
}

static VKAPI_ATTR void VKAPI_CALL mock_vkGetDeviceQueue(VkDevice d, uint32_t family, uint32_t index, VkQueue *q)
{
    if (family != 0 || index != 0)
        misuse("vkGetDeviceQueue index");
    *q = &d->queue;
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_vkDeviceWaitIdle(VkDevice d)
{
    (void)d;
    return g.lost ? VK_ERROR_DEVICE_LOST : VK_SUCCESS;
}

/* ---- memory, buffers, images ------------------------------------------------------------------------------- */

static int host_visible(uint32_t type)
{
    return (TYPE_FLAGS[type] & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0;
}

static int is_coherent(uint32_t type)
{
    return (TYPE_FLAGS[type] & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_vkAllocateMemory(VkDevice d, const VkMemoryAllocateInfo *info,
                                                            const VkAllocationCallbacks *alloc, VkDeviceMemory *out)
{
    (void)d;
    (void)alloc;
    if (info->memoryTypeIndex >= TYPE_COUNT || info->allocationSize == 0 || info->allocationSize > (1ull << 30)) {
        misuse("vkAllocateMemory type or size");
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    struct VkDeviceMemory_T *m;
    if (!NEW(m))
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    m->type = info->memoryTypeIndex;
    m->size = info->allocationSize;
    m->dev = calloc(1, (size_t)m->size);
    m->host = is_coherent(m->type) ? m->dev : calloc(1, (size_t)m->size);
    if (!m->dev || !m->host) {
        if (m->host != m->dev)
            free(m->host);
        free(m->dev);
        unobj(m);
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    *out = m;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mock_vkFreeMemory(VkDevice d, VkDeviceMemory m, const VkAllocationCallbacks *alloc)
{
    (void)d;
    (void)alloc;
    if (!m)
        return;
    if (m->host != m->dev)
        free(m->host);
    free(m->dev);
    unobj(m);
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_vkMapMemory(VkDevice d, VkDeviceMemory m, VkDeviceSize offset,
                                                       VkDeviceSize size, VkMemoryMapFlags flags, void **out)
{
    (void)d;
    (void)size;
    (void)flags;
    if (!host_visible(m->type) || m->mapped || offset >= m->size) {
        misuse("vkMapMemory");
        return VK_ERROR_MEMORY_MAP_FAILED;
    }
    m->mapped = 1;
    *out = m->host + offset;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mock_vkUnmapMemory(VkDevice d, VkDeviceMemory m)
{
    (void)d;
    if (!m->mapped)
        misuse("vkUnmapMemory of unmapped memory");
    m->mapped = 0;
}

static VkResult move_ranges(uint32_t count, const VkMappedMemoryRange *ranges, int to_device)
{
    for (uint32_t i = 0; i < count; i++) {
        struct VkDeviceMemory_T *m = ranges[i].memory;
        VkDeviceSize size = ranges[i].size == VK_WHOLE_SIZE ? m->size - ranges[i].offset : ranges[i].size;
        if (!m->mapped || ranges[i].offset + size > m->size) {
            misuse("mapped memory range");
            continue;
        }
        if (m->host == m->dev)
            continue;
        if (to_device)
            memcpy(m->dev + ranges[i].offset, m->host + ranges[i].offset, (size_t)size);
        else
            memcpy(m->host + ranges[i].offset, m->dev + ranges[i].offset, (size_t)size);
    }
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_vkFlushMappedMemoryRanges(VkDevice d, uint32_t n,
                                                                     const VkMappedMemoryRange *r)
{
    (void)d;
    return move_ranges(n, r, 1);
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_vkInvalidateMappedMemoryRanges(VkDevice d, uint32_t n,
                                                                          const VkMappedMemoryRange *r)
{
    (void)d;
    return move_ranges(n, r, 0);
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_vkCreateBuffer(VkDevice d, const VkBufferCreateInfo *info,
                                                          const VkAllocationCallbacks *alloc, VkBuffer *out)
{
    (void)d;
    (void)alloc;
    struct VkBuffer_T *b;
    if (info->size == 0)
        misuse("vkCreateBuffer size 0");
    if (!NEW(b))
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    b->size = info->size;
    *out = b;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mock_vkDestroyBuffer(VkDevice d, VkBuffer b, const VkAllocationCallbacks *alloc)
{
    (void)d;
    (void)alloc;
    unobj(b);
}

static VKAPI_ATTR void VKAPI_CALL mock_vkGetBufferMemoryRequirements(VkDevice d, VkBuffer b, VkMemoryRequirements *r)
{
    (void)d;
    r->size = (b->size + 63) & ~(VkDeviceSize)63;
    r->alignment = 64;
    r->memoryTypeBits = BUFFER_TYPE_BITS;
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_vkBindBufferMemory(VkDevice d, VkBuffer b, VkDeviceMemory m,
                                                              VkDeviceSize offset)
{
    (void)d;
    if (b->mem || offset + b->size > m->size)
        misuse("vkBindBufferMemory");
    b->mem = m;
    b->offset = offset;
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_vkCreateImage(VkDevice d, const VkImageCreateInfo *info,
                                                         const VkAllocationCallbacks *alloc, VkImage *out)
{
    (void)d;
    (void)alloc;
    if (info->format != VK_FORMAT_R8G8B8A8_UNORM || info->imageType != VK_IMAGE_TYPE_2D ||
        info->samples != VK_SAMPLE_COUNT_1_BIT)
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
    struct VkImage_T *i;
    if (!NEW(i))
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    i->width = info->extent.width;
    i->height = info->extent.height;
    *out = i;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mock_vkDestroyImage(VkDevice d, VkImage i, const VkAllocationCallbacks *alloc)
{
    (void)d;
    (void)alloc;
    unobj(i);
}

static VKAPI_ATTR void VKAPI_CALL mock_vkGetImageMemoryRequirements(VkDevice d, VkImage i, VkMemoryRequirements *r)
{
    (void)d;
    r->size = (VkDeviceSize)i->width * i->height * 4u;
    r->alignment = 4096;
    r->memoryTypeBits = (1u << TYPE_COUNT) - 1;
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_vkBindImageMemory(VkDevice d, VkImage i, VkDeviceMemory m,
                                                             VkDeviceSize offset)
{
    (void)d;
    if (i->mem || offset + (VkDeviceSize)i->width * i->height * 4u > m->size)
        misuse("vkBindImageMemory");
    i->mem = m;
    i->offset = offset;
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_vkCreateImageView(VkDevice d, const VkImageViewCreateInfo *info,
                                                             const VkAllocationCallbacks *alloc, VkImageView *out)
{
    (void)d;
    (void)alloc;
    struct VkImageView_T *v;
    if (!NEW(v))
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    v->image = info->image;
    *out = v;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mock_vkDestroyImageView(VkDevice d, VkImageView v,
                                                          const VkAllocationCallbacks *alloc)
{
    (void)d;
    (void)alloc;
    unobj(v);
}

/* ---- shaders, pipelines, descriptors ----------------------------------------------------------------------- */

static enum shader_kind classify(const uint32_t *code, size_t size)
{
    static const struct {
        const uint32_t *words;
        size_t size;
        enum shader_kind kind;
    } known[] = {
        { bsxe_spv_fill, sizeof(bsxe_spv_fill), SH_FILL },
        { bsxe_spv_big, sizeof(bsxe_spv_big), SH_BIG },
        { bsxe_spv_render_vert, sizeof(bsxe_spv_render_vert), SH_VERT },
        { bsxe_spv_render_frag, sizeof(bsxe_spv_render_frag), SH_FRAG },
    };
    for (size_t i = 0; i < sizeof(known) / sizeof(known[0]); i++)
        if (size == known[i].size && memcmp(code, known[i].words, size) == 0)
            return known[i].kind;
    return SH_UNKNOWN;
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_vkCreateShaderModule(VkDevice d, const VkShaderModuleCreateInfo *info,
                                                                const VkAllocationCallbacks *alloc,
                                                                VkShaderModule *out)
{
    (void)d;
    (void)alloc;
    if (info->codeSize % 4 || info->codeSize < 20 || info->pCode[0] != 0x07230203u) {
        misuse("vkCreateShaderModule: not SPIR-V");
        return VK_ERROR_INVALID_SHADER_NV;
    }
    struct VkShaderModule_T *m;
    if (!NEW(m))
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    m->kind = classify(info->pCode, info->codeSize);
    *out = m;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mock_vkDestroyShaderModule(VkDevice d, VkShaderModule m,
                                                             const VkAllocationCallbacks *alloc)
{
    (void)d;
    (void)alloc;
    unobj(m);
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_vkCreateDescriptorSetLayout(VkDevice d,
                                                                       const VkDescriptorSetLayoutCreateInfo *info,
                                                                       const VkAllocationCallbacks *alloc,
                                                                       VkDescriptorSetLayout *out)
{
    (void)d;
    (void)alloc;
    if (info->bindingCount > MAX_BINDINGS)
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    struct VkDescriptorSetLayout_T *l;
    if (!NEW(l))
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    l->bindings = info->bindingCount;
    *out = l;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mock_vkDestroyDescriptorSetLayout(VkDevice d, VkDescriptorSetLayout l,
                                                                    const VkAllocationCallbacks *alloc)
{
    (void)d;
    (void)alloc;
    unobj(l);
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_vkCreatePipelineLayout(VkDevice d, const VkPipelineLayoutCreateInfo *info,
                                                                  const VkAllocationCallbacks *alloc,
                                                                  VkPipelineLayout *out)
{
    (void)d;
    (void)info;
    (void)alloc;
    struct VkPipelineLayout_T *l;
    if (!NEW(l))
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    *out = l;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mock_vkDestroyPipelineLayout(VkDevice d, VkPipelineLayout l,
                                                               const VkAllocationCallbacks *alloc)
{
    (void)d;
    (void)alloc;
    unobj(l);
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_vkCreateComputePipelines(VkDevice d, VkPipelineCache cache, uint32_t n,
                                                                    const VkComputePipelineCreateInfo *info,
                                                                    const VkAllocationCallbacks *alloc,
                                                                    VkPipeline *out)
{
    (void)d;
    (void)cache;
    (void)alloc;
    for (uint32_t i = 0; i < n; i++) {
        struct VkPipeline_T *p;
        if (!NEW(p))
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        p->compute = info[i].stage.module->kind;
        if (p->compute != SH_FILL && p->compute != SH_BIG)
            misuse("compute pipeline with an unknown shader");
        if (strcmp(info[i].stage.pName, "main") != 0)
            misuse("compute entry point");
        out[i] = p;
    }
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_vkCreateGraphicsPipelines(VkDevice d, VkPipelineCache cache, uint32_t n,
                                                                     const VkGraphicsPipelineCreateInfo *info,
                                                                     const VkAllocationCallbacks *alloc,
                                                                     VkPipeline *out)
{
    (void)d;
    (void)cache;
    (void)alloc;
    for (uint32_t i = 0; i < n; i++) {
        const VkGraphicsPipelineCreateInfo *gi = &info[i];
        struct VkPipeline_T *p;
        if (!NEW(p))
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        p->graphics = 1;
        if (gi->stageCount != 2 || gi->pStages[0].module->kind != SH_VERT || gi->pStages[1].module->kind != SH_FRAG)
            misuse("graphics pipeline stages");
        const VkPipelineVertexInputStateCreateInfo *vi = gi->pVertexInputState;
        if (!vi || vi->vertexBindingDescriptionCount != 1 || vi->vertexAttributeDescriptionCount != 2 ||
            vi->pVertexAttributeDescriptions[0].format != VK_FORMAT_R32G32_SFLOAT ||
            vi->pVertexAttributeDescriptions[0].offset != 0 ||
            vi->pVertexAttributeDescriptions[1].format != VK_FORMAT_R32G32B32A32_SFLOAT ||
            vi->pVertexAttributeDescriptions[1].offset != 8)
            misuse("vertex input layout");
        else
            p->stride = vi->pVertexBindingDescriptions[0].stride;
        if (gi->pInputAssemblyState->topology != VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST ||
            gi->pRasterizationState->cullMode != VK_CULL_MODE_NONE ||
            gi->pRasterizationState->polygonMode != VK_POLYGON_MODE_FILL ||
            gi->pMultisampleState->rasterizationSamples != VK_SAMPLE_COUNT_1_BIT ||
            gi->pColorBlendState->pAttachments[0].blendEnable)
            misuse("fixed-function state the mock does not model");
        out[i] = p;
    }
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mock_vkDestroyPipeline(VkDevice d, VkPipeline p, const VkAllocationCallbacks *alloc)
{
    (void)d;
    (void)alloc;
    unobj(p);
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_vkCreateDescriptorPool(VkDevice d, const VkDescriptorPoolCreateInfo *info,
                                                                  const VkAllocationCallbacks *alloc,
                                                                  VkDescriptorPool *out)
{
    (void)d;
    (void)alloc;
    struct VkDescriptorPool_T *p;
    if (!NEW(p))
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    p->max = info->maxSets < MAX_SETS ? info->maxSets : MAX_SETS;
    *out = p;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mock_vkDestroyDescriptorPool(VkDevice d, VkDescriptorPool p,
                                                               const VkAllocationCallbacks *alloc)
{
    (void)d;
    (void)alloc;
    if (!p)
        return;
    for (uint32_t i = 0; i < p->count; i++)
        unobj(p->sets[i]);
    unobj(p);
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_vkAllocateDescriptorSets(VkDevice d,
                                                                    const VkDescriptorSetAllocateInfo *info,
                                                                    VkDescriptorSet *out)
{
    (void)d;
    struct VkDescriptorPool_T *p = info->descriptorPool;
    for (uint32_t i = 0; i < info->descriptorSetCount; i++) {
        if (p->count >= p->max)
            return VK_ERROR_OUT_OF_POOL_MEMORY;
        struct VkDescriptorSet_T *s;
        if (!NEW(s))
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        p->sets[p->count++] = s;
        out[i] = s;
    }
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mock_vkUpdateDescriptorSets(VkDevice d, uint32_t n, const VkWriteDescriptorSet *w,
                                                              uint32_t ncopy, const VkCopyDescriptorSet *c)
{
    (void)d;
    (void)c;
    if (ncopy)
        misuse("descriptor copies");
    for (uint32_t i = 0; i < n; i++) {
        if (w[i].descriptorType != VK_DESCRIPTOR_TYPE_STORAGE_BUFFER || w[i].dstBinding >= MAX_BINDINGS ||
            w[i].descriptorCount != 1 || w[i].pBufferInfo[0].offset != 0) {
            misuse("descriptor write");
            continue;
        }
        w[i].dstSet->buffers[w[i].dstBinding] = w[i].pBufferInfo[0].buffer;
    }
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_vkCreateRenderPass(VkDevice d, const VkRenderPassCreateInfo *info,
                                                              const VkAllocationCallbacks *alloc, VkRenderPass *out)
{
    (void)d;
    (void)alloc;
    if (info->attachmentCount != 1 || info->pAttachments[0].loadOp != VK_ATTACHMENT_LOAD_OP_CLEAR ||
        info->pAttachments[0].storeOp != VK_ATTACHMENT_STORE_OP_STORE ||
        info->pAttachments[0].finalLayout != VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL)
        misuse("render pass shape");
    struct VkRenderPass_T *r;
    if (!NEW(r))
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    *out = r;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mock_vkDestroyRenderPass(VkDevice d, VkRenderPass r,
                                                           const VkAllocationCallbacks *alloc)
{
    (void)d;
    (void)alloc;
    unobj(r);
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_vkCreateFramebuffer(VkDevice d, const VkFramebufferCreateInfo *info,
                                                               const VkAllocationCallbacks *alloc,
                                                               VkFramebuffer *out)
{
    (void)d;
    (void)alloc;
    struct VkFramebuffer_T *f;
    if (!NEW(f))
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    f->view = info->pAttachments[0];
    *out = f;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mock_vkDestroyFramebuffer(VkDevice d, VkFramebuffer f,
                                                            const VkAllocationCallbacks *alloc)
{
    (void)d;
    (void)alloc;
    unobj(f);
}

/* ---- command buffers --------------------------------------------------------------------------------------- */

static VKAPI_ATTR VkResult VKAPI_CALL mock_vkCreateCommandPool(VkDevice d, const VkCommandPoolCreateInfo *info,
                                                               const VkAllocationCallbacks *alloc,
                                                               VkCommandPool *out)
{
    (void)d;
    (void)info;
    (void)alloc;
    struct VkCommandPool_T *p;
    if (!NEW(p))
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    *out = p;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mock_vkDestroyCommandPool(VkDevice d, VkCommandPool p,
                                                            const VkAllocationCallbacks *alloc)
{
    (void)d;
    (void)alloc;
    if (!p)
        return;
    for (uint32_t i = 0; i < p->count; i++) {
        free(p->buffers[i]->cmds);
        unobj(p->buffers[i]);
    }
    unobj(p);
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_vkAllocateCommandBuffers(VkDevice d,
                                                                    const VkCommandBufferAllocateInfo *info,
                                                                    VkCommandBuffer *out)
{
    (void)d;
    struct VkCommandPool_T *p = info->commandPool;
    for (uint32_t i = 0; i < info->commandBufferCount; i++) {
        struct VkCommandBuffer_T *c;
        if (p->count >= MAX_CMDBUFS || !NEW(c))
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        c->magic = LOADER_MAGIC;
        p->buffers[p->count++] = c;
        out[i] = c;
    }
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_vkBeginCommandBuffer(VkCommandBuffer c, const VkCommandBufferBeginInfo *b)
{
    (void)b;
    c->n = 0;
    c->recording = 1;
    c->host_write_pending = 0;
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_vkEndCommandBuffer(VkCommandBuffer c)
{
    if (!c->recording)
        misuse("vkEndCommandBuffer while not recording");
    c->recording = 0;
    return VK_SUCCESS;
}

static void push(struct VkCommandBuffer_T *c, struct cmd cmd)
{
    if (!c->recording)
        misuse("command outside recording");
    if (c->n == c->cap) {
        size_t cap = c->cap ? c->cap * 2 : 8;
        struct cmd *p = realloc(c->cmds, cap * sizeof(*p));
        if (!p) {
            misuse("out of memory recording");
            return;
        }
        c->cmds = p;
        c->cap = cap;
    }
    c->cmds[c->n++] = cmd;
}

static VKAPI_ATTR void VKAPI_CALL mock_vkCmdBindPipeline(VkCommandBuffer c, VkPipelineBindPoint bp, VkPipeline p)
{
    if ((bp == VK_PIPELINE_BIND_POINT_GRAPHICS) != (p->graphics != 0))
        misuse("pipeline bind point");
    c->pipeline = p;
}

static VKAPI_ATTR void VKAPI_CALL mock_vkCmdBindDescriptorSets(VkCommandBuffer c, VkPipelineBindPoint bp,
                                                               VkPipelineLayout l, uint32_t first, uint32_t n,
                                                               const VkDescriptorSet *sets, uint32_t ndyn,
                                                               const uint32_t *dyn)
{
    (void)bp;
    (void)l;
    (void)dyn;
    if (first != 0 || n != 1 || ndyn != 0)
        misuse("descriptor set binding");
    c->set = sets[0];
}

static VKAPI_ATTR void VKAPI_CALL mock_vkCmdDispatch(VkCommandBuffer c, uint32_t x, uint32_t y, uint32_t z)
{
    if (!c->pipeline || c->pipeline->graphics || !c->set || y != 1 || z != 1)
        misuse("dispatch state");
    push(c, (struct cmd){ .op = OP_DISPATCH, .pipeline = c->pipeline, .set = c->set, .count = x });
    c->host_write_pending = 1;
}

static VKAPI_ATTR void VKAPI_CALL mock_vkCmdPipelineBarrier(VkCommandBuffer c, VkPipelineStageFlags src,
                                                            VkPipelineStageFlags dst, VkDependencyFlags flags,
                                                            uint32_t nmem, const VkMemoryBarrier *mem, uint32_t nbuf,
                                                            const VkBufferMemoryBarrier *buf, uint32_t nimg,
                                                            const VkImageMemoryBarrier *img)
{
    (void)src;
    (void)flags;
    (void)img;
    (void)nimg;
    int host = 0;
    for (uint32_t i = 0; i < nmem; i++)
        host |= (mem[i].dstAccessMask & VK_ACCESS_HOST_READ_BIT) != 0;
    for (uint32_t i = 0; i < nbuf; i++)
        host |= (buf[i].dstAccessMask & VK_ACCESS_HOST_READ_BIT) != 0;
    if (host && (dst & VK_PIPELINE_STAGE_HOST_BIT))
        c->host_write_pending = 0;
}

static VKAPI_ATTR void VKAPI_CALL mock_vkCmdBeginRenderPass(VkCommandBuffer c, const VkRenderPassBeginInfo *b,
                                                            VkSubpassContents contents)
{
    (void)contents;
    c->framebuffer = b->framebuffer;
    struct cmd cmd = { .op = OP_CLEAR, .image = b->framebuffer->view->image };
    if (b->clearValueCount != 1)
        misuse("clear value count");
    else
        memcpy(cmd.clear, b->pClearValues[0].color.float32, sizeof(cmd.clear));
    push(c, cmd);
}

static VKAPI_ATTR void VKAPI_CALL mock_vkCmdEndRenderPass(VkCommandBuffer c)
{
    c->framebuffer = NULL;
}

static VKAPI_ATTR void VKAPI_CALL mock_vkCmdBindVertexBuffers(VkCommandBuffer c, uint32_t first, uint32_t n,
                                                              const VkBuffer *b, const VkDeviceSize *off)
{
    if (first != 0 || n != 1)
        misuse("vertex buffer binding");
    c->vertex = b[0];
    c->vertex_offset = off[0];
}

static VKAPI_ATTR void VKAPI_CALL mock_vkCmdDraw(VkCommandBuffer c, uint32_t vertices, uint32_t instances,
                                                 uint32_t first_vertex, uint32_t first_instance)
{
    if (!c->framebuffer || !c->pipeline || !c->pipeline->graphics || !c->vertex || instances != 1 ||
        first_vertex != 0 || first_instance != 0 || vertices % 3)
        misuse("draw state");
    push(c, (struct cmd){ .op = OP_DRAW, .pipeline = c->pipeline, .buffer = c->vertex, .offset = c->vertex_offset,
                          .image = c->framebuffer->view->image, .count = vertices });
}

static VKAPI_ATTR void VKAPI_CALL mock_vkCmdCopyImageToBuffer(VkCommandBuffer c, VkImage i, VkImageLayout layout,
                                                              VkBuffer b, uint32_t n, const VkBufferImageCopy *r)
{
    if (c->framebuffer || layout != VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL || n != 1 || r[0].bufferRowLength != 0 ||
        r[0].imageOffset.x || r[0].imageOffset.y || r[0].imageExtent.width != i->width ||
        r[0].imageExtent.height != i->height || r[0].bufferOffset + (VkDeviceSize)i->width * i->height * 4u > b->size)
        misuse("copy image to buffer");
    push(c, (struct cmd){ .op = OP_COPY, .image = i, .buffer = b, .offset = r[0].bufferOffset });
    c->host_write_pending = 1;
}

/* ---- execution --------------------------------------------------------------------------------------------- */

static uint32_t *words(struct VkBuffer_T *b)
{
    return (uint32_t *)(void *)(b->mem->dev + b->offset);
}

static void run_fill(const struct cmd *cmd)
{
    struct VkBuffer_T *b = cmd->set->buffers[0];
    uint32_t n = cmd->count * 64u;
    if (!b || (VkDeviceSize)n * 4u > b->size) {
        misuse("fill binding");
        return;
    }
    uint32_t *v = words(b);
    int stale = (int)b->mem->type == g.stale_type ? g.stale_lines : 0;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t line = i / 16u;
        if (stale > 0 && line % 7u == 0 && line / 7u < (uint32_t)stale)
            continue; /* injected stale line: the CPU's memset value stays */
        v[i] = i * 3u + 7u;
    }
}

static void run_big(const struct cmd *cmd)
{
    struct VkBuffer_T **b = cmd->set->buffers;
    uint32_t n = cmd->count * 256u;
    for (unsigned i = 0; i < 3; i++)
        if (!b[i] || (VkDeviceSize)n * 4u > b[i]->size) {
            misuse("big binding");
            return;
        }
    if (!b[3] || b[3]->size < 4) {
        misuse("big sum binding");
        return;
    }
    const uint32_t *a = words(b[0]), *bb = words(b[1]);
    uint32_t *o = words(b[2]), *sum = words(b[3]);
    for (uint32_t i = 0; i < n; i++) {
        o[i] = (a[i] * 2654435761u) ^ bb[i];
        *sum += o[i];
    }
    if (g.bigflip >= 0 && (uint32_t)g.bigflip < n)
        o[g.bigflip] ^= 1u;
}

static uint8_t *texel(struct VkImage_T *img, uint32_t x, uint32_t y)
{
    return img->mem->dev + img->offset + 4u * ((size_t)y * img->width + x);
}

static uint8_t unorm8(float v)
{
    v = v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v;
    return (uint8_t)lrintf(v * 255.0f);
}

static void run_clear(const struct cmd *cmd)
{
    uint8_t c[4];
    for (unsigned i = 0; i < 4; i++)
        c[i] = unorm8(cmd->clear[i]);
    for (uint32_t y = 0; y < cmd->image->height; y++)
        for (uint32_t x = 0; x < cmd->image->width; x++)
            memcpy(texel(cmd->image, x, y), c, 4);
}

/* Edge function in 1/SUBPIXEL px fixed point; ties go to edges with dy > 0, or dy == 0 and dx < 0 (consistent
 * for both orientations of a shared edge, so a centre on the rectangle's diagonal is filled exactly once). */
static int inside(const int64_t a[2], const int64_t b[2], int64_t px, int64_t py)
{
    int64_t dx = b[0] - a[0], dy = b[1] - a[1];
    int64_t e = dx * (py - a[1]) - dy * (px - a[0]);
    return e > 0 || (e == 0 && (dy > 0 || (dy == 0 && dx < 0)));
}

static void run_draw(const struct cmd *cmd)
{
    struct VkImage_T *img = cmd->image;
    uint32_t stride = cmd->pipeline->stride;
    if (stride < 24 || cmd->offset + (VkDeviceSize)cmd->count * stride > cmd->buffer->size) {
        misuse("vertex buffer range");
        return;
    }
    const uint8_t *base = cmd->buffer->mem->dev + cmd->buffer->offset + cmd->offset;
    for (uint32_t t = 0; t + 3 <= cmd->count; t += 3) {
        int64_t v[3][2];
        float color[4];
        for (unsigned k = 0; k < 3; k++) {
            float f[6];
            memcpy(f, base + (size_t)(t + k) * stride, sizeof(f));
            for (unsigned axis = 0; axis < 2; axis++) {
                float ndc = f[axis] / 128.0f - 1.0f;                        /* render.vert */
                float fb = (ndc + 1.0f) * 0.5f * (axis ? (float)img->height : (float)img->width); /* viewport */
                v[k][axis] = (int64_t)llrintf(fb * SUBPIXEL);
            }
            if (k == 0)
                memcpy(color, f + 2, sizeof(color)); /* flat: provoking vertex is the first */
        }
        int64_t area = (v[1][0] - v[0][0]) * (v[2][1] - v[0][1]) - (v[1][1] - v[0][1]) * (v[2][0] - v[0][0]);
        if (area == 0)
            continue;
        if (area < 0) {
            int64_t tmp[2] = { v[1][0], v[1][1] };
            v[1][0] = v[2][0];
            v[1][1] = v[2][1];
            v[2][0] = tmp[0];
            v[2][1] = tmp[1];
        }
        uint8_t c[4];
        for (unsigned i = 0; i < 4; i++)
            c[i] = unorm8(color[i]);
        for (uint32_t y = 0; y < img->height; y++)
            for (uint32_t x = 0; x < img->width; x++) {
                int64_t px = (int64_t)x * SUBPIXEL + SUBPIXEL / 2, py = (int64_t)y * SUBPIXEL + SUBPIXEL / 2;
                if (inside(v[0], v[1], px, py) && inside(v[1], v[2], px, py) && inside(v[2], v[0], px, py))
                    memcpy(texel(img, x, y), c, 4);
            }
    }
    if (g.pixel_x >= 0 && (uint32_t)g.pixel_x < img->width && g.pixel_y >= 0 && (uint32_t)g.pixel_y < img->height)
        texel(img, (uint32_t)g.pixel_x, (uint32_t)g.pixel_y)[0] ^= 0x80;
}

static void run_copy(const struct cmd *cmd)
{
    struct VkImage_T *img = cmd->image;
    memcpy(cmd->buffer->mem->dev + cmd->buffer->offset + cmd->offset, img->mem->dev + img->offset,
           (size_t)img->width * img->height * 4u);
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_vkQueueSubmit(VkQueue q, uint32_t n, const VkSubmitInfo *s, VkFence f)
{
    (void)q;
    for (uint32_t i = 0; i < n; i++)
        for (uint32_t k = 0; k < s[i].commandBufferCount; k++) {
            struct VkCommandBuffer_T *c = s[i].pCommandBuffers[k];
            g.submits++;
            if (c->recording)
                misuse("submit while recording");
            if (c->host_write_pending)
                g.missing_barrier++;
            for (size_t j = 0; j < c->n && !g.noop; j++) {
                const struct cmd *cmd = &c->cmds[j];
                switch (cmd->op) {
                case OP_DISPATCH:
                    if (cmd->pipeline->compute == SH_FILL)
                        run_fill(cmd);
                    else if (cmd->pipeline->compute == SH_BIG)
                        run_big(cmd);
                    break;
                case OP_CLEAR:
                    run_clear(cmd);
                    break;
                case OP_DRAW:
                    run_draw(cmd);
                    break;
                case OP_COPY:
                    run_copy(cmd);
                    break;
                }
            }
        }
    if (f)
        f->signaled = 1;
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_vkCreateFence(VkDevice d, const VkFenceCreateInfo *info,
                                                         const VkAllocationCallbacks *alloc, VkFence *out)
{
    (void)d;
    (void)alloc;
    struct VkFence_T *f;
    if (!NEW(f))
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    f->signaled = (info->flags & VK_FENCE_CREATE_SIGNALED_BIT) != 0;
    *out = f;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mock_vkDestroyFence(VkDevice d, VkFence f, const VkAllocationCallbacks *alloc)
{
    (void)d;
    (void)alloc;
    unobj(f);
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_vkWaitForFences(VkDevice d, uint32_t n, const VkFence *f, VkBool32 all,
                                                           uint64_t timeout)
{
    (void)d;
    (void)all;
    (void)timeout;
    if (g.lost)
        return VK_ERROR_DEVICE_LOST;
    if (g.timeout)
        return VK_TIMEOUT;
    for (uint32_t i = 0; i < n; i++)
        if (!f[i]->signaled)
            return VK_TIMEOUT;
    return VK_SUCCESS;
}

/* ---- dispatch table ---------------------------------------------------------------------------------------- */

#define MOCK_FNS(X)                                                                                                   \
    X(vkEnumerateInstanceVersion) X(vkCreateInstance) X(vkDestroyInstance) X(vkEnumeratePhysicalDevices)              \
    X(vkGetPhysicalDeviceProperties) X(vkGetPhysicalDeviceProperties2) X(vkGetPhysicalDeviceMemoryProperties)         \
    X(vkGetPhysicalDeviceQueueFamilyProperties) X(vkCreateDevice) X(vkGetDeviceProcAddr) X(vkDestroyDevice)           \
    X(vkGetDeviceQueue) X(vkDeviceWaitIdle) X(vkAllocateMemory) X(vkFreeMemory) X(vkMapMemory) X(vkUnmapMemory)       \
    X(vkFlushMappedMemoryRanges) X(vkInvalidateMappedMemoryRanges) X(vkCreateBuffer) X(vkDestroyBuffer)               \
    X(vkGetBufferMemoryRequirements) X(vkBindBufferMemory) X(vkCreateImage) X(vkDestroyImage)                         \
    X(vkGetImageMemoryRequirements) X(vkBindImageMemory) X(vkCreateImageView) X(vkDestroyImageView)                   \
    X(vkCreateShaderModule) X(vkDestroyShaderModule) X(vkCreateDescriptorSetLayout)                                   \
    X(vkDestroyDescriptorSetLayout) X(vkCreatePipelineLayout) X(vkDestroyPipelineLayout)                              \
    X(vkCreateComputePipelines) X(vkCreateGraphicsPipelines) X(vkDestroyPipeline) X(vkCreateDescriptorPool)           \
    X(vkDestroyDescriptorPool) X(vkAllocateDescriptorSets) X(vkUpdateDescriptorSets) X(vkCreateRenderPass)            \
    X(vkDestroyRenderPass) X(vkCreateFramebuffer) X(vkDestroyFramebuffer) X(vkCreateCommandPool)                      \
    X(vkDestroyCommandPool) X(vkAllocateCommandBuffers) X(vkBeginCommandBuffer) X(vkEndCommandBuffer)                 \
    X(vkCmdBindPipeline) X(vkCmdBindDescriptorSets) X(vkCmdDispatch) X(vkCmdPipelineBarrier)                         \
    X(vkCmdBeginRenderPass) X(vkCmdEndRenderPass) X(vkCmdBindVertexBuffers) X(vkCmdDraw) X(vkCmdCopyImageToBuffer)    \
    X(vkQueueSubmit) X(vkCreateFence) X(vkDestroyFence) X(vkWaitForFences)

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL mock_vkGetDeviceProcAddr(VkDevice d, const char *name);

static PFN_vkVoidFunction lookup(const char *name)
{
#define ENTRY(fn) { #fn, (PFN_vkVoidFunction)(void (*)(void))mock_##fn },
    static const struct {
        const char *name;
        PFN_vkVoidFunction fn;
    } table[] = { MOCK_FNS(ENTRY) };
#undef ENTRY
    for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); i++)
        if (strcmp(table[i].name, name) == 0)
            return table[i].fn;
    return NULL;
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL mock_vkGetDeviceProcAddr(VkDevice d, const char *name)
{
    (void)d;
    return lookup(name);
}

EXPORT VKAPI_ATTR VkResult VKAPI_CALL vk_icdNegotiateLoaderICDInterfaceVersion(uint32_t *version)
{
    if (*version > 7)
        *version = 7;
    return *version >= 5 ? VK_SUCCESS : VK_ERROR_INCOMPATIBLE_DRIVER;
}

EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vk_icdGetInstanceProcAddr(VkInstance inst, const char *name)
{
    if (!inst && strcmp(name, "vkCreateInstance") != 0 && strcmp(name, "vkEnumerateInstanceVersion") != 0)
        return NULL;
    return lookup(name);
}
