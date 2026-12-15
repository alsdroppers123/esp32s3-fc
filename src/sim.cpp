#include "sim.h"
#ifdef FC_SIM
#include <math.h>

// ---------------------------------------------------------------------------------------------------------------------
// Virtual 1S brushed quad (~80 g, Tello / whoop class). Body frame FLU: x forward, y left, z up. Rates and torques follow
// the flight controller's own sign convention: roll+ = right side down (rotation about +x), pitch+ = nose up (rotation
// about -y), yaw+ = clockwise from above (rotation about -z). Motor layout = mixer.cpp (M1 RR, M2 FR, M3 RL, M4 FL).
// ---------------------------------------------------------------------------------------------------------------------
static const float G = 9.80665f;

// tunables (all adjustable at run time from the Simulator card / /api/sim)
static float P_mass = 0.080f;           // kg
static float P_twr = 2.2f;              // thrust-to-weight at full command, fresh battery
static float P_vib = 0.02f;             // accelerometer / gyro vibration at full throttle (g rms)
static float P_accBias = 0.0f;          // m/s^2 added to the vertical accelerometer axis (fault injection)
static float P_baroNoise = 1.5f;        // Pa rms (~12 cm); a bare BMP280 is about 1.2 Pa
static float P_baroWash = 3.0f;         // Pa added at full throttle (prop wash / ground effect on the sensor)
static float P_gyroNoise = 0.15f;       // deg/s rms
static float P_wind = 0.0f;             // m/s steady wind from the north (world +y), a drag force on the airframe
static float P_sag = 0.35f;             // volts of pack sag at full throttle
static float P_delay = 8.0f;            // ms of pure delay between a motor command and the motor (ESC / driver / filter latency)
static uint8_t P_dead = 0;              // bit i set = motor i+1 has failed

static const float ARM = 0.042f;        // motor distance from the centre along each axis, m
static const float KYAW = 0.012f;       // yaw torque per newton of thrust difference, m
static const float IXX = 1.0e-4f, IYY = 1.0e-4f, IZZ = 1.8e-4f;     // kg m^2
static const float TAU_M = 0.03f;       // motor spin-up time constant, s
static const float DRAG = 0.5f;         // linear drag coefficient, 1/s
static const float ANG_DAMP = 0.6f;     // angular damping, 1/s

static float q[4], pos[3], vel[3], w[3];     // attitude (body->world), position, velocity (world), body rates rad/s
static float cmd[4], spin[4];                 // commanded / actual motor output 0..1
static float hist[64][4]; static uint8_t hidx = 0;     // command history for the delay line (one entry per physics step, ~1 ms)
static float volts = 4.15f, battDrain = 0;
static float aSpec[3];                        // specific force in the body frame, m/s^2
static bool  onGround = true;
static uint32_t lastUs = 0, tAlive = 0;
static float gyroBias[3] = {0.9f, -0.6f, 0.4f}, accBias[3] = {0.010f, -0.008f, 0.012f};   // g, deg/s: boards are never perfect
static float pOffset = 0;                     // slow weather drift of the pressure, Pa
static uint32_t rng = 0x1234abcd;

static float urand() { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return (rng & 0xFFFFFF) * (1.0f / 16777216.0f); }
static float gauss() { return (urand() + urand() + urand() + urand() - 2.0f) * 1.7320508f; }   // ~N(0,1)

static void rotate(const float qq[4], const float v[3], float o[3], bool inverse) {     // body->world, or world->body when inverse
  const float a = qq[0], b = inverse ? -qq[1] : qq[1], c = inverse ? -qq[2] : qq[2], d = inverse ? -qq[3] : qq[3];
  const float r00 = a*a + b*b - c*c - d*d, r01 = 2*(b*c - a*d), r02 = 2*(b*d + a*c);
  const float r10 = 2*(b*c + a*d), r11 = a*a - b*b + c*c - d*d, r12 = 2*(c*d - a*b);
  const float r20 = 2*(b*d - a*c), r21 = 2*(c*d + a*b), r22 = a*a - b*b - c*c + d*d;
  o[0] = r00*v[0] + r01*v[1] + r02*v[2];
  o[1] = r10*v[0] + r11*v[1] + r12*v[2];
  o[2] = r20*v[0] + r21*v[1] + r22*v[2];
}

