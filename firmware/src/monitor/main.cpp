// Claude Code status display. Updates arrive over Wi-Fi (network.h) or as JSON
// lines over USB serial, and are tracked in hub.h. USB lines may also carry
// {"now": UTC epoch, "tz": POSIX zone} to set the clock without Wi-Fi.
// Tap: next view (list, usage, today, clock, weather, network, each session).
// Hold: dismiss alert. Hold 6 seconds on the network view: set up Wi-Fi again.
#include <Arduino.h>
#include <ArduinoJson.h>
#include <TFT_eSPI.h>
#include <qrcode.h>
#include "hub.h"
#include "settings.h"
#ifndef NO_WIFI  // the emulator has no Wi-Fi
#include "network.h"
#endif
#include "touch_button.h"
#include "weather.h"

// Both must be low. The factory firmware appears to write 19 high, but does so
// before pinMode, which Arduino core 3.x ignores, so the pin ends up low.
constexpr int PIN_LCD_EN = 21;
constexpr int PIN_BL = 19;
constexpr int BL_CHANNEL = 0;
constexpr uint32_t TAP_MIN_MS = 40, HOLD_MS = 800, LONG_HOLD_MS = 6000,
                   ROTATE_AFTER_MS = 60000, WAKE_MS = 20000, OFFLINE_MS = 6000;
constexpr int ROWS = 5;
constexpr int SMALL = 1;  // draws with the free font chosen in setup()
constexpr int FIXED_VIEWS = 6, NETWORK_VIEW = 5;

TFT_eSPI tft;
TFT_eSprite spr(&tft);
Hub hub;
Weather weather;
Settings settings;
TouchButton button;
#ifndef NO_WIFI
Network network(hub);
#endif
int view = 0, brightness = -1;
uint32_t touchedAt = 0;
uint32_t usbAt = 0;
bool usbSeen = false;
char line[2048];
size_t lineLen = 0;
bool overflow = false;

bool usbOnline() { return usbSeen && millis() - usbAt < OFFLINE_MS; }
bool online() {
#ifndef NO_WIFI
  if (network.connected()) return true;
#endif
  return usbOnline();
}

uint16_t stateColor(char s) {
  return s == 'n' ? TFT_ORANGE : s == 'w' ? TFT_CYAN : TFT_GREEN;
}
const char *stateText(char s) {
  return s == 'n' ? "needs you" : s == 'w' ? "working" : "done";
}

void formatAge(uint32_t s, char *out, size_t n) {
  if (s < 60) snprintf(out, n, "%us", (unsigned)s);
  else if (s < 3600) snprintf(out, n, "%um", (unsigned)(s / 60));
  else snprintf(out, n, "%uh%02um", (unsigned)(s / 3600), (unsigned)(s / 60 % 60));
}

// Handles one message from a computer. Returns false when it is malformed.
bool handleMessage(JsonObjectConst m) {
  if (m["city"].is<const char *>()) {
    weather.setCity(m["city"]);
    return true;
  }
  if (m["settings"].is<JsonObjectConst>()) return settings.apply(m["settings"]);
  if (m["forget"].is<const char *>()) return hub.forgetAccount(m["forget"]);
  return hub.apply(m);
}

// The next screen that has something to show, for automatic rotation.
int nextRotation(int from) {
  for (int i = 1; i <= NETWORK_VIEW; i++) {
    int v = from >= NETWORK_VIEW ? i - 1 : (from + i) % NETWORK_VIEW;
    if (v == 0 && !hub.count) continue;
    if (v == 1 && !hub.accountCount()) continue;
    if (v == 4 && !weather.forecast.valid) continue;
    return v;
  }
  return from;
}

// The backlight is on while its pin is low, so the PWM duty is inverted.
void setBrightness(int percent) {
  if (percent == brightness) return;
  brightness = percent;
  ledcWrite(BL_CHANNEL, 255 - 255 * percent / 100);
}

void updateBrightness(bool alert) {
  bool night = false;
  if (clockValid()) {
    time_t t = time(nullptr);
    struct tm tmv;
    localtime_r(&t, &tmv);
    night = settings.isNight(tmv.tm_hour);
  }
  bool awake = alert || (touchedAt && millis() - touchedAt < WAKE_MS);
  setBrightness(night && !awake ? settings.nightLevel : 100);
}

