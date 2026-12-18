# Coverage evidence and limits

## Verified resource, semantic and captured-scene evidence

The latest resource/semantic corpus executes 320 CPU and 322 Intel cases,
including two Intel SPIR-V baselines. Every independent oracle passes; the two
native strict-sign reference disagreements remain open. The operation matrix
credits 207 of 226 desktop keys on all three backends, leaving 19 uncovered.
Three installed functions have declared corpus execution cases: SkyLight
SimpleColorVertex/SimpleColorFragment and QuartzCore read_surf_frag.

The combined explicit Apple sampling, blend and interpolation profiles reproduce
the eleven earlier scenes and every defined intermediate pass exactly on CPU
and Intel. The new perspective scene executes but differs by two red-channel
bytes on both backends. Sensitive half/fwidth interpolation probes and general 2D half-texture
filtering retain diagnostic differences. N3/N4 remain open for the full semantic,
specialization, pipeline/resource, broader scenario and joined-report gates in
#105; captured-scene replay has a separate denominator from operation coverage.

The sections below preserve stage-specific evidence and reproduction commands;
earlier counts describe those recorded runs, not the aggregate above. The
initial 14-case N2 suite was a compiler baseline. Compilation alone does not
establish pixels, resource bindings, synchronization or performance.

## Initial installed Mac corpus (N2)

The N2 inventory on macOS 27.0.1 (26A434) contains 277 desktop functions:
33 SkyLight, 4 CoreDisplay and 240 QuartzCore. The additional 14 functions are
our fixtures. At that initial baseline, two of the 277 desktop functions appeared in declared
execution cases, leaving 275 without execution cases.

The static census finds 182 distinct `air.*` direct-call signatures in those
desktop functions. These include typed overloads and calls in unspecialized or
dead branches. This is neither an operation count at runtime nor a measure of
semantic test coverage. LLVM instructions, indirect calls, runtime-generated
shaders, pipeline state and resource formats require separate accounting.

Reproduce the census without executing the inspected AIR:

```sh
python3 -I userspace/SurfinAir/corpus/coverage.py \
  --corpus build/n2/native-extended \
  --llvm-dis /opt/homebrew/opt/llvm/bin/llvm-dis \
  --output build/n3/coverage-inventory
```

The report includes source hashes, per-function call signatures and declared
execution cases. Use a fresh output directory. Base-variant compilation is a
separate `compile_sweep.py` report, using the same-build `bigsurf-compile-air`.
It supplies no function constants: refusals must remain visible and must not
be counted as tested specializations. Neither report is a GPU acceptance gate.

The N3 base-variant sweep translates 99/277 functions to validated NIR:
12 SkyLight, 2 CoreDisplay and 85 QuartzCore. All 178 remaining entries return
diagnostics (no crashes): 91 constexpr samplers, 46 imageblocks, 15 unset
function constants affecting the body, 14 framebuffer fetch and 12 unsupported
scalar types. These are actionable gaps, not an acceptance percentage: some
require specialization, some require capability exclusions, and others require
frontend or backend implementation. Full diagnostics are in the private sweep
report. No Intel graphics execution is implied by these compilation results.

## Existing prior work

