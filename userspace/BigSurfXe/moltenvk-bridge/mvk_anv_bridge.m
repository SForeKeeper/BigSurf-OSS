// SPDX-License-Identifier: MIT
/*
 * Drop-in libMoltenVK.dylib replacement bridge to Khronos libvulkan.1.dylib + ANV (#1038).
 *
 * macOS Vulkan applications integrate MoltenVK in two ways:
 *   1. Linking or dlopening libvulkan.1.dylib, which reads a bundled MoltenVK_icd.json;
 *   2. Linking `@rpath/libMoltenVK.dylib` directly (or dlopening it) as a standalone
 *      loader/driver image and calling `vkGetInstanceProcAddr`, `vkCreateInstance`,
 *      `vkCreateMetalSurfaceEXT`, `vkCreateMacOSSurfaceMVK`, and optional `vk*MVK`
 *      configuration hooks without loading Khronos `libvulkan.1.dylib`.
 *
 * `tools/stage-moltenvk-anv.py` compiles this file (together with `mvk_generated_forwards.inc`,
 * generated from the locked `vk.xml` registry for every remaining symbol exported by
 * `libvulkan.1.dylib`) into `@rpath/libMoltenVK.dylib` and places it beside `libvulkan.1.dylib`,
 * `libvulkan_intel.dylib`, `libdrm.2.dylib`, and `intel_icd.<arch>.json` inside a target `.app`.
 *
 * Responsibilities of this shim:
 *   - Point `VK_DRIVER_FILES` / `VK_ICD_FILENAMES` at the sibling ANV ICD manifest before the
 *     Khronos loader initializes (unless the caller already set one), preventing accidental
 *     fallback to a foreign MoltenVK ICD on disk.
 *   - Advertise and translate legacy `VK_MVK_macos_surface` (`vkCreateMacOSSurfaceMVK` on an
 *     `NSView` or `CAMetalLayer`) onto `VK_EXT_metal_surface` (`vkCreateMetalSurfaceEXT`).
 *   - Strip `VK_KHR_portability_enumeration` / `VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR`
 *     when the underlying loader does not advertise portability enumeration, and strip
 *     `VK_KHR_portability_subset` from `vkCreateDevice` when the physical device (ANV) is a full
 *     Vulkan implementation rather than a portability subset.
 *   - Return benign `VK_SUCCESS` responses for optional `vk*MVK` configuration and telemetry
 *     queries so MoltenVK-tuned applications do not fail initialization.
 */

#import <AppKit/AppKit.h>
#import <Foundation/Foundation.h>
#import <QuartzCore/CAMetalLayer.h>

#include <dlfcn.h>
#include <libgen.h>
#include <limits.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define VK_NO_PROTOTYPES
#define VK_USE_PLATFORM_METAL_EXT
#define VK_USE_PLATFORM_MACOS_MVK
#define VK_ENABLE_BETA_EXTENSIONS
#include <vulkan/vulkan.h>

#define MVK_EXPORT __attribute__((visibility("default")))

#if defined(__aarch64__)
#define MVK_DEFAULT_ICD_JSON "intel_icd.aarch64.json"
#else
#define MVK_DEFAULT_ICD_JSON "intel_icd.x86_64.json"
#endif

static pthread_once_t g_init_once = PTHREAD_ONCE_INIT;
static void *g_loader_handle = NULL;
static PFN_vkGetInstanceProcAddr g_loader_gipa = NULL;

