/*
 * bsxe-vk: Vulkan compute and render tests for BigSurfXe.
 *
 *   bsxe-vk [--icd PATH] [--device N] [--no-check] [--dump DIR] TEST...    TEST: info coh big render all
 *   bsxe-vk --oracle DIR                                                   CPU and analytic oracles only
 *
 * The program links only the C library (libSystem on macOS, libc/libdl on Linux). It dlopens one Vulkan ICD, a
 * manifest (.json, whose library_path is resolved against the manifest's directory) or a library, negotiates the
 * loader-ICD interface when the library offers it and resolves everything through vk_icdGetInstanceProcAddr; a
 * library without that symbol (a Vulkan loader) is used through vkGetInstanceProcAddr. --icd defaults to
 * $BSXE_VK_ICD. On macOS the binary carries LC_RPATH @executable_path/../lib and ../Frameworks so an ICD with
 * @rpath dependencies (ANV → libdrm) resolves from its bundle.
 *
 * Output: one JSON line per test on stdout, diagnostics on stderr. --no-check reports the comparisons but passes
 * a test when every submit and wait completed (the noop drm-shim, where nothing executes). --dump writes the raw
 * result buffers (little-endian hosts: the hashes are over the bytes as stored).
 *
 * Exit: 0 all passed; 2 usage; 3 a result differs from its oracle; 4 a submit or wait failed (timeout, device
 * lost); 5 the ICD, instance, device or a Vulkan object could not be created, or a required limit is missing.
 * The highest code of all tests wins.
 */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan_core.h>

#include <dlfcn.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bsxe_sha256.h"
#include "bsxe_vk_oracle.h"
#include "shaders/big.comp.spv.h"
#include "shaders/fill.comp.spv.h"
#include "shaders/render.frag.spv.h"
#include "shaders/render.vert.spv.h"

#define TOOL_SCHEMA 1
#define EXIT_PASS 0
#define EXIT_USAGE 2
#define EXIT_MISMATCH 3
#define EXIT_GPU 4
#define EXIT_SETUP 5
#define NS_PER_MS 1000000ull
#define COH_TIMEOUT_NS (2000ull * NS_PER_MS)
#define BIG_TIMEOUT_NS (5000ull * NS_PER_MS)
#define RENDER_TIMEOUT_NS (2000ull * NS_PER_MS)
#define POISON 0xDEADBEEFu
#define BIG_GROUP 256u

typedef VkResult(VKAPI_PTR *PFN_negotiate)(uint32_t *version);

#define INSTANCE_FNS(X)                                                                                               \
    X(vkDestroyInstance) X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceProperties)                               \
    X(vkGetPhysicalDeviceMemoryProperties) X(vkGetPhysicalDeviceQueueFamilyProperties) X(vkCreateDevice)              \
    X(vkGetDeviceProcAddr)
#define DEVICE_FNS(X)                                                                                                 \
    X(vkDestroyDevice) X(vkGetDeviceQueue) X(vkDeviceWaitIdle) X(vkCreateBuffer) X(vkDestroyBuffer)                   \
    X(vkGetBufferMemoryRequirements) X(vkAllocateMemory) X(vkFreeMemory) X(vkBindBufferMemory) X(vkMapMemory)         \
    X(vkUnmapMemory) X(vkFlushMappedMemoryRanges) X(vkInvalidateMappedMemoryRanges) X(vkCreateShaderModule)           \
    X(vkDestroyShaderModule) X(vkCreateDescriptorSetLayout) X(vkDestroyDescriptorSetLayout)                           \
    X(vkCreatePipelineLayout) X(vkDestroyPipelineLayout) X(vkCreateComputePipelines) X(vkCreateGraphicsPipelines)     \
    X(vkDestroyPipeline) X(vkCreateDescriptorPool) X(vkDestroyDescriptorPool) X(vkAllocateDescriptorSets)             \
    X(vkUpdateDescriptorSets) X(vkCreateCommandPool) X(vkDestroyCommandPool) X(vkAllocateCommandBuffers)              \
    X(vkBeginCommandBuffer) X(vkEndCommandBuffer) X(vkCmdBindPipeline) X(vkCmdBindDescriptorSets) X(vkCmdDispatch)    \
    X(vkCmdPipelineBarrier) X(vkCmdBeginRenderPass) X(vkCmdEndRenderPass) X(vkCmdBindVertexBuffers) X(vkCmdDraw)      \
    X(vkCmdCopyImageToBuffer) X(vkCreateFence) X(vkDestroyFence) X(vkQueueSubmit) X(vkWaitForFences)                  \
    X(vkCreateImage) X(vkDestroyImage) X(vkGetImageMemoryRequirements) X(vkBindImageMemory) X(vkCreateImageView)      \
    X(vkDestroyImageView) X(vkCreateRenderPass) X(vkDestroyRenderPass) X(vkCreateFramebuffer)                         \
    X(vkDestroyFramebuffer)

#define DECLARE_FN(name) PFN_##name name;
#define JLIT(j, literal) jraw((j), (literal), sizeof(literal) - 1)

struct ctx {
    void *lib;
    char library[4096];
    const char *entry;
    PFN_vkGetInstanceProcAddr gipa;
    int negotiated;
    uint32_t icd_interface;
    PFN_vkCreateInstance vkCreateInstance;
    INSTANCE_FNS(DECLARE_FN)
    PFN_vkGetPhysicalDeviceProperties2 vkGetPhysicalDeviceProperties2;
    DEVICE_FNS(DECLARE_FN)
    uint32_t instance_version;
    VkInstance instance;
    VkPhysicalDevice pd;
    uint32_t device_count;
    VkDevice dev;
    VkQueue queue;
    uint32_t family;
    VkPhysicalDeviceProperties props;
    VkPhysicalDeviceMemoryProperties mem;
    int have_driver;
    VkPhysicalDeviceDriverProperties driver;
    int check;
    const char *dump;
    int lost;
};

/* ---- JSON line builder ------------------------------------------------------------------------------------- */

struct json {
    char *p;
    size_t n, cap;
};

static void jraw(struct json *j, const char *text, size_t size)
{
    if (j->n + size + 1 > j->cap) {
        size_t cap = j->cap ? j->cap : 1024;
        while (cap < j->n + size + 1)
            cap *= 2;
        char *p = realloc(j->p, cap);
        if (!p) {
            fprintf(stderr, "bsxe-vk: out of memory\n");
            exit(1);
        }
        j->p = p;
        j->cap = cap;
    }
    memcpy(j->p + j->n, text, size);
    j->n += size;
    j->p[j->n] = '\0';
}

__attribute__((format(printf, 2, 3))) static void jf(struct json *j, const char *fmt, ...)
{
    char small[512];
    va_list ap;
    va_start(ap, fmt);
    int size = vsnprintf(small, sizeof(small), fmt, ap);
    va_end(ap);
    if (size < 0)
        return;
    if ((size_t)size < sizeof(small)) {
        jraw(j, small, (size_t)size);
        return;
    }
    char *big = malloc((size_t)size + 1);
    if (!big)
        exit(1);
    va_start(ap, fmt);
    vsnprintf(big, (size_t)size + 1, fmt, ap);
    va_end(ap);
    jraw(j, big, (size_t)size);
    free(big);
}

/* Appends "key":"value" with JSON escaping (bytes ≥ 0x80 pass through; driver strings are UTF-8). */
static void jstr(struct json *j, const char *key, const char *value)
{
    jf(j, "\"%s\":\"", key);
    for (const unsigned char *s = (const unsigned char *)value; *s; s++) {
        if (*s == '"' || *s == '\\')
            jf(j, "\\%c", *s);
        else if (*s < 0x20)
            jf(j, "\\u%04x", *s);
        else
            jraw(j, (const char *)s, 1);
    }
    JLIT(j, "\"");
}

