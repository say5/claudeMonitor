// The Mini TV's single capacitive touch button. Readings drop when touched.
//
// Uses the ESP-IDF driver directly: Arduino core 2.x swaps the measure and
// sleep times, and its filter timer can starve CPU 0 until the watchdog fires.
#pragma once
#include <Arduino.h>
#include <driver/touch_pad.h>

constexpr touch_pad_t TOUCH_PAD = TOUCH_PAD_NUM9;  // GPIO 32
constexpr int TOUCH_DELTA = 40;  // idle noise is about 1

struct TouchButton {
  int base = 0, value = 0, lowest = 0;
  uint32_t driftAt = 0;

  void begin() {
    touch_pad_init();
    touch_pad_set_voltage(TOUCH_HVOLT_2V7, TOUCH_LVOLT_0V5, TOUCH_HVOLT_ATTEN_0V);
    touch_pad_config(TOUCH_PAD, 0);
    touch_pad_set_meas_time(0x1000, 0xf000);  // sleep, measure (about 8 ms)
    touch_pad_set_fsm_mode(TOUCH_FSM_MODE_SW);
    touch_pad_sw_start();
  }

  // Never blocks: picks up a finished measurement, then starts the next one.
  bool pressed() {
    uint16_t v = 0;
    if (touch_pad_meas_is_done()) {
      if (touch_pad_read(TOUCH_PAD, &v) == ESP_OK && v) value = v;
      touch_pad_sw_start();
    }
    if (value > base) base = value;
    if (!lowest || value < lowest) lowest = value;
    bool down = base - value > TOUCH_DELTA;
    // Follow slow downward drift so the button cannot get stuck.
    if (!down && value < base && millis() - driftAt >= 100) {
      driftAt = millis();
      base--;
    }
    return down;
  }
};
