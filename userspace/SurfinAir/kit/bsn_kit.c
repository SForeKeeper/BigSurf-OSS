/* bsn-kit (#105 N6.2, host only): the kit's frontend library and patched ICD, driven the way the Metal plugin will.
 *
 *   bsn-kit compile <libbigsurf_air2nir.dylib> <manifest> <outdir> <threads> <rounds>
 *       manifest line: id \t stage (vertex|fragment|kernel) \t entry \t AIR path \t constants \t bsn_option flags
 *       (constants "index:MTLDataType:hex,..." as recipes store them, or "-"). Round 1 compiles every line once on one
 *       thread and writes <outdir>/<id>.bsn (or <id>.err); rounds 2..rounds compile every line again on <threads>
 *       threads started together, each result compared byte for byte with round 1's.
 *   bsn-kit anv <libvulkan_intel.dylib> <manifest> <pipeline cache file>
 *       manifest line: id \t container path \t vertex SPIR-V path (fragment containers) or "-"
 *       Creates one pipeline per container on the ICD (loaded with dlopen, no Khronos loader): vertex containers with
 *       rasterizer discard, fragment containers after the SPIR-V vertex stage, kernels as compute pipelines; the
 *       layout is the plugin's, from the sidecar. The VkPipelineCache is read from the file when it exists and written
 *       back; creation feedback says whether each pipeline came from it.
 *   bsn-kit varyings <container>
 *       The fragment inputs of a container's sidecar (location, components, bits, flat), for the vertex stage.
 *   bsn-kit refuse <libvulkan_intel.dylib> <container> <vertex SPIR-V path or ->
 *       The same container as is, with another build id, and with a changed NIR byte under the recorded digest.
 *
 * Every result is one JSON line on stdout; the last line is the summary. Nothing is submitted to a queue. */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bsn.h"

/* ------------------------------------------------------------------------------------------------ small helpers */

static void *read_file(const char *path, size_t *size)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    void *p = malloc(n > 0 ? (size_t)n : 1);
    if (p && fread(p, 1, (size_t)n, f) != (size_t)n) {
        free(p);
        p = NULL;
    }
    fclose(f);
    *size = (size_t)n;
    return p;
}

static int write_file(const char *path, const void *data, size_t size)
{
    FILE *f = fopen(path, "wb");
    if (!f)
        return -1;
    int ok = fwrite(data, 1, size, f) == size;
    return fclose(f) == 0 && ok ? 0 : -1;
}

static void json_string(const char *s)
{
    putchar('"');
    for (; *s; s++) {
        if (*s == '"' || *s == '\\')
            printf("\\%c", *s);
        else if ((unsigned char)*s < 0x20)
            printf("\\u%04x", (unsigned char)*s);
        else
            putchar(*s);
    }
    putchar('"');
}

/* Splits a manifest into lines of tab-separated fields (in place). */
typedef struct {
    char *field[6];
    int n;
} row;

static row *read_manifest(const char *path, int *count)
{
    size_t size;
    char *text = read_file(path, &size);
    if (!text)
        return NULL;
    text = realloc(text, size + 1);
    text[size] = 0;
    int cap = 64, n = 0;
    row *rows = calloc(cap, sizeof *rows);
    for (char *line = strtok(text, "\n"); line; line = strtok(NULL, "\n")) {
        if (n == cap)
            rows = realloc(rows, (cap *= 2) * sizeof *rows);
        row *r = &rows[n++];
        memset(r, 0, sizeof *r);
        for (char *p = line; p && r->n < 6; r->n++) {
            r->field[r->n] = p;
            p = strchr(p, '\t');
            if (p)
                *p++ = 0;
        }
    }
    *count = n;
    return rows;
}

/* ------------------------------------------------------------------------------------------------ compile */

typedef int (*bsn_compile_fn)(const void *, size_t, const char *, uint32_t, const bsn_constant *, uint32_t,
                              const bsn_options *, void **, size_t *, char *, size_t);
