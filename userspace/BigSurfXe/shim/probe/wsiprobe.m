/*
 * bsxe-wsiprobe (host only): drives the window-surface path of an ICD built with the Metal WSI
 * (tools/build-xe-userland.py --platforms macos) the way a Vulkan application does, without the Khronos loader and
 * without a window. It owns a CAMetalLayer that is in no window, so Core Animation hands out real drawables with real
 * IOSurfaces and discards what is presented.
 *
 * Production code this runs: Mesa's src/vulkan/wsi/wsi_common_metal.c with patch 9010 (surface queries, swapchain
 * creation, the import of each drawable's IOSurface pages, the copy command buffer, the fence wait before the
 * present) and ANV underneath it (explicit-linear image, host-pointer memory, the copy, queue submission).
 * tools/tests/test_xe_drm_shim.py runs it on the xe noop drm-shim, where a batch completes without executing: the
 * probe shows that every call succeeds and, through the shim's report, what the path costs in ioctls and that it
 * returns everything at teardown. It cannot show pixels.
 *
 * Scenario: a swapchain at 647x481 (a width whose IOSurface row is longer than width * 4), FRAMES frames; the layer
 * grows to 1024x600, and one more frame on the old swapchain must report VK_SUBOPTIMAL_KHR; a second swapchain at
 * the new size with the first as oldSwapchain, FRAMES frames; teardown in application order. A frame is acquire, a
 * command buffer that moves the image to PRESENT_SRC, present.
 *
 * Prints one JSON line. Exit 0 when every step returned what the scenario expects, 1 otherwise, 2 on usage.
 *
 *   bsxe-wsiprobe [--loader] LIB.dylib [--frames N]      (N 1..64, default 4)
 */
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VK_NO_PROTOTYPES
#define VK_USE_PLATFORM_METAL_EXT
#include <vulkan/vulkan.h>

typedef VkResult (VKAPI_PTR *PFN_negotiate)(uint32_t *version);

static PFN_vkGetInstanceProcAddr gipa;
static VkInstance instance;
static VkDevice device;
static PFN_vkGetDeviceProcAddr gdpa;
static const char *failed_step;         /* the first step that did not return what was expected */
static VkResult failed_result;

#define INSTANCE_FN(name) ((PFN_vk##name)gipa(instance, "vk" #name))
#define DEVICE_FN(name) ((PFN_vk##name)gdpa(device, "vk" #name))

static int expect(const char *name, VkResult got, VkResult want)
{
    if (got == want)
        return 1;
    if (!failed_step) {
        failed_step = name;
        failed_result = got;
    }
    return 0;
}

static int ok(const char *name, VkResult got)
{
    return expect(name, got, VK_SUCCESS);
}

struct frame_objects {
    VkQueue queue;
    VkCommandBuffer cmd;
    VkSemaphore acquired, rendered;
    VkFence fence;
};

/* One application frame on `chain`. Returns vkQueuePresentKHR's result, or the first failing call's. */
static VkResult frame(const struct frame_objects *o, VkSwapchainKHR chain, VkImage *images)
{
    uint32_t index = 0;
    /* 2 s: a layer in no window returns a drawable at once; the timeout only bounds a hang. */
    VkResult r = DEVICE_FN(AcquireNextImageKHR)(device, chain, 2000000000ull, o->acquired, VK_NULL_HANDLE, &index);
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR)
        return r;
    const VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                            .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    if ((r = DEVICE_FN(BeginCommandBuffer)(o->cmd, &begin)) != VK_SUCCESS)
        return r;
    const VkImageMemoryBarrier barrier = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = images[index],
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    DEVICE_FN(CmdPipelineBarrier)(o->cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0,
                                  NULL, 0, NULL, 1, &barrier);
    if ((r = DEVICE_FN(EndCommandBuffer)(o->cmd)) != VK_SUCCESS)
        return r;
    const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    const VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .waitSemaphoreCount = 1,
                                 .pWaitSemaphores = &o->acquired, .pWaitDstStageMask = &stage, .commandBufferCount = 1,
                                 .pCommandBuffers = &o->cmd, .signalSemaphoreCount = 1,
                                 .pSignalSemaphores = &o->rendered};
    if ((r = DEVICE_FN(QueueSubmit)(o->queue, 1, &submit, o->fence)) != VK_SUCCESS)
        return r;
    const VkPresentInfoKHR present = {.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .waitSemaphoreCount = 1,
                                      .pWaitSemaphores = &o->rendered, .swapchainCount = 1, .pSwapchains = &chain,
                                      .pImageIndices = &index};
    const VkResult presented = DEVICE_FN(QueuePresentKHR)(o->queue, &present);
    /* The command buffer is recorded again next frame, so it must have left the queue. */
    if ((r = DEVICE_FN(WaitForFences)(device, 1, &o->fence, VK_TRUE, 10000000000ull)) != VK_SUCCESS)
        return r;
    if ((r = DEVICE_FN(ResetFences)(device, 1, &o->fence)) != VK_SUCCESS)
        return r;
    return presented;
}

