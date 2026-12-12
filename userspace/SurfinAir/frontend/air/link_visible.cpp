// SPDX-License-Identifier: MIT
// Visible-function references resolved from the pipeline's linked functions (MTLLinkedFunctions).
// Part of src/air2ir3.cpp's translation unit, #included from it in order; not compiled on its own.
//
// A function that calls an `extern [[visible]]` function declares a stub (`@<symbol>.MTL_VISIBLE_FN_REF`, section
// "air.externally_defined") and names it in !air.visible_function_references with the symbol the pipeline supplies:
// RenderBox's custom_effect_fragment calls custom_fn, which IconRendering's clampToEdges_v1 becomes through
// MTLFunctionDescriptor.specializedName. The SPIR-V route replaces each stub with the symbol and appends the linked
// function's module (translator linked_functions.rs specialize_visible_function_references); here the linked function
// is cloned into the module with what it references, and the stub's uses call the clone, which the inliner then
// inlines as it does every other defined function. A reference no linked function supplies keeps its stub (bsn's
// prescan names it). The frontend links only from bitcode readers and TransformUtils: the Surface's x86_64 LLVM
// archive carries no Linker or BitWriter.

static std::vector<std::pair<Function *, std::string>> visibleReferences(Module &M) {
  std::vector<std::pair<Function *, std::string>> r;
  if (NamedMDNode *N = M.getNamedMetadata("air.visible_function_references"))
    for (MDNode *E : N->operands()) {
      if (E->getNumOperands() < 3) continue;
      auto *tag = dyn_cast_or_null<MDString>(E->getOperand(0).get());
      auto *v = dyn_cast_or_null<ValueAsMetadata>(E->getOperand(1).get());
      auto *sym = dyn_cast_or_null<MDString>(E->getOperand(2).get());
      auto *stub = v ? dyn_cast<Function>(v->getValue()->stripPointerCasts()) : nullptr;
      if (!tag || tag->getString() != "air.visible_function_reference" || !stub || !sym) continue;
      r.emplace_back(stub, sym->getString().str());
    }
  return r;
}

namespace {
// Maps the globals a linked function references into the destination module: declarations by name, defined helper
// functions and global variables as internal copies.
struct LinkMaterializer : ValueMaterializer {
  Module &D; ValueToValueMapTy &VM; std::string from;
  LinkMaterializer(Module &d, ValueToValueMapTy &vm, std::string f) : D(d), VM(vm), from(std::move(f)) {}
  Value *materialize(Value *V) override {
    auto *G = dyn_cast<GlobalValue>(V);
    if (!G) return nullptr;
    if (isa<GlobalAlias>(G) || isa<GlobalIFunc>(G)) die("linked function " + from + " references alias " + G->getName().str());
    if (auto *F = dyn_cast<Function>(G)) {
      if (F->isDeclaration()) {
        Function *E = D.getFunction(F->getName());
        if (E && E->getFunctionType() != F->getFunctionType())
          die("linked function " + from + " declares " + F->getName().str() + " with another type than the module");
        if (E) return E;
        Function *N = Function::Create(F->getFunctionType(), F->getLinkage(), F->getAddressSpace(), F->getName(), &D);
        N->copyAttributesFrom(F);
        return N;
      }
      Function *N = Function::Create(F->getFunctionType(), GlobalValue::InternalLinkage, F->getAddressSpace(), F->getName() + ".linked", &D);
      N->copyAttributesFrom(F); N->setLinkage(GlobalValue::InternalLinkage); N->setVisibility(GlobalValue::DefaultVisibility);
      VM[F] = N;
      cloneBody(N, F);
      return N;
    }
    auto *GV = cast<GlobalVariable>(G);
    if (GV->getName() == "llvm.global_ctors" || GV->getName() == "llvm.global_dtors" || GV->getName().starts_with("llvm."))
      die("linked function " + from + " references " + GV->getName().str());
    // A copy keeps the name's prefix (__air_sampler_state.N stays a constexpr sampler for the translator).
    auto *N = new GlobalVariable(D, GV->getValueType(), GV->isConstant(), GlobalValue::InternalLinkage, nullptr, GV->getName(),
                                 nullptr, GV->getThreadLocalMode(), GV->getAddressSpace());
    N->copyAttributesFrom(GV); N->setLinkage(GlobalValue::InternalLinkage); N->setVisibility(GlobalValue::DefaultVisibility);
    VM[GV] = N;
    if (GV->hasInitializer()) N->setInitializer(MapValue(GV->getInitializer(), VM, RF_None, nullptr, this));
    return N;
  }
  void cloneBody(Function *N, const Function *F) {
    auto ai = N->arg_begin();
    for (const Argument &a : F->args()) { ai->setName(a.getName()); VM[&a] = &*ai++; }
    SmallVector<ReturnInst *, 8> returns;
    CloneFunctionInto(N, F, VM, CloneFunctionChangeType::DifferentModule, returns, "", nullptr, nullptr, this);
  }
};
}  // namespace