void parseLine() {
  JsonDocument doc;
  if (deserializeJson(doc, line) || !doc.is<JsonObject>()) return;
  if (doc["now"].is<uint32_t>()) {
    usbSeen = true;
    usbAt = millis();
    time_t now = doc["now"].as<uint32_t>();
    if (llabs((long long)now - time(nullptr)) > 2) {
      struct timeval tv = {now, 0};
      settimeofday(&tv, nullptr);
    }
    doc["ping"] = 1;  // only the time zone is left to apply
  }
  handleMessage(doc.as<JsonObjectConst>());
}

#ifdef DEBUG_SHOTS  // used by the emulator test, not in the device build
void draw();
void drawSetup(const char *, const char *);
void shot(bool setup = false) {
  draw();
  if (setup) {
    spr.fillSprite(TFT_BLACK);
    drawSetup("ClaudeMonitor-A1B2", "01234567");
  }
  const uint8_t *p = (const uint8_t *)spr.getPointer();
  for (int y = 0; y < 240; y++) {
    Serial.printf("#%03d ", y);
    for (int x = 0; x < 240; x++) Serial.printf("%02x", p[y * 240 + x]);
    Serial.println();
  }
}

void printState() {
  JsonDocument d;
  for (int i = 0; i < hub.count; i++) {
    const Session &s = *hub.sorted[i];
    JsonObject o = d["s"].add<JsonObject>();
    o["key"] = s.key;
    o["name"] = s.name;
    o["state"] = String(s.state);
    o["text"] = s.text;
    o["ctx"] = s.context;
    o["cents"] = s.cents;
    o["dismissed"] = s.dismissed;
  }
  for (const Account &a : hub.accounts)
    if (a.used) {
      JsonArray v = d["a"][a.name].to<JsonArray>();
      v.add(Hub::percent(a.fiveHour));
      v.add(Hub::percent(a.weekly));
    }
  d["brightness"] = brightness;
  d["next"] = nextRotation(view);
  d["today"].add(hub.today.sessions);
  d["today"].add(hub.today.work);
  d["today"].add(hub.today.asks);
  Serial.print("#state ");
  serializeJson(d, Serial);
  Serial.println();
}
#endif

void readSerial() {
  while (Serial.available()) {
    char c = Serial.read();
    if (c == '\n') {
      line[lineLen] = 0;
#ifdef DEBUG_SHOTS
      if (!strncmp(line, "!view", 5)) view = atoi(line + 5);
      else if (!strcmp(line, "!shot")) shot();
      else if (!strcmp(line, "!setup")) shot(true);
      else if (!strcmp(line, "!state")) printState();
      else if (!strncmp(line, "!weather ", 9)) {
        JsonDocument d;
        deserializeJson(d, line + 9);
        strlcpy(weather.place, "Prague", sizeof weather.place);
        parseForecast(d.as<JsonObjectConst>(), weather.forecast);
      }
      else if (!strcmp(line, "!save")) hub.save();
      else if (!strcmp(line, "!hold")) { if (hub.alert()) hub.alert()->dismissed = true; }
      else
#endif
      if (!overflow) parseLine();
      lineLen = 0;
      overflow = false;
    } else if (lineLen < sizeof line - 1) {
      line[lineLen++] = c;
    } else {
      overflow = true;
    }
  }
}

// Returns 1 for a tap, 2 once when a hold is reached, 3 once for a long hold.
int pollTouch() {
  static bool down = false, held = false, longHeld = false;
  static uint32_t since = 0;
  bool now = button.pressed();
  if (now && !down) {
    down = true;
    held = longHeld = false;
    since = millis();
  } else if (now && !held && millis() - since >= HOLD_MS) {
    held = true;
    return 2;
  } else if (now && !longHeld && millis() - since >= LONG_HOLD_MS) {
    longHeld = true;
    return 3;
  } else if (!now && down) {
    down = false;
    if (!held && millis() - since >= TAP_MIN_MS) return 1;
  }
  return 0;
}

// Draws with the largest font that fits the width.
void fitString(const char *s, int x, int y, int width) {
  int font = spr.textWidth(s, 4) <= width ? 4 : spr.textWidth(s, SMALL) <= width ? SMALL : 2;
  spr.drawString(s, x, y, font);
}

