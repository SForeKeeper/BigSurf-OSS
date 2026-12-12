// SPDX-License-Identifier: MIT
// Pixel-coordinate samplers. A sampler with normalizedCoordinates = NO addresses texels directly. The Metal
// plugin binds a normalized VkSampler for such a state and the shader does the addressing and filtering itself; this
// pass lowers every sample through such a sampler to texel fetches the way the AIR->SPIR-V translator does
// (translator/src/passes/air_calls/images/sample.rs lower_pixel_linear_sample and build_pixel_fetch_coord,
// fetch_coord.rs build_pixel_fetch_coord_from_signed_components), with the same NIR the SPIR-V route reaches through
// spirv_to_nir, so both routes sample alike:
//   each coordinate is clamped to a finite range (NClamp: [-9, size + 9], or for repeat/mirrored repeat [-2^22, 2^22]
//   reduced to one period); nearest: floor, plus the texel offset, then the address mode on the integer texel;
//   linear: floor(c - 0.5) and the fraction, 2^n taps through the address mode, weighted (a zero weight adds zero);
//   bicubic (filter::bicubic, normalized or pixel coordinates; the plugin binds a nearest sampler): a normalized coordinate
//   times the level size, then floor(c - 0.5), Catmull-Rom weights of the fraction and 4^n taps, as
//   lower_pixel_bicubic_sample (1D and 2D float textures; an integer one through coord::pixel fetches nearest);
//   clamp-to-zero (and a transparent-black border) returns zero for a texel outside the level; an array slice is
//   clamped to the last layer. The level is the explicit LOD truncated to an integer, else 0 (a bias is ignored).
// Integer textures and nearest filtering fetch one texel. Gathers, comparisons, gradients, LOD queries, cube textures,
// mixed min/mag filters, linear mip filtering, anisotropy, a minimum LOD clamp above 0, mirror-clamp-to-edge and an
// opaque border colour are refused, as the translator refuses them.

void air_check_pixel_sampler(const AirSampler &s, unsigned slot) {
  auto no = [&](const char *what) {
    throw AirError("pixel-coordinate sampler " + std::to_string(slot) + ": " + what + " is not carried by the emulation");
  };
  if (s.min_linear != s.mag_linear) no("mixed min/mag filtering");
  if (s.mip_filter == 2) no("linear mip filtering");
  if (s.anisotropy > 1) no("anisotropy");
  if (s.min_lod != 0) no("a minimum LOD clamp above 0");
  for (unsigned i = 0; i < 3; i++) {
    if (s.address[i] > 3) no("mirror-clamp-to-edge addressing");
    if (s.address[i] == 0 && s.border != 0) no("an opaque border colour");
  }
}

namespace {

struct PixelLowering {
  nir_builder b;
  nir_tex_instr *tex;
  const AirSampler &s;
  unsigned spatial;
  nir_def *lod = nullptr, *size = nullptr, *layer = nullptr, *offset = nullptr;

  PixelLowering(nir_function_impl *impl, nir_tex_instr *t, const AirSampler &state)
      : b(nir_builder_create(impl)), tex(t), s(state),
        spatial(t->sampler_dim == GLSL_SAMPLER_DIM_1D ? 1 : t->sampler_dim == GLSL_SAMPLER_DIM_3D ? 3 : 2) {
    b.cursor = nir_before_instr(&t->instr);
  }

  nir_def *src(nir_tex_src_type type) {
    int i = nir_tex_instr_src_index(tex, type);
    return i < 0 ? nullptr : tex->src[i].src.ssa;
  }
  nir_tex_instr *texInstr(nir_texop op, unsigned nsrc) {
    nir_tex_instr *t = nir_tex_instr_create(b.shader, nsrc);
    t->op = op; t->sampler_dim = tex->sampler_dim; t->is_array = tex->is_array;
    t->texture_index = tex->texture_index; t->sampler_index = 0;
    return t;
  }
  // Size of the fetched level: spatial components, then the layer count.
  nir_def *querySize() {
    nir_tex_instr *t = texInstr(nir_texop_txs, 1);
    t->dest_type = nir_type_int32;
    t->src[0] = nir_tex_src_for_ssa(nir_tex_src_lod, lod);
    nir_def_init(&t->instr, &t->def, spatial + (tex->is_array ? 1 : 0), 32);
    nir_builder_instr_insert(&b, &t->instr);
    return &t->def;
  }
  nir_def *sizeAxis(unsigned i) { return size->num_components == 1 ? size : nir_channel(&b, size, i); }

