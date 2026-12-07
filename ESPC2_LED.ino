/*
 * ESP32-C2: button + phone page + GitHub firmware update
 *
 * Board: ESP32C2 Dev Module
 * Flash size: 2MB
 * Partition: the partitions.csv in this sketch folder (two app slots)
 *
 * Phone: join WiFi "ESP-RELAY" -> http://192.168.4.1
 * Button on IO4 toggles relay 1 (IO5).
 * Relays: IO5, IO6, IO7, IO10
 *
 * Update firmware on the page downloads a newer bin when
 * espc2_version.txt on GitHub is higher than CURRENT_VERSION.
 * Before you upload a new bin, raise CURRENT_VERSION in this file.
 */

#include <WiFi.h>
#include <WebServer.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <Update.h>

const int BTN_PIN = 4;
const int RELAY_PINS[4] = {5, 6, 7, 10};
bool relayOn[4] = {false, false, false, false};

const char *AP_SSID = "ESP-RELAY";
const char *STA_SSID = "Technotouch";
const char *STA_PASS = "5135Innova";

const char *CURRENT_VERSION = "1.3";

int versionCode(String s) {
  s.trim();
  int dot = s.indexOf('.');
  int major = s.toInt();
  int minor = 0;
  if (dot >= 0) {
    minor = s.substring(dot + 1).toInt();
  }
  if (minor > 99) minor = 99;
  return major * 100 + minor;
}
const char *version_url = "https://raw.githubusercontent.com/Mahesh-rss/SMART_MINI_SWITCH/master/espc2_version.txt";
const char *firmware_url = "https://raw.githubusercontent.com/Mahesh-rss/SMART_MINI_SWITCH/master/espc2_led.bin";

WebServer server(80);
int lastBtn = HIGH;
bool otaRequested = false;
String otaMsg = "idle";

void applyRelays() {
  for (int i = 0; i < 4; i++) {
    digitalWrite(RELAY_PINS[i], relayOn[i] ? HIGH : LOW);
  }
  Serial.printf("IO5=%s IO6=%s IO7=%s IO10=%s\n",
                relayOn[0] ? "ON" : "OFF", relayOn[1] ? "ON" : "OFF",
                relayOn[2] ? "ON" : "OFF", relayOn[3] ? "ON" : "OFF");
}

void setRelay(int idx, bool on) {
  if (idx < 0 || idx > 3) return;
  relayOn[idx] = on;
  applyRelays();
}

void toggleRelay(int idx) {
  if (idx < 0 || idx > 3) return;
  relayOn[idx] = !relayOn[idx];
  applyRelays();
}

String statusJson() {
  return String("{\"r1\":") + (relayOn[0] ? 1 : 0) +
         ",\"r2\":" + (relayOn[1] ? 1 : 0) +
         ",\"r3\":" + (relayOn[2] ? 1 : 0) +
         ",\"r4\":" + (relayOn[3] ? 1 : 0) +
         ",\"fw\":\"" + CURRENT_VERSION + "\"" +
         ",\"ota\":\"" + otaMsg + "\"}";
}

