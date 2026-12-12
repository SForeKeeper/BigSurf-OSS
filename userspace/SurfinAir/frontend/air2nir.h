/* SPDX-License-Identifier: MIT */
// air2ir3.h - C++ front-end API shared by the air2ir3 library (air2ir3_api.h), nirexec (llvmpipe
// runner) and nirdiff (NIR differential).  See BINDING-ABI.md for the meaning of every slot.
#pragma once
#include <cstdint>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>
#include "nir.h"

// Every UNSUPPORTED/ERROR is reported by throwing this (the library catches it; the CLI prints
// "air2ir3: UNSUPPORTED/ERROR: <what>" and exits 2).  Nothing in the front end calls exit().
// every refusal carries a stable code and the site that threw it, taken where it is thrown (bsn.cpp
// puts both in front of the text it returns). code: given by the thrower, else "<file stem>.<function>" of the throw
// (a lambda's function is "lambda"); it names the check and stays the same while the line moves. site: "<file>:<line>"
// of this build.
inline std::string air_site_file(const char *file) {
  std::string f = file ? file : "?";
  const size_t slash = f.find_last_of('/');
  return slash == std::string::npos ? f : f.substr(slash + 1);
}
inline std::string air_site_code(const char *file, const char *function) {
  std::string stem = air_site_file(file), fn = function && *function ? function : "?";
  const size_t dot = stem.rfind('.');
  if (dot != std::string::npos) stem.resize(dot);
  if (fn == "operator()") fn = "lambda";
  return stem + "." + fn;
}
inline std::string air_site(const char *file, unsigned line) { return air_site_file(file) + ":" + std::to_string(line); }
struct AirError : std::runtime_error {
  std::string code, site;
  AirError(const std::string &what, const char *c = nullptr, const char *function = __builtin_FUNCTION(),
           const char *file = __builtin_FILE(), unsigned line = __builtin_LINE())
      : std::runtime_error(what), code(c ? c : air_site_code(file, function)), site(air_site(file, line)) {}
};

// Colour-attachment FORMAT CLASS (CACHE-FORMAT.md 2.2, FORMATS.md).  0 = the RB renders the Metal
// format natively (or there is no attachment); the others need a shader lowering or are refused.
enum AirFormatClass : uint8_t {
  AIR_FMT_NATIVE = 0,
  AIR_FMT_XR10_BGR32 = 1,      // MTLPixelFormatBGR10_XR (554): view B10G10R10A2_UNORM, affine encode/decode
  AIR_FMT_XR10_BGRA64 = 2,     // MTLPixelFormatBGRA10_XR (552): view R16G16B16A16_UNORM (BGRA swap), affine
  AIR_FMT_XR10_RGB10A8_2P = 3, // MTLPixelFormat 550/551 (two planes): conversion blit, refused by the compiler
  AIR_FMT_YCBCR10_PACKED = 4,  // 508/510: conversion blit (sampling) / refused (render target)
  AIR_FMT_XR10_SRGB = 5,       // 553/555: conversion blit, refused by the compiler
  AIR_FMT_CLASS_COUNT
};
const char *air_format_class_name(unsigned c);

// Metal blend state of one colour attachment (MTLBlendOperation / MTLBlendFactor numbering).  Only
// part of the key for attachments whose class is not native.
struct AirBlend {
  bool enabled = false;
  uint8_t rgbOp = 0, alphaOp = 0;               // MTLBlendOperationAdd = 0
  uint8_t srcRGB = 1, dstRGB = 0, srcA = 1, dstA = 0;   // MTLBlendFactorOne = 1, Zero = 0
};

enum AirStorageFormat : uint8_t { AIR_STORAGE_UNKNOWN=0, AIR_STORAGE_UNORM8, AIR_STORAGE_FLOAT16, AIR_STORAGE_FLOAT32 };

// A function of the pipeline's linked functions (MTLLinkedFunctions): its module's bitcode, the function in it and the
// symbol the entry's !air.visible_function_references name it by (its MTLFunctionDescriptor.specializedName, else its
// name). air/link_visible.cpp.
struct AirLinkedFunction { std::string symbol, function, bitcode; };

