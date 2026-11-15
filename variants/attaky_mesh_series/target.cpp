// SPDX-License-Identifier: GPL-3.0-or-later

#include <Arduino.h>
#include "target.h"

namespace {
struct BootTrace {
  BootTrace() { set_boot_phase(1); }
} _boot_trace;
}

AttakyMeshSeriesBoard board;

#if defined(P_LORA_SCLK)
  static SPIClass spi;
  RADIO_CLASS radio = new Module(P_LORA_NSS, P_LORA_DIO_1, P_LORA_RESET, P_LORA_BUSY, spi);
#else
  RADIO_CLASS radio = new Module(P_LORA_NSS, P_LORA_DIO_1, P_LORA_RESET, P_LORA_BUSY);
#endif

WRAPPER_CLASS radio_driver(radio, board);

ESP32RTCClock fallback_clock;
ClockFloorRTC        rtc_clock(fallback_clock);

#if ENV_INCLUDE_GPS
  #include "../../src/helpers/WadaNmeaLocationProvider.h"
  // No GPS_EN/GPS_RESET line on this board, so the core provider's stop() is a pin
  // no-op and the receiver kept drawing full tracking current through every rest
  // of the GPS saver. The Wada provider sends UBX-CFG-RST (controlled GNSS
  // stop/start) instead and retries the start until sentences flow again; a
  // receiver that does not speak UBX ignores the binary message. The Wada
  // provider opens Serial1 on its first start (core 1.19 leaves that to the
  // provider), no baud probe opted in.
  WadaNmeaLocationProvider nmea = WadaNmeaLocationProvider(Serial1, &rtc_clock);
  EnvironmentSensorManager sensors = EnvironmentSensorManager(nmea);
#else
  EnvironmentSensorManager sensors;
#endif

#ifdef DISPLAY_CLASS
  DISPLAY_CLASS display(NULL);
  MomentaryButton user_btn(PIN_USER_BTN, 1000, true);
#endif

bool radio_init() {
  fallback_clock.begin();
  rtc_clock.begin(Wire);

#if defined(P_LORA_SCLK)
  return radio.std_init(&spi);
#else
  return radio.std_init();
#endif
}

mesh::LocalIdentity radio_new_identity() {
  RadioNoiseListener rng(radio);
  return mesh::LocalIdentity(&rng);
}
