// SPDX-License-Identifier: MIT
// Front-end entry points: entry lookup, function-constant resolution, air_frontend_mem, reflection JSON.
// Part of src/air2ir3.cpp's translation unit, #included from it in order; not compiled on its own.

// ---------------------------------------------------------------------- front end --
const char *air_format_class_name(unsigned c) {
  static const char *n[] = {"native", "xr10_bgr32", "xr10_bgra64", "xr10_rgb10a8_2p", "ycbcr10_packed", "xr10_srgb"};
  return c < AIR_FMT_CLASS_COUNT ? n[c] : "invalid";
}

AirFrontendResult air_frontend(const char *path, const AirOptions &o, const nir_shader_compiler_options *nopts) {
  auto buf = MemoryBuffer::getFile(path);
  if (!buf) die(std::string("cannot read input ") + path);
  return air_frontend_mem((*buf)->getBufferStart(), (*buf)->getBufferSize(), o, nopts);
}

// Entry point via !air.vertex / !air.fragment / !air.kernel.  A metallib function module has
// exactly one entry; a .air from `metal -c` may have several (select with AirOptions::entry / --entry).
struct AirEntry { Function *F = nullptr; mesa_shader_stage stage = MESA_SHADER_NONE; const MDNode *ins = nullptr, *outs = nullptr; };
static AirEntry findEntry(Module *M, const AirOptions &o) {
  AirEntry e;
  for (auto [md, st] : {std::pair{"air.vertex", MESA_SHADER_VERTEX}, {"air.fragment", MESA_SHADER_FRAGMENT}, {"air.kernel", MESA_SHADER_COMPUTE}}) {
    if (NamedMDNode *N = M->getNamedMetadata(md)) {
      for (MDNode *E : N->operands()) {
        Function *C = cast<Function>(cast<ValueAsMetadata>(E->getOperand(0))->getValue());
        if (!o.entry.empty() ? C->getName() != o.entry : (e.F != nullptr || (o.expectStage >= 0 && (int)st != o.expectStage))) continue;
        e.F = C; e.stage = st;
        if (st == MESA_SHADER_COMPUTE) { e.ins = cast<MDNode>(E->getOperand(2)); e.outs = nullptr; }
        else { e.outs = cast<MDNode>(E->getOperand(1)); e.ins = cast<MDNode>(E->getOperand(2)); }
      }
    }
  }
  if (!e.F && !o.entry.empty()) die("entry point " + o.entry + " not found");
  if (!e.F) {
    if (M->getNamedMetadata("air.visible")) die("no AIR entry point (visible/stitchable function: needs linking into a caller)");
    die("no AIR entry point");
  }
  if (o.expectStage >= 0 && o.expectStage != (int)e.stage)
    die("entry point " + e.F->getName().str() + " is a " + (e.stage == MESA_SHADER_VERTEX ? "vertex" : e.stage == MESA_SHADER_FRAGMENT ? "fragment" : "kernel") +
        " function, not the requested stage");
  return e;
}
// Function constants the module declares, with the values the caller set (by index or by name).
static std::vector<AirFc> resolveFcs(const std::vector<FcDecl> &decls, const AirOptions &o, const std::string &fn,
                                     std::map<int, std::vector<double>> &fc) {
  fc = o.fc;
  for (auto &kv : o.fcByName) {
    bool found = false;
    for (auto &d : decls) if (d.name == kv.first) { fc[d.index] = kv.second; found = true; }
    if (!found) fprintf(stderr, "air2ir3: warning: function constant '%s' not declared by %s (ignored)\n", kv.first.c_str(), fn.c_str());
  }
  std::vector<AirFc> r;
  for (auto &d : decls) {
    AirFc f; f.index = d.index; f.type = d.type; f.name = d.name; f.defined = fc.count(d.index) != 0;
    if (f.defined) fc[d.index] = fcCanon(d.type, fc.at(d.index));     // the value in the declared type (format 5)
    f.value = f.defined ? fc.at(d.index) : std::vector<double>{};
    r.push_back(f);
  }
  return r;
}
// texture(n) arguments the function DECLARES (gated or not): the draw-time texture classes of the
// other T# slots are not key material and do not reach the translator (CACHE-FORMAT.md 2.4).
static uint16_t declaredTextures(const std::vector<ArgInfo> &inArgs) {
  uint16_t m = 0;
  for (auto &a : inArgs) if (a.kind == "air.texture" && a.location >= 0)      // an array declares texture(n .. n+count-1)
    for (int k = a.location; k < a.location + a.count && k < 16; k++) m |= 1u << k;
  return m;
}
static int declaredUboMax(const std::vector<ArgInfo> &inArgs) {
  int m = -1;
  for (auto &a : inArgs) if (a.kind == "air.buffer" && a.addrspace == 2 && a.location >= 0 && a.location <= 30) m = std::max(m, a.location);
  return m;
}