static bsn_compile_fn p_compile;
static void (*p_free)(void *, size_t);

typedef struct {
    const char *id, *entry;
    uint32_t stage, flags, n_constants;
    void *air;
    size_t air_size;
    bsn_constant constants[64];
    uint8_t bytes[64][16];
    /* round 1 */
    int rc;
    void *container;
    size_t size;
    char err[1024];
} job;

static int compile_job(const job *j, int *rc, void **out, size_t *size, char *err, size_t err_len)
{
    bsn_options o;
    memset(&o, 0, sizeof o);
    o.size = sizeof o;
    o.flags = j->flags;
    if (j->stage == BSN_STAGE_KERNEL)
        o.local_size[0] = o.local_size[1] = o.local_size[2] = 1;
    *rc = p_compile(j->air, j->air_size, j->entry, j->stage, j->constants, j->n_constants, &o, out, size, err,
                    err_len);
    return *rc;
}

static job *jobs;
static int n_jobs, rounds;
static atomic_int next_job, mismatches, compiled_again;
static pthread_mutex_t gate = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t gate_open = PTHREAD_COND_INITIALIZER;
static int waiting, open_now;

static void *worker(void *arg)
{
    int threads = *(const int *)arg;
    pthread_mutex_lock(&gate);              /* every thread starts compiling at once */
    if (++waiting == threads) {
        open_now = 1;
        pthread_cond_broadcast(&gate_open);
    }
    while (!open_now)
        pthread_cond_wait(&gate_open, &gate);
    pthread_mutex_unlock(&gate);
    for (;;) {
        int k = atomic_fetch_add(&next_job, 1);
        if (k >= n_jobs * (rounds - 1))
            return NULL;
        const job *j = &jobs[k % n_jobs];
        int rc;
        void *out = NULL;
        size_t size = 0;
        char err[1024] = {0};
        compile_job(j, &rc, &out, &size, err, sizeof err);
        int same = rc == j->rc && size == j->size && (!size || memcmp(out, j->container, size) == 0) &&
                   (rc == BSN_OK || strcmp(err, j->err) == 0);
        if (!same) {
            atomic_fetch_add(&mismatches, 1);
            fprintf(stderr, "mismatch: %s rc %d/%d size %zu/%zu\n", j->id, rc, j->rc, size, j->size);
        }
        atomic_fetch_add(&compiled_again, 1);
        if (out)
            p_free(out, size);
    }
}

static int parse_stage(const char *s)
{
    return !strcmp(s, "vertex") ? BSN_STAGE_VERTEX : !strcmp(s, "fragment") ? BSN_STAGE_FRAGMENT
         : !strcmp(s, "kernel") ? BSN_STAGE_KERNEL : -1;
}

