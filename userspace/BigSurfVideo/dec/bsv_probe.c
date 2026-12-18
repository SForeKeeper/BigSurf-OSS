// bsv-probe (#112 stage V1): what an ANV build offers for Vulkan Video decode.
// Loads the ICD with dlopen (no Khronos loader), sets ANV_DEBUG=video-decode before the instance is created (ANV's
// decode gate, anv_physical_device.c), and prints: the device's video extensions, its queue families' video codec
// operations, and per profile (H.264 High, HEVC Main / Main 10, AV1 Main 8 / 10-bit, VP9 profile 0 / 2) the
// capabilities and decode output formats. Then it creates a device on the decode queue family and, per supported
// profile, a video session with its memory bound. On the host it runs over the xe noop drm-shim (fake 8086:64a0);
// on the Surface over the real device.
//
//   bsv-probe ICD.dylib
// Exit: 0 instance, device and every session of a supported profile created; 1 otherwise; 2 usage.
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#define VK_OK(x) ((x) == VK_SUCCESS)

static PFN_vkGetInstanceProcAddr gipa;
static VkInstance inst;
#define IFN(name) PFN_##name name = (PFN_##name)gipa(inst, #name)

typedef struct {
    const char *name, *ext;
    VkVideoCodecOperationFlagBitsKHR op;
    unsigned bits;
    union { VkVideoDecodeH264ProfileInfoKHR h264; VkVideoDecodeH265ProfileInfoKHR h265;
            VkVideoDecodeAV1ProfileInfoKHR av1; VkVideoDecodeVP9ProfileInfoKHR vp9; } codec;
    int supported;
    VkVideoCapabilitiesKHR caps;
    VkFormat out_format;
} profile;

static void make_profile(profile *p, VkVideoProfileInfoKHR *info)
{
    memset(info, 0, sizeof *info);
    info->sType = VK_STRUCTURE_TYPE_VIDEO_PROFILE_INFO_KHR;
    info->pNext = &p->codec;
    info->videoCodecOperation = p->op;
    info->chromaSubsampling = VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR;
    info->lumaBitDepth = info->chromaBitDepth = p->bits == 10 ? VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR : VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR;
}

static const char *result_name(VkResult r)
{
    switch (r) {
    case VK_SUCCESS: return "VK_SUCCESS";
    case VK_ERROR_VIDEO_PROFILE_OPERATION_NOT_SUPPORTED_KHR: return "PROFILE_OPERATION_NOT_SUPPORTED";
    case VK_ERROR_VIDEO_PROFILE_CODEC_NOT_SUPPORTED_KHR: return "PROFILE_CODEC_NOT_SUPPORTED";
    case VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR: return "PROFILE_FORMAT_NOT_SUPPORTED";
    case VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR: return "PICTURE_LAYOUT_NOT_SUPPORTED";
    case VK_ERROR_VIDEO_STD_VERSION_NOT_SUPPORTED_KHR: return "STD_VERSION_NOT_SUPPORTED";
    case VK_ERROR_FEATURE_NOT_PRESENT: return "FEATURE_NOT_PRESENT";
    case VK_ERROR_EXTENSION_NOT_PRESENT: return "EXTENSION_NOT_PRESENT";
    case VK_ERROR_INITIALIZATION_FAILED: return "INITIALIZATION_FAILED";
    case VK_ERROR_OUT_OF_DEVICE_MEMORY: return "OUT_OF_DEVICE_MEMORY";
    default: return "other";
    }
}

