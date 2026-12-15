#include "adapt.h"
#include <Preferences.h>
#include <math.h>

static volatile uint8_t s_mode = ADAPT_OFF;
static volatile uint8_t s_status = AD_OK;

struct Axis {
  float kP, kD, ceil;                 // current scales, and the highest P scale allowed (lowered every time it oscillates)
  float lp, hp, env, spLp, spAct;     // slow gyro LPF, high-passed gyro, its mean-|x| envelope, slow setpoint LPF, setpoint activity
  int   cross, sgn;                   // zero crossings of hp in this window, last sign (with hysteresis)
  int   streak, cool; float quiet;    // consecutive oscillating windows, cool-down windows, seconds of calm
  bool  hitLimit;
};
static Axis A[2];
static uint32_t s_win = 0;            // samples in the current 0.5 s window

// thresholds (deg/s, mean |high-passed gyro| over ~0.15 s): a calm hover sits around 2-6, the shake in a typical bad tune is 20-60
static const float T_OSC = 15.0f, T_QUIET = 6.0f, T_MANEUVER = 40.0f;
static const float P_MIN = 0.6f, P_MAX = 1.25f, D_MIN = 0.5f;
static const float WIN_S = 0.5f;

void adaptInit() {
  Preferences p; if (p.begin("adpt", true)) { s_mode = p.getUChar("mode", 0); p.end(); }
  if (s_mode > ADAPT_LEARN) s_mode = ADAPT_OFF;
  adaptReset();
}
void adaptReset() {
  for (int a = 0; a < 2; a++) { memset(&A[a], 0, sizeof(Axis)); A[a].kP = A[a].kD = 1.0f; A[a].ceil = P_MAX; }
  s_win = 0; s_status = AD_OK;
}
uint8_t adaptMode() { return s_mode; }
bool adaptActive() { return s_mode != ADAPT_OFF; }
void adaptSetMode(uint8_t m, bool persist) {
  if (m > ADAPT_LEARN) m = ADAPT_OFF;
  s_mode = m;
  if (!persist) return;
  Preferences p; if (p.begin("adpt", false)) { p.putUChar("mode", m); p.end(); }
}
float adaptScaleP(int a) { return A[a & 1].kP; }
float adaptScaleD(int a) { return A[a & 1].kD; }
uint8_t adaptStatus() { return s_status; }

void adaptApply(FcConfig& c) {
  for (int a = 0; a < 2; a++) { c.pid[a][0] *= A[a].kP; c.pid[a][2] *= A[a].kD; }
}

bool adaptCommit(FcConfig& c) {
  bool any = false;
  for (int a = 0; a < 2; a++) {
    if (fabsf(A[a].kP - 1.0f) > 0.005f || fabsf(A[a].kD - 1.0f) > 0.005f) any = true;
    c.pid[a][0] = constrain(c.pid[a][0] * A[a].kP, 0.0f, 250.0f);
    c.pid[a][2] = constrain(c.pid[a][2] * A[a].kD, 0.0f, 250.0f);
  }
  adaptReset();
  return any;
}

static void evaluate(Axis& x, bool learn) {
  const bool maneuver = x.spAct > T_MANEUVER;
  const float freq = x.cross / WIN_S * 0.5f;                     // crossings in 0.5 s -> Hz
  x.cross = 0;
  if (x.cool > 0) x.cool--;
  if (maneuver) { x.streak = 0; x.quiet = 0; return; }           // the pilot is flying it: not a verdict on the tune
  if (x.env > T_OSC) {
    x.quiet = 0;
    if (++x.streak >= 2 && x.cool == 0) {                         // oscillating for >= 1 s
      x.streak = 0; x.cool = 2;
      if (freq >= 9.0f) { x.kD *= 0.92f; if (x.kD < D_MIN) { x.kD = D_MIN; x.hitLimit = true; } }
      else {
        x.kP *= 0.93f; if (x.kP < P_MIN) { x.kP = P_MIN; x.hitLimit = true; }
        x.ceil = fminf(x.ceil, x.kP);                             // never creep back to where it shook
      }
      s_status = x.hitLimit ? AD_LIMIT : AD_DETUNING;
    }
  } else {
    x.streak = 0; x.hitLimit = false;                              // calm again: the limit flag is only for a shake we can't gain our way out of
    if (x.env < T_QUIET) {
      x.quiet += WIN_S;
      if (learn && x.quiet >= 4.0f && x.kP < x.ceil) { x.kP = fminf(x.kP * 1.03f, x.ceil); x.quiet = 2.0f; s_status = AD_LEARNING; }
    } else x.quiet = 0;
  }
}

void adaptUpdate(float dt, const float ref[3], const float gyro[3], bool flying) {
  if (s_mode == ADAPT_OFF) return;
  if (!flying) { for (int a = 0; a < 2; a++) { A[a].streak = 0; A[a].quiet = 0; A[a].cross = 0; A[a].env = 0; A[a].lp = gyro[a]; A[a].spLp = ref[a]; A[a].spAct = 0; } s_win = 0; return; }
  const float aLp = dt / (0.20f + dt), aEnv = dt / (0.15f + dt);
  for (int a = 0; a < 2; a++) {
    Axis& x = A[a];
    x.lp += (gyro[a] - x.lp) * aLp;
    x.hp = gyro[a] - x.lp;
    x.env += (fabsf(x.hp) - x.env) * aEnv;
    x.spLp += (ref[a] - x.spLp) * aLp;
    x.spAct += (fabsf(ref[a] - x.spLp) - x.spAct) * aLp;
    const int s = x.hp > 2.0f ? 1 : (x.hp < -2.0f ? -1 : 0);       // hysteresis band so noise doesn't count
    if (s && s != x.sgn) { if (x.sgn) x.cross++; x.sgn = s; }
  }
  if (++s_win >= (uint32_t)(WIN_S / dt)) {
    s_win = 0;
    const bool learn = s_mode == ADAPT_LEARN;
    s_status = AD_OK;
    for (int a = 0; a < 2; a++) evaluate(A[a], learn);
    if (A[0].hitLimit || A[1].hitLimit) s_status = AD_LIMIT;
  }
}