struct AirOptions {
  std::map<int, std::vector<double>> fc;               // function constants by index
  std::map<std::string, std::vector<double>> fcByName; // function constants by name
  std::string entry;                                   // entry point name (multi-function .air files)
  int expectStage = -1;                                // MESA_SHADER_* the caller expects, or -1
  uint8_t rtClass[8] = {0, 0, 0, 0, 0, 0, 0, 0};      // per colour attachment (fragment only)
  AirBlend blend[8];                                   // per colour attachment (used for lowered classes)
  AirStorageFormat storageFormat[16] = {};            // bound writable texture format; required by explicit AIR rounding
  uint8_t texClass[16] = {0};                          // draw-time format class of each T# (0 = native)
  int testMaxUboIndex = -1;                            // regression test of the driver-UBO check only
  uint32_t imageblockWidth = 0, imageblockHeight = 0; // compute imageblock geometry; part of shader specialization
  int implicitImageblockSlot = -1; // attachment0 RGBA16Float backing image for standalone tile emulation
  bool coherentFramebufferFetch = false;             // backend promises coherent attachment reads
  bool safeConstlen = false;
  bool fpContract = false;                            // (BSN_OPT_FP_CONTRACT): fadd/fsub/fmul exact only where
                                                       // their LLVM fast-math flags do not allow contraction/reassociation
  bool fp16ModeOnUse = false;                         // (BSN_OPT_FP16_MODE_ON_USE): fp16 float controls only
                                                       // on a shader with a 16-bit float ALU operation
  bool gridSizeIntrinsic = false;                     // threads_per_grid as load_global_size (the plugin adapter maps it to
                                                       // the dispatch push constants); off: num_workgroups * workgroup_size
  bool pluginAddressTable = false;                     // the Metal plugin's buffer contract (bsn_compile): constant buffer(n)
                                                       // is address-table entry n, so n <= 30 and the driver table is UBO 31 at most
  int testUboSlots = -1;                               // A16 hardware probe only (--test-ubo-slots): accept UBO indices up to N-1
                                                       // (N <= 32); the sidecar records ir3.stats.ubo_slots, and a command stream
                                                       // must refuse any variant whose ubo_slots is not 16 (ABI v6, BINDING-ABI.md 3.1)
  std::vector<AirLinkedFunction> linked;               // resolve visible-function references (air/link_visible.cpp)
  int testPvtmemBudgetMiB = -1;                        // regression test of the pvtmem refusal only                           // ABI v3: build ir3's safe_constlen variant (BINDING-ABI.md 5.2)
};

// Logical AIR sampler fields, independent of any hardware descriptor layout.
struct AirSampler {
  // Address: border/zero=0, edge=1, repeat=2, mirrored repeat=3, mirror edge=4.
  uint8_t address[3] = {};
  bool min_linear = false, mag_linear = false, pixel_coords = false;
  bool bicubic = false;        // min and mag filter::bicubic (filter code 2); the shader filters (pixel_samplers.cpp)
  uint8_t mip_filter = 0;      // none=0, nearest=1, linear=2
  uint8_t compare = 8;         // MSL order; 0/8 are none-or-never
  uint8_t anisotropy = 1, border = 0; // transparent black=0, opaque black=1, white=2
  float min_lod = 0, max_lod = 0;
};

