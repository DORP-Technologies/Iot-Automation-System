#include "softap_provision_snippet.h"
#include <Arduino.h>
#include <Wire.h>
#include <WiFi.h>
#include <WiFiUdp.h>
#include <Preferences.h>
#include <WebServer.h>
#include "esp_wifi.h"
#include <ArduinoJson.h>
#include <WebSocketsClient.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>

#define SCREEN_WIDTH   128
#define SCREEN_HEIGHT  32
#define OLED_RESET     -1
#define OLED_ADDR      0x3C
#define OLED_SDA       8
#define OLED_SCL       9

static const uint16_t UDP_DISCOVERY_PORT     = 45678;
static const uint16_t DEFAULT_WS_PORT        = 8080;
static const uint32_t TELEMETRY_STALE_MS     = 5000;
static const uint32_t WIFI_RETRY_INTERVAL_MS = 5000;
static const uint32_t UI_REFRESH_INTERVAL_MS = 500;

Preferences prefs;
WebSocketsClient wsClient;
WiFiUDP udp;
Adafruit_SSD1306 display(SCREEN_WIDTH, SCREEN_HEIGHT, &Wire, OLED_RESET);

String wifiSsid = "";
String wifiPass = "";
String wsHost   = "";
uint16_t wsPort = DEFAULT_WS_PORT;

volatile bool pendingProvision = false;
String pendingJson = "";
bool wsConnected = false;
bool wsStarted = false;
bool udpStarted = false;
bool oledReady = false;

float cpuPct = 0.0f;
float ramPct = 0.0f;
float batPct = -1.0f;
bool isCharging = false;
String batState = "--";
String activeWin = "Waiting...";
float storagePct = -1.0f;
float netDownKbps = 0.0f;
float netUpKbps = 0.0f;
uint32_t lastTelemetryMs = 0;
uint32_t lastWifiRetryMs = 0;
static const uint32_t WIFI_FALLBACK_MS     = 20000;
uint32_t wifiConnectStartedMs = 0;
bool fallbackApStarted = false;

void notifyStatus(const String& msg) {
  Serial.println("[SYS] " + msg);
}

void initOled() {
  Wire.begin(OLED_SDA, OLED_SCL);
  if (display.begin(SSD1306_SWITCHCAPVCC, OLED_ADDR)) {
    oledReady = true;
    display.clearDisplay();
    display.setTextSize(1);
    display.setTextColor(SSD1306_WHITE);
    display.setCursor(0, 0);
    display.println("ESP32-C3 Watch");
    display.println("Wi-Fi / AP Mode");
    display.println("Init telemetry...");
    display.display();
    Serial.println("[OLED] SSD1306 initialized.");
  } else {
    oledReady = false;
    Serial.println("[OLED] SSD1306 not found on I2C bus.");
  }
}

static const uint32_t SLIDE_DWELL_MS       = 3500;
static const uint32_t SLIDE_FRAME_DELAY_MS = 18;
static const int16_t  SLIDE_STEP_PX        = 16;
static const uint8_t  SLIDE_COUNT          = 2;
static const uint8_t  WIN_MAX_CHARS        = 50;
static const uint8_t  WIN_VISIBLE_CHARS    = 19;
static const uint32_t WIN_SCROLL_STEP_MS   = 95;
static const int16_t  WIN_SCROLL_PX        = 4;

uint8_t currentSlide = 0;
uint32_t lastSlideSwitchMs = 0;
uint32_t lastWinScrollMs = 0;
int16_t winScrollOffset = 0;

const char* formatBatStatus() {
  if (isCharging) return "CHG";
  if (batState == "Discharging") return "DIS";
  if (batState == "Full") return "FULL";
  if (batState == "Empty") return "EMP";
  if (batState == "NoBattery") return "AC";
  if (batState.length() > 0 && batState != "--") {
    return batState.c_str();
  }
  return "--";
}