static void jbegin(struct json *j, const char *test)
{
    j->n = 0;
    jf(j, "{\"tool\":\"bsxe-vk\",\"schema\":%d,", TOOL_SCHEMA);
    jstr(j, "test", test);
}

static int jend(struct json *j, int code)
{
    jf(j, ",\"pass\":%s,\"exit\":%d}\n", code == EXIT_PASS ? "true" : "false", code);
    fputs(j->p, stdout);
    fflush(stdout);
    return code;
}

/* ---- files --------------------------------------------------------------------------------------------------- */

static int write_file(const char *dir, const char *name, const void *data, size_t size)
{
    char path[4096];
    if (snprintf(path, sizeof(path), "%s/%s", dir, name) >= (int)sizeof(path))
        return -1;
    FILE *f = fopen(path, "wb");
    if (!f) {
        fprintf(stderr, "bsxe-vk: %s: %s\n", path, strerror(errno));
        return -1;
    }
    size_t done = fwrite(data, 1, size, f);
    int rc = fclose(f);
    return done == size && rc == 0 ? 0 : -1;
}

static char *read_text(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    size_t cap = 4096, n = 0;
    char *p = malloc(cap);
    while (p) {
        if (n + 1 >= cap) {
            char *q = cap < (1u << 20) ? realloc(p, cap *= 2) : NULL;
            if (!q) {
                free(p);
                p = NULL;
                break;
            }
            p = q;
        }
        size_t got = fread(p + n, 1, cap - n - 1, f);
        if (got == 0)
            break;
        n += got;
    }
    fclose(f);
    if (p)
        p[n] = '\0';
    return p;
}

/*
 * Resolves an ICD manifest's "library_path" (the loader's rule: a path with a '/' is relative to the manifest's
 * directory, a bare name is left to the dynamic linker's search). Returns 0 and fills out, or -1 with why.
 */
static int manifest_library(const char *manifest, char *out, size_t size, char *why, size_t why_size)
{
    char *text = read_text(manifest);
    if (!text) {
        snprintf(why, why_size, "cannot read %s", manifest);
        return -1;
    }
    char value[4096];
    size_t n = 0;
    const char *key = strstr(text, "\"library_path\"");
    const char *s = key ? strchr(key + strlen("\"library_path\""), ':') : NULL;
    if (s)
        s = strchr(s, '"');
    if (!s) {
        free(text);
        snprintf(why, why_size, "%s: no library_path", manifest);
        return -1;
    }
    for (s++; *s && *s != '"' && n + 1 < sizeof(value); s++) {
        if (*s == '\\' && (s[1] == '\\' || s[1] == '/' || s[1] == '"'))
            s++;
        value[n++] = *s;
    }
    value[n] = '\0';
    int closed = *s == '"';
    free(text);
    if (!closed || n == 0) {
        snprintf(why, why_size, "%s: bad library_path", manifest);
        return -1;
    }
    if (value[0] == '/' || !strchr(value, '/')) {
        snprintf(out, size, "%s", value);
        return 0;
    }
    const char *slash = strrchr(manifest, '/');
    int dir = slash ? (int)(slash - manifest) : 1;
    if (snprintf(out, size, "%.*s/%s", dir, slash ? manifest : ".", value) >= (int)size) {
        snprintf(why, why_size, "library path too long");
        return -1;
    }
    return 0;
}

/* ---- instance, device -------------------------------------------------------------------------------------- */

static int ends_with(const char *s, const char *suffix)
{
    size_t a = strlen(s), b = strlen(suffix);
    return a >= b && strcmp(s + a - b, suffix) == 0;
}

static void jsetup_error(struct json *j, const char *step, VkResult r, const char *why)
{
    jstr(j, "step", step);
    jf(j, ",\"vk_result\":%d,", (int)r);
    jstr(j, "error", why);
}

static int load_icd(struct ctx *c, const char *icd, char *why, size_t why_size)
{
    if (ends_with(icd, ".json")) {
        if (manifest_library(icd, c->library, sizeof(c->library), why, why_size))
            return -1;
    } else {
        snprintf(c->library, sizeof(c->library), "%s", icd);
    }
    c->lib = dlopen(c->library, RTLD_NOW | RTLD_LOCAL);
    if (!c->lib) {
        const char *e = dlerror();
        snprintf(why, why_size, "dlopen: %s", e ? e : "unknown");
        return -1;
    }
    PFN_negotiate negotiate;
    *(void **)&negotiate = dlsym(c->lib, "vk_icdNegotiateLoaderICDInterfaceVersion");
    *(void **)&c->gipa = dlsym(c->lib, "vk_icdGetInstanceProcAddr");
    c->entry = "vk_icdGetInstanceProcAddr";
    if (!c->gipa) {
        *(void **)&c->gipa = dlsym(c->lib, "vkGetInstanceProcAddr");
        c->entry = "vkGetInstanceProcAddr";
    }
    if (!c->gipa) {
        snprintf(why, why_size, "%s exports neither vk_icdGetInstanceProcAddr nor vkGetInstanceProcAddr", c->library);
        return -1;
    }
    if (negotiate && c->gipa != NULL && strcmp(c->entry, "vk_icdGetInstanceProcAddr") == 0) {
        uint32_t version = 7;
        VkResult r = negotiate(&version);
        if (r != VK_SUCCESS) {
            snprintf(why, why_size, "vk_icdNegotiateLoaderICDInterfaceVersion: %d", (int)r);
            return -1;
        }
        c->negotiated = 1;
        c->icd_interface = version;
    }
    return 0;
}

static int create_device(struct ctx *c, uint32_t index, struct json *j)
{
    char why[512] = "";
    PFN_vkEnumerateInstanceVersion enum_version;
    *(void **)&enum_version = (void *)c->gipa(VK_NULL_HANDLE, "vkEnumerateInstanceVersion");
    *(void **)&c->vkCreateInstance = (void *)c->gipa(VK_NULL_HANDLE, "vkCreateInstance");
    if (!c->vkCreateInstance) {
        jsetup_error(j, "instance", VK_ERROR_INITIALIZATION_FAILED, "no vkCreateInstance");
        return EXIT_SETUP;
    }
    c->instance_version = VK_API_VERSION_1_0;
    if (enum_version && enum_version(&c->instance_version) != VK_SUCCESS)
        c->instance_version = VK_API_VERSION_1_0;
    uint32_t api = c->instance_version >= VK_API_VERSION_1_2 ? VK_API_VERSION_1_2 : c->instance_version;
    VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "bsxe-vk",
                              .applicationVersion = 1, .apiVersion = api };
    VkInstanceCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app };
    VkResult r = c->vkCreateInstance(&ici, NULL, &c->instance);
    if (r != VK_SUCCESS) {
        jsetup_error(j, "instance", r, "vkCreateInstance failed");
        return EXIT_SETUP;
    }