// Mesa's NIR_PASS validates the whole shader after every pass in builds without NDEBUG (runtime v5's Mesa is
// debugoptimized): a debugging aid that was 27% of a generic CoreAnimation ubershader compile. Off, as in Mesa's release
// builds, unless NIR_DEBUG is set (left as the developer set it) or AIR2IR3_NIR_VALIDATE=1 (the regression tests).
// Set once, before the first shader is created; nir_debug is only read afterwards. A release Mesa (NDEBUG, the Surface
// userland) has neither nir_debug nor validation.
static void nirValidationPolicy() {
#ifndef NDEBUG
  static std::once_flag once;
  std::call_once(once, [] {
    nir_process_debug_variable();
    const char *v = getenv("AIR2IR3_NIR_VALIDATE");
    if (!getenv("NIR_DEBUG") && !(v && atoi(v))) nir_debug |= NIR_DEBUG_NOVALIDATE;
  });
#endif
}

AirFrontendResult air_frontend_mem(const void *bitcode, size_t size, const AirOptions &o0, const nir_shader_compiler_options *nopts) {
  nirValidationPolicy();
  for (auto cls : o0.rtClass) if (cls) die("target-specific render format lowering is unsupported");
  for (auto cls : o0.texClass) if (cls) die("target-specific texture format lowering is unsupported");
  LLVMContext Ctx;                        // one context per compile: no state shared between calls
  AirFrontendResult R;
  MemoryBufferRef mref(StringRef((const char *)bitcode, size), "air");
  auto modOr = parseBitcodeFile(mref, Ctx);
  if (!modOr) die("bitcode parse failed: " + toString(modOr.takeError()));
  std::unique_ptr<Module> MOwn = std::move(*modOr);
  Module *M = MOwn.get();
  linkVisibleFunctions(*M, o0.linked);
  if (auto *options = M->getNamedMetadata("air.compile_options"))
    for (auto *node : options->operands()) for (const auto &operand : node->operands())
      if (auto *value = dyn_cast<MDString>(operand.get()))
        if (value->getString() == "air.compile.fast_math_enable") R.fast_math = true;

  AirEntry E = findEntry(M, o0);
  Function *F = E.F; mesa_shader_stage stage = E.stage; const MDNode *ins = E.ins, *outsMd = E.outs;
  R.function = F->getName().str(); R.stage = stage; R.triple = M->getTargetTriple().str();

  // Metadata first (the specialiser may delete the globals it references).
  std::vector<ArgInfo> inArgs, outArgs;
  for (unsigned i = 0; outsMd && i < outsMd->getNumOperands(); i++) outArgs.push_back(parseArg(cast<MDNode>(outsMd->getOperand(i)), true));
  for (unsigned i = 0; ins && i < ins->getNumOperands(); i++) inArgs.push_back(parseArg(cast<MDNode>(ins->getOperand(i)), false));
  for (auto &a : inArgs) {
    if (a.argno < 0 || (unsigned)a.argno >= F->arg_size()) die("input argument index out of range");
    if (a.kind == "air.buffer") {
      auto *PT = dyn_cast<PointerType>(F->getArg(a.argno)->getType());
      if (!PT) die("buffer argument is not a pointer");
      int actual = (int)PT->getAddressSpace();
      if (a.addrspace >= 0 && a.addrspace != actual) die("buffer address-space metadata disagrees with pointer type");
      a.addrspace = actual;
    }
    if (a.kind == "air.imageblock") {
      if(a.imageblockImplicit) {
        if(stage!=MESA_SHADER_COMPUTE || !a.imageblockHalf4Attachment0 ||
           o0.implicitImageblockSlot<0 || o0.implicitImageblockSlot>=16 ||
           o0.storageFormat[o0.implicitImageblockSlot]!=AIR_STORAGE_FLOAT16)
          die("implicit imageblock requires compute half4 attachment0 RGBA16Float backing");
        for(const auto &other:inArgs)if(other.kind=="air.texture" && other.location<=o0.implicitImageblockSlot && o0.implicitImageblockSlot<other.location+other.count)
          die("implicit imageblock backing collides with texture binding");
        a.imageblockBytes=8;
      } else if (stage != MESA_SHADER_COMPUTE || !a.imageblockExplicit || a.imageblockBytes <= 0)
        die("imageblock requires compute explicit-layout metadata");
      if (!o0.imageblockWidth || !o0.imageblockHeight || o0.imageblockWidth > 65535 || o0.imageblockHeight > 65535 ||
          uint64_t(o0.imageblockWidth)*o0.imageblockHeight*unsigned(a.imageblockBytes) > 65536)
        die("imageblock requires positive geometry within 64 KiB");
    }
    // Argument buffers (air.indirect_buffer) and function tables carry nested resource tables: entries are reached
    // through pointer offsets and may name textures, samplers, buffers or nested indirect arguments, which this
    // frontend's flat binding ABI does not model. Refused at declaration until that layout mapping exists (README
    // "Argument buffers and indirect buffers").
    if (a.kind == "air.visible_function_table" || a.kind == "air.indirect_buffer")
      die("input kind " + a.kind + " (argument-buffer layout mapping is not implemented)");
  }
  R.declared_textures = declaredTextures(inArgs);
  R.declared_ubo_max = declaredUboMax(inArgs);
  if (R.declared_ubo_max > uboSlots(o0) - 1)
    die("constant buffer(" + std::to_string(R.declared_ubo_max) + "): selected resource contract supports only UBO 0.." + std::to_string(uboSlots(o0) - 1) +
        " and constant buffer n is UBO n (ABI v6, BINDING-ABI.md 3.1)", "constant-buffer-range");
  R.driver_table_ubo = R.declared_ubo_max + 1;
  AirOptions o = o0;
  for (int i = 0; i < 16; i++) if (!(R.declared_textures & (1u << i))) o.texClass[i] = 0;

  // Function constants: by index and by name.
  std::vector<FcDecl> decls = parseFcDecls(*M);
  std::map<int, std::vector<double>> fc;
  R.fcs = resolveFcs(decls, o, R.function, fc);
  SpecResult spec = specialize_and_inline(*M, F, decls, fc);
  // A linear NIR test chain for a large switch becomes deeply nested after
  // structurisation and can exceed backend execution-mask stacks. LLVM lowers
  // switches as balanced branch trees while preserving their phi edges.
  {
    FunctionAnalysisManager analyses;
    PassBuilder passes;
    passes.registerFunctionAnalyses(analyses);
    LowerSwitchPass().run(*F, analyses);
  }
  if (getenv("AIR2IR3_DUMP_LL")) { std::error_code ec; raw_fd_ostream os(getenv("AIR2IR3_DUMP_LL"), ec); M->print(os, nullptr); }

  glsl_type_singleton_init_or_ref();
  std::unique_ptr<Translator> T(new Translator(*M, F, stage, R, spec));
  T->inArgs = inArgs; T->outArgs = outArgs; T->opt = &o;
  for (int i = 0; i < 16; i++) if (o.texClass[i]) Translator::checkFormatClass(o.texClass[i], "texture(" + std::to_string(i) + ")");
  try { R.nir = T->run(nopts); }
  catch (...) { if (T->s) ralloc_free(T->s); glsl_type_singleton_decref(); throw; }
  glsl_type_singleton_decref();
  // discard_fragment -> demote
  nir_foreach_function_impl(impl, R.nir) nir_foreach_block(blk, impl) nir_foreach_instr(ins2, blk)
    if (ins2->type == nir_instr_type_intrinsic && nir_instr_as_intrinsic(ins2)->intrinsic == nir_intrinsic_demote) R.uses_discard = true;
  std::string impl;
  if (M->getGlobalVariable("llvm.global_ctors") || !spec.implicitVals.empty())
    impl += std::string("  static initialiser evaluated: ") + (spec.ctorEvaluated ? "yes" : "no") + "\n";
  for (auto &kv : spec.implicitVals) impl += "  implicit " + kv.first + " = " + std::to_string(kv.second) + "\n";
  if (spec.taintedPredicates) impl += "  unset function constants: " + std::to_string(spec.taintedPredicates) + " predicate(s) forced false (Metal semantics)\n";
  if (spec.unsetMarkers)
    impl += "  unset function constants in the body: " + std::to_string(spec.unsetMarkers) + " load(s), " + std::to_string(spec.unsetIndependent) +
            " use(s) independent of the value (folded); nothing decided by them\n";
  R.report = impl + T->report;
  return R;
}
