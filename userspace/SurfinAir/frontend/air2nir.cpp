/* SPDX-License-Identifier: MIT */
// air2ir3 — offline compiler: Metal AIR (LLVM bitcode from a .metallib) -> NIR (Mesa) -> ir3
//           (Adreno A8xx / X2-90 ISA).  Stage-6 hardened version.
//
// Scope: WindowServer-class shaders (SkyLight, CoreDisplay, QuartzCore): vertex + fragment (+ simple
// kernels), constant buffers, device buffers, sampled/read textures, constexpr samplers, function
// constants (scalar + vector, by index or by name), function-constant-gated arguments/outputs,
// function-constant attribute index expressions, framebuffer fetch, unstructured CFG.
// Unsupported constructs abort with "air2ir3: UNSUPPORTED/ERROR: <exact missing feature>".
//
// The binding ABI implemented here is BINDING-ABI.md (abi_version 5); the cache key and sidecar are
// described in CACHE-FORMAT.md (format 4).  The compiler is a library (air2ir3_api.h); the CLI at the
// end of this translation unit (air2ir3/cli.cpp) is a thin wrapper over the same entry point.
//
// Usage: air2ir3 --help
#include "llvm/ADT/DepthFirstIterator.h"
#include "llvm/ADT/PostOrderIterator.h"
#include "llvm/ADT/APSInt.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Analysis/ConstantFolding.h"
#include "llvm/Analysis/InstructionSimplify.h"
#include "llvm/Analysis/PostDominators.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/IR/ConstantRange.h"
#include "llvm/Analysis/TargetLibraryInfo.h"
#include "llvm/Analysis/TargetTransformInfo.h"
#include "llvm/Transforms/Utils/LowerMemIntrinsics.h"
#include "llvm/IR/Dominators.h"
#include "llvm/Transforms/Utils/Local.h"
#include "llvm/Transforms/Utils/LowerSwitch.h"
#include "llvm/IR/CFG.h"
#include "llvm/Bitcode/BitcodeReader.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/GetElementPtrTypeIterator.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Operator.h"
#include "llvm/IR/Verifier.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Transforms/IPO/AlwaysInliner.h"
#include "llvm/Transforms/IPO/GlobalDCE.h"
#include "llvm/Transforms/IPO/GlobalOpt.h"
#include "llvm/Transforms/InstCombine/InstCombine.h"
#include "llvm/Transforms/Scalar/ADCE.h"
#include "llvm/Transforms/Scalar/EarlyCSE.h"
#include "llvm/Transforms/Scalar/GVN.h"
#include "llvm/Transforms/Scalar/SROA.h"
#include "llvm/Transforms/Scalar/SimplifyCFG.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/SHA256.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/Utils/Cloning.h"
#include "llvm/Transforms/Utils/Evaluator.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include "nir.h"
#include "nir_builder.h"
#include "nir_builtin_builder.h"
#include "glsl_types.h"
#include "util/blob.h"
#include "air2nir.h"
using namespace llvm;
#include "bsn.h"   // BSN_NULL_TEX_MASK and the push-constant offsets the translator lowers against
#include "air/abi_metadata.cpp"
#include "air/sampler.cpp"
#include "air/fc_ctor_eval.cpp"
#include "air/unset_body.cpp"
#include "air/specialize.cpp"
#include "air/translator.cpp"
#include "air/translator_rt.cpp"
#include "air/translator_args.cpp"
#include "air/translator_calls.cpp"
#include "air/translator_textures.cpp"
#include "air/translator_insts.cpp"
#include "air/link_visible.cpp"
#include "air/frontend.cpp"
#include "air/pixel_samplers.cpp"