#define LOAD_INSTANCE(name)                                                                                           \
    *(void **)&c->name = (void *)c->gipa(c->instance, #name);                                                         \
    if (!c->name) {                                                                                                   \
        jsetup_error(j, "instance", VK_ERROR_INITIALIZATION_FAILED, "missing " #name);                                \
        return EXIT_SETUP;                                                                                            \
    }
    INSTANCE_FNS(LOAD_INSTANCE)
#undef LOAD_INSTANCE
    if (api >= VK_API_VERSION_1_1)
        *(void **)&c->vkGetPhysicalDeviceProperties2 = (void *)c->gipa(c->instance, "vkGetPhysicalDeviceProperties2");

    VkPhysicalDevice devices[16];
    uint32_t count = 16;
    r = c->vkEnumeratePhysicalDevices(c->instance, &count, devices);
    c->device_count = count;
    if (r < 0 || count == 0 || index >= count) {
        snprintf(why, sizeof(why), "%u physical devices, index %u", count, index);
        jsetup_error(j, "physical-device", r, why);
        return EXIT_SETUP;
    }
    c->pd = devices[index];
    c->vkGetPhysicalDeviceProperties(c->pd, &c->props);
    c->vkGetPhysicalDeviceMemoryProperties(c->pd, &c->mem);
    if (c->vkGetPhysicalDeviceProperties2 && c->props.apiVersion >= VK_API_VERSION_1_2) {
        c->driver = (VkPhysicalDeviceDriverProperties){ .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES };
        VkPhysicalDeviceProperties2 p2 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
                                           .pNext = &c->driver };
        c->vkGetPhysicalDeviceProperties2(c->pd, &p2);
        c->have_driver = 1;
    }

    VkQueueFamilyProperties families[16];
    uint32_t nfam = 16;
    c->vkGetPhysicalDeviceQueueFamilyProperties(c->pd, &nfam, families);
    const VkQueueFlags want = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT;
    c->family = UINT32_MAX;
    for (uint32_t f = 0; f < nfam && f < 16; f++)
        if ((families[f].queueFlags & want) == want && families[f].queueCount > 0) {
            c->family = f;
            break;
        }
    if (c->family == UINT32_MAX) {
        jsetup_error(j, "queue-family", VK_ERROR_FEATURE_NOT_PRESENT, "no graphics+compute queue family");
        return EXIT_SETUP;
    }
    float priority = 1.0f;
    VkDeviceQueueCreateInfo qci = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = c->family,
                                    .queueCount = 1, .pQueuePriorities = &priority };
    VkDeviceCreateInfo dci = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1,
                               .pQueueCreateInfos = &qci };
    r = c->vkCreateDevice(c->pd, &dci, NULL, &c->dev);
    if (r != VK_SUCCESS) {
        jsetup_error(j, "device", r, "vkCreateDevice failed");
        return EXIT_SETUP;
    }
#define LOAD_DEVICE(name)                                                                                             \
    *(void **)&c->name = (void *)c->vkGetDeviceProcAddr(c->dev, #name);                                               \
    if (!c->name) {                                                                                                   \
        jsetup_error(j, "device", VK_ERROR_INITIALIZATION_FAILED, "missing " #name);                                  \
        return EXIT_SETUP;                                                                                            \
    }
    DEVICE_FNS(LOAD_DEVICE)
#undef LOAD_DEVICE
    c->vkGetDeviceQueue(c->dev, c->family, 0, &c->queue);
    return EXIT_PASS;
}

static void destroy_device(struct ctx *c)
{
    if (c->dev) {
        if (!c->lost)
            c->vkDeviceWaitIdle(c->dev);
        c->vkDestroyDevice(c->dev, NULL);
    }
    if (c->instance && c->vkDestroyInstance)
        c->vkDestroyInstance(c->instance, NULL);
    /* The ICD stays loaded: drivers may keep atexit handlers or threads; the process exits next. */
}

static void jversion(struct json *j, const char *key, uint32_t v)
{
    jf(j, ",\"%s\":\"%u.%u.%u\"", key, VK_API_VERSION_MAJOR(v), VK_API_VERSION_MINOR(v), VK_API_VERSION_PATCH(v));
}

static void jdevice(struct json *j, const struct ctx *c)
{
    JLIT(j, ",\"icd\":{");
    jstr(j, "library", c->library);
    JLIT(j, ",");
    jstr(j, "entry", c->entry ? c->entry : "");
    if (c->negotiated)
        jf(j, ",\"interface\":%u", c->icd_interface);
    jversion(j, "instance_version", c->instance_version);
    JLIT(j, "}");
    if (!c->pd)
        return;
    JLIT(j, ",\"device\":{");
    jstr(j, "name", c->props.deviceName);
    jf(j, ",\"vendor_id\":\"0x%04x\",\"device_id\":\"0x%04x\",\"driver_version\":%u,\"type\":%d,\"count\":%u",
       c->props.vendorID, c->props.deviceID, c->props.driverVersion, (int)c->props.deviceType, c->device_count);
    jversion(j, "api_version", c->props.apiVersion);
    if (c->have_driver) {
        jf(j, ",\"driver_id\":%d,", (int)c->driver.driverID);
        jstr(j, "driver_name", c->driver.driverName);
        JLIT(j, ",");
        jstr(j, "driver_info", c->driver.driverInfo);
    }
    JLIT(j, "}");
}

/* ---- buffers, pipelines, submits --------------------------------------------------------------------------- */

struct buf {
    VkBuffer buffer;
    VkDeviceMemory memory;
    void *map;
    VkDeviceSize size;
    uint32_t type;
    VkMemoryPropertyFlags flags;
};

static int coherent(const struct buf *b)
{
    return (b->flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
}

/* First allowed type with every required and preferred flag, else the first with every required flag. */
static uint32_t pick_type(const struct ctx *c, uint32_t bits, VkMemoryPropertyFlags required,
                          VkMemoryPropertyFlags preferred)
{
    for (int pass = 0; pass < 2; pass++) {
        VkMemoryPropertyFlags want = pass == 0 ? required | preferred : required;
        for (uint32_t t = 0; t < c->mem.memoryTypeCount; t++)
            if ((bits & (1u << t)) && (c->mem.memoryTypes[t].propertyFlags & want) == want)
                return t;
    }
    return UINT32_MAX;
}

/*
 * Creates a buffer and binds dedicated memory. type == UINT32_MAX picks a host-visible type preferring coherent.
 * Returns VK_SUCCESS, a Vulkan error, or VK_ERROR_FORMAT_NOT_SUPPORTED when type is not allowed for the buffer
 * (*step names the failing call).
 */
static VkResult buf_create(struct ctx *c, VkDeviceSize size, VkBufferUsageFlags usage, uint32_t type,
                           struct buf *b, const char **step)
{
    memset(b, 0, sizeof(*b));
    b->size = size;
    VkBufferCreateInfo bci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = usage,
                               .sharingMode = VK_SHARING_MODE_EXCLUSIVE };
    *step = "vkCreateBuffer";
    VkResult r = c->vkCreateBuffer(c->dev, &bci, NULL, &b->buffer);
    if (r != VK_SUCCESS)
        return r;
    VkMemoryRequirements mr;
    c->vkGetBufferMemoryRequirements(c->dev, b->buffer, &mr);
    if (type == UINT32_MAX)
        type = pick_type(c, mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
                         VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    *step = "memory-type";
    if (type >= c->mem.memoryTypeCount || !(mr.memoryTypeBits & (1u << type)))
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
    b->type = type;
    b->flags = c->mem.memoryTypes[type].propertyFlags;
    VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size,
                                 .memoryTypeIndex = type };
    *step = "vkAllocateMemory";
    if ((r = c->vkAllocateMemory(c->dev, &mai, NULL, &b->memory)) != VK_SUCCESS)
        return r;
    *step = "vkBindBufferMemory";
    if ((r = c->vkBindBufferMemory(c->dev, b->buffer, b->memory, 0)) != VK_SUCCESS)
        return r;
    if (b->flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) {
        *step = "vkMapMemory";
        if ((r = c->vkMapMemory(c->dev, b->memory, 0, VK_WHOLE_SIZE, 0, &b->map)) != VK_SUCCESS)
            return r;
    }
    return VK_SUCCESS;
}

static VkResult buf_flush(struct ctx *c, const struct buf *b)
{
    VkMappedMemoryRange range = { .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, .memory = b->memory,
                                  .size = VK_WHOLE_SIZE };
    return coherent(b) ? VK_SUCCESS : c->vkFlushMappedMemoryRanges(c->dev, 1, &range);
}

static VkResult buf_invalidate(struct ctx *c, const struct buf *b)
{
    VkMappedMemoryRange range = { .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, .memory = b->memory,
                                  .size = VK_WHOLE_SIZE };
    return coherent(b) ? VK_SUCCESS : c->vkInvalidateMappedMemoryRanges(c->dev, 1, &range);
}

static void buf_destroy(struct ctx *c, struct buf *b)
{
    if (b->map)
        c->vkUnmapMemory(c->dev, b->memory);
    c->vkDestroyBuffer(c->dev, b->buffer, NULL);
    c->vkFreeMemory(c->dev, b->memory, NULL);
    memset(b, 0, sizeof(*b));
}

struct compute {
    VkShaderModule module;
    VkDescriptorSetLayout set_layout;
    VkPipelineLayout layout;
    VkPipeline pipeline;
    VkDescriptorPool pool;
    VkDescriptorSet set;
};

#define MAX_BINDINGS 4u

static VkResult compute_create(struct ctx *c, const uint32_t *code, size_t code_size, const struct buf *bufs,
                               uint32_t count, struct compute *k, const char **step)
{
    memset(k, 0, sizeof(*k));
    VkShaderModuleCreateInfo smi = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = code_size,
                                     .pCode = code };
    VkResult r;
    *step = "vkCreateShaderModule";
    if ((r = c->vkCreateShaderModule(c->dev, &smi, NULL, &k->module)) != VK_SUCCESS)
        return r;
    VkDescriptorSetLayoutBinding bindings[MAX_BINDINGS];
    VkDescriptorBufferInfo infos[MAX_BINDINGS];
    VkWriteDescriptorSet writes[MAX_BINDINGS];
    for (uint32_t i = 0; i < count; i++) {
        bindings[i] = (VkDescriptorSetLayoutBinding){ .binding = i, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                                      .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT };
        infos[i] = (VkDescriptorBufferInfo){ .buffer = bufs[i].buffer, .range = VK_WHOLE_SIZE };
    }
    VkDescriptorSetLayoutCreateInfo dli = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                            .bindingCount = count, .pBindings = bindings };
    *step = "vkCreateDescriptorSetLayout";
    if ((r = c->vkCreateDescriptorSetLayout(c->dev, &dli, NULL, &k->set_layout)) != VK_SUCCESS)
        return r;
    VkPipelineLayoutCreateInfo pli = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                       .pSetLayouts = &k->set_layout };
    *step = "vkCreatePipelineLayout";
    if ((r = c->vkCreatePipelineLayout(c->dev, &pli, NULL, &k->layout)) != VK_SUCCESS)
        return r;
    VkComputePipelineCreateInfo cpi = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                   .module = k->module, .pName = "main" },
        .layout = k->layout,
    };
    *step = "vkCreateComputePipelines";
    if ((r = c->vkCreateComputePipelines(c->dev, VK_NULL_HANDLE, 1, &cpi, NULL, &k->pipeline)) != VK_SUCCESS)
        return r;
    VkDescriptorPoolSize ps = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, count };
    VkDescriptorPoolCreateInfo dpi = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1,
                                       .poolSizeCount = 1, .pPoolSizes = &ps };
    *step = "vkCreateDescriptorPool";
    if ((r = c->vkCreateDescriptorPool(c->dev, &dpi, NULL, &k->pool)) != VK_SUCCESS)
        return r;
    VkDescriptorSetAllocateInfo dsa = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                        .descriptorPool = k->pool, .descriptorSetCount = 1,
                                        .pSetLayouts = &k->set_layout };
    *step = "vkAllocateDescriptorSets";
    if ((r = c->vkAllocateDescriptorSets(c->dev, &dsa, &k->set)) != VK_SUCCESS)
        return r;
    for (uint32_t i = 0; i < count; i++)
        writes[i] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = k->set,
                                            .dstBinding = i, .descriptorCount = 1,
                                            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                            .pBufferInfo = &infos[i] };
    c->vkUpdateDescriptorSets(c->dev, count, writes, 0, NULL);
    return VK_SUCCESS;
}

