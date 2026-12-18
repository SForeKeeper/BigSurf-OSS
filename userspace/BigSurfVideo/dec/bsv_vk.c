// The Vulkan Video device on Mesa ANV that libavcodec decodes on (#112 stages V2 and V3): bsv-dec --vk and the
// VideoToolbox decoder's vulkan back end (libbsvdec_vt.dylib) both open it here, so
// the decoder runs the path V2 verified. The ICD is loaded with dlopen (no Khronos loader, no ICD file),
// ANV_DEBUG=video-decode is set before the instance, and the instance and a device with a graphics/transfer and a
// video decode queue family are handed to libavcodec as an AVVulkanDeviceContext.
//
// host_map adds VK_EXT_external_memory_host when the driver has it: av_hwframe_transfer_data then imports the
// destination planes (the VideoToolbox pool's IOSurface pages) as GPU memory and the GPU copies the picture straight
// into them; a plane it cannot import goes through FFmpeg's staging buffer (hwcontext_vulkan.c, host_map_frame).
#include "bsv_vk.h"

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <libavutil/hwcontext_vulkan.h>

static bsv_vk_log_fn g_log;

static const char *const WANT_DEV_EXT[] = {
    VK_KHR_VIDEO_QUEUE_EXTENSION_NAME, VK_KHR_VIDEO_DECODE_QUEUE_EXTENSION_NAME, VK_KHR_VIDEO_DECODE_H264_EXTENSION_NAME,
    VK_KHR_VIDEO_DECODE_H265_EXTENSION_NAME, VK_KHR_VIDEO_DECODE_AV1_EXTENSION_NAME, VK_KHR_VIDEO_DECODE_VP9_EXTENSION_NAME,
    VK_KHR_VIDEO_MAINTENANCE_1_EXTENSION_NAME, VK_KHR_VIDEO_MAINTENANCE_2_EXTENSION_NAME, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME,
    VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME,
};
enum { N_WANT = sizeof WANT_DEV_EXT / sizeof WANT_DEV_EXT[0] };

// Kept for the device's lifetime: libavcodec reads the feature chain and the extension list through the context.
static VkPhysicalDeviceFeatures2 g_f2;
static VkPhysicalDeviceVulkan11Features g_f11;
static VkPhysicalDeviceVulkan12Features g_f12;
static VkPhysicalDeviceVulkan13Features g_f13;
static VkPhysicalDeviceVideoMaintenance1FeaturesKHR g_vm1;
static VkPhysicalDeviceVideoMaintenance2FeaturesKHR g_vm2;
static VkPhysicalDeviceVideoDecodeVP9FeaturesKHR g_vp9;
static const char *g_dev_ext[N_WANT];

static int has_ext(const VkExtensionProperties *e, uint32_t n, const char *name)
{
    for (uint32_t i = 0; i < n; i++) if (!strcmp(e[i].extensionName, name)) return 1;
    return 0;
}

