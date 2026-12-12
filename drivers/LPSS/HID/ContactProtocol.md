# Contact and output-ownership contract

These are portable components, not an installed contact endpoint or a gesture-capable session service. Runtime integration must enforce the contracts below.

## Source and framing

`TouchFrames::Frames::accept` can return a separate **unfiltered** `RawFrame` alongside the existing filtered pointer `Frame`. Both become visible only on `Ready`; `Pending`, `Ignored` and `Invalid` leave the caller's raw result untouched. A raw snapshot preserves confidence-rejected contacts and reported tip-up records. The filtered view and its existing direct-pointer behavior are unchanged.

`ContactFrames.hpp` converts that raw result into the byte-protocol model. `hasConfidence` records whether the descriptor actually supplied a Confidence field; the decoder's compatibility default of `true` is not a measurement. Suppression flags describe the existing confidence policy. Finger pressure, area, orientation and a hardware contact maximum are not manufactured. Five slots in the captured report are not a five-contact device limit.

`ContactWire.hpp` version 1 is explicitly little endian, independent of C++ object layout. All messages contain this 40-byte header:

| Offset | Field | Width |
|---|---|---|
| 0 | Magic `BSTC` | u32 |
| 4 | Version | u16 |
| 6 | Kind: capabilities/frame/command | u16 |
| 8 | Exact total byte length | u32 |
| 12 | Capability flags | u32 |
| 16 | Sequence | u64 |
| 24 | Host monotonic nanoseconds | u64 |
| 32 | Transport generation | u64 |

- A frame is 48 + 28 × contact-count bytes, bounded at 328 bytes / 10 contacts.
- Capabilities are 56 bytes. Hardware maximum zero means **unknown**. The software bound is separate.
- A command is 80 bytes: operation at 40, zero-reserved bytes 41–47, session token halves at 48/56, expected output generation at 64 and observed frame sequence at 72.
- Frame sequence numbers and command sequence numbers are separate. Multiple ordered output commands can refer to one frame (for example, a timer decision while a contact is stationary).
- Unknown flag bits, wrong versions/kinds/lengths, nonzero reserved fields, duplicates, invalid coordinates and contradictory optional metadata are rejected. Failed encoding/decoding leaves the destination unchanged.
- `TrueAllUp` requires explicit knowledge of complete physical neutrality. A confidence-filtered empty result, interrupted assembly or unknown state does not establish it.
- A repeated ID inside one frame keeps its first record and still counts toward Contact Count. A count-zero packet outside a frame is an all-up only when no record has Tip; with a Tip it is a cut frame's tail and is rejected. Contacts not re-reported within 100 ms (`staleContactMS`) are released by `Frames::releaseStale` and `Gestures::expire`: cancel without a click, then rearm.
- IDs absent from the next complete snapshot end their contacts; cancellation reasons are not successful lifts/clicks. A consumer must cancel across transport changes, gaps and cancellation records rather than interpolate across them.
- `FrameHistory` retains eight snapshots and an anti-replay cursor. Clearing samples does not reset that cursor. Transport reset does not reset the host monotonic clock.

## Exclusive output authority

`ContactOwnership.hpp` is a deterministic policy, **not authentication**. A runtime must supply a non-reused kernel connection identity and a trusted active-session authorization result. A client-supplied session token is only a binding/fence, not proof of identity or privacy permission. The future session transport must implement those checks; these portable tests do not establish them.

All producer updates, connection-death/session callbacks, command validation and actual output must share one serialization domain. Do not validate a command, unlock, and later post its output after authority may have changed.

1. Transport lifecycle code establishes an available generation. The initial state is blocked until a complete genuine all-up snapshot arrives.
2. Claim succeeds only at a current physical neutral boundary, with no existing owner and no pending sink cleanup. It advances the output generation.
3. Claim/release/revocation requests **neutralization by the controlled sink**. Every held button/modifier, scroll/gesture phase and inertia source must be cancelled. Only successful sink cleanup can call `acknowledgeNeutral` for that exact output generation. A helper cannot acknowledge itself clean.
4. While cleanup is outstanding neither fallback nor broker output is authorized. A stale acknowledgment cannot unblock a newer generation.
5. Output commands bind to the owner connection, token, transport and output generations. Command counters cannot replay; referenced frame cursors cannot move backward. Ordered in-flight replies within the eight-frame published window are allowed so continuously arriving input does not starve the helper. Claims require the latest snapshot; releases may cancel without waiting for a fresh one.
6. Connection death, session loss, pen takeover, queue loss, malformed state and transport removal revoke authority and fence previous commands. If fingers are still down, fallback remains blocked until genuine all-up; there is no silent trackpad takeover. Pen exit requires a post-exit neutral snapshot.
7. Generation exhaustion fails closed, never wraps into an old authority epoch.

The runtime must additionally provide bounded queue handling, assembly-timeout/replacement cancellation, permission/session monitoring, a liveness watchdog for a hung (not merely exited) owner, and an output sink that tracks what it actually emitted. `OwnershipResult.neutralize` describes an obligation; it is not evidence that any OS event was delivered. Validation is not itself an output event.

## Tests and evidence boundary

`python3 -I tools/test-lpss-hid.py` compiles production headers with AddressSanitizer and UndefinedBehaviorSanitizer. The added suites cover codec bounds/atomic failure, history/replay, exclusive ownership and cleanup barriers, and synthetic Elan-layout descriptor decoding through synthetic 1–10-contact complete/hybrid frames into the wire model. These are synthetic parser/policy cases—not physical contact-count qualification, a helper-crash test on the Surface, or native AppKit gesture delivery.
