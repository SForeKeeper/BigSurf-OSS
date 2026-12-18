# Surface Pro Flex Keyboard on macOS: design

Scope: the Surface Pro Flex Keyboard on the Intel Surface Pro 11 running macOS 26
(`25G241`, x86_64), used attached (SAM/KIP wired) and detached (Bluetooth LE).

Citations are `path:line` into this repository, or into the Git-ignored `refs/`
(pinned in `refs.lock`, read only).

## Summary

- **Attached:** the Flex enumerates on the SAM/KIP stack as keyboard
  `045E:0C8B` and touchpad `045E:0C8D`. An IID 9 pairing child for `0C8F`
  (an `IOHIDDevice` with feature, output and input reports) is implemented in
  `drivers/TypeCover/`.
- **Detached:** importing a bond into `bluetoothd` is blocked by the keychain and
  SIP. Ordinary pairing (Just Works or Secure Connections) cannot work because the
  keyboard needs legacy OOB. **Design: split SMP in the bridge.**
  The bridge does the legacy-OOB pairing with the keyboard. Facing `bluetoothd`, it
  plays a legacy Just Works responder. It swaps the STK in the single
  `LE Enable Encryption` command, then passes the keyboard's real LTK, EDIV, Rand
  and IRK through to `bluetoothd` unchanged. After that, `bluetoothd` owns a genuine
  bond and reconnects without the bridge rewriting any keys.
- **Address:** feature `0x56` carries the controller's public `BD_ADDR`
  with type `0x00`. The keyboard sends `ADV_DIRECT_IND` to that address. That
  forces own-address type *public* on any LE connection to the keyboard.
  `bluetoothd` scans with a random own address.
- **Reconnect:** depends on how `bluetoothd` reconnects bonded LE HID devices:
  an accept-list create-connection, or scanning then connecting. Either way, the
  bridge makes the controller accept the directed advertisement sent to the
  public address.

## Implementation status

Implemented in [`userspace/BigSurfBluetooth/usb/`](../userspace/BigSurfBluetooth/usb/) and described in
[`userspace/BigSurfBluetooth/usb/README.md`](../userspace/BigSurfBluetooth/usb/README.md):

- **Automatic pairing in the bridge process.** `bigsurf-btusb` watches
  `045E:0C8F` with `IOHIDManager` matching/removal callbacks
  (`BTUSBFlexHID.m`). On every attach it runs the `0x70` → `0x56` → `0x6E`
  exchange using the public address learned from `Read BD_ADDR`. It pairs
  when the keyboard reports no host pairing, when the bridge has no
  `flex-keyboard` record or the record names another keyboard, or when the
  record is `stale` (`bluetoothd`'s stored bond was rejected on reconnect, as
  after a Windows re-pair). Otherwise it skips. It allows one pairing per
  attach and backs off for 10 minutes after 3 failures. The TK goes to the
  core in process and to the keyboard in `0x6F`, and nowhere else.
  `bigsurf-flex-oob` remains as a `status` diagnostic.
- **Connection tracking and split SMP:** connection tracking; public own address
  for `0x200d` and `0x2043` toward the keyboard, directly or through the accept
  list; a persistent static random address; synthetic `ADV_IND`/`SCAN_RSP`,
  legacy or extended, while armed; split SMP with in-place 1:1 PDU substitution
  and a single `0x2019` STK rewrite. In addition, the bridge solves for its
  `bluetoothd`-side `Srand` when `bluetoothd`'s initiator address is not the one
  it predicted (possible because Just Works/passkey `c1` is invertible with a
  known key). This removes dependence on which address `bluetoothd` believes it
  used, as long as it is one of: public, the bridge's static random, a host
  `0x2005` address, or the local RPA.
