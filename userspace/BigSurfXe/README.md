# BigSurfXe userspace: `bsxe-xe` and the host fake xe

`bsxe-xe` is the raw xe-uAPI tool (#98). It talks to the BigSurfXe
render node directly, without libdrm, and proves the command streamer, VM_BIND, user exec queues and fences with
`MI_STORE_DATA_IMM` batches. The fake xe is a host-only model of that node, used to test the tool's own logic; it
is never an oracle for hardware behaviour.

```
include/uapi/drm/xe_drm.h   Linux 6.14 xe uAPI, byte-identical to kexts/BigSurfXe/vendor/linux-6.14 (MIT)
include/uapi/drm/drm.h      the drm.h subset bsxe-xe uses, struct bodies and DRM_IOCTL_* copied from drm-kmod (MIT)
include/bsxe_drm_uapi.h     NullMoth's nmx_drm_uapi.h ('N' 0x40-0x44) behind a BigSurf header comment
xetool/                     bsxe-xe: bsxe_xe.c (commands), bsxe_io.h (transport), io_fd.c, io_iokit.c, build.py
fake/                       fake_xe.{h,c} (the model; scope and fault injection in fake_xe.h), io_fake.c
tests/                      fake_xe_tests.c (unit tests of the fake), abi_probe.c, suites.json
                            libdrm_fd_tests.c + libdrm_fd_interpose.{c,h}: the staged libdrm's fd binding
                            libdrm_fd_tests.c + libdrm_fd_interpose.{c,h}: the staged libdrm's fd binding tests
```

`tools/test-xe-userland.py` compiles and runs the standalone host-runnable tests (including `fake_xe_tests`,
`io_iokit_tests`, `io_fd_tests`, `xe_shim_tests`, `bsxe-xe-fake`, `abi_probe`, and `HeadlessTests`).

## Build and test (host only)

```sh
python3 -I tools/test-xe-userland.py
python3 -I userspace/BigSurfXe/xetool/build.py --output build/bsxe-xe-NNN
```

`build.py` uses `DEVELOPER_DIR` (default `/Applications/Xcode.app/Contents/Developer`) and C17 with
`-Wall -Wextra -Werror` and the BigSurfBluetooth warning set. It produces `bsxe-xe-x86_64`, `bsxe-xe-arm64` and
the universal `bsxe-xe` (deployment target `sources.lock` `target macos-min`, 14.4, like B1's libdrm and
Mesa and bsxe-vk; links only libSystem, IOKit and CoreFoundation), and, for tests only,
`bsxe-xe-fake` and `fake_xe_tests` under ASan/UBSan, natively and as x86_64 under Rosetta. The ABI probe runs on
both architectures and the two tables must match. Reports: `build.json`, `tests.json`, `abi.json`.

## Commands

```
bsxe-xe [--device PATH | --iokit] COMMAND [options]       default node /dev/dri/renderD128
  query                         VERSION, GET_PCIINFO, DEVICE_QUERY config/engines/mem regions/GTs, hwconfig size
  store --engine ccs0 --caching wb|wc [--fence syncobj|ufence] [--sdi dword|qword] [--repeat 1..100]
  store-all [--fence ...] [--sdi ...]   store on every listed engine, WB and WC; stops at the first ETIME
  timeout [--fence syncobj|ufence] [--ms 1..1000] [--relative]   requires ETIME at the deadline
  pressure --mib 1..1024 --rounds 1..16  allocate, map, bind, touch, unbind, free; live counters per round
  refusals                      each filtered or unsupported ioctl refusal must return its expected errno
```

Each run prints one JSON line and exits 0 pass, 2 usage, 3 setup failure, 4 timeout (`ETIME`), 5 wrong data
(readback mismatch, refusal errno mismatch, deadline overrun, or a `*-live` counter that differs between the
snapshot after open and the one before close), 6 refused (`EPERM`, `EACCES`, `ENXIO`, `ENOTTY`, `EOPNOTSUPP`,
`ENOTSUP` from a call the test needs).

`store` performs VM_CREATE, two 64 KiB system BOs, GEM_MMAP_OFFSET and the `'N'` MMAP ioctl,
one VM_BIND with two ops (batch at 0x100000, target at 0x200000), EXEC_QUEUE_CREATE, EXEC, then the teardown
MUNMAP x2, GEM_CLOSE x2, EXEC_QUEUE_DESTROY, VM_DESTROY. The batch stores
`0xB5E00000 | class << 16 | instance << 12 | repeat << 4 | i` to dword i < 16; dword 16 must keep its poison.
WB objects bind with Xe2 PAT 1 (1-way coherent, as `xe_vm_bind_ioctl_validate_bo` requires), WC objects with PAT
3 (uncached). With `--fence ufence` the VM_BIND user fence is a word in the tool's memory (a CPU pointer, written
by xe's worker), while the EXEC user fence is the qword at 0x200800 in the target BO: for EXEC, xe takes the sync's
`addr` as a GPU VA in the VM and the ring stores the value there after the batch (`xe_ring_ops.c`); the wait reads
it through the target's CPU mapping and the tool checks the readback. Every wait has a 2 s absolute deadline on `CLOCK_UPTIME_RAW`, the clock NullMoth's `ktime_get()`
reads (`mach_absolute_time`, `bsdcompat/src/nmx_time.c`); a wait interrupted by `EINTR` is retried, which is
exact because the deadline is absolute. `timeout --relative` uses a relative user-fence timeout to show the time
lost when XNU restarts a wait without copying xe's updated timeout out.

`--iokit` uses the user client (provider `BigSurfXeAccel`, type `'BSXD'`, selector 0: scalar in = command word,
struct in/out = the argument block, scalar out = errno). Counters come from `debug.bigsurfxe_uapi_stats` when it
returns the version-1 record (`kexts/BigSurfXe/glue/core/UapiStats.hpp` layout), else from the `BigSurfXeUapi` dictionary on
the `BigSurfXe` service, which the service republishes at most once per second, so such a snapshot is taken again
after 1.5 s.

Fake builds add `--fake SPEC` (options in `fake/fake_xe.h`) and `--mutate opcode|len|value|addr|leak`, the
mutation controls the tests require to be caught.