/* Creates a swapchain of the surface's current extent and presents `frames` frames on it. Returns the swapchain
 * (VK_NULL_HANDLE when creation failed); *presented counts the frames that returned VK_SUCCESS. */
static VkSwapchainKHR run_swapchain(const struct frame_objects *o, VkPhysicalDevice pd, VkSurfaceKHR surface,
                                    VkSwapchainKHR old, uint32_t frames, VkExtent2D *extent, uint32_t *presented,
                                    VkImage *images)
{
    VkSurfaceCapabilitiesKHR caps;
    if (!ok("surface_capabilities", INSTANCE_FN(GetPhysicalDeviceSurfaceCapabilitiesKHR)(pd, surface, &caps)))
        return VK_NULL_HANDLE;
    *extent = caps.currentExtent;
    const VkSwapchainCreateInfoKHR info = {
        .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, .surface = surface, .minImageCount = caps.minImageCount,
        .imageFormat = VK_FORMAT_B8G8R8A8_UNORM, .imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR,
        .imageExtent = caps.currentExtent, .imageArrayLayers = 1, .imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
        .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE, .preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,
        .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, .presentMode = VK_PRESENT_MODE_FIFO_KHR,
        .clipped = VK_TRUE, .oldSwapchain = old};
    VkSwapchainKHR chain = VK_NULL_HANDLE;
    if (!ok("create_swapchain", DEVICE_FN(CreateSwapchainKHR)(device, &info, NULL, &chain)))
        return VK_NULL_HANDLE;
    uint32_t count = 8;
    if (!ok("swapchain_images", DEVICE_FN(GetSwapchainImagesKHR)(device, chain, &count, images)))
        return chain;
    for (uint32_t f = 0; f < frames; f++) {
        if (!ok("frame", frame(o, chain, images)))
            break;
        (*presented)++;
    }
    return chain;
}

