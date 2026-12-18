// Expand AIR's per-store mip operand into views of individual resource levels.
// Both Gallium and Vulkan storage-image bindings expose one mip per view.
#pragma once

template<class Emit>
// With other=true, stores to other slots belong to other listed images and are left alone. With keep=true emit gets the
// texel as the frontend stored it (its bit size) instead of widened to float32.
static void lowerStorageImageMips(AirFrontendResult &shader,unsigned slot,unsigned levels,Emit emit,bool other=false,bool keep=false) {
  auto *n=shader.nir;
  // Integer lowering preserves explicit RTZ alongside RTE casts on Intel.
  NIR_PASS(_,n,nir_lower_fp16_casts,nir_lower_fp16_rtz);
  NIR_PASS(_,n,nir_opt_constant_folding);
  nir_foreach_function_impl(impl,n) {
    std::vector<nir_intrinsic_instr *> stores;
    nir_foreach_block(block,impl)nir_foreach_instr(instr,block) {
      if(instr->type==nir_instr_type_intrinsic && nir_instr_as_intrinsic(instr)->intrinsic==nir_intrinsic_image_store)
        stores.push_back(nir_instr_as_intrinsic(instr));
    }
    if(other)stores.erase(std::remove_if(stores.begin(),stores.end(),[&](nir_intrinsic_instr *in){return nir_src_is_const(in->src[0]) && nir_src_as_uint(in->src[0])!=slot;}),stores.end());
    nir_builder b=nir_builder_create(impl);
    for(auto *in:stores) {
      if(!nir_src_is_const(in->src[0]) || nir_src_as_uint(in->src[0])!=slot)throw AirError("storage image binding");
      bool constant=nir_src_is_const(in->src[4]);unsigned fixed=constant?nir_src_as_uint(in->src[4]):0;
      if(constant && fixed>=levels)throw AirError("storage image mip outside configured chain");
      b.cursor=nir_before_instr(&in->instr);auto *value=keep?in->src[3].ssa:nir_f2f32(&b,in->src[3].ssa);
      for(unsigned level=0;level<levels;level++) {
        if(constant && level!=fixed)continue;
        if(!constant)nir_push_if(&b,nir_ieq_imm(&b,in->src[4].ssa,level));
        emit(b,level,in->src[1].ssa,value);
        if(!constant)nir_pop_if(&b,nullptr);
      }
      nir_instr_remove(&in->instr);
    }
  }
  nir_metadata_invalidate(n);nir_validate_shader(n,"storage image mip views");
}
