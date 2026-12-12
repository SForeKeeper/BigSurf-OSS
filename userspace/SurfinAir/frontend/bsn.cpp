// SPDX-License-Identifier: MIT
// C ABI of the frontend library (bsn.h): bsn_compile, bsn_link, bsn_free, bsn_build_id. No C++ exception leaves it.
#include "plugin_adapter.h"
#include "llvm/Bitcode/BitcodeReader.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/MemoryBuffer.h"
#include "glsl_types.h"
#include "util/half_float.h"
#include <cstddef>
#include <functional>
#include <cstdlib>
#include <cstring>
#include <new>
#include <set>
#include <string>

#define BSN_EXPORT extern "C" __attribute__((visibility("default")))

namespace {

void report(char *err, size_t len, const std::string &what) {
  if (!err || !len) return;
  size_t n = std::min(len - 1, what.size());
  memcpy(err, what.data(), n); err[n] = 0;
}
// a refusal's text is "[<code> @<site>] <what>" (bsn.h).
void report(char *err, size_t len, const AirError &e) { report(err, len, "[" + e.code + " @" + e.site + "] " + e.what()); }

// Constructs the NIR route does not carry, named before the frontend runs (design item 4: tessellation, mesh, linked
// externs and visible-function tables are refused).
void prescan(const void *bitcode, size_t len, const char *entry, const std::set<std::string> &supplied) {
  llvm::LLVMContext context;
  auto buffer = llvm::MemoryBuffer::getMemBuffer(llvm::StringRef((const char *)bitcode, len), "air", false);
  auto parsed = llvm::parseBitcodeFile(*buffer, context);
  if (!parsed) { llvm::consumeError(parsed.takeError()); return; }  // the frontend names the parse failure
  llvm::Module &M = **parsed;
  if (M.getNamedMetadata("air.mesh") || M.getNamedMetadata("air.object"))
    throw BsnRefusal(BSN_E_MESH, "mesh or object function: the NIR route carries vertex, fragment and kernel functions");
  std::function<bool(const llvm::MDNode *, const char *, int)> names = [&](const llvm::MDNode *node, const char *what, int depth) {
    if (!node || depth > 3) return false;
    for (const llvm::MDOperand &op : node->operands()) {
      if (auto *s = llvm::dyn_cast_or_null<llvm::MDString>(op.get())) { if (s->getString() == what) return true; }
      else if (auto *child = llvm::dyn_cast_or_null<llvm::MDNode>(op.get())) { if (names(child, what, depth + 1)) return true; }
    }
    return false;
  };
  for (const char *md : {"air.vertex", "air.fragment", "air.kernel"}) {
    llvm::NamedMDNode *list = M.getNamedMetadata(md);
    if (!list) continue;
    for (llvm::MDNode *e : list->operands()) {
      auto *v = e->getNumOperands() ? llvm::dyn_cast_or_null<llvm::ValueAsMetadata>(e->getOperand(0).get()) : nullptr;
      auto *f = v ? llvm::dyn_cast<llvm::Function>(v->getValue()->stripPointerCasts()) : nullptr;
      if (!f || (entry && *entry && f->getName() != entry)) continue;
      if (names(e, "air.patch", 0))
        throw BsnRefusal(BSN_E_TESSELLATION, "post-tessellation vertex function " + f->getName().str());
      if (names(e, "air.visible_function_table", 0) || names(e, "air.intersection_function_table", 0))
        throw BsnRefusal(BSN_E_VISIBLE_FUNCTION_TABLE, f->getName().str() + " takes a visible or intersection function table");
    }
  }
  std::set<const llvm::Function *> linkedStubs;   // visible-function references a linked function supplies
  if (llvm::NamedMDNode *refs = M.getNamedMetadata("air.visible_function_references"))
    for (llvm::MDNode *e : refs->operands()) {
      auto *v = e->getNumOperands() >= 3 ? llvm::dyn_cast_or_null<llvm::ValueAsMetadata>(e->getOperand(1).get()) : nullptr;
      auto *s = e->getNumOperands() >= 3 ? llvm::dyn_cast_or_null<llvm::MDString>(e->getOperand(2).get()) : nullptr;
      if (v && s && supplied.count(s->getString().str()))
        if (auto *f = llvm::dyn_cast<llvm::Function>(v->getValue()->stripPointerCasts())) linkedStubs.insert(f);
    }
  for (llvm::Function &f : M) {
    if (!f.isDeclaration() || f.isIntrinsic() || f.use_empty() || linkedStubs.count(&f)) continue;
    llvm::StringRef name = f.getName();
    if (name.starts_with("air.") || name.starts_with("llvm.")) continue;
    throw BsnRefusal(BSN_E_LINKED_EXTERN, "calls " + name.str() + ", which the library does not define (linked extern)");
  }
}

// MTLDataType families: scalar, then 2, 3, 4 components (corpus/recipe_census.py's table).
void decodeConstant(const bsn_constant &c, std::vector<double> &out) {
  struct Family { uint32_t base; int bytes; bool isFloat, isSigned; };
  static const Family families[] = {{3, 4, true, true}, {16, 2, true, true}, {29, 4, false, true}, {33, 4, false, false},
                                    {37, 2, false, true}, {41, 2, false, false}, {45, 1, false, true}, {49, 1, false, false},
                                    {53, 1, false, false}};
  const Family *fam = nullptr;
  for (auto &f : families) if (c.type >= f.base && c.type < f.base + 4) fam = &f;
  if (!fam) throw BsnRefusal(BSN_E_ARGUMENT, "function constant " + std::to_string(c.index) + " has MTLDataType " + std::to_string(c.type), "constant-type");
  unsigned comps = c.type - fam->base + 1;
  if (!c.bytes || c.size < comps * unsigned(fam->bytes))
    throw BsnRefusal(BSN_E_ARGUMENT, "function constant " + std::to_string(c.index) + " is shorter than its type", "constant-size");
  const uint8_t *p = (const uint8_t *)c.bytes;
  for (unsigned i = 0; i < comps; i++, p += fam->bytes) {
    double v;
    if (fam->base == 3) { float f; memcpy(&f, p, 4); v = f; }
    else if (fam->base == 16) { uint16_t h; memcpy(&h, p, 2); v = _mesa_half_to_float(h); }
    else if (fam->bytes == 4) { uint32_t u; memcpy(&u, p, 4); v = fam->isSigned ? double(int32_t(u)) : double(u); }
    else if (fam->bytes == 2) { uint16_t u; memcpy(&u, p, 2); v = fam->isSigned ? double(int16_t(u)) : double(u); }
    else { v = fam->isSigned ? double(int8_t(*p)) : double(*p); if (fam->base == 53) v = *p != 0; }
    out.push_back(v);
  }
}

int give(const std::vector<uint8_t> &bytes, void **out, size_t *out_len) {
  void *p = malloc(bytes.size());
  if (!p) return BSN_E_INTERNAL;
  memcpy(p, bytes.data(), bytes.size());
  *out = p; *out_len = bytes.size();
  return BSN_OK;
}

struct TypeRef {
  TypeRef() { glsl_type_singleton_init_or_ref(); }
  ~TypeRef() { glsl_type_singleton_decref(); }
};

}  // namespace