String getWindowSlice50(int16_t charOffset, bool& finishedScroll) {
  String win50 = activeWin;
  win50.trim();
  if (win50.length() > WIN_MAX_CHARS) {
    win50 = win50.substring(0, WIN_MAX_CHARS);
  }
  if (win50.length() <= WIN_VISIBLE_CHARS) {
    finishedScroll = true;
    return win50;
  }
  int maxStart = (int)win50.length() - WIN_VISIBLE_CHARS;
  if (charOffset < 0) charOffset = 0;
  if (charOffset >= maxStart) {
    finishedScroll = true;
    charOffset = maxStart;
  } else {
    finishedScroll = false;
  }
  return win50.substring(charOffset, charOffset + WIN_VISIBLE_CHARS);
}

void renderSlideToCanvas(uint8_t slideIdx, GFXcanvas1& canvas, const char* linkState, bool wifiOk, const char* batTag, const char* winSlice) {
  canvas.fillScreen(0);
  canvas.setTextSize(1);
  canvas.setTextColor(1);

  canvas.setCursor(0, 0);
  canvas.printf("L:%s W:%s [%u/%u]", linkState, wifiOk ? "OK" : "NO", slideIdx + 1, SLIDE_COUNT);

  if (slideIdx == 0) {
    canvas.setCursor(0, 10);
    if (storagePct >= 0.0f) {
      canvas.printf("C:%.0f%% R:%.0f%% S:%.0f%%", cpuPct, ramPct, storagePct);
    } else {
      canvas.printf("C:%.0f%% R:%.0f%%", cpuPct, ramPct);
    }

    canvas.setCursor(0, 22);
    if (batPct >= 0.0f) {
      canvas.printf("BAT:%.0f%% %s", batPct, batTag);
    } else {
      canvas.printf("BAT:-- %s", batTag);
    }
  } else {
    canvas.setCursor(0, 10);
    canvas.printf("D:%.0f U:%.0f KB/s", netDownKbps, netUpKbps);

    canvas.setCursor(0, 22);
    canvas.printf("W:%s", winSlice);
  }
}

void animateSlideTransition(uint8_t fromSlide, uint8_t toSlide, const char* linkState, bool wifiOk, const char* batTag, const char* winSlice) {
  if (!oledReady) return;

  GFXcanvas1 fromCanvas(SCREEN_WIDTH, SCREEN_HEIGHT);
  GFXcanvas1 toCanvas(SCREEN_WIDTH, SCREEN_HEIGHT);

  renderSlideToCanvas(fromSlide, fromCanvas, linkState, wifiOk, batTag, winSlice);
  renderSlideToCanvas(toSlide, toCanvas, linkState, wifiOk, batTag, winSlice);

  for (int16_t offset = 0; offset <= SCREEN_WIDTH; offset += SLIDE_STEP_PX) {
    display.clearDisplay();
    display.drawBitmap(-offset, 0, fromCanvas.getBuffer(), SCREEN_WIDTH, SCREEN_HEIGHT, SSD1306_WHITE, SSD1306_BLACK);
    display.drawBitmap(SCREEN_WIDTH - offset, 0, toCanvas.getBuffer(), SCREEN_WIDTH, SCREEN_HEIGHT, SSD1306_WHITE, SSD1306_BLACK);
    display.display();
    delay(SLIDE_FRAME_DELAY_MS);
  }
}

