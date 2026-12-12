// SPDX-License-Identifier: MIT
// Plugin contract adapter for the container format declared in bsn.h.
//
// The frontend's generic resources become the Metal plugin's descriptor layout (nvmtl_spirv_mask.h), the layout the
// SPIR-V route's translator and its address lowering (wrapper/src/buffer_addresses.rs, table_ubo.rs) produce:
//   - every Metal buffer(n) through the address table: set S, binding 640, a uniform block of 64 u64 addresses whose
//     entry n is buffer n's GPU address; constant and device buffers alike become global memory accesses; under
//     BSN_OPT_TABLE_PUSH a vertex or fragment function reads the table by global loads from the address
//     pushed at BSN_TABLE_PUSH_OFFSET(S) and declares no binding 640;
//   - texture(n) a sampled image at binding 32 + n, sampler(n) at 160 + n, constexpr samplers at 160 + their slot,
//     written textures (access::write / read_write) a storage image at 480 + n; under BSN_OPT_HEAP_TEXTURES
//     a sampled texture(n) is element table[64 + n] of the bindless heap at (2, 0) instead, the table then 192 entries;
//     under BSN_OPT_HEAP_SAMPLERS sampler(n) is element table[64 + n].hi of the sampler heap at (2, 5);
//   - S = 0 for vertex and kernel functions, 1 for fragment functions (the plugin's nvmtl_spirv_retarget_set);
//   - kernels: the 48-byte dispatch push constants (threads per grid, thread base, threadgroup base, threadgroups per
//     grid) and the threadgroup size fixed at compile time.
// The sidecar is filled by scanning the lowered NIR, the way the plugin's helpers scan a SPIR-V module.
#include "plugin_adapter.h"
#include "nir_builder.h"
#include "nir_serialize.h"
#include "util/blob.h"
#include "util/mesa-blake3.h"
#include "bsn_build_id.h"
#include <algorithm>
#include <cstring>
#include <map>
#include <set>

const char *bsn_mesa_build_id() { return BSN_MESA_BUILD_ID; }

const char *bsn_status_code(int status) {
  switch (status) {
  case BSN_E_ARGUMENT: return "argument";
  case BSN_E_FRONTEND: return "frontend";
  case BSN_E_ADAPTER: return "adapter";
  case BSN_E_TESSELLATION: return "tessellation";
  case BSN_E_MESH: return "mesh";
  case BSN_E_LINKED_EXTERN: return "linked-extern";
  case BSN_E_VISIBLE_FUNCTION_TABLE: return "visible-function-table";
  case BSN_E_BUILD_ID: return "build-id";
  case BSN_E_CONTAINER: return "container";
  default: return "internal";
  }
}

uint32_t bsn_stage_of(mesa_shader_stage stage) {
  switch (stage) {
  case MESA_SHADER_VERTEX: return BSN_STAGE_VERTEX;
  case MESA_SHADER_FRAGMENT: return BSN_STAGE_FRAGMENT;
  case MESA_SHADER_COMPUTE: return BSN_STAGE_KERNEL;
  default: throw BsnRefusal(BSN_E_ADAPTER, "stage has no plugin layout");
  }
}

namespace {

[[noreturn]] void refuse(const std::string &what, const char *code = nullptr, const char *function = __builtin_FUNCTION(),
                         const char *file = __builtin_FILE(), unsigned line = __builtin_LINE()) {
  throw BsnRefusal(BSN_E_ADAPTER, "plugin layout: " + what, code, function, file, line);
}

// The kernel dispatch push constants (nvmtl_vk.c, nvmtl_vk_cmd_dispatch_threads: pc[12]).
enum { PC_THREADS_PER_GRID = 0, PC_THREAD_BASE = 12, PC_THREADGROUP_BASE = 24, PC_THREADGROUPS_PER_GRID = 36 };
const int TG_TABLE_OFFSET = 256;   // frontend ABI_TG_TABLE_OFFSET: threadgroup(n) byte offset at 256 + 4n

struct Strings {
  std::vector<char> data{0};
  uint32_t add(const std::string &s) {
    if (s.empty()) return 0;
    uint32_t at = data.size(); data.insert(data.end(), s.begin(), s.end()); data.push_back(0); return at;
  }
};

unsigned scalarBytes(nir_intrinsic_instr *in) {
  unsigned bits = nir_intrinsic_infos[in->intrinsic].has_dest ? in->def.bit_size : 0;
  if (in->intrinsic == nir_intrinsic_store_global) bits = nir_src_bit_size(in->src[0]);
  return std::max(1u, bits / 8);
}

bool isGlobalAccess(nir_intrinsic_op op) {
  return op == nir_intrinsic_load_global || op == nir_intrinsic_store_global || op == nir_intrinsic_global_atomic ||
         op == nir_intrinsic_global_atomic_swap || op == nir_intrinsic_load_global_constant;
}
nir_src *globalAddress(nir_intrinsic_instr *in) {
  return in->intrinsic == nir_intrinsic_store_global ? &in->src[1] : &in->src[0];
}

nir_intrinsic_op derefImageOp(nir_intrinsic_op op) {
  switch (op) {
  case nir_intrinsic_image_load: return nir_intrinsic_image_deref_load;
  case nir_intrinsic_image_store: return nir_intrinsic_image_deref_store;
  case nir_intrinsic_image_size: return nir_intrinsic_image_deref_size;
  case nir_intrinsic_image_samples: return nir_intrinsic_image_deref_samples;
  case nir_intrinsic_image_levels: return nir_intrinsic_image_deref_levels;
  case nir_intrinsic_image_atomic: return nir_intrinsic_image_deref_atomic;
  case nir_intrinsic_image_atomic_swap: return nir_intrinsic_image_deref_atomic_swap;
  case nir_intrinsic_image_sparse_load: return nir_intrinsic_image_deref_sparse_load;
  default: return nir_num_intrinsics;
  }
}

struct Adapter {
  AirFrontendResult &r;
  const BsnAdaptOptions &o;
  nir_shader *n;
  unsigned set;
  const glsl_type *tableType = nullptr;
  nir_variable *tableVar = nullptr;
  std::map<nir_def *, int> tableRoot;                 // table entry load -> Metal buffer index
  std::map<unsigned, nir_variable *> textures, samplers, images;
  bool heapTextures = false;                          // BSN_OPT_HEAP_TEXTURES and the module samples a texture
  bool heapSamplers = false;                          // BSN_OPT_HEAP_SAMPLERS and the module samples
  nir_variable *samplerHeap = nullptr;
  bool tablePush = false;                             // BSN_OPT_TABLE_PUSH on a vertex or fragment function
  bool tablePushUsed = false;
  std::map<const glsl_type *, nir_variable *> heaps;  // one set-2 array per texture type
  std::map<unsigned, const glsl_type *> heapTypes;    // texture(n) -> its type when read through the heap
  std::set<int> storageSlots;
  std::map<int, std::string> access;                  // texture(n) access qualifier
  uint16_t boundEnd[32] = {};
  uint32_t alignMask = 0, alignReq = 0, alignAccesses = 0, untraceable = 0;

