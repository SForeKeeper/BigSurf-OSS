/* SPDX-License-Identifier: MIT */
/* bsn.h - C ABI of the AIR->NIR frontend library (libbigsurf_air2nir) and the container it produces.
 *
 * A container carries one shader stage lowered to the Metal plugin's descriptor layout
 * (userspace/BigSurfMetal/plugin/nvmtl_spirv_mask.h) as a nir_serialize blob, plus a reflection sidecar holding every
 * fact the plugin reads out of a SPIR-V module. NIR crosses a library boundary only serialized, and only between two products of one Mesa build: the
 * header names the build (Mesa commit + patch-series digest), and a reader refuses any other build.
 *
 * The header is C and self-contained so the plugin, the ICD and the frontend include the same definitions. Integers are
 * little-endian; every offset is from the start of the container (header) or of the sidecar (sidecar arrays).
 * No C++ exception leaves any function declared here. */
#ifndef BSN_H
#define BSN_H
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- container ------------------------------------------------------------------------------------------------ */
#define BSN_CONTAINER_MAGIC   0x434E5342u   /* bytes "BSNC"; never the SPIR-V magic 0x07230203 */
#define BSN_CONTAINER_VERSION 1u
#define BSN_SIDECAR_VERSION   1u
#define BSN_ADAPTER_VERSION   1u            /* the plugin layout lowering of plugin_adapter.cpp */
#define BSN_BUILD_ID_BYTES    64

enum bsn_stage { BSN_STAGE_VERTEX = 0, BSN_STAGE_FRAGMENT = 1, BSN_STAGE_KERNEL = 2 };

typedef struct bsn_container_header {
    uint32_t magic;                          /* BSN_CONTAINER_MAGIC */
    uint32_t version;                        /* BSN_CONTAINER_VERSION */
    uint32_t header_size;                    /* sizeof(bsn_container_header) */
    uint32_t stage;                          /* enum bsn_stage */
    char     mesa_build_id[BSN_BUILD_ID_BYTES]; /* "<mesa commit>+<patch-series digest>", NUL padded */
    uint8_t  frontend_digest[32];            /* SHA-256 of the frontend sources the library was built from */
    uint32_t adapter_version;                /* BSN_ADAPTER_VERSION */
    uint32_t flags;                          /* reserved, 0 */
    uint64_t nir_offset, nir_size;           /* nir_serialize blob (not stripped) */
    uint64_t sidecar_offset, sidecar_size;   /* bsn_sidecar and its arrays */
    uint8_t  payload_blake3[32];             /* BLAKE3 (Mesa's util/mesa-blake3) of the bytes from nir_offset to the end */
} bsn_container_header;

/* ---- sidecar -------------------------------------------------------------------------------------------------- */
/* Layout slots, as nvmtl_spirv_mask.h numbers them: slot i < 192 is binding number i (buffers 0-31, textures 32-159,
 * samplers 160-191), slot 192 is the address table at binding 640, storage texture j is binding 480 + j. */
#define BSN_SLOT_ADDRESS_TABLE    192u
#define BSN_BINDING_ADDRESS_TABLE 640u
#define BSN_BINDING_TEXTURE0      32u
#define BSN_BINDING_SAMPLER0      160u
#define BSN_BINDING_STORAGE0      480u
#define BSN_TABLE_ENTRIES         64u        /* u64 buffer addresses, entry n = Metal buffer(n) */
#define BSN_DISPATCH_PC_BYTES     48u        /* kernel push constants, NVMTL_DISPATCH_PC_BYTES */

