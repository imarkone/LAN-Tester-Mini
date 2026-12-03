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

struct LldpNeighbor {
  char name[64], portId[64], portDescription[64];
  uint8_t managementIp[4];
  uint16_t pvid;
  bool valid;
};

const LldpNeighbor &lldpNeighbor();
const char *lldpStatus();
bool lldpListening();
bool startLldp(bool stopAfterResult = false);
void stopLldp();

void setupNetwork();
void applyNetwork(bool useStatic, const NetworkConfig &config, uint16_t vlan = 0);
void serviceNetwork();
const NetworkState &networkState();
bool startPing(const uint8_t *target);
void stopPing();
const PingStats &pingStats();

constexpr uint8_t traceMaxHops = 30;
enum class TraceState : uint8_t { Idle, Running, Reached, HopLimit, Unreachable, Stopped, Error };
struct TraceHop {
  uint8_t ip[4];
  uint16_t ms;
  bool timeout;
};
struct TraceResult {
  uint8_t target[4], count;
  TraceState state;
  TraceHop hops[traceMaxHops];
};
const TraceResult &traceResult();
const char *traceStatus(TraceState state);
const char *startTrace(const uint8_t *target);
void stopTrace();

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

void ethernetMac(char (&text)[18]);

bool lanEnabled();
bool setLanEnabled(bool enabled);

enum class DnsState : uint8_t { Idle, Pending, Answer, NoRecord, Timeout, Refused, ServerError, Truncated, Error };
struct DnsLookup {
  char target[254], name[254];
  uint8_t resolver[4], addresses[4][4], addressCount;
  DnsState state;
};
const DnsLookup &dnsLookup();
const uint8_t *ethernetDnsResolver();
const char *dnsStatus(DnsState state);
bool validDnsTarget(bool reverse, const char *target);
const char *startDnsLookup(bool reverse, const char *target);