  Adapter(AirFrontendResult &result, const BsnAdaptOptions &options)
      : r(result), o(options), n(result.nir), set(result.stage == MESA_SHADER_FRAGMENT ? 1 : 0) {
    for (auto &b : r.bindings)
      if (b.kind == "storage_texture") storageSlots.insert(b.metal_index);
    for (auto &b : r.bindings)
      if (b.kind == "texture" || b.kind == "storage_texture") access[b.metal_index] = b.access;
  }

  // The address table: a uniform block { uint64_t address[64]; } at (set, 640), read the way spirv_to_nir reads a
  // Vulkan UBO (vulkan_resource_index, load_vulkan_descriptor, a cast, a deref chain). ANV's UBO address formats
  // (64bit_global_32bit_offset, 64bit_bounded_global) both take 4 x 32-bit descriptors.
  nir_def *tableEntry(nir_builder *b, nir_def *index) {
    if (tablePush) return tablePushEntry(b, index);
    if (!tableType) {
      glsl_struct_field f;
      memset(&f, 0, sizeof f);
      f.type = glsl_array_type(glsl_uint64_t_type(), heapTextures || heapSamplers ? BSN_TABLE_ENTRIES_HEAP : BSN_TABLE_ENTRIES, 8);
      f.name = "address"; f.offset = 0; f.location = -1;
      tableType = glsl_interface_type(&f, 1, GLSL_INTERFACE_PACKING_STD430, false, "BigSurfAddressTable");
      tableVar = nir_variable_create(n, nir_var_mem_ubo, tableType, "bigsurf_address_table");
      tableVar->interface_type = tableType;
      tableVar->data.descriptor_set = set; tableVar->data.binding = BSN_BINDING_ADDRESS_TABLE;
      tableVar->data.access = ACCESS_NON_WRITEABLE;
    }
    _nir_vulkan_resource_index_indices ri = {};
    ri.desc_set = set; ri.binding = BSN_BINDING_ADDRESS_TABLE; ri.desc_type = nir_descriptor_type_uniform_buffer;
    nir_def *res = _nir_build_vulkan_resource_index(b, 4, 32, nir_imm_int(b, 0), ri);
    _nir_load_vulkan_descriptor_indices di = {}; di.desc_type = nir_descriptor_type_uniform_buffer;
    nir_def *desc = _nir_build_load_vulkan_descriptor(b, 4, 32, res, di);
    nir_deref_instr *cast = nir_build_deref_cast(b, desc, nir_var_mem_ubo, tableType, 0);
    cast->cast.align_mul = 64; cast->cast.align_offset = 0;
    nir_deref_instr *element = nir_build_deref_array(b, nir_build_deref_struct(b, cast, 0), index);
    nir_def *v = nir_load_deref(b, element);
    if (nir_src_is_const(nir_src_for_ssa(index))) tableRoot[v] = (int)nir_src_as_uint(nir_src_for_ssa(index));
    return v;
  }

  // BSN_OPT_TABLE_PUSH: the same entry read through the table's device address, which the plugin pushes at
  // BSN_TABLE_PUSH_OFFSET(set) (vkCmdPushConstants, 8 bytes per changed stage), so a new table needs no new dynamic
  // offset and no descriptor flush. The uniform buffer was bounded by its 1536-byte range; a global load is not, so a
  // non-constant index is clamped to the table.
  nir_def *tablePushEntry(nir_builder *b, nir_def *index) {
    _nir_load_push_constant_indices pc = {}; pc.base = (int)BSN_TABLE_PUSH_OFFSET(set); pc.range = 8;
    nir_def *base = nir_pack_64_2x32(b, _nir_build_load_push_constant(b, 2, 32, nir_imm_int(b, 0), pc));
    const unsigned entries = heapTextures || heapSamplers ? BSN_TABLE_ENTRIES_HEAP : BSN_TABLE_ENTRIES;
    const bool constant = nir_src_is_const(nir_src_for_ssa(index));
    if (!constant) index = nir_umin(b, index, nir_imm_int(b, (int)entries - 1));
    nir_def *address = nir_iadd(b, base, nir_u2u64(b, nir_imul_imm(b, index, 8)));
    _nir_load_global_constant_indices g = {};
    g.align_mul = 8; g.align_offset = 0; g.access = (gl_access_qualifier)(ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER);
    nir_def *v = _nir_build_load_global_constant(b, 1, 64, address, g);
    if (constant) tableRoot[v] = (int)nir_src_as_uint(nir_src_for_ssa(index));
    tablePushUsed = true;
    return v;
  }

  std::vector<uint32_t> threadgroupOffsets() {
    std::vector<uint32_t> at;
    uint32_t next = align(n->info.shared_size, 16);
    for (uint32_t len : o.threadgroup_lengths) { at.push_back(next); next += align(len, 16); }
    return at;
  }

  // The renderer validates the recorded byte extent against the current Metal binding before each draw.
  // Index the descriptor in scalar-sized steps so a packed half vector keeps its AIR byte offset.
  nir_def *boundConstant(nir_builder *b, nir_intrinsic_instr *in, unsigned slot) {
    if (!(o.flags & BSN_OPT_BOUND_CONSTANT_LOADS) || r.stage != MESA_SHADER_FRAGMENT || !nir_src_is_const(in->src[1]) ||
        (in->def.bit_size != 16 && in->def.bit_size != 32) || in->def.num_components > 4)
      return nullptr;
    const unsigned offset = nir_src_as_uint(in->src[1]);
    const unsigned scalarBytes = in->def.bit_size / 8;
    const unsigned size = scalarBytes * in->def.num_components;
    if (offset % scalarBytes || offset > BSN_BIND_DIRECT_END_MAX - size) return nullptr;
    boundEnd[slot] = std::max<unsigned>(boundEnd[slot], offset + size);

    _nir_vulkan_resource_index_indices ri = {};
    ri.desc_set = set; ri.binding = slot; ri.desc_type = nir_descriptor_type_storage_buffer;
    nir_def *res = _nir_build_vulkan_resource_index(b, 4, 32, nir_imm_int(b, 0), ri);
    _nir_load_vulkan_descriptor_indices di = {};
    di.desc_type = nir_descriptor_type_storage_buffer;
    nir_def *desc = _nir_build_load_vulkan_descriptor(b, 4, 32, res, di);
    const glsl_type *value = glsl_vector_type(in->def.bit_size == 16 ? GLSL_TYPE_UINT16 : GLSL_TYPE_UINT, in->def.num_components);
    nir_deref_instr *base = nir_build_deref_cast(b, desc, nir_var_mem_ssbo, value, scalarBytes);
    base->cast.align_mul = std::min(16u, nir_intrinsic_align_mul(in));
    base->cast.align_offset = 0;
    nir_deref_instr *ptr = nir_build_deref_ptr_as_array(b, base, nir_imm_int(b, offset / scalarBytes));
    return nir_load_deref_with_access(b, ptr, (gl_access_qualifier)(ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER));
  }

