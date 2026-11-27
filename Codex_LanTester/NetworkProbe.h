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
};

struct PingStats {
  uint32_t elapsedMs, replies, lost, lastMs;
  bool hasResult, timeout;
};

void setupNetwork();
void applyNetwork(bool useStatic, const NetworkConfig &config);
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
