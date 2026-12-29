# arctic-macon

Shared library for the **Arctic (Macon) heat pump** wire protocol and register
map. This is the **single source of truth** for the Tuya-MCU codec, the Macon
register table, and the fault-code decoding that were previously copy-pasted
(and drifting) across three repos:

- `arctic-controller` — the Tab5 replacement controller
- `arctic-simulator`  — the heat-pump simulator
- `arctic-sniffer`    — the passive RS-485 bus sniffer

## Contents

| File | What it provides |
|------|------------------|
| `tuya_codec.{h,cpp}` | Frame parse/encode + checksum for the `55 AA …` Tuya-MCU wire format. Pure, dependency-free. |
| `macon_registers.{h,cpp}` | Macon register numbering, per-register metadata (name/unit/scale/signed), value + bitmap formatting, `register_lookup()`. |
| `macon_faults.{h,cpp}` | **Canonical fault table** — the five fault bitfield registers (@57, @32, @33, @34, @35) mapped bit-by-bit to their LCD/app codes, plus `macon_decode_faults()` returning active `{code, label, severity}`. Each site also carries a stable i18n key (`label_msg_id`, plus `macon_fault_resolution_msg_id()`) that UIs translate with the English text as fallback, and a `wired_display` flag for codes the OEM wired controller doesn't show. |
| `macon_advanced_params.{h,cpp}` | The installer-only **advanced ("Cn") parameter** table (each parameter mapped to its wire byte offset) with per-parameter valid range / default / unit from the vendor doc, plus `validate_advanced_write()` — a **reject-not-clamp** write guardrail. |
| `macon_state.{h,cpp}` | **Domain decode layer** — `decode_state(base, regs, count, &MaconState)` turns a raw Macon register image into one authoritative decoded struct (mode, temps, electrical, setpoints, run/flags, raw fault registers). Owns which register carries which field. Also `decode_mode()`/`MaconMode` for the @99 reversing-valve direction. |
| `macon_fluid.{h,cpp}` | **Loop fluid properties** — `loop_fluid_properties()` gives the specific heat and density of water or propylene/ethylene glycol (0–60% by volume, 0–60 °C, ASHRAE tables) for the heat output and COP estimate. `estimate_performance_with_temps()` in `macon_state.h` takes supply/return temperatures from finer external sensors. |
| `macon_link.{h,cpp}` | **Transaction layer (Layer 2)** — `MaconLink` performs synchronous setpoint transactions and verified absolute-register writes (`write_register()`) over an injected `MaconTransport` the consumer implements on its UART. Still pure/host-testable. |
| `macon_image.{h,cpp}` | **Opaque register image** — master side ingests polled windows (`ingest_bytes`) and decodes; slave side (simulator) builds state with semantic setters (`set_flag`, `set_working_mode`, `set_operating_direction`, `set_fault_site`, `fill_baseline`), serves windows (`read_window`) and applies fc=0x06 writes (`apply_write`). Not thread-safe. |
| `macon_fields.{h,cpp}` | **Named-field catalog** — `MACON_FIELDS` descriptors (name, aliases, unit, range, step, verified) with `macon_field_find/set/get`, mode/direction string keys, and `macon_layout_fingerprint()` / `macon_catalog_fingerprint()` + `MACON_SEMANTIC_API_VERSION` so two consumers can prove they run the same mapping. |
| `macon_catalog.{h,cpp}` | **Register catalog for consumers without the register map** — `catalog_register_at()` (address, scale, sign; name/unit/OEM code only for verified fields), `catalog_bit_at()` (fault bits and run-state flags, each address/bit once) and `catalog_window()` (the two poll windows). Lets a controller label raw register images (e.g. fault captures) without including `macon_registers.h`. |

All code is in namespace `arctic` (registers/faults/advanced-params/state/link)
and `tuya_codec` (codec).

See [`docs/REGISTERS.md`](docs/REGISTERS.md) for the canonical, ground-truthed
register map and the fc=0x06 setpoint write protocol.

## Setpoints

The OEM controller (bus master) **sets** a setpoint by writing one signed byte
(whole °C) to the setpoint's wire byte offset with an fc=0x06 command frame; the
mainboard replies with a 9-byte ACK echoing `addr`+`count`. Confirmed live
2026-07-09:

| function | offset (wire addr) | status |
|----------|--------------------|--------|
| Cooling setpoint | `@0` (`0x0000`) | confirmed |
| Heating setpoint (modes 1 and 2) | `@1` (`0x0001`) | Confirmed on the bench (OEM wired controller) |
| Hot-water setpoint (live) | `@2` (`0x0002`) | confirmed |
| Hot-water **ceiling** (Cn13, not a live setpoint) | `@62` | manual's "Highest setting temperature of hot water" (20~55 °C, default 50) |

A non-exception ACK means accepted + applied, so the ACK is the authoritative
confirmation. A NACK/exception frame has never been observed on this unit; its
shape is unconfirmed (tracked as the `macon-nack-probe` follow-up).

Prefer the intent-named `MaconLink` API over hand-encoding frames:

```cpp
class MyUart : public arctic::MaconTransport {
    int write(const uint8_t *d, size_t n) override { /* uart_write_bytes ... */ }
    int read(uint8_t *b, size_t n, int timeout_ms) override { /* uart_read_bytes ... */ }
};

MyUart uart;
arctic::MaconLink link(uart);
if (link.set_hot_water_setpoint(50) != arctic::MaconResult::Ok) { /* retry */ }

int c;
if (link.read_cooling_setpoint(&c) == arctic::MaconResult::Ok) { /* use c */ }
```

`arctic::encode_cooling_setpoint()` and `tuya_codec::encode_command()` remain
available for consumers that own their own TX loop and only need the bytes.

## Advanced ("Cn") parameters — DANGER

`macon_advanced_params.{h,cpp}` describes the installer-only Cn configuration
block (mostly holding-window offsets **@63–@107**; the Cn→offset map is a
table, not a formula). These are
**read/write** and dangerous: blind or out-of-range writes have previously put
the controller into a bad/cycling state.

This module deliberately provides **only metadata + a validation guardrail** —
there is **no register-write path** here, so nothing in the library can actually
move a Cn register. `validate_advanced_write(cn, value)` **rejects** (never
clamps) anything out of range / not-in-enum / unknown, and also refuses any
parameter whose exact register index has not yet been confirmed on the
simulator (`needs_sim_confirm`). Only **Cn38** and **Cn40** are index-confirmed
today — both from exact external anchors (Cn40=−1 was the manufacturer's glycol
setting, matching live `@90=−1`; Cn38's −30 default matches live
`@88=−30`). Clearing `needs_sim_confirm` for the rest is done one parameter
at a time as the simulator pins each index.

Some parameters use the sign as a separate setting: AP40 is negative for a
glycol loop and positive for water, with the magnitude as the ambient
threshold. Those carry an `AdvSignFlag`; UIs show a toggle plus a magnitude and
use `advanced_sign_split()` / `advanced_sign_join()` instead of handling the
sign themselves.

## Using it (ESP-IDF)

Add as a submodule under the consuming project's `components/`:

```sh
git submodule add https://github.com/sslivins/arctic-macon.git components/arctic-macon
```

Then list it in the consuming component's `REQUIRES`:

```cmake
idf_component_register(
    SRCS ...
    REQUIRES arctic-macon)
```

and `#include "tuya_codec.h"`, `#include "macon_registers.h"`,
`#include "macon_faults.h"`, `#include "macon_advanced_params.h"`,
`#include "macon_state.h"`, `#include "macon_link.h"`.

## Division of labor (consumer vs. library)

The library owns the **Macon protocol/domain model**; consumers own the
**firmware runtime**. Concretely:

| Consumer owns | Library owns |
|---------------|--------------|
| RS485/UART I/O, FreeRTOS tasking + locking, UI/REST, snapshot publication, adapters to its own presentation types (e.g. a legacy `WorkingMode` enum) | Tuya frame parsing, register-address knowledge, register→field decode into `MaconState`, native `MaconMode`/fault semantics |

A consumer should never hardcode a register address or re-implement the
register→field mapping. It parses a frame (`tuya_codec::parse_frame`), keeps the
resulting bytes in a register image it owns, and calls
`arctic::decode_state(base, regs, count, &state)` to get a fully decoded
`MaconState`. `MaconMode` uses raw-wire-aligned meaning (`Heating`/`Cooling`) —
**never cast it onto a consumer enum, translate explicitly.**


## Fault table

The five fault registers are all 8-bit bitfields. `@57` bit 5 (`0x20`) is
the hot-water **RUN** indicator, not a fault (severity `INFO`, skipped by
`macon_decode_faults`). The rest were reverse-engineered live on the real unit
(2026-07-05) one bit at a time against the OEM LCD and the Smart Life app.
See `src/macon_faults.cpp` for the full annotated table.

## License

[MIT](LICENSE) © 2026 Stefan Slivinski
