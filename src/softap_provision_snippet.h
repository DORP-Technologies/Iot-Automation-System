#pragma once
#include <WiFi.h>
#include <WebServer.h>
#include <Preferences.h>
#include <ArduinoJson.h>

static const char* AP_SETUP_SSID = "ESP32-C3 Wi-Fi";
static WebServer provisionServer(80);
static Preferences netPrefs;
static bool apSetupActive = false;

struct SavedNetConfig {
  String ssid;
  String pass;
  String wsHost;
  uint16_t wsPort = 8080;
};

inline void loadNetConfig(SavedNetConfig& cfg, uint16_t defaultPort = 8080) {
  netPrefs.begin("dorp_net", true);
  cfg.ssid   = netPrefs.getString("ssid", "");
  cfg.pass   = netPrefs.getString("pass", "");
  cfg.wsHost = netPrefs.getString("wshost", "");
  cfg.wsPort = netPrefs.getUShort("wsport", defaultPort);
  netPrefs.end();
}

inline void saveNetConfig(const SavedNetConfig& cfg) {
  netPrefs.begin("dorp_net", false);
  netPrefs.putString("ssid", cfg.ssid);
  netPrefs.putString("pass", cfg.pass);
  netPrefs.putString("wshost", cfg.wsHost);
  netPrefs.putUShort("wsport", cfg.wsPort);
  netPrefs.end();
}

inline void startSetupHotspot() {
  WiFi.disconnect(true);
  delay(150);
  WiFi.mode(WIFI_AP);
  WiFi.softAP(AP_SETUP_SSID);
  apSetupActive = true;

  provisionServer.on("/status", HTTP_GET, []() {
    provisionServer.send(200, "application/json", "{\"ap\":\"ESP32-C3 Wi-Fi\",\"ip\":\"192.168.4.1\"}");
  });

  provisionServer.on("/provision", HTTP_POST, []() {
    if (!provisionServer.hasArg("plain")) {
      provisionServer.send(400, "application/json", "{\"ok\":false,\"error\":\"missing body\"}");
      return;
    }

    JsonDocument doc;
    DeserializationError err = deserializeJson(doc, provisionServer.arg("plain"));
    if (err) {
      provisionServer.send(400, "application/json", "{\"ok\":false,\"error\":\"invalid json\"}");
      return;
    }

    String ssid = String(doc["ssid"] | "");
    String pass = String(doc["pass"] | "");
    String host = String(doc["ws_host"] | "");
    uint16_t port = (uint16_t)(doc["ws_port"] | 8080);

    if (ssid.length() == 0) {
      provisionServer.send(400, "application/json", "{\"ok\":false,\"error\":\"missing ssid\"}");
      return;
    }

    SavedNetConfig saved;
    saved.ssid = ssid;
    saved.pass = pass;
    saved.wsHost = host;
    saved.wsPort = port;
    saveNetConfig(saved);

    provisionServer.send(200, "application/json", "{\"ok\":true,\"status\":\"saving_and_connecting\"}");
    delay(250);

    apSetupActive = false;
    provisionServer.stop();
    WiFi.softAPdisconnect(true);
    WiFi.mode(WIFI_STA);
    WiFi.setSleep(false);
    WiFi.begin(saved.ssid.c_str(), saved.pass.c_str());
  });

  provisionServer.begin();
}

inline void pollSetupHotspot() {
  if (apSetupActive) {
    provisionServer.handleClient();
  }
}