  // load_ubo: the driver table (buffer addresses, threadgroup offsets) and constant buffers.
  void lowerBuffers() {
    std::vector<uint32_t> tg = threadgroupOffsets();
    uint32_t sharedEnd = tg.empty() ? n->info.shared_size : tg.back() + align(o.threadgroup_lengths.back(), 16);
    bool tgUsed = false;
    nir_foreach_function_impl(impl, n) {
      nir_builder b = nir_builder_create(impl);
      nir_foreach_block(block, impl) nir_foreach_instr_safe(instr, block) {
        if (instr->type != nir_instr_type_intrinsic) continue;
        auto *in = nir_instr_as_intrinsic(instr);
        if (in->intrinsic == nir_intrinsic_get_ubo_size || in->intrinsic == nir_intrinsic_get_ssbo_size) refuse("buffer size query");
        if (in->intrinsic == nir_intrinsic_load_ssbo || in->intrinsic == nir_intrinsic_store_ssbo) refuse("SSBO access");
        if (in->intrinsic != nir_intrinsic_load_ubo) continue;
        if (!nir_src_is_const(in->src[0])) refuse("dynamic constant-buffer index");
        unsigned slot = nir_src_as_uint(in->src[0]);
        unsigned comps = in->def.num_components, bits = in->def.bit_size;
        b.cursor = nir_before_instr(instr);
        nir_def *value = nullptr;
        if (slot == unsigned(r.driver_table_ubo)) {
          nir_def *off = in->src[1].ssa;
          if (nir_src_is_const(in->src[1]) && nir_src_as_uint(in->src[1]) >= unsigned(TG_TABLE_OFFSET)) {
            unsigned k = (nir_src_as_uint(in->src[1]) - TG_TABLE_OFFSET) / 4;
            if (comps != 1 || bits != 32 || (nir_src_as_uint(in->src[1]) - TG_TABLE_OFFSET) % 4) refuse("threadgroup offset read shape");
            if (k >= tg.size()) refuse("threadgroup(" + std::to_string(k) + ") has no length (bsn_options.threadgroup_lengths)");
            value = nir_imm_int(&b, tg[k]); tgUsed = true;
          } else {
            nir_def *entry = tableEntry(&b, nir_ushr_imm(&b, off, 3));
            unsigned sub = nir_src_is_const(in->src[1]) ? nir_src_as_uint(in->src[1]) & 7 : 0;
            if (comps * bits == 64 && sub == 0) value = nir_bitcast_vector(&b, entry, bits);
            else if (comps == 1 && bits == 32 && (sub == 0 || sub == 4)) value = nir_channel(&b, nir_unpack_64_2x32(&b, entry), sub / 4);
            else refuse("driver-table read of " + std::to_string(comps) + "x" + std::to_string(bits) + " bits");
          }
        } else {
          if (slot >= 31) refuse("constant buffer(" + std::to_string(slot) + ") is outside the address table");
          if (nir_def *bound = boundConstant(&b, in, slot)) {
            nir_def_replace(&in->def, bound);
            continue;
          }
          nir_def *base = tableEntry(&b, nir_imm_int(&b, slot));
          nir_def *address = nir_iadd(&b, base, nir_u2u64(&b, in->src[1].ssa));
          if (o.flags & BSN_OPT_CONSTANT_REORDER) {
            // Metal constant memory is read-only for the whole draw or dispatch, as a Vulkan UBO is, so
            // the read may be reordered; Intel turns a uniform load_global_constant into a block load
            // (intel_nir_blockify_uniform_loads), as for the SPIR-V route's UBO reads.
            _nir_load_global_constant_indices g = {};
            g.align_mul = nir_intrinsic_align_mul(in); g.align_offset = nir_intrinsic_align_offset(in);
            g.access = (gl_access_qualifier)(ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER);
            value = _nir_build_load_global_constant(&b, comps, bits, address, g);
          } else {
            _nir_load_global_indices g = {};
            g.align_mul = nir_intrinsic_align_mul(in); g.align_offset = nir_intrinsic_align_offset(in);
            g.access = ACCESS_NON_WRITEABLE;
            value = _nir_build_load_global(&b, comps, bits, address, g);
          }
        }
        nir_def_replace(&in->def, value);
      }
      nir_progress(true, impl, nir_metadata_none);
    }
    if (tgUsed || !o.threadgroup_lengths.empty()) n->info.shared_size = sharedEnd;
  }

  // Which Metal buffer a global address comes from (the table entry it adds an offset to), or -1.
  int rootOf(nir_def *def, int depth = 0) {
    if (depth > 32) return -1;
    auto it = tableRoot.find(def);
    if (it != tableRoot.end()) return it->second;
    nir_instr *p = nir_def_instr(def);
    if (p->type != nir_instr_type_alu) return -1;
    auto *alu = nir_instr_as_alu(p);
    if (alu->op == nir_op_iadd) {
      int a = rootOf(alu->src[0].src.ssa, depth + 1), c = rootOf(alu->src[1].src.ssa, depth + 1);
      return a >= 0 && c < 0 ? a : c >= 0 && a < 0 ? c : -1;
    }
    if (alu->op == nir_op_mov || alu->op == nir_op_u2u64 || alu->op == nir_op_i2i64) return rootOf(alu->src[0].src.ssa, depth + 1);
    return -1;
  }

  // The align guard report and, under BSN_OPT_SAFE_ALIGN, the SAFE module: no access rests on an alignment the AIR
  // promised beyond the scalar's own (wrapper/src/align_guard.rs reports the same promises of the SPIR-V module).
  void alignment() {
    nir_foreach_function_impl(impl, n) nir_foreach_block(block, impl) nir_foreach_instr(instr, block) {
      if (instr->type != nir_instr_type_intrinsic) continue;
      auto *in = nir_instr_as_intrinsic(instr);
      if (!isGlobalAccess(in->intrinsic) || !nir_intrinsic_has_align_mul(in)) continue;   // atomics: natural alignment
      unsigned scalar = scalarBytes(in), mul = nir_intrinsic_align_mul(in);
      if (mul <= scalar) continue;
      int root = rootOf(globalAddress(in)->ssa);
      alignAccesses++; alignReq = std::max(alignReq, mul);
      if (root < 0 || root >= 32) untraceable = 1; else alignMask |= 1u << root;
      if (o.flags & BSN_OPT_SAFE_ALIGN) nir_intrinsic_set_align(in, scalar, 0);
    }
  }