int main(int argc, char **argv)
{
    if (argc != 2) { fprintf(stderr, "usage: bsv-probe ICD.dylib\n"); return 2; }
    const char *dbg = getenv("ANV_DEBUG");
    if (!dbg || !strstr(dbg, "video-decode")) {
        char v[256]; snprintf(v, sizeof v, "%s%svideo-decode", dbg ? dbg : "", dbg && *dbg ? "," : "");
        setenv("ANV_DEBUG", v, 1);
    }
    printf("ANV_DEBUG=%s\n", getenv("ANV_DEBUG"));
    void *lib = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!lib) { printf("dlopen: %s\n", dlerror()); return 1; }
    VkResult (*negotiate)(uint32_t *) = (VkResult (*)(uint32_t *))dlsym(lib, "vk_icdNegotiateLoaderICDInterfaceVersion");
    gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vk_icdGetInstanceProcAddr");
    if (!gipa) gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
    if (!gipa) { printf("no vk_icdGetInstanceProcAddr in %s\n", argv[1]); return 1; }
    if (negotiate) { uint32_t v = 5; negotiate(&v); }

    IFN(vkCreateInstance);
    const VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "bsv-probe",
                                    .apiVersion = VK_API_VERSION_1_3 };
    const VkInstanceCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app };
    VkResult r = vkCreateInstance(&ici, NULL, &inst);
    if (!VK_OK(r)) { printf("vkCreateInstance -> %d\n", r); return 1; }
    IFN(vkEnumeratePhysicalDevices); IFN(vkGetPhysicalDeviceProperties); IFN(vkEnumerateDeviceExtensionProperties);
    IFN(vkGetPhysicalDeviceQueueFamilyProperties2); IFN(vkGetPhysicalDeviceVideoCapabilitiesKHR);
    IFN(vkGetPhysicalDeviceVideoFormatPropertiesKHR); IFN(vkCreateDevice); IFN(vkGetDeviceProcAddr);
    IFN(vkGetPhysicalDeviceMemoryProperties); IFN(vkDestroyInstance);
    uint32_t n = 1; VkPhysicalDevice pd = VK_NULL_HANDLE;
    r = vkEnumeratePhysicalDevices(inst, &n, &pd);
    if ((r != VK_SUCCESS && r != VK_INCOMPLETE) || !n) { printf("no physical device (%d)\n", r); return 1; }
    VkPhysicalDeviceProperties props; vkGetPhysicalDeviceProperties(pd, &props);
    printf("device: %s (%04x:%04x), API %u.%u.%u\n", props.deviceName, props.vendorID, props.deviceID,
           VK_API_VERSION_MAJOR(props.apiVersion), VK_API_VERSION_MINOR(props.apiVersion), VK_API_VERSION_PATCH(props.apiVersion));

    uint32_t ne = 0; vkEnumerateDeviceExtensionProperties(pd, NULL, &ne, NULL);
    VkExtensionProperties *ext = calloc(ne, sizeof *ext);
    vkEnumerateDeviceExtensionProperties(pd, NULL, &ne, ext);
    printf("video extensions:");
    for (uint32_t i = 0; i < ne; i++) if (strstr(ext[i].extensionName, "video")) printf(" %s", ext[i].extensionName);
    printf("\n");
