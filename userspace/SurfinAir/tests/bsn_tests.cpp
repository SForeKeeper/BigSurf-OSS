// Host tests of the frontend library's C ABI, plugin contract adapter and container. The inputs are small
// AIR modules in the form Apple's toolchain writes (LLVM IR text assembled here to bitcode); every check runs the
// production bsn_compile / bsn_link / bsn_container_read. Built by build_cpu.py; run by tools/tests/test_air_bsn.py.
#include "../frontend/plugin_adapter.h"
#include "llvm/AsmParser/Parser.h"
#include "llvm/Bitcode/BitcodeWriter.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/SourceMgr.h"
#include "llvm/Support/raw_ostream.h"
#include "nir.h"
#include "glsl_types.h"
#include <cfloat>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <array>
#include <functional>
#include <set>
#include <string>
#include <vector>

static int failures = 0;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

static const char *HEAD =
  "target datalayout = \"e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-"
  "v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32\"\n"
  "target triple = \"air64_v26-apple-macosx14.4.0\"\n";
static const char *TAIL =
  "!air.version = !{!100}\n!air.language_version = !{!101}\n!100 = !{i32 2, i32 6, i32 0}\n!101 = !{!\"Metal\", i32 3, i32 0, i32 0}\n";

// texture(3) sampled with sampler(1), times constant buffer(0)[0]: buffers through the table, textures at 32 + n.
static const char *FRAGMENT = R"AIR(
define <4 x float> @frag(<4 x float> %pos, <2 x float> %uv, ptr addrspace(2) %cb, ptr addrspace(1) %tex, ptr addrspace(2) %smp) {
  %s = tail call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %tex, ptr addrspace(2) %smp, <2 x float> %uv, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)
  %c = extractvalue { <4 x float>, i8 } %s, 0
  %k = load <4 x float>, ptr addrspace(2) %cb, align 16
  %r = fmul <4 x float> %c, %k
  ret <4 x float> %r
}
declare { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x float>, i1, <2 x i32>, i1, float, float, i32)
!air.fragment = !{!15}
!15 = !{ptr @frag, !16, !18}
!16 = !{!17}
!17 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!18 = !{!19, !20, !21, !22, !23}
!19 = !{i32 0, !"air.position", !"air.center", !"air.no_perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"position", !"air.arg_unused"}
!20 = !{i32 1, !"air.fragment_input", !"user(uv)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
!21 = !{i32 2, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"tint"}
!22 = !{i32 3, !"air.texture", !"air.location_index", i32 3, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<float, sample>", !"air.arg_name", !"image"}
!23 = !{i32 4, !"air.sampler", !"air.location_index", i32 1, i32 1, !"air.arg_type_name", !"sampler", !"air.arg_name", !"state"}
)AIR";

// The colour index as a pointer to a constant expression global (the RenderBox form, census cause 1).
static const char *FRAGMENT_EXPR_COLOR = R"AIR(
@_ZL32__metal_implicit_attr_int_expr_0 = internal addrspace(2) constant i32 0, align 4
define <4 x float> @frag_expr(<4 x float> %pos) {
  ret <4 x float> <float 1.0, float 0.0, float 0.0, float 1.0>
}
!air.fragment = !{!15}
!15 = !{ptr @frag_expr, !16, !18}
!16 = !{!17}
!17 = !{!"air.render_target", ptr addrspace(2) @_ZL32__metal_implicit_attr_int_expr_0, i32 0, !"air.arg_type_name", !"float4"}
!18 = !{!19}
!19 = !{i32 0, !"air.position", !"air.center", !"air.no_perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"position", !"air.arg_unused"}
)AIR";

// an AIR intrinsic the frontend does not implement (its refusal code names the check).
static const char *FRAGMENT_UNKNOWN_INTRINSIC = R"AIR(
@_ZL32__metal_implicit_attr_int_expr_0 = internal addrspace(2) constant i32 0, align 4
declare float @air.bigsurf_no_such_intrinsic.f32(float)
define <4 x float> @frag_unknown(<4 x float> %pos) {
  %x = extractelement <4 x float> %pos, i32 0
  %y = call float @air.bigsurf_no_such_intrinsic.f32(float %x)
  %v = insertelement <4 x float> <float 0.0, float 0.0, float 0.0, float 1.0>, float %y, i32 0
  ret <4 x float> %v
}
!air.fragment = !{!15}
!15 = !{ptr @frag_unknown, !16, !18}
!16 = !{!17}
!17 = !{!"air.render_target", ptr addrspace(2) @_ZL32__metal_implicit_attr_int_expr_0, i32 0, !"air.arg_type_name", !"float4"}
!18 = !{!19}
!19 = !{i32 0, !"air.position", !"air.center", !"air.no_perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"position"}
)AIR";

// A constexpr sampler beside API sampler(0): it takes the lowest free slot, 1, binding 161.
static const char *FRAGMENT_CONSTEXPR = R"AIR(
@__air_sampler_state = internal addrspace(2) constant [2 x i64] [i64 34901797601053257, i64 0], align 8
define <4 x float> @frag_cs(<4 x float> %pos, <2 x float> %uv, ptr addrspace(1) %tex, ptr addrspace(2) %smp) {
  %a = tail call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %tex, ptr addrspace(2) @__air_sampler_state, <2 x float> %uv, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)
  %b = tail call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %tex, ptr addrspace(2) %smp, <2 x float> %uv, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)
  %x = extractvalue { <4 x float>, i8 } %a, 0
  %y = extractvalue { <4 x float>, i8 } %b, 0
  %r = fadd <4 x float> %x, %y
  ret <4 x float> %r
}
declare { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x float>, i1, <2 x i32>, i1, float, float, i32)
!air.fragment = !{!15}
!air.sampler_states = !{!30}
!15 = !{ptr @frag_cs, !16, !18}
!16 = !{!17}
!17 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!18 = !{!19, !20, !22, !23}
!19 = !{i32 0, !"air.position", !"air.center", !"air.no_perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"position", !"air.arg_unused"}
!20 = !{i32 1, !"air.fragment_input", !"user(uv)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
!22 = !{i32 2, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<float, sample>", !"air.arg_name", !"image"}
!23 = !{i32 3, !"air.sampler", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"sampler", !"air.arg_name", !"state"}
!30 = !{!"air.sampler_state", ptr addrspace(2) @__air_sampler_state}
)AIR";

// Two vertex outputs; the fragment reads only the second, so its own numbering puts it at 0 and the link moves it.
static const char *VERTEX = R"AIR(
%out = type { <4 x float>, <2 x float>, <4 x float> }
define %out @vert(i32 %vid) {
  %f = uitofp i32 %vid to float
  %p = insertelement <4 x float> zeroinitializer, float %f, i64 0
  %a = insertvalue %out undef, <4 x float> %p, 0
  %b = insertvalue %out %a, <2 x float> <float 1.0, float 2.0>, 1
  %c = insertvalue %out %b, <4 x float> <float 3.0, float 4.0, float 5.0, float 6.0>, 2
  ret %out %c
}
!air.vertex = !{!15}
!15 = !{ptr @vert, !16, !20}
!16 = !{!17, !18, !19}
!17 = !{!"air.position", !"air.arg_type_name", !"float4", !"air.arg_name", !"position"}
!18 = !{!"air.vertex_output", !"user(uv)", !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
!19 = !{!"air.vertex_output", !"user(zcolor)", !"air.arg_type_name", !"float4", !"air.arg_name", !"zcolor"}
!20 = !{!21}
!21 = !{i32 0, !"air.vertex_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"vid"}
)AIR";
static const char *FRAGMENT_ZCOLOR = R"AIR(
define <4 x float> @frag_z(<4 x float> %pos, <4 x float> %z) {
  ret <4 x float> %z
}
!air.fragment = !{!15}
!15 = !{ptr @frag_z, !16, !18}
!16 = !{!17}
!17 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!18 = !{!19, !20}
!19 = !{i32 0, !"air.position", !"air.center", !"air.no_perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"position", !"air.arg_unused"}
!20 = !{i32 1, !"air.fragment_input", !"user(zcolor)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"z"}
)AIR";

// out[thread_position_in_grid] = threads_per_grid: device buffer(1) through the table, grid values from push constants.
static const char *KERNEL = R"AIR(
define void @kern(ptr addrspace(1) %out, i32 %tid, i32 %tpg) {
  %i = zext i32 %tid to i64
  %p = getelementptr inbounds i32, ptr addrspace(1) %out, i64 %i
  store i32 %tpg, ptr addrspace(1) %p, align 4
  ret void
}
!air.kernel = !{!15}
!15 = !{ptr @kern, !16, !17}
!16 = !{}
!17 = !{!18, !19, !20}
!18 = !{i32 0, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"out"}
!19 = !{i32 1, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"tid"}
!20 = !{i32 2, !"air.threads_per_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"tpg"}
)AIR";

// air.reverse_bits.i32 (MSL reverse_bits) on a kernel argument.
static const char *KERNEL_REVERSE_BITS = R"AIR(
define void @kern_rev(ptr addrspace(1) %out, i32 %tid) {
  %r = call i32 @air.reverse_bits.i32(i32 %tid)
  %i = zext i32 %tid to i64
  %p = getelementptr inbounds i32, ptr addrspace(1) %out, i64 %i
  store i32 %r, ptr addrspace(1) %p, align 4
  ret void
}
declare i32 @air.reverse_bits.i32(i32)
!air.kernel = !{!15}
!15 = !{ptr @kern_rev, !16, !17}
!16 = !{}
!17 = !{!18, !19}
!18 = !{i32 0, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"out"}
!19 = !{i32 1, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"tid"}
)AIR";

// a runtime null-texture query on a declared texture argument (a bound slot, not get_null_texture).
static const char *FRAGMENT_NULL_TEXTURE = R"AIR(
define <4 x float> @frag_null(<4 x float> %pos, ptr addrspace(1) %tex) {
  %n = call i1 @air.is_null_texture_2d(ptr addrspace(1) %tex)
  %r = select i1 %n, <4 x float> <float 1.0, float 0.0, float 0.0, float 1.0>, <4 x float> zeroinitializer
  ret <4 x float> %r
}
declare i1 @air.is_null_texture_2d(ptr addrspace(1))
!air.fragment = !{!15}
!15 = !{ptr @frag_null, !16, !18}
!16 = !{!17}
!17 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!18 = !{!19, !22}
!19 = !{i32 0, !"air.position", !"air.center", !"air.no_perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"position", !"air.arg_unused"}
!22 = !{i32 1, !"air.texture", !"air.location_index", i32 3, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<float, sample>", !"air.arg_name", !"image"}
)AIR";

static const char *KERNEL_EXTERN = R"AIR(
declare i32 @library_helper(i32)
define void @kern_ext(ptr addrspace(1) %out, i32 %tid) {
  %v = call i32 @library_helper(i32 %tid)
  store i32 %v, ptr addrspace(1) %out, align 4
  ret void
}
!air.kernel = !{!15}
!15 = !{ptr @kern_ext, !16, !17}
!16 = !{}
!17 = !{!18, !19}
!18 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"out"}
!19 = !{i32 1, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"tid"}
)AIR";
// a visible-function reference (RenderBox's custom_effect_fragment calling custom_fn) and the linked
// function that resolves it under its specializedName, with a constant table of its own module.
static const char *KERNEL_VREF = R"AIR(
declare i32 @custom_fn.MTL_VISIBLE_FN_REF(i32) section "air.externally_defined"
define void @kern_vref(ptr addrspace(1) %out, i32 %tid) {
  %v = call i32 @custom_fn.MTL_VISIBLE_FN_REF(i32 %tid)
  store i32 %v, ptr addrspace(1) %out, align 4
  ret void
}
!air.kernel = !{!15}
!air.visible_function_references = !{!20}
!15 = !{ptr @kern_vref, !16, !17}
!16 = !{}
!17 = !{!18, !19}
!18 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"out"}
!19 = !{i32 1, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"tid"}
!20 = !{!"air.visible_function_reference", ptr @custom_fn.MTL_VISIBLE_FN_REF, !"custom_fn"}
)AIR";
static const char *VISIBLE_FN = R"AIR(
@table = internal addrspace(2) constant [4 x i32] [i32 3, i32 5, i32 7, i32 11], align 4
define i32 @edge_fn(i32 %x) {
  %i = and i32 %x, 3
  %p = getelementptr [4 x i32], ptr addrspace(2) @table, i32 0, i32 %i
  %t = load i32, ptr addrspace(2) %p, align 4
  %r = mul i32 %t, %x
  ret i32 %r
}
!air.visible = !{!15}
!15 = !{ptr @edge_fn, !16, !16}
!16 = !{}
)AIR";
static const char *VISIBLE_FN_I64 = R"AIR(
define i64 @edge_fn(i32 %x) {
  %r = zext i32 %x to i64
  ret i64 %r
}
)AIR";
// constant buffer(30), as Espresso's cnnNeuron reads its parameters (above the 16 UBO slots of ABI v6).
static const char *KERNEL_CB30 = R"AIR(
define void @kern_cb30(ptr addrspace(1) %out, ptr addrspace(2) %p, i32 %tid) {
  %v = load i32, ptr addrspace(2) %p, align 4
  %r = add i32 %v, %tid
  store i32 %r, ptr addrspace(1) %out, align 4
  ret void
}
!air.kernel = !{!15}
!15 = !{ptr @kern_cb30, !16, !17}
!16 = !{}
!17 = !{!18, !19, !20}
!18 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"out"}
!19 = !{i32 1, !"air.buffer", !"air.location_index", i32 30, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"p"}
!20 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"tid"}
)AIR";
static const char *KERNEL_VFT = R"AIR(
define void @kern_vft(ptr addrspace(1) %table) {
  ret void
}
!air.kernel = !{!15}
!15 = !{ptr @kern_vft, !16, !17}
!16 = !{}
!17 = !{!18}
!18 = !{i32 0, !"air.visible_function_table", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"visible_function_table<void ()>", !"air.arg_name", !"table"}
)AIR";
static const char *VERTEX_PATCH = R"AIR(
define <4 x float> @post_tess(<2 x float> %coord) {
  ret <4 x float> zeroinitializer
}
!air.vertex = !{!15}
!15 = !{ptr @post_tess, !16, !18, !"air.patch", !"triangle", i32 3}
!16 = !{!17}
!17 = !{!"air.position", !"air.arg_type_name", !"float4", !"air.arg_name", !"position"}
!18 = !{!19}
!19 = !{i32 0, !"air.patch_coord", !"air.arg_type_name", !"float2", !"air.arg_name", !"coord"}
)AIR";
// AvatarKit's commonprofile_vert* as Metal emits it (loginwindow makes 64 per boot): the air.patch operand is a
// node of its own, quad with 16 control points, beside a control-point input argument.
static const char *VERTEX_PATCH_NODE = R"AIR(
define <4 x float> @commonprofile_vert0123(ptr addrspace(1) %patch, <2 x float> %pos) {
  ret <4 x float> zeroinitializer
}
declare void @control.MTL_CONTROL_POINT_FN()
!air.vertex = !{!15}
!15 = !{ptr @commonprofile_vert0123, !16, !18, !39}
!16 = !{!17}
!17 = !{!"air.position", !"air.arg_type_name", !"float4", !"air.arg_name", !"position"}
!18 = !{!19, !22}
!19 = !{i32 0, !"air.patch_control_point_input", !20, !21}
!20 = !{!"air.patch_control_point_function", ptr @control.MTL_CONTROL_POINT_FN}
!21 = !{!"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"float3"}
!22 = !{i32 1, !"air.position_in_patch", !"air.arg_type_name", !"float2", !"air.arg_name", !"pos"}
!39 = !{!"air.patch", !"quad", !"air.patch_control_point", i32 16}
)AIR";
static const char *MESH = R"AIR(
define void @mesh_fn() {
  ret void
}
!air.mesh = !{!15}
!15 = !{ptr @mesh_fn, !16, !16}
!16 = !{}
)AIR";

static std::vector<char> bitcode(const char *body) {
  llvm::LLVMContext context;
  llvm::SMDiagnostic diagnostic;
  std::string text = std::string(HEAD) + body + TAIL;
  auto module = llvm::parseAssemblyString(text, diagnostic, context);
  if (!module) {
    std::string message; llvm::raw_string_ostream os(message); diagnostic.print("air", os);
    fprintf(stderr, "test AIR does not parse: %s\n", message.c_str()); exit(2);
  }
  std::vector<char> out; llvm::SmallVector<char, 0> buffer; llvm::raw_svector_ostream os(buffer);
  llvm::WriteBitcodeToFile(*module, os);
  return std::vector<char>(buffer.begin(), buffer.end());
}

struct Compiled { int rc = 0; std::vector<uint8_t> bytes; std::string err; };
static Compiled compile(const char *body, uint32_t stage, const bsn_options *options = nullptr) {
  std::vector<char> bc = bitcode(body);
  Compiled c; void *out = nullptr; size_t n = 0; char err[512];
  c.rc = bsn_compile(bc.data(), bc.size(), nullptr, stage, nullptr, 0, options, &out, &n, err, sizeof err);
  c.err = err;
  if (out) { c.bytes.assign((uint8_t *)out, (uint8_t *)out + n); bsn_free(out, n); }
  return c;
}

static const bsn_sidecar *sidecarOf(const std::vector<uint8_t> &container) {
  const bsn_sidecar *s = nullptr;
  return bsn_container_view(container.data(), container.size(), bsn_build_id(), nullptr, nullptr, nullptr, &s) == BSN_OK ? s : nullptr;
}
static bool bit(const uint64_t *mask, unsigned i) { return (mask[i >> 6] >> (i & 63)) & 1; }