void handleRoot() {
  String html =
    "<!DOCTYPE html><html><head><meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<title>4 Relays</title>"
    "<style>"
    "body{font-family:sans-serif;text-align:center;margin:1rem;background:#111;color:#eee}"
    "h1{font-size:1.3rem}h2{font-size:1.05rem;margin:1.2rem 0 .3rem}"
    "button{font-size:1rem;padding:.7rem 1.2rem;margin:.3rem;border:0;border-radius:8px}"
    ".on{background:#2ecc71;color:#000}.off{background:#e74c3c;color:#fff}.tog{background:#3498db;color:#fff}"
    ".st{font-size:1.05rem}"
    "</style></head><body>"
    "<h1>WiFi Relay Control</h1>"
    "<p class='st' id='fw'>Firmware</p>"
    "<p><button class='tog' onclick='upd()'>Update firmware</button></p>"
    "<p class='st' id='om'></p>"
    "<h2>Relay 1 (IOv)</h2><div class='st' id='s0'>...</div>"
    "<p><button class='on' onclick=\"go('/r1/on')\">ON</button>"
    "<button class='off' onclick=\"go('/r1/off')\">OFF</button>"
    "<button class='tog' onclick=\"go('/r1/toggle')\">TOGGLE</button></p>"
    "<h2>Relay 2 (IOvi)</h2><div class='st' id='s1'>...</div>"
    "<p><button class='on' onclick=\"go('/r2/on')\">ON</button>"
    "<button class='off' onclick=\"go('/r2/off')\">OFF</button>"
    "<button class='tog' onclick=\"go('/r2/toggle')\">TOGGLE</button></p>"
    "<h2>Relay 3 (IOvii)</h2><div class='st' id='s2'>...</div>"
    "<p><button class='on' onclick=\"go('/r3/on')\">ON</button>"
    "<button class='off' onclick=\"go('/r3/off')\">OFF</button>"
    "<button class='tog' onclick=\"go('/r3/toggle')\">TOGGLE</button></p>"
    "<h2>Relay 4 (IOx)</h2><div class='st' id='s3'>...</div>"
    "<p><button class='on' onclick=\"go('/r4/on')\">ON</button>"
    "<button class='off' onclick=\"go('/r4/off')\">OFF</button>"
    "<button class='tog' onclick=\"go('/r4/toggle')\">TOGGLE</button></p>"
    "<script>"
    "async function refresh(){try{const r=await fetch('/status');const j=await r.json();"
    "document.getElementById('s0').textContent='IO5: '+(j.r1?'ON':'OFF');"
    "document.getElementById('s1').textContent='IO6: '+(j.r2?'ON':'OFF');"
    "document.getElementById('s2').textContent='IO7: '+(j.r3?'ON':'OFF');"
    "document.getElementById('s3').textContent='IO10: '+(j.r4?'ON':'OFF');"
    "document.getElementById('fw').textContent='Firmware v'+j.fw;"
    "document.getElementById('om').textContent=j.ota;"
    "}catch(e){document.getElementById('om').textContent='Reconnecting... join WiFi ESP-RELAY';}}"
    "async function go(p){await fetch(p);refresh();}"
    "async function upd(){document.getElementById('om').textContent='Checking...';await fetch('/ota');refresh();}"
    "refresh();setInterval(refresh,2000);"
    "</script></body></html>";
  server.send(200, "text/html", html);
}

void handleStatus() { server.send(200, "application/json", statusJson()); }

void handleOta() {
  if (!otaRequested && otaMsg != "checking" && otaMsg != "downloading") {
    otaRequested = true;
    otaMsg = "checking";
  }
  server.send(200, "application/json", statusJson());
}

void setupRoutes() {
  server.on("/", handleRoot);
  server.on("/status", handleStatus);
  server.on("/ota", handleOta);
  server.on("/r1/on", []() { setRelay(0, true);  server.send(200, "application/json", statusJson()); });
  server.on("/r1/off", []() { setRelay(0, false); server.send(200, "application/json", statusJson()); });
  server.on("/r1/toggle", []() { toggleRelay(0);  server.send(200, "application/json", statusJson()); });
  server.on("/r2/on", []() { setRelay(1, true);  server.send(200, "application/json", statusJson()); });
  server.on("/r2/off", []() { setRelay(1, false); server.send(200, "application/json", statusJson()); });
  server.on("/r2/toggle", []() { toggleRelay(1);  server.send(200, "application/json", statusJson()); });
  server.on("/r3/on", []() { setRelay(2, true);  server.send(200, "application/json", statusJson()); });
  server.on("/r3/off", []() { setRelay(2, false); server.send(200, "application/json", statusJson()); });
  server.on("/r3/toggle", []() { toggleRelay(2);  server.send(200, "application/json", statusJson()); });
  server.on("/r4/on", []() { setRelay(3, true);  server.send(200, "application/json", statusJson()); });
  server.on("/r4/off", []() { setRelay(3, false); server.send(200, "application/json", statusJson()); });
  server.on("/r4/toggle", []() { toggleRelay(3);  server.send(200, "application/json", statusJson()); });
}

