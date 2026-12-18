// #105 N4: a case's pixel-coordinate samplers (normalized_coordinates false), lowered the way the Metal plugin carries
// them on the NIR route: the frontend library's air_lower_pixel_samplers turns their samples into texel fetches, and
// the harness binds a plain normalized clamp-to-edge sampler in their place (the shader no longer reads it). A case
// with lower_constexpr_pixel_samplers also lowers its constexpr pixel-coordinate and bicubic samplers, as the plugin
// adapter does.
// Shared by the CPU and Intel harnesses.
#pragma once
#include "frontend/air2nir.h"
#include "llvm/Support/JSON.h"
#include <map>
#include <string>

// Address names of a case's sampler spec -> AirSampler address codes (zero 0, edge 1, repeat 2, mirrored repeat 3).
static bool casePixelSampler(const llvm::json::Object &spec, AirSampler &s) {
  if (spec.getBoolean("normalized_coordinates").value_or(false)) return false;
  auto filter = spec.getString("filter").value_or("");
  if (filter != "nearest" && filter != "linear") throw AirError("pixel-coordinate sampler filter");
  auto address = spec.getString("address").value_or("");
  static const std::map<std::string, uint8_t> codes = {{"clamp-to-zero", 0}, {"clamp-to-edge", 1}, {"repeat", 2}, {"mirrored-repeat", 3}};
  auto it = codes.find(address.str());
  if (it == codes.end()) throw AirError("pixel-coordinate sampler address");
  auto mip = spec.getString("mip_filter").value_or("none");
  if (mip != "none" && mip != "nearest") throw AirError("pixel-coordinate sampler mip filter");
  s = AirSampler();
  s.address[0] = s.address[1] = s.address[2] = it->second;
  s.min_linear = s.mag_linear = filter == "linear";
  s.pixel_coords = true; s.mip_filter = mip == "nearest" ? 1 : 0;
  s.min_lod = spec.getNumber("min_lod").value_or(0); s.max_lod = spec.getNumber("max_lod").value_or(0);
  return true;
}

static const llvm::json::Object *caseSamplerSpec(const llvm::json::Object &test, int slot) {
  if (auto *list = test.getArray("samplers")) {
    for (auto &v : *list) if (auto *s = v.getAsObject()) if (s->getInteger("slot") == slot) return s;
    return nullptr;
  }
  if (auto *t = test.getObject("texture")) if (t->getInteger("sampler_slot") == slot) return t;
  return nullptr;
}

static void lowerCasePixelSamplers(AirFrontendResult &r, const llvm::json::Object &test) {
  std::map<unsigned, AirSampler> states;
  const bool constexprToo = test.getBoolean("lower_constexpr_pixel_samplers").value_or(false);
  for (const auto &bd : r.bindings) {
    if (bd.kind == "constexpr_sampler" && constexprToo && (bd.sampler.pixel_coords || bd.sampler.bicubic)) states[bd.slot] = bd.sampler;
    if (bd.kind != "sampler" || bd.slot < 0) continue;
    AirSampler s;
    if (auto *spec = caseSamplerSpec(test, bd.slot)) if (casePixelSampler(*spec, s)) states[bd.slot] = s;
  }
  air_lower_pixel_samplers(r.nir, states);
}
