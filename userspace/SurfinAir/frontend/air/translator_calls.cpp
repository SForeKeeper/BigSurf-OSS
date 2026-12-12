// SPDX-License-Identifier: MIT
// Translator members defined out of class: texture operations and AIR / LLVM intrinsic calls
// (texop, callAir, callLLVM).
// Included by air2nir.cpp after the argument and sampler translators.

// A texture or sampler picked from an array by a non-constant index (selTex / selSmp): the operation runs on every
// element, outside control flow so implicit derivatives stay defined, and the index selects the result. Metal leaves
// an index past the array undefined; such an index reads element 0.
inline std::vector<nir_def *> Translator::texop(nir_texop op, glsl_sampler_dim dim, bool array, int t, int sm, nir_def *coord,
                                                nir_def *lod, nir_def *bias, nir_def *offset, nir_def *minlod,
                                                nir_def *ddx, nir_def *ddy, unsigned bs, nir_alu_type dt, unsigned ncomp,
                                                const TexExtra *extra) {
  const HandleSel *st = selTex, *ss = selSmp;
  if (!st && !ss) return texop1(op, dim, array, t, sm, coord, lod, bias, offset, minlod, ddx, ddy, bs, dt, ncomp, extra);
  if (ss && sm < 0) die("dynamically indexed sampler array with an operation that takes no sampler", "texture-array-index");
  const int nt = st ? st->count : 1, ns = ss ? ss->count : 1;
  if (nt * ns > 32) die("texture and sampler arrays indexed together select among " + std::to_string(nt * ns) + " pairs (at most 32)", "texture-array-index");
  std::vector<nir_def *> r;
  for (int i = 0; i < nt; i++) for (int j = 0; j < ns; j++) {
    auto x = texop1(op, dim, array, t + i, sm + j, coord, lod, bias, offset, minlod, ddx, ddy, bs, dt, ncomp, extra);
    if (!i && !j) { r = x; continue; }
    nir_def *c = nir_imm_true(&b);
    if (st) c = nir_iand(&b, c, nir_ieq_imm(&b, st->index, i));
    if (ss) c = nir_iand(&b, c, nir_ieq_imm(&b, ss->index, j));
    for (unsigned k = 0; k < r.size(); k++) r[k] = nir_bcsel(&b, c, x[k], r[k]);
  }
  return r;
}

inline std::vector<nir_def *> Translator::texop1(nir_texop op, glsl_sampler_dim dim, bool array, int t, int sm, nir_def *coord,
                                                 nir_def *lod, nir_def *bias, nir_def *offset, nir_def *minlod,
                                                 nir_def *ddx, nir_def *ddy, unsigned bs, nir_alu_type dt, unsigned ncomp,
                                                 const TexExtra *extra) {
  std::vector<std::pair<nir_tex_src_type, nir_def *>> srcs;
  if (coord) srcs.push_back({nir_tex_src_coord, coord});
  if (lod) srcs.push_back({nir_tex_src_lod, lod});
  if (bias) srcs.push_back({nir_tex_src_bias, bias});
  if (offset) srcs.push_back({nir_tex_src_offset, offset});
  if (minlod) srcs.push_back({nir_tex_src_min_lod, minlod});
  if (ddx) srcs.push_back({nir_tex_src_ddx, ddx});
  if (ddy) srcs.push_back({nir_tex_src_ddy, ddy});
  if (extra && extra->comparator) srcs.push_back({nir_tex_src_comparator, extra->comparator});
  if (extra && extra->msIndex) srcs.push_back({nir_tex_src_ms_index, extra->msIndex});
  nir_tex_instr *ti = nir_tex_instr_create(s, srcs.size());
  ti->op = op; ti->sampler_dim = dim; ti->is_array = array; ti->dest_type = dt;
  if (extra) { ti->is_shadow = ti->is_new_style_shadow = extra->comparator != nullptr; ti->component = extra->component; }
  ti->texture_index = t; ti->sampler_index = sm < 0 ? 0 : sm;
  ti->coord_components = coord ? coord->num_components : 0;
  for (unsigned i = 0; i < srcs.size(); i++) ti->src[i] = nir_tex_src_for_ssa(srcs[i].first, srcs[i].second);
  nir_def_init(&ti->instr, &ti->def, ncomp, bs);
  nir_builder_instr_insert(&b, &ti->instr);
  s->info.num_textures = std::max<unsigned>(s->info.num_textures, t + 1);
  std::vector<nir_def *> r = split(&ti->def);
  unsigned cls = t >= 0 && t < 16 ? opt->texClass[t] : 0;
  if (cls && op != nir_texop_txs && op != nir_texop_query_levels && op != nir_texop_texture_samples && op != nir_texop_lod) {
    // Draw-time texture class (BINDING-ABI.md 3.3): the T# is a UNORM view of an XR texture;
    // hardware filtering is linear, so decoding after filtering is exact.
    checkFormatClass(cls, "texture(" + std::to_string(t) + ")");
    if (!(dt & nir_type_float)) die("texture(" + std::to_string(t) + ") has an XR format class but is read as an integer type");
    for (unsigned c = 0; c < r.size(); c++) {
      nir_def *x = r[c]->bit_size == 32 ? r[c] : nir_f2f32(&b, r[c]);
      x = c == 3 && cls == AIR_FMT_XR10_BGR32 ? nir_imm_float(&b, 1.0) : xrDecode(cls, x);
      r[c] = r[c]->bit_size == 32 ? x : nir_f2fN(&b, x, r[c]->bit_size);
    }
    R.tex_class[t] = cls;
  }
  return r;
}

