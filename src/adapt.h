// adapt.h - live adaptive PID: watches the roll / pitch gyro for a sustained oscillation while flying and trims P (slow, 2-9 Hz
//           shake) or D (fast, >= 9 Hz buzz) down in small steps until it stops; optionally creeps P back up while it is quiet,
//           never above the last point that oscillated. Works on a scaled COPY of the config (the saved values are untouched
//           until the pilot presses "Keep learned values" after landing).
#pragma once
#include <Arduino.h>
#include "config.h"

enum { ADAPT_OFF = 0, ADAPT_DETUNE = 1, ADAPT_LEARN = 2 };
enum { AD_OK = 0, AD_LEARNING = 1, AD_DETUNING = 2, AD_LIMIT = 3 };

void    adaptInit();                                   // load the saved mode
void    adaptReset();                                  // at arming: all scales back to 1
void    adaptUpdate(float dt, const float ref[3], const float gyro[3], bool flying);      // ref = the pilot's demand (stick), NOT the attitude-loop output; call once per loop after pidUpdate
void    adaptApply(FcConfig& c);                       // scales roll / pitch P and D of this (copy of the) config
uint8_t adaptMode();
void    adaptSetMode(uint8_t m, bool persist);         // persist = write it to NVS (only while disarmed)
bool    adaptActive();                                 // mode != off
float   adaptScaleP(int axis);                         // axis 0 roll, 1 pitch
float   adaptScaleD(int axis);
uint8_t adaptStatus();                                 // AD_*
bool    adaptCommit(FcConfig& c);                      // multiply the learned scales into c, reset scales; false if nothing learned
