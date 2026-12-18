# bigsurf-btctl radio smoke tests

`bigsurf-btctl` is the administrator HCI client for the BigSurfBluetooth packet
user client. Its transport commands (`status`, `reset`, `version`, `accept`,
`cmd`, `events`, `power`), the kernel ABI and the build are described in
[kexts/BigSurfBluetooth/README.md](../../kexts/BigSurfBluetooth/README.md#administrator-client-bigsurf-btctl).
This file covers the three bounded radio smoke tests against a Linux (BlueZ)
peer.

```sh
python3 -I tools/build-be201-bluetooth-client.py --output build/bt-hci-client-NNN
sudo bigsurf-btctl le-scan [--seconds 1..30] [--passive]        # default 10 s, active
sudo bigsurf-btctl inquiry [--seconds 1..30]                    # default 10 s
sudo bigsurf-btctl le-advertise [--seconds 1..60] [--name NAME]  # default 20 s, "BigSurf-BT"
```

`-v` prints every queue record, including the raw discovery events.
`--timeout-ms` (2500–30000) bounds each command's response wait; without it
the reset waits 8000 ms and other commands 5000 ms.

## One binding per test

Closing a bound client detaches its callbacks while healthy controller firmware
and the kext-owned DMA rings stay online. A new binding waits up to 2 s for old
DMA completions and Command Complete/Status responses, preserving actual command
credits, then starts a fresh consumer token namespace without downloading firmware.
Each test starts with HCI Reset (the serialized reset path; status 0 and a
generation advance are required, as in `reset`), sends one command at a time
(`MaxInFlight` 1, with the controller's command credits enforced by the kernel
and `Busy`/`NoResources` retried as for every command), waits for each Command
Complete/Status within the kernel's 2 s response deadline, runs a bounded radio
window and then disables the radio. Request `power on` only when status is not
Online. Transport faults and explicit power/reset paths keep their teardown rules.

Once the enable command has been submitted, the test owes a disable command.
It is still sent when the window ends with a malformed report, a stale or
invalid record, or SIGINT/SIGTERM (the exchange in progress is finished
first). It is not sent if the enable was rejected or if a command is still
unanswered, because a second command would break `MaxInFlight` and the
controller's credit. Unanswered work keeps its kernel deadlines after close;
closing alone does not disable the radio. The disable command is also not sent
once the transport has left Online.

## Command sequences

Opcodes and layouts are from Linux `include/net/bluetooth/hci.h`. Every
command below except Inquiry must return a Command Complete of exactly the
listed size on success; a failure may carry only the status or come as Command
Status, and exits 6.

Prologue (all three tests):

| Command | Parameters | Linux |
| --- | --- | --- |
| HCI Reset `0x0c03` | — | `hci_reset_sync` |
| Set Event Mask `0x0c01` | `ff ff fb ff 03 40 00 20` | `hci_set_event_mask_sync`, dual-mode: base mask, Flow Specification Complete and Inquiry Result with RSSI (byte 4), Extended Inquiry Result (byte 5), LE Meta (byte 7) |

The reset default event mask (`0x00001fffffffffff`) lacks LE Meta and
Extended Inquiry Result, so without this command no LE report or EIR would be
delivered.

`le-scan`:

| Command | Parameters | Linux |
| --- | --- | --- |
| LE Set Event Mask `0x2001` | `1f 10 00 00 00 00 00 00` | `hci_le_set_event_mask_sync`: reset default (`0x1f`, includes LE Advertising Report) plus LE Extended Advertising Report |
| LE Set Scan Parameters `0x200b` | type (`01` active, `00` with `--passive`), interval `0x0010`, window `0x0010`, public, accept all | `hci_le_set_scan_param_sync` |
| LE Set Scan Enable `0x200c` | `01 01` (filter duplicates) | `hci_le_set_scan_enable_sync` |
| *window* | `--seconds` | |
| LE Set Scan Enable `0x200c` | `00 00` | |

If LE Set Scan Parameters returns Command Disallowed (`0x0c`), and only then,
the test switches to LE Set Extended Scan Parameters `0x2041`
(`00 00 01 <type> 10 00 10 00`: public, accept all, 1M PHY) and LE Set Extended
Scan Enable `0x2042` (`01 01 0000 0000`, disabled with `00 00 0000 0000`), as
`hci_le_set_ext_scan_param_sync` and `hci_le_set_ext_scan_enable_sync` send
them. Legacy and extended commands are never mixed after a legacy one is
accepted (the HCI test specification forbids it; see the comment in Linux
`hci_le_read_adv_tx_power_sync`).

LE Advertising Reports (LE Meta `0x02`) and LE Extended Advertising Reports
(`0x0d`) are parsed as Linux `hci_le_adv_report_evt` and
`hci_le_ext_adv_report_evt` parse them. The output lists each unique peer
(address and address type) with its last RSSI, the legacy event types or
extended event-type bits seen, the report count and the Complete (`0x09`) or
Shortened (`0x08`) Local Name. A later shortened name never replaces a
complete one. The name is found in the AD data with the `eir_get_data` rules:
parsing stops at a zero length or an element that overruns the data.

`inquiry`:

| Command | Parameters | Linux |
| --- | --- | --- |
| Write Inquiry Mode `0x0c45` | `02` (extended) | `hci_write_inquiry_mode_sync` |
| Inquiry `0x0401` | LAP `33 8b 9e` (GIAC `0x9e8b33`), Inquiry_Length, `00` (unlimited responses) → Command Status | `hci_inquiry_sync` |
| *window* | until Inquiry Complete (`0x01`), at most Inquiry_Length × 1.28 s + 3 s | `hci_inquiry_complete_evt` |
| Inquiry Cancel `0x0402` | — (only without Inquiry Complete) | `hci_stop_discovery_sync` |

Inquiry_Length is `--seconds` / 1.28 rounded, between 1 and 23 (10 s is 8, or
10.24 s; 30 s is 23, or 29.44 s). Inquiry Result (`0x02`, 14-byte entries, no
RSSI), Inquiry Result with RSSI (`0x22`, exactly 14- or 15-byte entries) and
Extended Inquiry Result (`0x2f`, 254-byte entries with 240 bytes of EIR) are
parsed as `hci_inquiry_result_evt`, `hci_inquiry_result_with_rssi_evt` and
`hci_extended_inquiry_result_evt` parse them. Each peer is printed with its
RSSI, class of device and EIR name. A missing Inquiry Complete is cancelled
and exits 5; a nonzero Inquiry Complete status exits 6.

`le-advertise`:

| Command | Parameters | Linux |
| --- | --- | --- |
| Read BD_ADDR `0x1009` | — → status + 6 bytes, printed | `hci_read_bd_addr_sync` |
| LE Set Advertising Parameters `0x2006` | interval `0x00a0`–`0x00f0` (100–150 ms), `ADV_NONCONN_IND` (`03`), public, no peer, channels `07`, no filter | `hci_enable_advertising_sync` |
| LE Set Advertising Data `0x2008` | 32 bytes: length, Flags `02 01 06`, Complete Local Name `len 09 name`, zero padding | `hci_set_adv_data_sync` |
| LE Set Advertising Enable `0x200a` | `01` | `hci_enable_advertising_sync` |
| *window* | `--seconds` | |
| LE Set Advertising Enable `0x200a` | `00` | `hci_disable_advertising_sync` |

Flags are LE General Discoverable and BR/EDR Not Supported, since no BR/EDR
host runs. A name may have 1–26 printable ASCII characters, which fills the 31
legacy data bytes. A BD_ADDR of all zeros is reported as a warning.

If LE Set Advertising Parameters returns Command Disallowed, the test uses
set 0 of the extended commands instead, as `hci_setup_ext_adv_instance_sync`,
`hci_set_ext_adv_data_sync` and `hci_enable_ext_advertising_sync` do:
LE Set Extended Advertising Parameters `0x2036` (legacy `ADV_NONCONN_IND` PDU,
properties `0x0010`, same interval and channels, public, TX power `0x7f` "no
preference", 1M/1M PHY, SID 0; returns status and the selected TX power),
LE Set Extended Advertising Data `0x2037` (`00 03 01 len AD`: complete, no
fragmentation) and LE Set Extended Advertising Enable `0x2039`
(`01 01 00 0000 00`, disabled with `00 01 00 0000 00`).

## Intel vendor initialization

None is sent. Linux `btintel_bootloader_setup_tlv` ends by sending the Intel
event mask `0xfc52` (`87 0c 00 00 00 00 00 00`), and its comment says the
device works correctly without those vendor events and that setup must not
fail on them. The kernel has already loaded firmware and DDC, and Linux
itself runs `hci_init` (HCI Reset first) after `btintel` setup. Linux sets
`HCI_QUIRK_STRICT_DUPLICATE_FILTER` and `HCI_QUIRK_SIMULTANEOUS_DISCOVERY` for
these controllers (`btintel_pcie_setup_internal`). Strict duplicate
filtering means one report per address and event type for each scan enable,
so the RSSI shown is the first sample of each event type.

Write LE Host Supported (`0x0c6d`, Linux `hci_set_le_support_sync`) is not
sent. It sets only the LE Supported (Host) LMP feature bit that BR/EDR remote
features report; LE scanning and advertising commands do not depend on it.

## Output and exit codes

The tests print one line per command (`name opcode=… status=…`; with `-v`,
the full event), the peer list and a summary such as
`le-scan peers=2 reports=3 legacy_reports=3 extended_reports=0 malformed=0
dropped_peers=0 commands=legacy scan_type=active`, then the final client
Status. Exit codes are those of the other commands: 0 success (also when no
peer was found), 1 usage, 2 not root, 3 transport/IOKit failure or an
interrupt, 4 protocol violation (including any malformed discovery event, after
the radio has been disabled), 5 timeout (including a missing Inquiry
Complete), 6 HCI status. At most 64 peers are kept, and the rest are counted
in `dropped_peers`.

## Linux peer (BlueZ)

- `le-scan`: on the peer, `btmgmt power on`, `btmgmt le on`,
  `btmgmt name <name>`, `btmgmt advertising on`. BlueZ places the local name
  in the scan response, so keep the default active scan to see it.
- `inquiry`: `btmgmt bredr on`, `btmgmt ssp on` (EIR carries the name),
  `btmgmt connectable on`, `btmgmt discov yes`.
- `le-advertise`: `btmgmt find -l` (or `bluetoothctl scan le`) on the peer
  should list the printed `bd_addr` with the advertised name.

## Host tests

`tests/BTControlTests.c` drives these commands through the scripted kernel
model with an added radio model. That model checks every parameter length
against `hci.h`, rejects extended LE commands after accepted legacy ones (and
the reverse), and replays scripted discovery events after a successful enable.
The tests cover each command's exact sequence and parameter bytes, the
extended fallback only on Command Disallowed, default and maximum durations,
argument bounds, report parsing (multiple reports, truncated reports, overlong
legacy data, both `0x22` sizes, short EIR, AD overruns, name precedence, the
peer limit) and cleanup. The cleanup cases are a malformed report, a
stale-generation record and an interrupt during the window (disable or Inquiry
Cancel sent), and a rejected or unanswered enable (nothing sent). `BTReports.c`
holds the pure parsers.

## What only hardware can settle

- Whether the BE201 firmware accepts the legacy LE commands after HCI Reset
  or requires the extended ones, and whether it emits Extended Advertising
  Reports.
- Whether discovery events actually arrive with this event mask and without
  the Intel `0xfc52` mask, and whether the RF path (antenna, shared-radio
  coexistence with the Wi-Fi driver) produces reports with sensible RSSI.
- The BD_ADDR the controller reports after this firmware load. Linux sets
  `HCI_QUIRK_INVALID_BDADDR` for some Intel parts.
- Report rates in a busy RF environment against the 1 MiB consumer queue.
  The client drains it at each notification and at least every 50 ms.
- Whether HCI Reset, with no Linux `hci_init` sequence beyond the commands
  above, leaves the controller fully able to inquire and advertise.
