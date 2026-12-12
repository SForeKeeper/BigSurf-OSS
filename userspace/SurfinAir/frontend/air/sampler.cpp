// SPDX-License-Identifier: MIT
// AIR field layout adapted from pinned air2ir3 src/a8xx_sampler.c.
// Only the logical decoder is used; no hardware descriptor encoding is imported.
static AirSampler decodeSampler(uint64_t word, uint64_t second, bool scalar) {
  // The pinned Metal toolchain's scalar i64 representation sets bit 63;
  // the installed two-word representation does not. Preserve it in the raw
  // word/identity, and decode the same logical fields below in both forms.
  const uint64_t known = ((uint64_t(1) << 58) - 1) | (scalar ? uint64_t(1) << 63 : 0);
  if (second || (word & ~known)) die("unsupported constexpr sampler bits");
  AirSampler s;
  for (unsigned i = 0; i < 3; i++) {
    s.address[i] = (word >> (3*i)) & 7;
    if (s.address[i] > 4) die("unsupported constexpr sampler address mode");
  }
  // Filters are two bits each, mag at 9 and min at 11: nearest 0, linear 1, bicubic 2 (the SPIR-V route's
  // reflect/mod.rs decode). Bicubic is filtered in the shader, which takes it for both filters only, as that route does.
  const unsigned mag = (word >> 9) & 3, min = (word >> 11) & 3;
  if (mag == 3 || min == 3) die("unsupported constexpr sampler filter");
  if ((mag == 2) != (min == 2)) die("unsupported constexpr sampler: bicubic for only one of min and mag filtering");
  s.bicubic = mag == 2;
  s.mag_linear = mag == 1;
  s.min_linear = min == 1;
  s.mip_filter = (word >> 13) & 3;
  s.pixel_coords = (word >> 15) & 1;
  s.compare = (word >> 16) & 15;
  s.anisotropy = ((word >> 20) & 15) + 1;
  s.min_lod = APFloat(APFloat::IEEEhalf(), APInt(16, (word >> 24) & 0xffff)).convertToFloat();
  s.max_lod = APFloat(APFloat::IEEEhalf(), APInt(16, (word >> 40) & 0xffff)).convertToFloat();
  s.border = (word >> 56) & 3;
  if (s.mip_filter > 2 || s.compare > 8 || s.border > 2)
    die("unsupported constexpr sampler enum");
  return s;
}