- **Host tests** (`usb/tests/BTUSBFlexTests.c`, `usb/tests/FlexOracle.h`,
  `flex_core_transcript` in `usb/tests/BTUSBTests.c`) cover:
  - Linux `c1`/`s1` vectors and the `c1` inverse;
  - an independent oracle keyboard and an oracle `bluetoothd`, paired through the
    module and through the production USB core: bond, packet-credit balance,
    unchanged NOCP, STK rewrite and pass-through of the keys;
  - the Just Works and passkey variants, and the predicted-address-wrong variant;
  - wrong TK (both ways), unknown initiator address, missing OOB, disconnect,
    timeout or reset mid-pairing, and expiry;
  - non-target devices left untouched, accept-list rewrite, marking a bond stale
    and clearing it;
  - store permissions, symlinks and hard links;
  - attach decision, backoff and TK wiping;
  - secrets absent from logs.
- **Connection parameters:** create connections toward the keyboard (by address,
  or through an accept list holding only the keyboard) and `bluetoothd`'s LE
  Connection Update on its handle carry 7.5–11.25 ms, latency 4, 2 s; the link's
  parameters are logged from LE Connection (Update) Complete.
- **Stale bond while attached:** after `skip: bonded` the bridge waits 60 s for
  an encrypted link; connection attempts with no encrypted link mark the bond
  stale and re-pair in the same attach; no attempt at all keeps the bond.
- **Not implemented:** a detach helper, and rewriting the scan own address
  (§4, scan-then-connect case).

Assumptions that require live Surface hardware verification:

1. `bluetoothd` connects to a keyboard known only from the synthetic
   advertisement. A first pairing may still need one click on **Connect** in
   System Settings › Bluetooth after detaching.
2. `bluetoothd` accepts a legacy Just Works bond for a HID keyboard even when it
   asks for SC and MITM. If not, the fallback is `BTUSB_FLEX_PASSKEY`, which
   would need a user-visible passkey prompt.
3. `bluetoothd` initiates pairing (`Pairing Request`) on the connection, or the
   keyboard sends a `Security Request`, and its initiator address matches one of
   the bridge's candidates (`initiator address matched ...` in logs).
4. After `0x6F` and detach, the keyboard advertises to the public address and
   accepts a `CONNECT_IND` from it, with `OOB = 1` in its response.
5. Reconnect: `bluetoothd`'s reconnect Create Connection names the keyboard or
   uses the accept list with the keyboard on it so the public-address rewrite
   applies.
6. A rejected stored bond surfaces as an Encryption Change failure or a
   `0x05`/`0x06`/`0x3d` disconnect.
7. The root bridge may open the vendor-page `0C8F` device through `IOHIDManager`
   without a TCC prompt, and `0x6E` arrives as an input report through the
   manager callback.

## 1. Attached mode

### What exists

- The Intel SP11 (`MSHW0583`) uses Linux's `ssam_node_group_sp9`. It registers
  KIP HID IIDs 1, 2, 3 and 5 only, not 9
  (`refs/linux/drivers/platform/surface/surface_aggregator_registry.c`). The
  `sp11-linux` patch adds node `ssam:01:15:02:09:00` for the ARM SP11
  (`refs/sp11-linux/kernel/sp11-flex-bt-oob-pairing.patch`), and the SP12 Intel
  patch adds the same IID 9 node
  (`refs/sp12-linux/dkms/patches/0001-surface-aggregator-registry-add-surface-pro-12-intel.patch`),
  showing Intel SAM firmware also exposes IID 9 on the KIP hub (TC `0x15`, TID `2`).
- BigSurf's transport uses the same TC/TID and CIDs as Linux `surface_hid`
  (`SSH_TC_HID 0x15` in
  `drivers/TypeCover/BigSurface/BigSurface/BigSurface/SurfaceSerialHub/SerialProtocol.h`,
  and `SSH_TID_SECONDARY`). Get-feature goes through `getResponseCapacity`;
  set-feature and output go through `submitCommandAndWaitACK`
  (`SurfaceHIDNub.cpp`).