  static const glsl_type *textureType(const nir_tex_instr *tex) {
    glsl_base_type base = GLSL_TYPE_FLOAT;
    switch (nir_alu_type_get_base_type(tex->dest_type)) {
    case nir_type_int: base = GLSL_TYPE_INT; break;
    case nir_type_uint: base = GLSL_TYPE_UINT; break;
    default: break;
    }
    return glsl_texture_type(tex->sampler_dim, tex->is_array, base);
  }
  nir_variable *textureVar(unsigned index, const nir_tex_instr *tex) {
    auto it = textures.find(index);
    if (it != textures.end()) return it->second;
    if (index >= 128) refuse("texture(" + std::to_string(index) + ") is outside the 128 texture bindings");
    auto *v = nir_variable_create(n, nir_var_uniform, textureType(tex), "bigsurf_texture");
    v->data.descriptor_set = set; v->data.binding = BSN_BINDING_TEXTURE0 + index;
    return textures[index] = v;
  }
  // BSN_OPT_HEAP_TEXTURES: a sampled image the heap can hold (every view type but a texel buffer).
  bool heapRead(const nir_tex_instr *tex) const { return heapTextures && tex->sampler_dim != GLSL_SAMPLER_DIM_BUF; }
  // texture(index) as heap[table[64 + index]]: the plugin writes the view's heap slot into the stage's table
  // (nvmtl_bind_texture_layout, nvmtl_address_snapshot), slot 0 being the dummy. The index is one table load per
  // draw, so it is dynamically uniform. Each texture type has its own unsized array at (2, 0), as SPIR-V aliases a
  // runtime array of one image type per declaration.
  nir_deref_instr *heapTexture(nir_builder *b, unsigned index, const nir_tex_instr *tex) {
    if (index >= 128) refuse("texture(" + std::to_string(index) + ") is outside the 128 texture bindings");
    const glsl_type *&t = heapTypes[index];
    if (!t) t = textureType(tex);
    nir_variable *&v = heaps[t];
    if (!v) {
      v = nir_variable_create(n, nir_var_uniform, glsl_array_type(t, 0, 0), "bigsurf_texture_heap");
      v->data.descriptor_set = BSN_HEAP_SET; v->data.binding = 0;
    }
    nir_deref_instr *array = nir_build_deref_var(b, v);
    nir_def *slot = nir_unpack_64_2x32_split_x(b, tableEntry(b, nir_imm_int(b, BSN_TABLE_HEAP0 + index)));
    return nir_build_deref_array(b, array, nir_u2uN(b, slot, array->def.bit_size));
  }
  // BSN_OPT_HEAP_SAMPLERS: sampler(slot) as samplerHeap[table[64 + slot].hi]; the plugin writes the bound sampler's
  // heap slot (its interned index, 0 the dummy) into the high word beside texture(slot)'s heap slot.
  nir_deref_instr *heapSampler(nir_builder *b, unsigned slot) {
    if (slot >= 32) refuse("sampler slot " + std::to_string(slot) + " is outside the 32 sampler bindings");
    if (!samplerHeap) {
      samplerHeap = nir_variable_create(n, nir_var_uniform, glsl_array_type(glsl_bare_sampler_type(), 0, 0), "bigsurf_sampler_heap");
      samplerHeap->data.descriptor_set = BSN_HEAP_SET; samplerHeap->data.binding = BSN_HEAP_SAMPLER_BINDING;
    }
    nir_deref_instr *array = nir_build_deref_var(b, samplerHeap);
    nir_def *index = nir_unpack_64_2x32_split_y(b, tableEntry(b, nir_imm_int(b, BSN_TABLE_HEAP0 + slot)));
    return nir_build_deref_array(b, array, nir_u2uN(b, index, array->def.bit_size));
  }
  nir_variable *samplerVar(unsigned slot) {
    auto it = samplers.find(slot);
    if (it != samplers.end()) return it->second;
    if (slot >= 32) refuse("sampler slot " + std::to_string(slot) + " is outside the 32 sampler bindings");
    auto *v = nir_variable_create(n, nir_var_uniform, glsl_bare_sampler_type(), "bigsurf_sampler");
    v->data.descriptor_set = set; v->data.binding = BSN_BINDING_SAMPLER0 + slot;
    return samplers[slot] = v;
  }

  // Sampling and texel fetches: texture/sampler indices become derefs of variables at the plugin's bindings. Queries
  // carry no result type, so a texture's variable takes its type from the first instruction that returns texels.
  void lowerTextures() {
    std::map<unsigned, nir_tex_instr *> typed;
    nir_foreach_function_impl(impl, n) nir_foreach_block(block, impl) nir_foreach_instr(instr, block) {
      if (instr->type != nir_instr_type_tex) continue;
      auto *tex = nir_instr_as_tex(instr);
      if (nir_tex_instr_src_index(tex, nir_tex_src_texture_deref) >= 0) {
        if (!o.keep_bound_resources) refuse("texture deref the frontend does not emit");
        continue;
      }
      bool query = tex->op == nir_texop_txs || tex->op == nir_texop_query_levels || tex->op == nir_texop_texture_samples;
      if (!query && !typed.count(tex->texture_index)) typed[tex->texture_index] = tex;
    }
    nir_foreach_function_impl(impl, n) {
      nir_builder b = nir_builder_create(impl);
      nir_foreach_block(block, impl) nir_foreach_instr_safe(instr, block) {
        if (instr->type != nir_instr_type_tex) continue;
        auto *tex = nir_instr_as_tex(instr);
        if (nir_tex_instr_src_index(tex, nir_tex_src_texture_deref) >= 0) continue;
        if (storageSlots.count(tex->texture_index)) refuse("texture(" + std::to_string(tex->texture_index) + ") is sampled and written");
        auto ty = typed.find(tex->texture_index);
        const nir_tex_instr *shape = ty != typed.end() ? ty->second : tex;
        b.cursor = nir_before_instr(instr);
        nir_deref_instr *td;
        if (heapRead(shape)) td = heapTexture(&b, tex->texture_index, shape);
        else td = nir_build_deref_var(&b, textureVar(tex->texture_index, shape));
        const glsl_type *bare = glsl_without_array(td->type);
        if (glsl_get_sampler_dim(bare) != tex->sampler_dim || glsl_sampler_type_is_array(bare) != tex->is_array)
          refuse("texture(" + std::to_string(tex->texture_index) + ") is used with two shapes");
        nir_tex_instr_add_src(tex, nir_tex_src_texture_deref, &td->def);
        if (nir_tex_instr_need_sampler(tex))
          nir_tex_instr_add_src(tex, nir_tex_src_sampler_deref, heapSamplers ? &heapSampler(&b, tex->sampler_index)->def
                                                                             : &nir_build_deref_var(&b, samplerVar(tex->sampler_index))->def);
        tex->texture_index = tex->sampler_index = 0;
      }
      nir_progress(true, impl, nir_metadata_control_flow);
    }
  }