AVBufferRef *bsv_vk_device(const char *icd, int host_map, bsv_vk_log_fn log)
{
    g_log = log;
    const char *dbg = getenv("ANV_DEBUG");
    if (!dbg || !strstr(dbg, "video-decode")) {
        char v[256]; snprintf(v, sizeof v, "%s%svideo-decode", dbg ? dbg : "", dbg && *dbg ? "," : "");
        setenv("ANV_DEBUG", v, 1);
    }
    void *lib = dlopen(icd, RTLD_NOW | RTLD_LOCAL);
    if (!lib) { g_log("dlopen %s: %s", icd, dlerror()); return NULL; }
    VkResult (*negotiate)(uint32_t *) = (VkResult (*)(uint32_t *))dlsym(lib, "vk_icdNegotiateLoaderICDInterfaceVersion");
    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vk_icdGetInstanceProcAddr");
    if (!gipa) gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
    if (!gipa) { g_log("%s exports no vk_icdGetInstanceProcAddr", icd); return NULL; }
    if (negotiate) { uint32_t v = 5; negotiate(&v); }
    VkInstance inst = VK_NULL_HANDLE;
#define IFN(name) PFN_##name name = (PFN_##name)gipa(inst, #name)
    IFN(vkCreateInstance);
    const VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "bsv-dec",
                                    .apiVersion = VK_API_VERSION_1_3 };
    const VkInstanceCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app };
    VkResult r = vkCreateInstance(&ici, NULL, &inst);
    if (r != VK_SUCCESS) { g_log("vkCreateInstance -> %d", r); return NULL; }
    IFN(vkEnumeratePhysicalDevices); IFN(vkEnumerateDeviceExtensionProperties); IFN(vkGetPhysicalDeviceFeatures2);
    IFN(vkGetPhysicalDeviceQueueFamilyProperties2); IFN(vkCreateDevice); IFN(vkGetPhysicalDeviceProperties);
    uint32_t n = 1; VkPhysicalDevice pd = VK_NULL_HANDLE;
    r = vkEnumeratePhysicalDevices(inst, &n, &pd);
    if ((r != VK_SUCCESS && r != VK_INCOMPLETE) || !n) { g_log("no physical device (%d)", r); return NULL; }
    VkPhysicalDeviceProperties props; vkGetPhysicalDeviceProperties(pd, &props);

    uint32_t ne = 0; vkEnumerateDeviceExtensionProperties(pd, NULL, &ne, NULL);
    VkExtensionProperties *ext = calloc(ne ? ne : 1, sizeof *ext);
    vkEnumerateDeviceExtensionProperties(pd, NULL, &ne, ext);
    int nde = 0;
    for (int i = 0; i < N_WANT; i++)
        if (has_ext(ext, ne, WANT_DEV_EXT[i]) && (host_map || strcmp(WANT_DEV_EXT[i], VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME)))
            g_dev_ext[nde++] = WANT_DEV_EXT[i];
    const int vm2 = has_ext(ext, ne, VK_KHR_VIDEO_MAINTENANCE_2_EXTENSION_NAME), vp9 = has_ext(ext, ne, VK_KHR_VIDEO_DECODE_VP9_EXTENSION_NAME);
    const int vm1 = has_ext(ext, ne, VK_KHR_VIDEO_MAINTENANCE_1_EXTENSION_NAME);
    if (host_map) g_log("bsv-vk: picture download %s", has_ext(ext, ne, VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME)
          ? "into imported destination memory (VK_EXT_external_memory_host)" : "through a staging buffer (driver has no VK_EXT_external_memory_host)");
    free(ext);

    uint32_t nq = 0; vkGetPhysicalDeviceQueueFamilyProperties2(pd, &nq, NULL);
    VkQueueFamilyProperties2 qf[16]; VkQueueFamilyVideoPropertiesKHR qv[16];
    if (nq > 16) nq = 16;
    for (uint32_t i = 0; i < nq; i++) {
        qv[i] = (VkQueueFamilyVideoPropertiesKHR){ .sType = VK_STRUCTURE_TYPE_QUEUE_FAMILY_VIDEO_PROPERTIES_KHR };
        qf[i] = (VkQueueFamilyProperties2){ .sType = VK_STRUCTURE_TYPE_QUEUE_FAMILY_PROPERTIES_2, .pNext = &qv[i] };
    }
    vkGetPhysicalDeviceQueueFamilyProperties2(pd, &nq, qf);
    int gfx = -1, dec = -1;
    for (uint32_t i = 0; i < nq; i++) {
        const VkQueueFlags f = qf[i].queueFamilyProperties.queueFlags;
        if (gfx < 0 && (f & VK_QUEUE_GRAPHICS_BIT) && (f & VK_QUEUE_COMPUTE_BIT)) gfx = (int)i;
        if (dec < 0 && (f & VK_QUEUE_VIDEO_DECODE_BIT_KHR) && qv[i].videoCodecOperations) dec = (int)i;
    }
    if (gfx < 0 || dec < 0) { g_log("no graphics (%d) or video decode (%d) queue family", gfx, dec); return NULL; }

    // Every feature the device has, as libavcodec's own device creation does, except robust buffer access.
    g_vp9 = (VkPhysicalDeviceVideoDecodeVP9FeaturesKHR){ .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_DECODE_VP9_FEATURES_KHR };
    g_vm2 = (VkPhysicalDeviceVideoMaintenance2FeaturesKHR){ .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_MAINTENANCE_2_FEATURES_KHR };
    g_vm1 = (VkPhysicalDeviceVideoMaintenance1FeaturesKHR){ .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_MAINTENANCE_1_FEATURES_KHR };
    g_f13 = (VkPhysicalDeviceVulkan13Features){ .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES };
    g_f12 = (VkPhysicalDeviceVulkan12Features){ .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .pNext = &g_f13 };
    g_f11 = (VkPhysicalDeviceVulkan11Features){ .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, .pNext = &g_f12 };
    g_f2 = (VkPhysicalDeviceFeatures2){ .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &g_f11 };
    void **tail = &g_f13.pNext;
    if (vm1) { *tail = &g_vm1; tail = &g_vm1.pNext; }
    if (vm2) { *tail = &g_vm2; tail = &g_vm2.pNext; }
    if (vp9) { *tail = &g_vp9; tail = &g_vp9.pNext; }
    vkGetPhysicalDeviceFeatures2(pd, &g_f2);
    g_f2.features.robustBufferAccess = VK_FALSE;
    g_f13.robustImageAccess = VK_FALSE;

    static float prio[16];
    for (int i = 0; i < 16; i++) prio[i] = 1.0f;
    const uint32_t ngfx = qf[gfx].queueFamilyProperties.queueCount < 16 ? qf[gfx].queueFamilyProperties.queueCount : 16;
    const uint32_t ndec = qf[dec].queueFamilyProperties.queueCount < 16 ? qf[dec].queueFamilyProperties.queueCount : 16;
    const VkDeviceQueueCreateInfo qci[2] = {
        { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = (uint32_t)gfx, .queueCount = ngfx, .pQueuePriorities = prio },
        { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = (uint32_t)dec, .queueCount = ndec, .pQueuePriorities = prio } };
    const VkDeviceCreateInfo dci = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &g_f2, .queueCreateInfoCount = 2,
                                     .pQueueCreateInfos = qci, .enabledExtensionCount = (uint32_t)nde, .ppEnabledExtensionNames = g_dev_ext };
    VkDevice dev = VK_NULL_HANDLE;
    r = vkCreateDevice(pd, &dci, NULL, &dev);
    if (r != VK_SUCCESS) { g_log("vkCreateDevice -> %d", r); return NULL; }
    g_log("bsv-vk: %s (%04x:%04x), queue families graphics %d x%u, decode %d x%u (ops 0x%x), %d device extensions",
            props.deviceName, props.vendorID, props.deviceID, gfx, ngfx, dec, ndec, (unsigned)qv[dec].videoCodecOperations, nde);

    AVBufferRef *ref = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_VULKAN);
    if (!ref) return NULL;
    AVVulkanDeviceContext *vk = ((AVHWDeviceContext *)ref->data)->hwctx;
    vk->get_proc_addr = gipa;
    vk->inst = inst;
    vk->phys_dev = pd;
    vk->act_dev = dev;
    vk->device_features = g_f2;
    vk->enabled_dev_extensions = g_dev_ext;
    vk->nb_enabled_dev_extensions = nde;
    vk->qf[0] = (AVVulkanDeviceQueueFamily){ .idx = gfx, .num = (int)ngfx, .flags = (VkQueueFlagBits)qf[gfx].queueFamilyProperties.queueFlags };
    vk->qf[1] = (AVVulkanDeviceQueueFamily){ .idx = dec, .num = (int)ndec, .flags = VK_QUEUE_VIDEO_DECODE_BIT_KHR,
                                             .video_caps = (VkVideoCodecOperationFlagBitsKHR)qv[dec].videoCodecOperations };
    vk->nb_qf = 2;
    const int e = av_hwdevice_ctx_init(ref);
    if (e < 0) { g_log("av_hwdevice_ctx_init -> %s", av_err2str(e)); av_buffer_unref(&ref); return NULL; }
    return ref;
}

enum AVPixelFormat bsv_vk_pick_format(AVCodecContext *c, const enum AVPixelFormat *fmts)
{
    (void)c;
    for (const enum AVPixelFormat *p = fmts; *p != AV_PIX_FMT_NONE; p++)
        if (*p == AV_PIX_FMT_VULKAN) return *p;
    g_log("bsv-vk: libavcodec offers no Vulkan format for this stream");
    return AV_PIX_FMT_NONE;
}
