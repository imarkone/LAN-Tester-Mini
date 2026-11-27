#pragma once
#include "NetworkProbe.h"

struct ManagementState {
  char network[33], hotspot[24], key[25];
  char wifiIp[16], apIp[16];
  bool apOn, connected;
};

struct EthernetSettings {
  NetworkConfig config, active;
  bool useStatic;
};

bool setupManagement();
void toggleSetupHotspot();
bool managementState(ManagementState &state);
void publishEthernet(const EthernetSettings &snapshot);
bool readEthernetRequest(EthernetSettings &request);
void completeEthernetRequest(const char *error);