static void compute_destroy(struct ctx *c, struct compute *k)
{
    c->vkDestroyPipeline(c->dev, k->pipeline, NULL);
    c->vkDestroyPipelineLayout(c->dev, k->layout, NULL);
    c->vkDestroyDescriptorPool(c->dev, k->pool, NULL);
    c->vkDestroyDescriptorSetLayout(c->dev, k->set_layout, NULL);
    c->vkDestroyShaderModule(c->dev, k->module, NULL);
    memset(k, 0, sizeof(*k));
}

struct submit {
    VkCommandPool pool;
    VkCommandBuffer cmd;
    VkFence fence;
    VkResult submit_result, wait_result;
};

static VkResult submit_begin(struct ctx *c, struct submit *s, const char **step)
{
    memset(s, 0, sizeof(*s));
    s->submit_result = s->wait_result = VK_NOT_READY;
    VkCommandPoolCreateInfo cpci = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                     .queueFamilyIndex = c->family };
    VkResult r;
    *step = "vkCreateCommandPool";
    if ((r = c->vkCreateCommandPool(c->dev, &cpci, NULL, &s->pool)) != VK_SUCCESS)
        return r;
    VkCommandBufferAllocateInfo cba = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                        .commandPool = s->pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                                        .commandBufferCount = 1 };
    *step = "vkAllocateCommandBuffers";
    if ((r = c->vkAllocateCommandBuffers(c->dev, &cba, &s->cmd)) != VK_SUCCESS)
        return r;
    VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    *step = "vkCreateFence";
    if ((r = c->vkCreateFence(c->dev, &fci, NULL, &s->fence)) != VK_SUCCESS)
        return r;
    VkCommandBufferBeginInfo cbb = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                     .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    *step = "vkBeginCommandBuffer";
    return c->vkBeginCommandBuffer(s->cmd, &cbb);
}

/* Makes writes of the given stages visible to host reads after the fence (spec: host access needs this barrier). */
static void barrier_to_host(struct ctx *c, struct submit *s, VkPipelineStageFlags stage, VkAccessFlags access)
{
    VkMemoryBarrier mb = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = access,
                           .dstAccessMask = VK_ACCESS_HOST_READ_BIT };
    c->vkCmdPipelineBarrier(s->cmd, stage, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
}

/*
 * Ends, submits and waits. Returns EXIT_PASS when both succeeded, else EXIT_GPU (after a timeout it waits for the
 * device to go idle so the objects can be destroyed; after VK_ERROR_DEVICE_LOST destruction is allowed as is).
 */
static int submit_run(struct ctx *c, struct submit *s, uint64_t timeout_ns)
{
    VkResult r = c->vkEndCommandBuffer(s->cmd);
    if (r != VK_SUCCESS) {
        s->submit_result = r;
        return EXIT_GPU;
    }
    VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &s->cmd };
    s->submit_result = c->vkQueueSubmit(c->queue, 1, &si, s->fence);
    if (s->submit_result == VK_SUCCESS)
        s->wait_result = c->vkWaitForFences(c->dev, 1, &s->fence, VK_TRUE, timeout_ns);
    if (s->submit_result == VK_ERROR_DEVICE_LOST || s->wait_result == VK_ERROR_DEVICE_LOST)
        c->lost = 1;
    else if (s->submit_result == VK_SUCCESS && s->wait_result != VK_SUCCESS &&
             c->vkDeviceWaitIdle(c->dev) == VK_ERROR_DEVICE_LOST)
        c->lost = 1;
    return s->submit_result == VK_SUCCESS && s->wait_result == VK_SUCCESS ? EXIT_PASS : EXIT_GPU;
}

static void submit_destroy(struct ctx *c, struct submit *s)
{
    c->vkDestroyFence(c->dev, s->fence, NULL);
    c->vkDestroyCommandPool(c->dev, s->pool, NULL);
    memset(s, 0, sizeof(*s));
}

static void jsubmit(struct json *j, const struct submit *s)
{
    jf(j, ",\"submit\":%d,\"wait\":%d", (int)s->submit_result, (int)s->wait_result);
}

/* Verdict for a test whose submits completed: compared results decide unless --no-check. */
static int verdict(const struct ctx *c, int gpu, int mismatches)
{
    if (gpu != EXIT_PASS)
        return gpu;
    return c->check && mismatches ? EXIT_MISMATCH : EXIT_PASS;
}