// ---- AIR intrinsic calls ----
inline std::vector<nir_def *> Translator::callAir(CallInst *CI) {
  std::string nm = CI->getCalledFunction()->getName().str();
  auto A = [&](unsigned i) { return get(argOperand(CI, i)); };
  auto A1 = [&](unsigned i) { return get1(argOperand(CI, i)); };
  Type *RT = CI->getType();
  unsigned n = isa<StructType>(RT) || RT->isVoidTy() ? 1 : nflat(RT);
  auto starts = [&](const char *p) { return nm.rfind(p, 0) == 0; };
  if(nm=="air.load.implicit_imageblock.v4f16" || nm=="air.store.implicit_imageblock.v4f16") {
    bool write=starts("air.store.");unsigned first=write?1:0;
    auto zero=[&](unsigned i){auto *c=dyn_cast<ConstantInt>(argOperand(CI,i));return c && c->isZero();};
    if(CI->arg_size()!=first+4 || !implicitImageblock || !zero(first) || !zero(first+2) || !zero(first+3))
      die("implicit imageblock supports attachment0 pixel-rate sample zero");
    auto local=A(first+1);if(local.size()!=2)die("implicit imageblock coordinate width");
    auto *group=nir_load_workgroup_id(&b);
    auto *x=nir_iadd(&b,nir_u2u32(&b,local[0]),nir_imul_imm(&b,nir_channel(&b,group,0),opt->imageblockWidth));
    auto *y=nir_iadd(&b,nir_u2u32(&b,local[1]),nir_imul_imm(&b,nir_channel(&b,group,1),opt->imageblockHeight));
    auto *coord=nir_vec4(&b,x,y,nir_imm_int(&b,0),nir_imm_int(&b,0));
    auto *image=nir_imm_int(&b,opt->implicitImageblockSlot),*zeroValue=nir_imm_int(&b,0);
    s->info.num_images=std::max<unsigned>(s->info.num_images,opt->implicitImageblockSlot+1);
    if(write) {
      auto color=A(0);for(auto &v:color)v=nir_f2f32(&b,v);
      _nir_image_store_indices ix={};ix.image_dim=GLSL_SAMPLER_DIM_2D;ix.format=PIPE_FORMAT_R16G16B16A16_FLOAT;
      ix.src_type=nir_type_float32;ix.access=ACCESS_COHERENT;
      _nir_build_image_store(&b,image,coord,zeroValue,vec(color),zeroValue,ix);return {};
    }
    _nir_image_load_indices ix={};ix.image_dim=GLSL_SAMPLER_DIM_2D;ix.format=PIPE_FORMAT_R16G16B16A16_FLOAT;
    ix.dest_type=nir_type_float32;ix.access=ACCESS_COHERENT;
    auto *value=_nir_build_image_load(&b,4,32,image,coord,zeroValue,zeroValue,ix);
    auto result=split(value);for(auto &v:result)v=nir_f2f16_rtne(&b,v);return result;
  }
  if(nm=="air.imageblock_data") {
    if(implicitImageblock || !imageblockPixelBytes || CI->arg_size()!=3 ||
       !isa<ConstantInt>(argOperand(CI,1)) || !cast<ConstantInt>(argOperand(CI,1))->isZero() ||
       !isa<ConstantInt>(argOperand(CI,2)) || !cast<ConstantInt>(argOperand(CI,2))->isZero())
      die("imageblock_data requires explicit pixel-rate sample zero");
    auto coord=A(0);if(coord.size()!=2)die("imageblock coordinate width");
    auto *pixel=nir_iadd(&b,nir_u2u32(&b,coord[0]),nir_imul_imm(&b,nir_u2u32(&b,coord[1]),opt->imageblockWidth));
    PtrVal address{PtrVal::SHARED};
    address.off=nir_iadd_imm(&b,nir_imul_imm(&b,pixel,imageblockPixelBytes),imageblockBase);
    ptrs[CI]=address;
    return {nir_imm_int64(&b,0)};
  }
  if(nm=="air.write_imageblock_slice_to_texture_2d.i16.v4f16" ||
     nm=="air.write_imageblock_slice_to_texture_2d.i16.v4f32") {
    // The caller synchronizes imageblock writes. This operation can be called
    // by a single invocation, so copy the entire slice without a group barrier.
    auto constantIs=[&](unsigned i,uint64_t v) {
      auto *c=dyn_cast<ConstantInt>(argOperand(CI,i));return c && c->getZExtValue()==v;
    };
    if(CI->arg_size()!=9 || implicitImageblock || !imageblockPixelBytes || !constantIs(2,1) ||
       !isZeroConst(argOperand(CI,3)) || !constantIs(7,0) ||
       !(constantIs(8,2) || (constantIs(8,3) && readWriteTextures.count(texOf(argOperand(CI,0))))))
      die("imageblock export requires explicit sized writable pixel slice");
    PtrVal source=ptr(argOperand(CI,1));
    if(source.kind!=PtrVal::SHARED)die("imageblock export requires shared imageblock data");
    int texture=texOf(argOperand(CI,0));
    auto extent=A(4),destination=A(5);
    if(extent.size()!=2 || destination.size()!=2)die("imageblock export coordinate width");
    unsigned bs=nm=="air.write_imageblock_slice_to_texture_2d.i16.v4f16"?16:32;
    nir_def *width=nir_u2u32(&b,extent[0]),*height=nir_u2u32(&b,extent[1]);
    nir_def *count=nir_imul(&b,width,height),*lod=nir_u2u32(&b,A1(6));
    nir_def *dx=nir_u2u32(&b,destination[0]),*dy=nir_u2u32(&b,destination[1]);
    auto *counter=nir_local_variable_create(b.impl,glsl_uint_type(),"imageblock_export_pixel");
    nir_store_var(&b,counter,nir_imm_int(&b,0),1);
    nir_block *head=newBlock(),*body=newBlock(),*done=newBlock();
    nir_goto(&b,head);b.cursor=nir_after_block(head);
    nir_def *index=nir_load_var(&b,counter);
    nir_goto_if(&b,body,nir_ult(&b,index,count),done);
    b.cursor=nir_after_block(body);
    nir_def *x=nir_umod(&b,index,width),*y=nir_udiv(&b,index,width);
    // slice selects a field from ANY pixel reference; the copied region starts
    // at (0,0). Remove the reference pixel's offset, retaining its field offset.
    // Rows retain the full imageblock pitch for a narrow subrectangle.
    nir_def *pixel=nir_iadd(&b,x,nir_imul_imm(&b,y,opt->imageblockWidth));
    nir_def *field=nir_umod(&b,nir_iadd_imm(&b,source.off,-imageblockBase),nir_imm_int(&b,imageblockPixelBytes));
    nir_def *offset=nir_iadd(&b,nir_iadd_imm(&b,field,imageblockBase),nir_imul_imm(&b,pixel,imageblockPixelBytes));
    nir_def *color=load(source,offset,4,bs,bs/8);
    if(bs==16)color=nir_f2f32(&b,color);   // a 16-bit texel is stored as 32 bits (translator_textures.cpp, texel writes)
    nir_def *coord=nir_vec4(&b,nir_iadd(&b,dx,x),nir_iadd(&b,dy,y),nir_undef(&b,1,32),nir_undef(&b,1,32));
    _nir_image_store_indices ix={};ix.image_dim=GLSL_SAMPLER_DIM_2D;ix.format=PIPE_FORMAT_NONE;
    ix.src_type=nir_type_float32;ix.access=ACCESS_NON_READABLE;
    _nir_build_image_store(&b,nir_imm_int(&b,texture),coord,nir_undef(&b,1,32),color,lod,ix);
    s->info.num_images=std::max<unsigned>(s->info.num_images,texture+1);
    nir_store_var(&b,counter,nir_iadd_imm(&b,index,1),1);nir_goto(&b,head);
    b.cursor=nir_after_block(done);
    report += "  explicit imageblock slice -> image("+std::to_string(texture)+")\n";
    return {};
  }
  if(nm=="air.get_null_texture_2d" || nm=="air.get_null_texture_3d") {
    // This is a descriptor identity, not a device address or texture slot.
    tex[CI]=-1;
    return {nir_imm_int64(&b,0)};
  }
  if(nm=="air.is_null_texture_2d" || nm=="air.is_null_texture_3d") {
    auto it=tex.find(argOperand(CI,0));
    if(it==tex.end()) die("texture null query on a value that is not a texture argument");
    if(it->second<0) return {nir_imm_bool(&b,true)};   // air.get_null_texture_*
    // A declared texture argument may be bound to nil at runtime: the encoder clears the slot and sets its bit in the
    // fragment null mask (bsn.h BSN_NULL_TEX_MASK, pushed by the plugin per draw), so the query reads that bit.
    if(stage!=MESA_SHADER_FRAGMENT)
      die("runtime texture null query outside a fragment function (the null mask is a fragment push constant)");
    if(it->second>=32) die("texture null query on a slot beyond the 32-bit null mask");
    _nir_load_push_constant_indices ix = {};
    ix.base=(int)BSN_NULL_TEX_MASK; ix.range=4; ix.align_mul=4; ix.align_offset=0;
    nir_def *mask=_nir_build_load_push_constant(&b,1,32,nir_imm_int(&b,0),ix);
    nir_def *bit=nir_iand(&b,nir_ushr(&b,mask,nir_imm_int(&b,it->second)),nir_imm_int(&b,1));
    return {nir_ine(&b,bit,nir_imm_int(&b,0))};
  }
  // N1's device-scope, relaxed uint32 addition. Other AIR atomic contracts
  // remain explicit errors until their ordering/scope mappings are implemented.
  if (nm == "air.atomic.global.add.u.i32") {
    if (CI->arg_size() != 5 || !isa<ConstantInt>(argOperand(CI, 2)) ||
        cast<ConstantInt>(argOperand(CI, 2))->getZExtValue() != 0 ||
        !isa<ConstantInt>(argOperand(CI, 3)) || cast<ConstantInt>(argOperand(CI, 3))->getZExtValue() != 2 ||
        !isa<ConstantInt>(argOperand(CI, 4)) || cast<ConstantInt>(argOperand(CI, 4))->getZExtValue() != 1)
      die("unsupported AIR atomic ordering/scope variant");
    PtrVal address = ptr(argOperand(CI, 0));
    if (address.kind != PtrVal::GLOBAL) die("global atomic requires a device pointer");
    _nir_global_atomic_indices indices = {}; indices.atomic_op = nir_atomic_op_iadd;
    return {_nir_build_global_atomic(&b, 32, globalAddress(address), A1(1), indices)};
  }
  auto perComp = [&](auto fn, unsigned nargs) {
    std::vector<std::vector<nir_def *>> in; for (unsigned i = 0; i < nargs; i++) in.push_back(A(i));
    std::vector<nir_def *> r;
    for (unsigned c = 0; c < n; c++) {
      auto pick = [&](unsigned i) { return in[i].size() == 1 ? in[i][0] : in[i][c]; };
      r.push_back(fn(pick));
    }
    return r;
  };
  auto base = [&](const std::string &x) { std::string p = "air." + x + "."; return nm.rfind(p, 0) == 0 || nm == "air." + x; };
#define UN(name, expr) if (base(name) || base("fast_" name)) return perComp([&](auto p) { nir_def *x = p(0); return expr; }, 1);
#define BIN(name, expr) if (base(name) || base("fast_" name)) return perComp([&](auto p) { nir_def *x = p(0), *y = p(1); return expr; }, 2);
  UN("sqrt", nir_fsqrt(&b, x))
  // A half sqrt followed by a half reciprocal double-rounds rsqrt on CPU.
  // Keep the intermediate at float precision and round only the final result.
  UN("rsqrt", x->bit_size == 16 ? nir_f2f16_rtne(&b, nir_frsq(&b, nir_f2f32(&b, x))) : nir_frsq(&b, x))
  UN("fabs", nir_fabs(&b, x))
  // Strict AIR fract clamps rounding at one; fast_fract keeps the native
  // fast profile's rounded subtraction. Preserve NaN rather than using fmin.
  if (base("fract")) return perComp([&](auto p) {
    auto *x=p(0);auto *fraction=nir_ffract(&b,x);
    auto *one=nir_imm_floatN_t(&b,1.0,x->bit_size);
    auto *limit=nir_imm_floatN_t(&b,x->bit_size==16?0x1.ffcp-1:0x1.fffffep-1,x->bit_size);
    return nir_bcsel(&b,nir_fge(&b,fraction,one),limit,fraction);
  },1);
  if (base("fast_fract")) return perComp([&](auto p) {
    auto *x=p(0);auto *fraction=nir_ffract(&b,x);
    // Intel FRC clamps below one. Rounded x-floor(x) instead reaches one
    // for negative x within half an ULP below one, including the even tie.
    auto *small=nir_iand(&b,nir_flt(&b,x,nir_imm_floatN_t(&b,0,x->bit_size)),
        nir_fge(&b,x,nir_imm_floatN_t(&b,x->bit_size==16?-0x1p-12:-0x1p-25,x->bit_size)));
    return nir_bcsel(&b,small,nir_imm_floatN_t(&b,1,x->bit_size),fraction);
  },1);
  UN("floor", nir_ffloor(&b, x)) UN("ceil", nir_fceil(&b, x))
  UN("trunc", nir_ftrunc(&b, x)) UN("rint", nir_fround_even(&b, x))
  UN("saturate", nir_fsat(&b, x)) UN("log2", nir_flog2(&b, x)) UN("exp2", nir_fexp2(&b, x))
  // Composite half transcendentals need a float intermediate: rounding log2
  // or x*log2(e) to half first exceeds the one-ULP half math contract.
  if(base("log") || base("fast_log") || base("exp") || base("fast_exp"))
    return perComp([&](auto p) {
      auto *x=p(0);bool half=x->bit_size==16;
      if(half)x=nir_f2f32(&b,x);
      auto *value=(base("log") || base("fast_log"))?
          nir_fmul_imm(&b,nir_flog2(&b,x),0.69314718055994530942):
          nir_fexp2(&b,nir_fmul_imm(&b,x,1.44269504088896340736));
      return half?nir_f2f16_rtne(&b,value):value;
    },1);
  // MSL table 8.2: fast tanh is (t-1)/(t+1) with t = exp(2x). Beyond |x| = 16 tanh rounds to +-1 in float; the clamp
  // keeps t and its reciprocal normal (Apple's own formula returns 0 at x = 44 and NaN from 88 up).
  if(base("fast_tanh")) return perComp([&](auto p) {
    auto *x=p(0);
    if(x->bit_size!=32)die("fast tanh width unsupported");
    auto *clamped=nir_fmin(&b,nir_fmax(&b,x,nir_imm_float(&b,-16)),nir_imm_float(&b,16));
    auto *t=nir_fexp2(&b,nir_fmul_imm(&b,clamped,2*1.44269504088896340736));
    return nir_fdiv(&b,nir_fadd_imm(&b,t,-1),nir_fadd_imm(&b,t,1));
  },1);
  // precise sin, cos and tan within MSL table 8.1 on Intel (sin and cos 4 ulp, tan 6 ulp). The fast forms keep
  // the hardware fsin / fcos (table 8.2's absolute bound). |x| < pi/4 is its own reduced argument; otherwise a
  // Payne-Hanek reduction in 32-bit integers gives the quadrant and r in [-pi/4, pi/4] for every finite x: with
  // x = m 2^(E-150) (24-bit m), the bits b_i of 2/pi with i <= E-152 only add multiples of 4 to x 2/pi, so a 96-bit
  // window from b_(E-151) times m (120 bits) holds x 2/pi mod 4 to 2^-70: two quadrant bits and a 94-bit fraction,
  // rounded to nearest, normalized to 32 bits and scaled by pi/2 in two floats. cephes sinf / cosf minimax
  // polynomials evaluate r with fused Horner steps; tan is sin / cos, or -cos / sin in odd quadrants, through one
  // Newton step on the reciprocal so the backend's division accuracy does not enter. Emulated in float32 over every
  // positive float against double libm: sin 1.58, cos 1.58, tan 3.75 ulp at most. Signed zeros follow sin and tan
  // being odd; infinity and NaN give NaN.
  auto preciseQuotient = [&](nir_def *num, nir_def *den) {
    nir_def *rc = nir_frcp(&b, den), *q0 = nir_fmul(&b, num, rc);
    return nir_ffma(&b, nir_ffma(&b, nir_fneg(&b, q0), den, num), rc, q0);
  };
  auto trigKernels = [&](nir_def *r, nir_def *&s, nir_def *&c) {   // r within [-pi/4, pi/4]
    nir_def *z = nir_fmul(&b, r, r);
    nir_def *sp = nir_ffma(&b, nir_ffma(&b, nir_imm_float(&b, -1.9515295891e-4f), z, nir_imm_float(&b, 8.3321608736e-3f)), z,
                           nir_imm_float(&b, -1.6666654611e-1f));
    s = nir_ffma(&b, nir_fmul(&b, r, z), sp, r);
    nir_def *cp = nir_ffma(&b, nir_ffma(&b, nir_imm_float(&b, 2.443315711809948e-5f), z, nir_imm_float(&b, -1.388731625493765e-3f)), z,
                           nir_imm_float(&b, 4.166664568298827e-2f));
    c = nir_ffma(&b, nir_fmul(&b, z, z), cp, nir_ffma(&b, z, nir_imm_float(&b, -0.5f), nir_imm_float(&b, 1.0f)));
  };
  auto trigReduce = [&](nir_def *ax, nir_def *&r, nir_def *&quadrant) {   // ax = |x|, finite, at least pi/4
    static const uint32_t twoOverPi[8] = {0, 0xA2F9836E, 0x4E441529, 0xFC2757D1, 0xF534DDC0, 0xDB629599, 0x3C439041, 0xFE5163AB};
    // Bit g of the table (word 0 is padding, so g = (E - 151) + 31) starts the window; E >= 120 below pi/4 is clamped.
    nir_def *g = nir_imax(&b, nir_iadd_imm(&b, nir_ushr_imm(&b, ax, 23), -120), nir_imm_int(&b, 0));
    nir_def *word = nir_ushr_imm(&b, g, 5), *off = nir_iand_imm(&b, g, 31), *back = nir_isub(&b, nir_imm_int(&b, 31), off);
    auto tableWord = [&](unsigned k) {   // twoOverPi[word + k], word in 0..4
      nir_def *v = nir_imm_int(&b, int(twoOverPi[4 + k]));
      for (int w = 3; w >= 0; w--) v = nir_bcsel(&b, nir_ieq_imm(&b, word, w), nir_imm_int(&b, int(twoOverPi[w + k])), v);
      return v;
    };
    nir_def *t0 = tableWord(0), *t1 = tableWord(1), *t2 = tableWord(2), *t3 = tableWord(3);
    auto funnel = [&](nir_def *hi, nir_def *lo) { return nir_ior(&b, nir_ishl(&b, hi, off), nir_ushr(&b, nir_ushr_imm(&b, lo, 1), back)); };
    nir_def *w0 = funnel(t0, t1), *w1 = funnel(t1, t2), *w2 = funnel(t2, t3);
    nir_def *m = nir_ior_imm(&b, nir_iand_imm(&b, ax, 0x7fffff), 0x800000);
    nir_def *p0 = nir_imul(&b, m, w2), *h2 = nir_umul_high(&b, m, w2);
    nir_def *p1 = nir_iadd(&b, h2, nir_imul(&b, m, w1));
    // Bits 64-95 of m * window; the carry out of them is a multiple of 4.
    nir_def *p2 = nir_iadd(&b, nir_iadd(&b, nir_umul_high(&b, m, w1), nir_imul(&b, m, w0)), nir_b2i32(&b, nir_ult(&b, p1, h2)));
    nir_def *hi = nir_ior(&b, nir_ishl_imm(&b, p2, 2), nir_ushr_imm(&b, p1, 30));   // fraction * 2^64
    nir_def *lo = nir_ior(&b, nir_ishl_imm(&b, p1, 2), nir_ushr_imm(&b, p0, 30));
    nir_def *up = nir_ilt_imm(&b, hi, 0);   // fraction >= 1/2: next quadrant, fraction - 1
    quadrant = nir_iand_imm(&b, nir_iadd(&b, nir_ushr_imm(&b, p2, 30), nir_b2i32(&b, up)), 3);
    hi = nir_bcsel(&b, up, nir_iadd(&b, nir_inot(&b, hi), nir_b2i32(&b, nir_ieq_imm(&b, lo, 0))), hi);
    lo = nir_bcsel(&b, up, nir_ineg(&b, lo), lo);
    nir_def *wordShift = nir_ieq_imm(&b, hi, 0);
    hi = nir_bcsel(&b, wordShift, lo, hi);
    lo = nir_bcsel(&b, wordShift, nir_imm_int(&b, 0), lo);
    nir_def *lz = nir_isub(&b, nir_imm_int(&b, 31), nir_ufind_msb(&b, hi));
    nir_def *top = nir_ior(&b, nir_ishl(&b, hi, lz), nir_ushr(&b, nir_ushr_imm(&b, lo, 1), nir_isub(&b, nir_imm_int(&b, 31), lz)));
    nir_def *fa = nir_u2f32(&b, nir_iand_imm(&b, top, 0xffffff00)), *fb = nir_u2f32(&b, nir_iand_imm(&b, top, 0xff));
    nir_def *halfPi = nir_imm_float(&b, 0x1.921fb6p+0f), *halfPiLow = nir_imm_float(&b, -0x1.777a5cp-25f);
    nir_def *ph = nir_fmul(&b, fa, halfPi);
    nir_def *pl = nir_ffma(&b, fb, halfPi, nir_ffma(&b, fa, halfPiLow, nir_ffma(&b, fa, halfPi, nir_fneg(&b, ph))));
    nir_def *scale = nir_ishl_imm(&b, nir_isub(&b, nir_imm_int(&b, 95), nir_iadd(&b, lz, nir_bcsel(&b, wordShift, nir_imm_int(&b, 32), nir_imm_int(&b, 0)))), 23);
    r = nir_fmul(&b, nir_fadd(&b, ph, pl), scale);
    r = nir_bcsel(&b, up, nir_fneg(&b, r), r);
  };
  auto preciseTrig = [&](nir_def *in, int which) {   // 0 sin, 1 cos, 2 tan
    if (in->bit_size != 16 && in->bit_size != 32) die("precise trigonometry width unsupported");
    nir_def *x = in->bit_size == 16 ? nir_f2f32(&b, in) : in;
    nir_def *ix = nir_iand_imm(&b, x, 0x7fffffff), *rr, *rq, *s, *c;
    trigReduce(ix, rr, rq);
    nir_def *small = nir_ult_imm(&b, ix, 0x3f490fdb);   // |x| < pi/4
    nir_def *r = nir_bcsel(&b, small, ix, rr), *q = nir_bcsel(&b, small, nir_imm_int(&b, 0), rq);
    trigKernels(r, s, c);
    auto quad = [&](nir_def *v0, nir_def *v1, nir_def *v2, nir_def *v3) {
      return nir_bcsel(&b, nir_ieq_imm(&b, q, 0), v0, nir_bcsel(&b, nir_ieq_imm(&b, q, 1), v1, nir_bcsel(&b, nir_ieq_imm(&b, q, 2), v2, v3)));
    };
    nir_def *v;
    if (which == 0) v = quad(s, c, nir_fneg(&b, s), nir_fneg(&b, c));
    else if (which == 1) v = quad(c, nir_fneg(&b, s), nir_fneg(&b, c), s);
    else {
      nir_def *odd = nir_ieq_imm(&b, nir_iand_imm(&b, q, 1), 1);
      v = preciseQuotient(nir_bcsel(&b, odd, nir_fneg(&b, c), s), nir_bcsel(&b, odd, s, c));
    }
    if (which != 1) {
      v = nir_ixor(&b, v, nir_iand_imm(&b, x, 0x80000000u));
      // Below 2^-12 sin x and tan x round to x; selecting x keeps a subnormal x where the backend flushes arithmetic.
      v = nir_bcsel(&b, nir_ult_imm(&b, ix, 0x39800000), x, v);
    }
    v = nir_bcsel(&b, nir_uge_imm(&b, ix, 0x7f800000), nir_imm_float(&b, NAN), v);
    return in->bit_size == 16 ? nir_f2f16_rtne(&b, v) : v;
  };
  if (base("fast_sin")) return perComp([&](auto p) { return nir_fsin(&b, p(0)); }, 1);
  if (base("fast_cos")) return perComp([&](auto p) { return nir_fcos(&b, p(0)); }, 1);
  if (base("sin")) return perComp([&](auto p) { return preciseTrig(p(0), 0); }, 1);
  if (base("cos")) return perComp([&](auto p) { return preciseTrig(p(0), 1); }, 1);
  // sincos(x, cos) returns sin(x) and stores cos(x) through the pointer (MSL 6.5), as the SPIR-V route's
  // GLSL.std.450 Sin, Cos and a store; the precise form takes the precise sin and cos above.
  if (base("sincos") || base("fast_sincos")) {
    const bool fast = base("fast_sincos");
    std::vector<nir_def *> x = A(0), sine, cosine;
    for (nir_def *c : x) {
      sine.push_back(fast ? nir_fsin(&b, c) : preciseTrig(c, 0));
      cosine.push_back(fast ? nir_fcos(&b, c) : preciseTrig(c, 1));
    }
    unsigned idx = 0;
    storeScalars(ptr(argOperand(CI, 1)), RT, cosine, idx, 0, DL.getABITypeAlign(RT->getScalarType()).value());
    return sine;
  }
  if (base("sign") || base("fast_sign")) return perComp([&](auto p) {
    auto *x=p(0);unsigned bits=x->bit_size;
    // Bit classification keeps signed zero and canonicalizes either NaN sign
    // without backend fsign transformations changing the strict AIR contract.
    auto *mask=nir_imm_intN_t(&b,bits==16?0x8000:0x80000000u,bits);
    auto *magnitude=nir_iand(&b,x,nir_inot(&b,mask));
    auto *zero=nir_imm_intN_t(&b,0,bits);
    auto *unit=nir_ior(&b,nir_iand(&b,x,mask),nir_imm_intN_t(&b,bits==16?0x3c00:0x3f800000,bits));
    auto *value=nir_bcsel(&b,nir_ieq(&b,magnitude,zero),x,unit);
    return nir_bcsel(&b,nir_ult(&b,nir_imm_intN_t(&b,bits==16?0x7c00:0x7f800000,bits),magnitude),zero,value);
  },1);
  // Derivatives of 16-bit values are taken at 32 bits and narrowed: ir3 emits dsx / dsy as f32 (Mesa sets their
  // cat5 type to TYPE_F32), and on the X2-90 the half-register form returns derivatives tens of times too large
  // (A16 v101: Liquid Glass's fwidth(half) lost its shape mask; docs/USERSPACE-GRAPHICS-20261019.md).
  auto wide = [&](nir_def *x) { return x->bit_size == 16 ? nir_f2f32(&b, x) : x; };
  auto narrow = [&](nir_def *x, nir_def *r) { return x->bit_size == 16 ? nir_f2f16(&b, r) : r; };
  // Metal derivatives are evaluated per quad row/column. Generic NIR derivatives
  // may become coarse on ANV and change nonlinear fwidth edge coverage.
  UN("dfdx", narrow(x, nir_ddx_fine(&b, wide(x)))) UN("dfdy", narrow(x, nir_ddy_fine(&b, wide(x))))
  UN("fwidth", narrow(x, nir_fadd(&b, nir_fabs(&b, nir_ddx_fine(&b, wide(x))), nir_fabs(&b, nir_ddy_fine(&b, wide(x))))))
  BIN("fmax", nir_fmax(&b, x, y)) BIN("fmin", nir_fmin(&b, x, y))
  if(base("pow")) return perComp([&](auto p) {
    auto *x=p(0),*y=p(1);bool half=x->bit_size==16;
    if(x->bit_size!=16 && x->bit_size!=32)die("strict power width unsupported");
    if(half){x=nir_f2f32(&b,x);y=nir_f2f32(&b,y);}
    auto *zero=nir_imm_float(&b,0),*one=nir_imm_float(&b,1);
    auto *inf=nir_imm_int(&b,0x7f800000),*nan=nir_imm_int(&b,0x7fc00000);
    auto *ax=nir_iand_imm(&b,x,0x7fffffff),*ay=nir_iand_imm(&b,y,0x7fffffff);
    auto *negative=nir_ilt_imm(&b,x,0),*negativeY=nir_ilt_imm(&b,y,0);
    auto *finiteY=nir_ult(&b,ay,inf);
    auto *integer=nir_feq(&b,y,nir_ftrunc(&b,y));
    auto *halfY=nir_fmul_imm(&b,y,0.5);
    auto *odd=nir_iand(&b,nir_iand(&b,finiteY,integer),nir_fneu(&b,halfY,nir_ftrunc(&b,halfY)));
    auto *signedResult=nir_iand(&b,negative,odd);
    auto sign=[&](nir_def *value){return nir_bcsel(&b,signedResult,nir_fneg(&b,value),value);};
    // Backend fpow lowers through log2, so evaluate the magnitude separately.
    // Keep half intermediates at float precision and round the result once.
    auto *result=sign(nir_fpow(&b,ax,y));
    result=nir_bcsel(&b,nir_ieq_imm(&b,ax,0),sign(nir_bcsel(&b,negativeY,inf,zero)),result);
    result=nir_bcsel(&b,nir_ieq(&b,ax,inf),sign(nir_bcsel(&b,negativeY,zero,inf)),result);
    auto *infiniteExponent=nir_bcsel(&b,nir_ixor(&b,nir_flt(&b,one,ax),negativeY),inf,zero);
    infiniteExponent=nir_bcsel(&b,nir_feq(&b,ax,one),one,infiniteExponent);
    result=nir_bcsel(&b,nir_ieq(&b,ay,inf),infiniteExponent,result);
    auto *negativeFinite=nir_iand(&b,negative,nir_iand(&b,nir_ine_imm(&b,ax,0),nir_ult(&b,ax,inf)));
    auto *invalid=nir_iand(&b,negativeFinite,nir_iand(&b,finiteY,nir_inot(&b,integer)));
    auto *isNan=nir_ior(&b,nir_ult(&b,inf,ax),nir_ult(&b,inf,ay));
    result=nir_bcsel(&b,nir_ior(&b,invalid,isNan),nan,result);
    // pow(NaN,0) and pow(1,NaN) retain the identity result.
    result=nir_bcsel(&b,nir_ior(&b,nir_ieq_imm(&b,ay,0),nir_ieq_imm(&b,x,0x3f800000)),one,result);
    return half?nir_f2f16_rtne(&b,result):result;
  },2);
  auto atan2Float=[&](nir_def *y,nir_def *x) {
    // Mesa's generic atan polynomial misses MSL's fast atan accuracy. Reduce
    // to |t| <= tan(pi/8), then use the alternating degree-21 series with
    // fused Horner steps; its truncation error is below 8e-11 on this interval.
    auto *ax=nir_fabs(&b,x),*ay=nir_fabs(&b,y);
    auto *swap=nir_flt(&b,ax,ay);
    auto *r=nir_fdiv(&b,nir_fmin(&b,ax,ay),nir_fmax(&b,ax,ay));
    auto *reduce=nir_flt(&b,nir_imm_float(&b,0.4142135623730951),r);
    auto *t=nir_bcsel(&b,reduce,nir_fdiv(&b,nir_fadd_imm(&b,r,-1),nir_fadd_imm(&b,r,1)),r);
    auto *square=nir_fmul(&b,t,t),*poly=nir_imm_float(&b,1.0/21.0);
    for(int n=9;n>=0;n--)poly=nir_ffma(&b,poly,square,nir_imm_float(&b,(n&1?-1.0:1.0)/(2*n+1)));
    auto *angle=nir_fmul(&b,t,poly);
    angle=nir_bcsel(&b,reduce,nir_fadd_imm(&b,angle,0.7853981633974483),angle);
    angle=nir_bcsel(&b,swap,nir_fsub(&b,nir_imm_float(&b,1.5707963267948966),angle),angle);
    angle=nir_bcsel(&b,nir_flt_imm(&b,x,0),nir_fsub(&b,nir_imm_float(&b,3.141592653589793),angle),angle);
    return nir_ixor(&b,angle,nir_iand_imm(&b,y,0x80000000));
  };
  if(base("fast_atan2")) return perComp([&](auto p) {
    auto *y=p(0),*x=p(1);
    if(x->bit_size!=32)return nir_atan2(&b,y,x);
    return atan2Float(y,x);
  },2);
  // Inverse trigonometry, precise and fast (MSL tables 8.1/8.2: acos and asin within 4 ulp precise and 5 ulp fast on
  // [-1, 1], atan within 5 ulp), in float with one final rounding for half. No division, so the backend's division
  // accuracy does not enter: |x| <= 0.5 takes the asin Taylor series (truncation below 4e-9 at 0.5, degree 21, fused
  // Horner); |x| > 0.5 reduces through asin|x| = pi/2 - 2 asin s, acos x = 2 asin s (x > 0) or pi - 2 asin s (x < 0),
  // s = sqrt((1 - |x|) / 2), 1 - |x| exact by Sterbenz; pi and pi/2 carry a low part. Emulated in float32 against an
  // 80-bit reference: asin 1.82 ulp, acos 1.25 ulp at most. atan is atan2(x, 1) through the reduced series above.
  // |x| > 1 and NaN give NaN.
  auto asinSmall=[&](nir_def *x) {
    auto *z=nir_fmul(&b,x,x);
    double c=1;
    std::vector<double> coef;
    for(int k=0;k<=10;k++){coef.push_back(c/(2*k+1));c*=(2.0*k+1)/(2.0*k+2);}
    auto *poly=nir_imm_float(&b,coef[10]);
    for(int k=9;k>=1;k--)poly=nir_ffma(&b,poly,z,nir_imm_float(&b,coef[k]));
    return nir_ffma(&b,nir_fmul(&b,x,z),poly,x);
  };
  auto inverseTrig=[&](nir_def *x,bool cosine) {
    auto *ax=nir_fabs(&b,x),*big=nir_flt(&b,nir_imm_float(&b,0.5),ax);
    auto *root=nir_fsqrt(&b,nir_fmul_imm(&b,nir_fsub(&b,nir_imm_float(&b,1),ax),0.5));
    auto *a=asinSmall(nir_bcsel(&b,big,root,x)),*twice=nir_fmul_imm(&b,a,2);
    const float halfPi=1.5707963267948966f,pi=3.141592653589793f;
    auto *halfPiLow=nir_imm_float(&b,float(1.5707963267948966-double(halfPi))),*piLow=nir_imm_float(&b,float(3.141592653589793-double(pi)));
    nir_def *result;
    if(cosine) {
      auto *outer=nir_bcsel(&b,nir_flt_imm(&b,x,0),nir_fadd(&b,nir_fsub(&b,nir_imm_float(&b,pi),twice),piLow),twice);
      result=nir_bcsel(&b,big,outer,nir_fadd(&b,nir_fsub(&b,nir_imm_float(&b,halfPi),a),halfPiLow));
    } else {
      auto *outer=nir_fadd(&b,nir_fsub(&b,nir_imm_float(&b,halfPi),twice),halfPiLow);
      result=nir_bcsel(&b,big,nir_ior(&b,outer,nir_iand_imm(&b,x,0x80000000)),a);
    }
    return nir_bcsel(&b,nir_ior(&b,nir_flt(&b,nir_imm_float(&b,1),ax),nir_fneu(&b,x,x)),nir_imm_float(&b,NAN),result);
  };
  if(base("acos") || base("fast_acos") || base("asin") || base("fast_asin") || base("atan") || base("fast_atan"))
    return perComp([&](auto p) {
      auto *x=p(0);bool half=x->bit_size==16;
      if(x->bit_size!=16 && x->bit_size!=32)die("inverse trigonometry width unsupported");
      if(half)x=nir_f2f32(&b,x);
      nir_def *value;
      if(base("atan") || base("fast_atan"))
        value=nir_bcsel(&b,nir_fneu(&b,x,x),x,atan2Float(x,nir_imm_float(&b,1)));
      else value=inverseTrig(x,base("acos") || base("fast_acos"));
      return half?nir_f2f16_rtne(&b,value):value;
    },1);
  // round: half-way cases away from zero; x - trunc(x) is exact.
  UN("round", nir_bcsel(&b, nir_fge_imm(&b, nir_fabs(&b, nir_fsub(&b, x, nir_ftrunc(&b, x))), 0.5),
                        nir_fadd(&b, nir_ftrunc(&b, x), nir_fsign(&b, x)), nir_ftrunc(&b, x)))
  if (base("fmedian3") || base("fast_fmedian3")) return perComp([&](auto p) {
    return nir_fmax(&b, nir_fmin(&b, p(0), p(1)), nir_fmin(&b, nir_fmax(&b, p(0), p(1)), p(2)));
  }, 3);
  if (base("ldexp") || base("fast_ldexp")) {
    std::vector<nir_def *> x = A(0), e = A(1), r;
    for (unsigned c = 0; c < x.size(); c++) r.push_back(nir_ldexp(&b, x[c], nir_i2i32(&b, e.size() == 1 ? e[0] : e[c])));
    return r;
  }
  BIN("pow", nir_fpow(&b, x, y)) BIN("powr", nir_fpow(&b, x, y)) BIN("atan2", nir_atan2(&b, x, y))
  if (base("fmax3")) return perComp([&](auto p) {
    // Strict Metal fmax3 is fmax(x,fmax(y,z)); retain the numeric operand
    // when only one input is NaN. Generic half fmax loses this on llvmpipe.
    auto maximum = [&](nir_def *x,nir_def *y) {
      auto isNaN = [&](nir_def *v) {
        unsigned mask=v->bit_size==16?0x7fff:0x7fffffff;
        unsigned infinity=v->bit_size==16?0x7c00:0x7f800000;
        return nir_ult(&b,nir_imm_intN_t(&b,infinity,v->bit_size),nir_iand_imm(&b,v,mask));
      };
      auto *numeric=nir_bcsel(&b,nir_flt(&b,x,y),y,x);
      return nir_bcsel(&b,isNaN(x),y,nir_bcsel(&b,isNaN(y),x,numeric));
    };
    return maximum(p(0),maximum(p(1),p(2)));
  }, 3);
  if (base("fast_fmax3")) return perComp([&](auto p) { return nir_fmax(&b, p(0), nir_fmax(&b, p(1), p(2))); }, 3);
  if (base("fmin3") || base("fast_fmin3")) return perComp([&](auto p) { return nir_fmin(&b, p(0), nir_fmin(&b, p(1), p(2))); }, 3);
  // air.clamp.s.* / air.clamp.u.* (integer clamp) also start with "air.clamp.": they must not reach the
  // float clamp.  Fix round 6 (A16 run 2, probe_ubo_lo / probe_ubo_hi): `clamp(int(x) / 6, 0, 15)`
  // compiled to max.f / min.f on the integer's bits; 1..15 are fp32 denormals, which Adreno flushes
  // (Turnip: shaderDenormFlushToZeroFloat32), so every band selected slot 0.
  if (!starts("air.clamp.s.") && !starts("air.clamp.u.") && (base("clamp") || base("fast_clamp")))
    return perComp([&](auto p) { return nir_fmin(&b, nir_fmax(&b, p(0), p(1)), p(2)); }, 3);
  if (base("mix")) {
    // AIR carries contraction permission on the call. Keep separate rounding for a strict mix.
    bool fuse = opt && opt->fpContract && CI->getFastMathFlags().allowContract() && RT->getScalarType()->isFloatTy();
    return perComp([&](auto p) {
      nir_def *x = p(0), *delta = nir_fsub(&b, p(1), x);
      return fuse ? nir_ffma(&b, delta, p(2), x) : nir_fadd(&b, x, nir_fmul(&b, delta, p(2)));
    }, 3);
  }
  if (base("fma")) return perComp([&](auto p) { return nir_ffma(&b, p(0), p(1), p(2)); }, 3);
  if (starts("air.max.s.")) return perComp([&](auto p) { return nir_imax(&b, p(0), p(1)); }, 2);
  if (starts("air.max.u.")) return perComp([&](auto p) { return nir_umax(&b, p(0), p(1)); }, 2);
  if (starts("air.min.s.")) return perComp([&](auto p) { return nir_imin(&b, p(0), p(1)); }, 2);
  if (starts("air.min.u.")) return perComp([&](auto p) { return nir_umin(&b, p(0), p(1)); }, 2);
  if (starts("air.abs.s.")) return perComp([&](auto p) { return nir_iabs(&b, p(0)); }, 1);
  if (starts("air.clamp.s.")) return perComp([&](auto p) { return nir_imin(&b, nir_imax(&b, p(0), p(1)), p(2)); }, 3);
  if (starts("air.clamp.u.")) return perComp([&](auto p) { return nir_umin(&b, nir_umax(&b, p(0), p(1)), p(2)); }, 3);
  if (base("dot") || base("fast_dot")) return {nir_fdot(&b, vec(A(0)), vec(A(1)))};
  if (base("normalize") || base("fast_normalize")) { nir_def *v = vec(A(0)); return split(nir_fmul(&b, v, nir_frsq(&b, nir_fdot(&b, v, v)))); }
  if (base("length") || base("fast_length")) { nir_def *v = vec(A(0)); return {nir_fsqrt(&b, nir_fdot(&b, v, v))}; }
  if (starts("air.any.")) { auto v = A(0); nir_def *r = v[0]; for (unsigned i = 1; i < v.size(); i++) r = nir_ior(&b, r, v[i]); return {r}; }
  if (starts("air.all.")) { auto v = A(0); nir_def *r = v[0]; for (unsigned i = 1; i < v.size(); i++) r = nir_iand(&b, r, v[i]); return {r}; }
  if (starts("air.normalize_function_constant_predicate")) return {nir_b2iN(&b, nir_ine_imm(&b, A1(0), 0), bits(RT))};
  // MSL pack_*_to_{u,s}norm{4x8,2x16} / unpack_*. The SPIR-V route emits GLSL.std.450 Pack*/Unpack* (after
  // FConvert of a half operand), which Mesa turns into nir_op_{un,}pack_*; the unpacks are those opcodes here too.
  // The packs are written out as nir_opt_algebraic's lower_pack_* rules lower those opcodes (brw sets every
  // lower_pack_*; llvmpipe has no pack opcode): the operand clamped to [0,1] or [-1,1], times 2^n-1 or 2^(n-1)-1 in
  // float, rounded to nearest even, each lane masked to n bits. The sRGB forms (*.unorm4x8.srgb.*) are not these.
  if (!starts("air.pack.unorm4x8.srgb") && !starts("air.unpack.unorm4x8.srgb")) {
    struct pk { const char *name; nir_def *(*unpack)(nir_builder *, nir_def *); unsigned n, bits; bool snorm; };
    static const pk forms[] = {{"unorm4x8.", nir_unpack_unorm_4x8, 4, 8, false}, {"snorm4x8.", nir_unpack_snorm_4x8, 4, 8, true},
                               {"unorm2x16.", nir_unpack_unorm_2x16, 2, 16, false}, {"snorm2x16.", nir_unpack_snorm_2x16, 2, 16, true}};
    for (const pk &f : forms) {
      if (starts((std::string("air.unpack.") + f.name).c_str())) return coerce(split(f.unpack(&b, A1(0))), RT);
      if (!starts((std::string("air.pack.") + f.name).c_str())) continue;
      auto v = A(0); if (v.size() != f.n) die(nm + ": operand width");
      const float scale = float((1u << (f.snorm ? f.bits - 1 : f.bits)) - 1);
      nir_def *packed = nir_imm_int(&b, 0);
      for (unsigned c = 0; c < f.n; c++) {
        nir_def *x = nir_f2f32(&b, v[c]);
        x = f.snorm ? nir_fmin(&b, nir_imm_float(&b, 1.0f), nir_fmax(&b, nir_imm_float(&b, -1.0f), x)) : nir_fsat(&b, x);
        x = nir_fround_even(&b, nir_fmul_imm(&b, x, scale));
        nir_def *q = nir_iand_imm(&b, f.snorm ? nir_f2i32(&b, x) : nir_f2u32(&b, x), (1u << f.bits) - 1);
        packed = nir_ior(&b, packed, nir_ishl_imm(&b, q, c * f.bits));
      }
      return {packed};
    }
  }
  if (nm == "air.pack.unorm.rgb565.v3f16" || nm == "air.pack.unorm.rgb565.v3f32") {
    // Measured on Apple's GPU (pack_half_to_unorm565): x in bits 0-4, y in 5-10, z in 11-15; each component is
    // saturated, scaled by 31/63/31 and rounded to nearest even, in float for half operands.
    auto v = A(0); if (v.size() != 3) die(nm + ": operand width");
    static const unsigned scale[] = {31, 63, 31}, shift[] = {0, 5, 11};
    nir_def *packed = nir_imm_int(&b, 0);
    for (unsigned c = 0; c < 3; c++) {
      auto *x = nir_fround_even(&b, nir_fmul_imm(&b, nir_fsat(&b, nir_f2f32(&b, v[c])), scale[c]));
      packed = nir_ior(&b, packed, nir_ishl_imm(&b, nir_f2u32(&b, x), shift[c]));
    }
    return {nir_u2u16(&b, packed)};
  }
  if (starts("air.convert.")) {
    // air.convert.<dk>.<dty>.<sk>.<sty>
    SmallVector<StringRef, 6> parts; StringRef(nm).split(parts, '.');
    char dk = parts[2][0], sk = parts[4][0];
    Type *DE = RT->getScalarType(); unsigned db = bits(DE);
    return perComp([&](auto p) -> nir_def * {
      nir_def *x = p(0);
      if (x->bit_size == 1) return dk == 'f' ? nir_b2fN(&b, x, db) : nir_b2iN(&b, x, db);
      if (dk == 'f') {
        if (sk == 'f') return db == 16 ? nir_f2f16_rtne(&b, x) : nir_f2fN(&b, x, db);
        return sk == 's' ? nir_i2fN(&b, x, db) : nir_u2fN(&b, x, db);
      }
      if (db == 1) return sk == 'f' ? nir_fneu_imm(&b, x, 0.0) : nir_ine_imm(&b, x, 0);
      // float -> char / short: through f2i32 (verify6 must-fix 4): Metal truncates toward zero, so
      // char(-128.5) == -128; NIR's f2i8 / f2i16 constant folding calls it poison (source below the
      // minimum before truncation).  No corpus function converts float to a signed 8/16-bit type.
      if (dk == 's' && sk == 'f') return db < 32 ? nir_i2iN(&b, nir_f2i32(&b, x), db) : nir_f2iN(&b, x, db);
      if (dk == 'u' && sk == 'f') return nir_f2uN(&b, x, db);
      // integer -> integer: the SOURCE signedness picks the extension (C semantics; fix round 6)
      return sk == 's' ? nir_i2iN(&b, x, db) : nir_u2uN(&b, x, db);
    }, 1);
  }
  if (starts("air.discard_fragment")) { nir_demote(&b); return {}; }
  if (starts("air.wg.barrier") || starts("air.simdgroup.barrier")) {
    unsigned flags = cast<ConstantInt>(argOperand(CI, 0))->getZExtValue();   // mem_flags: 1 device, 2 threadgroup, 4 texture (INFERRED)
    _nir_barrier_indices ix = {};
    ix.execution_scope = starts("air.wg.") ? SCOPE_WORKGROUP : SCOPE_SUBGROUP; ix.memory_scope = SCOPE_WORKGROUP;
    ix.memory_semantics = NIR_MEMORY_ACQ_REL;
    ix.memory_modes = (nir_variable_mode)((flags & 2 ? nir_var_mem_shared : 0) | (flags & 1 ? nir_var_mem_global : 0) | (flags & 8 ? nir_var_mem_shared | nir_var_image : 0) | (flags & 4 ? nir_var_image : 0));
    _nir_build_barrier(&b, ix); return {};
  }
  if (starts("air.get_simdgroup_size")) return coerce({nir_load_subgroup_size(&b)}, RT);
  if (starts("air.quad_shuffle_xor.")) {
    // Fragment quad neighbors include helper invocations. Generic subgroup
    // shuffle does not carry that contract (and may have subgroup size one).
    nir_def *mask = nir_u2u32(&b, A1(1)); std::vector<nir_def *> r;
    for (nir_def *x : A(0)) {
      nir_def *value = nir_bcsel(&b, nir_ieq_imm(&b, mask, 1), nir_quad_swap_horizontal(&b, x), x);
      value = nir_bcsel(&b, nir_ieq_imm(&b, mask, 2), nir_quad_swap_vertical(&b, x), value);
      value = nir_bcsel(&b, nir_ieq_imm(&b, mask, 3), nir_quad_swap_diagonal(&b, x), value);
      r.push_back(value);
    }
    return r;
  }
  if (starts("air.simd_shuffle_xor.")) {
    nir_def *m = nir_u2u32(&b, A1(1)); std::vector<nir_def *> r;
    for (nir_def *x : A(0)) r.push_back(nir_shuffle_xor(&b, x, m)); return r;
  }
  if (starts("air.simd_shuffle.") || starts("air.quad_shuffle.")) {
    nir_def *lane = nir_u2u32(&b, A1(1)); std::vector<nir_def *> r;
    if (starts("air.quad_shuffle.")) lane = nir_ior(&b, nir_iand_imm(&b, nir_load_subgroup_invocation(&b), ~3u), lane);
    for (nir_def *x : A(0)) r.push_back(nir_shuffle(&b, x, lane)); return r;
  }
  if (starts("air.simd_shuffle_and_fill_down.")) {   // (data, filling, delta, modulo)
    nir_def *lane = nir_load_subgroup_invocation(&b), *delta = nir_u2u32(&b, A1(2)), *mod = nir_u2u32(&b, A1(3));
    nir_def *inWin = nir_umod(&b, lane, mod), *src = nir_iadd(&b, lane, delta);
    nir_def *fromData = nir_ult(&b, nir_iadd(&b, inWin, delta), mod);
    nir_def *fillLane = nir_isub(&b, src, mod);
    std::vector<nir_def *> d = A(0), f = A(1), r;
    for (unsigned i = 0; i < d.size(); i++) r.push_back(nir_bcsel(&b, fromData, nir_shuffle(&b, d[i], src), nir_shuffle(&b, f[i], fillLane)));
    return r;
  }
  // uniform<T> (make_uniform) asserts that its value is the same in every thread; the result only feeds llvm.assume,
  // which the translator drops. The SPIR-V route lowers it to true as well (integer_simd.rs lower_simd_op).
  if (starts("air.is_uniform.")) {
    if (!RT->isIntegerTy(1)) die(nm + " result is not bool");
    return {nir_imm_true(&b)};
  }
  // air.reverse_bits.* is MSL reverse_bits: NIR's bitfield_reverse unop (GLSL bitfieldReverse; ANV's backend lowers it
  // without a helper) on 32 bits. A narrower operand is reversed at 32 bits and shifted down; a 64-bit one reverses
  // each half and swaps them, so no backend sees a bitfield_reverse of another width.
  if (base("reverse_bits")) return perComp([&](auto p) {
    auto *x = p(0);unsigned w=x->bit_size;
    if (w == 32) return nir_bitfield_reverse(&b, x);
    if (w == 64) return nir_pack_64_2x32_split(&b, nir_bitfield_reverse(&b, nir_unpack_64_2x32_split_y(&b, x)),
                                               nir_bitfield_reverse(&b, nir_unpack_64_2x32_split_x(&b, x)));
    return nir_u2uN(&b, nir_ushr_imm(&b, nir_bitfield_reverse(&b, nir_u2u32(&b, x)), 32 - w), w);
  }, 1);
  // ---- the rest of the MSL common, integer and math functions (MSL 6.3, 6.4, 6.6) ----
  // Every air.* name metal_stdlib emits for these functions, in both math modes, is lowered here; geometric and
  // relational functions (cross, distance, reflect, isnan, select, ...) are inline IR in metal_stdlib, not calls.
  // A half operand is evaluated in float and rounded once, as the composite half transcendentals above.
  auto viaFloat = [&](nir_def *x, const char *what, auto fn) -> nir_def * {
    if (x->bit_size != 16 && x->bit_size != 32) die(std::string(what) + " width unsupported");
    bool half = x->bit_size == 16;
    nir_def *v = fn(half ? nir_f2f32(&b, x) : x);
    return half ? nir_f2f16_rtne(&b, v) : v;
  };
  auto viaFloat2 = [&](nir_def *x, nir_def *y, const char *what, auto fn) -> nir_def * {
    if (x->bit_size != 16 && x->bit_size != 32) die(std::string(what) + " width unsupported");
    bool half = x->bit_size == 16;
    nir_def *v = half ? fn(nir_f2f32(&b, x), nir_f2f32(&b, y)) : fn(x, y);
    return half ? nir_f2f16_rtne(&b, v) : v;
  };
  // tan: MSL table 8.2 defines fast tan as sin(x) * (1.0 / cos(x)) through the hardware fsin and fcos; precise tan is
  // the reduction above (table 8.1: 6 ulp on Intel).
  if (base("tan")) return perComp([&](auto p) { return preciseTrig(p(0), 2); }, 1);
  if (base("fast_tan")) return perComp([&](auto p) {
    return viaFloat(p(0), "fast tan", [&](nir_def *x) { return nir_fmul(&b, nir_fsin(&b, x), nir_frcp(&b, nir_fcos(&b, x))); });
  }, 1);
  // Hyperbolic functions: Mesa vtn_glsl450.c GLSLstd450Sinh/Cosh/Asinh/Acosh/Atanh, which are also MSL table 8.2's
  // fast definitions (asinh with Mesa's sign(x) * log(|x| + ...) form, which keeps negative x from cancelling);
  // precise tanh is Mesa's nir_tanh_emulated (GLSLstd450Tanh without a native tanh).
  auto fexp = [&](nir_def *x) { return nir_fexp2(&b, nir_fmul_imm(&b, x, 1.44269504088896340736)); };
  auto flog = [&](nir_def *x) { return nir_fmul_imm(&b, nir_flog2(&b, x), 0.69314718055994530942); };
  if (base("sinh") || base("fast_sinh")) return perComp([&](auto p) {
    return viaFloat(p(0), "sinh", [&](nir_def *x) { return nir_fmul_imm(&b, nir_fsub(&b, fexp(x), fexp(nir_fneg(&b, x))), 0.5); });
  }, 1);
  if (base("cosh") || base("fast_cosh")) return perComp([&](auto p) {
    return viaFloat(p(0), "cosh", [&](nir_def *x) { return nir_fmul_imm(&b, nir_fadd(&b, fexp(x), fexp(nir_fneg(&b, x))), 0.5); });
  }, 1);
  if (base("tanh")) return perComp([&](auto p) {
    return viaFloat(p(0), "tanh", [&](nir_def *x) { return nir_tanh_emulated(&b, x); });
  }, 1);
  if (base("asinh") || base("fast_asinh")) return perComp([&](auto p) {
    return viaFloat(p(0), "asinh", [&](nir_def *x) {
      return nir_fmul(&b, nir_fsign(&b, x), flog(nir_fadd(&b, nir_fabs(&b, x), nir_fsqrt(&b, nir_ffma_weak_imm2(&b, x, x, 1.0)))));
    });
  }, 1);
  if (base("acosh") || base("fast_acosh")) return perComp([&](auto p) {
    return viaFloat(p(0), "acosh", [&](nir_def *x) { return flog(nir_fadd(&b, x, nir_fsqrt(&b, nir_ffma_weak_imm2(&b, x, x, -1.0)))); });
  }, 1);
  if (base("atanh") || base("fast_atanh")) return perComp([&](auto p) {
    return viaFloat(p(0), "atanh", [&](nir_def *x) {
      return nir_fmul_imm(&b, flog(nir_fdiv(&b, nir_fadd_imm(&b, x, 1.0), nir_fsub_imm(&b, 1.0, x))), 0.5);
    });
  }, 1);
  // exp10 and log10: Mesa vtn_opencl.c Native_exp10 / Native_log10, which are MSL table 8.2's fast definitions.
  if (base("exp10") || base("fast_exp10")) return perComp([&](auto p) {
    return viaFloat(p(0), "exp10", [&](nir_def *x) { return nir_fexp2(&b, nir_fmul_imm(&b, x, 3.32192809488736234787)); });
  }, 1);
  if (base("log10") || base("fast_log10")) return perComp([&](auto p) {
    return viaFloat(p(0), "log10", [&](nir_def *x) { return nir_fmul_imm(&b, nir_flog2(&b, x), 0.30102999566398119521); });
  }, 1);
  // sinpi, cospi, tanpi: Mesa leaves these to libclc, so the reduction is the SPIR-V route's
  // (lower_metal_pi_scaled_sin_cos): r = x - 2 round(x / 2) in [-1, 1] and q = round(2r) are exact, t = r - q / 2 is
  // in [-1/4, 1/4], and sin / cos of pi t pick the quadrant. Signed zeros follow Mesa's vtn_opencl.c fix-ups: a zero
  // sinpi has the sign of x, cospi never returns -0, tanpi of an integer n is copysign(0, n) (even) or
  // copysign(0, -n) (odd). Infinity and NaN give NaN through r.
  // The precise forms take pi t in two floats, rounded once, and the precise kernels; tan's quotient then
  // takes the Newton step, except at a zero cosine (+-inf).
  auto piScaled = [&](nir_def *x, int which, bool precise) {   // 0 sin, 1 cos, 2 tan
    auto *r = nir_fsub(&b, x, nir_fmul_imm(&b, nir_fround_even(&b, nir_fmul_imm(&b, x, 0.5)), 2.0));
    auto *q = nir_fround_even(&b, nir_fmul_imm(&b, r, 2.0));
    auto *turn = nir_fsub(&b, r, nir_fmul_imm(&b, q, 0.5));
    nir_def *s, *c;
    if (precise) {
      auto *piHigh = nir_imm_float(&b, 0x1.921fb6p+1f), *piLow = nir_imm_float(&b, -0x1.777a5cp-24f);
      auto *high = nir_fmul(&b, turn, piHigh);
      trigKernels(nir_fadd(&b, high, nir_ffma(&b, turn, piLow, nir_ffma(&b, turn, piHigh, nir_fneg(&b, high)))), s, c);
      // At t = +-1/4 the two kernels round sqrt(1/2) apart; one value keeps tanpi(n + 1/4) at exactly +-1.
      c = nir_bcsel(&b, nir_feq_imm(&b, nir_fabs(&b, turn), 0.25), nir_fabs(&b, s), c);
    } else {
      auto *angle = nir_fmul_imm(&b, turn, 3.14159265358979323846);
      s = nir_fsin(&b, angle); c = nir_fcos(&b, angle);
    }
    auto pick = [&](nir_def *q0, nir_def *q1, nir_def *qm1, nir_def *q2) {
      return nir_bcsel(&b, nir_feq_imm(&b, q, 0), q0, nir_bcsel(&b, nir_feq_imm(&b, q, 1), q1,
                       nir_bcsel(&b, nir_feq_imm(&b, q, -1), qm1, q2)));
    };
    auto *sine = pick(s, c, nir_fneg(&b, c), nir_fneg(&b, s));
    auto *cosine = pick(c, nir_fneg(&b, s), s, nir_fneg(&b, c));
    // A select rather than Mesa's fadd(+0.0), which algebraic passes may drop; tanpi(n + 1/2) then is +inf for an
    // even n and -inf for an odd one.
    cosine = nir_bcsel(&b, nir_feq_imm(&b, cosine, 0), nir_imm_float(&b, 0.0), cosine);
    if (which == 0) return nir_bcsel(&b, nir_feq_imm(&b, sine, 0), nir_copysign(&b, sine, x), sine);
    if (which == 1) return cosine;
    auto *t = precise ? nir_bcsel(&b, nir_feq_imm(&b, cosine, 0), nir_fdiv(&b, sine, cosine), preciseQuotient(sine, cosine))
                      : nir_fdiv(&b, sine, cosine);
    // r is +-0 for an even integer and +-1 for an odd one.
    auto *ar = nir_fabs(&b, r);
    t = nir_bcsel(&b, nir_feq_imm(&b, ar, 1), nir_copysign(&b, t, nir_fneg(&b, x)), t);
    return nir_bcsel(&b, nir_feq_imm(&b, ar, 0), nir_copysign(&b, t, x), t);
  };
  for (int which = 0; which < 3; which++) {
    const char *name = which == 0 ? "sinpi" : which == 1 ? "cospi" : "tanpi";
    const bool fast = base(std::string("fast_") + name);
    if (fast || base(name))
      return perComp([&](auto p) { return viaFloat(p(0), name, [&](nir_def *x) { return piScaled(x, which, !fast); }); }, 1);
  }
  // fmod: the SPIR-V route's x - y * trunc(x / y) (float_imageblock.rs); MSL table 8.2 leaves fast fmod undefined.
  if (base("fast_fmod")) return perComp([&](auto p) {
    return viaFloat2(p(0), p(1), "fast fmod", [&](nir_def *x, nir_def *y) {
      return nir_fsub(&b, x, nir_fmul(&b, y, nir_ftrunc(&b, nir_fdiv(&b, x, y))));
    });
  }, 2);
  // precise fmod (table 8.1: 0 ulp) is exact for every finite x and nonzero y, as C's fmod. |x| = mx 2^(ex-150)
  // and |y| = my 2^(ey-150) with 24-bit mantissas normalized to [2^23, 2^24) (subnormals by their leading bit, so ex
  // and ey may go below 1); |x| mod |y| = 2^(ey-150) ((mx 2^(ex-ey)) mod my). The integer remainder runs in floats,
  // branch-free, 20 exponent bits per step over 14 steps (ex - ey <= 254 + 22): R = r 2^k < 2^45 is exact, the
  // quotient R / my < 2^21 is rounded to nearest through a Newton-refined reciprocal (error far below 1/2, so it is
  // the floor or one more), fma(-q, my, R) is an integer below 2^24 in magnitude and therefore exact, and one add of
  // my makes it nonnegative. Every float value is an integer or 1/my, so a backend that flushes denormals sees none.
  // The remainder's bits are rebuilt by integer exponent arithmetic (a subnormal result by a shift) with the sign of
  // x. |x| < |y| returns x (also +-0 and y = +-inf); x = inf, y = 0 or a NaN give NaN.
  if (base("fmod")) return perComp([&](auto p) {
    return viaFloat2(p(0), p(1), "fmod", [&](nir_def *x, nir_def *y) {
      auto *ax = nir_iand_imm(&b, x, 0x7fffffff), *ay = nir_iand_imm(&b, y, 0x7fffffff);
      auto split = [&](nir_def *a, nir_def *&e, nir_def *&m) {
        auto *ex = nir_ushr_imm(&b, a, 23), *sub = nir_ieq_imm(&b, ex, 0);
        auto *raw = nir_bcsel(&b, sub, a, nir_ior_imm(&b, nir_iand_imm(&b, a, 0x7fffff), 0x800000));
        auto *s = nir_bcsel(&b, sub, nir_isub(&b, nir_imm_int(&b, 23), nir_ufind_msb(&b, a)), nir_imm_int(&b, 0));
        m = nir_u2f32(&b, nir_ishl(&b, raw, s));
        e = nir_isub(&b, nir_bcsel(&b, sub, nir_imm_int(&b, 1), ex), s);
      };
      nir_def *ex, *ey, *mx, *my;
      split(ax, ex, mx); split(ay, ey, my);
      auto *inv = nir_frcp(&b, my);
      inv = nir_ffma(&b, inv, nir_ffma(&b, nir_fneg(&b, my), inv, nir_imm_float(&b, 1.0f)), inv);
      constexpr int steps = 14, bits = 20;
      auto *d = nir_isub(&b, ex, ey);
      nir_def *r = mx;
      for (int i = 0; i < steps; i++) {
        auto *k = nir_imin(&b, nir_imax(&b, nir_iadd_imm(&b, d, -bits * (steps - 1 - i)), nir_imm_int(&b, 0)), nir_imm_int(&b, bits));
        auto *big = nir_fmul(&b, r, nir_ishl_imm(&b, nir_iadd_imm(&b, k, 127), 23));
        auto *q = nir_fround_even(&b, nir_fmul(&b, big, inv));
        auto *t = nir_ffma(&b, nir_fneg(&b, q), my, big);
        r = nir_bcsel(&b, nir_flt_imm(&b, t, 0), nir_fadd(&b, t, my), t);
      }
      auto *scale = nir_iadd_imm(&b, ey, -150), *ri = nir_f2u32(&b, r);
      auto *normal = nir_iand(&b, nir_ine_imm(&b, r, 0), nir_ige_imm(&b, nir_iadd(&b, nir_ushr_imm(&b, r, 23), scale), 1));
      auto *tiny = nir_bcsel(&b, nir_ige_imm(&b, ey, 1), nir_ishl(&b, ri, nir_iadd_imm(&b, ey, -1)),
                             nir_ushr(&b, ri, nir_isub(&b, nir_imm_int(&b, 1), ey)));
      auto *mag = nir_bcsel(&b, normal, nir_iadd(&b, r, nir_ishl_imm(&b, scale, 23)), tiny);
      auto *res = nir_ior(&b, mag, nir_iand_imm(&b, x, 0x80000000u));
      auto *nan = nir_ior(&b, nir_ieq_imm(&b, ay, 0), nir_ior(&b, nir_uge_imm(&b, ax, 0x7f800000), nir_ult(&b, nir_imm_int(&b, 0x7f800000), ay)));
      return nir_bcsel(&b, nan, nir_imm_float(&b, NAN), nir_bcsel(&b, nir_ult(&b, ax, ay), x, res));
    });
  }, 2);
  // nextafter: Mesa's nir_nextafter (nir_builtin_builder.c; vtn_opencl.c Nextafter), at the operand's width.
  if (base("nextafter")) return perComp([&](auto p) { return nir_nextafter(&b, p(0), p(1)); }, 2);
  // Integer functions (MSL 6.4): Mesa vtn_opencl.c's NIR for the OpenCL built-ins of the same meaning.
  auto isS = [&](const char *f) { return starts((std::string("air.") + f + ".s.").c_str()); };
  auto isU = [&](const char *f) { return starts((std::string("air.") + f + ".u.").c_str()); };
  if (isU("abs")) return perComp([&](auto p) { return p(0); }, 1);                                     // UAbs: mov
  if (isS("abs_diff")) return perComp([&](auto p) { return nir_iabs_diff(&b, p(0), p(1)); }, 2);
  if (isU("abs_diff")) return perComp([&](auto p) { return nir_uabs_diff(&b, p(0), p(1)); }, 2);
  if (isS("add_sat")) return perComp([&](auto p) { return nir_iadd_sat(&b, p(0), p(1)); }, 2);
  if (isU("add_sat")) return perComp([&](auto p) { return nir_uadd_sat(&b, p(0), p(1)); }, 2);
  if (isS("sub_sat")) return perComp([&](auto p) { return nir_isub_sat(&b, p(0), p(1)); }, 2);
  if (isU("sub_sat")) return perComp([&](auto p) { return nir_usub_sat(&b, p(0), p(1)); }, 2);
  if (isS("hadd")) return perComp([&](auto p) { return nir_ihadd(&b, p(0), p(1)); }, 2);
  if (isU("hadd")) return perComp([&](auto p) { return nir_uhadd(&b, p(0), p(1)); }, 2);
  if (isS("rhadd")) return perComp([&](auto p) { return nir_irhadd(&b, p(0), p(1)); }, 2);
  if (isU("rhadd")) return perComp([&](auto p) { return nir_urhadd(&b, p(0), p(1)); }, 2);
  if (isS("mul_hi")) return perComp([&](auto p) { return nir_imul_high(&b, p(0), p(1)); }, 2);
  if (isU("mul_hi")) return perComp([&](auto p) { return nir_umul_high(&b, p(0), p(1)); }, 2);
  if (isS("mad_hi")) return perComp([&](auto p) { return nir_imad_hi(&b, p(0), p(1), p(2)); }, 3);
  if (isU("mad_hi")) return perComp([&](auto p) { return nir_umad_hi(&b, p(0), p(1), p(2)); }, 3);
  if (isS("mul24")) return perComp([&](auto p) { return nir_imul24_relaxed(&b, p(0), p(1)); }, 2);
  if (isU("mul24")) return perComp([&](auto p) { return nir_umul24_relaxed(&b, p(0), p(1)); }, 2);
  if (isS("mad24")) return perComp([&](auto p) { return nir_iadd(&b, nir_imul24_relaxed(&b, p(0), p(1)), p(2)); }, 3);
  if (isU("mad24")) return perComp([&](auto p) { return nir_umad24_relaxed(&b, p(0), p(1), p(2)); }, 3);
  // mad_sat (Mesa leaves it to libclc): a * b + c saturated. Up to 32 bits the sum is exact at twice the width and
  // clamped there; at 64 bits the 128-bit sum is the full product (mul_high, low word) plus c with its carry, and it
  // fits when the high word is the sign extension of the low one (zero, unsigned).
  if (isS("mad_sat") || isU("mad_sat")) return perComp([&](auto p) {
    bool sgn = isS("mad_sat");
    auto *x = p(0), *y = p(1), *z = p(2); unsigned w = x->bit_size;
    if (w < 64) {
      unsigned wide = w <= 16 ? 32 : 64;
      auto ext = [&](nir_def *v) { return sgn ? nir_i2iN(&b, v, wide) : nir_u2uN(&b, v, wide); };
      auto *sum = nir_iadd(&b, nir_imul(&b, ext(x), ext(y)), ext(z));
      if (sgn) sum = nir_imin(&b, nir_imax(&b, sum, nir_imm_intN_t(&b, -(int64_t(1) << (w - 1)), wide)),
                              nir_imm_intN_t(&b, (int64_t(1) << (w - 1)) - 1, wide));
      else sum = nir_umin(&b, sum, nir_imm_intN_t(&b, (uint64_t(1) << w) - 1, wide));
      return nir_u2uN(&b, sum, w);
    }
    auto *lo = nir_imul(&b, x, y), *hi = sgn ? nir_imul_high(&b, x, y) : nir_umul_high(&b, x, y);
    auto *low = nir_iadd(&b, lo, z), *carry = nir_b2i64(&b, nir_ult(&b, low, lo));
    if (!sgn) return nir_bcsel(&b, nir_ior(&b, nir_ine_imm(&b, hi, 0), nir_ine_imm(&b, carry, 0)), nir_imm_int64(&b, -1), low);
    auto *high = nir_iadd(&b, nir_iadd(&b, hi, nir_ishr_imm(&b, z, 63)), carry);
    auto *fits = nir_ieq(&b, high, nir_ishr_imm(&b, low, 63));
    return nir_bcsel(&b, fits, low, nir_bcsel(&b, nir_ilt_imm(&b, high, 0), nir_imm_int64(&b, INT64_MIN), nir_imm_int64(&b, INT64_MAX)));
  }, 3);
  // clz / ctz: Mesa's nir_clz_u / nir_ctz_u (vtn_opencl.c Clz, Ctz); the i1 operand (zero is poison) is ignored, so
  // a zero input returns the width. popcount: bit_count (OpenCL Popcount) at the operand's width. rotate: urol by the
  // amount modulo the width (OpenCL Rotate).
  if (base("clz")) return perComp([&](auto p) { return nir_clz_u(&b, p(0)); }, 1);
  if (base("ctz")) return perComp([&](auto p) { return nir_ctz_u(&b, p(0)); }, 1);
  if (base("popcount")) return perComp([&](auto p) { return nir_u2uN(&b, nir_bit_count(&b, p(0)), p(0)->bit_size); }, 1);
  if (base("rotate")) return perComp([&](auto p) { return nir_urol(&b, p(0), nir_u2u32(&b, p(1))); }, 2);
  // extract_bits / insert_bits: nir_opt_algebraic.py's shift lowerings of ibitfield_extract, ubitfield_extract and
  // bitfield_insert, written out at the operand's width so no backend needs a bitfield opcode of 8, 16 or 64 bits.
  // MSL: a zero count extracts 0 and inserts nothing.
  if (isS("extract_bits") || isU("extract_bits")) return perComp([&](auto p) {
    auto *x = p(0), *offset = nir_u2u32(&b, p(1)), *count = nir_u2u32(&b, p(2)); unsigned w = x->bit_size;
    auto *rest = nir_isub(&b, nir_imm_int(&b, w), count);
    if (isS("extract_bits"))
      return nir_bcsel(&b, nir_ieq_imm(&b, count, 0), nir_imm_intN_t(&b, 0, w),
                       nir_ishr(&b, nir_ishl(&b, x, nir_isub(&b, rest, offset)), rest));
    auto *mask = nir_bcsel(&b, nir_ieq_imm(&b, count, w), nir_imm_intN_t(&b, -1, w),
                           nir_iadd_imm(&b, nir_ishl(&b, nir_imm_intN_t(&b, 1, w), count), -1));
    return nir_iand(&b, nir_ushr(&b, x, offset), mask);
  }, 3);
  if (isS("insert_bits") || isU("insert_bits")) return perComp([&](auto p) {
    auto *x = p(0), *insert = p(1), *offset = nir_u2u32(&b, p(2)), *count = nir_u2u32(&b, p(3)); unsigned w = x->bit_size;
    auto *mask = nir_ishl(&b, nir_iadd_imm(&b, nir_ishl(&b, nir_imm_intN_t(&b, 1, w), count), -1), offset);
    auto *merged = nir_ior(&b, nir_iand(&b, x, nir_inot(&b, mask)), nir_iand(&b, nir_ishl(&b, insert, offset), mask));
    return nir_bcsel(&b, nir_ult(&b, nir_imm_int(&b, w - 1), count), insert, merged);
  }, 4);
  // max3, min3, median3 on integers, as fmax3 / fmin3 / fmedian3 above.
  if (isS("max3")) return perComp([&](auto p) { return nir_imax(&b, p(0), nir_imax(&b, p(1), p(2))); }, 3);
  if (isU("max3")) return perComp([&](auto p) { return nir_umax(&b, p(0), nir_umax(&b, p(1), p(2))); }, 3);
  if (isS("min3")) return perComp([&](auto p) { return nir_imin(&b, p(0), nir_imin(&b, p(1), p(2))); }, 3);
  if (isU("min3")) return perComp([&](auto p) { return nir_umin(&b, p(0), nir_umin(&b, p(1), p(2))); }, 3);
  if (isS("median3")) return perComp([&](auto p) {
    return nir_imax(&b, nir_imin(&b, p(0), p(1)), nir_imin(&b, nir_imax(&b, p(0), p(1)), p(2)));
  }, 3);
  if (isU("median3")) return perComp([&](auto p) {
    return nir_umax(&b, nir_umin(&b, p(0), p(1)), nir_umin(&b, nir_umax(&b, p(0), p(1)), p(2)));
  }, 3);
  if (starts("air.simd_sum.") || starts("air.simd_max.") || starts("air.simd_min.")) {
    nir_op op = starts("air.simd_sum.") ? (RT->getScalarType()->isFloatingPointTy() ? nir_op_fadd : nir_op_iadd)
              : starts("air.simd_max.") ? nir_op_fmax : nir_op_fmin;
    std::vector<nir_def *> r; _nir_reduce_indices ix = {}; ix.reduction_op = op; ix.cluster_size = 0;
    for (nir_def *x : A(0)) r.push_back(_nir_build_reduce(&b, x, ix)); return r;
  }
  {
    bool done = false;
    auto r = callTexture(CI, nm, done);
    if (done) return r;
  }
  die("AIR intrinsic not implemented in prototype: " + nm, "unsupported-intrinsic");
#undef UN
#undef BIN
}

