// AIR-derived NIR execution against the N1 case contract, using Mesa llvmpipe.
#include "frontend/air2nir.h"
#include "llvm/Support/JSON.h"
#include "llvm/Support/MemoryBuffer.h"
#include "nir_builder.h"
#include "sampling_profile.hpp"
#include "pixel_sampler_case.hpp"
#include "pipe/p_context.h"
#include "pipe/p_screen.h"
#include "pipe/p_state.h"
#include "util/u_inlines.h"
#include "llvmpipe/lp_public.h"
#include "sw/null/null_sw_winsys.h"
#include <algorithm>
#include <array>
#include <cstdio>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <memory>
#include <vector>

using namespace llvm;
using Bytes = std::vector<uint8_t>;
#include "storage_image_lowering.hpp"
#include "quad_profile.hpp"
static std::string root;
static Bytes read(const std::string &path) {
  auto data = MemoryBuffer::getFile(root + "/" + path);
  if (!data) throw AirError("cannot read " + path);
  return Bytes((*data)->getBufferStart(), (*data)->getBufferEnd());
}
static std::string text(const json::Object &o, const char *key) {
  auto value = o.getString(key); if (!value) throw AirError(std::string("missing ") + key);
  return value->str();
}
static unsigned number(const json::Object &o, const char *key) {
  auto value = o.getInteger(key); if (!value || *value < 0) throw AirError(std::string("invalid ") + key);
  return *value;
}
#include <set>
#include "implicit_tile.hpp"
#include "kernel_lowering.hpp"
#include "linked_case.hpp"
static void finish(pipe_screen *screen, pipe_context *ctx) {
  pipe_fence_handle *fence = nullptr; ctx->flush(ctx, &fence, 0);
  if (!screen->fence_finish(screen, ctx, fence, OS_TIMEOUT_INFINITE)) throw AirError("CPU fence failed");
  screen->fence_reference(screen, &fence, nullptr);
}
static void constant(pipe_context *ctx, mesa_shader_stage stage, unsigned slot, const void *data, size_t size) {
  if (slot >= 16) throw AirError("CPU adapter constant slot >= 16");
  // LlvmPipe treats constant buffers shorter than one float as empty and
  // counts larger buffers in 32-bit words. Preserve valid byte/half loads.
  Bytes padded;
  if (size % 4) { padded.resize((size + 3) & ~size_t(3)); std::memcpy(padded.data(), data, size); data = padded.data(); size = padded.size(); }
  pipe_constant_buffer cb = {};
  cb.buffer = pipe_buffer_create_with_data(ctx, PIPE_BIND_CONSTANT_BUFFER, PIPE_USAGE_DEFAULT, size, data);
  if (!cb.buffer) throw AirError("CPU constant allocation");
  cb.buffer_size = size; ctx->set_constant_buffer(ctx, stage, slot, &cb);
  pipe_resource_reference(&cb.buffer, nullptr);
}
#include "blend_state.hpp"
#include "blend_profile.hpp"
#include "raster_state.hpp"
#include "interpolation_profile.hpp"
// LlvmPipe supplies window coordinates as a position varying. Run again after
// profile lowering, which can introduce fresh fragment-coordinate loads.
static void lowerCPUFragmentInputs(nir_shader *shader) {
  nir_variable *position=nullptr,*primitive=nullptr;bool changed=false;
  nir_foreach_shader_in_variable(v,shader){if(v->data.location==VARYING_SLOT_POS)position=v;if(v->data.location==VARYING_SLOT_PRIMITIVE_ID)primitive=v;}
  nir_foreach_function_impl(impl,shader) {
    nir_builder b=nir_builder_create(impl);
    nir_foreach_block(block,impl)nir_foreach_instr_safe(instr,block) {
      if(instr->type!=nir_instr_type_intrinsic)continue;
      auto *in=nir_instr_as_intrinsic(instr);nir_variable *value=nullptr;
      if(in->intrinsic==nir_intrinsic_load_frag_coord) {
        if(!position){position=nir_variable_create(shader,nir_var_shader_in,glsl_vec4_type(),"window_position");position->data.location=VARYING_SLOT_POS;position->data.interpolation=INTERP_MODE_NOPERSPECTIVE;}
        value=position;
      } else if(in->intrinsic==nir_intrinsic_load_primitive_id) {
        if(!primitive){primitive=nir_variable_create(shader,nir_var_shader_in,glsl_uint_type(),"primitive_id");primitive->data.location=VARYING_SLOT_PRIMITIVE_ID;primitive->data.interpolation=INTERP_MODE_FLAT;}
        value=primitive;
      } else continue;
      b.cursor=nir_before_instr(instr);nir_def_replace(&in->def,nir_load_var(&b,value));changed=true;
    }
    if(changed)nir_progress(true,impl,nir_metadata_none);
  }
  if(changed)nir_assign_io_var_locations(shader,nir_var_shader_in);
}
static AirFrontendResult compile(pipe_screen *screen, const json::Object &test, const char *entryKey,
                                 mesa_shader_stage stage, unsigned group) {
  AirOptions options; options.entry = text(test, entryKey); options.expectStage = stage;
  options.pluginAddressTable = true;   // the plugin's buffer contract (bsn_compile): constant buffers up to buffer(30)
  options.fpContract = std::getenv("BIGSURF_AIR_FP_CONTRACT") != nullptr;   // #923 SM3 D2 (BSN_OPT_FP_CONTRACT)
  options.fp16ModeOnUse = std::getenv("BIGSURF_AIR_FP16_MODE_ON_USE") != nullptr;   // #923 SM3 D1
  std::vector<const json::Object *> images;
  if(auto *image=test.getObject("storage_image"))images.push_back(image);
  if(auto *list=test.getArray("storage_images"))for(auto &value:*list)images.push_back(value.getAsObject());
  for(auto *image:images) {
    unsigned slot=number(*image,"slot");if(slot>=16)throw AirError("storage image format slot");
    auto format=image->getString("format");
    options.storageFormat[slot]=format=="rgba16float"?AIR_STORAGE_FLOAT16:format=="rgba32float"?AIR_STORAGE_FLOAT32:
        (format=="rgba8unorm" || format=="bgra8unorm")?AIR_STORAGE_UNORM8:AIR_STORAGE_UNKNOWN;
  }
  if(auto *block=test.getObject("imageblock")) {
    options.imageblockWidth=number(*block,"width");options.imageblockHeight=number(*block,"height");
  }
  ImplicitTile tile(test);tile.configure(options);
  options.coherentFramebufferFetch = stage == MESA_SHADER_FRAGMENT && screen->caps.fbfetch && screen->caps.fbfetch_coherent;
  auto *fc=test.getObject((std::string(entryKey)+"_constants").c_str());if(!fc)fc=test.getObject("constants");
  if(fc)for(auto &kv:*fc){std::vector<double> values;
    if(auto *array=kv.second.getAsArray()){for(auto &v:*array){auto n=v.getAsNumber();if(!n)throw AirError("constant component");values.push_back(*n);}}
    else {auto n=kv.second.getAsNumber();if(!n)throw AirError("constant value");values.push_back(*n);}
    if(values.empty())throw AirError("empty constant");options.fc[std::stoi(kv.first.str())]=std::move(values);
  }
  caseLinkedFunctions("", test, options);
  // Python resolves the metallib entry to its hash-verified AIR file.
  auto result = air_frontend((root + "/" + text(test, (std::string(entryKey)+"_air").c_str())).c_str(), options,
                            screen->nir_options[stage]);
  lowerCasePixelSamplers(result, test);
  if(stage==MESA_SHADER_FRAGMENT)lowerCPUFragmentInputs(result.nir);
  for (const auto &rt : result.render_targets)
    if (rt.fb_fetch && rt.index != 0 && !(rt.index == 1 && test.getObject("auxiliary_target")) && !(rt.index == 2 && test.getObject("scalar_target"))) throw AirError("CPU framebuffer fetch requires attachment zero");
  if (stage == MESA_SHADER_COMPUTE) {
    result.nir->info.workgroup_size[0] = group;
    result.nir->info.workgroup_size[1] = result.nir->info.workgroup_size[2] = 1;
    result.nir->info.workgroup_size_variable = false;tile.specialize(result.nir);
    if(auto *size=test.getArray("group_size")) {
      if(tile.enabled || size->size()!=3)throw AirError("group_size requires three dimensions without implicit tiles");
      for(unsigned i=0;i<3;i++)result.nir->info.workgroup_size[i]=(*size)[i].getAsInteger().value_or(0);
      if(uint64_t(result.nir->info.workgroup_size[0])*result.nir->info.workgroup_size[1]*result.nir->info.workgroup_size[2]!=group)
        throw AirError("group_size must multiply to group");
    }
  }
  return result;
}
// Gallium's vertex/interpolation/color interfaces carry float32 lanes. Preserve
// AIR half values with conversions at those interfaces, not bitcasts of f32 to f16.
static void widenHalfIO(nir_shader *n) {
  std::map<nir_variable *,bool> changed;
  nir_foreach_variable_with_modes(v,n,nir_var_shader_in|nir_var_shader_out) {
    if(glsl_get_base_type(v->type)!=GLSL_TYPE_FLOAT16)continue;
    if(!glsl_type_is_scalar(v->type) && !glsl_type_is_vector(v->type))throw AirError("CPU half aggregate IO unsupported");
    v->type=glsl_vector_type(GLSL_TYPE_FLOAT,glsl_get_vector_elements(v->type));changed[v]=true;
  }
  if(changed.empty())return;
  nir_foreach_function_impl(impl,n){nir_builder b=nir_builder_create(impl);
    nir_foreach_block(block,impl)nir_foreach_instr_safe(instr,block){
      if(instr->type==nir_instr_type_deref){auto *d=nir_instr_as_deref(instr);
        if(d->deref_type==nir_deref_type_var && changed.count(d->var))d->type=d->var->type;
        continue;
      }
      if(instr->type!=nir_instr_type_intrinsic)continue;auto *in=nir_instr_as_intrinsic(instr);
      if(in->intrinsic!=nir_intrinsic_load_deref && in->intrinsic!=nir_intrinsic_store_deref)continue;
      auto *d=nir_src_as_deref(in->src[0]);if(!changed.count(nir_deref_instr_get_variable(d)))continue;
      if(d->deref_type!=nir_deref_type_var)throw AirError("CPU half IO indirect dereference unsupported");
      if(in->intrinsic==nir_intrinsic_load_deref){in->def.bit_size=32;b.cursor=nir_after_instr(instr);
        auto *half=nir_f2f16_rtne(&b,&in->def);nir_def_rewrite_uses_after(&in->def,half);
      }else {b.cursor=nir_before_instr(instr);nir_src_rewrite(&in->src[1],nir_f2f32(&b,in->src[1].ssa));}
    }
  }
}
static void prepare(pipe_screen *screen, pipe_context *ctx, AirFrontendResult &shader,
                    std::map<unsigned, Bytes> &buffers, bool quadBlocks=false) {
  uint64_t table[32] = {};
  // Gallium constant slots 14 and 15 hold constant data and the driver table; a constant buffer above slot 13
  // (the plugin contract reaches buffer(30), #105 N4) moves to the lowest slot no other constant buffer uses.
  std::map<unsigned, unsigned> moved;
  {
    std::set<unsigned> used;
    for (const auto &binding : shader.bindings) if (binding.used && binding.kind == "ubo" && binding.slot < 14) used.insert(binding.slot);
    unsigned next = 0;
    for (const auto &binding : shader.bindings) if (binding.used && binding.kind == "ubo" && binding.slot >= 14 && !moved.count(binding.slot)) {
      while (next < 14 && used.count(next)) next++;
      if (next >= 14) throw AirError("CPU adapter has no free constant slot for buffer(" + std::to_string(binding.slot) + ")");
      moved[binding.slot] = next; used.insert(next);
    }
  }
  for (const auto &binding : shader.bindings) {
    if (!binding.used) continue;
    if (binding.kind == "device_buffer" || binding.kind == "ubo") {
      auto it = buffers.find(binding.metal_index);
      if (it == buffers.end()) throw AirError("missing buffer " + std::to_string(binding.metal_index));
      if (binding.kind == "device_buffer") {
        if (binding.metal_index >= 32) throw AirError("CPU buffer index >= 32");
        table[binding.metal_index] = uintptr_t(it->second.data());
      } else {
        unsigned slot = moved.count(binding.slot) ? moved.at(binding.slot) : unsigned(binding.slot);
        constant(ctx, shader.stage, slot, it->second.data(), it->second.size());
      }
    } else if (binding.kind == "constexpr_sampler") {
      if (shader.stage != MESA_SHADER_FRAGMENT && shader.stage != MESA_SHADER_COMPUTE) throw AirError("CPU constexpr sampler requires fragment or compute stage");
    } else if (binding.kind != "texture" && binding.kind != "storage_texture" && binding.kind != "sampler" && binding.kind != "fb_fetch") {
      throw AirError("CPU binding unsupported: " + binding.kind);
    }
  }
  nir_shader *n = shader.nir;
  if(shader.stage==MESA_SHADER_FRAGMENT)lowerCPUFragmentInputs(n);
  if(shader.stage!=MESA_SHADER_COMPUTE)widenHalfIO(n);
  nir_foreach_function_impl(impl, n) {
    nir_builder b = nir_builder_create(impl);
    nir_foreach_block(block, impl) nir_foreach_instr_safe(instr, block) {
      if (instr->type == nir_instr_type_tex) {
        auto *t = nir_instr_as_tex(instr);
        // Gallivm's half texture result helper truncates. Fetch float lanes
        // and explicitly round once to preserve AIR's half sample result.
        if(t->def.bit_size==16 && nir_alu_type_get_base_type(t->dest_type)==nir_type_float) {
          t->def.bit_size=32;t->dest_type=nir_type_float32;b.cursor=nir_after_instr(instr);
          auto *half=nir_f2f16_rtne(&b,&t->def);nir_def_rewrite_uses_after(&t->def,half);
        }
        BITSET_SET(n->info.textures_used, t->texture_index);
        BITSET_SET(n->info.samplers_used, t->sampler_index);
        n->info.num_textures = std::max<unsigned>(n->info.num_textures, t->texture_index + 1);
      }
      if (instr->type != nir_instr_type_intrinsic) continue;
      auto *in = nir_instr_as_intrinsic(instr);
      b.cursor = nir_before_instr(instr);
      if (in->intrinsic == nir_intrinsic_load_ubo && nir_src_is_const(in->src[0]) &&
          nir_src_as_uint(in->src[0]) == unsigned(shader.driver_table_ubo)) {
        nir_src_rewrite(&in->src[0], nir_imm_int(&b, 15));
      } else if (in->intrinsic == nir_intrinsic_load_ubo && nir_src_is_const(in->src[0]) && moved.count(nir_src_as_uint(in->src[0]))) {
        nir_src_rewrite(&in->src[0], nir_imm_int(&b, moved.at(nir_src_as_uint(in->src[0]))));
      } else if (in->intrinsic == nir_intrinsic_load_constant) {
        auto *offset = nir_iadd_imm(&b, in->src[0].ssa, nir_intrinsic_base(in));
        auto *v = nir_load_ubo(&b, in->def.num_components, in->def.bit_size, nir_imm_int(&b, 14), offset,
                              .align_mul=nir_intrinsic_align_mul(in), .align_offset=nir_intrinsic_align_offset(in), .range=~0u);
        nir_def_replace(&in->def, v);
      }
    }
  }
  constant(ctx, shader.stage, 15, table, sizeof(table));
  if (n->constant_data_size) constant(ctx, shader.stage, 14, n->constant_data, n->constant_data_size);
  n->info.num_ubos = 16;
  if (shader.stage == MESA_SHADER_COMPUTE) {
    nir_lower_compute_system_values_options options = {};
    options.global_id_is_32bit = true;
    NIR_PASS(_, n, nir_lower_compute_system_values, &options);
    if(quadBlocks)lowerQuadBlockLayout(n);
  }
  // Gallivm consumes generic lane shuffles, not NIR's quad intrinsics.
  // Its fragment vectors store consecutive 2x2 quads in lane order.
  nir_lower_subgroups_options subgroup = {};
  subgroup.ballot_bit_size = 32; subgroup.ballot_components = 1;
  subgroup.lower_quad = true;
  NIR_PASS(_, n, nir_lower_subgroups, &subgroup);
  nir_shader_gather_info(n, nir_shader_get_entrypoint(n));
  nir_validate_shader(n, "BigSurf frontend");
  if (screen->finalize_nir) screen->finalize_nir(screen, n, true);
  nir_validate_shader(n, "BigSurf CPU adapter");
}
// Listed storage images expose one level; replace their AIR stores with level-0 stores
// carrying the bound format, as lowerStorageImageMips does for a single image chain.
static void lowerListedImageStores(AirFrontendResult &shader,unsigned slot,pipe_format format,bool readable=false) {
  auto *n=shader.nir;
  NIR_PASS(_,n,nir_lower_fp16_casts,nir_lower_fp16_rtz);NIR_PASS(_,n,nir_opt_constant_folding);
  nir_foreach_function_impl(impl,n) {
    std::vector<nir_intrinsic_instr *> stores;
    nir_foreach_block(block,impl)nir_foreach_instr(instr,block)
      if(instr->type==nir_instr_type_intrinsic && nir_instr_as_intrinsic(instr)->intrinsic==nir_intrinsic_image_store) {
        auto *in=nir_instr_as_intrinsic(instr);
        if(nir_src_is_const(in->src[0]) && nir_src_as_uint(in->src[0])==slot)stores.push_back(in);
      }
    nir_builder b=nir_builder_create(impl);
    for(auto *in:stores) {
      if(!nir_src_is_const(in->src[4]) || nir_src_as_uint(in->src[4])!=0)throw AirError("listed storage image requires mip zero stores");
      b.cursor=nir_before_instr(&in->instr);
      _nir_image_store_indices ix{};ix.image_dim=GLSL_SAMPLER_DIM_2D;ix.format=format;ix.access=readable?ACCESS_COHERENT:ACCESS_NON_READABLE;ix.src_type=nir_type_float32;
      _nir_build_image_store(&b,nir_imm_int(&b,slot),in->src[1].ssa,nir_imm_int(&b,0),nir_f2f32(&b,in->src[3].ssa),nir_imm_int(&b,0),ix);
      BITSET_SET(n->info.images_used,slot);n->info.num_images=std::max<unsigned>(n->info.num_images,slot+1);
      nir_instr_remove(&in->instr);
    }
  }
  nir_metadata_invalidate(n);nir_validate_shader(n,"listed storage images");
}
// Sampled textures, explicit samplers and constexpr samplers for one stage.
static void bindSampling(pipe_screen *screen,pipe_context *ctx,const json::Object &test,const AirFrontendResult &fs,mesa_shader_stage stage) {
  std::array<void *,16> samplers={};unsigned sampler_count=0,view_count=0;
  std::array<pipe_sampler_view *,16> views={};
  std::vector<const json::Object *> textures;
  if(auto *list=test.getArray("textures"))for(auto &value:*list)textures.push_back(value.getAsObject());
  else if(auto *t=test.getObject("texture"))textures.push_back(t);
  for(auto *t:textures) {
    unsigned slot=number(*t,"slot");if(slot>=views.size() || views[slot])throw AirError("texture slot duplicate/range");
    pipe_resource desc={};desc.target=PIPE_TEXTURE_2D;unsigned bytesPerPixel=4;
    auto format=text(*t,"format");
    if(format=="rgba8unorm")desc.format=PIPE_FORMAT_R8G8B8A8_UNORM;
    else if(format=="bgra8unorm")desc.format=PIPE_FORMAT_B8G8R8A8_UNORM;
    else if(format=="rgba16float"){desc.format=PIPE_FORMAT_R16G16B16A16_FLOAT;bytesPerPixel=8;}
    else if(format=="rgba8uint"){desc.format=PIPE_FORMAT_R8G8B8A8_UINT;bytesPerPixel=4;}
    else if(format=="rgba16uint"){desc.format=PIPE_FORMAT_R16G16B16A16_UINT;bytesPerPixel=8;}
    else if(format=="rgba32uint"){desc.format=PIPE_FORMAT_R32G32B32A32_UINT;bytesPerPixel=16;}
    else if(format=="depth32float"){desc.format=PIPE_FORMAT_Z32_FLOAT;bytesPerPixel=4;}
    else throw AirError("sampled texture format unsupported");
    if(auto type=t->getString("type")){if(*type=="3d")desc.target=PIPE_TEXTURE_3D;else if(*type=="1d")desc.target=PIPE_TEXTURE_1D;else if(*type=="1d-array")desc.target=PIPE_TEXTURE_1D_ARRAY;
      else if(*type=="2d-array")desc.target=PIPE_TEXTURE_2D_ARRAY;else if(*type=="cube")desc.target=PIPE_TEXTURE_CUBE;else if(*type!="2d")throw AirError("sampled texture type unsupported");}
    desc.width0=number(*t,"width");desc.height0=number(*t,"height");desc.depth0=t->get("depth")?number(*t,"depth"):1;desc.array_size=t->get("layers")?number(*t,"layers"):1;desc.bind=PIPE_BIND_SAMPLER_VIEW;
    bool oneD=desc.target==PIPE_TEXTURE_1D || desc.target==PIPE_TEXTURE_1D_ARRAY;
    bool arrayed=desc.target==PIPE_TEXTURE_1D_ARRAY || desc.target==PIPE_TEXTURE_2D_ARRAY,cube=desc.target==PIPE_TEXTURE_CUBE;
    // A cube's six faces are its layers (+X -X +Y -Y +Z -Z) in the input.
    if(!desc.array_size || (!arrayed && !cube && desc.array_size!=1) || (cube && (desc.array_size!=6 || desc.width0!=desc.height0)) || (oneD && desc.height0!=1))throw AirError("sampled texture array shape");
    if(!desc.depth0 || (desc.target!=PIPE_TEXTURE_3D && desc.depth0!=1))throw AirError("sampled texture depth");
    if(!desc.width0 || !desc.height0)throw AirError("sampled texture extent");
    std::vector<std::string> mipInputs{text(*t,"input")};
    if(auto *mips=t->getArray("mip_inputs"))for(auto &v:*mips){auto name=v.getAsString();if(!name)throw AirError("texture mip input");mipInputs.push_back(name->str());}
    unsigned maxLevels=1;for(unsigned size=std::max({unsigned(desc.width0),unsigned(desc.height0),unsigned(desc.depth0)});size>1;size>>=1)++maxLevels;
    if(oneD)maxLevels=1;
    if(mipInputs.size()>maxLevels)throw AirError("texture mip count");
    desc.last_level=mipInputs.size()-1;
    auto *sampled=screen->resource_create(screen,&desc);if(!sampled)throw AirError("texture allocation");
    for(unsigned level=0;level<mipInputs.size();++level){
      unsigned width=std::max(1u,desc.width0>>level),height=std::max(1u,desc.height0>>level),depth=std::max(1u,unsigned(desc.depth0)>>level);
      auto data=read(mipInputs[level]);if(data.size()!=size_t(width)*height*depth*desc.array_size*bytesPerPixel)throw AirError("sampled texture byte extent");
      pipe_box box={};box.width=width;box.height=height;box.depth=depth*desc.array_size;
      ctx->texture_subdata(ctx,sampled,level,PIPE_MAP_WRITE,&box,data.data(),width*bytesPerPixel,width*height*bytesPerPixel);
    }
    pipe_sampler_view sv={};sv.format=desc.format;sv.target=desc.target;sv.u.tex.last_level=desc.last_level;sv.u.tex.last_layer=desc.array_size-1;
    sv.swizzle_r=PIPE_SWIZZLE_X;sv.swizzle_g=PIPE_SWIZZLE_Y;sv.swizzle_b=PIPE_SWIZZLE_Z;sv.swizzle_a=PIPE_SWIZZLE_W;
    views[slot]=ctx->create_sampler_view(ctx,sampled,&sv);if(!views[slot])throw AirError("texture view");view_count=std::max(view_count,slot+1);
  }
  if(view_count)ctx->set_sampler_views(ctx,stage,0,view_count,0,views.data());
  auto explicitSampler=[&](const json::Object &spec,unsigned slot) {
    if(slot>=samplers.size() || samplers[slot])throw AirError("sampler slot duplicate/range");
    auto filter=text(spec,"filter");if(filter!="nearest" && filter!="linear")throw AirError("explicit sampler filter");
    AirSampler pixel;
    if(casePixelSampler(spec,pixel)){   // the shader fetches its texels (lowerCasePixelSamplers); a plain sampler stands in
      pipe_sampler_state state={};state.wrap_s=state.wrap_t=state.wrap_r=PIPE_TEX_WRAP_CLAMP_TO_EDGE;
      state.min_img_filter=state.mag_img_filter=PIPE_TEX_FILTER_NEAREST;state.min_mip_filter=PIPE_TEX_MIPFILTER_NONE;
      samplers[slot]=ctx->create_sampler_state(ctx,&state);if(!samplers[slot])throw AirError("sampler creation");sampler_count=std::max(sampler_count,slot+1);
      return;
    }
    if(text(spec,"address")!="clamp-to-edge" || !spec.getBoolean("normalized_coordinates").value_or(false))throw AirError("explicit sampler mode");
    pipe_sampler_state state={};state.wrap_s=state.wrap_t=state.wrap_r=PIPE_TEX_WRAP_CLAMP_TO_EDGE;
    state.min_img_filter=state.mag_img_filter=filter=="linear"?PIPE_TEX_FILTER_LINEAR:PIPE_TEX_FILTER_NEAREST;state.min_mip_filter=PIPE_TEX_MIPFILTER_NONE;
    auto mip=spec.getString("mip_filter").value_or("none");
    if(mip!="none" && mip!="nearest" && mip!="linear")throw AirError("explicit mip filter");
    state.min_mip_filter=mip=="none"?PIPE_TEX_MIPFILTER_NONE:mip=="nearest"?PIPE_TEX_MIPFILTER_NEAREST:PIPE_TEX_MIPFILTER_LINEAR;
    state.min_lod=spec.getNumber("min_lod").value_or(0);state.max_lod=spec.getNumber("max_lod").value_or(1000);
    if(!std::isfinite(state.min_lod) || !std::isfinite(state.max_lod) || state.min_lod<0 || state.max_lod<state.min_lod)throw AirError("explicit sampler LOD range");
    if(auto compare=spec.getString("compare")){
      static const std::pair<const char *,unsigned> funcs[]={{"never",PIPE_FUNC_NEVER},{"less",PIPE_FUNC_LESS},{"equal",PIPE_FUNC_EQUAL},
        {"lessequal",PIPE_FUNC_LEQUAL},{"greater",PIPE_FUNC_GREATER},{"notequal",PIPE_FUNC_NOTEQUAL},{"greaterequal",PIPE_FUNC_GEQUAL},{"always",PIPE_FUNC_ALWAYS}};
      bool found=false;for(auto &[name,func]:funcs)if(*compare==name){state.compare_mode=PIPE_TEX_COMPARE_R_TO_TEXTURE;state.compare_func=func;found=true;}
      if(!found)throw AirError("explicit sampler compare function");
    }
    samplers[slot]=ctx->create_sampler_state(ctx,&state);if(!samplers[slot])throw AirError("sampler creation");sampler_count=std::max(sampler_count,slot+1);
  };
  if(auto *list=test.getArray("samplers"))for(auto &value:*list){auto &spec=*value.getAsObject();explicitSampler(spec,number(spec,"slot"));}
  else if(auto *t=test.getObject("texture"))if(t->getString("sampler")!="constexpr")explicitSampler(*t,number(*t,"sampler_slot"));
  for(const auto &binding:fs.bindings)if(binding.used){
    if(binding.kind=="texture" && (binding.slot<0 || binding.slot>=16 || !views[binding.slot]))throw AirError("missing CPU sampled texture");
    if(binding.kind=="sampler" && (binding.slot<0 || binding.slot>=16 || !samplers[binding.slot]))throw AirError("missing CPU sampler");
  }
  for (const auto &binding : fs.bindings) if (binding.used && binding.kind == "constexpr_sampler") {
    const auto &s=binding.sampler;
    // Compare sampling is not implemented by this harness yet.
    if(s.compare!=0 && s.compare!=8)throw AirError("CPU constexpr sampler comparison unsupported");
    static const unsigned wraps[]={PIPE_TEX_WRAP_CLAMP_TO_BORDER,PIPE_TEX_WRAP_CLAMP_TO_EDGE,
      PIPE_TEX_WRAP_REPEAT,PIPE_TEX_WRAP_MIRROR_REPEAT,PIPE_TEX_WRAP_MIRROR_CLAMP_TO_EDGE};
    pipe_sampler_state state={};
    state.wrap_s=wraps[s.address[0]];state.wrap_t=wraps[s.address[1]];state.wrap_r=wraps[s.address[2]];
    state.min_img_filter=s.min_linear?PIPE_TEX_FILTER_LINEAR:PIPE_TEX_FILTER_NEAREST;
    state.mag_img_filter=s.mag_linear?PIPE_TEX_FILTER_LINEAR:PIPE_TEX_FILTER_NEAREST;
    state.min_mip_filter=s.mip_filter==0?PIPE_TEX_MIPFILTER_NONE:s.mip_filter==1?PIPE_TEX_MIPFILTER_NEAREST:PIPE_TEX_MIPFILTER_LINEAR;
    state.unnormalized_coords=s.pixel_coords;state.min_lod=s.min_lod;state.max_lod=s.pixel_coords?0:s.max_lod;
    state.max_anisotropy=s.anisotropy>1?s.anisotropy:0;
    for(unsigned c=0;c<3;c++)state.border_color.f[c]=s.border==2?1:0;
    state.border_color.f[3]=s.border?1:0;
    samplers[binding.slot]=ctx->create_sampler_state(ctx,&state);
    if(!samplers[binding.slot])throw AirError("CPU constexpr sampler creation failed");
    sampler_count=std::max(sampler_count,unsigned(binding.slot+1));
  }
  if(sampler_count)ctx->bind_sampler_states(ctx,stage,0,sampler_count,samplers.data());
}
static Bytes execute(pipe_screen *screen, pipe_context *ctx, const json::Object &test) {
  std::map<unsigned, Bytes> buffers;
  for (auto &value : *test.getArray("buffers")) {
    const auto &b = *value.getAsObject(); buffers[number(b, "slot")] = read(text(b, "input"));
  }
  if (text(test, "kind") == "compute") {
    ImplicitTile tile(test);
    unsigned group = number(test, "group"), threads = number(test, "threads");
    if (!group || threads % group) throw AirError("CPU test requires complete groups");
    auto shader = compile(screen, test, "entry", MESA_SHADER_COMPUTE, group);
    std::set<unsigned> storageSlots;
    if(auto *image=test.getObject("storage_image"))storageSlots.insert(number(*image,"slot"));
    if(auto *list=test.getArray("storage_images"))for(auto &value:*list)storageSlots.insert(number(*value.getAsObject(),"slot"));
    if(tile.attachment)storageSlots.insert(tile.slot);
    for(const auto &binding:shader.bindings)if(binding.used && binding.kind=="storage_texture" && !storageSlots.count(binding.slot))
      throw AirError("missing CPU storage texture");
    // Listed storage images, plus the attachment copy of an implicit tile. A listed mip
    // chain binds level 0 at its slot and each further level at a free slot above all
    // listed slots; its stores select the level view from AIR's mip operand.
    struct ListedImage {pipe_resource *resource=nullptr;unsigned slot=0,width=0,height=0,bpp=0;std::vector<unsigned> slots;};
    std::vector<ListedImage> listed;
    unsigned spareSlot=tile.attachment?tile.slot+1:0;
    if(auto *list=test.getArray("storage_images"))for(auto &value:*list)spareSlot=std::max(spareSlot,unsigned(number(*value.getAsObject(),"slot"))+1);
    auto listImage=[&](unsigned slot,const std::string &format,unsigned width,unsigned height,std::vector<std::string> inputs,unsigned access) {
      pipe_format pf;unsigned bpp;
      if(format=="rgba16float"){pf=PIPE_FORMAT_R16G16B16A16_FLOAT;bpp=8;}
      else if(format=="rgba8unorm"){pf=PIPE_FORMAT_R8G8B8A8_UNORM;bpp=4;}
      else if(format=="bgra8unorm"){pf=PIPE_FORMAT_B8G8R8A8_UNORM;bpp=4;}
      else throw AirError("CPU listed storage image format");
      unsigned levels=inputs.size(),maxLevels=1;for(unsigned size=std::max(width,height);size>1;size>>=1)maxLevels++;
      std::vector<unsigned> slots{slot};for(unsigned level=1;level<levels;level++)slots.push_back(spareSlot++);
      if(slots.back()>=PIPE_MAX_SHADER_IMAGES || !width || !height || levels>maxLevels)throw AirError("CPU listed storage image slot/extent/levels");
      pipe_resource desc={};desc.target=PIPE_TEXTURE_2D;desc.format=pf;desc.width0=width;desc.height0=height;desc.depth0=desc.array_size=1;desc.last_level=levels-1;desc.bind=PIPE_BIND_SHADER_IMAGE;
      auto *resource=screen->resource_create(screen,&desc);if(!resource)throw AirError("CPU listed storage image allocation");
      for(unsigned level=0;level<levels;level++) {
        unsigned w=std::max(1u,width>>level),h=std::max(1u,height>>level);
        auto bytes=read(inputs[level]);if(bytes.size()!=size_t(w)*h*bpp)throw AirError("CPU listed storage image extent");
        pipe_box box={};box.width=w;box.height=h;box.depth=1;
        ctx->texture_subdata(ctx,resource,level,PIPE_MAP_WRITE,&box,bytes.data(),w*bpp,w*h*bpp);
        pipe_image_view view={};view.resource=resource;view.format=pf;view.access=view.shader_access=access;view.u.tex.level=level;
        ctx->set_shader_images(ctx,MESA_SHADER_COMPUTE,slots[level],1,0,&view);
      }
      listed.push_back({resource,slot,width,height,bpp,slots});return pf;
    };
    if(auto *list=test.getArray("storage_images")) {
      if(test.getObject("storage_image"))throw AirError("storage_image and storage_images are exclusive");
      for(auto &value:*list){auto &image=*value.getAsObject();unsigned slot=number(image,"slot");
        bool readWrite=image.getString("access").value_or("write")=="read_write";
        std::vector<std::string> inputs{text(image,"input")};
        if(auto *mips=image.getArray("mip_inputs"))for(auto &v:*mips){auto path=v.getAsString();if(!path)throw AirError("CPU listed storage mip input");inputs.push_back(path->str());}
        if(readWrite && inputs.size()>1)throw AirError("CPU listed read_write mip chain");
        auto pf=listImage(slot,text(image,"format"),number(image,"width"),number(image,"height"),inputs,
                          PIPE_IMAGE_ACCESS_WRITE|(readWrite?PIPE_IMAGE_ACCESS_READ:0));
        if(inputs.size()==1){lowerListedImageStores(shader,slot,pf,readWrite);continue;}
        auto &slots=listed.back().slots;
        lowerStorageImageMips(shader,slot,inputs.size(),[&](nir_builder &b,unsigned level,nir_def *coord,nir_def *value) {
          _nir_image_store_indices ix{};ix.image_dim=GLSL_SAMPLER_DIM_2D;ix.format=pf;ix.access=ACCESS_NON_READABLE;ix.src_type=nir_type_float32;
          _nir_build_image_store(&b,nir_imm_int(&b,slots[level]),coord,nir_imm_int(&b,0),value,nir_imm_int(&b,0),ix);
          BITSET_SET(shader.nir->info.images_used,slots[level]);
          shader.nir->info.num_images=std::max<unsigned>(shader.nir->info.num_images,slots[level]+1);
        },true);}
    }
    if(tile.attachment) {
      listImage(tile.slot,"rgba16float",tile.attachmentWidth,tile.attachmentHeight,{tile.input},PIPE_IMAGE_ACCESS_READ);
      BITSET_SET(shader.nir->info.images_used,tile.slot);
      shader.nir->info.num_images=std::max<unsigned>(shader.nir->info.num_images,tile.slot+1);
    }
    if(test.getObject("textures") || test.getArray("textures") || test.getArray("samplers"))bindSampling(screen,ctx,test,shader,MESA_SHADER_COMPUTE);
    else for(const auto &binding:shader.bindings)if(binding.used && binding.kind=="constexpr_sampler")bindSampling(screen,ctx,test,shader,MESA_SHADER_COMPUTE);
    pipe_resource *imageResource=nullptr;unsigned imageSlot=0,imageWidth=0,imageHeight=0,imageLevels=0,imageBpp=0;
    if(auto *image=test.getObject("storage_image")) {
      pipe_format imageFormat;
      if(image->getString("format")=="rgba16float"){imageFormat=PIPE_FORMAT_R16G16B16A16_FLOAT;imageBpp=8;}
      else if(image->getString("format")=="rgba32float"){imageFormat=PIPE_FORMAT_R32G32B32A32_FLOAT;imageBpp=16;}
      else if(image->getString("format")=="rgba8unorm"){imageFormat=PIPE_FORMAT_R8G8B8A8_UNORM;imageBpp=4;}
      else throw AirError("CPU storage image format");
      imageSlot=number(*image,"slot");imageWidth=number(*image,"width");imageHeight=number(*image,"height");
      std::vector<std::string> inputs={text(*image,"input")};
      if(auto *mips=image->getArray("mip_inputs"))for(auto &v:*mips){auto path=v.getAsString();if(!path)throw AirError("CPU storage mip input");inputs.push_back(path->str());}
      imageLevels=inputs.size();unsigned maxLevels=1;for(unsigned size=std::max(imageWidth,imageHeight);size>1;size>>=1)maxLevels++;
      if(!imageWidth || !imageHeight || imageLevels>maxLevels || imageSlot+imageLevels>PIPE_MAX_SHADER_IMAGES)throw AirError("CPU storage image extent/levels/slot");
      pipe_resource desc={};desc.target=PIPE_TEXTURE_2D;desc.format=imageFormat;
      desc.width0=imageWidth;desc.height0=imageHeight;desc.depth0=desc.array_size=1;desc.last_level=imageLevels-1;desc.bind=PIPE_BIND_SHADER_IMAGE;
      imageResource=screen->resource_create(screen,&desc);if(!imageResource)throw AirError("CPU storage image allocation");
      std::vector<pipe_image_view> views(imageLevels);
      for(unsigned level=0;level<imageLevels;level++) {
        unsigned w=std::max(1u,imageWidth>>level),h=std::max(1u,imageHeight>>level);
        auto bytes=read(inputs[level]);if(bytes.size()!=size_t(w)*h*imageBpp)throw AirError("CPU storage image extent");
        pipe_box box={};box.width=w;box.height=h;box.depth=1;
        ctx->texture_subdata(ctx,imageResource,level,PIPE_MAP_WRITE,&box,bytes.data(),w*imageBpp,w*h*imageBpp);
        auto &view=views[level];view.resource=imageResource;view.format=desc.format;view.access=PIPE_IMAGE_ACCESS_WRITE|(tile.enabled?PIPE_IMAGE_ACCESS_READ:0);view.shader_access=view.access;view.u.tex.level=level;
      }
      ctx->set_shader_images(ctx,MESA_SHADER_COMPUTE,imageSlot,imageLevels,0,views.data());
      lowerStorageImageMips(shader,imageSlot,imageLevels,[&](nir_builder &b,unsigned level,nir_def *coord,nir_def *value) {
        _nir_image_store_indices ix{};ix.image_dim=GLSL_SAMPLER_DIM_2D;ix.format=desc.format;ix.access=tile.enabled?ACCESS_COHERENT:ACCESS_NON_READABLE;ix.src_type=nir_type_float32;
        _nir_build_image_store(&b,nir_imm_int(&b,imageSlot+level),coord,nir_imm_int(&b,0),value,nir_imm_int(&b,0),ix);
        BITSET_SET(shader.nir->info.images_used,imageSlot+level);
      });
      shader.nir->info.num_images=imageSlot+imageLevels;
    }
    lowerSamplingProfile(shader,test);
    auto layout=test.getString("quad_layout").value_or("linear");
    if(layout!="linear" && layout!="2x2")throw AirError("quad_layout");
    prepare(screen, ctx, shader, buffers, layout=="2x2");
    if(test.getString("half_contraction").value_or("none")=="fma")contractHalfMultiplyAdd(shader.nir);
    if(std::getenv("BIGSURF_PRINT_NIR"))nir_print_shader(shader.nir,stderr);
    pipe_compute_state state = {}; state.ir_type = PIPE_SHADER_IR_NIR; state.prog = shader.nir;
    state.static_shared_mem = shader.shared_bytes;
    void *handle = ctx->create_compute_state(ctx, &state);
    if (!handle) throw AirError("create compute state failed");
    ctx->bind_compute_state(ctx, handle);
    pipe_grid_info grid = {}; grid.block[0]=group; grid.block[1]=grid.block[2]=1;
    grid.grid[0]=threads/group; grid.grid[1]=grid.grid[2]=1;
    if(tile.enabled){grid.block[0]=tile.threadsX;grid.block[1]=tile.threadsY;grid.grid[0]=tile.columns;grid.grid[1]=tile.rows;}
    if(auto *groups=test.getArray("grid")) {
      auto *size=test.getArray("group_size");
      if(!size || groups->size()!=3 || tile.enabled)throw AirError("grid requires group_size without implicit tiles");
      uint64_t total=1;
      for(unsigned i=0;i<3;i++){grid.block[i]=(*size)[i].getAsInteger().value_or(0);grid.grid[i]=(*groups)[i].getAsInteger().value_or(0);total*=uint64_t(grid.block[i])*grid.grid[i];}
      if(total!=threads)throw AirError("grid and group_size must cover threads");
    }
    for(unsigned pass=0;pass<tile.passes;pass++) {
      if(pass)ctx->memory_barrier(ctx,PIPE_BARRIER_IMAGE);
      ctx->launch_grid(ctx,&grid);
    }
    finish(screen,ctx);
    ctx->bind_compute_state(ctx, nullptr); ctx->delete_compute_state(ctx, handle);
    if(!listed.empty()) {
      // Listed images are returned in list order; the attachment copy is not an output.
      Bytes pixels;
      for(auto &image:listed) {
        // Levels follow each other, level 0 first.
        if(!(tile.attachment && image.slot==tile.slot))for(unsigned level=0;level<image.slots.size();level++) {
          unsigned w=std::max(1u,image.width>>level),h=std::max(1u,image.height>>level);
          size_t offset=pixels.size();pixels.resize(offset+size_t(w)*h*image.bpp);
          pipe_box box={};box.width=w;box.height=h;box.depth=1;pipe_transfer *transfer=nullptr;
          auto *mapped=(uint8_t *)ctx->texture_map(ctx,image.resource,level,PIPE_MAP_READ,&box,&transfer);
          if(!mapped)throw AirError("CPU listed storage image readback");
          for(unsigned y=0;y<h;y++)memcpy(pixels.data()+offset+y*w*image.bpp,mapped+y*transfer->stride,w*image.bpp);
          ctx->texture_unmap(ctx,transfer);
        }
        for(unsigned s:image.slots)ctx->set_shader_images(ctx,MESA_SHADER_COMPUTE,s,0,1,nullptr);
        pipe_resource_reference(&image.resource,nullptr);
      }
      return pixels;
    }
    if(imageResource) {
      Bytes pixels;
      for(unsigned level=0;level<imageLevels;level++) {
        unsigned w=std::max(1u,imageWidth>>level),h=std::max(1u,imageHeight>>level);size_t offset=pixels.size();pixels.resize(offset+size_t(w)*h*imageBpp);
        pipe_box box={};box.width=w;box.height=h;box.depth=1;pipe_transfer *transfer=nullptr;
        auto *mapped=(uint8_t *)ctx->texture_map(ctx,imageResource,level,PIPE_MAP_READ,&box,&transfer);
        if(!mapped)throw AirError("CPU storage image readback");
        for(unsigned y=0;y<h;y++)memcpy(pixels.data()+offset+y*w*imageBpp,mapped+y*transfer->stride,w*imageBpp);
        ctx->texture_unmap(ctx,transfer);
      }
      ctx->set_shader_images(ctx,MESA_SHADER_COMPUTE,imageSlot,0,imageLevels,nullptr);
      pipe_resource_reference(&imageResource,nullptr);return pixels;
    }
    return buffers.at(number(test,"output_slot"));
  }
  unsigned w=number(test,"width"),h=number(test,"height");auto region=rasterState(test,w,h);
  auto vs = compile(screen, test, "vertex", MESA_SHADER_VERTEX, 1);
  auto fs = compile(screen, test, "fragment", MESA_SHADER_FRAGMENT, 1);
  std::vector<nir_variable *> attributes;
  nir_foreach_shader_in_variable(v, vs.nir) attributes.push_back(v);
  std::sort(attributes.begin(), attributes.end(), [](auto *a,auto *b){return a->data.location<b->data.location;});
  for (unsigned i=0;i<attributes.size();i++) attributes[i]->data.driver_location=i;
  vs.nir->num_inputs=attributes.size();
  std::map<std::string,int> varyings;
  for (const auto &v : vs.varyings) varyings[v.name]=v.slot;
  nir_foreach_shader_in_variable(v, fs.nir) if (v->data.location >= VARYING_SLOT_VAR0) {
    if (!varyings.count(v->name)) throw AirError("unmatched varying");
    v->data.location=VARYING_SLOT_VAR0+varyings.at(v->name);
  }
  nir_assign_io_var_locations(vs.nir,nir_var_shader_out);
  nir_assign_io_var_locations(fs.nir,nir_var_shader_in);
  nir_assign_io_var_locations(fs.nir,nir_var_shader_out);
  auto vertexBuffers=buffers,fragmentBuffers=buffers;
  for(auto entry: {std::make_pair("vertex_buffers",&vertexBuffers),std::make_pair("fragment_buffers",&fragmentBuffers)})
    if(auto *list=test.getArray(entry.first)){entry.second->clear();for(auto &value:*list){auto &binding=*value.getAsObject();(*entry.second)[number(binding,"slot")]=read(text(binding,"input"));}}
  lowerInterpolationProfile(vs,fs,test,region,true);
  bool sourceFramebufferFetch=fs.uses_fb_fetch;
  bool shaderBlend=lowerBlendProfile(fs,test);
  lowerSamplingProfile(fs,test);
  Bytes quadBytes;nir_shader *quadVertex=nullptr;AirFrontendResult quadShader;void *quadState=nullptr;std::unique_ptr<QuadProfile> quad;
  if(auto profile=test.getString("quad_profile")) {
    if(*profile!="apple-g13-experimental")throw AirError("unknown quad profile");
    quad=std::make_unique<QuadProfile>(fs.nir,w,h,sourceFramebufferFetch);quadBytes.resize(quad->bytes());
    quadShader.stage=MESA_SHADER_FRAGMENT;quadShader.nir=quad->lower(fs.nir,uintptr_t(quadBytes.data()));
    prepare(screen,ctx,quadShader,fragmentBuffers);
    pipe_shader_state capture={};capture.type=PIPE_SHADER_IR_NIR;capture.ir.nir=quadShader.nir;
    quadState=ctx->create_fs_state(ctx,&capture);if(!quadState)throw AirError("quad capture state");
  }
  prepare(screen,ctx,vs,vertexBuffers); prepare(screen,ctx,fs,fragmentBuffers);
  if(quad)quadVertex=nir_shader_clone(nullptr,vs.nir);
  pipe_shader_state state={}; state.type=PIPE_SHADER_IR_NIR; state.ir.nir=vs.nir;
  void *vso=ctx->create_vs_state(ctx,&state); state.ir.nir=fs.nir;
  void *fso=ctx->create_fs_state(ctx,&state);
  if (!vso || !fso) throw AirError("create graphics state failed");
  ctx->bind_vs_state(ctx,vso); ctx->bind_fs_state(ctx,fso);
  std::vector<pipe_vertex_element> elements;
  for(auto *attribute:attributes) {
    unsigned loc=attribute->data.location-VERT_ATTRIB_GENERIC0;
    pipe_vertex_element e={};
    if(auto *layout=test.getArray("vertex_attributes")){
      const json::Object *match=nullptr;for(auto &item:*layout)if(number(*item.getAsObject(),"index")==loc)match=item.getAsObject();
      if(!match)throw AirError("missing vertex attribute descriptor");
      static const std::map<std::string,pipe_format> formats={{"float2",PIPE_FORMAT_R32G32_FLOAT},{"float4",PIPE_FORMAT_R32G32B32A32_FLOAT},{"half4",PIPE_FORMAT_R16G16B16A16_FLOAT},{"uchar4normalized",PIPE_FORMAT_R8G8B8A8_UNORM}};
      auto it=formats.find(text(*match,"format"));if(it==formats.end())throw AirError("unsupported vertex format");
      e.src_format=it->second;e.src_offset=number(*match,"offset");e.src_stride=number(*match,"stride");e.vertex_buffer_index=number(*match,"buffer");
      if(!vertexBuffers.count(e.vertex_buffer_index))throw AirError("missing vertex buffer");
    } else {
      if(test.getString("vertex_layout")!="skylight_color" || loc>1)throw AirError("unknown vertex layout");
      e.src_format=loc==0?PIPE_FORMAT_R32G32B32A32_FLOAT:PIPE_FORMAT_R32G32_FLOAT;e.src_offset=loc==0?0:16;e.src_stride=24;
    }
    elements.push_back(e);
  }
  void *ve=ctx->create_vertex_elements_state(ctx,elements.size(),elements.data()); ctx->bind_vertex_elements_state(ctx,ve);
  if(!elements.empty()){
    unsigned count=1;for(auto &e:elements)count=std::max(count,unsigned(e.vertex_buffer_index)+1);
    std::vector<pipe_vertex_buffer> bindings(count);
    for(auto &e:elements){auto &binding=bindings[e.vertex_buffer_index];binding.is_user_buffer=true;binding.buffer.user=vertexBuffers.at(e.vertex_buffer_index).data();}
    ctx->set_vertex_buffers(ctx,count,bindings.data());
  }
  bindSampling(screen,ctx,test,fs,MESA_SHADER_FRAGMENT);
  auto *aux=test.getObject("auxiliary_target");
  if(aux && (number(*aux,"index")!=1 || text(*aux,"format")!="rgba16float"))throw AirError("CPU auxiliary target requires RGBA16Float attachment one");
  auto *scalar=test.getObject("scalar_target");
  if(scalar && (!aux || number(*scalar,"index")!=2 || text(*scalar,"format")!="r32float"))throw AirError("scalar target requires attachment two R32Float and attachment one");
  unsigned scalarMask=scalar?unsigned(scalar->getInteger("write_mask").value_or(1)):0;
  if(scalarMask>1)throw AirError("scalar target write mask");
  unsigned auxMask=aux?unsigned(aux->getInteger("write_mask").value_or(15)):15;
  if(auxMask>15)throw AirError("auxiliary write mask range");
  auto config=blendState(test);if(shaderBlend)config.enabled=false;
  static const unsigned factors[]={PIPE_BLENDFACTOR_ZERO,PIPE_BLENDFACTOR_ONE,PIPE_BLENDFACTOR_SRC_COLOR,PIPE_BLENDFACTOR_INV_SRC_COLOR,
    PIPE_BLENDFACTOR_DST_COLOR,PIPE_BLENDFACTOR_INV_DST_COLOR,PIPE_BLENDFACTOR_SRC_ALPHA,PIPE_BLENDFACTOR_INV_SRC_ALPHA,PIPE_BLENDFACTOR_DST_ALPHA,PIPE_BLENDFACTOR_INV_DST_ALPHA};
  static const unsigned ops[]={PIPE_BLEND_ADD,PIPE_BLEND_SUBTRACT,PIPE_BLEND_REVERSE_SUBTRACT,PIPE_BLEND_MIN,PIPE_BLEND_MAX};
  pipe_blend_state blend={};if(aux){blend.independent_blend_enable=true;blend.rt[1].colormask=auxMask;if(scalar)blend.rt[2].colormask=scalarMask;}blend.rt[0].colormask=PIPE_MASK_RGBA;blend.rt[0].blend_enable=config.enabled;
  blend.rt[0].rgb_src_factor=factors[config.srcRGB];blend.rt[0].rgb_dst_factor=factors[config.dstRGB];blend.rt[0].rgb_func=ops[config.rgbOp];
  blend.rt[0].alpha_src_factor=factors[config.srcAlpha];blend.rt[0].alpha_dst_factor=factors[config.dstAlpha];blend.rt[0].alpha_func=ops[config.alphaOp]; void *bo=ctx->create_blend_state(ctx,&blend);ctx->bind_blend_state(ctx,bo);
  pipe_depth_stencil_alpha_state depth={};void *dso=ctx->create_depth_stencil_alpha_state(ctx,&depth);ctx->bind_depth_stencil_alpha_state(ctx,dso);

  pipe_rasterizer_state raster={};raster.scissor=true;raster.depth_clip_near=raster.depth_clip_far=true;raster.half_pixel_center=true;
  raster.clip_halfz=true;raster.flatshade_first=true;
  void *ro=ctx->create_rasterizer_state(ctx,&raster);ctx->bind_rasterizer_state(ctx,ro);
  pipe_scissor_state scissor={};scissor.minx=region.sx;scissor.miny=region.sy;scissor.maxx=region.sx+region.sw;scissor.maxy=region.sy+region.sh;
  ctx->set_scissor_states(ctx,0,1,&scissor);
  pipe_viewport_state viewport={};viewport.scale[0]=region.width/2;viewport.scale[1]=-region.height/2;viewport.scale[2]=region.far-region.near;
  viewport.translate[0]=region.x+region.width/2;viewport.translate[1]=region.y+region.height/2;viewport.translate[2]=region.near;
  viewport.swizzle_x=PIPE_VIEWPORT_SWIZZLE_POSITIVE_X;viewport.swizzle_y=PIPE_VIEWPORT_SWIZZLE_POSITIVE_Y;
  viewport.swizzle_z=PIPE_VIEWPORT_SWIZZLE_POSITIVE_Z;viewport.swizzle_w=PIPE_VIEWPORT_SWIZZLE_POSITIVE_W;
  ctx->set_viewport_states(ctx,0,1,&viewport);
  auto primaryFormat=text(test,"format");unsigned primaryBpp=primaryFormat=="rgba16float"?8:4;
  if(primaryFormat!="rgba8unorm" && primaryFormat!="bgra8unorm" && primaryFormat!="rgba16float")throw AirError("primary target format");
  pipe_resource rt={};rt.target=PIPE_TEXTURE_2D;rt.format=primaryFormat=="rgba16float"?PIPE_FORMAT_R16G16B16A16_FLOAT:primaryFormat=="bgra8unorm"?PIPE_FORMAT_B8G8R8A8_UNORM:PIPE_FORMAT_R8G8B8A8_UNORM;rt.width0=w;rt.height0=h;rt.depth0=rt.array_size=1;rt.bind=PIPE_BIND_RENDER_TARGET;
  auto *target=screen->resource_create(screen,&rt); if(!target) throw AirError("target allocation");
  pipe_framebuffer_state fb={};fb.width=w;fb.height=h;fb.layers=fb.samples=fb.nr_cbufs=1;fb.cbufs[0].format=rt.format;fb.cbufs[0].texture=target;
  pipe_resource *scalarTarget=nullptr;
  pipe_resource *auxTarget=nullptr;
  if(aux){auto descriptor=rt;descriptor.format=PIPE_FORMAT_R16G16B16A16_FLOAT;
    auxTarget=screen->resource_create(screen,&descriptor);if(!auxTarget)throw AirError("auxiliary allocation");
    fb.nr_cbufs=2;fb.cbufs[1].format=descriptor.format;fb.cbufs[1].texture=auxTarget;
  }
  ctx->set_framebuffer_state(ctx,&fb);
  pipe_color_union clear={};
  if (auto *color=test.getArray("clear_color")) {
    if(color->size()!=4)throw AirError("clear_color requires four components");
    for(unsigned i=0;i<4;i++){auto value=(*color)[i].getAsNumber();if(!value)throw AirError("clear_color component");clear.f[i]=*value;}
  }
  if(auto initial=test.getString("initial_target")){
    auto data=read(initial->str());if(data.size()!=size_t(w)*h*primaryBpp)throw AirError("initial target extent");
    pipe_box region={};region.width=w;region.height=h;region.depth=1;
    ctx->texture_subdata(ctx,target,0,0,&region,data.data(),w*primaryBpp,w*h*primaryBpp);
  }else ctx->clear(ctx,PIPE_CLEAR_COLOR0,0xf,0,nullptr,&clear,0,0);
  if(scalar){auto descriptor=rt;descriptor.format=PIPE_FORMAT_R32_FLOAT;
    scalarTarget=screen->resource_create(screen,&descriptor);if(!scalarTarget)throw AirError("scalar allocation");
    fb.nr_cbufs=3;fb.cbufs[2].format=descriptor.format;fb.cbufs[2].texture=scalarTarget;
    ctx->set_framebuffer_state(ctx,&fb);
    if(auto path=scalar->getString("input")){auto data=read(path->str());if(data.size()!=size_t(w)*h*4)throw AirError("scalar input extent");
      pipe_box region={};region.width=w;region.height=h;region.depth=1;ctx->texture_subdata(ctx,scalarTarget,0,0,&region,data.data(),w*4,w*h*4);
    }else{pipe_color_union scalarClear={};ctx->clear(ctx,PIPE_CLEAR_COLOR2,0xf,0,nullptr,&scalarClear,0,0);}
  }
  if(auxTarget){
    if(auto path=aux->getString("input")){auto data=read(path->str());if(data.size()!=size_t(w)*h*8)throw AirError("auxiliary input extent");
      pipe_box region={};region.width=w;region.height=h;region.depth=1;ctx->texture_subdata(ctx,auxTarget,0,0,&region,data.data(),w*8,w*h*8);
    }else{pipe_color_union auxClear={};ctx->clear(ctx,PIPE_CLEAR_COLOR1,0xf,0,nullptr,&auxClear,0,0);}
  }
  pipe_draw_info draw={};draw.mode=MESA_PRIM_TRIANGLES;draw.instance_count=1;
  pipe_draw_start_count_bias range={};range.count=number(test,"vertex_count");
  Bytes indexBytes;
  if(auto *indices=test.getObject("index_buffer")){
    draw.index_size=number(*indices,"size");if(draw.index_size!=2 && draw.index_size!=4)throw AirError("index size");
    indexBytes=read(text(*indices,"input"));if(indexBytes.size()<size_t(range.count)*draw.index_size)throw AirError("index extent");
    draw.has_user_indices=true;draw.index.user=indexBytes.data();
  }
  unsigned draws=test.getInteger("draw_count").value_or(1);
  if(!draws || draws>16)throw AirError("draw_count must be 1..16");
  if(quadState) {
    pipe_blend_state captureBlend={};void *captureBO=ctx->create_blend_state(ctx,&captureBlend);
    ctx->bind_blend_state(ctx,captureBO);ctx->bind_fs_state(ctx,quadState);
    if(draw.mode!=MESA_PRIM_TRIANGLES || range.count%3)throw AirError("experimental quad profile requires triangle lists");
    std::vector<std::array<uint32_t,3>> triangles(range.count/3);
    for(unsigned i=0;i<range.count;i++) {
      uint32_t value=i;if(draw.index_size) {value=0;memcpy(&value,indexBytes.data()+size_t(i)*draw.index_size,draw.index_size);}
      triangles[i/3][i%3]=value;
    }
    uint32_t maxVertex=0;for(auto &t:triangles)for(auto v:t)maxVertex=std::max(maxVertex,v);
    std::vector<uint32_t> clip(size_t(maxVertex)+1);
    pipe_shader_state captureVS={};captureVS.type=PIPE_SHADER_IR_NIR;
    captureVS.ir.nir=QuadProfile::captureVertices(quadVertex,uintptr_t(clip.data()));ralloc_free(quadVertex);
    void *captureVSO=ctx->create_vs_state(ctx,&captureVS);if(!captureVSO)throw AirError("quad vertex capture state");
    ctx->bind_vs_state(ctx,captureVSO);
    ctx->draw_vbo(ctx,&draw,0,nullptr,&range,1);finish(screen,ctx);
    quad->resolve(quadBytes.data(),triangles,clip.data());
    ctx->bind_vs_state(ctx,vso);ctx->delete_vs_state(ctx,captureVSO);
    ctx->bind_fs_state(ctx,fso);ctx->bind_blend_state(ctx,bo);
    ctx->delete_blend_state(ctx,captureBO);ctx->delete_fs_state(ctx,quadState);
  }
  for(unsigned i=0;i<draws;i++)ctx->draw_vbo(ctx,&draw,0,nullptr,&range,1);
  finish(screen,ctx);
  pipe_box box={};box.width=w;box.height=h;box.depth=1;pipe_transfer *transfer=nullptr;
  auto *mapped=(uint8_t *)ctx->texture_map(ctx,target,0,PIPE_MAP_READ,&box,&transfer);
  if(!mapped) throw AirError("readback map failed");
  Bytes output(size_t(w)*h*primaryBpp);for(unsigned y=0;y<h;y++)memcpy(output.data()+y*w*primaryBpp,mapped+y*transfer->stride,w*primaryBpp);
  ctx->texture_unmap(ctx,transfer);
  if(auxTarget){auto *mapped=(uint8_t *)ctx->texture_map(ctx,auxTarget,0,PIPE_MAP_READ,&box,&transfer);if(!mapped)throw AirError("auxiliary readback map");
    size_t base=output.size();output.resize(base+size_t(w)*h*8);
    for(unsigned y=0;y<h;y++)memcpy(output.data()+base+y*w*8,mapped+y*transfer->stride,w*8);
    ctx->texture_unmap(ctx,transfer);
  }
  if(scalarTarget){auto *mapped=(uint8_t *)ctx->texture_map(ctx,scalarTarget,0,PIPE_MAP_READ,&box,&transfer);if(!mapped)throw AirError("scalar readback map");
    size_t base=output.size();output.resize(base+size_t(w)*h*4);
    for(unsigned y=0;y<h;y++)memcpy(output.data()+base+y*w*4,mapped+y*transfer->stride,w*4);
    ctx->texture_unmap(ctx,transfer);
  }
  // One process per case; context/screen teardown owns all remaining test state.
  return output;
}
int main(int argc,char **argv) {
  try {
    if(argc!=4)throw AirError("usage: cpu CORPUS CASE_JSON OUTPUT");root=argv[1];
    auto data=MemoryBuffer::getFile(argv[2]);if(!data)throw AirError("case file");
    auto parsed=json::parse((*data)->getBuffer());if(!parsed)throw AirError(toString(parsed.takeError()));
    auto *test=parsed->getAsObject();if(!test)throw AirError("case object");
    // Keep filtered texels at float precision until AIR half conversion.
    // Mesa's ORC JIT reads this lazily, after screen/context creation.
    const char *configuredPerf=std::getenv("GALLIVM_PERF");
    std::string perf=configuredPerf?configuredPerf:"";
    if(!perf.empty())perf+=",";
    perf+="no_aos_sampling";
    if(setenv("GALLIVM_PERF",perf.c_str(),1))throw AirError("CPU sampler configuration");
    glsl_type_singleton_init_or_ref();
    pipe_screen *screen=llvmpipe_create_screen(null_sw_create());if(!screen)throw AirError("llvmpipe screen");
    pipe_context *ctx=screen->context_create(screen,nullptr,0);if(!ctx)throw AirError("llvmpipe context");
    Bytes output=execute(screen,ctx,*test);
    std::ofstream file(argv[3],std::ios::binary);file.write((const char *)output.data(),output.size());
    if(!file)throw AirError("output write");
    ctx->destroy(ctx);screen->destroy(screen);glsl_type_singleton_decref();
    printf("completed %s: %zu bytes\n",text(*test,"id").c_str(),output.size());return 0;
  }catch(const std::exception &error){fprintf(stderr,"AIR→NIR: %s\n",error.what());return 2;}
}