// Word-wraps text in font 2, centred on x = 120; long words are split.
void drawWrapped(const char *s, int y, int width, int maxLines) {
  spr.setTextDatum(TC_DATUM);
  for (int n = 0; n < maxLines && *s; n++, y += 20) {
    char buf[48];
    int len = 0, cut = 0;
    while (s[len] && len < (int)sizeof buf - 1) {
      buf[len] = s[len];
      buf[len + 1] = 0;
      if (spr.textWidth(buf, SMALL) > width) break;
      len++;
      if (!s[len] || s[len] == ' ') cut = len;
    }
    if (!cut) cut = max(len, 1);
    memcpy(buf, s, cut);
    buf[cut] = 0;
    s += cut;
    while (*s == ' ') s++;
    if (n == maxLines - 1 && *s) strcpy(buf + max(0, min(cut, 44) - 3), "...");
    spr.drawString(buf, 120, y, SMALL);
  }
}

uint16_t levelColor(int percent) {
  return percent >= 90 ? TFT_RED : percent >= 70 ? TFT_ORANGE : TFT_GREEN;
}

void drawBar(int x, int y, int w, int h, int percent, int color = -1) {
  spr.drawRect(x, y, w, h, TFT_DARKGREY);
  spr.fillRect(x + 2, y + 2, (w - 4) * constrain(percent, 0, 100) / 100, h - 4,
               color < 0 ? levelColor(percent) : color);
}

void title(const char *s) {
  spr.setTextColor(TFT_WHITE, TFT_BLACK);
  spr.setTextDatum(TL_DATUM);
  spr.drawString(s, 8, 6, 4);
  spr.drawFastHLine(0, 34, 240, TFT_DARKGREY);
}

void clockText(char *out, size_t n, const char *fmt) {
  time_t t = time(nullptr);
  struct tm tmv;
  localtime_r(&t, &tmv);
  if (!clockValid() || !strftime(out, n, fmt, &tmv)) strlcpy(out, "--:--", n);
}

// Names the computer too when sessions run on more than one.
void sessionName(const Session &s, char *out, size_t n) {
  if (*s.host && hub.manyHosts()) snprintf(out, n, "%s/%s", s.host, s.name);
  else strlcpy(out, s.name, n);
}

uint32_t age(const Session &s) { return uptime() - s.since; }

void drawAlert(const Session &s) {
  bool flash = millis() / 500 % 2;
  uint16_t bg = flash ? TFT_ORANGE : TFT_RED;
  uint16_t fg = flash ? TFT_BLACK : TFT_WHITE;
  spr.fillSprite(bg);
  spr.setTextColor(fg, bg);
  spr.setTextDatum(MC_DATUM);
  spr.drawString("needs you", 120, 30, 4);
  char name[40];
  sessionName(s, name, sizeof name);
  fitString(name, 120, 65, 224);
  drawWrapped(s.text, 92, 226, 5);
  spr.setTextDatum(MC_DATUM);
  spr.drawString("hold to dismiss", 120, 222, SMALL);
}

void drawList() {
  char b[16];
  spr.setTextColor(TFT_WHITE, TFT_BLACK);
  spr.setTextDatum(TL_DATUM);
  spr.drawString("Claude", 8, 6, 4);
  clockText(b, sizeof b, "%H:%M");
  spr.setTextDatum(TR_DATUM);
  spr.drawString(b, 232, 6, 4);
  spr.drawFastHLine(0, 34, 240, TFT_DARKGREY);
  if (!hub.count) {
    spr.setTextDatum(MC_DATUM);
    spr.drawString("No sessions", 120, 130, 4);
    return;
  }
  for (int i = 0; i < min(hub.count, ROWS); i++) {
    const Session &s = *hub.sorted[i];
    int y = 39 + i * 40;
    spr.fillCircle(14, y + 18, 6, stateColor(s.state));
    spr.setTextColor(TFT_WHITE, TFT_BLACK);
    spr.setTextDatum(TL_DATUM);
    char name[40];
    sessionName(s, name, sizeof name);
    while (spr.textWidth(name, SMALL) > 206) name[strlen(name) - 1] = 0;
    spr.drawString(name, 30, y + 2, SMALL);
    spr.setTextColor(stateColor(s.state), TFT_BLACK);
    formatAge(age(s), b, sizeof b);
    int room = 194 - spr.textWidth(b, SMALL);
    char what[32];
    strlcpy(what, s.text[0] ? s.text : stateText(s.state), sizeof what);
    while (spr.textWidth(what, SMALL) > room) what[strlen(what) - 1] = 0;
    spr.drawString(what, 30, y + 20, SMALL);
    spr.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
    spr.setTextDatum(TR_DATUM);
    spr.drawString(b, 234, y + 20, SMALL);
  }
  if (hub.count > ROWS) {
    snprintf(b, sizeof b, "+%d", hub.count - ROWS);
    spr.setTextDatum(TL_DATUM);
    spr.drawString(b, 104, 12, SMALL);
  }
}