int main(int argc, char **argv)
{
    uint32_t frames = 4;
    int use_loader = 0;
    const char *lib_path = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--loader")) {
            use_loader = 1;
        } else if (!strcmp(argv[i], "--frames") && i + 1 < argc) {
            frames = (uint32_t)strtoul(argv[++i], NULL, 10);
        } else if (!lib_path && argv[i][0] != '-') {
            lib_path = argv[i];
        } else {
            lib_path = NULL;
            break;
        }
    }
    if (!lib_path || frames < 1 || frames > 64) {
        fprintf(stderr, "usage: bsxe-wsiprobe [--loader] LIB.dylib [--frames 1..64]\n");
        return 2;
    }
    @autoreleasepool {
        void *icd = dlopen(lib_path, RTLD_NOW | RTLD_LOCAL);
        if (!icd) {
            fprintf(stderr, "dlopen: %s\n", dlerror());
            return 1;
        }
        if (use_loader) {
            /* Khronos Vulkan-Loader mode (#1037): resolves vkGetInstanceProcAddr from libvulkan.1.dylib, which
             * negotiates with the ICD named in VK_DRIVER_FILES / VK_ICD_FILENAMES and dispatches
             * vkCreateMetalSurfaceEXT to ANV. */
            gipa = (PFN_vkGetInstanceProcAddr)dlsym(icd, "vkGetInstanceProcAddr");
            if (!gipa) {
                fprintf(stderr, "the library is not a Vulkan loader\n");
                return 1;
            }
            PFN_vkEnumerateInstanceExtensionProperties enum_ext =
                (PFN_vkEnumerateInstanceExtensionProperties)gipa(NULL, "vkEnumerateInstanceExtensionProperties");
            uint32_t ext_count = 0;
            if (!enum_ext || !ok("enumerate_instance_extensions", enum_ext(NULL, &ext_count, NULL)) || ext_count == 0) {
                fprintf(stderr, "loader enumerated no instance extensions\n");
                return 1;
            }
            VkExtensionProperties *exts = calloc(ext_count, sizeof(*exts));
            if (!exts || !ok("enumerate_instance_extensions", enum_ext(NULL, &ext_count, exts))) {
                free(exts);
                return 1;
            }
            int has_surface = 0, has_metal = 0;
            for (uint32_t i = 0; i < ext_count; i++) {
                if (!strcmp(exts[i].extensionName, VK_KHR_SURFACE_EXTENSION_NAME))
                    has_surface = 1;
                if (!strcmp(exts[i].extensionName, VK_EXT_METAL_SURFACE_EXTENSION_NAME))
                    has_metal = 1;
            }
            free(exts);
            if (!has_surface || !has_metal) {
                fprintf(stderr, "loader lacks VK_KHR_surface (%d) or VK_EXT_metal_surface (%d)\n",
                        has_surface, has_metal);
                return 1;
            }
        } else {
            PFN_negotiate negotiate = (PFN_negotiate)dlsym(icd, "vk_icdNegotiateLoaderICDInterfaceVersion");
            gipa = (PFN_vkGetInstanceProcAddr)dlsym(icd, "vk_icdGetInstanceProcAddr");
            uint32_t icd_version = 5;   /* the loader interface the Khronos loader 1.3+ offers first */
            if (!gipa || !negotiate || negotiate(&icd_version) != VK_SUCCESS) {
                fprintf(stderr, "the library is not a Vulkan ICD\n");
                return 1;
            }
        }

        const char *instance_extensions[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_EXT_METAL_SURFACE_EXTENSION_NAME};
        const VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_1};
        const VkInstanceCreateInfo instance_info = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
                                                    .pApplicationInfo = &app, .enabledExtensionCount = 2,
                                                    .ppEnabledExtensionNames = instance_extensions};
        VkPhysicalDevice pd = VK_NULL_HANDLE;
        uint32_t one = 1;
        VkSurfaceKHR surface = VK_NULL_HANDLE;
        VkBool32 supported = VK_FALSE;
        uint32_t formats = 0, modes = 0, min_images = 0;
        VkExtent2D first = {0, 0}, second = {0, 0};
        uint32_t presented_first = 0, presented_second = 0;
        VkResult after_resize = VK_ERROR_UNKNOWN;
        VkSwapchainKHR chain_a = VK_NULL_HANDLE, chain_b = VK_NULL_HANDLE;
        VkCommandPool pool = VK_NULL_HANDLE;
        struct frame_objects o = {0};
        VkImage images[8];

        /* No device is set on the layer: an application that leaves it to its Vulkan driver gets the one Mesa's
         * wsi_metal_layer_configure picks (the layer's preferredDevice). */
        CAMetalLayer *layer = [CAMetalLayer layer];
        layer.contentsScale = 1;
        layer.bounds = CGRectMake(0, 0, 647, 481);
        const VkMetalSurfaceCreateInfoEXT surface_info = {.sType = VK_STRUCTURE_TYPE_METAL_SURFACE_CREATE_INFO_EXT,
                                                          .pLayer = layer};

        if (!ok("create_instance", ((PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance"))(&instance_info, NULL,
                                                                                         &instance)))
            goto report;
        /* VK_INCOMPLETE when the shim shows more than one device; the first is enough. */
        VkResult r = INSTANCE_FN(EnumeratePhysicalDevices)(instance, &one, &pd);
        if (!ok("enumerate_devices", r == VK_INCOMPLETE ? VK_SUCCESS : r) || !pd)
            goto report;
        if (!ok("create_metal_surface", INSTANCE_FN(CreateMetalSurfaceEXT)(instance, &surface_info, NULL, &surface)))
            goto report;
        /* Queue family 0 is ANV's graphics family. */
        if (!ok("surface_support", INSTANCE_FN(GetPhysicalDeviceSurfaceSupportKHR)(pd, 0, surface, &supported)) ||
            !ok("surface_formats", INSTANCE_FN(GetPhysicalDeviceSurfaceFormatsKHR)(pd, surface, &formats, NULL)) ||
            !ok("present_modes", INSTANCE_FN(GetPhysicalDeviceSurfacePresentModesKHR)(pd, surface, &modes, NULL)))
            goto report;
        VkSurfaceCapabilitiesKHR caps;
        if (!ok("surface_capabilities", INSTANCE_FN(GetPhysicalDeviceSurfaceCapabilitiesKHR)(pd, surface, &caps)))
            goto report;
        min_images = caps.minImageCount;

        const float priority = 1.0f;
        const VkDeviceQueueCreateInfo queue_info = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                                                    .queueFamilyIndex = 0, .queueCount = 1,
                                                    .pQueuePriorities = &priority};
        const char *device_extensions[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
        const VkDeviceCreateInfo device_info = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
                                                .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue_info,
                                                .enabledExtensionCount = 1,
                                                .ppEnabledExtensionNames = device_extensions};
        if (!ok("create_device", INSTANCE_FN(CreateDevice)(pd, &device_info, NULL, &device)))
            goto report;
        gdpa = INSTANCE_FN(GetDeviceProcAddr);
        DEVICE_FN(GetDeviceQueue)(device, 0, 0, &o.queue);
        const VkCommandPoolCreateInfo pool_info = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                                   .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT};
        const VkSemaphoreCreateInfo semaphore_info = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        const VkFenceCreateInfo fence_info = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        if (!ok("create_command_pool", DEVICE_FN(CreateCommandPool)(device, &pool_info, NULL, &pool)))
            goto teardown;
        const VkCommandBufferAllocateInfo cmd_info = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                                      .commandPool = pool,
                                                      .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                                                      .commandBufferCount = 1};
        if (!ok("allocate_command_buffer", DEVICE_FN(AllocateCommandBuffers)(device, &cmd_info, &o.cmd)) ||
            !ok("create_semaphore", DEVICE_FN(CreateSemaphore)(device, &semaphore_info, NULL, &o.acquired)) ||
            !ok("create_semaphore", DEVICE_FN(CreateSemaphore)(device, &semaphore_info, NULL, &o.rendered)) ||
            !ok("create_fence", DEVICE_FN(CreateFence)(device, &fence_info, NULL, &o.fence)))
            goto teardown;

        chain_a = run_swapchain(&o, pd, surface, VK_NULL_HANDLE, frames, &first, &presented_first, images);
        if (failed_step)
            goto teardown;
        /* The window grows. The old swapchain still presents, and says its extent is no longer the surface's. */
        layer.bounds = CGRectMake(0, 0, 1024, 600);
        after_resize = frame(&o, chain_a, images);
        if (!expect("frame_after_resize", after_resize, VK_SUBOPTIMAL_KHR))
            goto teardown;
        chain_b = run_swapchain(&o, pd, surface, chain_a, frames, &second, &presented_second, images);

    teardown:
        ok("device_wait_idle", DEVICE_FN(DeviceWaitIdle)(device));
        DEVICE_FN(DestroySwapchainKHR)(device, chain_a, NULL);
        DEVICE_FN(DestroySwapchainKHR)(device, chain_b, NULL);
        DEVICE_FN(DestroyFence)(device, o.fence, NULL);
        DEVICE_FN(DestroySemaphore)(device, o.rendered, NULL);
        DEVICE_FN(DestroySemaphore)(device, o.acquired, NULL);
        DEVICE_FN(DestroyCommandPool)(device, pool, NULL);
        DEVICE_FN(DestroyDevice)(device, NULL);
    report:
        if (surface)
            INSTANCE_FN(DestroySurfaceKHR)(instance, surface, NULL);
        if (instance)
            INSTANCE_FN(DestroyInstance)(instance, NULL);
        printf("{\"frames\": %u, \"surface_supported\": %u, \"surface_formats\": %u, \"present_modes\": %u, "
               "\"min_image_count\": %u, \"first\": {\"width\": %u, \"height\": %u, \"presented\": %u}, "
               "\"frame_after_resize\": %d, \"second\": {\"width\": %u, \"height\": %u, \"presented\": %u}, "
               "\"layer_device\": %d, \"failed_step\": %s%s%s, \"failed_result\": %d}\n",
               frames, supported, formats, modes, min_images, first.width, first.height, presented_first,
               (int)after_resize, second.width, second.height, presented_second, layer.device != nil,
               failed_step ? "\"" : "", failed_step ? failed_step : "null", failed_step ? "\"" : "",
               (int)failed_result);
        return failed_step ? 1 : 0;
    }
}
