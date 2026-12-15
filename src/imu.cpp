// imu.cpp - IMU hardware abstraction.
//   Buses : I2C (Wire, any pins) or SPI (FSPI host, any pins via GPIO matrix), chosen at runtime from g_hw.
//   Chips : InvenSense MPU-6050/6000/6500/9250/6886, ICM-20602/20608/20689/20948, ICM-42688-P/42605,
//           Bosch BMI160/BMI088, ST LSM6DS3/DSL/DSO/DSR (+ISM330), QST QMI8658,
//           CEVA/Hillcrest BNO080/BNO085/BNO086 (SH-2 sensor hub, I2C only, calibrated gyro + accel + mag).
//   All sensors are configured for ~1 kHz+ output, gyro +-2000 dps and accel +-8 g (BMI088: +-12 g),
//   then converted to g and deg/s in the chip frame and rotated to the FLU body frame with g_hw.align.
#include "imu.h"
#include "sim.h"
#include <Wire.h>
#include <SPI.h>
#include <Preferences.h>

const char* const IMU_NAMES[IMU_TYPE_COUNT] = {
  "none", "MPU-6050", "MPU-6000", "MPU-6500", "MPU-9250", "MPU-6886",
  "ICM-20602", "ICM-20608", "ICM-20689", "ICM-20948",
  "ICM-42688-P", "ICM-42605",
  "BMI160", "BMI088",
  "LSM6DS3", "LSM6DSL/DS3TR-C", "LSM6DSO", "LSM6DSR/ISM330",
  "QMI8658", "BNO080/085/086"};

ImuInfo g_imuInfo;

// ================================================================= bus layer
struct Dev { bool spi; uint8_t addr; uint8_t cs; bool dummy; };   // dummy = BMI088 accel SPI read byte
static SPIClass* s_spi = nullptr;
static uint32_t  s_spiHz = 8000000;

static bool i2cWr(uint8_t a, uint8_t reg, uint8_t v) {
  Wire.beginTransmission(a); Wire.write(reg); Wire.write(v);
  return Wire.endTransmission() == 0;
}
static bool i2cRd(uint8_t a, uint8_t reg, uint8_t* buf, uint8_t n) {
  Wire.beginTransmission(a); Wire.write(reg);
  if (Wire.endTransmission(false) != 0) return false;
  if (Wire.requestFrom(a, n) != n) return false;
  for (uint8_t i = 0; i < n; i++) buf[i] = Wire.read();
  return true;
}
static bool wr(const Dev& d, uint8_t reg, uint8_t v) {
  if (!d.spi) return i2cWr(d.addr, reg, v);
  s_spi->beginTransaction(SPISettings(1000000, MSBFIRST, SPI_MODE3));     // MPU-6000 needs <= 1 MHz writes
  digitalWrite(d.cs, LOW); s_spi->transfer(reg & 0x7F); s_spi->transfer(v); digitalWrite(d.cs, HIGH);
  s_spi->endTransaction();
  delayMicroseconds(2);
  return true;
}
static bool rd(const Dev& d, uint8_t reg, uint8_t* b, uint8_t n, bool fast = false) {
  if (!d.spi) return i2cRd(d.addr, reg, b, n);
  s_spi->beginTransaction(SPISettings(fast ? s_spiHz : 1000000, MSBFIRST, SPI_MODE3));
  digitalWrite(d.cs, LOW);
  s_spi->transfer(reg | 0x80);
  if (d.dummy) s_spi->transfer(0);
  memset(b, 0, n); s_spi->transfer(b, n);
  digitalWrite(d.cs, HIGH);
  s_spi->endTransaction();
  return true;
}
static uint8_t rd8(const Dev& d, uint8_t reg) { uint8_t v = 0; if (!rd(d, reg, &v, 1)) return 0; return v; }
static bool present(const Dev& d) {             // I2C: device ACKs. SPI: a reply that is not a floating bus
  if (!d.spi) { Wire.beginTransmission(d.addr); return Wire.endTransmission() == 0; }
  uint8_t a = rd8(d, 0x75), b = rd8(d, 0x00), c = rd8(d, 0x0F);
  return !((a == 0 || a == 0xFF) && (b == 0 || b == 0xFF) && (c == 0 || c == 0xFF));
}

// ================================================================= sensor state
static Dev     s_dev, s_acc;                    // s_acc only used by BMI088 (separate accel die)
static uint8_t s_type = IMU_NONE;
static uint8_t s_reg, s_len, s_aOff, s_gOff; static bool s_be;
static float   s_aScale = 4096.0f, s_gScale = 16.4f;
static int8_t  s_rot[3][3];                     // chip -> FLU body rotation (entries -1/0/1)

static void setFormat(uint8_t reg, uint8_t len, uint8_t aOff, uint8_t gOff, bool be, float aLsb, float gLsb) {
  s_reg = reg; s_len = len; s_aOff = aOff; s_gOff = gOff; s_be = be; s_aScale = 1.0f / aLsb; s_gScale = 1.0f / gLsb;
}

static void rotFor(uint8_t align, int8_t R[3][3]) {
  // body = Rz(-theta) * F * chip, theta = clockwise mounting angle seen from above, F = flip about the roll axis.
  static const int8_t C[4] = {1, 0, -1, 0}, S[4] = {0, 1, 0, -1};
  const int q = align & 3; const int8_t c = C[q], s = S[q], f = (align & 4) ? -1 : 1;
  const int8_t T[3][3] = {{c, (int8_t)(s * f), 0}, {(int8_t)(-s), (int8_t)(c * f), 0}, {0, 0, f}};
  memcpy(R, T, sizeof T);
}
static uint8_t s_align = 0;
static bool s_wireStarted = false;                 // the shared I2C bus was started for the IMU (the barometer reuses it)
bool imuWireStarted() { return s_wireStarted; }
static void buildRotation(uint8_t align) { s_align = align & 7; rotFor(s_align, s_rot); }
static void levelLoad();
static inline void toBody(const float c[3], float b[3]) {
  for (int i = 0; i < 3; i++) b[i] = s_rot[i][0] * c[0] + s_rot[i][1] * c[1] + s_rot[i][2] * c[2];
}