  // Written textures: image intrinsics with a constant index become image derefs of storage images at 480 + n.
  void lowerImages() {
    nir_foreach_function_impl(impl, n) {
      nir_builder b = nir_builder_create(impl);
      nir_foreach_block(block, impl) nir_foreach_instr_safe(instr, block) {
        if (instr->type != nir_instr_type_intrinsic) continue;
        auto *in = nir_instr_as_intrinsic(instr);
        nir_intrinsic_op op = derefImageOp(in->intrinsic);
        if (op == nir_num_intrinsics) {
          if (strncmp(nir_intrinsic_infos[in->intrinsic].name, "bindless_image", 14) == 0) refuse("bindless image access");
          continue;
        }
        if (!nir_src_is_const(in->src[0])) refuse("dynamic storage-texture index");
        unsigned slot = nir_src_as_uint(in->src[0]);
        if (slot >= 128) refuse("storage texture(" + std::to_string(slot) + ") is outside the 128 storage bindings");
        enum glsl_sampler_dim dim = nir_intrinsic_image_dim(in);
        bool array = nir_intrinsic_image_array(in);
        nir_variable *&v = images[slot];
        if (!v) {
          nir_alu_type t = nir_intrinsic_has_dest_type(in) ? nir_intrinsic_dest_type(in)
                         : nir_intrinsic_has_src_type(in) ? nir_intrinsic_src_type(in) : nir_type_float32;
          glsl_base_type base = nir_alu_type_get_base_type(t) == nir_type_int ? GLSL_TYPE_INT
                              : nir_alu_type_get_base_type(t) == nir_type_uint ? GLSL_TYPE_UINT : GLSL_TYPE_FLOAT;
          v = nir_variable_create(n, nir_var_image, glsl_image_type(dim, array, base), "bigsurf_storage_texture");
          v->data.descriptor_set = set; v->data.binding = BSN_BINDING_STORAGE0 + slot;
          v->data.image.format = nir_intrinsic_format(in);
          auto acc = access.find(slot);
          v->data.access = acc != access.end() && acc->second == "write" ? ACCESS_NON_READABLE : ACCESS_COHERENT;
        } else if (glsl_get_sampler_dim(v->type) != dim || glsl_sampler_type_is_array(v->type) != array) {
          refuse("storage texture(" + std::to_string(slot) + ") is used with two shapes");
        }
        b.cursor = nir_before_instr(instr);
        nir_deref_instr *deref = nir_build_deref_var(&b, v);
        nir_intrinsic_instr *d = nir_intrinsic_instr_create(n, op);
        d->num_components = in->num_components;
        const nir_intrinsic_info *from = &nir_intrinsic_infos[in->intrinsic], *to = &nir_intrinsic_infos[op];
        for (unsigned i = 0; i < from->num_srcs; i++) d->src[i] = nir_src_for_ssa(i ? in->src[i].ssa : &deref->def);
        for (unsigned k = 0; k < NIR_INTRINSIC_NUM_INDEX_FLAGS; k++)
          if (from->index_map[k] && to->index_map[k]) d->const_index[to->index_map[k] - 1] = in->const_index[from->index_map[k] - 1];
        if (from->has_dest) nir_def_init(&d->instr, &d->def, in->def.num_components, in->def.bit_size);
        nir_builder_instr_insert(&b, &d->instr);
        if (from->has_dest) nir_def_rewrite_uses(&in->def, &d->def);
        nir_instr_remove(instr);
      }
      nir_progress(true, impl, nir_metadata_control_flow);
    }
  }

  // Kernel grid values from the dispatch push constants, so a dispatch split into chunks sees the whole grid.
  void lowerKernelGrid() {
    if (!o.local_size[0] || !o.local_size[1] || !o.local_size[2]) throw BsnRefusal(BSN_E_ARGUMENT, "kernel needs bsn_options.local_size");
    for (int i = 0; i < 3; i++) n->info.workgroup_size[i] = o.local_size[i];
    n->info.workgroup_size_variable = false;
    nir_foreach_function_impl(impl, n) {
      nir_builder b = nir_builder_create(impl);
      nir_foreach_block(block, impl) nir_foreach_instr_safe(instr, block) {
        if (instr->type != nir_instr_type_intrinsic) continue;
        auto *in = nir_instr_as_intrinsic(instr);
        auto push = [&](int base) {
          _nir_load_push_constant_indices pc = {}; pc.base = base; pc.range = 12;
          return _nir_build_load_push_constant(&b, 3, 32, nir_imm_int(&b, 0), pc);
        };
        auto sized = [&](nir_def *v) { return in->def.bit_size == 32 ? v : nir_u2uN(&b, v, in->def.bit_size); };
        switch (in->intrinsic) {
        case nir_intrinsic_load_global_invocation_id:
        case nir_intrinsic_load_workgroup_id: {
          b.cursor = nir_after_instr(instr);
          nir_def *base = sized(push(in->intrinsic == nir_intrinsic_load_workgroup_id ? PC_THREADGROUP_BASE : PC_THREAD_BASE));
          nir_def *sum = nir_iadd(&b, &in->def, base);
          nir_def_rewrite_uses_after(&in->def, sum);
          break;
        }
        case nir_intrinsic_load_num_workgroups:
        case nir_intrinsic_load_global_size:
          b.cursor = nir_before_instr(instr);
          nir_def_replace(&in->def, sized(push(in->intrinsic == nir_intrinsic_load_global_size ? PC_THREADS_PER_GRID : PC_THREADGROUPS_PER_GRID)));
          break;
        case nir_intrinsic_load_base_global_invocation_id:
        case nir_intrinsic_load_base_workgroup_id:
        case nir_intrinsic_load_global_invocation_index:
          refuse(std::string("kernel system value ") + nir_intrinsic_infos[in->intrinsic].name);
        default: break;
        }
      }
      nir_progress(true, impl, nir_metadata_control_flow);
    }
    n->num_uniforms = BSN_DISPATCH_PC_BYTES;
  }

  void refusals() {
    for (auto &bd : r.bindings) {
      if (bd.kind == "fb_fetch" && bd.used && !o.keep_bound_resources)
        refuse("framebuffer fetch ([[color(n)]] input): the plugin layout has no colour-input band (192-199)");
    }
    // A framebuffer read the frontend left as an output load (no harness lowered it).
    nir_foreach_function_impl(impl, n) nir_foreach_block(block, impl) nir_foreach_instr(instr, block) {
      if (instr->type != nir_instr_type_intrinsic) continue;
      auto *in = nir_instr_as_intrinsic(instr);
      if (in->intrinsic == nir_intrinsic_load_output || in->intrinsic == nir_intrinsic_load_per_vertex_output)
        refuse("framebuffer fetch: output load");
      if (in->intrinsic == nir_intrinsic_load_deref && nir_deref_mode_is(nir_src_as_deref(in->src[0]), nir_var_shader_out))
        refuse("framebuffer fetch: output read");
      if (in->intrinsic == nir_intrinsic_load_sample_pos || in->intrinsic == nir_intrinsic_load_sample_pos_or_center)
        refuse("sample position (the plugin passes sample positions in fragment push constants)");
    }
  }

