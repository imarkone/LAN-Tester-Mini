#pragma once
#include "NetworkProbe.h"

constexpr char webUsername[] = "foton";
constexpr char firmwareVersion[] = "0.3.0";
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
};

struct DiagnosticSnapshot {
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
