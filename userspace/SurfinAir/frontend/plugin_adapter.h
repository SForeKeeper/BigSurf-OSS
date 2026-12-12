/* SPDX-License-Identifier: MIT */
// Plugin contract adapter: lowers the frontend's generic resources to the Metal plugin's descriptor layout
// and writes the reflection sidecar and the container of bsn.h. Used by the C ABI (bsn.cpp) and by the Intel harness's
// container ingress, so both run the same lowering.
#pragma once
#include "air2nir.h"
#include "bsn.h"
#include <cstdint>
#include <map>
#include <string>
#include <vector>

// A refusal with its bsn_status. Derives from AirError so every caller that catches frontend errors catches it.
// code: given by the thrower; else the status's name (bsn_status_code), and for BSN_E_ADAPTER the throw's
// "<file stem>.<function>" (air2nir.h).
const char *bsn_status_code(int status);
struct BsnRefusal : AirError {
  int status;
  BsnRefusal(int s, const std::string &what, const char *c = nullptr, const char *function = __builtin_FUNCTION(),
             const char *file = __builtin_FILE(), unsigned line = __builtin_LINE())
      : AirError(what, c ? c : s == BSN_E_ADAPTER ? nullptr : bsn_status_code(s), function, file, line), status(s) {}
};

struct BsnAdaptOptions {
  uint32_t flags = 0;                         // bsn_option_flag
  uint32_t local_size[3] = {0, 0, 0};         // kernels
  std::vector<uint32_t> threadgroup_lengths;  // threadgroup(n) byte lengths, index n
  // Harness ingress only: resources a harness evaluation lowering already bound (deref-based, with their own
  // descriptor set) stay as they are; without it a resource the plugin layout cannot carry is refused.
  bool keep_bound_resources = false;
  // sampler(n) bound with a pixel-coordinate state (bsn_options.pixel_samplers): sampled with texel fetches, as are
  // the function's own constexpr pixel-coordinate samplers (air_lower_pixel_samplers).
  std::map<unsigned, AirSampler> pixel_samplers;
};

uint32_t bsn_stage_of(mesa_shader_stage stage);

// Lowers r.nir in place to the plugin layout and returns the sidecar bytes (bsn_sidecar + arrays + strings).
// Throws BsnRefusal.
std::vector<uint8_t> bsn_adapt(AirFrontendResult &r, const BsnAdaptOptions &o);

// Serializes NIR and sidecar into a container named by this library's build id.
std::vector<uint8_t> bsn_container_write(const nir_shader *nir, uint32_t stage, const std::vector<uint8_t> &sidecar);

// The container's NIR, deserialized with the given options (the ICD passes its own). Throws BsnRefusal on a container
// from another build or one that does not parse.
nir_shader *bsn_container_read(void *mem_ctx, const void *data, size_t size, const nir_shader_compiler_options *options,
                               const bsn_sidecar **sidecar);

// bsn_link's rule on deserialized NIR: fragment inputs move onto the vertex output of the same name. Returns the new
// fragment sidecar; changed is false when nothing moved.
std::vector<uint8_t> bsn_link_nir(const bsn_sidecar *vs, nir_shader *fs, const bsn_sidecar *fs_sidecar, bool &changed);

const char *bsn_mesa_build_id();
