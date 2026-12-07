// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <stdint.h>

// Li-ion state of charge from terminal voltage, interpolated over a measured
// open-circuit-voltage (OCV) table. A linear mV->% map cannot work: the cell
// drops steeply from full, then spends most of its capacity on a flat plateau
// around 3.7-3.8 V, so a linear map rushes the first third of the discharge
// and stalls in the middle — the "drops fast, then sits for much longer"
// report on the L2 Pro and T-Deck.
//
// Table contract: n descending mV points at EQUAL state-of-charge steps,
// ocv[0] = 100% ... ocv[n-1] = 0%, with (n-1) dividing 100 (11 points = 10%
// steps, 21 = 5%). full_mv is the voltage that must read 100% — the user's
// "Calibrate as full" value, or ocv[0] when uncalibrated (pass 0). The whole
// table is scaled by full_mv/ocv[0] so calibration keeps the curve's shape.
//
// Pure and header-only so the host tests can run it without the firmware.

static constexpr uint8_t BATTERY_OCV_POINTS = 11;   // 10% steps, 100%..0%

static inline int batteryOcvPercent(uint16_t mv, const uint16_t* ocv, uint8_t n, uint16_t full_mv) {
  if (!ocv || n < 2 || ocv[0] == 0) return -1;
  if (full_mv == 0) full_mv = ocv[0];
  if (mv >= full_mv) return 100;
  const uint32_t bottom = (uint32_t)ocv[n - 1] * full_mv / ocv[0];
  if (mv <= bottom) return 0;
  const uint32_t step = 100u / (n - 1);            // % per table segment
  for (uint8_t i = 1; i < n; ++i) {
    const uint32_t lo = (uint32_t)ocv[i] * full_mv / ocv[0];
    if (mv < lo) continue;
    const uint32_t hi   = (uint32_t)ocv[i - 1] * full_mv / ocv[0];
    const uint32_t base = (uint32_t)(n - 1 - i) * step;
    const uint32_t span = hi - lo;
    const uint32_t frac = span ? ((uint32_t)(mv - lo) * step + span / 2) / span : 0;
    const uint32_t pct  = base + frac;
    return (int)(pct > 100 ? 100 : pct);
  }
  return 0;
}

// One curve segment: mv inside [lo, hi] maps to [base, base + span_pct].
static inline int batteryOcvSegment(uint32_t mv, uint32_t lo, uint32_t hi,
                                    uint32_t base, uint32_t span_pct) {
  const uint32_t span = hi - lo;
  const uint32_t frac = span ? ((mv - lo) * span_pct + span / 2) / span : 0;
  const uint32_t pct  = base + frac;
  return (int)(pct > 100 ? 100 : pct);
}

// Anchored variant: the same curve, but the user's calibrated "full" and "empty"
// voltages become the exact 100% and 0% points. ONLY the segment that contains each
// anchor moves; every other segment keeps its measured millivolts.
//
// Why not scale the whole table the way batteryOcvPercent()'s full_mv does: the L2's
// plateau is worth 2-4 mV per percentage point, so a 4% calibration error (a real
// 4.10 V "full" on a 4.18 V curve) moved the plateau points by ~70 mV — the readout
// sat 10-18 points high for most of the discharge and then collapsed in the tail.
// Anchoring leaves the plateau exactly as measured.
//
// full_mv  = voltage that must read 100% (0 = the table's own top)
// empty_mv = voltage that must read 0%   (0 = the table's own bottom)
// An anchor outside the table's span is ignored rather than inverting it: a "full"
// at or below the table's empty point, or an "empty" at or above its full point, is
// a bad capture, not a pack. Both anchors inside one segment degrade to a straight
// line between them. Uncalibrated (both 0) this is batteryOcvPercent(mv, ocv, n, 0).
static inline int batteryOcvPercentAnchored(uint16_t mv, const uint16_t* ocv, uint8_t n,
                                            uint16_t full_mv, uint16_t empty_mv) {
  if (!ocv || n < 2 || ocv[0] == 0) return -1;
  const uint32_t step = 100u / (n - 1);
  // Segment index of each anchor: the segment [ocv[i], ocv[i-1]] that holds it, i in
  // 1..n-1. 0 = anchor unused (0 mV, equal to the table end, or outside its span).
  uint8_t it = 0, ib = 0;
  if (full_mv && full_mv != ocv[0] && full_mv > ocv[n - 1]) {
    it = 1;
    while (it < n - 1 && full_mv <= ocv[it]) ++it;   // ocv[it] < full_mv <= ocv[it-1]
  }
  if (empty_mv && empty_mv != ocv[n - 1] && empty_mv < ocv[0]) {
    ib = n - 1;
    while (ib > 1 && empty_mv >= ocv[ib - 1]) --ib;   // ocv[ib] <= empty_mv < ocv[ib-1]
  }
  if (it && ib) {
    if (empty_mv >= full_mv) return -1;               // nonsense calibration
    if (ib <= it) {                                   // both anchors in one segment
      if (mv >= full_mv) return 100;
      if (mv <= empty_mv) return 0;
      return batteryOcvSegment(mv, empty_mv, full_mv, 0, 100);
    }
  }
  if (mv >= (it ? full_mv : ocv[0])) return 100;
  if (it && mv > ocv[it])
    return batteryOcvSegment(mv, ocv[it], full_mv, (uint32_t)(n - 1 - it) * step,
                             100u - (uint32_t)(n - 1 - it) * step);
  if (ib && mv <= empty_mv) return 0;
  if (ib && mv < ocv[ib - 1])
    return batteryOcvSegment(mv, empty_mv, ocv[ib - 1], 0, (uint32_t)(n - ib) * step);
  for (uint8_t i = it ? it + 1 : 1; i <= (ib ? ib - 1 : n - 1); ++i) {
    if (mv < ocv[i]) continue;
    return batteryOcvSegment(mv, ocv[i], ocv[i - 1], (uint32_t)(n - 1 - i) * step, step);
  }
  return 0;
}

// Per-board OCV table, or nullptr to keep the legacy linear map. The base
// board class lives in the pinned upstream core (lib_deps), so it cannot take
// a virtual hook; instead a variant with a measured curve overrides this weak
// default at link time (see BatteryOcv.cpp and the board drivers). Shared code
// stays board-agnostic — no #ifdef — and boards without a table keep their
// existing behavior until one is measured for them.
const uint16_t* boardBatteryOcvTable();