void checkOTA() {
  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < 20000) {
    delay(200);
    server.handleClient();
  }
  if (WiFi.status() != WL_CONNECTED) {
    otaMsg = "home WiFi not connected";
    Serial.println(otaMsg);
    return;
  }

  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  http.setTimeout(20000);

  Serial.println("Checking OTA...");
  http.begin(client, version_url);
  int httpCode = http.GET();
  Serial.printf("Version HTTP code: %d\n", httpCode);
  if (httpCode != HTTP_CODE_OK) {
    otaMsg = "version check failed";
    http.end();
    Serial.println(otaMsg);
    return;
  }

  String serverVersion = http.getString();
  http.end();
  serverVersion.trim();
  int newVersion = versionCode(serverVersion);
  int currentVersion = versionCode(CURRENT_VERSION);
  Serial.printf("Current version: %s\n", CURRENT_VERSION);
  Serial.printf("Server version: %s\n", serverVersion.c_str());

  if (newVersion <= currentVersion) {
    otaMsg = "up to date";
    Serial.println(otaMsg);
    return;
  }

  otaMsg = "downloading";
  Serial.println("New firmware available");
  http.begin(client, firmware_url);
  httpCode = http.GET();
  Serial.printf("Firmware HTTP code: %d\n", httpCode);
  if (httpCode != HTTP_CODE_OK) {
    otaMsg = "update failed";
    http.end();
    Serial.println("Firmware download failed");
    return;
  }

  int contentLength = http.getSize();
  Serial.printf("Firmware size: %d\n", contentLength);
  if (contentLength <= 0) {
    contentLength = UPDATE_SIZE_UNKNOWN;
  }
  if (!Update.begin(contentLength)) {
    Serial.printf("Update.begin failed: %s\n", Update.errorString());
    otaMsg = "update failed";
    http.end();
    return;
  }

  WiFiClient *stream = http.getStreamPtr();
  size_t written = Update.writeStream(*stream);
  Serial.printf("Written: %u\n", (unsigned)written);
  bool sizeOk = (contentLength == UPDATE_SIZE_UNKNOWN) || (written == (size_t)contentLength);
  if (sizeOk && Update.end(true) && Update.isFinished()) {
    otaMsg = "restarting";
    Serial.println("OTA successful, restarting...");
    http.end();
    delay(200);
    ESP.restart();
  }

  Serial.printf("OTA failed: %s\n", Update.errorString());
  Update.abort();
  http.end();
  otaMsg = "update failed";
}

void setup() {
  Serial.begin(115200);
  delay(200);
  Serial.printf("Firmware v%s\n", CURRENT_VERSION);

  for (int i = 0; i < 4; i++) {
    pinMode(RELAY_PINS[i], OUTPUT);
    digitalWrite(RELAY_PINS[i], LOW);
  }
  pinMode(BTN_PIN, INPUT_PULLUP);
  lastBtn = digitalRead(BTN_PIN);

  WiFi.mode(WIFI_AP_STA);
  WiFi.softAP(AP_SSID);
  WiFi.begin(STA_SSID, STA_PASS);
  Serial.print("AP IP: ");
  Serial.println(WiFi.softAPIP());
  Serial.println("Join WiFi ESP-RELAY -> http://192.168.4.1");

  setupRoutes();
  server.begin();
  applyRelays();
}

void loop() {
  server.handleClient();

  if (otaRequested) {
    otaRequested = false;
    checkOTA();
  }

  int btn = digitalRead(BTN_PIN);
  if (lastBtn == HIGH && btn == LOW) {
    delay(40);
    if (digitalRead(BTN_PIN) == LOW) {
      toggleRelay(0);
    }
  }
  lastBtn = btn;
}
