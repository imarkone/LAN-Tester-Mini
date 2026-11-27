#pragma once
#include "NetworkProbe.h"

constexpr char webUsername[] = "foton";
constexpr char firmwareVersion[] = "0.3.2";
constexpr uint8_t accessPasswordLength = 13;

struct ManagementState {
  char network[33], hotspot[24], key[accessPasswordLength + 1];
  char wifiIp[16], apIp[16];
  bool apOn, connected;
  int16_t rssi;
  uint8_t channel;
};

struct EthernetSettings {
  NetworkConfig config, active;
  bool useStatic;
  uint16_t vlan;
  bool assigned, link;
  const char *status;
};

enum class DiagnosticAction : uint8_t { Ping, Arp, Ports, Cancel };
struct DiagnosticRequest {
  DiagnosticAction action;
  uint8_t ip[4];
};

bool readDiagnosticRequest(DiagnosticRequest &request);
void completeDiagnosticRequest(const char *error);

struct DiagnosticSnapshot {
  uint8_t portTarget[4];
  char portHostname[254];
  PortResult ports[servicePortCount];
  bool showPorts, portsRunning;
  ArpEntry arp[arpCapacity];
  ArpStats discovery;
  PingStats ping;
  uint8_t target[4];
  bool pingRunning;
  float battery, ambient;
};

bool setupManagement();
void toggleSetupHotspot();
bool managementState(ManagementState &state);
void publishEthernet(const EthernetSettings &snapshot);
bool readEthernetRequest(EthernetSettings &request);
void completeEthernetRequest(const char *error);
void publishDiagnostics(const DiagnosticSnapshot &snapshot);