void drawWatchTelemetry(bool forceRedraw = false) {
  bool wifiOk = (WiFi.status() == WL_CONNECTED);
  bool hasRecentFrame = wsConnected && (lastTelemetryMs > 0) && ((millis() - lastTelemetryMs) <= TELEMETRY_STALE_MS);
  const char* linkState = !wifiOk ? "NO WIFI" : (!wsConnected ? "PC OFF" : (!hasRecentFrame ? "STALE" : "LIVE"));
  const char* batTag = formatBatStatus();

  bool winDone = false;
  int16_t charOffset = winScrollOffset / 6;
  String winSlice = getWindowSlice50(charOffset, winDone);

  Serial.printf(
    "[WATCH UI] Link:%s | WiFi:%s | WS:%s | C:%.1f%% | R:%.1f%% | S:%.1f%% | D:%.1f | U:%.1f | Bat:%.1f%% (%s) | Slide:%u | Win:%s\n",
    linkState,
    wifiOk ? "OK" : "NO",
    wsConnected ? "LIVE" : "OFF",
    cpuPct,
    ramPct,
    storagePct,
    netDownKbps,
    netUpKbps,
    batPct,
    batTag,
    currentSlide + 1,
    activeWin.c_str()
  );

  if (!oledReady) return;

  uint32_t now = millis();
  if (lastSlideSwitchMs == 0) {
    lastSlideSwitchMs = now;
  }

  bool advanceSlide = false;
  if (currentSlide == 1) {
    if (now - lastWinScrollMs >= WIN_SCROLL_STEP_MS) {
      lastWinScrollMs = now;
      if (!winDone) {
        winScrollOffset += WIN_SCROLL_PX;
        forceRedraw = true;
      } else if (now - lastSlideSwitchMs >= 900) {
        advanceSlide = true;
      }
    }
  } else if (now - lastSlideSwitchMs >= SLIDE_DWELL_MS) {
    advanceSlide = true;
  }

  if (advanceSlide) {
    uint8_t nextSlide = (currentSlide + 1) % SLIDE_COUNT;
    winScrollOffset = 0;
    lastWinScrollMs = now;
    String nextSlice = getWindowSlice50(0, winDone);
    animateSlideTransition(currentSlide, nextSlide, linkState, wifiOk, batTag, nextSlice.c_str());
    currentSlide = nextSlide;
    lastSlideSwitchMs = millis();
    winSlice = getWindowSlice50(0, winDone);
    forceRedraw = true;
  }

  if (forceRedraw) {
    GFXcanvas1 activeCanvas(SCREEN_WIDTH, SCREEN_HEIGHT);
    renderSlideToCanvas(currentSlide, activeCanvas, linkState, wifiOk, batTag, winSlice.c_str());
    display.clearDisplay();
    display.drawBitmap(0, 0, activeCanvas.getBuffer(), SCREEN_WIDTH, SCREEN_HEIGHT, SSD1306_WHITE, SSD1306_BLACK);
    display.display();
  }
}

void saveConfig() {
  prefs.begin("telemetry_cfg", false);
  prefs.putString("ssid", wifiSsid);
  prefs.putString("pass", wifiPass);
  prefs.putString("wshost", wsHost);
  prefs.putUInt("wsport", wsPort);
  prefs.end();
}

void loadConfig() {
  prefs.begin("telemetry_cfg", true);
  wifiSsid = prefs.getString("ssid", "");
  wifiPass = prefs.getString("pass", "");
  wsHost   = prefs.getString("wshost", "");
  wsPort   = (uint16_t)prefs.getUInt("wsport", DEFAULT_WS_PORT);
  prefs.end();
}

void startWebSocket() {
  if (wsHost.length() == 0) {
    wsStarted = false;
    notifyStatus("WAITING_FOR_HOST");
    drawWatchTelemetry();
    return;
  }
  wsClient.disconnect();
  wsClient.begin(wsHost.c_str(), wsPort, "/");
  wsClient.setReconnectInterval(2000);
  wsStarted = true;
  notifyStatus("WS_CONNECTING:" + wsHost + ":" + String(wsPort));
  drawWatchTelemetry();
}

void beginWiFiConnect() {
  if (wifiSsid.length() == 0) {
    notifyStatus("NO_WIFI_CREDS");
    return;
  }
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.begin(wifiSsid.c_str(), wifiPass.c_str());
  wifiConnectStartedMs = millis();
  lastWifiRetryMs = wifiConnectStartedMs;
  fallbackApStarted = false;
  notifyStatus("WIFI_CONNECTING:" + wifiSsid);
}

