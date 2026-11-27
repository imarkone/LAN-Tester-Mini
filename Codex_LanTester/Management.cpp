#include "Management.h"
#include <Arduino.h>
#include <Preferences.h>
#include <WebServer.h>
#include <WiFi.h>
#include <esp_heap_caps.h>
#include <esp_random.h>

static QueueHandle_t diagnosticRequests, diagnosticResults;
static QueueHandle_t radioCommands, radioState, ethernetState, ethernetRequests, ethernetResults, diagnostics;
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
  const IPAddress local = server.client().localIP();
  const IPAddress stationIp = WiFi.localIP();
  if (local != IPAddress(127, 0, 0, 1) && !(apOn && local == hotspotIp) &&
      !(WiFi.status() == WL_CONNECTED && stationIp != IPAddress() && local == stationIp)) {
    server.send(403, "text/plain", "Use the Wi-Fi management address.");
    return false;
  }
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

static const char pageStart[] PROGMEM =
  "<!doctype html><html lang='en'><meta charset='utf-8'>"
  "<meta name='viewport' content='width=device-width,initial-scale=1'>"
  "<title>LAN Tester Mini</title><style>"
  "body{font:17px system-ui;background:#101820;color:#f1f5f9;max-width:37rem;margin:1rem auto;padding:0 1rem}"
  "nav{display:flex;gap:.5rem;margin-bottom:1rem}nav a,button{border:0;border-radius:.45rem;padding:.55rem .8rem;"
  "color:#f1f5f9;background:#25384b;text-decoration:none}nav a{border-inline-end:3px solid #ffa545}"
  "button{background:#235ba8}fieldset{border:1px solid #25384b;border-radius:.45rem;padding:1rem;margin:1rem 0}"
  "label{display:block;margin:.6rem 0}input,select,button{font:inherit}"
  "input,select{display:block;max-width:100%;padding:.35rem;box-sizing:border-box}"
  "table{width:100%;border-collapse:collapse;text-align:left}th,td{padding:.5rem .25rem;border-bottom:1px solid #25384b}"
  "small{color:#b5c6d6}</style><h1>LAN Tester Mini</h1>"
  "<nav><a href='/'>IP / VLAN</a><a href='/results'>ARP / PING / INFO</a></nav>";

static const char livePage[] PROGMEM = R"HTML(
<script>
(async function refresh() {
  const region = document.getElementById('live');
  try {
    if (!region.contains(document.activeElement)) {
      const response = await fetch(location.pathname + '?live=1', {cache:'no-store'});
      if (response.ok && !region.contains(document.activeElement)) {
        const html = await response.text();
        if (!region.contains(document.activeElement) && region.dataset.last !== html) {
          region.innerHTML = html;
          region.dataset.last = html;
        }
      }
    }
  } catch (_) {}
  setTimeout(refresh, 1250);
})();
</script></html>)HTML";

static String activeEthernet(const EthernetSettings &net) {
  if (net.assigned) {
    return "<p>Active Ethernet IP: " + formatIp(net.active.ip) + " &middot; Mask: " +
           formatIp(net.active.mask) + " &middot; GW: " + formatIp(net.active.gateway) + "</p>";
  }
  const char *status = net.status && net.status[0] ? net.status : net.link ? "Waiting for IP" : "Waiting for link";
  return "<p>Ethernet: " + String(status) + "</p>";
}

