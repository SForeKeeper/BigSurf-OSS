// Runs the actual bundle's Vulkan backend in a fresh process, without constructing a Metal device.
#include <dlfcn.h>
#include <mach/mach.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "../plugin/nvmtl_vk.h"

int main(int argc, char **argv)
{
    if (argc != 2) return 2;
    void *bundle = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!bundle) { fprintf(stderr, "dlopen: %s\n", dlerror()); return 3; }
    int (*init)(void) = dlsym(bundle, "nvmtl_vk_init");
    const char *(*name)(void) = dlsym(bundle, "nvmtl_vk_device_name");
    int (*create)(size_t, int, nvk_buffer *) = dlsym(bundle, "nvmtl_vk_buffer_create");
    void (*destroy)(nvk_buffer *) = dlsym(bundle, "nvmtl_vk_buffer_destroy");
    int (*shutdown)(void) = dlsym(bundle, "bsmtl_backend_probe_shutdown");
    if (!init || !name || !create || !destroy || !shutdown || init()) { fprintf(stderr, "backend init failed\n"); return 4; }
    nvk_buffer buffer = {0};
    if (create(5u << 20, 1, &buffer)) { fprintf(stderr, "buffer creation failed\n"); return 5; }
    destroy(&buffer);
    if (buffer.buf || buffer.mem) { fprintf(stderr, "buffer not cleared\n"); return 6; }
    printf("{\"backend\":\"initialized\",\"buffer\":\"freed\",\"device\":\"");
    const char *device = name();
    for (; *device; ++device) {
        if (*device == '\\' || *device == '"') putchar('\\');
        if ((unsigned char)*device >= 32) putchar(*device);
    }
    puts("\"}");
    if (shutdown()) {
        void (*counts)(uint64_t *, uint64_t *, uint64_t *, uint64_t *, size_t *) = dlsym(bundle, "nvmtl_vk_counts");
        uint64_t made = 0, gone = 0, images = 0, images_gone = 0; size_t bytes = 0;
        if (counts) counts(&made, &gone, &images, &images_gone, &bytes);
        fprintf(stderr, "backend shutdown failed: buffers %llu/%llu images %llu/%llu bytes %zu\n",
                (unsigned long long)made, (unsigned long long)gone, (unsigned long long)images,
                (unsigned long long)images_gone, bytes);
        return 7;
    }
    if (shutdown() == 0 || init() == 0) { fprintf(stderr, "backend restarted\n"); return 8; }
    return 0;
}