enum bsn_sidecar_flag {
    BSN_SC_INDEX1        = 1u << 0,   /* nvmtl_spirv_has_index1: a dual-source [[color(0), index(1)]] output */
    BSN_SC_HEAP_SET      = 1u << 1,   /* nvmtl_spirv_uses_set(2): reads the bindless heap (set 2) */
    BSN_SC_TABLE_UBO     = 1u << 2,   /* the address table is declared as a UNIFORM buffer (nvmtl_spirv_ssbo_table = 0) */
    BSN_SC_LINEAR        = 1u << 3,   /* nvmtl_spirv_has_specid(3): the kernel can run linearized local sizes */
    BSN_SC_SAFE_ALIGN    = 1u << 4,   /* compiled with BSN_OPT_SAFE_ALIGN: no access rests on a promised alignment */
    BSN_SC_TESSELLATION  = 1u << 5,   /* nvmtl_spirv_tess_info: never set (tessellation is refused) */
    BSN_SC_TABLE_PUSH    = 1u << 6,   /* reads the address table through its device address at push-constant
                                         offset BSN_TABLE_PUSH_OFFSET(set); declares no binding 640 */
    BSN_SC_SAMPLER_HEAP  = 1u << 7,   /* reads samplers from the sampler heap (BSN_HEAP_SET, BSN_HEAP_SAMPLER_BINDING) */
};
enum bsn_capability {                 /* the OpCapability values nvmtl_spirv_ok checks against device features */
    BSN_CAP_FLOAT16            = 1u << 0,  /* SPIR-V 9 */
    BSN_CAP_STORAGE16          = 1u << 1,  /* 4433 StorageBuffer16BitAccess */
    BSN_CAP_UNIFORM_STORAGE16  = 1u << 2,  /* 4434 UniformAndStorageBuffer16BitAccess */
    BSN_CAP_VK_MEMORY_MODEL    = 1u << 3,  /* 5345 */
    BSN_CAP_VK_DEVICE_SCOPE    = 1u << 4,  /* 5346 */
    BSN_CAP_COOP_MATRIX        = 1u << 5,  /* 6022 */
    BSN_CAP_INT64_ATOMICS      = 1u << 6,  /* 12 */
};
enum bsn_binding_kind { BSN_BIND_BUFFER = 1, BSN_BIND_TEXTURE, BSN_BIND_STORAGE_TEXTURE, BSN_BIND_SAMPLER,
                        BSN_BIND_CONSTEXPR_SAMPLER, BSN_BIND_THREADGROUP };
enum bsn_binding_flag { BSN_BF_USED = 1u << 0, BSN_BF_PRESENT = 1u << 1, BSN_BF_DEVICE = 1u << 2 /* buffer: device, not constant */,
                        BSN_BF_READ = 1u << 3, BSN_BF_WRITE = 1u << 4, BSN_BF_TEXEL_BUFFER = 1u << 5 };

/* Direct constant variants use the upper half of flags for the last byte (exclusive).
 * The binding record layout and the ordinary buffer flags remain unchanged. */
#define BSN_BIND_DIRECT_END_SHIFT 16u
#define BSN_BIND_DIRECT_END_MAX   65535u

typedef struct bsn_binding {          /* one Metal resource argument and where the module reads it */
    uint8_t  kind;                    /* enum bsn_binding_kind */
    uint8_t  set;                     /* descriptor set (0 vertex/kernel, 1 fragment) */
    uint16_t binding;                 /* layout binding number; buffers: 640 (through the table entry metal_index) */
    int32_t  metal_index;             /* [[buffer/texture/sampler/threadgroup(n)]]; constexpr samplers: -1 */
    uint32_t flags;                   /* enum bsn_binding_flag */
    uint32_t name_offset;             /* argument name in the string table */
} bsn_binding;

typedef struct bsn_varying {          /* vertex outputs / fragment inputs, by name (nvmtl_varying_link's key) */
    uint32_t name_offset;
    uint32_t location;                /* generic location (VARYING_SLOT_VAR0 + location) */
    uint8_t  components, bits, flat, reserved;
} bsn_varying;

typedef struct bsn_attribute {        /* vertex stage_in attributes */
    uint32_t location;                /* VkVertexInputAttributeDescription::location */
    uint8_t  components, bits, kind, reserved;  /* kind: as vertex_input_kind */
} bsn_attribute;

typedef struct bsn_sampler {          /* a constexpr sampler the plugin creates and binds at BSN_BINDING_SAMPLER0 + slot */
    uint64_t word0;                   /* AIR sampler state word 0 (the translator reflects it as raw_words[0]) */
    uint32_t slot;
    uint8_t  address[3];              /* zero or border 0 (border picks the colour), edge 1, repeat 2, mirrored repeat 3,
                                         mirror edge 4 (the frontend's AirSampler numbering) */
    uint8_t  min_linear, mag_linear, mip_filter /* none 0 nearest 1 linear 2 */, compare /* MTLCompareFunction, 8 none */;
    uint8_t  anisotropy, border /* transparent black 0, opaque black 1, white 2 */, pixel_coords, reserved;
    float    min_lod, max_lod;
} bsn_sampler;

