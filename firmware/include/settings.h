// Screen settings, changed from a computer and kept across restarts.
#pragma once
#include <Arduino.h>
#include <ArduinoJson.h>
#include <Preferences.h>
#include <time.h>

class Settings {
 public:
  int rotate = 15;                     // seconds per screen, 0 = off
  int nightFrom = 22, nightTo = 7;     // local hours, equal = never
  int nightLevel = 10;                 // brightness in percent

  void begin() {
    prefs.begin("settings");
    rotate = prefs.getInt("rotate", rotate);
    nightFrom = prefs.getInt("from", nightFrom);
    nightTo = prefs.getInt("to", nightTo);
    nightLevel = prefs.getInt("level", nightLevel);
  }

  bool apply(JsonObjectConst s) {
    int r = s["rotate"] | rotate, f = s["from"] | nightFrom, t = s["to"] | nightTo,
        l = s["level"] | nightLevel;
    if (r < 0 || r > 3600 || f < 0 || f > 23 || t < 0 || t > 23 || l < 1 || l > 100) return false;
    prefs.putInt("rotate", rotate = r);
    prefs.putInt("from", nightFrom = f);
    prefs.putInt("to", nightTo = t);
    prefs.putInt("level", nightLevel = l);
    return true;
  }

  bool isNight(int hour) const {
    if (nightFrom <= nightTo) return hour >= nightFrom && hour < nightTo;
    return hour >= nightFrom || hour < nightTo;
  }

 private:
  Preferences prefs;
};
