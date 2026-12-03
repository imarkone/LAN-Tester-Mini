#include "Management.h"
#include <SD.h>
#include <Arduino.h>
#include <Preferences.h>
#include <WebServer.h>
#include <WiFi.h>
#include <esp_heap_caps.h>
#include <esp_memory_utils.h>
#include <esp_random.h>
#include <lwip/sockets.h>
#include <errno.h>
#include <new>

static QueueHandle_t diagnosticRequests, diagnosticResults;
static QueueHandle_t wifiScans, wifiSaves, wifiSaveResults;
static QueueHandle_t wifiEnableRequests, passwordResetRequests, radioPauseRequests, radioCommands, radioState, ethernetState, ethernetRequests, ethernetResults, diagnostics;
static StaticQueue_t diagnosticsControl;
// HTTP handlers run serially in the management task and share this read buffer.
static DiagnosticSnapshot *webDiagnostics;
static const char realm[] = "LAN Tester Mini";
static const IPAddress hotspotIp{10, 10, 34, 1};
class ManagementServer : public WebServer {
 public:
  using WebServer::WebServer;
  bool listening() { return static_cast<bool>(_server); }
  bool authenticateCurrent(const char *user, const char *password) {
    return millis() - challengeAt < 600000UL && authenticate(user, password);
  }
  void challenge(const char *name) {
    if (!_snonce.length() || millis() - challengeAt >= 600000UL) {
      challengeAt = millis();
      requestAuthentication(DIGEST_AUTH, name);
      return;
    }
    // Keep an outstanding challenge usable when a second browser tab asks for one.
    sendHeader("WWW-Authenticate", "Digest realm=\"" + _srealm + "\", qop=\"auth\", nonce=\"" +
               _snonce + "\", opaque=\"" + _sopaque + "\"");
    send(401, "text/plain", "");
  }
  void resetChallenge() { _snonce = ""; }
  void handleClient() override {
    // A speculative connection must not keep the single-client server busy.
    if (_currentStatus == HC_WAIT_READ && millis() - _statusChange >= 1500 && !_currentClient.available()) {
      _currentClient.stop();
    }
    responseStarted = 0;
    WebServer::handleClient();
  }

 protected:
  size_t _currentClientWrite(const char *data, size_t length) override {
    if (!length || _currentClient.fd() < 0) return 0;
    if (!responseStarted) responseStarted = millis();
    size_t written = 0;
    while (written < length && millis() - responseStarted < 3000) {
      const int count = ::send(_currentClient.fd(), data + written, length - written, MSG_DONTWAIT);
      if (count > 0) written += count;
      else if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == ENOMEM || errno == ENOBUFS)) delay(5);
      else break;
    }
    if (written != length) _currentClient.stop();
    return written;
  }
  size_t _currentClientWrite_P(PGM_P data, size_t length) override { return _currentClientWrite(data, length); }

 private:
  uint32_t challengeAt = 0, responseStarted = 0;
};
static ManagementServer server(80);
static Preferences preferences;
static bool storageReady, apOn;
static char deviceKey[accessPasswordLength + 1], csrf[25], hotspot[24];
static constexpr char passwordKey[] = "access-key-v3";

struct Credentials {
  char ssid[33], password[64];
};
enum class RadioCommand : uint8_t { ToggleHotspot, ScanWifi };
struct WifiSaveRequest {
  Credentials value;
  uint32_t request;
  bool connectSaved;
};
static constexpr char profilesKey[] = "wifi-profiles";
static Credentials profiles[wifiCapacity];
static int8_t connectingProfile = -1;
static uint8_t nextProfile;
static uint32_t wifiAttemptAt;
static uint32_t wifiAssociatedAt;
static bool restartStation, stationWasConnected, stationStarting;
static bool roamScanning;
static uint32_t roamCheckedAt;
static char roamSsid[33];
static uint8_t roamBssid[6], roamChannel;
static WifiScan wifiScan;
static uint32_t wifiScanQueuedAt;
struct VisibleNetwork {
  char ssid[33];
  int32_t rssi;
  bool secured;
};
static VisibleNetwork visibleNetworks[wifiScanCapacity];
static uint8_t visibleCount;

static uint8_t savedWifiCount() {
  uint8_t count = 0;
  for (const auto &profile : profiles) if (profile.ssid[0]) ++count;
  return count;
}

static bool storeWifiProfile(uint8_t slot, const Credentials &value) {
  const Credentials previous = profiles[slot];
  profiles[slot] = value;
  if (storageReady && preferences.putBytes(profilesKey, profiles, sizeof(profiles)) == sizeof(profiles)) return true;
  profiles[slot] = previous;
  return false;
}

static const char *saveWifi(const Credentials &value, bool connect) {
  const size_t length = strlen(value.password);
  if (!value.ssid[0] || (length && length < 8)) return "Password must be 8–63 characters";
  int8_t slot = -1;
  for (uint8_t i = 0; i < wifiCapacity; ++i) {
    if (!strcmp(value.ssid, profiles[i].ssid)) {
      slot = i;
      break;
    }
    if (slot < 0 && !profiles[i].ssid[0]) slot = i;
  }
  if (slot < 0) return "Wi-Fi list full. Forget a network on the web.";
  if (!storeWifiProfile(slot, value)) return "Could not save Wi-Fi settings";
  if (connect || WiFi.status() != WL_CONNECTED || connectingProfile == slot) {
    nextProfile = slot;
    restartStation = true;
  }
  return nullptr;
}

static bool connectedToWifi(const char *ssid) {
  return WiFi.status() == WL_CONNECTED && WiFi.localIP() != IPAddress() && WiFi.SSID() == ssid;
}

static const char *connectSavedWifi(const char *ssid) {
  for (uint8_t slot = 0; slot < wifiCapacity; ++slot) {
    if (!profiles[slot].ssid[0] || strcmp(ssid, profiles[slot].ssid)) continue;
    if (!connectedToWifi(ssid)) {
      nextProfile = slot;
      restartStation = true;
    }
    return nullptr;
  }
  return "Wi-Fi profile no longer saved";
}

static void generateCsrfToken(char *buffer) {
  uint32_t random[3];
  esp_fill_random(random, sizeof(random));
  snprintf(buffer, 25, "%08lx%08lx%08lx", static_cast<unsigned long>(random[0]),
           static_cast<unsigned long>(random[1]), static_cast<unsigned long>(random[2]));
}

