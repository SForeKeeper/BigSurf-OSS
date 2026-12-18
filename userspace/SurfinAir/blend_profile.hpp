// Included after blend_state.hpp by the standalone graphics adapters.
// The measured G13 profile contracts source-over when the AIR module enables fast math.
#pragma once
static bool lowerBlendProfile(AirFrontendResult &shader,const llvm::json::Object &test) {
  auto profile=test.getString("blend_profile").value_or("hardware");
  if(profile=="hardware")return false;
  if(profile!="apple-g13-half-source-over")throw AirError("unknown blend profile");
  auto config=blendState(test);if(!config.enabled)return false;
  if(config.srcRGB!=1 || config.srcAlpha!=1 || config.dstRGB!=7 || config.dstAlpha!=7 || config.rgbOp || config.alphaOp ||
     (test.getString("format")!="rgba8unorm" && test.getString("format")!="bgra8unorm") ||
     test.getInteger("samples").value_or(1)!=1 || shader.writes_depth)
    throw AirError("Apple half blend profile requires single-sample UNORM8 source-over");
  auto *n=shader.nir;auto *impl=nir_shader_get_entrypoint(n);nir_variable *output=nullptr;
  nir_foreach_shader_out_variable(v,n)if(v->data.location==FRAG_RESULT_DATA0){
    if(v->data.index)throw AirError("Apple half blend profile excludes dual-source output");
    output=v;
  }
  if(!output || output->type!=glsl_vec4_type())throw AirError("Apple half blend profile requires float4 output");
  output->data.fb_fetch_output=true;
  shader.uses_fb_fetch=true;
  for(auto &rt:shader.render_targets)if(rt.index==0)rt.fb_fetch=true;
  nir_builder b=nir_builder_create(impl);b.fp_math_ctrl=nir_fp_exact;
  b.cursor=nir_before_impl(impl);
  auto *previous=nir_f2f16_rtne(&b,nir_load_var(&b,output));
  nir_foreach_block(block,impl)nir_foreach_instr_safe(instr,block) {
    if(instr->type!=nir_instr_type_intrinsic)continue;
    auto *in=nir_instr_as_intrinsic(instr);
    if(in->intrinsic!=nir_intrinsic_store_deref || nir_deref_instr_get_variable(nir_src_as_deref(in->src[0]))!=output)continue;
    if(nir_intrinsic_write_mask(in)!=15)throw AirError("Apple half blend profile requires full output writes");
    b.cursor=nir_before_instr(instr);
    auto *source=nir_f2f16_rtne(&b,nir_fsat(&b,in->src[1].ssa));
    auto *factor=nir_fsub(&b,nir_imm_floatN_t(&b,1,16),nir_channel(&b,source,3));
    auto *sum=shader.fast_math?nir_ffma(&b,previous,factor,source):
      nir_fadd(&b,source,nir_fmul(&b,previous,factor));
    // Quantize explicitly before the backend store. Intel storage-image UNORM
    // conversion otherwise loses values just above the first half-byte boundary.
    auto *byte=nir_fround_even(&b,nir_fmul_imm(&b,nir_fsat(&b,nir_f2f32(&b,sum)),255));
    nir_src_rewrite(&in->src[1],nir_fdiv(&b,byte,nir_imm_float(&b,255)));
  }
  nir_progress(true,impl,nir_metadata_none);
  nir_shader_gather_info(n,impl);
  nir_validate_shader(n,"Apple half source-over profile");
  return true;
}