// ================================================================= identification
static uint8_t identify(const Dev& d, uint8_t& who) {
  if (d.spi) { rd8(d, 0x7F); delay(1); }        // BMI160: a dummy read switches the interface to SPI
  who = rd8(d, 0x75);                           // InvenSense WHO_AM_I
  switch (who) {
    case 0x68: return d.spi ? IMU_MPU6000 : IMU_MPU6050;
    case 0x72: return IMU_MPU6050;              // common GY-521 clone ID
    case 0x70: return IMU_MPU6500;
    case 0x71: case 0x73: return IMU_MPU9250;   // MPU-9250 / MPU-9255
    case 0x19: return IMU_MPU6886;
    case 0x11: case 0x12: return IMU_ICM20602;  // ICM-20600 / ICM-20602
    case 0xAF: return IMU_ICM20608;
    case 0x98: return IMU_ICM20689;
    case 0x47: return IMU_ICM42688;
    case 0x42: return IMU_ICM42605;
  }
  who = rd8(d, 0x00);                           // ICM-20948 (bank 0), Bosch and QST chip IDs
  switch (who) {
    case 0xEA: return IMU_ICM20948;
    case 0xD1: return IMU_BMI160;
    case 0x0F: return IMU_BMI088;               // BMI088 gyro die
    case 0x05: return IMU_QMI8658;
  }
  who = rd8(d, 0x0F);                           // ST WHO_AM_I
  switch (who) {
    case 0x69: return IMU_LSM6DS3;
    case 0x6A: return IMU_LSM6DSL;
    case 0x6C: return IMU_LSM6DSO;
    case 0x6B: return IMU_LSM6DSR;
  }
  return IMU_NONE;
}

// ================================================================= per-family setup
static bool setupMpu(const Dev& d, uint8_t t) {
  wr(d, 0x6B, 0x80); delay(100);                // device reset
  if (d.spi) { wr(d, 0x68, 0x07); delay(100); } // signal path reset (SPI parts)
  wr(d, 0x6B, 0x01); delay(20);                 // clock = PLL
  wr(d, 0x6A, d.spi ? 0x10 : 0x00);             // SPI: disable I2C interface; I2C: aux master off
  const bool legacy = (t == IMU_MPU6050 || t == IMU_MPU6000);
  wr(d, 0x1A, 0x00);                            // gyro DLPF 250/260 Hz, 8 kHz internal
  wr(d, 0x19, legacy ? 7 : 0);                  // 1 kHz output on 6050/6000 (newer parts ignore DIV here)
  wr(d, 0x1B, 0x18);                            // +-2000 dps
  wr(d, 0x1C, 0x10);                            // +-8 g
  if (!legacy) wr(d, 0x1D, 0x01);               // accel DLPF ~218 Hz
  if (!d.spi) wr(d, 0x37, 0x02);                // I2C bypass (exposes AK8963 on MPU-9250)
  delay(10);
  setFormat(0x3B, 14, 0, 8, true, 4096.0f, 16.4f);
  return (rd8(d, 0x1B) & 0x18) == 0x18;
}
static bool setupIcm426(const Dev& d) {
  wr(d, 0x76, 0x00);                            // register bank 0
  wr(d, 0x11, 0x01); delay(5);                  // soft reset
  wr(d, 0x4E, 0x0F); delay(2);                  // gyro + accel low-noise mode
  wr(d, 0x4F, 0x06);                            // gyro 2000 dps, 1 kHz
  wr(d, 0x50, 0x26);                            // accel 8 g, 1 kHz
  delay(50);
  setFormat(0x1F, 12, 0, 6, true, 4096.0f, 16.4f);
  return rd8(d, 0x4F) == 0x06;
}
static bool setupIcm20948(const Dev& d) {
  wr(d, 0x7F, 0x00);                            // bank 0
  wr(d, 0x06, 0x80); delay(60);                 // reset
  wr(d, 0x06, 0x01); delay(20);                 // auto clock, wake
  wr(d, 0x07, 0x00);                            // accel + gyro on
  if (d.spi) wr(d, 0x03, 0x10);                 // I2C interface off
  wr(d, 0x7F, 0x20);                            // bank 2
  wr(d, 0x00, 0x00);                            // gyro ODR 1.1 kHz
  wr(d, 0x01, 0x07);                            // 2000 dps, DLPF on (197 Hz)
  wr(d, 0x10, 0x00); wr(d, 0x11, 0x00);         // accel ODR 1.1 kHz
  wr(d, 0x14, 0x05);                            // 8 g, DLPF on
  uint8_t chk = rd8(d, 0x01);
  wr(d, 0x7F, 0x00);
  delay(20);
  setFormat(0x2D, 12, 0, 6, true, 4096.0f, 16.4f);
  return chk == 0x07;
}
static bool setupBmi160(const Dev& d) {
  wr(d, 0x7E, 0xB6); delay(100);                // soft reset
  if (d.spi) { rd8(d, 0x7F); delay(1); }
  wr(d, 0x7E, 0x11); delay(10);                 // accel normal mode
  wr(d, 0x7E, 0x15); delay(90);                 // gyro normal mode
  wr(d, 0x40, 0x2C);                            // accel 1600 Hz, normal filter
  wr(d, 0x41, 0x08);                            // +-8 g
  wr(d, 0x42, 0x2C);                            // gyro 1600 Hz
  wr(d, 0x43, 0x00);                            // +-2000 dps
  delay(10);
  setFormat(0x0C, 12, 6, 0, false, 4096.0f, 16.4f);
  return rd8(d, 0x43) == 0x00 && rd8(d, 0x00) == 0xD1;
}
static bool setupLsm6(const Dev& d) {
  wr(d, 0x12, 0x01); delay(20);                 // CTRL3_C: software reset
  wr(d, 0x12, 0x44);                            // BDU + register auto-increment
  wr(d, 0x10, 0x8C);                            // CTRL1_XL: 1.66 kHz, +-8 g
  wr(d, 0x11, 0x8C);                            // CTRL2_G : 1.66 kHz, +-2000 dps
  delay(20);
  setFormat(0x22, 12, 6, 0, false, 1.0f / 0.000244f, 1.0f / 0.070f);
  return rd8(d, 0x11) == 0x8C;
}
static bool setupQmi8658(const Dev& d) {
  wr(d, 0x60, 0xB0); delay(30);                 // soft reset
  wr(d, 0x02, 0x40);                            // CTRL1: address auto-increment, little endian, 4-wire SPI
  wr(d, 0x03, 0x23);                            // CTRL2: accel +-8 g, ~900 Hz
  wr(d, 0x04, 0x73);                            // CTRL3: gyro +-2048 dps, ~900 Hz
  wr(d, 0x06, 0x00);                            // CTRL5: on-chip LPF off (we filter)
  wr(d, 0x08, 0x03);                            // CTRL7: accel + gyro enable
  delay(50);
  setFormat(0x35, 12, 0, 6, false, 4096.0f, 16.0f);
  return rd8(d, 0x04) == 0x73;
}
static bool setupBmi088(const Dev& g, const Dev& a) {
  if (a.spi) rd8(a, 0x00);                      // rising CS edge -> accel enters SPI mode
  wr(a, 0x7E, 0xB6); delay(5);                  // accel soft reset
  if (a.spi) rd8(a, 0x00);
  wr(a, 0x7D, 0x04); delay(50);                 // accel on
  wr(a, 0x7C, 0x00); delay(5);                  // active mode
  wr(a, 0x40, 0xAC);                            // 1600 Hz, normal filter
  wr(a, 0x41, 0x02);                            // +-12 g
  wr(g, 0x14, 0xB6); delay(35);                 // gyro soft reset
  wr(g, 0x0F, 0x00);                            // +-2000 dps
  wr(g, 0x10, 0x01);                            // 2 kHz ODR, 230 Hz filter
  wr(g, 0x11, 0x00);                            // normal power
  delay(10);
  s_aScale = 1.0f / (32768.0f / 12.0f); s_gScale = 1.0f / 16.384f;
  return rd8(a, 0x00) == 0x1E && rd8(g, 0x0F) == 0x00;
}

