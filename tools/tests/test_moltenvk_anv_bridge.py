"""Host tests of the MoltenVK-to-ANV replacement bridge and .app bundler (#1038).

Production path exercised: `tools/stage-moltenvk-anv.py` (`build` and `stage-app`) and
`userspace/BigSurfXe/moltenvk-bridge/mvk_anv_bridge.m` compiled for native `arm64`, driving
Khronos `libvulkan.1.dylib` and the `--platforms macos` ANV WSI ICD (`wsi_common_metal.c` with
patch 9010) over `libbsxe_xe_noop_drm_shim.dylib` (`INTEL_STUB_GPU_PLATFORM=lnl`).

Application mismatches injected:
  1. Direct Mach-O two-level link against `@rpath/libMoltenVK.dylib` (no `libvulkan.1.dylib`
     import and no `VK_ICD_FILENAMES` / `VK_DRIVER_FILES` in the caller's environment).
  2. `VK_KHR_portability_enumeration`, `VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR`,
     and legacy `VK_MVK_macos_surface` requested at `vkCreateInstance`, plus
     `VK_KHR_portability_subset` requested at `vkCreateDevice` against ANV (which is a full
     Vulkan 1.4 driver and advertises no portability subset).
  3. Optional `vk*MVK` configuration/version calls (`vkGetVersionStringsMVK`,
     `vkGetMoltenVKConfigurationMVK`, `vkSetMoltenVKConfigurationMVK`) and both
     `vkCreateMetalSurfaceEXT` (`CAMetalLayer`) and `vkCreateMacOSSurfaceMVK` (`NSView`).
"""
import json
import os
from pathlib import Path
import platform
import plistlib
import subprocess
import sys
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
STAGE_TOOL = ROOT / 'tools/stage-moltenvk-anv.py'
SHIM_BUILD_TOOL = ROOT / 'userspace/BigSurfXe/shim/build.py'


def default_arm64_host_dir():
    env_dir = os.environ.get('BSXE_ARM64_WSI_HOST')
    if env_dir:
        return Path(env_dir)
    return ROOT / 'build/vulkan-1037-host-arm64'


