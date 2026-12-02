param(
[Parameter(Mandatory = $true)]
[string]$CppPath
)

if (-not (Test-Path $CppPath)) {
throw "File not found: $CppPath"
}

Copy-Item -Path $CppPath -Destination "$CppPath.bak" -Force
$content = Get-Content -Path $CppPath -Raw

# 1. Remove NimBLE include and BLE defines; add WebServer and esp_wifi.h
$content = $content.Replace("#include <NimBLEDevice.h>", "#include <WebServer.h>`r`n#include `"esp_wifi.h`"")
$content = [regex]::Replace($content, '(?m)^#define\s+(BLE_DEVICE_NAME|SERVICE_UUID|PROVISION_CHAR_UUID|STATUS_CHAR_UUID)\b[^\r\n]*\r?\n', '')
$content = $content.Replace("NimBLECharacteristic* statusChar = nullptr;", "WebServer provisionServer(80);")

# 2. Simplify notifyStatus so it logs over Serial without BLE notifications
$content = [regex]::Replace(
$content,
'(?s)void notifyStatus\(const String& msg\)\s*\{.*?\n\}',
"void notifyStatus(const String& msg) {`r`n  Serial.println(`"[SYS] `" + msg);`r`n}"
)

# 3. Replace ServerCallbacks..initBle() block with SoftAP + HTTP provisioning helpers
$startIdx = $content.IndexOf("class ServerCallbacks : public NimBLEServerCallbacks")
$initBleIdx = $content.IndexOf("void initBle()", [Math]::Max(0, $startIdx))
$endBraceIdx = if ($initBleIdx -ge 0) { $content.IndexOf("`r`n}", $initBleIdx) } else { -1 }
if ($endBraceIdx -lt 0 -and $initBleIdx -ge 0) {
$endBraceIdx = $content.IndexOf("`n}", $initBleIdx)
}

$wifiApBlock = @"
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
"@

if ($startIdx -ge 0 -and $endBraceIdx -gt $startIdx) {
$closeLen = if ($content.Substring($endBraceIdx, 3) -eq "`r`n}") { 3 } else { 2 }
$content = $content.Remove($startIdx, ($endBraceIdx + $closeLen) - $startIdx).Insert($startIdx, $wifiApBlock)
} else {
Write-Warning "Could not locate ServerCallbacks..initBle() boundaries automatically."
}

# 4. Remove initBle() call and wire SoftAP fallback + reboot after saving credentials
$content = [regex]::Replace($content, '^\s*initBle\(\);\s*\r?\n', '', 'Multiline')
$content = [regex]::Replace(
$content,
'if \(connectWiFi\(\)\)\s*\{\s*startWebSocket\(\);\s*\}',
"notifyStatus(`"CREDS_SAVED_REBOOTING`");`r`n  restartScheduledAtMs = millis() + 400;"
)
$content = [regex]::Replace(
$content,
'if \(wifiSsid\.length\(\) > 0\)\s*\{\s*connectWiFi\(\);\s*\}\s*else\s*\{\s*drawWatchTelemetry\(\);\s*\}',
"if (wifiSsid.length() > 0) {`r`n    if (!connectWiFi()) {`r`n      startProvisioningAp();`r`n    }`r`n  } else {`r`n    startProvisioningAp();`r`n  }"
)
$content = [regex]::Replace(
$content,
'if \(WiFi\.status\(\) == WL_CONNECTED\)\s*\{\s*pollUdpBeacon\(\);\s*wsClient\.loop\(\);\s*\}',
"if (restartScheduledAtMs != 0 && millis() >= restartScheduledAtMs) {`r`n    restartScheduledAtMs = 0;`r`n    ESP.restart();`r`n  }`r`n  if (apProvisioningActive) {`r`n    provisionServer.handleClient();`r`n  }`r`n  if (WiFi.status() == WL_CONNECTED) {`r`n    pollUdpBeacon();`r`n    wsClient.loop();`r`n  }"
)

Set-Content -Path $CppPath -Value $content -NoNewline
Write-Host "Successfully patched $CppPath (backup at $CppPath.bak)"
