// Evaluation lowerings shared by the CPU and Intel kernel cases.
#pragma once
#include "nir_builder.h"
#include <vector>

// Evaluation option: contract single-use 16-bit fmul feeding fadd into ffma, one of
// the fast-math transformations the Metal compiler may apply to half arithmetic.
static void contractHalfMultiplyAdd(nir_shader *n) {
  nir_foreach_function_impl(impl,n) {
    nir_builder b=nir_builder_create(impl);
    nir_foreach_block(block,impl)nir_foreach_instr_safe(instr,block) {
      if(instr->type!=nir_instr_type_alu)continue;auto *add=nir_instr_as_alu(instr);
      if(add->op!=nir_op_fadd || add->def.bit_size!=16)continue;
      for(unsigned i=0;i<2;i++) {
        auto *parent=nir_def_instr(add->src[i].src.ssa);
        if(parent->type!=nir_instr_type_alu)continue;auto *src=nir_instr_as_alu(parent);
        if(src->op!=nir_op_fmul || !list_is_singular(&src->def.uses))continue;
        b.cursor=nir_before_instr(instr);
        auto *fma=nir_ffma(&b,nir_ssa_for_alu_src(&b,src,0),nir_ssa_for_alu_src(&b,src,1),nir_ssa_for_alu_src(&b,add,1-i));
        nir_def_rewrite_uses(&add->def,fma);nir_instr_remove(instr);break;
      }
    }
  }
  nir_metadata_invalidate(n);
}
// Apple 2D threadgroups form quadgroups from 2x2 thread blocks. Gallivm forms
// quads from four consecutive linear invocations, so give linear lane l the
// 2D position of lane l%4 in 2x2 block l/4 (blocks row-major across the group).
// Intel lays 2D compute lanes out in its own order, so it derives the linear lane
// from the subgroup id and invocation (the lanes quad operations act on) instead.
static void lowerQuadBlockLayout(nir_shader *n,bool fromSubgroupLanes=false) {
  unsigned w=n->info.workgroup_size[0],h=n->info.workgroup_size[1];
  if(w%2 || h%2 || n->info.workgroup_size[2]!=1)throw AirError("2x2 quad layout requires even 2D workgroups");
  nir_foreach_function_impl(impl,n) {
    nir_builder b=nir_builder_create(impl);std::vector<nir_intrinsic_instr *> loads;
    nir_foreach_block(block,impl)nir_foreach_instr(instr,block)
      if(instr->type==nir_instr_type_intrinsic) {
        auto *in=nir_instr_as_intrinsic(instr);
        if(in->intrinsic==nir_intrinsic_load_local_invocation_index)throw AirError("2x2 quad layout: local invocation index unsupported");
        if(in->intrinsic==nir_intrinsic_load_local_invocation_id || in->intrinsic==nir_intrinsic_load_global_invocation_id)loads.push_back(in);
      }
    for(auto *in:loads) {
      // A global id that is still an intrinsic is rebuilt from the swizzled local id.
      if(in->intrinsic==nir_intrinsic_load_global_invocation_id) {
        b.cursor=nir_before_instr(&in->instr);
        auto *local=nir_load_local_invocation_id(&b),*group=nir_load_workgroup_id(&b);
        auto *global=nir_iadd(&b,nir_imul(&b,group,nir_imm_ivec3(&b,w,h,1)),local);
        if(in->def.bit_size!=32)global=nir_u2uN(&b,global,in->def.bit_size);
        nir_def_replace(&in->def,global);in=nir_instr_as_intrinsic(nir_def_instr(local));
      }
      b.cursor=nir_after_instr(&in->instr);
      auto *x=nir_channel(&b,&in->def,0),*y=nir_channel(&b,&in->def,1);
      auto *linear=fromSubgroupLanes?nir_iadd(&b,nir_imul(&b,nir_load_subgroup_id(&b),nir_load_subgroup_size(&b)),nir_load_subgroup_invocation(&b)):
                                     nir_iadd(&b,x,nir_imul_imm(&b,y,w));
      auto *block=nir_ushr_imm(&b,linear,2),*lane=nir_iand_imm(&b,linear,3);
      auto *bx=nir_umod_imm(&b,block,w/2),*by=nir_udiv_imm(&b,block,w/2);
      auto *qx=nir_iadd(&b,nir_ishl_imm(&b,bx,1),nir_iand_imm(&b,lane,1)),*qy=nir_iadd(&b,nir_ishl_imm(&b,by,1),nir_ushr_imm(&b,lane,1));
      auto *swizzled=nir_vec3(&b,qx,qy,nir_channel(&b,&in->def,2));
      nir_def_rewrite_uses_after(&in->def,swizzled);
    }
  }
  nir_metadata_invalidate(n);
}
