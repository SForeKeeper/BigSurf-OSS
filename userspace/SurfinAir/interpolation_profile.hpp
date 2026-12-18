// Measured Apple G13 interpolation behavior for explicit differential evaluation.
#pragma once
#include <functional>
#include <map>
#include <vector>
static nir_def *centerSwizzle(nir_builder *b,nir_def *value,const uint8_t *swizzle,unsigned count) {
  unsigned indices[NIR_MAX_VEC_COMPONENTS];for(unsigned i=0;i<count;i++)indices[i]=swizzle[i];
  return nir_swizzle(b,value,indices,count);
}
// Follow value-preserving SSA edges. Arithmetic/uniform/flat sources retain RNE;
// selected center-interpolated sources use the measured native half rounding.
static void lowerCenterHalfRounding(nir_shader *shader) {
  nir_foreach_function_impl(impl,shader) {
    // A float consumer prevents fusing interpolation into a half result. Track
    // demanded components backwards through value-preserving SSA edges.
    std::map<nir_def *,unsigned> demand;
    std::map<nir_def *,unsigned> arithmeticDemand;
    std::vector<std::pair<nir_def *,bool>> pending;
    std::function<void(nir_def *,unsigned,bool)> mark = [&](nir_def *value,unsigned mask,bool arithmetic) {
      auto &seen=arithmetic?arithmeticDemand:demand;
      if((seen[value]&mask)==mask)return;
      seen[value]|=mask;pending.emplace_back(value,arithmetic);
    };
    auto preserving=[](nir_instr *instr) {
      if(instr->type==nir_instr_type_phi)return true;
      if(instr->type!=nir_instr_type_alu)return false;
      auto op=nir_instr_as_alu(instr)->op;
      return op==nir_op_mov || op==nir_op_bcsel || nir_op_is_vec(op) ||
             op==nir_op_f2f32 || op==nir_op_f2f16_rtne;
    };
    nir_foreach_block(block,impl)nir_foreach_instr(instr,block) {
      if(preserving(instr))continue;
      if(instr->type==nir_instr_type_alu) {
        auto *a=nir_instr_as_alu(instr);
        if(a->op==nir_op_f2f16_rtne)continue;
        for(unsigned i=0;i<nir_op_infos[a->op].num_inputs;i++) {
          if(a->src[i].src.ssa->bit_size!=32)continue;
          unsigned count=nir_op_infos[a->op].input_sizes[i];
          if(!count)count=a->def.num_components;
          unsigned mask=0;
          for(unsigned c=0;c<count;c++)mask|=1u<<a->src[i].swizzle[c];
          mark(a->src[i].src.ssa,mask,true);
        }
        continue;
      }
      nir_foreach_src(instr,[](nir_src *src,void *data) {
        if(src->ssa->bit_size==32)
          (*static_cast<std::function<void(nir_def *,unsigned,bool)> *>(data))(src->ssa,(1u<<src->ssa->num_components)-1,false);
        return true;
      },&mark);
    }
    for(size_t next=0;next<pending.size();next++) {
      auto [value,arithmetic]=pending[next];auto *instr=nir_def_instr(value);
      unsigned mask=arithmetic?arithmeticDemand[value]:demand[value];
      if(instr->type==nir_instr_type_phi) {
        nir_foreach_phi_src(src,nir_instr_as_phi(instr))mark(src->src.ssa,mask,arithmetic);
      } else if(instr->type==nir_instr_type_alu && preserving(instr)) {
        auto *a=nir_instr_as_alu(instr);
        // Backend output and derivative interfaces widen half values. Only
        // arithmetic demand crosses that boundary back into half inputs.
        if(!arithmetic && (a->op==nir_op_f2f32 || a->op==nir_op_f2f16_rtne))continue;
        if(nir_op_is_vec(a->op)) {
          for(unsigned c=0;c<value->num_components;c++)if(mask&(1u<<c))mark(a->src[c].src.ssa,1u<<a->src[c].swizzle[0],arithmetic);
        } else {
          for(unsigned i=a->op==nir_op_bcsel?1:0;i<(a->op==nir_op_bcsel?3u:1u);i++) {
            unsigned sourceMask=0;
            for(unsigned c=0;c<value->num_components;c++)if(mask&(1u<<c))sourceMask|=1u<<a->src[i].swizzle[c];
            mark(a->src[i].src.ssa,sourceMask,arithmetic);
          }
        }
      }
    }
    for(auto [value,mask]:arithmeticDemand)demand[value]|=mask;
    std::map<nir_variable *,unsigned> inputDemand;
    for(auto [value,mask]:demand) {
      auto *instr=nir_def_instr(value);
      if(instr->type!=nir_instr_type_intrinsic)continue;
      auto *in=nir_instr_as_intrinsic(instr);
      if(in->intrinsic==nir_intrinsic_load_deref) {
        auto *v=nir_deref_instr_get_variable(nir_src_as_deref(in->src[0]));
        if(v && v->data.mode==nir_var_shader_in)inputDemand[v]|=mask;
      }
    }
    std::map<nir_def *,nir_def *> memo;
    std::function<nir_def *(nir_def *)> flags = [&](nir_def *value)->nir_def * {
      if(auto it=memo.find(value);it!=memo.end())return it->second;
      auto *instr=nir_def_instr(value);nir_builder b=nir_builder_create(impl);
      b.cursor=instr->type==nir_instr_type_phi?nir_after_phis(instr->block):nir_after_instr(instr);
      if(instr->type==nir_instr_type_phi) {
        auto *phi=nir_phi_instr_create(shader);nir_def_init(&phi->instr,&phi->def,value->num_components,1);
        memo[value]=&phi->def;
        nir_foreach_phi_src(src,nir_instr_as_phi(instr))nir_phi_instr_add_src(phi,src->pred,flags(src->src.ssa));
        nir_instr_insert(nir_after_phis(instr->block),&phi->instr);return &phi->def;
      }
      nir_def *result=nullptr;
      if(instr->type==nir_instr_type_alu) {
        auto *a=nir_instr_as_alu(instr);
        auto source=[&](unsigned i) {return centerSwizzle(&b,flags(a->src[i].src.ssa),a->src[i].swizzle,a->def.num_components);};
        if(a->op==nir_op_mov)result=source(0);
        else if(nir_op_is_vec(a->op)) {
          nir_def *lanes[NIR_MAX_VEC_COMPONENTS];
          for(unsigned c=0;c<a->def.num_components;c++)lanes[c]=nir_channel(&b,flags(a->src[c].src.ssa),a->src[c].swizzle[0]);
          result=nir_vec(&b,lanes,a->def.num_components);
        } else if(a->op==nir_op_bcsel) {
          auto *condition=centerSwizzle(&b,a->src[0].src.ssa,a->src[0].swizzle,a->def.num_components);
          result=nir_bcsel(&b,condition,source(1),source(2));
        }
      }
      if(!result) {
        bool center=false;unsigned floatMask=0;
        if(instr->type==nir_instr_type_intrinsic) {
          auto *in=nir_instr_as_intrinsic(instr);
          if(in->intrinsic==nir_intrinsic_load_deref) {
            auto *v=nir_deref_instr_get_variable(nir_src_as_deref(in->src[0]));
            floatMask=inputDemand[v];
            center=v && v->data.mode==nir_var_shader_in && value->bit_size==32 &&
              (v->data.interpolation==INTERP_MODE_NOPERSPECTIVE || v->data.interpolation==INTERP_MODE_SMOOTH) &&
              !v->data.centroid && !v->data.sample;
          }
        }
        nir_def *lanes[NIR_MAX_VEC_COMPONENTS];
        for(unsigned c=0;c<value->num_components;c++)lanes[c]=nir_imm_bool(&b,center && !(floatMask&(1u<<c)));
        result=nir_vec(&b,lanes,value->num_components);
      }
      memo[value]=result;return result;
    };
    // Snapshot conversions before creating new ones while tracing SSA sources.
    std::vector<nir_alu_instr *> conversions;
    nir_foreach_block(block,impl)nir_foreach_instr(instr,block)
      if(instr->type==nir_instr_type_alu && nir_instr_as_alu(instr)->op==nir_op_f2f16_rtne)conversions.push_back(nir_instr_as_alu(instr));
    for(auto *a:conversions) {
      auto *origin=flags(a->src[0].src.ssa);nir_builder b=nir_builder_create(impl);b.cursor=nir_before_instr(&a->instr);
      auto *mask=centerSwizzle(&b,origin,a->src[0].swizzle,a->def.num_components);
      auto *value=centerSwizzle(&b,a->src[0].src.ssa,a->src[0].swizzle,a->def.num_components);
      auto *result=nir_bcsel(&b,mask,nir_f2f16_rtz(&b,value),nir_f2f16_rtne(&b,value));
      nir_def_rewrite_uses(&a->def,result);nir_instr_remove(&a->instr);
    }
    nir_progress(true,impl,nir_metadata_none);
  }
}
static void lowerInterpolationProfile(AirFrontendResult &vs,AirFrontendResult &fs,
                                     const llvm::json::Object &test,const RasterState &r,bool snapVertex) {
  auto profile=test.getString("interpolation_profile").value_or("hardware");
  if(profile=="hardware")return;
  if(profile!="apple-g13")throw AirError("unknown interpolation profile");
  lowerCenterHalfRounding(fs.nir);
  // Keep mixed RTZ/RNE conversions independent of Intel's rounding-mode state.
  if(!snapVertex)nir_lower_fp16_casts(fs.nir,nir_lower_fp16_rtz);
  if(const char *path=std::getenv("BIGSURF_INTERPOLATION_NIR")) {
    FILE *file=fopen(path,"w");if(!file)throw AirError("interpolation NIR dump path");
    nir_print_shader(fs.nir,file);fclose(file);
  }
  // Intel already interpolates on this grid; llvmpipe uses unsnapped planes.
  if(!snapVertex)return;
  nir_foreach_function_impl(impl,vs.nir) {
    nir_builder b=nir_builder_create(impl);b.fp_math_ctrl=nir_fp_exact;
    nir_foreach_block(block,impl)nir_foreach_instr_safe(instr,block) {
      if(instr->type!=nir_instr_type_intrinsic)continue;
      auto *in=nir_instr_as_intrinsic(instr);
      if(in->intrinsic!=nir_intrinsic_store_deref)continue;
      auto *v=nir_deref_instr_get_variable(nir_src_as_deref(in->src[0]));
      if(!v || v->data.mode!=nir_var_shader_out || v->data.location!=VARYING_SLOT_POS)continue;
      b.cursor=nir_before_instr(instr);
      auto *position=in->src[1].ssa,*w=nir_channel(&b,position,3);
      auto *scale=nir_imm_vec2(&b,r.width*.5f,-r.height*.5f);
      auto *origin=nir_imm_vec2(&b,r.x+r.width*.5f,r.y+r.height*.5f);
      auto *xy=nir_channels(&b,position,3);
      auto *pixel=nir_fadd(&b,nir_fmul(&b,nir_fdiv(&b,xy,w),scale),origin);
      pixel=nir_fmul_imm(&b,nir_fround_even(&b,nir_fmul_imm(&b,pixel,256)),1.0f/256);
      xy=nir_fmul(&b,nir_fdiv(&b,nir_fsub(&b,pixel,origin),scale),w);
      auto *snapped=nir_vec4(&b,nir_channel(&b,xy,0),nir_channel(&b,xy,1),nir_channel(&b,position,2),w);
      nir_src_rewrite(&in->src[1],snapped);
    }
    nir_progress(true,impl,nir_metadata_none);
  }
}
