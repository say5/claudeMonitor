// Wi-Fi setup from a phone, and the HTTP server other computers talk to.
#pragma once
#include <Arduino.h>
#include <WebServer.h>
#include <Update.h>
#include <WiFi.h>
#include <WiFiManager.h>
#include <functional>
#include <mbedtls/md.h>
#include <mbedtls/sha256.h>
#include "hub.h"

constexpr int MAX_BODY = 2048, MAX_CLOCK_SKEW_S = 300;

class Network {
 public:
  explicit Network(Hub &h) : hub(h) {}

  std::function<bool(JsonObjectConst)> onMessage;  // returns false when malformed
  std::function<void(int)> onProgress;             // firmware update, in percent

  // Waits up to 10 seconds for a saved network, otherwise opens the setup network.
  void begin() {
    uint64_t mac = ESP.getEfuseMac();
    snprintf(apName, sizeof apName, "ClaudeMonitor-%02X%02X", (unsigned)(mac >> 32 & 0xff),
             (unsigned)(mac >> 40 & 0xff));
    // New on every start and only shown on the screen.
    snprintf(apPassword, sizeof apPassword, "%08u", (unsigned)(esp_random() % 100000000));
    loadKey();
    WiFi.mode(WIFI_STA);
    WiFi.setHostname("claude-monitor");
    WiFi.setAutoReconnect(true);
    wm.setDebugOutput(false);
    wm.setConnectTimeout(10);
    wm.setConfigPortalBlocking(false);
    // With a saved network, close the portal after a while and keep retrying.
    if (wm.getWiFiIsSaved()) wm.setConfigPortalTimeout(180);
    wm.autoConnect(apName, apPassword);
    server.on("/hello", HTTP_GET, [this] {
      server.send(200, "application/json", "{\"device\":\"claude-monitor\",\"api\":1}\n");
    });
    static const char *headers[] = {"X-Signature", "X-Time", "X-SHA256"};
    server.collectHeaders(headers, 3);
    server.on("/update", HTTP_POST, [this] { handleUpdate(); });
    server.on("/firmware", HTTP_POST, [this] { finishFirmware(); }, [this] { receiveFirmware(); });
    server.onNotFound([this] { server.send(404, "text/plain", "not found\n"); });
  }

  void loop() {
    if (setupActive()) {
      wm.process();
      return;  // the setup page owns port 80
    }
    bool now = connected();
    if (now && !serving) {
      server.begin();
      configTzTime(hub.tz, "pool.ntp.org", "time.google.com");
      serving = true;
      Serial.printf("wifi connected, http://%s\n", address().c_str());
    }
    if (now) {
      server.handleClient();
    } else if (millis() - retriedAt >= 30000) {
      retriedAt = millis();
      WiFi.reconnect();
    }
  }

  void forget() {
    wm.resetSettings();
    delay(300);
    ESP.restart();
  }

  bool connected() { return WiFi.status() == WL_CONNECTED; }
  bool setupActive() { return wm.getConfigPortalActive(); }
  String address() { return WiFi.localIP().toString(); }
  String ssid() { return WiFi.SSID(); }
  String mac() { return WiFi.macAddress(); }
  int signal() { return WiFi.RSSI(); }

  char apName[24] = "";
  char apPassword[9] = "";
  char key[17] = "";

 private:
  Hub &hub;

  // The shared key signs updates. It is made once and shown on the Wi-Fi screen.
  void loadKey() {
    Preferences prefs;
    prefs.begin("network");
    if (prefs.getString("key", key, sizeof key) != sizeof key) {
      const char *alphabet = "abcdefghjkmnpqrstuvwxyz23456789";
      for (int i = 0; i < 16; i++) key[i] = alphabet[esp_random() % 31];
      key[16] = 0;
      prefs.putString("key", key);
    }
  }

  static String hex(const uint8_t *data) {
    char out[65];
    for (int i = 0; i < 32; i++) snprintf(out + 2 * i, 3, "%02x", data[i]);
    return out;
  }

  bool signatureOk(const String &body, const String &signature) {
    uint8_t mac[32];
    mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), (const uint8_t *)key,
                    strlen(key), (const uint8_t *)body.c_str(), body.length(), mac);
    String expected = hex(mac);
    if (signature.length() != 64) return false;
    uint8_t diff = 0;
    for (int i = 0; i < 64; i++) diff |= expected[i] ^ signature[i];
    return diff == 0;
  }

  static bool timeOk(uint32_t ts) {
    return llabs((long long)ts - time(nullptr)) <= MAX_CLOCK_SKEW_S;
  }

  // The signature covers the file's checksum, so it is checked before anything
  // is written, and the checksum before the new version is activated.
  void receiveFirmware() {
    HTTPRaw &raw = server.raw();
    if (raw.status == RAW_START) {
      String ts = server.header("X-Time"), sum = server.header("X-SHA256");
      firmwareError = "";
      if (!signatureOk("firmware:" + ts + ":" + sum, server.header("X-Signature")))
        firmwareError = "wrong key";
      else if (!clockValid() || !timeOk(strtoul(ts.c_str(), nullptr, 10)))
        firmwareError = "clock differs too much";
      else if (!Update.begin(server.clientContentLength()))
        firmwareError = Update.errorString();
      if (firmwareError.length()) return;
      mbedtls_sha256_init(&sha);
      mbedtls_sha256_starts_ret(&sha, 0);
      shownPercent = -1;
    } else if (firmwareError.length()) {
      return;
    } else if (raw.status == RAW_WRITE) {
      mbedtls_sha256_update_ret(&sha, raw.buf, raw.currentSize);
      if (Update.write(raw.buf, raw.currentSize) != raw.currentSize) {
        firmwareError = Update.errorString();
        Update.abort();
        return;
      }
      int percent = Update.progress() * 100 / Update.size();
      if (percent != shownPercent && onProgress) onProgress(shownPercent = percent);
    } else if (raw.status == RAW_END) {
      uint8_t sum[32];
      mbedtls_sha256_finish_ret(&sha, sum);
      if (hex(sum) != server.header("X-SHA256")) {
        firmwareError = "damaged in transfer";
        Update.abort();
      } else if (!Update.end()) {
        firmwareError = Update.errorString();
      }
    } else {
      firmwareError = "connection lost";
      Update.abort();
    }
  }

  void finishFirmware() {
    if (firmwareError.length()) return server.send(400, "text/plain", firmwareError + "\n");
    server.send(200, "text/plain", "updated, restarting\n");
    hub.save();
    delay(500);
    ESP.restart();
  }

  void handleUpdate() {
    const String &body = server.arg("plain");
    if (body.length() > MAX_BODY) return server.send(413, "text/plain", "too large\n");
    if (!signatureOk(body, server.header("X-Signature")))
      return server.send(403, "text/plain", "wrong key\n");
    JsonDocument doc;
    if (deserializeJson(doc, body)) return server.send(400, "text/plain", "bad JSON\n");
    // Stops recorded updates from being replayed later.
    if (clockValid() && !timeOk(doc["ts"] | 0u))
      return server.send(403, "text/plain", "clock differs too much\n");
    if (!onMessage(doc.as<JsonObjectConst>()))
      return server.send(400, "text/plain", "bad update\n");
    server.send(204);
  }

  WiFiManager wm;
  WebServer server{80};
  bool serving = false;
  mbedtls_sha256_context sha;
  String firmwareError = "nothing received";
  int shownPercent = -1;
  uint32_t retriedAt = 0;
};
