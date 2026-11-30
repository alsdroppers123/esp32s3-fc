// baro.h - I2C barometer: BMP280 / BME280 (0x76/0x77) and BMP388 / BMP390 (0x76/0x77), auto-detected like the IMU.
//          Shares the IMU's I2C pins (SDA/SCL in the Pins & IMU tab). Polled from the flight task at 25 Hz.
#pragma once
#include "hw.h"

enum { BARO_AUTO = 0, BARO_OFF, BARO_BMP280, BARO_BME280, BARO_BMP388, BARO_BMP390, BARO_TYPE_COUNT };
extern const char* const BARO_NAMES[BARO_TYPE_COUNT];

struct BaroInfo {
  uint8_t type;            // BARO_* found (0 = none)
  uint8_t addr;            // I2C address
  uint8_t chipId;
  uint8_t seenAddr;        // something answered here but was not accepted (0 = nothing answered)
  uint8_t seenId;          // its chip ID byte
};
extern BaroInfo g_baroInfo;

bool  baroInit(const HwConfig& hw);          // after imuInit(); false = none found (or disabled)
bool  baroPoll(uint32_t nowMs);              // true when a fresh sample arrived (rate limited to 25 Hz)
float baroPressure();                        // Pa, last good sample
float baroTemperature();                     // deg C
bool  baroHealthy();                         // sensor present and delivering plausible data
