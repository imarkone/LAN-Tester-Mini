#include "Management.h"
#include <Arduino.h>
#include <Preferences.h>
#include <WebServer.h>
#include <WiFi.h>
#include <esp_heap_caps.h>
#include <esp_random.h>

static QueueHandle_t radioCommands, radioState, ethernetState, ethernetRequests, ethernetResults;
static const char realm[] = "LAN Tester Mini";
static const IPAddress hotspotIp{10, 10, 34, 1};
static WebServer server(80);
static Preferences preferences;
static bool storageReady, apOn;
static char deviceKey[accessPasswordLength + 1], csrf[25], hotspot[24];
static constexpr char passwordKey[] = "access-key-v2";

struct Credentials {
  char ssid[33], password[64];
};
static Credentials station, pendingStation;
static bool reconnect;

static void generateCsrfToken(char *buffer) {
  uint32_t random[3];
  esp_fill_random(random, sizeof(random));
  snprintf(buffer, 25, "%08lx%08lx%08lx", static_cast<unsigned long>(random[0]),
           static_cast<unsigned long>(random[1]), static_cast<unsigned long>(random[2]));
}

static void generatePassword() {
  constexpr char upper[] = "ABCDEFGHJKLMNPQRSTUVWXYZ";
  constexpr char lower[] = "abcdefghjkmnpqrstuvwxyz";
  constexpr char digits[] = "23456789";
  // An uppercase letter, two short letter groups, a symbol and three digits.
  deviceKey[0] = upper[esp_random() % (sizeof(upper) - 1)];
  for (uint8_t i = 1; i < 10; ++i) {
    deviceKey[i] = i == 5 ? (esp_random() & 1 ? '@' : '#')
                          : lower[esp_random() % (sizeof(lower) - 1)];
  }
  for (uint8_t i = 10; i < accessPasswordLength; ++i) {
    deviceKey[i] = digits[esp_random() % (sizeof(digits) - 1)];
  }
  deviceKey[accessPasswordLength] = '\0';
}

static bool prepareRadio(wifi_mode_t mode) {
  if (WiFi.getMode() != mode && !WiFi.mode(mode)) {
    Serial.printf("Wi-Fi start failed (free internal heap %lu bytes)\n",
                  static_cast<unsigned long>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)));
    return false;
  }
  if (!deviceKey[0]) {
    generatePassword();
    if (storageReady) preferences.putString(passwordKey, deviceKey);
  }
  if (!csrf[0]) generateCsrfToken(csrf);
  return true;
}

static bool authorized() {
  server.sendHeader("Cache-Control", "no-store");
  server.sendHeader("X-Frame-Options", "DENY");
  if (deviceKey[0] && server.authenticate(webUsername, deviceKey)) return true;
  server.requestAuthentication(DIGEST_AUTH, realm);
  return false;
}

static bool postAuthorized() {
  if (!authorized()) return false;
  if (server.arg("csrf") == csrf) return true;
  server.send(403, "text/plain", "Invalid form token. Reload the page.");
  return false;
}

static bool parseIPv4(const String &value, uint8_t *ip) {
  size_t pos = 0;
  for (uint8_t i = 0; i < 4; ++i) {
    unsigned part = 0;
    uint8_t digits = 0;
    while (pos < value.length() && value[pos] >= '0' && value[pos] <= '9') {
      part = part * 10 + value[pos++] - '0';
      if (++digits > 3 || part > 255) return false;
    }
    if (!digits) return false;
    ip[i] = part;
    if (i < 3 && (pos >= value.length() || value[pos++] != '.')) return false;
  }
  return pos == value.length();
}

static String formatIp(const uint8_t *ip) {
  char text[16];
  snprintf(text, sizeof(text), "%u.%u.%u.%u", ip[0], ip[1], ip[2], ip[3]);
  return text;
}

static bool viaHotspot() {
  return apOn && server.client().localIP() == hotspotIp;
}