static void generatePassword() {
  static constexpr char words[][9] = {
    "airplane", "mountain", "keyboard", "sunshine", "elephant", "seahorse", "notebook", "campfire",
    "painting", "baseball", "raincoat", "driveway", "landmark", "sailboat", "lemonade", "squirrel"
  };
  const char *word = words[esp_random() % (sizeof(words) / sizeof(words[0]))];
  for (uint8_t i = 0; i < 8; ++i) {
    const char letter = word[i];
    deviceKey[i] = letter == 'a' ? '@' : letter == 'e' ? '3' : letter == 'i' ? '1' : letter;
  }
  const unsigned number = 1000 + esp_random() % 9000;
  snprintf(deviceKey + 8, sizeof(deviceKey) - 8, "%u*", number);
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
  if (deviceKey[0] && server.authenticateCurrent(webUsername, deviceKey)) return true;
  server.challenge(realm);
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

static String htmlText(const char *text) {
  String escaped(text);
  escaped.replace("&", "&amp;");
  escaped.replace("<", "&lt;");
  escaped.replace(">", "&gt;");
  escaped.replace("'", "&#39;");
  escaped.replace("\"", "&quot;");
  return escaped;
}

static const char pageStart[] PROGMEM =
  "<!doctype html><html lang='en'><meta charset='utf-8'>"
  "<meta name='viewport' content='width=device-width,initial-scale=1'>"
  "<title>LAN Tester Mini</title><link rel='icon' href='data:,'><style>"
  "*{box-sizing:border-box}body{font:17px system-ui;background:#101820;color:#f1f5f9;"
  "max-width:52rem;margin:1rem auto;padding:0 clamp(.75rem,4vw,2rem);overflow-wrap:anywhere}"
  "nav,.wifi-actions{display:grid;grid-template-columns:repeat(auto-fit,minmax(min(100%,8.5rem),1fr));"
  "gap:.5rem;margin-bottom:1rem}"
  "nav a,button{display:inline-flex;align-items:center;justify-content:center;text-align:center;"
  "min-height:44px;border:0;border-radius:.45rem;padding:.55rem .8rem;color:#f1f5f9;background:#25384b;text-decoration:none}"
  "nav a{border-inline-end:3px solid #ffa545}button{background:#235ba8;cursor:pointer}"
  ".wifi-actions{margin:0}.wifi-actions button:last-child{background:#25384b}"
  ".wifi-scan button,.wifi-save button{width:100%}"
  "details summary{padding:.75rem 0;cursor:pointer}"
  "fieldset{min-inline-size:0;border:1px solid #25384b;border-radius:.45rem;padding:1rem;margin:1rem 0}"
  "label{display:block;margin:.6rem 0}input,select,button{font:inherit}"
  "input,select{display:block;width:100%;min-height:44px;padding:.45rem .6rem}"
  "table{width:100%;border-collapse:collapse;text-align:left}th,td{padding:.5rem .25rem;border-bottom:1px solid #25384b}"
  "small{color:#b5c6d6}</style><h1>LAN Tester Mini</h1>"
  "<nav><a href='/'>IP / VLAN</a><a href='/switch'>SWITCH</a><a href='/results'>PING / ARP</a><a href='/dns'>DNS</a><a href='/trace'>TRACE</a><a href='/wifi'>WI-FI</a><a href='/info'>INFO</a></nav>";

static const char livePage[] PROGMEM = R"HTML(
<script>
(() => {
  const region = document.getElementById('live');
  const delay = Number(region.dataset.refresh) || 1250;
  const needsRefresh = () => !region.hasAttribute('data-until-ready') || region.querySelector('[data-waiting]');
  let timer, pending, active = true, generation = 0;
  async function refresh() {
    if (!active || !needsRefresh()) return;
    const started = generation;
    if (!document.hidden && !region.contains(document.activeElement)) {
      const request = pending = new AbortController();
      const deadline = setTimeout(() => request.abort(), 4500);
      try {
        const response = await fetch(location.pathname + '?live=1', {cache:'no-store', signal:request.signal});
        if (response.ok && active && !region.contains(document.activeElement)) {
          const html = await response.text();
          if (active && started === generation && !region.contains(document.activeElement) && region.dataset.last !== html) {
            region.innerHTML = html;
            region.dataset.last = html;
          }
        }
      } catch (_) {
      } finally {
        clearTimeout(deadline);
        if (pending === request) pending = null;
      }
    }
    if (active && started === generation && needsRefresh()) timer = setTimeout(refresh, delay);
  }
  function stopRefresh() {
    active = false;
    ++generation;
    clearTimeout(timer);
    if (pending) pending.abort();
  }
  // Stop before opening another request, rather than waiting for its page to load.
  document.querySelector('nav').addEventListener('click', event => {
    if (event.button === 0 && !event.ctrlKey && !event.metaKey && !event.shiftKey && !event.altKey &&
        event.target.closest('a')) stopRefresh();
  });
  document.addEventListener('submit', stopRefresh);
  addEventListener('pagehide', stopRefresh);
  addEventListener('pageshow', event => {
    if (event.persisted) {
      active = true;
      timer = setTimeout(refresh, delay);
    }
  });
  timer = setTimeout(refresh, delay);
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
  html += FPSTR(livePage);
  server.send(200, "text/html; charset=utf-8", html);
}

static String diagnosticForm(const char *action, const char *caption, const String &ip = "", bool editable = false) {
  String form = F("<form method='post' action='/diagnostics'><input type='hidden' name='csrf' value='");
  form += csrf;
  form += "'><input type='hidden' name='action' value='" + String(action) + "'>";
  if (editable) form += "<input name='ip' aria-label='IPv4 target' maxlength='15' required value='" + ip + "'>";
  else if (ip.length()) form += "<input type='hidden' name='ip' value='" + ip + "'>";
  return form + "<button>" + caption + "</button></form>";
}

static void changeDiagnostic() {
  if (!postAuthorized()) return;
  const String action = server.arg("action");
  DiagnosticRequest request{};
  if (action == "ping") request.action = DiagnosticAction::Ping;
  else if (action == "arp") request.action = DiagnosticAction::Arp;
  else if (action == "stop-arp") request.action = DiagnosticAction::StopArp;
  else if (action == "ports") request.action = DiagnosticAction::Ports;
  else if (action == "cancel") request.action = DiagnosticAction::Cancel;
  else if (action == "detect-switch") request.action = DiagnosticAction::DetectSwitch;
  else if (action == "stop-switch") request.action = DiagnosticAction::StopSwitch;
  else if (action == "dns-forward") request.action = DiagnosticAction::DnsForward;
  else if (action == "dns-reverse") request.action = DiagnosticAction::DnsReverse;
  else if (action == "trace") request.action = DiagnosticAction::Trace;
  else if (action == "stop-trace") request.action = DiagnosticAction::StopTrace;
  else {
    server.send(400, "text/plain", "Unknown diagnostic.");
    return;
  }
  const bool dnsAction = request.action == DiagnosticAction::DnsForward || request.action == DiagnosticAction::DnsReverse;
  if (dnsAction) {
    const String target = server.arg("dns-target");
    if (target.length() >= sizeof(request.dnsTarget) ||
        !validDnsTarget(request.action == DiagnosticAction::DnsReverse, target.c_str())) {
      server.send(400, "text/plain", "Enter a valid hostname or IPv4 address for the selected direction.");
      return;
    }
    strlcpy(request.dnsTarget, target.c_str(), sizeof(request.dnsTarget));
  }
  if ((request.action == DiagnosticAction::Ping || request.action == DiagnosticAction::Ports ||
       request.action == DiagnosticAction::Trace) &&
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
    const char *page = "/results";
    if (dnsAction) page = "/dns";
    if (request.action == DiagnosticAction::DetectSwitch || request.action == DiagnosticAction::StopSwitch) page = "/switch";
    if (request.action == DiagnosticAction::Trace || request.action == DiagnosticAction::StopTrace) page = "/trace";
    server.sendHeader("Location", page);
    server.send(303, "text/plain", "");
  }
}

static void batteryLogPage() {
  if (!authorized()) return;
  File log = SD.open("/battery-test.csv", FILE_READ);
  if (!log) {
    server.send(404, "text/plain", "No battery test log on SD.");
    return;
  }
  server.sendHeader("Content-Disposition", "attachment; filename=battery-test.csv");
  server.streamFile(log, "text/csv");
}

static void batteryPage() {
  if (!authorized()) return;
  auto &data = *webDiagnostics;
  if (xQueuePeek(diagnostics, &data, 0) != pdTRUE || !data.batterySampleMs) {
    server.send(503, "application/json", "{\"error\":\"Waiting for battery sample\"}");
    return;
  }
  String json = "{\"uptime_ms\":" + String(data.batterySampleMs) + ",\"voltage_v\":";
  json += isfinite(data.battery) ? String(data.battery, 3) : String("null");
  json += ",\"estimated_percent\":";
  json += data.batteryPercent >= 0 ? String(data.batteryPercent) : String("null");
  json += ",\"wifi_rssi_dbm\":";
  json += WiFi.status() == WL_CONNECTED ? String(WiFi.RSSI()) : String("null");
  server.send(200, "application/json", json + "}");
}

static void tracePage() {
  if (!authorized()) return;
  auto &data = *webDiagnostics;
  xQueuePeek(diagnostics, &data, 0);
  const auto &trace = data.trace;
  String result = F("<p>");
  if (trace.state != TraceState::Idle) result += formatIp(trace.target) + " &middot; ";
  result += traceStatus(trace.state);
  result += F("</p>");
  if (trace.state == TraceState::Running) result += diagnosticForm("stop-trace", "STOP");
  if (trace.count) {
    result += F("<table><thead><tr><th>Hop</th><th>IP</th><th>Response</th></tr></thead><tbody>");
    for (uint8_t i = 0; i < trace.count; ++i) {
      const auto &hop = trace.hops[i];
      result += "<tr><td>" + String(i + 1) + "</td><td>";
      result += hop.timeout ? String("&mdash;</td><td>Timeout") :
                formatIp(hop.ip) + "</td><td>" + String(hop.ms) + " ms";
      result += F("</td></tr>");
    }
    result += F("</tbody></table>");
  }
  if (server.arg("live") == "1") {
    server.send(200, "text/html; charset=utf-8", result);
    return;
  }
  String html = FPSTR(pageStart);
  html += F("<h2>Traceroute</h2>");
  html += diagnosticForm("trace", "START TRACE", formatIp(data.target), true);
  html += F("<main id='live'>");
  html += result;
  html += F("</main>");
  html += FPSTR(livePage);
  server.send(200, "text/html; charset=utf-8", html);
}

static void dnsPage() {
  if (!authorized()) return;
  auto &data = *webDiagnostics;
  xQueuePeek(diagnostics, &data, 0);
  const auto &dns = data.dns;
  String result = F("<p>");
  result += dnsStatus(dns.state);
  if (dns.state != DnsState::Idle) {
    result += "<br>Query: " + String(dns.target);
  }
  const uint8_t *resolver = dns.state == DnsState::Idle ? data.dnsResolver : dns.resolver;
  result += "<br>DNS server (Ethernet): " + (resolver[0] ? formatIp(resolver) : String("Unavailable"));
  if (dns.state == DnsState::Answer) {
    if (dns.name[0]) result += "<br>" + String(dns.name);
    for (uint8_t i = 0; i < dns.addressCount; ++i) result += "<br>" + formatIp(dns.addresses[i]);
  }
  result += F("</p>");
  if (server.arg("live") == "1") {
    server.send(200, "text/html; charset=utf-8", result);
    return;
  }
  String html = FPSTR(pageStart);
  html += F("<h2>DNS Lookup</h2><form method='post' action='/diagnostics'>"
            "<input type='hidden' name='csrf' value='");
  html += csrf;
  html += F("'><label>Direction <select name='action'><option value='dns-forward'>Name to IPv4</option>"
            "<option value='dns-reverse'>IPv4 to name</option></select></label>"
            "<label>Hostname or IPv4 <input name='dns-target' maxlength='253' required></label>"
            "<button>LOOKUP</button></form><main id='live'>");
  html += result;
  html += F("</main>");
  html += FPSTR(livePage);
  server.send(200, "text/html; charset=utf-8", html);
}

static void switchPage() {
  if (!authorized()) return;
  auto &data = *webDiagnostics;
  xQueuePeek(diagnostics, &data, 0);
  String section = data.switchListening ? F("<p data-waiting>Link ") : F("<p>Link ");
  if (data.link) {
    section += data.speed100 ? "UP 100M " : "UP 10M ";
    section += data.fullDuplex ? "Full" : "Half";
  } else section += "DOWN";
  section += data.vlan ? " &middot; Tagged VLAN " + String(data.vlan) : String(" &middot; Untagged");
  section += F("<br>LLDP: ");
  section += data.neighborStatus ? data.neighborStatus : "Starting";
  section += F("</p>");
  if (data.neighbor.valid) {
    section += F("<p>");
    auto appendValue = [&section](const char *label, const char *value) {
      String escaped(value);
      escaped.replace("&", "&amp;");
      escaped.replace("<", "&lt;");
      escaped.replace(">", "&gt;");
      section += label;
      section += escaped;
      section += F("<br>");
    };
    appendValue("Switch: ", data.neighbor.name[0] ? data.neighbor.name : "Name not advertised");
    appendValue("Port ID: ", data.neighbor.portId);
    if (data.neighbor.portDescription[0]) appendValue("Port description: ", data.neighbor.portDescription);
    if (data.neighbor.managementIp[0]) section += "Management IP: " + formatIp(data.neighbor.managementIp) + "<br>";
    if (data.neighbor.pvid) section += "PVID: " + String(data.neighbor.pvid);
    section += F("</p>");
  }
  section += data.switchListening ? diagnosticForm("stop-switch", "STOP") : diagnosticForm("detect-switch", "DETECT");
  if (server.arg("live") == "1") {
    server.send(200, "text/html; charset=utf-8", section);
    return;
  }
  String html = FPSTR(pageStart);
  html += F("<h2>SWITCH</h2><main id='live' data-refresh='1750' data-until-ready>");
  html += section;
  html += F("</main>");
  html += FPSTR(livePage);
  server.send(200, "text/html; charset=utf-8", html);
}

static void resultsPage() {
  if (!authorized()) return;
  auto &data = *webDiagnostics;
  xQueuePeek(diagnostics, &data, 0);
  server.setContentLength(CONTENT_LENGTH_UNKNOWN);
  server.send(200, "text/html; charset=utf-8", "");
  const bool fragment = server.arg("live") == "1";
  if (!fragment) {
    server.sendContent_P(pageStart);
    server.sendContent(F("<main id='live'>"));
  }
  String section = F("<h2>PING</h2><p><a href='/trace'>TRACE</a></p><p>Target ");
  section += formatIp(data.target);
  section += data.pingRunning ? F(" &middot; Running") : F(" &middot; Stopped");
  section += "<br>OK " + String(data.ping.replies) + " &middot; Lost " + String(data.ping.lost);
  section += "<br>Elapsed: " + String(data.ping.elapsedMs / 1000) + " s";
  if (data.ping.hasResult) {
    section += data.ping.timeout ? String(F("<br>Last: Timeout")) :
                                   "<br>Last: " + String(data.ping.lastMs) + " ms";
  }
  section += F("</p>");
  if (data.pingRunning || data.showPorts) section += diagnosticForm("cancel", "CANCEL");
  if (!data.pingRunning && !data.discovery.scanning && !data.portsRunning) {
    section += diagnosticForm("ping", "START PING", formatIp(data.target), true);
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
  section += F("<h2>ARP</h2><p>");
  if (data.discovery.scanning) {
    section += "Scanning " + String(data.discovery.sent) + "/" + String(data.discovery.total) + " &middot; ";
  }
  section += String(data.discovery.count) + (data.discovery.listFull ? "+" : "") + " found";
  section += F("</p>");
  if (data.discovery.scanning) section += diagnosticForm("stop-arp", "STOP ARP");
  else if (!data.pingRunning && !data.portsRunning) section += diagnosticForm("arp", "START ARP");
  section += F("<table><thead><tr><th>IP</th><th>MAC</th><th>TCP</th></tr></thead><tbody>");
  server.sendContent(section);
  for (uint16_t i = 0; i < data.discovery.count; ++i) {
    const auto &entry = data.arp[i];
    const auto &m = entry.mac;
    char row[100];
    snprintf(row, sizeof(row), "<tr><td>%s</td><td>%02X:%02X:%02X:%02X:%02X:%02X</td><td>",
             formatIp(entry.ip).c_str(), m[0], m[1], m[2], m[3], m[4], m[5]);
    server.sendContent(row);
    if (!data.pingRunning && !data.portsRunning && !data.discovery.scanning) {
      server.sendContent(diagnosticForm("ports", "CHECK PORTS", formatIp(entry.ip)));
    }
    server.sendContent(F("</td></tr>"));
  }
  server.sendContent(F("</tbody></table>"));
  if (!fragment) {
    server.sendContent(F("</main><p><a href='/results'>Refresh</a></p>"));
    server.sendContent_P(livePage);
  }
  server.sendContent("");
}

static void infoPage() {
  if (!authorized()) return;
  auto &data = *webDiagnostics;
  xQueuePeek(diagnostics, &data, 0);
  String section = F("<h2>INFO</h2><p>CPU: ");
  section += data.system.cpuPercent >= 0 ? String(int(data.system.cpuPercent)) + "%" : String("Measuring");
  section += "<br>Free internal RAM: " + String(data.system.ramFree / 1024) + " KiB";
  section += " (min " + String(data.system.ramMin / 1024) + " KiB)";
  section += "<br>Free PSRAM: " + String(data.system.psramFree / 1024) + " KiB";
  section += F("<br>Firmware ");
  section += firmwareVersion;
  section += F("<br>");
  if (WiFi.status() == WL_CONNECTED) {
    section += "Wi-Fi: UP &middot; " + String(wifiBand(WiFi.channel())) + " &middot; " + String(WiFi.RSSI()) + " dBm &middot; Channel " + String(WiFi.channel()) + "<br>";
  } else section += F("Wi-Fi station: Down<br>");
  section += "Battery: " + (isfinite(data.battery) ? String(data.battery, 2) + " V" : String("Unavailable"));
  section += F("<br><a href='/battery-test.csv'>Download battery test CSV</a>");
  section += "<br>Internal temp: " + (isfinite(data.ambient) ? String(data.ambient, 1) + " C" : String("Unavailable"));
  section += "<br>Internal humidity: " + (isfinite(data.humidity) ? String(data.humidity, 1) + " % RH" : String("Unavailable"));
  section += "<br>External temp (est.): " + (isfinite(data.ambient) ? String(data.ambient + externalTemperatureOffset, 1) + " C" : String("Unavailable"));
  section += F("</p>");
  if (server.arg("live") == "1") {
    server.send(200, "text/html; charset=utf-8", section);
    return;
  }
  String html = FPSTR(pageStart);
  html += F("<main id='live' data-refresh='3500'>");
  html += section;
  html += F("</main>");
  html += FPSTR(livePage);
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

static void wifiPage() {
  if (!authorized()) return;
  String status = F("<p>");
  if (WiFi.status() == WL_CONNECTED && WiFi.localIP() != IPAddress()) {
    status += "Connected to " + htmlText(WiFi.SSID().c_str()) + " &middot; " + WiFi.localIP().toString();
  } else status += F("Station disconnected");
  status += " &middot; " + String(savedWifiCount()) + "/" + String(wifiCapacity) + " saved</p>";
  if (wifiScan == WifiScan::Queued || wifiScan == WifiScan::Running) {
    status += F("<p data-waiting>Scanning for Wi-Fi networks...</p>");
  } else if (wifiScan == WifiScan::Failed) {
    status += F("<p>Scan unavailable. Try again or enter the SSID.</p>");
  } else if (wifiScan == WifiScan::Done && !visibleCount) {
    status += F("<p>No visible networks found.</p>");
  } else if (wifiScan == WifiScan::Done) {
    status += F("<label>Available networks <select aria-label='Available networks' "
                "onchange=\"if(this.value)document.getElementById('wifi-ssid').value=this.value\">"
                "<option value=''>Choose a network</option>");
    for (uint8_t i = 0; i < visibleCount; ++i) {
      const auto &network = visibleNetworks[i];
      const String name = htmlText(network.ssid);
      status += "<option value='" + name + "'>" + name + " (" + String(network.rssi) + " dBm";
      if (!network.secured) status += F(", Open");
      status += F(")</option>");
    }
    status += F("</select></label>");
  }
  if (server.arg("live") == "1") {
    server.send(200, "text/html; charset=utf-8", status);
    return;
  }
  String html;
  html.reserve(3900 + status.length() + savedWifiCount() * 350);
  html += FPSTR(pageStart);
  html += F("<h2>Management Wi-Fi</h2><form class='wifi-scan' method='post' action='/wifi-scan'>"
            "<input type='hidden' name='csrf' value='");
  html += csrf;
  html += F("'><button>Scan networks</button></form><main id='live' data-refresh='1500' data-until-ready>");
  html += status;
  html += F("</main><h3>Saved networks</h3>");
  for (uint8_t i = 0; i < wifiCapacity; ++i) {
    if (!profiles[i].ssid[0]) continue;
    const String name = htmlText(profiles[i].ssid);
    html += F("<fieldset><legend>");
    html += name;
    html += F("</legend><form method='post' action='/wifi'><input type='hidden' name='csrf' value='");
    html += csrf;
    html += "'><div class='wifi-actions'><button name='connect' value='" + name + "'>Connect</button>";
    html += "<button name='forget' value='" + String(i) + "'>Forget network</button></div></form>";
    html += F("<details><summary>Edit password</summary><form method='post' action='/wifi'>"
              "<input type='hidden' name='csrf' value='");
    html += csrf;
    html += "'><input type='hidden' name='edit' value='" + name + "'>";
    html += F("<label>New Wi-Fi password <input name='password' type='password' maxlength='63' "
              "minlength='8' autocomplete='new-password' required></label>"
              "<button>Save password</button></form></details></fieldset>");
  }
  html += F("<form class='wifi-save' method='post' action='/wifi'><fieldset><legend>Add or update network</legend>"
            "<input type='hidden' name='csrf' value='");
  html += csrf;
  html += F("'><label>SSID <input id='wifi-ssid' name='ssid' maxlength='32' required></label>"
            "<label>Wi-Fi password <input name='password' type='password' maxlength='63'></label>"
            "<button>Save network</button></fieldset></form>");
  html += FPSTR(livePage);
  server.send(200, "text/html; charset=utf-8", html);
}

static void changeWifi() {
  if (!postAuthorized()) return;
  if (server.hasArg("connect")) {
    const String ssid = server.arg("connect");
    const bool switchingFromStation = !connectedToWifi(ssid.c_str()) && server.client().localIP() == WiFi.localIP();
    if (const char *error = connectSavedWifi(ssid.c_str())) {
      server.send(409, "text/plain", error);
    } else if (switchingFromStation) {
      server.send(200, "text/plain",
                  "Connecting to the saved network. Join that Wi-Fi and check Station IP on the C5.");
    } else {
      server.sendHeader("Location", "/wifi");
      server.send(303, "text/plain", "");
    }
    return;
  }
  int8_t slot = -1;
  Credentials value{};
  const bool forget = server.hasArg("forget");
  if (forget) {
    const String index = server.arg("forget");
    if (index.length() == 1 && index[0] >= '0' && index[0] < '0' + wifiCapacity) slot = index[0] - '0';
    if (slot < 0 || !profiles[slot].ssid[0]) {
      server.send(400, "text/plain", "Unknown Wi-Fi profile.");
      return;
    }
  } else {
    const bool edit = server.hasArg("edit");
    const String ssid = server.arg(edit ? "edit" : "ssid"), password = server.arg("password");
    if (!ssid.length() || ssid.length() > 32 || password.length() > 63 || (edit && !password.length()) ||
        (password.length() && password.length() < 8) ||
        strlen(ssid.c_str()) != ssid.length() || strlen(password.c_str()) != password.length()) {
      server.send(400, "text/plain", "Check SSID and password length.");
      return;
    }
    if (edit) {
      bool exists = false;
      for (const auto &profile : profiles) {
        if (ssid == profile.ssid) {
          exists = true;
          break;
        }
      }
      if (!exists) {
        server.send(409, "text/plain", "Wi-Fi profile no longer saved.");
        return;
      }
    }
    ssid.toCharArray(value.ssid, sizeof(value.ssid));
    password.toCharArray(value.password, sizeof(value.password));
    if (const char *error = saveWifi(value, false)) {
      server.send(409, "text/plain", error);
      return;
    }
  }
  if (forget && !storeWifiProfile(slot, value)) {
    server.send(500, "text/plain", "Could not save Wi-Fi settings.");
    return;
  }
  if (forget && (WiFi.status() != WL_CONNECTED || connectingProfile == slot)) {
    nextProfile = (slot + 1) % wifiCapacity;
    restartStation = true;
  }
  server.sendHeader("Location", "/wifi");
  server.send(303, "text/plain", "");
}

static void publishWifiScan() {
  static WifiScanView scan;
  scan.status = wifiScan;
  scan.count = visibleCount;
  ++scan.revision;
  for (uint8_t i = 0; i < visibleCount; ++i) {
    memcpy(scan.ssid[i], visibleNetworks[i].ssid, sizeof(scan.ssid[i]));
    scan.secured[i] = visibleNetworks[i].secured;
  }
  xQueueOverwrite(wifiScans, &scan);
}

static void queueWifiScan() {
  if (wifiScan != WifiScan::Queued && wifiScan != WifiScan::Running) {
    wifiScan = WifiScan::Queued;
    wifiScanQueuedAt = millis();
    visibleCount = 0;
    publishWifiScan();
    const bool connected = WiFi.status() == WL_CONNECTED && WiFi.localIP() != IPAddress();
    if (!connected && connectingProfile >= 0) {
      WiFi.mode(apOn ? WIFI_AP : WIFI_OFF);
      connectingProfile = -1;
      stationWasConnected = stationStarting = false;
    }
  }
}

static void requestWifiScan() {
  if (!postAuthorized()) return;
  queueWifiScan();
  server.sendHeader("Location", "/wifi");
  server.send(303, "text/plain", "");
}

static bool serviceWifiScan() {
  if (wifiScan == WifiScan::Queued) {
    if (millis() - wifiScanQueuedAt < 400) return true;
    const bool started = prepareRadio(apOn ? WIFI_AP_STA : WIFI_STA) &&
                         WiFi.scanNetworks(true, false, false, 120) == WIFI_SCAN_RUNNING;
    wifiScan = started ? WifiScan::Running : WifiScan::Failed;
    if (!started) publishWifiScan();
    if (!started) Serial.println("Wi-Fi scan: failed to start");
    return started;
  }
  if (wifiScan != WifiScan::Running) return false;
  const int16_t found = WiFi.scanComplete();
  if (found == WIFI_SCAN_RUNNING) return true;
  if (found >= 0) {
    // The driver returns strongest networks first. Keep one result per visible SSID.
    for (int16_t i = 0; i < found && i < 256 && visibleCount < sizeof(visibleNetworks) / sizeof(visibleNetworks[0]); ++i) {
      String name;
      uint8_t auth, *bssid;
      int32_t rssi, channel;
      if (!WiFi.getNetworkInfo(i, name, auth, rssi, bssid, channel) || !name.length()) continue;
      bool duplicate = false;
      for (uint8_t j = 0; j < visibleCount; ++j) {
        if (name == visibleNetworks[j].ssid) {
          duplicate = true;
          break;
        }
      }
      if (duplicate) continue;
      auto &network = visibleNetworks[visibleCount++];
      name.toCharArray(network.ssid, sizeof(network.ssid));
      network.rssi = rssi;
      network.secured = auth != WIFI_AUTH_OPEN;
    }
  }
  WiFi.scanDelete();
  wifiScan = found >= 0 ? WifiScan::Done : WifiScan::Failed;
  publishWifiScan();
  if (found >= 0) Serial.printf("Wi-Fi scan: %u visible networks\n", visibleCount);
  else Serial.println("Wi-Fi scan: failed");
  return false;
}

static bool serviceRoam(bool connected) {
  if (roamScanning) {
    const int16_t found = WiFi.scanComplete();
    if (found == WIFI_SCAN_RUNNING) return true;
    roamScanning = false;
    if (!apOn && connected && !restartStation && connectingProfile >= 0 &&
        WiFi.SSID() == roamSsid && !strcmp(profiles[connectingProfile].ssid, roamSsid)) {
      uint8_t currentBssid[6]{};
      WiFi.BSSID(currentBssid);
      const int32_t currentRssi = WiFi.RSSI();
      int32_t best = currentRssi + 11;
      for (int16_t i = 0; i < found && i < 256; ++i) {
        String ssid;
        uint8_t auth, *bssid;
        int32_t rssi, channel;
        if (!WiFi.getNetworkInfo(i, ssid, auth, rssi, bssid, channel) || ssid != roamSsid ||
            rssi <= best || !bssid || !memcmp(bssid, currentBssid, sizeof(currentBssid))) continue;
        if (auth == WIFI_AUTH_OPEN && profiles[connectingProfile].password[0]) continue;
        best = rssi;
        roamChannel = channel;
        memcpy(roamBssid, bssid, sizeof(roamBssid));
      }
      if (roamChannel) {
        Serial.printf("Wi-Fi roam: channel %u, %ld -> %ld dBm\n", roamChannel,
                      static_cast<long>(currentRssi), static_cast<long>(best));
        nextProfile = connectingProfile;
        restartStation = true;
      }
    }
    WiFi.scanDelete();
    return false;
  }
  if (!connected || apOn || restartStation || connectingProfile < 0 ||
      wifiScan == WifiScan::Queued || wifiScan == WifiScan::Running ||
      millis() - roamCheckedAt < 30000UL) return false;
  roamCheckedAt = millis();
  const int32_t rssi = WiFi.RSSI();
  if (rssi >= -75 || rssi == 0) return false;
  strlcpy(roamSsid, profiles[connectingProfile].ssid, sizeof(roamSsid));
  roamScanning = WiFi.scanNetworks(true, false, false, 120, 0, roamSsid) == WIFI_SCAN_RUNNING;
  return roamScanning;
}

static void serviceStation(bool connected) {
  if (!savedWifiCount()) {
    if (connectingProfile >= 0) WiFi.disconnect(false, false);
    connectingProfile = -1;
    restartStation = stationWasConnected = stationStarting = false;
    wifiAssociatedAt = 0;
    const wifi_mode_t idleMode = apOn ? WIFI_AP : WIFI_OFF;
    if (WiFi.getMode() != idleMode) WiFi.mode(idleMode);
    return;
  }
  if (stationStarting && !restartStation) {
    // Let the STA stop event settle before configuring the next profile.
    if (millis() - wifiAttemptAt < 300) return;
    stationStarting = false;
    wifiAttemptAt = millis();
    if (prepareRadio(apOn ? WIFI_AP_STA : WIFI_STA)) {
      WiFi.setAutoReconnect(false);
      WiFi.setScanMethod(WIFI_ALL_CHANNEL_SCAN);
      WiFi.setSortMethod(WIFI_CONNECT_AP_BY_SIGNAL);
      Serial.printf("Wi-Fi saved profile #%u: connecting\n", connectingProfile + 1);
      const auto &profile = profiles[connectingProfile];
      if (roamChannel && !strcmp(profile.ssid, roamSsid)) {
        WiFi.begin(profile.ssid, profile.password, roamChannel, roamBssid);
        nextProfile = connectingProfile;
      } else WiFi.begin(profile.ssid, profile.password);
    }
    roamChannel = 0;
    return;
  }
  const bool retry = restartStation || (stationWasConnected && !connected);
  if (connected && !restartStation) {
    if (!stationWasConnected) Serial.printf("Wi-Fi station ready: %s\n", WiFi.localIP().toString().c_str());
    stationWasConnected = true;
    return;
  }
  if (!retry && connectingProfile >= 0) {
    // Association and DHCP are separate phases. A slow lease must not restart association.
    const uint32_t now = millis();
    if (WiFi.STA.connected()) {
      if (!wifiAssociatedAt) wifiAssociatedAt = now;
      if (now - wifiAssociatedAt < 45000UL) return;
      Serial.println("Wi-Fi station: DHCP timeout");
    } else {
      wifiAssociatedAt = 0;
      if (now - wifiAttemptAt < 20000UL) return;
    }
  }
  if (!retry && apOn && WiFi.softAPgetStationNum()) return;
  if (!restartStation && stationWasConnected && connectingProfile >= 0) nextProfile = connectingProfile;
  restartStation = stationWasConnected = false;
  for (uint8_t count = 0; count < wifiCapacity; ++count) {
    const uint8_t slot = nextProfile;
    nextProfile = (nextProfile + 1) % wifiCapacity;
    if (!profiles[slot].ssid[0]) continue;
    // Disable STA to stop the driver's in-flight reconnect. Keep the setup AP active.
    if (connectingProfile >= 0) WiFi.mode(apOn ? WIFI_AP : WIFI_OFF);
    connectingProfile = slot;
    wifiAssociatedAt = 0;
    wifiAttemptAt = millis();
    stationStarting = true;
    return;
  }
}

static void toggleHotspot() {
  if (apOn) {
    WiFi.softAPdisconnect(true);
    apOn = false;
    if (!savedWifiCount()) WiFi.mode(WIFI_OFF);
    return;
  }
  if (!prepareRadio(savedWifiCount() ? WIFI_AP_STA : WIFI_AP)) return;
  if (WiFi.softAPConfig(hotspotIp, hotspotIp, IPAddress(255, 255, 255, 0))) {
    apOn = WiFi.softAP(hotspot, deviceKey);
  }
}

static void managementTask(void *) {
  WiFi.persistent(false);
  WiFi.onEvent([](arduino_event_id_t event, arduino_event_info_t info) {
    if (event == ARDUINO_EVENT_WIFI_STA_CONNECTED) {
      Serial.println("Wi-Fi event: associated; waiting for IPv4");
    } else if (event == ARDUINO_EVENT_WIFI_STA_DISCONNECTED) {
      const auto reason = static_cast<wifi_err_reason_t>(info.wifi_sta_disconnected.reason);
      Serial.printf("Wi-Fi event: disconnected, reason %u %s\n", unsigned(reason),
                    WiFi.STA.disconnectReasonName(reason));
    }
  });
  storageReady = preferences.begin("ltt-management", false);
  if (storageReady) {
    if (preferences.isKey(passwordKey)) preferences.getString(passwordKey, deviceKey, sizeof(deviceKey));
    if (strlen(deviceKey) != accessPasswordLength) deviceKey[0] = 0;
    bool profilesStored = false;
    if (preferences.getBytesLength(profilesKey) == sizeof(profiles)) {
      profilesStored = preferences.getBytes(profilesKey, profiles, sizeof(profiles)) == sizeof(profiles);
    } else if (preferences.getBytesLength("station") == sizeof(Credentials) &&
               preferences.getBytes("station", &profiles[0], sizeof(Credentials)) == sizeof(Credentials)) {
      profilesStored = preferences.putBytes(profilesKey, profiles, sizeof(profiles)) == sizeof(profiles);
    }
    if (profilesStored && preferences.isKey("station")) preferences.remove("station");
    for (auto &profile : profiles) profile.ssid[32] = profile.password[63] = 0;
  }
  snprintf(hotspot, sizeof(hotspot), "LAN-Tester-%04X", static_cast<unsigned>(ESP.getEfuseMac() & 0xffff));
  server.on("/", HTTP_GET, page);
  server.on("/results", HTTP_GET, resultsPage);
  server.on("/info", HTTP_GET, infoPage);
  server.on("/switch", HTTP_GET, switchPage);
  server.on("/dns", HTTP_GET, dnsPage);
  server.on("/trace", HTTP_GET, tracePage);
  server.on("/battery.json", HTTP_GET, batteryPage);
  server.on("/battery-test.csv", HTTP_GET, batteryLogPage);
  server.on("/diagnostics", HTTP_POST, changeDiagnostic);
  server.on("/ethernet", HTTP_POST, changeEthernet);
  server.on("/wifi", HTTP_GET, wifiPage);
  server.on("/wifi", HTTP_POST, changeWifi);
  server.on("/wifi-scan", HTTP_POST, requestWifiScan);
  bool paused = false, restoreHotspot = false, userEnabled = true, testPaused = false;
  uint32_t published = 0, listenAttemptAt = millis() - 3000;
  while (true) {
    xQueueReceive(radioPauseRequests, &testPaused, 0);
    xQueueReceive(wifiEnableRequests, &userEnabled, 0);
    const bool requestedPause = testPaused || !userEnabled;
    if (paused != requestedPause) {
      paused = requestedPause;
      if (paused) {
        restoreHotspot = apOn;
        apOn = false;
        WiFi.mode(WIFI_OFF);
        WiFi.scanDelete();
        roamScanning = false;
        roamChannel = 0;
        wifiScan = WifiScan::Idle;
        visibleCount = 0;
        publishWifiScan();
        connectingProfile = -1;
        wifiAssociatedAt = 0;
        stationWasConnected = stationStarting = false;
        Serial.printf("Wi-Fi mode %d (radio paused)\n", WiFi.getMode());
      } else {
        if (restoreHotspot) toggleHotspot();
      }
    }
    bool resetPassword;
    if (xQueueReceive(passwordResetRequests, &resetPassword, 0) == pdTRUE && !paused && storageReady) {
      char previous[sizeof(deviceKey)];
      memcpy(previous, deviceKey, sizeof(previous));
      generatePassword();
      if (preferences.putString(passwordKey, deviceKey) != strlen(deviceKey)) {
        memcpy(deviceKey, previous, sizeof(deviceKey));
        Serial.println("Password reset: save failed");
      } else {
        generateCsrfToken(csrf);
        server.resetChallenge();
        if (apOn) {
          toggleHotspot();
          toggleHotspot();
        }
        Serial.println("Password reset: saved");
      }
    }
    RadioCommand command;
    if (xQueueReceive(radioCommands, &command, 0) == pdTRUE && !paused) {
      if (command == RadioCommand::ToggleHotspot) toggleHotspot();
      else queueWifiScan();
    }
    WifiSaveRequest save{};
    if (xQueueReceive(wifiSaves, &save, 0) == pdTRUE) {
      const char *error = paused ? "Wi-Fi is off" :
                          save.connectSaved ? connectSavedWifi(save.value.ssid) : saveWifi(save.value, true);
      const WifiSaveResult result{save.request, error};
      xQueueOverwrite(wifiSaveResults, &result);
    }
    const bool stationConnected = WiFi.status() == WL_CONNECTED && WiFi.localIP() != IPAddress();
    if (!paused && !serviceRoam(stationConnected) && !serviceWifiScan()) {
      serviceStation(stationConnected);
    }
    const bool connected = WiFi.status() == WL_CONNECTED && WiFi.localIP() != IPAddress();
    const bool ready = apOn || connected;
    if (!ready && server.listening()) server.stop();
    if (ready && !server.listening() && millis() - listenAttemptAt >= 3000) {
      listenAttemptAt = millis();
      server.begin();
      Serial.printf("Management HTTP: %s\n", server.listening() ? "listening" : "could not listen");
    }
    if (server.listening()) server.handleClient();
    if (millis() - published >= 200) {
      ManagementState state{};
      state.sampledAt = millis();
      if (connectingProfile >= 0) strlcpy(state.network, profiles[connectingProfile].ssid, sizeof(state.network));
      state.savedWifi = savedWifiCount();
      for (uint8_t i = 0, visible = 0; i < wifiCapacity; ++i) {
        if (profiles[i].ssid[0]) strlcpy(state.savedSsids[visible++], profiles[i].ssid, sizeof(state.savedSsids[0]));
      }
      strlcpy(state.hotspot, hotspot, sizeof(state.hotspot));
      strlcpy(state.key, deviceKey, sizeof(state.key));
      if (connected) {
        strlcpy(state.wifiIp, WiFi.localIP().toString().c_str(), sizeof(state.wifiIp));
        strlcpy(state.wifiMask, WiFi.subnetMask().toString().c_str(), sizeof(state.wifiMask));
        strlcpy(state.wifiGateway, WiFi.gatewayIP().toString().c_str(), sizeof(state.wifiGateway));
        strlcpy(state.bssid, WiFi.BSSIDstr().c_str(), sizeof(state.bssid));
      }
      if (WiFi.getMode() & WIFI_MODE_STA) strlcpy(state.wifiMac, WiFi.macAddress().c_str(), sizeof(state.wifiMac));
      if (apOn) strlcpy(state.apIp, WiFi.softAPIP().toString().c_str(), sizeof(state.apIp));
      state.connected = connected;
      state.associated = !paused && WiFi.STA.connected();
      if (connected) {
        strlcpy(state.network, WiFi.SSID().c_str(), sizeof(state.network));
        state.rssi = WiFi.RSSI();
        state.channel = WiFi.channel();
      }
      state.apOn = apOn;
      state.wifiEnabled = userEnabled;
      xQueueOverwrite(radioState, &state);
      published = millis();
    }
    vTaskDelay(pdMS_TO_TICKS(10));
  }
}

DiagnosticSnapshot *allocateDiagnosticSnapshot() {
  void *storage = heap_caps_malloc_prefer(sizeof(DiagnosticSnapshot), 2,
                                         MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT,
                                         MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (storage) Serial.printf("Diagnostics buffer: %u bytes in %s\n", unsigned(sizeof(DiagnosticSnapshot)),
                             esp_ptr_external_ram(storage) ? "PSRAM" : "internal RAM");
  return storage ? new (storage) DiagnosticSnapshot{} : nullptr;
}

bool setupManagement() {
  webDiagnostics = allocateDiagnosticSnapshot();
  if (!webDiagnostics) return false;
  wifiEnableRequests = xQueueCreate(1, sizeof(bool));
  passwordResetRequests = xQueueCreate(1, sizeof(bool));
  radioPauseRequests = xQueueCreate(1, sizeof(bool));
  radioCommands = xQueueCreate(1, sizeof(RadioCommand));
  wifiScans = xQueueCreate(1, sizeof(WifiScanView));
  wifiSaves = xQueueCreate(1, sizeof(WifiSaveRequest));
  wifiSaveResults = xQueueCreate(1, sizeof(WifiSaveResult));
  radioState = xQueueCreate(1, sizeof(ManagementState));
  ethernetState = xQueueCreate(1, sizeof(EthernetSettings));
  ethernetRequests = xQueueCreate(1, sizeof(EthernetSettings));
  ethernetResults = xQueueCreate(1, sizeof(const char *));
  auto *diagnosticStorage = static_cast<uint8_t *>(heap_caps_malloc(sizeof(DiagnosticSnapshot),
                                                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  diagnostics = diagnosticStorage
                ? xQueueCreateStatic(1, sizeof(DiagnosticSnapshot), diagnosticStorage, &diagnosticsControl)
                : xQueueCreate(1, sizeof(DiagnosticSnapshot));
  diagnosticRequests = xQueueCreate(1, sizeof(DiagnosticRequest));
  diagnosticResults = xQueueCreate(1, sizeof(const char *));
  return wifiEnableRequests && passwordResetRequests && radioPauseRequests && diagnosticRequests && diagnosticResults && radioCommands && wifiScans && wifiSaves && wifiSaveResults && radioState && ethernetState && ethernetRequests && ethernetResults && diagnostics &&
         xTaskCreate(managementTask, "management", 8192, nullptr, 1, nullptr) == pdPASS;
}

void toggleSetupHotspot() {
  const auto command = RadioCommand::ToggleHotspot;
  xQueueOverwrite(radioCommands, &command);
}

bool managementState(ManagementState &state) { return xQueuePeek(radioState, &state, 0) == pdTRUE; }

bool scanManagementWifi() {
  const auto command = RadioCommand::ScanWifi;
  return xQueueSend(radioCommands, &command, 0) == pdTRUE;
}

bool readWifiScan(WifiScanView &scan) { return xQueuePeek(wifiScans, &scan, 0) == pdTRUE; }

bool addManagementWifi(const char *ssid, const char *password, uint32_t request) {
  WifiSaveRequest pending{};
  pending.request = request;
  strlcpy(pending.value.ssid, ssid, sizeof(pending.value.ssid));
  strlcpy(pending.value.password, password, sizeof(pending.value.password));
  return xQueueSend(wifiSaves, &pending, 0) == pdTRUE;
}

bool connectManagementWifi(const char *ssid, uint32_t request) {
  WifiSaveRequest pending{};
  pending.request = request;
  pending.connectSaved = true;
  strlcpy(pending.value.ssid, ssid, sizeof(pending.value.ssid));
  return xQueueSend(wifiSaves, &pending, 0) == pdTRUE;
}

bool readWifiSave(WifiSaveResult &result) { return xQueueReceive(wifiSaveResults, &result, 0) == pdTRUE; }
void publishEthernet(const EthernetSettings &state) { xQueueOverwrite(ethernetState, &state); }
bool readEthernetRequest(EthernetSettings &request) { return xQueueReceive(ethernetRequests, &request, 0) == pdTRUE; }
void completeEthernetRequest(const char *error) { xQueueOverwrite(ethernetResults, &error); }
void publishDiagnostics(const DiagnosticSnapshot &snapshot) { xQueueOverwrite(diagnostics, &snapshot); }

bool readDiagnosticRequest(DiagnosticRequest &request) { return xQueueReceive(diagnosticRequests, &request, 0) == pdTRUE; }
void completeDiagnosticRequest(const char *error) { xQueueOverwrite(diagnosticResults, &error); }
void pauseManagementRadio(bool pause) {
  xQueueOverwrite(radioPauseRequests, &pause);
}
void requestPasswordReset() {
  const bool reset = true;
  xQueueOverwrite(passwordResetRequests, &reset);
}
void setManagementWifiEnabled(bool enabled) { xQueueOverwrite(wifiEnableRequests, &enabled); }