static void linkVisibleFunctions(Module &M, const std::vector<AirLinkedFunction> &linked) {
  if (linked.empty()) return;
  std::vector<std::unique_ptr<Module>> sources;          // live until every clone is made (one context)
  std::map<std::string, Function *> clones;               // symbol -> its clone in M
  std::vector<std::pair<Function *, std::string>> work = visibleReferences(M);
  std::set<std::string> unresolved;
  while (!work.empty()) {
    auto [stub, symbol] = work.back(); work.pop_back();
    Function *def = nullptr;
    if (auto it = clones.find(symbol); it != clones.end()) def = it->second;
    else {
      const AirLinkedFunction *lf = nullptr;
      for (const auto &l : linked) if (l.symbol == symbol) { lf = &l; break; }
      if (!lf) { unresolved.insert(symbol); continue; }
      MemoryBufferRef ref(StringRef(lf->bitcode.data(), lf->bitcode.size()), "linked");
      auto parsed = parseBitcodeFile(ref, M.getContext());
      if (!parsed) die("linked function " + lf->function + ": bitcode parse failed: " + toString(parsed.takeError()));
      std::unique_ptr<Module> L = std::move(*parsed);
      Function *S = L->getFunction(lf->function);
      if (!S || S->isDeclaration()) die("linked function " + lf->function + " is not defined in its module");
      if (NamedMDNode *fc = L->getNamedMetadata("air.function_constants"); fc && fc->getNumOperands())
        die("linked function " + lf->function + " declares function constants, which the NIR route does not carry into a link");
      if (GlobalVariable *ct = L->getGlobalVariable("llvm.global_ctors"))
        if (auto *init = ct->hasInitializer() ? ct->getInitializer() : nullptr; init && !init->isNullValue() && !isa<ConstantAggregateZero>(init))
          die("linked function " + lf->function + " has a static initialiser, which the NIR route does not carry into a link");
      ValueToValueMapTy VM;
      LinkMaterializer mat(M, VM, lf->function);
      def = Function::Create(S->getFunctionType(), GlobalValue::InternalLinkage, S->getAddressSpace(), symbol + ".linked", &M);
      def->copyAttributesFrom(S); def->setLinkage(GlobalValue::InternalLinkage); def->setVisibility(GlobalValue::DefaultVisibility);
      def->setSection("");
      VM[S] = def;
      mat.cloneBody(def, S);
      clones[symbol] = def;
      for (auto &[lstub, lsym] : visibleReferences(*L))      // the linked function's own references, now stubs in M
        if (auto it = VM.find(lstub); it != VM.end())
          if (auto *mstub = dyn_cast<Function>(it->second)) work.emplace_back(mstub, lsym);
      sources.push_back(std::move(L));
    }
    if (stub->getFunctionType() != def->getFunctionType())
      die("linked function for " + symbol + " has another signature than the function's reference to it");
    stub->replaceAllUsesWith(def);
    if (stub->use_empty() && stub->getParent() == &M) stub->eraseFromParent();
  }
  // Keep the references no linked function supplies; drop the list when every one resolved.
  if (NamedMDNode *N = M.getNamedMetadata("air.visible_function_references")) {
    std::vector<MDNode *> keep;
    for (MDNode *E : N->operands()) {
      auto *v = E->getNumOperands() >= 3 ? dyn_cast_or_null<ValueAsMetadata>(E->getOperand(1).get()) : nullptr;
      auto *sym = E->getNumOperands() >= 3 ? dyn_cast_or_null<MDString>(E->getOperand(2).get()) : nullptr;
      if (v && sym && unresolved.count(sym->getString().str())) keep.push_back(E);
    }
    N->eraseFromParent();
    if (!keep.empty()) { NamedMDNode *K = M.getOrInsertNamedMetadata("air.visible_function_references"); for (MDNode *E : keep) K->addOperand(E); }
  }
}