Pinned air2ir3 revision `55865cc84c1523d48fa469fff693c2164bf9c1b9`
documents broad [coverage](https://github.com/Snapintosh/air2ir3/blob/55865cc84c1523d48fa469fff693c2164bf9c1b9/COVERAGE.md):
specialization sweeps, runtime MSL templates, captured pipeline descriptors,
reflection checks and differential render scenes. Its reported totals include
32,136 compilation targets, 183 template targets and 268 pipeline descriptors.
These are upstream results for its OS/device profile, not BigSurf results.
Its broad generated-uniform rendering suite also records failures; the work
does not claim universal desktop correctness.

Some inputs are locally extracted or captured and are not included as a complete
redistributable corpus. We can adapt the generators and harness designs, but
must collect and hash the corresponding inputs ourselves. Apple imageblock
paths are excluded under the upstream non-Apple GPU capability profile; that
exclusion is valid only if the actual driver advertises matching capabilities
and the replacement fragment paths are exercised.

## What a desktop acceptance set must establish

The tracked plan is [N / issue #105](https://github.com/SForeKeeper/BigSurf/issues/105).
This broader evaluation belongs to **N3**, including the standalone harness
support required to run it. The passing compute baseline does not complete
N3. Its acceptance evidence must distinguish:

- **Semantic tests:** AIR/LLVM operations, precision, NaNs, rounding, control
  flow, memory, atomics and barriers, checked against independent expectations.
- **Specialized shaders:** installed functions, actual function constants and
  generated MSL, with explicit unsupported or unobserved variants.
- **Pipeline contracts:** vertex/fragment linkage, layouts, argument buffers,
  textures and samplers, attachment formats, blending and color conversion.
- **Replay:** captured inputs and pipeline state, native Metal reference
  outputs, Intel outputs and documented pixel tolerances.
- **Desktop scenarios:** windows and transparency, blur, text, shadows,
  transforms, scrolling, animation, scaling and display/color transitions.

Record the OS build and advertised device capabilities with every capture.
The current Mac libraries cannot establish coverage for Surface Tahoe 25G241.
A bounded acceptance set can be complete for its captured variants and declared
scenarios; it cannot prove that every future app or OS update uses no new shader.
Runtime discovery of new pipeline keys must remain visible. Surface capture
and replay require coordination with the active GPU-lane owner.

The N3 verdict must join these evidence sets for a declared profile. Missing
captures, untested required variants and unsupported required operations remain
evaluation gaps. Excluding a path requires capability evidence and passing tests
of its replacement path; merely reporting a refusal does not satisfy acceptance.

## Expanded N3 evaluation tools

`inspect_air.cpp` uses LLVM's bitcode parser to inventory instructions, result
types, direct/indirect calls, constant declarations and stage/resource metadata.
`operation_matrix.py` joins that inventory with hash-checked native, CPU and
Intel outputs. `semantic_claims.json` records which behaviors each fixture was
written to test; incidental operation presence never receives semantic credit.

The initial matrix finds 40 LLVM opcodes, 182 AIR signatures and four LLVM
intrinsic signatures across the desktop corpus, with 20 functions declaring
specialization constants. Fifteen operation keys have explicit passing native
and CPU semantic cases; fourteen have Intel cases. These are bounded behavior
claims, not full type/input-domain coverage. The remaining 211 operation keys
have no explicit semantic case.

The maintained `specialization_sweep.py` adapts pinned upstream generator
policies and evaluates 32,771 targets: 277 base functions, 17,106 boolean stress
combinations, 14,364 structured shadow selectors and 1,024 CoreDisplay masks.
The baseline result is 1,845 compiled, 27,975 constexpr-sampler diagnostics,
2,876 scalar-type diagnostics, 46 imageblocks, 15 unset-constant cases and
14 framebuffer-fetch cases, with no crashes or timeouts. Nine QuartzCore
functions still require actual captured specialization values. Arbitrary boolean
stress combinations are not asserted to be runtime-selected pipelines.

`extract_runtime_templates.py` reads SkyLight's string section mapped into its
own process. It records OS build, image UUID and section/source hashes; it does
not attach to WindowServer. This Mac supplies five parameterized templates and
one additional embedded shader. `runtime_templates.py` instantiates the upstream
structural Gaussian/max-filter recipes: 178 parameterized variants compile to
AIR (356 stage occurrences, 153 distinct entry/AIR pairs). The additional
embedded shader fails standalone compilation because its surrounding compilation
context is missing. `evaluate_templates.py` retains that gap and evaluates all
153 distinct pairs: the baseline reports 151 sampler and two scalar-type
diagnostics. Generated weights are approximate compile-stress inputs, not
captured runtime weights or replay reference outputs.

Reproduction after the N3 baseline, using new output directories:

```sh
python3 -I userspace/SurfinAir/build_inspector.py --output build/n3/inspector
python3 -I userspace/SurfinAir/corpus/operation_matrix.py \
  --corpus build/n3/native-compute --inspector build/n3/inspector/bigsurf-inspect-air \
  --cpu-results build/n3/cpu-extended-2 --intel-results build/n3/intel-final \
  --output build/n3/evaluation/operation-matrix-2
python3 -I userspace/SurfinAir/corpus/extract_runtime_templates.py \
  --output build/n3/evaluation/runtime-templates
```

The specialization and template evaluators run on the NUC with the maintained
same-build `bigsurf-compile-air`. They record every target and diagnostic,
compiler/input hashes and missing-input groups; their completion flag refers to
running the declared sweep and does not mark N3 accepted. Real pipeline/resource
captures and differential desktop replay remain separate required evidence.

### LLVM 23 vector-splat regression

The scalar-type diagnostics above exposed vector splats represented by LLVM 23
as `ConstantFP`/`ConstantInt`. Expanding those constants to the correct scalar
lanes clears all twelve scalar-type failures in the base corpus: 111/277 base
functions now translate, and two previously refused template vertex shaders
translate. The new vector fixture compares fp32, half and wrapping uint32 lanes
against independent byte expectations; all sixteen native/CPU cases and twelve
Intel compute cases pass, along with both SPIR-V baselines. The original sweep
reports remain preserved as pre-fix evidence.

Sampler discovery also follows executable uses in the selected specialized
entry, so an unused sampler belonging to another entry in a multi-entry AIR
module cannot reject an unrelated vertex function. A mixed-entry render test
checks the resulting pixels while the used-sampler rejection test remains.

### Portable constexpr samplers

The generic frontend decodes AIR sampler fields into a logical sampler record;
the CPU adapter builds Gallium state from it. The pinned toolchain's packed
scalar sampler flag and installed two-word sampler representation are handled
separately. Unknown bits/enum values remain explicit errors, and the CPU harness
still rejects unsupported comparison sampling. The AIR layout comes from the
pinned upstream decoder; Adreno descriptor code is not imported.

Five independent native/CPU image fixtures verify normalized nearest/linear
filtering, edge clamping, repeat, mirrored repeat and transparent-border sampling.
All 21 native/CPU cases, twelve Intel compute cases and two SPIR-V baselines pass.
The sampler graphics cases are CPU comparisons; Intel graphics execution remains
an evaluation gap. Pixel coordinates, mipmaps, anisotropy, comparison sampling
and the remaining address/border combinations need dedicated execution tests.

With the vector and sampler fixes, the same 32,771-target sweep compiles 32,696:
all 14,364 structured shadow variants, 17,106 boolean combinations and 1,024
CoreDisplay mask pairs. The 75 base-variant diagnostics are 46 imageblocks,
15 unset constants and 14 framebuffer-fetch cases; no crashes or timeouts occur.
The base count is 202/277. All 153 distinct generated-template AIR stage pairs
compile. The extra embedded source still lacks standalone compilation context;
the generated templates still do not constitute captured runtime replay.

## Native Core Animation pipeline capture (N3.4)

`capture_ca.py` builds a process-local CARenderer collector. It records synchronous
render pipeline descriptors, source function names and typed specialization bytes,
and saves BGRA/PNG references for solid, rounded-shadow and gradient-text scenes.
The solid scene has independent red-interior and opaque-black-background checks;
its red input uses explicit sRGB to avoid generic-RGB conversion ambiguity.

Validated evidence: `build/n3/evaluation/ca-capture-srgb` contains three frames
and nine successful pipeline calls. `evaluate_ca.py` resolves all eighteen stages
against hash-checked AIR metadata without capture gaps. The NUC evaluation in
`ca-compiled-srgb` compiles nine vertex stages; all nine fragment stages report
`framebuffer fetch requires a backend resource contract`.

Three focused exporter tests cover scalar/vector decoding, mismatched type/size/
endianness, nonfinite values, missing specialization observations, unset constants
and conflicting named/indexed assignments. The collector uses the Mac's native
Apple capability profile. Tile/compute pipeline capture, bound-resource snapshots,
Surface-profile coverage and cross-backend pixel replay remain required work.

Reproduce from the worktree root with fresh output directories:

```sh
python3 -I userspace/SurfinAir/corpus/capture_ca.py \
  --probe-library build/n3/evaluation/native-samplers/libraries/fixtures.metallib \
  --output build/n3/evaluation/ca-capture-srgb
python3 -I userspace/SurfinAir/corpus/evaluate_ca.py \
  --capture build/n3/evaluation/ca-capture-srgb \
  --matrix build/n3/evaluation/operation-matrix-2/matrix.json \
  --corpus build/n3/native-compute --output build/n3/evaluation/ca-export-srgb
```

Add `--compiler /absolute/path/to/bigsurf-compile-air` to evaluate compilation on
the NUC. Keep the matching capture, matrix and corpus files together.

### Specialization-aware framebuffer inputs

The framebuffer-fetch guard now examines executable argument uses after
specialization. Unread color-input declarations require no framebuffer-read
binding. The live-read resource-contract refusal remains in place.
`ca-compiled-fetch` compiles 17 of the 18 captured stages; one fragment stage
still requires a live framebuffer read. The targeted unused/live-input test
renders the expected solid red for the unused case and verifies explicit refusal
with no output for the live case. All 21 CPU differential cases pass in
`build/n3/evaluation/cpu-fetch`.

### Coherent CPU framebuffer-read contract

The frontend now accepts live attachment reads only when the backend explicitly
sets `coherentFramebufferFetch`. The CPU adapter opts in using LlvmPipe's
advertised coherent-fetch capability and requires attachment zero. Reads use
NIR output variables marked framebuffer-fetch and coherent. Intel and the generic
compile census retain the refusal until their own resource contract is supplied.

Native Metal and CPU pass all 23 cases in `native-fb-live` and
`cpu-fb-live-general`. Two new independent RGBA8 cases rotate a red clear value
into blue on the first draw and green on the second, checking both attachment
initialization and coherent visibility between draws. Six CPU regression tests
pass, including an unsupported attachment-one diagnostic. Multisample, multiple
attachments, other formats and Intel fetch remain untested requirements.

The first CPU run exposed a pinned-Mesa defect: LlvmPipe's linear/AoS shader
classifier accepted framebuffer reads although that emitter handles only shader
input loads. `build_cpu.py` now rejects framebuffer-fetch shaders from that fast
path, selecting the general/SoA emitter's existing `fs_fb_fetch` implementation.
The builder checks the exact patch context and records its source hash. The failed
run is retained as `cpu-fb-live`; successful evidence is `cpu-fb-live-general`.

### Intel basic graphics execution

`intel-graphics-contract` passes three direct-NIR graphics comparisons (solid-red,
bigsurf-solid and real SkyLight SimpleColor) plus two SPIR-V baselines on UHD 770.
Two NUC tests verify exact pixels/provenance and refusal of unsupported blend,
multisample state and missing buffers. `intel-graphics-compute-regression` passes
all 12 direct-NIR compute cases plus both baselines using the same executable and
ICD. The preserved manifest is `intel-graphics-build.json`.

The first graphics run (`intel-graphics-basic`) asserted in NIR array splitting:
cloning incoming NIR retained the executable's GLSL type pointers. The local ICD
now re-interns those types through its own NIR deserializer before optimization.
The subsequent graphics and compute runs pass. Intel texture/framebuffer adapters,
remaining graphics-state coverage and actual desktop replay remain open.

### Intel sampled-image and sampler resources

`intel-textures` passes all nine current non-framebuffer graphics cases, including
nearest-texture and five constexpr sampler cases (edge, repeat, mirrored repeat,
transparent border and linear edge). Vulkan descriptor set zero contains sampled
images at the AIR texture slot and independent samplers at 16 plus the AIR sampler
slot. NIR texture instructions acquire descriptor dereferences before ANV lowering.
Uploads transition through transfer destination to shader-read layout; output
comparison remains exact against native Metal and independent expected pixels.

Three graphics tests pass, including missing texture and sampler-slot mismatch
refusals. All 12 compute cases and both SPIR-V baselines pass in
`intel-textures-compute-regression`; `intel-textures-build.json` preserves the
matching executable/ICD provenance. Intel coherent framebuffer reads, expanded
sampler modes, blending, formats and captured desktop replay remain open.

### Blend contract and format-aware comparison

`native-blend-precision` and `cpu-blend-precision` pass 27 cases.
`intel-blend-precision` passes 13 graphics cases plus two SPIR-V baselines;
`intel-blend-compute` passes 12 compute cases plus both baselines. Six CPU tests,
three Intel graphics tests, two comparison-boundary tests and four coverage
accounting tests pass (two optional inspector/compiler tests skipped this run).

New cases cover one/two-draw premultiplied source-over, straight-alpha source-over
and saturated additive blend. RGB/alpha factors and operations are separate in
all three backends. Source-over requires the documented one-byte RGB allowance
for hardware factor/attachment quantization; alpha and additive output remain
exact. Failed exact-comparison attempts are preserved in `native-blend`,
`cpu-blend` and `intel-blend`. These failures changed the explicit precision
contract; their pass flags were not rewritten. The matching Intel build manifest
is `intel-blend-build.json`. Subtract/min/max, additional factors, formats,
multisample blending and real desktop replay remain coverage gaps.

### Ordered Intel framebuffer reads

`native-interlock`, `cpu-interlock` and `intel-interlock` pass all 28 declared
cases. Intel runs the complete graphics+compute corpus with `--graphics`,
no excluded cases, and both SPIR-V baselines. Four Intel contract/evidence tests
and six CPU tests pass. `intel-interlock-build.json` records the matching build.
The new order-sensitive six-vertex case places two full-screen triangles in one
draw: first blue, then rotation of the fetched value to green. It exercises
within-draw primitive ordering, beyond the existing two-draw visibility test.

Intel uses ordered pixel interlock and coherent storage-image load/store with
acquire/release barriers. The image is not also a fixed-function color attachment.
The adapter rejects fetch combined with blending/depth, nonzero or
non-float4 attachments and partial stores. General image/format/multisample
coverage and actual captured desktop resource replay remain required N3/N4 work.

### Integer boundaries and vector math families

`native-math-zero`, `cpu-math-fixed` and `intel-math-fixed` pass all 35 current
cases; Intel also passes both SPIR-V baselines. Four Intel evidence/contract tests
and six CPU tests pass. `matrix-math-fixed` reports 56 explicit desktop operation
keys with semantic evidence per backend, up from 17; 170 keys still lack an
explicit semantic case. Inventory scope stays 277 installed desktop functions,
40 LLVM opcodes, 182 AIR signatures and four LLVM intrinsic signatures.

The integer case covers eight boundary rows, unsigned wrapping, signed/unsigned
division/remainder with nonzero divisors and no signed-overflow pair, shifts,
8/16-bit narrowing/extension and min/max/abs/clamp. Six math cases cover float/half
vectors of widths 2/3/4 with finite exactly representable quarter increments:
abs, floor, ceil, min/max, saturate, subtraction, half scaling and negation.
The math library alone uses fast-math to exercise installed desktop fast AIR
signatures; per-library flags are recorded. These cases make no NaN/subnormal
fast-math claim. Negative-zero ceil is preserved in the host oracle explicitly.

The width-three tests initially crashed CPU/Intel translation: private stores
attempted to construct 12- or 6-component byte vectors, unsupported NIR widths.
Private stores now extract each byte directly while preserving LLVM aggregate
stride. Both failing runs and the debugger trace remain under build/n3/evaluation.
The fixed width-three arrays round-trip exactly on all backends. The matching
Intel build manifest is `intel-math-fixed-build.json`.

### Core Animation draw and buffer capture

`ca-draw-state` records 16 draws (solid 2, rounded-shadow 6, gradient-text 8),
all linked to the nine observed pipelines, with 104 CPU-visible buffer/index
snapshots. It captures direct/indexed draw arguments, inline bytes and single/
range buffer bindings, offset changes, individual texture metadata, render-pass
attachments, single viewport/scissor and optional cull/winding/blend color.
Encoder-local observations reset when a new encoder is returned, preventing
state from a recycled encoder from leaking into a later capture. Nested direct
entry points are counted once. The source header hash is included in provenance.

Four capture/export tests pass, including missing pipeline links, wrong snapshot
extents, missing resource evidence and false replay-completion claims. All three
BGRA reference frames are byte-identical to `ca-capture-srgb`; the solid-scene
independent sentinel still passes. The draw records remain `replay_complete=false`.
Snapshots are CPU-visible bytes at encoding time, not synchronized captures of
GPU-produced data. Texture contents, sampler/depth descriptors, indirect/tile/
compute operations and multi-viewport/scissor entry points remain explicit gaps.
The solid scene's two indexed draws have no observed textures and are the next
native replay target before adapting the same inputs to CPU and Intel.

### First captured native draw replay

`ca-solid-native-replay` rebuilds the actual captured Core Animation solid scene
without CARenderer: two indexed draws, source shader names and specialization
bytes, vertex layouts, all captured stage buffers, indices, attachment formats,
blend state and viewport/scissor. Both runs match all 131,072 BGRA bytes of the
captured 256x128 frame exactly. The initial target patterns are complementary
BGRA [0,255,0,0] and [255,0,255,255]; neither changes the output for this scene.
This is a bounded initial-attachment experiment, not a general load-action rule.

`replay_ca.py` verifies capture artifact hashes, resolves one matching metallib
from the corpus and verifies its hash before building/running the native replayer.
Five capture/export/replay-input tests pass, including tampered capture/library
and ambiguous library refusal. The initial manual invocation used a nonexistent
unsliced QuartzCore path; the wrapper now resolves the actual air64-13 slice.
Native replay is currently limited to the solid scene. CPU/Intel replay of these
actual draws, texture/GPU-input capture and the remaining desktop scenarios are
still required.

```sh
python3 -I userspace/SurfinAir/corpus/replay_ca.py \
  --capture build/n3/evaluation/ca-draw-state \
  --corpus build/n3/evaluation/native-math-zero \
  --output build/n3/evaluation/ca-solid-native-replay
```

### Captured solid scene through AIR→NIR on CPU

`portable_ca.py` exports hash-verified captured AIR, per-stage specialization,
vertex/index data and buffers into a portable replay bundle. The CPU adapter
supports separate stage buffers/constants, float2/float4/half4 vertex attributes,
indexed draws, BGRA8 output and initial color contents. Sequential draws transfer
the preceding readback into the next target.

The captured solid scene's two draws match all 131,072 native BGRA bytes exactly
(`ca-solid-cpu-half-io`). Gallium graphics I/O is widened from half to float with
explicit boundary conversions while internal half arithmetic remains intact;
this fixes the captured shader's LLVM f32-to-f16 bitcast failure. All 35 CPU
regression cases pass. Three portable replay tests verify artifact integrity,
intermediate pixel provenance, exact extent/output, truncated index refusal and
unsupported vertex-format refusal.

Intel replay of this bundle, texture/GPU-produced input capture, remaining
WindowServer scenarios and the 170 uncovered operation keys remain N3 work.

```sh
python3 -I userspace/SurfinAir/corpus/portable_ca.py export \
  --capture build/n3/evaluation/ca-draw-state \
  --corpus build/n3/evaluation/native-math-zero \
  --matrix build/n3/evaluation/matrix-math-fixed/matrix.json \
  --output build/n3/evaluation/ca-solid-bundle
python3 -I userspace/SurfinAir/corpus/portable_ca.py run \
  --bundle build/n3/evaluation/ca-solid-bundle \
  --executable build/n2/mesa/src/bigsurf/bigsurf-cpu \
  --output build/n3/evaluation/ca-solid-cpu-half-io
```

### Captured solid scene on Intel

The same portable bundle replays both captured draws through AIR→NIR→ANV on
NUC UHD 770, matching all 131,072 native BGRA bytes exactly (`ca-solid-intel-tables`).
The Intel adapter now handles captured stage-local constants/buffers, generic
float2/float4/half4 attributes, uint16/uint32 indices, BGRA8 and initial color
uploads. Supported half graphics I/O and float16 device features are enabled.

The captured buffers exposed an address-table alias: vertex and fragment stages
used the same push-constant offsets while slot 1 needed different resources.
Graphics now pushes two pointers in disjoint eight-byte ranges to independent
72-byte GPU address tables. The previous replay left every initial pixel intact;
the corrected replay matches the native reference exactly.

All 35 direct-NIR corpus cases and both SPIR-V baselines pass with zero exclusions
(`intel-ca-tables-regression`). Four Intel graphics tests and three portable
replay tests pass, including pixel provenance and malformed-input rejection.
The preserved build record is `intel-ca-tables-build.json`; replay evidence
records the executable hash and the identical portable bundle hash used by CPU.

N3 still requires the remaining 170 semantic operation keys, broader captured
resources and desktop scenarios, and the joined acceptance report. The exporter
currently accepts only the solid scene and rejects unsupported captured state.

### Resource identities and sampler/depth observations

`ca-resource-probe` captures 13 stable texture identities, including parent-view
links, and 10 sampler bindings across the existing 16 draws. Four sampled bindings
link to earlier color writers: rounded-shadow draws 3→5→7 and gradient-text
9→11→13. Six texture identities have no observed prior color writer; their
contents need ordered GPU snapshots. These are observed color-write links,
not a complete resource hazard graph.

The collector captures immutable sampler creation descriptors, single/range
bindings and per-binding LOD clamps, texture range bindings, depth/stencil
creation and binding, depth clip/bias, and stencil references. A native probe
checks descriptor mutation independence, all new binding entry points, unbinding
and encoder-state reset. The desktop scenes did not call the observed depth-state
setter; the probe exercises that path separately. Texture contents, depth/stencil
attachments, unobserved creation paths and GPU-produced buffers remain gaps.

All three native frames remain byte-identical to `ca-draw-state`. Seven tests
pass, including dangling/cyclic texture identities, incomplete sampler descriptors,
capture artifact hashes and frame equality. `report.json` now records the resource
header hash and observed resource links. No capture record declares replay complete.

### Ordered GPU texture snapshots

`ca-gpu-snapshots-3d` inserts texture-to-buffer blits after each observed render
encoder in the same command buffer. Readback files are written only after that
command completes. Encoder IDs link each snapshot to its draws; mip/slice extents
and packed rows are recorded. Supported formats are BGRA8 and RGBA16Float, for
single-sample 2D/array textures and depth-one 3D textures.

The run records 29 texture/pass observations and 19 complete planes. All ten
read-only sampled-texture records have complete snapshots. Ten memoryless
attachment records retain explicit gaps. Two sampled shadow-texture records
permit shader writes: their end-pass bytes are captured, but are not classified
as equivalent to draw inputs. Attachment aliases receive the same distinction.

All three final attachment snapshots match their native frame exactly, and all
three frames remain byte-identical to `ca-draw-state`. Eight tests pass, covering
missing/duplicate snapshots, encoder/draw links, mip/slice coverage, completion,
file extent, false input-equivalence claims and the existing descriptor tests.
The first run exposed a depth-one 3D dummy texture omitted from the initial
format/type support; the final run captures it. Reports preserve the source
header hashes and all snapshot artifact hashes.

Next: establish draw-input versions for the shader-writable shadow texture,
reconstruct the multipass native replay, then extend CPU/Intel execution to the
captured formats and resources. GPU-produced buffers and remaining desktop
scenarios/semantic families remain required by N3/N4.

### Reflected texture access and buffer-alias correction

`ca-readonly-inputs-fixed` requests Metal binding reflection for all nine observed
pipelines and records stage, slot/array extent, access and active-use metadata.
Both shadow-texture consumers use read-only texture bindings despite the texture's
shader-write allocation flag. End-pass snapshots for those two observations now
qualify as draw inputs after checking all observed bindings and attachment aliases.

This evaluation also corrects the earlier allocation-flag-only classification:
the gradient and text textures (identities 11 and 12) have buffer backing. Their
snapshots remain captured, but input equivalence is now rejected until writes
through the backing buffers can be accounted for. Ten sampled records qualify;
all rounded-shadow inputs are among them. Ten memoryless attachment gaps remain.

Nine tests pass, including altered write access, missing reflection, and a false
buffer-alias equivalence claim. All three frame images remain byte-identical to
the prior native capture, and final attachment snapshots still match. The next
replay target is the complete rounded-shadow multipass sequence; text requires
buffer identity/access tracking in addition to its captured texture bytes.

### Native rounded-shadow multipass replay

`replay_ca.py --scene rounded-shadow` now reconstructs six captured draws across
three render encoders, including the non-indexed clear draw, specialization,
vertex/index buffers, textures, samplers, blending and viewport/scissor state.
External inputs come from validated snapshots; intermediate render targets are
produced by replayed draws and carried into later passes, never replaced with
captured reference outputs.

`ca-shadow-native-verified` matches all 131,072 final BGRA bytes for both initial
patterns. Each intermediate primary attachment matches exactly inside its captured
render area: 298x218 within 320x256, then 218x128 within 256x128, then 256x128.
Capture now records explicit render-target dimensions. Initial investigation found
that defaulting to allocation dimensions altered unused intermediate bytes while
still yielding the same final image. Replay now preserves the actual dimensions.
Bytes outside those areas remain separate diagnostics: the complementary pattern
changes them, while the other pattern also matches the full allocations exactly.

Ten capture/replay tests pass, including a one-byte in-area failure and an
out-of-area diagnostic check. The solid-scene regression through the same binary
still matches exactly. Evidence uses `ca-pass-size`; its final frames remain
byte-identical to the prior capture. Replay uses shared storage for persisted
textures and completes each encoder before CPU readback; captured memoryless
attachments retain their storage mode.

```sh
python3 -I userspace/SurfinAir/corpus/replay_ca.py \
  --scene rounded-shadow --capture build/n3/evaluation/ca-pass-size \
  --corpus build/n3/evaluation/native-math-zero \
  --output build/n3/evaluation/ca-shadow-native-verified
```

CPU/Intel rounded-shadow execution, gradient/text buffer-alias capture, remaining
WindowServer scenarios and semantic families remain part of N3/N4 acceptance.

### Portable shadow-mask pass and raster contract

The portable exporter accepts an explicit scene/encoder and records omitted draw
IDs. Encoder 3 of rounded-shadow contains the non-indexed clear and indexed mask
draw. It exports their captured specialization, layouts, buffers, blend state,
viewport/scissor and clear contents. The CPU and Intel adapters share raster-state
parsing; scissor and viewport/depth values are applied explicitly. Intel keeps the
render-pass area separate from the draw scissor.

`ca-shadow-mask-cpu` matches every defined byte in the 298x218 render area within
its 320x256 allocation. Omitted draw IDs 4,5,6,7 and incomplete N3 acceptance are
recorded in the result. Full-allocation differences are retained separately.
The existing solid replay remains exact. All 35 CPU corpus cases pass and five
portable replay tests pass, including invalid scissor/viewport rejection.

Intel executes this mask but fails its exact comparison: 122 red/alpha bytes near
the curved edge differ by at most four levels (`ca-shadow-mask-intel`). Widening
half interfaces did not change these differences (`ca-shadow-mask-intel-wide`),
so that experiment was removed. No tolerance was introduced. All 35 existing
Intel direct-NIR cases and both SPIR-V baselines still pass, with zero exclusions.
This new captured mask is an unresolved numerical regression gate.

Next: localize the Intel mask discrepancy, support the remaining passes' multiple
textures/samplers and half-float attachment, and execute the full captured graph.
N3/N4 still require gradient/text aliases, remaining scenarios and semantic coverage.

### Fine derivatives resolve the Intel shadow-mask mismatch

The captured mask computes radial edge coverage using `air.fwidth.f32`. Generic
NIR derivatives allowed ANV to choose coarse derivatives, changing nonlinear
quad-row/column coverage. AIR dfdx/dfdy/fwidth now lower to explicit fine NIR
derivatives. `ca-shadow-mask-intel-fine-final` has zero differing defined bytes;
the prior 122-byte red/alpha mismatch is resolved without a tolerance change.

Two new float/half fragment cases evaluate t=x*y at integer pixel coordinates.
Their independent analytic oracle is dx=y, dy=x, fwidth=x+y; coarse derivatives
cannot satisfy all rows/columns. Native Metal and Intel pass both. They also
exposed a CPU adapter gap: LlvmPipe expects fragment coordinates through a position
varying rather than `load_frag_coord`. The CPU adapter now translates that input
before assigning I/O locations; both cases then pass.

`native-derivatives`, `cpu-derivatives-position` and `intel-derivatives` pass all
37 cases; Intel also passes both SPIR-V baselines with zero exclusions. Six CPU,
four Intel and two captured-mask contract tests pass. The CPU mask remains exact
(`ca-shadow-mask-cpu-position`). The joined operation matrix now covers 58 desktop
operation keys per backend, leaving 168 without an explicit semantic case.

Next remains the later rounded-shadow passes: multiple sampled resources and
samplers, the half-float auxiliary attachment and captured framebuffer semantics.
Gradient/text buffer aliases and the remaining desktop scenarios remain open.

### CPU sparse sampled resources

The CPU adapter now binds multiple sparse texture slots and independent explicit
sampler slots. It accepts single-mip RGBA8, BGRA8 and RGBA16Float inputs, 2D and
depth-one 3D textures, and normalized nearest/linear edge-clamp samplers. Active
shader bindings must have supplied resources; duplicate slots and byte-extent
mismatches are rejected. Existing constexpr sampler handling remains supported.
The native fixture runner uses the same resource descriptions.

Two new cases cover texture slots 3/9 and sampler slots 0/1, BGRA channel mapping,
half-float textures, independent nearest/linear filtering, and a depth-one 3D
texture at a nonzero slot. The linear oracle requires half intensity (128), so
nearest filtering cannot pass by clipping to the same output. All 39 native and
CPU cases pass (`native-resources-linear`, `cpu-resources-linear`), together with
seven CPU contract tests. The captured mask remains exact in its defined area
(`ca-shadow-mask-cpu-resources`). A preexisting comparison-sampler rejection test
now supplies a valid texture so it reaches the intended unsupported comparison.

Intel support for these new resource cases is the next implementation step;
its last verified corpus remains the 37-case derivative suite. The additional
half-float render attachment and full multipass portable replay remain required.

### Intel sparse sampled resources

The Intel adapter now creates images/views and NIR descriptors per texture slot,
including BGRA8, RGBA16Float and depth-one 3D resources. It binds independent
explicit nearest/linear samplers and preserves existing constexpr sampler modes.
Each texture receives its own upload and layout transitions; all image/view/memory
objects are released after execution. Active missing bindings, duplicate slots,
incorrect byte extents and incompatible shader texture dimensions fail explicitly.

`intel-resources` passes the full 39-case native/CPU corpus plus both SPIR-V
baselines, with zero exclusions. Five Intel graphics/resource tests pass, including
missing texture/sampler, duplicate texture/sampler, truncated extent and wrong
2D/3D binding diagnostics. The captured shadow-mask regression remains exact
inside its render area (`ca-shadow-mask-intel-resources`). The preserved binary/
driver record is `intel-resources-build.json`.

`matrix-resources` credits 60 desktop operation keys on each backend, with 166
still uncovered. The next implementation step is the auxiliary half-float render
attachment and framebuffer semantics needed by the second rounded-shadow pass,
followed by execution of the complete portable pass graph.

### Mixed-format multiple render targets

Native Metal, CPU and Intel support an RGBA16Float auxiliary attachment at index
1 alongside the existing RGBA8/BGRA8 primary target. The output packs primary
bytes first, followed by half-float auxiliary bytes. Two independent fixtures
check exact half values (-2, 0.5, 4, 1), including values outside UNORM range,
and additive primary blending with auxiliary blending disabled across two draws.

`native-mrt-blend`, `cpu-mrt-blend` and `intel-mrt-blend` pass all 41 corpus
cases; Intel also passes both SPIR-V baselines with zero exclusions. Eight CPU
and six Intel tests pass, including rejection of unsupported auxiliary indices
and formats. `matrix-mrt` retains 60 explicitly covered desktop operation keys
per backend and 166 uncovered keys. This stage extends render-contract coverage.

The standalone auxiliary target currently clears to zero and writes all channels.
Portable shadow replay still requires captured per-draw write masks, auxiliary
contents preserved between draws, sampled-resource wiring and full encoder graph
execution. Intel rejects auxiliary output combined with its framebuffer-fetch
path. Native fixture readback currently requires a 256-byte-aligned primary extent.
Broader desktop scenarios, resource contracts and operation-family coverage remain
required for N3/N4 acceptance.

### Auxiliary loads and channel preservation

`auxiliary_target.input` uploads saved RGBA16Float pixels before rendering.
`write_mask` uses RGBA bits 1, 2, 4, 8 and defaults to 15. Native Metal maps
these bits to its color-write constants; CPU and Intel use their corresponding
channel masks. Intel performs transfer-to-color barriers and a load operation
for uploaded auxiliary contents.

Three exact fixtures begin with (8, -4, 2, 0.25) and apply the shader output
(-2, 0.5, 4, 1), testing masks 0, 5 and 15. The masked channels retain the saved
values. `native-aux-state`, `cpu-aux-state`, `intel-aux-state` pass all 44 cases
plus two Intel SPIR-V baselines. Nine CPU and seven Intel tests pass, including
invalid-mask and mismatched-upload-extent diagnostics. The captured shadow
encoder 4 uses an all-channel auxiliary write in draw 4 and disables auxiliary
writes in draw 5. The portable exporter/runner still needs to connect this state
with captured resources and replay the complete encoder graph.

### Portable captured shadow graph and observed failures

The portable exporter now assembles all six rounded-shadow draws in three
encoders. It validates captured texture snapshots, exports sparse sampled
resources/samplers, and connects resource 3 from encoder 3 into draw 5 and
resource 5 from encoder 4 into draw 7. Later passes consume generated bytes.
Auxiliary attachment bytes are split from packed readback and passed to the
following draw with its captured channel mask. Each encoder compares its defined
render area, and the graph also compares the final frame. A failing intermediate
keeps the graph verdict false even when the final frame matches. Timeouts produce
a failed draw record with exit 124.

CPU attachment-one fetch is enabled when that target is configured. A focused
fixture reads saved RGBA16Float values through color(1) and checks primary output
and preserved auxiliary bytes. Intel graphics now uses 31 buffer-address entries
and a separate constant-data entry per stage, reached through its existing two
push pointers. A native fragment-buffer-slot-9 fixture exercises this change;
the native corpus runner now binds common buffers to both graphics stages.
All 45 cases pass on native Metal, CPU and Intel, plus two Intel SPIR-V baselines
(`native-graph-buffers-bound`, `cpu-graph-buffers-bound`,
`intel-graph-buffers-bound`). Nine CPU, seven Intel and three graph/provenance
tests pass.

The captured graph remains a failing evaluation. `ca-shadow-graph-cpu-fetch`
executes all six draws and matches the final 131,072 bytes exactly. Encoder 4
has 13,447 differing alpha bytes within its defined region (maximum difference
204); encoders 3 and 5 match their defined pixels. `ca-shadow-graph-intel-buffers`
passes encoder 3, then explicitly rejects the captured discard/framebuffer-read
contract at draw 4. Resolve both failures before crediting full shadow replay.
The other N3/N4 operation, scenario and resource gates remain required.

### Shadow mismatch isolation coverage

Four independent cases extend the regression set to 49: BGRA8 alpha sampled
through half-precision texture values at varying coordinates; byte uniform loads
at offsets 12/13/33/34; a signed byte flag selecting texture sampling; and
half-precision sampling combined with a coherent attachment-zero read. All pass
on native Metal, CPU and Intel (`native-half-fetch-sample`,
`cpu-half-fetch-sample`, `intel-half-fetch-original`), together with both Intel
SPIR-V baselines. Nine CPU and seven Intel tests pass. The focused CPU fetch test
also checks a half-precision attachment-zero argument. No backend change was
needed: the frontend already widens render interfaces to float.

Diagnostic replay of captured draw 4 alone confirms native Metal produces the
spatial shadow before draw 5. In the CPU diagnostic, replacing sampled texture 3
with zero bytes leaves output unchanged. Modified diagnostic AIR exposes the
source-color value before the shadow-color multiplication as (1,1,1,1), while
the interpolated shadow color is (0,0,0,0.8). Its captured configuration reads
source kind 0, image count 1, signed flag 255 and source count 1 correctly. These
observations narrow investigation to the larger shader calculation; the full
intermediate mismatch remains unresolved and retains its failing graph verdict.
The operation-key, desktop-scenario and resource-contract gates remain open.

### Balanced switch lowering

The captured alpha failure exposed a frontend/backend control-flow interaction.
Tracing draw 4 shows correct sampled pixels before its large source-mode switch,
but constant white after the switch. A 48-way byte-switch fixture reproduces the
error on CPU for both per-pixel selectors and a uniform default selector; Intel
passes the same fixtures. Replacing the captured runtime selector with its known
zero value, or applying LLVM LowerSwitch, restores the expected source value.

The frontend now runs LLVM LowerSwitch after specialization, replacing the
custom linear comparison chain with balanced branches and preserved phi edges.
The old chain produces excessive nesting during NIR structurisation; LlvmPipe's
conditional-mask implementation stops applying new masks at its nesting limit
(`LP_MAX_TGSI_NESTING`, 80 in the pinned source). The new lowering passes both
regression cases and all 51 native/CPU/Intel cases, plus two Intel SPIR-V baselines.
Nine CPU, seven Intel and three graph/provenance tests pass. Evidence:
`native-large-switch`, `cpu-balanced-switch`, `intel-balanced-switch`,
`ca-shadow-graph-cpu-balanced`. The pre-fix `cpu-large-switch` records both failures.

Full shadow replay improves from 13,447 defined alpha mismatches (maximum 204)
to 2,116, each exactly one byte value above or below native. Encoders 3 and 5 and
the final 131,072 bytes remain exact. Encoder 4 retains its failing verdict while
that numerical difference is investigated. Intel mixed-target/discard/framebuffer
semantics remain required. `matrix-balanced-switch` credits 62 explicit operation
keys per backend and leaves 164 uncovered; switch and phi claims are scoped to
the new fixtures rather than general control-flow completeness.


### Saved framebuffer inputs and BGRA storage boundaries

Five additional cases test RGBA8/BGRA8 saved pixels over one/two framebuffer
rotations and a BGRA clear. An independent byte permutation oracle uses varying
RGB and alpha with a partial scissor; pixels outside the scissor must survive
unchanged. Intel uploads the initial image before fragment execution and keeps
its RGBA storage-image representation separate from BGRA readback bytes.
The native runner now consumes these primary format/load/scissor fields too.

`native-saved-fetch-v2`, `cpu-saved-fetch`, and `intel-saved-fetch` pass all56
cases; Intel also passes two SPIR-V baselines. Nine CPU and seven Intel checks
pass. `matrix-saved-fetch` still credits62 operation keys/backend with164
uncovered: these cases expand resource-contract coverage. The first native
attempt, `native-saved-fetch`, exposes the prior native runner omissions and is
superseded by the v2 reference. Intel combined fetch/discard/blend/auxiliary
contracts and the captured shadow graph remain unfinished.


### Discard with ordered framebuffer reads

The pinned NIR demote contract suppresses subsequent memory stores and retains
helper execution. Intel BRW emits the interlock-end fence before completion;
the existing AIR→demote path therefore supports discard without custom masking.
Two independent fixtures test mixed lanes over three ordered primitives and
three entirely discarded draws retaining saved RGBA pixels. The second fixture
also exercises completion when every lane is discarded.

`native-discard-fetch`, `cpu-discard-fetch`, and `intel-discard-fetch` pass all58
cases plus two Intel baselines. Nine CPU and seven Intel checks pass.
`matrix-discard-fetch` explicitly credits `air.discard_fragment`, bringing
coverage to63 keys/backend with163 remaining. The full captured Intel shadow
run (`ca-shadow-graph-intel-discard`) still fails: draw4 now reaches the
nonzero-render-target restriction rather than the discard restriction.


### Multiple interlocked render targets

Intel now lowers configured primary and auxiliary framebuffer accesses to
separate RGBA8/RGBA16Float storage images inside the same ordered pixel interlock.
Partial auxiliary masks merge unmodified channels from the previous pixel;
mask0 emits no store. Both images receive their saved contents or clear, followed
by transfer/fragment synchronization and independent readback transitions.

`dual-fetch-mask-0/5/15` use BGRA primary, half auxiliary, two draws and mixed
discarded/live lanes. Their independent byte/half oracle checks both framebuffer
reads, channel masks, saved values and primitive completion. All61 cases pass
native/CPU/Intel, with two Intel baselines, nine CPU and eight Intel checks.
Evidence: `native-mrt-fetch`, `cpu-mrt-fetch`, `intel-mrt-fetch`, associated build
manifest/test logs. `matrix-mrt-fetch` remains63 covered keys/backend and163
uncovered; this stage extends resource-contract coverage.

`ca-shadow-graph-intel-mrt` executes allsix captured draws across three encoders.
Encoders3/5 and the final131072bytes are exact within their defined regions.
Encoder4 has67 alpha differences, all±1 (31positive,36negative), with RGBexact;
the graph verdict remainsfalse. Isolateddraw4 compared with the earlier native
one-draw reference already has88 alpha differences in its206x126scissor, all±1,
so the residual is not solely generated by the following blend draw. Five graph,
metric and integrity checks pass, with four unrelated evidence-dependent skips.
The next numerical investigation must preserve exact failure reporting until
an independently justified precision contract is established.


### Backing-buffer identity capture

Schema 6 links every captured buffer snapshot to a stable retained MTLBuffer
identity and records allocation length, storage mode and heap backing. Textures
also record buffer offset and row pitch. This distinguishes shared backing from
similar descriptors and provides the inputs for alias-access validation.

`ca-buffer-identities` records six buffers and 104 identified draw/index buffer
bindings. Texture 11 (gradient, 256×1 RGBA16Float) uses a 16,384-byte shared buffer
at offset 0, pitch 2,048. Texture 12 (text, 360×80 BGRA8) uses a separate
131,072-byte shared buffer at offset 256, pitch 1,472. Neither is heap-backed or
observed as a direct vertex/fragment buffer binding. Both retain their explicit
input-equivalence gap pending alias-access/version proof.

Ten capture checks pass, including forged IDs, invalid offsets/pitches/extents,
duplicate identities and missing buffer IDs; one unrelated multipass replay
check is skipped. All three native frames remain byte-identical to `ca-pass-size`.
No operation or cross-backend scenario acceptance is added by this inventory.


### Alias-access proof and full gradient/text replay

Schema 7 groups texture views and textures backed by the same buffer. The
collector and independent validator scan every observed binding in the encoder:
writable reflected texture/buffer aliases and attachment aliases prevent an
input-equivalence claim. Heap-backed allocations and unknown buffer bindings
remain explicit gaps. A direct buffer alias with read-only reflection is allowed.
Negative tests cover those cases and missing reflection. Legacy schema 6 capture
validation retains its original unresolved-buffer behavior.

`ca-buffer-alias-proof-v2` establishes 12 sampled input records, including gradient
and text. The first diagnostic attempt required reflection even for read-only
non-buffer dummy textures; v2 preserves their usage-based proof while checking
all observed aliases. Eleven capture tests pass, with one unrelated replay skip.

`ca-gradient-native` replays eight draws in three encoders exactly from both
initial-pixel patterns. `ca-gradient-graph-bundle` exports the full scene, with
generated resource 3 feeding draw 11 and resource 5 feeding draw 13. Both portable
backends execute all eight draws and preserve auxiliary continuity. CPU's final
frame differs in 2,924 RGB bytes (one red byte differs by 2; the rest by 1).
Intel differs in 2,132 RGB bytes, each by 1. Alpha is exact on both. The shadow
intermediate retains the previously measured CPU/Intel alpha differences.

Evidence: `ca-gradient-graph-cpu`, `ca-gradient-graph-intel`,
`ca-buffer-alias-tests-v2.log`, `ca-gradient-replay-tests.log`. Five portable
integrity/metric/gradient evidence checks pass, with five unrelated fixture skips.
Both graph verdicts remain false; no operation coverage is added by scene replay.


### Native draw-prefix localization

`ca-gradient-prefixes-v2` contains eight native checkpoints, each replayed from
two initial patterns. Defined pixels agree across both patterns; the final
checkpoint exactly matches the captured frame. Bundle/output/source hashes tie
the comparison to the recorded CPU/Intel runs. Two focused checks verify all
checkpoint bytes and metrics, source provenance, and rejection of an unknown
draw ID. The earlier `ca-gradient-prefixes` supplies the unchanged compiled
native runner reused after source and binary hash checks.

| Draw | CPU differences | Intel differences |
| --- | --- | --- |
| 8, 9 | Exact | Exact |
| 10 (shadow source) | 3,900 alpha bytes, ±1 | 88 alpha bytes, ±1 |
| 11 (shadow blend) | 2,116 alpha bytes, ±1 | 67 alpha bytes, ±1 |
| 12, 13 | Exact | Exact |
| 14 (gradient) | B129/G440/R2076 bytes, ±1 | G8/R2020 bytes, ±1 |
| 15 (text/final) | B279/G572/R2073; one R byte +2, others ±1 | B69/G63/R2000, ±1 |

These checkpoints isolate the remaining numerical work to shadow sampling,
gradient rendering and text composition. All graph failure verdicts remain
unchanged. No new operation coverage or scenario acceptance is claimed.


### Gradient blend isolation and half-grid oracle

Diagnostic controls in `ca-gradient-blend-probe` leave the capture unchanged and
use separate copies of its descriptors. Disabling pipeline 7 blending removes
all red-channel differences in draw 14. Remaining no-blend differences are
CPU B129/G440/A462 and Intel G8/A32, all −1 relative to native. Splitting the
native encoder before draw 14, preserving its target with load/store, changes
zero pixels. Thus the large red discrepancy appears at blending; forcing an
intermediate native store does not explain it.

The maintained `blend-half-grid-source` fixture returns 512 exactly representable
half colors without blending. All three backends match its independent oracle
exactly. `blend-half-grid` applies source-over against saved RGBA8 red=179,
alpha=255. Its oracle evaluates `source*255 + destination*(1-source_alpha)` in
double precision and rounds once. Native differs from that ideal in 19 bytes
(+1); CPU and Intel produce identical outputs, differing in 177 bytes (112 at
−1, 65 at +1). The declared per-case RGB blend tolerance is one level, and alpha
remains exact. This experimentally separates backend blend rounding from AIR
translation for the paired fixture, without granting a scene-wide tolerance.

`native-blend-grid`, `cpu-blend-grid`, `intel-blend-grid` pass all 63 cases plus
two Intel baselines; nine CPU and eight Intel checks pass. Raw oracle deltas and
output hashes are in `blend-grid-analysis.json`. The operation matrix still
credits 63 keys/backend, with 163 uncovered. Scene sampling/blending composition
needs its own justified bound or correction before its failures can be cleared.


### Strict and fast fractional rounding boundaries

The new finite scalar/vector fixtures exposed a frontend bug: direct NIR
`ffract` returned one for small negative strict float/half inputs, while native
strict AIR returns the largest value below one. Strict lowering now clamps at
that precision and preserves NaNs through the comparison/select rather than
using a NaN-eliding minimum. The finite fixture scope does not credit non-finite
behavior. Apple's [MSL specification](https://developer.apple.com/metal/Metal-Shading-Language-Specification.pdf)
math-function table (page 207 in the downloaded edition) describes the fractional
range; native tests distinguish the strict and fast compilation profiles.

Fast float AIR on this Mac returns one for negative values within half an ULP
below one, including the even tie. Intel's fractional instruction clamps that
result. Explicit boundary handling restores the observed native fast profile.
Tests include the tie and immediately neighboring normal float/half values;
strict scalar float is a separate no-fast-math control. Existing scene verdicts
are not relaxed.

Evidence: `cpu-fract-before` records three strict failures; `intel-fract-fixed`
records the first candidate's fast-scalar failure. `native-fract-boundary` used
an incorrect strict oracle for fast float and is superseded. Final
`native-fract-final`, `cpu-fract-final`, `intel-fract-final` pass all 69 cases
plus two Intel baselines. Nine CPU/eight Intel checks pass. The captured gradient
regression remains at 2,924 CPU / 2,132 Intel final differing bytes, unchanged.
`matrix-fract-final` credits ten additional desktop signatures: 73 covered,
153 uncovered per backend. Signed zeros, subnormals and non-finite domains need
their own explicit tests before broader credit.


### Mix domains and strict sign reference disagreement

Eight finite cases cover scalar and vector2/3/4 `mix` and `sign` for float/half.
Exactly representable inputs and endpoint/interior weights use independent
interpolation and sign oracles. Extrapolation was removed before acceptance:
Apple's [MSL specification](https://developer.apple.com/metal/Metal-Shading-Language-Specification.pdf)
(page 201 in the downloaded edition) leaves weights outside [0,1] undefined.
The initial `native-mix-sign` exploratory capture is superseded by the legal
weights in `native-mix-sign-final`.

Strict float/half controls additionally check ±0, ±infinity, nonzero finite
values and both NaN signs. Native Metal returns +0 for `sign(-0)` despite the
documented −0 result. Before correction CPU also returned +0; Intel float
preserved −0 but returned −0 for the tested negative NaN. Bit classification
now preserves zero input bits, forms ±1 for nonzero non-NaNs, and canonicalizes
NaNs to +0 without backend floating sign transformations.

`cpu-sign-strict` and `intel-sign-strict` execute every case and match the
independent oracle for all 79 cases; Intel also passes its two SPIR-V baselines.
The two strict sign controls still fail native-reference agreement. Reports
separate the three comparisons and retain overall `pass=false`. Two focused
profile/evidence checks pass; the broad CPU and Intel acceptance checks each
fail once on this unresolved native disagreement, while the other eight CPU
and seven Intel checks pass. Nothing is waived or counted as full acceptance.

`matrix-mix-sign` credits twelve new finite-domain desktop signatures: 85 covered
and 141 uncovered per backend. It does not credit the exceptional sign controls.
Captured gradient regression is unchanged at 2,924 CPU / 2,132 Intel differing
bytes, with both graph verdicts false. The next reference investigation must
reconcile the native compiler/device signed-zero profile before closing these
controls; broader scenarios and operation families remain required.

### Native strict sign compiler-profile isolation

The official Metal Shading Language specification (2026-06-04), pages 15–16
and 201, documents safe/precise equivalence for `-fno-fast-math` and preservation
of negative zero by `sign`. The maintained `sign_profiles.py` diagnostic tests
legacy safe flags at O0/O2 and explicit safe/precise flags at O2, in float and
half. All six runs preserve negative zero through raw input and conversion
controls, then produce positive zero from `sign`. The seven other inputs
(positive zero, infinities, finite signs, and both NaN signs) match the oracle.
All generated AIR modules retain plain `air.sign` and disabled fast math.

Evidence: `build/n3/evaluation/sign-reference-profiles-v1`; specification
excerpts and the three passing evidence checks are in `sign-reference-profile`.
The diagnostic records an overall false oracle verdict. These checks validate
failure localization and evidence integrity; they add no operation coverage and
do not clear the two strict corpus failures. CPU/Intel retain the documented
negative-zero result. Scene acceptance and all broader N3 gates remain required.

### Clamp and vector reductions

Seventeen added fixtures cover finite float/half clamp scalar/v2/v3/v4,
scalar min/max/saturate, dot v2/v3/v4, and bool all/any v2/v3/v4. Clamp rows
include endpoints, both outside regions, equal bounds and asymmetric bounds.
Dot rows use mixed signs and exactly representable rational products/sums.
Boolean cases enumerate every lane mask and include multiple nonzero integer
representations of true. Claims remain finite/exact for floating-point cases;
nonfinite, signed-zero and rounded dot domains remain separate gaps.

Evidence directories: `native-reductions`, `cpu-reductions`, `intel-reductions`,
and `matrix-reductions` under `build/n3/evaluation`. Native/CPU execute 96
cases; Intel executes 96 plus two SPIR-V baselines. All new cases pass exact
bytes on all three backends. CPU/Intel match every independent oracle; native
has the same two strict sign failures. Overall acceptance remains false.
Two reduction checks pass (rational oracle and mask verification, three-backend
byte verification). The two existing sign evidence checks pass against the
expanded corpus; the separate compiler-profile check is skipped in that run.
The matrix adds 25 covered desktop signatures: 110 covered, 116 uncovered.
Scene replay failures and broader N3/N4 gates remain open.

### Conversion rounding preservation

Fourteen conversion cases cover scalar/v2 signed and unsigned integer-to-float,
scalar/v2 unsigned integer-to-half, signed integer-to-half, byte/ushort input
variants, and v2/v3/v4 float→half→float. Half inputs include even/odd ties, both
zero signs, smallest subnormals, the min-normal tie and finite-to-infinity ties.
Integer cases include endpoint values and rounding ties. Claims cover the
observed signatures and those domains; they do not cover arbitrary casts.

Before correction, CPU lost rounding in three integer-to-half cases; Intel lost
it in those three and all three vector half-roundtrip cases. The NIR builder
defaults to fast math; algebraic rules may then collapse int→half→float and
float→half→float. Exact frontend defaults retain intermediate precision. AIR
float-to-half calls now use explicit RNE, matching the LLVM FPTrunc path.

`native-conversions` stopped during fixture generation because Python's half
packing raises a different error for overflowing integer arguments. Converting
the host input to float fixes that generator issue; `native-conversions-v2` is
the authoritative 110-case corpus. Pre-fix evidence is `cpu-conversions` and
`intel-conversions`; corrected evidence is `cpu-conversions-fixed` and
`intel-conversions-fixed` (112 records including SPIR-V baselines). All corrected
CPU/Intel outputs match independent oracles; two strict sign native-reference
failures remain. `matrix-conversions-fixed` reports 127 covered keys/backend and
99 uncovered, adding 17 signatures. Two focused conversion checks pass; broader
CPU checks are 8 pass/1 acceptance fail and Intel 7 pass/1 acceptance fail,
both failures from the retained native-sign disagreements.

Gradient/text replay (`ca-gradient-*-conversions`) still fails: CPU 2924 differing
bytes, Intel 2144 (previously 2132), with exact final alpha. Intel differences
are all ±1; CPU retains one +2 red difference. Broader scene numerical acceptance
remains required; no tolerance or exclusion was added.

### Integer and Boolean cast boundaries

Thirteen added cases cover float/half-to-signed/unsigned integers, scalar/v2
float-to-ushort, scalar float/half-to-Boolean, and scalar/v3 Boolean-to-float or
half. Finite integer inputs exercise truncation toward zero, fractions on both
sides of zero for signed output, and representable endpoints. Out-of-range and
nonfinite integer conversions are excluded from these fixture domains.
Boolean cases cover noncanonical integer true values, both zero signs,
infinities, NaNs, and the smallest-half-subnormal rounding tie.

Authoritative evidence is `native-casts-v2`, `cpu-casts-v2`, `intel-casts-v2`,
`matrix-casts-v2` and `casts-v2-tests.log` under `build/n3/evaluation`.
The first `*-casts` run lacked half-underflow inputs; v2 adds them and corrects
the half-to-Boolean coverage claim. The Metal compiler emits half rounding,
widening, then `air.convert.u.i1.f.f32`, leaving installed
`air.convert.u.i1.f.f16` uncovered. No credit is inferred for the missing call.
All 13 added cases pass native/CPU/Intel. CPU/Intel match all 123 independent
oracles; 121 agree with native, retaining the two strict sign reference failures.
Intel has 125 records including two passing SPIR-V baselines. Three conversion
checks pass, including rational truncation/domain validation and raw-bit Boolean
oracles. The matrix adds 12 desktop signatures: 139 covered, 87 uncovered.
No frontend change or rebuild was needed for this expansion; broader scene
acceptance remains open at the previously recorded numerical differences.

### Required fusion and half arithmetic profile

Five FMA fixtures cover half scalar/v3/v4 and float v3/v4. Eight rotated lane
rows distinguish fused cancellation from separately rounded multiplication,
finite cancellation of an overflowing intermediate product, small normal
inputs, negative zero and exact cancellation. Independent literal outputs are
also checked using exact rational products/sums and explicit zero-sign bits.

`native-fused-boundaries` and `cpu-fused-boundaries` pass all five; the initial
`intel-fused-boundaries` fails three half cases because cancellation residuals
±2^-20 flush to zero. MSL section 8.5 permits flush-to-zero arithmetic behavior;
conversion preservation alone does not establish the arithmetic profile.
`denorm-spec.txt` retains the official specification excerpts. Explicit NIR
`DENORM_PRESERVE_FP16` and `ROUNDING_MODE_RTE_FP16` now match the native reference
profile. This keeps the half FMA instructions rather than replacing them with
an unfused or wider approximation.

Corrected evidence: `cpu-fused-preserve`, `intel-fused-preserve` and
`intel-fused-preserve-build.json`. CPU/Intel match all 128 independent oracles;
126 match native, retaining the two strict sign disagreements. Intel has 130
records including two passing SPIR-V baselines. Both focused tests pass.
`matrix-fused-preserve` reports 144 covered signatures/backend and 82 uncovered.
Scene regression `ca-gradient-*-fused` remains failed: CPU 2924 differences,
Intel 2132 (down from 2144 after exact math controls without half preservation).
No scene tolerance changed; broader numerical/scenario acceptance remains open.

### Transformed layer and clipped scrolling snapshots

The collector adds `transformed` (15-degree rotation, 0.85×0.75 scale and
0.625 opacity), `scroll-start`, and `scroll-end`. Scrolling moves a six-stripe
content layer by 24 pixels inside a 160×96 clipped viewport. Stripe colors use
explicit sRGB so an independent integer-coordinate oracle specifies every BGRA
byte. The original generic-RGB diagnostic produced color-managed primary
values; authoritative `ca-transforms-scroll-v2` uses explicit sRGB.

Capture validation passes with six frames, 27 draws, 149 buffer snapshots and
11 pipelines. The new scenes contain 2, 4 and 5 draws. Native replay from two
initial patterns reconstructs all three exactly. Portable scrolling replay
matches every byte on both CPU and Intel, including black pixels outside the
viewport and shifted stripe boundaries. Transform replay executes completely
but remains failed: CPU 106 red bytes all −1; Intel 48 red bytes (46 −1, 2 +1).
Blue, green and alpha are exact. No tolerance was introduced.

Evidence: `ca-transforms-scroll-v2`, `ca-v2-{transformed,scroll-start,scroll-end}-`
`{native,bundle,cpu,intel}` and `desktop-scenarios-tests.log` under
`build/n3/evaluation`. Three checks pass: integrity/complete replay, independent
scrolling pixels, and visibility of the transform mismatch. Replay CLI scene
selection now uses the capture inventory rather than a fixed three-name list.
Operation signature counts remain 144 covered / 82 uncovered. Animation timing,
actual window interactions, blur, and display/color-transition scenarios remain
required alongside unresolved numerical differences.

### Transform blending isolation

The maintained `probe_blend_ca.py` changes only captured primary blend-enable
bits in a diagnostic copy, preserves original expected images, and records
both original/derived capture identities, native/CPU binaries, library, bundle
and native readback hashes. Its analyzer verifies output identities and complete
execution before comparing unblended native and portable output. Comparisons
are marked diagnostic rather than scene acceptance.

`transform-blend-probe` shows the transformed scene's red output is identical
with blending enabled and disabled, separately on native/CPU/Intel. Before
blending, CPU has 106 red and 106 alpha errors, all −1; Intel has 48 in each
channel, 46 −1 and two +1. Red and alpha error histograms match; blue and green
are exact. Native unblended replay agrees from both initial patterns. The
remaining mismatch precedes blending, narrowing the next investigation to
source shading/interpolation and render-target quantization. No new operation
or scenario acceptance credit is added.

Two checks in `test_air_blend_probe.py` pass with
`BIGSURF_BLEND_PROBE=build/n3/evaluation/transform-blend-probe`: descriptor-only
mutation plus unchanged source red errors, and rejection of corrupted native
output. The original transform failure remains 106 CPU / 48 Intel bytes.

### RGBA16Float primary target and transform source readback

Native/CPU/Intel standalone primary targets now support RGBA16Float with
format-derived pixel extents for allocation, upload and readback. Native captured
replay can also read primary half textures and initialize them from two distinct
patterns. Three new fixtures cover exact half-grid storage, unclamped −2/4,
smallest half subnormal, negative zero, and scissored saved-target preservation.
All three pass exactly on native/CPU/Intel. Intel primary-half framebuffer fetch
is rejected explicitly until its storage-image format contract is implemented.
The first refusal probe lacked AIR paths and was discarded; `result-v2.json`
uses the complete case and confirms the intended refusal without output.

Evidence: `native-primary-half`, `cpu-primary-half`, `intel-primary-half`,
`intel-primary-half-build.json`, `intel-primary-half-refusal` and
`matrix-primary-half`. CPU/Intel match all 131 independent oracles; 129 also
match native, retaining the sign reference failures. Intel has 133 records
including two passing baselines. Signature coverage remains 144 / 82 gaps.

`transform-half-probe` changes the unblended diagnostic's primary target and
pipeline formats to RGBA16Float, preserving shaders and draw inputs. Native
outputs agree from two initial patterns. CPU source output differs in 458 red
and 458 alpha pixels, maximum absolute error 0.0030517578125; Intel differs in
304 per channel, maximum 0.001983642578125. Blue/green remain exact. Independently
rounding each backend's half output to UNORM8 reproduces its previous unblended
output byte-for-byte, including all disagreements. Thus the transform discrepancy
precedes attachment quantization as well as blending; shader arithmetic and
interpolation remain to investigate. Original scene acceptance stays failed.

Two checks pass in `primary-half-tests.log`: primary storage/full corpus/refusal
evidence, and per-backend half-to-UNORM reconstruction. Probe preparation/run
scripts, native runner provenance, output comparison and hash inventory are
retained in `transform-half-probe`; this diagnostic grants no scene credit.

### Captured coverage shader and varying probes

Specialized AIR reduces the transformed fragment to half-rounded linear
coordinates, half `fwidth`, a clamped rectangle coverage formula, and interpolated
layer color. `coverage_probe.metal` reproduces that formula and exposes its inputs
using the unchanged captured vertex AIR and draw inputs. The native diagnostic
library links that vertex AIR with the probe AIR. Native/CPU/Intel reconstructed
coverage output matches each backend's original captured shader exactly.

In `transform-varying-probe`, layer color agrees across backends. Half x/y
coordinates differ from native at 344/778 pixels on CPU, 182/413 on Intel.
The combined `uv_width` probe retains coordinate and derivative samples together.
An independent explicit half-rounding formula reconstructs all 8554 covered
pixels on native and CPU from their own probes. Intel has 58 disagreements,
maximum 2^-11. The discrepancy can therefore be investigated separately as
interpolation/derivative inputs and Intel intermediate arithmetic or probe-variant
differences; no isolated arithmetic bug is claimed yet.

A preliminary derivative grid check selected no pixels because it assumed
opacity 0.625, while the captured color is 0.62353515625. The corrected diagnostic
samples 16624 components, but does not identify primitive boundaries; its mismatch
counts cannot establish derivative correctness. Neither check earns coverage.

The maintained analyzer verifies native pattern agreement, complete executions,
portable output hashes and nonempty formula comparisons. `analysis.json`, shader
sources/AIR/metallibs, preparation scripts, provenance and a hash inventory are
retained privately. Two checks in `coverage-probe-tests.log` pass for integrity,
original-shader reproduction, and visibility of input/formula disagreements.
Signature coverage remains 144/82; original transformed-scene acceptance remains
failed at 106 CPU / 48 Intel bytes.

## N3 half division and captured coverage inputs

`half-division-boundary` adds 20 captured ratios and rounding boundaries,
including signed zero, overflow, subnormal ties and negative halfway values.
The half AIR `fdiv` lowering now widens to float, corrects the quotient using
an FMA residual, then rounds once to half. Exact and special quotients retain
the original result. Float division is unchanged.

The captured transform's Intel arithmetic discrepancy begins at half division.
Widening alone removed its 58 reconstructed-coverage errors but missed 12 exact
underflow ties in the expanded sweep. Residual correction passes all 3,145,728
ratios on native Metal, CPU and Intel: every pair of 1024 positive significands
in normal, normal/subnormal and underflow regimes. `half_division_sweep.py
--corpus DIR --output DIR` generates the cases with an integer-rational
round-to-nearest-even oracle and runs the native baseline. Other exponent/sign
combinations use the boundary fixture rather than exhaustive enumeration.

`coverage_compute.metal` replays the three backends' captured varying inputs.
Both portable backends match native strict-math outputs exactly for all six
strict cases (intermediate steps and original final expression). Native
fast-math compute changes some results; those profiles remain separate.

Evidence: task-private `native-half-refined`, `cpu-half-refined`,
`intel-half-refined`, `half-division-sweep`, `coverage-compute`,
`matrix-half-refined` and `half-division-stage.json`. Three tests in
`test_air_half_division.py` validate independent exact-rational boundaries,
complete sweep output/hash agreement and captured strict inputs; set
`BIGSURF_HALF_DIVISION_EVIDENCE` to the evaluation directory.

All 132 CPU/Intel corpus oracles match; 130 also match native Metal. The two
strict-sign native discrepancies remain, plus two passing Intel SPIR-V baselines.
Desktop operation coverage remains 144/backend with 82 uncovered signatures.
Transform scene differences remain CPU 106 / Intel 48 bytes; gradient/text
remains CPU 2924 / Intel 2132 bytes. N3 retains these numerical acceptance gates
alongside the broader WindowServer operation, resource and scenario requirements.

## N3 exhaustive half square roots

The scalar half `sqrt`/`rsqrt` and half3 `sqrt` fixtures cover all 31,744
nonnegative finite binary16 encodings, negative zero and positive infinity,
with rotated vector lanes. All 158,740 scalar results per backend match the
native Metal reference and host oracle. The oracle is independently checked
against exact rational squared half-rounding intervals, including ties-to-even;
it does not rely on another square-root implementation for that check.

This exposed 8,402 CPU `rsqrt` rounding errors. Pinned Mesa's
`lp_build_rsqrt` computes a reciprocal of a square root at the original type,
so half arithmetic rounds twice. The frontend now widens half `rsqrt` to
float and rounds its result once to half. Both CPU and Intel pass the complete
135-case oracle suite; 133 agree with native Metal, with the two existing
strict-sign reference differences retained. The two Intel SPIR-V baselines
also pass. No comparison tolerance was added.

Evidence is in task-private `native-half-roots`, `cpu-half-roots`,
`intel-half-roots`, `cpu-half-roots-fixed`, `intel-half-roots-fixed`,
`matrix-half-roots` and `half-roots-stage.json`. Both tests in
`test_air_half_roots.py` pass with `BIGSURF_HALF_ROOTS_EVIDENCE` set to the
evaluation directory. Passing desktop operation coverage is now 147/backend;
79 signatures remain uncovered. The broader N3 scene/resource and N4 graphics
contract gates remain open.

## N3 packed normalized colors

`unpack-unorm-float` and `unpack-unorm-half` exercise every byte value in
all four channels: 1,024 isolated-channel words with fixed neighboring bytes
plus 256 mixed-channel words, producing 5,120 scalar outputs per precision.
Both retain an independently checked rational byte/255 oracle and explicit
AIR signature claims.

MSL 6.15.1 refers unpack conversion to 8.7.1.1, which permits at most 1.5 ULP
error and requires exact zero/one endpoints (specification pages 296 and 377).
The float fixture uses `unorm8_float_accuracy`, measuring error against the
exact rational value, with exact endpoints. This comparator accepts only the
named float unpack case. Half unpack and scene comparisons remain exact.
CPU/native float output is correctly rounded (maximum 127/255 ULP); Intel
has 1,776 differing scalar values, maximum 106/85 ULP, within the documented
bound. Both backends' half results are exact. The existing NIR unpack lowering
is retained; an unneeded refinement candidate was discarded before acceptance.

All 137 corpus cases pass CPU/Intel oracles under their declared comparison
contracts; 135 agree with native under those same contracts. The two existing
strict-sign reference discrepancies remain. Intel also passes both SPIR-V
baselines. `test_air_unpack_unorm.py` checks exact rational rounding intervals,
lane coverage, endpoints, NaN rejection, one- versus two-step errors, comparator
scope, backend execution and operation claims; all three tests pass.

Evidence: task-private `native-unpack-bounded`, `cpu-unpack-bounded`,
`intel-unpack-bounded`, `matrix-unpack`, `unpack-accuracy.json`,
`unpack-spec.txt`, `conversion-spec.txt` and `unpack-stage.json`.
Set `BIGSURF_UNPACK_EVIDENCE` to the evaluation directory to run the tests.
Desktop signature coverage is now 149/backend with 77 uncovered. Remaining
scene numerical, broader desktop scenario and graphics contract gates are open.

## N3 animation timing and text scaling captures

The CARenderer workload now includes a linear `CABasicAnimation` position
change sampled at times 1, 2 and 3, plus CATextLayer contents scales 1 and 2.
The three animation frames move the 160×80 red rectangle from x=24 to 48 to
72. Native Metal replay from two initial attachment patterns and CPU/Intel
replay match the independent full-frame rectangle oracle exactly. The 1× text
frame also matches exactly on both portable backends.

The 2× text frame uses a captured 360×80 texture over a 180×40 layer. Averaging
each 2×2 texel block, rounding the normalized result to half and converting to
the output byte reproduces native Metal and Intel exactly. CPU differs in 552
RGB bytes (184 pixels, each ±1); alpha is exact. This is an explicit scene
acceptance failure. Specialized AIR shows a sampled half4 result directly
reaching the primary output after constant-dead branches. Mesa's CPU 8-bit
filtering path is implicated: diagnostic `GALLIVM_PERF=no_aos_sampling` reduces
the mismatch to 360 bytes, leaving further sampling/interpolation diagnosis.
The default CPU implementation remains unchanged.

The collector records 11 frames, 11 pipelines, 37 draws and 193 buffer
snapshots. All six earlier frames are byte-identical to their previous capture.
All 22 captured stages resolve to known AIR/constants. All five new scenes
replay natively from both initial patterns; each portable replay executes all
captured draws. These scenarios exercise offscreen animation timing and layer
contents scaling; window/display transitions remain separate required work.

`replay_ca.py --reuse-build DIR` reuses a native executable after verifying its
source, included pass-helper and executable hashes against its prior report.
Four subsequent scene replays reuse the first build; a stale-source test is
rejected before execution. Four checks in `test_air_animation_scale.py` pass
with `BIGSURF_ANIMATION_SCALE_EVIDENCE` set to the evaluation directory,
including the independent image oracles and explicit CPU failure reporting.

Evidence: task-private `ca-animation-scale`, `ca-animation-scale-matrix`,
`ca-as-*-bundle`, `ca-as-*-native`, `ca-as-*-cpu`, `ca-as-*-intel`,
`ca-as-text-scale-2x-cpu-float`, `text-scale-2x-specialized.ll` and
`animation-scale-stage.json`. N3/N4 remain open for this CPU sampling failure,
the earlier scene mismatches, broader scenarios/resource contracts, remaining
77 operation signatures and joined acceptance.

## N3/N4 CPU half sampling precision

The isolated 2× text probe separates filtering, half conversion and blending.
With blending disabled and a half primary target, the original CPU differs in
2,376 half components; float filtering alone leaves 1,552 differences, all
rounded downward. Mesa's `lp_build_nir_soa` routes half texture results through
`lp_build_float_to_half`, while its 8-bit AoS filter quantizes filtered colors
before the AIR result conversion.

The CPU adapter now requests float texture result lanes and inserts explicit
nearest-even half conversion. It also selects Mesa's float filtering path via
`GALLIVM_PERF=no_aos_sampling`, preserving other configured flags. This must be
set before the lazy ORC JIT reads its environment; changing the global flag
immediately after screen creation was overwritten by JIT initialization.
These settings apply to the standalone CPU reference process. Intel and the
shared AIR frontend are unchanged.

Two exact fixtures cover nearest samples and quarter-weight bilinear samples
with all 256 byte values in every channel and half primary readback. The
expected results are checked using exact rational half-rounding intervals.
All 139 CPU/Intel corpus oracles pass, with the two existing native strict-sign
reference discrepancies retained; Intel's two SPIR-V baselines pass. Three
focused checks in `test_air_half_sampling.py` pass with
`BIGSURF_HALF_SAMPLING_EVIDENCE` set to the evaluation directory. Desktop
operation coverage remains 149/backend with 77 uncovered signatures.

CPU scene differences improve: 2× text 552→15 bytes, gradient/text final
2924→2164, and shadow intermediate 2116→67. 1× text remains exact; transformed
coverage remains 106 differing bytes. The final half-source probe has 68
differing components across 17 pixels, down from 2376. Remaining mismatches
retain failed scene verdicts and require sampling-coordinate/interpolation
analysis; no scene tolerance was added.

Evidence: task-private `native-half-sampling-v2`, `cpu-half-sampling-final`,
`intel-half-sampling-final`, `matrix-half-sampling`, `text-blend-probe`,
`text-half-probe`, `sampling-final-*-cpu` and `half-sampling-stage.json`.

## N3/N4 text coordinate and filtering isolation

`texture_coordinate_probe.metal` preserves each interpolated float coordinate
as four exact byte-valued half lanes. A companion sampling fragment uses the
captured vertex AIR, texture and sampler. Its half output reproduces the
captured fragment on native Metal, CPU and Intel across all 7,200 text-layer
pixels. Two native initial patterns agree for each probe.

`analyze_texture_coordinates.py --probe DIR --parent DIR` decodes the float
bits and independently reconstructs bilinear samples. CPU coordinates differ
from native at 4,678 u and 4,320 v values, maximum 7.45e-8 and 5.96e-8;
Intel also differs, at 2,796 u and 3,040 v values, maximum 5.96e-8 each.
Converting CPU coordinates to float-rounded texel coordinates and applying
bilinear weights reproduces every CPU half sample. Exact ideal quarter-weight
sampling differs at the same 17 CPU source pixels identified previously.
Native and Intel match ideal weights exactly; a 1/256 weight-grid model also
fits these samples. This particular scene does not distinguish that grid from
other grids containing half-texel weights, so native filter precision is still
an open question.

The remaining CPU text discrepancy is accounted for by coordinate/filtering
precision, not half result conversion or blending. A defensible general
coordinate/filter bound is still needed before changing scene acceptance.
The scene remains failed at 15 bytes; this diagnostic adds no tolerance or
operation-coverage credit. The reviewed MSL text did not establish the needed
filter-coordinate precision bound.

Two tests in `test_air_texture_coordinates.py` pass with
`BIGSURF_TEXTURE_COORDINATE_EVIDENCE` set to the evaluation directory. They
validate source/artifact hashes, complete execution, captured-shader
reproduction, the independent sampling models and retained scene failure.
Evidence is task-private `text-coordinate-probe` (preparation script, compiled
probe, per-backend coordinate/sample outputs, provenance and analysis),
`text-half-probe/intel`, `filter-precision-spec.txt` and
`texture-coordinate-tests.log`. Next work is a controlled sampling-coordinate
precision experiment and independent interpolation bounds, alongside the
remaining N3/N4 operation, scenario and contract gates.

## N3/N4 controlled filter precision profiles

`filter_weight_probe.metal` bypasses varying interpolation by loading exact
coordinates from a buffer. It stores the float sample as four exact byte-valued
half lanes, avoiding readback quantization. The new 1/32768 sweep extends the
older 1/1024, half-readback probe. Horizontal/vertical ramps cover RGBA8Unorm
and RGBA16Float, followed by separate pseudorandom 2D coordinates and four
corner patterns. The 12 cases produce 396,288 samples per backend.

On macOS 27.0.1 (26A434), the native ramp results use a 1/256 weight grid with
midpoint ties upward. Intel RPL-S (8086:a780, pinned Mesa 26.3 development)
matches that weight rule for both storage formats. The current float-filtered
CPU retains all 32,769 distinct ramp weights. Native RGBA8Unorm adds final
filtered-color rounding to 1/16 byte, ties upward, before normalization. This
model reproduces every sample in all four independent 2D UNORM patterns;
rounding each horizontal/vertical intermediate instead does not fit. Intel's
RGBA16Float samples exactly match the quantized-weight rational calculation
in all four 2D patterns.

Native RGBA16Float rounding remains partly unresolved: quantized weights plus
one final nearest-even half rounding leave 17, 567, 55 and 0 disagreements
across the four patterns. Many are halfway cases, but the asymmetric pattern
also contains non-halfway disagreements. Intel UNORM has small float rounding
differences in two patterns. CPU maximum absolute error against the continuous
bilinear calculation is 1.377e-7 in these validation cases.

These are measured profile findings, not a general precision guarantee or a
new scene tolerance. Existing text/gradient/transform acceptance failures
remain open. `analyze_filter_weights.py --sweep DIR --validation DIR --output
FILE` records matching and rejected models. Two tests in
`test_air_filter_profiles.py` pass with `BIGSURF_FILTER_PROFILE_EVIDENCE`
set to the evaluation directory, checking complete executions, source and
artifact hashes, both axes, independent 2D validation and unresolved cases.
Evidence: task-private `filter-weight-v2`, `filter-weight-validation`,
`filter-profiles-analysis.json`, `filter-profile-tests.log` and
`filter-profiles-stage.json`. The maintained operation denominator stays at
149 covered / 77 uncovered; broader N3/N4 requirements remain open.

### Vector derivatives and fragment quad neighbors

Twelve new render fixtures exercise vector dfdx/dfdy/fwidth, float2 and half4
quad XOR masks 1/2/3, and odd scissor boundaries whose neighbors are helper
invocations. Independent integer quad calculations cover half rounding, each
vector component, signed zero, and preservation outside the scissor. Native
Metal, CPU and Intel match all twelve cases exactly.

The frontend accepts freeze on defined floating lanes, tracing vector inserts,
extracts and shuffles through supported floating expressions; overwritten
poison lanes are excluded. Other freeze operands remain refused. AIR quad XOR
uses explicit NIR quad swaps. The CPU adapter lowers these to Gallivm lane
shuffles and pads constant buffers to whole 32-bit words: llvmpipe otherwise
treats the fixture's valid two-byte ushort mask buffer as empty.

The full corpus executes 151 CPU cases and 153 Intel cases (including two
SPIR-V baselines); every independent oracle passes. The two existing native
strict-sign reference disagreements remain recorded. Six additional desktop
signatures have explicit passing cases on all three backends: dfdx.v2f32,
dfdy.v2f32, fwidth.v2f16/v2f32 and quad_shuffle_xor.v2f32/v4f16. Coverage is
155 of 226 operation keys, with 71 remaining. Scene and broader N3/N4 gates
remain open.

Evidence: task-private native-quad-vectors-v2, cpu-quad-final, intel-quad-swap,
matrix-quad-final and vector-quad-stage.json. Run test_air_vector_derivatives.py
with BIGSURF_VECTOR_DERIVATIVE_EVIDENCE set to the evaluation directory; all
three checks pass, including independent oracle reconstruction.

### Direct 2D texture reads and dimensions

Eight additional native/CPU/Intel fixtures pass exactly: float4/half4 texture
reads with uint2/ushort2 coordinates, each using RGBA8Unorm and RGBA16Float
sources. Width/height queries generate coordinates over every texel of a 7x5
base-level texture. Channels are distinct; half values include both zeros,
positive/negative subnormals, the normal boundary, negative values, values above
one and the largest finite half. Output is RGBA16Float with exact byte comparison.
The four read signatures and both dimension-query signatures add six explicit
operation cases. The compiler already handles these four-operand read forms;
six-operand read-sampler forms remain a separate coverage requirement.

All 159 CPU cases and 161 Intel cases (including two SPIR-V baselines) execute
and match independent oracles. Two existing native strict-sign disagreements
remain open. Desktop operation coverage is 161/226, with 65 remaining. Two
focused tests reconstruct the expected texels from the source bytes, verify
all 35 texels are addressed, check boundary encodings and join backend/matrix
results. Evidence: native-texture-read, cpu-texture-read, intel-texture-read,
matrix-texture-read, texture-read-tests.log and texture-read-stage.json under
the task-private evaluation directory. Reproduce the focused checks with
BIGSURF_TEXTURE_READ_EVIDENCE set when running test_air_texture_read.py.

### Installed QuartzCore read-sampler path

The installed AIR 2.9 `read_surf_frag` now executes in two corpus cases, with
RGBA8Unorm and RGBA16Float sources. Its six-operand texture read receives the
real `air.get_read_sampler` handle, pixel coordinates, zero offset, a base-level
LOD from buffer 0, and sample access. Native Metal, CPU and Intel match the
independent 512-texel half-output oracle exactly. The original extracted AIR
hash is recorded and checked; the desktop function is unmodified.

The corpus supports a separate vertex library, allowing the generated fullscreen
vertex shader to drive this installed QuartzCore fragment. Native loading,
CPU/Intel AIR resolution and operation-matrix attribution honor that library.
Two focused tests verify source texels, function hash/version, both stage-library
associations and backend evidence. Full execution covers 161 CPU/163 Intel cases,
all matching independent oracles, with the two existing native strict-sign
reference disagreements retained. Explicit desktop operation coverage is
162/226, with 64 remaining. Nonzero mip levels and wider resource/scenario gates
remain required.

Evidence: native-desktop-read, cpu-desktop-read, intel-desktop-read,
matrix-desktop-read, desktop-read-tests.log and desktop-read-stage.json in the
task-private evaluation directory. Run test_air_desktop_read.py with
BIGSURF_DESKTOP_READ_EVIDENCE pointing there.

### Texture mip resources and explicit desktop LOD

The native, CPU and Intel graphics harnesses now upload and expose multiple
texture levels. The texture manifest keeps `input` for level zero and accepts
`mip_inputs` for consecutive additional levels; each extent is the base extent
shifted by the level, clamped to one. CPU resources/views and Intel image
allocation, views, copy regions and layout transitions include the complete
chain. Harnesses reject excessive level counts and incorrect level byte sizes.
Render cases can declare their target width and height.

Eight installed QuartzCore read_surf_frag cases select levels 0, 1, 2 and 6
through buffer 0 from a seven-level 67x17-to-1x1 chain. Distinct per-level and
per-channel data prevent a base-level fallback from passing. RGBA8Unorm and
RGBA16Float sources produce exact half-output agreement on native Metal, CPU
and Intel at every requested level. All three harnesses also reject both an
overlong chain and wrong-sized mip data without producing an output image.

The complete corpus runs 169 CPU/171 Intel cases, all matching independent
oracles. Two existing native strict-sign disagreements remain recorded.
Three focused tests check every level's bytes and dimensions, selected output,
complete backend runs, matrix attribution and malformed-chain diagnostics.
Coverage remains 162/226 operations with 64 remaining; this stage extends
resource/LOD behavior within existing signatures. Filtered mip sampling,
additional resource types and existing scene discrepancies remain open.

Evidence: native-desktop-mips, cpu-desktop-mips, intel-desktop-mips,
matrix-desktop-mips, {native,cpu,intel}-mip-rejections, texture-mip-tests.log
and texture-mip-stage.json in the task-private evaluation directory. Run
test_air_texture_mips.py with BIGSURF_TEXTURE_MIP_EVIDENCE pointing there.

### Mip filtering and sampler LOD limits

Runtime sampler manifests now accept `mip_filter` (`none`, `nearest`, `linear`),
`min_lod` (default 0) and `max_lod` (default 1000). Native Metal and CPU use
these filter/limit settings; Intel now enables constexpr mip filters and maps
both constexpr and runtime LOD limits into Vulkan samplers. Non-mipmapped
Intel samplers remain fixed to level zero. Invalid filter names and negative,
nonfinite or reversed runtime LOD ranges are rejected.

Twelve cases cover float/half sampling, nearest/linear mip filtering,
runtime/constexpr sampler bindings, and runtime clamps to levels 1..2. Sixteen
requested LOD values include negative values, levels beyond the texture and
fractional positions between mip levels. Four level-distinct constant colors
make expected selection and interpolation exact. All twelve match native,
CPU and Intel bytes. Three invalid-sampler cases are refused on each backend
without output. Three focused tests independently reconstruct the results
with rational weights and verify backend and rejection evidence.

The complete corpus executes 181 CPU/183 Intel cases with every independent
oracle passing. The two native strict-sign disagreements remain open.
Operation coverage remains 162/226 (64 remaining); existing scene precision,
additional resource contracts and broader desktop acceptance remain open.
Evidence: native-mip-filter, cpu-mip-filter, intel-mip-filter, matrix-mip-filter,
{native,cpu,intel}-sampler-rejections, mip-filter-tests.log and
mip-filter-stage.json under the task-private evaluation directory. Run
test_air_mip_filter.py with BIGSURF_MIP_FILTER_EVIDENCE pointing there.

### Multi-slice 3D textures

Native, CPU and Intel texture resources now honor `depth` for 3D textures,
including depth in level-count calculation, per-mip extent validation,
allocation, uploads and slice strides. 2D textures require depth one. Sixteen
float/half volume cases cover nearest/trilinear sampling across four levels
of a 4x4x8-to-1x1x1 chain, slice-distinct values and clamped volume edges.
Every new output matches native Metal, CPU and Intel exactly. An independent
separable-ramp oracle verifies the interpolation and every source texel;
nearest cases address every depth slice at each level.

All three harnesses reject zero depth, non-3D textures with multiple slices,
and mismatched slice byte counts. Three focused checks pass. The complete
corpus executes 197 CPU/199 Intel cases, all matching independent oracles,
with the two existing native strict-sign disagreements retained. Half-volume
sampling adds one explicit desktop signature: coverage is 163/226, with 63
remaining. Broader resource, scene and joined acceptance requirements stay open.

Evidence: native-volume, cpu-volume, intel-volume, matrix-volume,
{native,cpu,intel}-volume-rejections-v2, volume-tests.log and volume-stage.json
under the task-private evaluation directory. Run test_air_volume.py with
BIGSURF_VOLUME_EVIDENCE pointing there.

### 1D textures and array layers

All three graphics harnesses now support `type: 1d` and `type: 1d-array`, with
an explicit `layers` count for arrays. Allocation, views, layer uploads and
Intel descriptor/NIR array types agree. Eight float/half sampling cases cover
width-eight textures and three distinct array layers, nearest/linear spatial
filters and both clamped edges. Native Metal, CPU and Intel match exact half
outputs; an independent affine oracle verifies all source texels and layer
selection.

Five malformed cases per backend are rejected: zero layers, multiple layers
on a plain texture, non-unit 1D height, wrong layer bytes and extra mip levels.
The [Metal Shading Language Specification](https://developer.apple.com/metal/Metal-Shading-Language-Specification.pdf)
requires level zero for 1D textures; the relevant local extract is
msl-line-spec.txt. Three focused checks pass. Full execution is 205 CPU/207
Intel cases, all matching independent oracles, with the two existing native
strict-sign disagreements retained. The two desktop float sampling signatures
bring operation coverage to 165/226, with 61 remaining.

Evidence: native-line, cpu-line, intel-line, matrix-line,
{native,cpu,intel}-line-rejections, line-tests.log and line-stage.json under the
task-private evaluation directory. Run test_air_line_texture.py with
BIGSURF_LINE_TEXTURE_EVIDENCE pointing there. Scene, additional operation and
joined N3/N4 acceptance requirements remain open.

### Scene regression after resource-contract expansion

All 11 captured scenes were replayed on both current resource-adapter binaries
following 00817ac. Every draw completed; all 22 replay reports and their output
artifact hashes were checked. Solid, both scroll positions, all three animation
frames and 1x text remain exact on CPU and Intel; 2x text is also exact on Intel.
CPU 2x text retains 15 differing bytes, gradient/text retains CPU 2,164 / Intel
2,132 bytes, and transformed coverage retains CPU 106 / Intel 48 bytes. Every
draw output in these five failing backend/scene pairs is byte-identical to its
prior recorded run, so the recent resource changes introduced no new differences
in those outputs.

Shadow final output is exact on both backends, but its intermediate mask retains
67 defined-byte differences on each. The same intermediate discrepancy occurs
in the gradient graph. Shadow acceptance therefore remains failed despite zero
final-frame differences. Overall scene verdicts are 7/11 passing on CPU and
8/11 on Intel, with no failures waived. Broader uncaptured desktop scenarios and
all remaining N3/N4 gates remain required.

Evidence: scenes-after-resource-{cpu,intel}, scenes-after-resource-comparison.json
and scenes-after-resource-verdict.json under the task-private evaluation root.
The reports retain executable, bundle and per-draw artifact hashes.

### Primary half framebuffer fetch and shadow source isolation

Intel framebuffer fetch now selects the primary attachment's RGBA16Float
storage-image format. Four exact fixtures exercise cleared and saved targets,
one/two/five coherent draws, scissor preservation, signed zero, half subnormals
and unclamped values. Native, CPU and Intel match an independent bit-level
permutation oracle. The full corpus executes 209 CPU / 211 Intel cases, all
matching independent oracles, with the two native strict-sign disagreements
retained. Operation coverage remains 165/226 with 61 uncovered keys.

Prefix replay isolates the captured shadow discrepancy before blending:
draw 4 differs in 88 alpha bytes, draw 5 in 67. Switching draw 4's primary
attachment to RGBA16Float yields identical CPU/Intel output, differing from
native in 3,600 alpha pixels and no RGB components. Independently quantizing
each backend's half output reproduces its original BGRA8 output exactly in
the defined rectangle. Both native initial patterns agree there. The sampling cause is isolated in the following evidence; the shadow gate still fails.

Evidence: `native-primary-half-fetch`, `cpu-primary-half-fetch`,
`intel-primary-half-fetch`, `matrix-primary-half-fetch`,
`shadow-prefix-isolation`, `shadow-half-source`, and
`shadow-source-isolation.json` under the N3 evaluation directory.
`analyze_shadow_source.py` verifies probe input/output hashes and regenerates
the diagnostic. Three maintained checks pass with:

```sh
BIGSURF_PRIMARY_HALF_FETCH_EVIDENCE="$PWD/build/n3/evaluation" \
  python3 -I tools/tests/test_air_primary_half_fetch.py -v
```

### Captured shadow filtering cause

Constant-texture probes identify sampled slot 3: replacing it by 0, 128 or
255 removes every half-alpha difference; the same replacements at slot 9
leave all 3,600 differences. A minimal fragment probe uses the captured
perspective `texcoord0A_per` varying, original vertex AIR and slot-3 texture.
The no-perspective variant is rejected by native pipeline validation.

Across all 25,956 defined pixels, native samples are reproduced exactly by
1/256-quantized bilinear weights followed by rounding filtered UNORM color
to 1/16 byte, then half conversion. CPU and Intel samples instead match the
unquantized filtered color model exactly. This scene's weights cannot
distinguish continuous from 1/256 weights. The models differ at 3,772 sampled
alpha pixels. Multiplying each backend's sampled half by half(0.8), with half
rounding, reconstructs its original shadow alpha at every pixel. This explains
the 3,600 half-alpha differences and the previously isolated 88/67 BGRA8
prefix differences. The captured scene gate remains failed pending backend
behavior changes; no comparison tolerance was added.

Evidence is in `shadow-texture-isolation` and `shadow-coordinate-probe-per`.
The latter contains capture variants, bit-preserving UV probes, native initial
patterns, CPU/Intel outputs and a hash manifest. `analyze_shadow_filter.py`
regenerates the models and checks artifact integrity. Two maintained tests pass:

```sh
BIGSURF_SHADOW_FILTER_EVIDENCE="$PWD/build/n3/evaluation" \
  python3 -I tools/tests/test_air_shadow_filter.py -v
```

### Explicit Apple UNORM evaluation profile

`sampling_profile: "apple-g13-2d-unorm4"` selects a shared CPU/Intel NIR
lowering for measured G13 base-level 2D RGBA8/BGRA8 linear-clamp sampling.
Four integer texel fetches recover byte values, accumulate 1/256 weights,
round filtered color to 1/16 byte with upward ties, then normalize and convert
to the AIR result type. A residual-FMA correction makes normalization match
native float32 values on Intel as well as CPU. The default `hardware` profile
uses each backend's sampler. Nearest reads and floating-point textures retain
their paths; unsupported filtered UNORM dimensions/mips/modes are rejected by
the explicit profile. One-texel volumes need no interpolation change.

Two maintained half/float fixtures cover 512 coordinates each, varied RGBA
channels, out-of-range clamp edges and half-weight ties using an integer oracle.
All six independent axis/corner probes (198,144 samples per backend) match
native bit-for-bit. Four unsupported-profile/mode cases fail without output on
each backend. Full validation is 211 CPU / 213 Intel cases, every independent
oracle passing, with only the two existing native strict-sign disagreements.
Four focused tests pass. Operation coverage remains 165/226 (61 remaining).

All 11 scenes execute using the explicit profile. CPU 2x text is now exact
(previously 15 bytes); CPU gradient differs in 2,152 bytes (previously 2,164).
Intel gradient remains 2,132 bytes. Both backends now reproduce shadow draw 4
exactly; draw 5 leaves three differing alpha bytes in the intermediate pass
(previously 67). Final shadow output remains exact. Transform differences remain
CPU 106 / Intel 48 bytes. Both backends pass eight scenes; shadow, gradient and
transform remain failed. Exact comparisons and full N3/N4 gates are unchanged.

Evidence: `native-unorm-profile-v2`, `cpu-unorm-profile-v2`,
`intel-unorm-profile-v2`, `matrix-unorm-profile`,
`unorm-profile-probes-{cpu,intel}-refined`, `{cpu,intel}-unorm-profile-refusals`,
`scenes-unorm-profile-{cpu,intel}`, and `unorm-profile-stage.json`.

```sh
python3 -I userspace/SurfinAir/corpus/portable_ca.py run \
  --bundle BUNDLE --executable EXECUTABLE --output OUTPUT \
  --sampling-profile apple-g13-2d-unorm4
BIGSURF_UNORM_PROFILE_EVIDENCE="$PWD/build/n3/evaluation" \
  python3 -I tools/tests/test_air_unorm_sampling_profile.py -v
```

### Native half source-over blend precision

A controlled sweep covers all 15,361 nonnegative half encodings from zero
through one against all 256 destination bytes (3,932,416 pixels). With fast math disabled, native G13
BGRA8 source-over output matches separate half operations exactly: convert the
destination byte to half, round `1 - source_alpha` to half, round the product
to half, round its sum with the source to half, then convert to UNORM8.
Float32 blending differs at 90,525 alpha pixels; a fused half multiply-add
differs at 45,295. Native/CPU/Intel source-output controls preserve every tested
half encoding. Three further RGB sweeps vary the same source range against all
destination bytes with half alpha 0.1, 0.5 and 0.8. All match the separate-half
model, including alpha: 15,729,664 native pixels across the four sweeps.

Captured draw 5's half-output alpha agrees between native and CPU with either
captured or replayed upstream texture input. The half-blend model explains the
three current intermediate-pass errors, but reconstruction predicts one other
alpha difference at (19,93): 98 versus native 99. Splitting native draw 5 into a
fresh encoder with load-preserved attachments changes zero defined pixels for
both initial patterns. The source/pipeline conversion residual remains; the implemented blend profile
is recorded below. Scene acceptance stays failed.

Evidence: `blend-alpha-sweep`, `blend-color-sweep`,
`shadow-draw5-half`, `shadow-draw5-half-replayed-input`,
`shadow-split-encoder`, `blend-precision-evidence.json`, and
`blend-shadow-reconstruction.json`. The maintained MSL probe and analyzer retain
the exact arithmetic model, source control, rejected models and artifact hashes.
Three focused checks pass:

```sh
python3 -I userspace/SurfinAir/corpus/analyze_blend_precision.py \
  --evaluation build/n3/evaluation
BIGSURF_BLEND_PRECISION_EVIDENCE="$PWD/build/n3/evaluation" \
  python3 -I tools/tests/test_air_blend_precision.py -v
```

### Explicit half source-over evaluation profile (initial strict-mode results)

`blend_profile: "apple-g13-half-source-over"` performs source-over in the
fragment shader using the measured G13 half operations. It clamps source color
and alpha to [0,1] for UNORM8, reads the previous attachment coherently, rounds
destination conversion, complement, product and sum separately to half, then
explicitly rounds to UNORM8. The last step avoids Intel storage-image conversion
errors immediately above the first half-byte boundary. Hardware blending is
turned off for this profile. Intel uses its ordered framebuffer interlock;
CPU uses the existing framebuffer-fetch path. The default remains `hardware`.
Other factors/operations, half-float attachments, multisampling, depth and
dual-source output are outside this profile's contract.

Both implementations reproduce all 15,729,664 native alpha/RGB sweep pixels
exactly. Three exact fixtures cover one/two/five coherent draws, saved targets,
scissor preservation, half subnormals, the first half-byte boundary and source
values from -65504 through 65504. Native clamps the source before blending;
the initial unclamped experiment failed 756 bytes in the separate range probe,
while the corrected path matches it exactly. Four invalid profile/mode cases
are refused without output per backend. Full validation is 214 CPU / 216 Intel
cases with every independent oracle passing; the two native strict-sign
reference disagreements remain. Four focused checks pass. Operation coverage
remains 165/226 (61 uncovered).

All 11 scenes execute with both explicit profiles; eight pass per backend.
Gradient differences fall to CPU 161 / Intel 148 bytes. Shadow's intermediate
pass has one alpha-byte residual at (19,93), 98 versus native 99; its final
output remains exact. Transform differences remain CPU 106 / Intel 48 bytes.
These three scene gates remain failed with exact comparisons.

Evidence: `native-half-blend-profile-v2`, `{cpu,intel}-half-blend-final-v2`,
`half-blend-profile-{cpu,intel}-final-v2`,
`{cpu,intel}-half-blend-refusals-final-v2`,
`scenes-both-profiles-{cpu,intel}-final-v2`, `matrix-half-blend-profile`,
`blend-range-probe`, and `half-blend-profile-stage.json`.

```sh
python3 -I userspace/SurfinAir/corpus/portable_ca.py run \
  --bundle BUNDLE --executable EXECUTABLE --output OUTPUT \
  --sampling-profile apple-g13-2d-unorm4 \
  --blend-profile apple-g13-half-source-over
BIGSURF_HALF_BLEND_PROFILE_EVIDENCE="$PWD/build/n3/evaluation" \
  python3 -I tools/tests/test_air_half_blend_profile.py -v
```

### AIR fast-math-controlled blending and exact shadow replay

AIR `air.compile.fast_math_enable` controls contraction in the explicit
`apple-g13-half-source-over` profile. The frontend retains this module flag;
the profile uses half FMA when enabled and separate half multiply/add otherwise.
Source clamping, coherent destination reads and explicit UNORM8 rounding remain
as established above. The default hardware profile is unchanged.

The same native probe source compiled with and without fast math distinguishes
the modes: each matches its respective model exactly over 15,729,664 alpha/RGB
pixels. Applying the separate model to the fast alpha sweep fails 45,295 pixels,
and conversely for FMA on the strict sweep. CPU and Intel each reproduce both
sets bit-for-bit (31,459,328 blended pixels per backend). Six saved-target
fixtures cover both flags, one/two/five draws, scissor preservation and source
clamping across -65504..65504. Full validation is 217 CPU / 219 Intel cases;
all independent oracles pass, retaining the two native strict-sign disagreements.
Operation coverage remains 165/226, with 61 uncovered keys.

The captured shader has fast math enabled. A 44-destination alpha curve at four
pixels matches FMA exactly; the separate model fails two destinations at
(19,93). Both backends now pass every defined shadow pass and the final frame
exactly. Nine of eleven scenes pass per backend. Gradient differences remain
CPU 30 / Intel 14 bytes; transform differences remain CPU 106 / Intel 48 bytes.
These two scene gates and the broader N3/N4 gates remain open.

Native replay now accepts `initial_snapshot: {file, bytes}` on a fresh,
level-zero 2D BGRA8/RGBA16Float attachment with load preservation. The supplied
file seeds the target without changing its format. Saved BGRA8 reproduces the
original shadow; half snapshots preserve signed zero/subnormal/unclamped bits
outside the scissor. Invalid load/extent records are refused. Default replay
remains byte-identical for both initial patterns.

Evidence: `native-fast-blend`, `{cpu,intel}-fast-blend`,
`{strict,fast}-blend-{cpu,intel}`, `scenes-fast-blend-{cpu,intel}`,
`matrix-fast-blend`, `blend-fast-{alpha,color}-sweep`,
`blend-fast-precision-evidence.json`, `blend-fast-shadow-reconstruction.json`,
`shadow-alpha-curve`, `shadow-saved-draw5`, `native-saved-attachment-checks`,
and `fast-blend-stage.json`. Four blend checks and two saved-attachment checks
pass:

```sh
python3 -I userspace/SurfinAir/corpus/analyze_blend_precision.py \
  --evaluation build/n3/evaluation --fast-math
BIGSURF_FAST_BLEND_EVIDENCE="$PWD/build/n3/evaluation" \
  python3 -I tools/tests/test_air_fast_blend.py -v
BIGSURF_SAVED_ATTACHMENT_EVIDENCE="$PWD/build/n3/evaluation" \
  python3 -I tools/tests/test_air_saved_attachment.py -v
```

### Gradient half-texture rounding isolation

With both measured profiles enabled, gradient draws 12 and 13 match native
exactly. Draw 14 introduces 31 CPU / 16 Intel differing bytes; draw 15 leaves
30 / 14. Disabling blending on draw 14 retains source-output differences
(CPU B20/G8/A28; Intel G8/A32), locating an additional source-side discrepancy.

The captured 256×1 RGBA16Float gradient texture was sampled separately for
all four channels at 33,024 coordinates each. Quantizing interpolation weights
to 1/256 and rounding the exact weighted sum to half with positive midpoint
ties upward matches all 132,096 native samples. Round-to-even differs in
158/189/168/76 samples by channel. This measured texture-filter rounding is
distinct from the AIR arithmetic conversion contract.

The existing four 2×2 half-texture patterns retain a separate unresolved gate:
ties-up reduces their model disagreements from 17/567/55/0 to 0/113/0/0.
The second pattern includes 95 non-midpoint disagreements with ideal RNE;
neither exact weighted sums nor the tested fixed/floating intermediate product
rounding models explain the complete 2D result. No compiler behavior or scene
acceptance changed in this diagnostic stage.

Evidence: `gradient-fast-prefix-analysis.json`, `gradient-source-fast`,
`gradient-half-filter` (native execution, source texture and artifact hashes),
and `filter-weight-validation/half-rounding-analysis.json`. The maintained
analyzer hashes its inputs and losslessly decodes native sample float bits.
Two checks pass, including half midpoint neighbors and reproduction of both
probe reports:

```sh
python3 -I userspace/SurfinAir/corpus/analyze_half_filter.py \
  --probe build/n3/evaluation/gradient-half-filter \
  --output build/n3/evaluation/gradient-half-filter/half-rounding-analysis.json
BIGSURF_HALF_FILTER_EVIDENCE="$PWD/build/n3/evaluation" \
  python3 -I tools/tests/test_air_half_filter_rounding.py -v
```

### Half row/column profile and exact gradient replay

`sampling_profile: "apple-g13-linear"` combines the measured 2D UNORM profile
with base-level linear-clamp RGBA16Float sampling for single rows or columns.
The extension quantizes weights to 1/256, then rounds to nearest half with
midpoint ties away from zero. Negative native sweeps establish the sign rule.
The existing `apple-g13-2d-unorm4` and default hardware profiles remain available;
general 2D half textures continue through the hardware sampler while their
113 unexplained diagnostic samples remain an open precision gate.

CPU and Intel each match 792,576 native sample results exactly: four gradient
channels in positive rows, negative rows and positive columns, plus twelve
boundary ramps covering signed zero, subnormals, neighboring half values,
extreme finite values, cancellation and widely separated exponents. Three
maintained checks verify artifact hashes, sample outputs, scene graphs and
full corpus regression (217 CPU / 219 Intel, all independent oracles passing,
with the same two native strict-sign disagreements).

With `apple-g13-linear` and `apple-g13-half-source-over`, all defined gradient
passes and the final frame are byte-exact on both backends. Ten of eleven
captured scenes pass. Transform remains CPU 106 / Intel 48 differing bytes.
Operation coverage remains 165/226; the remaining semantic, specialization,
resource, scenario and joined N3/N4 requirements stay open.

Evidence: `half-row-stage.json`, `gradient-half-filter{,-negative}-profile`,
`gradient-half-filter-column`, `half-row-boundaries`, `scenes-half-row-{cpu,intel}`,
and `{cpu,intel}-half-row-regression`.

```sh
python3 -I userspace/SurfinAir/corpus/portable_ca.py run \
  --bundle build/n3/evaluation/ca-gradient-graph-bundle \
  --executable build/n2/mesa/src/bigsurf/bigsurf-cpu --output NEW_OUTPUT \
  --sampling-profile apple-g13-linear \
  --blend-profile apple-g13-half-source-over
BIGSURF_HALF_ROW_EVIDENCE="$PWD/build/n3/evaluation" \
  python3 -I tools/tests/test_air_half_row_profile.py -v
```

### Transform interpolation: raster grid and half conversion

Float-bit probes retain the captured vertex AIR, inputs and triangle indices,
and return interpolated x/y without an intervening half conversion. All 8,554
covered pixels agree across native initial patterns. CPU differs from native
at 374 x / 818 y values, with maximum error 0.000720 / 0.000854. Intel differs
at 281 / 747 values, but only by at most 3.58e-7 / 9.54e-7.

Independent barycentric plane models compare unsnapped captured vertex positions
with nearest/floor/ceil grids from 4 to 16 fractional bits. Native and Intel
best match nearest 1/256-pixel positions; CPU best matches unsnapped positions.
The comparison excludes points with minimum barycentric weight below 0.001.
The native best model covers 17,008 components, with maximum error 9.68e-7 and
two half-rounding mismatches. This identifies the dominant CPU input difference;
exact raster arithmetic remains to implement and validate.

Native half-coordinate probes equal round-toward-zero of native float
interpolation at every covered pixel. RNE differs at 182 x / 412 y components.
Repeating native compilation with `-fno-fast-math` leaves both float and half
outputs byte-identical to `-ffast-math`. CPU and Intel half-coordinate probes
instead equal RNE of their respective float probes. Model the measured behavior
at the interpolation boundary; the general AIR FPTrunc RNE contract remains.
The transformed scene still fails (CPU106 / Intel48 bytes), and no gate changes.

`analyze_interpolation.py` reproduces the plane sweep, rounding comparison and
artifact hashes. Three checks validate both native compilation modes, complete
portable execution and the surviving ideal-plane errors. Evidence is in
`transform-float-varyings`, `transform-strict-varyings`, and the earlier
`transform-varying-probe/uv` input probe.

```sh
python3 -I userspace/SurfinAir/corpus/analyze_interpolation.py \
  --evaluation build/n3/evaluation \
  --output build/n3/evaluation/transform-float-varyings/interpolation-analysis.json
BIGSURF_INTERPOLATION_EVIDENCE="$PWD/build/n3/evaluation" \
  python3 -I tools/tests/test_air_interpolation_precision.py -v
```

### Explicit interpolation profile and eleven exact captured scenes

`interpolation_profile: "apple-g13"` models the measured interpolation boundary.
For CPU replay it snaps vertex clip positions through the viewport to the
nearest 1/256-pixel grid before interpolation. Intel already uses this grid.
Both backends change a float-to-half conversion to RTZ only when its source
traces directly through moves/vector assembly to a non-perspective, center
fragment input. Flat inputs, uniform loads and arithmetic results retain RNE.
The default hardware profile preserves the original frontend behavior.

Four maintained `interpolation-profile-{linear,arithmetic,uniform,flat}` fixtures
use literal half encodings to distinguish midpoint rounding, negative values
and subnormal conversion. All match native Metal and independent expectations.
Full corpus validation is 221 CPU / 223 Intel cases, all independent oracles
passing, with the same two native strict-sign discrepancies. The joined operation
matrix remains 165/226 (61 uncovered) across 277 installed desktop functions.

Combining `apple-g13` interpolation, `apple-g13-linear` sampling and
`apple-g13-half-source-over` blending now matches all eleven captured scenes
exactly on both backends, including every defined intermediate pass. This closes
the captured transformed-scene pixel discrepancy. The full N3/N4 specialization,
semantic/resource, broader scenario and joined acceptance gates remain open.

Sensitive probes retain smaller differences: half UV outputs differ in 16 CPU /
2 Intel bytes; half coverage outputs in 14 / 10. Combined UV/fwidth and float-bit
probes also retain differences. These probes are recorded independently from
exact final scene pixels; no tolerance or per-pixel correction was introduced.

Evidence: `interpolation-profile-stage.json`, `native-interpolation`,
`{cpu,intel}-interpolation`, `matrix-interpolation`,
`scenes-interpolation-{cpu,intel}`, and `interpolation-probes-{cpu,intel}`.
Four maintained checks verify literal controls, corpus oracles, every captured
scene graph, artifact hashes and the remaining diagnostic differences:

```sh
python3 -I userspace/SurfinAir/corpus/portable_ca.py run \
  --bundle build/n3/evaluation/ca-v2-transformed-bundle \
  --executable build/n2/mesa/src/bigsurf/bigsurf-cpu --output NEW_OUTPUT \
  --sampling-profile apple-g13-linear \
  --blend-profile apple-g13-half-source-over --interpolation-profile apple-g13
BIGSURF_INTERPOLATION_PROFILE_EVIDENCE="$PWD/build/n3/evaluation" \
  python3 -I tools/tests/test_air_interpolation_profile.py -v
```

### Subgroup vector reductions and shuffle/fill windows

The frontend now maps `air.threads_per_simdgroup` to the runtime NIR subgroup
size, coercing it to the AIR argument type. Previously the three new full-width
fixtures failed at this unmapped input before executing.

Four fixtures cover float2/float3 sums, the i16 subgroup-size query, and half4
shuffle-and-fill-down. Sums use alternating signs, an all-one component and
linear lane indices with exact width-independent normalized expectations.
Shuffle cases use distinct per-lane/component data and filling values, checking
results against independent device-memory lookups for deltas zero, one, last
and full width, both over whole subgroups and four-lane windows. Nonzero output
sentinels make missing writes fail. All cases dispatch complete even-width
groups; inactive-lane behavior remains outside these fixture claims.

The shuffle/window contract follows Apple's
[Metal Shading Language specification](https://developer.apple.com/metal/Metal-Shading-Language-Specification.pdf)
(SIMD-group functions and examples; downloaded 2026-06-04 edition, PDF pages
219 and 224). The maintained cases retain the four observed AIR signatures.

Native Metal and both portable backends match all four fixtures exactly.
Full validation is 225 CPU / 227 Intel, all independent oracles passing with
the same two native strict-sign reference disagreements. Operation coverage
advances from 165 to 169 of 226, leaving 57 uncovered. Three maintained checks
verify outputs, sentinels, distinct payloads, full regression, matrix presence
and provenance. Earlier eleven-scene evidence remains recorded separately.

Evidence: `native-subgroup-vectors-v3`, `{cpu,intel}-subgroup-vectors-v3`,
`matrix-subgroup-vectors-v3`, and `subgroup-vectors-stage.json`. Earlier initial
and v2 directories retain the missing-input failure and pre-sentinel runs.

```sh
BIGSURF_SUBGROUP_VECTOR_EVIDENCE="$PWD/build/n3/evaluation" \
  python3 -I tools/tests/test_air_subgroup_vectors.py -v
```

### Short-vector boundaries and legacy half boolean conversion

`short2-clamp-sweep` crosses every signed 16-bit encoding in both lanes with
eight ordered bound pairs, including full range, mixed signs, zero and equal
endpoint bounds: 1,048,576 component results. `ushort2-min-sweep` covers every
unsigned encoding in both lanes with opposed/permuted partners and six explicit
equality boundary rows: 131,072 results. Both use nonzero output sentinels and
independent integer host oracles.

Two boolean fixtures each cover all 65,536 raw half encodings, including every
NaN encoding, infinities, subnormals and both signed zeros. Only ±0 convert to
false. The ordinary MSL route widens to float before its boolean conversion;
that route therefore receives no credit for the legacy f16 AIR signature.

The direct legacy fixture is explicitly compiler-derived AIR. The same Metal
compiler emits typed LLVM text from `half_bool_intrinsic.metal`; the maintained
`derive_half_bool.py` replaces exactly one widened f32 call with the observed
`air.convert.u.i1.f.f16` call on the original half input. The transform rejects
changed shapes, preserves numeric SSA IDs, and records input/derived/transform
hashes. Metal recompiles this text with the same language/OS target and links
it normally. Native execution matches all half encodings. The final extracted
AIR retains the f16 call; this is a fixture construction, not a change to the
frontend's conversion behavior.

All four cases match native/CPU/Intel and independent expectations. Full corpus
validation is 229 CPU / 231 Intel cases, every independent oracle passing, with
the same two native strict-sign reference disagreements. Three new signatures
are credited: signed short2 clamp, unsigned short2 minimum and half-to-bool.
Coverage is 172/226, leaving 54 gaps. Four checks verify derivation refusal,
provenance, independently recomputed outputs and matrix/full-corpus results.

Evidence: `native-short-bool-v3`, `{cpu,intel}-short-bool-v3`,
`matrix-short-bool`, `short-bool-stage.json`. `half-bool-direct` retains the
successful typed-IR experiment and failed asm/newer-LLVM assembly approaches.
Earlier short/bool directories retain pre-cross-product fixtures.

```sh
BIGSURF_SHORT_BOOL_EVIDENCE="$PWD/build/n3/evaluation" \
  python3 -I tools/tests/test_air_short_bool.py -v
```

## Strict half and fast float three-input maximum

`half-max3-grid` tests every binary16 encoding in each operand position and a
12-value special-value Cartesian grid: 198,336 triples. NaN payloads and zero
signs are normalized explicitly by the fixture. `float-fast-max3-grid` tests
66,048 finite normal/zero triples; fast NaN, infinity and subnormal behavior
remain outside this claim. Native Metal and both portable backends match exact
independent oracles. The maintained check independently orders IEEE integer bits.

The strict half sweep exposed 2,326 incorrect CPU outputs from nested NIR fmax.
Strict fmax3 now classifies NaNs using integer bits and preserves the numeric
operand when paired with a NaN. Fast fmax3 retains its existing lowering.
This follows the Metal specification's `fmax(x, fmax(y, z))` contract.
The half fixture also exercises the observed bitcast and both select paths.

The 231 CPU / 233 Intel corpus checks match every independent oracle; the two
known native strict-sign disagreements remain. All eleven scenes and their
defined intermediate passes remain exact under the explicit Apple profiles.
Coverage is 176/226, leaving 50 keys and the wider N3/N4 gates open.
Evidence: `build/n3/evaluation/{native-max3,cpu-max3-bit,intel-max3-bit,
matrix-max3,max3-stage.json,scenes-max3-bit-cpu-v2,scenes-max3-bit-intel}`.

```sh
BIGSURF_MAX3_EVIDENCE="$PWD/build/n3/evaluation" \
  python3 -I -m unittest discover -s tools/tests -p test_air_max3.py -v
```

## Unsigned 2D texture reads

Three `texture-read-uint-{8,16,32}` fixtures bind RGBA8Uint, RGBA16Uint and
RGBA32Uint textures at slot 3. Each odd-sized 17×11 texture contains distinct
channel payloads and integer boundaries. Four output pixels per texel expose
all 32 bits of each returned channel, including zero extension of narrow
formats. Expected bytes are independently reconstructed from source channel
bytes. All 8,976 output bytes match native Metal, CPU and Intel.

The harnesses now upload these integer formats with their proper byte sizes;
Intel NIR texture descriptors use unsigned integer base types. The existing
AIR unsigned read lowering requires no change. These fixtures emit the
observed `air.read_texture_2d.u.v4i32` signature.

The full corpus has 234 CPU / 236 Intel cases matching independent oracles,
with the same two native strict-sign disagreements. All eleven captured scenes
remain exact on both backends. The matrix credits 177/226 keys, leaving 49
and all broader N3/N4 acceptance requirements open. Evidence:
`build/n3/evaluation/{native,cpu,intel}-uint-texture`, `matrix-uint-texture`,
`scenes-uint-texture-{cpu,intel}` and `uint-texture-stage.json`.

```sh
BIGSURF_UINT_TEXTURE_EVIDENCE="$PWD/build/n3/evaluation" \
  python3 -I -m unittest discover -s tools/tests -p test_air_uint_texture.py -v
```

## Observed pipeline registry and new-contract detection

`pipeline_registry.py` verifies capture artifacts and resolved AIR hashes, then
keys each observed pipeline by stage entry/AIR hashes, resolved constants and
unset indices, vertex layouts/attributes, reflected bindings, samples, depth,
stencil and attachment/blend state. Capture-local IDs, generated function names
and labels do not define identity. Unknown descriptor fields, missing creation
or reflection, unresolved stages and missing artifacts remain explicit failures
or gaps. OS/device/capability-profile changes are reported separately.

Three captures (`ca-readonly-inputs-fixed`, `ca-transforms-scroll-v2`,
`ca-animation-scale`) contain 31 pipeline creations, 11 distinct contracts and
13 distinct specialized stage variants. The later captures add two keys to the
initial nine-key baseline. All eleven are recognized against the combined
registry; this tracks observed contracts without declaring the workload complete.
Specialization stress variants remain a separate denominator.

Evidence: `build/n3/evaluation/pipeline-registry-{base,new,all,verified}`.
Six maintained tests cover identity stability, contract changes, integrity,
profile changes, unresolved gaps and detection of the two real new keys.

```sh
python3 -I userspace/SurfinAir/corpus/pipeline_registry.py \
  --capture build/n3/evaluation/ca-animation-scale \
  --matrix build/n3/evaluation/matrix-uint-texture/matrix.json \
  --corpus build/n3/evaluation/native-uint-texture \
  --baseline build/n3/evaluation/pipeline-registry-verified/registry.json \
  --output build/n3/evaluation/pipeline-registry-next
BIGSURF_PIPELINE_REGISTRY_EVIDENCE="$PWD/build/n3/evaluation" \
  python3 -I -m unittest discover -s tools/tests -p test_air_pipeline_registry.py -v
```

N3.6 still needs the complete operation/variant/pipeline/replay/exclusion join;
this registry supplies its observed pipeline identity and new-key check.

## Pipeline identities joined to actual replay evidence

New portable exports attach each draw's canonical pipeline key and source
contract. Before execution, the runner checks AIR bytes, entry points and
constants against that contract; results retain keys and executed-case hashes.
Legacy bundles remain replayable but do not supply this joined evidence.

`replay_coverage.py` joins the registry, operation matrix, corpus executable
provenance and indexed CPU/Intel scene runs. It checks bundle/spec/output hashes,
executed descriptors, initial attachments and texture inputs, shader identities,
all draw/encoder links and actual defined-pass/final-scene bytes. Missing or
unknown pipelines remain gaps even when every selected scene passes.

Fresh runs of all eleven scenes pass on CPU and Intel. They execute ten of the
eleven registered pipelines and twelve of thirteen specialized stage variants.
The remaining key uses `fixed_vert_lph_gen`: both transform captures created
it but issued no draws with it. It remains uncovered, with no exclusion granted.
A perspective/generic-vertex capture is the next scenario to investigate.

Evidence: `build/n3/evaluation/joined-{cpu,intel}`,
`joined-replay-index.json`, `pipeline-registry-joined`,
`joined-pipeline-coverage-v3`, `replay-join-stage.json`. Five maintained tests
verify the real join and reject unknown keys, missing executions, changed
constants, descriptor drift and altered pixels despite passing report flags.
The report exits nonzero for the undrawn pipeline. Full N3/N4 acceptance also
retains the operation, specialization/runtime-context, scenario/profile and
precision gates.

```sh
python3 -I userspace/SurfinAir/corpus/replay_coverage.py \
  --index build/n3/evaluation/joined-replay-index.json \
  --registry build/n3/evaluation/pipeline-registry-joined/registry.json \
  --matrix build/n3/evaluation/matrix-uint-texture/matrix.json \
  --cpu-results build/n3/evaluation/cpu-uint-texture/results.json \
  --intel-results build/n3/evaluation/intel-uint-texture/results.json \
  --intel-build build/n3/evaluation/intel-joined-build.json \
  --output build/n3/evaluation/joined-pipeline-coverage-next
BIGSURF_REPLAY_COVERAGE_EVIDENCE="$PWD/build/n3/evaluation" \
  python3 -I -m unittest discover -s tools/tests -p test_air_replay_coverage.py -v
```

## Perspective capture and third scalar attachment

The maintained collector adds a twelfth scene: a Y-axis layer rotation beneath
a parent perspective transform (`m34=-1/300`). It draws the previously unused
`fixed_vert_lph_gen` pipeline; its key matches the existing registry. Native
replay matches under both initial attachment patterns.

This pipeline writes BGRA8, RGBA16Float and R32Float attachments. The SDK
identifies captured format 55 as R32Float. Portable export and CPU/Intel now
support `scalar_target` at attachment 2 alongside attachment 1, with independent
write mask, initial bytes, coherent fetch, output and preservation between draws.
Intel storage-image lowering supports both scalar and vector shader interfaces
to the one-channel target. Native fixture support mirrors this resource contract.

Four independent fixtures verify negative/positive scalar writes, coherent
one/three-draw reads, loaded values and disabled writes. All native/CPU/Intel
bytes match. The full 238 CPU/240 Intel corpus passes independent oracles;
the same two native strict-sign disagreements remain. Eleven earlier scenes
still match exactly. Coverage stays 177/226; 49 operation keys remain.

Perspective executes on both portable backends but remains an exact-pixel
failure: red is 119 instead of 120 at (82,26), and 8 instead of 9 at (24,116).
No tolerance or exclusion is applied. All eleven registered pipelines now have
actual draws; the perspective precision failure keeps replay acceptance open.

Evidence: `build/n3/evaluation/ca-perspective`, `perspective-native`,
`perspective-bundle-v2`, `perspective-cpu-v3`, `perspective-intel-v4`,
`{native,cpu,intel}-scalar-target`, `matrix-scalar-target`,
`scenes-scalar-{cpu,intel}`, `pipeline-registry-perspective`,
`scalar-target-stage.json`. Four maintained scalar tests plus five replay-join
checks pass. The perspective regression explicitly retains the failing verdict.

```sh
BIGSURF_SCALAR_TARGET_EVIDENCE="$PWD/build/n3/evaluation" \
  python3 -I -m unittest discover -s tools/tests -p test_air_scalar_target.py -v
```

## Perspective conversion and selection coverage

Eight additional native controls cover perspective interpolation converted
directly to half, multiplied before conversion, selected against uniform or
arithmetic values, and passed through zero/one loop iterations. Inputs exercise
positive/negative half midpoints and a subnormal boundary. Literal half-bit
oracles distinguish truncation toward zero (RTZ) from nearest-even (RNE).
Direct conversion uses RTZ; arithmetic and both loop paths use RNE. Selection
uses RTZ on the varying branch and RNE on the uniform/arithmetic branch.

The explicit `apple-g13` profile now recognizes direct perspective inputs in
addition to direct linear inputs. Hardware-default behavior is unchanged.
Native passes all eight controls. CPU and Intel pass six; the two selected
varying paths retain RNE and fail the required RTZ oracle. They stay ordinary
failing corpus entries. A broader SSA-provenance transformation was rejected:
it increased captured perspective errors from two bytes to 31 on CPU.

The full corpus executes 246 CPU/248 Intel cases: 244/246 match independent
oracles, respectively. Both portable backends retain the two native strict-sign
reference disagreements. All eleven prior scenes and defined passes remain
exact. The perspective scene still has the same two red-byte errors, so N3
acceptance remains false. Coverage remains 177/226 operation keys; the broader
specialization, resource, scenario and joined-report requirements remain.

Evidence: `native-perspective-math-select`, `{cpu,intel}-perspective-direct-final`,
`scenes-perspective-direct-{cpu,intel}`, `perspective-{cpu,intel}-direct-final`,
and `perspective-rounding-stage.json` under `build/n3/evaluation`.
Four maintained evidence checks validate literal outputs, full-corpus failures,
scene results and artifact hashes. Passing those checks verifies the report;
the two selection cases and perspective replay remain failing acceptance gates.

```sh
BIGSURF_PERSPECTIVE_ROUNDING_EVIDENCE="$PWD/build/n3/evaluation" \
  python3 -I -m unittest discover -s tools/tests -p test_air_perspective_rounding.py -v
```

## Component-level float demand through interpolation selections

Two mixed-use native controls isolate why blanket propagation of interpolation
rounding failed: a component consumed by both float arithmetic and half
conversion uses RNE, while a neighboring half-only component still uses RTZ.
The probe chooses the upper half midpoint so RNE and RTZ differ; an initial
lower-midpoint probe was inconclusive because both modes produce the same bit
pattern. The selection version measures the same component-level distinction.

The explicit profile now propagates float demand backwards through moves,
vector construction, selections and phi edges to a fixed point, respecting ALU
source swizzles and collecting demand across loads of each input. A second SSA
mask follows the runtime source of each half conversion: half-only center
inputs use RTZ; uniform/arithmetic/float-demanded inputs use RNE. This also
preserves RNE on the zero-iteration loop path because the source feeds float
arithmetic on another path. Intel uses Mesa's integer RTZ conversion lowering
to keep mixed RTZ/RNE conversions independent. The default hardware profile
stays unchanged. `BIGSURF_INTERPOLATION_NIR` optionally records the lowered
fragment shader for reproducing precision failures.

All ten perspective controls pass native, CPU and Intel literal half-bit
oracles, including both previously failing selections. Full 248 CPU/250 Intel
independent oracles pass; the two native strict-sign reference disagreements
remain. Eleven earlier scenes and defined passes are exact. Perspective still
has the original two red-byte errors. Operation coverage remains 177/226; N3/N4
specialization, resources, scenarios, joined acceptance and precision gaps
remain required.

Evidence: `native-perspective-demand`, `{cpu,intel}-perspective-demand-v3`,
`scenes-perspective-demand-{cpu,intel}-v3`, `perspective-{cpu,intel}-demand-v3`,
`matrix-perspective-demand-v3`, and `perspective-demand-stage.json`. The four
maintained checks in `test_air_perspective_rounding.py` now target this stage;
the earlier stage's failing reports remain retained as historical evidence.

## Half exp, log and log2 normal-result domains

Three sweeps execute the actual `air.exp.f16`, `air.log.f16` and `air.log2.f16`
signatures. Exp covers all 37,378 half encodings in [-9,11], including both
zeros. Log and log2 each cover all 30,720 positive normal half encodings.
The independent oracle uses Decimal at 80-digit precision; exact log2 powers
are evaluated analytically. Results are finite and normal except log/log2's
zero anchor. The comparator requires representable half outputs, checks both
outputs against the independent real-valued oracle, and requires exact zero
and one anchors. The one-binary16-ULP limit follows
[MSL Table 8.3, pages 373–374](https://developer.apple.com/metal/Metal-Shading-Language-Specification.pdf).
This mode applies only to these declared cases; all scene comparisons stay exact.

Half exp previously rounded x*log2(e) to half before exp2; half log rounded
log2(x) before multiplying by ln(2). CPU baseline exceeds one ULP on 3,200 exp
inputs (maximum10.0199ULP) and 3,277 log inputs (maximum1.7926ULP). The Intel
log baseline has the same3,277 failures. Both composite calculations now use
float intermediates and round only the final value to half. Float input
behavior and the existing half log2 lowering are unchanged.

Native and both portable backends pass all98,818 scalar checks. Maximum ULP
errors (exp/log/log2): native0.500302/0.500165/0.505556,
CPU0.500272/0.500326/0.499912, Intel0.500142/0.500068/0.499912.
Outputs need not match native bytes within this accuracy contract. Reports
record `comparison`, `native_bytes_equal`, and the oracle-helper hash separately
from conformance. Initial exp dispatch used incomplete64-thread groups; the
corrected fixture uses gcd(input_count,64), retaining every input.

Full251CPU/253Intel independent oracles pass; two native strict-sign reference
disagreements remain. All11prior scenes and defined passes remain exact;
perspective retains2red-byte differences. Explicit coverage rises to180/226,
with46keys remaining. Broader N3/N4 gates remain required.

Evidence: `native-half-transcendental-v2`, `{cpu,intel}-half-transcendental-v2`,
`scenes-half-transcendental-{cpu,intel}`, `perspective-{cpu,intel}-half-transcendental`,
`matrix-half-transcendental-v2`, `half-transcendental-errors-final.json`, and
`half-transcendental-stage.json`. Five maintained checks cover exhaustive inputs,
accuracy-boundary rejection, actual backend conformance, scene gates and hashes.

```sh
BIGSURF_HALF_TRANSCENDENTAL_EVIDENCE="$PWD/build/n3/evaluation" \
  python3 -I -m unittest discover -s tools/tests -p test_air_half_transcendental.py -v
```

## Optional function constants and conditional buffers

Ten cases cover uint and uchar function constants independently: unset, defined
zero, one, high bit, and maximum value. Both `is_function_constant_defined` and
raw32/raw8 predicate normalization affect observable outputs. Disabled cases
omit buffer0 entirely; enabled cases read distinct u32 values, add the supplied
constant, and exercise wraparound. Unset and defined zero produce different
sentinel ranges, so treating every absent constant as a supplied zero fails.
The generated AIR retains both normalization widths in static initializers.

The native fixture harness now reads the declared constant type and supplies
UInt or UChar values accordingly, rejecting unsupported fixture types. It also
specializes an empty constant set when the function declares optional constants.
The native build first caught a signed index comparison under -Werror; the
corrected index comparison compiles and all ten cases match independent bytes.
Existing AIR specialization and runtime adapters pass without compiler changes.

Full261CPU/263Intel independent oracles pass; the same two native strict-sign
reference disagreements remain. Three operation keys gain explicit evidence:
`air.is_function_constant_defined`,
`air.normalize_function_constant_predicate.i32`, and
`air.normalize_function_constant_predicate.i8`. Coverage is183/226, leaving43.
Compiler binary hashes match the prior eleven exact scenes and the perspective
scene with two red-byte errors. Those scene artifacts are reused with identity
checks. Broader specialization, runtime contexts, resource/scenario profiles and
joined N3/N4 acceptance remain required.

Evidence: `native-optional-constants-v3`, `{cpu,intel}-optional-constants`,
`matrix-optional-constants`, `intel-optional-build.json`, and
`optional-constants-stage.json`. Four maintained checks verify actual optional
bindings and independent bytes, full execution/operation joins, compiler/scene
identity and artifact hashes.

```sh
BIGSURF_OPTIONAL_CONSTANTS_EVIDENCE="$PWD/build/n3/evaluation" \
  python3 -I -m unittest discover -s tools/tests -p test_air_optional_constants.py -v
```

## Private memory copies and lifetime regions

Three shaders exercise actual LLVM memcpy intrinsics and private allocation
lifetimes: a148-byte structure, an unaligned17-byte copy from source+1 to
destination+3, and runtime lengths0..17. Every byte is initialized. Destination
canaries and independent source mutation expose wrong extent, aliasing or stale
storage; permuted reads address all structure members. The prior compiler
rejected all three intrinsics. Specialization now expands surviving nonvolatile
memcpy using LLVM's standard known/unknown-size loop utility before NIR
translation. Volatile copies remain explicitly refused. Both installed
path_stroke_curve_vert_lpf/lph modules compile with NIR validation.

Native Metal completed both fixed-length cases but stalled on the unguarded
runtime-zero case. The host timed out at240seconds while waiting for command
completion; a subsequent known-good native canary passed. An explicit zero guard
makes the native runtime-length fixture pass. CPU and Intel separately execute
the original unguarded AIR, including zero, against the independent byte oracle.
The original source/AIR, timeout, host sample, canary and guarded result are
retained. Further native runs use the guard; this does not assert native
unguarded-zero compatibility.

Full264CPU/266Intel independent oracles pass, retaining the two native strict-sign
reference disagreements. All11prior scenes and defined passes remain exact;
perspective still has its original2red-byte errors. Three keys gain explicit
coverage: llvm.memcpy.p0.p0.i64 and lifetime.start/end.p0. Coverage is186/226,
with40keys remaining. Broader N3/N4 specialization, resources, scenarios,
joined evidence and precision gates remain required.

Evidence: `native-local-memory-v2`, `{cpu,intel}-local-memory-v2`,
`local-memory-cpu-baseline`, `local-memory-cpu-fixed`,
`local-memory-unguarded-intel.bin`, `local-copy-desktop-compile.json`,
`native-local-memory-{canary,guard}`, `scenes-local-memory-{cpu,intel}`,
`perspective-{cpu,intel}-local-memory`, `matrix-local-memory` and
`local-memory-stage.json`. Five checks cover byte semantics, baseline rejection
and native recovery, full execution/desktop compilation, scene gates and hashes.

```sh
BIGSURF_LOCAL_MEMORY_EVIDENCE="$PWD/build/n3/evaluation" \
  python3 -I -m unittest discover -s tools/tests -p test_air_local_memory.py -v
```

## Aggregate return and dynamic lane semantics

`aggregate-flat` and `aggregate-nested` cross all 256 signed-byte encodings
with every vector lane (1,024 invocations each). Independent host oracles check
exact finite quarter-value addition, untouched lanes, signed integer fields,
nested independent transforms and a trailing field. Native Metal, CPU and Intel
match every output byte. The AIR retains by-value helper calls/returns,
insert/extractvalue, dynamic insert/extractelement, sext and fadd; these eight
keys have explicit scoped coverage. The frontend's existing inlining path
handles the calls; this stage changes fixtures, not compiler implementation.

Full CPU/Intel runs contain 266/268 cases with all independent oracles passing;
the two native strict-sign disagreements remain. Compiler/build hashes match
the prior private-memory stage, whose eleven exact scenes and two-byte
perspective discrepancy remain the current scene evidence. Matrix coverage is
194/226 (32 gaps). Evidence: `native-aggregates`, `{cpu,intel}-aggregates`,
`matrix-aggregates`, `aggregate-stage.json`; maintained checks:

```sh
BIGSURF_AGGREGATE_EVIDENCE="$PWD/build/n3/evaluation" \
  python3 -I -m unittest discover -s tools/tests -p test_air_aggregates.py -v
```

Full specialization/runtime, resource/pipeline, desktop scenario and joined
acceptance gates remain required by #105.

## Fast normal-float roots

Four explicit `metal::fast` fixtures cover scalar rsqrt and scalar/float2/float3
sqrt. Each lane traverses 25,654 positive normal float inputs: all 254 exponent
fields crossed with 101 mantissas at stratified boundaries and neighbors. Vector
lanes use different permutations, totaling 179,578 lane evaluations per backend.
Decimal80 oracles apply [MSL table 8.2](https://developer.apple.com/metal/Metal-Shading-Language-Specification.pdf):
two ULP for rsqrt; sqrt propagates that interval through one rounded product.
An explicit comparator confined to these fixtures checks both native and portable
results against the independent oracle. Nearest-float selection checks Decimal
distances around a binary64 seed to avoid midpoint double rounding.

Native/CPU/Intel satisfy every declared bound. Native-byte differences remain
separate report fields. Four maintained checks verify grid/lane coverage,
midpoint rounding, rejection of corrupted outputs and references, execution and
actual AIR operation presence. Full270CPU/272Intel oracles pass; native
strict-sign discrepancies remain. No compiler change was required; hashes
match the prior aggregate/private-memory stages. Matrix198/226 leaves28gaps.

Evidence: `native-fast-roots`, `{cpu,intel}-fast-roots`, `matrix-fast-roots`,
`fast-roots-accuracy.json`, `fast-roots-stage.json`. Reproduce:

```sh
BIGSURF_FAST_ROOT_EVIDENCE="$PWD/build/n3/evaluation" \
  python3 -I -m unittest discover -s tools/tests -p test_air_fast_roots.py -v
```

The explicit scope is positive normal finite inputs. Exceptional/subnormal
inputs and broader N3/N4 acceptance gates remain separate requirements.

## Compute storage-image writes

The native, CPU and Intel harnesses bind a writable RGBA16Float image at slot3
and read it back after dispatch completion. Four fixtures exercise half/float
colors and 16/32-bit coordinates, covering the four installed
`air.write_texture_2d` signatures. Each 17x9 image has 102 written pixels and
51 untouched canary pixels. Exact signed quarter values verify channel order
and storage outside the normalized color range.

CPU binds a Gallium image view, widens the NIR store payload to float32 and sets
`images_used` for llvmpipe. Intel maps the NIR image store to a storage-image
descriptor and inserts upload/write/readback synchronization. The existing AIR
frontend lowering remains unchanged. Both adapters reject missing/wrong
bindings and nonzero mip levels. The current harness supports one base-level
RGBA16Float image; mip chains, other storage formats and read/write aliases
remain required resource work.

Full274CPU/276Intel independent oracles pass, with the two existing native
strict-sign disagreements. Eleven prior scenes and all defined intermediate
passes stay exact on both rebuilt runners; perspective retains its two-byte
difference. Matrix202/226 leaves24gaps. Four maintained checks verify outputs,
refusals, complete runs, AIR signatures and captured-scene regressions.

Evidence: `native-image-writes`, `cpu-image-writes-v3`, `intel-image-writes-v2`,
`matrix-image-writes`, `scenes-image-writes-{cpu,intel}`,
`perspective-{cpu,intel}-image-writes`, `image-write-negatives-{cpu,intel}`,
`image-writes-stage.json`. Earlier v1/v2 diagnostics preserve unsupported
reflection binding, un-folded 16-bit zero LOD, omitted image-use metadata and
the CPU half-format assertion that led to the final adapter. Reproduce:

```sh
BIGSURF_IMAGE_WRITE_EVIDENCE="$PWD/build/n3/evaluation" \
  python3 -I -m unittest discover -s tools/tests -p test_air_image_writes.py -v
```

## Writable mip chains

Five additional fixtures cover a complete RGBA16Float chain: 17x9, 8x4, 4x2, 2x1, 1x1.
Four cases mix runtime mip indices0..4 within the dispatch, with half/float
colors and 16/32-bit coordinates/LOD. A fifth uses constant mip 2. The 196 texel
records are permuted to interleave levels; sparse writes retain per-level
canaries, and constant mip2 preserves every other level. Native/CPU/Intel
match the independent oracle for all 1,568 readback bytes in each case.

`storage_image_lowering.hpp` shares mip selection between CPU and Intel. Each
resource level has its own view; constant LOD selects one view, and runtime
LOD branches to the appropriate view. Upload and readback include every mip.
The original four base-level cases remain exact. A constant LOD outside the
configured chain, missing/wrong bindings, too many levels, or wrong level byte
extents are rejected before execution. Other storage formats, multiple storage
images and read/write aliasing remain resource work.

All 279 CPU and 281 Intel independent oracles pass; two native strict-sign
disagreements remain. Eleven prior scenes and all defined passes remain exact
on both rebuilt runners; perspective retains two differing bytes. Operation
coverage remains 202/226 with 24 gaps: these cases deepen the existing four write
signatures. Evidence: `native-image-mips`, `{cpu,intel}-image-mips`,
`matrix-image-mips`, `image-mip-negatives-{cpu,intel}`,
`scenes-image-mips-{cpu,intel}`, `perspective-{cpu,intel}-image-mips`,
`image-mips-stage.json`. Four maintained checks pass:

```sh
BIGSURF_IMAGE_MIP_EVIDENCE="$PWD/build/n3/evaluation" \
  python3 -I -m unittest discover -s tools/tests -p test_air_image_mips.py -v
```

## Storage formats and explicit rounding

The harness now supports RGBA8Unorm, RGBA16Float and RGBA32Float storage images.
Thirty-six cases cross these formats with half/float values, 16/32-bit
coordinates and native/RTE/RTZ write modes. Inputs cover every UNORM byte value,
clamping, signed zero, half subnormals, normal boundaries, halfway ties, finite
overflow, infinities and broad float exponents. Each image has 768 written
texels and 256 untouched canaries. Independent byte oracles match native, CPU
and Intel exactly.

[MSL section 1.6.7](https://developer.apple.com/metal/Metal-Shading-Language-Specification.pdf)
defines native, RTE and RTZ texture-write modes. The captured Apple M1 Max native
mode truncates float-to-half stores; explicit shader half conversion uses RTE.
The initial oracle used RTE for every half-float store, producing 1,149 half-word
differences on all three backends. The final corpus records native RTZ as a
profile and independently tests explicitly compiled RTE and RTZ libraries.

Those explicit variants exposed a compiler bug: the frontend accepted their
AIR signatures but dropped the requested mode. Both portable backends failed
1,149 half values in the RTE reproducer. Bound storage-format specialization
and explicit half conversion fix it. Mesa integer lowering preserves RTZ
alongside RTE. Unsupported format information is rejected before execution.
The independent maintained oracle uses a sorted table of all finite positive
half encodings for RTZ, separate from the generator's nearest-round-and-adjust
method. Full 315 CPU/317 Intel oracles pass; two native strict-sign differences
remain. Eleven prior scenes and every defined pass remain exact; perspective
retains two byte differences. Operation coverage remains 202/226 with 24 gaps.

Evidence: `native-image-formats-v3`, `{cpu,intel}-image-formats`,
`matrix-image-formats`, `image-rte-baseline-results.json`,
`image-format-negative-{cpu,intel}`, `scenes-image-formats-{cpu,intel}`,
`perspective-{cpu,intel}-image-formats`, `storage-formats-stage.json`. The initial
`native-image-formats` build stopped at a native-helper initialization warning;
`native-image-formats-v2` retains the original oracle discrepancy. Three
maintained checks pass:

```sh
BIGSURF_STORAGE_FORMAT_EVIDENCE="$PWD/build/n3/evaluation" \
  python3 -I -m unittest discover -s tools/tests -p test_air_storage_formats.py -v
```

Multiple storage images, read/write aliasing and remaining formats still need
resource coverage, alongside the other N3/N4 acceptance gates.

## Fast exp/log/log2 accuracy

Three explicit `metal::fast` cases cover 57,152 float inputs. Log/log2 each use
25,654 positive normal values: every exponent crossed with 101 stratified and
boundary mantissas. Exp uses 5,844 inputs over −87 to 88 at 1/32 spacing, plus
near-zero powers and both signed zeros. Outputs stay finite and normal for exp.
Decimal80 oracles enforce [MSL table 8.2](https://developer.apple.com/metal/Metal-Shading-Language-Specification.pdf):
input-dependent ULP bounds for exp, and absolute bounds near one plus ULP bounds
elsewhere for log/log2. The comparator is confined to these named cases and
checks both portable output and native reference against the independent oracle.

Native/CPU/Intel pass all bounds; the largest observed fraction of the allowed
error is 0.836. Byte differences remain separately recorded for all three new
cases on both portable backends. No compiler change was required. Full 318 CPU
and 320 Intel independent oracles pass; two native strict-sign discrepancies
remain. Compiler/build hashes equal the prior storage-format stage, retaining
its eleven exact scenes and two-byte perspective discrepancy. Coverage is
205/226, leaving 21 gaps.

Three new maintained checks cover domain selection, analytic error bounds,
corrupt-output/reference rejection, actual AIR presence and full execution.
The two existing comparison checks also pass. Evidence:
`native-fast-transcendentals`, `{cpu,intel}-fast-transcendentals`,
`matrix-fast-transcendentals`, `fast-transcendentals-accuracy.json`,
`fast-transcendentals-stage.json`. Reproduce:

```sh
BIGSURF_FAST_MATH_EVIDENCE="$PWD/build/n3/evaluation" \
  python3 -I -m unittest discover -s tools/tests -p test_air_fast_transcendentals.py -v
```

These are declared normal-domain grids. Exceptional inputs and remaining
semantic/resource/specialization/pipeline/scenario/joined gates remain required.

## Fast sine and cosine

Two explicit `metal::fast` cases cover 49,392 inputs each within −π to π:
a dense 1/8192 grid over −3 to 3, float neighbors of π/4 and π/2, the largest
selected floats below π, near-zero powers down to the smallest normal float,
and both signed zeros. Decimal80 Taylor series provide independent sin/cos
oracles with MSL table 8.2's absolute-error limit of 2^-13. Native, CPU and
Intel pass all 98,784 evaluations per backend. The largest observed fraction
of the allowed error is 0.282 on Intel; native-byte differences stay recorded.

Maintained checks cross-check oracle samples against independent double-precision
math, verify the trigonometric identity at Decimal precision, and test exact
error-bound acceptance plus rejection one float step outside it. Full 320 CPU
and 322 Intel independent oracles pass; the two native strict-sign differences
remain. Compiler/build hashes match the prior stage, retaining eleven exact
scenes and two perspective byte errors. Coverage is 207/226 with 19 gaps.

Evidence: `native-fast-trig`, `{cpu,intel}-fast-trig`, `matrix-fast-trig`,
`fast-trig-accuracy.json`, `fast-trig-stage.json`. Three new checks and the three
prior fast-math checks pass. Reproduce:

```sh
BIGSURF_FAST_TRIG_EVIDENCE="$PWD/build/n3/evaluation" \
  python3 -I -m unittest discover -s tools/tests -p test_air_fast_trig.py -v
```

Large-angle and exceptional-input behavior remains outside this declared grid;
the broader N3/N4 semantic, resource, specialization and scenario gates remain.

## Strict power semantics

Four new cases cover 425 half and 429 float `pow` pairs, plus 207 positive
`powr` witnesses in scalar and four independently permuted half lanes.
Negative finite bases with integral exponents exposed a frontend bug: the
backend's logarithm-based power returned NaN. Strict power now evaluates the
absolute magnitude, restores odd-integer signs and handles zero, infinity,
NaN and identity cases explicitly. Half arithmetic widens and rounds once;
`fast_pow` retains its separate lowering. A first correction failed four
fractional-exponent cases at negative zero/infinity; requiring an integer
exponent before testing parity fixes those cases.

Finite witnesses use exact powers of two within the normal half range.
Half witnesses compare exactly; float power uses MSL table 8.1's 16-ULP bound.
Special classifications, signed zeros and identities compare exactly, with
NaN payloads ignored. This declares no general half-power accuracy bound.
Native Metal passes all four cases. Full CPU/Intel runs pass 324/326 independent
oracles; the two native strict-sign discrepancies remain. Eleven desktop scenes
and their defined passes remain exact; perspective retains two byte differences.

Evidence: `native-power-semantics`, `{cpu,intel}-power-semantics-v2`,
`matrix-power-semantics`, `scenes-power-cpu`, `scenes-power-intel-v2`,
`perspective-power-cpu`, `perspective-power-intel-v2`,
`power-semantics-stage.json`. Earlier failing runs remain available. The first
Intel scene replay omitted the local ICD selection and exited before rendering;
the recorded passing rerun explicitly selects the pinned Intel ICD.

```sh
BIGSURF_POWER_EVIDENCE="$PWD/build/n3/evaluation" \
  python3 -I -m unittest discover -s tools/tests -p test_air_power_semantics.py -v
```

## Unsigned maximum and integer narrowing

Three native-generated kernels cover unsigned maximum/minimum and 8-/16-bit
stores, with a 32-bit control. Each takes 65,732 uint pairs: every low-16-bit
encoding under varying high bits, plus all 196 pairs of 14 boundary values
around byte/short limits, INT_MAX, the sign bit and UINT_MAX. Selection occurs
before narrowing. The maintained oracle sorts full unsigned inputs, then
extracts the stored bytes independently of the fixture's masks.

All 788,784 output components per backend match exact native/CPU/Intel bytes.
AIR contains llvm.umax.i32 and scalar trunc to i8/i16; llvm.umin is also tested
but is absent from the installed desktop denominator. Coverage reaches212/226,
with14 gaps. All327CPU/329Intel independent oracles pass, retaining two native
strict-sign discrepancies. No compiler change: compiler/build hashes match the
power stage, preserving its eleven exact scenes and two-byte perspective gap.

Evidence: native-integer-narrowing, {cpu,intel}-integer-narrowing,
matrix-integer-narrowing, integer-narrowing-stage.json. Three maintained checks
pass. The initial claim test incorrectly expected umin in the desktop matrix;
it now distinguishes that additional control from inventoried operations.

```sh
BIGSURF_INTEGER_NARROWING_EVIDENCE="$PWD/build/n3/evaluation" \
  python3 -I -m unittest discover -s tools/tests -p test_air_integer_narrowing.py -v
```

## Defined-vector freeze and half division evidence

The current 327CPU/329Intel corpus already executes half division and fully
defined-vector freeze, but their explicit operation claims were missing.
Three new maintained checks reconcile the current outputs with independent
oracles: rational division rounded on the binary16 lattice for20boundary pairs,
and integer quad-neighbor calculations for eight float2/half4 shuffle cases,
including clipped helper lanes. They compare native, CPU and Intel bytes and
verify that the operations occur in each claimed AIR entry. These add scoped
claims for llvm:fdiv and llvm:freeze; coverage is214/226 with12gaps. No compiler,
fixture or output changed. General float division and arbitrary poison/undef
freeze behavior remain outside these claims.

Evidence: matrix-defined-ir, defined-ir-tests.log, defined-ir-stage.json;
current execution remains {cpu,intel}-integer-narrowing and
native-integer-narrowing. Reproduce:

```sh
BIGSURF_DEFINED_IR_EVIDENCE="$PWD/build/n3/evaluation" \
  python3 -I -m unittest discover -s tools/tests -p test_air_defined_ir.py -v
```

The existing perspective half/x/y/fwidth probes were rerun with the current CPU
compiler. At both remaining bad pixels, directly converted half inputs match
native, while fwidth differs. This identifies a diagnostic target, not a cause
or fix. Raw float interpolation and eight half-probe pixels also differ.
Evidence: perspective-inputs-v2/current-input-diagnostic.json and each mode's
cpu-power-current run. The full perspective mismatch remains failed.

## Perspective derivatives across adjacent triangles

Three maintained fragment probes split dfdx/dfdy, explicit half summation and
float summation before final half conversion. At both failing perspective
pixels, CPU and Intel retain the same derivative differences from native.
Changing the sum precision leaves them unchanged. CPU has492dxdy/490sum pixel
differences overall; Intel has484 for each probe. These are diagnostic outputs,
not new accepted scene comparisons.

All18captured triangles were replayed individually with the same shader and
resources, changing only the selected index bytes/count. Native and CPU agree
at all six selected diagnostic pixels when the owning triangle renders alone.
Pairs(0,9) and(14,15) reproduce the full native draw's derivatives; reversing
index order preserves those results. CPU retains its isolated-triangle values.
Thus the probe identifies native cross-triangle derivative behavior, rather
than a simple final-half-sum rounding discrepancy. A compatibility implementation
still needs controls for coverage, helper lanes, overlapping primitives,
scissors and shader control flow; the actual perspective acceptance gate stays
failed at two red bytes.

Evidence: perspective-derivatives-current (native/CPU/Intel),
perspective-triangles-current (18runs), perspective-triangle-pairs-current
(four ordered pairs), perspective-triangle-stage.json. Two maintained checks
verify selected outputs, exact index selection, unchanged portable case state,
source identity and completed CPU draws. The probe source is
perspective_derivative_probe.metal. Reproduce the evidence checks:

```sh
BIGSURF_PERSPECTIVE_TRIANGLES_EVIDENCE="$PWD/build/n3/evaluation" \
  python3 -I -m unittest discover -s tools/tests -p test_air_perspective_triangles.py -v
```

## Primitive identity and original-shader draw boundaries

A native `primitive_id`/quad-shuffle probe directly observes mixed triangle IDs
in the problematic quads. At(82,26) the four lane IDs are15,15,14,14;
at(24,116) they are0,9,0,0. Both saved initial patterns agree. Apple's
[GPU Family7 presentation](https://developer.apple.com/videos/play/tech-talks/10858/)
documents primitive ID as identifying the input primitive; the observed
cross-primitive quad composition is our measured M1Max result.

The original captured fragment shader was then replayed unchanged, splitting
its54indices into18consecutive three-index draws in the same encoder. Native
output matches both current CPU and Intel byte-for-byte for both initial-image
patterns. It differs from the original grouped native reference only at the
same two red bytes: (82,26)120→119 and(24,116)9→8. The maintained checks verify
exact index concatenation, preserved draw state and the entire output images.
This connects the diagnostic quad behavior to the actual scene discrepancy.
The original grouped draw remains the acceptance target; split-draw output is
an explanatory control, not a replacement reference or tolerance.

Four perspective-triangle checks now pass. Evidence:
perspective-primitive-identity, perspective-split-draw,
perspective-primitive-stage.json, perspective-primitive-tests.log. Sources:
perspective_primitive_probe.metal and private preparation/split scripts recorded
in the stage hashes. No compiler or accepted corpus case changed.

## Experimental CPU cross-primitive quad profile

The first all-visible-pixels model fixed the original two perspective bytes but
introduced one at(163,101),31→32. Native three-triangle controls show that
pairing is local to each screen quad and can depend on primitive order. Global
edge pairing contradicts420observed pixels. A per-quad rule—pair the earliest
available covered triangles sharing an edge, with no overlapping coverage—
explains all1006mixed-primitive pixels in the capture without contradiction:
258paired groups and2784single groups. Native helpers use the first covered
lane's primitive for absent lanes. These are measured controls for this capture;
winding, duplicate vertices, nonindexed geometry, clipping, discard and broader
scenarios still need evaluation.

The CPU harness accepts `quad_profile: "apple-g13-experimental"` in an explicit
case. A separate shader captures interpolated inputs and all four helper-lane
values, primitive IDs and atomic coverage counts. After completion, a host
resolver assigns per-quad groups. The original fragment shader reads those
inputs, preserving each group's helper selection. CPU system-input adaptation
now handles newly introduced window-position and primitive-ID loads as Gallium
varyings. Native framebuffer references and shader arithmetic are unchanged.

The focused original grouped perspective draw now matches the entire native
primary image exactly under both saved reference patterns. Default execution
passes327CPU independent oracles, retaining two native strict-sign discrepancies;
eleven default desktop scenes remain exact. Four maintained checks validate
native topology evidence, the focused full image, default regressions and four
refusals: unknown profile, incomplete triangles, overlapping coverage and a
memory-writing fragment. The latter initially bypassed a stale metadata check;
refreshing NIR information before admission fixes that refusal. Earlier API,
variable-registration, driver-location and system-input setup failures remain
in the private build/run logs.

This is an opt-in offline CPU experiment. Intel explicitly refuses the switch
until its implementation exists; all329default Intel oracles pass. Capture uses three header words and16words per
input varying per padded pixel, plus an extra draw and synchronization; cache
ABI and performance work remain. Overlap requires layered capture, and original
shader side effects require a separately established contract. This experiment
does not close the default grouped perspective gate or broader N3/N4 acceptance.

Evidence: quad-profile-probe/perspective-v11.bin, quad-profile-negatives-v11,
cpu-quad-profile-default-v11, scenes-quad-profile-default-v11,
perspective-primitive-coverage, quad-topology-check.json, quad-profile-stage.json.
Reproduce the maintained checks:

```sh
BIGSURF_QUAD_PROFILE_EVIDENCE="$PWD/build/n3/evaluation" \
  python3 -I -m unittest discover -s tools/tests -p test_air_quad_profile.py -v
```


## N3 experimental Intel quad capture

The Intel adapter now accepts `quad_profile: "apple-g13-experimental"` using
an attachmentless Vulkan capture pass, host-coherent storage, a completion
fence, the shared per-quad resolver, and the original fragment shader. The
capture pass uses the original vertex inputs, indices, viewport and scissor.
Host-write barriers publish resolved groups before the final draw. Fragment
stores and primitive-ID support are required; the profile remains opt-in.

The complete primary image matches the original grouped native perspective
frame exactly under both saved reference patterns. All329default Intel cases
match independent oracles, with the same two native strict-sign disagreements;
eleven default desktop scenes remain exact. Unknown profiles, incomplete
triangles, overlap and memory-writing fragments exit2without output. The first
overlap run exposed a live main pipeline during exception teardown, triggering
a Mesa cache assertion. Resolving capture before creating the main pipeline
fixes this path. Failed evidence is retained in quad-profile-intel-negatives.

Seven maintained checks pass, including prior CPU-stage evidence and three new
Intel checks for exact pixels, clean refusals and shared executable/build
provenance. Evidence: intel-quad-capture-stage.json, quad-profile-intel-v2,
quad-profile-intel-negatives-v2, intel-quad-capture-default-v2,
scenes-intel-quad-capture-default-v2, intel-quad-capture-tests.log.
Run with BIGSURF_QUAD_PROFILE_EVIDENCE as above and unittest pattern
`test_air*quad_profile.py`. The historical Intel-rejection check retains its
original pre-implementation evidence.

Broader indexed/nonindexed/winding/clipping/scissor/discard grouping controls,
layered overlap, side effects, cache ABI and performance remain required before
default adoption. N3's12operation gaps and specialization, resource, pipeline,
desktop-workload and joined-report gates remain open.


## N3 quad order, scissor and winding controls

Five native triangle-order/subset derivative controls now match full primary
images on CPU and Intel with the experimental profile. Eight further native
controls cover full geometry, odd left/top scissors, small odd/even scissors,
a bottom quad, reversed winding and reversed winding with a small scissor.
All eight Intel derivative images match native exactly. Reversal swaps the
second/third indices of each of18triangles; captured shader/resources stay fixed.

CPU matches four small-scissor controls. Full and reversed draws retain21pixel
derivative differences, odd-left17and odd-top21. Twenty of the21full-draw
mismatches share quads with eight previously measured half-input differences;
(23,116) remains uncorrelated and needs helper/interpolation diagnosis. These
are retained failures, separate from the exact final-color perspective image.

Three maintained checks verify actual complete images, capture/case scissor
identity, index reversal and the remaining CPU discrepancy. Evidence:
quad-controls-stage.json, quad-order-controls, quad-order-controls-intel,
quad-raster-controls-v2, quad-raster-input-correlation.json,
quad-controls-tests-v2.log. Run test_air_quad_controls.py with
BIGSURF_QUAD_PROFILE_EVIDENCE. Initial runner-relative symlink paths failed on
Intel; resolving the asset root fixes the rerun. An initial reverse-index
preparation tried to reverse trailing buffer bytes; v2 reverses only the54used
indices. Both failed logs are retained. The first correlation assertion caught
one unmatched CPU pixel; the final report explicitly keeps it open.

Remaining controls include clip planes, nonindexed/duplicate vertices,
discard/control flow, overlap and side effects; default adoption and the full
N3/N4 gates remain open. No compiler change in this evaluation stage.


## N3 duplicate vertices, nonindexed geometry and clip planes

Expanded54indices into54independent48-byte vertex records, preserving original
vertex attributes, and replayed both sequential-indexed and nonindexed draws.
Their native derivative images are identical; Intel matches both exactly.
CPU retains12interpolation-related pixels in each. The native replay adapter
already supports nonindexed draws; no compiler or runner-source change needed.

Near/far clipping controls change only the projection matrix's z row:
z=.25*x_clip+.125*w_clip and z=.25*x_clip+w_clip. Both retain inside/outside
vertices and visible geometry. Intel derivative differences are294/373pixels;
CPU487/545. These failures remain required work.

Native primitive-ID probes reveal changed cross-primitive grouping at495near/
525far pixels. Excluding every clipped primitive explains the near case but
contradicts180far pixels. Requiring both original shared-edge vertices to
survive the clip volume explains all native groupings in both controls. A
triangle with a clipped third vertex can still merge across its surviving edge.
The capture path needs vertex clip information to implement this measured rule;
clipped interpolation precision still requires separate validation afterward.

Three checks pass for exact duplicate/nonindexed images, input/capture identity,
observed surviving edges, rejected whole-primitive model and retained clipping
failures. Evidence: quad-geometry-stage.json, quad-geometry-controls,
quad-clipped-identity, quad-clipped-group-model.json, quad-clipped-edge-model.json,
quad-geometry-tests.log; test_air_quad_geometry.py uses
BIGSURF_QUAD_PROFILE_EVIDENCE. N3/N4 and default adoption remain open.


## N3 vertex clip capture and surviving-edge resolution

Both offline adapters now clone the capture vertex shader and record original
clip-volume membership by vertex ID. Atomic OR handles repeated indexed vertex
invocations. The host resolver merges exactly two shared vertices only when
both were captured inside the clip volume. Intel enables vertex-pipeline stores
and waits for vertex plus fragment writes; CPU switches to the capture vertex
state for the extra draw, then restores its original state. The final draw's
vertex shader is unchanged. Capture adds one32-bit word per indexed vertex
through the maximum referenced index.

Near/far derivative mismatches fall from294/373to115/154on Intel and487/545to
351/421on CPU. Duplicated/nonindexed controls remain exact on Intel; CPU retains
its12pixels. Broader clipping remains open: direct half-input probes already
differ at120/141Intel pixels. Most derivative errors share those quads, but7near
and6far pixels remain uncorrelated. These need helper/interpolation diagnosis.
Original references and comparison tolerances are unchanged.

Evidence: quad-clip-capture-stage.json, quad-profile-{cpu,intel}-clip-v2,
{cpu,intel}-quad-clip-default-v2, scenes-{cpu,intel}-quad-clip-default-v2,
quad-profile-{cpu,intel}-clip-v2-negatives, quad-geometry-controls/*/{cpu,intel}-clip-v2,
quad-raster-controls-v2/*/{cpu,intel}-clip-v2, quad-clipped-inputs,
quad-clipped-input-correlation.json. Maintained checks in
test_air_quad_clip_capture.py use BIGSURF_QUAD_PROFILE_EVIDENCE.

Final builds pass327CPU/329Intel independent oracles,11default scenes/backend,
original grouped primary frame, all four refusals/backend and unchanged eight
raster controls/backend. The same two native strict-sign discrepancies remain.
Five maintained checks pass, including executable/build provenance and explicit
counts for the remaining clipped-image errors.


## N3 discard, select and divergent-loop controls

Five maintained MSL probes use the original captured vertex shader/resources:
derivatives before position-based discard, a varying-based select, a per-lane
loop before derivatives, varying-based discard, and position-based select.
Both selects match native exactly on Intel. Current Intel differences in that
order are294,0,153,480,0pixels; CPU301,21,207,487,22. These are open semantic
failures, with complete output images and native references retained.

Splitting the native54indices into18draws changes0,484,485,0,484pixels. Thus both
discard controls behave as separate triangles, while position input alone does
not prevent merging. Ordinary Intel execution matches the first discard probe.
A candidate disabling merges for every shader with uses_discard fixed that
probe but regressed the original perspective frame by its former2bytes.
Constant/copy propagation and dead-control-flow simplification of a cloned
admission shader did not resolve the regression. Both candidates were removed;
compiler source is unchanged from3867ff4. A correct rule needs to account for
active shader paths/derivative behavior rather than the presence of a discard
instruction. Divergent-loop helper execution remains a separate investigation.

Restored CPU/Intel executables match the original grouped primary image under
both saved native patterns. Intel binary hash matches the prior fully validated
clip-capture build; CPU was rebuilt from the same restored sources and ran the
focused frame/five controls. No new full-corpus run is claimed for this stage.
Three maintained checks pass for exact selects, split-draw/index/AIR identity,
retained failures and the rejected candidate's regression. Initial split-v3
used the old library for newly added entries and failed; split-v4 uses the
matching library for all five. Initial test import had an escaped-newline error;
quad-flow-tests-v2.log is the successful result.

Evidence: quad-flow-stage.json, quad-flow-controls-v3, quad-flow-split-v4,
quad-flow-default-controls-intel, quad-flow-tests-v2.log. Candidate outputs and
NIR dump remain under quad-flow-controls. Source: perspective_quad_flow_probe.metal;
test_air_quad_flow.py uses BIGSURF_QUAD_PROFILE_EVIDENCE. All N3/N4 remaining
gates retain their original scope.


## N3 runtime-disabled discard isolation

Two additional maintained probes load a runtime uniform from buffer13. One
computes derivatives before a conditional discard; the other puts derivatives
in the alternative branch. With enable0and1, all four native images equal
18separate triangle draws. Both enable0images differ from the ordinary grouped
native derivative image at484pixels. Actual pixel discards and runtime branch
selection therefore cannot alone determine the profile's merge admission.

Current CPU differences are491,487,491,8and Intel484,480,484,0pixels in order
uniform_discard0/1,uniform_branch0/1. A stronger cloned-NIR admission experiment
added if optimization and phi removal to copy/constant propagation, deadCF and
DCE. It still classified the original shader as nonmerging and regressed its
frame2bytes. The patch is retained as rejected evidence; compiler source was
restored. Both executables match the previous stage's restored hashes.

Three checks pass for identical shader/case inputs except the uniform bytes,
full native split equivalence, retained portable failures and rejected original
frame. Initial buffer15collided with CPU reserved constant slots14/15; the final
buffer13fixtures run on both backends. Evidence: quad-uniform-discard-stage.json,
quad-uniform-discard-v2, quad-uniform-discard-split-v2,
quad-uniform-discard-tests.log; test_air_quad_uniform_discard.py uses
BIGSURF_QUAD_PROFILE_EVIDENCE. Discard admission needs a better compile-time
explanation; this stage rules out a runtime-any-discard switch. N3/N4 remain open.


## Loop value rounding isolation

The native loop and fixed predication probes produce identical value and
derivative images. Saved Intel value outputs differ at169 pixels, entirely
in x; CPU has the same169 x errors plus8 y errors. Counts and alpha agree.
Every Intel x mismatch is smaller in magnitude than native. AIR explicitly
widens only h.x to float to calculate the iteration count.

A rejected demand-propagation candidate traversed half/float casts while
excluding adapter-widened half derivatives. CPU predicated values improved
from177 to11 differing pixels (3x/8y), but loop values regressed to400
(3x/398y). Derivative errors decreased from207 to60 for the loop and174 to26
for predication. The original focused frame remained byte-identical. The
candidate was removed: the loop-dependent y regression prevents adoption.
The next correction needs component-accurate conversion demand through loop
SSA; these results do not establish that all loop errors are rounding errors.

Evidence: `quad-loop-controls`, `quad-loop-channel-analysis.json`,
`quad-loop-demand-rejected.patch`, `quad-loop-demand-original.bin`.
Three checks in `test_air_quad_loop.py` recompute channel differences and
native equivalence with `BIGSURF_QUAD_PROFILE_EVIDENCE` set to the evidence
root. No new native, Intel or Surface execution was performed in this isolation.


## Arithmetic versus interface conversion demand

The rejected loop candidate followed render-target widening through the loop's
zero-iteration phi path, treating half y as requiring float interpolation.
The profile now keeps arithmetic demand separate from interface demand. Both
follow component-preserving moves, vectors, selections and phis; only arithmetic
demand crosses half/float casts. Output/derivative adapter widening consequently
preserves the original half-input rounding.

CPU loop and predicated value outputs now agree byte-for-byte, with3x/8y
mismatches each (11pixels instead of177). Loop derivatives improve207→60 and
predicated derivatives174→26. All327 independent CPU oracles pass, the two
native strict-sign disagreements remain, all11 saved desktop scenes are exact,
and the original focused frame is unchanged. Intel execution of this change
and remaining numerical errors still require evaluation.

Evidence: `quad-loop-arithmetic-stage.json`, `quad-loop-controls/cpu-arithmetic-v1-results.json`,
`cpu-quad-arithmetic-v1`, `scenes-cpu-quad-arithmetic-v1`,
`quad-arithmetic-original.bin`; four focused checks pass in
`test_air_quad_loop.py`. The profile remains opt-in.


### Intel conversion-demand validation

With the same arithmetic/interface demand change, all four Intel loop/value/
predication probes match the saved native images exactly. The329 Intel
independent-oracle cases pass (including two SPIR-V baselines), retaining only
the two known native strict-sign disagreements; all11 saved scenes and the
original focused frame remain exact. CPU residuals remain60/11/11/26pixels
for loop/loop-value/predicated-value/predicated-derivative. Broader clipping,
discard admission, resource and N3/N4 acceptance requirements remain open.

Evidence: `quad-intel-arithmetic-v1`, `intel-quad-arithmetic-v1`,
`scenes-intel-quad-arithmetic-v1`, `quad-loop-controls/intel-arithmetic-v1-results.json`.
Five loop checks include native bytes and Intel executable provenance.


## Canonical twelve-scene coverage join

Re-exported bundles from the single perspective capture now have fresh CPU and
Intel executions using the current interpolation implementation. Eleven scenes
are exact on both backends; default perspective retains two differing bytes.
The join validates24 scene/backend rows, credits10/11 pipeline keys and37/39
observed draws per backend, and retains the two perspective draws as uncredited.
Input identity and legacy packaging gaps are resolved for this capture set.

This run exposed list aliasing in the verifier's draw accumulator: it appended
execution identities into registry observations. Separate lists now preserve
the registry unchanged. The historical multi-capture report consequently
credits37/96 draws, with59 missing, replacing the incorrect51/96 count. Pixel
verdicts are unchanged. Tests cover registry immutability, valid observed draw
keys and the canonical join's remaining perspective gap.

Evidence: `checkpoint-{cpu,intel}-arithmetic`, `joined-checkpoint-arithmetic-v2`,
`observed-draw-join-corrected.json`, `canonical-join-tests-v2.log`.


## Fast atan2, pow and powr

Five semantic cases cover scalar atan2, scalar/vector3 pow and scalar/vector4
powr. Atan2 uses1444 finite nonzero input pairs across all quadrants, scale
ratios and the tan(pi/8) reduction boundary. Powers use1221 positive-base,
quarter-step-exponent pairs, with independently permuted vector lanes. The
Decimal80 oracle propagates the component error bounds specified by
[MSL table8.2](https://developer.apple.com/metal/Metal-Shading-Language-Specification.pdf):
division/atan and rounded pi correction for atan2; log2, rounded multiplication
and exp2 for powers. Exceptional inputs and general half-power accuracy remain
outside these declared grids.

Mesa's generic atan2 failed384 of the initial784 inputs on both CPU and Intel;
native passed. The fast f32 lowering now reduces to |t|<=tan(pi/8) and evaluates
a degree21 alternating series with fused Horner steps before restoring the
quadrant. All1444 expanded inputs pass on all three paths. Other widths and
strict atan2 retain their existing lowering. Four power cases pass unchanged.

Full332CPU/334Intel independent oracles pass, retaining the two native strict-sign
disagreements. Eleven saved scenes/backend remain exact; default perspective
retains2bytes/backend. Coverage is219/226 operation keys, with seven null-texture
and imageblock gaps. Three tests cover oracle construction, rejection boundaries,
actual output bytes, operation claims and backend/helper provenance.

Evidence: `fast-binary-stage.json`, `native-fast-binary-v3`,
`{cpu,intel}-fast-binary-v2`, `matrix-fast-binary-v2`. Initial failed oracles and
pre-fix executions remain recorded separately. Reproduce focused checks with
`BIGSURF_FAST_BINARY_EVIDENCE` pointing at the evidence root and
`python3 -I -m unittest discover -s tools/tests -p test_air_fast_binary.py -v`.


## Explicit null texture identities

Default Metal2D/3D texture constructors emit `air.get_null_texture_2d/3d`;
the matching `is_null_texture` predicates survive into AIR. The frontend now
records these as explicit null descriptor identities, without allocating a
texture slot or treating the returned value as a device address. Two64-lane
fixtures store dimension-specific canaries selected by the null predicate and
match native/CPU/Intel exactly.

Null texture accesses are refused before descriptor emission. Runtime queries
on texture arguments remain refused until binding-presence information is
available; dynamic null/non-null handle selection also remains resource work.
The operation claims cover explicit construction/predicate behavior only.
Two negative fixtures verify exit2, specific diagnostics and no output on both
backends. Their maintained source is `tools/tests/fixtures/null_texture_refusals.metal`.

All334CPU/336Intel independent oracles pass; native strict-sign discrepancies
remain. Twelve scenes/backend retain eleven exact results and two perspective
byte differences. Coverage221/226 leaves five imageblock keys without semantic
cases. Three checks pass with `BIGSURF_NULL_TEXTURE_EVIDENCE` and
`test_air_null_textures.py`. Evidence: `null-texture-stage.json`,
`native-null-textures`, `{cpu,intel}-null-textures`, `matrix-null-textures`,
`checkpoint-{cpu,intel}-null-textures`, `null-texture-negatives`.


## Explicit compute imageblock roundtrip

The installed `compute_clear` AIR uses explicit8-byte pixels, address-space4
pointers and an imageblock barrier before export. The native compute API accepts
imageblock dimensions independently of tile render pipelines. A maintained
fixture initializes half4 pixels, barriers, then reads the xor63 neighbor into
a float4 output.8x8,16x4 and4x16 shapes each execute two64-thread workgroups;
all1536components/backend match independent expected bytes.

The standalone frontend allocates explicit compute imageblock storage in NIR
workgroup memory using metadata pixel stride and supplied geometry. Only
pixel-rate/sample-zero pointers are accepted. Missing, zero and oversized
geometry refuse with exit2 and no output on CPU/Intel. Implicit imageblock
load/store and half/float texture exports remain unsupported.

All337CPU/339Intel independent oracles pass; the two native strict-sign
comparisons remain open. Twelve scenes/backend retain eleven exact images
and two perspective byte differences. Coverage222/226 leaves four imageblock
operations unclaimed. Three checks pass in `test_air_imageblock_roundtrip.py`
with `BIGSURF_IMAGEBLOCK_EVIDENCE` set. Evidence:
`imageblock-roundtrip-stage.json`, `native-imageblock-roundtrip`,
`{cpu,intel}-imageblock-roundtrip`, `matrix-imageblock-roundtrip`,
`checkpoint-{cpu,intel}-imageblock`, `imageblock-negatives-{cpu,intel}`.


## Explicit imageblock slice export

Six half4/float4 cases export a second struct field from 8x8, 16x4 and 4x16
blocks, with two workgroups, partial rectangles and RGBA32Float destination
canaries. Native, CPU and Intel agree exactly. Metadata pixel strides are
16/32 bytes, distinct from the selected field widths of 8/16 bytes.

The initial ABI probe incorrectly suggested that a nonzero reference pixel
would offset the copied region. Native execution disproved that assumption.
Apple's [imageblock talk](https://developer.apple.com/videos/play/tech-talks/603/)
explains that any pixel reference identifies the slice. The copy begins at
imageblock origin zero; only the field offset is retained. Initial failed
expectations remain under `native-imageblock-export`; corrected independent
oracles and native results are under `native-imageblock-export-v2`.

All343 CPU/345 Intel independent oracles pass. The two native strict-sign
disagreements remain. Both backends retain eleven exact saved scenes and the
two-byte perspective difference. Explicit operation coverage is224/226;
implicit imageblock load/store remain without semantic cases. The admitted
export signatures are explicit-sized ushort-coordinate half4/float4 writes,
pixel-rate, sample-zero, writable2D. Unsized and other variants, format
boundaries, implicit attachment integration and performance remain open.

Three checks pass in `test_air_imageblock_export.py` with
`BIGSURF_IMAGEBLOCK_EXPORT_EVIDENCE` set. Evidence: `imageblock-export-stage.json`,
`{cpu,intel}-imageblock-export-v2`, `matrix-imageblock-export`,
`checkpoint-{cpu,intel}-imageblock-export`, `imageblock-export-contract`.


## Native implicit imageblock tile reference

`tools/tests/fixtures/implicit_imageblock_tile.metal` emits the observed
`air.load.implicit_imageblock.v4f16` and
`air.store.implicit_imageblock.v4f16` signatures for attachment0. The companion
`implicit_imageblock_native.m` runs it as a tile pipeline over a32x32
RGBA16Float attachment with four16x16tiles, loading existing pixel values and
storing the result. Both one and two dispatches within one render pass match
4096-component independent half-float expectations exactly. The second run
checks persistence between dispatches. Native pipeline imageblock sample length
is8bytes. Two checks pass in `test_air_implicit_tile_reference.py` with
`BIGSURF_IMPLICIT_TILE_EVIDENCE` pointing to `implicit-imageblock-contract`.

CPU/Intel attachment-backed tile execution remains to implement; these native
results add no joined operation coverage. The emulation needs attachment
load/store lifecycle and per-tile coordinates, with cross-invocation barriers,
partial tiles, multiple attachments, formats/MSAA and preceding draws still to
evaluate. Evidence and reproduction instructions are in
`build/n3/evaluation/implicit-imageblock-contract/{README.md,provenance.json}`.


## CPU/Intel implicit tile attachment emulation

The native tile reference is now part of the main corpus (`implicit-tile-1`
and `implicit-tile-2`). Both CPU and Intel match all4096half components of
each native output and independent oracle. The frontend admits the observed
implicit half4 attachment0 metadata only with an RGBA16Float backing image.
It maps local tile coordinates through2D workgroup position and uses coherent
image loads/stores. The adapters preserve the image across dispatches and
insert image memory barriers between them. Native execution retains the tile
render pass with load/store attachment actions.

Five negative cases/backend reject missing tile configuration, unsupported
format, partial geometry, zero passes and mismatched group dimensions, all
with exit2 and no output.345CPU/347Intel independent oracles pass; the two
native strict-sign disagreements remain. Twelve scenes/backend retain eleven
exact images and the two-byte perspective difference.

Both remaining observed imageblock operation keys now have explicit execution
cases. This is bounded semantic coverage, with format/MSAA, multiple attachment,
partial tile, cross-invocation synchronization, render-to-tile integration,
performance and the full specialization/workload gates still open.

Evidence: `implicit-tile-stage.json`, `native-implicit-tile`,
`{cpu,intel}-implicit-tile`, `checkpoint-{cpu,intel}-implicit-tile`,
`matrix-implicit-tile`, `implicit-imageblock-contract/negatives-{cpu,intel}`.
Use `BIGSURF_IMPLICIT_TILE_ROOT` with `test_air_implicit_tile.py`.


## Cross-SIMD implicit imageblock barriers

`implicit-tile-exchange-1/2` adds a tile-wide opposite-pixel permutation after
the channel transform. A publish barrier separates initial writes from remote
reads, and a read-completion barrier separates those reads from final writes.
The16x16 permutation maps local thread i to255-i, crossing the native/Intel
SIMD groups. Four tiles and one/two successive dispatches match all4096half
components exactly on native Metal, CPU and Intel. A separate closed-form
oracle for the double transform checks the rotated additions after spatial
reversal cancels, independently of the corpus's whole-image simulation.

Both imageblock barriers survive AIR with flag8. Three checks pass in
`test_air_implicit_exchange.py` with `BIGSURF_IMPLICIT_EXCHANGE_ROOT`.
All347CPU/349Intel independent oracles pass; the two native strict-sign
disagreements remain. Compiler executable/build hashes match the preceding
implicit-tile stage, so its twelve-scene results remain the current graphics
regression evidence; no redundant compiler rebuild or scene rerun was done.
Operation-key coverage stays226/226. Broader synchronization,formats/MSAA,
partial tiles,draw integration,performance and fullN3/N4 gates remain open.
Evidence: `implicit-exchange-stage.json`, `native-implicit-exchange`,
`{cpu,intel}-implicit-exchange`, `implicit-exchange-tests.log`.


## Compile-only resource-profile plumbing

The census compiler now accepts an explicit resource-profile JSON argument
after function constants. Fourteen real compiler invocations verify legacy
compilation, explicit pixels, implicit tiles and slice exports, plus missing/
incompatible/malformed settings. The sweep associates profiles with exact AIR
hashes and entry names, includes resource settings in target identity, records
the supplied basis and hashes the profile file. Unknown/duplicate/unattributed
records are rejected. A controlled compiler subprocess verifies end-to-end
argument transport; changed geometry produces a distinct target key.

Four checks pass in `test_air_compile_profiles.py` with
`BIGSURF_COMPILE_PROFILE_RESULTS` pointing to
`compile-resource-profiles/results.json`. No installed-shader geometry was
invented, no full specialization sweep was credited, and no GPU submissions
were needed for this compile-only change. The final specialization/resource
evaluation gate remains open. Evidence: `compile-resource-profile-stage.json`,
`compile-resource-profiles/{results.json,tests.log}`.


## Current sweep and standard-library template context

A fresh unprofiled sweep executes all32,771 specialization targets with the
current compiler:32,696compile,18require constants,11require framebuffer-fetch
contracts,33require explicit imageblock geometry and13require implicit backing.
No crashes/timeouts occur. The imageblock classifier now recognizes the current
diagnostic spelling; original execution rows are preserved, with a separately
hashed `reclassified-summary.json` instead of rerunning identical compilations.

The old179-variant template set still compiled153unique AIR stages, but one
embedded source failed Metal compilation because texture/sampler/filter types
were undeclared. Explicit `-include metal_stdlib` resolves those errors. All
179generated source hashes remain identical to the earlier set. All179variants
now build, producing358stage records and155unique stages; all155compile through
the same frontend binary used for the specialization sweep. The embedded source
now contributes `vertex_main` and `fragment_main`. The manifest records the
standard-library context; runtime source composition remains uncaptured.

Three checks pass in `test_air_current_sweep.py` with
`BIGSURF_CURRENT_SWEEP_ROOT` set. Evidence: `current-sweep-template-stage.json`,
`specialization-current-unprofiled`, `template-variants-stdlib`,
`templates-current-stdlib`, `template-standard-library/tests.log`.
These are compile results. N3/N4 runtime legality/resource/semantic/workload/
precision and integration/performance gates remain open. No GPU submissions
or Surface actions were performed.


## Captured specialization with explicit backend contracts

The canonical `ca-perspective` capture resolves all22vertex/fragment stages
from eleven pipelines with no constant-lookup gaps. The unprofiled current
compiler accepts20; pipeline indices2and10 fragment stages require a coherent
framebuffer-fetch backend contract. Both stages already execute through the
CPU/Intel captured replay adapters that supply that contract.

The evaluator now accepts capture-report-hash-bound per-stage resource profiles
with exact AIR hashes and an explicit basis. The declared coherent-fetch
profiles affect only those two stages, preserve captured constants, and produce
22/22successful compilations. Stale capture/AIR hashes, unknown stages,
duplicates and missing basis are rejected. Profile contents enter compile
identity; contract file hashes and basis are recorded. Three checks pass in
`test_air_captured_contracts.py` with `BIGSURF_CAPTURED_CONTRACT_ROOT`.

Evidence: `captured-current-unprofiled`, `captured-current-profiled`,
`captured-current-backend-contract.json`, `captured-contract-stage.json`.
This adds compile evidence for captured variants. It does not replace pixel
execution, broaden the captured workload/capability profile, or remove the
75unprofiled-sweep diagnostics. No GPU submission or Surface action was needed.


## Source framebuffer fetch and experimental quad grouping

Matched M1 Max controls distinguish source attachment reads from blend-emulation
reads. Native fetch grouped/split differences are 484/480/484/0 pixels; split
fetch images equal the corresponding no-fetch grouped images. The experimental
profile merges primitive quads when discard is absent or source framebuffer
fetch is present. Source fetch is captured before blend lowering.

Intel matches all eight paired controls and five additional flow controls.
CPU paired controls retain 12/12/12/8/21/21/21/8 differing pixels. Both backends
preserve all planes of the previous original-frame result, whose primary image
matches native Metal exactly. The default corpus passes 347 CPU and 349 Intel
independent oracles; two known native strict-sign differences remain. Default
scene replay remains eleven exact scenes and a two-byte perspective mismatch.

Five evidence checks pass in `tools/tests/test_air_quad_fetch.py` with
`BIGSURF_QUAD_FETCH_ROOT=build/n3/evaluation`. Evidence lives under
`quad-fetch-admission`, `quad-fetch-flow`, and `quad-fetch-discard`.
The profile remains opt-in. Clipping, CPU interpolation, broader control flow,
layered overlap, side effects, cache ABI and performance remain acceptance work.
Surface execution remains deferred.


## Current default replay coverage join

The fetch-aware compiler checkpoint now has a combined report using the current
implicit-exchange corpus, operation matrix, pipeline registry and both backend
build identities. All 226 observed operation keys have explicit passing semantic
cases on native Metal, CPU and Intel. The capture registry has eleven pipeline
keys and no registry gaps. Pixel-verified replay credits ten pipeline keys and
37 of 39 observed draws per backend: 22 of 24 scene/backend rows pass, with both
perspective rows failing defined-pass pixels. The missing pipeline and two draws
remain uncredited. This keeps the broader semantic, specialization, workload and
N3/N4 acceptance gates open.

Evidence: `matrix-quad-fetch-resolved/matrix.json`,
`pipeline-registry-quad-fetch/registry.json`,
`checkpoint-quad-fetch-index.json`, and
`joined-checkpoint-quad-fetch/results.json`. The join validates saved artifacts;
no GPU execution was repeated. The initial matrix invocation supplied result
file paths where directories were required; its diagnostic is retained in
`matrix-quad-fetch.log`, and the corrected invocation produced the matrix above.


## Clipped visible-neighbor derivative isolation

Using the saved native primitive-neighbor identities, half-input images and
derivative outputs, 7,433 near-plane and 8,627 far-plane pixels have visible
left/right and top/bottom neighbors from the required primitive groups. Direct
half-rounded subtraction reproduces every native and Intel derivative component
in that set. This explains 35 of 115 near-plane and 63 of 154 far-plane pixel
differences entirely through the captured interpolation inputs. The remaining
80/91 differing pixels require helper-lane or otherwise unavailable neighbor
values; this analysis leaves their cause open.

The independent reconstruction is retained in
`test_air_quad_clip_capture.py`; all six saved-evidence checks pass. Evidence:
`quad-clipped-visible-derivatives.json`, `quad-clipped-visible-tests.log`.
These are the existing clip-v2 captures, not a fresh execution of the current
compiler. No interpolation or grouping rule changed and no hardware ran.


## Complete clipped quad-input isolation

New `probe_quad_x` and `probe_quad_y` shader entries expose the current,
horizontal, vertical and diagonal half-input values, including helpers. Six
fresh native/Intel controls cover near/far clipping and both input components
plus derivatives. Every X quad input matches; Y images differ at143/177pixels.
Half-rounded subtraction of each backend's own captured inputs reconstructs
every derivative at all8017near/9254far covered pixels. This explains all115/154
derivative pixel differences, including the80/91previously missing helper data.
Fresh derivative images equal the earlier clip-v2 images byte-for-byte.

The remaining Intel failure in these controls is therefore localized to clipped
Y input interpolation. No derivative or grouping mismatch remains unexplained
within these captures. One complete reconstruction check passes in
`test_air_quad_clip_helpers.py`. Evidence: `quad-clipped-helpers`,
`quad-clipped-helper-analysis.json`, `quad-clipped-helper-tests.log`.
The compiler was unchanged; the current Intel binary ran the new shader inputs.
CPU and Surface did not run, and default adoption/N3/N4 gates remain open.


## Clipped float interpolation versus half conversion

Two additional native/Intel controls encode the full float Y bits before any
half conversion. Native and Intel float values differ at508near/556far pixels,
with maximum absolute differences0.000892282/0.000929654. Truncating each
backend's own float to half reproduces every covered half-input value at
8017/9254pixels. The current round-toward-zero profile is consistent with both
captures; the unresolved discrepancy precedes that conversion. Native clipped
float Y also changes at521/575covered pixels relative to the saved unclipped
native draw, so simply retaining the original unclipped interpolation plane
would contradict the reference.

Both helper tests pass. Evidence: `quad-clipped-float-y`,
`quad-clipped-float-y-analysis.json`,
`quad-clipped-float-y-unclipped-comparison.json`,
`quad-clipped-float-y-tests.log`. No compiler rule changed. These controls ran
on native Metal and NUC Intel only; clipping plane setup remains investigation
work before default adoption or N3/N4 acceptance.


## Clipped polygon triangulation candidates

An offline model transforms the captured vertex positions, clips the homogeneous
polygons, snaps projected positions and evaluates perspective interpolation.
Among tested grids (none,4,6,8,10,12fractional bits),8bits best matches both
backends. Rotating the fan root changes the diagonal of four-vertex clipped
polygons. Fan1 reproduces every covered Intel halfYvalue in both controls;
fan0 differs at137near/233far pixels. Native prefers different diagonals for
different primitives. Choosing the lower-error candidate per primitive leaves
1near/3far half differences. This is a diagnostic fit, not a validated selection
rule; it must not become per-primitive compiler special cases.

Evidence: `quad-clipped-triangulation-stage.json` and its hashed model scripts
and results. The model uses captured inputs plus float32 vertex transforms and
double/float32 clipping candidates. It leaves hardware plane arithmetic and a
general native triangulation rule unresolved. No compiler changes or hardware
executions were made in this stage.


## Clipped ordering, measured coverage and basis controls

Four cyclic index rotations leave native floatY output byte-identical. Six
reflections preserve the clip planes and texture inputs, but the captured
scissor remains fixed at[20,19,146,100]. Earlier reflection models incorrectly
mirrored the old visibility mask, counting scissor-cleared pixels as values.
Their large residuals and resulting rejection of the simple plane model are
superseded; the original raw captures and model results are retained.

Six fresh reflected primitive-identity captures give the actual domains:
5756/7937/5747near and3081/8917/3072far pixels forX/Y/XY. Using these masks with
the actual transforms, the diagnostic best-diagonal model leaves0/1/0near and
0/0/0far half differences. Relevant primitive diagonal preferences agree with
the unreflected controls. A general native selection rule remains unresolved;
per-primitive selection is a diagnostic fit, not an implementation rule.

Thirty-two additional native captures isolate eight triangles, each with its
original varying and three one-hot vertex basis values. Isolated output equals
the full draw at every covered pixel. The weights sum to one within1.25e-6 and
reconstruct the original varying within1.86e-6. Fits for the four reflected
three-vertex polygons place generated intersections within0.00005pixels of the
nearest1/256grid position. These measurements support the snapped clipping model.

Five helper tests pass, including actual identity/value mask agreement, fixed
scissor containment and basis reconstruction. Evidence:quad-clipped-basis,
quad-clipped-basis-analysis.json,quad-clipped-basis-position-fit.json,
quad-clipped-mirror-identity,quad-clipped-mirror-measured-models.json and
quad-clipped-basis-tests.log. Native Metal ran38new captures; no compiler,
Intel, CPU or Surface changes occurred. N3/N4 acceptance remains open.


## Sheared clipping and unambiguous identity probes

Four controls shear clipY by±0.25clipX for near/far clipping. Each records floatY
and primitive identity. The raw identity tuple(0,0,0,1) collides with the clear
color at the covered far-negative pixel(23,103). New probe_identity_biased emits
IDs plus one, reserving zero in the first channel for uncovered pixels. Four
fresh biased captures exactly match the float-output coverage masks and decode
to the legacy IDs, including that pixel. Keep coverage separate from decoded IDs.

With the corrected domain, choosing the shorter projected diagonal reproduces
every covered halfYvalue in both new near controls, including preference flips.
The proposed longer-diagonal far rule fails178/159half pixels; Delaunay selection
also contradicts baseline far controls. Positive far shear introduces additional
clip planes. A general native selector remains unresolved and no rule was added
to the compiler.

Six helper tests pass, including the clear-collision regression. Evidence:
quad-clipped-shear-stage.json,quad-clipped-shear-biased-models.json and
quad-clipped-shear-tests.log. Twelve native runs completed; CPU, Intel and
Surface were untouched. Full N3/N4 gates remain open.


## Near/far depth-swap equivalence

Four controls replace clipZ with clipW−clipZ for the original and negative-shear
near/far geometries, preserving clipX/Y/W, texture inputs and visible geometry.
Each has a fresh biased identity capture. All four coverage masks remain exact.
Native floatY changes at323/310/116/46pixels, with maximum absolute differences
1.43e-6/1.67e-6/5.96e-7/1.19e-7. Best-diagonal preferences stay unchanged;
model residuals are1/0/3/0half pixels. Thus near-versus-far depth-plane identity
is not the diagonal selector. Earlier shorter-near observations describe those
particular geometries, not a depth-plane-specific implementation rule.

Seven helper checks pass, including matrix-only-Z mutation, coverage equality
and bounded float differences. Evidence:quad-clipped-depth-swap-stage.json.
Eight native runs completed; no compiler, CPU, Intel or Surface changes. The
general geometry selector and full N3/N4 acceptance remain unresolved.


## Unit-W clipping discriminator

Four controls normalize each referenced input position by its W, preserving the
projected input geometry up to float32 rounding while leaving varying bytes and
matrices unchanged. Fresh floatY and biased identity captures verify each domain.
The original far-side geometry changes its preferred diagonals: primitive9
changes fan0→fan1 and primitive15fan1→fan0. Original near-side choices remain
unchanged. The two negative-shear cases also retain their choices. Diagnostic
best-fan residuals are2/0/3/1half pixels across the four controls.

Projected diagonal length alone therefore cannot select the native behavior;
homogeneous geometry or its clipping must participate. Eight helper tests pass,
including unit-W input mutation, untouched varying bytes and measured coverage.
Evidence:quad-clipped-unit-w-stage.json. Eight native runs completed; compiler,
CPU, Intel and Surface unchanged. The selector and N3/N4 gates remain open.


## Interpolation contract and tile-origin arithmetic

[Mesa's Asahi documentation](https://docs.mesa3d.org/drivers/asahi.html#coefficient-registers)
describes varying coefficients as X/Y slopes plus a value at the upper-left
pixel of a32×32tile. Offline float32 tile-origin evaluation in XY/YX order
leaves2/2near and3/5far best-fan half residuals. The ordinary barycentric
candidate leaves1near/2far. The tile candidates do not close the remaining
rounding differences and were not adopted. The documentation gives no native
clipping diagonal selector.

The existing issue permits format-aware tolerances with independent justification.
The locally pinned [Metal specification](https://developer.apple.com/metal/Metal-Shading-Language-Specification.pdf)
(2026-06-04, pages149–150,174–175,235–236) specifies perspective-correct
interpolation, pixel-center sampling, helper execution and derivative behavior.
Those inspected sections provide no numerical interpolation-error budget from
which to derive a scene allowance. No tolerance, exclusion or acceptance verdict
changed. Evidence:quad-clipped-contract-research-stage.json. No hardware ran.


## Native specialization function admission

Native Metal admitted all32,771generated targets, including all277base entries.
The completed request and output preserve exact target ordering and hashes.
Function creation supplies no pipeline descriptors or resource bindings; runtime
selection and pipeline-validity gates remain open. None of the75portable
unprofiled diagnostics can be excluded on native function-rejection evidence.

Seven maintained input tests pass for identity, integrity, mapping and selection.
Three native negative controls distinguish invalid requests, missing entries and
missing libraries. Hardened input validation reproduces the original full request
exactly; `input-validation.json` records both runner hashes. Reproduction is in
the corpus README. Evidence: `native-specialization-stage.json`,
`native-specialization-all`, `native-specialization-admission`. No GPU command
submission or Surface action was performed.


## Installed framebuffer-fetch compile contracts

All11installed functions whose unprofiled sweep diagnostic requested a backend
framebuffer-fetch contract compile and validate as fragment NIR when supplied
`coherent_framebuffer_fetch:true`. This is the same contract already used by
the CPU/Intel captured replay adapters. Exact AIR, constants, target keys and
compiler binary match the prior sweep; all11also passed native admission.
No shader recompilation changes or GPU submissions were needed.

This closes the compile-capability question for those11functions. Their actual
pipeline/resource and runtime-selection requirements remain. The original
unprofiled sweep is preserved, along with its18unset-constant,33explicit
imageblock-geometry and13implicit-backing diagnostics. No imageblock geometry
was inferred. Evidence: `installed-fetch-contract-stage.json` and
`installed-fetch-contract/{request.json,results.json,run.py}`.


## Offscreen output color-space sequence

The collector accepts `--color-transitions` to render the same sRGB red layer
into explicit sRGB, Display P3, and sRGB output spaces. CARenderer instances
share the destination texture and queue; PNGs carry the corresponding color
space. Frame records preserve each output contract. The default twelve-scene
selection is unchanged. This uses the public `kCARendererColorSpace` option.

Three frames/six draws capture successfully. All three replay exactly on native
Metal from both initial attachment patterns, CPU NIR and Intel NIR. Full-frame
sRGB geometry has an independent rectangle oracle; returning to sRGB restores
all bytes. P3 has a native-reference RGB result with unchanged alpha. Three
focused tests pass. These captures exercise offscreen output-color conversion;
physical display configuration and WindowServer interaction remain required
work. Evidence: `color-transition-stage.json`, `capture-color-transitions`,
`color-transition-replays`, `color-transition-tests.log`.


## Joined color-space observations

The registry now joins the twelve-scene perspective capture and the three
output-color-space captures. No new pipeline or device-profile keys appear:
color-space conversion uses existing captured shader contracts with different
inputs. The six new draw observations are nevertheless tracked separately.
The combined report has30scene/backend rows,28passing; each backend credits
43/45observed draws and10/11pipeline keys. The prior perspective failures and
two uncredited draws per backend remain unchanged. Four color-transition
tests pass, including this denominator-preservation check. Evidence:
`color-transition-joined-stage.json`, `pipeline-registry-color-transitions`,
`color-transition-joined-index.json`, `joined-color-transitions`.


## Matched Intel compute timing baseline

Historical baseline: the original GLSL omitted AIR's bounds guard. Its output
comparison is valid for the fixed dispatch, but its code-cost comparison is
superseded by the guarded baseline below.

An opt-in timing path separates frontend preparation, first pipeline creation,
repeat creation and GPU dispatch interval. Five samples per route retain
exact native/oracle output:15timedruns plus3untimedcontrols pass. First creation
reports valid feedback without a cache hit; all15repeat creations report
application-cache hits. Mesa disk shader cache is disabled for measured runs.

Median direct-NIR AIR preparation is0.800ms; first/repeat pipeline creation
1.764ms/7.357us; GPU interval43.229us. Matching pinned-Mesa SPIR-V reports
0.009ms preparation,1.611ms/1.954us pipeline creation,43.073us GPU interval.
System SPIR-V GPU interval is43.125us. Host stages have different inputs: the
SPIR-V measurement starts with precompiled SPIR-V, while AIR preparation includes
LLVM-to-NIR translation and ABI setup. These measurements establish a fill
baseline, not a desktop performance verdict. No register/spill measurement is
claimed. Three evidence tests pass. Evidence: `compute-timing-stage.json`,
`compute-timing-fill`, `compute-timing-disabled`, `compute-timing-build.json`.


## Guarded fill baseline and Intel code generation

Assembly inspection found AIR's `i < 65536` guard missing from the original
GLSL reference. The baseline now preserves that guard. Three over-dispatch
controls launch65,600threads: all routes write exactly65,536elements and leave
64tail canaries unchanged. Build records now hash baseline SPIR-V, and the
runner rejects altered or unrecorded baseline bytes before executing cases.
A deliberate byte mutation verifies that rejection.

Five timed samples per corrected route all pass; all repeated pipeline
creations hit the application cache. Direct-NIR median prepare1.180ms,
first/repeat pipeline2.269ms/9.979us,GPU43.281us;localSPIRV prepare0.010ms,
first/repeat2.779ms/2.806us,GPU43.125us. Timings are fixture measurements,
not general performance claims.

Pinned compiler diagnostics report SIMD16,128allocated GRFs and zero spills/
fills for both routes. Direct NIR has29instructions/432codebytes;SPIRV has
28instructions/416bytes. Reported244/218cycles are compiler estimates, not
measured GPU cycles. Direct internal shaders require `NIR_DEBUG=print_internal`
alongside `INTEL_DEBUG=cs`; those diagnostic runs are separate from timing.
Five tests pass. Evidence: `compute-matched-stage.json`, `compute-timing-matched`,
`compute-codegen-matched`, `compute-fill-bound`, `compute-matched-tests.log`.


## Bound native-reference diagnostics

`sign_reference_evidence.py` verifies the six native safe-math profile artifacts
and current strict-sign inputs, expected/native bytes, CPU/Intel output bytes
and report hashes. It records the documented−0/native+0 discrepancy as an
explanation attached to those exact inputs. No comparison is waived.
`replay_coverage.py --reference-evidence FILE` rejects stale source reports,
waiver flags, and findings naming cases that are not current disagreements.
Three tests pass and prove the annotation changes no existing verdict. The
joined report still has28/30passing replay rows and both strict native-sign
comparison failures. Evidence: `reference-evidence-stage.json`,
`sign-reference-current-verified.json`, `joined-reference-verified`,
`reference-evidence-tests.log`. The MSL PDF digest is retained in stage evidence.


## Native imageblock pipeline admission

All46installed imageblock functions are kernel functions. Native compute
pipeline creation accepts the33explicit-imageblock functions and returns
thread width32, per-function thread limits384–1024, and static threadgroup
memory0/3200/5760bytes. The13implicit-imageblock functions reject the compute
API with unlowered imageblock load/store diagnostics. This is an API-path
mismatch: all13admit through Metal's tile-pipeline API with an explicit
RGBA16Float attachment0, one sample, and no whole-tile threadgroup promise.
Each tile pipeline reports8imageblock bytes/sample; thread limits are384–1024.

Function admission and pipeline creation have separate verdicts. Ten tests
check exact denominators, request/result hashes, function-only behavior, wrong
stage rejection and the same13functions succeeding through the tile API.
No commands are submitted, and no dispatch geometry is inferred from thread
limits. Runtime selection, actual dimensions/resources and portable execution
remain required. Evidence: `native-imageblock-pipeline-stage.json` and
`native-imageblock-pipeline-admission/{compute-run-final,tile-run,final-tests.log}`.


## Homogeneous diagonal candidate rejection

An offline comparison uses19four-vertex clipped polygons from the original,
shear and unit-W controls whose native fan fit errors differ by more than4×.
Raw clip positions are reconstructed from captured vertex/matrix bytes before
perspective division. Shorter raw-Y/XY/XYW diagonals fit17/19preferences but
contradict original near primitive14 and far primitive9. Screen-distance
selection also fails2/19, at the two original far polygons. X/W-only lengths
tie on all19and therefore provide no selector. Longer-distance alternatives
fail17/19. None of the12candidate rules resolves the native behavior.

Source hashes and every selected polygon, metric, fit error and counterexample
are retained in `quad-homogeneous-diagonal-models.json`; the stage record is
`quad-homogeneous-diagonal-stage.json`. This rejects a class of proposed rules;
no compiler behavior, tolerances or acceptance results change. No GPU runs were
needed. Broader clipping and default perspective discrepancies remain open.


## Native plane fit validation of diagonal inference

The two surviving original vertices have equal active-plane clip distances
in all19saved quadrilaterals, so that distance cannot select the diagonal.
To check whether modeled clipped varying values biased the inferred choices,
fit each candidate triangle's interpolation numerator independently from one
third of the native pixel columns; evaluate the other two thirds. Denominators
come from the captured homogeneous geometry, not modeled varying values.

Fifteen polygons have enough independent samples for both candidate fits; all
fifteen preserve the earlier native diagonal preference. The winning held-out
mean absolute error is at least247× smaller. Four thin polygons are rank
deficient and remain unidentified by this check. The original near14/far9
counterexamples are among the fifteen supported results. Synthetic checks
recover a known plane and reject collinear samples. Evidence:
`quad-native-plane-fit-stage.json`, `quad-native-plane-fits.json`,
`quad-clip-distance-ties.json`. No compiler/tolerance changes or GPU runs.


## Homogeneous scale invariance controls

Uniformly multiplying every input position by½or2 preserves all encoded native
float output bytes for both original near/far controls. Eight runs include
biased primitive-identity captures; decoded identities and coverage are equal
to the original. The vertex matrix and varying bytes remain unchanged.

Eight further runs scale the unit-W controls to constant W=½andW=2. Float
outputs and biased identity images are byte-identical to W=1. Thus the earlier
unit-W diagonal changes are not a literal W=1 fast-path distinction or a
uniform homogeneous-scale effect. Relative W distribution remains relevant;
its selection rule is unresolved. Ten clipping evidence tests pass, verifying
exact buffer mutations, matrix preservation and output/identity equality.
Evidence: `quad-clipped-w-scale-stage.json`, `quad-clipped-uniform-w`,
`quad-clipped-constant-w`, `quad-clipped-w-scale-tests.log`. No compiler or
acceptance changes; Surface untouched.

### Relative-W interpolation controls

Six controls multiply each vertex position by W^(-alpha), with alpha=0.25,
0.5 and 0.75 for near/far clipping; varyings and matrices remain unchanged.
Twelve native float/biased-identity runs preserve coverage and primitive IDs.
Projected input ratios stay within the bound from binary32 storage rounding.
Independent held-out numerator fits distinguish twelve clipped polygons; six
constant fields fit both diagonals exactly and leave the choice unidentified.
Far primitive9 changes from fan0 at alpha0 to fan1 by alpha0.25; primitive15
retains fan1 at alpha0.25 and changes to fan0 by alpha0.5. Near primitives8/14
retain fan1/fan0. A binary unit-W/non-unit-W selector cannot explain this.
The general selector remains unresolved. Eleven helper tests pass; evidence:
`quad-relative-w-stage.json`, `quad-relative-w-plane-fits.json`.

### Expanded homogeneous-distance candidate rejection

The saved original/shear/unit-W controls and intermediate relative-W controls
yield31 measured diagonal choices. All30 unweighted Euclidean-distance rules
(shorter/longer for each nonempty subset of XYZW) either disagree or tie.
Every shorter rule containing Y disagrees with original near14, original far9
and relative-W alpha0.25 far15. Rules without Y tie on all31 polygons.
Source digests were verified before evaluation; no GPU execution was needed.
Evidence: `quad-expanded-homogeneous-selectors.json`; no selector was adopted.

### Device-independent system inventory

The inventory-only collector extracts the installed SkyLight/CoreDisplay/QuartzCore
libraries without a compiler toolchain or Metal device. On the Mac it reproduces
all277function records and slice hashes from the existing native corpus exactly.
All output artifact hashes verify. Five focused tests pass; four optional native
corpus tests are skipped in this invocation. Source corruption prevents a completed
manifest, existing outputs are preserved, and the command launches no subprocess.
Evidence: `inventory-only-stage.json`. Surface collection remains pending.

### Operation scanning without execution reports

`operation_matrix.py --inventory-only` consumes the device-independent inventory.
On the Mac,277 parsed functions/constants/AIR hashes and226 operation keys match
the established matrix. All execution-credit fields remain empty and acceptance
remains incomplete. The normal execution-backed report is unchanged except for
its new `inventory_only:false` marker. Six focused tests pass; two optional tests
are skipped. Evidence: `inventory-only-matrix-stage.json`.

### Inventory-only specialization preparation

The installed-library inventory → operation matrix → specialization generator
reproduces all32,771 existing targets, including constants, AIR hashes and group
membership. Base277, shadow14,364, SkyLight17,106 and GPU-pass1,024 memberships
remain unchanged, as do nine missing-specialization records and runtime-input
groups. This preparation runs neither the compiler nor GPU. Evidence:
`inventory-only-specialization-stage.json`. Surface counts await its own corpus.

## Compute/tile pipelines behind shadows and blur (N3.4)

The collector previously hooked only render pipelines, so compute and tile work
was absent from the registry. With compute/tile capture, the twelve default
scenes produce byte-identical frames to `ca-perspective` and reveal two more
pipelines: `rounded-shadow` and `gradient-text` each run the implicit-imageblock
tile kernel `tile_downsample_4` and two `narrow_blur_11_compute` dispatches
(imageblock-backed compute) before their render draws. Existing shadow replays
consume native snapshots of that output; the blur kernels themselves have not run
on CPU or Intel. The new `--blur` capture (layer filter and background filter)
adds `downsample_4_compute` and two render contracts that sample the blur
results. On this Apple profile, Core Animation's shadow and blur paths select
imageblock kernels, so their exclusion or replacement must be argued against
the Surface capability profile, not this Mac's.

The combined registry has 17 keys: the 11 baseline render keys, 3 new render
keys (two blur, one perspective pipeline created without draws) and 3 compute/
tile keys with 12 dispatches. There are no registry gaps or uncaptured pipeline
calls. All three kernel stages resolve to installed AIR without capture gaps.
The registry tests (`test_air_pipeline_registry.py`) run kernel contracts
through the real resolver and check that unrecorded work becomes a gap. Evidence:
`kernel-capture-stage.json`, `ca-kernels`, `ca-kernels-blur`,
`pipeline-registry-kernels`, `ca-kernels-blur-export`. Dispatch resource capture,
kernel compilation/replay on CPU and Intel, and blur pixel replay remain open.

### Compute/tile dispatch bindings

Dispatches now record their resource bindings. In the blur-filter scene the tile
kernel writes a 64×64 BGRA texture from the render attachment after draw 3, using
2-byte and 4-byte inline constants at buffer slots 6 and 9. `narrow_blur_11_compute`
then ping-pongs that texture with a second 64×64 texture through two dispatches
with a 192-byte uniform block and 32×32 imageblocks. Background blur first runs
`downsample_4_compute` from a 320×256 backdrop texture to 128×64. No unrecorded
binding entry points are used. A fresh default/blur capture pair reproduces all
17 registry keys (`registry_match: true`) and the twelve canonical frames
byte-for-byte. A pass-graph replay can therefore chain these kernels from replayed
render attachments, so dispatch-time texture snapshots are not needed for it.
Evidence: `kernel-bindings-stage.json`, `ca-kernel-bindings`,
`ca-kernel-bindings-blur`, `pipeline-registry-kernel-bindings`.

## Shadow and blur kernels replayed on CPU (N3.5)

`kernel_graph.py` replays a scene's render encoders and its compute/tile
dispatches in submission order. Kernel outputs replace native snapshots for later
draws. Each kernel-written texture is compared with its native snapshot at the
next consuming encoder, each encoder with its native output and the frame with the
native frame. With the Apple sampling/blend/interpolation profiles and
`--kernel-half-contraction fma`, all four kernel scenes are exact on CPU:

| Scene | Kernels | Kernel output | Frame | Without contraction |
|---|---|---|---|---|
| rounded-shadow | tile_downsample_4, 2x narrow_blur_11_compute | 0 bytes | 0 | 8 bytes ±1 (frame 0) |
| gradient-text | same | 0 | 0 | 8 bytes ±1 (frame 0) |
| blur-filter | same | 0 | 0 | 16 bytes ±1, frame 112 |
| blur-background | downsample_4_compute, 2x narrow_blur_11_compute | 0 | 0 | 16 bytes ±1, frame 112 |

What the CPU path models:
- Implicit-imageblock tiles from a replayed BGRA8 attachment, read as half4 RGBA
  (k/255 rounded to half). Tiles are 32×32, since `tileWidth`/`tileHeight` 0 means
  the device default, with the captured 16×16 threads per tile. Other storage images
  bind beside the attachment.
- Apple 2D quadgroups are 2×2 thread blocks. The tile kernel's quad reduction
  depends on this; the linear-lane control differs in 2,772 bytes (max 128).
- Explicit 32×32 compute imageblocks, barriers and slice export to BGRA8; 2D grids;
  sampled textures and constexpr samplers in compute; pixel-coordinate samplers in
  the Apple linear profile.
- `access::read_write` textures (`downsample_4_compute`'s output) as coherent
  storage images; the frontend previously refused them.
- Fast-math half: freeze of fast-math results with defined operands, and
  contraction of single-use half fmul+fadd into fma. Native matches only with
  contraction, which Metal fast math permits.
- blur-background's final encoder loads a target the scene does not write first;
  it is seeded with the previous scene's readback.

All 347 CPU corpus outputs are byte-identical to the previous run. Evidence:
`kernel-replay-stage.json`, `kernel-graph/`. Intel replay needs the NUC and the
same kernel-case support in `intel.cpp`.

## Perspective scene: cause and scene-level quad grouping (N3.5)

The perspective scene's 2-byte mismatch is in draw 38 (encoder 17,
`fixed_vert_lph_gen` + `fixed_frag_lph_cpf`, 18 triangles). It comes from fragment
derivatives, not rounding. The M1 Max builds 2×2 quads across adjacent triangles:
lane primitive IDs are 15,15,14,14 at (82,26) and 0,9,0,0 at (24,116). CPU and
Intel build quads per primitive. Drawing the same triangles as 18 separate draws
makes native equal CPU/Intel byte-for-byte, and changing the sum precision changes
nothing (earlier evidence: `perspective-triangle-stage.json`,
`perspective-primitive-stage.json`). Native gives R 120 and 9 where we give 119 and 8.

`portable_ca.py run --quad-profile apple-g13-experimental` now applies the opt-in
cross-primitive quad grouping to whole scene replays. With the Apple sampling,
blend and interpolation profiles, all twelve default scenes, perspective included,
are exact on CPU; the default replay keeps its 2 bytes. Evidence:
`perspective-quad-scene-stage.json`, `quad-profile-scenes/`. The Intel scene run
needs the NUC.

## Strict-sign disagreement: cause and desktop applicability (N3.3)

The two native disagreements come from native strict `air.sign.f32/f16`
(fast math disabled), which returns +0 for -0. Metal documents -0, and CPU and
Intel return -0, so the compiler is unchanged. The inspector now records each
floating-point call's fast-math flags (`direct_callee_fast_math`).
`math_flag_usage.py` runs it over every installed desktop function. All seven
desktop `air.sign` call sites (RippleFragment, GPUPass, both
`backdrop_capture_compute_tile_*` and three `fixed_frag_*`) are `fast`, which
includes nsz, so the sign of a zero result is unspecified at every installed use.
The strict form appears only in the float/half-strict-sign fixtures; the inspector
control reports `strict` for those. Evidence: `sign-applicability-stage.json`,
`sign-desktop-flags.json`.

## N3 gates derived from the joined evidence (N3.6)

`replay_coverage.py` no longer hard-codes its remaining gates. `gates` derives
N3.1–N3.6 from the joined inputs, and `remaining_gates` lists the open ones; any
missing input keeps its gate open. The rules:
- N3.1: every operation key has a semantic case.
- N3.2: the `--specialization` sweep is complete and every non-compiled target or
  missing specialization is listed. Captured pipeline constants count as actual
  constants, and base `unset-constant` targets are compiled through their
  specializations.
- N3.3: native disagreements are listed, including attributed ones; attribution
  never waives them.
- N3.4: lists registry gaps and requires a `--profile-freeze` declaration.
- N3.5: lists replay gaps, unreplayed keys, draws and dispatches, and requires a
  passing replay on every backend for each issue scenario. Physical display
  transitions have no offscreen scene.
- N3.6: met only when all of the above are met.

On the current join (color transitions, sign attribution, unprofiled sweep), N3.1
is met. Open: N3.2 (6 functions without captured constants, 11 fetch, 46
imageblock), N3.3 (two strict-sign cases per backend), N3.4 (no profile freeze),
N3.5 (perspective, one key/two draws, blur, transforms, physical display) and N3.6.
Evidence: `derived-gates-stage.json`, `joined-derived-gates`.

## Intel kernel support and compilation on the NUC

`build_intel.py` rebuilt `bigsurf-intel` and `bigsurf-compile-air` on the NUC
from this branch, at Mesa `bbeb2dca`. `bigsurf-compile-air` compiles all three
Core Animation kernels with their declared resource profiles (32×32 imageblock;
implicit slot 1 for the tile; BGRA8 storage formats): `tile_downsample_4`,
`narrow_blur_11_compute` and `downsample_4_compute` each exit 0.

The Intel compute path now runs kernel cases (`intel_kernel.hpp`):
- listed storage images and the attachment-backed implicit tile;
- sampled textures and samplers in descriptor set 1, with pixel-coordinate
  samplers as Vulkan unnormalized coordinates;
- the 31-entry buffer address table, since Core Animation binds buffer 9;
- 2D grids and the optional half fma contraction;
- Apple 2×2 quadgroups, derived from subgroup id and invocation because Intel's
  2D lane order is not linear in the local id;
- read_write BGRA8 images as RGBA8 with red and blue swapped, since ISL has no
  typed-read lowering for BGRA8.

All 349 Intel corpus outputs (`run_intel.py --graphics`) are byte-identical to the
previous run, and all 347 CPU outputs are unchanged. Evidence:
`intel-kernel-build-stage.json`, `nuc/`.

### Intel replay of kernel scenes and quad grouping

On the NUC (UHD 770) Intel reproduces the CPU results in every configuration:

| Configuration | 12 default scenes | Kernel scenes (rounded-shadow, gradient-text, blur-filter, blur-background) |
|---|---|---|
| Default | 11 exact; perspective 2 bytes | kernel outputs 8/8/16/16 bytes ±1; frames 0/0/112/112 |
| `apple-g13-experimental` quads + `--kernel-half-contraction fma` | 12 exact | 4 exact (kernel outputs and frames) |

Evidence: `intel-replay-stage.json`, `nuc/scenes-intel-{default,quad}`,
`kernel-graph/*-intel-*`.

## Resource-profiled specialization sweep (N3.2)

The NUC `bigsurf-compile-air` reran all 32,771 targets with 14 explicit resource
profiles (`sweep-resource-profiles.json`):
- 11 coherent-framebuffer-fetch functions, using the replay adapters' contract;
- the 3 captured kernels' 32×32 imageblock geometry.

Results: 32,710 compiled, 18 base `unset-constant` and 43 `imageblock`. The
fetch diagnostics are gone (11 → 0) and imageblock falls from 46 to 43. The 43
remaining imageblock functions have no observed geometry, and none was invented.
The sweep supplies no function constants, so none of the 6 functions without
constants is resolved. Captured pipelines give constants for 3 of the 9; the
other 6 are not selected by any captured scene. Evidence:
`specialization-profiled-stage.json`, `specialization-profiled/`.

## Joint report from the schema-8 captures (N3.6)

Inputs:
- the default, blur and color-transition captures, recaptured with the schema-8
  collector;
- registry `pipeline-registry-final`: 17 keys, 12 dispatches, no gaps;
- 18 portable bundles, replayed on CPU (Mac) and Intel (NUC), default and with
  quad grouping;
- the four kernel-graph scenes;
- the resource-profiled sweep and freshly bound sign attribution.

`replay_coverage.py --kernel-replays` credits a dispatch only from an executed
kernel graph of the same capture whose kernel outputs equal native, run by the
joined binary. A compute/tile key is covered once all its dispatches are credited.
Portable graphs now seed a loaded renderer target with the previous scene's readback.
`--attributed-nonblocking` evaluates the open owner decision on N3.3.

| Reading | N3.1 | N3.2 | N3.3 | N3.4 | N3.5 | N3.6 |
|---|---|---|---|---|---|---|
| Default profiles, attributed disagreements block | met | open | open | open | open | open |
| Default profiles, attributed disagreements don't block | met | open | met | open | open | open |
| Apple quad + fma profiles, attributed disagreements block | met | open | open | open | open | open |
| Apple quad + fma profiles, attributed disagreements don't block | met | open | met | open | open | open |

What keeps each gate open:
- **N3.2:** 6 functions without observed constants and 43 imageblock functions
  without observed geometry.
- **N3.4:** no profile-freeze declaration.
- **N3.5, default profiles:** perspective, 3 kernel keys with 12 dispatches,
  2 draws.
- **N3.5, Apple profiles:** only one pipeline created without any draw
  (perspective `3e4d…`) and the physical display transitions scenario.

Evidence: `final-join-stage.json`, `final-join/`.

## Captures for the unobserved QuartzCore functions and imageblock kernels (N3.2)

`capture_ca.py --kernel-scenes` adds four scenes: `solid`, `blur-radii` (eleven
Gaussian radii, one per width band), `backdrop` (an enabled `CABackdropLayer`)
and `variable-blur` (masked `variableBlur`). The registry grows to 30 keys with no
gaps. The resolver now records constants that a function does not declare as
`ignored_constants`, since Metal ignores them and Core Animation shares one
constant-values object across its kernels.

Of the six functions without constants, `backdrop_capture_compute_tile_lph` is now
observed with real constants. The other five (`backdrop_capture_compute_tile_lpf`,
`fixed_vert_lpf_spc`/`_gen`, `fixed_frag_lph_cph`, `fixed_frag_lpf_cpf`) were not
selected by any of the probes in `kernel-scenes-stage.json`, which vary target
format, EDR, contents, size, geometry, filters and compositing. Core Animation
picks lph/cpf in every case, so this choice appears to be device-determined.

The scenes also give geometry for 15 kernels (the narrow_blur radius family,
tile_downsample 2/4/8, blur_copy, compute_clear, the backdrop capture and two
variable-blur kernels). `captured_profiles.py` derives their compile profiles from
the captured dispatches. The NUC profiled sweep then compiles 32,720 of 32,771
targets; imageblock functions without geometry drop from 43 to 32. Evidence:
`kernel-scenes-stage.json`, `specialization-profiled-v2/`.

### The never-drawn perspective pipeline

Key `3e4d…` is the 2D (`spc`) vertex variant of the perspective layer pipeline
(`fixed_vert_lph_spc` + `fixed_frag_lph_cpf`, three attachments). Core Animation
creates both the spc and gen variants for the rotated layer and draws with one. In
the 12-scene capture the gen pipeline already exists from `transformed`, so spc is
created but never drawn. `capture_ca.py --perspective-mixed` (solid, perspective,
and perspective with an unrotated sibling) draws the spc variant. Its undrawn gen
variant has the same contract as the gen pipeline drawn in the 12-scene capture.
The combined registry has 31 keys, with no gaps and no undrawn keys. Evidence:
`undrawn-pipeline-stage.json`.

## Draft profile freeze (N3.4)

`build/n3/evaluation/profile-freeze-draft.json` drafts the declaration that
`replay_coverage.py --profile-freeze` consumes. It records:
- OS: macOS 27.0.1, build 26A434;
- device: Apple M1 Max, native capability profile;
- the 277-function library corpus hash;
- the five scenario captures with their report hashes;
- a scene mapping for each issue scenario;
- the evaluation profiles still awaiting a decision.

Its status is `draft` with no `accepted_by`. The derived N3.4 gate treats a draft
as open; only an accepted declaration with a named acceptor counts.

### Joint report with the new captures

The rerun uses 24 bundles (adding `--kernel-scenes` and `--perspective-mixed`),
the 31-key registry, the second profiled sweep, the draft freeze and six kernel
scenes.
- N3.1 is met in every reading.
- N3.3 is met only if attributed disagreements stop blocking.
- N3.2, N3.4, N3.5 and N3.6 stay open in all four readings.
  - N3.2: five functions without constants and 32 imageblock functions.
  - N3.4: the freeze is still a draft.
  - N3.5: the new scenes add open items:
    - Intel blur-radii stops at an unsupported draw state;
    - the CPU mixed-perspective scenes are off by one byte; Intel is exact;
    - backdrop and blur-radii kernel outputs are inexact;
    - the variable-blur scene is not exportable because of its mip chains.

Evidence: `final-join-2-stage.json`, `final-join/join2-*`.

## Backdrop kernel: storage-texture size queries

The backdrop capture kernel produced all zeros on CPU. It bounds-checks each
thread against `dst.get_width()`/`get_height()`, and `dst` is a write texture.
The frontend lowered those queries to a sampler-view `txs`, which has no view
for a storage image and returns 0, so every thread exited. Width and height
queries on write and read_write textures now lower to `image_size`; Intel
rewrites them to image derefs. With fma contraction the backdrop scene is now exact
on CPU; without it, 12 kernel bytes are off by 1, as in the other kernel scenes. The four earlier kernel scenes stay exact and all 347 CPU
corpus outputs are unchanged.

### Intel: backdrop texture contract and blur-radii draw size

The Intel "texture instruction contract" failure was the same `txs` on the `dst`
storage image; the `image_size` lowering fixes it. Blur-radii draw 5 draws
150 vertices, and the Intel graphics path capped draws at 96 vertices, a harness
bound with no structural reason. The bound is now 3×65,536, and captured buffer
extents are still checked. Intel now runs both scenes and matches CPU:
- backdrop: exact with fma; 40 frame bytes off without;
- blur-radii: 434 bytes with fma; 1,177 without.

All 349 Intel corpus outputs are unchanged.

### Blur-radii: the 1-bit kernel difference is in narrow_blur_23

`kernel_graph.py` now compares every kernel write with the native input snapshot
of the next encoder that reads it (`kernel_epochs`). In blur-radii with fma, the
7-, 15- and 19-tap kernels are exact at every epoch. Only `narrow_blur_23_compute`
differs: 36, 1 and 4 bytes, each by 1 LSB. Its weighted sum adds six half
products in one fast-math chain, against three in the 11-tap kernel.

Three variants fail to reproduce native: fusing the left product (exact for the
11-tap kernel), fusing the right one (worse in every scene), and also contracting
float32 coordinate math (no change). Native's order or contraction of this longer
sum is unidentified. This is a 1-LSB fast-math difference: the Validation clause
covers it as permitted FMA/contraction behaviour, but it is unresolved, so the
replay stays inexact.

### Variable blur, mixed perspective and the rejoin

- **Variable blur:** not modelled yet. `variable_blur_copy_base_mip_compute` and
  `variable_blur_downsample_compute_agx2` write a five-level mip chain that
  `variable_blur_frag_lph` samples. The CPU harness already handles a single
  writable mip chain and sampled mip inputs. The kernel cases (listed images) and
  the portable/kernel bundles handle only one level per texture.
- **Mixed perspective:** CPU differs from native at one pixel, (34,115) R: CPU 8,
  native 7, Intel 7. The pixel is in the spc-pipeline draw and no textures are
  sampled. With hardware interpolation the scene differs by 61 bytes; the
  apple-g13 interpolation profile leaves this one byte, so it is a residual of the
  CPU path's interpolation at one edge pixel. Intel is exact.
- **Credit rule:** a dispatch is now credited only if every kernel write epoch is
  exact, not only the final texture state.

The rejoin (`final-join-3-stage.json`) gives the same gate statuses in all four
readings. Under the Apple profiles, N3.5's replay items narrow to:
- CPU mixed perspective (one byte);
- narrow_blur_23 in blur-radii (33 dispatches uncredited);
- variable blur;
- physical display transitions.

### narrow_blur_23: the AIR fixes the same order we follow

In the AIR, the 19-tap and 23-tap kernels build their weighted sums the same way.
Each forms one product per tap pair as `fmul fast (w, fadd fast(a, b))`, then adds
the products in one left-to-right chain starting from a pair product and the
center product.
- 19 taps: `((((p114+p92)+p116)+p118)+p112)`.
- 23 taps: `(((((p88+p60)+p90)+p92)+p84)+p86)`.

Our contraction fuses the left product of the first add and each later product
into the running sum. That is exact for 7, 11, 15 and 19 taps at every write
epoch. The 23-tap chain is the same shape with one more term, so the AIR gives no
different order to follow. Every operation carries `fast`, which includes
`reassoc`, so the Apple compiler may regroup the six-term sum. Its 1-LSB
differences (36, 1 and 4 bytes) therefore come either from regrouping beyond what
the AIR states or from sampling precision at the farther tap offsets; the
evidence here does not separate the two. The replay stays inexact; the Validation
clause permits fast-math contraction and reassociation differences.


### Variable blur: mip chains in kernel and scene replays

The variable-blur scene copies a 192x192 source into level 0 of a five-level
256x192 BGRA8 texture (`variable_blur_copy_base_mip_compute`), fills levels 1-4
with three `variable_blur_downsample_compute_agx2` dispatches that sample level
`L` (explicit LOD, nearest mip filter) and write level `L+1` of the same texture,
and draws `variable_blur_frag_lph`, which samples the chain with an explicit
fractional LOD and linear mip filtering.

- Kernel cases and scene bundles carry every level: `levels` on a texture entry,
  level files as `input` plus `mip_inputs`, kernel outputs and native snapshots as
  level lists. Listed storage images accept a mip chain on CPU (per-level views at
  spare image slots) and Intel (an array of level views); stores pick the level
  from AIR's mip operand. Sampler slots the fragment function does not reference
  are not replayed (the scene binds an unused clamp-to-zero sampler).
- The Apple UNORM sampling profile filters explicit-LOD levels: nearest mip
  filtering selects one level; linear mip filtering blends the two level sums
  before the shared rounding. A native probe (two-level texture, 4,096 LODs)
  gives 65 output steps of 1/64: M1 Max truncates the level fraction to 6 bits.
  An 8-bit rounded fraction leaves 3,473 red bytes 1 low; 6-bit truncation is
  exact (7-bit also matches this scene; the probe decides).

CPU and Intel, default and half-fma contraction: kernel outputs (all five levels)
and the final frame equal native, so the scene is exact. The portable bundle with
native level snapshots is exact as well, default and with quad grouping. The CPU
and Intel corpora and every other scene are byte-identical to the previous join.
Evidence: `final-join/j4/`, `mip-blend-probe/`.

### Mixed perspective pixel (34,115): vertex snap ruled out

Draw 5 of the perspective-mixed encoder (spc pipeline, no textures) writes red 8
on CPU where native and Intel write 7. The CPU interpolation profile snaps clip
positions to the 1/256 pixel grid and converts them back to clip space; llvmpipe
maps them again as `fma(x*(1/w), scale, origin)`. A setup dump shows 36 of the
draw's 108 rasteriser vertices (every vertex with 1/w = 1.18154) 4 ulps off the
grid (x = 24.6835861); their fixed-point positions are exact. Choosing, per
vertex, the clip coordinate whose llvmpipe mapping lands exactly on the grid puts
all 108 vertices on it, and the pixel stays 8. The off-grid floats are not the
cause; the residual lies in llvmpipe's float plane interpolation at this pixel,
and the snap is unchanged. Evidence: `mixed-perspective-snap/`.

### Rejoin after variable blur (round j4)

All bundles re-exported, CPU (Mac) and Intel (NUC) replays rerun, sign attribution
rebound to the new corpus reports, joined under the four readings
(`final-join-4-stage.json`). Gate statuses are unchanged. Under the Apple
profiles, N3.5 now lists: the CPU mixed-perspective pixel (two bundles of one
capture), narrow_blur_23 in blur-radii (33 dispatches; CPU 11 and Intel 9 keys
without a passing replay), and physical display transitions. Variable blur's four
dispatches and its draws are credited on both backends.

## Owner decisions of 2026-11-11 and the declared-profile join (round j5)

The owner decided:
1. Quad grouping `apple-g13-experimental` (2x2 quads across primitives) and half
   fma contraction in fast-math kernels are the declared Apple profiles.
2. Attributed native disagreements do not block N3.3 (strict `sign`: native
   returns +0 for -0; all 7 desktop `air.sign` uses carry nsz/fast flags; CPU and
   Intel match the documented oracle).
3. The 1-LSB `narrow_blur_23_compute` difference in `blur-radii` (fast-math
   reassociation of the six-term sum) is accepted under the Validation clause.

`profile-freeze.json` (the accepted declaration) records them in `owner_decisions`, and
`replay_coverage.py --profile-freeze` applies them. These decisions are in force
now, while the declaration text itself still waits for the owner's acceptance
(N3.4):
- A portable replay counts only if it ran with the declared quad profile, and a
  kernel replay only if it ran with the declared half contraction.
- A kernel write epoch may differ from native only within an accepted difference
  for the same scene and entry, and by no more than the accepted bound. Such
  epochs are credited, and N3.5 lists them under `accepted` with their
  attribution. Kernel outputs must still be exact.
- Attributed disagreements move from N3.3's reasons to its `accepted` list.
- The `--attributed-nonblocking` flag is gone, and the join reports one reading.

On the j4 replays the gates are N3.1 met, N3.2 open, N3.3 met (4 accepted),
N3.4 open, N3.5 open (6 accepted epochs: three narrow_blur_23 epochs on each
backend), N3.6 open. On Intel every key, draw and dispatch is covered. What keeps
the gates open:
- **N3.2:** the five functions this Mac never selects
  (`backdrop_capture_compute_tile_lpf`, `fixed_vert_lpf_spc`/`_gen`,
  `fixed_frag_lph_cph`, `fixed_frag_lpf_cpf`) and 32 imageblock functions without
  observed geometry. They are not credited on compile evidence, so they wait for
  a Surface capture after #100; the Surface is known to use `fixed_frag_lph_cph`.
- **N3.4:** the declaration is a draft.
- **N3.5:** on CPU, one pixel (34,115) in `ca-perspective-mixed`, which is one red
  byte off by 1 in two bundles of that capture and leaves 2 keys and 5 draws without
  a replay; and physical display transitions, which have no capture.

The same join over the j4 default-profile replays refuses every portable replay
as not run with the declared quad profile. Evidence: `final-join-5-stage.json`,
`final-join/join5-*`.

### Accepted profile freeze (N3.4, round j6)

The owner accepted the declaration text unchanged on 2026-11-11:
`build/n3/evaluation/profile-freeze.json` (status `accepted`, accepted by the
owner). The draft stays beside it for reference. The join takes the accepted file
as `--profile-freeze`. Rerun on the j5 inputs: N3.1, N3.3 and N3.4 are met;
N3.2 and N3.5 stay open for the reasons above, so N3.6 is open. Evidence:
`final-join-6-stage.json`, `final-join/join6-accepted/`.
