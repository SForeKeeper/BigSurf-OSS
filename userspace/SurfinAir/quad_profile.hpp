// Experimental capture of cross-primitive fragment-quad inputs.
#pragma once
#include <map>
#include <array>
#include <cstring>
#include <vector>

struct QuadProfile {
  unsigned width, height, stride;
  bool mergePrimitives;
  std::vector<nir_variable *> inputs;
  std::map<nir_variable *,unsigned> slots;
  QuadProfile(nir_shader *fragment,unsigned w,unsigned h,bool sourceFramebufferFetch):width((w+1)&~1u),height((h+1)&~1u),stride(3) {
    nir_shader_gather_info(fragment,nir_shader_get_entrypoint(fragment));
    // M1 Max matched probes: discard-only shaders split primitive quads;
    // source attachment reads retain merging even with runtime-disabled kill.
    // Use source fetch, not framebuffer reads introduced by blend emulation.
    mergePrimitives=!fragment->info.fs.uses_discard || sourceFramebufferFetch;
    if(fragment->info.writes_memory)throw AirError("experimental quad profile requires a side-effect-free fragment shader");
    nir_foreach_shader_in_variable(v,fragment) {
      if(v->data.location<VARYING_SLOT_VAR0)continue;
      if(!glsl_type_is_vector_or_scalar(v->type) || glsl_get_vector_elements(v->type)>4 ||
         (glsl_get_bit_size(v->type)!=16 && glsl_get_bit_size(v->type)!=32))
        throw AirError("experimental quad profile requires scalar/vector 16/32-bit inputs");
      slots[v]=stride;inputs.push_back(v);stride+=16;
    }
  }
  size_t bytes()const{return size_t(width)*height*stride*4;}
  nir_def *pixel(nir_builder *b)const {
    auto *p=nir_f2u32(b,nir_load_frag_coord(b));
    return nir_vec2(b,nir_umin(b,nir_channel(b,p,0),nir_imm_int(b,width-1)),
                      nir_umin(b,nir_channel(b,p,1),nir_imm_int(b,height-1)));
  }
  nir_def *record(nir_builder *b,nir_def *p)const {
    return nir_imul_imm(b,nir_iadd(b,nir_channel(b,p,0),nir_imul_imm(b,nir_channel(b,p,1),width)),stride*4);
  }
  nir_def *address(nir_builder *b,uint64_t base,nir_def *offset)const {
    return nir_iadd(b,nir_imm_int64(b,base),nir_u2u64(b,offset));
  }
  // Capture original clip-space membership before the rasterizer creates
  // intersection vertices. Repeated indexed vertex invocations use atomic OR.
  static nir_shader *captureVertices(nir_shader *vertex,uint64_t base) {
    auto *shader=nir_shader_clone(nullptr,vertex);
    nir_foreach_function_impl(impl,shader) {
      nir_builder b=nir_builder_create(impl);
      nir_foreach_block(block,impl)nir_foreach_instr_safe(instr,block) {
        if(instr->type!=nir_instr_type_intrinsic)continue;
        auto *in=nir_instr_as_intrinsic(instr);
        if(in->intrinsic!=nir_intrinsic_store_deref)continue;
        auto *v=nir_deref_instr_get_variable(nir_src_as_deref(in->src[0]));
        if(!v || v->data.mode!=nir_var_shader_out || v->data.location!=VARYING_SLOT_POS)continue;
        if(in->src[1].ssa->num_components!=4 || nir_intrinsic_write_mask(in)!=15)
          throw AirError("quad vertex capture requires complete position stores");
        b.cursor=nir_before_instr(instr);
        auto *p=in->src[1].ssa,*w=nir_channel(&b,p,3),*inside=nir_imm_true(&b);
        for(unsigned i=0;i<3;i++) {
          auto *value=nir_channel(&b,p,i),*low=i==2?nir_imm_float(&b,0):nir_fneg(&b,w);
          inside=nir_iand(&b,inside,nir_iand(&b,nir_fge(&b,value,low),nir_fge(&b,w,value)));
        }
        auto *offset=nir_imul_imm(&b,nir_u2u64(&b,nir_load_vertex_id(&b)),4);
        auto *target=nir_iadd(&b,nir_imm_int64(&b,base),offset);
        _nir_global_atomic_indices atomic={};atomic.atomic_op=nir_atomic_op_ior;
        _nir_build_global_atomic(&b,32,target,nir_bcsel(&b,inside,nir_imm_int(&b,1),nir_imm_int(&b,3)),atomic);
      }
      nir_progress(true,impl,nir_metadata_none);
    }
    nir_shader_gather_info(shader,nir_shader_get_entrypoint(shader));
    nir_validate_shader(shader,"quad vertex capture");return shader;
  }
  // Offline harness resolver. Overlapping coverage needs a layered capture;
  // refusing it keeps this experimental profile from silently losing fragments.
  void resolve(void *data,const std::vector<std::array<uint32_t,3>> &triangles,const uint32_t *clip)const {
    auto *words=static_cast<uint32_t *>(data);
    for(unsigned y=0;y<height;y+=2)for(unsigned x=0;x<width;x+=2) {
      uint32_t *records[4];std::map<unsigned,unsigned> masks;
      for(unsigned lane=0;lane<4;lane++) {
        records[lane]=words+((y+(lane>>1))*width+x+(lane&1))*stride;
        if(records[lane][0]>1)throw AirError("experimental quad profile requires nonoverlapping triangle coverage");
        if(!records[lane][0])continue;
        unsigned primitive=records[lane][1]-1;
        if(primitive>=triangles.size())throw AirError("quad capture primitive ID outside draw");
        masks[primitive]|=1u<<lane;
      }
      struct Group {unsigned primitive,mask;bool paired;};std::vector<Group> groups;
      for(auto [primitive,mask]:masks) {
        bool paired=false;
        for(auto &g:groups) {
          unsigned common=0;bool sharedInside=true;
          for(auto a:triangles[primitive])for(auto b:triangles[g.primitive])if(a==b){common++;sharedInside&=clip[a]==1;}
          if(mergePrimitives && !g.paired && !(g.mask&mask) && common==2 && sharedInside){g.mask|=mask;g.paired=true;paired=true;break;}
        }
        if(!paired)groups.push_back({primitive,mask,false});
      }
      for(auto &g:groups)for(unsigned lane=0;lane<4;lane++)if(g.mask&(1u<<lane))records[lane][2]=g.mask;
    }
  }
  nir_shader *lower(nir_shader *fragment,uint64_t base)const {
    nir_builder capture=nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT,fragment->options,"quad_capture");
    auto *p=pixel(&capture),*offset=record(&capture,p);
    for(auto *v:inputs) {
      auto *copy=nir_variable_clone(v,capture.shader);
      exec_list_push_tail(&capture.shader->variables,&copy->node);
      auto *value=nir_load_var(&capture,copy);
      for(unsigned lane=0;lane<4;lane++) {
        auto *sample=nir_quad_broadcast(&capture,value,nir_imm_int(&capture,lane));
        sample=nir_u2u32(&capture,sample);
        auto *target=address(&capture,base,nir_iadd_imm(&capture,offset,(slots.at(v)+lane*4)*4));
        nir_store_global(&capture,sample,target,.write_mask=(1u<<sample->num_components)-1,.align_mul=4);
      }
    }
    _nir_global_atomic_indices atomic={};atomic.atomic_op=nir_atomic_op_iadd;
    _nir_build_global_atomic(&capture,32,address(&capture,base,offset),nir_imm_int(&capture,1),atomic);
    nir_store_global(&capture,nir_iadd_imm(&capture,nir_load_primitive_id(&capture),1),
                     address(&capture,base,nir_iadd_imm(&capture,offset,4)),.write_mask=1,.align_mul=4);
    nir_assign_io_var_locations(capture.shader,nir_var_shader_in);
    nir_shader_gather_info(capture.shader,nir_shader_get_entrypoint(capture.shader));
    nir_validate_shader(capture.shader,"quad capture");
    nir_foreach_function_impl(impl,fragment) {
      nir_builder b=nir_builder_create(impl);
      nir_foreach_block(block,impl) nir_foreach_instr_safe(instr,block) {
        if(instr->type!=nir_instr_type_intrinsic)continue;
        auto *in=nir_instr_as_intrinsic(instr);
        if(in->intrinsic!=nir_intrinsic_load_deref)continue;
        auto *v=nir_deref_instr_get_variable(nir_src_as_deref(in->src[0]));
        if(!slots.count(v))continue;
        b.cursor=nir_before_instr(instr);
        auto *point=pixel(&b),*own=record(&b,point);
        auto *quad=nir_iand_imm(&b,point,~1u);
        auto *primitive=nir_iadd_imm(&b,nir_load_primitive_id(&b),1);
        auto *mask=nir_imm_int(&b,0);
        for(unsigned lane=0;lane<4;lane++) {
          auto *neighbor=nir_iadd(&b,quad,nir_imm_ivec2(&b,lane&1,lane>>1));
          auto *candidate=record(&b,neighbor);
          auto *id=nir_load_global(&b,1,32,address(&b,base,nir_iadd_imm(&b,candidate,4)),.align_mul=4);
          auto *group=nir_load_global(&b,1,32,address(&b,base,nir_iadd_imm(&b,candidate,8)),.align_mul=4);
          mask=nir_bcsel(&b,nir_ieq(&b,id,primitive),group,mask);
        }
        auto *owner=own;
        for(int lane=3;lane>=0;lane--) {
          auto *neighbor=nir_iadd(&b,quad,nir_imm_ivec2(&b,lane&1,lane>>1));
          auto *candidate=record(&b,neighbor);
          owner=nir_bcsel(&b,nir_ine_imm(&b,nir_iand_imm(&b,mask,1u<<lane),0),candidate,owner);
        }
        auto *lane=nir_iadd(&b,nir_iand_imm(&b,nir_channel(&b,point,0),1),nir_imul_imm(&b,nir_iand_imm(&b,nir_channel(&b,point,1),1),2));
        auto *covered=nir_ine_imm(&b,nir_iand_imm(&b,nir_ushr(&b,mask,lane),1),0);
        owner=nir_bcsel(&b,covered,own,owner);
        auto *source=nir_iadd(&b,owner,nir_iadd_imm(&b,nir_imul_imm(&b,lane,16),slots.at(v)*4));
        auto *value=nir_load_global(&b,in->def.num_components,32,address(&b,base,source),.align_mul=4);
        nir_def_replace(&in->def,nir_u2uN(&b,value,in->def.bit_size));
      }
      nir_progress(true,impl,nir_metadata_none);
    }
    nir_shader_gather_info(fragment,nir_shader_get_entrypoint(fragment));
    nir_validate_shader(fragment,"quad replay");
    return capture.shader;
  }
};