#define HAS_EXT(e) ({ int _h = 0; for (uint32_t _i = 0; _i < ne; _i++) _h |= !strcmp(ext[_i].extensionName, e); _h; })

    uint32_t nq = 0; vkGetPhysicalDeviceQueueFamilyProperties2(pd, &nq, NULL);
    VkQueueFamilyProperties2 qf[16]; VkQueueFamilyVideoPropertiesKHR qv[16];
    if (nq > 16) nq = 16;
    for (uint32_t i = 0; i < nq; i++) {
        qv[i] = (VkQueueFamilyVideoPropertiesKHR){ .sType = VK_STRUCTURE_TYPE_QUEUE_FAMILY_VIDEO_PROPERTIES_KHR };
        qf[i] = (VkQueueFamilyProperties2){ .sType = VK_STRUCTURE_TYPE_QUEUE_FAMILY_PROPERTIES_2, .pNext = &qv[i] };
    }
    vkGetPhysicalDeviceQueueFamilyProperties2(pd, &nq, qf);
    int decode_family = -1;
    for (uint32_t i = 0; i < nq; i++) {
        const VkQueueFlags f = qf[i].queueFamilyProperties.queueFlags;
        printf("queue family %u: flags 0x%x, %u queues, video codec operations 0x%x\n", i, (unsigned)f,
               qf[i].queueFamilyProperties.queueCount, (unsigned)qv[i].videoCodecOperations);
        if ((f & VK_QUEUE_VIDEO_DECODE_BIT_KHR) && decode_family < 0) decode_family = (int)i;
    }

    profile pr[] = {
        { "H.264 High", VK_KHR_VIDEO_DECODE_H264_EXTENSION_NAME, VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR, 8,
          .codec.h264 = { VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_PROFILE_INFO_KHR, NULL, STD_VIDEO_H264_PROFILE_IDC_HIGH,
                          VK_VIDEO_DECODE_H264_PICTURE_LAYOUT_PROGRESSIVE_KHR } },
        { "HEVC Main", VK_KHR_VIDEO_DECODE_H265_EXTENSION_NAME, VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR, 8,
          .codec.h265 = { VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_PROFILE_INFO_KHR, NULL, STD_VIDEO_H265_PROFILE_IDC_MAIN } },
        { "HEVC Main 10", VK_KHR_VIDEO_DECODE_H265_EXTENSION_NAME, VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR, 10,
          .codec.h265 = { VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_PROFILE_INFO_KHR, NULL, STD_VIDEO_H265_PROFILE_IDC_MAIN_10 } },
        { "AV1 Main 8-bit", VK_KHR_VIDEO_DECODE_AV1_EXTENSION_NAME, VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR, 8,
          .codec.av1 = { VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_PROFILE_INFO_KHR, NULL, STD_VIDEO_AV1_PROFILE_MAIN, VK_FALSE } },
        { "AV1 Main 10-bit", VK_KHR_VIDEO_DECODE_AV1_EXTENSION_NAME, VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR, 10,
          .codec.av1 = { VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_PROFILE_INFO_KHR, NULL, STD_VIDEO_AV1_PROFILE_MAIN, VK_FALSE } },
        { "VP9 profile 0", VK_KHR_VIDEO_DECODE_VP9_EXTENSION_NAME, VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR, 8,
          .codec.vp9 = { VK_STRUCTURE_TYPE_VIDEO_DECODE_VP9_PROFILE_INFO_KHR, NULL, STD_VIDEO_VP9_PROFILE_0 } },
        { "VP9 profile 2", VK_KHR_VIDEO_DECODE_VP9_EXTENSION_NAME, VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR, 10,
          .codec.vp9 = { VK_STRUCTURE_TYPE_VIDEO_DECODE_VP9_PROFILE_INFO_KHR, NULL, STD_VIDEO_VP9_PROFILE_2 } },
    };
    const size_t np = sizeof pr / sizeof pr[0];
    for (size_t i = 0; i < np; i++) {
        profile *p = &pr[i];
        if (!HAS_EXT(p->ext)) { printf("profile %s: %s not offered\n", p->name, p->ext); continue; }
        VkVideoProfileInfoKHR info; make_profile(p, &info);
        union { VkVideoDecodeH264CapabilitiesKHR h264; VkVideoDecodeH265CapabilitiesKHR h265;
                VkVideoDecodeAV1CapabilitiesKHR av1; VkVideoDecodeVP9CapabilitiesKHR vp9; } cc;
        memset(&cc, 0, sizeof cc);
        cc.h264.sType = p->op == VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR ? VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_CAPABILITIES_KHR
                      : p->op == VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR ? VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_CAPABILITIES_KHR
                      : p->op == VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR ? VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_CAPABILITIES_KHR
                      : VK_STRUCTURE_TYPE_VIDEO_DECODE_VP9_CAPABILITIES_KHR;
        VkVideoDecodeCapabilitiesKHR dc = { .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_CAPABILITIES_KHR, .pNext = &cc };
        p->caps = (VkVideoCapabilitiesKHR){ .sType = VK_STRUCTURE_TYPE_VIDEO_CAPABILITIES_KHR, .pNext = &dc };
        r = vkGetPhysicalDeviceVideoCapabilitiesKHR(pd, &info, &p->caps);
        if (!VK_OK(r)) { printf("profile %s: capabilities %s (%d)\n", p->name, result_name(r), r); continue; }
        p->caps.pNext = NULL;
        printf("profile %s: max %ux%u, min %ux%u, dpb slots %u, active refs %u, decode flags 0x%x, std %s %u.%u.%u\n",
               p->name, p->caps.maxCodedExtent.width, p->caps.maxCodedExtent.height, p->caps.minCodedExtent.width,
               p->caps.minCodedExtent.height, p->caps.maxDpbSlots, p->caps.maxActiveReferencePictures, (unsigned)dc.flags,
               p->caps.stdHeaderVersion.extensionName, VK_API_VERSION_MAJOR(p->caps.stdHeaderVersion.specVersion),
               VK_API_VERSION_MINOR(p->caps.stdHeaderVersion.specVersion), VK_API_VERSION_PATCH(p->caps.stdHeaderVersion.specVersion));
        const VkVideoProfileListInfoKHR list = { .sType = VK_STRUCTURE_TYPE_VIDEO_PROFILE_LIST_INFO_KHR, .profileCount = 1, .pProfiles = &info };
        const VkPhysicalDeviceVideoFormatInfoKHR fi = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_FORMAT_INFO_KHR, .pNext = &list,
            .imageUsage = VK_IMAGE_USAGE_VIDEO_DECODE_DST_BIT_KHR | VK_IMAGE_USAGE_TRANSFER_SRC_BIT };
        uint32_t nf = 0;
        r = vkGetPhysicalDeviceVideoFormatPropertiesKHR(pd, &fi, &nf, NULL);
        VkVideoFormatPropertiesKHR fp[8];
        if (nf > 8) nf = 8;
        for (uint32_t k = 0; k < nf; k++) fp[k] = (VkVideoFormatPropertiesKHR){ .sType = VK_STRUCTURE_TYPE_VIDEO_FORMAT_PROPERTIES_KHR };
        if (VK_OK(r) && nf) r = vkGetPhysicalDeviceVideoFormatPropertiesKHR(pd, &fi, &nf, fp);
        printf("  output formats (%s):", result_name(r));
        for (uint32_t k = 0; k < nf; k++) printf(" %d tiling %d", fp[k].format, fp[k].imageTiling);
        printf("\n");
        if (VK_OK(r) && nf) { p->supported = 1; p->out_format = fp[0].format; }
    }

    if (decode_family < 0) { printf("no video decode queue family\n"); vkDestroyInstance(inst, NULL); return 1; }
    const char *dev_ext[8]; uint32_t nde = 0;
    dev_ext[nde++] = VK_KHR_VIDEO_QUEUE_EXTENSION_NAME;
    dev_ext[nde++] = VK_KHR_VIDEO_DECODE_QUEUE_EXTENSION_NAME;
    const char *codec_ext[] = { VK_KHR_VIDEO_DECODE_H264_EXTENSION_NAME, VK_KHR_VIDEO_DECODE_H265_EXTENSION_NAME,
                                VK_KHR_VIDEO_DECODE_AV1_EXTENSION_NAME, VK_KHR_VIDEO_DECODE_VP9_EXTENSION_NAME };
    for (size_t i = 0; i < 4; i++) if (HAS_EXT(codec_ext[i])) dev_ext[nde++] = codec_ext[i];
    const float prio = 1.0f;
    const VkDeviceQueueCreateInfo qci = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                                          .queueFamilyIndex = (uint32_t)decode_family, .queueCount = 1, .pQueuePriorities = &prio };
    VkPhysicalDeviceVulkan13Features f13 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, .synchronization2 = VK_TRUE };
    const VkDeviceCreateInfo dci = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &f13, .queueCreateInfoCount = 1,
                                     .pQueueCreateInfos = &qci, .enabledExtensionCount = nde, .ppEnabledExtensionNames = dev_ext };
    VkDevice dev = VK_NULL_HANDLE;
    r = vkCreateDevice(pd, &dci, NULL, &dev);
    printf("device on decode queue family %d with %u extensions: %s (%d)\n", decode_family, nde, result_name(r), r);
    if (!VK_OK(r)) { vkDestroyInstance(inst, NULL); return 1; }