// ---- AK8963 magnetometer (inside the MPU-9250, I2C bypass) ----
#define AK_ADDR 0x0C
static float s_akAdj[3] = {1, 1, 1};
static bool  s_akOk = false, s_haveMag = false;
static float s_magOff[3] = {0, 0, 0}, s_lastMag[3] = {0, 0, 0};
static float s_mMin[3], s_mMax[3];
static volatile bool s_magCalOn = false;

static void setupAk8963() {
  uint8_t who = 0;
  if (!(i2cRd(AK_ADDR, 0x00, &who, 1) && who == 0x48)) return;
  uint8_t asa[3];
  i2cWr(AK_ADDR, 0x0A, 0x00); delay(10);
  i2cWr(AK_ADDR, 0x0A, 0x0F); delay(10);         // fuse ROM
  i2cRd(AK_ADDR, 0x10, asa, 3);
  for (int i = 0; i < 3; i++) s_akAdj[i] = (asa[i] - 128) / 256.0f + 1.0f;
  i2cWr(AK_ADDR, 0x0A, 0x00); delay(10);
  i2cWr(AK_ADDR, 0x0A, 0x16); delay(10);         // 16-bit, continuous mode 2 (100 Hz)
  s_akOk = true;
}

// ---- BNO08x sensor hub (CEVA SH-2 over SHTP, I2C) ----
// The hub does its own sensor calibration and delivers calibrated gyro (rad/s), accel (m/s^2) and magnetic
// field (uT) as periodic input reports; we poll them and feed the same Mahony AHRS as every other chip.
// No INT/RST wiring is needed (soft reset + polling); the chip frame is the one printed on the breakout.
#define BNO_ADDR0 0x4A                          // default (DI/SA0 low), 0x4B with SA0 high
#define BNO_ADDR1 0x4B
#ifndef BNO_GYRO_US
#define BNO_GYRO_US 2500                        // calibrated gyro report interval (400 Hz; the hub clamps to what it supports)
#endif
#ifndef BNO_ACC_US
#define BNO_ACC_US 10000                        // accelerometer 100 Hz (only the attitude correction needs it)
#endif
#ifndef BNO_MAG_US
#define BNO_MAG_US 20000                        // magnetometer 50 Hz, same as the AK8963 path
#endif
#define BNO_STALE_US 20000                      // no gyro report for 20 ms -> imuRead() fails (flight task disarms after 5 fails)
#define BNO_CHUNK    60                         // data bytes per I2C read transaction (+4 header bytes)
#define SHTP_CH_EXEC    1
#define SHTP_CH_CONTROL 2
#define SHTP_CH_REPORTS 3
#define SH2_REPORT_ACC  0x01
#define SH2_REPORT_GYRO 0x02
#define SH2_REPORT_MAG  0x03

static uint8_t  s_bnoAddr = 0, s_bnoSeq[6];     // TX sequence number per SHTP channel
static uint8_t  s_bnoBuf[96];                   // payload of the packet just received (header stripped)
static uint16_t s_bnoLen = 0;
static uint8_t  s_bnoChan = 0;
static float    s_bnoAcc[3], s_bnoGyr[3];       // newest samples, chip frame, g and deg/s
static float    s_bnoMag[3];                    // newest magnetometer sample, chip frame, uT
static bool     s_bnoMagNew = false, s_bnoHaveAcc = false, s_bnoHaveGyro = false, s_bnoReset = false;
static uint8_t  s_bnoMagAcc = 0;                // hub's magnetometer accuracy 0 (unreliable) .. 3 (high)
static uint32_t s_bnoGyroUs = 0, s_bnoRetryUs = 0;

static bool bnoSend(uint8_t chan, const uint8_t* data, uint8_t n) {
  const uint16_t total = n + 4;
  Wire.beginTransmission(s_bnoAddr);
  Wire.write((uint8_t)(total & 0xFF)); Wire.write((uint8_t)(total >> 8));
  Wire.write(chan); Wire.write(s_bnoSeq[chan]++);
  Wire.write(data, n);
  return Wire.endTransmission() == 0;
}

// Reads one SHTP packet into s_bnoBuf. A header read tells the packet length (0 = nothing waiting), then the
// payload is read in chunks, each preceded by a repeated 4-byte header that is discarded.
static bool bnoRecv() {
  if (Wire.requestFrom(s_bnoAddr, (uint8_t)4) != 4) return false;
  uint8_t h[4];
  for (int i = 0; i < 4; i++) h[i] = Wire.read();
  const uint16_t total = (uint16_t)(h[0] | (h[1] << 8)) & 0x7FFF;      // bit 15 = continuation flag
  if (total <= 4 || total > 512) return false;                          // empty, or a floating/garbage bus
  uint16_t remain = total - 4, got = 0;
  while (remain) {
    const uint8_t n = remain > BNO_CHUNK ? BNO_CHUNK : (uint8_t)remain;
    if (Wire.requestFrom(s_bnoAddr, (uint8_t)(n + 4)) != (size_t)(n + 4)) return false;
    for (int i = 0; i < 4; i++) Wire.read();
    for (uint8_t i = 0; i < n; i++) { const uint8_t b = Wire.read(); if (got < sizeof s_bnoBuf) s_bnoBuf[got++] = b; }
    remain -= n;
  }
  s_bnoLen = got; s_bnoChan = h[2];
  return true;
}