void drawLimit(const char *name, const Limit &l, int y, const char *fmt) {
  char b[32], when[20];
  spr.setTextColor(TFT_WHITE, TFT_BLACK);
  spr.setTextDatum(TL_DATUM);
  spr.drawString(name, 10, y, 4);
  spr.setTextDatum(TR_DATUM);
  int percent = Hub::percent(l);
  if (percent < 0) {
    spr.drawString("--", 230, y, 4);
    return;
  }
  snprintf(b, sizeof b, "%d%%", percent);
  spr.drawString(b, 230, y, 4);
  drawBar(10, y + 28, 220, 18, percent);
  if (l.resets) {
    time_t t = l.resets;
    struct tm tmv;
    localtime_r(&t, &tmv);
    strftime(when, sizeof when, fmt, &tmv);
    snprintf(b, sizeof b, "resets %s", when);
    spr.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
    spr.drawString(b, 230, y + 50, SMALL);
  }
}

// One line for the multi-account view: label, bar, percent, reset time.
void drawLimitRow(const char *label, const Limit &l, int y, const char *fmt) {
  char b[16];
  int percent = Hub::percent(l);
  spr.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
  spr.setTextDatum(TL_DATUM);
  spr.drawString(label, 8, y, SMALL);
  drawBar(32, y + 1, 68, 12, percent);
  spr.setTextDatum(TR_DATUM);
  if (percent < 0) {
    spr.drawString("--", 150, y, SMALL);
    return;
  }
  snprintf(b, sizeof b, "%d%%", percent);
  spr.setTextColor(TFT_WHITE, TFT_BLACK);
  spr.drawString(b, 150, y, SMALL);
  if (!l.resets) return;
  time_t t = l.resets;
  struct tm tmv;
  localtime_r(&t, &tmv);
  strftime(b, sizeof b, fmt, &tmv);
  spr.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
  spr.drawString(b, 238, y, SMALL);
}

void drawUsage() {
  title("Usage");
  int n = hub.accountCount();
  if (n <= 1) {
    Limit none = {-1, 0};
    const Account *a = nullptr;
    for (const Account &x : hub.accounts)
      if (x.used) a = &x;
    if (a) {
      spr.setTextDatum(TR_DATUM);
      spr.drawString(a->name, 232, 12, SMALL);
    }
    drawLimit("5 hours", a ? a->fiveHour : none, 50, "%H:%M");
    drawLimit("Week", a ? a->weekly : none, 145, "%a %H:%M");
    return;
  }
  int y = 40;
  for (const Account &a : hub.accounts) {
    if (!a.used) continue;
    spr.setTextColor(TFT_CYAN, TFT_BLACK);
    spr.setTextDatum(TL_DATUM);
    spr.drawString(*a.name ? a.name : "default", 8, y, SMALL);
    drawLimitRow("5h", a.fiveHour, y + 17, "%H:%M");
    drawLimitRow("wk", a.weekly, y + 33, "%a %H:%M");
    y += 50;
  }
}

void drawToday() {
  char b[16];
  title("Today");
  const char *names[] = {"Sessions", "Worked", "Asked you"};
  for (int i = 0; i < 3; i++) {
    int y = 60 + i * 58;
    if (i == 1) formatAge(hub.today.work, b, sizeof b);
    else snprintf(b, sizeof b, "%d", (int)(i ? hub.today.asks : hub.today.sessions));
    spr.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
    spr.setTextDatum(TL_DATUM);
    spr.drawString(names[i], 10, y, 4);
    spr.setTextColor(TFT_CYAN, TFT_BLACK);
    spr.setTextDatum(TR_DATUM);
    spr.drawString(b, 230, y, 4);
  }
}

void drawClock() {
  char b[24];
  spr.setTextColor(TFT_WHITE, TFT_BLACK);
  spr.setTextDatum(MC_DATUM);
  clockText(b, sizeof b, "%H:%M");
  spr.drawString(b, 120, 100, 7);
  clockText(b, sizeof b, "%a %d %b");
  spr.drawString(b, 120, 165, 4);
}

