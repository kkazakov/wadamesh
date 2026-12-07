// SPDX-License-Identifier: GPL-3.0-or-later
#include "WioTrackerL2Board.h"

#include <Arduino.h>

#include "WioTrackerL2Io.h"
#include "helpers/BatteryOcv.h"

// Measured OCV curve for the L2's 3000 mAh pack, 10% steps (100%..0%). Ships
// in Meshtastic's seeed_wio_tracker_L2 variant (OCV_ARRAY) for this same
// board. The linear map it replaces rushed the top third of the discharge
// (4180->3864 mV read as 98->63%) and then stalled on the plateau. Overrides
// the weak default in src/helpers/BatteryOcv.cpp.
const uint16_t* boardBatteryOcvTable() {
  static const uint16_t k_ocv[BATTERY_OCV_POINTS] = {
    4180, 4040, 3864, 3800, 3745, 3710, 3687, 3663, 3623, 3482, 3300
  };
  return k_ocv;
}

void WioTrackerL2Board::begin() {
  ESP32Board::begin();
#if ARDUINO_USB_CDC_ON_BOOT
  // GPIO43 is both the mesh LED and the S3's UART0 TX, which idles high, so the LED was on
  // from power-up and nothing ever cleared it (#808). Serial is USB here; UART0 is unused.
  pinMode(43, OUTPUT);
  digitalWrite(43, LOW);
#endif
  Wire.setClock(100000);
  if (!WioTrackerL2Io::begin()) Serial.println("[wio-l2] expander unavailable");
}

void WioTrackerL2Board::powerOff() {
  (void)WioTrackerL2Io::setAudioPaPower(false);
  (void)WioTrackerL2Io::setSdPower(false);
  (void)WioTrackerL2Io::setGnssPower(false);
  (void)WioTrackerL2Io::setLcdPower(false);
  enterDeepSleep(0);
}

bool WioTrackerL2Board::ensureBatteryAdc() {
  if (_batteryAdcReady) return true;
  const uint32_t now = millis();
  if (_nextBatteryProbeMs && (int32_t)(now - _nextBatteryProbeMs) < 0) return false;
  if (!WioTrackerL2Io::ready() || !WioTrackerL2Io::setBatterySense(true)) return false;
  delay(10);
  _batteryAdcReady = _batteryAdc.begin(0x48, &Wire);
  if (!_batteryAdcReady) noteBatteryAdcFailure(now);
  // GAIN_ONE (±4.096 V), not GAIN_TWO (±2.048 V): the pack sits behind a 2:1
  // divider, so a full 4.2 V cell puts 2.10 V on AIN0 — past GAIN_TWO's full
  // scale. The ADC saturates at 32767 there, clipping every pack voltage above
  // ~4.096 V to it: the top of the charge was invisible, "calibrate full"
  // stored the clip, and the charger rail could never cross the charge-detect
  // threshold (full + 50 mV), so the board never showed a charging icon.
  // Meshtastic's seeed_wio_tracker_L2 variant runs GAIN_ONE on this same
  // divider. Resolution is still 125 µV/LSB = 0.25 mV at the pack.
  if (_batteryAdcReady) _batteryAdc.setGain(GAIN_ONE);
  (void)WioTrackerL2Io::setBatterySense(false);
  if (!_batteryAdcReady) _nextBatteryProbeMs = now + 15000;
  return _batteryAdcReady;
}

// Adafruit's readADC_SingleEnded() ends in `while (!conversionComplete());` —
// an UNBOUNDED busy-wait. conversionComplete() is itself an I2C read, so if the
// ADS1115 stops ACKing, that loop never returns. It runs on loopTask, under the
// status-bar refresh, so a silent ADC took the whole UI down with it: measured
// [STALL] ui:status of 3 s, 38 s and 94 s on bring-up hardware. Bounded here
// instead. The chip converts in ~8 ms at the default 128 SPS; 50 ms is slack,
// and the delay(1) yields to IDLE so the task watchdog stays fed.
int16_t WioTrackerL2Board::readBatteryAdcBounded() {
  _batteryAdc.startADCReading(ADS1X15_REG_CONFIG_MUX_SINGLE_0, /*continuous=*/false);
  const uint32_t deadline = millis() + 50;
  while (!_batteryAdc.conversionComplete()) {
    if ((int32_t)(millis() - deadline) >= 0) return -1;   // ADC went quiet
    delay(1);
  }
  return _batteryAdc.getLastConversionResults();
}

uint16_t WioTrackerL2Board::getBattMilliVolts() {
  const uint32_t now = millis();
  if (_lastBatteryMv && (uint32_t)(now - _lastBatteryReadMs) < 30000) return _lastBatteryMv;
  if (!ensureBatteryAdc() || !WioTrackerL2Io::setBatterySense(true)) return _lastBatteryMv;
  delay(10);
  float volts = 0.0f;
  uint8_t samples = 0;
  for (uint8_t i = 0; i < 3; ++i) {
    const int16_t raw = readBatteryAdcBounded();
    if (raw > 0) { volts += _batteryAdc.computeVolts(raw); ++samples; }
  }
  (void)WioTrackerL2Io::setBatterySense(false);
  if (samples) {
    _lastBatteryMv = (uint16_t)((volts / samples) * 2000.0f);
    _lastBatteryReadMs = now;
  } else {
    // A failed read used to leave BOTH _lastBatteryMv and _lastBatteryReadMs
    // untouched, so the 30 s cache above never armed (it is gated on a NON-ZERO
    // reading) and every single status tick retried the full three-sample read.
    // That is why the stalls grew instead of staying isolated. Drop back to the
    // probe path, which ensureBatteryAdc() rate-limits to one attempt per 15 s.
    _batteryAdcReady   = false;
    _nextBatteryProbeMs = now + 15000;
    noteBatteryAdcFailure(now);
  }
  return _lastBatteryMv;
}

// A failed read holds the last good value for as long as the ADC stays quiet, so a
// dead or unpowered ADS1115 shows up as a battery readout that simply stops moving —
// indistinguishable from a pack on its plateau. Say so, at most once a minute.
void WioTrackerL2Board::noteBatteryAdcFailure(uint32_t now) {
  if (_lastBatteryWarnMs && (uint32_t)(now - _lastBatteryWarnMs) < 60000) return;   // the first one always speaks
  _lastBatteryWarnMs = now ? now : 1;
  Serial.println("[wio-l2] battery ADC not answering - holding the last reading");
}

bool WioTrackerL2Board::sdCardPresent() {
  bool present = false;
  return WioTrackerL2Io::readSdPresent(present) && present;
}