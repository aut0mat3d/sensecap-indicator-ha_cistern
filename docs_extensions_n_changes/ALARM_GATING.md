# Alarm gating — boolean channels (`in_range` virtual decoder + threshold `needs`)

A threshold can be **gated**: it only raises an alarm while a referenced **boolean channel** is true.
This lets a device ignore a condition that is real but expected in a certain operating range, without
weakening the alarm elsewhere.

**Motivating case (the Hochbehälter overflow siphon).** When the reservoir is brim-full under heavy
snowmelt, a self-priming siphon in the 2" overflow pipe drains the top band (≈104–121 cm) in a clockwork
~55-min limit cycle. That looks like a fast negative flow and trips `alarm_frate` (rule on `level_gain`,
−16 cm/h). The drawdown is harmless *as long as the tank is in the overflow band*. The fix: arm
`alarm_frate` only while `depth < 100 cm` (below the siphon band) — a genuine depletion below 100 cm still
alarms, the overflow cycle never does.

---

## How it works

Two small pieces, on the two MCUs that already own these jobs:

1. **`in_range` virtual decoder (RP2040).** A new `calculation` type that emits a boolean channel:
   `1.0` while its single source is inside `[min, max)`, else `0.0`. It is computed on the RP2040 next to
   all other virtual decoders and streamed to the ESP32 as an ordinary named channel.

2. **`needs` on a threshold.** A threshold names the boolean channel it depends on. The ESP32 alarm
   evaluator caches that channel's latest value as it flows through, and arms the rule only while the
   gate is non-zero. Because the gate is computed on the RP2040 (where every per-device channel value
   lives) and arrives as a normal channel, the gate may reference a **different** key than the alarm's
   own rule key — here the alarm runs on `level_gain` while the gate reads `depth`. No extra value cache
   on the ESP32 is needed.

### Fail-safe (the one non-negotiable rule)

An **unknown or stale** gate (never received, or no update for > 1 h) leaves the rule **ARMED** — the
alarm can still fire. A typo in `needs`, or a gate channel that dies, must **never silently disable a
safety alarm**. Only a gate that is present *and* reads `0` suppresses the alarm; in that case a
currently-tripped alarm is resolved (the condition is "not applicable" in this range).

---

## JSON

### `in_range` virtual decoder

```jsonc
"virtual_decoder": {
  "inalarmrange": {
    "calculation": "in_range",   // NOTE: operation goes in "calculation", NOT "type"
    "source_key": "depth",       // single source
    "min": 0,                    // inclusive lower bound
    "max": 100                   // exclusive upper bound  -> 1.0 while 0 <= depth < 100, else 0.0
  }
}
```

* `"type"` is **not** used here — that key already selects the volume geometry (`rectangle`,
  `cylinder_vertical`, …). The operation of a virtual decoder is always `"calculation"`.
* The output is dimensionless (unit `""`). It is a control signal: do **not** add it to the device's
  `archive` block (it would waste segments) and do **not** add it to `mqtt` unless you deliberately want
  it published (then it maps naturally to a Home-Assistant `binary_sensor`).
* `max <= min` is rejected with a log line and yields a constant-`0` gate (which, by the fail-safe rule
  above, would still suppress the alarm — so don't misconfigure it; check the boot log).

### Threshold `needs`

```jsonc
{
  "id": "alarm_frate",
  "key": "level_gain",
  "needs": "inalarmrange",       // armed only while channel "inalarmrange" != 0
  "severity": "danger",
  "value_threshold": -16,
  "direction": "falling",
  "damping": 2,
  "hysteresis": 2,
  "buzzer_mode": "intermittent"
}
```

* Omit `needs` (or leave it `""`) for an ungated threshold — unchanged behaviour.
* The gate channel name travels in the packed UART threshold struct, so it is limited to **15
  characters** (`char needs[16]`). `inalarmrange` (12) fits.

---

## Scope, limits, and things to know

* **Cross-channel is the point.** `alarm_frate` evaluates `level_gain`; the gate reads `depth`. Both are
  derived from the same `depth` packet, so they arrive together each report cycle.
* **One-cycle boundary lag.** The gate value used for a given `level_gain` sample is the gate from the
  same cycle's packet, which may be the *previous* value if `inalarmrange` is emitted just after
  `level_gain`. This only matters exactly at the `min`/`max` boundary crossing (rare) and is at most one
  report interval (~5 min). Acceptable for Phase 1.
* **Gate cache** on the ESP32 holds only channels actually referenced by a `needs` (bounded, tiny); it is
  cleared on every config reload.
* **Not a general expression engine (yet).** `in_range` + `needs` is the declarative Phase 1. Inline
  expressions in `needs` (e.g. `"depth < 100"`, later `"(depth < 100) && (pump == 1)"`) are a documented
  future phase (see `NEXT_STEPS.md` §4) — not implemented here.

## Files

* RP2040: `rp2040/src/virtual_decoder.hpp` (`CALC_IN_RANGE`, `range_min`/`range_max`),
  `rp2040/src/virtual_decoder.cpp` (compute), `rp2040/src/lorasensors.cpp` (parse `in_range` + `needs`),
  `rp2040/src/lorasensors.hpp` (`lora_threshold_config_t.needs`).
* ESP32: `main/lora/lora_model.h` (`lora_threshold_config_t.needs`, layout must match the RP2040 struct),
  `main/lora/lora_model.c` (copy `needs` into the eval rule), `main/alarm/alarm_evaluator.{h,c}`
  (`needs` field, gate cache, gating with fail-safe).

## Why this is **not** in `sdcontent/`

The tracked `sdcontent/devices/*.json` are the **reference** device files (dummy keys only, committed to
git). The `inalarmrange` gate and the `needs` reference are a **deployment-specific** tuning for the real
Hochbehälter (its overflow height, its siphon) and belong in the **device's own SD card** JSON, not in the
shared reference. Keeping them out of `sdcontent/` avoids implying every installation wants a 0–100 cm
gate, and keeps the reference minimal. This document is the canonical example instead.