  // NClamp to a finite range; repeat and mirrored repeat reduce it to one period (clamp_pixel_coord_component_finite).
  nir_def *finite(unsigned axis, nir_def *c) {
    nir_def *sizeF = nir_u2f32(&b, sizeAxis(axis));
    const uint8_t a = s.address[axis];
    const uint32_t save = b.fp_math_ctrl;
    b.fp_math_ctrl |= nir_fp_preserve_nan | nir_fp_preserve_inf;
    if (a != 2 && a != 3) {
      nir_def *r = nir_fclamp(&b, c, nir_imm_float(&b, -9.0f), nir_fadd(&b, sizeF, nir_imm_float(&b, 9.0f)));
      b.fp_math_ctrl = save;
      return r;
    }
    nir_def *f = nir_fclamp(&b, c, nir_imm_float(&b, -4194304.0f), nir_imm_float(&b, 4194304.0f));
    b.fp_math_ctrl = save;
    nir_def *period = a == 2 ? sizeF : nir_fmul(&b, sizeF, nir_imm_float(&b, 2.0f));
    return nir_fsub(&b, f, nir_fmul(&b, period, nir_ffloor(&b, nir_fdiv(&b, f, period))));
  }

  // The address mode on one signed texel coordinate; *inBounds gathers the clamp-to-zero test.
  nir_def *address(unsigned axis, nir_def *c, nir_def **inBounds) {
    nir_def *sz = sizeAxis(axis), *zero = nir_imm_int(&b, 0);
    nir_def *below = nir_ilt(&b, c, zero);
    nir_def *nonneg = nir_bcsel(&b, below, zero, c);
    nir_def *max = nir_isub(&b, sz, nir_imm_int(&b, 1));
    nir_def *above = nir_ilt(&b, max, nonneg);
    nir_def *r = nir_bcsel(&b, above, max, nonneg);
    const uint8_t a = s.address[axis];
    if (a == 2) r = nir_imod(&b, c, sz);
    else if (a == 3) {
      nir_def *period = nir_imul(&b, sz, nir_imm_int(&b, 2));
      nir_def *phase = nir_imod(&b, c, period);
      nir_def *mirrored = nir_isub(&b, nir_isub(&b, period, nir_imm_int(&b, 1)), phase);
      r = nir_bcsel(&b, nir_ige(&b, phase, sz), mirrored, phase);
    } else if (a == 0) {
      nir_def *in = nir_iand(&b, nir_inot(&b, below), nir_inot(&b, above));
      *inBounds = *inBounds ? nir_iand(&b, *inBounds, in) : in;
    }
    return r;
  }

  // One texel as vec4 of 32-bit components, zero outside the level under clamp-to-zero.
  nir_def *fetch(const std::vector<nir_def *> &texel) {
    nir_def *inBounds = nullptr;
    std::vector<nir_def *> c;
    for (unsigned i = 0; i < spatial; i++) c.push_back(address(i, texel[i], &inBounds));
    if (layer) c.push_back(layer);
    nir_tex_instr *t = texInstr(nir_texop_txf, 2);
    t->dest_type = (nir_alu_type)(nir_alu_type_get_base_type(tex->dest_type) | 32);
    t->coord_components = c.size();
    t->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, nir_vec(&b, c.data(), c.size()));
    t->src[1] = nir_tex_src_for_ssa(nir_tex_src_lod, lod);
    nir_def_init(&t->instr, &t->def, 4, 32);
    nir_builder_instr_insert(&b, &t->instr);
    if (!inBounds) return &t->def;
    return nir_bcsel(&b, inBounds, &t->def, nir_imm_zero(&b, 4, 32));
  }

  // A coordinate in texels: a normalized one (a bicubic sampler without coord::pixel) times the level's size.
  nir_def *pixel(nir_def *coord, unsigned axis) {
    nir_def *c = nir_channel(&b, coord, axis);
    return s.pixel_coords ? c : nir_fmul(&b, c, nir_u2f32(&b, sizeAxis(axis)));
  }