static void bnoSetFeature(uint8_t id, uint32_t us) {                    // SH-2 "Set Feature Command" (0xFD)
  const uint8_t p[17] = {0xFD, id, 0, 0, 0, (uint8_t)us, (uint8_t)(us >> 8), (uint8_t)(us >> 16), (uint8_t)(us >> 24),
                         0, 0, 0, 0, 0, 0, 0, 0};
  bnoSend(SHTP_CH_CONTROL, p, sizeof p);
}
static void bnoEnableReports() {
  bnoSetFeature(SH2_REPORT_GYRO, BNO_GYRO_US);
  bnoSetFeature(SH2_REPORT_ACC,  BNO_ACC_US);
  bnoSetFeature(SH2_REPORT_MAG,  BNO_MAG_US);
}

// Walks the sensor reports of one channel-3 packet. Layout: [0xFB base timestamp (5 B)] then reports of
// ID, seq, status (bits 1:0 = accuracy), delay, x, y, z (int16 LE) = 10 bytes for accel / gyro / mag.
static void bnoParseReports() {
  uint16_t i = 0;
  while (i < s_bnoLen) {
    const uint8_t id = s_bnoBuf[i];
    uint8_t len;
    switch (id) {
      case 0xFB: case 0xFA: len = 5; break;                             // base timestamp / timestamp rebase
      case 0x01: case 0x02: case 0x03: case 0x04: case 0x06: len = 10; break;
      case 0x05: len = 14; break;                                       // rotation vector
      case 0x08: len = 12; break;                                       // game rotation vector
      default: return;                                                  // unknown report: stop, don't guess its length
    }
    if (i + len > s_bnoLen) return;
    const uint8_t* r = s_bnoBuf + i;
    if (id >= SH2_REPORT_ACC && id <= SH2_REPORT_MAG) {
      const float v[3] = {(float)(int16_t)(r[4] | (r[5] << 8)), (float)(int16_t)(r[6] | (r[7] << 8)), (float)(int16_t)(r[8] | (r[9] << 8))};
      if (id == SH2_REPORT_ACC) {                                       // Q8, m/s^2 -> g
        for (int k = 0; k < 3; k++) s_bnoAcc[k] = v[k] * (1.0f / (256.0f * 9.80665f));
        s_bnoHaveAcc = true;
      } else if (id == SH2_REPORT_GYRO) {                               // Q9, rad/s -> deg/s
        for (int k = 0; k < 3; k++) s_bnoGyr[k] = v[k] * (57.29577951f / 512.0f);
        s_bnoHaveGyro = true; s_bnoGyroUs = micros();
      } else {                                                          // Q4, uT
        for (int k = 0; k < 3; k++) s_bnoMag[k] = v[k] * (1.0f / 16.0f);
        s_bnoMagAcc = r[2] & 3; s_bnoMagNew = true;
      }
    }
    i += len;
  }
}

static void bnoPump(uint8_t maxPackets) {
  for (uint8_t k = 0; k < maxPackets && bnoRecv(); k++) {
    if (s_bnoChan == SHTP_CH_REPORTS) bnoParseReports();
    else if (s_bnoChan == SHTP_CH_EXEC && s_bnoLen >= 1 && s_bnoBuf[0] == 1) s_bnoReset = true;   // hub restarted -> reports are off
  }
}

static bool bnoRead(float acc[3], float gyr[3]) {
  bnoPump(3);
  const uint32_t now = micros();
  if (s_bnoReset) { s_bnoReset = false; bnoEnableReports(); }
  if (now - s_bnoGyroUs > BNO_STALE_US) {                               // stalled: poke the hub every 0.5 s in case it restarted
    if (now - s_bnoRetryUs > 500000) { s_bnoRetryUs = now; bnoEnableReports(); }
    return false;
  }
  for (int i = 0; i < 3; i++) { acc[i] = s_bnoAcc[i]; gyr[i] = s_bnoGyr[i]; }   // between reports the last value is held
  return true;
}

// Probe one address: soft reset, confirm with the SH-2 product-ID request, enable the reports, wait for data.
static bool tryBno(uint8_t addr) {
  s_bnoAddr = addr; memset(s_bnoSeq, 0, sizeof s_bnoSeq);
  s_bnoHaveAcc = s_bnoHaveGyro = s_bnoMagNew = s_bnoReset = false; s_bnoMagAcc = 0;
  Wire.beginTransmission(addr);
  if (Wire.endTransmission() != 0) return false;                        // nothing there

  const uint8_t rst = 1; bnoSend(SHTP_CH_EXEC, &rst, 1);                // soft reset
  delay(150);
  for (int k = 0; k < 12 && bnoRecv(); k++) {}                          // flush advertisement + reset-complete
  delay(100);

  const uint8_t req[2] = {0xF9, 0};                                     // product ID request
  bnoSend(SHTP_CH_CONTROL, req, 2);
  bool id = false;
  for (int k = 0; k < 60 && !id; k++) {                                 // up to ~600 ms
    delay(10);
    for (int n = 0; n < 4 && bnoRecv(); n++)
      if (s_bnoChan == SHTP_CH_CONTROL && s_bnoLen >= 8 && s_bnoBuf[0] == 0xF8) {
        const uint32_t part = s_bnoBuf[4] | (s_bnoBuf[5] << 8) | (s_bnoBuf[6] << 16) | ((uint32_t)s_bnoBuf[7] << 24);
        Serial.printf("IMU: BNO08x at 0x%02X, SH-2 part %lu, sw %u.%u\n", addr, (unsigned long)part, s_bnoBuf[2], s_bnoBuf[3]);
        id = true;
      }
  }
  if (!id) { Serial.printf("IMU: 0x%02X answers but is not a BNO08x sensor hub\n", addr); return false; }

  bnoEnableReports();
  const uint32_t t0 = millis();
  while (millis() - t0 < 600 && !(s_bnoHaveGyro && s_bnoHaveAcc)) { bnoPump(4); delay(2); }
  if (!(s_bnoHaveGyro && s_bnoHaveAcc)) { Serial.println("IMU: BNO08x found but no gyro/accel reports arrived"); return false; }
  s_bnoReset = false; s_bnoGyroUs = micros(); s_bnoRetryUs = micros();
  g_imuInfo.type = IMU_BNO085; g_imuInfo.bus = BUS_I2C; g_imuInfo.addr = addr; g_imuInfo.whoami = 0;   // the hub has no WHO_AM_I
  s_type = IMU_BNO085;
  return true;
}

