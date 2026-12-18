// Measured Apple G13 base-level 2D UNORM filtering for differential evaluation.
// Shared by llvmpipe and ANV; the default remains the backend hardware sampler.
#pragma once
#include "frontend/air2nir.h"
#include "llvm/Support/JSON.h"
#include "nir_builder.h"
#include <map>

static void lowerSamplingProfile(AirFrontendResult &shader, const llvm::json::Object &test) {
  auto profile=test.getString("sampling_profile").value_or("hardware");
  if(profile=="hardware")return;
  if(profile!="apple-g13-2d-unorm4" && profile!="apple-g13-linear" && profile!="intel-gen-linear")throw AirError("unknown sampling profile");
  // intel-gen-linear: the Intel sampler rounds each bilinear fraction to
  // 1/256 and blends the UNORM texels in floating point.
  const bool intelFloat=profile=="intel-gen-linear";
  std::map<unsigned,const llvm::json::Object *> textures;
  if(auto *list=test.getArray("textures"))for(auto &v:*list){auto *t=v.getAsObject();textures[t->getInteger("slot").value_or(0)]=t;}
  else if(auto *t=test.getObject("texture"))textures[t->getInteger("slot").value_or(0)]=t;
  std::map<unsigned,AirSampler> samplers;
  for(const auto &binding:shader.bindings)if(binding.used && (binding.kind=="sampler" || binding.kind=="constexpr_sampler")) {
    AirSampler state=binding.sampler;
    if(binding.kind=="sampler") {
      const llvm::json::Object *spec=nullptr;
      if(auto *list=test.getArray("samplers"))for(auto &v:*list){auto *s=v.getAsObject();if(s->getInteger("slot")==binding.slot)spec=s;}
      if(!spec)if(auto *s=test.getObject("texture"))if(s->getInteger("sampler_slot")==binding.slot)spec=s;
      if(!spec)throw AirError("sampling profile missing sampler");
      auto filter=spec->getString("filter");
      if(filter!="nearest" && filter!="linear")throw AirError("sampling profile filter");
      state.min_linear=state.mag_linear=filter=="linear";
      state.pixel_coords=!spec->getBoolean("normalized_coordinates").value_or(false);
      state.address[0]=state.address[1]=spec->getString("address")=="clamp-to-edge"?1:0;
      state.mip_filter=spec->getString("mip_filter").value_or("none")=="none"?0:1;
    }
    samplers[binding.slot]=state;
  }
  auto *n=shader.nir;
  nir_foreach_function_impl(impl,n) {
    nir_builder b=nir_builder_create(impl);b.fp_math_ctrl=nir_fp_exact;
    nir_foreach_block(block,impl)nir_foreach_instr_safe(instr,block) {
      if(instr->type!=nir_instr_type_tex)continue;
      auto *t=nir_instr_as_tex(instr);
      if(!nir_tex_instr_need_sampler(t))continue; // Reads and dimension queries retain their contracts.
      auto it=textures.find(t->texture_index);
      if(it==textures.end())throw AirError("sampling profile missing texture");
      auto &spec=*it->second;auto format=spec.getString("format");
      bool halfRow=profile=="apple-g13-linear" && format=="rgba16float" &&
        (spec.getInteger("width")==1 || spec.getInteger("height")==1);
      if(format!="rgba8unorm" && format!="bgra8unorm" && !halfRow)continue;
      if(!samplers.count(t->sampler_index))throw AirError("sampling profile missing sampler binding");
      auto &s=samplers.at(t->sampler_index);
      if(!s.min_linear && !s.mag_linear)continue;
      unsigned w=spec.getInteger("width").value_or(0),h=spec.getInteger("height").value_or(0);
      // A one-texel volume is constant under interpolation; no rounding change.
      if(t->sampler_dim==GLSL_SAMPLER_DIM_3D && w==1 && h==1 && spec.getInteger("depth").value_or(1)==1)continue;
      // A mip chain is filtered at explicit-LOD levels (Core Animation variable blur):
      // nearest mip filtering selects one level, linear mip filtering blends two.
      unsigned levels=1+(spec.getArray("mip_inputs")?spec.getArray("mip_inputs")->size():0);
      int lodSource=nir_tex_instr_src_index(t,nir_tex_src_lod);
      bool explicitLevel=levels>1 && t->op==nir_texop_txl && lodSource>=0 && s.mip_filter && !halfRow && !intelFloat;
      if(t->sampler_dim!=GLSL_SAMPLER_DIM_2D || t->is_array || t->is_shadow || !w || !h ||
         !s.min_linear || !s.mag_linear || s.address[0]!=1 || s.address[1]!=1 ||
         s.anisotropy>1 || (levels>1 && !explicitLevel))
        throw AirError("Apple UNORM profile requires base-level 2D linear clamp sampling");
      if(t->op!=nir_texop_tex && t->op!=nir_texop_txl && t->op!=nir_texop_txb && t->op!=nir_texop_txd)
        throw AirError("Apple UNORM profile sample operation");
      b.cursor=nir_before_instr(instr);
      int coord=nir_tex_instr_src_index(t,nir_tex_src_coord),offset=nir_tex_instr_src_index(t,nir_tex_src_offset);
      // Four-tap fixed-weight filter of one level: bytes times 8-bit weights per axis.
      auto filter=[&](nir_def *level) {
        auto *extent=nir_imm_ivec2(&b,w,h);
        if(explicitLevel)extent=nir_imax(&b,nir_ishr(&b,extent,level),nir_imm_ivec2(&b,1,1));
        auto *size=nir_i2f32(&b,extent);
        // Pixel-coordinate samplers address texels directly (Core Animation blur kernels).
        auto *pixel=nir_fadd_imm(&b,s.pixel_coords?t->src[coord].src.ssa:nir_fmul(&b,t->src[coord].src.ssa,size),-.5);
        if(offset>=0)pixel=nir_fadd(&b,pixel,nir_i2f32(&b,t->src[offset].src.ssa));
        pixel=nir_fmin(&b,nir_fmax(&b,pixel,nir_imm_float(&b,-1)),size);
        auto *base=nir_f2i32(&b,nir_ffloor(&b,pixel));
        auto *weights=nir_f2i32(&b,nir_ffloor(&b,nir_fadd_imm(&b,nir_fmul_imm(&b,nir_ffract(&b,pixel),256),.5)));
        nir_def *sum=halfRow||intelFloat?nir_imm_vec4(&b,0,0,0,0):nir_imm_ivec4(&b,0,0,0,0);
        for(unsigned y=0;y<2;++y)for(unsigned x=0;x<2;++x) {
          auto *xy=nir_iadd(&b,base,nir_imm_ivec2(&b,x,y));
          xy=nir_imin(&b,nir_imax(&b,xy,nir_imm_int(&b,0)),nir_iadd_imm(&b,extent,-1));
          auto *fetch=nir_tex_instr_create(n,2);fetch->op=nir_texop_txf;fetch->sampler_dim=GLSL_SAMPLER_DIM_2D;
          fetch->texture_index=t->texture_index;fetch->dest_type=nir_type_float32;fetch->coord_components=2;
          fetch->src[0]=nir_tex_src_for_ssa(nir_tex_src_coord,xy);fetch->src[1]=nir_tex_src_for_ssa(nir_tex_src_lod,level);
          nir_def_init(&fetch->instr,&fetch->def,4,32);nir_builder_instr_insert(&b,&fetch->instr);
          auto *bytes=nir_f2i32(&b,nir_fround_even(&b,nir_fmul_imm(&b,&fetch->def,255)));
          auto *wx=nir_channel(&b,weights,0),*wy=nir_channel(&b,weights,1);
          if(!x)wx=nir_isub(&b,nir_imm_int(&b,256),wx);
          if(!y)wy=nir_isub(&b,nir_imm_int(&b,256),wy);
          auto *weight=nir_imul(&b,wx,wy);
          sum=halfRow||intelFloat?nir_fadd(&b,sum,nir_fmul(&b,&fetch->def,nir_fmul_imm(&b,nir_i2f32(&b,weight),1.0f/65536))):
            nir_iadd(&b,sum,nir_imul(&b,bytes,weight));
        }
        return sum;
      };
      nir_def *sum,*fixed=nullptr;
      if(explicitLevel) {
        auto *lod=nir_fmin(&b,nir_fmax(&b,t->src[lodSource].src.ssa,nir_imm_float(&b,std::max(0.f,float(s.min_lod)))),
                           nir_imm_float(&b,std::min(float(levels-1),float(s.max_lod))));
        if(s.mip_filter==1) {
          // Vulkan/GL nearest mip selection: level ceil(lod+0.5)-1 above 0.5.
          auto *selected=nir_f2i32(&b,nir_fadd_imm(&b,nir_fceil(&b,nir_fadd_imm(&b,lod,.5)),-1));
          sum=filter(nir_bcsel(&b,nir_fle_imm(&b,lod,.5),nir_imm_int(&b,0),selected));
        } else {
          // Linear mip filtering blends the two level sums with the level weight before the
          // shared rounding.
          auto *lower=nir_f2i32(&b,nir_ffloor(&b,lod));
          auto *upper=nir_imin(&b,nir_iadd_imm(&b,lower,1),nir_imm_int(&b,levels-1));
          // M1 Max truncates the level fraction to 6 bits (native probe: 65 steps of 1/64).
          auto *blend=nir_ishl_imm(&b,nir_f2i32(&b,nir_ffloor(&b,nir_fmul_imm(&b,nir_ffract(&b,lod),64))),2);
          auto *mixed=nir_iadd(&b,nir_imul(&b,filter(lower),nir_isub(&b,nir_imm_int(&b,256),blend)),nir_imul(&b,filter(upper),blend));
          fixed=nir_ushr_imm(&b,nir_iadd_imm(&b,mixed,1<<19),20);sum=mixed;
        }
      } else sum=filter(nir_imm_int(&b,0));
      if(intelFloat) {
        nir_def_replace(&t->def,t->def.bit_size==16?nir_f2f16_rtne(&b,sum):sum);
        continue;
      }
      if(halfRow) {
        // Native half texture filtering uses nearest, ties away from zero.
        // Keep this measured extension to a single row/column; general 2D
        // half filtering has additional unresolved intermediate precision.
        auto *magnitude=nir_fabs(&b,sum);
        auto *nearest=nir_f2f16_rtne(&b,magnitude);
        auto *upper=nir_iadd_imm(&b,nearest,1);
        auto *midpoint=nir_fmul_imm(&b,nir_fadd(&b,nir_f2f32(&b,nearest),nir_f2f32(&b,upper)),.5);
        auto *rounded=nir_bcsel(&b,nir_feq(&b,magnitude,midpoint),upper,nearest);
        auto *value=nir_ior(&b,nir_f2f32(&b,rounded),nir_iand_imm(&b,sum,0x80000000u));
        if(t->def.bit_size==16)value=nir_f2f16_rtne(&b,value);
        nir_def_replace(&t->def,value);
        continue;
      }
      // Integer ties round upward, as measured. The numerator fits in 24 bits.
      if(!fixed)fixed=nir_ushr_imm(&b,nir_iadd_imm(&b,sum,2048),12);
      auto *numerator=nir_i2f32(&b,fixed),*inverse=nir_imm_float(&b,1.0f/4080.0f);
      auto *q=nir_fmul(&b,numerator,inverse);
      auto *residual=nir_ffma(&b,nir_fneg(&b,q),nir_imm_float(&b,4080),numerator);
      auto *value=nir_ffma(&b,residual,inverse,q);
      if(t->def.bit_size==16)value=nir_f2f16_rtne(&b,value);
      nir_def_replace(&t->def,value);
    }
    nir_progress(true,impl,nir_metadata_none);
  }
}