static void mvk_bridge_configure_icd_env(const char *self_dir)
{
    const char *override_icd = getenv("MVK_ANV_ICD_JSON");
    if (override_icd && override_icd[0] != '\0') {
        setenv("VK_DRIVER_FILES", override_icd, 1);
        setenv("VK_ICD_FILENAMES", override_icd, 1);
        return;
    }
    if ((getenv("VK_DRIVER_FILES") && getenv("VK_DRIVER_FILES")[0] != '\0') ||
        (getenv("VK_ICD_FILENAMES") && getenv("VK_ICD_FILENAMES")[0] != '\0')) {
        return;
    }
    const char *rel_candidates[] = {
        "../Resources/vulkan/icd.d/" MVK_DEFAULT_ICD_JSON,
        "../share/vulkan/icd.d/" MVK_DEFAULT_ICD_JSON,
        MVK_DEFAULT_ICD_JSON,
        "../Resources/" MVK_DEFAULT_ICD_JSON,
    };
    char candidate[PATH_MAX];
    char resolved[PATH_MAX];
    for (size_t i = 0; i < sizeof(rel_candidates) / sizeof(rel_candidates[0]); i++) {
        int n = snprintf(candidate, sizeof(candidate), "%s/%s", self_dir, rel_candidates[i]);
        if (n <= 0 || (size_t)n >= sizeof(candidate)) {
            continue;
        }
        if (realpath(candidate, resolved) != NULL && access(resolved, R_OK) == 0) {
            setenv("VK_DRIVER_FILES", resolved, 0);
            setenv("VK_ICD_FILENAMES", resolved, 0);
            return;
        }
    }
}

static void mvk_bridge_init(void)
{
    Dl_info info;
    char dir_buf[PATH_MAX];
    const char *self_dir = ".";
    if (dladdr((const void *)&mvk_bridge_init, &info) != 0 && info.dli_fname != NULL) {
        snprintf(dir_buf, sizeof(dir_buf), "%s", info.dli_fname);
        char *d = dirname(dir_buf);
        if (d != NULL) {
            self_dir = d;
        }
    }

    mvk_bridge_configure_icd_env(self_dir);

    const char *override_loader = getenv("MVK_ANV_VULKAN_LOADER");
    if (override_loader && override_loader[0] != '\0') {
        g_loader_handle = dlopen(override_loader, RTLD_NOW | RTLD_LOCAL);
    }
    if (!g_loader_handle) {
        char sibling[PATH_MAX];
        int n = snprintf(sibling, sizeof(sibling), "%s/libvulkan.1.dylib", self_dir);
        if (n > 0 && (size_t)n < sizeof(sibling)) {
            g_loader_handle = dlopen(sibling, RTLD_NOW | RTLD_LOCAL);
        }
    }
    if (!g_loader_handle) {
        g_loader_handle = dlopen("@rpath/libvulkan.1.dylib", RTLD_NOW | RTLD_LOCAL);
    }
    if (!g_loader_handle) {
        g_loader_handle = dlopen("libvulkan.1.dylib", RTLD_NOW | RTLD_LOCAL);
    }
    if (g_loader_handle) {
        g_loader_gipa = (PFN_vkGetInstanceProcAddr)dlsym(g_loader_handle, "vkGetInstanceProcAddr");
    }
}

static void mvk_bridge_ensure_init(void)
{
    pthread_once(&g_init_once, mvk_bridge_init);
}

static PFN_vkVoidFunction mvk_bridge_resolve_loader_symbol(const char *name)
{
    mvk_bridge_ensure_init();
    if (!g_loader_handle) {
        return NULL;
    }
    void *sym = dlsym(g_loader_handle, name);
    if (sym) {
        return (PFN_vkVoidFunction)sym;
    }
    if (g_loader_gipa) {
        return g_loader_gipa(NULL, name);
    }
    return NULL;
}

/* -------------------------------------------------------------------------
 * Optional MoltenVK configuration and telemetry no-op stubs
 * ------------------------------------------------------------------------- */

MVK_EXPORT VkResult VKAPI_CALL vkGetMoltenVKConfigurationMVK(
    VkInstance instance, void *pConfiguration, size_t *pConfigurationSize)
{
    (void)instance;
    if (!pConfigurationSize) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (!pConfiguration) {
        *pConfigurationSize = 256;
        return VK_SUCCESS;
    }
    memset(pConfiguration, 0, *pConfigurationSize);
    return VK_SUCCESS;
}

MVK_EXPORT VkResult VKAPI_CALL vkSetMoltenVKConfigurationMVK(
    VkInstance instance, const void *pConfiguration, const size_t *pConfigurationSize)
{
    (void)instance;
    (void)pConfiguration;
    (void)pConfigurationSize;
    return VK_SUCCESS;
}