static bool configure(uint8_t t) {
  switch (t) {
    case IMU_MPU6050: case IMU_MPU6000: case IMU_MPU6500: case IMU_MPU9250: case IMU_MPU6886:
    case IMU_ICM20602: case IMU_ICM20608: case IMU_ICM20689: return setupMpu(s_dev, t);
    case IMU_ICM20948: return setupIcm20948(s_dev);
    case IMU_ICM42688: case IMU_ICM42605: return setupIcm426(s_dev);
    case IMU_BMI160:   return setupBmi160(s_dev);
    case IMU_BMI088:   return setupBmi088(s_dev, s_acc);
    case IMU_LSM6DS3: case IMU_LSM6DSL: case IMU_LSM6DSO: case IMU_LSM6DSR: return setupLsm6(s_dev);
    case IMU_QMI8658:  return setupQmi8658(s_dev);
  }
  return false;
}

// Try one device: identify (or accept the forced type), locate the BMI088 accel die, configure.
static bool tryDev(const Dev& d, const HwConfig& hw) {
  if (hw.imuType == IMU_BNO085) return false;     // BNO08x has no register map; it is probed separately by tryBno() (I2C only)
  if (!present(d)) return false;
  uint8_t who = 0, t = identify(d, who);
  if (hw.imuType) {
    if (t != hw.imuType) Serial.printf("IMU: forced %s, chip reports ID 0x%02X\n", IMU_NAMES[hw.imuType], who);
    t = hw.imuType;
  }
  if (t == IMU_NONE) { Serial.printf("IMU: unknown device (ID bytes 0x%02X)\n", who); return false; }
  s_dev = d;
  if (t == IMU_BMI088) {
    bool found = false;
    if (d.spi) {
      if (hw.pin[F_CS2] != PIN_NONE) { s_acc = {true, 0, hw.pin[F_CS2], true}; rd8(s_acc, 0x00); found = rd8(s_acc, 0x00) == 0x1E; }
    } else {
      for (uint8_t a : {0x18, 0x19}) { s_acc = {false, a, 0, false}; if (rd8(s_acc, 0x00) == 0x1E) { found = true; break; } }
    }
    if (!found) { Serial.println("IMU: BMI088 gyro found but accel die missing (SPI needs CS2)"); return false; }
  }
  if (!configure(t)) { Serial.printf("IMU: %s did not accept configuration\n", IMU_NAMES[t]); return false; }
  s_type = t;
  g_imuInfo.type = t; g_imuInfo.bus = d.spi ? BUS_SPI : BUS_I2C; g_imuInfo.addr = d.addr; g_imuInfo.whoami = who;
  return true;
}

bool imuInit(const HwConfig& hw) {
  memset(&g_imuInfo, 0, sizeof g_imuInfo);
  buildRotation(hw.align);
  levelLoad();                                     // saved level reference (only valid for the same mounting option)
#ifdef FC_SIM
  buildRotation(0);                                // the virtual sensor already reports in the FLU body frame
  simInit(); s_type = IMU_MPU6500;
  g_imuInfo.type = IMU_MPU6500; g_imuInfo.bus = BUS_I2C; g_imuInfo.addr = 0x68; g_imuInfo.whoami = 0x70;
  Serial.println("IMU: SIMULATOR (virtual MPU-6500) - mounting option ignored");
  imuGyroCalStart(false);
  return true;
#endif
  s_spiHz = (uint32_t)hw.spiMhz * 1000000u;
  const uint8_t* p = hw.pin;
  const bool haveSpi = p[F_SCK] != PIN_NONE && p[F_MISO] != PIN_NONE && p[F_MOSI] != PIN_NONE && p[F_CS] != PIN_NONE;
  const bool haveI2c = p[F_SDA] != PIN_NONE && p[F_SCL] != PIN_NONE;
  bool ok = false;

  if (haveSpi && hw.imuBus != BUS_I2C) {
    pinMode(p[F_CS], OUTPUT); digitalWrite(p[F_CS], HIGH);
    if (p[F_CS2] != PIN_NONE) { pinMode(p[F_CS2], OUTPUT); digitalWrite(p[F_CS2], HIGH); }
    s_spi = new SPIClass(FSPI);
    s_spi->begin(p[F_SCK], p[F_MISO], p[F_MOSI], -1);
    delay(5);
    ok = tryDev({true, 0, p[F_CS], false}, hw);
  }
  if (!ok && haveI2c && hw.imuBus != BUS_SPI) {
    Wire.begin(p[F_SDA], p[F_SCL], (uint32_t)hw.i2cKhz * 1000u);
    s_wireStarted = true;
    Wire.setTimeOut(5);
    for (uint8_t a = 0x08; a < 0x78 && g_imuInfo.scanN < sizeof g_imuInfo.scan; a++) {
      Wire.beginTransmission(a);
      if (Wire.endTransmission() == 0) g_imuInfo.scan[g_imuInfo.scanN++] = a;
    }
    uint8_t scanN = g_imuInfo.scanN, scan[16]; memcpy(scan, g_imuInfo.scan, sizeof scan);
    for (uint8_t a : {0x68, 0x69, 0x6A, 0x6B}) {
      if (tryDev({false, a, 0, false}, hw)) { ok = true; break; }
    }
    // BNO08x last: it has no WHO_AM_I, so it is only probed (with a soft reset) when nothing else matched.
    if (!ok && (hw.imuType == 0 || hw.imuType == IMU_BNO085)) {
      for (uint8_t a : {BNO_ADDR0, BNO_ADDR1}) {
        if (tryBno(a)) { ok = true; break; }
      }
    }
    g_imuInfo.scanN = scanN; memcpy(g_imuInfo.scan, scan, sizeof scan);
  }
  if (!ok) { Serial.println("IMU: no supported sensor found - check the Pins tab"); return false; }

  Serial.printf("IMU: %s on %s (ID 0x%02X)\n", IMU_NAMES[s_type], g_imuInfo.bus == BUS_SPI ? "SPI" : "I2C", g_imuInfo.whoami);
  if (s_type == IMU_MPU9250 && !s_dev.spi) setupAk8963();
  g_imuInfo.mag = s_akOk || s_type == IMU_BNO085;
  imuGyroCalStart(false);                          // boot: gyro bias only, keep the saved level
  return true;
}