APP_SOURCE = r'''
#import <AppKit/AppKit.h>
#import <QuartzCore/CAMetalLayer.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define VK_USE_PLATFORM_METAL_EXT
#define VK_USE_PLATFORM_MACOS_MVK
#include <vulkan/vulkan.h>

/* Optional MoltenVK symbols linked directly from @rpath/libMoltenVK.dylib. */
extern void vkGetVersionStringsMVK(char *mvkBuf, uint32_t mvkLen, char *vkBuf, uint32_t vkLen);
extern VkResult vkGetMoltenVKConfigurationMVK(VkInstance inst, void *cfg, size_t *cfgSize);
extern VkResult vkSetMoltenVKConfigurationMVK(VkInstance inst, const void *cfg, const size_t *cfgSize);

static int run_one_swapchain(VkPhysicalDevice pd, VkDevice dev, VkQueue queue, VkCommandPool pool,
                             VkSurfaceKHR surface, uint32_t *out_w, uint32_t *out_h)
{
    VkBool32 supported = VK_FALSE;
    if (vkGetPhysicalDeviceSurfaceSupportKHR(pd, 0, surface, &supported) != VK_SUCCESS || !supported)
        return -10;
    VkSurfaceCapabilitiesKHR caps;
    if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(pd, surface, &caps) != VK_SUCCESS)
        return -11;
    *out_w = caps.currentExtent.width;
    *out_h = caps.currentExtent.height;

    const VkSwapchainCreateInfoKHR sc_info = {
        .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
        .surface = surface,
        .minImageCount = caps.minImageCount,
        .imageFormat = VK_FORMAT_B8G8R8A8_UNORM,
        .imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR,
        .imageExtent = caps.currentExtent,
        .imageArrayLayers = 1,
        .imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
        .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,
        .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
        .presentMode = VK_PRESENT_MODE_FIFO_KHR,
        .clipped = VK_TRUE,
    };
    VkSwapchainKHR chain = VK_NULL_HANDLE;
    if (vkCreateSwapchainKHR(dev, &sc_info, NULL, &chain) != VK_SUCCESS)
        return -12;

    VkImage images[8];
    uint32_t count = 8;
    if (vkGetSwapchainImagesKHR(dev, chain, &count, images) != VK_SUCCESS || count == 0) {
        vkDestroySwapchainKHR(dev, chain, NULL);
        return -13;
    }

    const VkCommandBufferAllocateInfo cb_info = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkSemaphore acquired = VK_NULL_HANDLE, rendered = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    const VkSemaphoreCreateInfo sem_info = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    const VkFenceCreateInfo fence_info = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    int rc = 0;
    if (vkAllocateCommandBuffers(dev, &cb_info, &cmd) != VK_SUCCESS ||
        vkCreateSemaphore(dev, &sem_info, NULL, &acquired) != VK_SUCCESS ||
        vkCreateSemaphore(dev, &sem_info, NULL, &rendered) != VK_SUCCESS ||
        vkCreateFence(dev, &fence_info, NULL, &fence) != VK_SUCCESS) {
        rc = -14;
        goto out;
    }

    for (int f = 0; f < 3; f++) {
        uint32_t idx = 0;
        VkResult r = vkAcquireNextImageKHR(dev, chain, 2000000000ull, acquired, VK_NULL_HANDLE, &idx);
        if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) {
            rc = -15;
            goto out;
        }
        const VkCommandBufferBeginInfo begin = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
            .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
        };
        vkBeginCommandBuffer(cmd, &begin);
        const VkImageMemoryBarrier barrier = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
            .newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = images[idx],
            .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
        };
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                             VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, NULL, 0, NULL, 1, &barrier);
        vkEndCommandBuffer(cmd);
        const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        const VkSubmitInfo submit = {
            .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
            .waitSemaphoreCount = 1,
            .pWaitSemaphores = &acquired,
            .pWaitDstStageMask = &stage,
            .commandBufferCount = 1,
            .pCommandBuffers = &cmd,
            .signalSemaphoreCount = 1,
            .pSignalSemaphores = &rendered,
        };
        if (vkQueueSubmit(queue, 1, &submit, fence) != VK_SUCCESS) {
            rc = -16;
            goto out;
        }
        const VkPresentInfoKHR present = {
            .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
            .waitSemaphoreCount = 1,
            .pWaitSemaphores = &rendered,
            .swapchainCount = 1,
            .pSwapchains = &chain,
            .pImageIndices = &idx,
        };
        r = vkQueuePresentKHR(queue, &present);
        if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) {
            rc = -17;
            goto out;
        }
        if (vkWaitForFences(dev, 1, &fence, VK_TRUE, 5000000000ull) != VK_SUCCESS ||
            vkResetFences(dev, 1, &fence) != VK_SUCCESS) {
            rc = -18;
            goto out;
        }
    }

out:
    vkDeviceWaitIdle(dev);
    if (fence) vkDestroyFence(dev, fence, NULL);
    if (rendered) vkDestroySemaphore(dev, rendered, NULL);
    if (acquired) vkDestroySemaphore(dev, acquired, NULL);
    if (cmd) vkFreeCommandBuffers(dev, pool, 1, &cmd);
    vkDestroySwapchainKHR(dev, chain, NULL);
    return rc;
}

int main(void)
{
    @autoreleasepool {
        char mvk_ver[64] = {0}, vk_ver[64] = {0};
        vkGetVersionStringsMVK(mvk_ver, sizeof(mvk_ver), vk_ver, sizeof(vk_ver));
        size_t cfg_size = 0;
        uint8_t cfg_buf[512];
        memset(cfg_buf, 0xaa, sizeof(cfg_buf));
        if (vkGetMoltenVKConfigurationMVK(VK_NULL_HANDLE, NULL, &cfg_size) != VK_SUCCESS || cfg_size == 0 ||
            cfg_size > sizeof(cfg_buf) ||
            vkGetMoltenVKConfigurationMVK(VK_NULL_HANDLE, cfg_buf, &cfg_size) != VK_SUCCESS ||
            vkSetMoltenVKConfigurationMVK(VK_NULL_HANDLE, cfg_buf, &cfg_size) != VK_SUCCESS) {
            fprintf(stderr, "MVK configuration query failed\n");
            return 2;
        }

        const char *inst_exts[] = {
            VK_KHR_SURFACE_EXTENSION_NAME,
            VK_MVK_MACOS_SURFACE_EXTENSION_NAME,
            VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME,
        };
        const VkApplicationInfo app = {
            .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
            .pApplicationName = "mvk-bridge-test",
            .apiVersion = VK_API_VERSION_1_2,
        };
        const VkInstanceCreateInfo inst_info = {
            .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
            .flags = VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR,
            .pApplicationInfo = &app,
            .enabledExtensionCount = 3,
            .ppEnabledExtensionNames = inst_exts,
        };
        VkInstance instance = VK_NULL_HANDLE;
        if (vkCreateInstance(&inst_info, NULL, &instance) != VK_SUCCESS) {
            fprintf(stderr, "vkCreateInstance failed\n");
            return 3;
        }

        uint32_t pd_count = 1;
        VkPhysicalDevice pd = VK_NULL_HANDLE;
        VkResult er = vkEnumeratePhysicalDevices(instance, &pd_count, &pd);
        if ((er != VK_SUCCESS && er != VK_INCOMPLETE) || !pd) {
            fprintf(stderr, "vkEnumeratePhysicalDevices failed: %d\n", er);
            vkDestroyInstance(instance, NULL);
            return 4;
        }
        VkPhysicalDeviceProperties props;
        vkGetPhysicalDeviceProperties(pd, &props);

        const float prio = 1.0f;
        const VkDeviceQueueCreateInfo q_info = {
            .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
            .queueFamilyIndex = 0,
            .queueCount = 1,
            .pQueuePriorities = &prio,
        };
        const char *dev_exts[] = {
            VK_KHR_SWAPCHAIN_EXTENSION_NAME,
            "VK_KHR_portability_subset",
        };
        const VkDeviceCreateInfo dev_info = {
            .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
            .queueCreateInfoCount = 1,
            .pQueueCreateInfos = &q_info,
            .enabledExtensionCount = 2,
            .ppEnabledExtensionNames = dev_exts,
        };
        VkDevice dev = VK_NULL_HANDLE;
        if (vkCreateDevice(pd, &dev_info, NULL, &dev) != VK_SUCCESS) {
            fprintf(stderr, "vkCreateDevice failed\n");
            vkDestroyInstance(instance, NULL);
            return 5;
        }

        VkQueue queue = VK_NULL_HANDLE;
        vkGetDeviceQueue(dev, 0, 0, &queue);
        const VkCommandPoolCreateInfo pool_info = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
            .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        };
        VkCommandPool pool = VK_NULL_HANDLE;
        vkCreateCommandPool(dev, &pool_info, NULL, &pool);

        /* 1. Standard VK_EXT_metal_surface on a CAMetalLayer (resolved via vkGetInstanceProcAddr). */
        PFN_vkCreateMetalSurfaceEXT pfnCreateMetal =
            (PFN_vkCreateMetalSurfaceEXT)vkGetInstanceProcAddr(instance, "vkCreateMetalSurfaceEXT");
        CAMetalLayer *layer = [CAMetalLayer layer];
        layer.contentsScale = 1.0;
        layer.bounds = CGRectMake(0, 0, 512, 384);
        const VkMetalSurfaceCreateInfoEXT metal_info = {
            .sType = VK_STRUCTURE_TYPE_METAL_SURFACE_CREATE_INFO_EXT,
            .pLayer = layer,
        };
        VkSurfaceKHR surf_ext = VK_NULL_HANDLE;
        if (!pfnCreateMetal || pfnCreateMetal(instance, &metal_info, NULL, &surf_ext) != VK_SUCCESS) {
            fprintf(stderr, "vkCreateMetalSurfaceEXT failed\n");
            return 6;
        }
        uint32_t w1 = 0, h1 = 0;
        int rc1 = run_one_swapchain(pd, dev, queue, pool, surf_ext, &w1, &h1);
        vkDestroySurfaceKHR(instance, surf_ext, NULL);

        /* 2. Legacy VK_MVK_macos_surface on an NSView (direct symbol import). */
        NSView *view = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 640, 480)];
        CAMetalLayer *view_layer = [CAMetalLayer layer];
        view_layer.contentsScale = 1.0;
        view_layer.bounds = CGRectMake(0, 0, 640, 480);
        view.layer = view_layer;
        view.wantsLayer = YES;
        const VkMacOSSurfaceCreateInfoMVK macos_info = {
            .sType = VK_STRUCTURE_TYPE_MACOS_SURFACE_CREATE_INFO_MVK,
            .pView = (__bridge const void *)view,
        };
        VkSurfaceKHR surf_mvk = VK_NULL_HANDLE;
        if (vkCreateMacOSSurfaceMVK(instance, &macos_info, NULL, &surf_mvk) != VK_SUCCESS) {
            fprintf(stderr, "vkCreateMacOSSurfaceMVK failed\n");
            return 7;
        }
        uint32_t w2 = 0, h2 = 0;
        int rc2 = run_one_swapchain(pd, dev, queue, pool, surf_mvk, &w2, &h2);
        vkDestroySurfaceKHR(instance, surf_mvk, NULL);

        vkDeviceWaitIdle(dev);
        vkDestroyCommandPool(dev, pool, NULL);
        vkDestroyDevice(dev, NULL);
        vkDestroyInstance(instance, NULL);

        printf("{\"mvk_version\": \"%s\", \"device_id\": %u, \"vendor_id\": %u, \"device_name\": \"%s\", "
               "\"ext_rc\": %d, \"ext_extent\": [%u, %u], \"mvk_rc\": %d, \"mvk_extent\": [%u, %u]}\n",
               mvk_ver, props.deviceID, props.vendorID, props.deviceName, rc1, w1, h1, rc2, w2, h2);
        return (rc1 == 0 && rc2 == 0) ? 0 : 8;
    }
}
'''


class MoltenVkAnvBridgeTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.host_dir = default_arm64_host_dir()
        if platform.machine() != 'arm64' or not (cls.host_dir / 'userland/build.json').is_file():
            raise unittest.SkipTest(f'needs native arm64 WSI host stack at {cls.host_dir}')
        cls._tmp = tempfile.TemporaryDirectory(prefix='bsxe-mvk-bridge-test-')
        cls.work = Path(cls._tmp.name)
        env = dict(os.environ, TMPDIR=str(cls.work))

        cls.shim_dir = cls.work / 'shim'
        subprocess.run(
            [sys.executable, '-I', str(SHIM_BUILD_TOOL), '--output', str(cls.shim_dir),
             '--userland', str(cls.host_dir / 'userland')],
            env=env, check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
        )

        cls.bridge_dir = cls.work / 'bridge-arm64'
        subprocess.run(
            [sys.executable, '-I', str(STAGE_TOOL), 'build', '--arch', 'arm64',
             '--arm64-host-dir', str(cls.host_dir), '--output', str(cls.bridge_dir)],
            env=env, check=True, stdout=subprocess.DEVNULL,
        )

    @classmethod
    def tearDownClass(cls):
        if hasattr(cls, '_tmp'):
            cls._tmp.cleanup()

    def test_app_linked_to_rpath_moltenvk_runs_swapchains_on_anv(self):
        app_src = self.work / 'mvk_app.m'
        app_src.write_text(APP_SOURCE)

        orig_app = self.work / 'MVKTestApp.app'
        (orig_app / 'Contents/MacOS').mkdir(parents=True)
        (orig_app / 'Contents/Frameworks').mkdir(parents=True)
        (orig_app / 'Contents/Resources/vulkan/icd.d').mkdir(parents=True)
        (orig_app / 'Contents/Info.plist').write_bytes(plistlib.dumps({
            'CFBundleExecutable': 'MVKTestApp',
            'CFBundleIdentifier': 'org.bigsurf.MVKTestApp',
            'CFBundleName': 'MVKTestApp',
            'CFBundlePackageType': 'APPL',
            'CFBundleShortVersionString': '1.0',
            'CFBundleVersion': '1.0',
            'LSMinimumSystemVersion': '14.4',
        }))
        # Seed a placeholder MoltenVK_icd.json and placeholder dylib as a real MoltenVK bundle does.
        (orig_app / 'Contents/Frameworks/libMoltenVK.dylib').write_bytes(b'placeholder')
        (orig_app / 'Contents/Resources/vulkan/icd.d/MoltenVK_icd.json').write_text(json.dumps({
            'file_format_version': '1.0.0',
            'ICD': {'library_path': '../../../Frameworks/libMoltenVK.dylib', 'api_version': '1.2.0'},
        }))

        env = dict(os.environ, TMPDIR=str(self.work))
        exe = orig_app / 'Contents/MacOS/MVKTestApp'
        subprocess.run([
            'xcrun', 'clang', '-target', 'arm64-apple-macos14.4', '-fobjc-arc',
            '-Wall', '-Wextra', '-Werror',
            f'-I{self.host_dir / "loader/include"}',
            f'-L{self.bridge_dir / "lib"}', '-lMoltenVK',
            '-framework', 'AppKit', '-framework', 'QuartzCore', '-framework', 'Foundation',
            str(app_src), '-o', str(exe),
        ], env=env, check=True)

        # Verify the binary links @rpath/libMoltenVK.dylib and does NOT link libvulkan.1.dylib.
        otool_out = subprocess.check_output(['xcrun', 'otool', '-L', str(exe)], text=True, env=env)
        self.assertIn('@rpath/libMoltenVK.dylib', otool_out)
        self.assertNotIn('libvulkan', otool_out)

        staged_app = self.work / 'MVKTestApp-anv.app'
        stage_out = json.loads(subprocess.check_output([
            sys.executable, '-I', str(STAGE_TOOL), 'stage-app',
            '--app', str(orig_app),
            '--output-app', str(staged_app),
            '--bridge-dir', str(self.bridge_dir),
        ], text=True, env=env))
        self.assertEqual(stage_out['replaced_moltenvk'], ['Contents/Frameworks/libMoltenVK.dylib'])
        self.assertEqual(stage_out['rewritten_manifests'], ['Contents/Resources/vulkan/icd.d/MoltenVK_icd.json'])

        rewritten = json.loads((staged_app / 'Contents/Resources/vulkan/icd.d/MoltenVK_icd.json').read_text())
        self.assertEqual(rewritten['ICD']['library_path'], '../../../Frameworks/libvulkan_intel.dylib')
        subprocess.run(['/usr/bin/codesign', '--verify', '--strict', '--deep', str(staged_app)], check=True)

        # Run without VK_ICD_FILENAMES / VK_DRIVER_FILES so libMoltenVK.dylib discovers the bundled ANV ICD itself.
        shim_report = self.work / 'shim-report.json'
        run_env = {
            'PATH': '/usr/bin:/bin',
            'HOME': str(self.work),
            'TMPDIR': str(self.work),
            'MESA_SHADER_CACHE_DISABLE': 'true',
            'INTEL_STUB_GPU_PLATFORM': 'lnl',
            'DYLD_INSERT_LIBRARIES': str(self.shim_dir / 'libbsxe_xe_noop_drm_shim.dylib'),
            'BSXE_XE_SHIM_REPORT': str(shim_report),
        }
        res = subprocess.run(
            [str(staged_app / 'Contents/MacOS/MVKTestApp')],
            env=run_env, capture_output=True, text=True, timeout=120,
        )
        self.assertEqual(res.returncode, 0, (res.stdout, res.stderr))
        payload = json.loads(res.stdout.strip().splitlines()[-1])
        self.assertEqual(payload['vendor_id'], 0x8086)
        self.assertEqual(payload['device_id'], 0x64a0)
        self.assertEqual(payload['device_name'], 'Intel(R) Graphics (LNL)')
        self.assertIn('BigSurf-ANV-Bridge', payload['mvk_version'])
        self.assertEqual(payload['ext_rc'], 0)
        self.assertEqual(payload['ext_extent'], [512, 384])
        self.assertEqual(payload['mvk_rc'], 0)
        self.assertEqual(payload['mvk_extent'], [640, 480])

        report = json.loads(shim_report.read_text())
        self.assertGreaterEqual(report['features'].get('vm-bind-userptr-accepted', 0), 2)
        for close in report['fake_stats_at_close']:
            for counter in ('bo-live', 'vm-live', 'execq-live', 'umaps-live'):
                self.assertEqual(close[counter], 0, (close['file'], counter))


if __name__ == '__main__':
    unittest.main()