#define DFN(name) PFN_##name name = (PFN_##name)vkGetDeviceProcAddr(dev, #name)
    DFN(vkCreateVideoSessionKHR); DFN(vkDestroyVideoSessionKHR); DFN(vkGetVideoSessionMemoryRequirementsKHR);
    DFN(vkAllocateMemory); DFN(vkFreeMemory); DFN(vkBindVideoSessionMemoryKHR); DFN(vkDestroyDevice);
    VkPhysicalDeviceMemoryProperties mp; vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    int bad = 0;
    for (size_t i = 0; i < np; i++) {
        profile *p = &pr[i];
        if (!p->supported) continue;
        VkVideoProfileInfoKHR info; make_profile(p, &info);
        const VkExtent2D ext2 = { p->caps.maxCodedExtent.width < 1920 ? p->caps.maxCodedExtent.width : 1920,
                                  p->caps.maxCodedExtent.height < 1088 ? p->caps.maxCodedExtent.height : 1088 };
        const VkVideoSessionCreateInfoKHR sci = { .sType = VK_STRUCTURE_TYPE_VIDEO_SESSION_CREATE_INFO_KHR,
            .queueFamilyIndex = (uint32_t)decode_family, .pVideoProfile = &info, .pictureFormat = p->out_format,
            .maxCodedExtent = ext2, .referencePictureFormat = p->out_format, .maxDpbSlots = p->caps.maxDpbSlots,
            .maxActiveReferencePictures = p->caps.maxActiveReferencePictures, .pStdHeaderVersion = &p->caps.stdHeaderVersion };
        VkVideoSessionKHR vs = VK_NULL_HANDLE;
        r = vkCreateVideoSessionKHR(dev, &sci, NULL, &vs);
        if (!VK_OK(r)) { printf("session %s %ux%u: %s (%d)\n", p->name, ext2.width, ext2.height, result_name(r), r); bad = 1; continue; }
        uint32_t nm = 0; vkGetVideoSessionMemoryRequirementsKHR(dev, vs, &nm, NULL);
        VkVideoSessionMemoryRequirementsKHR req[16];
        if (nm > 16) nm = 16;
        for (uint32_t k = 0; k < nm; k++) req[k] = (VkVideoSessionMemoryRequirementsKHR){ .sType = VK_STRUCTURE_TYPE_VIDEO_SESSION_MEMORY_REQUIREMENTS_KHR };
        vkGetVideoSessionMemoryRequirementsKHR(dev, vs, &nm, req);
        VkDeviceMemory mem[16] = {0}; VkBindVideoSessionMemoryInfoKHR bind[16]; VkDeviceSize total = 0;
        int ok = 1;
        for (uint32_t k = 0; k < nm && ok; k++) {
            uint32_t type = 0;
            while (type < mp.memoryTypeCount && !(req[k].memoryRequirements.memoryTypeBits & (1u << type))) type++;
            const VkMemoryAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                              .allocationSize = req[k].memoryRequirements.size, .memoryTypeIndex = type };
            ok = type < mp.memoryTypeCount && VK_OK(vkAllocateMemory(dev, &ai, NULL, &mem[k]));
            bind[k] = (VkBindVideoSessionMemoryInfoKHR){ .sType = VK_STRUCTURE_TYPE_BIND_VIDEO_SESSION_MEMORY_INFO_KHR,
                .memoryBindIndex = req[k].memoryBindIndex, .memory = mem[k], .memorySize = req[k].memoryRequirements.size };
            total += req[k].memoryRequirements.size;
        }
        r = ok ? vkBindVideoSessionMemoryKHR(dev, vs, nm, bind) : VK_ERROR_OUT_OF_DEVICE_MEMORY;
        printf("session %s %ux%u: created, %u memory bindings, %llu bytes, bound %s\n", p->name, ext2.width, ext2.height, nm,
               (unsigned long long)total, result_name(r));
        if (!VK_OK(r)) bad = 1;
        vkDestroyVideoSessionKHR(dev, vs, NULL);
        for (uint32_t k = 0; k < nm; k++) if (mem[k]) vkFreeMemory(dev, mem[k], NULL);
    }
    vkDestroyDevice(dev, NULL);
    vkDestroyInstance(inst, NULL);
    free(ext);
    return bad;
}