  std::vector<uint8_t> sidecar() {
    bsn_sidecar s; memset(&s, 0, sizeof s);
    s.version = BSN_SIDECAR_VERSION; s.size = sizeof s; s.stage = bsn_stage_of(r.stage); s.set = set;
    Strings str;
    if (o.flags & BSN_OPT_SAFE_ALIGN) s.flags |= BSN_SC_SAFE_ALIGN;
    // Layout facts by scanning the module, as nvmtl_spirv_mask / _stex_hi / _texel_mask / _declared scan decorations.
    auto declare = [&](unsigned dset, unsigned binding) {
      if (dset < 2 && binding < 512) s.declared[dset][binding >> 6] |= 1ull << (binding & 63);
      if (dset != set) return;
      if (binding == BSN_BINDING_ADDRESS_TABLE) s.slot_mask[BSN_SLOT_ADDRESS_TABLE >> 6] |= 1ull << (BSN_SLOT_ADDRESS_TABLE & 63);
      else if (binding < BSN_SLOT_ADDRESS_TABLE) s.slot_mask[binding >> 6] |= 1ull << (binding & 63);
      if (binding >= BSN_BINDING_STORAGE0 && binding < BSN_BINDING_STORAGE0 + 128) s.stex_hi = std::max(s.stex_hi, binding - BSN_BINDING_STORAGE0 + 1);
    };
    bool tableUsed = false;
    nir_foreach_variable_with_modes(v, n, nir_var_uniform | nir_var_image | nir_var_mem_ubo | nir_var_mem_ssbo) {
      if (v->data.mode == nir_var_mem_ubo || v->data.mode == nir_var_mem_ssbo) continue;  // by their resource index below
      const glsl_type *bare = glsl_without_array(v->type);
      if (!glsl_type_is_texture(bare) && !glsl_type_is_sampler(bare) && !glsl_type_is_image(bare)) continue;
      if ((heapTextures || heapSamplers) && v->data.descriptor_set == BSN_HEAP_SET) {
        s.flags |= BSN_SC_HEAP_SET;
        if (v == samplerHeap) s.flags |= BSN_SC_SAMPLER_HEAP;
        continue;
      }
      declare(v->data.descriptor_set, v->data.binding);
      if ((glsl_type_is_texture(bare) || glsl_type_is_image(bare)) && glsl_get_sampler_dim(bare) == GLSL_SAMPLER_DIM_BUF && v->data.descriptor_set == set) {
        unsigned b = v->data.binding;
        if (b >= BSN_BINDING_TEXTURE0 && b < BSN_BINDING_TEXTURE0 + 128) s.texel_mask[(b - 32) >> 6] |= 1ull << ((b - 32) & 63);
        else if (b >= BSN_BINDING_STORAGE0 && b < BSN_BINDING_STORAGE0 + 128) s.texel_mask[2 + ((b - 480) >> 6)] |= 1ull << ((b - 480) & 63);
      }
    }
    nir_foreach_function_impl(impl, n) nir_foreach_block(block, impl) nir_foreach_instr(instr, block) {
      if (instr->type == nir_instr_type_alu) {
        auto *alu = nir_instr_as_alu(instr);
        if (alu->def.bit_size == 16 && nir_alu_type_get_base_type(nir_op_infos[alu->op].output_type) == nir_type_float) s.caps |= BSN_CAP_FLOAT16;
        continue;
      }
      if (instr->type != nir_instr_type_intrinsic) continue;
      auto *in = nir_instr_as_intrinsic(instr);
      if (in->intrinsic == nir_intrinsic_vulkan_resource_index) {
        declare(nir_intrinsic_desc_set(in), nir_intrinsic_binding(in));
        if (nir_intrinsic_desc_set(in) == 2) s.flags |= BSN_SC_HEAP_SET;
        if (nir_intrinsic_binding(in) == BSN_BINDING_ADDRESS_TABLE) tableUsed = true;
      }
      if (isGlobalAccess(in->intrinsic) || in->intrinsic == nir_intrinsic_shared_atomic || in->intrinsic == nir_intrinsic_shared_atomic_swap) {
        unsigned bits = in->intrinsic == nir_intrinsic_store_global ? nir_src_bit_size(in->src[0]) : in->def.bit_size;
        bool atomic = in->intrinsic != nir_intrinsic_load_global && in->intrinsic != nir_intrinsic_store_global && in->intrinsic != nir_intrinsic_load_global_constant;
        if (atomic && bits == 64) s.caps |= BSN_CAP_INT64_ATOMICS;
        if (!atomic && bits == 16) s.caps |= BSN_CAP_STORAGE16;
      }
    }
    if (tableUsed) s.flags |= BSN_SC_TABLE_UBO;
    if (tablePushUsed) s.flags |= BSN_SC_TABLE_PUSH;
    nir_foreach_variable_with_modes(v, n, nir_var_shader_in | nir_var_shader_out)
      if (glsl_get_base_type(glsl_without_array(v->type)) == GLSL_TYPE_FLOAT16) s.caps |= BSN_CAP_FLOAT16;
    if (r.stage == MESA_SHADER_VERTEX) {
      nir_foreach_shader_in_variable(v, n) {
        if (v->data.location < VERT_ATTRIB_GENERIC0) continue;
        unsigned loc = v->data.location - VERT_ATTRIB_GENERIC0;
        if (loc >= 32) continue;
        switch (glsl_get_base_type(glsl_without_array(v->type))) {
        case GLSL_TYPE_INT: case GLSL_TYPE_INT16: case GLSL_TYPE_INT8: case GLSL_TYPE_INT64: s.vertex_input_kind[loc] = 2; break;
        case GLSL_TYPE_UINT: case GLSL_TYPE_UINT16: case GLSL_TYPE_UINT8: case GLSL_TYPE_UINT64: s.vertex_input_kind[loc] = 3; break;
        default: s.vertex_input_kind[loc] = 1; break;
        }
      }
    }
    for (int i = 0; i < 3; i++) s.local_size[i] = r.stage == MESA_SHADER_COMPUTE ? n->info.workgroup_size[i] : 0;
    s.align_mask = alignMask; s.align_req = alignReq; s.align_untraceable = untraceable; s.align_accesses = alignAccesses;
    s.constant_data_size = n->constant_data_size; s.shared_size = n->info.shared_size;
    s.push_constant_bytes = r.stage == MESA_SHADER_COMPUTE ? BSN_DISPATCH_PC_BYTES : 0;
    for (auto &t : r.render_targets) if (t.written && t.index >= 0 && t.index < 32) {
      if (t.dual_index) s.flags |= BSN_SC_INDEX1;
      else s.render_targets_written |= 1u << t.index;
    }
    for (int k : r.requires_no_attachment) if (k >= 0 && k < 32) s.requires_no_attachment |= 1u << k;
    nir_function_impl *entry = nir_shader_get_entrypoint(n);
    snprintf(s.entry, sizeof s.entry, "%s", entry->function->name);

    std::vector<bsn_binding> bindings;
    for (auto &bd : r.bindings) {
      bsn_binding x; memset(&x, 0, sizeof x);
      x.set = set; x.metal_index = bd.metal_index; x.name_offset = str.add(bd.arg_name);
      x.flags = (bd.used ? BSN_BF_USED : 0) | (bd.present ? BSN_BF_PRESENT : 0);
      if (bd.kind == "ubo" || bd.kind == "device_buffer") {
        x.kind = BSN_BIND_BUFFER; x.binding = BSN_BINDING_ADDRESS_TABLE;
        if (x.metal_index < 0) x.metal_index = bd.kind == "ubo" ? bd.slot : bd.slot / 8;
        if (bd.kind == "device_buffer") x.flags |= BSN_BF_DEVICE;
        else if (x.metal_index >= 0 && x.metal_index < 32)
          x.flags |= uint32_t(boundEnd[x.metal_index]) << BSN_BIND_DIRECT_END_SHIFT;
      } else if (bd.kind == "texture") {
        x.kind = BSN_BIND_TEXTURE; x.binding = BSN_BINDING_TEXTURE0 + bd.metal_index; x.flags |= BSN_BF_READ;
      } else if (bd.kind == "storage_texture") {
        x.kind = BSN_BIND_STORAGE_TEXTURE; x.binding = BSN_BINDING_STORAGE0 + bd.metal_index;
        x.flags |= BSN_BF_WRITE | (bd.access == "read_write" ? BSN_BF_READ : 0);
      } else if (bd.kind == "sampler") {
        x.kind = BSN_BIND_SAMPLER; x.binding = BSN_BINDING_SAMPLER0 + bd.metal_index;
      } else if (bd.kind == "constexpr_sampler") {
        x.kind = BSN_BIND_CONSTEXPR_SAMPLER; x.binding = BSN_BINDING_SAMPLER0 + bd.slot; x.metal_index = -1;
      } else if (bd.kind == "threadgroup_buffer") {
        x.kind = BSN_BIND_THREADGROUP; x.binding = 0; x.metal_index = (bd.slot - TG_TABLE_OFFSET) / 4;
      } else continue;  // fb_fetch: refused above, or lowered by a harness
      bindings.push_back(x);
    }
    // Varying locations as the module has them (a harness may have linked the NIR already), by variable name.
    std::map<std::string, unsigned> located;
    nir_foreach_variable_with_modes(v, n, r.stage == MESA_SHADER_FRAGMENT ? nir_var_shader_in : nir_var_shader_out)
      if (v->name && v->data.location >= VARYING_SLOT_VAR0) located[v->name] = v->data.location - VARYING_SLOT_VAR0;
    std::vector<bsn_varying> varyings;
    for (auto &v : r.varyings) {
      bsn_varying x; memset(&x, 0, sizeof x);
      auto at = located.find(v.name);
      x.name_offset = str.add(v.name); x.location = at != located.end() ? at->second : v.slot;
      x.components = v.comps; x.bits = v.bits; x.flat = v.interp == "flat";
      varyings.push_back(x);
    }
    std::vector<bsn_attribute> attributes;
    for (auto &a : r.attributes) {
      bsn_attribute x; memset(&x, 0, sizeof x);
      x.location = a.index; x.components = a.comps; x.bits = a.bits;
      x.kind = a.index >= 0 && a.index < 32 ? s.vertex_input_kind[a.index] : 0;
      attributes.push_back(x);
    }
    std::vector<bsn_sampler> constSamplers;
    for (auto &bd : r.bindings) if (bd.kind == "constexpr_sampler") {
      bsn_sampler x; memset(&x, 0, sizeof x);
      x.word0 = bd.sampler_word; x.slot = bd.slot; memcpy(x.address, bd.sampler.address, 3);
      x.min_linear = bd.sampler.min_linear; x.mag_linear = bd.sampler.mag_linear; x.mip_filter = bd.sampler.mip_filter;
      x.compare = bd.sampler.compare; x.anisotropy = bd.sampler.anisotropy; x.border = bd.sampler.border;
      x.pixel_coords = bd.sampler.pixel_coords; x.min_lod = bd.sampler.min_lod; x.max_lod = bd.sampler.max_lod;
      constSamplers.push_back(x);
    }
    std::vector<uint8_t> out(sizeof s);
    auto append = [&](const void *p, size_t bytes, uint32_t &offset) {
      while (out.size() % 8) out.push_back(0);
      offset = out.size(); out.insert(out.end(), (const uint8_t *)p, (const uint8_t *)p + bytes);
    };
    s.n_bindings = bindings.size(); append(bindings.data(), bindings.size() * sizeof(bsn_binding), s.bindings_offset);
    s.n_varyings = varyings.size(); append(varyings.data(), varyings.size() * sizeof(bsn_varying), s.varyings_offset);
    s.n_attributes = attributes.size(); append(attributes.data(), attributes.size() * sizeof(bsn_attribute), s.attributes_offset);
    s.n_samplers = constSamplers.size(); append(constSamplers.data(), constSamplers.size() * sizeof(bsn_sampler), s.samplers_offset);
    s.strings_size = str.data.size(); append(str.data.data(), str.data.size(), s.strings_offset);
    while (out.size() % 8) out.push_back(0);
    memcpy(out.data(), &s, sizeof s);
    return out;
  }