static void forEachIntrinsic(nir_shader *n, const std::function<void(nir_intrinsic_instr *)> &f) {
  nir_foreach_function_impl(impl, n) nir_foreach_block(block, impl) nir_foreach_instr(instr, block)
    if (instr->type == nir_instr_type_intrinsic) f(nir_instr_as_intrinsic(instr));
}

static void testFragmentLayout() {
  Compiled c = compile(FRAGMENT, BSN_STAGE_FRAGMENT);
  CHECK(c.rc == BSN_OK);
  if (c.rc) { fprintf(stderr, "  %s\n", c.err.c_str()); return; }
  const bsn_sidecar *s = sidecarOf(c.bytes);
  CHECK(s && s->set == 1 && s->stage == BSN_STAGE_FRAGMENT);
  CHECK(bit(s->slot_mask, 32 + 3) && bit(s->slot_mask, 160 + 1) && bit(s->slot_mask, BSN_SLOT_ADDRESS_TABLE));
  CHECK(!bit(s->slot_mask, 0));                       // the constant buffer is read through the table, not binding 0
  CHECK(bit(s->declared[1], 35) && bit(s->declared[1], 161) && !bit(s->declared[0], 35));
  CHECK(s->flags & BSN_SC_TABLE_UBO);
  CHECK(s->render_targets_written == 1);
  CHECK(!strcmp(s->entry, "main"));          // nir_builder_init_simple_shader names the entry main
  void *ctx = ralloc_context(nullptr);
  nir_shader *n = bsn_container_read(ctx, c.bytes.data(), c.bytes.size(), nullptr, nullptr);
  CHECK(n->info.stage == MESA_SHADER_FRAGMENT);
  unsigned ubo = 0, table = 0, global = 0;
  forEachIntrinsic(n, [&](nir_intrinsic_instr *in) {
    ubo += in->intrinsic == nir_intrinsic_load_ubo;
    global += in->intrinsic == nir_intrinsic_load_global;
    if (in->intrinsic == nir_intrinsic_vulkan_resource_index)
      table += nir_intrinsic_desc_set(in) == 1 && nir_intrinsic_binding(in) == 640;
  });
  CHECK(ubo == 0 && table >= 1 && global == 1);
  unsigned tex = 0, smp = 0;
  nir_foreach_variable_with_modes(v, n, nir_var_uniform) {
    tex += glsl_type_is_texture(v->type) && v->data.descriptor_set == 1 && v->data.binding == 35;
    smp += glsl_type_is_sampler(v->type) && v->data.descriptor_set == 1 && v->data.binding == 161;
  }
  CHECK(tex == 1 && smp == 1);
  ralloc_free(ctx);
}

// source1 is not colour attachment 1. The AIR metadata's second positional
// integer becomes NIR's secondary index and the existing sidecar INDEX1 capability.
static void testDualSourceOutputs() {
  auto shader = [](const std::string &type, int location, int index, bool gated) {
    std::string v = "<4 x " + type + ">";
    std::string ir;
    if (gated) ir = R"AIR(
@flag.MTL_FC_INIT_7_u = internal addrspace(2) constant i8 0, section "air.fc_initializer"
@__metal_implicit_fc_pred_0 = internal addrspace(2) global i1 false
@llvm.global_ctors = appending global [1 x { i32, ptr, ptr }] [{ i32, ptr, ptr } { i32 65535, ptr @init, ptr null }]
define internal void @init() {
  %x = load i8, ptr addrspace(2) @flag.MTL_FC_INIT_7_u
  %p = icmp eq i8 %x, 0
  store i1 %p, ptr addrspace(2) @__metal_implicit_fc_pred_0
  ret void
}
!air.function_constants = !{!30}
!30 = !{ptr addrspace(2) @flag.MTL_FC_INIT_7_u, !"uchar", !"flag", i32 7}
!31 = !{ptr addrspace(2) @__metal_implicit_fc_pred_0}
)AIR";
    ir += "define { " + v + ", " + v + " } @dual() {\n ret { " + v + ", " + v + " } { " + v + " zeroinitializer, " + v + " <";
    for (unsigned i = 0; i < 4; i++) ir += (i ? ", " : "") + type + " 1.0";
    ir += "> }\n}\n!air.fragment = !{!15}\n!15 = !{ptr @dual, !16, !18}\n!16 = !{!17, !19}\n";
    ir += "!17 = !{!\"air.render_target\", i32 0, i32 0, !\"air.arg_type_name\", !\"" + type + "4\"}\n";
    ir += "!19 = !{" + std::string(gated ? "!\"air.function_constant\", !31, " : "") + "!\"air.render_target\", i32 " + std::to_string(location) + ", i32 " + std::to_string(index) + ", !\"air.arg_type_name\", !\"" + type + "4\"}\n!18 = !{}\n";
    return ir;
  };
  auto check = [&](const std::string &ir, int expectedIndex1, unsigned absent, int value) {
    auto bc = bitcode(ir.c_str());
    uint8_t byte = value; bsn_constant fc{7, 49 /* MTLDataTypeUChar */, &byte, 1};
    void *blob = nullptr; size_t len = 0; char err[1024];
    int rc = bsn_compile(bc.data(), bc.size(), "dual", BSN_STAGE_FRAGMENT, value < 0 ? nullptr : &fc,
                         value < 0 ? 0 : 1, nullptr, &blob, &len, err, sizeof err);
    CHECK(rc == BSN_OK);
    if (rc) { fprintf(stderr, "  dual: %s\n", err); return; }
    std::vector<uint8_t> container((uint8_t *)blob, (uint8_t *)blob + len); bsn_free(blob, len);
    const bsn_sidecar *s = sidecarOf(container);
    CHECK(s && !!(s->flags & BSN_SC_INDEX1) == expectedIndex1);
    CHECK(s && s->render_targets_written == 1 && s->requires_no_attachment == absent);
    void *ctx = ralloc_context(nullptr);
    nir_shader *n = bsn_container_read(ctx, container.data(), container.size(), nullptr, nullptr);
    CHECK(n);
    if (n) {
      nir_validate_shader(n, "dual-source container roundtrip");
      nir_opt_constant_folding(n);
      unsigned primary = 0, secondary = 0, stores[2] = {};
      nir_foreach_shader_out_variable(v, n) {
        CHECK(v->data.location == FRAG_RESULT_DATA0);
        primary += v->data.index == 0; secondary += v->data.index == 1;
      }
      forEachIntrinsic(n, [&](nir_intrinsic_instr *in) {
        if (in->intrinsic != nir_intrinsic_store_deref) return;
        nir_variable *v = nir_deref_instr_get_variable(nir_src_as_deref(in->src[0]));
        if (v && v->data.mode == nir_var_shader_out) {
          CHECK(v->data.index <= 1);
          if (v->data.index <= 1) {
            stores[v->data.index]++;
            CHECK(in->src[1].ssa->bit_size == 32); // half exports are widened, not half-register packed
            CHECK(nir_src_is_const(in->src[1]));
            if (nir_src_is_const(in->src[1])) CHECK(nir_src_comp_as_float(in->src[1], 0) == (v->data.index ? 1.0 : 0.0));
          }
        }
      });
      CHECK(primary == 1 && secondary == unsigned(expectedIndex1));
      CHECK(stores[0] == 1 && stores[1] == unsigned(expectedIndex1));
      CHECK(!!n->info.fs.color_is_dual_source == expectedIndex1);
    }
    ralloc_free(ctx);
  };
  for (const char *type : {"float", "half"}) {
    auto ir = shader(type, 0, 1, false);
    check(ir, 1, 0, -1);
    // Reflection preserves both interface coordinates, not two attachment-0 entries.
    auto bc = bitcode(ir.c_str()); AirOptions o; static const nir_shader_compiler_options opts = {};
    auto r = air_frontend_mem(bc.data(), bc.size(), o, &opts);
    CHECK(r.render_targets.size() == 2);
    CHECK(r.render_targets[0].index == 0 && r.render_targets[0].dual_index == 0);
    CHECK(r.render_targets[1].index == 0 && r.render_targets[1].dual_index == 1);
    ralloc_free(r.nir);
  }
  // Older AIR may omit the optional secondary positional integer (index 0).
  std::string optional = FRAGMENT;
  const char *full = "!\"air.render_target\", i32 0, i32 0,";
  auto pos = optional.find(full); CHECK(pos != std::string::npos);
  optional.replace(pos, strlen(full), "!\"air.render_target\", i32 0,");
  auto primaryOnly = compile(optional.c_str(), BSN_STAGE_FRAGMENT);
  CHECK(primaryOnly.rc == BSN_OK);
  if (!primaryOnly.rc) CHECK(!(sidecarOf(primaryOnly.bytes)->flags & BSN_SC_INDEX1));
  // Invalid active interface coordinates and duplicate primary outputs are real refusals.
  for (auto pair : {std::pair{0, -1}, std::pair{0, 2}, std::pair{1, 1}, std::pair{0, 0}}) {
    auto ir = shader("float", pair.first, pair.second, false);
    auto c = compile(ir.c_str(), BSN_STAGE_FRAGMENT); CHECK(c.rc != BSN_OK);
  }
  auto gated = shader("float", 0, 1, true);
  check(gated, 0, 1, -1); // ambiguous unset predicate: no output, requires no attachment 0
  check(gated, 1, 0, 0);  // known true
  check(gated, 0, 0, 1);  // known false
  // A direct copy of an unset constant is absent, not ambiguous: no attachment restriction.
  std::string direct = gated;
  auto predicate = direct.find("icmp eq i8"); CHECK(predicate != std::string::npos);
  direct.replace(predicate, strlen("icmp eq i8"), "icmp ne i8");
  check(direct, 0, 0, -1);
  check(direct, 0, 0, 0);
  check(direct, 1, 0, 1);
}

static void testExpressionColorIndex() {
  Compiled c = compile(FRAGMENT_EXPR_COLOR, BSN_STAGE_FRAGMENT);
  CHECK(c.rc == BSN_OK);
  if (c.rc) { fprintf(stderr, "  %s\n", c.err.c_str()); return; }
  const bsn_sidecar *s = sidecarOf(c.bytes);
  CHECK(s && s->render_targets_written == 1);
}

// Texture instructions of a container: fetches, size queries, and samples that read a sampler.
struct TexOps { unsigned txf = 0, txs = 0, sampled = 0, iadd = 0; };
static TexOps texOps(const std::vector<uint8_t> &container) {
  TexOps t;
  void *ctx = ralloc_context(nullptr);
  nir_shader *n = bsn_container_read(ctx, container.data(), container.size(), nullptr, nullptr);
  nir_foreach_function_impl(impl, n) nir_foreach_block(block, impl) nir_foreach_instr(instr, block) {
    if (instr->type == nir_instr_type_alu) t.iadd += nir_instr_as_alu(instr)->op == nir_op_iadd;
    if (instr->type != nir_instr_type_tex) continue;
    auto *x = nir_instr_as_tex(instr);
    t.txf += x->op == nir_texop_txf; t.txs += x->op == nir_texop_txs; t.sampled += nir_tex_instr_need_sampler(x);
  }
  ralloc_free(ctx);
  return t;
}

static void testConstexprSampler() {
  Compiled c = compile(FRAGMENT_CONSTEXPR, BSN_STAGE_FRAGMENT);
  CHECK(c.rc == BSN_OK);
  if (c.rc) { fprintf(stderr, "  %s\n", c.err.c_str()); return; }
  const bsn_sidecar *s = sidecarOf(c.bytes);
  CHECK(s && s->n_samplers == 1);
  auto *cs = (const bsn_sampler *)((const char *)s + s->samplers_offset);
  // The state is a pixel-coordinate one (CoreDisplay's TextureCopy word): its samples are texel fetches, so the module
  // reads the app's sampler at 160 but not its own at 161; the plugin still binds it (rule R6).
  CHECK(cs[0].slot == 1 && cs[0].pixel_coords && bit(s->slot_mask, 160) && !bit(s->slot_mask, 161));
  CHECK(texOps(c.bytes).txf == 4 && texOps(c.bytes).sampled == 1);
}

// A kernel sampling texture(0) through sampler(0) at (tid, 0.5) with texel offset (0, 1), as MPSImage's
// sum_rgba_columns does.
static const char *KERNEL_SAMPLE = R"AIR(
define void @ksamp(ptr addrspace(1) %tex, ptr addrspace(2) %smp, ptr addrspace(1) %out, i32 %tid) {
  %f = uitofp i32 %tid to float
  %c0 = insertelement <2 x float> undef, float %f, i32 0
  %c = insertelement <2 x float> %c0, float 0.5, i32 1
  %s = tail call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %tex, ptr addrspace(2) %smp, <2 x float> %c, i1 true, <2 x i32> <i32 0, i32 1>, i1 false, float 0.0, float 0.0, i32 0)
  %v = extractvalue { <4 x float>, i8 } %s, 0
  %i = zext i32 %tid to i64
  %p = getelementptr inbounds <4 x float>, ptr addrspace(1) %out, i64 %i
  store <4 x float> %v, ptr addrspace(1) %p, align 16
  ret void
}
declare { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x float>, i1, <2 x i32>, i1, float, float, i32)
!air.kernel = !{!15}
!15 = !{ptr @ksamp, !16, !17}
!16 = !{}
!17 = !{!18, !19, !20, !21}
!18 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<float, sample>", !"air.arg_name", !"src"}
!19 = !{i32 1, !"air.sampler", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"sampler", !"air.arg_name", !"s"}
!20 = !{i32 2, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"out"}
!21 = !{i32 3, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"tid"}
)AIR";

static bsn_options pixelOptions(unsigned slot, bool linear, uint8_t address, unsigned local = 0) {
  bsn_options o; memset(&o, 0, sizeof o); o.size = sizeof o;
  if (local) { o.local_size[0] = local; o.local_size[1] = o.local_size[2] = 1; }
  else o.flags = BSN_OPT_SAFE_ALIGN;
  o.pixel_sampler_mask = 1u << slot;
  bsn_sampler &p = o.pixel_samplers[slot];
  p.address[0] = p.address[1] = p.address[2] = address; p.min_linear = p.mag_linear = linear; p.compare = 8;
  p.anisotropy = 1; p.max_lod = 65504.0f;
  return o;
}

// sampler(n) bound with a pixel-coordinate state (bsn_options.pixel_samplers): texel fetches through the address mode.
static void testPixelSamplers() {
  bsn_options o = pixelOptions(1, true, 1);
  Compiled c = compile(FRAGMENT, BSN_STAGE_FRAGMENT, &o);
  CHECK(c.rc == BSN_OK);
  if (c.rc) { fprintf(stderr, "  %s\n", c.err.c_str()); return; }
  TexOps t = texOps(c.bytes);
  CHECK(t.txf == 4 && t.txs == 1 && t.sampled == 0);          // bilinear: four taps of level 0
  const bsn_sidecar *s = sidecarOf(c.bytes);
  CHECK(s && bit(s->declared[1], 35) && !bit(s->declared[1], 161));

  o = pixelOptions(1, false, 0);                               // nearest, clamp to zero
  c = compile(FRAGMENT, BSN_STAGE_FRAGMENT, &o);
  CHECK(c.rc == BSN_OK && texOps(c.bytes).txf == 1 && texOps(c.bytes).sampled == 0);

  Compiled plain = compile(FRAGMENT, BSN_STAGE_FRAGMENT);   // without the state: one sample, no fetch
  CHECK(plain.rc == BSN_OK && texOps(plain.bytes).sampled == 1 && texOps(plain.bytes).txf == 0);

  o = pixelOptions(1, true, 1); o.pixel_samplers[1].mag_linear = 0;
  c = compile(FRAGMENT, BSN_STAGE_FRAGMENT, &o);
  CHECK(c.rc == BSN_E_ADAPTER && c.err.find("mixed min/mag") != std::string::npos);
  o = pixelOptions(1, false, 0); o.pixel_samplers[1].border = 2;   // opaque white border
  CHECK(compile(FRAGMENT, BSN_STAGE_FRAGMENT, &o).rc == BSN_E_ADAPTER);
  o = pixelOptions(1, false, 1); o.pixel_samplers[1].address[0] = 5;
  CHECK(compile(FRAGMENT, BSN_STAGE_FRAGMENT, &o).rc == BSN_E_ARGUMENT);

  o = pixelOptions(1, false, 1); o.size = offsetof(bsn_options, pixel_sampler_mask);   // an older caller: no states
  c = compile(FRAGMENT, BSN_STAGE_FRAGMENT, &o);
  CHECK(c.rc == BSN_OK && texOps(c.bytes).sampled == 1);

  o = pixelOptions(0, false, 1, 64);                           // kernel, nearest, with the texel offset added
  c = compile(KERNEL_SAMPLE, BSN_STAGE_KERNEL, &o);
  CHECK(c.rc == BSN_OK);
  if (c.rc) { fprintf(stderr, "  %s\n", c.err.c_str()); return; }
  t = texOps(c.bytes);
  CHECK(t.txf == 1 && t.sampled == 0 && t.iadd >= 1);
  o = pixelOptions(0, true, 2, 64);                            // kernel, linear, repeat
  c = compile(KERNEL_SAMPLE, BSN_STAGE_KERNEL, &o);
  CHECK(c.rc == BSN_OK && texOps(c.bytes).txf == 4);
}