  // catmull_rom_weights of the fraction t: (-t/2 + t^2 - t^3/2, 1 - 5t^2/2 + 3t^3/2, t/2 + 2t^2 - 3t^3/2, -t^2/2 + t^3/2),
  // with the translator's operation order.
  std::array<nir_def *, 4> catmullRom(nir_def *t) {
    auto k = [&](float v) { return nir_imm_float(&b, v); };
    nir_def *t2 = nir_fmul(&b, t, t), *t3 = nir_fmul(&b, t2, t);
    nir_def *w0 = nir_fadd(&b, nir_fadd(&b, nir_fmul(&b, k(-0.5f), t), nir_fmul(&b, k(1.0f), t2)), nir_fmul(&b, k(-0.5f), t3));
    nir_def *w1 = nir_fadd(&b, nir_fsub(&b, k(1.0f), nir_fmul(&b, k(2.5f), t2)), nir_fmul(&b, k(1.5f), t3));
    nir_def *w2 = nir_fsub(&b, nir_fadd(&b, nir_fmul(&b, k(0.5f), t), nir_fmul(&b, k(2.0f), t2)), nir_fmul(&b, k(1.5f), t3));
    nir_def *w3 = nir_fadd(&b, nir_fmul(&b, k(-0.5f), t2), nir_fmul(&b, k(0.5f), t3));
    return {w0, w1, w2, w3};
  }

  nir_def *withOffset(unsigned axis, nir_def *texel) {
    return offset ? nir_iadd(&b, texel, offset->num_components == 1 ? offset : nir_channel(&b, offset, axis)) : texel;
  }

  void run() {
    nir_def *coord = src(nir_tex_src_coord);
    nir_def *l = tex->op == nir_texop_txl ? src(nir_tex_src_lod) : nullptr;
    lod = !l ? nir_imm_int(&b, 0) : nir_alu_type_get_base_type(nir_tex_instr_src_type(tex, nir_tex_instr_src_index(tex, nir_tex_src_lod))) == nir_type_float
                                         ? nir_f2u32(&b, l) : nir_u2u32(&b, l);
    offset = src(nir_tex_src_offset);
    size = querySize();
    if (tex->is_array) {
      nir_def *count = nir_channel(&b, size, spatial);
      nir_def *slice = nir_f2u32(&b, nir_channel(&b, coord, spatial));
      layer = nir_bcsel(&b, nir_ult(&b, slice, count), slice, nir_isub(&b, count, nir_imm_int(&b, 1)));
    }
    const bool isFloat = nir_alu_type_get_base_type(tex->dest_type) == nir_type_float;
    const bool linear = s.min_linear && isFloat, bicubic = s.bicubic && isFloat;
    nir_def *color;
    if (bicubic) {
      // lower_pixel_bicubic_sample: base floor(c - 0.5) (plus the offset), Catmull-Rom weights of the fraction, 4^n taps
      // at base - 1 .. base + 2 through the address mode, weighted (a zero weight adds zero).
      std::vector<nir_def *> base;
      std::vector<std::array<nir_def *, 4>> w;
      for (unsigned i = 0; i < spatial; i++) {
        nir_def *biased = nir_fsub(&b, finite(i, pixel(coord, i)), nir_imm_float(&b, 0.5f));
        nir_def *fl = nir_ffloor(&b, biased);
        base.push_back(withOffset(i, nir_f2i32(&b, fl)));
        w.push_back(catmullRom(nir_fsub(&b, biased, fl)));
      }
      nir_def *zero = nir_imm_zero(&b, 4, 32);
      color = zero;
      for (unsigned tap = 0; tap < (spatial == 1 ? 4u : 16u); tap++) {
        std::vector<nir_def *> texel;
        for (unsigned i = 0; i < spatial; i++) texel.push_back(nir_iadd(&b, base[i], nir_imm_int(&b, int((tap >> (2 * i)) & 3) - 1)));
        nir_def *fetched = fetch(texel);
        nir_def *weight = w[0][tap & 3];
        for (unsigned i = 1; i < spatial; i++) weight = nir_fmul(&b, weight, w[i][(tap >> (2 * i)) & 3]);
        nir_def *contribution = nir_bcsel(&b, nir_feq(&b, weight, nir_imm_float(&b, 0.0f)), zero, nir_fmul(&b, fetched, weight));
        color = nir_fadd(&b, color, contribution);
      }
    } else if (!linear) {
      std::vector<nir_def *> texel;
      for (unsigned i = 0; i < spatial; i++)
        texel.push_back(withOffset(i, nir_f2i32(&b, nir_ffloor(&b, finite(i, pixel(coord, i))))));
      color = fetch(texel);
    } else {
      std::vector<nir_def *> base;
      std::vector<std::array<nir_def *, 2>> w;
      for (unsigned i = 0; i < spatial; i++) {
        nir_def *biased = nir_fsub(&b, finite(i, pixel(coord, i)), nir_imm_float(&b, 0.5f));
        nir_def *fl = nir_ffloor(&b, biased);
        base.push_back(withOffset(i, nir_f2i32(&b, fl)));
        nir_def *frac = nir_fsub(&b, biased, fl);
        w.push_back({nir_fsub(&b, nir_imm_float(&b, 1.0f), frac), frac});
      }
      nir_def *zero = nir_imm_zero(&b, 4, 32);
      color = zero;
      for (unsigned tap = 0; tap < (1u << spatial); tap++) {
        std::vector<nir_def *> texel;
        for (unsigned i = 0; i < spatial; i++) texel.push_back((tap >> i) & 1 ? nir_iadd(&b, base[i], nir_imm_int(&b, 1)) : base[i]);
        nir_def *fetched = fetch(texel);
        nir_def *weight = w[0][tap & 1];
        for (unsigned i = 1; i < spatial; i++) weight = nir_fmul(&b, weight, w[i][(tap >> i) & 1]);
        nir_def *contribution = nir_bcsel(&b, nir_feq(&b, weight, nir_imm_float(&b, 0.0f)), zero, nir_fmul(&b, fetched, weight));
        color = nir_fadd(&b, color, contribution);
      }
    }
    const unsigned bits = tex->def.bit_size;
    if (bits != 32) {
      switch (nir_alu_type_get_base_type(tex->dest_type)) {
      case nir_type_float: color = nir_f2fN(&b, color, bits); break;
      case nir_type_int: color = nir_i2iN(&b, color, bits); break;
      default: color = nir_u2uN(&b, color, bits); break;
      }
    }
    if (tex->def.num_components != 4) color = nir_trim_vector(&b, color, tex->def.num_components);
    nir_def_replace(&tex->def, color);
  }
};

}  // namespace

