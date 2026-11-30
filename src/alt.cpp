#include "alt.h"
#include <math.h>

// ------------------------------------------------------------ estimator
static float    s_p0 = 0, s_z = 0, s_vz = 0, s_bias = 0, s_lastPa = 0;
static uint32_t s_lastBaroMs = 0;
static bool     s_have = false, s_armed = false;
static const float TAU = 1.2f;                          // baro/accel crossover: trust the accelerometer for ~1 s, the barometer beyond

static float paToHeight(float pa) { return 44330.0f * (1.0f - powf(pa / s_p0, 0.190295f)); }

void altUpdate(float dt, float aUp, bool armed) {
  s_armed = armed;
  if (!armed) {                                         // on the ground: height is zero by definition, vertical speed too
    s_z = 0; s_vz = 0; s_bias = 0;
    return;
  }
  const float a = aUp + s_bias;
  s_z += s_vz * dt + 0.5f * a * dt * dt;
  s_vz += a * dt;
  s_vz *= (1.0f - 0.02f * dt);                          // slow leak: an accelerometer-only speed must not run away
}

void altBaroSample(float pa) {
  s_lastBaroMs = millis(); s_lastPa = pa;
  if (!s_have) { s_p0 = pa; s_have = true; return; }
  if (!s_armed) {                                       // disarmed: follow the weather so the zero is the current ground pressure
    s_p0 += 0.05f * (pa - s_p0);
    return;
  }
  float err = paToHeight(pa) - s_z;
  err = constrain(err, -0.6f, 0.6f);                    // a prop-wash spike moves the estimate by at most this per sample
  const float dtb = 0.04f;
  s_z    += (3.0f / TAU) * err * dtb;
  s_vz   += (3.0f / (TAU * TAU)) * err * dtb;
  s_bias += (1.0f / (TAU * TAU * TAU)) * err * dtb;
  s_bias = constrain(s_bias, -1.5f, 1.5f);
}

float altHeight() { return s_z; }
float altVspeed() { return s_vz; }
bool  altValid()  { return s_have && (millis() - s_lastBaroMs) < 300; }

// ------------------------------------------------------------ Altitude Hold
static bool  s_on = false, s_moving = false;
static float s_target = 0, s_I = 0, s_base = 0;       // s_base: last hover throttle the controller was using (hover setting + learned part)

void altHoldReset() { s_on = false; s_moving = false; s_I = 0; s_target = 0; s_base = 0; }

float altHoldRun(float dt, float thrIn, bool req, float roll, float pitch, const FcConfig& c, uint8_t* state) {
  if (!req) { altHoldReset(); *state = 0; return thrIn; }
  const float stick = constrain((thrIn - 0.5f) * 2.0f, -1.0f, 1.0f);
  const float hover = c.altHover * 0.01f;
  const float cs = cosf(roll * 0.01745329f) * cosf(pitch * 0.01745329f);
  const float tilt = 1.0f / fmaxf(cs, 0.8f);            // thrust lost to leaning is made up here (capped at +25 %)

  if (!altValid()) {                                    // barometer lost: stick centred around the hover throttle, no feedback
    s_on = false; s_I = 0; *state = 2;
    return constrain(((s_base > 0.05f ? s_base : hover) + stick * 0.2f) * tilt, 0.0f, 0.95f);   // keep the throttle it was holding
  }
  *state = 1;
  if (stick < -0.9f) { s_on = false; s_I = 0; return thrIn; }       // stick right down: hand the throttle back so it can land

  const float z = altHeight(), vz = altVspeed();
  if (!s_on) { s_on = true; s_I = 0; s_target = z; s_moving = false; }

  const float db = 0.12f;
  float vt;
  if (fabsf(stick) < db) {
    if (s_moving) { s_target = z; s_moving = false; }                // stick back at the centre: hold the height reached
    vt = constrain(c.altP * (s_target - z), -c.altClimb, c.altClimb);
  } else {
    s_moving = true;
    const float s = (fabsf(stick) - db) / (1.0f - db);
    vt = copysignf(s * c.altClimb, stick);
    s_target = z;
  }
  const float ve = vt - vz;
  s_base = hover + s_I;
  float out = (hover + c.altVelP * ve + s_I) * tilt;
  const bool sat = out > 0.95f || out < 0.05f;
  if (!sat) s_I = constrain(s_I + c.altVelI * ve * dt, -0.2f, 0.2f);    // learns the real hover throttle (battery sag, weight)
  return constrain(out, 0.05f, 0.95f);
}