- **The pairing child is implemented** in `drivers/TypeCover/` (see
  [`drivers/TypeCover/Flex.md`](../drivers/TypeCover/Flex.md)):
  - `SurfacePairingDevice = 0x09` in `SurfaceHIDNub.hpp`.
  - Event registration for IID 9 happens only when the child is published, and
    events are routed in `SurfaceHIDNub.cpp`.
  - The child is created as `"Surface Flex Pairing"`, optional and fail-closed,
    in `SurfaceHIDDriver.cpp`.
  - Identity checks require `045e:0c8f`, and every top-level application
    collection must be on page `0xFFF4` (`SurfaceHIDDevice.cpp`).
  - `IOHID` `getReport` (feature) and `setReport` (feature and output) are wired
    to SAM; no synthetic neutral reports are sent to it.
  - Host test: `drivers/TypeCover/tests/hid/PairingTests.py`.

### Notes and limits

- **Descriptor check on hardware:** boot with the Flex attached and confirm
  `TypeCoverPairingPublished = Yes`, `TypeCoverPairingEventsReady = Yes` and the
  child's `ReportDescriptor`. If identity fails closed on a real descriptor,
  update `pairingDescriptorIdentity` and add a matching fixture.
- **Userspace `IOHIDManager` sequence** (`0x045E:0x0C8F`, running as root):
  - `IOHIDDeviceGetReport(kIOHIDReportTypeFeature, 0x70)` to read capability.
  - `IOHIDDeviceSetReport(Feature, 0x56, addr[6] LE + type)` to send the host
    address.
  - Input-report callback waiting for `0x6E`: keyboard address in LE byte order,
    plus flags (bit 0 random, bit 1 `HostPairingExists`).
  - `IOHIDDeviceSetReport(Output, 0x6F, kbdaddr[6] + type + TK[16])` to send the
    pairing key (TK generated with `SecRandomCopyBytes`, never printed or written
    to disk).
- **Known limit:** the HID subtree, and so the pairing child, is created at
  boot. Swapping covers requires a reboot.

## 2. Detached mode

### What the keyboard requires (established on Linux)

- It never advertises for pairing to an unknown host. It pairs over the wire,
  using the TK as an **LE legacy OOB** key (`refs/sp11-linux/docs/BLUETOOTH.md`).
- Its IO capability is DisplayOnly and it requires MITM. Without OOB, no
  association model can work. Requesting Secure Connections leaves the TK unused.
- Its address is LE static random.
- Once bonded, it sends `ADV_DIRECT_IND` to the host's **public** identity.
- Pairing also works while attached (`--no-detach`). While attached and bonded,
  the LE link also comes up.
- Windows re-keys the keyboard on its own schedule; a stale bond fails silently.
- Over Bluetooth the touchpad is PID `0x0C7A` and needs a 7.5–11.25 ms
  connection interval for smooth motion.

### What `bluetoothd` offers on macOS

- LE keys live in the System keychain through `BTKCSetLEData` / `BTKCCopyLEData`
  under access group `com.apple.bluetooth` (entitled, sysbound items). Device
  metadata is in `/Library/Bluetooth/com.apple.MobileBluetooth.ledevices.paired.db`.
- OOB support covers BR/EDR (C192/R192) and **LE Secure Connections** OOB
  (C256/R256) only; there is no public legacy-OOB TK path.
- With SIP enabled (`csr-active-config = 00000000`), third-party binaries cannot
  hold `bluetoothd`'s private keychain entitlements.

### 2a. Bridge-side SMP (split SMP): chosen design

The bridge sits between `bluetoothd` and the controller and sees every command,
event and ACL packet (`userspace/BigSurfBluetooth/usb/BTUSBCore.c`). For one
armed peer (keyboard address and type from `0x6E`, plus the TK), it terminates
SMP on L2CAP CID `0x0006` and runs **two independent legacy pairings over the
one physical link**:

| Step | `bluetoothd` ↔ bridge (fake keyboard) | bridge ↔ keyboard (real) |
| --- | --- | --- |
| Request | gets `bluetoothd`'s Pairing Request `preq_b` | sends `preq_k` in place of it: the same key-distribution fields, OOB flag 1, AuthReq Bonding\|MITM, no SC/KP/CT2 |
| Response | after the keyboard answers, sends fake `pres_b` to `bluetoothd`: IO cap NoInputNoOutput, OOB 0, AuthReq Bonding (no MITM/SC), key distribution copied from `pres_k` | gets `pres_k` and does not forward it |
| Confirm | gets `Mconfirm_b`; replies `Sconfirm_b = c1(0, Srand_b, preq_b, pres_b, iat_b, ia_b, rat, ra)` once the keyboard's confirm is in | sends `Mconfirm_k = c1(TK, Mrand_k, preq_k, pres_k, iat_k, ia_k, rat, ra)` in place of `Mconfirm_b`; gets `Sconfirm_k` |
| Random | gets `Mrand_b`; sends `Srand_b` once `Sconfirm_k` checks out | sends `Mrand_k` in place of `Mrand_b`; gets `Srand_k` and checks it |
| Encrypt | `bluetoothd` issues `LE Enable Encryption` (`0x2019`, EDIV=0, Rand=0, LTK=`STK_b`) | **the bridge rewrites the LTK field to `STK_k = s1(TK, Srand_k, Mrand_k)`** |
| Distribution | the keyboard's Encryption Info, Central Identification, Identity Info, Identity Address and Signing PDUs pass through unchanged; `bluetoothd`'s own keys pass through to the keyboard unchanged | (the same link) |

Why this works cleanly with `bluetoothd`'s SMP state machine:

- `bluetoothd` sees one self-consistent responder doing legacy Just Works.
- The controller does all link encryption, so `bluetoothd` sees only
  `Encryption Change` with a success status.
- After encryption, the keyboard's real LTK, EDIV, Rand and IRK reach
  `bluetoothd` verbatim. `bluetoothd` stores a real bond, and later
  reconnections need no bridge key rewriting.
- **Packet credits balance with no extra accounting:** each SMP PDU that
  `bluetoothd` sends toward the keyboard (Request, Confirm, Random) is replaced
  in place by one bridge PDU of the same length on the same handle. Legacy SMP
  PDUs are at most 17 + 4 bytes, fitting in one LE ACL fragment.
- **Addresses in `c1` differ per leg:** `ia_b`/`iat_b` is the own address
  `bluetoothd` believes it used; `ia_k`/`iat_k` is the address actually used
  (public when rewritten).
- **Crypto:** AES-128 ECB from CommonCrypto, with `c1`/`s1` per Bluetooth Core
  Vol 3 Part H 2.2.3/2.2.4, tested against Linux `net/bluetooth/smp.c` vectors.
- **Failure paths:** a Pairing Failed from either side is translated to the
  other. Keyboard-side failures, timeouts and disconnects disarm the session.
  The bridge avoids repeatedly dropping the link while attached (which causes
  the keyboard to reboot roughly every 12 s).
- **Secrets:** TK, confirm and random values, STK and LTK are never logged.
  `0x2019`, `0x201a` and `0x2027` are redacted in `BTUSBCore.c`.

Fallback if `bluetoothd` rejects unauthenticated Just Works for a keyboard: use
IO cap `DisplayOnly` on the fake response to trigger Passkey Entry, where the
`bluetoothd` leg uses `TK = passkey`.

### 2b. Rejected alternatives

- **Keychain bond import:** blocked by SIP and `com.apple.bluetooth` restricted
  entitlements; editing the `.paired.db` file alone leaves a device with no keys.
- **Plain `bluetoothd` pairing:** DisplayOnly + required MITM rules out Just
  Works and Passkey, and `bluetoothd` has no legacy-OOB TK path.
