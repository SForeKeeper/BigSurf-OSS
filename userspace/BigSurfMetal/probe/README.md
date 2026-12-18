# D3.7 headless probe

Build only after a passing D3.6 build:

```
python3 -I userspace/BigSurfMetal/probe/build.py --kit <D3.6-build> --metal-bin <mounted-Metal.xctoolchain/usr/bin> --output <new-output>
```

The builder verifies every D3.6 output hash, builds one metallib, copies the bundle into separate ad hoc-signed hardened direct and discovery apps with and without App Sandbox, and verifies the exact entitlement dictionaries. The plugin uses the canonical 32023 system GPUCompiler reader; no extracted Apple reader or global helper is installed. A clean offline process identifies its reader path/UUID and ten symbols, indexes the metallib with the plugin, translates kernel/vertex/fragment through the built translator and validates each SPIR-V module against Vulkan 1.2. Both translation and actual probe processes scrub inherited runtime overrides and create a new private AIR cache before plugin loading; successful translation records an initially empty cache and at least one decoded AIR text file. Output build.json records input hashes, translation and signing evidence. The host reader UUID identifies that host, not the Surface's reader.

Each app's `Contents/MacOS/bsmtl-probe` takes `direct|discovery <absolute-plugin-Mach-O> <absolute-metallib>`. `direct` explicitly loads the supplied plugin and matches BigSurfAccel; `discovery` enumerates Metal and matches the BigSurfAccel registry ID. Direct probe variants set NVMTL_ENABLE within the probe process. Discovery uses separate plain and sandbox app variants with no disable-library-validation entitlement, clears NVMTL_ENABLE, records both Metal discovery APIs and the loaded system image path. Discovery reports absent when the accelerator has not published its MetalPluginName property. The app checks its bundle identity and actual sandbox state, and reports the reader path/UUID/symbol availability. This does not publish registry properties or alter AMFI.

`bsmtl-probe oracle [compute|pixel]` performs the CPU scene margin and output/hash checks; the optional argument deliberately corrupts one expected result and must fail. The GPU route runs 65,536 compute elements and a 256x256 RGBA8 analytic scene and compares every value or pixel byte, reporting SHA-256 on success. A noop Vulkan backend cannot satisfy this GPU oracle. A host without BigSurfAccel reports service absent and cannot establish Metal-device initialization.

This output is not the D2 userland kit schema: the D3.8 guarded remote harness needs an adapter to verify this build.json and push the two app bundles byte-for-byte before launching them inside an already-open D2 window. It must record codesign entitlements, sandbox/container state, GPU result and teardown; it must not alter the existing D2 kit or force a registry/AMFI policy change.