void drawSession(const Session &s) {
  char b[40], since[16];
  spr.setTextDatum(MC_DATUM);
  spr.setTextColor(TFT_WHITE, TFT_BLACK);
  sessionName(s, b, sizeof b);
  fitString(b, 120, 22, 224);
  formatAge(age(s), since, sizeof since);
  snprintf(b, sizeof b, "%s %s", stateText(s.state), since);
  spr.fillRoundRect(10, 44, 220, 36, 8, stateColor(s.state));
  spr.setTextColor(TFT_BLACK, stateColor(s.state));
  spr.drawString(b, 120, 63, 4);
  spr.setTextColor(TFT_WHITE, TFT_BLACK);
  drawWrapped(s.text, 87, 228, 3);
  spr.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
  if (s.context >= 0) {
    snprintf(b, sizeof b, "Context %d%%", s.context);
    spr.setTextDatum(TL_DATUM);
    spr.drawString(b, 10, 153, SMALL);
    drawBar(10, 175, 220, 14, s.context);
  }
  spr.setTextDatum(TL_DATUM);
  spr.drawString(s.model, 10, 212, SMALL);
  if (s.cents >= 0) {
    snprintf(b, sizeof b, "$%d.%02d", s.cents / 100, s.cents % 100);
    spr.setTextDatum(TR_DATUM);
    spr.drawString(b, 230, 206, 4);
  }
}

void drawCloud(int x, int y, int s, uint16_t color) {
  spr.fillCircle(x - s / 2, y, s / 3, color);
  spr.fillCircle(x, y - s / 5, s * 2 / 5, color);
  spr.fillCircle(x + s / 2, y, s / 3, color);
  spr.fillRect(x - s / 2, y, s, s / 3 + 1, color);
}

// Weather icon centred on x, y; s is roughly half its width.
void drawWeatherIcon(int code, int x, int y, int s) {
  bool sun = code <= 2, cloud = code >= 1;
  if (sun) {
    int sx = cloud ? x - s / 3 : x, sy = cloud ? y - s / 3 : y, r = cloud ? s / 3 : s / 2;
    spr.fillCircle(sx, sy, r, TFT_YELLOW);
    for (int i = 0; i < 8; i++) {
      float a = i * PI / 4;
      spr.drawLine(sx + cosf(a) * (r + 2), sy + sinf(a) * (r + 2), sx + cosf(a) * r * 1.7f,
                   sy + sinf(a) * r * 1.7f, TFT_YELLOW);
    }
  }
  if (!cloud) return;
  drawCloud(x, y, s, code == 1 || code == 2 ? TFT_WHITE : TFT_LIGHTGREY);
  int top = y + s / 2;
  if (code == 45 || code == 48) {
    for (int i = 0; i < 2; i++) spr.drawFastHLine(x - s * 2 / 3, top + i * 4, s * 4 / 3, TFT_WHITE);
  } else if (code >= 95) {
    spr.fillTriangle(x + 2, top - 2, x - s / 4, top + s / 4, x + 2, top + s / 4, TFT_YELLOW);
    spr.fillTriangle(x - 2, top + s / 2 + 2, x + s / 4, top + s / 6, x - 2, top + s / 6, TFT_YELLOW);
  } else if (code >= 51) {
    bool snow = (code >= 71 && code <= 77) || code == 85 || code == 86;
    for (int i = -1; i <= 1; i++) {
      int dx = x + i * s / 2;
      if (snow) spr.fillCircle(dx, top + s / 4, max(1, s / 12), TFT_WHITE);
      else spr.drawWideLine(dx + s / 8, top, dx - s / 8, top + s / 3, 2, TFT_SKYBLUE);
    }
  }
}

void drawTemperature(int value, int x, int y, int font) {
  char b[8];
  snprintf(b, sizeof b, "%d", value);
  int w = spr.drawString(b, x, y, font);
  // The fonts have no degree sign; x is the left edge.
  spr.drawCircle(x + w + 4, y + 4, font == 7 ? 4 : 2, spr.textcolor);
}

