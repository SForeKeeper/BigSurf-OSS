# Fresh installation

A fresh installation puts macOS on the Surface's internal disk next to Windows. The tracked tools handle two parts of
it, and neither names a particular device: the target is identified by arguments and by a local, Git-ignored device
facts file.

- **OpenCore on a target ESP**: `tools/surface.py esp seed` copies the booted ESP's OpenCore to the ESP recorded
  as `internal_disk.esp`.
- **Inside the new macOS**: `tools/provision.py` installs every BigSurf component listed in a local provision manifest
  (generated from [`config/provision-manifest.template.json`](../config/provision-manifest.template.json) or supplied
  with `--manifest`) and turns off automatic macOS updates.

Partitioning, erasing and the macOS installer are done by hand, with Apple's and Microsoft's own tools.

## Device facts file

Copy [`config/surface-access.example.json`](../config/surface-access.example.json) to a local, Git-ignored file
(mode `0600`) to hold this device's values. Every Surface tool reads it. A tool whose required value is missing stops
with the key it needs and writes nothing; it never falls back to "the first disk" or to a default.

| Key | Meaning |
| --- | --- |
| `host`, `user`, `sudo_password` | ssh alias of the Surface, the account, and its password (piped to `sudo -S`, never printed) |
| `internal_disk.esp` | partition GUID of BigSurf's ESP on the internal disk: the only partition `esp seed` writes, and the ESP `install --esp int` opens |
| `external_disk.esp` | partition GUID of BigSurf's ESP on the external boot disk (`install --esp ext`) |
| `*_disk.disk_guid`, `*_disk.size`, `*_disk.block_size` | the disk's GPT disk GUID, its size in bytes and its block size |
| `*_disk.partitions[]` | one object per GPT entry: `number`, `guid`, `type` (GPT type GUID), `start` and `size` in blocks, `gpt_name`, `volume` (volume name), `data_volume` (APFS Data volume), `role` (`windows-esp`, `msr`, `windows`, `macos`, `bigsurf-esp`) |

Only `esp` is read by the tools today. The other keys record the layout that the hand-run steps check against, so that
layout lives here and nowhere else. The old flat `"esp": {"internal": …, "external": …}` entry is refused, with a
message naming its replacement.

Example (placeholder values):

```json
{
 "host": "surface-alias",
 "user": "owner",
 "sudo_password": "…",
 "internal_disk": {
  "esp": "00000000-0000-4000-8000-000000000005",
  "disk_guid": "00000000-0000-4000-8000-0000000000d0",
  "size": 512110190592,
  "block_size": 512,
  "partitions": [
   {"number": 1, "guid": "00000000-0000-4000-8000-000000000001", "type": "C12A7328-F81F-11D2-BA4B-00A0C93EC93B",
    "start": 2048, "size": 532480, "gpt_name": "EFI system partition", "role": "windows-esp"},
   {"number": 4, "guid": "00000000-0000-4000-8000-000000000004", "type": "7C3457EF-0000-11AA-AA11-00306543ECAC",
    "start": 400000000, "size": 195000000, "volume": "Macintosh HD", "role": "macos"},
   {"number": 5, "guid": "00000000-0000-4000-8000-000000000005", "type": "C12A7328-F81F-11D2-BA4B-00A0C93EC93B",
    "start": 995000000, "size": 2097152, "gpt_name": "BSESP", "role": "bigsurf-esp"}
  ]
 },
 "external_disk": {
  "esp": "00000000-0000-4000-8000-0000000000e1",
  "partitions": [
   {"number": 1, "guid": "00000000-0000-4000-8000-0000000000e1", "type": "C12A7328-F81F-11D2-BA4B-00A0C93EC93B",
    "role": "bigsurf-esp"}
  ]
 }
}
```

`BSESP` is BigSurf's GPT name for an ESP of its own, not a device value: the root helper
(`tools/surface-esp-helper.sh`) opens an internal-disk ESP read-write only when it carries that name or booted.

## OpenCore on the target ESP

From the system booted through the external OpenCore, with the lease held:

```sh
python3 -I tools/surface.py esp seed --esp <internal_disk.esp> --dry-run
python3 -I tools/surface.py esp seed --esp <internal_disk.esp> --lease-holder <holder>
```