static void testKernelGrid() {
  bsn_options o; memset(&o, 0, sizeof o); o.size = sizeof o; o.local_size[0] = 64; o.local_size[1] = o.local_size[2] = 1;
  Compiled none = compile(KERNEL, BSN_STAGE_KERNEL);
  CHECK(none.rc == BSN_E_ARGUMENT);                 // a kernel needs its threadgroup size
  Compiled c = compile(KERNEL, BSN_STAGE_KERNEL, &o);
  CHECK(c.rc == BSN_OK);
  if (c.rc) { fprintf(stderr, "  %s\n", c.err.c_str()); return; }
  const bsn_sidecar *s = sidecarOf(c.bytes);
  CHECK(s && s->set == 0 && s->local_size[0] == 64 && s->push_constant_bytes == 48 && bit(s->slot_mask, BSN_SLOT_ADDRESS_TABLE));
  void *ctx = ralloc_context(nullptr);
  nir_shader *n = bsn_container_read(ctx, c.bytes.data(), c.bytes.size(), nullptr, nullptr);
  CHECK(n->info.workgroup_size[0] == 64 && !n->info.workgroup_size_variable);
  std::vector<int> bases; unsigned grid = 0;
  forEachIntrinsic(n, [&](nir_intrinsic_instr *in) {
    if (in->intrinsic == nir_intrinsic_load_push_constant) bases.push_back(nir_intrinsic_base(in));
    grid += in->intrinsic == nir_intrinsic_load_global_size || in->intrinsic == nir_intrinsic_load_num_workgroups;
  });
  std::sort(bases.begin(), bases.end());
  CHECK(grid == 0);
  CHECK(bases == std::vector<int>({0, 12}));        // threads per grid and the thread base of a split dispatch
  ralloc_free(ctx);
}

static void testContainerRoundTripAndBuildId() {
  Compiled c = compile(FRAGMENT, BSN_STAGE_FRAGMENT);
  if (c.rc) { CHECK(c.rc == BSN_OK); return; }
  void *ctx = ralloc_context(nullptr);
  nir_shader *a = bsn_container_read(ctx, c.bytes.data(), c.bytes.size(), nullptr, nullptr);
  // Serializing the deserialized NIR again gives the same blob: nothing is lost through the container.
  std::vector<uint8_t> again = bsn_container_write(a, BSN_STAGE_FRAGMENT, std::vector<uint8_t>(
      (const uint8_t *)sidecarOf(c.bytes), (const uint8_t *)sidecarOf(c.bytes) + ((const bsn_container_header *)c.bytes.data())->sidecar_size));
  CHECK(again == c.bytes);
  std::vector<uint8_t> other = c.bytes;
  auto *h = (bsn_container_header *)other.data();
  h->mesa_build_id[0] ^= 1;                           // another Mesa build
  int status = 0;
  try { bsn_container_read(ctx, other.data(), other.size(), nullptr, nullptr); } catch (const BsnRefusal &e) { status = e.status; }
  CHECK(status == BSN_E_BUILD_ID);
  CHECK(bsn_container_view(other.data(), other.size(), bsn_build_id(), nullptr, nullptr, nullptr, nullptr) == BSN_E_BUILD_ID);
  void *out = nullptr; size_t n = 0; char err[256];
  CHECK(bsn_link(other.data(), other.size(), c.bytes.data(), c.bytes.size(), &out, &n, err, sizeof err) == BSN_E_BUILD_ID && !out);
  std::vector<uint8_t> torn = c.bytes; torn[h->nir_offset + 8] ^= 0x40;   // a changed payload
  status = 0;
  try { bsn_container_read(ctx, torn.data(), torn.size(), nullptr, nullptr); } catch (const BsnRefusal &e) { status = e.status; }
  CHECK(status == BSN_E_CONTAINER);
  uint32_t spirv[5] = {0x07230203u, 0x00010000u, 0, 5, 0};
  CHECK(bsn_container_view(spirv, sizeof spirv, nullptr, nullptr, nullptr, nullptr, nullptr) == BSN_E_CONTAINER);
  ralloc_free(ctx);
}

static void testLink() {
  Compiled vs = compile(VERTEX, BSN_STAGE_VERTEX), fs = compile(FRAGMENT_ZCOLOR, BSN_STAGE_FRAGMENT);
  CHECK(vs.rc == BSN_OK && fs.rc == BSN_OK);
  if (vs.rc || fs.rc) { fprintf(stderr, "  %s %s\n", vs.err.c_str(), fs.err.c_str()); return; }
  const bsn_sidecar *vside = sidecarOf(vs.bytes);
  auto *vv = (const bsn_varying *)((const char *)vside + vside->varyings_offset);
  uint32_t want = ~0u;
  for (uint32_t i = 0; i < vside->n_varyings; i++) if (!strcmp(bsn_sidecar_string(vside, vv[i].name_offset), "user(zcolor)")) want = vv[i].location;
  CHECK(want == 1);
  void *out = nullptr; size_t n = 0; char err[256];
  CHECK(bsn_link(vs.bytes.data(), vs.bytes.size(), fs.bytes.data(), fs.bytes.size(), &out, &n, err, sizeof err) == BSN_OK && out);
  if (!out) return;
  std::vector<uint8_t> linked((uint8_t *)out, (uint8_t *)out + n); bsn_free(out, n);
  void *ctx = ralloc_context(nullptr);
  nir_shader *f = bsn_container_read(ctx, linked.data(), linked.size(), nullptr, nullptr);
  unsigned at = 0;
  nir_foreach_shader_in_variable(v, f) if (v->data.location >= VARYING_SLOT_VAR0) at = v->data.location - VARYING_SLOT_VAR0;
  CHECK(at == want);
  // Linking again changes nothing.
  CHECK(bsn_link(vs.bytes.data(), vs.bytes.size(), linked.data(), linked.size(), &out, &n, err, sizeof err) == BSN_OK && !out);
  ralloc_free(ctx);
}

static void testVisibleReference() {
  bsn_options o; memset(&o, 0, sizeof o); o.size = sizeof o; o.local_size[0] = o.local_size[1] = o.local_size[2] = 1;
  CHECK(compile(KERNEL_VREF, BSN_STAGE_KERNEL, &o).rc == BSN_E_LINKED_EXTERN);
  std::vector<char> fn = bitcode(VISIBLE_FN), bad = bitcode(VISIBLE_FN_I64);
  bsn_linked_function l = { "custom_fn", "edge_fn", fn.data(), fn.size() };
  o.n_linked = 1; o.linked = &l;
  Compiled c = compile(KERNEL_VREF, BSN_STAGE_KERNEL, &o);
  CHECK(c.rc == BSN_OK);
  if (c.rc) fprintf(stderr, "  %s\n", c.err.c_str());
  else {
    void *ctx = ralloc_context(nullptr);
    nir_shader *n = bsn_container_read(ctx, c.bytes.data(), c.bytes.size(), nullptr, nullptr);
    unsigned calls = 0, functions = 0;
    nir_foreach_function_impl(impl, n) { functions++; nir_foreach_block(block, impl) nir_foreach_instr(instr, block) calls += instr->type == nir_instr_type_call; }
    CHECK(n && functions == 1 && calls == 0);   // the linked function is inlined; its table is the shader's constant data
    CHECK(n && n->constant_data_size >= 16);
    ralloc_free(ctx);
  }
  bsn_linked_function other = { "other_fn", "edge_fn", fn.data(), fn.size() };
  o.linked = &other;
  CHECK(compile(KERNEL_VREF, BSN_STAGE_KERNEL, &o).rc == BSN_E_LINKED_EXTERN);   // supplies another symbol
  bsn_linked_function wide = { "custom_fn", "edge_fn", bad.data(), bad.size() };
  o.linked = &wide;
  CHECK(compile(KERNEL_VREF, BSN_STAGE_KERNEL, &o).rc == BSN_E_FRONTEND);       // another signature than the reference
  o.linked = &l; o.size = (uint32_t)offsetof(bsn_options, n_linked);
  CHECK(compile(KERNEL_VREF, BSN_STAGE_KERNEL, &o).rc == BSN_E_LINKED_EXTERN);   // an older caller's options carry none
}

static void testHighConstantBuffer() {
  bsn_options o; memset(&o, 0, sizeof o); o.size = sizeof o; o.local_size[0] = o.local_size[1] = o.local_size[2] = 1;
  Compiled c = compile(KERNEL_CB30, BSN_STAGE_KERNEL, &o);
  CHECK(c.rc == BSN_OK);
  if (c.rc) { fprintf(stderr, "  %s\n", c.err.c_str()); return; }
  const bsn_sidecar *s = sidecarOf(c.bytes);
  bool cb30 = false;
  if (s) {
    const bsn_binding *bd = (const bsn_binding *)((const uint8_t *)s + s->bindings_offset);
    for (uint32_t i = 0; i < s->n_bindings; i++)
      cb30 |= bd[i].kind == BSN_BIND_BUFFER && bd[i].metal_index == 30 && !(bd[i].flags & BSN_BF_DEVICE) && bd[i].binding == BSN_BINDING_ADDRESS_TABLE;
  }
  CHECK(s && bit(s->slot_mask, BSN_SLOT_ADDRESS_TABLE) && cb30);   // read through address-table entry 30
}

static void testRefusals() {
  bsn_options o; memset(&o, 0, sizeof o); o.size = sizeof o; o.local_size[0] = o.local_size[1] = o.local_size[2] = 1;
  CHECK(compile(KERNEL_EXTERN, BSN_STAGE_KERNEL, &o).rc == BSN_E_LINKED_EXTERN);
  CHECK(compile(KERNEL_VFT, BSN_STAGE_KERNEL, &o).rc == BSN_E_VISIBLE_FUNCTION_TABLE);
  CHECK(compile(VERTEX_PATCH, BSN_STAGE_VERTEX).rc == BSN_E_TESSELLATION);
  CHECK(compile(VERTEX_PATCH_NODE, BSN_STAGE_VERTEX).rc == BSN_E_TESSELLATION);
  CHECK(compile(MESH, BSN_STAGE_VERTEX).rc == BSN_E_MESH);
  CHECK(compile(FRAGMENT, BSN_STAGE_VERTEX).rc == BSN_E_FRONTEND);   // the frontend names the stage mismatch
  // every refusal starts with "[<code> @<file>:<line>] ": a code the check gives, its file stem and
  // function, or the status's name.
  auto starts = [](const Compiled &x, const char *p) { return x.err.compare(0, strlen(p), p) == 0; };
  Compiled c = compile(FRAGMENT_UNKNOWN_INTRINSIC, BSN_STAGE_FRAGMENT);
  CHECK(c.rc == BSN_E_FRONTEND && starts(c, "[unsupported-intrinsic @translator_calls.cpp:") &&
        c.err.find("] AIR intrinsic not implemented in prototype: air.bigsurf_no_such_intrinsic.f32") != std::string::npos);
  if (!starts(c, "[unsupported-intrinsic @")) fprintf(stderr, "  %s\n", c.err.c_str());
  o = pixelOptions(1, true, 1); o.pixel_samplers[1].mag_linear = 0;
  c = compile(FRAGMENT, BSN_STAGE_FRAGMENT, &o);
  CHECK(c.rc == BSN_E_ADAPTER && starts(c, "[plugin_adapter.") && c.err.find(" @plugin_adapter.cpp:") != std::string::npos);
  CHECK(starts(compile(VERTEX_PATCH, BSN_STAGE_VERTEX), "[tessellation @bsn.cpp:"));
  c = compile(FRAGMENT, BSN_STAGE_VERTEX);
  CHECK(starts(c, "[frontend.") || starts(c, "[abi_metadata.") || starts(c, "[translator"));
  void *out = nullptr; size_t n = 0; char err[64];
  CHECK(bsn_compile(nullptr, 0, nullptr, 0, nullptr, 0, nullptr, &out, &n, err, sizeof err) == BSN_E_ARGUMENT);
  const char junk[] = "not bitcode";
  CHECK(bsn_compile(junk, sizeof junk, nullptr, BSN_STAGE_FRAGMENT, nullptr, 0, nullptr, &out, &n, err, sizeof err) == BSN_E_FRONTEND && !out);
}

// under BSN_OPT_HEAP_TEXTURES texture(3) is heap[table[64 + 3]] (set 2, binding 0) and leaves the mask; the
// sampler keeps binding 161; a module that samples no texture compiles as without the flag.
static void testHeapTextures() {
  bsn_options o; memset(&o, 0, sizeof o); o.size = sizeof o; o.flags = BSN_OPT_SAFE_ALIGN | BSN_OPT_HEAP_TEXTURES;
  Compiled c = compile(FRAGMENT, BSN_STAGE_FRAGMENT, &o);
  CHECK(c.rc == BSN_OK);
  if (c.rc) { fprintf(stderr, "  %s\n", c.err.c_str()); return; }
  const bsn_sidecar *s = sidecarOf(c.bytes);
  CHECK(s && (s->flags & BSN_SC_HEAP_SET) && (s->flags & BSN_SC_TABLE_UBO));
  CHECK(s && !bit(s->slot_mask, 32 + 3) && bit(s->slot_mask, 160 + 1) && bit(s->slot_mask, BSN_SLOT_ADDRESS_TABLE));
  CHECK(s && !bit(s->declared[1], 35) && bit(s->declared[1], 161));
  void *ctx = ralloc_context(nullptr);
  nir_shader *n = bsn_container_read(ctx, c.bytes.data(), c.bytes.size(), nullptr, nullptr);
  unsigned heap = 0, bound = 0;
  nir_foreach_variable_with_modes(v, n, nir_var_uniform) {
    heap += glsl_type_is_unsized_array(v->type) && glsl_type_is_texture(glsl_without_array(v->type)) &&
            v->data.descriptor_set == 2 && v->data.binding == 0;
    bound += glsl_type_is_texture(v->type);
  }
  CHECK(heap == 1 && bound == 0);
  int entry = -1; unsigned tableLength = 0, sampled = 0;
  nir_foreach_function_impl(impl, n) nir_foreach_block(block, impl) nir_foreach_instr(instr, block) {
    if (instr->type != nir_instr_type_tex) continue;
    auto *tex = nir_instr_as_tex(instr);
    sampled++;
    nir_deref_instr *d = nir_src_as_deref(tex->src[nir_tex_instr_src_index(tex, nir_tex_src_texture_deref)].src);
    if (d->deref_type != nir_deref_type_array || nir_deref_instr_get_variable(d)->data.descriptor_set != 2) continue;
    // the index: the low word of a table element (u2u32 of a 32-bit value folds away)
    nir_instr *ix = nir_def_instr(d->arr.index.ssa);
    if (ix->type != nir_instr_type_alu || nir_instr_as_alu(ix)->op != nir_op_unpack_64_2x32_split_x) continue;
    nir_instr *ld = nir_def_instr(nir_instr_as_alu(ix)->src[0].src.ssa);
    if (ld->type != nir_instr_type_intrinsic || nir_instr_as_intrinsic(ld)->intrinsic != nir_intrinsic_load_deref) continue;
    nir_deref_instr *el = nir_src_as_deref(nir_instr_as_intrinsic(ld)->src[0]);
    if (el->deref_type == nir_deref_type_array && nir_src_is_const(el->arr.index)) entry = (int)nir_src_as_uint(el->arr.index);
    tableLength = glsl_get_length(nir_deref_instr_parent(el)->type);
  }
  CHECK(sampled == 1 && entry == 64 + 3 && tableLength == BSN_TABLE_ENTRIES_HEAP);
  ralloc_free(ctx);

  // A kernel's texture: set 0's table.
  bsn_options k; memset(&k, 0, sizeof k); k.size = sizeof k; k.flags = BSN_OPT_HEAP_TEXTURES;
  k.local_size[0] = k.local_size[1] = k.local_size[2] = 1;
  Compiled kc = compile(KERNEL_SAMPLE, BSN_STAGE_KERNEL, &k);
  CHECK(kc.rc == BSN_OK);
  const bsn_sidecar *ks = kc.rc ? nullptr : sidecarOf(kc.bytes);
  CHECK(ks && ks->set == 0 && (ks->flags & BSN_SC_HEAP_SET) && !bit(ks->slot_mask, 32 + 0) && bit(ks->slot_mask, BSN_SLOT_ADDRESS_TABLE));

  // No texture: the flag changes nothing.
  bsn_options z = o; z.flags = BSN_OPT_SAFE_ALIGN;
  Compiled with = compile(FRAGMENT_ZCOLOR, BSN_STAGE_FRAGMENT, &o), without = compile(FRAGMENT_ZCOLOR, BSN_STAGE_FRAGMENT, &z);
  CHECK(with.rc == BSN_OK && without.rc == BSN_OK && with.bytes == without.bytes);
  const bsn_sidecar *zs = with.rc ? nullptr : sidecarOf(with.bytes);
  CHECK(zs && !(zs->flags & BSN_SC_HEAP_SET));
}

