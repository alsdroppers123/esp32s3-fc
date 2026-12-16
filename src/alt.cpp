#include "alt.h"
#include <Preferences.h>
#include <math.h>

// ------------------------------------------------------------ estimator
static float    s_p0 = 0, s_z = 0, s_vz = 0, s_bias = 0, s_lastPa = 0;
static uint32_t s_lastBaroMs = 0;
static bool     s_have = false, s_armed = false;
static uint8_t  s_bad = 0, s_faults = 0;                              // consecutive baro samples that disagree with the estimate by > 5 m
static uint32_t s_faultUntil = 0;                       // estimate not trusted until then (accelerometer fault / resync)
static const float TAU = 1.2f;                          // baro/accel crossover: trust the accelerometer for ~1 s, the barometer beyond

static float paToHeight(float pa) { return 44330.0f * (1.0f - powf(pa / s_p0, 0.190295f)); }

void altUpdate(float dt, float aUp, bool armed) {
  s_armed = armed;
  if (!armed) {                                         // on the ground: height is zero by definition, vertical speed too
    s_z = 0; s_vz = 0; s_bias = 0; s_bad = 0; s_faults = 0; s_faultUntil = 0;
    return;
  }
  const float a = constrain(aUp, -12.0f, 12.0f) + s_bias;      // vibration / clipping must not look like a big real acceleration
  s_z += s_vz * dt + 0.5f * a * dt * dt;
  s_vz += a * dt;
  s_vz *= (1.0f - 0.02f * dt);                          // slow leak: an accelerometer-only speed must not run away
  s_vz = constrain(s_vz, -10.0f, 10.0f);
}

void altBaroSample(float pa) {
  s_lastBaroMs = millis(); s_lastPa = pa;
  if (!s_have) { s_p0 = pa; s_have = true; return; }
  if (!s_armed) {                                       // disarmed: follow the weather so the zero is the current ground pressure
    s_p0 += 0.05f * (pa - s_p0);
    return;
  }
  const float bh = paToHeight(pa);
  float err = bh - s_z;
  if (fabsf(err) > 5.0f) {                              // estimate and barometer disagree badly: the accelerometer path has gone wrong
    if (++s_bad >= 10) { s_z = bh; s_vz = 0; s_bias = 0; s_bad = 0; s_faultUntil = millis() + (++s_faults >= 2 ? 3600000u : 2000u); }   // 2nd time: not trusted until disarm   // snap back to the barometer, distrust for 2 s
    return;
  }
  s_bad = 0;
  err = constrain(err, -0.6f, 0.6f);                    // a prop-wash spike moves the estimate by at most this per sample
  const float dtb = 0.04f;
  s_z    += (3.0f / TAU) * err * dtb;
  s_vz   += (3.0f / (TAU * TAU)) * err * dtb;
  s_bias += (1.0f / (TAU * TAU * TAU)) * err * dtb;
  s_bias = constrain(s_bias, -1.5f, 1.5f);
  if (fabsf(s_bias) > 1.35f) s_faultUntil = millis() + 1000;   // bias pinned at its limit: vibration or a bad accelerometer
}

float altHeight() { return s_z; }
float altVspeed() { return s_vz; }
bool  altValid()  { return s_have && (millis() - s_lastBaroMs) < 300 && (int32_t)(millis() - s_faultUntil) >= 0; }

// ------------------------------------------------------------ Altitude Hold
static bool  s_on = false, s_moving = false;
static float s_target = 0, s_I = 0, s_base = 0, s_thr0 = 0.5f;       // s_base: last hover throttle the controller was using (hover setting + learned part)

void altHoldReset() { s_on = false; s_moving = false; s_I = 0; s_target = 0; s_base = 0; }

float altHoldRun(float dt, float thrIn, bool req, float roll, float pitch, const FcConfig& c, uint8_t* state) {
  if (!req) { altHoldReset(); *state = 0; return thrIn; }
  // The throttle position at the moment the switch is flipped is the "hold" position (bumpless engage): above it climbs,
  // below it descends. Works for a spring-centred stick and for a normal (non-sprung) throttle alike.
  if (!s_on && !s_moving && s_base == 0) s_thr0 = constrain(thrIn, 0.25f, 0.75f);
  const float span = thrIn >= s_thr0 ? fmaxf(1.0f - s_thr0, 0.2f) : fmaxf(s_thr0 - 0.1f, 0.2f);
  const float stick = constrain((thrIn - s_thr0) / span, -1.0f, 1.0f);
  const float cs = cosf(roll * 0.01745329f) * cosf(pitch * 0.01745329f);
  const float tilt = 1.0f / fmaxf(cs, 0.8f);            // thrust lost to leaning is made up here (capped at +25 %)

  if (!altValid()) {                                    // barometer lost: keep the throttle it was holding, stick trims it a little
    s_on = false; s_I = 0; *state = 2;
    if (s_base == 0) s_base = s_thr0;
    return constrain((s_base + stick * 0.2f) * tilt, 0.0f, 0.95f);
  }
  *state = 1;
  if (thrIn < 0.08f) { s_on = false; s_I = 0; s_base = 0; return thrIn; }   // stick right down: hand the throttle back so it can land

  const float z = altHeight(), vz = altVspeed();
  if (!s_on) { s_on = true; s_I = 0; s_target = z; s_moving = false; s_base = s_thr0; }

  const float db = 0.12f;
  float vt;
  if (fabsf(stick) < db) {
    if (s_moving) { s_target = z; s_moving = false; }                // stick back at the hold position: hold the height reached
    vt = constrain(c.altP * (s_target - z), -c.altClimb, c.altClimb);
  } else {
    s_moving = true;
    const float sc = (fabsf(stick) - db) / (1.0f - db);
    vt = copysignf(sc * c.altClimb, stick);
    s_target = z;
  }
  const float ve = vt - vz;
  const float base = s_thr0 + s_I;
  s_base = base;
  float out = (base + c.altVelP * ve) * tilt;
  const bool sat = out > 0.95f || out < 0.05f;
  if (!sat) s_I = constrain(s_I + c.altVelI * ve * dt, -0.3f, 0.3f);    // learns the real hover throttle (battery sag, weight)
  return constrain(out, 0.05f, 0.95f);
}

static volatile bool s_tiltOn = true;
void tiltCompInit() { Preferences p; if (p.begin("tcmp", true)) { s_tiltOn = p.getUChar("on", 1) != 0; p.end(); } }
bool tiltCompEnabled() { return s_tiltOn; }
void tiltCompSet(bool on, bool persist) { s_tiltOn = on; if (!persist) return; Preferences p; if (p.begin("tcmp", false)) { p.putUChar("on", on ? 1 : 0); p.end(); } }
float tiltCompApply(float thr, float rollDeg, float pitchDeg) {
  if (!s_tiltOn || thr < 0.05f) return thr;                                   // nothing to compensate at (near) zero throttle
  const float cs = cosf(rollDeg * 0.01745329f) * cosf(pitchDeg * 0.01745329f);
  const float g = 1.0f / fmaxf(cs, 0.8f);                                      // +25 % at most (about 37 deg of combined tilt)
  return fminf(thr * g, 1.0f);
}