static void page() {
  if (!authorized()) return;
  EthernetSettings net{};
  xQueuePeek(ethernetState, &net, 0);
  if (server.arg("live") == "1") {
    server.send(200, "text/html; charset=utf-8", activeEthernet(net));
    return;
  }
  String html = FPSTR(pageStart);
  html += F("<main id='live'>");
  html += activeEthernet(net);
  html += F("</main><form method='post' action='/ethernet'><fieldset><legend>W5500 Ethernet</legend>"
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
  html += F("<label>VLAN <select name='tagged'><option value='0'");
  if (!net.vlan) html += F(" selected");
  html += F(">Untagged</option><option value='1'");
  if (net.vlan) html += F(" selected");
  html += F(">Tagged</option></select></label>");
  html += "<label>VLAN ID <input type='number' name='vid' min='1' max='4094' value='" +
          String(net.vlan ? net.vlan : 1) + "'></label>";
  html += F("<button>Save &amp; Apply</button></fieldset></form>");
  if (viaHotspot()) {
    html += F("<form method='post' action='/wifi'><fieldset><legend>Management Wi-Fi</legend>"
              "<input type='hidden' name='csrf' value='");
    html += csrf;
    html += F("'><label>SSID <input name='ssid' maxlength='32' required></label>"
              "<label>Password <input name='password' type='password' maxlength='63'></label>"
              "<button>Save &amp; Connect</button></fieldset></form>");
  }
  html += FPSTR(livePage);
  server.send(200, "text/html; charset=utf-8", html);
}

static String diagnosticForm(const char *action, const char *caption, const String &ip = "", bool editable = false) {
  String form = F("<form method='post' action='/diagnostics'><input type='hidden' name='csrf' value='");
  form += csrf;
  form += "'><input type='hidden' name='action' value='" + String(action) + "'>";
  if (editable) form += "<input name='ip' aria-label='Ping target' maxlength='15' required value='" + ip + "'>";
  else if (ip.length()) form += "<input type='hidden' name='ip' value='" + ip + "'>";
  return form + "<button>" + caption + "</button></form>";
}

static void changeDiagnostic() {
  if (!postAuthorized()) return;
  const String action = server.arg("action");
  DiagnosticRequest request{};
  if (action == "ping") request.action = DiagnosticAction::Ping;
  else if (action == "arp") request.action = DiagnosticAction::Arp;
  else if (action == "ports") request.action = DiagnosticAction::Ports;
  else if (action == "cancel") request.action = DiagnosticAction::Cancel;
  else {
    server.send(400, "text/plain", "Unknown diagnostic.");
    return;
  }
  if ((request.action == DiagnosticAction::Ping || request.action == DiagnosticAction::Ports) &&
      (!parseIPv4(server.arg("ip"), request.ip) || !request.ip[0] || request.ip[0] == 127 || request.ip[0] >= 224)) {
    server.send(400, "text/plain", "Enter a valid IPv4 target.");
    return;
  }
  xQueueReset(diagnosticResults);
  if (xQueueSend(diagnosticRequests, &request, 0) != pdTRUE) {
    server.send(409, "text/plain", "A diagnostic request is pending.");
    return;
  }
  const char *error = nullptr;
  if (xQueueReceive(diagnosticResults, &error, pdMS_TO_TICKS(4000)) != pdTRUE) {
    server.send(503, "text/plain", "Diagnostic response timed out.");
  } else if (error) {
    server.send(409, "text/plain", error);
  } else {
    server.sendHeader("Location", "/results");
    server.send(303, "text/plain", "");
  }
}

static void resultsPage() {
  if (!authorized()) return;
  static DiagnosticSnapshot data;
  xQueuePeek(diagnostics, &data, 0);
  server.setContentLength(CONTENT_LENGTH_UNKNOWN);
  server.send(200, "text/html; charset=utf-8", "");
  const bool fragment = server.arg("live") == "1";
  if (!fragment) {
    server.sendContent_P(pageStart);
    server.sendContent(F("<main id='live'>"));
  }
  String section = F("<h2>PING</h2><p>Target ");
  section += formatIp(data.target);
  section += data.pingRunning ? F(" &middot; Running") : F(" &middot; Stopped");
  section += "<br>OK " + String(data.ping.replies) + " &middot; Lost " + String(data.ping.lost);
  section += "<br>Elapsed: " + String(data.ping.elapsedMs / 1000) + " s";
  if (data.ping.hasResult) {
    section += data.ping.timeout ? String(F("<br>Last: Timeout")) :
                                   "<br>Last: " + String(data.ping.lastMs) + " ms";
  }
  section += F("</p>");
  if (data.pingRunning || data.discovery.scanning || data.showPorts) section += diagnosticForm("cancel", "CANCEL");
  if (!data.pingRunning && !data.discovery.scanning && !data.portsRunning) {
    section += diagnosticForm("ping", "START PING", formatIp(data.target), true);
    section += diagnosticForm("arp", "START ARP");
  }
  if (data.showPorts) {
    static const char *states[] = {"PENDING", "TESTING", "OPEN", "CLOSED", "TIMEOUT", "ERROR"};
    section += "<h2>TCP ports</h2><p>" + formatIp(data.portTarget);
    if (data.portHostname[0]) section += "<br>DNS name: " + String(data.portHostname);
    section += F("</p><ul>");
    for (uint8_t i = 0; i < servicePortCount; ++i) {
      section += "<li>" + String(servicePorts[i]) + " " + states[static_cast<uint8_t>(data.ports[i])] + "</li>";
    }
    section += F("</ul>");
  }
  section += F("<h2>INFO</h2><p>Firmware ");
  section += firmwareVersion;
  section += F("<br>");
  if (WiFi.status() == WL_CONNECTED) {
    section += "Wi-Fi: UP &middot; " + String(WiFi.RSSI()) + " dBm &middot; Channel " + String(WiFi.channel()) + "<br>";
  } else section += F("Wi-Fi station: Down<br>");
  section += "Battery: " + (isfinite(data.battery) ? String(data.battery, 2) + " V" : String("Unavailable"));
  section += "<br>Ambient: " + (isfinite(data.ambient) ? String(data.ambient, 1) + " C" : String("Unavailable"));
  section += F("</p><h2>ARP</h2><p>");
  if (data.discovery.scanning) {
    section += "Scanning " + String(data.discovery.sent) + "/" + String(data.discovery.total) + " &middot; ";
  }
  section += String(data.discovery.count) + (data.discovery.listFull ? "+" : "") + " found";
  section += F("</p><table><thead><tr><th>IP</th><th>MAC</th><th>TCP</th></tr></thead><tbody>");
  server.sendContent(section);
  for (uint16_t i = 0; i < data.discovery.count; ++i) {
    const auto &entry = data.arp[i];
    const auto &m = entry.mac;
    char row[100];
    snprintf(row, sizeof(row), "<tr><td>%s</td><td>%02X:%02X:%02X:%02X:%02X:%02X</td><td>",
             formatIp(entry.ip).c_str(), m[0], m[1], m[2], m[3], m[4], m[5]);
    server.sendContent(row);
    if (!data.pingRunning && !data.portsRunning) server.sendContent(diagnosticForm("ports", "CHECK PORTS", formatIp(entry.ip)));
    server.sendContent(F("</td></tr>"));
  }
  server.sendContent(F("</tbody></table>"));
  if (!fragment) {
    server.sendContent(F("</main><p><a href='/results'>Refresh</a></p>"));
    server.sendContent_P(livePage);
  }
  server.sendContent("");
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
  if (server.hasArg("tagged")) {
    const String tagged = server.arg("tagged"), vid = server.arg("vid");
    if (tagged == "1" && vid.length() <= 4 && vid.length() &&
        strspn(vid.c_str(), "0123456789") == vid.length() &&
        vid.toInt() >= 1 && vid.toInt() <= 4094) {
      request.vlan = vid.toInt();
    } else if (tagged != "0") {
      server.send(400, "text/plain", "Tagged VLAN ID must be between 1 and 4094.");
      return;
    }
  } else {
    EthernetSettings saved{};
    xQueuePeek(ethernetState, &saved, 0);
    request.vlan = saved.vlan;
  }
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
  server.on("/results", HTTP_GET, resultsPage);
  server.on("/diagnostics", HTTP_POST, changeDiagnostic);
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
      if (connected) {
        strlcpy(state.network, WiFi.SSID().c_str(), sizeof(state.network));
        state.rssi = WiFi.RSSI();
        state.channel = WiFi.channel();
      }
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
  diagnostics = xQueueCreate(1, sizeof(DiagnosticSnapshot));
  diagnosticRequests = xQueueCreate(1, sizeof(DiagnosticRequest));
  diagnosticResults = xQueueCreate(1, sizeof(const char *));
  return diagnosticRequests && diagnosticResults && radioCommands && radioState && ethernetState && ethernetRequests && ethernetResults && diagnostics &&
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
void publishDiagnostics(const DiagnosticSnapshot &snapshot) { xQueueOverwrite(diagnostics, &snapshot); }

bool readDiagnosticRequest(DiagnosticRequest &request) { return xQueueReceive(diagnosticRequests, &request, 0) == pdTRUE; }
void completeDiagnosticRequest(const char *error) { xQueueOverwrite(diagnosticResults, &error); }