typedef struct bsn_sidecar {
    uint32_t version, size;           /* BSN_SIDECAR_VERSION, sizeof(bsn_sidecar) */
    uint32_t stage;                   /* enum bsn_stage */
    uint32_t set;                     /* the set the stage's resources use: vertex/kernel 0, fragment 1 (the
                                         nvmtl_spirv_retarget_set step is done) */
    uint32_t flags;                   /* enum bsn_sidecar_flag */
    uint32_t caps;                    /* enum bsn_capability */
    uint64_t slot_mask[4];            /* nvmtl_spirv_mask (gmask/bmask): layout slots the module declares */
    uint64_t texel_mask[4];           /* nvmtl_spirv_texel_mask: bits 0-127 texture n, 128-255 storage texture j */
    uint64_t declared[2][8];          /* nvmtl_spirv_declared: binding numbers < 512 declared in set 0 / set 1 */
    uint32_t stex_hi;                 /* nvmtl_spirv_stex_hi: highest storage texture j + 1 */
    uint32_t local_size[3];           /* kernel: the compiled threadgroup size */
    uint8_t  vertex_input_kind[32];   /* nvmtl_spv_input_kinds: 0 none, 1 float, 2 signed int, 3 unsigned int */
    uint32_t align_mask, align_req, align_untraceable, align_accesses; /* align guard report (nvmtl_lower_buffer_addresses_ex info) */
    uint32_t tess_patch_type, tess_control_points;                     /* nvmtl_spirv_tess_info; 0 */
    uint32_t constant_data_size, shared_size, push_constant_bytes;
    uint32_t render_targets_written;  /* fragment: bit n, primary [[color(n), index(0)]] written; secondary is BSN_SC_INDEX1 */
    uint32_t requires_no_attachment;  /* fragment: bit n, valid only without colour attachment n */
    uint32_t n_bindings, bindings_offset;
    uint32_t n_varyings, varyings_offset;
    uint32_t n_attributes, attributes_offset;
    uint32_t n_samplers, samplers_offset;
    uint32_t strings_offset, strings_size;
    char     entry[64];               /* the NIR entry point name (VkPipelineShaderStageCreateInfo::pName) */
} bsn_sidecar;

/* ---- compile ABI ---------------------------------------------------------------------------------------------- */
enum bsn_status {
    BSN_OK = 0,
    BSN_E_ARGUMENT = -1,              /* a null pointer or an unknown stage */
    BSN_E_FRONTEND = -2,              /* the frontend refused the function (text names the construct) */
    BSN_E_ADAPTER = -3,               /* the plugin layout cannot carry a resource of the function */
    BSN_E_TESSELLATION = -4,          /* post-tessellation vertex function */
    BSN_E_MESH = -5,                  /* mesh or object function */
    BSN_E_LINKED_EXTERN = -6,         /* calls a function the library does not define (dynamic-library extern) */
    BSN_E_VISIBLE_FUNCTION_TABLE = -7,/* takes a visible or intersection function table */
    BSN_E_BUILD_ID = -8,              /* container from another Mesa build or frontend */
    BSN_E_CONTAINER = -9,             /* not a well-formed container */
    BSN_E_INTERNAL = -10,             /* allocation failure or an unexpected exception */
};

