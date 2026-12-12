// SPDX-License-Identifier: MIT
// Texture intrinsics of every texture kind: sample, sample_compare, gather, gather_compare, read, write,
// size/level queries and LOD calculation, parsed from the AIR name and checked against the operand layout.
// Part of air2nir.cpp's translation unit, #included after translator_calls.cpp; not compiled on its own.
//
// Operand layouts (Apple's Metal compiler, AIR 2.6 and 2.9):
//   sample[_grad]   (tex, sampler, [depth kind], coord, [slice], [reference], ...form..., i32 0)
//     plain form    [i1, offset] i1 is_level, float bias|level, float min_lod      (no offset for cube kinds)
//     grad form     ddx, ddy, float min_lod, [i1, offset]
//   gather          (tex, sampler, [depth kind], coord, [slice], [reference], [i1, offset], [i32 component], i32 0)
//   read            AIR 2.9: (tex, read sampler, [depth kind], coord, [slice], [offset], lod, access)
//                   AIR 2.6: (tex, [depth kind], coord, [slice], lod, access)       (offset: 2d, 2d_array, 3d kinds)
//                   (read_texture_2d: docs/WINDOWSERVER-APL-ABORT-20261020.md; the plug-in receives the short layout)
//   write           (tex, coord, [slice], color, lod, access)
//   get_<q>         (tex, [lod])                 calculate_[un]clamped_lod (tex, sampler, coord, i32 0)
// Multisample kinds (2d_ms, 2d_ms_array, depth_2d_ms) have reads and queries only. A read's lod operand is the
// sample index: a txf_ms with an ms_index source and no LOD, as spirv_to_nir emits OpImageFetch with the Sample operand.
// Their size queries take no lod (txs without a LOD source, as OpImageQuerySize) and get_num_samples is texture_samples.
// Texture arrays: Metal's slice is an unsigned integer. It becomes the float layer coordinate the hardware rounds to
// nearest even and clamps to [0, layers - 1] (exact below 2^24; larger values clamp to the last layer either way).

namespace {
struct TexName {
  std::string op;           // sample, sample_compare, gather, gather_compare, read, write, get_*, lod_clamped/unclamped
  bool depth = false, grad = false, array = false;
  std::string kind;         // 1d, 1d_array, 2d, 2d_array, 3d, cube, cube_array, 2d_ms, 2d_ms_array
  glsl_sampler_dim dim = GLSL_SAMPLER_DIM_2D;
  unsigned coords = 2;      // coordinate components without the array slice
};

bool parseTexName(const std::string &nm, TexName &t) {
  static const char *ops[] = {"sample_compare_", "gather_compare_", "sample_", "gather_", "read_", "write_",
                              "calculate_clamped_lod_", "calculate_unclamped_lod_", "get_width_", "get_height_",
                              "get_depth_", "get_array_size_", "get_num_mip_levels_", "get_num_samples_"};
  if (nm.rfind("air.", 0) != 0) return false;
  std::string rest = nm.substr(4);
  for (const char *op : ops) {
    std::string p = op;
    if (rest.rfind(p, 0) != 0) continue;
    std::string tail = rest.substr(p.size());
    if (tail.rfind("texture_", 0) == 0) tail = tail.substr(8);
    else if (tail.rfind("depth_", 0) == 0) { tail = tail.substr(6); t.depth = true; }
    else return false;
    tail = tail.substr(0, tail.find('.'));
    if (tail.size() > 5 && tail.compare(tail.size() - 5, 5, "_grad") == 0) { t.grad = true; tail.resize(tail.size() - 5); }
    t.op = p.substr(0, p.size() - 1);
    if (t.op == "calculate_clamped_lod") t.op = "lod_clamped";
    if (t.op == "calculate_unclamped_lod") t.op = "lod_unclamped";
    t.kind = tail;
    t.array = tail.size() > 6 && tail.compare(tail.size() - 6, 6, "_array") == 0;
    std::string shape = t.array ? tail.substr(0, tail.size() - 6) : tail;
    if (shape == "1d") { t.dim = GLSL_SAMPLER_DIM_1D; t.coords = 1; }
    else if (shape == "2d") { t.dim = GLSL_SAMPLER_DIM_2D; t.coords = 2; }
    else if (shape == "3d" && !t.array) { t.dim = GLSL_SAMPLER_DIM_3D; t.coords = 3; }
    else if (shape == "cube") { t.dim = GLSL_SAMPLER_DIM_CUBE; t.coords = 3; }
    else if (shape == "2d_ms") { t.dim = GLSL_SAMPLER_DIM_MS; t.coords = 2; }
    else return false;
    return true;
  }
  return false;
}
}  // namespace