inline std::vector<nir_def *> Translator::callLLVM(CallInst *CI) {
  Intrinsic::ID id = CI->getIntrinsicID();
  auto A = [&](unsigned i) { return get(argOperand(CI, i)); };
  unsigned n = nflat(CI->getType());
  auto per2 = [&](auto fn) { auto x = A(0), y = A(1); std::vector<nir_def *> r; for (unsigned c = 0; c < n; c++) r.push_back(fn(x[c], y[c])); return r; };
  auto per1 = [&](auto fn) { auto x = A(0); std::vector<nir_def *> r; for (unsigned c = 0; c < n; c++) r.push_back(fn(x[c])); return r; };
  auto per3 = [&](auto fn) { auto x = A(0), y = A(1), z = A(2); std::vector<nir_def *> r; for (unsigned c = 0; c < n; c++) r.push_back(fn(x[c], y[c], z[c])); return r; };
  switch (id) {
  case Intrinsic::lifetime_start: case Intrinsic::lifetime_end: case Intrinsic::assume: return {};
  case Intrinsic::umax: return per2([&](nir_def *x, nir_def *y) { return nir_umax(&b, x, y); });
  case Intrinsic::umin: return per2([&](nir_def *x, nir_def *y) { return nir_umin(&b, x, y); });
  case Intrinsic::smax: return per2([&](nir_def *x, nir_def *y) { return nir_imax(&b, x, y); });
  case Intrinsic::smin: return per2([&](nir_def *x, nir_def *y) { return nir_imin(&b, x, y); });
  case Intrinsic::maxnum: return per2([&](nir_def *x, nir_def *y) { return nir_fmax(&b, x, y); });
  case Intrinsic::minnum: return per2([&](nir_def *x, nir_def *y) { return nir_fmin(&b, x, y); });
  case Intrinsic::fabs: return per1([&](nir_def *x) { return nir_fabs(&b, x); });
  case Intrinsic::floor: return per1([&](nir_def *x) { return nir_ffloor(&b, x); });
  case Intrinsic::sqrt: return per1([&](nir_def *x) { return nir_fsqrt(&b, x); });
  case Intrinsic::fma: return per3([&](nir_def *x, nir_def *y, nir_def *z) { return nir_ffma(&b, x, y, z); });
  case Intrinsic::fmuladd: return per3([&](nir_def *x, nir_def *y, nir_def *z) { return nir_ffma_weak(&b, x, y, z); });
  case Intrinsic::copysign: return per2([&](nir_def *x, nir_def *y) { return nir_bcsel(&b, nir_flt_imm(&b, y, 0.0), nir_fneg(&b, nir_fabs(&b, x)), nir_fabs(&b, x)); });
  case Intrinsic::ceil: return per1([&](nir_def *x) { return nir_fceil(&b, x); });
  case Intrinsic::trunc: return per1([&](nir_def *x) { return nir_ftrunc(&b, x); });
  case Intrinsic::abs: return per1([&](nir_def *x) { return nir_iabs(&b, x); });
  default: die("LLVM intrinsic not implemented: " + CI->getCalledFunction()->getName().str(), "unsupported-llvm-intrinsic");
  }
}