// ================================================================= gyro + level calibration
// Calibration collects CAL_WINS windows of CAL_WIN samples (1 s total). Every window must be still (gyro and accel
// noise low) and agree with the first one; any motion restarts it, so a bump is caught after 0.25 s instead of after
// the whole run. The board's resting gravity vector gives the level reference: a rotation that makes it (0,0,1),
// applied to accel, gyro and mag, so roll/pitch read 0 in the calibration pose whatever the mounting tilt.
#define CAL_WIN   250
#define CAL_WINS  4
#define LEVEL_MAX_TILT_DEG 30.0f
static float  s_gyroOff[3];
static bool   s_gyroCal = false, s_calLevel = false, s_lvlRejected = false;
static int    s_calN = 0, s_calWin = 0;
static double s_wG[3], s_wGq[3], s_wA[3], s_wAq[3];          // current window sums
static double s_tG[3], s_tA[3];                              // accepted windows
static float  s_refG[3], s_refA[3];                          // first accepted window means
static float  s_lvl[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
static bool   s_lvlSet = false;
static float  s_chipAcc[3] = {0, 0, 1}, s_accDev = 1.0f;     // smoothed chip-frame accel + its noise, for orientation capture
static void seedAttitude(const float a[3]);

static inline void applyLevel(float v[3]) {
  if (!s_lvlSet) return;
  const float x = v[0], y = v[1], z = v[2];
  for (int i = 0; i < 3; i++) v[i] = s_lvl[i][0] * x + s_lvl[i][1] * y + s_lvl[i][2] * z;
}

static void levelSave() {
  Preferences p;
  if (!p.begin("imul", false)) return;
  if (s_lvlSet) { p.putBytes("lvl", s_lvl, sizeof s_lvl); p.putUChar("al", s_align); } else { p.remove("lvl"); p.remove("al"); }
  p.end();
}
static void levelLoad() {
  s_lvlSet = false;
  Preferences p;
  if (!p.begin("imul", true)) return;
  if (p.getBytesLength("lvl") == sizeof s_lvl && p.getUChar("al", 255) == s_align) { p.getBytes("lvl", s_lvl, sizeof s_lvl); s_lvlSet = true; }
  p.end();
}
// Rotation taking the measured gravity direction g (body frame) onto +Z. Returns false if the board is too far from flat.
static bool levelFrom(const float g[3]) {
  float n = sqrtf(g[0] * g[0] + g[1] * g[1] + g[2] * g[2]);
  if (n < 0.7f || n > 1.3f) return false;
  const float x = g[0] / n, y = g[1] / n, c = g[2] / n;
  if (c < cosf(LEVEL_MAX_TILT_DEG * 0.01745329f)) return false;
  const float sn = sqrtf(x * x + y * y);
  if (sn < 1e-4f) { memset(s_lvl, 0, sizeof s_lvl); s_lvl[0][0] = s_lvl[1][1] = s_lvl[2][2] = 1; }
  else {
    const float kx = y / sn, ky = -x / sn, k[3] = {kx, ky, 0};                      // axis = g x z, normalised
    const float K[3][3] = {{0, 0, ky}, {0, 0, -kx}, {-ky, kx, 0}};                 // cross-product matrix of k
    for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++)
      s_lvl[i][j] = (i == j ? c : 0) + (1 - c) * k[i] * k[j] + sn * K[i][j];       // Rodrigues
  }
  s_lvlSet = true;
  return true;
}

void imuGyroCalStart(bool level) {
  s_gyroCal = false; s_calN = 0; s_calWin = 0; s_calLevel = level; s_lvlRejected = false;
  for (int i = 0; i < 3; i++) { s_wG[i] = s_wGq[i] = s_wA[i] = s_wAq[i] = 0; s_tG[i] = s_tA[i] = 0; }
}
bool imuGyroCalibrated() { return s_gyroCal; }
uint8_t imuCalStatus() {
  if (s_gyroCal) return s_lvlRejected ? 101 : 100;
  return (uint8_t)((s_calWin * CAL_WIN + s_calN) * 99 / (CAL_WIN * CAL_WINS));
}
void imuLevelClear() { s_lvlSet = false; levelSave(); }
void imuSetAlign(uint8_t a) { buildRotation(a); imuLevelClear(); }

// One sample (body frame, before bias / level) into the calibration state machine.
static void calFeed(const float g[3], const float a[3]) {
  for (int i = 0; i < 3; i++) { s_wG[i] += g[i]; s_wGq[i] += (double)g[i] * g[i]; s_wA[i] += a[i]; s_wAq[i] += (double)a[i] * a[i]; }
  if (++s_calN < CAL_WIN) return;
  float mg[3], ma[3]; bool still = true;
  for (int i = 0; i < 3; i++) {
    mg[i] = (float)(s_wG[i] / CAL_WIN); ma[i] = (float)(s_wA[i] / CAL_WIN);
    double vg = s_wGq[i] / CAL_WIN - (double)mg[i] * mg[i], va = s_wAq[i] / CAL_WIN - (double)ma[i] * ma[i];
    if (sqrt(vg > 0 ? vg : 0) > 1.5 || fabsf(mg[i]) > 30.0f || sqrt(va > 0 ? va : 0) > 0.03) still = false;
    if (s_calWin > 0 && (fabsf(mg[i] - s_refG[i]) > 2.0f || fabsf(ma[i] - s_refA[i]) > 0.05f)) still = false;
  }
  s_calN = 0;
  for (int i = 0; i < 3; i++) { s_wG[i] = s_wGq[i] = s_wA[i] = s_wAq[i] = 0; }
  if (!still) { s_calWin = 0; for (int i = 0; i < 3; i++) s_tG[i] = s_tA[i] = 0; return; }       // moved -> start over
  if (s_calWin == 0) for (int i = 0; i < 3; i++) { s_refG[i] = mg[i]; s_refA[i] = ma[i]; }
  for (int i = 0; i < 3; i++) { s_tG[i] += mg[i]; s_tA[i] += ma[i]; }
  if (++s_calWin < CAL_WINS) return;

  float acc[3];
  for (int i = 0; i < 3; i++) { s_gyroOff[i] = (float)(s_tG[i] / CAL_WINS); acc[i] = (float)(s_tA[i] / CAL_WINS); }
  if (s_calLevel) {
    if (levelFrom(acc)) levelSave(); else s_lvlRejected = true;                                   // board not flat enough: keep old level
  }
  applyLevel(acc);
  seedAttitude(acc);                                                                              // snap to level, yaw 0
  s_gyroCal = true;
}

