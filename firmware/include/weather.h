// Local weather from Open-Meteo, fetched by the display itself. Only the chosen
// city is sent. Plain HTTP, because a TLS connection would need a lot of memory.
#pragma once
#include <Arduino.h>
#include <ArduinoJson.h>
#include <Preferences.h>

struct Day {
  char name[4];
  int code, high, low, rain;
};

struct Forecast {
  bool valid;
  int temperature, code, wind;
  Day days[4];  // today first
};

inline const char *weatherText(int code) {
  if (code == 0) return "Clear";
  if (code <= 2) return "Partly cloudy";
  if (code == 3) return "Cloudy";
  if (code <= 48) return "Fog";
  if (code <= 57) return "Drizzle";
  if (code <= 67) return "Rain";
  if (code <= 77) return "Snow";
  if (code <= 82) return "Showers";
  if (code <= 86) return "Snow showers";
  return "Thunderstorm";
}

inline bool parseForecast(JsonObjectConst d, Forecast &out) {
  if (!d["current"]["temperature_2m"].is<float>()) return false;
  Forecast f = {};
  f.temperature = lroundf(d["current"]["temperature_2m"]);
  f.code = d["current"]["weather_code"] | 0;
  f.wind = lroundf(d["current"]["wind_speed_10m"] | 0.0f);
  JsonObjectConst daily = d["daily"];
  for (int i = 0; i < 4; i++) {
    Day &day = f.days[i];
    struct tm t = {};
    if (sscanf(daily["time"][i] | "", "%d-%d-%d", &t.tm_year, &t.tm_mon, &t.tm_mday) != 3)
      return false;
    t.tm_year -= 1900;
    t.tm_mon -= 1;
    t.tm_hour = 12;
    mktime(&t);
    strftime(day.name, sizeof day.name, "%a", &t);
    day.code = daily["weather_code"][i] | 0;
    day.high = lroundf(daily["temperature_2m_max"][i] | 0.0f);
    day.low = lroundf(daily["temperature_2m_min"][i] | 0.0f);
    day.rain = daily["precipitation_probability_max"][i] | 0;
  }
  f.valid = true;
  out = f;
  return true;
}

#ifndef NO_WIFI
#include <HTTPClient.h>
#endif

class Weather {
 public:
  char city[33] = "";    // as typed by the user
  char place[33] = "";   // as found by the service
  char error[24] = "";
  Forecast forecast = {};

  void begin() {
    prefs.begin("weather");
    prefs.getString("city", city, sizeof city);
  }

  void setCity(const char *name) {
    if (!strcmp(name, city)) return;
    strlcpy(city, name, sizeof city);
    prefs.putString("city", city);
    changed = true;
  }

#ifndef NO_WIFI
  // Fetches in a background task so the screen and button stay responsive.
  void loop(bool connected) {
    if (busy) return;
    if (ready) {
      ready = false;
      if (!changed) {
        if (next.valid) {
          forecast = next;
          strlcpy(place, nextPlace, sizeof place);
        }
        strlcpy(error, nextError, sizeof error);
        wait = next.valid ? 15 * 60 * 1000 : 60 * 1000;
        doneAt = millis();
      }
    }
    if (!connected || !*city || (!changed && wait && millis() - doneAt < wait)) return;
    if (changed) {
      forecast = {};
      latitude = NAN;
      *place = *error = 0;
    }
    changed = false;
    strlcpy(request, city, sizeof request);
    busy = true;
    if (xTaskCreate([](void *self) {
          static_cast<Weather *>(self)->fetch();
          vTaskDelete(nullptr);
        }, "weather", 8192, this, 1, nullptr) != pdPASS) {
      busy = false;
      wait = 60 * 1000;
      doneAt = millis();
    }
  }
#endif

 private:
  Preferences prefs;
  bool changed = false;
  uint32_t doneAt = 0, wait = 0;
  float latitude = NAN, longitude = NAN;
  // Written by the task while busy, read by loop() afterwards.
  volatile bool busy = false, ready = false;
  char request[33], nextPlace[33] = "", nextError[24] = "";
  Forecast next = {};

#ifndef NO_WIFI
  static bool get(const String &url, JsonDocument &doc) {
    WiFiClient client;
    HTTPClient http;
    http.setConnectTimeout(5000);
    http.setTimeout(5000);
    if (!http.begin(client, url)) return false;
    bool ok = http.GET() == 200 && !deserializeJson(doc, http.getString());
    http.end();
    return ok;
  }

  static String encode(const char *s) {
    String out;
    char hex[4];
    for (; *s; s++) {
      if (isalnum((uint8_t)*s)) out += *s;
      else {
        snprintf(hex, sizeof hex, "%%%02X", (uint8_t)*s);
        out += hex;
      }
    }
    return out;
  }

  const char *update() {
    JsonDocument doc;
    if (isnan(latitude)) {
      if (!get("http://geocoding-api.open-meteo.com/v1/search?count=1&name=" + encode(request), doc))
        return "Weather unavailable";
      JsonObject r = doc["results"][0];
      if (r.isNull()) return "City not found";
      latitude = r["latitude"];
      longitude = r["longitude"];
      strlcpy(nextPlace, r["name"] | request, sizeof nextPlace);
      for (char *c = nextPlace; *c; c++)
        if ((uint8_t)*c > 126) {  // the screen fonts are ASCII only
          strlcpy(nextPlace, request, sizeof nextPlace);
          break;
        }
      doc.clear();
    }
    String url = "http://api.open-meteo.com/v1/forecast?latitude=" + String(latitude, 3) +
                 "&longitude=" + String(longitude, 3) +
                 "&current=temperature_2m,weather_code,wind_speed_10m"
                 "&daily=weather_code,temperature_2m_max,temperature_2m_min,"
                 "precipitation_probability_max&forecast_days=4&timezone=auto";
    if (!get(url, doc) || !parseForecast(doc.as<JsonObjectConst>(), next))
      return "Weather unavailable";
    return "";
  }

  void fetch() {
    next.valid = false;
    strlcpy(nextError, update(), sizeof nextError);
    ready = true;
    busy = false;
  }
#endif
};
