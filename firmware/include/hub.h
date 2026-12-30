// Tracks sessions, usage limits per account and today's totals from the small
// updates that Claude Code hooks send. All state lives on the display.
#pragma once
#include <Arduino.h>
#include <ArduinoJson.h>
#include <Preferences.h>
#include <esp_timer.h>
#include <sys/time.h>
#include <time.h>

constexpr int MAX_SESSIONS = 16, MAX_ACCOUNTS = 4, MAX_COUNTED = 64;
constexpr uint32_t STALE_S = 12 * 3600, SILENT_S = 1800, SAVE_EVERY_S = 300;

struct Session {
  char key[9];  // empty when the slot is free
  char name[21], host[13], text[96], model[21];
  char state;               // 'w' working, 'd' done, 'n' needs you
  int context, cents;       // -1 when unknown
  uint32_t since, seen;     // uptime in seconds
  bool dismissed;
};

struct Limit {
  int16_t percent;  // -1 when unknown
  uint32_t resets;  // UTC epoch, 0 when unknown
};

struct Account {
  bool used;
  char name[13];
  Limit fiveHour, weekly;
  uint32_t updated;  // UTC epoch
};

struct Today {
  int32_t day;  // local year * 1000 + day of year
  uint32_t work, asks, sessions;
  uint32_t keys[MAX_COUNTED];
};

inline uint32_t uptime() { return esp_timer_get_time() / 1000000; }
inline bool clockValid() { return time(nullptr) > 1700000000; }

class Hub {
 public:
  Session *sorted[MAX_SESSIONS];
  int count = 0;
  Account accounts[MAX_ACCOUNTS] = {};
  Today today = {};
  char tz[48] = "UTC0";

  void begin() {
    prefs.begin("hub");
    prefs.getString("tz", tz, sizeof tz);
    applyTz();
    // Sizes change only when the structs do; ignore data from other versions.
    if (prefs.getBytesLength("accounts") == sizeof accounts)
      prefs.getBytes("accounts", accounts, sizeof accounts);
    if (prefs.getBytesLength("today") == sizeof today)
      prefs.getBytes("today", &today, sizeof today);
  }

  // Applies one update. Returns false when it is malformed.
  bool apply(JsonObjectConst u) {
    const char *zone = u["tz"] | "";
    if (*zone && strlen(zone) < sizeof tz && strcmp(zone, tz)) {
      strlcpy(tz, zone, sizeof tz);
      prefs.putString("tz", tz);
      applyTz();
    }
    if (u["ping"].is<int>()) return true;
    const char *key = u["key"] | "";
    if (strlen(key) != 8) return false;
    bool ok = u["limits"].is<JsonObjectConst>() ? applyStatus(key, u) : applyState(key, u);
    sort();
    return ok;
  }

  // Call often: counts work time, expires sessions, saves now and then.
  void tick() {
    uint32_t now = uptime();
    if (now == tickedAt) return;
    uint32_t passed = now - tickedAt;
    tickedAt = now;
    rollDay();
    for (Session &s : sessions) {
      if (!*s.key) continue;
      if (now - s.seen > STALE_S) *s.key = 0;
      // A crashed session must not keep adding work time.
      else if (s.state == 'w' && now - s.seen < SILENT_S) today.work += passed;
    }
    sort();
    if (now - savedAt >= SAVE_EVERY_S) save();
  }

  void save() {
    savedAt = uptime();
    saveIfChanged("accounts", accounts, sizeof accounts);
    saveIfChanged("today", &today, sizeof today);
  }

  bool forgetAccount(const char *name) {
    for (Account &a : accounts)
      if (a.used && !strcmp(a.name, name)) {
        a = {};
        save();
        return true;
      }
    return false;
  }

  int accountCount() const {
    int n = 0;
    for (const Account &a : accounts) n += a.used;
    return n;
  }

  // Unknown once the window has reset, until Claude reports new numbers.
  static int percent(const Limit &l) {
    return l.resets && clockValid() && time(nullptr) >= (time_t)l.resets ? -1 : l.percent;
  }

  bool manyHosts() const {
    for (int i = 1; i < count; i++)
      if (strcmp(sorted[i]->host, sorted[0]->host)) return true;
    return false;
  }

  Session *alert() {
    for (int i = 0; i < count; i++)
      if (sorted[i]->state == 'n' && !sorted[i]->dismissed) return sorted[i];
    return nullptr;
  }

 private:
  Preferences prefs;
  Session sessions[MAX_SESSIONS] = {};
  uint32_t tickedAt = 0, savedAt = 0;

  void applyTz() {
    setenv("TZ", tz, 1);
    tzset();
  }

  void saveIfChanged(const char *name, const void *data, size_t size) {
    static uint8_t old[sizeof(Account) * MAX_ACCOUNTS + sizeof(Today)];
    if (prefs.getBytesLength(name) == size && prefs.getBytes(name, old, size) == size &&
        !memcmp(old, data, size))
      return;
    prefs.putBytes(name, data, size);
  }

