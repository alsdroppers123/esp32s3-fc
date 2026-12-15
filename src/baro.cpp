#include "baro.h"
#include "sim.h"
#include <Wire.h>
#include <math.h>

const char* const BARO_NAMES[BARO_TYPE_COUNT] = {"Auto-detect", "Off", "BMP280", "BME280", "BMP388", "BMP390"};
BaroInfo g_baroInfo;
bool imuWireStarted();                       // imu.cpp: the shared I2C bus was already started for the IMU

static uint8_t  s_addr = 0, s_type = 0, s_fails = 0;
static float    s_pa = 0, s_tc = 0;
static uint32_t s_last = 0;
static bool     s_ok = false;

static bool wr1(uint8_t reg, uint8_t v) { Wire.beginTransmission(s_addr); Wire.write(reg); Wire.write(v); return Wire.endTransmission() == 0; }
static bool rdN(uint8_t a, uint8_t reg, uint8_t* b, uint8_t n) {
  Wire.beginTransmission(a); Wire.write(reg);
  if (Wire.endTransmission(false) != 0) return false;
  if (Wire.requestFrom(a, n) != n) return false;
  for (uint8_t i = 0; i < n; i++) b[i] = Wire.read();
  return true;
}

// ------------------------------------------------------------ BMP280 / BME280 (Bosch double-precision compensation)
struct Bmx { uint16_t T1; int16_t T2, T3; uint16_t P1; int16_t P2, P3, P4, P5, P6, P7, P8, P9; };
static Bmx s_x;

static void bmxCompensate(const Bmx& c, int32_t adcT, int32_t adcP, double& tC, double& pPa) {
  double v1 = (adcT / 16384.0 - c.T1 / 1024.0) * c.T2;
  double v2 = ((adcT / 131072.0 - c.T1 / 8192.0) * (adcT / 131072.0 - c.T1 / 8192.0)) * c.T3;
  const double tFine = (double)(int32_t)(v1 + v2);
  tC = (v1 + v2) / 5120.0;
  v1 = tFine / 2.0 - 64000.0;
  v2 = v1 * v1 * c.P6 / 32768.0;
  v2 = v2 + v1 * c.P5 * 2.0;
  v2 = v2 / 4.0 + c.P4 * 65536.0;
  v1 = (c.P3 * v1 * v1 / 524288.0 + c.P2 * v1) / 524288.0;
  v1 = (1.0 + v1 / 32768.0) * c.P1;
  if (v1 == 0.0) { pPa = 0; return; }
  double p = 1048576.0 - adcP;
  p = (p - v2 / 4096.0) * 6250.0 / v1;
  v1 = c.P9 * p * p / 2147483648.0;
  v2 = p * c.P8 / 32768.0;
  pPa = p + (v1 + v2 + c.P7) / 16.0;
}

// ------------------------------------------------------------ BMP388 / BMP390 (Bosch float compensation)
struct Bm3 { double t1, t2, t3, p1, p2, p3, p4, p5, p6, p7, p8, p9, p10, p11; };
static Bm3 s_3;