enum bsn_option_flag {
    BSN_OPT_SAFE_ALIGN = 1u << 0,     /* clamp every buffer access's alignment to its scalar size (the SAFE module) */
    BSN_OPT_COHERENT_FB_FETCH = 1u << 1,
    BSN_OPT_HEAP_TEXTURES = 1u << 2,  /* sampled texture(n) is read from the bindless heap (set 2, binding 0) at
                                         the slot in address-table entry BSN_TABLE_HEAP0 + n, so it is not in slot_mask;
                                         texel-buffer and storage textures keep their bindings */
    BSN_OPT_TABLE_PUSH = 1u << 3,     /* a vertex or fragment function reads the address table through the 8-byte
                                         device address at push-constant offset BSN_TABLE_PUSH_OFFSET(set) (global loads)
                                         instead of the uniform buffer at binding 640; kernels keep the buffer */
    BSN_OPT_HEAP_SAMPLERS = 1u << 4,  /* sampler(n) (and the constexpr sampler at slot n) is element
                                         table[BSN_TABLE_HEAP0 + n].hi of the sampler heap at (2, BSN_HEAP_SAMPLER_BINDING),
                                         so it is not in slot_mask */
    BSN_OPT_FP_CONTRACT = 1u << 5,    /* an fadd, fsub or fmul is exact only where its LLVM fast-math flags
                                         forbid it: contract clears nir_fp_no_contract, reassoc nir_fp_no_reassoc, both
                                         nir_fp_no_transform (spirv_to_nir is exact only under NoContraction); without
                                         the flag every operation is exact */
    BSN_OPT_CONSTANT_REORDER = 1u << 6, /* a Metal constant buffer(n) is read with load_global_constant,
                                         non-writeable and can-reorder (constant memory does not change during a draw
                                         or dispatch), as the table-push path reads the table, so Intel's
                                         blockify_uniform_loads makes uniform reads block loads; without it load_global */
    BSN_OPT_BOUND_CONSTANT_LOADS = 1u << 8, /* guarded render variant: fixed direct constant reads use buffer descriptors */
    BSN_OPT_FP16_MODE_ON_USE = 1u << 7, /* the fp16 denorm-preserve / RTE float controls only on a shader
                                         with a 16-bit float ALU operation (MSL 8.6: a float-to-half conversion must not
                                         flush a half denormal); a shader without one runs the backend's default mode,
                                         as the SPIR-V route does; without the flag every shader carries them */
};
#define BSN_HEAP_SET              2u         /* the plugin's bindless heap: one array of sampled images at binding 0 */
#define BSN_TABLE_HEAP0           64u        /* table entry 64 + n: texture(n)'s heap slot (nvmtl_address_snapshot) */
#define BSN_TABLE_ENTRIES_HEAP    192u       /* the table with its 128 heap-slot entries (NVMTL_TABLE_BYTES / 8) */
#define BSN_HEAP_SAMPLER_BINDING  5u         /* the plugin's sampler heap in set 2 (the SPIR-V translator's sampler
                                                heap is binding 1, indexed by gpuResourceID; 2-4 are its other heaps) */
#define BSN_TABLE_PUSH_FRAGMENT   160u       /* the fragment table address, after the sample positions (96-159) */
#define BSN_TABLE_PUSH_VERTEX     168u       /* the vertex table address */
#define BSN_NULL_TEX_MASK         176u       /* fragment texture-slot null mask, bit i set when the app bound nil to
                                                texture slot i (the plugin pushes it per draw); air.is_null_texture_* reads it */
#define BSN_TABLE_PUSH_OFFSET(set) ((set) == 1u ? BSN_TABLE_PUSH_FRAGMENT : BSN_TABLE_PUSH_VERTEX)

typedef struct bsn_constant {         /* one function constant as the recipe stores it */
    uint32_t index;
    uint32_t type;                    /* MTLDataType */
    const void *bytes;
    uint32_t size;
} bsn_constant;

typedef struct bsn_linked_function {   /* one of the pipeline's linked functions (MTLLinkedFunctions) */
    const char *symbol;               /* the name the function's visible-function references use: its specializedName, else
                                         its name */
    const char *function;             /* the function's name in its module */
    const void *bitcode;              /* the AIR bitcode module of that metallib entry */
    size_t      size;
} bsn_linked_function;

typedef struct bsn_options {
    uint32_t size;                    /* sizeof(bsn_options) */
    uint32_t flags;                   /* enum bsn_option_flag */
    uint32_t local_size[3];           /* kernels: required */
    uint32_t n_threadgroup_lengths;   /* threadgroup(n) byte lengths set at dispatch, n < 32 */
    uint32_t threadgroup_lengths[32];
    uint32_t pixel_sampler_mask;      /* bit n: sampler(n) is bound with the pixel-coordinate state pixel_samplers[n]; the
                                         function samples through it with texel fetches. An older caller's
                                         smaller options (size up to threadgroup_lengths) mean none. */
    bsn_sampler pixel_samplers[16];   /* as a constexpr sampler's fields; word0, slot and pixel_coords are not read */
    uint32_t n_linked;                /* linked functions resolving the function's visible-function references; an
                                         older caller's smaller options (size up to pixel_samplers) mean none */
    const bsn_linked_function *linked;
} bsn_options;