BSN_EXPORT int bsn_compile(const void *bitcode, size_t len, const char *entry, uint32_t stage,
                           const bsn_constant *constants, uint32_t n_constants, const bsn_options *options,
                           void **out, size_t *out_len, char *err, size_t err_len) {
  if (out) *out = nullptr;
  if (out_len) *out_len = 0;
  report(err, err_len, "");
  if (!bitcode || !len || !out || !out_len || stage > BSN_STAGE_KERNEL || (n_constants && !constants) ||
      (options && options->size < offsetof(bsn_options, pixel_sampler_mask))) {
    report(err, err_len, "bsn_compile: invalid argument");
    return BSN_E_ARGUMENT;
  }
  nir_shader *nir = nullptr;
  try {
    TypeRef types;
    AirOptions air;
    std::set<std::string> supplied;
    if (options && options->size >= offsetof(bsn_options, linked) + sizeof options->linked && options->n_linked) {
      if (!options->linked) throw BsnRefusal(BSN_E_ARGUMENT, "linked functions without a table");
      for (uint32_t i = 0; i < options->n_linked; i++) {
        const bsn_linked_function &l = options->linked[i];
        if (!l.symbol || !l.function || !l.bitcode || !l.size) throw BsnRefusal(BSN_E_ARGUMENT, "linked function " + std::to_string(i) + " is incomplete");
        air.linked.push_back({l.symbol, l.function, std::string((const char *)l.bitcode, l.size)});
        supplied.insert(l.symbol);
      }
    }
    prescan(bitcode, len, entry, supplied);
    if (entry) air.entry = entry;
    air.expectStage = stage == BSN_STAGE_VERTEX ? MESA_SHADER_VERTEX : stage == BSN_STAGE_FRAGMENT ? MESA_SHADER_FRAGMENT : MESA_SHADER_COMPUTE;
    air.gridSizeIntrinsic = true;
    air.pluginAddressTable = true;   // constant buffer(n) is table entry n (plugin_adapter.cpp), n <= 30
    for (uint32_t i = 0; i < n_constants; i++) {
      std::vector<double> v; decodeConstant(constants[i], v);
      air.fc[int(constants[i].index)] = std::move(v);
    }
    BsnAdaptOptions adapt;
    if (options) {
      adapt.flags = options->flags;
      memcpy(adapt.local_size, options->local_size, sizeof adapt.local_size);
      if (options->n_threadgroup_lengths > 32) throw BsnRefusal(BSN_E_ARGUMENT, "more than 32 threadgroup lengths");
      adapt.threadgroup_lengths.assign(options->threadgroup_lengths, options->threadgroup_lengths + options->n_threadgroup_lengths);
      air.coherentFramebufferFetch = options->flags & BSN_OPT_COHERENT_FB_FETCH;
      air.fpContract = options->flags & BSN_OPT_FP_CONTRACT;
      air.fp16ModeOnUse = options->flags & BSN_OPT_FP16_MODE_ON_USE;
      if (options->size >= offsetof(bsn_options, n_linked))
        for (unsigned i = 0; i < 16; i++) if ((options->pixel_sampler_mask >> i) & 1) {
          const bsn_sampler &p = options->pixel_samplers[i];
          if (p.address[0] > 4 || p.address[1] > 4 || p.address[2] > 4 || p.mip_filter > 2 || p.border > 2 || p.compare > 8)
            throw BsnRefusal(BSN_E_ARGUMENT, "pixel-coordinate sampler " + std::to_string(i) + " has a field outside its range");
          AirSampler a; memcpy(a.address, p.address, 3);
          a.min_linear = p.min_linear; a.mag_linear = p.mag_linear; a.pixel_coords = true; a.mip_filter = p.mip_filter;
          a.compare = p.compare; a.anisotropy = p.anisotropy ? p.anisotropy : 1; a.border = p.border;
          a.min_lod = p.min_lod; a.max_lod = p.max_lod;
          adapt.pixel_samplers[i] = a;
        }
    }
    static const nir_shader_compiler_options nir_options = {};
    AirFrontendResult r = air_frontend_mem(bitcode, len, air, &nir_options);
    nir = r.nir;
    std::vector<uint8_t> sidecar = bsn_adapt(r, adapt);
    std::vector<uint8_t> container = bsn_container_write(r.nir, bsn_stage_of(r.stage), sidecar);
    ralloc_free(nir); nir = nullptr;
    int rc = give(container, out, out_len);
    if (rc) report(err, err_len, "bsn_compile: out of memory");
    return rc;
  } catch (const BsnRefusal &e) {
    if (nir) ralloc_free(nir);
    report(err, err_len, e); return e.status;
  } catch (const AirError &e) {
    if (nir) ralloc_free(nir);
    report(err, err_len, e); return BSN_E_FRONTEND;
  } catch (const std::bad_alloc &) {
    if (nir) ralloc_free(nir);
    report(err, err_len, "bsn_compile: out of memory"); return BSN_E_INTERNAL;
  } catch (const std::exception &e) {
    if (nir) ralloc_free(nir);
    report(err, err_len, std::string("bsn_compile: ") + e.what()); return BSN_E_INTERNAL;
  } catch (...) {
    if (nir) ralloc_free(nir);
    report(err, err_len, "bsn_compile: unexpected exception"); return BSN_E_INTERNAL;
  }
}