static void bm3Coeffs(const uint8_t* b, Bm3& c) {                 // 21 bytes from register 0x31
  auto u16 = [&](int i) { return (uint16_t)(b[i] | (b[i + 1] << 8)); };
  auto i16 = [&](int i) { return (int16_t)(b[i] | (b[i + 1] << 8)); };
  c.t1 = u16(0) * 256.0;                 // / 2^-8
  c.t2 = u16(2) / 1073741824.0;          // / 2^30
  c.t3 = (int8_t)b[4] / 281474976710656.0;                         // / 2^48
  c.p1 = (i16(5) - 16384) / 1048576.0;   // (x - 2^14) / 2^20
  c.p2 = (i16(7) - 16384) / 536870912.0; // (x - 2^14) / 2^29
  c.p3 = (int8_t)b[9] / 4294967296.0;    // / 2^32
  c.p4 = (int8_t)b[10] / 137438953472.0; // / 2^37
  c.p5 = u16(11) * 8.0;                  // / 2^-3
  c.p6 = u16(13) / 64.0;                 // / 2^6
  c.p7 = (int8_t)b[15] / 256.0;          // / 2^8
  c.p8 = (int8_t)b[16] / 32768.0;        // / 2^15
  c.p9 = i16(17) / 281474976710656.0;    // / 2^48
  c.p10 = (int8_t)b[19] / 281474976710656.0;                       // / 2^48
  c.p11 = (int8_t)b[20] / 36893488147419103232.0;                  // / 2^65
}
static void bm3Compensate(const Bm3& c, uint32_t uT, uint32_t uP, double& tC, double& pPa) {
  const double d1 = (double)uT - c.t1, d2 = d1 * c.t2;
  tC = d2 + d1 * d1 * c.t3;
  const double t = tC, t2 = t * t, t3 = t2 * t, up = (double)uP;
  const double po1 = c.p5 + c.p6 * t + c.p7 * t2 + c.p8 * t3;
  const double po2 = up * (c.p1 + c.p2 * t + c.p3 * t2 + c.p4 * t3);
  const double po3 = up * up * (c.p9 + c.p10 * t) + up * up * up * c.p11;
  pPa = po1 + po2 + po3;
}

// ------------------------------------------------------------ detection / setup
static bool probe(uint8_t a, uint8_t want) {
  uint8_t id = 0;
  s_addr = a;
  if (rdN(a, 0xD0, &id, 1) && (id == 0x58 || id == 0x56 || id == 0x57 || id == 0x60)) {            // BMP280 / BME280
    const uint8_t t = id == 0x60 ? BARO_BME280 : BARO_BMP280;
    if (want != BARO_AUTO && want != t) return false;
    uint8_t cal[24];
    wr1(0xE0, 0xB6); delay(5);                                                                     // soft reset
    if (!rdN(a, 0x88, cal, 24)) return false;
    auto u16 = [&](int i) { return (uint16_t)(cal[i] | (cal[i + 1] << 8)); };
    auto i16 = [&](int i) { return (int16_t)(cal[i] | (cal[i + 1] << 8)); };
    s_x = {u16(0), i16(2), i16(4), u16(6), i16(8), i16(10), i16(12), i16(14), i16(16), i16(18), i16(20), i16(22)};
    if (t == BARO_BME280) wr1(0xF2, 0x00);                                                         // humidity off
    wr1(0xF5, 0x08);                                                                               // standby 0.5 ms, IIR coefficient 4
    wr1(0xF4, (2 << 5) | (5 << 2) | 3);                                                            // T x2, P x16, normal mode (~22 Hz)
    s_type = t; g_baroInfo.chipId = id; return true;
  }
  if (rdN(a, 0x00, &id, 1) && (id == 0x50 || id == 0x60)) {                                        // BMP388 (0x50) / BMP390 (0x60)
    const uint8_t t = id == 0x50 ? BARO_BMP388 : BARO_BMP390;
    if (want != BARO_AUTO && want != t) return false;
    uint8_t cal[21];
    wr1(0x7E, 0xB6); delay(10);
    if (!rdN(a, 0x31, cal, 21)) return false;
    bm3Coeffs(cal, s_3);
    wr1(0x1C, 0x03);                                                                               // pressure x8, temperature x1
    wr1(0x1D, 0x03);                                                                               // 25 Hz
    wr1(0x1F, 0x04);                                                                               // IIR coefficient 3
    wr1(0x1B, 0x33);                                                                               // pressure + temperature on, normal mode
    s_type = t; g_baroInfo.chipId = id; return true;
  }
  return false;
}