  void rollDay() {
    if (!clockValid()) return;
    time_t t = time(nullptr);
    struct tm tmv;
    localtime_r(&t, &tmv);
    int32_t day = (tmv.tm_year + 1900) * 1000 + tmv.tm_yday;
    if (day == today.day) return;
    // Day 0 means counting began before the clock was set: keep those counts.
    if (today.day) today = {};
    today.day = day;
  }

  Session *find(const char *key) {
    for (Session &s : sessions)
      if (!strcmp(s.key, key)) return &s;
    return nullptr;
  }

  // A free slot, or else the finished (then any) session silent the longest.
  Session *claim() {
    Session *best = nullptr;
    for (Session &s : sessions) {
      if (!*s.key) return &s;
      if (!best || (s.state == 'd') > (best->state == 'd') ||
          ((s.state == 'd') == (best->state == 'd') && s.seen < best->seen))
        best = &s;
    }
    return best;
  }

  void countSession(const char *key) {
    uint32_t id = strtoul(key, nullptr, 16);
    uint32_t known = min<uint32_t>(today.sessions, MAX_COUNTED);
    for (uint32_t i = 0; i < known; i++)
      if (today.keys[i] == id) return;
    if (today.sessions < MAX_COUNTED) today.keys[today.sessions] = id;
    today.sessions++;
  }

  bool applyState(const char *key, JsonObjectConst u) {
    const char *state = u["state"] | "";
    Session *s = find(key);
    if (!strcmp(state, "end")) {
      if (s) *s->key = 0;
      return true;
    }
    if (strlen(state) != 1 || !strchr("wdn", *state)) return false;
    uint32_t now = uptime();
    rollDay();
    if (!s) {
      s = claim();
      *s = {};
      strlcpy(s->key, key, sizeof s->key);
      s->context = s->cents = -1;
      s->since = now;
      // Keep the first name: the folder can change during a session.
      strlcpy(s->name, u["name"] | "claude", sizeof s->name);
    }
    strlcpy(s->host, u["host"] | "", sizeof s->host);
    if (*state != 'd') countSession(key);
    const char *text = u["text"] | "";
    if (s->state != *state) {
      if (*state == 'n') today.asks++;
      s->state = *state;
      s->since = now;
      s->dismissed = false;
      *s->text = 0;
    } else if (*state == 'n' && *text && strncmp(text, s->text, sizeof s->text - 1)) {
      s->dismissed = false;  // a different question
    }
    if (*text) strlcpy(s->text, text, sizeof s->text);
    s->seen = now;
    return true;
  }

  static Limit readLimit(JsonVariantConst v) {
    if (!v.is<JsonArrayConst>()) return {-1, 0};
    return {(int16_t)constrain((int)lroundf(v[0] | 0.0f), 0, 100), v[1] | 0u};
  }

  bool applyStatus(const char *key, JsonObjectConst u) {
    if (Session *s = find(key)) {  // never revive a session that has ended
      strlcpy(s->model, u["model"] | "", sizeof s->model);
      s->context = u["ctx"].is<float>() ? (int)lroundf(u["ctx"]) : -1;
      s->cents = u["cost"].is<float>() ? (int)lroundf(u["cost"].as<float>() * 100) : -1;
    }
    JsonObjectConst limits = u["limits"];
    if (!limits.size()) return true;
    Limit fiveHour = readLimit(limits["five_hour"]), weekly = readLimit(limits["seven_day"]);
    if (fiveHour.percent < 0 && weekly.percent < 0) return false;
    char name[13];
    strlcpy(name, u["account"] | "", sizeof name);
    Account *slot = nullptr;
    for (Account &a : accounts)
      if (a.used && !strcmp(a.name, name)) slot = &a;
    if (!slot)
      for (Account &a : accounts)
        if (!a.used) {
          slot = &a;
          break;
        }
    if (!slot) {
      slot = &accounts[0];
      for (Account &a : accounts)
        if (a.updated < slot->updated) slot = &a;
    }
    memset(slot, 0, sizeof *slot);
    slot->used = true;
    strlcpy(slot->name, name, sizeof slot->name);
    slot->fiveHour = fiveHour;
    slot->weekly = weekly;
    slot->updated = clockValid() ? time(nullptr) : 0;
    return true;
  }

  static int rank(char state) { return state == 'n' ? 0 : state == 'w' ? 1 : 2; }

  void sort() {
    count = 0;
    for (Session &s : sessions)
      if (*s.key) sorted[count++] = &s;
    std::sort(sorted, sorted + count, [](const Session *a, const Session *b) {
      if (rank(a->state) != rank(b->state)) return rank(a->state) < rank(b->state);
      if (a->since != b->since)  // newest finished first, otherwise longest first
        return a->state == 'd' ? a->since > b->since : a->since < b->since;
      return strcmp(a->key, b->key) < 0;
    });
  }
};