MVK_EXPORT void VKAPI_CALL vkGetVersionStringsMVK(
    char *pMoltenVersionStringBuffer, uint32_t moltenVersionStringBufferLength,
    char *pVulkanVersionStringBuffer, uint32_t vulkanVersionStringBufferLength)
{
    if (pMoltenVersionStringBuffer && moltenVersionStringBufferLength > 0) {
        snprintf(pMoltenVersionStringBuffer, moltenVersionStringBufferLength, "BigSurf-ANV-Bridge-1.4.363");
    }
    if (pVulkanVersionStringBuffer && vulkanVersionStringBufferLength > 0) {
        snprintf(pVulkanVersionStringBuffer, vulkanVersionStringBufferLength, "1.4.363");
    }
}

MVK_EXPORT void VKAPI_CALL vkGetPhysicalDeviceMetalFeaturesMVK(
    VkPhysicalDevice physicalDevice, void *pMetalFeatures, size_t *pMetalFeaturesSize)
{
    (void)physicalDevice;
    if (!pMetalFeaturesSize) {
        return;
    }
    if (!pMetalFeatures) {
        *pMetalFeaturesSize = 256;
        return;
    }
    memset(pMetalFeatures, 0, *pMetalFeaturesSize);
}

MVK_EXPORT VkResult VKAPI_CALL vkGetPerformanceStatisticsMVK(
    VkDevice device, void *pPerf, size_t *pPerfSize)
{
    (void)device;
    if (pPerf && pPerfSize) {
        memset(pPerf, 0, *pPerfSize);
    } else if (pPerfSize) {
        *pPerfSize = 256;
    }
    return VK_SUCCESS;
}

/* -------------------------------------------------------------------------
 * Intercepted Vulkan loader & WSI entry points
 * ------------------------------------------------------------------------- */