  // The plugin binds a normalized VkSampler for a pixel-coordinate state (its own and the app's), so the shader
  // addresses those texels itself. A harness's bound resources keep their own samplers.
  void lowerPixelSamplers() {
    if (o.keep_bound_resources) return;
    std::map<unsigned, AirSampler> states;
    for (auto &bd : r.bindings) {
      if (bd.kind == "constexpr_sampler" && (bd.sampler.pixel_coords || bd.sampler.bicubic)) states[bd.slot] = bd.sampler;
      if (bd.kind == "sampler" && bd.metal_index >= 0 && o.pixel_samplers.count(bd.metal_index))
        states[bd.metal_index] = o.pixel_samplers.at(bd.metal_index);
    }
    try { air_lower_pixel_samplers(n, states); }
    catch (const BsnRefusal &) { throw; }
    catch (const AirError &e) { refuse(e.what()); }
  }

  std::vector<uint8_t> run() {
    refusals();
    lowerPixelSamplers();
    // Before the first table read: the table type carries the heap-slot entries only when a texture reads them.
    if (o.flags & BSN_OPT_HEAP_TEXTURES)
      nir_foreach_function_impl(impl, n) nir_foreach_block(block, impl) nir_foreach_instr(instr, block)
        if (instr->type == nir_instr_type_tex && nir_tex_instr_src_index(nir_instr_as_tex(instr), nir_tex_src_texture_deref) < 0 &&
            nir_instr_as_tex(instr)->sampler_dim != GLSL_SAMPLER_DIM_BUF) heapTextures = true;
    if (o.flags & BSN_OPT_HEAP_SAMPLERS)
      nir_foreach_function_impl(impl, n) nir_foreach_block(block, impl) nir_foreach_instr(instr, block)
        if (instr->type == nir_instr_type_tex && nir_tex_instr_src_index(nir_instr_as_tex(instr), nir_tex_src_texture_deref) < 0 &&
            nir_tex_instr_need_sampler(nir_instr_as_tex(instr))) heapSamplers = true;
    tablePush = (o.flags & BSN_OPT_TABLE_PUSH) && r.stage != MESA_SHADER_COMPUTE;
    if (o.flags & BSN_OPT_BOUND_CONSTANT_LOADS) NIR_PASS(_, n, nir_opt_constant_folding);
    lowerBuffers();
    if (r.stage == MESA_SHADER_COMPUTE) lowerKernelGrid();
    lowerTextures();
    lowerImages();
    alignment();
    n->info.num_ubos = 0;
    nir_shader_gather_info(n, nir_shader_get_entrypoint(n));
    nir_validate_shader(n, "BigSurf plugin contract adapter");
    return sidecar();
  }
};

}  // namespace

