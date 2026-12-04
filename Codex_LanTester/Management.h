#pragma once
#include "NetworkProbe.h"

constexpr char webUsername[] = "foton";
constexpr char firmwareVersion[] = "0.3.4-beta";
constexpr uint8_t accessPasswordLength = 13;
constexpr uint8_t wifiCapacity = 4;
// One-point estimate from the reference thermometer in the current enclosure.
constexpr float externalTemperatureOffset = 21.9f - 42.0f;

inline const char *wifiBand(uint8_t channel) {
  return !channel ? "Unknown" : channel <= 14 ? "2.4 GHz" : "5 GHz";
}

struct ManagementState {
  char network[33], hotspot[24], key[accessPasswordLength + 1];
  char wifiIp[16], apIp[16], wifiMac[18], bssid[18], wifiMask[16], wifiGateway[16];
  bool apOn, associated, connected, wifiEnabled;
  int16_t rssi;
  uint8_t channel, savedWifi;
  char savedSsids[wifiCapacity][33];
  uint32_t sampledAt;
};

struct EthernetSettings {
  NetworkConfig config, active;
  bool useStatic;
  uint16_t vlan;
  bool assigned, link;
  const char *status;
};

enum class DiagnosticAction : uint8_t {
  Ping, Arp, StopArp, Ports, Cancel, DetectSwitch, StopSwitch, DnsForward, DnsReverse, Trace, StopTrace
};
struct DiagnosticRequest {
  DiagnosticAction action;
  uint8_t ip[4];
  char dnsTarget[254];
};

bool readDiagnosticRequest(DiagnosticRequest &request);
void completeDiagnosticRequest(const char *error);

struct SystemMetrics {
  int8_t cpuPercent;
  uint32_t ramFree, ramMin, psramFree;
};

struct DiagnosticSnapshot {
  SystemMetrics system;
  LldpNeighbor neighbor;
  const char *neighborStatus;
  bool switchListening, link, speed100, fullDuplex;
  uint16_t vlan;
  DnsLookup dns;
  uint8_t dnsResolver[4];
  TraceResult trace;
  uint8_t portTarget[4];
  char portHostname[254];
  PortResult ports[servicePortCount];
  bool showPorts, portsRunning;
  ArpEntry arp[arpCapacity];
  ArpStats discovery;
  PingStats ping;
  uint8_t target[4];
  bool pingRunning;
  float battery, ambient, humidity;
  int8_t batteryPercent;
  uint32_t batterySampleMs;
};

bool setupManagement();
DiagnosticSnapshot *allocateDiagnosticSnapshot();
void toggleSetupHotspot();
bool managementState(ManagementState &state);

constexpr uint8_t wifiScanCapacity = 24;
enum class WifiScan : uint8_t { Idle, Queued, Running, Done, Failed };
struct WifiScanView {
  WifiScan status;
  uint8_t count;
  uint16_t revision;
  char ssid[wifiScanCapacity][33];
  bool secured[wifiScanCapacity];
};
struct WifiSaveResult {
  uint32_t request;
  const char *error;
};
bool scanManagementWifi();
bool readWifiScan(WifiScanView &scan);
bool addManagementWifi(const char *ssid, const char *password, uint32_t request);
bool connectManagementWifi(const char *ssid, uint32_t request);
bool readWifiSave(WifiSaveResult &result);
void publishEthernet(const EthernetSettings &snapshot);
bool readEthernetRequest(EthernetSettings &request);
void completeEthernetRequest(const char *error);
void publishDiagnostics(const DiagnosticSnapshot &snapshot);

void pauseManagementRadio(bool pause);
void requestPasswordReset();

void setManagementWifiEnabled(bool enabled);