inline std::vector<nir_def *> Translator::callTexture(CallInst *CI, const std::string &nm, bool &done) {
  TexName t;
  done = false;
  if (!parseTexName(nm, t)) return {};
  done = true;
  auto A = [&](unsigned i) { return get(argOperand(CI, i)); };
  auto A1 = [&](unsigned i) { return get1(argOperand(CI, i)); };
  auto u32 = [&](nir_def *x) { return x->bit_size == 32 ? x : nir_u2u32(&b, x); };
  auto constInt = [&](unsigned i) -> int64_t {
    auto *c = dyn_cast<ConstantInt>(argOperand(CI, i));
    if (!c) die(nm + ": operand " + std::to_string(i) + " is not a constant");
    return c->getSExtValue();
  };
  auto layout = [&](unsigned end) { if (CI->arg_size() != end) die(nm + " with " + std::to_string(CI->arg_size()) + " operands of an unknown layout"); };
  Type *RT = CI->getType();
  const bool ms = t.dim == GLSL_SAMPLER_DIM_MS;
  if (ms && t.op != "read" && t.op.rfind("get_", 0) != 0) die("AIR intrinsic " + nm + ": " + t.op + " on a multisample texture");
  if (!ms && t.op == "get_num_samples") die("AIR intrinsic " + nm + ": sample count of a texture that is not multisample");
  bool cube = t.dim == GLSL_SAMPLER_DIM_CUBE;
  bool hasOffset = !cube;                         // texel offsets: every kind but cube
  auto resultType = [&](unsigned &bs, nir_alu_type &dt) {
    Type *E = cast<StructType>(RT)->getElementType(0)->getScalarType();
    bs = bits(E);
    dt = (nir_alu_type)((E->isFloatingPointTy() ? nir_type_float : (nm.find(".s.") != std::string::npos ? nir_type_int : nir_type_uint)) | bs);
  };
  auto withSlice = [&](std::vector<nir_def *> c, nir_def *slice, bool floating) {
    if (slice) c.push_back(floating ? nir_u2f32(&b, u32(slice)) : u32(slice));
    return vec(c);
  };
  struct SelReset { const HandleSel *&t; const HandleSel *&s; ~SelReset() { t = s = nullptr; } } selReset{selTex, selSmp};
  int tex;
  if (auto sel = texSel.find(argOperand(CI, 0)); sel != texSel.end()) { selTex = &sel->second; tex = sel->second.base; }
  else tex = texOf(argOperand(CI, 0));
  bool storage = storageTextures.count(tex) != 0;
  if (selTex && storage) die(nm + ": dynamically indexed write or read_write texture array", "texture-array-index");

  // ---- sampling and gathers ----
  if (t.op == "sample" || t.op == "sample_compare" || t.op == "gather" || t.op == "gather_compare") {
    bool compare = t.op == "sample_compare" || t.op == "gather_compare", gather = t.op.rfind("gather", 0) == 0;
    if (compare && !t.depth) die(nm + ": comparison on a color texture");
    if (gather && (t.dim == GLSL_SAMPLER_DIM_1D || t.dim == GLSL_SAMPLER_DIM_3D)) die(nm + ": gather on a 1D or 3D texture");
    if (storage) die(nm + ": sampling a write or read_write texture");
    unsigned i = 2;
    if (t.depth) { if (constInt(i) != 1) die(nm + ": depth operand kind other than 1"); i++; }
    std::vector<nir_def *> coord = A(i++);
    if (coord.size() != t.coords) die(nm + ": coordinate width");
    nir_def *slice = t.array ? A1(i++) : nullptr;
    nir_def *ref = compare ? A1(i++) : nullptr;
    nir_def *ddx = nullptr, *ddy = nullptr, *lod = nullptr, *bias = nullptr, *minlod = nullptr, *offset = nullptr;
    int component = 0;
    if (t.grad) {
      if (gather) die(nm + ": gradient gather");
      ddx = vec(A(i++)); ddy = vec(A(i++));
      if (!isZeroConst(argOperand(CI, i))) minlod = A1(i);
      i++;
      if (hasOffset) { i++; if (!isZeroConst(argOperand(CI, i))) offset = vec(A(i)); i++; }
    } else if (gather) {
      if (hasOffset) { i++; if (!isZeroConst(argOperand(CI, i))) offset = vec(A(i)); i++; }
      if (!t.depth) { component = constInt(i++); if (component < 0 || component > 3) die(nm + ": gather component"); }
    } else {
      if (hasOffset) { i++; if (!isZeroConst(argOperand(CI, i))) offset = vec(A(i)); i++; }
      bool isLevel = cast<ConstantInt>(argOperand(CI, i++))->isOne();
      Value *lb = argOperand(CI, i++), *ml = argOperand(CI, i++);
      if (isLevel) lod = get1(lb);
      else if (!isZeroConst(lb)) bias = get1(lb);
      if (!isZeroConst(ml)) minlod = get1(ml);
    }
    i++;                                          // trailing i32 0
    layout(i);
    nir_texop op = gather ? nir_texop_tg4 : ddx ? nir_texop_txd : lod ? nir_texop_txl : bias ? nir_texop_txb : nir_texop_tex;
    if (stage != MESA_SHADER_FRAGMENT && op == nir_texop_tex) { op = nir_texop_txl; lod = nir_imm_float(&b, 0); }
    unsigned bs; nir_alu_type dt; resultType(bs, dt);
    unsigned ncomp = compare && !gather ? 1 : 4;
    TexExtra extra; extra.comparator = ref; extra.component = component;
    auto r = texop(op, t.dim, t.array, tex, smpOf(argOperand(CI, 1)), withSlice(coord, slice, true), lod, bias, offset, minlod,
                   ddx, ddy, bs, dt, ncomp, &extra);
    if (t.depth && !gather) r.resize(1);           // depth sample: the depth (or comparison result) in .x
    r.push_back(nir_imm_intN_t(&b, 0, 8));         // the i8 "residency" field of the result struct
    return r;
  }

  // ---- texel reads ----
  if (t.op == "read") {
    if (cube) die("AIR intrinsic " + nm + ": cube texel reads are not supported (no 2D-array view of the cube is bound)");
    bool readOffset = t.dim == GLSL_SAMPLER_DIM_2D || t.dim == GLSL_SAMPLER_DIM_3D;
    bool longForm = CI->arg_size() > 1 && argOperand(CI, 1)->getType()->isPointerTy();
    unsigned i = longForm ? 2 : 1;
    if (t.depth) { if (constInt(i) != 1) die(nm + ": depth operand kind other than 1"); i++; }
    unsigned coordArg = i++;
    nir_def *slice = t.array ? A1(i++) : nullptr;
    if (longForm && readOffset) { if (!isZeroConst(argOperand(CI, i))) die(nm + " with an offset other than a constant zero"); i++; }
    unsigned lodArg = i++;                        // multisample kinds: the sample index
    i++;                                          // access: 0 sample, 1 read, 3 read_write
    layout(i);
    std::vector<nir_def *> c = A(coordArg);
    if (c.size() != t.coords) die(nm + ": coordinate width");
    for (auto &x : c) x = u32(x);
    nir_def *lod = u32(A1(lodArg));
    unsigned bs; nir_alu_type dt; resultType(bs, dt);
    if (readWriteTextures.count(tex)) {
      if (t.depth) die(nm + ": read_write depth texture");
      if (ms) die(nm + ": read_write multisample texture");
      if (nir_alu_type_get_base_type(dt) != nir_type_float) die(nm + " on a read_write texture requires float results");
      if (slice) c.push_back(u32(slice));
      while (c.size() < 4) c.push_back(nir_imm_int(&b, 0));
      _nir_image_load_indices ix = {}; ix.image_dim = t.dim; ix.image_array = t.array; ix.format = PIPE_FORMAT_NONE;
      ix.dest_type = nir_type_float32; ix.access = ACCESS_COHERENT;
      auto *value = _nir_build_image_load(&b, 4, 32, nir_imm_int(&b, tex), vec(c), nir_imm_int(&b, 0), lod, ix);
      s->info.num_images = std::max<unsigned>(s->info.num_images, tex + 1);
      auto r = split(value); if (bs == 16) for (auto &v : r) v = nir_f2f16_rtne(&b, v);
      r.push_back(nir_imm_intN_t(&b, 0, 8)); return r;
    }
    if (storage) die(nm + " on a write-only texture");
    if (ms) {
      TexExtra extra; extra.msIndex = lod;
      auto r = texop(nir_texop_txf_ms, t.dim, t.array, tex, -1, withSlice(c, slice, false), nullptr, nullptr, nullptr, nullptr,
                     nullptr, nullptr, bs, dt, 4, &extra);
      if (t.depth) r.resize(1);
      r.push_back(nir_imm_intN_t(&b, 0, 8)); return r;
    }
    auto r = texop(nir_texop_txf, t.dim, t.array, tex, -1, withSlice(c, slice, false), lod, nullptr, nullptr, nullptr, nullptr,
                   nullptr, bs, dt);
    if (t.depth) r.resize(1);
    r.push_back(nir_imm_intN_t(&b, 0, 8)); return r;
  }

  // ---- texel writes ----
  if (t.op == "write") {
    if (t.depth) die("AIR intrinsic " + nm + ": depth textures are not writable");
    if (cube) die("AIR intrinsic " + nm + ": cube storage writes are not supported (no 2D-array storage view is bound)");
    unsigned i = 1, coordArg = i++;
    nir_def *slice = t.array ? A1(i++) : nullptr;
    unsigned colorArg = i++, lodArg = i++;
    i++;                                          // access
    layout(i);
    std::vector<nir_def *> c = A(coordArg);
    if (c.size() != t.coords) die(nm + ": coordinate width");
    for (auto &x : c) x = u32(x);
    if (slice) c.push_back(u32(slice));
    while (c.size() < 4) c.push_back(nir_undef(&b, 1, 32));
    std::vector<nir_def *> col = A(colorArg);
    bool rte = nm.find(".rte.") != std::string::npos, rtz = nm.find(".rtz.") != std::string::npos;
    if (rte || rtz) {
      if (tex < 0 || tex >= 16 || opt->storageFormat[tex] == AIR_STORAGE_UNKNOWN)
        die("explicit texture write rounding requires the bound storage format");
      if (opt->storageFormat[tex] == AIR_STORAGE_FLOAT16)
        for (auto &x : col) if (x->bit_size == 32) x = rte ? nir_f2f16_rtne(&b, x) : nir_f2f16_rtz(&b, x);
      report += rte ? "  storage write rounding: RTE\n" : "  storage write rounding: RTZ\n";
    }
    nir_alu_type base = nm.find(".s.") != std::string::npos ? nir_type_int : nm.find(".u.") != std::string::npos ? nir_type_uint : nir_type_float;
    // A half/short texel is stored as 32 bits, as a Vulkan OpImageWrite carries it: ANV encodes a 16-bit store's data
    // as D16U32, which Gen12's typed write reads as raw dwords (wrong texels) and which reaches Xe2's TGM as a D16
    // typed message (the mediaanalysisd job hang). Widening is exact; the surface format conversion (or the
    // explicit rounding above) does the narrowing.
    for (auto &x : col)
      if (x->bit_size == 16) x = base == nir_type_float ? nir_f2f32(&b, x) : base == nir_type_int ? nir_i2i32(&b, x) : nir_u2u32(&b, x);
    _nir_image_store_indices ix = {}; ix.image_dim = t.dim; ix.image_array = t.array; ix.format = PIPE_FORMAT_NONE;
    ix.src_type = (nir_alu_type)(base | col[0]->bit_size); ix.access = ACCESS_NON_READABLE;
    _nir_build_image_store(&b, nir_imm_int(&b, tex), vec(c), nir_undef(&b, 1, 32), vec(col), u32(A1(lodArg)), ix);
    s->info.num_images = std::max<unsigned>(s->info.num_images, tex + 1);
    report += "  image store -> image(" + std::to_string(tex) + ")\n";
    return {};
  }

  // ---- LOD calculation ----
  if (t.op == "lod_clamped" || t.op == "lod_unclamped") {
    if (t.dim == GLSL_SAMPLER_DIM_1D) die(nm + ": LOD of a 1D texture");
    if (stage != MESA_SHADER_FRAGMENT) die(nm + " outside a fragment function (no implicit derivatives)");
    layout(4);
    std::vector<nir_def *> coord = A(2);
    if (coord.size() != t.coords) die(nm + ": coordinate width");
    // Vulkan's query LOD: x is the LOD after the sampler and level-range clamps, y the computed LOD.
    auto r = texop(nir_texop_lod, t.dim, t.array, tex, smpOf(argOperand(CI, 1)), vec(coord), nullptr, nullptr, nullptr, nullptr,
                   nullptr, nullptr, 32, nir_type_float32, 2);
    return {r[t.op == "lod_clamped" ? 0 : 1]};
  }

  // ---- size and level queries ----
  if (t.op == "get_num_samples") {
    layout(1);
    if (storage) die(nm + " on a write or read_write texture");
    auto r = texop(nir_texop_texture_samples, t.dim, t.array, tex, -1, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
                   nullptr, 32, nir_type_uint32, 1);
    return {r[0]};
  }
  if (t.op == "get_num_mip_levels") {
    if (ms) die(nm + ": a multisample texture has no mip levels");
    layout(1);
    if (storage) die(nm + " on a write or read_write texture");
    auto r = texop(nir_texop_query_levels, t.dim, t.array, tex, -1, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
                   32, nir_type_uint32, 1);
    return {r[0]};
  }
  unsigned axis = t.op == "get_width" ? 0 : t.op == "get_height" ? 1 : t.op == "get_depth" ? 2 : 3;
  unsigned dims = t.dim == GLSL_SAMPLER_DIM_1D ? 1 : t.dim == GLSL_SAMPLER_DIM_3D ? 3 : 2;
  unsigned ncomp = dims + (t.array ? 1 : 0);
  if (axis == 3) { if (!t.array) die(nm + " of a texture that is not an array"); axis = dims; }
  else if (axis >= dims) die(nm + ": no such dimension");
  bool takesLod = t.op != "get_array_size" && !ms;
  layout(takesLod ? 2 : 1);
  nir_def *lod = takesLod ? u32(A1(1)) : ms ? nullptr : nir_imm_int(&b, 0);
  if (storage) {
    if (ms) die(nm + " on a write or read_write multisample texture");
    // A write or read_write texture is a storage image: query the image, not a sampler view.
    _nir_image_size_indices ix = {}; ix.image_dim = t.dim; ix.image_array = t.array; ix.format = PIPE_FORMAT_NONE;
    auto *size = _nir_build_image_size(&b, ncomp, 32, nir_imm_int(&b, tex), lod, ix);
    s->info.num_images = std::max<unsigned>(s->info.num_images, tex + 1);
    return {nir_channel(&b, size, axis)};
  }
  auto r = texop(nir_texop_txs, t.dim, t.array, tex, -1, nullptr, lod, nullptr, nullptr, nullptr, nullptr, nullptr, 32,
                 nir_type_uint32, ncomp);
  return {r[axis]};
}