std::vector<uint8_t> bsn_adapt(AirFrontendResult &r, const BsnAdaptOptions &o) {
  if (!r.nir) throw BsnRefusal(BSN_E_ARGUMENT, "no NIR");
  bsn_stage_of(r.stage);
  return Adapter(r, o).run();
}

static void hex32(const char *hex, uint8_t out[32]) {
  memset(out, 0, 32);
  for (int i = 0; i < 32 && hex[2 * i] && hex[2 * i + 1]; i++) {
    auto nib = [](char c) { return c >= 'a' ? c - 'a' + 10 : c >= 'A' ? c - 'A' + 10 : c - '0'; };
    out[i] = uint8_t(nib(hex[2 * i]) << 4 | nib(hex[2 * i + 1]));
  }
}

std::vector<uint8_t> bsn_container_write(const nir_shader *nir, uint32_t stage, const std::vector<uint8_t> &sidecar) {
  struct blob blob;
  blob_init(&blob);
  nir_serialize(&blob, nir, false);
  if (blob.out_of_memory) { blob_finish(&blob); throw BsnRefusal(BSN_E_INTERNAL, "nir_serialize: out of memory"); }
  bsn_container_header h; memset(&h, 0, sizeof h);
  h.magic = BSN_CONTAINER_MAGIC; h.version = BSN_CONTAINER_VERSION; h.header_size = sizeof h; h.stage = stage;
  snprintf(h.mesa_build_id, sizeof h.mesa_build_id, "%s", BSN_MESA_BUILD_ID);
  hex32(BSN_FRONTEND_DIGEST, h.frontend_digest);
  h.adapter_version = BSN_ADAPTER_VERSION;
  std::vector<uint8_t> out(sizeof h);
  h.nir_offset = out.size(); h.nir_size = blob.size;
  out.insert(out.end(), blob.data, blob.data + blob.size);
  blob_finish(&blob);
  while (out.size() % 8) out.push_back(0);
  h.sidecar_offset = out.size(); h.sidecar_size = sidecar.size();
  out.insert(out.end(), sidecar.begin(), sidecar.end());
  _mesa_blake3_compute(out.data() + h.nir_offset, out.size() - h.nir_offset, h.payload_blake3);
  memcpy(out.data(), &h, sizeof h);
  return out;
}

nir_shader *bsn_container_read(void *mem_ctx, const void *data, size_t size, const nir_shader_compiler_options *options,
                               const bsn_sidecar **sidecar) {
  const bsn_container_header *h; const void *blobData; size_t blobSize;
  int rc = bsn_container_view(data, size, BSN_MESA_BUILD_ID, &h, &blobData, &blobSize, sidecar);
  if (rc == BSN_E_BUILD_ID) {
    const char *id = ((const bsn_container_header *)data)->mesa_build_id;
    throw BsnRefusal(rc, "container from Mesa build " + std::string(id, strnlen(id, BSN_BUILD_ID_BYTES)) +
                     ", this library is " + BSN_MESA_BUILD_ID);
  }
  if (rc) throw BsnRefusal(rc, "not a well-formed container");
  blake3_hash digest;
  _mesa_blake3_compute((const uint8_t *)data + h->nir_offset, size - h->nir_offset, digest);
  if (memcmp(digest, h->payload_blake3, sizeof digest)) throw BsnRefusal(BSN_E_CONTAINER, "container payload digest differs");
  struct blob_reader reader;
  blob_reader_init(&reader, blobData, blobSize);
  nir_shader *nir = nir_deserialize(mem_ctx, options, &reader);
  if (!nir || reader.overrun) { if (nir) ralloc_free(nir); throw BsnRefusal(BSN_E_CONTAINER, "NIR blob does not deserialize"); }
  return nir;
}

std::vector<uint8_t> bsn_link_nir(const bsn_sidecar *vs, nir_shader *fs, const bsn_sidecar *fss, bool &changed) {
  enum { NL = 128 };
  changed = false;
  auto *vv = (const bsn_varying *)((const char *)vs + vs->varyings_offset);
  auto *fv = (const bsn_varying *)((const char *)fss + fss->varyings_offset);
  std::map<std::string, uint32_t> out;
  bool used[NL] = {};
  for (uint32_t i = 0; i < vs->n_varyings; i++) {
    if (vv[i].location >= NL) throw BsnRefusal(BSN_E_ADAPTER, "vertex varying location out of range");
    used[vv[i].location] = true; out[bsn_sidecar_string(vs, vv[i].name_offset)] = vv[i].location;
  }
  uint32_t remap[NL]; bool have[NL] = {};
  for (uint32_t i = 0; i < NL; i++) remap[i] = i;
  uint32_t next = 0;
  for (uint32_t i = 0; i < fss->n_varyings; i++) {
    uint32_t L = fv[i].location, T;
    if (L >= NL || have[L]) throw BsnRefusal(BSN_E_ADAPTER, "fragment varying location out of range or repeated");
    auto it = out.find(bsn_sidecar_string(fss, fv[i].name_offset));
    if (it != out.end()) T = it->second;
    else { while (next < NL && used[next]) next++; if (next >= NL) throw BsnRefusal(BSN_E_ADAPTER, "no free varying location"); T = next; used[next] = true; }
    have[L] = true; remap[L] = T; if (T != L) changed = true;
  }
  std::vector<uint8_t> side((const uint8_t *)fss, (const uint8_t *)fss + fss->strings_offset + fss->strings_size);
  while (side.size() % 8) side.push_back(0);
  if (!changed) return side;
  nir_foreach_shader_in_variable(v, fs) {
    if (v->data.location < VARYING_SLOT_VAR0) continue;
    uint32_t L = v->data.location - VARYING_SLOT_VAR0;
    if (L >= NL || !have[L]) throw BsnRefusal(BSN_E_ADAPTER, "fragment input the sidecar does not name");
    v->data.location = VARYING_SLOT_VAR0 + remap[L];
  }
  auto *nv = (bsn_varying *)(side.data() + fss->varyings_offset);
  for (uint32_t i = 0; i < fss->n_varyings; i++) nv[i].location = remap[nv[i].location];
  nir_shader_gather_info(fs, nir_shader_get_entrypoint(fs));
  return side;
}