void drawWeather() {
  const Forecast &f = weather.forecast;
  char b[40];
  title(*weather.place ? weather.place : "Weather");
  clockText(b, sizeof b, "%H:%M");
  spr.setTextDatum(TR_DATUM);
  spr.drawString(b, 232, 6, 4);
  if (!f.valid) {
    spr.setTextDatum(MC_DATUM);
    if (!*weather.city) {
      spr.drawString("No city set. On a computer:", 120, 95, SMALL);
      spr.drawString("claude_monitor.py", 120, 125, SMALL);
      spr.drawString("weather CITY", 120, 147, SMALL);
    } else {
      spr.drawString(*weather.error ? weather.error : "Loading...", 120, 120, 4);
    }
    return;
  }
  drawWeatherIcon(f.code, 48, 76, 34);
  spr.setTextDatum(TL_DATUM);
  drawTemperature(f.temperature, 105, 48, 7);
  spr.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
  spr.setTextDatum(TC_DATUM);
  snprintf(b, sizeof b, "%s, wind %d km/h", weatherText(f.code), f.wind);
  spr.drawString(b, 120, 113, spr.textWidth(b, SMALL) <= 236 ? SMALL : 2);
  spr.drawFastHLine(0, 136, 240, TFT_DARKGREY);
  for (int i = 0; i < 4; i++) {
    const Day &d = f.days[i];
    int x = 30 + i * 60;
    spr.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
    spr.setTextDatum(TC_DATUM);
    spr.drawString(i ? d.name : "Today", x, 141, SMALL);
    drawWeatherIcon(d.code, x, 172, 16);
    spr.setTextColor(TFT_WHITE, TFT_BLACK);
    snprintf(b, sizeof b, "%d/%d", d.high, d.low);
    spr.drawString(b, x, 192, SMALL);
    snprintf(b, sizeof b, "%d%%", d.rain);
    spr.setTextColor(TFT_SKYBLUE, TFT_BLACK);
    spr.drawString(b, x, 212, SMALL);
  }
}

// QR code that joins the setup network, with the same details as text.
void drawSetup(const char *name, const char *password) {
  constexpr int VERSION = 3, SCALE = 5, QUIET = 4;  // holds 53 bytes
  char text[54];
  snprintf(text, sizeof text, "WIFI:T:WPA;S:%s;P:%s;;", name, password);
  QRCode qr;
  uint8_t modules[128];  // version 3 needs 106
  qrcode_initText(&qr, modules, VERSION, ECC_LOW, text);
  int side = (qr.size + 2 * QUIET) * SCALE, left = (240 - side) / 2, top = 20;
  spr.fillRect(left, top, side, side, TFT_WHITE);
  for (int y = 0; y < qr.size; y++)
    for (int x = 0; x < qr.size; x++)
      if (qrcode_getModule(&qr, x, y))
        spr.fillRect(left + (x + QUIET) * SCALE, top + (y + QUIET) * SCALE, SCALE, SCALE,
                     TFT_BLACK);
  spr.setTextColor(TFT_WHITE, TFT_BLACK);
  spr.setTextDatum(TC_DATUM);
  spr.drawString("Scan to set up Wi-Fi", 120, 2, SMALL);
  spr.drawString(name, 120, 206, SMALL);
  snprintf(text, sizeof text, "password %s", password);
  spr.drawString(text, 120, 222, SMALL);
}

void drawNetwork() {
#ifndef NO_WIFI
  char b[40];
  if (network.setupActive()) {
    drawSetup(network.apName, network.apPassword);
    return;
  }
  title("Wi-Fi");
  spr.setTextDatum(TC_DATUM);
  if (network.connected()) {
    fitString(network.ssid().c_str(), 120, 50, 224);
    spr.setTextColor(TFT_CYAN, TFT_BLACK);
    spr.drawString(network.address(), 120, 90, 4);
    spr.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
    spr.drawString("key", 120, 124, SMALL);
    spr.setTextColor(TFT_WHITE, TFT_BLACK);
    fitString(network.key, 120, 142, 236);
    spr.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
  } else {
    spr.drawString("Reconnecting...", 120, 80, 4);
    spr.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
  }
  spr.drawString(network.mac(), 120, 182, SMALL);
  spr.drawString("hold 6s to change Wi-Fi", 120, 215, SMALL);
#endif
}