static int cmd_compile(int argc, char **argv)
{
    if (argc != 7)
        return 2;
    void *lib = dlopen(argv[2], RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        fprintf(stderr, "dlopen: %s\n", dlerror());
        return 2;
    }
    p_compile = (bsn_compile_fn)dlsym(lib, "bsn_compile");
    p_free = (void (*)(void *, size_t))dlsym(lib, "bsn_free");
    const char *(*build_id)(void) = (const char *(*)(void))dlsym(lib, "bsn_build_id");
    if (!p_compile || !p_free || !build_id)
        return 2;
    row *rows = read_manifest(argv[3], &n_jobs);
    if (!rows)
        return 2;
    const char *outdir = argv[4];
    int threads = atoi(argv[5]);
    rounds = atoi(argv[6]);
    jobs = calloc(n_jobs, sizeof *jobs);
    for (int i = 0; i < n_jobs; i++) {
        job *j = &jobs[i];
        row *r = &rows[i];
        if (r->n != 6 || parse_stage(r->field[1]) < 0) {
            fprintf(stderr, "manifest line %d\n", i + 1);
            return 2;
        }
        j->id = r->field[0];
        j->stage = (uint32_t)parse_stage(r->field[1]);
        j->entry = r->field[2];
        j->air = read_file(r->field[3], &j->air_size);
        j->flags = (uint32_t)strtoul(r->field[5], NULL, 0);
        if (!j->air) {
            fprintf(stderr, "cannot read %s\n", r->field[3]);
            return 2;
        }
        if (strcmp(r->field[4], "-")) {
            for (char *c = strtok(r->field[4], ","); c; c = strtok(NULL, ",")) {
                unsigned index, type;
                char hex[40];
                if (j->n_constants == 64 || sscanf(c, "%u:%u:%39s", &index, &type, hex) != 3 || strlen(hex) > 32)
                    return 2;
                bsn_constant *k = &j->constants[j->n_constants];
                uint8_t *b = j->bytes[j->n_constants++];
                for (size_t h = 0; h < strlen(hex) / 2; h++)
                    sscanf(hex + 2 * h, "%2hhx", &b[h]);
                k->index = index;
                k->type = type;
                k->bytes = b;
                k->size = (uint32_t)(strlen(hex) / 2);
            }
        }
    }
    int ok = 0, refused = 0;
    for (int i = 0; i < n_jobs; i++) {
        job *j = &jobs[i];
        compile_job(j, &j->rc, &j->container, &j->size, j->err, sizeof j->err);
        char path[4096];
        snprintf(path, sizeof path, "%s/%s.%s", outdir, j->id, j->rc == BSN_OK ? "bsn" : "err");
        if (j->rc == BSN_OK ? write_file(path, j->container, j->size) : write_file(path, j->err, strlen(j->err)))
            return 2;
        j->rc == BSN_OK ? ok++ : refused++;
        printf("{\"id\": ");
        json_string(j->id);
        printf(", \"rc\": %d, \"bytes\": %zu, \"error\": ", j->rc, j->size);
        json_string(j->err);
        printf("}\n");
    }
    if (rounds > 1) {
        pthread_t *t = calloc(threads, sizeof *t);
        for (int i = 0; i < threads; i++)
            pthread_create(&t[i], NULL, worker, &threads);
        for (int i = 0; i < threads; i++)
            pthread_join(t[i], NULL);
    }
    printf("{\"summary\": \"compile\", \"build_id\": ");
    json_string(build_id());
    printf(", \"jobs\": %d, \"compiled\": %d, \"refused\": %d, \"threads\": %d, \"concurrent_compiles\": %d, "
           "\"mismatches\": %d}\n", n_jobs, ok, refused, threads, atomic_load(&compiled_again),
           atomic_load(&mismatches));
    return atomic_load(&mismatches) ? 1 : 0;
}

/* ------------------------------------------------------------------------------------------------ ICD */

static PFN_vkGetInstanceProcAddr gipa;
static VkInstance instance;
static VkDevice dev;
static PFN_vkGetDeviceProcAddr gdpa;
#define ILOAD(name) PFN_##name name = (PFN_##name)gipa(instance, #name)
#define DLOAD(name) PFN_##name name = (PFN_##name)gdpa(dev, #name)