void simReset() {
  q[0] = 1; q[1] = q[2] = q[3] = 0;
  for (int i = 0; i < 3; i++) { pos[i] = vel[i] = w[i] = 0; }
  for (int i = 0; i < 4; i++) cmd[i] = spin[i] = 0;
  memset(hist, 0, sizeof hist);
  volts = 4.15f; battDrain = 0; onGround = true; pOffset = 0; lastUs = 0;
  aSpec[0] = aSpec[1] = 0; aSpec[2] = G;
}
void simInit() { simReset(); Serial.println("SIM: virtual drone ready (80 g, 1S, TWR 2.2) - flying against a software model, no real motors or sensors"); }

void simMotors(const float u[4]) { for (int i = 0; i < 4; i++) cmd[i] = constrain(u[i], 0.0f, 1.0f); }

static void step(float dt) {
  // ---- motors: first-order spin-up, thrust linear in the command (the start-point mapping makes the real ones close to it)
  const float vf = constrain((volts / 4.15f) * (volts / 4.15f), 0.4f, 1.1f);
  const float Tmax = P_mass * G * P_twr * 0.25f;
  const float k = 1.0f - expf(-dt / TAU_M);
  float F[4], Ft = 0, mean = 0;
  for (int i = 0; i < 4; i++) hist[hidx][i] = cmd[i];
  const uint8_t dsteps = (uint8_t)constrain(P_delay + 0.5f, 0.0f, 60.0f), didx = (uint8_t)((hidx - dsteps) & 63);
  hidx = (uint8_t)((hidx + 1) & 63);
  for (int i = 0; i < 4; i++) {
    const float c = (P_dead >> i & 1) ? 0.0f : hist[didx][i];
    spin[i] += (c - spin[i]) * k;
    F[i] = Tmax * spin[i] * vf; Ft += F[i]; mean += spin[i] * 0.25f;
  }
  // ---- torques (body, N m)
  const float tx = ARM * ((F[2] + F[3]) - (F[0] + F[1]));        // left up / right down  -> roll right
  const float ty = ARM * ((F[0] + F[2]) - (F[1] + F[3]));        // rear up              -> nose down (rotation about +y)
  const float tz = -KYAW * ((F[0] + F[3]) - (F[1] + F[2]));      // CCW props speed up   -> clockwise yaw (rotation about -z)
  const float gx = (tx + (IYY - IZZ) * w[1] * w[2]) / IXX - ANG_DAMP * w[0];
  const float gy = (ty + (IZZ - IXX) * w[2] * w[0]) / IYY - ANG_DAMP * w[1];
  const float gz = (tz + (IXX - IYY) * w[0] * w[1]) / IZZ - ANG_DAMP * w[2];
  w[0] += gx * dt; w[1] += gy * dt; w[2] += gz * dt;       // note: rotation about +y is nose DOWN, so the controller's pitch+ (nose up) is -w[1]
  // ---- attitude
  const float h = 0.5f * dt;
  const float q0 = q[0], q1 = q[1], q2 = q[2], q3 = q[3];
  q[0] += h * (-q1 * w[0] - q2 * w[1] - q3 * w[2]);
  q[1] += h * ( q0 * w[0] + q2 * w[2] - q3 * w[1]);
  q[2] += h * ( q0 * w[1] - q1 * w[2] + q3 * w[0]);
  q[3] += h * ( q0 * w[2] + q1 * w[1] - q2 * w[0]);
  const float n = 1.0f / sqrtf(q[0]*q[0] + q[1]*q[1] + q[2]*q[2] + q[3]*q[3]);
  for (int i = 0; i < 4; i++) q[i] *= n;
  // ---- translation
  float vb[3]; rotate(q, vel, vb, true);                          // velocity in the body frame (relative to the wind for drag)
  float windW[3] = {0, P_wind, 0}, wb[3]; rotate(q, windW, wb, true);
  aSpec[0] = -DRAG * (vb[0] - wb[0]);
  aSpec[1] = -DRAG * (vb[1] - wb[1]);
  aSpec[2] = Ft / P_mass - DRAG * (vb[2] - wb[2]);
  float aw[3]; rotate(q, aSpec, aw, false); aw[2] -= G;
  onGround = pos[2] <= 0.0005f && aw[2] <= 0.0f;
  if (onGround) {                                                  // resting on the floor: held, tilt relaxes to flat, sensors feel gravity
    pos[2] = 0; vel[0] = vel[1] = vel[2] = 0; w[0] = w[1] = w[2] = 0;
    float up[3] = {0, 0, G}; rotate(q, up, aSpec, true);
    float yaw = atan2f(2*(q[0]*q[3] + q[1]*q[2]), 1 - 2*(q[2]*q[2] + q[3]*q[3]));
    q[0] = cosf(yaw * 0.5f); q[1] = q[2] = 0; q[3] = sinf(yaw * 0.5f);
  } else {
    for (int i = 0; i < 3; i++) { pos[i] += vel[i] * dt + 0.5f * aw[i] * dt * dt; vel[i] += aw[i] * dt; }
    if (pos[2] < 0) { pos[2] = 0; if (vel[2] < 0) vel[2] = 0; }
  }
  // ---- battery: sags with load, drains slowly
  battDrain += mean * dt * 0.0004f;
  volts = 4.15f - battDrain - P_sag * mean;
  pOffset += 0.02f * dt;
}