static int max_code(int a, int b)
{
    return a > b ? a : b;
}

/* ---- coh --------------------------------------------------------------------------------------------------- */

static void jflags(struct json *j, VkMemoryPropertyFlags f)
{
    jf(j, "\"flags\":\"0x%x\",\"device_local\":%s,\"host_visible\":%s,\"host_coherent\":%s,\"host_cached\":%s", f,
       f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT ? "true" : "false",
       f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT ? "true" : "false",
       f & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT ? "true" : "false",
       f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT ? "true" : "false");
}

/* Runs coh on one host-visible type; *ran is 0 when the type cannot back a storage buffer (skipped). */
static int coh_type(struct ctx *c, uint32_t type, struct json *j, int *ran)
{
    struct buf b;
    struct compute k;
    struct submit s;
    const char *step = "";
    int code = EXIT_PASS;
    memset(&k, 0, sizeof(k));
    memset(&s, 0, sizeof(s));
    VkResult r = buf_create(c, BSXE_COH_N * 4u, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, type, &b, &step);
    *ran = !(r == VK_ERROR_FORMAT_NOT_SUPPORTED && strcmp(step, "memory-type") == 0);
    if (!*ran) {
        JLIT(j, ",\"skipped\":\"not-allowed-for-storage-buffer\"");
        buf_destroy(c, &b);
        return EXIT_PASS;
    }
    if (r == VK_SUCCESS) {
        memset(b.map, 0, BSXE_COH_N * 4u); /* the CPU now holds these lines */
        step = "vkFlushMappedMemoryRanges";
        r = buf_flush(c, &b);
    }
    if (r == VK_SUCCESS)
        r = compute_create(c, bsxe_spv_fill, sizeof(bsxe_spv_fill), &b, 1, &k, &step);
    if (r == VK_SUCCESS)
        r = submit_begin(c, &s, &step);
    if (r != VK_SUCCESS) {
        jf(j, ",\"step\":\"%s\",\"vk_result\":%d", step, (int)r);
        code = EXIT_SETUP;
        goto out;
    }
    c->vkCmdBindPipeline(s.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, k.pipeline);
    c->vkCmdBindDescriptorSets(s.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, k.layout, 0, 1, &k.set, 0, NULL);
    c->vkCmdDispatch(s.cmd, BSXE_COH_N / 64u, 1, 1);
    barrier_to_host(c, &s, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT);
    int gpu = submit_run(c, &s, COH_TIMEOUT_NS);
    jsubmit(j, &s);
    if (gpu == EXIT_PASS && buf_invalidate(c, &b) != VK_SUCCESS)
        gpu = EXIT_GPU;

    const uint32_t *v = b.map;
    uint32_t wrong = 0, stale = 0, first = UINT32_MAX;
    for (uint32_t line = 0; line < BSXE_COH_N / BSXE_COH_LINE_WORDS; line++) {
        uint32_t bad = 0;
        for (uint32_t w = 0; w < BSXE_COH_LINE_WORDS; w++) {
            uint32_t i = line * BSXE_COH_LINE_WORDS + w;
            if (v[i] != bsxe_coh_expect(i)) {
                bad++;
                if (first == UINT32_MAX)
                    first = i;
            }
        }
        wrong += bad;
        stale += bad != 0;
    }
    char hex[65];
    bsxe_sha256_hex(v, BSXE_COH_N * 4u, hex);
    jf(j, ",\"n\":%u,\"wrong\":%u,\"stale_lines\":%u,\"lines\":%u,\"sha256\":\"%s\"", BSXE_COH_N, wrong, stale,
       BSXE_COH_N / BSXE_COH_LINE_WORDS, hex);
    if (first != UINT32_MAX)
        jf(j, ",\"first_wrong\":{\"index\":%u,\"got\":%u,\"want\":%u}", first, v[first], bsxe_coh_expect(first));
    if (c->dump) {
        char name[64];
        snprintf(name, sizeof(name), "coh-type%u.bin", type);
        if (write_file(c->dump, name, v, BSXE_COH_N * 4u))
            code = EXIT_SETUP;
    }
    code = max_code(code, verdict(c, gpu, wrong != 0));
out:
    submit_destroy(c, &s);
    compute_destroy(c, &k);
    buf_destroy(c, &b);
    return code;
}