static void page() {
  if (!authorized()) return;
  EthernetSettings net{};
  xQueuePeek(ethernetState, &net, 0);
  String html = F("<!doctype html><html lang='en'><meta charset='utf-8'>"
                  "<meta name='viewport' content='width=device-width,initial-scale=1'>"
                  "<title>LAN Tester Mini</title><style>"
                  "body{font:17px system-ui;background:#101820;color:#f1f5f9;max-width:36rem;margin:2rem auto;padding:0 1rem}"
                  "fieldset{border:1px solid #567;padding:1rem;margin:1rem 0;border-radius:.5rem}"
                  "label{display:block;margin:.6rem 0}input,select,button{font:inherit;padding:.4rem}"
                  "input{display:block;max-width:100%;box-sizing:border-box}button{margin-top:.6rem}a{color:#9cf}"
                  "</style><h1>LAN Tester Mini</h1><p>Active Ethernet IP: ");
  html += formatIp(net.active.ip);
  html += F(" &middot; Mask: ");
  html += formatIp(net.active.mask);
  html += F(" &middot; GW: ");
  html += formatIp(net.active.gateway);
  html += F("</p><form method='post' action='/ethernet'><fieldset><legend>W5500 Ethernet</legend>"
            "<input type='hidden' name='csrf' value='");
  html += csrf;
  html += F("'><label>Mode <select name='mode'><option value='dhcp'");
  if (!net.useStatic) html += F(" selected");
  html += F(">DHCP</option><option value='static'");
  if (net.useStatic) html += F(" selected");
  html += F(">Static</option></select></label>");
  html += "<label>IP <input name='ip' maxlength='15' required value='" + formatIp(net.config.ip) + "'></label>";
  html += "<label>Mask <input name='mask' maxlength='15' required value='" + formatIp(net.config.mask) + "'></label>";
  html += "<label>GW <input name='gw' maxlength='15' required value='" + formatIp(net.config.gateway) + "'></label>";
  html += F("<button>Save &amp; Apply</button></fieldset></form>");
  if (viaHotspot()) {
    html += F("<form method='post' action='/wifi'><fieldset><legend>Management Wi-Fi</legend>"
              "<input type='hidden' name='csrf' value='");
    html += csrf;
    html += F("'><label>SSID <input name='ssid' maxlength='32' required></label>"
              "<label>Password <input name='password' type='password' maxlength='63'></label>"
              "<button>Save &amp; Connect</button></fieldset></form>");
  }
  html += F("</html>");
  server.send(200, "text/html; charset=utf-8", html);
}

static void redirectHome() {
  server.sendHeader("Location", "/");
  server.send(303, "text/plain", "Settings saved.");
}

static void changeEthernet() {
  if (!postAuthorized()) return;
  EthernetSettings request{};
  const String mode = server.arg("mode");
  if ((mode != "static" && mode != "dhcp") ||
      !parseIPv4(server.arg("ip"), request.config.ip) ||
      !parseIPv4(server.arg("mask"), request.config.mask) ||
      !parseIPv4(server.arg("gw"), request.config.gateway)) {
    server.send(400, "text/plain", "Enter valid IPv4 values for IP, mask and GW.");
    return;
  }
  request.useStatic = mode == "static";
  xQueueReset(ethernetResults);
  if (xQueueSend(ethernetRequests, &request, 0) != pdTRUE) {
    server.send(503, "text/plain", "Ethernet configuration is busy.");
    return;
  }
  const char *error;
  if (xQueueReceive(ethernetResults, &error, pdMS_TO_TICKS(4000)) != pdTRUE) {
    server.send(504, "text/plain", "No confirmation. Reload to check the active settings.");
  } else if (error) {
    server.send(409, "text/plain", error);
  } else {
    redirectHome();
  }
}

static void changeWifi() {
  if (!postAuthorized()) return;
  if (!viaHotspot()) {
    server.send(403, "text/plain", "Wi-Fi setup is available on the local setup hotspot.");
    return;
  }
  const String ssid = server.arg("ssid"), password = server.arg("password");
  if (!ssid.length() || ssid.length() > 32 || password.length() > 63 ||
      (password.length() && password.length() < 8)) {
    server.send(400, "text/plain", "Check SSID and password length.");
    return;
  }
  pendingStation = {};
  ssid.toCharArray(pendingStation.ssid, sizeof(pendingStation.ssid));
  password.toCharArray(pendingStation.password, sizeof(pendingStation.password));
  if (!storageReady || preferences.putBytes("station", &pendingStation, sizeof(pendingStation)) != sizeof(pendingStation)) {
    server.send(500, "text/plain", "Could not save Wi-Fi settings.");
    return;
  }
  reconnect = true;
  redirectHome();
}