static int open_device(const char *icd_path)
{
    void *icd = dlopen(icd_path, RTLD_NOW | RTLD_LOCAL);
    if (!icd) {
        fprintf(stderr, "dlopen: %s\n", dlerror());
        return -1;
    }
    VkResult (*negotiate)(uint32_t *) = (VkResult(*)(uint32_t *))dlsym(icd, "vk_icdNegotiateLoaderICDInterfaceVersion");
    gipa = (PFN_vkGetInstanceProcAddr)dlsym(icd, "vk_icdGetInstanceProcAddr");
    if (!gipa)
        return -1;
    if (negotiate) {
        uint32_t version = 7;
        negotiate(&version);
    }
    ILOAD(vkCreateInstance);
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "bsn-kit",
                             .apiVersion = VK_API_VERSION_1_3};
    VkInstanceCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
    if (vkCreateInstance(&ici, NULL, &instance) != VK_SUCCESS)
        return -1;
    ILOAD(vkEnumeratePhysicalDevices);
    ILOAD(vkGetPhysicalDeviceProperties);
    ILOAD(vkGetPhysicalDeviceFeatures2);
    ILOAD(vkCreateDevice);
    uint32_t n = 1;
    VkPhysicalDevice pd;
    if (vkEnumeratePhysicalDevices(instance, &n, &pd) < 0 || n < 1)
        return -1;
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(pd, &props);
    /* Every core 1.1-1.3 feature the device has, as an application that wants all of them enables them. */
    VkPhysicalDeviceVulkan13Features f13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    VkPhysicalDeviceVulkan12Features f12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .pNext = &f13};
    VkPhysicalDeviceVulkan11Features f11 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, .pNext = &f12};
    VkPhysicalDevicePipelineExecutablePropertiesFeaturesKHR fexe = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_EXECUTABLE_PROPERTIES_FEATURES_KHR, .pNext = &f11};
    VkPhysicalDeviceFeatures2 f = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &fexe};
    vkGetPhysicalDeviceFeatures2(pd, &f);
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = 0,
                                   .queueCount = 1, .pQueuePriorities = &prio};
    const char *ext[] = {"VK_KHR_pipeline_executable_properties"};
    VkDeviceCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &f, .queueCreateInfoCount = 1,
                              .pQueueCreateInfos = &qci, .enabledExtensionCount = fexe.pipelineExecutableInfo ? 1 : 0,
                              .ppEnabledExtensionNames = ext};
    VkResult r = vkCreateDevice(pd, &dci, NULL, &dev);
    if (r != VK_SUCCESS) {
        fprintf(stderr, "vkCreateDevice %d\n", r);
        return -1;
    }
    gdpa = (PFN_vkGetDeviceProcAddr)gipa(instance, "vkGetDeviceProcAddr");
    printf("{\"device\": ");
    json_string(props.deviceName);
    printf(", \"device_id\": %u, \"api\": %u, \"executable_info\": %u}\n", props.deviceID, props.apiVersion,
           fexe.pipelineExecutableInfo);
    return fexe.pipelineExecutableInfo ? 1 : 0;
}

static int bit(const uint64_t *m, unsigned i)
{
    return (int)((m[i >> 6] >> (i & 63)) & 1);
}

/* The plugin's set for one stage (intel_container.hpp PluginSet without the writes). */
static VkDescriptorSetLayout stage_set(const bsn_sidecar *s, VkShaderStageFlags stages)
{
    DLOAD(vkCreateDescriptorSetLayout);
    VkDescriptorSetLayoutBinding b[512];
    uint32_t n = 0;
    if (s && bit(s->slot_mask, BSN_SLOT_ADDRESS_TABLE))
        b[n++] = (VkDescriptorSetLayoutBinding){BSN_BINDING_ADDRESS_TABLE, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC,
                                                1, stages, NULL};
    for (unsigned i = 32; s && i < BSN_SLOT_ADDRESS_TABLE; i++)
        if (bit(s->slot_mask, i))
            b[n++] = (VkDescriptorSetLayoutBinding){i, i < 160 ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE
                                                               : VK_DESCRIPTOR_TYPE_SAMPLER, 1, stages, NULL};
    for (unsigned j = 0; s && j < s->stex_hi; j++)
        if (bit(s->declared[s->set], BSN_BINDING_STORAGE0 + j))
            b[n++] = (VkDescriptorSetLayoutBinding){BSN_BINDING_STORAGE0 + j, bit(s->texel_mask, 128 + j)
                                                    ? VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER
                                                    : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, stages, NULL};
    VkDescriptorSetLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                          .bindingCount = n, .pBindings = b};
    VkDescriptorSetLayout l = VK_NULL_HANDLE;
    return vkCreateDescriptorSetLayout(dev, &li, NULL, &l) == VK_SUCCESS ? l : VK_NULL_HANDLE;
}