/* Compiles one AIR function (the bitcode module of one metallib entry) to a container. On success returns BSN_OK and
 * out and out_len hold the container (free with bsn_free). On failure returns a bsn_status and writes a NUL-terminated
 * reason into err (when err_len > 0). A refusal's reason is "[<code> @<file>:<line>] <text>": code is stable across
 * builds ([A-Za-z0-9._-]: a name the thrower gives, such as unsupported-intrinsic, else "<file stem>.<function>" of the
 * check, or the status's name), the site is the throw in this build. Thread-safe: each call has its own LLVM context
 * and NIR. */
int bsn_compile(const void *bitcode, size_t len, const char *entry, uint32_t stage,
                const bsn_constant *constants, uint32_t n_constants, const bsn_options *options,
                void **out, size_t *out_len, char *err, size_t err_len);

/* Links a fragment container to a vertex container: each fragment input moves onto the location of the vertex output
 * of the same name (nvmtl_varying_link's rule; an input no output names gets the next free location). Writes a new
 * fragment container; returns BSN_OK with *out == NULL when nothing moves. */
int bsn_link(const void *vs, size_t vs_len, const void *fs, size_t fs_len, void **out, size_t *out_len,
             char *err, size_t err_len);

void bsn_free(void *p, size_t len);

/* "<mesa commit>+<patch-series digest>": the build a reader must be to accept this library's containers. */
const char *bsn_build_id(void);

/* ---- reader (header only; used by the ICD and the plugin) ----------------------------------------------------- */
/* Checks the container's shape and build id. Returns BSN_OK and the header, NIR blob and sidecar views, or a status.
 * The payload digest is checked by the caller that links Mesa's BLAKE3 (the ICD and the frontend do). */
static inline int bsn_container_view(const void *data, size_t size, const char *expected_build_id,
                                     const bsn_container_header **header, const void **nir, size_t *nir_size,
                                     const bsn_sidecar **sidecar)
{
    const bsn_container_header *h = (const bsn_container_header *)data;
    if (!data || size < sizeof *h || h->magic != BSN_CONTAINER_MAGIC) return BSN_E_CONTAINER;
    if (h->version != BSN_CONTAINER_VERSION || h->header_size != sizeof *h || h->stage > BSN_STAGE_KERNEL) return BSN_E_CONTAINER;
    if (h->nir_offset < sizeof *h || h->nir_size > size || h->nir_offset > size - h->nir_size) return BSN_E_CONTAINER;
    if (h->sidecar_offset < sizeof *h || h->sidecar_size > size || h->sidecar_offset > size - h->sidecar_size ||
        h->sidecar_size < sizeof(bsn_sidecar) || (h->sidecar_offset & 7)) return BSN_E_CONTAINER;
    if (expected_build_id) {
        char id[BSN_BUILD_ID_BYTES] = {0};
        size_t n = strlen(expected_build_id);
        if (n >= sizeof id) return BSN_E_BUILD_ID;
        memcpy(id, expected_build_id, n);
        if (memcmp(id, h->mesa_build_id, sizeof id) != 0) return BSN_E_BUILD_ID;
    }
    const bsn_sidecar *s = (const bsn_sidecar *)((const char *)data + h->sidecar_offset);
    if (s->version != BSN_SIDECAR_VERSION || s->size != sizeof *s || s->stage != h->stage) return BSN_E_CONTAINER;
    if (header) *header = h;
    if (nir) *nir = (const char *)data + h->nir_offset;
    if (nir_size) *nir_size = (size_t)h->nir_size;
    if (sidecar) *sidecar = s;
    return BSN_OK;
}
static inline const char *bsn_sidecar_string(const bsn_sidecar *s, uint32_t offset)
{
    return offset < s->strings_size ? (const char *)s + s->strings_offset + offset : "";
}

/* The private pNext structure on VkPipelineShaderStageCreateInfo that carries a container into the patched ICD
 * (VkPipelineShaderStageCreateInfo::module is VK_NULL_HANDLE, pName is the sidecar's entry). */
#define BSN_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CONTAINER 0x42534E31   /* "1NSB"; outside Khronos' range */
typedef struct bsn_pipeline_shader_stage_container_info {
    int32_t     sType;                /* BSN_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CONTAINER */
    const void *pNext;
    const void *data;
    size_t      size;
} bsn_pipeline_shader_stage_container_info;

#ifdef __cplusplus
}
#endif
#endif