static int test_coh(struct ctx *c, struct json *j)
{
    int code = EXIT_PASS;
    uint32_t tested = 0;
    jf(j, ",\"checked\":%s,\"types\":[", c->check ? "true" : "false");
    for (uint32_t t = 0; t < c->mem.memoryTypeCount; t++) {
        VkMemoryPropertyFlags f = c->mem.memoryTypes[t].propertyFlags;
        jf(j, "%s{\"type\":%u,\"heap\":%u,", t ? "," : "", t, c->mem.memoryTypes[t].heapIndex);
        jflags(j, f);
        if (!(f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) {
            JLIT(j, ",\"skipped\":\"not-host-visible\"}");
            continue;
        }
        if (c->lost) {
            JLIT(j, ",\"skipped\":\"device-lost\"}");
            continue;
        }
        int ran = 0, type_code = coh_type(c, t, j, &ran);
        jf(j, ",\"exit\":%d}", type_code);
        code = max_code(code, type_code);
        tested += ran != 0;
    }
    jf(j, "],\"tested_types\":%u", tested);
    if (tested == 0)
        code = max_code(code, EXIT_SETUP);
    return code;
}

/* ---- big --------------------------------------------------------------------------------------------------- */

static int test_big(struct ctx *c, struct json *j)
{
    const VkPhysicalDeviceLimits *lim = &c->props.limits;
    const uint32_t groups = BSXE_BIG_N / BIG_GROUP;
    const VkDeviceSize bytes = (VkDeviceSize)BSXE_BIG_N * 4u;
    jf(j, ",\"checked\":%s,\"n\":%u,\"seed\":\"0x%08x\"", c->check ? "true" : "false", BSXE_BIG_N, BSXE_BIG_SEED);
    if (lim->maxComputeWorkGroupCount[0] < groups || lim->maxComputeWorkGroupInvocations < BIG_GROUP ||
        lim->maxComputeWorkGroupSize[0] < BIG_GROUP || lim->maxStorageBufferRange < bytes ||
        lim->maxComputeSharedMemorySize < BIG_GROUP * 4u) {
        JLIT(j, ",\"error\":\"device limits below the kernel's needs\"");
        return EXIT_SETUP;
    }
    struct buf b[4];
    struct compute k;
    struct submit s;
    memset(b, 0, sizeof(b));
    memset(&k, 0, sizeof(k));
    memset(&s, 0, sizeof(s));
    uint32_t *a_ref = malloc(bytes), *b_ref = malloc(bytes), *o_ref = malloc(bytes);
    int code = EXIT_PASS;
    const char *step = "malloc";
    VkResult r = a_ref && b_ref && o_ref ? VK_SUCCESS : VK_ERROR_OUT_OF_HOST_MEMORY;
    const VkDeviceSize sizes[4] = { bytes, bytes, bytes, 4 };
    for (unsigned i = 0; i < 4 && r == VK_SUCCESS; i++)
        r = buf_create(c, sizes[i], VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, UINT32_MAX, &b[i], &step);
    if (r == VK_SUCCESS) {
        bsxe_big_inputs(a_ref, b_ref, BSXE_BIG_N);
        memcpy(b[0].map, a_ref, bytes);
        memcpy(b[1].map, b_ref, bytes);
        uint32_t *o = b[2].map;
        for (uint32_t i = 0; i < BSXE_BIG_N; i++)
            o[i] = POISON;
        *(uint32_t *)b[3].map = 0;
        step = "vkFlushMappedMemoryRanges";
        for (unsigned i = 0; i < 4 && r == VK_SUCCESS; i++)
            r = buf_flush(c, &b[i]);
    }
    if (r == VK_SUCCESS)
        r = compute_create(c, bsxe_spv_big, sizeof(bsxe_spv_big), b, 4, &k, &step);
    if (r == VK_SUCCESS)
        r = submit_begin(c, &s, &step);
    if (r != VK_SUCCESS) {
        jf(j, ",\"step\":\"%s\",\"vk_result\":%d", step, (int)r);
        code = EXIT_SETUP;
        goto out;
    }
    jf(j, ",\"memory_type\":%u", b[2].type);
    c->vkCmdBindPipeline(s.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, k.pipeline);
    c->vkCmdBindDescriptorSets(s.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, k.layout, 0, 1, &k.set, 0, NULL);
    c->vkCmdDispatch(s.cmd, groups, 1, 1);
    barrier_to_host(c, &s, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT);
    int gpu = submit_run(c, &s, BIG_TIMEOUT_NS);
    jsubmit(j, &s);
    for (unsigned i = 2; i < 4 && gpu == EXIT_PASS; i++)
        if (buf_invalidate(c, &b[i]) != VK_SUCCESS)
            gpu = EXIT_GPU;

    uint32_t want_sum = bsxe_big_reference(a_ref, b_ref, o_ref, BSXE_BIG_N);
    const uint32_t *o = b[2].map;
    uint32_t sum = *(const uint32_t *)b[3].map, wrong = 0, first = UINT32_MAX;
    for (uint32_t i = 0; i < BSXE_BIG_N; i++)
        if (o[i] != o_ref[i]) {
            wrong++;
            if (first == UINT32_MAX)
                first = i;
        }
    char hex[65], want_hex[65];
    bsxe_sha256_hex(o, bytes, hex);
    bsxe_sha256_hex(o_ref, bytes, want_hex);
    jf(j, ",\"wrong\":%u,\"sum\":\"0x%08x\",\"want_sum\":\"0x%08x\",\"sha256\":\"%s\",\"want_sha256\":\"%s\"", wrong,
       sum, want_sum, hex, want_hex);
    if (first != UINT32_MAX)
        jf(j, ",\"first_wrong\":{\"index\":%u,\"got\":%u,\"want\":%u}", first, o[first], o_ref[first]);
    if (c->dump && write_file(c->dump, "big-out.bin", o, bytes))
        code = EXIT_SETUP;
    code = max_code(code, verdict(c, gpu, wrong != 0 || sum != want_sum));
out:
    submit_destroy(c, &s);
    compute_destroy(c, &k);
    for (unsigned i = 0; i < 4; i++)
        buf_destroy(c, &b[i]);
    free(a_ref);
    free(b_ref);
    free(o_ref);
    return code;
}

/* ---- render ------------------------------------------------------------------------------------------------ */

struct target {
    VkImage image;
    VkDeviceMemory memory;
    VkImageView view;
    VkRenderPass pass;
    VkFramebuffer framebuffer;
    VkShaderModule vs, fs;
    VkPipelineLayout layout;
    VkPipeline pipeline;
};

static VkResult target_create(struct ctx *c, struct target *t, const char **step)
{
    const VkFormat format = VK_FORMAT_R8G8B8A8_UNORM;
    VkImageCreateInfo ii = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
                             .format = format, .extent = { BSXE_RT_W, BSXE_RT_H, 1 }, .mipLevels = 1,
                             .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                             .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                             .sharingMode = VK_SHARING_MODE_EXCLUSIVE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED };
    VkResult r;
    *step = "vkCreateImage";
    if ((r = c->vkCreateImage(c->dev, &ii, NULL, &t->image)) != VK_SUCCESS)
        return r;
    VkMemoryRequirements mr;
    c->vkGetImageMemoryRequirements(c->dev, t->image, &mr);
    uint32_t type = pick_type(c, mr.memoryTypeBits, 0, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    *step = "memory-type";
    if (type == UINT32_MAX)
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
    VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size,
                                 .memoryTypeIndex = type };
    *step = "vkAllocateMemory";
    if ((r = c->vkAllocateMemory(c->dev, &mai, NULL, &t->memory)) != VK_SUCCESS)
        return r;
    *step = "vkBindImageMemory";
    if ((r = c->vkBindImageMemory(c->dev, t->image, t->memory, 0)) != VK_SUCCESS)
        return r;
    VkImageViewCreateInfo vi = { .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = t->image,
                                 .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = format,
                                 .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
    *step = "vkCreateImageView";
    if ((r = c->vkCreateImageView(c->dev, &vi, NULL, &t->view)) != VK_SUCCESS)
        return r;
    VkAttachmentDescription att = { .format = format, .samples = VK_SAMPLE_COUNT_1_BIT,
                                    .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
                                    .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                                    .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
                                    .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                                    .finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL };
    VkAttachmentReference ref = { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
    VkSubpassDescription sub = { .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS, .colorAttachmentCount = 1,
                                 .pColorAttachments = &ref };
    /* The final layout transition and the colour writes happen before the copy reads the image. */
    VkSubpassDependency deps[2] = {
        { VK_SUBPASS_EXTERNAL, 0, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
          VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, 0 },
        { 0, VK_SUBPASS_EXTERNAL, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
          VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, 0 },
    };
    VkRenderPassCreateInfo rpi = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, .attachmentCount = 1,
                                   .pAttachments = &att, .subpassCount = 1, .pSubpasses = &sub,
                                   .dependencyCount = 2, .pDependencies = deps };
    *step = "vkCreateRenderPass";
    if ((r = c->vkCreateRenderPass(c->dev, &rpi, NULL, &t->pass)) != VK_SUCCESS)
        return r;
    VkFramebufferCreateInfo fbi = { .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = t->pass,
                                    .attachmentCount = 1, .pAttachments = &t->view, .width = BSXE_RT_W,
                                    .height = BSXE_RT_H, .layers = 1 };
    *step = "vkCreateFramebuffer";
    if ((r = c->vkCreateFramebuffer(c->dev, &fbi, NULL, &t->framebuffer)) != VK_SUCCESS)
        return r;

    VkShaderModuleCreateInfo vsi = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                     .codeSize = sizeof(bsxe_spv_render_vert), .pCode = bsxe_spv_render_vert };
    VkShaderModuleCreateInfo fsi = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                     .codeSize = sizeof(bsxe_spv_render_frag), .pCode = bsxe_spv_render_frag };
    *step = "vkCreateShaderModule";
    if ((r = c->vkCreateShaderModule(c->dev, &vsi, NULL, &t->vs)) != VK_SUCCESS ||
        (r = c->vkCreateShaderModule(c->dev, &fsi, NULL, &t->fs)) != VK_SUCCESS)
        return r;
    VkPipelineLayoutCreateInfo pli = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    *step = "vkCreatePipelineLayout";
    if ((r = c->vkCreatePipelineLayout(c->dev, &pli, NULL, &t->layout)) != VK_SUCCESS)
        return r;
    VkPipelineShaderStageCreateInfo stages[2] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
          .module = t->vs, .pName = "main" },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
          .module = t->fs, .pName = "main" },
    };
    VkVertexInputBindingDescription vb = { 0, BSXE_VERTEX_FLOATS * sizeof(float), VK_VERTEX_INPUT_RATE_VERTEX };
    VkVertexInputAttributeDescription va[2] = { { 0, 0, VK_FORMAT_R32G32_SFLOAT, 0 },
                                                { 1, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 2 * sizeof(float) } };
    VkPipelineVertexInputStateCreateInfo vis = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
                                                 .vertexBindingDescriptionCount = 1, .pVertexBindingDescriptions = &vb,
                                                 .vertexAttributeDescriptionCount = 2,
                                                 .pVertexAttributeDescriptions = va };
    VkPipelineInputAssemblyStateCreateInfo ias = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST };
    VkViewport viewport = { 0.0f, 0.0f, (float)BSXE_RT_W, (float)BSXE_RT_H, 0.0f, 1.0f };
    VkRect2D scissor = { { 0, 0 }, { BSXE_RT_W, BSXE_RT_H } };
    VkPipelineViewportStateCreateInfo vps = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
                                              .viewportCount = 1, .pViewports = &viewport, .scissorCount = 1,
                                              .pScissors = &scissor };
    VkPipelineRasterizationStateCreateInfo rs = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .polygonMode = VK_POLYGON_MODE_FILL,
        .cullMode = VK_CULL_MODE_NONE, .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE, .lineWidth = 1.0f };
    VkPipelineMultisampleStateCreateInfo ms = { .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                                .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT };
    VkPipelineColorBlendAttachmentState cba = { .blendEnable = VK_FALSE,
                                                .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                                                  VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT };
    VkPipelineColorBlendStateCreateInfo cbs = { .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                                .attachmentCount = 1, .pAttachments = &cba };
    VkGraphicsPipelineCreateInfo gpi = { .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .stageCount = 2,
                                         .pStages = stages, .pVertexInputState = &vis, .pInputAssemblyState = &ias,
                                         .pViewportState = &vps, .pRasterizationState = &rs,
                                         .pMultisampleState = &ms, .pColorBlendState = &cbs, .layout = t->layout,
                                         .renderPass = t->pass, .subpass = 0 };
    *step = "vkCreateGraphicsPipelines";
    return c->vkCreateGraphicsPipelines(c->dev, VK_NULL_HANDLE, 1, &gpi, NULL, &t->pipeline);
}