static VkFormat attribute_format(const bsn_attribute *a)
{
    static const VkFormat f32[] = {VK_FORMAT_R32_SFLOAT, VK_FORMAT_R32G32_SFLOAT, VK_FORMAT_R32G32B32_SFLOAT,
                                   VK_FORMAT_R32G32B32A32_SFLOAT};
    static const VkFormat s32[] = {VK_FORMAT_R32_SINT, VK_FORMAT_R32G32_SINT, VK_FORMAT_R32G32B32_SINT,
                                   VK_FORMAT_R32G32B32A32_SINT};
    static const VkFormat u32[] = {VK_FORMAT_R32_UINT, VK_FORMAT_R32G32_UINT, VK_FORMAT_R32G32B32_UINT,
                                   VK_FORMAT_R32G32B32A32_UINT};
    static const VkFormat f16[] = {VK_FORMAT_R16_SFLOAT, VK_FORMAT_R16G16_SFLOAT, VK_FORMAT_R16G16B16_SFLOAT,
                                   VK_FORMAT_R16G16B16A16_SFLOAT};
    unsigned c = a->components >= 1 && a->components <= 4 ? a->components - 1u : 3u;
    if (a->kind == 2)
        return s32[c];
    if (a->kind == 3)
        return u32[c];
    return a->bits == 16 ? f16[c] : f32[c];
}

typedef struct {
    VkResult result;
    int cache_hit, executables;
    char names[512];
} pipeline_result;