void draw() {
  spr.fillSprite(TFT_BLACK);
  Session *alert = online() ? hub.alert() : nullptr;
#ifndef NO_WIFI
  if (!online()) {
    drawNetwork();  // no connection: show how to get one
    spr.pushSprite(0, 0);
    return;
  }
#endif
  if (!online()) {
    spr.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
    spr.setTextDatum(MC_DATUM);
    spr.drawString("Waiting for", 120, 105, 4);
    spr.drawString("computer", 120, 135, 4);
    // Touch check, readable without a serial connection.
    char b[32];
    snprintf(b, sizeof b, "touch %d / %d", button.value, button.base);
    spr.drawString(b, 120, 205, SMALL);
    if (button.base - button.value > TOUCH_DELTA) spr.fillCircle(120, 60, 14, TFT_YELLOW);
  } else if (alert) {
    drawAlert(*alert);
  } else if (view == 0) {
    drawList();
  } else if (view == 1) {
    drawUsage();
  } else if (view == 2) {
    drawToday();
  } else if (view == 3) {
    drawClock();
  } else if (view == 4) {
    drawWeather();
  } else if (view == NETWORK_VIEW) {
    drawNetwork();
  } else {
    drawSession(*hub.sorted[view - FIXED_VIEWS]);
  }
  spr.pushSprite(0, 0);
}

void setup() {
  Serial.setRxBufferSize(4096);
  Serial.begin(115200);
  Serial.printf("\nboot, reset reason %d\n", (int)esp_reset_reason());
  pinMode(PIN_LCD_EN, OUTPUT);
  digitalWrite(PIN_LCD_EN, LOW);
  tft.init();
  ledcSetup(BL_CHANNEL, 5000, 8);
  ledcAttachPin(PIN_BL, BL_CHANNEL);
  setBrightness(100);
  Serial.println("display initialised");
  tft.fillScreen(TFT_BLUE);
  tft.setTextColor(TFT_WHITE, TFT_BLUE);
  tft.setTextDatum(MC_DATUM);
  tft.drawString("Starting...", 120, 120, 4);
  delay(2000);
  spr.setColorDepth(8);  // 58KB; 16-bit would not fit in one heap block
  if (!spr.createSprite(240, 240)) {
    tft.drawString("Out of memory", 120, 160, 4);
    Serial.println("sprite allocation failed");
    while (true) delay(1000);
  }
  spr.setFreeFont(&FreeSans9pt7b);
  button.begin();
  hub.begin();
  weather.begin();
  settings.begin();
#ifndef NO_WIFI
  tft.fillScreen(TFT_BLUE);
  tft.drawString("Connecting...", 120, 120, 4);
  network.onMessage = handleMessage;
  network.onProgress = [](int percent) {
    char b[16];
    snprintf(b, sizeof b, "%d%%", percent);
    setBrightness(100);
    spr.fillSprite(TFT_BLACK);
    spr.setTextColor(TFT_WHITE, TFT_BLACK);
    spr.setTextDatum(MC_DATUM);
    spr.drawString("Updating", 120, 80, 4);
    spr.drawString(b, 120, 155, 4);
    drawBar(20, 110, 200, 20, percent, TFT_CYAN);
    spr.pushSprite(0, 0);
  };
  network.begin();
#endif
  Serial.printf("claude-monitor ready, heap %u\n", (unsigned)ESP.getFreeHeap());
}

void loop() {
  static uint32_t drawnAt = 0, loggedAt = 0;
  if (millis() - loggedAt >= 2000) {
    loggedAt = millis();
    Serial.printf("up %us touch %d/%d lowest %d sessions %d\n", (unsigned)(millis() / 1000),
                  button.value, button.base, button.lowest, hub.count);
    button.lowest = button.value;
  }
#ifndef NO_WIFI
  network.loop();
  weather.loop(network.connected());
#endif
  readSerial();
  hub.tick();
  if (view >= hub.count + FIXED_VIEWS) view = 0;
  int touch = pollTouch();
  Session *alert = online() ? hub.alert() : nullptr;
  if (touch == 2 && alert) alert->dismissed = true;
#ifndef NO_WIFI
  if (touch == 3 && (!online() || view == NETWORK_VIEW)) network.forget();
#endif
  if (touch == 1 && !alert) view = (view + 1) % (hub.count + FIXED_VIEWS);
  static uint32_t rotatedAt = 0;
  if (touch) touchedAt = rotatedAt = millis();
  if (settings.rotate && !alert && (!touchedAt || millis() - touchedAt >= ROTATE_AFTER_MS) &&
      millis() - rotatedAt >= settings.rotate * 1000u) {
    rotatedAt = millis();
    view = nextRotation(view);
  }
  updateBrightness(alert && !alert->dismissed);
  if (touch || millis() - drawnAt >= 100) {
    drawnAt = millis();
    draw();
  }
  delay(5);
}
