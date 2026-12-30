// Hardware check: colours, orientation, backlight pins (21 and 19), touch.
#include <Arduino.h>
#include <TFT_eSPI.h>
#include "touch_button.h"

constexpr int PIN_LCD_EN = 21;  // active low in Freenove's sketches
constexpr int PIN_BL = 19;      // TFT_BL in Freenove's library config

TFT_eSPI tft;
TouchButton button;
int step = -1;
uint32_t stepAt = 0, printAt = 0;

struct Step { uint8_t en, bl; const char *label; };
const Step STEPS[] = {
    {LOW, HIGH, "A: 21=LOW 19=HIGH"},
    {LOW, LOW, "B: 21=LOW 19=LOW"},
    {HIGH, HIGH, "C: 21=HIGH 19=HIGH"},
};

void drawStep(const Step &s) {
  digitalWrite(PIN_LCD_EN, s.en);
  digitalWrite(PIN_BL, s.bl);
  tft.fillScreen(TFT_BLACK);
  tft.drawRect(0, 0, 240, 240, TFT_WHITE);
  tft.fillRect(10, 40, 70, 60, TFT_RED);
  tft.fillRect(85, 40, 70, 60, TFT_GREEN);
  tft.fillRect(160, 40, 70, 60, TFT_BLUE);
  tft.setTextDatum(MC_DATUM);
  tft.setTextColor(TFT_WHITE, TFT_BLACK);
  tft.drawString("RED  GREEN  BLUE", 120, 115, 2);
  tft.drawString("TOP", 120, 20, 4);
  tft.drawString(s.label, 120, 145, 2);
  Serial.printf("step %s\n", s.label);
}

void setup() {
  Serial.begin(115200);
  pinMode(PIN_LCD_EN, OUTPUT);
  pinMode(PIN_BL, OUTPUT);
  digitalWrite(PIN_LCD_EN, LOW);
  digitalWrite(PIN_BL, HIGH);
  tft.init();
  button.begin();
  Serial.printf("hwtest ready, touch base=%d\n", button.base);
}

void loop() {
  uint32_t now = millis();
  if (step < 0 || now - stepAt >= 5000) {
    step = (step + 1) % 3;
    stepAt = now;
    drawStep(STEPS[step]);
  }
  bool down = button.pressed();
  int v = button.value, base = button.base;
  if (now - printAt >= 250) {
    printAt = now;
    char b[40];
    snprintf(b, sizeof b, "  touch %d / %d  ", v, base);
    tft.setTextColor(TFT_WHITE, TFT_BLACK);
    tft.drawString(b, 120, 170, 2);
    tft.fillRect(60, 190, 120, 35, down ? TFT_YELLOW : TFT_DARKGREY);
    Serial.printf("touch=%d base=%d down=%d\n", v, base, down);
  }
  delay(10);
}