static pipeline_result create_pipeline(const void *container, size_t size, const void *vs_spv, size_t vs_size,
                                       VkPipelineCache cache, int stats)
{
    DLOAD(vkCreateShaderModule);
    DLOAD(vkDestroyShaderModule);
    DLOAD(vkCreatePipelineLayout);
    DLOAD(vkDestroyPipelineLayout);
    DLOAD(vkDestroyDescriptorSetLayout);
    DLOAD(vkCreateGraphicsPipelines);
    DLOAD(vkCreateComputePipelines);
    DLOAD(vkDestroyPipeline);
    PFN_vkGetPipelineExecutablePropertiesKHR exe_props =
        (PFN_vkGetPipelineExecutablePropertiesKHR)gdpa(dev, "vkGetPipelineExecutablePropertiesKHR");
    pipeline_result out = {.result = VK_ERROR_UNKNOWN};
    const bsn_sidecar *s = NULL;
    /* The ICD checks the build id; here only the shape is read, to build the layout. */
    if (bsn_container_view(container, size, NULL, NULL, NULL, NULL, &s) != BSN_OK)
        return out;
    VkShaderStageFlags stages = s->stage == BSN_STAGE_KERNEL ? VK_SHADER_STAGE_COMPUTE_BIT : VK_SHADER_STAGE_ALL_GRAPHICS;
    VkDescriptorSetLayout sets[2];
    sets[0] = stage_set(s->set == 0 ? s : NULL, stages);
    sets[1] = stage_set(s->set == 1 ? s : NULL, stages);
    VkPushConstantRange push = {stages, 0, s->push_constant_bytes};
    VkPipelineLayoutCreateInfo pli = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                      .setLayoutCount = s->stage == BSN_STAGE_FRAGMENT ? 2 : 1, .pSetLayouts = sets,
                                      .pushConstantRangeCount = s->push_constant_bytes ? 1 : 0,
                                      .pPushConstantRanges = &push};
    VkPipelineLayout layout = VK_NULL_HANDLE;
    if (vkCreatePipelineLayout(dev, &pli, NULL, &layout) != VK_SUCCESS)
        return out;
    bsn_pipeline_shader_stage_container_info ci = {.sType = BSN_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CONTAINER,
                                                   .data = container, .size = size};
    VkPipelineCreationFeedback fb = {0}, sfb[2] = {{0}};
    VkPipelineCreationFeedbackCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO,
                                                .pPipelineCreationFeedback = &fb,
                                                .pipelineStageCreationFeedbackCount = 1, .pPipelineStageCreationFeedbacks = sfb};
    VkPipelineShaderStageCreateInfo st[2] = {{0}};
    st[0] = (VkPipelineShaderStageCreateInfo){.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                             .pNext = &ci, .pName = s->entry};
    VkPipelineCreateFlags flags = stats ? VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR : 0;
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkShaderModule vs = VK_NULL_HANDLE;
    if (s->stage == BSN_STAGE_KERNEL) {
        st[0].stage = VK_SHADER_STAGE_COMPUTE_BIT;
        VkComputePipelineCreateInfo cpi = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .pNext = &fci,
                                           .flags = flags, .stage = st[0], .layout = layout};
        out.result = vkCreateComputePipelines(dev, cache, 1, &cpi, NULL, &pipeline);
    } else {
        uint32_t n_stages = 1;
        if (s->stage == BSN_STAGE_VERTEX) {
            st[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        } else {
            VkShaderModuleCreateInfo mi = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = vs_size,
                                           .pCode = vs_spv};
            if (!vs_spv || vkCreateShaderModule(dev, &mi, NULL, &vs) != VK_SUCCESS)
                goto done;
            st[0].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
            st[1] = st[0];
            st[0] = (VkPipelineShaderStageCreateInfo){.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                     .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vs, .pName = "main"};
            n_stages = 2;
        }
        fci.pipelineStageCreationFeedbackCount = n_stages;
        const bsn_attribute *attr = (const bsn_attribute *)((const char *)s + s->attributes_offset);
        VkVertexInputAttributeDescription va[32];
        uint32_t n_attr = 0;
        for (uint32_t i = 0; s->stage == BSN_STAGE_VERTEX && i < s->n_attributes && n_attr < 32; i++)
            va[n_attr++] = (VkVertexInputAttributeDescription){attr[i].location, 0, attribute_format(&attr[i]), 0};
        VkVertexInputBindingDescription vb = {0, 64, VK_VERTEX_INPUT_RATE_VERTEX};
        VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
                                                   .vertexBindingDescriptionCount = n_attr ? 1 : 0,
                                                   .pVertexBindingDescriptions = &vb,
                                                   .vertexAttributeDescriptionCount = n_attr,
                                                   .pVertexAttributeDescriptions = va};
        VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                     .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
        VkPipelineViewportStateCreateInfo vp = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
                                                .viewportCount = 1, .scissorCount = 1};
        VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                     .rasterizerDiscardEnable = s->stage == BSN_STAGE_VERTEX,
                                                     .lineWidth = 1.0f};
        VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                                   .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
        VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
        /* Colour attachment n for each [[color(n)]] written, none where the function is valid only without it. */
        VkFormat formats[8];
        VkPipelineColorBlendAttachmentState blend[8];
        uint32_t n_rt = 0;
        for (uint32_t i = 0; s->stage == BSN_STAGE_FRAGMENT && i < 8; i++)
            if (s->render_targets_written >> i)
                n_rt = i + 1;
        for (uint32_t i = 0; i < n_rt; i++) {
            int on = (s->render_targets_written >> i) & 1 && !((s->requires_no_attachment >> i) & 1);
            formats[i] = on ? VK_FORMAT_R8G8B8A8_UNORM : VK_FORMAT_UNDEFINED;
            blend[i] = (VkPipelineColorBlendAttachmentState){.colorWriteMask = 0xf};
        }
        /* #691: exercise all four secondary factors on an actual ANV pipeline,
         * not just a shader whose secondary output the blend unit never reads. */
        if ((s->flags & BSN_SC_INDEX1) && n_rt == 1) {
            blend[0].blendEnable = VK_TRUE;
            blend[0].srcColorBlendFactor = VK_BLEND_FACTOR_SRC1_COLOR;
            blend[0].dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR;
            blend[0].colorBlendOp = VK_BLEND_OP_ADD;
            blend[0].srcAlphaBlendFactor = VK_BLEND_FACTOR_SRC1_ALPHA;
            blend[0].dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA;
            blend[0].alphaBlendOp = VK_BLEND_OP_ADD;
        }
        VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                                  .attachmentCount = n_rt, .pAttachments = blend};
        VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
        VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                               .dynamicStateCount = 2, .pDynamicStates = dyn};
        VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .pNext = &fci,
                                            .colorAttachmentCount = n_rt, .pColorAttachmentFormats = formats};
        VkGraphicsPipelineCreateInfo gpi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri,
                                            .flags = flags, .stageCount = n_stages, .pStages = st,
                                            .pVertexInputState = &vi, .pInputAssemblyState = &ia,
                                            .pViewportState = &vp, .pRasterizationState = &rs,
                                            .pMultisampleState = &ms, .pDepthStencilState = &ds,
                                            .pColorBlendState = &cb, .pDynamicState = &dy, .layout = layout};
        out.result = vkCreateGraphicsPipelines(dev, cache, 1, &gpi, NULL, &pipeline);
    }
    if (out.result == VK_SUCCESS) {
        out.cache_hit = !!(fb.flags & VK_PIPELINE_CREATION_FEEDBACK_APPLICATION_PIPELINE_CACHE_HIT_BIT);
        if (stats && exe_props) {
            VkPipelineInfoKHR pinfo = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INFO_KHR, .pipeline = pipeline};
            VkPipelineExecutablePropertiesKHR p[8];
            uint32_t n = 8;
            for (uint32_t i = 0; i < 8; i++)
                p[i] = (VkPipelineExecutablePropertiesKHR){.sType = VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_PROPERTIES_KHR};
            if (exe_props(dev, &pinfo, &n, p) >= 0) {
                out.executables = (int)n;
                for (uint32_t i = 0; i < n; i++) {
                    size_t used = strlen(out.names);
                    snprintf(out.names + used, sizeof out.names - used, "%s%s", i ? "; " : "", p[i].name);
                }
            }
        }
        vkDestroyPipeline(dev, pipeline, NULL);
    }