void pollUdpBeacon() {
  if (WiFi.status() != WL_CONNECTED) return;

  if (!udpStarted) {
    udp.begin(UDP_DISCOVERY_PORT);
    udpStarted = true;
  }

  int packetSize = udp.parsePacket();
  if (packetSize > 0) {
    char buf[256];
    int len = udp.read(buf, sizeof(buf) - 1);
    if (len > 0) {
      buf[len] = '\0';
      JsonDocument doc;
      if (deserializeJson(doc, buf) == DeserializationError::Ok) {
        const char* svc = doc["service"] | "";
        if (String(svc) == "pc_telemetry_agent") {
          String discoveredIp = udp.remoteIP().toString();
          uint16_t discoveredPort = doc["port"] | DEFAULT_WS_PORT;
          if (discoveredIp != wsHost || discoveredPort != wsPort || !wsStarted) {
            wsHost = discoveredIp;
            wsPort = discoveredPort;
            saveConfig();
            startWebSocket();
          }
        }
      }
    }
  }
}

void onWsEvent(WStype_t type, uint8_t* payload, size_t length) {
  switch (type) {
    case WStype_DISCONNECTED:
      wsConnected = false;
      drawWatchTelemetry();
      break;

    case WStype_CONNECTED:
      wsConnected = true;
      lastTelemetryMs = millis();
      notifyStatus("WS_CONNECTED");
      drawWatchTelemetry();
      break;

    case WStype_TEXT: {
      JsonDocument doc;
      DeserializationError err = deserializeJson(doc, payload, length);
      if (!err) {
        cpuPct     = doc["cpu_usage_percent"] | 0.0f;
        ramPct     = doc["ram_usage_percent"] | 0.0f;
        storagePct = doc["storage_used_percent"].isNull()
          ? (doc["disk_used_percent"].isNull() ? -1.0f : (doc["disk_used_percent"] | -1.0f))
          : (doc["storage_used_percent"] | -1.0f);
        netDownKbps = doc["net_down_kbps"] | (doc["down_kbps"] | 0.0f);
        netUpKbps   = doc["net_up_kbps"] | (doc["up_kbps"] | 0.0f);
        batPct     = doc["battery_percent"].isNull() ? -1.0f : (doc["battery_percent"] | -1.0f);
        isCharging = doc["is_charging"] | false;
        batState   = String(doc["battery_state"] | "--");
        activeWin  = String(doc["active_window"] | "Unknown");
        lastTelemetryMs = millis();
        wsConnected = true;
        drawWatchTelemetry();
      }
      break;
    }

    default:
      break;
  }
}

#ifndef AP_SSID
#define AP_SSID "ESP32-C3 Wi-Fi"
#define AP_PASSWORD nullptr
#define AP_CHANNEL 6
#endif

bool apProvisioningActive = false;
uint32_t restartScheduledAtMs = 0;

void handleProvisionStatus() {
  JsonDocument doc;
  doc["apActive"] = apProvisioningActive;
  doc["apSsid"] = AP_SSID;
  doc["staConnected"] = (WiFi.status() == WL_CONNECTED);
  doc["staIp"] = (WiFi.status() == WL_CONNECTED) ? WiFi.localIP().toString() : "";
  doc["savedSsid"] = wifiSsid;
  String out;
  serializeJson(doc, out);
  provisionServer.send(200, "application/json", out);
}

void handleProvisionPost() {
  if (!provisionServer.hasArg("plain")) {
    provisionServer.send(400, "application/json", "{\"ok\":false,\"error\":\"missing_body\"}");
    return;
  }
  pendingJson = provisionServer.arg("plain");
  pendingProvision = true;
  provisionServer.send(200, "application/json", "{\"ok\":true,\"status\":\"queued\"}");
}