// multisample reads in Apple's AIR 2.6 layout (Chrome's Graphite/Dawn fragment functions read texture2d_ms).
// texture(0) texture2d_ms<float>: sample count, width and a read of the last sample; texture(1)
// texture2d_ms_array<uint>: sample 1 of slice 2; texture(2) depth2d_ms<float>: sample 0.
static const char *FRAGMENT_MS = R"AIR(
define <4 x float> @frag(<4 x float> %pos, ptr addrspace(1) %t, ptr addrspace(1) %u, ptr addrspace(1) %d) {
  %pi = fptoui <4 x float> %pos to <4 x i32>
  %xy = shufflevector <4 x i32> %pi, <4 x i32> poison, <2 x i32> <i32 0, i32 1>
  %n = tail call i32 @air.get_num_samples_texture_2d_ms(ptr addrspace(1) %t)
  %w = tail call i32 @air.get_width_texture_2d_ms(ptr addrspace(1) %t)
  %last = sub i32 %n, 1
  %s = tail call { <4 x float>, i8 } @air.read_texture_2d_ms.v4f32(ptr addrspace(1) %t, <2 x i32> %xy, i32 %last, i32 1)
  %v = extractvalue { <4 x float>, i8 } %s, 0
  %us = tail call { <4 x i32>, i8 } @air.read_texture_2d_ms_array.u.v4i32(ptr addrspace(1) %u, <2 x i32> %xy, i32 2, i32 1, i32 1)
  %uv = extractvalue { <4 x i32>, i8 } %us, 0
  %ux = extractelement <4 x i32> %uv, i32 0
  %ds = tail call { float, i8 } @air.read_depth_2d_ms.f32(ptr addrspace(1) %d, i32 1, <2 x i32> %xy, i32 0, i32 1)
  %dv = extractvalue { float, i8 } %ds, 0
  %wu = add i32 %w, %ux
  %wf = uitofp i32 %wu to float
  %vx = extractelement <4 x float> %v, i32 0
  %vy = extractelement <4 x float> %v, i32 1
  %rx = fadd float %vx, %wf
  %ry = fadd float %vy, %dv
  %r0 = insertelement <4 x float> %v, float %rx, i32 0
  %r = insertelement <4 x float> %r0, float %ry, i32 1
  ret <4 x float> %r
}
declare i32 @air.get_num_samples_texture_2d_ms(ptr addrspace(1))
declare i32 @air.get_width_texture_2d_ms(ptr addrspace(1))
declare { <4 x float>, i8 } @air.read_texture_2d_ms.v4f32(ptr addrspace(1), <2 x i32>, i32, i32)
declare { <4 x i32>, i8 } @air.read_texture_2d_ms_array.u.v4i32(ptr addrspace(1), <2 x i32>, i32, i32, i32)
declare { float, i8 } @air.read_depth_2d_ms.f32(ptr addrspace(1), i32, <2 x i32>, i32, i32)
!air.fragment = !{!15}
!15 = !{ptr @frag, !16, !18}
!16 = !{!17}
!17 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!18 = !{!19, !20, !21, !22}
!19 = !{i32 0, !"air.position", !"air.center", !"air.no_perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"position"}
!20 = !{i32 1, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.read", !"air.arg_type_name", !"texture2d_ms<float, read>", !"air.arg_name", !"t"}
!21 = !{i32 2, !"air.texture", !"air.location_index", i32 1, i32 1, !"air.read", !"air.arg_type_name", !"texture2d_ms_array<uint, read>", !"air.arg_name", !"u"}
!22 = !{i32 3, !"air.texture", !"air.location_index", i32 2, i32 1, !"air.read", !"air.arg_type_name", !"depth2d_ms<float, read>", !"air.arg_name", !"d"}
)AIR";

// Each read is a txf_ms with the sample index as ms_index and no LOD; the sample count is texture_samples and the
// width a txs without a LOD; each texture is a multisample texture variable at 32 + n (heap: one unsized array per
// multisample texture type at (2, 0)).
static void testMultisampleReads() {
  for (bool heap : {false, true}) {
    bsn_options o; memset(&o, 0, sizeof o); o.size = sizeof o; o.flags = BSN_OPT_SAFE_ALIGN | (heap ? BSN_OPT_HEAP_TEXTURES : 0);
    Compiled c = compile(FRAGMENT_MS, BSN_STAGE_FRAGMENT, &o);
    CHECK(c.rc == BSN_OK);
    if (c.rc) { fprintf(stderr, "  %s\n", c.err.c_str()); return; }
    const bsn_sidecar *s = sidecarOf(c.bytes);
    CHECK(s && bit(s->slot_mask, 32 + 0) != heap && bit(s->slot_mask, 32 + 1) != heap && bit(s->slot_mask, 32 + 2) != heap);
    void *ctx = ralloc_context(nullptr);
    nir_shader *n = bsn_container_read(ctx, c.bytes.data(), c.bytes.size(), nullptr, nullptr);
    unsigned fetch = 0, samples = 0, size = 0, other = 0, msIndexOk = 0, lod = 0;
    nir_foreach_function_impl(impl, n) nir_foreach_block(block, impl) nir_foreach_instr(instr, block) {
      if (instr->type != nir_instr_type_tex) continue;
      auto *x = nir_instr_as_tex(instr);
      lod += nir_tex_instr_src_index(x, nir_tex_src_lod) >= 0;
      if (x->sampler_dim != GLSL_SAMPLER_DIM_MS) { other++; continue; }
      if (x->op == nir_texop_txf_ms) {
        fetch++;
        msIndexOk += nir_tex_instr_src_index(x, nir_tex_src_ms_index) >= 0 && !nir_tex_instr_need_sampler(x) &&
                     x->coord_components == (x->is_array ? 3u : 2u);
      } else if (x->op == nir_texop_texture_samples) samples++;
      else if (x->op == nir_texop_txs) size++;
      else other++;
    }
    CHECK(fetch == 3 && msIndexOk == 3 && samples == 1 && size == 1 && other == 0 && lod == 0);
    unsigned ms = 0, msArray = 0;
    nir_foreach_variable_with_modes(v, n, nir_var_uniform) {
      const glsl_type *t = glsl_without_array(v->type);
      if (!glsl_type_is_texture(t) || glsl_get_sampler_dim(t) != GLSL_SAMPLER_DIM_MS) continue;
      bool placed = heap ? v->data.descriptor_set == 2 && v->data.binding == 0 && glsl_type_is_unsized_array(v->type)
                         : v->data.descriptor_set == 1 && v->data.binding >= 32 && v->data.binding <= 34;
      if (!placed) continue;
      if (glsl_sampler_type_is_array(t)) msArray += glsl_get_sampler_result_type(t) == GLSL_TYPE_UINT;
      else ms += glsl_get_sampler_result_type(t) == GLSL_TYPE_FLOAT;
    }
    CHECK(ms == (heap ? 1u : 2u) && msArray == 1);   // the heap shares one array between the two float MS textures
    ralloc_free(ctx);
  }
}

// under BSN_OPT_TABLE_PUSH a fragment function reads buffer(0) and, with heap textures, texture(3)'s heap slot
// by global loads from the address at push-constant offset 160 and declares no table binding; a kernel and a module
// that reads no table compile as without the flag.
static void testTablePush() {
  for (int heap = 0; heap < 2; heap++) {
    bsn_options o; memset(&o, 0, sizeof o); o.size = sizeof o;
    o.flags = BSN_OPT_SAFE_ALIGN | BSN_OPT_TABLE_PUSH | (heap ? BSN_OPT_HEAP_TEXTURES : 0);
    Compiled c = compile(FRAGMENT, BSN_STAGE_FRAGMENT, &o);
    CHECK(c.rc == BSN_OK);
    if (c.rc) { fprintf(stderr, "  %s\n", c.err.c_str()); return; }
    const bsn_sidecar *s = sidecarOf(c.bytes);
    CHECK(s && (s->flags & BSN_SC_TABLE_PUSH) && !(s->flags & BSN_SC_TABLE_UBO));
    CHECK(s && !bit(s->slot_mask, BSN_SLOT_ADDRESS_TABLE) && bit(s->slot_mask, 160 + 1) && bit(s->slot_mask, 32 + 3) == !heap);
    void *ctx = ralloc_context(nullptr);
    nir_shader *n = bsn_container_read(ctx, c.bytes.data(), c.bytes.size(), nullptr, nullptr);
    unsigned ubos = 0, push = 0, pushOther = 0, tableLoads = 0, resIndex640 = 0;
    nir_foreach_variable_with_modes(v, n, nir_var_mem_ubo) ubos++;
    forEachIntrinsic(n, [&](nir_intrinsic_instr *in) {
      if (in->intrinsic == nir_intrinsic_load_push_constant) {
        if (nir_intrinsic_base(in) == (int)BSN_TABLE_PUSH_FRAGMENT && nir_intrinsic_range(in) == 8 && in->def.num_components == 2) push++;
        else pushOther++;
      }
      if (in->intrinsic == nir_intrinsic_load_global_constant && in->def.bit_size == 64 && nir_intrinsic_align_mul(in) == 8) tableLoads++;
      if (in->intrinsic == nir_intrinsic_vulkan_resource_index && nir_intrinsic_binding(in) == BSN_BINDING_ADDRESS_TABLE) resIndex640++;
    });
    // buffer(0)'s address, plus texture(3)'s heap slot with heap textures
    CHECK(ubos == 0 && resIndex640 == 0 && push >= 1 && pushOther == 0 && tableLoads == 1u + (unsigned)heap);
    ralloc_free(ctx);
  }
  // A kernel keeps the uniform-buffer table; a vertex function that reads no table is unchanged.
  bsn_options k; memset(&k, 0, sizeof k); k.size = sizeof k; k.local_size[0] = k.local_size[1] = k.local_size[2] = 1;
  bsn_options kp = k; kp.flags = BSN_OPT_TABLE_PUSH;
  Compiled kc = compile(KERNEL, BSN_STAGE_KERNEL, &kp), kn = compile(KERNEL, BSN_STAGE_KERNEL, &k);
  CHECK(kc.rc == BSN_OK && kn.rc == BSN_OK && kc.bytes == kn.bytes);
  bsn_options v; memset(&v, 0, sizeof v); v.size = sizeof v; bsn_options vp = v; vp.flags = BSN_OPT_TABLE_PUSH;
  Compiled vc = compile(VERTEX, BSN_STAGE_VERTEX, &vp), vn = compile(VERTEX, BSN_STAGE_VERTEX, &v);
  CHECK(vc.rc == BSN_OK && vn.rc == BSN_OK && vc.bytes == vn.bytes);
}

// under BSN_OPT_HEAP_SAMPLERS sampler(1) is samplerHeap[table[64 + 1].hi] (set 2, binding 5) and leaves the
// mask; with heap textures as well both indices come from the same table entry; a constexpr slot goes the same way;
// a module that samples nothing compiles as without the flag.
static void testHeapSamplers() {
  for (int tex = 0; tex < 2; tex++) {
    bsn_options o; memset(&o, 0, sizeof o); o.size = sizeof o;
    o.flags = BSN_OPT_SAFE_ALIGN | BSN_OPT_HEAP_SAMPLERS | (tex ? BSN_OPT_HEAP_TEXTURES : 0);
    Compiled c = compile(FRAGMENT, BSN_STAGE_FRAGMENT, &o);
    CHECK(c.rc == BSN_OK);
    if (c.rc) { fprintf(stderr, "  %s\n", c.err.c_str()); return; }
    const bsn_sidecar *s = sidecarOf(c.bytes);
    CHECK(s && (s->flags & BSN_SC_SAMPLER_HEAP) && (s->flags & BSN_SC_HEAP_SET) && (s->flags & BSN_SC_TABLE_UBO));
    CHECK(s && !bit(s->slot_mask, 160 + 1) && !bit(s->declared[1], 161) && bit(s->slot_mask, 32 + 3) == !tex);
    void *ctx = ralloc_context(nullptr);
    nir_shader *n = bsn_container_read(ctx, c.bytes.data(), c.bytes.size(), nullptr, nullptr);
    unsigned heap = 0, bound = 0, sampled = 0, tableLength = 0; int entry = -1;
    nir_foreach_variable_with_modes(v, n, nir_var_uniform) {
      heap += glsl_type_is_unsized_array(v->type) && glsl_type_is_sampler(glsl_without_array(v->type)) &&
              v->data.descriptor_set == BSN_HEAP_SET && v->data.binding == BSN_HEAP_SAMPLER_BINDING;
      bound += glsl_type_is_sampler(v->type);
    }
    CHECK(heap == 1 && bound == 0);
    nir_foreach_function_impl(impl, n) nir_foreach_block(block, impl) nir_foreach_instr(instr, block) {
      if (instr->type != nir_instr_type_tex) continue;
      auto *t = nir_instr_as_tex(instr);
      sampled++;
      nir_deref_instr *d = nir_src_as_deref(t->src[nir_tex_instr_src_index(t, nir_tex_src_sampler_deref)].src);
      if (d->deref_type != nir_deref_type_array || nir_deref_instr_get_variable(d)->data.binding != BSN_HEAP_SAMPLER_BINDING) continue;
      nir_instr *ix = nir_def_instr(d->arr.index.ssa);
      if (ix->type != nir_instr_type_alu || nir_instr_as_alu(ix)->op != nir_op_unpack_64_2x32_split_y) continue;
      nir_instr *ld = nir_def_instr(nir_instr_as_alu(ix)->src[0].src.ssa);
      if (ld->type != nir_instr_type_intrinsic || nir_instr_as_intrinsic(ld)->intrinsic != nir_intrinsic_load_deref) continue;
      nir_deref_instr *el = nir_src_as_deref(nir_instr_as_intrinsic(ld)->src[0]);
      if (el->deref_type == nir_deref_type_array && nir_src_is_const(el->arr.index)) entry = (int)nir_src_as_uint(el->arr.index);
      tableLength = glsl_get_length(nir_deref_instr_parent(el)->type);
    }
    CHECK(sampled == 1 && entry == 64 + 1 && tableLength == BSN_TABLE_ENTRIES_HEAP);
    ralloc_free(ctx);
  }
  // A constexpr sampler at slot 1 sampled with normalized coordinates is a heap read too (FRAGMENT_CONSTEXPR's own
  // is a pixel-coordinate state, sampled through texel fetches, so only the app's sampler(0) is read).
  bsn_options o; memset(&o, 0, sizeof o); o.size = sizeof o; o.flags = BSN_OPT_HEAP_SAMPLERS;
  Compiled cc = compile(FRAGMENT_CONSTEXPR, BSN_STAGE_FRAGMENT, &o);
  const bsn_sidecar *cs = cc.rc ? nullptr : sidecarOf(cc.bytes);
  CHECK(cs && (cs->flags & BSN_SC_SAMPLER_HEAP) && cs->n_samplers == 1 && !bit(cs->slot_mask, 160) && !bit(cs->slot_mask, 161));
  // Nothing sampled: the flag changes nothing.
  bsn_options z = o; z.flags = 0;
  Compiled with = compile(FRAGMENT_ZCOLOR, BSN_STAGE_FRAGMENT, &o), without = compile(FRAGMENT_ZCOLOR, BSN_STAGE_FRAGMENT, &z);
  CHECK(with.rc == BSN_OK && without.rc == BSN_OK && with.bytes == without.bytes);
}

// Two translation cases: air.reverse_bits.i32 becomes NIR bitfield_reverse, and a runtime
// null-texture query on a declared texture argument answers false (the ABI has no null descriptor slot) instead of
// refusing the shader.
static void testReverseBitsAndNullTexture() {
  bsn_options o; memset(&o, 0, sizeof o); o.size = sizeof o; o.local_size[0] = o.local_size[1] = o.local_size[2] = 1;
  Compiled r = compile(KERNEL_REVERSE_BITS, BSN_STAGE_KERNEL, &o);
  CHECK(r.rc == BSN_OK);
  if (r.rc) fprintf(stderr, "  reverse_bits rc=%u err=%s\n", r.rc, r.err.c_str());
  unsigned reversed = 0;
  if (!r.rc) {
    void *ctx = ralloc_context(nullptr);
    nir_shader *n = bsn_container_read(ctx, r.bytes.data(), r.bytes.size(), nullptr, nullptr);
    nir_foreach_function_impl(impl, n) nir_foreach_block(block, impl) nir_foreach_instr(instr, block)
      if (instr->type == nir_instr_type_alu && nir_instr_as_alu(instr)->op == nir_op_bitfield_reverse) reversed++;
    ralloc_free(ctx);
  }
  CHECK(reversed == 1);
  // A nil binding reaches the draw: the encoder clears the slot and marks it in the fragment null mask, and the
  // query reads that bit (push constant at BSN_NULL_TEX_MASK).
  Compiled q = compile(FRAGMENT_NULL_TEXTURE, BSN_STAGE_FRAGMENT);
  CHECK(q.rc == BSN_OK);
  if (q.rc) fprintf(stderr, "  null_texture rc=%u err=%s\n", q.rc, q.err.c_str());
  unsigned maskLoads = 0;
  if (!q.rc) {
    void *ctx = ralloc_context(nullptr);
    nir_shader *n = bsn_container_read(ctx, q.bytes.data(), q.bytes.size(), nullptr, nullptr);
    forEachIntrinsic(n, [&](nir_intrinsic_instr *in) {
      if (in->intrinsic == nir_intrinsic_load_push_constant && nir_intrinsic_base(in) == (int)BSN_NULL_TEX_MASK &&
          nir_intrinsic_range(in) == 4) maskLoads++;
    });
    ralloc_free(ctx);
  }
  CHECK(maskLoads == 1);
}

// Every air.* signature metal_stdlib 32023.921 emits for the math, common and integer functions tested here, in both
// math modes, for float, half, float4, half4, int and uint of every width and int4/uint4 (a probe kernel calling each
// function, compiled with -ffast-math and -fno-fast-math): name, return type, operand types.
struct AirDecl { const char *name, *ret, *args; };
static const AirDecl MATH_869[] = {
  {"air.abs.u.i16", "i16", "i16"},
  {"air.abs.u.i32", "i32", "i32"},
  {"air.abs.u.i64", "i64", "i64"},
  {"air.abs.u.i8", "i8", "i8"},
  {"air.abs.u.v4i32", "<4 x i32>", "<4 x i32>"},
  {"air.abs_diff.s.i16", "i16", "i16, i16"},
  {"air.abs_diff.s.i32", "i32", "i32, i32"},
  {"air.abs_diff.s.i64", "i64", "i64, i64"},
  {"air.abs_diff.s.i8", "i8", "i8, i8"},
  {"air.abs_diff.s.v4i32", "<4 x i32>", "<4 x i32>, <4 x i32>"},
  {"air.abs_diff.u.i16", "i16", "i16, i16"},
  {"air.abs_diff.u.i32", "i32", "i32, i32"},
  {"air.abs_diff.u.i64", "i64", "i64, i64"},
  {"air.abs_diff.u.i8", "i8", "i8, i8"},
  {"air.abs_diff.u.v4i32", "<4 x i32>", "<4 x i32>, <4 x i32>"},
  {"air.acosh.f16", "half", "half"},
  {"air.acosh.f32", "float", "float"},
  {"air.acosh.v4f16", "<4 x half>", "<4 x half>"},
  {"air.acosh.v4f32", "<4 x float>", "<4 x float>"},
  {"air.add_sat.s.i16", "i16", "i16, i16"},
  {"air.add_sat.s.i32", "i32", "i32, i32"},
  {"air.add_sat.s.i64", "i64", "i64, i64"},
  {"air.add_sat.s.i8", "i8", "i8, i8"},
  {"air.add_sat.s.v4i32", "<4 x i32>", "<4 x i32>, <4 x i32>"},
  {"air.add_sat.u.i16", "i16", "i16, i16"},
  {"air.add_sat.u.i32", "i32", "i32, i32"},
  {"air.add_sat.u.i64", "i64", "i64, i64"},
  {"air.add_sat.u.i8", "i8", "i8, i8"},
  {"air.add_sat.u.v4i32", "<4 x i32>", "<4 x i32>, <4 x i32>"},
  {"air.asinh.f16", "half", "half"},
  {"air.asinh.f32", "float", "float"},
  {"air.asinh.v4f16", "<4 x half>", "<4 x half>"},
  {"air.asinh.v4f32", "<4 x float>", "<4 x float>"},
  {"air.atanh.f16", "half", "half"},
  {"air.atanh.f32", "float", "float"},
  {"air.atanh.v4f16", "<4 x half>", "<4 x half>"},
  {"air.atanh.v4f32", "<4 x float>", "<4 x float>"},
  {"air.clz.i16", "i16", "i16, i1"},
  {"air.clz.i32", "i32", "i32, i1"},
  {"air.clz.i64", "i64", "i64, i1"},
  {"air.clz.i8", "i8", "i8, i1"},
  {"air.clz.v4i32", "<4 x i32>", "<4 x i32>, i1"},
  {"air.cosh.f16", "half", "half"},
  {"air.cosh.f32", "float", "float"},
  {"air.cosh.v4f16", "<4 x half>", "<4 x half>"},
  {"air.cosh.v4f32", "<4 x float>", "<4 x float>"},
  {"air.cospi.f16", "half", "half"},
  {"air.cospi.f32", "float", "float"},
  {"air.cospi.v4f16", "<4 x half>", "<4 x half>"},
  {"air.cospi.v4f32", "<4 x float>", "<4 x float>"},
  {"air.ctz.i16", "i16", "i16, i1"},
  {"air.ctz.i32", "i32", "i32, i1"},
  {"air.ctz.i64", "i64", "i64, i1"},
  {"air.ctz.i8", "i8", "i8, i1"},
  {"air.ctz.v4i32", "<4 x i32>", "<4 x i32>, i1"},
  {"air.exp10.f16", "half", "half"},
  {"air.exp10.f32", "float", "float"},
  {"air.exp10.v4f16", "<4 x half>", "<4 x half>"},
  {"air.exp10.v4f32", "<4 x float>", "<4 x float>"},
  {"air.extract_bits.s.i16", "i16", "i16, i32, i32"},
  {"air.extract_bits.s.i32", "i32", "i32, i32, i32"},
  {"air.extract_bits.s.i64", "i64", "i64, i32, i32"},
  {"air.extract_bits.s.i8", "i8", "i8, i32, i32"},
  {"air.extract_bits.s.v4i32", "<4 x i32>", "<4 x i32>, i32, i32"},
  {"air.extract_bits.u.i16", "i16", "i16, i32, i32"},
  {"air.extract_bits.u.i32", "i32", "i32, i32, i32"},
  {"air.extract_bits.u.i64", "i64", "i64, i32, i32"},
  {"air.extract_bits.u.i8", "i8", "i8, i32, i32"},
  {"air.extract_bits.u.v4i32", "<4 x i32>", "<4 x i32>, i32, i32"},
  {"air.fast_acosh.f32", "float", "float"},
  {"air.fast_acosh.v4f32", "<4 x float>", "<4 x float>"},
  {"air.fast_asinh.f32", "float", "float"},
  {"air.fast_asinh.v4f32", "<4 x float>", "<4 x float>"},
  {"air.fast_atanh.f32", "float", "float"},
  {"air.fast_atanh.v4f32", "<4 x float>", "<4 x float>"},
  {"air.fast_cosh.f32", "float", "float"},
  {"air.fast_cosh.v4f32", "<4 x float>", "<4 x float>"},
  {"air.fast_cospi.f32", "float", "float"},
  {"air.fast_cospi.v4f32", "<4 x float>", "<4 x float>"},
  {"air.fast_exp10.f32", "float", "float"},
  {"air.fast_exp10.v4f32", "<4 x float>", "<4 x float>"},
  {"air.fast_fmod.f32", "float", "float, float"},
  {"air.fast_fmod.v4f32", "<4 x float>", "<4 x float>, <4 x float>"},
  {"air.fast_log10.f32", "float", "float"},
  {"air.fast_log10.v4f32", "<4 x float>", "<4 x float>"},
  {"air.fast_sinh.f32", "float", "float"},
  {"air.fast_sinh.v4f32", "<4 x float>", "<4 x float>"},
  {"air.fast_sinpi.f32", "float", "float"},
  {"air.fast_sinpi.v4f32", "<4 x float>", "<4 x float>"},
  {"air.fast_tan.f32", "float", "float"},
  {"air.fast_tan.v4f32", "<4 x float>", "<4 x float>"},
  {"air.fast_tanpi.f32", "float", "float"},
  {"air.fast_tanpi.v4f32", "<4 x float>", "<4 x float>"},
  {"air.fmod.f16", "half", "half, half"},
  {"air.fmod.f32", "float", "float, float"},
  {"air.fmod.v4f16", "<4 x half>", "<4 x half>, <4 x half>"},
  {"air.fmod.v4f32", "<4 x float>", "<4 x float>, <4 x float>"},
  {"air.hadd.s.i16", "i16", "i16, i16"},
  {"air.hadd.s.i32", "i32", "i32, i32"},
  {"air.hadd.s.i64", "i64", "i64, i64"},
  {"air.hadd.s.i8", "i8", "i8, i8"},
  {"air.hadd.s.v4i32", "<4 x i32>", "<4 x i32>, <4 x i32>"},
  {"air.hadd.u.i16", "i16", "i16, i16"},
  {"air.hadd.u.i32", "i32", "i32, i32"},
  {"air.hadd.u.i64", "i64", "i64, i64"},
  {"air.hadd.u.i8", "i8", "i8, i8"},
  {"air.hadd.u.v4i32", "<4 x i32>", "<4 x i32>, <4 x i32>"},
  {"air.insert_bits.s.i16", "i16", "i16, i16, i32, i32"},
  {"air.insert_bits.s.i32", "i32", "i32, i32, i32, i32"},
  {"air.insert_bits.s.i64", "i64", "i64, i64, i32, i32"},
  {"air.insert_bits.s.i8", "i8", "i8, i8, i32, i32"},
  {"air.insert_bits.s.v4i32", "<4 x i32>", "<4 x i32>, <4 x i32>, i32, i32"},
  {"air.insert_bits.u.i16", "i16", "i16, i16, i32, i32"},
  {"air.insert_bits.u.i32", "i32", "i32, i32, i32, i32"},
  {"air.insert_bits.u.i64", "i64", "i64, i64, i32, i32"},
  {"air.insert_bits.u.i8", "i8", "i8, i8, i32, i32"},
  {"air.insert_bits.u.v4i32", "<4 x i32>", "<4 x i32>, <4 x i32>, i32, i32"},
  {"air.log10.f16", "half", "half"},
  {"air.log10.f32", "float", "float"},
  {"air.log10.v4f16", "<4 x half>", "<4 x half>"},
  {"air.log10.v4f32", "<4 x float>", "<4 x float>"},
  {"air.mad24.s.i32", "i32", "i32, i32, i32"},
  {"air.mad_hi.s.i16", "i16", "i16, i16, i16"},
  {"air.mad_hi.s.i32", "i32", "i32, i32, i32"},
  {"air.mad_hi.s.i64", "i64", "i64, i64, i64"},
  {"air.mad_hi.s.i8", "i8", "i8, i8, i8"},
  {"air.mad_hi.s.v4i32", "<4 x i32>", "<4 x i32>, <4 x i32>, <4 x i32>"},
  {"air.mad_hi.u.i16", "i16", "i16, i16, i16"},
  {"air.mad_hi.u.i32", "i32", "i32, i32, i32"},
  {"air.mad_hi.u.i64", "i64", "i64, i64, i64"},
  {"air.mad_hi.u.i8", "i8", "i8, i8, i8"},
  {"air.mad_hi.u.v4i32", "<4 x i32>", "<4 x i32>, <4 x i32>, <4 x i32>"},
  {"air.mad_sat.s.i16", "i16", "i16, i16, i16"},
  {"air.mad_sat.s.i32", "i32", "i32, i32, i32"},
  {"air.mad_sat.s.i64", "i64", "i64, i64, i64"},
  {"air.mad_sat.s.i8", "i8", "i8, i8, i8"},
  {"air.mad_sat.s.v4i32", "<4 x i32>", "<4 x i32>, <4 x i32>, <4 x i32>"},
  {"air.mad_sat.u.i16", "i16", "i16, i16, i16"},
  {"air.mad_sat.u.i32", "i32", "i32, i32, i32"},
  {"air.mad_sat.u.i64", "i64", "i64, i64, i64"},
  {"air.mad_sat.u.i8", "i8", "i8, i8, i8"},
  {"air.mad_sat.u.v4i32", "<4 x i32>", "<4 x i32>, <4 x i32>, <4 x i32>"},
  {"air.max3.s.i16", "i16", "i16, i16, i16"},
  {"air.max3.s.i32", "i32", "i32, i32, i32"},
  {"air.max3.s.i64", "i64", "i64, i64, i64"},
  {"air.max3.s.i8", "i8", "i8, i8, i8"},
  {"air.max3.s.v4i32", "<4 x i32>", "<4 x i32>, <4 x i32>, <4 x i32>"},
  {"air.max3.u.i16", "i16", "i16, i16, i16"},
  {"air.max3.u.i32", "i32", "i32, i32, i32"},
  {"air.max3.u.i64", "i64", "i64, i64, i64"},
  {"air.max3.u.i8", "i8", "i8, i8, i8"},
  {"air.max3.u.v4i32", "<4 x i32>", "<4 x i32>, <4 x i32>, <4 x i32>"},
  {"air.median3.s.i16", "i16", "i16, i16, i16"},
  {"air.median3.s.i32", "i32", "i32, i32, i32"},
  {"air.median3.s.i64", "i64", "i64, i64, i64"},
  {"air.median3.s.i8", "i8", "i8, i8, i8"},
  {"air.median3.s.v4i32", "<4 x i32>", "<4 x i32>, <4 x i32>, <4 x i32>"},
  {"air.median3.u.i16", "i16", "i16, i16, i16"},
  {"air.median3.u.i32", "i32", "i32, i32, i32"},
  {"air.median3.u.i64", "i64", "i64, i64, i64"},
  {"air.median3.u.i8", "i8", "i8, i8, i8"},
  {"air.median3.u.v4i32", "<4 x i32>", "<4 x i32>, <4 x i32>, <4 x i32>"},
  {"air.min3.s.i16", "i16", "i16, i16, i16"},
  {"air.min3.s.i32", "i32", "i32, i32, i32"},
  {"air.min3.s.i64", "i64", "i64, i64, i64"},
  {"air.min3.s.i8", "i8", "i8, i8, i8"},
  {"air.min3.s.v4i32", "<4 x i32>", "<4 x i32>, <4 x i32>, <4 x i32>"},
  {"air.min3.u.i16", "i16", "i16, i16, i16"},
  {"air.min3.u.i32", "i32", "i32, i32, i32"},
  {"air.min3.u.i64", "i64", "i64, i64, i64"},
  {"air.min3.u.i8", "i8", "i8, i8, i8"},
  {"air.min3.u.v4i32", "<4 x i32>", "<4 x i32>, <4 x i32>, <4 x i32>"},
  {"air.mul24.s.i32", "i32", "i32, i32"},
  {"air.mul_hi.s.i16", "i16", "i16, i16"},
  {"air.mul_hi.s.i32", "i32", "i32, i32"},
  {"air.mul_hi.s.i64", "i64", "i64, i64"},
  {"air.mul_hi.s.i8", "i8", "i8, i8"},
  {"air.mul_hi.s.v4i32", "<4 x i32>", "<4 x i32>, <4 x i32>"},
  {"air.mul_hi.u.i16", "i16", "i16, i16"},
  {"air.mul_hi.u.i32", "i32", "i32, i32"},
  {"air.mul_hi.u.i64", "i64", "i64, i64"},
  {"air.mul_hi.u.i8", "i8", "i8, i8"},
  {"air.mul_hi.u.v4i32", "<4 x i32>", "<4 x i32>, <4 x i32>"},
  {"air.nextafter.f16", "half", "half, half"},
  {"air.nextafter.f32", "float", "float, float"},
  {"air.nextafter.v4f16", "<4 x half>", "<4 x half>, <4 x half>"},
  {"air.nextafter.v4f32", "<4 x float>", "<4 x float>, <4 x float>"},
  {"air.popcount.i16", "i16", "i16"},
  {"air.popcount.i32", "i32", "i32"},
  {"air.popcount.i64", "i64", "i64"},
  {"air.popcount.i8", "i8", "i8"},
  {"air.popcount.v4i32", "<4 x i32>", "<4 x i32>"},
  {"air.reverse_bits.i16", "i16", "i16"},
  {"air.reverse_bits.i64", "i64", "i64"},
  {"air.reverse_bits.i8", "i8", "i8"},
  {"air.reverse_bits.v4i32", "<4 x i32>", "<4 x i32>"},
  {"air.rhadd.s.i16", "i16", "i16, i16"},
  {"air.rhadd.s.i32", "i32", "i32, i32"},
  {"air.rhadd.s.i64", "i64", "i64, i64"},
  {"air.rhadd.s.i8", "i8", "i8, i8"},
  {"air.rhadd.s.v4i32", "<4 x i32>", "<4 x i32>, <4 x i32>"},
  {"air.rhadd.u.i16", "i16", "i16, i16"},
  {"air.rhadd.u.i32", "i32", "i32, i32"},
  {"air.rhadd.u.i64", "i64", "i64, i64"},
  {"air.rhadd.u.i8", "i8", "i8, i8"},
  {"air.rhadd.u.v4i32", "<4 x i32>", "<4 x i32>, <4 x i32>"},
  {"air.rotate.i16", "i16", "i16, i16"},
  {"air.rotate.i32", "i32", "i32, i32"},
  {"air.rotate.i64", "i64", "i64, i64"},
  {"air.rotate.i8", "i8", "i8, i8"},
  {"air.rotate.v4i32", "<4 x i32>", "<4 x i32>, <4 x i32>"},
  {"air.sinh.f16", "half", "half"},
  {"air.sinh.f32", "float", "float"},
  {"air.sinh.v4f16", "<4 x half>", "<4 x half>"},
  {"air.sinh.v4f32", "<4 x float>", "<4 x float>"},
  {"air.sinpi.f16", "half", "half"},
  {"air.sinpi.f32", "float", "float"},
  {"air.sinpi.v4f16", "<4 x half>", "<4 x half>"},
  {"air.sinpi.v4f32", "<4 x float>", "<4 x float>"},
  {"air.sub_sat.s.i16", "i16", "i16, i16"},
  {"air.sub_sat.s.i32", "i32", "i32, i32"},
  {"air.sub_sat.s.i64", "i64", "i64, i64"},
  {"air.sub_sat.s.i8", "i8", "i8, i8"},
  {"air.sub_sat.s.v4i32", "<4 x i32>", "<4 x i32>, <4 x i32>"},
  {"air.sub_sat.u.i16", "i16", "i16, i16"},
  {"air.sub_sat.u.i32", "i32", "i32, i32"},
  {"air.sub_sat.u.i64", "i64", "i64, i64"},
  {"air.sub_sat.u.i8", "i8", "i8, i8"},
  {"air.sub_sat.u.v4i32", "<4 x i32>", "<4 x i32>, <4 x i32>"},
  {"air.tan.f16", "half", "half"},
  {"air.tan.f32", "float", "float"},
  {"air.tan.v4f16", "<4 x half>", "<4 x half>"},
  {"air.tan.v4f32", "<4 x float>", "<4 x float>"},
  {"air.tanh.f16", "half", "half"},
  {"air.tanh.f32", "float", "float"},
  {"air.tanh.v4f16", "<4 x half>", "<4 x half>"},
  {"air.tanh.v4f32", "<4 x float>", "<4 x float>"},
  {"air.tanpi.f16", "half", "half"},
  {"air.tanpi.f32", "float", "float"},
  {"air.tanpi.v4f16", "<4 x half>", "<4 x half>"},
  {"air.tanpi.v4f32", "<4 x float>", "<4 x float>"},
};


// A kernel `out[tid] = name(operands)`: each operand is an LLVM constant, or (an empty string) a load of out[tid] of its
// type, so the call is the shader's only computation. An i1 operand (clz / ctz: zero is poison) is false.
static std::vector<std::string> airTypes(const std::string &list) {
  std::vector<std::string> r; size_t at = 0;
  while (at < list.size()) { size_t comma = list.find(", ", at); if (comma == std::string::npos) comma = list.size();
                             r.push_back(list.substr(at, comma - at)); at = comma + 2; }
  return r;
}
static unsigned airAlign(const std::string &t) {
  std::string e = t.find(" x ") != std::string::npos ? t.substr(t.find(" x ") + 3, t.size() - t.find(" x ") - 4) : t;
  return e == "i8" ? 1 : e == "i16" || e == "half" ? 2 : e == "i64" || e == "double" ? 8 : 4;
}
static std::string mathKernel(const AirDecl &d, const std::vector<std::string> &operands) {
  std::vector<std::string> types = airTypes(d.args);
  std::string t = "define void @kern_math(ptr addrspace(1) %out, i32 %tid) {\n  %i = zext i32 %tid to i64\n", call;
  for (size_t k = 0; k < types.size(); k++) {
    std::string v = k < operands.size() && !operands[k].empty() ? operands[k] : "";
    if (types[k] == "i1") v = "false";
    if (v.empty()) {
      std::string n = std::to_string(k), al = std::to_string(airAlign(types[k]));
      t += "  %p" + n + " = getelementptr inbounds " + types[k] + ", ptr addrspace(1) %out, i64 %i\n";
      t += "  %a" + n + " = load " + types[k] + ", ptr addrspace(1) %p" + n + ", align " + al + "\n";
      v = "%a" + n;
    }
    call += (k ? ", " : "") + types[k] + " " + v;
  }
  t += std::string("  %r = call ") + d.ret + " @" + d.name + "(" + call + ")\n";
  t += std::string("  %pr = getelementptr inbounds ") + d.ret + ", ptr addrspace(1) %out, i64 %i\n";
  t += std::string("  store ") + d.ret + " %r, ptr addrspace(1) %pr, align " + std::to_string(airAlign(d.ret)) + "\n  ret void\n}\n";
  t += std::string("declare ") + d.ret + " @" + d.name + "(" + d.args + ")\n";
  t += "!air.kernel = !{!15}\n!15 = !{ptr @kern_math, !16, !17}\n!16 = !{}\n!17 = !{!18, !19}\n"
       "!18 = !{i32 0, !\"air.buffer\", !\"air.location_index\", i32 1, i32 1, !\"air.read_write\", !\"air.address_space\", i32 1, "
       "!\"air.arg_type_size\", i32 4, !\"air.arg_type_align_size\", i32 4, !\"air.arg_type_name\", !\"uint\", !\"air.arg_name\", !\"out\"}\n"
       "!19 = !{i32 1, !\"air.thread_position_in_grid\", !\"air.arg_type_name\", !\"uint\", !\"air.arg_name\", !\"tid\"}\n";
  return t;
}
static bsn_options kernelOptions() {
  bsn_options o; memset(&o, 0, sizeof o); o.size = sizeof o; o.local_size[0] = o.local_size[1] = o.local_size[2] = 1; return o;
}

// The stored value of a constant-operand kernel, folded by Mesa's own NIR constant evaluation (the opcode semantics
// every backend implements; fsin / fcos fold through the host's sinf / cosf). False when the store is not constant.
struct Folded { bool ok = false; uint64_t bits = 0; unsigned bit_size = 0; std::string err; };
static Folded foldCall(const char *name, const char *ret, const char *args, const std::vector<std::string> &operands) {
  AirDecl d{name, ret, args}; Folded f;
  std::string ir = mathKernel(d, operands);
  bsn_options o = kernelOptions();
  Compiled c = compile(ir.c_str(), BSN_STAGE_KERNEL, &o);
  if (c.rc) { f.err = c.err; return f; }
  void *ctx = ralloc_context(nullptr);
  nir_shader *n = bsn_container_read(ctx, c.bytes.data(), c.bytes.size(), nullptr, nullptr);
  bool progress;
  do { progress = false; progress |= nir_opt_constant_folding(n); progress |= nir_opt_copy_prop(n); progress |= nir_opt_dce(n); } while (progress);
  forEachIntrinsic(n, [&](nir_intrinsic_instr *in) {
    const nir_intrinsic_info *info = &nir_intrinsic_infos[in->intrinsic];
    if (strncmp(info->name, "store_", 6)) return;
    nir_src &value = in->src[in->intrinsic == nir_intrinsic_store_deref ? 1 : 0];
    f.bit_size = value.ssa->bit_size;
    if (nir_src_is_const(value)) { f.ok = true; f.bits = nir_src_comp_as_uint(value, 0); }
    else f.err = "store is not constant";
  });
  ralloc_free(ctx);
  return f;
}
static std::string floatLiteral(float v) { double d = v; uint64_t u; memcpy(&u, &d, 8); char s[32]; snprintf(s, sizeof s, "0x%016llX", (unsigned long long)u); return s; }
static float asFloat(uint64_t bits) { uint32_t u = uint32_t(bits); float v; memcpy(&v, &u, 4); return v; }
static uint32_t floatBits(float v) { uint32_t u; memcpy(&u, &v, 4); return u; }
static int64_t ulpDistance(float a, float b) {   // along the ordered float line; equal for +0 / -0
  auto key = [](float v) { int64_t u = floatBits(v); return u & 0x80000000 ? -(u & 0x7fffffff) : u; };
  return std::llabs(key(a) - key(b));
}
static float halfValue(uint16_t h) {
  int e = (h >> 10) & 31, m = h & 1023; float v = e ? std::ldexp(float(m | 1024), e - 25) : std::ldexp(float(m), -24);
  if (e == 31) v = m ? NAN : INFINITY;
  return h & 0x8000 ? -v : v;
}

// Setup Assistant's textFragment form. A device pointer that is a table entry or nullptr (a phi with null),
// compared with null, selected against null and loaded only when it is not null.
static const char *FRAGMENT_NULL_POINTER = R"AIR(
define <4 x float> @frag_null(<4 x float> %pos, ptr addrspace(1) %table) {
entry:
  %px = extractelement <4 x float> %pos, i64 0
  %x = fptoui float %px to i32
  %w = load i32, ptr addrspace(1) %table, align 4
  %in = icmp ult i32 %x, %w
  br i1 %in, label %cell, label %join
cell:
  %e = add i32 %x, 2
  %ei = zext i32 %e to i64
  %ep = getelementptr inbounds i32, ptr addrspace(1) %table, i64 %ei
  %o = load i32, ptr addrspace(1) %ep, align 4
  %oi = sext i32 %o to i64
  %p = getelementptr inbounds i32, ptr addrspace(1) %table, i64 %oi
  br label %join
join:
  %q = phi ptr addrspace(1) [ %p, %cell ], [ null, %entry ]
  %odd = trunc i32 %x to i1
  %alt = select i1 %odd, ptr addrspace(1) null, ptr addrspace(1) %q
  %isnull = icmp eq ptr addrspace(1) %q, null
  br i1 %isnull, label %out, label %read
read:
  %v = load i32, ptr addrspace(1) %q, align 4
  %same = icmp eq ptr addrspace(1) %alt, %q
  %vs = select i1 %same, i32 %v, i32 0
  %f = sitofp i32 %vs to float
  br label %out
out:
  %r = phi float [ -1.0, %join ], [ %f, %read ]
  %c = insertelement <4 x float> zeroinitializer, float %r, i64 0
  ret <4 x float> %c
}
!air.fragment = !{!15}
!15 = !{ptr @frag_null, !16, !18}
!16 = !{!17}
!17 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!18 = !{!19, !20}
!19 = !{i32 0, !"air.position", !"air.center", !"air.no_perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"position"}
!20 = !{i32 1, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"int", !"air.arg_name", !"table"}
)AIR";

// d = a * b + c from constant buffer(0), the operations carrying FLAGS (Metal's fast-math build writes `fast`).
static const char *FRAGMENT_MAD = R"AIR(
define <4 x float> @frag_mad(<4 x float> %pos, ptr addrspace(2) %cb) {
  %k0 = load <4 x float>, ptr addrspace(2) %cb, align 16
  %p1 = getelementptr inbounds <4 x float>, ptr addrspace(2) %cb, i64 1
  %k1 = load <4 x float>, ptr addrspace(2) %p1, align 16
  %p2 = getelementptr inbounds <4 x float>, ptr addrspace(2) %cb, i64 2
  %k2 = load <4 x float>, ptr addrspace(2) %p2, align 16
  %m = fmul FLAGS <4 x float> %k0, %k1
  %r = fadd FLAGS <4 x float> %m, %k2
  ret <4 x float> %r
}
!air.fragment = !{!15}
!15 = !{ptr @frag_mad, !16, !18}
!16 = !{!17}
!17 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!18 = !{!19, !21}
!19 = !{i32 0, !"air.position", !"air.center", !"air.no_perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"position", !"air.arg_unused"}
!21 = !{i32 1, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 48, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"k"}
)AIR";
static std::string withFlags(const char *body, const char *flags) {
  std::string s = body;
  for (size_t at; (at = s.find("FLAGS")) != std::string::npos;) s.replace(at, 5, flags);
  return s;
}
struct AluCount { unsigned ffma = 0, fmul = 0, fadd = 0; };
// The container read with a backend that fuses (has_ffma | fuse, as ANV's) and its late algebraic pass run, the
// pass that fuses fadd(contract)(fmul) into ffma.
static AluCount fusedAlus(const std::string &air, uint32_t flags) {
  bsn_options o; memset(&o, 0, sizeof o); o.size = sizeof o; o.flags = flags;
  Compiled c = compile(air.c_str(), BSN_STAGE_FRAGMENT, &o);
  CHECK(c.rc == BSN_OK);
  AluCount k;
  if (c.rc) { fprintf(stderr, "  frag_mad rc=%u err=%s\n", c.rc, c.err.c_str()); return k; }
  static nir_shader_compiler_options fuse = {};
  fuse.float_mul_add32 = nir_float_muladd_support_has_ffma | nir_float_muladd_support_fuse;
  void *ctx = ralloc_context(nullptr);
  nir_shader *n = bsn_container_read(ctx, c.bytes.data(), c.bytes.size(), &fuse, nullptr);
  bool progress = false;
  NIR_PASS(progress, n, nir_opt_algebraic_late);
  NIR_PASS(progress, n, nir_opt_dce);
  nir_foreach_function_impl(impl, n) nir_foreach_block(block, impl) nir_foreach_instr(instr, block) {
    if (instr->type != nir_instr_type_alu) continue;
    nir_op op = nir_instr_as_alu(instr)->op;
    k.ffma += op == nir_op_ffma; k.fmul += op == nir_op_fmul; k.fadd += op == nir_op_fadd;
  }
  ralloc_free(ctx);
  return k;
}
// under BSN_OPT_FP_CONTRACT an fmul + fadd with Metal's fast-math flags fuses into ffma; without the
// flags (or with nnan alone) it stays exact, and without the option every operation stays exact.
static void testFpContract() {
  for (const char *flags : { "fast", "contract", "reassoc contract" }) {
    AluCount on = fusedAlus(withFlags(FRAGMENT_MAD, flags), BSN_OPT_FP_CONTRACT);
    CHECK(on.ffma >= 1 && on.fmul == 0 && on.fadd == 0);
    AluCount off = fusedAlus(withFlags(FRAGMENT_MAD, flags), 0);
    CHECK(off.ffma == 0 && off.fmul >= 1 && off.fadd >= 1);
  }
  for (const char *flags : { "", "nnan ninf", "reassoc" }) {
    AluCount on = fusedAlus(withFlags(FRAGMENT_MAD, flags), BSN_OPT_FP_CONTRACT);
    CHECK(on.ffma == 0 && on.fmul >= 1 && on.fadd >= 1);
  }
}

// The AIR call site controls whether interpolation rounds after the multiply.
static void testMixContract() {
  const char *body = R"AIR(
declare <4 x float> @air.mix.v4f32(<4 x float>, <4 x float>, <4 x float>)
define <4 x float> @frag_mix(<4 x float> %pos) {
  %y = shufflevector <4 x float> %pos, <4 x float> poison, <4 x i32> <i32 1, i32 2, i32 3, i32 0>
  %a = shufflevector <4 x float> %pos, <4 x float> poison, <4 x i32> <i32 2, i32 3, i32 0, i32 1>
  %r = call FLAGS <4 x float> @air.mix.v4f32(<4 x float> %pos, <4 x float> %y, <4 x float> %a)
  ret <4 x float> %r
}
!air.fragment = !{!0}
!0 = !{ptr @frag_mix, !1, !3}
!1 = !{!2}
!2 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!3 = !{!4}
!4 = !{i32 0, !"air.position", !"air.center", !"air.no_perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"position"}
)AIR";
  for (const char *flags : {"contract", "fast"}) {
    CHECK(fusedAlus(withFlags(body, flags), BSN_OPT_FP_CONTRACT).ffma > 0);
    CHECK(fusedAlus(withFlags(body, flags), 0).ffma == 0);
  }
  for (const char *flags : {"", "reassoc", "nnan ninf"})
    CHECK(fusedAlus(withFlags(body, flags), BSN_OPT_FP_CONTRACT).ffma == 0);
}

// Division needs permission both for reciprocal multiplication and for fusion with an add.
static void testDivContract() {
  std::string body = FRAGMENT_MAD;
  body.replace(body.find("fmul FLAGS"), 4, "fdiv");
  for (const char *flags : {"fast", "arcp contract"}) {
    CHECK(fusedAlus(withFlags(body.c_str(), flags), BSN_OPT_FP_CONTRACT).ffma > 0);
    CHECK(fusedAlus(withFlags(body.c_str(), flags), 0).ffma == 0);
  }
  for (const char *flags : {"", "arcp", "contract"})
    CHECK(fusedAlus(withFlags(body.c_str(), flags), BSN_OPT_FP_CONTRACT).ffma == 0);
}

// A packed half3 ends at its sixth byte. A position-indexed read from the same Metal buffer
// still needs the address-table path even when the draw can bind the fixed reads directly.
static void testBoundHalfWindow() {
  const char *air = R"AIR(
define <4 x float> @half_window(<4 x float> %pos, ptr addrspace(2) %buf) {
  %base = getelementptr i8, ptr addrspace(2) %buf, i64 18
  %rgb = load <3 x half>, ptr addrspace(2) %base, align 2
  %xy = extractelement <4 x float> %pos, i32 0
  %i = fptoui float %xy to i32
  %dynamic = getelementptr half, ptr addrspace(2) %buf, i32 %i
  %weight = load half, ptr addrspace(2) %dynamic, align 2
  %rgba = shufflevector <3 x half> %rgb, <3 x half> poison, <4 x i32> <i32 0, i32 1, i32 2, i32 0>
  %out = insertelement <4 x half> %rgba, half %weight, i32 3
  %wide = fpext <4 x half> %out to <4 x float>
  ret <4 x float> %wide
}
!air.fragment = !{!0}
!0 = !{ptr @half_window, !1, !3}
!1 = !{!2}
!2 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!3 = !{!4, !5}
!4 = !{i32 0, !"air.position", !"air.center", !"air.no_perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"position"}
!5 = !{i32 1, !"air.buffer", !"air.location_index", i32 3, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 24, !"air.arg_type_align_size", i32 2, !"air.arg_type_name", !"half", !"air.arg_name", !"buf"}
)AIR";
  bsn_options opts = {};
  opts.size = sizeof(opts);
  opts.flags = BSN_OPT_BOUND_CONSTANT_LOADS | BSN_OPT_CONSTANT_REORDER;
  Compiled c = compile(air, BSN_STAGE_FRAGMENT, &opts);
  CHECK(c.rc == BSN_OK);
  if (c.rc) return;
  const bsn_sidecar *sc = sidecarOf(c.bytes);
  CHECK(sc && bit(sc->slot_mask, 3));
  if (!sc) return;
  const auto *bindings = (const bsn_binding *)((const uint8_t *)sc + sc->bindings_offset);
  unsigned end = 0;
  for (unsigned i = 0; i < sc->n_bindings; i++)
    if (bindings[i].kind == BSN_BIND_BUFFER && bindings[i].set == 1 && bindings[i].metal_index == 3)
      end = bindings[i].flags >> BSN_BIND_DIRECT_END_SHIFT;
  CHECK(end == 24);

  void *ctx = ralloc_context(nullptr);
  nir_shader *n = bsn_container_read(ctx, c.bytes.data(), c.bytes.size(), nullptr, nullptr);
  bool packed = false, dynamic = false;
  forEachIntrinsic(n, [&](nir_intrinsic_instr *in) {
    if (in->intrinsic == nir_intrinsic_load_global_constant && in->def.bit_size == 16) dynamic = true;
    if (in->intrinsic != nir_intrinsic_load_deref) return;
    auto *d = nir_src_as_deref(in->src[0]);
    if (!d || !(d->modes & nir_var_mem_ssbo) || d->deref_type != nir_deref_type_ptr_as_array) return;
    auto *base = nir_deref_instr_parent(d);
    if (!base || base->deref_type != nir_deref_type_cast) return;
    auto *descriptor = nir_instr_as_intrinsic(nir_def_instr(base->parent.ssa));
    CHECK(descriptor->intrinsic == nir_intrinsic_load_vulkan_descriptor);
    auto *resource = nir_instr_as_intrinsic(nir_def_instr(descriptor->src[0].ssa));
    packed |= resource->intrinsic == nir_intrinsic_vulkan_resource_index &&
              nir_intrinsic_desc_set(resource) == 1 && nir_intrinsic_binding(resource) == 3 &&
              base->cast.ptr_stride == 2 &&
              nir_src_is_const(d->arr.index) && nir_src_as_uint(d->arr.index) == 9 &&
              in->def.bit_size == 16 && in->def.num_components == 3;
  });
  CHECK(packed && dynamic);
  ralloc_free(ctx);
}

// under BSN_OPT_CONSTANT_REORDER constant buffer(0)'s reads are load_global_constant, non-writeable and
// can-reorder (the form Intel's blockify_uniform_loads turns into a block load), with the table as a buffer or pushed;
// without it they are load_global, non-writeable only.
static void testConstantReorder() {
  for (uint32_t extra : { 0u, (uint32_t)BSN_OPT_TABLE_PUSH }) for (int on = 0; on < 2; on++) {
    bsn_options o; memset(&o, 0, sizeof o); o.size = sizeof o; o.flags = extra | (on ? BSN_OPT_CONSTANT_REORDER : 0);
    Compiled c = compile(withFlags(FRAGMENT_MAD, "fast").c_str(), BSN_STAGE_FRAGMENT, &o);
    CHECK(c.rc == BSN_OK);
    if (c.rc) { fprintf(stderr, "  frag_mad rc=%u err=%s\n", c.rc, c.err.c_str()); return; }
    void *ctx = ralloc_context(nullptr);
    nir_shader *n = bsn_container_read(ctx, c.bytes.data(), c.bytes.size(), nullptr, nullptr);
    unsigned global = 0, reorder = 0, other = 0;
    forEachIntrinsic(n, [&](nir_intrinsic_instr *in) {
      if (in->intrinsic == nir_intrinsic_load_global_constant && in->def.bit_size == 64 && in->def.num_components == 1) return;  // the pushed table
      if (in->intrinsic == nir_intrinsic_load_global)
        (nir_intrinsic_access(in) == ACCESS_NON_WRITEABLE ? global : other)++;
      if (in->intrinsic == nir_intrinsic_load_global_constant)
        (nir_intrinsic_access(in) == (ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER) && in->def.bit_size == 32 ? reorder : other)++;
    });
    CHECK(other == 0 && (on ? global == 0 && reorder >= 1 : global >= 1 && reorder == 0));
    ralloc_free(ctx);
  }
}

// under BSN_OPT_FP16_MODE_ON_USE a shader with no 16-bit float operation has no float controls, one
// that rounds to half keeps DENORM_PRESERVE_FP16 | RTE_FP16 (MSL 8.6); without the flag both keep them.
static void testFp16ModeOnUse() {
  const unsigned fp16 = FLOAT_CONTROLS_DENORM_PRESERVE_FP16 | FLOAT_CONTROLS_ROUNDING_MODE_RTE_FP16;
  std::string plain = withFlags(FRAGMENT_MAD, "fast"), half = plain;
  const std::string ret = "  ret <4 x float> %r\n";
  half.replace(half.find(ret), ret.size(), "  %h = fptrunc <4 x float> %r to <4 x half>\n  %e = fpext <4 x half> %h to <4 x float>\n  ret <4 x float> %e\n");
  for (int on = 0; on < 2; on++) for (int withHalf = 0; withHalf < 2; withHalf++) {
    bsn_options o; memset(&o, 0, sizeof o); o.size = sizeof o; o.flags = on ? BSN_OPT_FP16_MODE_ON_USE : 0;
    Compiled c = compile((withHalf ? half : plain).c_str(), BSN_STAGE_FRAGMENT, &o);
    CHECK(c.rc == BSN_OK);
    if (c.rc) { fprintf(stderr, "  frag_mad rc=%u err=%s\n", c.rc, c.err.c_str()); return; }
    void *ctx = ralloc_context(nullptr);
    nir_shader *n = bsn_container_read(ctx, c.bytes.data(), c.bytes.size(), nullptr, nullptr);
    CHECK(n->info.float_controls_execution_mode == (on && !withHalf ? 0u : fp16));
    ralloc_free(ctx);
  }
}

static void testNullDevicePointer() {
  Compiled c = compile(FRAGMENT_NULL_POINTER, BSN_STAGE_FRAGMENT);
  CHECK(c.rc == BSN_OK);
  if (c.rc) { fprintf(stderr, "  frag_null rc=%u err=%s\n", c.rc, c.err.c_str()); return; }
  void *ctx = ralloc_context(nullptr);
  nir_shader *n = bsn_container_read(ctx, c.bytes.data(), c.bytes.size(), nullptr, nullptr);
  unsigned global = 0, cmp64 = 0;
  forEachIntrinsic(n, [&](nir_intrinsic_instr *in) { global += in->intrinsic == nir_intrinsic_load_global; });
  nir_foreach_function_impl(impl, n) nir_foreach_block(block, impl) nir_foreach_instr(instr, block) {
    if (instr->type != nir_instr_type_alu) continue;
    nir_alu_instr *a = nir_instr_as_alu(instr);
    cmp64 += (a->op == nir_op_ieq || a->op == nir_op_ine) && nir_src_bit_size(a->src[0].src) == 64;
  }
  ralloc_free(ctx);
  CHECK(global == 3);     // the header, the entry and the cell: the cell is read through the phi's 64-bit address
  CHECK(cmp64 >= 1);      // p == nullptr and alt == p compare addresses
}

// (Apple's Metal HUD: tex[in.texture]): texture and sampler array arguments, byval [N x handle], indexed by a flat
// input or a constant. textures: array<texture2d<float>, 3> [[texture(2)]]; samplers: array<sampler, 2> [[sampler(0)]].
static std::string textureArrayFragment(const char *texIndex, const char *smpIndex) {
  auto pick = [](const char *what, const char *arr, const char *v, const char *idx) {
    std::string i = idx;
    if (i == "k") return std::string("  %") + what + "p = getelementptr inbounds " + arr + ", ptr %" + v + ", i64 0, i64 %ki\n";
    return std::string("  %") + what + "p = getelementptr inbounds i8, ptr %" + v + ", i64 " + std::to_string(8 * std::stoi(i)) + "\n";
  };
  std::string ir = "define <4 x float> @frag_arr(<4 x float> %pos, <2 x float> %uv, i32 %k, ptr byval([3 x ptr addrspace(1)]) %t, "
                   "ptr byval([2 x ptr addrspace(2)]) %s) {\n  %ki = sext i32 %k to i64\n";
  ir += pick("t", "[3 x ptr addrspace(1)]", "t", texIndex);
  ir += "  %tx = load ptr addrspace(1), ptr %tp, align 8\n";
  ir += pick("s", "[2 x ptr addrspace(2)]", "s", smpIndex);
  ir += "  %sx = load ptr addrspace(2), ptr %sp, align 8\n";
  ir += R"AIR(  %r = tail call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %tx, ptr addrspace(2) %sx, <2 x float> %uv, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)
  %c = extractvalue { <4 x float>, i8 } %r, 0
  ret <4 x float> %c
}
declare { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x float>, i1, <2 x i32>, i1, float, float, i32)
!air.fragment = !{!15}
!15 = !{ptr @frag_arr, !16, !18}
!16 = !{!17}
!17 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!18 = !{!19, !20, !21, !22, !23}
!19 = !{i32 0, !"air.position", !"air.center", !"air.no_perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"position", !"air.arg_unused"}
!20 = !{i32 1, !"air.fragment_input", !"user(uv)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
!21 = !{i32 2, !"air.fragment_input", !"user(k)", !"air.flat", !"air.arg_type_name", !"int", !"air.arg_name", !"k"}
!22 = !{i32 3, !"air.texture", !"air.location_index", i32 2, i32 3, !"air.sample", !"air.arg_type_name", !"array<texture2d<float, sample>, 3>", !"air.arg_name", !"tex"}
!23 = !{i32 4, !"air.sampler", !"air.location_index", i32 0, i32 2, !"air.arg_type_name", !"array<sampler, 2>", !"air.arg_name", !"states"}
)AIR";
  return ir;
}

// Each case: the tex instructions and the texture / sampler bindings they read; a dynamic index runs the sample on
// every element (no control flow) and selects the result, so all the array's bindings are in the layout.
static void testTextureArrays() {
  struct Case { const char *t, *s; unsigned samples; std::set<unsigned> textures, samplers; } cases[] = {
    {"k", "1", 3, {34, 35, 36}, {161}},          // the HUD's form: a varying texture index
    {"2", "k", 2, {36}, {160, 161}},             // constant texture, varying sampler
    {"0", "0", 1, {34}, {160}},                  // constant indices: one sample, one binding each
    {"k", "k", 6, {34, 35, 36}, {160, 161}},
  };
  for (const Case &k : cases) {
    std::string ir = textureArrayFragment(k.t, k.s);
    Compiled c = compile(ir.c_str(), BSN_STAGE_FRAGMENT);
    CHECK(c.rc == BSN_OK);
    if (c.rc) { fprintf(stderr, "  tex[%s] sampler[%s] rc=%u err=%s\n", k.t, k.s, c.rc, c.err.c_str()); continue; }
    const bsn_sidecar *sc = sidecarOf(c.bytes);
    CHECK(sc != nullptr);
    if (!sc) continue;
    for (unsigned b = 32; b < 40; b++) CHECK(bit(sc->slot_mask, b) == (k.textures.count(b) != 0));
    for (unsigned b = 160; b < 164; b++) CHECK(bit(sc->slot_mask, b) == (k.samplers.count(b) != 0));
    void *ctx = ralloc_context(nullptr);
    nir_shader *n = bsn_container_read(ctx, c.bytes.data(), c.bytes.size(), nullptr, nullptr);
    unsigned samples = 0, branches = 0; std::set<unsigned> textures, samplers;
    nir_foreach_function_impl(impl, n) {
      nir_foreach_block(block, impl) nir_foreach_instr(instr, block) {
        if (instr->type != nir_instr_type_tex) continue;
        auto *tex = nir_instr_as_tex(instr);
        samples++;
        int ti = nir_tex_instr_src_index(tex, nir_tex_src_texture_deref), si = nir_tex_instr_src_index(tex, nir_tex_src_sampler_deref);
        if (ti >= 0) textures.insert(nir_deref_instr_get_variable(nir_src_as_deref(tex->src[ti].src))->data.binding);
        if (si >= 0) samplers.insert(nir_deref_instr_get_variable(nir_src_as_deref(tex->src[si].src))->data.binding);
      }
      foreach_list_typed(nir_cf_node, node, node, &impl->body) branches += node->type != nir_cf_node_block;
    }
    ralloc_free(ctx);
    CHECK(samples == k.samples && textures == k.textures && samplers == k.samplers && branches == 0);
    if (samples != k.samples || textures != k.textures || samplers != k.samplers)
      fprintf(stderr, "  tex[%s] sampler[%s]: %u samples, %zu textures, %zu samplers\n", k.t, k.s, samples, textures.size(), samplers.size());
  }
  // A constant index past the array is refused (Metal: undefined); the frontend never reads a neighbouring slot.
  std::string past = textureArrayFragment("3", "0");
  CHECK(compile(past.c_str(), BSN_STAGE_FRAGMENT).rc != BSN_OK);
}

// every signature in MATH_869 translates with non-constant operands (no unsupported-intrinsic refusal).
static void testMathIntrinsicsTranslate() {
  bsn_options o = kernelOptions(); unsigned refused = 0;
  for (const AirDecl &d : MATH_869) {
    std::string ir = mathKernel(d, {});
    Compiled c = compile(ir.c_str(), BSN_STAGE_KERNEL, &o);
    if (c.rc) { refused++; fprintf(stderr, "  %s rc=%u err=%s\n", d.name, c.rc, c.err.c_str()); }
  }
  CHECK(refused == 0);
}

// integer results of the translated NIR, folded, against the MSL definitions computed here at 128 bits.
static void testIntegerMathValues() {
  struct W { unsigned bits; const char *t; } widths[] = {{8, "i8"}, {16, "i16"}, {32, "i32"}, {64, "i64"}};
  unsigned wrong = 0, checked = 0;
  for (const W &w : widths) {
    const unsigned n = w.bits; const __int128 one = 1;
    const uint64_t mask = n == 64 ? ~0ull : (1ull << n) - 1;
    auto sx = [&](uint64_t v) { v &= mask; return n == 64 ? __int128(int64_t(v)) : __int128(int64_t(v << (64 - n)) >> (64 - n)); };
    auto ux = [&](uint64_t v) { return __int128(v & mask); };
    const __int128 smin = -(one << (n - 1)), smax = (one << (n - 1)) - 1, umax = (one << n) - 1;
    const uint64_t values[] = {0, 1, mask, uint64_t(1) << (n - 1), mask >> 1, 0x5a5a5a5a5a5a5a5aull & mask, 3, uint64_t(-7) & mask};
    auto lit = [&](uint64_t v) { return std::to_string(int64_t(sx(v))); };
    auto check = [&](const std::string &name, const std::vector<uint64_t> &in, __int128 expect, unsigned argc, bool i1) {
      std::string args = w.t; for (unsigned k = 1; k < argc; k++) args += std::string(", ") + w.t;
      if (i1) args += ", i1";
      std::vector<std::string> ops; for (uint64_t v : in) ops.push_back(lit(v));
      Folded f = foldCall(name.c_str(), w.t, args.c_str(), ops); checked++;
      if (!f.ok || (f.bits & mask) != (uint64_t(expect) & mask)) {
        wrong++;
        fprintf(stderr, "  %s(%s%s%s) = %llx (%s), expected %llx\n", name.c_str(), lit(in[0]).c_str(), in.size() > 1 ? ", " : "",
                in.size() > 1 ? lit(in[1]).c_str() : "", (unsigned long long)(f.bits & mask), f.ok ? "folded" : f.err.c_str(),
                (unsigned long long)(uint64_t(expect) & mask));
      }
    };
    auto sat = [&](__int128 v, bool s) { return s ? std::min(std::max(v, smin), smax) : std::min(std::max(v, __int128(0)), umax); };
    for (unsigned i = 0; i < 8; i++) {
      uint64_t a = values[i], b2 = values[(i * 3 + 1) % 8], c = values[(i * 5 + 2) % 8];
      for (bool s : {true, false}) {
        const std::string sg = s ? ".s." : ".u.";
        auto X = [&](uint64_t v) { return s ? sx(v) : ux(v); };
        __int128 x = X(a), y = X(b2), z = X(c), d = x - y;
        check("air.abs_diff" + sg + w.t, {a, b2}, d < 0 ? -d : d, 2, false);
        check("air.add_sat" + sg + w.t, {a, b2}, sat(x + y, s), 2, false);
        check("air.sub_sat" + sg + w.t, {a, b2}, sat(x - y, s), 2, false);
        check("air.hadd" + sg + w.t, {a, b2}, (x + y) >> 1, 2, false);
        check("air.rhadd" + sg + w.t, {a, b2}, (x + y + 1) >> 1, 2, false);
        // An unsigned 64-bit product needs all 128 bits unsigned.
        typedef unsigned __int128 u128;
        const u128 up = u128(x) * u128(y);
        const __int128 high = s || n < 64 ? (x * y) >> n : __int128(up >> 64);
        const __int128 madSat = s || n < 64 ? sat(x * y + z, s) : (up >> 64) || up + u128(z) > u128(umax) ? umax : __int128(up + u128(z));
        check("air.mul_hi" + sg + w.t, {a, b2}, high, 2, false);
        check("air.mad_hi" + sg + w.t, {a, b2, c}, high + z, 3, false);
        check("air.mad_sat" + sg + w.t, {a, b2, c}, madSat, 3, false);
        check("air.max3" + sg + w.t, {a, b2, c}, std::max(x, std::max(y, z)), 3, false);
        check("air.min3" + sg + w.t, {a, b2, c}, std::min(x, std::min(y, z)), 3, false);
        check("air.median3" + sg + w.t, {a, b2, c}, std::max(std::min(x, y), std::min(std::max(x, y), z)), 3, false);
        if (!s) check(std::string("air.abs.u.") + w.t, {a}, x, 1, false);
        // extract_bits / insert_bits: offset + count within the width, count 0 and the full width included.
        const unsigned fields[][2] = {{0, 0}, {0, n}, {1, 3}, {n - 3, 3}, {2, n - 2}, {n / 2, n / 2}};
        for (auto &fc : fields) {
          unsigned offset = fc[0], count = fc[1];
          __int128 field = count ? (ux(a) >> offset) & ((one << count) - 1) : 0;
          if (s && count && (field >> (count - 1)) & 1) field -= one << count;
          std::vector<std::string> ops{lit(a), std::to_string(offset), std::to_string(count)};
          Folded f = foldCall(("air.extract_bits" + sg + w.t).c_str(), w.t, (std::string(w.t) + ", i32, i32").c_str(), ops); checked++;
          if (!f.ok || (f.bits & mask) != (uint64_t(field) & mask)) {
            wrong++; fprintf(stderr, "  extract_bits%s%s(%s, %u, %u) = %llx, expected %llx\n", sg.c_str(), w.t, lit(a).c_str(), offset, count,
                             (unsigned long long)(f.bits & mask), (unsigned long long)(uint64_t(field) & mask));
          }
          uint64_t fieldMask = count == 64 ? ~0ull : ((uint64_t(1) << count) - 1) << offset;
          uint64_t inserted = ((a & ~fieldMask) | ((b2 << offset) & fieldMask)) & mask;
          std::vector<std::string> iops{lit(a), lit(b2), std::to_string(offset), std::to_string(count)};
          f = foldCall(("air.insert_bits" + sg + w.t).c_str(), w.t, (std::string(w.t) + ", " + w.t + ", i32, i32").c_str(), iops); checked++;
          if (!f.ok || (f.bits & mask) != inserted) {
            wrong++; fprintf(stderr, "  insert_bits%s%s(%s, %s, %u, %u) = %llx, expected %llx\n", sg.c_str(), w.t, lit(a).c_str(),
                             lit(b2).c_str(), offset, count, (unsigned long long)(f.bits & mask), (unsigned long long)inserted);
          }
        }
      }
      uint64_t ua = a & mask; unsigned lead = 0, trail = 0, pop = 0;
      while (lead < n && !((ua >> (n - 1 - lead)) & 1)) lead++;
      while (trail < n && !((ua >> trail) & 1)) trail++;
      for (unsigned k = 0; k < n; k++) pop += (ua >> k) & 1;
      uint64_t reversed = 0; for (unsigned k = 0; k < n; k++) reversed |= ((ua >> k) & 1) << (n - 1 - k);
      unsigned r = unsigned(b2 & 0xff) % n;
      uint64_t rotated = r ? ((ua << r) | (ua >> (n - r))) & mask : ua;
      check(std::string("air.clz.") + w.t, {a}, lead, 1, true);
      check(std::string("air.ctz.") + w.t, {a}, trail, 1, true);
      check(std::string("air.popcount.") + w.t, {a}, pop, 1, false);
      check(std::string("air.reverse_bits.") + w.t, {a}, __int128(reversed), 1, false);
      check(std::string("air.rotate.") + w.t, {a, b2}, __int128(rotated), 2, false);
    }
    if (n == 32) {   // mul24 / mad24 operands within 24 bits (MSL: other operands are implementation-defined)
      const int64_t m24[][3] = {{8388607, 2, 5}, {-8388608, 3, -1}, {12345, -678, 9}, {0, 77, 1}};
      for (auto &m : m24) {
        std::vector<uint64_t> in{uint64_t(m[0]), uint64_t(m[1]), uint64_t(m[2])};
        check("air.mul24.s.i32", {in[0], in[1]}, __int128(m[0]) * m[1], 2, false);
        check("air.mad24.s.i32", in, __int128(m[0]) * m[1] + m[2], 3, false);
        uint64_t ua = uint64_t(m[0]) & 0xffffff, ub = uint64_t(m[1]) & 0xffffff;
        check("air.mul24.u.i32", {ua, ub}, __int128(ua * ub), 2, false);
        check("air.mad24.u.i32", {ua, ub, in[2]}, __int128(ua * ub + in[2]), 3, false);
      }
    }
  }
  CHECK(wrong == 0);
  CHECK(checked > 1500);
}

// float lowerings folded through the host's libm (fsin, fcos, fexp2, flog2 evaluate as sinf, cosf, exp2f,
// log2f): the formulas' exact cases (signed zeros, quadrants, poles, fmod's remainder correction) bit for bit, and
// values within a few float ULP of the double-precision functions.
static void testFloatMathValues() {
  unsigned wrong = 0;
  auto f32 = [&](const char *name, std::vector<float> in) {
    std::vector<std::string> ops; std::string args = "float";
    for (size_t k = 0; k < in.size(); k++) { ops.push_back(floatLiteral(in[k])); if (k) args += ", float"; }
    Folded f = foldCall(name, "float", args.c_str(), ops);
    if (!f.ok) { fprintf(stderr, "  %s: %s\n", name, f.err.c_str()); return float(NAN); }
    return asFloat(f.bits);
  };
  auto exact = [&](const char *name, std::vector<float> in, float expect) {
    float v = f32(name, in);
    bool same = std::isnan(expect) ? std::isnan(v) : floatBits(v) == floatBits(expect);
    if (!same) { wrong++; fprintf(stderr, "  %s(%a%s%a) = %a, expected %a\n", name, in[0], in.size() > 1 ? ", " : "", in.size() > 1 ? in[1] : 0.0f, v, expect); }
  };
  auto near = [&](const char *name, std::vector<float> in, double expect, int64_t ulps) {
    float v = f32(name, in);
    if (!(ulpDistance(v, float(expect)) <= ulps)) { wrong++; fprintf(stderr, "  %s(%a) = %a, expected %a within %lld ulp\n", name, in[0], v, float(expect), (long long)ulps); }
  };
  for (const char *tan : {"air.tan.f32", "air.fast_tan.f32"})
    for (float x : {0.5f, -1.25f, 3.0f, 1e-3f, 1.5f, -0.75f}) near(tan, {x}, std::tan(double(x)), 4);
  exact("air.tan.f32", {-0.0f}, -0.0f);
  // precise sin, cos and tan (MSL table 8.1 on Intel: 4, 4 and 6 ulp) across the float range, at the inputs whose
  // x 2/pi mod 1 lies within 2^-29 of an integer, and next to multiples of pi/2; double libm is the reference.
  {
    std::vector<float> xs = {0x1.921fb6p+0f, 0x1.921fb6p+1f, 0x1.2d97c8p+3f, 1e-3f, 0.78539f, 0.7853982f, 0x1.000002p-126f,
                             0x1.ce5738p+87f, 0x1.d02c14p+30f, 0x1.6f0b56p+44f, 0x1.f37c8ap+95f, 0x1.47d0fep+34f, 0x1.fffffep+127f};
    for (int k = -20; k <= 127; k += 3) xs.push_back(std::ldexp(1.0f, k) * 1.2345678f);
    for (int n = 1; n <= 40; n++) { float c = float(n * 1.5707963267948966); xs.push_back(c); xs.push_back(std::nextafter(c, 0.0f)); }
    for (float x : std::vector<float>(xs)) xs.push_back(-x);
    for (float x : xs) {
      near("air.sin.f32", {x}, std::sin(double(x)), 4);
      near("air.cos.f32", {x}, std::cos(double(x)), 4);
      near("air.tan.f32", {x}, std::tan(double(x)), 6);
    }
    exact("air.sin.f32", {-0.0f}, -0.0f); exact("air.sin.f32", {0.0f}, 0.0f); exact("air.cos.f32", {-0.0f}, 1.0f);
    exact("air.sin.f32", {0x1p-149f}, 0x1p-149f); exact("air.tan.f32", {-0x1p-149f}, -0x1p-149f);
    for (const char *f : {"air.sin.f32", "air.cos.f32", "air.tan.f32"}) {
      exact(f, {INFINITY}, NAN); exact(f, {-INFINITY}, NAN); exact(f, {NAN}, NAN);
    }
  }
  for (const char *m : {"", "fast_"}) {
    auto nm = [&](const char *f) { static std::string s; s = std::string("air.") + m + f + ".f32"; return s.c_str(); };
    for (float x : {0.25f, -1.5f, 3.0f}) { near(nm("sinh"), {x}, std::sinh(double(x)), 16); near(nm("cosh"), {x}, std::cosh(double(x)), 8); }
    for (float x : {0.5f, -3.0f, 40.0f}) near(nm("asinh"), {x}, std::asinh(double(x)), 8);
    for (float x : {1.5f, 10.0f, 1000.0f}) near(nm("acosh"), {x}, std::acosh(double(x)), 8);
    for (float x : {0.25f, -0.5f, 0.875f}) near(nm("atanh"), {x}, std::atanh(double(x)), 16);
    for (float x : {0.5f, -2.25f, 7.0f}) near(nm("exp10"), {x}, std::pow(10.0, double(x)), 16);
    for (float x : {0.5f, 3.0f, 12345.0f}) near(nm("log10"), {x}, std::log10(double(x)), 4);
    const double pi = 3.14159265358979323846;
    for (float x : {0.3f, -0.7f, 2.2f, 1000000.25f, -5.125f}) {
      near(nm("sinpi"), {x}, std::sin(pi * std::fmod(double(x), 2.0)), 4);
      near(nm("cospi"), {x}, std::cos(pi * std::fmod(double(x), 2.0)), 4);
      near(nm("tanpi"), {x}, std::tan(pi * std::fmod(double(x), 1.0)), 6);
    }
    exact(nm("sinpi"), {0.5f}, 1.0f);  exact(nm("sinpi"), {1.0f}, 0.0f);   exact(nm("sinpi"), {-1.0f}, -0.0f);
    exact(nm("sinpi"), {-0.0f}, -0.0f); exact(nm("sinpi"), {-1.5f}, 1.0f); exact(nm("sinpi"), {INFINITY}, NAN);
    exact(nm("cospi"), {0.5f}, 0.0f);  exact(nm("cospi"), {-1.5f}, 0.0f);  exact(nm("cospi"), {1.0f}, -1.0f);
    exact(nm("cospi"), {0.0f}, 1.0f);
    exact(nm("tanpi"), {0.25f}, 1.0f); exact(nm("tanpi"), {0.5f}, INFINITY); exact(nm("tanpi"), {1.5f}, -INFINITY);
    exact(nm("tanpi"), {1.0f}, -0.0f); exact(nm("tanpi"), {-1.0f}, 0.0f);    exact(nm("tanpi"), {2.0f}, 0.0f);
    exact(nm("tanpi"), {-2.0f}, -0.0f);
  }
  near("air.tanh.f32", {0.5f}, std::tanh(0.5), 8); near("air.tanh.f32", {-3.0f}, std::tanh(-3.0), 8);
  exact("air.tanh.f32", {INFINITY}, 1.0f);
  // Precise fmod is exact (MSL table 8.1: 0 ulp); host fmod is exact. 1 / 0.1f rounds to 10; quotients from 2^24
  // to FLT_MAX / 2^-149, subnormal operands and results, zero remainders at large quotients, and a seeded sweep.
  std::vector<std::array<float, 2>> pairs = {
      {5.5f, 2.0f}, {-5.5f, 2.0f}, {5.5f, -2.0f}, {1.0f, 0.1f}, {0.3f, 0.1f}, {-1.0f, 0.1f}, {1e6f, 0.37f}, {7.0f, 7.0f},
      {-7.0f, 7.0f}, {0.0f, 1.0f}, {-0.0f, 1.0f}, {3.0f, INFINITY}, {-3.0f, -INFINITY}, {INFINITY, 1.0f}, {1.0f, 0.0f},
      {NAN, 1.0f}, {1.0f, NAN}, {1e-30f, 3e-31f}, {0x1p24f, 3.0f}, {0x1.fffffep+24f, 0.1f}, {1e10f, 0.1f},
      {-1e30f, 7.0f}, {FLT_MAX, 0x1p-149f}, {FLT_MAX, 0x1.8p-148f}, {-FLT_MAX, 0x1.fffffcp-127f}, {FLT_MAX, 3.0f},
      {0x1p-126f, 0x1p-149f}, {0x1.000002p-126f, 0x1.8p-148f}, {0x1.fffffcp-127f, 0x1.4p-147f}, {0x1p100f, 0x1p-20f},
      {0x1.39a2e6p+45f, -0x1.39a2e6p+26f}, {-0x1.602422p+109f, -0x1.cbf08p+46f}, {1e38f, 1.1e-38f}, {1.0f, 1e-45f},
      {0x1.fffffep+127f, 0x1.fffffep+126f}, {0x1.fffffep+127f, 0x1.fffffcp+127f}, {1.5f, -INFINITY}, {-0.0f, 0x1p-149f},
      {FLT_MAX, 0x1.4p-147f}, {-0x1.234568p+127f, 0x1.cp-147f}};
  uint32_t seed = 889;
  auto next = [&] { seed = seed * 1664525u + 1013904223u; return seed; };
  for (int i = 0; i < 160; i++) {
    uint32_t xb = next() & 0x7f7fffff, yb = (next() & 0x807fffff) | ((next() % 160) << 23);
    float xv, yv; memcpy(&xv, &xb, 4); memcpy(&yv, &yb, 4);
    pairs.push_back({i & 1 ? -xv : xv, yv});
  }
  for (auto &p : pairs) exact("air.fmod.f32", {p[0], p[1]}, std::fmod(p[0], p[1]));
  exact("air.fast_fmod.f32", {5.5f, 2.0f}, 1.5f); exact("air.fast_fmod.f32", {-5.5f, 2.0f}, -1.5f);
  const float steps[][2] = {{1.0f, 2.0f}, {1.0f, 0.0f}, {-1.0f, -2.0f}, {0.0f, 1.0f}, {-0.0f, -1.0f}, {3.0f, 3.0f},
                            {FLT_MAX, INFINITY}, {1.0f, NAN}};
  for (auto &p : steps) exact("air.nextafter.f32", {p[0], p[1]}, std::nextafter(p[0], p[1]));
  // Half operands go through float and round once.
  auto f16 = [&](const char *name, float x, double expect) {
    _Float16 h = _Float16(x); uint16_t hb; memcpy(&hb, &h, 2); char s[16]; snprintf(s, sizeof s, "0xH%04X", hb);
    Folded f = foldCall(name, "half", "half", {s});
    double ref = expect; _Float16 r = _Float16(ref);
    float got = halfValue(uint16_t(f.bits)), want = float(r);
    if (!f.ok || std::fabs(double(got) - double(want)) > std::fabs(double(want)) * 0x1p-10 + 0x1p-24) {
      wrong++; fprintf(stderr, "  %s(%a) = %a, expected %a\n", name, x, got, want);
    }
  };
  f16("air.tan.f16", 0.75f, std::tan(double(_Float16(0.75f))));
  for (float x : {0.75f, -3.0f, 1000.0f, 60000.0f}) {   // precise half sin and cos through the float reduction
    f16("air.sin.f16", x, std::sin(double(_Float16(x))));
    f16("air.cos.f16", x, std::cos(double(_Float16(x))));
  }
  f16("air.sinpi.f16", 0.25f, std::sin(3.14159265358979323846 / 4));
  f16("air.cosh.f16", 2.0f, std::cosh(2.0));
  f16("air.log10.f16", 300.0f, std::log10(double(_Float16(300.0f))));
  CHECK(wrong == 0);
}

// Metal [[instance_id]] includes base_instance (like Vulkan InstanceIndex).
static void testInstanceIdIncludesBase() {
  static const char *VERT_INSTANCE = R"AIR(
%out = type { <4 x float>, i32 }
define %out @vert(i32 %iid) {
  %a = insertvalue %out undef, <4 x float> zeroinitializer, 0
  %b = insertvalue %out %a, i32 %iid, 1
  ret %out %b
}
!air.vertex = !{!15}
!15 = !{ptr @vert, !16, !19}
!16 = !{!17, !18}
!17 = !{!"air.position", !"air.arg_type_name", !"float4", !"air.arg_name", !"position"}
!18 = !{!"air.vertex_output", !"user(locn0)", !"air.arg_type_name", !"uint", !"air.arg_name", !"inst"}
!19 = !{!20}
!20 = !{i32 0, !"air.instance_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"iid"}
)AIR";
  Compiled vs = compile(VERT_INSTANCE, BSN_STAGE_VERTEX);
  CHECK(vs.rc == BSN_OK);
  if (vs.rc) { fprintf(stderr, "  %s\n", vs.err.c_str()); return; }
  void *ctx = ralloc_context(nullptr);
  nir_shader *n = bsn_container_read(ctx, vs.bytes.data(), vs.bytes.size(), nullptr, nullptr);
  nir_def *instId = nullptr, *baseInst = nullptr;
  forEachIntrinsic(n, [&](nir_intrinsic_instr *in) {
    if (in->intrinsic == nir_intrinsic_load_instance_id) instId = &in->def;
    if (in->intrinsic == nir_intrinsic_load_base_instance) baseInst = &in->def;
  });
  bool summed = false;
  if (instId && baseInst) {
    nir_foreach_function_impl(impl, n) nir_foreach_block(block, impl) nir_foreach_instr(instr, block) {
      if (instr->type != nir_instr_type_alu) continue;
      auto *alu = nir_instr_as_alu(instr);
      if (alu->op != nir_op_iadd) continue;
      nir_def *a = alu->src[0].src.ssa, *b = alu->src[1].src.ssa;
      if ((a == instId && b == baseInst) || (a == baseInst && b == instId)) summed = true;
    }
  }
  CHECK(instId && baseInst && summed);
  ralloc_free(ctx);
}

int main() {
  glsl_type_singleton_init_or_ref();
  testHeapSamplers();
  testHeapTextures();
  testMultisampleReads();
  testTablePush();
  testFragmentLayout();
  testExpressionColorIndex();
  testDualSourceOutputs();
  testConstexprSampler();
  testPixelSamplers();
  testKernelGrid();
  testContainerRoundTripAndBuildId();
  testLink();
  testVisibleReference();
  testHighConstantBuffer();
  testRefusals();
  testReverseBitsAndNullTexture();
  testNullDevicePointer();
  testFpContract();
  testMixContract();
  testBoundHalfWindow();
  testDivContract();
  testConstantReorder();
  testFp16ModeOnUse();
  testTextureArrays();
  testMathIntrinsicsTranslate();
  testIntegerMathValues();
  testFloatMathValues();
  testInstanceIdIncludesBase();
  glsl_type_singleton_decref();
  if (failures) { fprintf(stderr, "%d check(s) failed\n", failures); return 1; }
  printf("bsn tests passed\n");
  return 0;
}