static void target_destroy(struct ctx *c, struct target *t)
{
    c->vkDestroyPipeline(c->dev, t->pipeline, NULL);
    c->vkDestroyPipelineLayout(c->dev, t->layout, NULL);
    c->vkDestroyShaderModule(c->dev, t->vs, NULL);
    c->vkDestroyShaderModule(c->dev, t->fs, NULL);
    c->vkDestroyFramebuffer(c->dev, t->framebuffer, NULL);
    c->vkDestroyRenderPass(c->dev, t->pass, NULL);
    c->vkDestroyImageView(c->dev, t->view, NULL);
    c->vkDestroyImage(c->dev, t->image, NULL);
    c->vkFreeMemory(c->dev, t->memory, NULL);
    memset(t, 0, sizeof(*t));
}

static int test_render(struct ctx *c, struct json *j)
{
    const size_t bytes = (size_t)BSXE_RT_W * BSXE_RT_H * 4u;
    char why[256];
    jf(j, ",\"checked\":%s,\"width\":%u,\"height\":%u,\"format\":\"R8G8B8A8_UNORM\"", c->check ? "true" : "false",
       BSXE_RT_W, BSXE_RT_H);
    if (bsxe_scene_check(why, sizeof(why))) {
        JLIT(j, ",");
        jstr(j, "error", why);
        return EXIT_SETUP;
    }
    struct target t;
    struct buf vb, rb;
    struct submit s;
    memset(&t, 0, sizeof(t));
    memset(&vb, 0, sizeof(vb));
    memset(&rb, 0, sizeof(rb));
    memset(&s, 0, sizeof(s));
    uint8_t *want = malloc(bytes);
    int code = EXIT_PASS;
    const char *step = "malloc";
    VkResult r = want ? VK_SUCCESS : VK_ERROR_OUT_OF_HOST_MEMORY;
    if (r == VK_SUCCESS)
        r = target_create(c, &t, &step);
    if (r == VK_SUCCESS)
        r = buf_create(c, BSXE_SCENE_VERTICES * BSXE_VERTEX_FLOATS * sizeof(float), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                       UINT32_MAX, &vb, &step);
    if (r == VK_SUCCESS)
        r = buf_create(c, bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, UINT32_MAX, &rb, &step);
    if (r == VK_SUCCESS) {
        bsxe_scene_vertices(vb.map);
        memset(rb.map, 0xCD, bytes);
        step = "vkFlushMappedMemoryRanges";
        r = buf_flush(c, &vb);
        if (r == VK_SUCCESS)
            r = buf_flush(c, &rb);
    }
    if (r == VK_SUCCESS)
        r = submit_begin(c, &s, &step);
    if (r != VK_SUCCESS) {
        jf(j, ",\"step\":\"%s\",\"vk_result\":%d", step, (int)r);
        code = EXIT_SETUP;
        goto out;
    }
    VkClearValue clear = { .color = { .float32 = { 0.0f, 0.0f, 0.0f, 1.0f } } };
    VkRenderPassBeginInfo rbi = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = t.pass,
                                  .framebuffer = t.framebuffer, .renderArea = { { 0, 0 }, { BSXE_RT_W, BSXE_RT_H } },
                                  .clearValueCount = 1, .pClearValues = &clear };
    VkDeviceSize zero = 0;
    c->vkCmdBeginRenderPass(s.cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    c->vkCmdBindPipeline(s.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, t.pipeline);
    c->vkCmdBindVertexBuffers(s.cmd, 0, 1, &vb.buffer, &zero);
    c->vkCmdDraw(s.cmd, BSXE_SCENE_VERTICES, 1, 0, 0);
    c->vkCmdEndRenderPass(s.cmd);
    VkBufferImageCopy region = { .bufferOffset = 0, .bufferRowLength = 0, .bufferImageHeight = 0,
                                 .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                                 .imageExtent = { BSXE_RT_W, BSXE_RT_H, 1 } };
    c->vkCmdCopyImageToBuffer(s.cmd, t.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb.buffer, 1, &region);
    barrier_to_host(c, &s, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    int gpu = submit_run(c, &s, RENDER_TIMEOUT_NS);
    jsubmit(j, &s);
    if (gpu == EXIT_PASS && buf_invalidate(c, &rb) != VK_SUCCESS)
        gpu = EXIT_GPU;

    bsxe_render_analytic(want);
    const uint8_t *got = rb.map;
    uint32_t wrong = 0, first = UINT32_MAX;
    for (uint32_t p = 0; p < BSXE_RT_W * BSXE_RT_H; p++)
        if (memcmp(got + 4 * (size_t)p, want + 4 * (size_t)p, 4) != 0) {
            wrong++;
            if (first == UINT32_MAX)
                first = p;
        }
    char hex[65], want_hex[65];
    bsxe_sha256_hex(got, bytes, hex);
    bsxe_sha256_hex(want, bytes, want_hex);
    jf(j, ",\"memory_type\":%u,\"wrong_pixels\":%u,\"sha256\":\"%s\",\"want_sha256\":\"%s\"", rb.type, wrong, hex,
       want_hex);
    if (first != UINT32_MAX) {
        const uint8_t *g = got + 4 * (size_t)first, *w = want + 4 * (size_t)first;
        jf(j, ",\"first_wrong\":{\"x\":%u,\"y\":%u,\"got\":[%u,%u,%u,%u],\"want\":[%u,%u,%u,%u]}", first % BSXE_RT_W,
           first / BSXE_RT_W, g[0], g[1], g[2], g[3], w[0], w[1], w[2], w[3]);
    }
    if (c->dump && write_file(c->dump, "render.rgba", got, bytes))
        code = EXIT_SETUP;
    code = max_code(code, verdict(c, gpu, wrong != 0));
out:
    submit_destroy(c, &s);
    buf_destroy(c, &rb);
    buf_destroy(c, &vb);
    target_destroy(c, &t);
    free(want);
    return code;
}

/* ---- info -------------------------------------------------------------------------------------------------- */

static int test_info(struct ctx *c, struct json *j)
{
    JLIT(j, ",\"memory_types\":[");
    for (uint32_t t = 0; t < c->mem.memoryTypeCount; t++) {
        jf(j, "%s{\"type\":%u,\"heap\":%u,", t ? "," : "", t, c->mem.memoryTypes[t].heapIndex);
        jflags(j, c->mem.memoryTypes[t].propertyFlags);
        JLIT(j, "}");
    }
    JLIT(j, "],\"memory_heaps\":[");
    for (uint32_t h = 0; h < c->mem.memoryHeapCount; h++)
        jf(j, "%s{\"heap\":%u,\"size\":%llu,\"flags\":\"0x%x\"}", h ? "," : "", h,
           (unsigned long long)c->mem.memoryHeaps[h].size, c->mem.memoryHeaps[h].flags);
    jf(j, "],\"queue_family\":%u", c->family);
    return EXIT_PASS;
}

/* ---- oracle mode ------------------------------------------------------------------------------------------- */

/* Writes the oracles' expected data to dir (no Vulkan) and one JSON line with their hashes. */
static int run_oracle(const char *dir)
{
    struct json j = { 0 };
    char why[256], hex[65];
    jbegin(&j, "oracle");
    int code = EXIT_PASS;
    const size_t big_bytes = (size_t)BSXE_BIG_N * 4u, rt_bytes = (size_t)BSXE_RT_W * BSXE_RT_H * 4u;
    uint32_t *coh = malloc(BSXE_COH_N * 4u), *a = malloc(big_bytes), *b = malloc(big_bytes), *o = malloc(big_bytes);
    uint8_t *rgba = malloc(rt_bytes);
    float vertices[BSXE_SCENE_VERTICES * BSXE_VERTEX_FLOATS];
    if (!coh || !a || !b || !o || !rgba) {
        JLIT(&j, ",\"error\":\"out of memory\"");
        code = 1;
        goto out;
    }
    int scene = bsxe_scene_check(why, sizeof(why));
    jf(&j, ",\"scene_check\":%s", scene ? "false" : "true");
    if (scene) {
        JLIT(&j, ",");
        jstr(&j, "error", why);
        code = EXIT_SETUP;
    }
    for (uint32_t i = 0; i < BSXE_COH_N; i++)
        coh[i] = bsxe_coh_expect(i);
    bsxe_sha256_hex(coh, BSXE_COH_N * 4u, hex);
    jf(&j, ",\"coh\":{\"n\":%u,\"sha256\":\"%s\"}", BSXE_COH_N, hex);
    bsxe_big_inputs(a, b, BSXE_BIG_N);
    uint32_t sum = bsxe_big_reference(a, b, o, BSXE_BIG_N);
    bsxe_sha256_hex(o, big_bytes, hex);
    jf(&j, ",\"big\":{\"n\":%u,\"seed\":\"0x%08x\",\"sum\":\"0x%08x\",\"sha256\":\"%s\"", BSXE_BIG_N, BSXE_BIG_SEED,
       sum, hex);
    bsxe_sha256_hex(a, big_bytes, hex);
    jf(&j, ",\"a_sha256\":\"%s\"", hex);
    bsxe_sha256_hex(b, big_bytes, hex);
    jf(&j, ",\"b_sha256\":\"%s\"}", hex);
    bsxe_render_analytic(rgba);
    bsxe_sha256_hex(rgba, rt_bytes, hex);
    jf(&j, ",\"render\":{\"width\":%u,\"height\":%u,\"sha256\":\"%s\"}", BSXE_RT_W, BSXE_RT_H, hex);
    bsxe_scene_vertices(vertices);
    if (write_file(dir, "coh-expected.bin", coh, BSXE_COH_N * 4u) || write_file(dir, "big-a.bin", a, big_bytes) ||
        write_file(dir, "big-b.bin", b, big_bytes) || write_file(dir, "big-out.bin", o, big_bytes) ||
        write_file(dir, "render.rgba", rgba, rt_bytes) || write_file(dir, "vertices.f32", vertices, sizeof(vertices)))
        code = max_code(code, EXIT_SETUP);
out:
    free(coh);
    free(a);
    free(b);
    free(o);
    free(rgba);
    code = jend(&j, code);
    free(j.p);
    return code;
}

/* ---- main -------------------------------------------------------------------------------------------------- */

static int usage(const char *why)
{
    struct json j = { 0 };
    jbegin(&j, "usage");
    JLIT(&j, ",");
    jstr(&j, "error", why);
    fprintf(stderr, "bsxe-vk: %s\nusage: bsxe-vk [--icd PATH] [--device N] [--no-check] [--dump DIR] "
                    "{info|coh|big|render|all}...\n       bsxe-vk --oracle DIR\n", why);
    int code = jend(&j, EXIT_USAGE);
    free(j.p);
    return code;
}

int main(int argc, char **argv)
{
    struct ctx c;
    memset(&c, 0, sizeof(c));
    c.check = 1;
    const char *icd = getenv("BSXE_VK_ICD"), *oracle = NULL;
    int icd_flag = 0;
    uint32_t device = 0;
    enum { T_INFO = 1, T_COH = 2, T_BIG = 4, T_RENDER = 8 };
    unsigned tests = 0;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--icd") == 0 && i + 1 < argc) {
            icd = argv[++i];
            icd_flag = 1;
        }
        else if (strcmp(a, "--dump") == 0 && i + 1 < argc)
            c.dump = argv[++i];
        else if (strcmp(a, "--oracle") == 0 && i + 1 < argc)
            oracle = argv[++i];
        else if (strcmp(a, "--device") == 0 && i + 1 < argc) {
            char *end;
            unsigned long v = strtoul(argv[++i], &end, 10);
            if (*end || v > 15)
                return usage("bad --device");
            device = (uint32_t)v;
        } else if (strcmp(a, "--no-check") == 0)
            c.check = 0;
        else if (strcmp(a, "info") == 0)
            tests |= T_INFO;
        else if (strcmp(a, "coh") == 0)
            tests |= T_COH;
        else if (strcmp(a, "big") == 0)
            tests |= T_BIG;
        else if (strcmp(a, "render") == 0)
            tests |= T_RENDER;
        else if (strcmp(a, "all") == 0)
            tests |= T_COH | T_BIG | T_RENDER;
        else
            return usage("unknown argument");
    }
    if (oracle)
        return tests || icd_flag ? usage("--oracle takes no tests or ICD") : run_oracle(oracle);
    if (!tests)
        return usage("no test named");
    if (!icd || !*icd)
        return usage("no ICD: pass --icd or set BSXE_VK_ICD");

    struct json j = { 0 };
    char why[1024] = "";
    int code = EXIT_PASS;
    jbegin(&j, "setup");
    if (load_icd(&c, icd, why, sizeof(why))) {
        JLIT(&j, ",");
        jsetup_error(&j, "icd", VK_ERROR_INCOMPATIBLE_DRIVER, why);
        jdevice(&j, &c);
        code = jend(&j, EXIT_SETUP);
        free(j.p);
        return code;
    }
    JLIT(&j, ",");
    int setup = create_device(&c, device, &j);
    if (setup != EXIT_PASS) {
        jdevice(&j, &c);
        code = jend(&j, setup);
        destroy_device(&c);
        free(j.p);
        return code;
    }

    static const struct {
        unsigned bit;
        const char *name;
        int (*run)(struct ctx *, struct json *);
    } table[] = { { T_INFO, "info", test_info }, { T_COH, "coh", test_coh }, { T_BIG, "big", test_big },
                  { T_RENDER, "render", test_render } };
    for (size_t t = 0; t < sizeof(table) / sizeof(table[0]); t++) {
        if (!(tests & table[t].bit))
            continue;
        jbegin(&j, table[t].name);
        jdevice(&j, &c);
        int test_code;
        if (c.lost) {
            JLIT(&j, ",\"skipped\":\"device-lost\"");
            test_code = EXIT_GPU;
        } else {
            test_code = table[t].run(&c, &j);
        }
        code = max_code(code, jend(&j, test_code));
    }
    destroy_device(&c);
    free(j.p);
    return code;
}