`--esp` must equal `internal_disk.esp`. The seed refuses a partition that is the booted ESP, is not named `BSESP`,
holds `EFI/Microsoft` (the Windows ESP is never opened read-write), is neither empty nor an internal ESP it seeded
before, or when OpenCore published no `boot-path`. Every file is hash-checked on both sides; a rerun writes
nothing.

## First firmware entry

The firmware must start the seeded `\EFI\OC\OpenCore.efi` first. Either way works:

- From Windows started by the firmware itself (the external disk unplugged, so OpenCore's
  `RequestBootVarRouting` does not redirect the write), elevated:
  `bcdedit /copy {bootmgr} /d "BigSurf OpenCore"`, then on the new identifier
  `bcdedit /set {id} device partition=X:` (a temporary drive letter on the target ESP) and
  `bcdedit /set {id} path \EFI\OC\OpenCore.efi`, and
  `bcdedit /set {fwbootmgr} displayorder {id} /addfirst`. Remove the drive letter afterwards.
- From OpenCore's UEFI shell: `fsN:\EFI\BigSurf\entries.nsh fsN` (written by `surface.py fallbacks setup`, and by
  `esp seed` on the target ESP) adds the entry with `bcfg boot add 0`.

## First boot: `provision.py seed`

`provision.py seed` prepares the new system before it is first used, from another running macOS (the external
system), so it comes up with Remote Login on and the root-level components installed.

```sh
python3 -I tools/provision.py seed --volume "<Data volume mount point>" --authorized-key ~/.ssh/<key>.pub
python3 -I tools/provision.py seed --remove --volume "<Data volume mount point>"
python3 -I tools/provision.py seed --payload-out <new folder> --authorized-key ~/.ssh/<key>.pub
```

The host builds one payload from the manifest: the steps a root process can run with no one logged in (kinds
`updates`, `pmset` and `files`, every file hash-checked), `tools/provision-firstboot.sh`, its LaunchDaemon and the
public key. Every other component is listed as "remaining over ssh". `--volume` copies the payload to the
running macOS named in the device facts file. There `tools/provision-seed.sh` writes it, as root, onto the
unbooted system's Data volume, under `Library/Application Support/BigSurf/provision/` and
`Library/LaunchDaemons/org.bigsurf.provision-firstboot.plist`. The seeder refuses the running system's volume or
container, a volume without a macOS Data layout, a BigSurf role file other than `fresh-install`, and a symbolic
link on the way. It never writes outside the volume, and it turns ownership on so that launchd accepts the plist.

At each boot, and every 60 s until it has finished, the daemon:

1. turns Remote Login on (`launchctl enable` and `bootstrap` of `com.openssh.sshd`, so no `systemsetup` and no
   TCC prompt);
2. runs the payload's steps, reading each one back first;
3. once Setup Assistant has created the first account (uid 501 or above, with a home folder), adds the key to
   that account's `~/.ssh/authorized_keys`;
4. writes `provision.status` (`OK`, `WAITING …` or `FAILED step N <id>`, followed by the remaining components) and
   logs each step and its rc to `provision.log`;
5. after `OK`, removes its plist and the payload. The log and the status file stay.

The ssh run afterwards reads the same values back and finds those steps done. `--payload-out` writes the same
payload as a folder with `Install BigSurf.command`. A double-click in Terminal runs the same steps on the running
system through `sudo`, and the key goes to the user who ran it.

What stays in the ssh run: the AuxKC kexts, the Wi-Fi and Bluetooth packages, user agents, boot-args and
reboots. `kmutil load --no-authorization` has not been shown to work from a daemon before anyone has logged in,
so the AuxKC kexts are not in the payload. Kexts that OpenCore injects need nothing.

Order: seed **after the macOS installer has finished**, from the external system, before the new system is
used. Apple does not document whether files placed on an empty APFS volume survive the installer, which sets up
its own System and Data volume group there, so do not seed before the install.

## Inside the new macOS

Set `host`, `user` and `sudo_password` for the new account in your local device facts file, then:

```sh
python3 -I tools/provision.py --plan
python3 -I tools/provision.py --host <alias>
python3 -I tools/provision.py --check-running --host <alias>
```
