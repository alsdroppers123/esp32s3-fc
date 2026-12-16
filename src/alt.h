// alt.h - altitude estimate (barometer + vertical accelerometer, third-order complementary filter) and Altitude Hold.
//         Height is relative to the pressure measured on the ground while disarmed (re-zeroed continuously until arming).
#pragma once
#include "config.h"

void  altUpdate(float dt, float aUp, bool armed);     // every loop: aUp = vertical accel (m/s^2, gravity removed)
void  altBaroSample(float pressurePa);                // every new barometer sample (~25 Hz)
float altHeight();                                    // m above the arming point
float altVspeed();                                    // m/s, up positive
bool  altValid();                                     // a barometer sample arrived within the last 300 ms

void  altHoldReset();                                 // forget engagement / integrator
// Returns the throttle (0..1) to use. thrIn = stick throttle 0..1 (0.5 = hold height), req = AUX switch.
// state: 0 off, 1 holding, 2 degraded (no barometer: stick centred around the hover throttle, no height feedback)
float altHoldRun(float dt, float thrIn, bool req, float rollDeg, float pitchDeg, const FcConfig& c, uint8_t* state);

// Tilt compensation for the plain (non-altitude-hold) throttle in Angle / Horizon: a leaning drone loses upward thrust (T*cos(tilt)),
// so the throttle is scaled by 1/cos(tilt), capped at +25 %. Default on; the setting is kept in NVS (no config-struct change).
float tiltCompApply(float thr, float rollDeg, float pitchDeg);
bool  tiltCompEnabled();
void  tiltCompSet(bool on, bool persist);
void  tiltCompInit();