void startProvisioningAp() {
  if (apProvisioningActive) return;
  WiFi.mode(WIFI_AP_STA);
  WiFi.setSleep(false);
  esp_wifi_set_max_tx_power(WIFI_POWER_8_5dBm);
  WiFi.softAPConfig(
    IPAddress(192, 168, 4, 1),
    IPAddress(192, 168, 4, 1),
    IPAddress(255, 255, 255, 0)
  );
  apProvisioningActive = WiFi.softAP(AP_SSID, AP_PASSWORD, AP_CHANNEL, false, 4);
  provisionServer.on("/status", HTTP_GET, handleProvisionStatus);
  provisionServer.on("/provision", HTTP_POST, handleProvisionPost);
  provisionServer.begin();
  notifyStatus(apProvisioningActive ? ("AP_BROADCAST:" + String(AP_SSID)) : "AP_START_FAILED");
  drawWatchTelemetry();
}

void stopProvisioningAp() {
  if (!apProvisioningActive) return;
  provisionServer.stop();
  WiFi.softAPdisconnect(true);
  apProvisioningActive = false;
}

void applyProvisioningPayload() {
  pendingProvision = false;
  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, pendingJson);
  if (err) {
    notifyStatus("INVALID_JSON");
    return;
  }

  String newSsid = String(doc["ssid"] | "");
  String newPass = String(doc["pass"] | "");
  String newHost = String(doc["ws_host"] | "");
  uint16_t newPort = (uint16_t)(doc["ws_port"] | DEFAULT_WS_PORT);

  activeWin = "PROV_RX";
  drawWatchTelemetry();
  if (newSsid.length() == 0) {
    notifyStatus("MISSING_SSID");
    return;
  }

  wifiSsid = newSsid;
  wifiPass = newPass;
  if (newHost.length() > 0) {
    wsHost = newHost;
  }
  wsPort = newPort;
  udpStarted = false;
  wsStarted = false;
  saveConfig();

  notifyStatus("CREDS_SAVED_REBOOTING");
  restartScheduledAtMs = millis() + 400;
}

void setup() {
  Serial.begin(115200);
  delay(300);

  initOled();
  loadConfig();
  wsClient.onEvent(onWsEvent);

  SavedNetConfig savedCfg;
  loadNetConfig(savedCfg, DEFAULT_WS_PORT);

  if (wifiSsid.length() > 0) {
    beginWiFiConnect();
  } else if (savedCfg.ssid.length() > 0) {
    wifiSsid = savedCfg.ssid;
    wifiPass = savedCfg.pass;
    if (savedCfg.wsHost.length() > 0) {
      wsHost = savedCfg.wsHost;
    }
    beginWiFiConnect();
  } else {
    startSetupHotspot();
    startProvisioningAp();
  }

  drawWatchTelemetry();
}

void loop() {
  if (pendingProvision) {
    applyProvisioningPayload();
  }

  if (restartScheduledAtMs != 0 && millis() >= restartScheduledAtMs) {
    restartScheduledAtMs = 0;
    ESP.restart();
  }

  if (apProvisioningActive) {
    provisionServer.handleClient();
  }

  if (WiFi.status() == WL_CONNECTED) {
    pollUdpBeacon();
    if (!wsStarted && wsHost.length() > 0) {
      startWebSocket();
    }
    if (wsStarted) {
      wsClient.loop();
    }
  } else {
    wsConnected = false;
    udpStarted = false;
    if (wifiSsid.length() > 0) {
      if (millis() - lastWifiRetryMs >= WIFI_RETRY_INTERVAL_MS) {
        lastWifiRetryMs = millis();
        WiFi.reconnect();
      }
      if (!fallbackApStarted && wifiConnectStartedMs > 0 && (millis() - wifiConnectStartedMs >= WIFI_FALLBACK_MS)) {
        fallbackApStarted = true;
        notifyStatus("WIFI_AUTH_OR_LINK_FAILED_STARTING_AP");
        startProvisioningAp();
      }
    }
  }

  pollSetupHotspot();

  static uint32_t lastUiRefreshMs = 0;
  if (millis() - lastUiRefreshMs >= UI_REFRESH_INTERVAL_MS) {
    lastUiRefreshMs = millis();
    drawWatchTelemetry(true);
  }

  delay(5);
}