bool baroInit(const HwConfig& hw) {
  memset(&g_baroInfo, 0, sizeof g_baroInfo);
#ifdef FC_SIM
  s_ok = true; s_type = BARO_BMP280; s_addr = 0x76; g_baroInfo.type = BARO_BMP280; g_baroInfo.addr = 0x76; g_baroInfo.chipId = 0x58;
  Serial.println("Baro: SIMULATOR (virtual BMP280)");
  (void)hw; return true;
#endif
  s_ok = false; s_type = 0; s_fails = 0;
  if (hw.baro == BARO_OFF || hw.pin[F_SDA] == PIN_NONE || hw.pin[F_SCL] == PIN_NONE) return false;
  if (!imuWireStarted()) { Wire.begin(hw.pin[F_SDA], hw.pin[F_SCL], (uint32_t)hw.i2cKhz * 1000u); Wire.setTimeOut(5); }
  for (int attempt = 0; attempt < 2 && !g_baroInfo.type; attempt++) {                              // 2nd pass: slow-starting modules
    if (attempt) delay(30);
    for (uint8_t a : {0x76, 0x77}) {
      Wire.beginTransmission(a);
      if (Wire.endTransmission() != 0) continue;                                                   // nobody home
      uint8_t id = 0;
      if (!g_baroInfo.seenAddr) { g_baroInfo.seenAddr = a; if (!rdN(a, 0xD0, &id, 1) || !id) rdN(a, 0x00, &id, 1); g_baroInfo.seenId = id; }
      if (probe(a, hw.baro)) { g_baroInfo.type = s_type; g_baroInfo.addr = a; break; }
    }
  }
  if (!g_baroInfo.type) {
    if (g_baroInfo.seenAddr) Serial.printf("Baro: device at 0x%02X (ID 0x%02X) not accepted - wrong type selected or unsupported chip\n", g_baroInfo.seenAddr, g_baroInfo.seenId);
    else Serial.println("Baro: none found (BMP280/BME280/BMP388/BMP390 expected at 0x76/0x77)");
    return false;
  }
  s_ok = true; s_addr = g_baroInfo.addr;
  Serial.printf("Baro: %s at 0x%02X\n", BARO_NAMES[s_type], s_addr);
  return true;
}

bool baroPoll(uint32_t now) {
  if (!s_type || now - s_last < 40) return false;                                                  // 25 Hz
  s_last = now;
#ifdef FC_SIM
  s_pa = simPressure(); s_tc = simTemperature(); s_ok = true; return true;
#endif
  uint8_t b[6]; double tC = 0, pPa = 0;
  if (s_type <= BARO_BME280) {
    if (!rdN(s_addr, 0xF7, b, 6)) { if (s_fails < 255 && ++s_fails > 25) s_ok = false; return false; }
    const int32_t adcP = ((int32_t)b[0] << 12) | ((int32_t)b[1] << 4) | (b[2] >> 4);
    const int32_t adcT = ((int32_t)b[3] << 12) | ((int32_t)b[4] << 4) | (b[5] >> 4);
    if (adcP == 0x80000 || adcT == 0x80000) return false;                                           // not measured yet
    bmxCompensate(s_x, adcT, adcP, tC, pPa);
  } else {
    if (!rdN(s_addr, 0x04, b, 6)) { if (s_fails < 255 && ++s_fails > 25) s_ok = false; return false; }
    const uint32_t uP = ((uint32_t)b[2] << 16) | ((uint32_t)b[1] << 8) | b[0];
    const uint32_t uT = ((uint32_t)b[5] << 16) | ((uint32_t)b[4] << 8) | b[3];
    bm3Compensate(s_3, uT, uP, tC, pPa);
  }
  if (!(pPa > 30000.0 && pPa < 110000.0) || !(tC > -40.0 && tC < 100.0)) { if (s_fails < 255 && ++s_fails > 25) s_ok = false; return false; }
  s_fails = 0; s_ok = true; s_pa = (float)pPa; s_tc = (float)tC;
  return true;
}

float baroPressure() { return s_pa; }
float baroTemperature() { return s_tc; }
bool  baroHealthy() { return s_type && s_ok; }
