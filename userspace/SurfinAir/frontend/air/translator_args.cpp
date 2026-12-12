// SPDX-License-Identifier: MIT
// Translator members defined out of class: argument and output binding (setupArgs).
// Part of src/air2ir3.cpp's translation unit, #included from it in order; not compiled on its own.

inline void Translator::setupArgs() {
  // Resolve gating, attribute index expressions and usage first.
  for (ArgInfo &a : outArgs) {
    if (a.gated && a.kind == "air.render_target" && spec.ambiguousPredicates.count(a.predGlobal)) {
      // ABI v5 (verify4 item 2): a colour output whose presence depends on an unset constant's
      // value.  Which way Metal goes cannot be predicted, but it is unobservable when the pipeline
      // has no colour attachment at that index (the write goes nowhere).  The output is not
      // written and the sidecar says the variant is valid only for such pipelines
      // (reflection.requires_no_attachment); the plug-in refuses a pipeline that has that
      // attachment (BINDING-ABI.md 3.7, checklist 5.1 step 12).  Measured need: CA's
      // 02_PBGRA_Xgfc fragment, whose [[color(1)]] is gated by
      // frg_has_color1 = (fc_generic && fc_attachment_count > 1) || fc_dest_index == 1 with the
      // uchar fc_dest_index unset, on a pipeline with one colour attachment.
      int loc = locValue(a);
      if (loc < 0 || loc >= ABI_MAX_RTS) die(spec.ambiguousPredicates.at(a.predGlobal));
      if (opt->rtClass[loc]) die(spec.ambiguousPredicates.at(a.predGlobal) + " (colour attachment " + std::to_string(loc) + " is an XR attachment of this pipeline)");
      a.active = a.present = false; a.location = loc;
      if (std::find(R.requires_no_attachment.begin(), R.requires_no_attachment.end(), loc) == R.requires_no_attachment.end())
        R.requires_no_attachment.push_back(loc);
      // verify5 minor: name a dual-source output [[color(n), index(1)]] as such (the conservative
      // requires_no_attachment entry for n is kept: whether its blend state reads SRC1 is not in the key)
      R.warnings.push_back("[[color(" + std::to_string(loc) + (a.dualIndex ? "), index(" + std::to_string(a.dualIndex) : std::string()) + ")]] is gated by " + a.predGlobal + ", which depends on the value of an unset function constant: "
                           "not written; valid only for a pipeline without colour attachment " + std::to_string(loc) + " (BINDING-ABI.md 3.7)");
      continue;
    }
    if (a.gated) a.active = a.present = gatedPresent(a, "output");
    if (a.active) a.location = locValue(a);
  }
  for (ArgInfo &a : inArgs) {
    Argument *A = F->getArg(a.argno);
    a.used = !A->use_empty();
    // Specialization can remove every read of a declared framebuffer input.
    if (a.used && a.kind == "air.render_target" && !opt->coherentFramebufferFetch)
      die("framebuffer fetch requires a backend resource contract");
    if (a.gated) a.present = gatedPresent(a, "argument");
    a.active = a.present || a.used;
    if (a.active) a.location = locValue(a);
    if (a.used && !a.present) {
      // The argument is absent in Metal's reflection (predicate false, or it depends on an unset
      // constant) but the specialised code still reads it.  Metal then reads whatever the app
      // bound at that index.  ABI v3: the binding keeps its slot with present=false, and the
      // command stream binds the app's object at that Metal index, or the driver's zero buffer /
      // null descriptor (BINDING-ABI.md 3.7).  Informational, not a refusal.
      R.warnings.push_back("argument " + a.argName + " is absent (function-constant predicate false or unset) but the code reads it: bind-through");
    }
  }
  // Varying slots: deterministic, sorted by name (BINDING-ABI.md section 4).  VS and FS are
  // linked by name, never by slot.
  std::set<std::string> names;
  if (stage == MESA_SHADER_VERTEX) { for (auto &a : outArgs) if (a.active && a.kind == "air.vertex_output") names.insert(a.name); }
  if (stage == MESA_SHADER_FRAGMENT) { for (auto &a : inArgs) if (a.active && a.kind == "air.fragment_input") names.insert(a.name); }
  for (auto &n : names) { int sl = varyingSlot.size(); varyingSlot[n] = sl; }
  if (varyingSlot.size() > 32) die("more than 32 varyings");

  // Outputs: return value (vertex outputs / render targets).
  Type *RT = F->getReturnType();
  std::vector<Type *> rts;
  if (auto *ST = dyn_cast<StructType>(RT)) for (Type *e : ST->elements()) rts.push_back(e);
  else if (!RT->isVoidTy()) rts.push_back(RT);
  if (rts.size() != outArgs.size()) die("output metadata does not match the return type");
  std::set<std::pair<int, int>> colorOutputs;
  bool appDual = false;
  for (auto &a : outArgs) if (a.active && a.kind == "air.render_target") {
    if (a.dualIndex < 0 || a.dualIndex > 1 || (a.dualIndex == 1 && a.location != 0))
      die("dual-source output requires [[color(0), index(1)]] (index must be 0 or 1)");
    if (!colorOutputs.insert({a.location, a.dualIndex}).second)
      die("duplicate colour output at colour " + std::to_string(a.location) + " index " + std::to_string(a.dualIndex));
    appDual |= a.dualIndex == 1;
    if (!a.dualIndex) writtenRts++;
  }
  // XR lowering may synthesize its own secondary colour; app-provided source1 has raw,
  // independent semantics and cannot be substituted by the XR conversion path.
  if (appDual && opt->rtClass[0]) die("app dual-source output on an XR attachment requires the conversion-blit path");
  for (unsigned i = 0; i < outArgs.size(); i++) {
    ArgInfo &a = outArgs[i];
    if (!a.active) {                                 // function-constant-gated output switched off
      for (unsigned c = 0; c < nflat(rts[i]); c++) outs.push_back({nullptr, c});
      report += "  out  " + a.kind + " " + a.name + " (function constant off)\n";
      continue;
    }
    int loc;
    if (a.kind == "air.position") loc = VARYING_SLOT_POS;
    else if (a.kind == "air.vertex_output") loc = VARYING_SLOT_VAR0 + varyingSlot.at(a.name);
    else if (a.kind == "air.render_target") {
      if (a.location < 0 || a.location >= ABI_MAX_RTS) die("render target index " + std::to_string(a.location) + " out of range");
      loc = FRAG_RESULT_DATA0 + a.location;
    }
    else if (a.kind == "air.depth") { loc = FRAG_RESULT_DEPTH; R.writes_depth = true; }
    else if (a.kind == "air.point_size") { loc = VARYING_SLOT_PSIZ; R.writes_point_size = true; }
    else if (a.kind == "air.sample_mask") loc = FRAG_RESULT_SAMPLE_MASK;
    else die("output kind " + a.kind);
    bool rt = a.kind == "air.render_target";
    nir_variable *v = mkvar(nir_var_shader_out, rts[i], loc, a.kind.c_str(), rt || a.kind == "air.sample_mask");
    if (rt) {
      // Mesa represents source1 at the same DATA0 location, distinguished by Index.
      v->data.index = a.dualIndex;
      if (a.dualIndex) s->info.fs.color_is_dual_source = true;
      if (opt->rtClass[a.location]) setupRtLowering(a.location, v, true);
      AirRenderTarget t; t.index = a.location; t.dual_index = a.dualIndex; t.comps = glsl_get_vector_elements(v->type);
      t.base = baseName(glsl_get_base_type(v->type)); t.written = true; R.render_targets.push_back(t);
    }
    if (a.kind == "air.vertex_output") {
      AirVarying vy; vy.name = a.name; vy.slot = varyingSlot.at(a.name); vy.comps = glsl_get_vector_elements(v->type);
      vy.bits = glsl_get_bit_size(v->type); vy.base = baseName(glsl_get_base_type(v->type)); vy.interp = a.interp; vy.sampling = a.sampling;
      R.varyings.push_back(vy);
      // VPC exports select full registers: SP_VS_OUTPUT_REG has no half-register bit.
      // Keep the AIR interface's logical type above, and keep half arithmetic in
      // the function. terminator() widens the final value at the output store.
      if (glsl_get_bit_size(v->type) < 32) {
        glsl_base_type transport = glsl_base_type_is_integer(glsl_get_base_type(v->type)) ? GLSL_TYPE_UINT : GLSL_TYPE_FLOAT;
        v->type = glsl_vector_type(transport, glsl_get_vector_elements(v->type));
      }
    }
    for (unsigned c = 0; c < nflat(rts[i]); c++) outs.push_back({v, c});
    report += "  out  " + a.kind + " " + a.name + " -> location " + std::to_string(loc) + "\n";
  }
  // Sampler slots used by API sampler arguments, then constexpr samplers in the LOWEST free slots
  // (Metal: at most 16 samplers per function including constexpr ones).  ABI v4 (verify3 item 3):
  // v3 packed them downward from S#15, so every variant with a constexpr sampler needed NSAMP 16
  // (and, with the counts tied, NTEX 16): 86% of the sweep loaded 16 T# + 16 S# per draw.
  uint32_t apiMask = 0;
  for (auto &a : inArgs) if (a.active && a.kind == "air.sampler") {
    if (a.location < 0 || a.location + a.count > ABI_MAX_SAMPLERS) die("sampler index " + std::to_string(a.location + a.count - 1) + " >= 16");
    for (int k = 0; k < a.count; k++) apiMask |= 1u << (a.location + k);
  }
  {
    std::vector<GlobalVariable *> cs;
    // Extracted AIR retains sampler globals in llvm.compiler.used even when
    // this entry never samples. Only executable uses in the specialized,
    // inlined entry require a backend sampler binding.
    auto usedByEntry = [&](const Value *root) {
      std::set<const Value *> seen;
      std::function<bool(const Value *)> visit = [&](const Value *value) {
        if (!seen.insert(value).second) return false;
        for (const User *user : value->users()) {
          if (auto *instruction = dyn_cast<Instruction>(user)) {
            if (instruction->getFunction() == F) return true;
          } else if (isa<Constant>(user) && visit(user)) return true;
        }
        return false;
      };
      return visit(root);
    };
    for (GlobalVariable &G : M.globals())
      if (G.getName().starts_with("__air_sampler_state") && usedByEntry(&G)) cs.push_back(&G);
    std::sort(cs.begin(), cs.end(), [](GlobalVariable *x, GlobalVariable *y) { return x->getName() < y->getName(); });
    int next = 0;
    for (GlobalVariable *G : cs) {
      while (next < ABI_MAX_SAMPLERS && (apiMask >> next) & 1) next++;
      if (next >= ABI_MAX_SAMPLERS) die("more than 16 samplers (API + constexpr) in one function");
      constSamplers[G] = next;
      R.constexpr_sampler_mask |= 1u << next;
      // Native Metal specialization may lower the two-word AIR sampler
      // array to its packed i64 state. Keep the same decoder and identity.
      Constant *initial = G->getInitializer();
      uint64_t w0 = 0, w1 = 0;
      if (auto *word = dyn_cast<ConstantInt>(initial)) {
        if (!word->getType()->isIntegerTy(64)) die("constexpr sampler scalar is not i64");
        w0 = word->getZExtValue();
      } else if (auto *array = dyn_cast<ConstantDataArray>(initial)) {
        if (!array->getElementType()->isIntegerTy(64) || !array->getNumElements() || array->getNumElements() > 2)
          die("constexpr sampler array must contain one or two i64 words");
        w0 = array->getElementAsInteger(0);
        if (array->getNumElements() > 1) w1 = array->getElementAsInteger(1);
      } else {
        die("constexpr sampler initialiser is not an i64 state or constant array");
      }
      AirBinding bd; bd.kind = "constexpr_sampler"; bd.slot = next; bd.arg_name = G->getName().str();
      bd.sampler_word = w0;
      // unique id: first 8 bytes (big-endian) of SHA-256("AIRSAMP1" || w0 || w1), little-endian words
      SHA256 h; uint8_t buf[24]; memcpy(buf, "AIRSAMP1", 8); memcpy(buf + 8, &bd.sampler_word, 8); memcpy(buf + 16, &w1, 8);
      h.update(ArrayRef<uint8_t>(buf, 24)); auto dg = h.final();
      for (int i = 0; i < 8; i++) bd.unique_id = (bd.unique_id << 8) | dg[i];
      bd.sampler = decodeSampler(w0, w1, isa<ConstantInt>(initial));
      R.bindings.push_back(bd);
      char buf2[160]; snprintf(buf2, sizeof buf2, "  constexpr sampler %s = 0x%016llx -> S#%d (unique id 0x%016llx)\n",
                               G->getName().str().c_str(), (unsigned long long)bd.sampler_word, next, (unsigned long long)bd.unique_id);
      report += buf2;
      next++;
    }
  }
  // Inputs.
  for (ArgInfo &a : inArgs) {
    Argument *A = F->getArg(a.argno);
    std::string line = "  in   #" + std::to_string(a.argno) + " " + a.kind;
    if (!a.active) { report += line + " (function constant off)\n"; continue; }
    if (a.kind == "air.imageblock") {
      if (imageblockPixelBytes || a.used) die("multiple or directly used imageblock arguments unsupported");
      imageblockPixelBytes=a.imageblockBytes;
      if(a.imageblockImplicit) {
        implicitImageblock=true;
        AirBinding bd;bd.kind="storage_texture";bd.metal_index=0;bd.slot=opt->implicitImageblockSlot;
        bd.arg_name=a.argName;bd.type_name="implicit attachment0";bd.access="read_write";R.bindings.push_back(bd);
        report+=line+" (attachment-backed tile emulation)\n";continue;
      }
      imageblockBase=(sharedSize+15)&~15u;
      sharedSize=imageblockBase+opt->imageblockWidth*opt->imageblockHeight*imageblockPixelBytes;
      report+=line+" (explicit compute shared storage)\n";
      continue;
    }
    if (a.kind == "air.vertex_input") {
      if (a.used) {
        nir_variable *v = mkvar(nir_var_shader_in, A->getType(), VERT_ATTRIB_GENERIC0 + a.location, "attr");
        vals[A] = coerce(split(nir_load_var(&b, v)), A->getType());
        AirAttribute at; at.index = a.location; at.comps = glsl_get_vector_elements(v->type); at.bits = glsl_get_bit_size(v->type);
        at.base = baseName(glsl_get_base_type(v->type)); R.attributes.push_back(at);
      }
      line += " attribute " + std::to_string(a.location);
    } else if (a.kind == "air.fragment_input") {
      nir_variable *v = mkvar(nir_var_shader_in, A->getType(), VARYING_SLOT_VAR0 + varyingSlot.at(a.name), a.name.c_str());
      v->data.interpolation = a.interp == "flat" ? INTERP_MODE_FLAT : a.interp == "no_perspective" ? INTERP_MODE_NOPERSPECTIVE : INTERP_MODE_SMOOTH;
      v->data.centroid = a.sampling == "centroid"; v->data.sample = a.sampling == "sample";
      if (a.used) vals[A] = coerce(split(nir_load_var(&b, v)), A->getType());
      AirVarying vy; vy.name = a.name; vy.slot = varyingSlot.at(a.name); vy.comps = glsl_get_vector_elements(v->type);
      vy.bits = glsl_get_bit_size(v->type); vy.base = baseName(glsl_get_base_type(v->type)); vy.interp = a.interp; vy.sampling = a.sampling;
      R.varyings.push_back(vy);
      line += " " + a.name + " varying slot " + std::to_string(vy.slot) + " " + a.interp;
    } else if (a.kind == "air.position" && stage == MESA_SHADER_FRAGMENT) {
      if (a.used) { vals[A] = coerce(split(nir_load_frag_coord(&b)), A->getType()); R.sysvals.push_back("frag_coord"); }
    } else if (a.kind == "air.render_target") {        // framebuffer fetch: read the colour attachment
      if (a.location < 0 || a.location >= ABI_MAX_RTS) die("framebuffer-fetch colour index " + std::to_string(a.location) + " out of range");
      if (a.used) {
        nir_variable *v = nullptr;
        for (auto &o : outs) if (o.first && !o.first->data.index && o.first->data.location == (int)(FRAG_RESULT_DATA0 + a.location)) v = o.first;
        if (!v) {
          v = mkvar(nir_var_shader_out, A->getType(), FRAG_RESULT_DATA0 + a.location, "fbfetch", true);
          AirRenderTarget t; t.index = a.location; t.comps = glsl_get_vector_elements(v->type);
          t.base = baseName(glsl_get_base_type(v->type)); t.written = false; R.render_targets.push_back(t);
        }
        for (auto &t : R.render_targets) if (t.index == a.location && !t.dual_index) t.fb_fetch = true;
        v->data.fb_fetch_output = 1;
        v->data.access |= ACCESS_COHERENT;
        s->info.fs.uses_fbfetch_output = true;
        R.uses_fb_fetch = true;
        if (opt->rtClass[a.location]) {
          // framebuffer fetch of an XR attachment: decode the view's u-domain value
          if (!rtLow.count(a.location)) setupRtLowering(a.location, v, false);
          unsigned cls = rtLow[a.location].cls;
          std::vector<nir_def *> u = split(nir_load_var(&b, v)), d;
          for (unsigned c = 0; c < u.size(); c++)
            d.push_back(c == 3 && cls == AIR_FMT_XR10_BGR32 ? nir_imm_float(&b, 1.0) : xrDecode(cls, u[c]));
          vals[A] = coerce(d, A->getType());
        } else
        vals[A] = coerce(split(nir_load_var(&b, v)), A->getType());
        AirBinding bd; bd.kind = "fb_fetch"; bd.metal_index = a.location; bd.slot = ABI_FB_READ_SLOT + a.location;
        bd.arg_name = a.argName; bd.type_name = a.typeName; bd.present = a.present; R.bindings.push_back(bd);
      }
      line += " (framebuffer fetch, colour " + std::to_string(a.location) + (a.used ? "" : ", unused") + ")";
    } else if (a.kind == "air.buffer") {
      PtrVal p{};
      AirBinding bd; bd.metal_index = a.location; bd.arg_name = a.argName; bd.type_name = a.typeName; bd.used = a.used;
      bd.present = a.present;
      if (a.location < 0 || a.location > 30) die("buffer index " + std::to_string(a.location) + " out of range");
      if (a.addrspace == 2) {
        p.kind = PtrVal::UBO; p.index = a.location; if (a.used) maxUbo = std::max(maxUbo, a.location);
        bd.kind = "ubo"; bd.slot = a.location; bd.minimum_bytes = a.bufferSize;
      } else if (a.addrspace == 1) {   // device buffer: 64-bit GPU VA from the device-address table (UBO driver_table_ubo, ABI v6)
        p.kind = PtrVal::GLOBAL;
        if (a.used) {
          _nir_load_ubo_indices ix = {}; ix.align_mul = 8; ix.range = ~0u;
          p.addr64 = nir_pack_64_2x32(&b, _nir_build_load_ubo(&b, 2, 32, nir_imm_int(&b, driverTableUbo()), nir_imm_int(&b, 8 * a.location), ix));
          maxUbo = std::max(maxUbo, R.driver_table_ubo);
        }
        bd.kind = "device_buffer"; bd.slot = 8 * a.location;
      } else if (a.addrspace == 3) {
        // threadgroup(n) buffer argument (setThreadgroupMemoryLength:atIndex:).  Its size is only
        // known at dispatch, so it lives after the static threadgroup memory at a byte offset the
        // command stream writes into the driver table (UBO driver_table_ubo) at 256 + 4n (BINDING-ABI.md 3.8).
        if (stage != MESA_SHADER_COMPUTE) die("threadgroup buffer argument in a " + std::string(stage == MESA_SHADER_VERTEX ? "vertex" : "fragment") + " function (tile shaders are not in ABI v5)");
        p.kind = PtrVal::SHARED;
        if (a.used) {
          _nir_load_ubo_indices ix = {}; ix.align_mul = 4; ix.range = ~0u;
          tgBase[A] = _nir_build_load_ubo(&b, 1, 32, nir_imm_int(&b, driverTableUbo()), nir_imm_int(&b, ABI_TG_TABLE_OFFSET + 4 * a.location), ix);
          maxUbo = std::max(maxUbo, R.driver_table_ubo);
        }
        bd.kind = "threadgroup_buffer"; bd.slot = ABI_TG_TABLE_OFFSET + 4 * a.location;
        p.off = a.used ? tgBase[A] : nir_imm_int(&b, 0);
        ptrs[A] = p; R.bindings.push_back(bd);
        report += line + " threadgroup(" + std::to_string(a.location) + ") -> shared memory at driver-table offset\n";
        continue;
      } else die("buffer in address space " + std::to_string(a.addrspace) + " as an argument");
      p.off = nir_imm_int(&b, 0);
      ptrs[A] = p;
      R.bindings.push_back(bd);
      line += " buffer(" + std::to_string(a.location) + ") addrspace " + std::to_string(a.addrspace) +
              (a.addrspace == 2 ? " -> UBO" : " -> global (VA from UBO31)");
    } else if (a.kind == "air.texture" || a.kind == "air.sampler") {
      // array<texture.., N> / array<sampler, N> [[texture(n)]] is a byval [N x handle] argument whose elements are
      // texture(n .. n+N-1) (sampler(n ..)), each bound on its own as Metal binds them.
      bool texture = a.kind == "air.texture";
      Type *byval = A->getType()->isPointerTy() && A->hasByValAttr() ? A->getParamByValType() : nullptr;
      if (byval && !(isa<ArrayType>(byval) && (int)cast<ArrayType>(byval)->getNumElements() == a.count))
        die(a.kind + " argument #" + std::to_string(a.argno) + " passed as " + str(A) + " with " + std::to_string(a.count) + " elements in its metadata");
      if (!byval && a.count != 1) die(a.kind + " array argument #" + std::to_string(a.argno) + " not passed by value");
      if (byval) {
        PtrVal p{PtrVal::HANDLES}; p.index = a.location; p.count = a.count; p.samplers = !texture; p.off = nir_imm_int(&b, 0);
        ptrs[A] = p;
      }
      for (int k = 0; k < a.count; k++) {
        const int loc = a.location + k;
        if (!texture) {
          if (!byval) smp[A] = loc;
          line += " sampler(" + std::to_string(loc) + ")";
          AirBinding bd; bd.kind = "sampler"; bd.metal_index = bd.slot = loc; bd.arg_name = a.argName;
          bd.used = a.used; bd.present = a.present; R.bindings.push_back(bd);
          continue;
        }
        if (loc < 0 || loc >= maxTextures(*opt))
          die("texture index " + std::to_string(loc) + " outside [0, " + std::to_string(maxTextures(*opt)) + ")" +
              (opt->pluginAddressTable ? " (the plugin's texture bindings)" : " (ABI v1 non-bindless T# limit)"));
        if (!byval) tex[A] = loc;
        line += " texture(" + std::to_string(loc) + ")";
        // access::read_write is a storage image whose reads are coherent image loads.
        if (a.access == "read_write") {
          if (loc >= 16 || opt->storageFormat[loc] == AIR_STORAGE_UNKNOWN)
            die("texture(" + std::to_string(loc) + ") with access::read_write requires a declared storage format");
          readWriteTextures.insert(loc);
        }
        // access::write -> ir3 image (IBO) n, BINDING-ABI.md 3.3; sample/read -> T# n
        if (a.access == "write" || a.access == "read_write") storageTextures.insert(loc);
        AirBinding bd; bd.kind = a.access == "write" || a.access == "read_write" ? "storage_texture" : "texture"; bd.metal_index = bd.slot = loc; bd.arg_name = a.argName;
        bd.type_name = a.typeName; bd.access = a.access; bd.used = a.used; bd.present = a.present; R.bindings.push_back(bd);
      }
    } else if (!a.used) { line += " (unused)"; }
    else if (a.kind == "air.vertex_id") { vals[A] = coerce({nir_load_vertex_id(&b)}, A->getType()); R.sysvals.push_back("vertex_id"); }
    // Metal [[instance_id]] includes baseInstance (like Vulkan InstanceIndex); NIR load_instance_id is zero-based.
    else if (a.kind == "air.instance_id") { vals[A] = coerce({nir_iadd(&b, nir_load_instance_id(&b), nir_load_base_instance(&b))}, A->getType()); R.sysvals.push_back("instance_id"); }
    else if (a.kind == "air.base_vertex") { vals[A] = coerce({nir_load_base_vertex(&b)}, A->getType()); R.sysvals.push_back("base_vertex"); }
    else if (a.kind == "air.base_instance") { vals[A] = coerce({nir_load_base_instance(&b)}, A->getType()); R.sysvals.push_back("base_instance"); }
    else if (a.kind == "air.front_facing") { vals[A] = {nir_load_front_face(&b, 1)}; R.sysvals.push_back("front_facing"); }
    else if (a.kind == "air.sample_id") { vals[A] = coerce({nir_load_sample_id(&b)}, A->getType()); R.sysvals.push_back("sample_id"); }
    else if (a.kind == "air.point_coord") {
      nir_variable *v = mkvar(nir_var_shader_in, A->getType(), VARYING_SLOT_PNTC, "pntc");
      vals[A] = coerce(split(nir_load_var(&b, v)), A->getType()); R.sysvals.push_back("point_coord");
    }
    else if (a.kind == "air.thread_position_in_grid") vals[A] = coerce(split(nir_load_global_invocation_id(&b, 32)), A->getType());
    else if (a.kind == "air.thread_position_in_threadgroup") vals[A] = coerce(split(nir_load_local_invocation_id(&b)), A->getType());
    else if (a.kind == "air.threadgroup_position_in_grid") vals[A] = coerce(split(nir_load_workgroup_id(&b)), A->getType());
    else if (a.kind == "air.threads_per_threadgroup") vals[A] = coerce(split(nir_load_workgroup_size(&b)), A->getType());
    else if (a.kind == "air.threadgroups_per_grid") vals[A] = coerce(split(nir_load_num_workgroups(&b)), A->getType());
    else if (a.kind == "air.threads_per_grid")
      vals[A] = coerce(split(opt->gridSizeIntrinsic ? nir_load_global_size(&b, 32)
                                                    : nir_imul(&b, nir_load_num_workgroups(&b), nir_load_workgroup_size(&b))), A->getType());
    else if (a.kind == "air.thread_index_in_threadgroup") vals[A] = coerce({nir_load_local_invocation_index(&b)}, A->getType());
    else if (a.kind == "air.threads_per_simdgroup") vals[A] = coerce({nir_load_subgroup_size(&b)}, A->getType());
    else if (a.kind == "air.thread_index_in_simdgroup") vals[A] = coerce({nir_load_subgroup_invocation(&b)}, A->getType());
    else if (a.kind == "air.simdgroup_index_in_threadgroup") vals[A] = coerce({nir_load_subgroup_id(&b)}, A->getType());
    else if (a.kind == "air.simdgroups_per_threadgroup") vals[A] = coerce({nir_load_num_subgroups(&b)}, A->getType());
    else if (a.kind == "air.thread_index_in_quadgroup") vals[A] = coerce({nir_iand_imm(&b, nir_load_subgroup_invocation(&b), 3)}, A->getType());
    else die("input kind " + a.kind);
    report += line + "\n";
  }
}
