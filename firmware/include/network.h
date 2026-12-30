// Wi-Fi setup from a phone, and the HTTP server other computers talk to.
#pragma once
#include <Arduino.h>
#include <WebServer.h>
#include <WiFi.h>
#include <WiFiManager.h>
#include <mbedtls/md.h>
#include "hub.h"
#include "weather.h"

constexpr int MAX_BODY = 2048, MAX_CLOCK_SKEW_S = 300;

class Network {
 public:
  Network(Hub &h, Weather &w) : hub(h), weather(w) {}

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
    static const char *headers[] = {"X-Signature"};
    server.collectHeaders(headers, 1);
    server.on("/update", HTTP_POST, [this] { handleUpdate(); });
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
  Weather &weather;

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

  bool signatureOk(const String &body, const String &signature) {
    uint8_t mac[32];
    mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), (const uint8_t *)key,
                    strlen(key), (const uint8_t *)body.c_str(), body.length(), mac);
    char hex[65];
    for (int i = 0; i < 32; i++) snprintf(hex + 2 * i, 3, "%02x", mac[i]);
    if (signature.length() != 64) return false;
    uint8_t diff = 0;
    for (int i = 0; i < 64; i++) diff |= hex[i] ^ signature[i];
    return diff == 0;
  }

  void handleUpdate() {
    const String &body = server.arg("plain");
    if (body.length() > MAX_BODY) return server.send(413, "text/plain", "too large\n");
    if (!signatureOk(body, server.header("X-Signature")))
      return server.send(403, "text/plain", "wrong key\n");
    JsonDocument doc;
    if (deserializeJson(doc, body)) return server.send(400, "text/plain", "bad JSON\n");
    // Stops recorded updates from being replayed later.
    if (clockValid() && llabs((long long)(doc["ts"] | 0u) - time(nullptr)) > MAX_CLOCK_SKEW_S)
      return server.send(403, "text/plain", "clock differs too much\n");
    if (doc["city"].is<const char *>()) {
      weather.setCity(doc["city"]);
      return server.send(204);
    }
    if (!hub.apply(doc.as<JsonObjectConst>()))
      return server.send(400, "text/plain", "bad update\n");
    server.send(204);
  }

  WiFiManager wm;
  WebServer server{80};
  bool serving = false;
  uint32_t retriedAt = 0;
};