MVK_EXPORT VkResult VKAPI_CALL vkEnumerateInstanceExtensionProperties(
    const char *pLayerName, uint32_t *pPropertyCount, VkExtensionProperties *pProperties)
{
    mvk_bridge_ensure_init();
    if (!g_loader_gipa) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    PFN_vkEnumerateInstanceExtensionProperties loader_enum =
        (PFN_vkEnumerateInstanceExtensionProperties)g_loader_gipa(NULL, "vkEnumerateInstanceExtensionProperties");
    if (!loader_enum) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (pLayerName != NULL) {
        return loader_enum(pLayerName, pPropertyCount, pProperties);
    }

    uint32_t base_count = 0;
    VkResult res = loader_enum(NULL, &base_count, NULL);
    if (res != VK_SUCCESS) {
        return res;
    }
    VkExtensionProperties *base = base_count ? calloc(base_count, sizeof(*base)) : NULL;
    if (base_count && !base) {
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    if (base_count) {
        res = loader_enum(NULL, &base_count, base);
        if (res != VK_SUCCESS) {
            free(base);
            return res;
        }
    }

    int has_metal = 0, has_mvk_macos = 0, has_portability = 0;
    for (uint32_t i = 0; i < base_count; i++) {
        if (!strcmp(base[i].extensionName, VK_EXT_METAL_SURFACE_EXTENSION_NAME)) {
            has_metal = 1;
        } else if (!strcmp(base[i].extensionName, VK_MVK_MACOS_SURFACE_EXTENSION_NAME)) {
            has_mvk_macos = 1;
        } else if (!strcmp(base[i].extensionName, VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME)) {
            has_portability = 1;
        }
    }

    VkExtensionProperties extras[2];
    uint32_t extra_count = 0;
    if (!has_portability) {
        memset(&extras[extra_count], 0, sizeof(extras[extra_count]));
        snprintf(extras[extra_count].extensionName, VK_MAX_EXTENSION_NAME_SIZE, "%s",
                 VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME);
        extras[extra_count].specVersion = VK_KHR_PORTABILITY_ENUMERATION_SPEC_VERSION;
        extra_count++;
    }
    if (has_metal && !has_mvk_macos) {
        memset(&extras[extra_count], 0, sizeof(extras[extra_count]));
        snprintf(extras[extra_count].extensionName, VK_MAX_EXTENSION_NAME_SIZE, "%s",
                 VK_MVK_MACOS_SURFACE_EXTENSION_NAME);
        extras[extra_count].specVersion = VK_MVK_MACOS_SURFACE_SPEC_VERSION;
        extra_count++;
    }

    uint32_t total = base_count + extra_count;
    if (!pProperties) {
        *pPropertyCount = total;
        free(base);
        return VK_SUCCESS;
    }

    uint32_t cap = *pPropertyCount;
    uint32_t written = 0;
    for (uint32_t i = 0; i < base_count && written < cap; i++) {
        pProperties[written++] = base[i];
    }
    for (uint32_t i = 0; i < extra_count && written < cap; i++) {
        pProperties[written++] = extras[i];
    }
    *pPropertyCount = written;
    free(base);
    return written < total ? VK_INCOMPLETE : VK_SUCCESS;
}

static int mvk_has_ext_in_array(const char *const *names, uint32_t count, const char *needle)
{
    for (uint32_t i = 0; i < count; i++) {
        if (names[i] && strcmp(names[i], needle) == 0) {
            return 1;
        }
    }
    return 0;
}

MVK_EXPORT VkResult VKAPI_CALL vkCreateInstance(
    const VkInstanceCreateInfo *pCreateInfo,
    const VkAllocationCallbacks *pAllocator,
    VkInstance *pInstance)
{
    if (!pCreateInfo || !pInstance) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    mvk_bridge_ensure_init();
    if (!g_loader_gipa) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    PFN_vkCreateInstance loader_create = (PFN_vkCreateInstance)g_loader_gipa(NULL, "vkCreateInstance");
    PFN_vkEnumerateInstanceExtensionProperties loader_enum =
        (PFN_vkEnumerateInstanceExtensionProperties)g_loader_gipa(NULL, "vkEnumerateInstanceExtensionProperties");
    if (!loader_create || !loader_enum) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    int loader_has_portability = 0;
    int loader_has_mvk_macos = 0;
    uint32_t ext_count = 0;
    if (loader_enum(NULL, &ext_count, NULL) == VK_SUCCESS && ext_count > 0) {
        VkExtensionProperties *exts = calloc(ext_count, sizeof(*exts));
        if (exts && loader_enum(NULL, &ext_count, exts) == VK_SUCCESS) {
            for (uint32_t i = 0; i < ext_count; i++) {
                if (!strcmp(exts[i].extensionName, VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME)) {
                    loader_has_portability = 1;
                } else if (!strcmp(exts[i].extensionName, VK_MVK_MACOS_SURFACE_EXTENSION_NAME)) {
                    loader_has_mvk_macos = 1;
                }
            }
        }
        free(exts);
    }

    const char **filtered = NULL;
    uint32_t filtered_count = 0;
    if (pCreateInfo->enabledExtensionCount > 0 && pCreateInfo->ppEnabledExtensionNames) {
        filtered = calloc(pCreateInfo->enabledExtensionCount + 1, sizeof(*filtered));
        if (!filtered) {
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }
        for (uint32_t i = 0; i < pCreateInfo->enabledExtensionCount; i++) {
            const char *ext = pCreateInfo->ppEnabledExtensionNames[i];
            if (!ext) {
                continue;
            }
            if (!strcmp(ext, VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME) && !loader_has_portability) {
                continue;
            }
            if (!strcmp(ext, VK_MVK_MACOS_SURFACE_EXTENSION_NAME) && !loader_has_mvk_macos) {
                if (!mvk_has_ext_in_array(filtered, filtered_count, VK_EXT_METAL_SURFACE_EXTENSION_NAME)) {
                    filtered[filtered_count++] = VK_EXT_METAL_SURFACE_EXTENSION_NAME;
                }
                continue;
            }
            if (!mvk_has_ext_in_array(filtered, filtered_count, ext)) {
                filtered[filtered_count++] = ext;
            }
        }
    }

    VkInstanceCreateInfo local_info = *pCreateInfo;
    local_info.enabledExtensionCount = filtered_count;
    local_info.ppEnabledExtensionNames = filtered;
    if (!loader_has_portability ||
        !mvk_has_ext_in_array(filtered, filtered_count, VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME)) {
        local_info.flags &= ~(VkInstanceCreateFlags)VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
    }

    VkResult res = loader_create(&local_info, pAllocator, pInstance);
    free((void *)filtered);
    return res;
}

MVK_EXPORT VkResult VKAPI_CALL vkCreateDevice(
    VkPhysicalDevice physicalDevice,
    const VkDeviceCreateInfo *pCreateInfo,
    const VkAllocationCallbacks *pAllocator,
    VkDevice *pDevice)
{
    if (!physicalDevice || !pCreateInfo || !pDevice) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    PFN_vkCreateDevice loader_create_dev =
        (PFN_vkCreateDevice)mvk_bridge_resolve_loader_symbol("vkCreateDevice");
    PFN_vkEnumerateDeviceExtensionProperties loader_enum_dev =
        (PFN_vkEnumerateDeviceExtensionProperties)mvk_bridge_resolve_loader_symbol("vkEnumerateDeviceExtensionProperties");
    if (!loader_create_dev) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    int dev_has_portability_subset = 0;
    if (loader_enum_dev) {
        uint32_t dev_ext_count = 0;
        if (loader_enum_dev(physicalDevice, NULL, &dev_ext_count, NULL) == VK_SUCCESS && dev_ext_count > 0) {
            VkExtensionProperties *exts = calloc(dev_ext_count, sizeof(*exts));
            if (exts && loader_enum_dev(physicalDevice, NULL, &dev_ext_count, exts) == VK_SUCCESS) {
                for (uint32_t i = 0; i < dev_ext_count; i++) {
                    if (!strcmp(exts[i].extensionName, "VK_KHR_portability_subset")) {
                        dev_has_portability_subset = 1;
                        break;
                    }
                }
            }
            free(exts);
        }
    }

    const char **filtered = NULL;
    uint32_t filtered_count = 0;
    if (pCreateInfo->enabledExtensionCount > 0 && pCreateInfo->ppEnabledExtensionNames) {
        filtered = calloc(pCreateInfo->enabledExtensionCount, sizeof(*filtered));
        if (!filtered) {
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }
        for (uint32_t i = 0; i < pCreateInfo->enabledExtensionCount; i++) {
            const char *ext = pCreateInfo->ppEnabledExtensionNames[i];
            if (!ext) {
                continue;
            }
            if (!strcmp(ext, "VK_KHR_portability_subset") && !dev_has_portability_subset) {
                continue;
            }
            filtered[filtered_count++] = ext;
        }
    }

    VkDeviceCreateInfo local_info = *pCreateInfo;
    local_info.enabledExtensionCount = filtered_count;
    local_info.ppEnabledExtensionNames = filtered;
    VkResult res = loader_create_dev(physicalDevice, &local_info, pAllocator, pDevice);
    free((void *)filtered);
    return res;
}

MVK_EXPORT VkResult VKAPI_CALL vkCreateMacOSSurfaceMVK(
    VkInstance instance,
    const VkMacOSSurfaceCreateInfoMVK *pCreateInfo,
    const VkAllocationCallbacks *pAllocator,
    VkSurfaceKHR *pSurface)
{
    if (!instance || !pCreateInfo || !pCreateInfo->pView || !pSurface) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    mvk_bridge_ensure_init();
    if (!g_loader_gipa) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    PFN_vkCreateMetalSurfaceEXT create_metal =
        (PFN_vkCreateMetalSurfaceEXT)g_loader_gipa(instance, "vkCreateMetalSurfaceEXT");
    if (!create_metal) {
        return VK_ERROR_EXTENSION_NOT_PRESENT;
    }
    @autoreleasepool {
        id view_or_layer = (__bridge id)pCreateInfo->pView;
        CAMetalLayer *layer = nil;
        if ([view_or_layer isKindOfClass:[CAMetalLayer class]]) {
            layer = (CAMetalLayer *)view_or_layer;
        } else if ([view_or_layer isKindOfClass:[NSView class]]) {
            NSView *view = (NSView *)view_or_layer;
            if (![view.layer isKindOfClass:[CAMetalLayer class]]) {
                CAMetalLayer *created = [CAMetalLayer layer];
                CGFloat scale = view.window ? view.window.backingScaleFactor : 0.0;
                if (scale <= 0.0 && NSScreen.mainScreen) {
                    scale = NSScreen.mainScreen.backingScaleFactor;
                }
                if (scale > 0.0) {
                    created.contentsScale = scale;
                }
                view.layer = created;
                view.wantsLayer = YES;
            }
            layer = (CAMetalLayer *)view.layer;
        }
        if (!layer) {
            return VK_ERROR_NATIVE_WINDOW_IN_USE_KHR;
        }
        const VkMetalSurfaceCreateInfoEXT metal_info = {
            .sType = VK_STRUCTURE_TYPE_METAL_SURFACE_CREATE_INFO_EXT,
            .pNext = NULL,
            .flags = 0,
            .pLayer = layer,
        };
        return create_metal(instance, &metal_info, pAllocator, pSurface);
    }
}

MVK_EXPORT PFN_vkVoidFunction VKAPI_CALL vkGetDeviceProcAddr(VkDevice device, const char *pName);

MVK_EXPORT PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(VkInstance instance, const char *pName)
{
    if (!pName) {
        return NULL;
    }
    mvk_bridge_ensure_init();
    if (!strcmp(pName, "vkGetInstanceProcAddr")) {
        return (PFN_vkVoidFunction)&vkGetInstanceProcAddr;
    }
    if (!strcmp(pName, "vkGetDeviceProcAddr")) {
        return (PFN_vkVoidFunction)&vkGetDeviceProcAddr;
    }
    if (!strcmp(pName, "vkEnumerateInstanceExtensionProperties")) {
        return (PFN_vkVoidFunction)&vkEnumerateInstanceExtensionProperties;
    }
    if (!strcmp(pName, "vkCreateInstance")) {
        return (PFN_vkVoidFunction)&vkCreateInstance;
    }
    if (!strcmp(pName, "vkCreateDevice")) {
        return (PFN_vkVoidFunction)&vkCreateDevice;
    }
    if (!strcmp(pName, "vkCreateMacOSSurfaceMVK")) {
        return (PFN_vkVoidFunction)&vkCreateMacOSSurfaceMVK;
    }
    if (!strcmp(pName, "vkGetMoltenVKConfigurationMVK")) {
        return (PFN_vkVoidFunction)&vkGetMoltenVKConfigurationMVK;
    }
    if (!strcmp(pName, "vkSetMoltenVKConfigurationMVK")) {
        return (PFN_vkVoidFunction)&vkSetMoltenVKConfigurationMVK;
    }
    if (!strcmp(pName, "vkGetVersionStringsMVK")) {
        return (PFN_vkVoidFunction)&vkGetVersionStringsMVK;
    }
    if (!strcmp(pName, "vkGetPhysicalDeviceMetalFeaturesMVK")) {
        return (PFN_vkVoidFunction)&vkGetPhysicalDeviceMetalFeaturesMVK;
    }
    if (!strcmp(pName, "vkGetPerformanceStatisticsMVK")) {
        return (PFN_vkVoidFunction)&vkGetPerformanceStatisticsMVK;
    }
    if (!g_loader_gipa) {
        return NULL;
    }
    return g_loader_gipa(instance, pName);
}

MVK_EXPORT PFN_vkVoidFunction VKAPI_CALL vkGetDeviceProcAddr(VkDevice device, const char *pName)
{
    if (!device || !pName) {
        return NULL;
    }
    if (!strcmp(pName, "vkGetDeviceProcAddr")) {
        return (PFN_vkVoidFunction)&vkGetDeviceProcAddr;
    }
    if (!strcmp(pName, "vkGetPerformanceStatisticsMVK")) {
        return (PFN_vkVoidFunction)&vkGetPerformanceStatisticsMVK;
    }
    static PFN_vkGetDeviceProcAddr loader_gdpa = NULL;
    if (__builtin_expect(loader_gdpa == NULL, 0)) {
        loader_gdpa = (PFN_vkGetDeviceProcAddr)mvk_bridge_resolve_loader_symbol("vkGetDeviceProcAddr");
    }
    return loader_gdpa ? loader_gdpa(device, pName) : NULL;
}

#include "mvk_generated_forwards.inc"