// ---- orientation auto-detect: two still captures (level, then nose raised) pick the best of the 8 mounting options ----
static float s_oriG1[3]; static bool s_oriHave = false;
static bool oriStill() {
  float n = sqrtf(s_chipAcc[0] * s_chipAcc[0] + s_chipAcc[1] * s_chipAcc[1] + s_chipAcc[2] * s_chipAcc[2]);
  return n > 0.85f && n < 1.15f && s_accDev < 0.02f;
}
bool imuOrientCapture1() {
  if (!oriStill()) return false;
  memcpy(s_oriG1, s_chipAcc, sizeof s_oriG1); s_oriHave = true; return true;
}
// Returns the mounting option 0..7, or -1 = not steady / not enough tilt, -2 = no unambiguous match.
int imuOrientCapture2() {
  if (!s_oriHave || !oriStill()) return -1;
  float d[3]; for (int i = 0; i < 3; i++) d[i] = s_chipAcc[i] - s_oriG1[i];
  const float dn = sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
  if (dn < 0.25f) return -1;
  const float g1n = sqrtf(s_oriG1[0] * s_oriG1[0] + s_oriG1[1] * s_oriG1[1] + s_oriG1[2] * s_oriG1[2]);
  float best = -9, second = -9; int bi = -1;
  for (int a = 0; a < 8; a++) {
    int8_t R[3][3]; rotFor(a, R);
    float up = 0, fx = 0;                                       // level gravity must map to +Z, the tilt change to +X (nose up)
    for (int j = 0; j < 3; j++) { up += R[2][j] * s_oriG1[j]; fx += R[0][j] * d[j]; }
    const float sc = up / g1n + fx / dn;
    if (sc > best) { second = best; best = sc; bi = a; } else if (sc > second) second = sc;
  }
  s_oriHave = false;
  return (best > 1.6f && best - second > 0.3f) ? bi : -2;
}

void imuMagCalStart() {
  for (int i = 0; i < 3; i++) { s_mMin[i] = 1e9f; s_mMax[i] = -1e9f; }
  s_magCalOn = true;
}
bool imuMagCalActive() { return s_magCalOn; }
void imuMagCalFinish(float off[3]) {
  s_magCalOn = false;
  for (int i = 0; i < 3; i++) off[i] = (s_mMax[i] > s_mMin[i]) ? 0.5f * (s_mMax[i] + s_mMin[i]) : 0.0f;
}
void imuSetMagOffset(const float off[3]) { for (int i = 0; i < 3; i++) s_magOff[i] = off[i]; }

// ================================================================= sampling
static inline float s16(const uint8_t* b, bool be) {
  return (float)(int16_t)(be ? ((b[0] << 8) | b[1]) : ((b[1] << 8) | b[0]));
}

static bool readRaw(float acc[3], float gyr[3]) {
#ifdef FC_SIM
  simSensors(acc, gyr);
  return true;
#endif
  uint8_t b[14];
  if (s_type == IMU_BMI088) {
    if (!rd(s_dev, 0x02, b, 6, true) || !rd(s_acc, 0x12, b + 6, 6, true)) return false;
    for (int i = 0; i < 3; i++) { gyr[i] = s16(b + 2 * i, false) * s_gScale; acc[i] = s16(b + 6 + 2 * i, false) * s_aScale; }
    return true;
  }
  if (!rd(s_dev, s_reg, b, s_len, true)) return false;
  for (int i = 0; i < 3; i++) {
    acc[i] = s16(b + s_aOff + 2 * i, s_be) * s_aScale;
    gyr[i] = s16(b + s_gOff + 2 * i, s_be) * s_gScale;
  }
  return true;
}

// Shared tail of every magnetometer path: chip-frame sample (uT) -> min/max for calibration, hard-iron offset, FLU body frame.
static void magSample(float chip[3], ImuData& d) {
  if (s_magCalOn) for (int i = 0; i < 3; i++) { if (chip[i] < s_mMin[i]) s_mMin[i] = chip[i]; if (chip[i] > s_mMax[i]) s_mMax[i] = chip[i]; }
  for (int i = 0; i < 3; i++) chip[i] -= s_magOff[i];
  toBody(chip, s_lastMag);
  applyLevel(s_lastMag);
  s_haveMag = true; d.magFresh = true;
}

bool imuRead(ImuData& d, bool wantMag) {
  float acc[3], gyr[3];
  if (s_type == IMU_NONE) return false;
  if (s_type == IMU_BNO085) { if (!bnoRead(acc, gyr)) return false; }
  else if (!readRaw(acc, gyr)) return false;
  if (acc[0] == 0 && acc[1] == 0 && acc[2] == 0 && gyr[0] == 0 && gyr[1] == 0 && gyr[2] == 0) return false;  // bus stuck
  for (int i = 0; i < 3; i++) s_chipAcc[i] += 0.02f * (acc[i] - s_chipAcc[i]);              // for orientation auto-detect
  { float dv = fabsf(acc[0] - s_chipAcc[0]) + fabsf(acc[1] - s_chipAcc[1]) + fabsf(acc[2] - s_chipAcc[2]); s_accDev += 0.02f * (dv - s_accDev); }
  toBody(acc, d.accFlu);
  toBody(gyr, d.gyroFlu);

  if (!s_gyroCal) {                                // collect bias (and level) while the board is still
    calFeed(d.gyroFlu, d.accFlu);
    applyLevel(d.accFlu);
    for (int i = 0; i < 3; i++) d.gyroFlu[i] = 0;
  } else {
    for (int i = 0; i < 3; i++) d.gyroFlu[i] -= s_gyroOff[i];
    applyLevel(d.accFlu); applyLevel(d.gyroFlu);
  }
  d.rate[0] =  d.gyroFlu[0];                       // roll  : right-side-down positive
  d.rate[1] = -d.gyroFlu[1];                       // pitch : nose-up positive
  d.rate[2] = -d.gyroFlu[2];                       // yaw   : clockwise (from above) positive

  d.magFresh = false;
  if (wantMag && s_akOk) {
    static uint8_t div = 0;
    if (++div >= 20) {                             // 50 Hz
      div = 0;
      uint8_t m[8];
      if (i2cRd(AK_ADDR, 0x02, m, 8) && (m[0] & 1) && !(m[7] & 0x08)) {
        const float k = 0.15f;
        float ak[3] = {(int16_t)((m[2] << 8) | m[1]) * k * s_akAdj[0],
                       (int16_t)((m[4] << 8) | m[3]) * k * s_akAdj[1],
                       (int16_t)((m[6] << 8) | m[5]) * k * s_akAdj[2]};
        float chip[3] = {ak[1], ak[0], -ak[2]};    // AK8963 axes -> MPU axes
        magSample(chip, d);
      }
    }
  }
  if (s_type == IMU_BNO085) {
    // The hub already applies its own hard/soft-iron calibration. Use its samples for fusion only once it
    // reports medium/high accuracy (>= 2); an uncalibrated field would pull the yaw around. During the
    // manual min/max calibration (G1/G0) every sample is recorded regardless.
    if (wantMag && s_bnoMagNew && (s_bnoMagAcc >= 2 || s_magCalOn)) {
      float chip[3] = {s_bnoMag[0], s_bnoMag[1], s_bnoMag[2]};
      magSample(chip, d);
    }
    s_bnoMagNew = false;
  }
  for (int i = 0; i < 3; i++) d.magFlu[i] = s_lastMag[i];
  return true;
}