done:
    if (vs)
        vkDestroyShaderModule(dev, vs, NULL);
    vkDestroyPipelineLayout(dev, layout, NULL);
    vkDestroyDescriptorSetLayout(dev, sets[0], NULL);
    vkDestroyDescriptorSetLayout(dev, sets[1], NULL);
    return out;
}

static int cmd_anv(int argc, char **argv)
{
    if (argc != 5)
        return 2;
    int stats = open_device(argv[2]);
    if (stats < 0)
        return 2;
    DLOAD(vkCreatePipelineCache);
    DLOAD(vkGetPipelineCacheData);
    size_t cache_size = 0;
    void *cache_data = read_file(argv[4], &cache_size);
    VkPipelineCacheCreateInfo pci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO,
                                     .initialDataSize = cache_data ? cache_size : 0, .pInitialData = cache_data};
    VkPipelineCache cache;
    if (vkCreatePipelineCache(dev, &pci, NULL, &cache) != VK_SUCCESS)
        return 2;
    int n = 0, created = 0, failed = 0, hits = 0;
    row *rows = read_manifest(argv[3], &n);
    if (!rows)
        return 2;
    for (int i = 0; i < n; i++) {
        size_t size = 0, vs_size = 0;
        void *c = read_file(rows[i].field[1], &size);
        void *vs = rows[i].n > 2 && strcmp(rows[i].field[2], "-") ? read_file(rows[i].field[2], &vs_size) : NULL;
        pipeline_result r = c ? create_pipeline(c, size, vs, vs_size, cache, stats)
                              : (pipeline_result){.result = VK_ERROR_UNKNOWN};
        r.result == VK_SUCCESS ? created++ : failed++;
        hits += r.cache_hit;
        printf("{\"id\": ");
        json_string(rows[i].field[0]);
        printf(", \"result\": %d, \"cache_hit\": %d, \"executables\": %d, \"names\": ", r.result, r.cache_hit,
               r.executables);
        json_string(r.names);
        printf("}\n");
        free(c);
        free(vs);
    }
    size_t out_size = 0;
    vkGetPipelineCacheData(dev, cache, &out_size, NULL);
    void *out = malloc(out_size);
    if (vkGetPipelineCacheData(dev, cache, &out_size, out) != VK_SUCCESS || write_file(argv[4], out, out_size))
        return 2;
    printf("{\"summary\": \"anv\", \"pipelines\": %d, \"created\": %d, \"failed\": %d, \"cache_hits\": %d, "
           "\"loaded_cache_bytes\": %zu, \"saved_cache_bytes\": %zu}\n", n, created, failed, hits,
           cache_data ? cache_size : 0, out_size);
    return failed ? 1 : 0;
}

