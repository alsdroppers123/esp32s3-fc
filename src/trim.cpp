#include "trim.h"
#include <Preferences.h>
#include <Arduino.h>

static volatile float s_r = 0, s_f = 0;
static volatile bool  s_dirty = false;
static float lim(float v) { return v < -10.0f ? -10.0f : (v > 10.0f ? 10.0f : (v != v ? 0.0f : v)); }

void trimInit() { Preferences p; if (p.begin("trim", true)) { s_r = lim(p.getFloat("r", 0)); s_f = lim(p.getFloat("f", 0)); p.end(); } }
void trimSet(float r, float f) { s_r = lim(r); s_f = lim(f); s_dirty = true; }
float trimRoll() { return s_r; }
float trimPitch() { return s_f; }
void trimFlush(bool allowWrite) {
  if (!allowWrite || !s_dirty) return;
  s_dirty = false;
  Preferences p; if (p.begin("trim", false)) { p.putFloat("r", s_r); p.putFloat("f", s_f); p.end(); }
}
