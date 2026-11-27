#pragma once
#include <stdint.h>

struct NetworkConfig {
  uint8_t ip[4], mask[4], gateway[4];
};

struct NetworkState {
  NetworkConfig address;
  const char *status;
  bool link;
  bool assigned;
  bool speed100, fullDuplex;
};

struct PingStats {
  uint32_t elapsedMs, replies, lost, lastMs;
  bool hasResult, timeout;
};

void setupNetwork();
void applyNetwork(bool useStatic, const NetworkConfig &config, uint16_t vlan = 0);
void serviceNetwork();
const NetworkState &networkState();
bool startPing(const uint8_t *target);
void stopPing();
const PingStats &pingStats();

struct ArpEntry {
  uint8_t ip[4], mac[6];
};

struct ArpStats {
  uint32_t sent, total;
  uint16_t count;
  bool scanning, listFull;
  const char *status;
};

constexpr uint16_t arpCapacity = 256;
bool startArp();
void stopArp();
const ArpStats &arpStats();
const ArpEntry &arpEntry(uint16_t index);

enum class PortResult : uint8_t { Pending, Testing, Open, Closed, Timeout, Error };
constexpr uint16_t servicePorts[] = {80, 443, 22, 3389, 445};
constexpr uint8_t servicePortCount = sizeof(servicePorts) / sizeof(servicePorts[0]);
bool startPortTest(const uint8_t *ip);
void stopPortTest();
PortResult portResult(uint8_t index);
const char *portHostName();

bool portTestRunning();
