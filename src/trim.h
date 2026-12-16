#pragma once
// Live roll / pitch trim for the self-levelling modes (Angle / Horizon): shifts where the drone considers "level".
// rollRight > 0 = hover leaning to the right, pitchFwd > 0 = hover leaning nose-forward. Degrees, +-10. Stored in NVS
// (separate from the config array, so saved PIDs are untouched). Changes apply instantly, even in flight; they are
// written to flash only while disarmed (trimFlush).
void  trimInit();
void  trimSet(float rollRight, float pitchFwd);
float trimRoll();
float trimPitch();
void  trimFlush(bool allowWrite);