static int cmd_refuse(int argc, char **argv)
{
    if (argc != 5)
        return 2;
    if (open_device(argv[2]) < 0)
        return 2;
    size_t size = 0, vs_size = 0;
    uint8_t *c = read_file(argv[3], &size);
    void *vs = strcmp(argv[4], "-") ? read_file(argv[4], &vs_size) : NULL;
    const bsn_container_header *h = (const bsn_container_header *)c;
    if (!c || bsn_container_view(c, size, NULL, &h, NULL, NULL, NULL) != BSN_OK)
        return 2;
    VkResult as_is = create_pipeline(c, size, vs, vs_size, VK_NULL_HANDLE, 0).result;
    uint8_t *other = malloc(size);
    memcpy(other, c, size);
    ((bsn_container_header *)other)->mesa_build_id[strlen(h->mesa_build_id) - 1] ^= 1;   /* another patch digest */
    VkResult other_build = create_pipeline(other, size, vs, vs_size, VK_NULL_HANDLE, 0).result;
    memcpy(other, c, size);
    other[h->nir_offset + h->nir_size / 2] ^= 0x40;                                        /* NIR byte, digest kept */
    VkResult payload = create_pipeline(other, size, vs, vs_size, VK_NULL_HANDLE, 0).result;
    printf("{\"summary\": \"refuse\", \"as_is\": %d, \"other_build_id\": %d, \"changed_payload\": %d}\n", as_is,
           other_build, payload);
    return as_is == VK_SUCCESS && other_build == VK_ERROR_UNKNOWN && payload == VK_ERROR_UNKNOWN ? 0 : 1;
}

static int cmd_varyings(int argc, char **argv)
{
    size_t size = 0;
    void *c = argc == 3 ? read_file(argv[2], &size) : NULL;
    const bsn_sidecar *s;
    if (!c || bsn_container_view(c, size, NULL, NULL, NULL, NULL, &s) != BSN_OK)
        return 2;
    const bsn_varying *v = (const bsn_varying *)((const char *)s + s->varyings_offset);
    printf("{\"summary\": \"varyings\", \"stage\": %u, \"varyings\": [", s->stage);
    for (uint32_t i = 0; i < s->n_varyings; i++)
        printf("%s{\"location\": %u, \"components\": %u, \"bits\": %u, \"flat\": %u}", i ? ", " : "",
               v[i].location, v[i].components, v[i].bits, v[i].flat);
    printf("]}\n");
    return 0;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc > 1 && !strcmp(argv[1], "compile"))
        return cmd_compile(argc, argv);
    if (argc > 1 && !strcmp(argv[1], "anv"))
        return cmd_anv(argc, argv);
    if (argc > 1 && !strcmp(argv[1], "varyings"))
        return cmd_varyings(argc, argv);
    if (argc > 1 && !strcmp(argv[1], "refuse"))
        return cmd_refuse(argc, argv);
    fprintf(stderr, "usage: see the comment at the top of bsn_kit.c\n");
    return 2;
}
