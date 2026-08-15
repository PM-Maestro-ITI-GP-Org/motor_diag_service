# motor_diag_service

The diagnostics unit's SOME/IP publisher. Runs on the QNX guest and serves the
AAOS head unit ([MotorGuard][mg]) over Ethernet.

[mg]: https://github.com/PM-Maestro-ITI-GP-Org/Android
[ft]: https://github.com/PM-Maestro-ITI-GP-Org/fault_tester

```
[STM32] ─SPI→ motor_data_producer ─→ /motor_ctrl ─────┐
                                                       ├→ motor_diag_service ─SOME/IP→ [head unit]
motor_ai_client ⇄ AI pipeline ─→ /motor_ai_result ────┤
fault_tester ─────────────────→ /motor_fault_override ┘
```

Two shared-memory regions feed it and it owns neither: `/motor_ctrl` (12
channels at 20 kHz, raw counts, a 16-block ring) and `/motor_ai_result` (the
pipeline's three verdicts, as free text). A third, `/motor_fault_override`, is
checked first and lets [fault_tester][ft] inject a fault for testing.

## What it offers

Service `0x1241`, instance `0x0001`, major 1 — the identity the head unit
compiles in.

| | |
|---|---|
| `faultSummary` event `0x8001`, eventgroup `0x0001` | UDP 30502, 1 Hz, 16 bytes |
| `requestCapture` method `0x0002` | TCP 30503, ~9.6 MB |
| SD | `224.244.224.245:30490` |

Big-endian throughout, IEEE-754 floats, layout version 1.

## Raw SOME/IP, not CommonAPI

The head unit has no vsomeip and no CommonAPI, because AOSP ships no Boost — so
its client is a self-contained implementation and its README states the
consequence: *"the byte layouts below are the contract"*. Nothing generates
either side from an IDL, so `someip_wire.h` is matched against that document by
hand and covered by host tests.

`interface/MotorDiagService.fidl` and its `.fdepl` are kept as the semantic
description — they generate cleanly and document the types — but they are not
the source of the encoding.

## The rolling capture window

The head unit asks for 10 s at 20 kHz and expects it within 5 s, which rules
out capturing anything after the request arrives. It cannot come from the
producer's ring either: that holds 16 blocks of 200 rows, about 160 ms, some
sixty times less history than a capture needs.

So the service keeps its own window and tops it up continuously. The cost is
honest: 200 000 rows at 24 B is ~4.8 MB resident, plus 1.6 MB of per-row
timestamps. A capture short of a full window is refused with `NOT_READY`
rather than padded — a ragged block is an index-out-of-bounds in the head
unit's plot, and it rejects one anyway.

## Channel order

Fixed by the head unit, and **not** the shared memory's order:

| Index | Channel | From |
|---|---|---|
| 0 | `Speed_volt_cmd` | `current[7]` |
| 1–3 | `Current_0..2` | `current[0..2]` |
| 4–6 | `Volt_0..2` | `current[3..5]` |
| 7 | `DC_bus_volt` | `current[6]` |
| 8–10 | `vib_x/y/z` | `vib_*` |
| 11 | `rpm` | `rpm` |

Channel-major — all of channel 0, then all of channel 1 — so the receiver fills
one `FloatArray` per channel without transposing 2.4 million floats on a
user-visible path.

**Samples are raw ADC counts.** The head unit's contract says SI units, and the
producer's `config.json` carries the scaling constants — but they are all still
identity (`current_scale: 1.0`, offset `0.0`), so nothing has been calibrated
and scaling by them would change nothing while implying otherwise.

## Verdicts

The AI publishes free text; the head unit's event carries an enum and two
floats. `map_fault_type()` matches substrings case-insensitively —
`electric`/`mechan`/`sensor` and friends — and `critical`/`urgent` raise
severity. Anything unrecognised becomes a fault of unknown type rather than
NORMAL: silently reporting a healthy motor because a string changed is the one
failure here that matters.

Publication **stops** when no verdict exists. That is the contract, not an
oversight: absence is representable on the far side and a fabricated "OK" is
not.

## How a result is known to be fresh

Not applicable to this service's own output, but to the AI handoff it reads —
see `motor_ai_server`. Here the equivalent is the override region's seqlock,
which is rejected while odd so a half-written injection is never published.

## Building

Needs a QNX SDP and the producer's headers (`motor_wire.h`, `motor_shm.h`),
which `motor-data-producer` stages:

```sh
make CC="$QNX_HOST/usr/bin/qcc -Vgcc_ntoaarch64le" \
     CFLAGS="-O2 -Wall -Wextra -std=gnu11 -D_QNX_SOURCE" \
     MOTOR_HEADERS=/path/to/staged/include
make probe      # the head-unit stand-in
```

## Running

```sh
motor_diag_service <local-ip> [window-seconds]
motor_diag_service 192.168.2.50 10
```

The address is the one advertised in the SD offer, so it must be the guest's
address on the wire the head unit is on.

## Testing without a head unit

`diag_probe` does everything the app does — discovery, subscribe, events,
capture — using this service's own wire code:

```sh
./diag_probe 192.168.2.2
```

On Android it needs the interface pinned, because an unmarked socket there
leaves by the default network:

```sh
DIAG_BIND_IFACE=eth0 ./diag_probe 192.168.2.60
```