static void connectStation() {
  if (!station.ssid[0] || !prepareRadio(apOn ? WIFI_AP_STA : WIFI_STA)) return;
  WiFi.setAutoReconnect(true);
  WiFi.begin(station.ssid, station.password);
}

static void toggleHotspot() {
  if (apOn) {
    WiFi.softAPdisconnect(true);
    apOn = false;
    if (!station.ssid[0]) WiFi.mode(WIFI_OFF);
    return;
  }
  if (!prepareRadio(station.ssid[0] ? WIFI_AP_STA : WIFI_AP)) return;
  if (WiFi.softAPConfig(hotspotIp, hotspotIp, IPAddress(255, 255, 255, 0))) {
    apOn = WiFi.softAP(hotspot, deviceKey);
  }
}

static void managementTask(void *) {
  WiFi.persistent(false);
  storageReady = preferences.begin("ltt-management", false);
  if (storageReady) {
    if (preferences.isKey(passwordKey)) preferences.getString(passwordKey, deviceKey, sizeof(deviceKey));
    if (strlen(deviceKey) != accessPasswordLength) deviceKey[0] = 0;
    if (preferences.isKey("station") && preferences.getBytesLength("station") == sizeof(station)) {
      preferences.getBytes("station", &station, sizeof(station));
      station.ssid[32] = station.password[63] = 0;
    }
  }
  snprintf(hotspot, sizeof(hotspot), "LAN-Tester-%04X", static_cast<unsigned>(ESP.getEfuseMac() & 0xffff));
  server.on("/", HTTP_GET, page);
  server.on("/ethernet", HTTP_POST, changeEthernet);
  server.on("/wifi", HTTP_POST, changeWifi);
  connectStation();
  bool listening = false;
  uint32_t published = 0;
  while (true) {
    bool command;
    if (xQueueReceive(radioCommands, &command, 0) == pdTRUE) toggleHotspot();
    if (reconnect) {
      station = pendingStation;
      memset(&pendingStation, 0, sizeof(pendingStation));
      WiFi.disconnect(false, false);
      connectStation();
      reconnect = false;
    }
    const bool connected = WiFi.status() == WL_CONNECTED && WiFi.localIP() != IPAddress();
    const bool ready = apOn || connected;
    if (ready != listening) {
      if (ready) server.begin();
      else server.stop();
      listening = ready;
    }
    if (listening) server.handleClient();
    if (millis() - published >= 200) {
      ManagementState state{};
      strlcpy(state.network, station.ssid, sizeof(state.network));
      strlcpy(state.hotspot, hotspot, sizeof(state.hotspot));
      strlcpy(state.key, deviceKey, sizeof(state.key));
      if (connected) strlcpy(state.wifiIp, WiFi.localIP().toString().c_str(), sizeof(state.wifiIp));
      if (apOn) strlcpy(state.apIp, WiFi.softAPIP().toString().c_str(), sizeof(state.apIp));
      state.connected = connected;
      state.apOn = apOn;
      xQueueOverwrite(radioState, &state);
      published = millis();
    }
    vTaskDelay(pdMS_TO_TICKS(10));
  }
}

bool setupManagement() {
  radioCommands = xQueueCreate(1, sizeof(bool));
  radioState = xQueueCreate(1, sizeof(ManagementState));
  ethernetState = xQueueCreate(1, sizeof(EthernetSettings));
  ethernetRequests = xQueueCreate(1, sizeof(EthernetSettings));
  ethernetResults = xQueueCreate(1, sizeof(const char *));
  return radioCommands && radioState && ethernetState && ethernetRequests && ethernetResults &&
         xTaskCreate(managementTask, "management", 8192, nullptr, 1, nullptr) == pdPASS;
}

void toggleSetupHotspot() {
  const bool command = true;
  xQueueOverwrite(radioCommands, &command);
}

bool managementState(ManagementState &state) { return xQueuePeek(radioState, &state, 0) == pdTRUE; }
void publishEthernet(const EthernetSettings &state) { xQueueOverwrite(ethernetState, &state); }
bool readEthernetRequest(EthernetSettings &request) { return xQueueReceive(ethernetRequests, &request, 0) == pdTRUE; }
void completeEthernetRequest(const char *error) { xQueueOverwrite(ethernetResults, &error); }