// ---- attitude ----
static float q0 = 1, q1 = 0, q2 = 0, q3 = 0;
static float s_roll = 0, s_pitch = 0, s_yaw = 0, s_aUp = 0;   // s_aUp: gravity-free vertical acceleration, m/s^2 (up +), lightly filtered
static uint32_t s_warm = 0;

// Start the filter from the measured gravity (FLU body frame, g) with yaw 0.
static void seedAttitude(const float a[3]) {
  const float n = sqrtf(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]);
  if (n < 0.5f) return;
  const float ax = a[0] / n, ay = a[1] / n, az = a[2] / n;
  const float phi = atan2f(ay, az), th = asinf(-ax > 1 ? 1 : (-ax < -1 ? -1 : -ax));       // roll, FLU pitch (nose-down +)
  const float cr = cosf(phi * 0.5f), sr = sinf(phi * 0.5f), cp = cosf(th * 0.5f), sp = sinf(th * 0.5f);
  q0 = cr * cp; q1 = sr * cp; q2 = cr * sp; q3 = -sr * sp;
  s_roll = phi * 57.29577951f; s_pitch = -th * 57.29577951f; s_yaw = 0;
  s_warm = 1500;                                                                            // short fast-convergence tail
}

// Mahony AHRS (x-io formulation, Kp only; gyro bias is removed by calibration).
void imuUpdateAttitude(const ImuData& d, float dt, float kp, bool useMag) {
  const float D2R = 0.01745329252f;
  float gx = d.gyroFlu[0] * D2R, gy = d.gyroFlu[1] * D2R, gz = d.gyroFlu[2] * D2R;
  float ax = d.accFlu[0], ay = d.accFlu[1], az = d.accFlu[2];
  if (s_warm < 2000) { s_warm++; kp = 10.0f; }     // fast convergence during the first 2 s
  float an = sqrtf(ax * ax + ay * ay + az * az);
  if (an > 0.7f && an < 1.3f) {                    // ignore accel during hard manoeuvres
    float inv = 1.0f / an; ax *= inv; ay *= inv; az *= inv;
    float q0q0 = q0 * q0, q0q1 = q0 * q1, q0q2 = q0 * q2, q0q3 = q0 * q3;
    float q1q1 = q1 * q1, q1q2 = q1 * q2, q1q3 = q1 * q3, q2q2 = q2 * q2, q2q3 = q2 * q3, q3q3 = q3 * q3;
    float hvx = q1q3 - q0q2, hvy = q0q1 + q2q3, hvz = q0q0 - 0.5f + q3q3;
    float ex = ay * hvz - az * hvy, ey = az * hvx - ax * hvz, ez = ax * hvy - ay * hvx;
    if (useMag && s_haveMag) {
      float mx = d.magFlu[0], my = d.magFlu[1], mz = d.magFlu[2];
      float mn = sqrtf(mx * mx + my * my + mz * mz);
      if (mn > 1e-3f) {
        mx /= mn; my /= mn; mz /= mn;
        float hx = 2.0f * (mx * (0.5f - q2q2 - q3q3) + my * (q1q2 - q0q3) + mz * (q1q3 + q0q2));
        float hy = 2.0f * (mx * (q1q2 + q0q3) + my * (0.5f - q1q1 - q3q3) + mz * (q2q3 - q0q1));
        float bx = sqrtf(hx * hx + hy * hy);
        float bz = 2.0f * (mx * (q1q3 - q0q2) + my * (q2q3 + q0q1) + mz * (0.5f - q1q1 - q2q2));
        float wx = bx * (0.5f - q2q2 - q3q3) + bz * (q1q3 - q0q2);
        float wy = bx * (q1q2 - q0q3) + bz * (q0q1 + q2q3);
        float wz = bx * (q0q2 + q1q3) + bz * (0.5f - q1q1 - q2q2);
        ex += my * wz - mz * wy; ey += mz * wx - mx * wz; ez += mx * wy - my * wx;
      }
    }
    gx += 2.0f * kp * ex; gy += 2.0f * kp * ey; gz += 2.0f * kp * ez;
  }
  gx *= 0.5f * dt; gy *= 0.5f * dt; gz *= 0.5f * dt;
  float qa = q0, qb = q1, qc = q2;
  q0 += -qb * gx - qc * gy - q3 * gz;
  q1 +=  qa * gx + qc * gz - q3 * gy;
  q2 +=  qa * gy - qb * gz + q3 * gx;
  q3 +=  qa * gz + qb * gy - qc * gx;
  float n = 1.0f / sqrtf(q0 * q0 + q1 * q1 + q2 * q2 + q3 * q3);
  q0 *= n; q1 *= n; q2 *= n; q3 *= n;

  {   // vertical specific force minus gravity, using the attitude we just computed (world up expressed in the body frame)
    const float ux = 2.0f * (q1 * q3 - q0 * q2), uy = 2.0f * (q0 * q1 + q2 * q3), uz = q0 * q0 - q1 * q1 - q2 * q2 + q3 * q3;
    const float a = (d.accFlu[0] * ux + d.accFlu[1] * uy + d.accFlu[2] * uz - 1.0f) * 9.80665f;
    s_aUp += 0.12f * (a - s_aUp);                                              // ~20 Hz at 1 kHz: below the vibration band
  }
  const float R2D = 57.29577951f;
  s_roll = atan2f(2.0f * (q0 * q1 + q2 * q3), 1.0f - 2.0f * (q1 * q1 + q2 * q2)) * R2D;
  float s = 2.0f * (q0 * q2 - q3 * q1); s = s > 1 ? 1 : (s < -1 ? -1 : s);
  s_pitch = -asinf(s) * R2D;                                                    // FLU pitch is nose-down+, flip
  s_yaw = -atan2f(2.0f * (q0 * q3 + q1 * q2), 1.0f - 2.0f * (q2 * q2 + q3 * q3)) * R2D;
}

void imuGetAttitude(float& r, float& p, float& y) { r = s_roll; p = s_pitch; y = s_yaw; }
float imuVertAccel() { return s_aUp; }
