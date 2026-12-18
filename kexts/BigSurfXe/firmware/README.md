# BigSurfXe firmware

BigSurf is source-only, so the GuC firmware blob is **not committed**. This directory holds only:

- `firmware.lock`: one tab-separated row per blob the kext embeds (`name ref commit path size sha256 version
  license`). `name` is the exact string Linux 6.14 xe requests; `ref`/`commit` must equal the `refs.lock` row
  and the checked-out `refs/<ref>` HEAD; `version` is the blob's `WHENCE` entry.
- `LICENSE.xe`: verbatim copy of `refs/linux-firmware/LICENSES/LICENSE.xe` (Intel's redistribution terms for
  the `xe/` blobs), kept next to the lock as the notice for the embedded copy.

The only blob is `xe/lnl_guc_70.bin` (GuC 70.72.1 for Lunar Lake, 348,992 bytes, SHA-256
`0583117763d2721b1b3a96c84d610229c18e644dce3a624b4e0ccc32952f5eaa`). No HuC, GSC or DMC blob is embedded
(display off; HuC/GSC paths empty). Profile `disp` embeds the HuC and the DMC (`../firmware-disp/`).

At build time `tools/preflight-xe.py` (`check_firmware`, build step S3) copies the blob from
`refs/linux-firmware` as data into the build work directory, checks size and SHA-256 against the lock, checks
that `LICENSE.xe` here matches the ref's copy, and refuses a destination inside the repository that Git does not
ignore. Standalone check:

```sh
python3 -I tools/preflight-xe.py firmware --work <new scratch dir>
```

To move to a newer blob, update the `linux-firmware` row in `refs.lock` (ref and commit together), fetch it with
`tools/fetch-refs.sh`, then edit the lock row (commit, size, sha256, version) and refresh `LICENSE.xe`.
