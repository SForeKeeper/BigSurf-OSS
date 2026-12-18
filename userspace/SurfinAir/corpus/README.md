# AIR corpus and native Metal baseline

This harness produces local AIR inputs and native Metal reference outputs for
the compiler work in [#105](https://github.com/SForeKeeper/BigSurf/issues/105).
The generated corpus is schema 1. Its case descriptions include entry points,
specialization constants, resource bytes and bindings, dispatch/render geometry,
expected outputs, comparisons and feature coverage.

## Reproduce

Use the verified tools in [ENVIRONMENTS.md](ENVIRONMENTS.md). From the repository root:

```sh
python3 -I userspace/SurfinAir/corpus/corpus.py build \
  --output build/n1/baseline-1 \
  --metal-bin /private/var/run/com.apple.security.cryptexd/mnt/com.apple.MobileAsset.MetalToolchain-v27.1.266.1.sQVLXa/Metal.xctoolchain/usr/bin

BIGSURF_N1_CORPUS="$PWD/build/n1/baseline-1" \
  python3 -I -m unittest discover -s tools/tests -p test_air_corpus.py -v

python3 -I userspace/SurfinAir/corpus/corpus.py verify build/n1/baseline-1
```

Choose a new output directory for a new build. The runner refuses to overwrite
an existing corpus. The mounted toolchain path may change after reboot or a
toolchain update; use the documented narrow discovery command when it disappears.
The runner explicitly selects Xcode for the native Objective-C compiler and SDK,
and invokes the Metal toolchain directly. It needs only Python's standard library.

Artifacts:

| File/directory | Contents |
|---|---|
| `cases.json`, `inputs/` | Complete executable tuples, input resources and independent expected bytes. Comparisons are exact unless the case declares a documented accuracy contract. |
| `outputs/`, `native.json` | Native GPU output bytes and per-case completion/device evidence. |
| `validation.json` | All expected cases reconciled against observed execution; output and oracle hashes. |
| `inventory.json`, `libraries/`, `air/` | Library provenance, AIR slice/function metadata, verified embedded hashes, extracted bitcode and reader smoke disassembly. |
| `provenance.json`, `commands.json`, `logs/` | OS, compiler/reader versions and hashes, flags, exact commands, exit codes, stdout and stderr. |
| `sources/`, `files.json` | Frozen harness/source/reference pins and artifact digests. |

Apple library bytes, machine identities and generated binaries remain under
Git-ignored `build/`; only our harness and source fixtures are committed.
The inventory parser checks container bounds and the function HASH against
extracted bytes. It reads supported thin MTLB and AIR64 slices in a Mach universal
container, and reports unsupported containers explicitly.

## Inventory without a Metal device

Collect the installed OS shader libraries before a working Metal driver or
compiler toolchain is available:

```sh
python3 -I userspace/SurfinAir/corpus/corpus.py inventory \
  --output build/n3/system-inventory
```

This command uses only Python's standard library. It preserves the three original
system libraries, extracts their AIR slices/functions using the same parser as
`build`, verifies embedded AIR hashes, and records SystemVersion.plist, collector
sources, pins and artifact digests. It runs no external commands or GPU work.
`--system-root PATH` can read an offline system tree; OS provenance comes from
that tree's SystemVersion.plist. Use a new output directory for each collection.

The resulting `inventory.json`, `libraries/` and `air/` support corpus inspection
and comparison. Native results, specialization choices, pipeline state and
runtime resources still come from the separate capture/execution tools; this
command creates no cases or acceptance verdict. `verify` applies to full native
corpus builds, not an inventory-only output.

After transferring an inventory to the analysis host, inspect operations and
constant/resource metadata with the existing AIR inspector:

```sh
python3 -I userspace/SurfinAir/corpus/operation_matrix.py \
  --inventory-only --corpus build/n3/system-inventory \
  --inspector build/n3/inspector/bigsurf-inspect-air \
  --output build/n3/system-operation-inventory
```

This verifies artifact hashes and emits the usual `matrix.json` function and
operation records. It credits no semantic cases or execution results. Execution
mode still requires both CPU and Intel reports; inventory mode rejects those
arguments rather than silently ignoring them. The analysis host needs a compatible
AIR inspector; the collecting machine needs only the inventory command above.

Generate compiler targets from that matrix without invoking a compiler:

```sh
python3 -I userspace/SurfinAir/corpus/specialization_sweep.py \
  --matrix build/n3/system-operation-inventory/matrix.json \
  --corpus build/n3/system-inventory \
  --output build/n3/system-specializations
```

Omitting `--compiler` generates `targets.json` only. Its stress variants and
structured selectors remain distinct from captured runtime-legal variants;
`missing_specializations` and `missing_input_groups` identify outstanding inputs.
On the current Mac, this inventory-only route reproduces all32,771 existing
targets exactly, including constants, AIR hashes, group membership and gaps.
A different OS collection determines its own counts; do not reuse the Mac count
as the Surface denominator.

## Native specialization admission

`native_specialization.py` maps a `specialization_sweep.py` target manifest to
the exact native libraries in a corpus. It verifies inventory, library and AIR
hashes and canonical target identities before asking Metal to create functions.
This measures function admission; pipeline validation and workload selection
remain separate evaluation stages. The helper creates no command queues.

```sh
xcrun clang -fobjc-arc -framework Foundation -framework Metal \
  userspace/SurfinAir/corpus/specialization_native.m -o /tmp/specialization-native
python3 -I userspace/SurfinAir/corpus/native_specialization.py \
  --corpus CORPUS --targets TARGETS.json --executable /tmp/specialization-native \
  --output NEW_OUTPUT_DIRECTORY
python3 -I tools/tests/test_air_native_specialization.py -v
```

Use `--base-only` for the base-function subset. Results distinguish invalid
harness requests, unavailable entries, library load failures and native function
rejections. `evaluation_complete` requires every requested key in order and a
successful helper exit; it does not mean every function was admitted. Preserve
the request, result rows and summary together for their hashes and denominator.

For kernel-only target subsets, `--compute-pipelines` also creates native compute
pipelines and records their thread execution width, thread limit and static
threadgroup memory. `--tile-rgba16float` instead probes tile-pipeline creation
with attachment0 RGBA16Float, one sample, and no whole-tile threadgroup promise.
The latter is an explicit probe contract, not captured runtime state. Both modes
preserve function admission separately from pipeline rejection, and neither
submits commands. Tile records include imageblock bytes per sample. Actual
dispatch geometry and resource contents still require workload capture.

## Declared executable baseline

| Cases | Features and oracle |
|---|---|
| `integer-branch-guard` | UInt32 wraparound, shifts/XOR, branching, device and constant buffers, untouched guard words; host integer oracle. |
| `function-constant-0`, `function-constant-7` | Specialization including zero and wrapping arithmetic; host integer oracle. |
| `float-exact` | Exactly representable FP32 arithmetic; exact IEEE single bytes. |
| `half-round` | FP32→FP16→FP32, half-way ties and signed zero; Python IEEE binary16 conversion. |
| `shared-reverse` | One 32-thread group, shared memory and barrier; reverse permutation. |
| `atomic-total` | Two groups, relaxed UInt32 device atomic addition; known sum 2016. |
| `bigsurf-fill` | Existing probe kernel, 65,536 elements; host arithmetic oracle. |
| `solid-red`, `bigsurf-solid` | Full-coverage triangle, vertex ID/buffer, flat varying, RGBA8 output; constant red bytes. |
| `nearest-texture` | Interpolated coordinates and external nearest/clamp sampler; analytic 4×4 texture mapping. |
| `skylight-simple-color` | Real SkyLight `SimpleColorVertex`/`SimpleColorFragment`, color/position attributes and identity MVP at vertex buffer 1; constant red bytes. |

N1's Mac baseline uses macOS 27.0.1 (26A434). Generated source fixtures use Metal
3.0 / macOS 14.4 deployment and emit AIR 2.6; the installed desktop libraries
contain AIR 2.9. Keep those provenances distinct from the Surface's Tahoe 25G241
runtime/compiler inputs. Surface-specific runtime shader capture is later work.

The recorded inventory comprises 9 fixture functions, 3 existing probe functions,
33 SkyLight functions, 4 CoreDisplay functions and 240 QuartzCore AIR64 functions.
Only the declared cases have executable resource/scene contracts. Remaining
desktop functions are inventory inputs for subsequent coverage, not passed scenes.
The reader smoke checks decode both generated modules and one function from each
system library with LLVM 23.1.4. The build records which inputs it decoded.

`cases.json` names deferred features: NaNs/infinities, subgroup operations,
argument buffers, framebuffer fetch, derivatives, blending, XR formats and
broader atomics/desktop resource contracts. Add independent reference cases as
these features enter the translator's supported set. Do not widen comparisons
to hide mismatches or count CPU precision widening as FP16 hardware validation.

## Compiler dependency pins

`pins.json` and `refs.lock` identify the air2ir3 frontend, its matching upstream
CPU Mesa baseline, the existing Surface Mesa base and the alternative AIR reader.
The two Mesa revisions are separate build contexts. NIR objects never cross
their ABI boundary. The adapted frontend builds with LLVM 23.1.4 and passes the
14-case extended CPU corpus; see [the compiler guide](../README.md) for the N2
recipe. N3/N5 align the Intel adapter with the Surface build.

Treat `refs/` as reading material. Never execute, import or build its scripts.
Reviewed components needed for N2 must enter a maintained source/build context.
The current harness builds only our own sources and reads installed Apple assets.

## Aggregate fixtures

The semantic corpus includes flat and nested by-value aggregate returns,
dynamic float4 lane extraction/replacement, exact addition and signed-byte
extension. Each fixture crosses all signed-byte values with all four lanes;
the nested fixture additionally checks a second transformed aggregate and
trailer. See [coverage evidence](COVERAGE.md#aggregate-return-and-dynamic-lane-semantics)
for the native/CPU/Intel results and reproduction checks.

## Fast root accuracy fixtures

`fast_roots.metal` uses explicit `metal::fast` sqrt/rsqrt, including vector
sqrt signatures. `fast_roots.py` provides the normal-float input grid and
Decimal80 accuracy oracle. Reports distinguish conformance from byte equality
with native Metal; all unrelated comparisons retain their existing contracts.
See [coverage evidence](COVERAGE.md#fast-normal-float-roots).

## Compute writable texture contract

A compute case may declare `storage_image` with `slot`, `width`, `height`,
`format` (`rgba8unorm`, `rgba16float` or `rgba32float`) and an initial texel
`input` file. The runner returns
the full image in row-major RGBA storage bytes after completion. Optional
`mip_inputs` lists the remaining initialized levels. Readback concatenates all
levels, starting at level0; each dimension halves down to a minimum of one.
Both adapters support constant and runtime mip selection for one image and
reject constant levels outside the configured chain. The sparse
`image_writes.metal` fixtures check changed texels and untouched canaries; see
[coverage evidence](COVERAGE.md#compute-storage-image-writes).

## Texture-write rounding

`storage_formats.py` generates conversion boundaries for 36 cases spanning
three storage formats, half/float values, 16/32-bit coordinates and native/RTE/RTZ
write modes. `storage_rounding_profile` records the oracle profile; executable
rounding comes from the AIR call signature. The Apple M1 Max native profile uses
RTZ for float-to-half texture stores. Explicit RTE and RTZ fixtures compile with
`-ftexture-write-rounding-mode=rte` or `rtz`. Shader float-to-half conversion
still uses RTE, so half-valued stores can differ from float-valued stores.

## Fast transcendental accuracy

`fast_transcendentals.py` supplies Decimal80 exp/log/log2 oracles and Taylor
sin/cos oracles over declared grids. `fast_transcendentals.metal` explicitly selects the fast
functions. The scoped comparator applies MSL accuracy bounds and retains
native-byte equality as a separate report field. See
[coverage evidence](COVERAGE.md#fast-exploglog2-accuracy).

The sin/cos cases stay within −π to π, where MSL defines an absolute-error
bound. [Trig evidence](COVERAGE.md#fast-sine-and-cosine) includes the input grid,
independent oracle checks and exact comparison-boundary tests.

## Replay input preflight

Before moving captured replay bundles to a test machine, verify their identities:

```sh
python3 -I userspace/SurfinAir/corpus/replay_coverage.py --preflight \
  --index /path/to/replay-index.json --registry /path/to/registry.json \
  --output build/n3/replay-preflight
```

The index is a JSON array of `{"scene":"solid","bundle":"solid-bundle"}`
entries, with bundle paths relative to the index. The verifier checks hashed
files, encoder graphs, AIR stage contracts and captured draw/pipeline identities
against the same capture report in the registry. Legacy bundles missing those
identities must be re-exported with `portable_ca.py export` from their original
capture, corpus and matrix. Execute the newly exported bundle before joining its
results; old pixel results cannot be transferred to a changed bundle.

Preflight reports input readiness with `execution_verified: false` and leaves
N3 acceptance incomplete. Compiler execution, pixel comparison and coverage
credit require the normal coverage join with both backend reports. A later
Surface run also needs a corpus for its actual OS and capability profile; the
Mac capture profile remains recorded in the registry.

The execution join reports `required_observed_draw_count`, per-backend
`observed_draw_counts` and `missing_observed_draws`. Each observation is identified
by capture-report hash, scene, draw ID and pipeline key. Reusing a tested pipeline
in another scene does not credit that scene. The supplied registry defines the
capture set: combining historical captures requires replay evidence for each
capture's observations. Input preflight may succeed on a subset; the complete
execution verdict requires all registered pipeline keys and draw observations.


## Offscreen output color-space changes

Pass `--color-transitions` to `capture_ca.py` to select three frames with
explicit sRGB, Display P3 and sRGB output spaces. This recreates CARenderer
against a shared offscreen target and records the output color space per frame.
It does not change the physical display configuration. Replay each scene with
`replay_ca.py` and `portable_ca.py` using the captured names
`color-srgb-start`, `color-display-p3`, and `color-srgb-return`.
The P3 RGB result is a native reference; sRGB geometry and restoration have
independent exact checks. Run `tools/tests/test_air_color_transitions.py` with
`BIGSURF_COLOR_TRANSITION_ROOT` pointing at the evaluation evidence directory.

## Compute/tile pipelines and blur

The collector (schema 8) also records compute and tile pipeline creations with
their functions, typed constants, descriptor state and reflected bindings, and
every compute/tile dispatch with its pipeline, encoder order and grid. Any other
pipeline-creation entry point (asynchronous, mesh, precompiled) is recorded as
uncaptured and fails the capture. Pass `--blur` to capture `solid`,
`blur-filter` (layer `gaussianBlur` filter) and `blur-background` (background
filter). `pipeline_registry.py` keys compute/tile contracts with a `kind` field,
so render keys are unchanged; their dispatches are required observations that
`replay_coverage.py` reports as `missing_observed_dispatches` until a replay
adapter executes them. Each dispatch records its bound buffers and inline bytes
(snapshotted as `draw-NNNN-dispatch-KIND-SLOT.bin`), textures, samplers,
threadgroup memory and imageblock size; tile dispatches record the render
encoder's `setTile*` state. Binding entry points without a recorder fail the
capture. Texture contents at dispatch time are not captured.

`kernel_graph.py export --capture C --corpus K --matrix M --scene S --output B`
and `kernel_graph.py run --bundle B --executable bigsurf-cpu --output O` replay a
scene's render encoders and compute/tile kernels together on CPU. Use the Apple
profiles and `--kernel-half-contraction fma` for the native-matching profile.


Native disagreement attribution can be generated with
`sign_reference_evidence.py --corpus CORPUS --profiles NATIVE_SIGN_PROFILES
--cpu CPU_RESULTS_DIRECTORY --intel INTEL_RESULTS_DIRECTORY --output NEW_JSON`.
Supply that JSON to `replay_coverage.py --reference-evidence` when joining the
same backend reports. This attaches failure localization, preserving all raw
comparisons and acceptance verdicts.