struct AirBinding {            // one resource binding (BINDING-ABI.md section 3)
  std::string kind;            // "ubo" | "device_buffer" | "texture" | "storage_texture" | "sampler" | "constexpr_sampler" | "fb_fetch" | "threadgroup_buffer"
  int metal_index = -1;        // Metal [[buffer/texture/sampler/threadgroup(n)]] or render-target index for fb_fetch
  int slot = -1;               // ir3 UBO index / T# / S# / bindless slot / byte offset in the driver table
  std::string arg_name, type_name, access;
  bool present = true;         // Metal's notion: the argument exists (its function-constant predicate is true)
  bool used = true;            // the specialised code reads it
  int64_t minimum_bytes = -1; // AIR air.buffer_size; -1 means no declared bound, never a guessed size
  uint64_t sampler_word = 0;   // constexpr samplers: AIR sampler word 0
  AirSampler sampler;         // decoded only for constexpr_sampler bindings
  uint64_t unique_id = 0;      // constexpr samplers: stable id (BINDING-ABI.md 3.5)
};
struct AirVarying { std::string name; int slot = -1; unsigned comps = 0, bits = 32; std::string interp, sampling, base; };
struct AirAttribute { int index = -1; unsigned comps = 0, bits = 32; std::string base; };
struct AirRenderTarget { int index = -1; unsigned comps = 0; std::string base; bool fb_fetch = false, written = false; unsigned dual_index = 0; };
struct AirFc { int index; std::string type, name; std::vector<double> value; bool defined; bool tainted_predicate = false; };
struct AirRtLowering {         // BINDING-ABI.md 4.5: what the command stream programs for a lowered attachment
  int index = -1; unsigned cls = 0;
  AirBlend api, hw;            // the pipeline's blend state and the one to program on the view
  bool dual_source = false;    // hw factors use SRC1_*; the shader writes the raw colour to colour(0) index 1
  bool clear_alpha_write = false;
  bool blend_in_shader = false; // ABI v3: RB blending off; the shader reads the destination (fb fetch) and blends
};

struct AirFrontendResult {
  nir_shader *nir = nullptr;
  mesa_shader_stage stage = MESA_SHADER_NONE;
  bool fast_math = false; // AIR module compile option, also used by backend profiles.
  std::string function, triple, report;
  std::vector<AirBinding> bindings;
  std::vector<AirVarying> varyings;       // VS outputs / FS inputs, by name (BINDING-ABI.md 4)
  std::vector<AirAttribute> attributes;   // VS stage_in attributes
  std::vector<AirRenderTarget> render_targets;
  std::vector<AirRtLowering> rt_lowering;
  std::vector<AirFc> fcs;
  std::vector<std::string> sysvals;       // position/vertex_id/instance_id/front_facing/point_coord/...
  std::vector<std::string> warnings;      // informational (e.g. an absent argument that the code still reads)
  std::vector<int> requires_no_attachment; // ABI v5: colour outputs whose presence an unset constant decides (BINDING-ABI.md 3.7)
  uint8_t tex_class[16] = {0};            // draw-time texture classes this variant was compiled for
                                          // (masked to the declared texture(n) arguments, CACHE-FORMAT.md 2.4)
  uint16_t declared_textures = 0;         // bit n: the function declares a texture(n) argument (gated or not)
  int declared_ubo_max = -1;              // highest constant-buffer index the function declares (BINDING-ABI.md 3.9)
  int driver_table_ubo = 0;               // ABI v6: the driver table's UBO index = declared_ubo_max + 1 (BINDING-ABI.md 3.2)
  uint32_t constexpr_sampler_mask = 0;
  unsigned constant_data_bytes = 0, shared_bytes = 0;
  bool writes_depth = false, writes_point_size = false, uses_discard = false, uses_fb_fetch = false;
};

// Parse, specialise and translate one AIR function to NIR.  The NIR still has IO variables (not
// yet lowered for any backend).  Throws AirError.  Each call uses its own LLVMContext; the NIR
// (ralloc'd) is owned by the caller.
AirFrontendResult air_frontend(const char *path, const AirOptions &o, const nir_shader_compiler_options *nopts);
AirFrontendResult air_frontend_mem(const void *bitcode, size_t size, const AirOptions &o, const nir_shader_compiler_options *nopts);

// Pixel-coordinate samplers (air/pixel_samplers.cpp): every sample through sampler slot n of states (a state
// with pixel_coords, or a bicubic one) becomes texel fetches with the address mode and filter applied in the shader, as the AIR->SPIR-V
// translator emulates them, for a backend that binds a normalized sampler for such a state. Runs on the frontend's NIR
// (texture and sampler indices). Throws AirError for a state or a use the emulation does not carry.
void air_check_pixel_sampler(const AirSampler &s, unsigned slot);
void air_lower_pixel_samplers(nir_shader *nir, const std::map<unsigned, AirSampler> &states);
