#include "mixer.h"
#include "sim.h"
#include "driver/rmt.h"

// Axis convention: +roll = right side down, +pitch = nose up, +yaw = clockwise from above.
// Props-in layout (Betaflight default): M1 RR CCW, M2 FR CW, M3 RL CW, M4 FL CCW.
// A CCW prop pushes the airframe clockwise, so +yaw speeds up the CCW motors (M1, M4).
static const float MIX[4][3] = {
  {-1, -1, +1},   // M1 rear right
  {-1, +1, -1},   // M2 front right
  {+1, -1, -1},   // M3 rear left
  {+1, +1, +1},   // M4 front left
};

bool mixerRun(float thr, const float pid[3], bool airmode, float idlePct, float out[4]) {
  const float idle = idlePct * 0.01f;
  if (thr < 0.02f && !airmode) { for (int i = 0; i < 4; i++) out[i] = idle; return false; }

  float att = (!airmode && thr < 0.10f) ? thr * 10.0f : 1.0f;   // fade authority in at low throttle
  float mix[4], mn = 0, mx = 0;
  for (int i = 0; i < 4; i++) {
    mix[i] = att * (MIX[i][0] * pid[0] + MIX[i][1] * pid[1] + MIX[i][2] * pid[2]);
    if (i == 0 || mix[i] < mn) mn = mix[i];
    if (i == 0 || mix[i] > mx) mx = mix[i];
  }
  bool sat = false;
  float range = mx - mn;
  if (range > 1.0f) { float s = 1.0f / range; for (int i = 0; i < 4; i++) mix[i] *= s; mn *= s; mx *= s; sat = true; }
  float t = constrain(thr, -mn, 1.0f - mx);                     // shift throttle so nothing clips (airmode behaviour)
  if (t != thr) sat = true;
  for (int i = 0; i < 4; i++) out[i] = idle + constrain(t + mix[i], 0.0f, 1.0f) * (1.0f - idle);
  return sat;
}

// ---------------------------------------------------------------- outputs
static uint8_t s_proto = PROTO_DSHOT300;
static float s_cap = 1.0f;                        // global output ceiling 0..1
static float s_min = 0.0f;                        // command that is mapped to "motor just starts to turn"
void motorsSetRange(float minPct, float capPct) {
  s_min = constrain(minPct, 0.0f, 90.0f) * 0.01f;
  s_cap = constrain(capPct, 20.0f, 100.0f) * 0.01f;
  if (s_cap < s_min) s_cap = s_min;
}
static uint32_t s_pwmMax = 8191;                  // LEDC full-scale count of the active PWM mode
static rmt_item32_t s_items[4][17];
static uint16_t T_BIT, T1H, T0H;                  // RMT ticks @ 80 MHz (12.5 ns)

void motorsInit(uint8_t proto) {
  s_proto = proto;
#ifdef FC_SIM
  Serial.println("motors: SIMULATED (no pins driven)"); return;
#endif
  if (proto == PROTO_PWM || proto == PROTO_DUTY) {
    uint32_t hz = proto == PROTO_DUTY ? DUTY_PWM_HZ : 400, bits = proto == PROTO_DUTY ? DUTY_PWM_BITS : 13;
#if ESP_ARDUINO_VERSION_MAJOR < 3
    // LEDC may run from the 40 MHz XTAL: hz * 2^bits must stay below that clock, so step the resolution down until it fits.
    while (bits > 8 && ledcSetup(0, hz, bits) == 0) bits--;
#endif
    for (int i = 0; i < 4; i++) {
      const uint8_t pin = g_hw.pin[F_M1 + i];
#if ESP_ARDUINO_VERSION_MAJOR >= 3
      bool ok = ledcAttachChannel(pin, hz, bits, i);
#else
      bool ok = ledcSetup(i, hz, bits) != 0;              // returns the real frequency, 0 = LEDC could not do it
      if (ok) ledcAttachPin(pin, i);
#endif
      Serial.printf("motor %d: GPIO%u LEDC ch%d %lu Hz %lu bit -> %s\n", i + 1, pin, i, (unsigned long)hz, (unsigned long)bits, ok ? "ok" : "FAILED");
    }
    s_pwmMax = (1u << bits) - 1;
  } else {
    if (proto == PROTO_DSHOT150) { T_BIT = 533; T1H = 400; T0H = 200; }
    else                         { T_BIT = 267; T1H = 200; T0H = 100; }   // DShot300
    for (int i = 0; i < 4; i++) {
      rmt_config_t c = RMT_DEFAULT_CONFIG_TX((gpio_num_t)g_hw.pin[F_M1 + i], (rmt_channel_t)i);
      c.clk_div = 1; c.mem_block_num = 1;
      c.tx_config.idle_output_en = true; c.tx_config.idle_level = RMT_IDLE_LEVEL_LOW;
      rmt_config(&c);
      rmt_driver_install(c.channel, 0, 0);
    }
  }
  motorsStop();
}

static void dshotSend(int i, uint16_t value) {
  uint16_t p = value << 1;                                      // telemetry bit = 0
  uint16_t frame = (p << 4) | ((p ^ (p >> 4) ^ (p >> 8)) & 0x0F);
  for (int b = 0; b < 16; b++) {
    bool bit = (frame >> (15 - b)) & 1;
    rmt_item32_t it; it.level0 = 1; it.duration0 = bit ? T1H : T0H; it.level1 = 0; it.duration1 = T_BIT - it.duration0;
    s_items[i][b] = it;
  }
  s_items[i][16].val = 0;                                       // end marker
  rmt_write_items((rmt_channel_t)i, s_items[i], 17, false);
}

void motorsWrite(const float v[4]) {
#ifdef FC_SIM
  {                                                                // same start-point / cap mapping as the real outputs, then into the physics model
    float m[4];
    for (int i = 0; i < 4; i++) {
      float x = v[i];
      if (x > 0) { x = s_min + constrain(x, 0.0f, 1.0f) * (1.0f - s_min); if (x > s_cap) x = s_cap; m[i] = (x - s_min) / (1.0f - s_min); }
      else m[i] = 0;
    }
    simMotors(m); return;
  }
#endif
  for (int i = 0; i < 4; i++) {
    float x = v[i];
    if (x > 0) { x = s_min + constrain(x, 0.0f, 1.0f) * (1.0f - s_min); if (x > s_cap) x = s_cap; }   // 0 = off, >0 = start point..100 %, capped
    if (s_proto == PROTO_PWM || s_proto == PROTO_DUTY) {
      uint32_t duty;
      if (s_proto == PROTO_DUTY) {                              // 0..1 straight onto the duty cycle: 0 % = 0 V, 100 % = 3.3 V
        duty = (x <= 0) ? 0 : (uint32_t)(constrain(x, 0.0f, 1.0f) * (float)s_pwmMax + 0.5f);
      } else {
        float us = (x <= 0) ? 1000.0f : 1000.0f + constrain(x, 0.0f, 1.0f) * 1000.0f;
        duty = (uint32_t)(us * 3.2768f);                        // 400 Hz, 13 bit: 8192 / 2500 us
      }
#if ESP_ARDUINO_VERSION_MAJOR >= 3
      ledcWrite(g_hw.pin[F_M1 + i], duty);
#else
      ledcWrite(i, duty);
#endif
    } else {
      uint16_t d = (x <= 0) ? 0 : (uint16_t)(48 + constrain(x, 0.0f, 1.0f) * 1999.0f);   // 48..2047, 0 = stop
      dshotSend(i, d);
    }
  }
}

void motorsStop() { const float z[4] = {0, 0, 0, 0}; motorsWrite(z); }