BSN_EXPORT int bsn_link(const void *vs, size_t vs_len, const void *fs, size_t fs_len, void **out, size_t *out_len,
                        char *err, size_t err_len) {
  if (out) *out = nullptr;
  if (out_len) *out_len = 0;
  report(err, err_len, "");
  if (!vs || !fs || !out || !out_len) { report(err, err_len, "bsn_link: invalid argument"); return BSN_E_ARGUMENT; }
  void *ctx = nullptr;
  try {
    TypeRef types;
    ctx = ralloc_context(nullptr);
    const bsn_sidecar *vside, *fside;
    const bsn_container_header *vh, *fh;
    int rc = bsn_container_view(vs, vs_len, bsn_mesa_build_id(), &vh, nullptr, nullptr, &vside);
    if (!rc) rc = bsn_container_view(fs, fs_len, bsn_mesa_build_id(), &fh, nullptr, nullptr, &fside);
    if (rc) throw BsnRefusal(rc, rc == BSN_E_BUILD_ID ? "container from another Mesa build" : "not a well-formed container");
    if (vh->stage != BSN_STAGE_VERTEX || fh->stage != BSN_STAGE_FRAGMENT) throw BsnRefusal(BSN_E_ARGUMENT, "bsn_link takes a vertex and a fragment container");
    nir_shader *fsn = bsn_container_read(ctx, fs, fs_len, nullptr, &fside);
    bool changed = false;
    std::vector<uint8_t> side = bsn_link_nir(vside, fsn, fside, changed);
    if (!changed) { ralloc_free(ctx); return BSN_OK; }
    std::vector<uint8_t> container = bsn_container_write(fsn, BSN_STAGE_FRAGMENT, side);
    ralloc_free(ctx); ctx = nullptr;
    rc = give(container, out, out_len);
    if (rc) report(err, err_len, "bsn_link: out of memory");
    return rc;
  } catch (const BsnRefusal &e) {
    if (ctx) ralloc_free(ctx);
    report(err, err_len, e); return e.status;
  } catch (const std::exception &e) {
    if (ctx) ralloc_free(ctx);
    report(err, err_len, std::string("bsn_link: ") + e.what()); return BSN_E_INTERNAL;
  } catch (...) {
    if (ctx) ralloc_free(ctx);
    report(err, err_len, "bsn_link: unexpected exception"); return BSN_E_INTERNAL;
  }
}

BSN_EXPORT void bsn_free(void *p, size_t len) { (void)len; free(p); }

BSN_EXPORT const char *bsn_build_id(void) { return bsn_mesa_build_id(); }