void simSensors(float acc[3], float gyr[3]) {
  const uint32_t now = micros();
  float dt = lastUs ? constrain((now - lastUs) * 1e-6f, 0.0002f, 0.004f) : 0.001f;
  lastUs = now;
  step(dt);
  const float vib = P_vib * ((spin[0] + spin[1] + spin[2] + spin[3]) * 0.25f);
  const float R2D = 57.29578f;
  for (int i = 0; i < 3; i++) {
    acc[i] = aSpec[i] / G + accBias[i] + vib * gauss() + 0.004f * gauss();
    gyr[i] = w[i] * R2D + gyroBias[i] + P_gyroNoise * gauss() + vib * 30.0f * gauss();
  }
  acc[2] += P_accBias / G;
}

float simPressure() {
  const float base = 101325.0f * powf(1.0f - pos[2] / 44330.0f, 5.255f);
  const float mean = (spin[0] + spin[1] + spin[2] + spin[3]) * 0.25f;
  return base + pOffset + P_baroWash * mean + P_baroNoise * gauss();
}
float simTemperature() { return 24.0f + 3.0f * (battDrain > 0.3f ? 1.0f : battDrain / 0.3f); }
float simBatteryV() { return volts; }

void simGetTruth(SimTruth& t) {
  for (int i = 0; i < 3; i++) { t.pos[i] = pos[i]; t.vel[i] = vel[i]; }
  t.rollDeg = atan2f(2 * (q[0]*q[1] + q[2]*q[3]), 1 - 2 * (q[1]*q[1] + q[2]*q[2])) * 57.29578f;
  float s = 2 * (q[0]*q[2] - q[3]*q[1]); s = constrain(s, -1.0f, 1.0f);
  t.pitchDeg = -asinf(s) * 57.29578f;
  t.yawDeg = -atan2f(2 * (q[0]*q[3] + q[1]*q[2]), 1 - 2 * (q[2]*q[2] + q[3]*q[3])) * 57.29578f;
  for (int i = 0; i < 4; i++) t.motor[i] = spin[i];
  t.volts = volts; t.onGround = onGround;
}

int simGetParams(char* b, size_t n) {
  return snprintf(b, n, "{\"mass\":%.3f,\"twr\":%.2f,\"vib\":%.3f,\"accbias\":%.2f,\"baronoise\":%.2f,\"baro_wash\":%.2f,\"gyronoise\":%.2f,\"wind\":%.2f,\"sag\":%.2f,\"delay\":%.0f,\"dead\":%u}",
                  P_mass, P_twr, P_vib, P_accBias, P_baroNoise, P_baroWash, P_gyroNoise, P_wind, P_sag, P_delay, P_dead);
}

bool simSet(const char* k, float v) {
  if (!strcmp(k, "mass"))           P_mass = constrain(v, 0.03f, 0.5f);
  else if (!strcmp(k, "twr"))       P_twr = constrain(v, 1.2f, 6.0f);
  else if (!strcmp(k, "vib"))       P_vib = constrain(v, 0.0f, 1.5f);
  else if (!strcmp(k, "accbias"))   P_accBias = constrain(v, -15.0f, 15.0f);
  else if (!strcmp(k, "baronoise")) P_baroNoise = constrain(v, 0.0f, 30.0f);
  else if (!strcmp(k, "baro_wash")) P_baroWash = constrain(v, -30.0f, 30.0f);
  else if (!strcmp(k, "gyronoise")) P_gyroNoise = constrain(v, 0.0f, 5.0f);
  else if (!strcmp(k, "wind"))      P_wind = constrain(v, -10.0f, 10.0f);
  else if (!strcmp(k, "sag"))       P_sag = constrain(v, 0.0f, 1.5f);
  else if (!strcmp(k, "delay"))     P_delay = constrain(v, 0.0f, 60.0f);
  else if (!strcmp(k, "dead"))      P_dead = (uint8_t)constrain(v, 0.0f, 15.0f);
  else return false;
  return true;
}
#endif
