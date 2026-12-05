// sim.h - virtual drone for the "sim" build (-DFC_SIM=1): a rigid-body quad model replaces the IMU, barometer, motors and battery,
//         so the real flight loop, configurator, /fly page and gamepad run against a drone that exists only in software.
#pragma once
#include <Arduino.h>

#ifdef FC_SIM
struct SimTruth {                       // ground truth, for the configurator's Simulator card
  float pos[3], vel[3];                 // world frame, m and m/s (z up, 0 = ground)
  float rollDeg, pitchDeg, yawDeg;      // true attitude, same sign convention as the flight controller
  float motor[4];                       // actual (lagged) motor output 0..1
  float volts;                          // simulated 1S pack
  bool  onGround;
};
void  simInit();                                         // reset the drone to the ground
void  simReset();
void  simSensors(float acc[3], float gyr[3]);            // steps the physics to "now", returns chip-frame accel (g) and gyro (deg/s)
void  simMotors(const float u[4]);                       // motor commands 0..1 (after start-point / cap mapping), 0 = off
float simPressure();                                     // Pa
float simTemperature();                                  // deg C
float simBatteryV();
void  simGetTruth(SimTruth& t);
int   simGetParams(char* buf, size_t n);                 // JSON object with the tunable parameters
bool  simSet(const char* key, float value);              // tunable parameter by name (see sim.cpp), false = unknown key
#endif