- **Bridge-held LTK rewriting every reconnect:** unnecessary once split SMP
  passes the real distributed keys through to `bluetoothd`.

### Risks

- `bluetoothd` may reject legacy Just Works or require SC (fallback: Passkey).
- `bluetoothd` may not connect to a device seen only in synthetic reports.
- Dual-booting Windows may re-key the keyboard (recovered by re-pairing).
- The keyboard may hold the BLE link while attached, producing duplicate input.
- The detached touchpad may stay in mouse mode because macOS has no PTP driver
  for BLE HID (`0C7A`).

## 3. Which Bluetooth address

- **Send the controller's public `BD_ADDR` in feature `0x56`, type `0x00`.**
  The tool reads it at run time from the bridge's `Read BD_ADDR` (`0x1009`)
  reply or `system_profiler SPBluetoothDataType`.
  - Both Linux tools send the public address with type `0x00`, and Windows bonds
    are tied to the adapter's public address.
  - The Intel controller's address comes from its own OTP (do not derive it from
    the Wi-Fi MAC; that workaround is Qualcomm-specific).
- **The keyboard directs adverts to that public address.** `ADV_DIRECT_IND`
  accepts a `CONNECT_IND` only from `TargetA`, so the initiator must connect
  with own address type *public*.
- **`bluetoothd`** scans with own address random (`0x200b … 01 00`) and never
  sets one; the bridge injects a persistent, deterministic static random address
  for it and rewrites `0x200d`/`0x2043` own-address type to *public* when
  connecting to the keyboard (or through an accept list containing it).

## 4. Reconnect on detach, and haptics at poweroff

- **macOS reconnect:** whether `bluetoothd` reconnects bonded LE HID devices via
  an accept-list Create Connection (filter policy 1) or by scanning then
  connecting determines whether the public-address rewrite on Create Connection
  suffices or whether scanning must also use own address public while the
  keyboard is bonded and disconnected.
- **Haptics after poweroff:** on Linux, the attached touchpad's haptic clicking
  can continue after a *battery* poweroff (believed to be EC/pogo power
  hand-off). Workarounds are detaching the keyboard or powering off on AC. Avoid
  Bluetooth-blocking guards, which can trigger a 12 s reboot loop.

## 5. Hardware test plan (bounded)

### Experiment 1: read the attached Flex (no pairing)

1. Attach the Flex before boot with the bridge in service mode (`-v`).
2. Collect `ioreg -lw0 -c SurfaceHIDDevice` and record `"Surface Flex Pairing"`,
   `ProductID 3215`, `ReportDescriptor`, `MaxFeatureReportSize`,
   `MaxOutputReportSize`, `TypeCoverPairingPublished`, and
   `TypeCoverPairingEventsReady`.
3. Run `bigsurf-flex-oob status` (feature GET `0x70`, feature SET `0x56` with
   public `BD_ADDR` type 0, wait up to 20 s for `0x6E`; never sends `0x6F`).
4. Power-cycle a bonded BLE peripheral (e.g. a BLE mouse) and inspect bridge log
   lines for `0x2005`, `0x200b`, `0x200c`, `0x200d`, `0x2043`, `0x2010`,
   `0x2011`, `0x2041`, and the presence of `0x2019` (parameters redacted).

### Later experiments (in order, each bounded)

- **Experiment 2: connect, no TK.** Record whether the link comes up,
  `bluetoothd`'s Pairing Request fields, and the keyboard's response to plain
  SMP. One attempt.
- **Experiment 3: split-SMP pairing while attached.** Verify a stored bond in
  System Settings, typing over BLE after detaching, and zero leaked secrets in
  logs. At most 2 attempts.
- **Experiment 4: reconnect.** Detach and reattach 3 times, plus one reboot and
  one bridge restart. Record reconnect latency and whether input duplicates
  while attached.
- **Experiment 5: observe only.** Note detached touchpad mode and haptics after
  one battery poweroff.