void air_lower_pixel_samplers(nir_shader *n, const std::map<unsigned, AirSampler> &states) {
  if (states.empty()) return;
  for (auto &[slot, s] : states) air_check_pixel_sampler(s, slot);
  nir_foreach_function_impl(impl, n) {
    bool progress = false;
    nir_foreach_block(block, impl) nir_foreach_instr_safe(instr, block) {
      if (instr->type != nir_instr_type_tex) continue;
      auto *tex = nir_instr_as_tex(instr);
      if (!nir_tex_instr_need_sampler(tex) || tex->op == nir_texop_txs || tex->op == nir_texop_query_levels) continue;
      auto it = states.find(tex->sampler_index);
      if (it == states.end()) continue;
      const std::string what = "sampling texture(" + std::to_string(tex->texture_index) + ") through pixel-coordinate sampler " +
                               std::to_string(it->first);
      if (nir_tex_instr_src_index(tex, nir_tex_src_texture_deref) >= 0 || nir_tex_instr_src_index(tex, nir_tex_src_sampler_deref) >= 0)
        throw AirError(what + ": the texture is already bound");
      if (tex->op == nir_texop_tg4) throw AirError(what + ": a gather is not carried by the emulation");
      if (tex->op == nir_texop_txd) throw AirError(what + ": a gradient is not carried by the emulation");
      if (tex->op == nir_texop_lod) throw AirError(what + ": an LOD query needs normalized coordinates");
      if (tex->is_shadow) throw AirError(what + ": a comparison is not carried by the emulation");
      if (tex->op != nir_texop_tex && tex->op != nir_texop_txb && tex->op != nir_texop_txl)
        throw AirError(what + ": texture op " + std::to_string(tex->op) + " is not carried by the emulation");
      if (tex->sampler_dim != GLSL_SAMPLER_DIM_1D && tex->sampler_dim != GLSL_SAMPLER_DIM_2D && tex->sampler_dim != GLSL_SAMPLER_DIM_3D)
        throw AirError(what + ": only 1D, 2D and 3D textures are addressed in pixels");
      if (it->second.bicubic && (tex->sampler_dim == GLSL_SAMPLER_DIM_3D ||
                                 (!it->second.pixel_coords && nir_alu_type_get_base_type(tex->dest_type) != nir_type_float)))
        throw AirError(what + ": bicubic filtering is carried for 1D and 2D float textures only");
      PixelLowering(impl, tex, it->second).run();
      progress = true;
    }
    nir_progress(progress, impl, nir_metadata_control_flow);
  }
}
