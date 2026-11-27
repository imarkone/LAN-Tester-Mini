// ESP32-C5-Touch-LCD-2.8 + W5500: DHCP, static IPv4 and ICMP.
// Arduino IDE: ESP32C5 Dev Module, esp32 core 3.3.12, USB CDC On Boot Enabled.
// Connections: W5500 SCK=GPIO2, MOSI=GPIO11, MISO=GPIO12, CS=GPIO3,
// 3.3V=3V3, GND=GND. Leave W5500 5V, RST and INT unconnected.
#include "NetworkProbe.h"
#include "TaggedEthernet.h"
#include "DnsPtr.h"

#include <Arduino.h>
#include <lwip/sockets.h>
#include <string.h>

#if !defined(ARDUINO_USB_CDC_ON_BOOT) || !ARDUINO_USB_CDC_ON_BOOT
#error Enable USB CDC On Boot: GPIO11 and GPIO12 belong to the W5500.
#endif

constexpr uint8_t PIN_SCK = 2, PIN_MOSI = 11, PIN_MISO = 12, PIN_CS = 3;
constexpr uint8_t COMMON = 0, SOCK0 = 1, SOCK0_TX = 2, SOCK0_RX = 3;
constexpr uint16_t SN_MR = 0x0000, SN_CR = 0x0001, SN_IR = 0x0002;
constexpr uint16_t SN_SR = 0x0003, SN_PORT = 0x0004, SN_DIPR = 0x000C;
constexpr uint16_t SN_DPORT = 0x0010, SN_TX_FSR = 0x0020;
constexpr uint16_t SN_TX_WR = 0x0024, SN_RX_RSR = 0x0026, SN_RX_RD = 0x0028;
constexpr uint16_t PACKET_CAPACITY = 576;
uint8_t packet[PACKET_CAPACITY], mac[6];
uint32_t xid;
static uint8_t dhcpDns[4];
static NetworkState net = {{}, "No IP", false, false, false, false};
static ArpStats arp = {};
static bool testingPorts;
static uint16_t vlanId;
static int pingFd = -1, portFd = -1;
static bool vlanReady, vlanSending;
static uint32_t vlanSentAt;
static bool vlanDhcpTx, vlanArpTx;
static uint32_t vlanRxFrames, vlanRxMatching, vlanReportAt;

struct Reply {
  uint8_t type = 0;
  uint8_t ip[4] = {}, server[4] = {}, mask[4] = {};
  uint8_t gateway[4] = {}, dns[4] = {};
  uint32_t lease = 0;
  bool hasServer = false;
};

uint8_t transferByte(uint8_t out) {
  uint8_t in = 0;
  for (uint8_t i = 0; i < 8; ++i) {
    digitalWrite(PIN_MOSI, (out & 0x80) ? HIGH : LOW);
    delayMicroseconds(1);
    digitalWrite(PIN_SCK, HIGH);
    in = uint8_t((in << 1) | (digitalRead(PIN_MISO) ? 1 : 0));
    delayMicroseconds(1);
    digitalWrite(PIN_SCK, LOW);
    out <<= 1;
  }
  return in;
}

void chipRead(uint8_t block, uint16_t address, uint8_t *dst, size_t length) {
  digitalWrite(PIN_CS, LOW);
  transferByte(uint8_t(address >> 8));
  transferByte(uint8_t(address));
  transferByte(uint8_t(block << 3)); // read, variable-length mode
  for (size_t i = 0; i < length; ++i) dst[i] = transferByte(0);
  digitalWrite(PIN_CS, HIGH);
}

void chipWrite(uint8_t block, uint16_t address, const uint8_t *src, size_t length) {
  digitalWrite(PIN_CS, LOW);
  transferByte(uint8_t(address >> 8));
  transferByte(uint8_t(address));
  transferByte(uint8_t((block << 3) | 0x04)); // write, variable-length mode
  for (size_t i = 0; i < length; ++i) transferByte(src[i]);
  digitalWrite(PIN_CS, HIGH);
}

uint8_t read8(uint8_t block, uint16_t address) {
  uint8_t value;
  chipRead(block, address, &value, 1);
  return value;
}

void write8(uint8_t block, uint16_t address, uint8_t value) {
  chipWrite(block, address, &value, 1);
}

uint16_t read16(uint8_t block, uint16_t address) {
  uint8_t b[2];
  chipRead(block, address, b, 2);
  return (uint16_t(b[0]) << 8) | b[1];
}

void write16(uint8_t block, uint16_t address, uint16_t value) {
  const uint8_t b[2] = { uint8_t(value >> 8), uint8_t(value) };
  chipWrite(block, address, b, 2);
}

uint16_t stable16(uint16_t address) {
  uint16_t a = read16(SOCK0, address);
  for (uint8_t i = 0; i < 4; ++i) {
    uint16_t b = read16(SOCK0, address);
    if (a == b) return b;
    a = b;
  }
  return a;
}

bool command(uint8_t code) {
  write8(SOCK0, SN_CR, code);
  const uint32_t start = millis();
  while (read8(SOCK0, SN_CR) != 0) {
    if (millis() - start > 1000) return false;
    delay(1);
  }
  return true;
}

void printIP(const uint8_t *ip) {
  Serial.printf("%u.%u.%u.%u", ip[0], ip[1], ip[2], ip[3]);
}

// A locally administered MAC derived from this ESP's factory ID.
void makeMac() {
  const uint64_t id = ESP.getEfuseMac();
  mac[0] = 0x02;
  for (uint8_t i = 1; i < 6; ++i) mac[i] = uint8_t(id >> (8 * (i - 1)));
  Serial.printf("MAC: %02X:%02X:%02X:%02X:%02X:%02X\n",
                mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

bool openDhcpSocket() {
  command(0x10); // CLOSE socket 0 (safe after re-upload)
  const uint8_t zero[4] = {};
  chipWrite(COMMON, 0x0001, zero, 4); // GAR
  chipWrite(COMMON, 0x0005, zero, 4); // SUBR
  chipWrite(COMMON, 0x000F, zero, 4); // SIPR
  chipWrite(COMMON, 0x0009, mac, 6); // SHAR
  write8(SOCK0, SN_IR, 0xFF);
  write8(SOCK0, SN_MR, 0x02); // UDP, broadcast reception enabled
  write16(SOCK0, SN_PORT, 68);
  if (!command(0x01)) return false; // OPEN
  return read8(SOCK0, SN_SR) == 0x22; // SOCK_UDP
}

bool sendUdp(const uint8_t *data, uint16_t length) {
  if (stable16(SN_TX_FSR) < length) return false;
  const uint8_t broadcast[4] = {255, 255, 255, 255};
  chipWrite(SOCK0, SN_DIPR, broadcast, 4);
  write16(SOCK0, SN_DPORT, 67);
  uint16_t ptr = read16(SOCK0, SN_TX_WR);
  chipWrite(SOCK0_TX, ptr, data, length);
  write16(SOCK0, SN_TX_WR, uint16_t(ptr + length));
  write8(SOCK0, SN_IR, 0x18); // clear previous SEND_OK/TIMEOUT
  if (!command(0x20)) return false; // SEND
  const uint32_t start = millis();
  while (millis() - start < 2000) {
    uint8_t ir = read8(SOCK0, SN_IR);
    if (ir & 0x08) { write8(SOCK0, SN_IR, 0x08); return false; }
    if (ir & 0x10) { write8(SOCK0, SN_IR, 0x10); return true; }
    delay(2);
  }
  return false;
}

// Returns UDP payload size, 0 if no packet, -1 on malformed/oversized packet.
int receiveUdp() {
  if (stable16(SN_RX_RSR) < 8) return 0;
  uint16_t ptr = read16(SOCK0, SN_RX_RD);
  uint8_t header[8]; // source IP[4], source port[2], payload length[2]
  chipRead(SOCK0_RX, ptr, header, 8);
  uint16_t length = (uint16_t(header[6]) << 8) | header[7];
  const uint16_t available = stable16(SN_RX_RSR);
  if (uint32_t(length) + 8 > available) return 0;
  const bool acceptable = (header[4] == 0 && header[5] == 67 &&
                           length >= 240 && length <= PACKET_CAPACITY);
  if (acceptable) chipRead(SOCK0_RX, uint16_t(ptr + 8), packet, length);
  write16(SOCK0, SN_RX_RD, uint16_t(ptr + 8 + length));
  command(0x40); // RECV: release W5500 receive buffer
  return acceptable ? int(length) : -1;
}

void appendOption(uint16_t &p, uint8_t code, const uint8_t *data, uint8_t n) {
  packet[p++] = code;
  packet[p++] = n;
  for (uint8_t i = 0; i < n; ++i) packet[p++] = data[i];
}

uint16_t makeRequest(uint8_t messageType, const uint8_t *requestedIP,
                     const uint8_t *serverIP) {
  memset(packet, 0, sizeof(packet));
  packet[0] = 1; packet[1] = 1; packet[2] = 6; // BOOTREQUEST, Ethernet
  packet[4] = uint8_t(xid >> 24);
  packet[5] = uint8_t(xid >> 16);
  packet[6] = uint8_t(xid >> 8);
  packet[7] = uint8_t(xid);
  packet[10] = 0x80; // broadcast replies
  memcpy(packet + 28, mac, 6);
  packet[236] = 99; packet[237] = 130;
  packet[238] = 83; packet[239] = 99; // DHCP magic cookie
  uint16_t p = 240;
  appendOption(p, 53, &messageType, 1);
  const uint8_t clientID[7] = {1, mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]};
  appendOption(p, 61, clientID, 7);
  if (requestedIP) appendOption(p, 50, requestedIP, 4);
  if (serverIP) appendOption(p, 54, serverIP, 4);
  const uint8_t wanted[4] = {1, 3, 6, 51}; // mask, gateway, DNS, lease
  appendOption(p, 55, wanted, 4);
  packet[p++] = 255; // end of options
  // RFC 2131 BOOTP compatibility: minimum 300-byte payload.
  return p < 300 ? 300 : p;
}

bool parseReply(int length, Reply &reply) {
  if (length < 240 || packet[0] != 2 || packet[1] != 1 || packet[2] != 6 ||
      packet[4] != uint8_t(xid >> 24) || packet[5] != uint8_t(xid >> 16) ||
      packet[6] != uint8_t(xid >> 8) || packet[7] != uint8_t(xid) ||
      memcmp(packet + 28, mac, 6) != 0 ||
      packet[236] != 99 || packet[237] != 130 ||
      packet[238] != 83 || packet[239] != 99) return false;
  memcpy(reply.ip, packet + 16, 4); // yiaddr
  for (int p = 240; p < length;) {
    const uint8_t code = packet[p++];
    if (code == 255) break;
    if (code == 0) continue;
    if (p >= length) return false;
    const uint8_t size = packet[p++];
    if (p + size > length) return false;
    if (code == 53 && size == 1) reply.type = packet[p];
    if (code == 54 && size == 4) {
      memcpy(reply.server, packet + p, 4); reply.hasServer = true;
    }
    if (code == 1 && size == 4) memcpy(reply.mask, packet + p, 4);
    if (code == 3 && size >= 4) memcpy(reply.gateway, packet + p, 4);
    if (code == 6 && size >= 4) memcpy(reply.dns, packet + p, 4);
    if (code == 51 && size == 4)
      reply.lease = (uint32_t(packet[p]) << 24) | (uint32_t(packet[p + 1]) << 16) |
                    (uint32_t(packet[p + 2]) << 8) | packet[p + 3];
    p += size;
  }
  return reply.type != 0;
}

enum class DhcpState { Idle, Discover, Offer, Ack };
static DhcpState dhcpState = DhcpState::Idle;
static Reply offer;
static uint8_t attempts;
static uint32_t replyStarted, leaseStarted, leaseSeconds;
static bool dhcpConfigured;

static void clearAddress() {
  net.address = {};
  net.assigned = false;
  const uint8_t zero[4] = {};
  chipWrite(COMMON, 0x000F, zero, 4);
}

static bool setAddress(const uint8_t *ip, const uint8_t *mask, const uint8_t *gateway) {
  write8(COMMON, 0x0000, read8(COMMON, 0x0000) & ~uint8_t(0x10));
  chipWrite(COMMON, 0x0001, gateway, 4);
  chipWrite(COMMON, 0x0005, mask, 4);
  chipWrite(COMMON, 0x000F, ip, 4);
  NetworkConfig actual;
  chipRead(COMMON, 0x000F, actual.ip, 4);
  chipRead(COMMON, 0x0005, actual.mask, 4);
  chipRead(COMMON, 0x0001, actual.gateway, 4);
  if (memcmp(actual.ip, ip, 4) || memcmp(actual.mask, mask, 4) || memcmp(actual.gateway, gateway, 4)) {
    Serial.println("W5500 IP/mask/GW readback failed");
    clearAddress();
    net.status = "IP write failed";
    return false;
  }
  net.address = actual;
  net.assigned = true;
  net.status = "";
  Serial.print("PING READY: ping -n 4 ");
  printIP(ip);
  Serial.println();
  return true;
}

void setupNetwork() {
  digitalWrite(PIN_CS, HIGH); pinMode(PIN_CS, OUTPUT);
  digitalWrite(PIN_SCK, LOW); pinMode(PIN_SCK, OUTPUT);
  digitalWrite(PIN_MOSI, LOW); pinMode(PIN_MOSI, OUTPUT);
  pinMode(PIN_MISO, INPUT);
}

void applyNetwork(bool useStatic, const NetworkConfig &config, uint16_t vlan) {
  stopArp();
  arp = {};
  arp.status = "Idle";
  stopPortTest();
  stopPing();
  stopTaggedInterface();
  memset(dhcpDns, 0, sizeof(dhcpDns));
  vlanId = vlan;
  vlanReady = vlanSending = false;
  vlanDhcpTx = vlanArpTx = false;
  vlanRxFrames = vlanRxMatching = 0;
  vlanReportAt = millis();
  dhcpState = DhcpState::Idle;
  dhcpConfigured = false;
  if (read8(COMMON, 0x0039) != 0x04) {
    net.status = "W5500 unavailable";
    return;
  }
  command(0x10);
  clearAddress();
  makeMac();
  chipWrite(COMMON, 0x0009, mac, 6);
  Serial.printf("Ethernet mode: %s, %s", useStatic ? "Static" : "DHCP", vlanId ? "Tagged" : "Untagged");
  if (vlanId) Serial.printf(" VLAN %u", vlanId);
  Serial.println();
  if (useStatic) {
    Serial.print("Configured IPv4: ");
    printIP(config.ip);
    Serial.println();
  }
  // This firmware uses socket 0 exclusively. Allow it to absorb bursts while
  // the CPU drains raw Ethernet frames over software SPI.
  write8(SOCK0, 0x001e, 2);
  for (uint8_t socket = 1; socket < 8; ++socket) {
    write8(1 + 4 * socket, 0x001e, vlanId ? 0 : 2);
  }
  if (vlanId) {
    write8(SOCK0, 0x001e, 16);
    write8(SOCK0, SN_IR, 0xff);
    write8(SOCK0, SN_MR, 0x04); // MACRAW; explicit VID and destination checks on RX.
    vlanReady = command(0x01) && read8(SOCK0, SN_SR) == 0x42 &&
                startTaggedInterface(config, useStatic, mac);
    net.status = vlanReady ? "VLAN: waiting for IP" : "VLAN interface unavailable";
    if (!vlanReady) command(0x10);
    return;
  }
  if (useStatic) {
    setAddress(config.ip, config.mask, config.gateway);
    return;
  }
  attempts = 0;
  dhcpState = DhcpState::Discover;
  net.status = "DHCP: waiting";
}

static void serviceDhcp() {
  if (dhcpConfigured && (millis() - leaseStarted) / 1000 >= leaseSeconds) {
    constexpr NetworkConfig unused = {};
    applyNetwork(false, unused);
  }
  if (dhcpState == DhcpState::Idle) return;
  if (dhcpState == DhcpState::Discover) {
    if (attempts == 3) {
      command(0x10);
      dhcpState = DhcpState::Idle;
      net.status = "DHCP: no lease";
      Serial.println(net.status);
      return;
    }
    if (!(read8(COMMON, 0x002E) & 1)) {
      net.status = "DHCP: no link";
      return;
    }
    net.status = "DHCP: waiting";
    ++attempts;
    if (!openDhcpSocket()) {
      Serial.println("DHCP socket open failed");
      return;
    }
    xid = esp_random();
    if (!sendUdp(packet, makeRequest(1, nullptr, nullptr))) {
      Serial.println("DHCP discover send failed");
      return;
    }
    replyStarted = millis();
    dhcpState = DhcpState::Offer;
    return;
  }
  if (millis() - replyStarted >= 5000) {
    dhcpState = DhcpState::Discover;
    return;
  }
  const int length = receiveUdp();
  Reply reply;
  if (length <= 0 || !parseReply(length, reply)) return;
  if (reply.type == 6 && dhcpState == DhcpState::Ack) {
    dhcpState = DhcpState::Discover;
    return;
  }
  if (dhcpState == DhcpState::Offer && reply.type == 2 && reply.hasServer) {
    offer = reply;
    const bool sent = sendUdp(packet, makeRequest(3, offer.ip, offer.server));
    replyStarted = millis();
    dhcpState = sent ? DhcpState::Ack : DhcpState::Discover;
    return;
  }
  if (dhcpState == DhcpState::Ack && reply.type == 5 && reply.lease &&
      memcmp(reply.ip, offer.ip, 4) == 0) {
    command(0x10);
    dhcpState = DhcpState::Idle;
    dhcpConfigured = setAddress(reply.ip, reply.mask, reply.gateway);
    memcpy(dhcpDns, reply.dns, sizeof(dhcpDns));
    leaseStarted = millis();
    leaseSeconds = reply.lease;
  }
}
static constexpr uint16_t SN_PROTO = 0x0014;
static constexpr uint32_t pingIntervalMs = 1000;
static constexpr uint32_t echoTimeoutMs = 2000;
static bool pingRunning, awaitingReply;
static uint8_t pingTarget[4], echo[16];
static uint8_t replyTarget[4], echoReply[PACKET_CAPACITY];
static uint16_t replyLength;
static bool sending, sendingReply;
static uint16_t echoId, echoSeq;
static uint32_t pingStarted, sentAt, sendStarted;
static PingStats stats;

static uint16_t checksum(const uint8_t *data, size_t size) {
  uint32_t sum = 0;
  for (size_t i = 0; i < size; i += 2) {
    sum += uint16_t(data[i]) << 8;
    if (i + 1 < size) sum += data[i + 1];
  }
  while (sum >> 16) sum = (sum & 0xffff) + (sum >> 16);
  return static_cast<uint16_t>(~sum);
}

bool startPing(const uint8_t *target) {
  if (!net.assigned || !net.link || pingRunning || arp.scanning || testingPorts ||
      dhcpState != DhcpState::Idle) return false;
  if (vlanId) {
    pingFd = openTaggedSocket(SOCK_RAW, IPPROTO_ICMP);
    if (pingFd < 0) return false;
  } else {
    command(0x10);
    write8(SOCK0, SN_IR, 0xff);
    write8(SOCK0, SN_PROTO, 1);
    write8(SOCK0, SN_MR, 3);
    if (!command(0x01) || read8(SOCK0, SN_SR) != 0x32) {
      command(0x10);
      return false;
    }
  }
  memcpy(pingTarget, target, sizeof(pingTarget));
  echoId = static_cast<uint16_t>(esp_random());
  echoSeq = 0;
  pingStarted = millis();
  sentAt = pingStarted - pingIntervalMs;
  stats = {};
  awaitingReply = false;
  sending = false;
  replyLength = 0;
  pingRunning = true;
  return true;
}

void stopPing() {
  if (!pingRunning) return;
  if (pingFd >= 0) {
    closesocket(pingFd);
    pingFd = -1;
  } else command(0x10);
  pingRunning = false;
  awaitingReply = false;
}

static bool receiveEcho() {
  const uint16_t available = stable16(SN_RX_RSR);
  if (available < 6) return false;
  const uint16_t ptr = read16(SOCK0, SN_RX_RD);
  uint8_t header[6];
  chipRead(SOCK0_RX, ptr, header, sizeof(header));
  const uint16_t length = (uint16_t(header[4]) << 8) | header[5];
  if (uint32_t(length) + sizeof(header) > available) return false;
  const bool readable = length >= 8 && length <= sizeof(packet);
  if (readable) chipRead(SOCK0_RX, ptr + sizeof(header), packet, length);
  write16(SOCK0, SN_RX_RD, ptr + sizeof(header) + length);
  write8(SOCK0, SN_CR, 0x40);
  if (!readable || packet[1] || checksum(packet, length)) return false;
  if (packet[0] == 8 && !replyLength) {
    // Opening an ICMP IPRAW socket takes over the W5500 hardware echo responder.
    memcpy(replyTarget, header, sizeof(replyTarget));
    memcpy(echoReply, packet, length);
    echoReply[0] = 0;
    echoReply[2] = echoReply[3] = 0;
    const uint16_t sum = checksum(echoReply, length);
    echoReply[2] = sum >> 8;
    echoReply[3] = sum;
    replyLength = length;
  }
  return packet[0] == 0 && length == sizeof(echo) && !memcmp(header, pingTarget, 4) &&
         !memcmp(packet + 4, echo + 4, sizeof(echo) - 4);
}

static void sendEcho(const uint8_t *destination, const uint8_t *data, uint16_t length) {
  chipWrite(SOCK0, SN_DIPR, destination, 4);
  const uint16_t ptr = read16(SOCK0, SN_TX_WR);
  chipWrite(SOCK0_TX, ptr, data, length);
  write16(SOCK0, SN_TX_WR, ptr + length);
  write8(SOCK0, SN_IR, 0x18);
  sendStarted = millis();
  write8(SOCK0, SN_CR, 0x20);
  sending = true;
}

static void servicePing() {
  const uint32_t now = millis();
  stats.elapsedMs = now - pingStarted;
  if (read8(SOCK0, SN_CR)) return;
  const uint8_t irq = read8(SOCK0, SN_IR);
  const bool sendFailed = sending && !sendingReply && (irq & 0x08);
  if (sending && ((irq & 0x18) || now - sendStarted >= echoTimeoutMs)) {
    write8(SOCK0, SN_IR, 0x18);
    sending = false;
  }
  const bool reply = receiveEcho();
  if (awaitingReply && (reply || sendFailed || now - sentAt >= echoTimeoutMs)) {
    awaitingReply = false;
    stats.hasResult = true;
    stats.timeout = !reply;
    if (reply) {
      stats.lastMs = now - sentAt;
      ++stats.replies;
    } else {
      ++stats.lost;
    }
  }
  if (sending || read8(SOCK0, SN_CR)) return;
  if (replyLength && stable16(SN_TX_FSR) >= replyLength) {
    sendingReply = true;
    sendEcho(replyTarget, echoReply, replyLength);
    replyLength = 0;
    return;
  }
  if (awaitingReply || now - sentAt < pingIntervalMs || stable16(SN_TX_FSR) < sizeof(echo)) return;
  ++echoSeq;
  memset(echo, 0, sizeof(echo));
  echo[0] = 8;
  echo[4] = echoId >> 8;
  echo[5] = echoId;
  echo[6] = echoSeq >> 8;
  echo[7] = echoSeq;
  const uint16_t sum = checksum(echo, sizeof(echo));
  echo[2] = sum >> 8;
  echo[3] = sum;
  sendingReply = false;
  sendEcho(pingTarget, echo, sizeof(echo));
  sentAt = sendStarted;
  awaitingReply = true;
}

static sockaddr_in endpoint(const uint8_t *ip, uint16_t port = 0) {
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(port);
  memcpy(&address.sin_addr.s_addr, ip, 4);
  return address;
}

static void serviceTaggedPing() {
  const uint32_t now = millis();
  stats.elapsedMs = now - pingStarted;
  if (awaitingReply) {
    uint8_t response[80];
    sockaddr_in from{};
    socklen_t fromSize = sizeof(from);
    const int length = recvfrom(pingFd, response, sizeof(response), 0,
                                reinterpret_cast<sockaddr *>(&from), &fromSize);
    const size_t header = length >= 20 ? (response[0] & 0x0f) * 4 : 0;
    const bool reply = header >= 20 && length == header + sizeof(echo) &&
                       !memcmp(&from.sin_addr.s_addr, pingTarget, 4) &&
                       response[header] == 0 && response[header + 1] == 0 &&
                       !memcmp(response + header + 4, echo + 4, sizeof(echo) - 4);
    if (reply || now - sentAt >= echoTimeoutMs) {
      awaitingReply = false;
      stats.hasResult = true;
      stats.timeout = !reply;
      if (reply) {
        stats.lastMs = now - sentAt;
        ++stats.replies;
      } else ++stats.lost;
    }
    return;
  }
  if (now - sentAt < pingIntervalMs) return;
  ++echoSeq;
  memset(echo, 0, sizeof(echo));
  echo[0] = 8;
  echo[4] = echoId >> 8;
  echo[5] = echoId;
  echo[6] = echoSeq >> 8;
  echo[7] = echoSeq;
  const uint16_t sum = checksum(echo, sizeof(echo));
  echo[2] = sum >> 8;
  echo[3] = sum;
  const auto address = endpoint(pingTarget);
  sentAt = now;
  awaitingReply = sendto(pingFd, echo, sizeof(echo), 0,
                        reinterpret_cast<const sockaddr *>(&address), sizeof(address)) == sizeof(echo);
  if (!awaitingReply) {
    ++stats.lost;
    stats.hasResult = stats.timeout = true;
  }
}

static ArpEntry neighbors[arpCapacity];
static uint32_t arpFirst, arpLast, arpOwn, arpAt;
static uint64_t arpNext;
static bool arpSending;
static uint8_t arpFrame[60];

static uint32_t ipv4Number(const uint8_t *ip) {
  return (uint32_t(ip[0]) << 24) | (uint32_t(ip[1]) << 16) |
         (uint32_t(ip[2]) << 8) | ip[3];
}

bool startArp() {
  if (!net.assigned || !net.link || pingRunning || arp.scanning || testingPorts ||
      dhcpState != DhcpState::Idle) return false;
  const uint32_t mask = ipv4Number(net.address.mask), host = ~mask;
  if (!mask || (host & (host + 1))) return false;
  arpOwn = ipv4Number(net.address.ip);
  const uint32_t base = arpOwn & mask;
  arpFirst = base + (host > 1);
  arpLast = (base | host) - (host > 1);
  arp = {};
  arp.total = arpLast - arpFirst + 1;
  if (arpOwn >= arpFirst && arpOwn <= arpLast) --arp.total;
  arp.status = arp.total ? "Scanning" : "No other hosts";
  if (!arp.total) return true;

  if (!vlanId) {
    command(0x10);
    write8(SOCK0, SN_IR, 0xff);
    write8(SOCK0, SN_MR, 0x04); // MACRAW, socket 0
    if (!command(0x01) || read8(SOCK0, SN_SR) != 0x42) {
      command(0x10);
      return false;
    }
  }
  memset(arpFrame, 0, sizeof(arpFrame));
  memset(arpFrame, 0xff, 6);
  memcpy(arpFrame + 6, mac, 6);
  const uint8_t request[] = {0x08, 0x06, 0, 1, 0x08, 0, 6, 4, 0, 1};
  memcpy(arpFrame + 12, request, sizeof(request));
  memcpy(arpFrame + 22, mac, 6);
  memcpy(arpFrame + 28, net.address.ip, 4);
  arpNext = arpFirst;
  arpSending = false;
  arpAt = millis() - 30;
  arp.scanning = true;
  return true;
}

void stopArp() {
  if (!arp.scanning) return;
  if (!vlanId) command(0x10);
  arp.scanning = false;
  arp.status = "Stopped";
}

static void recordArp(const uint8_t *frame) {
  const uint8_t reply[] = {0x08, 0x06, 0, 1, 0x08, 0, 6, 4, 0, 2};
  if (memcmp(frame + 12, reply, sizeof(reply)) ||
      memcmp(frame + 32, mac, 6) || memcmp(frame + 38, net.address.ip, 4)) return;
  const uint32_t ip = ipv4Number(frame + 28);
  if (ip < arpFirst || ip > arpLast || ip >= arpNext || ip == arpOwn) return;

  for (uint16_t i = 0; i < arp.count; ++i) {
    if (!memcmp(neighbors[i].ip, frame + 28, 4) && !memcmp(neighbors[i].mac, frame + 22, 6)) return;
  }
  if (arp.count == arpCapacity) {
    arp.listFull = true;
    return;
  }
  ArpEntry &entry = neighbors[arp.count++];
  memcpy(entry.ip, frame + 28, 4);
  memcpy(entry.mac, frame + 22, 6);
}

static void receiveArp() {
  const uint16_t available = stable16(SN_RX_RSR);
  if (available < 2) return;
  const uint16_t ptr = read16(SOCK0, SN_RX_RD);
  uint8_t header[2], frame[42];
  chipRead(SOCK0_RX, ptr, header, sizeof(header));
  const uint16_t length = (uint16_t(header[0]) << 8) | header[1];
  if (length < sizeof(header) || length > available) return;
  const bool enough = length >= sizeof(header) + sizeof(frame);
  if (enough) chipRead(SOCK0_RX, ptr + sizeof(header), frame, sizeof(frame));
  write16(SOCK0, SN_RX_RD, ptr + length);
  write8(SOCK0, SN_CR, 0x40);
  if (enough) recordArp(frame);
}

static void serviceArp() {
  if (!net.link) {
    stopArp();
    arp.status = "Link down";
    return;
  }
  const uint32_t now = millis();
  if (!vlanId && read8(SOCK0, SN_CR)) return;
  if (arpSending) {
    const uint8_t irq = read8(SOCK0, SN_IR);
    if ((irq & 0x08) || (!(irq & 0x10) && now - arpAt >= 1000)) {
      stopArp();
      arp.status = "Send failed";
      return;
    }
    arpSending = !(irq & 0x10);
  }
  if (!vlanId) {
    receiveArp();
    if (arpSending || read8(SOCK0, SN_CR)) return;
  }
  if (arpNext == arpOwn) ++arpNext;
  if (arpNext > arpLast) {
    if (now - arpAt >= 800) {
      stopArp();
      arp.status = "Complete";
    }
    return;
  }
  if (now - arpAt < 30) return;
  for (uint8_t i = 0; i < 4; ++i) arpFrame[38 + i] = arpNext >> (24 - 8 * i);
  if (vlanId) {
    if (!queueTaggedFrame(arpFrame, sizeof(arpFrame))) return;
    arpAt = now;
    ++arp.sent;
    ++arpNext;
    return;
  }
  if (stable16(SN_TX_FSR) < sizeof(arpFrame)) return;
  const uint16_t ptr = read16(SOCK0, SN_TX_WR);
  chipWrite(SOCK0_TX, ptr, arpFrame, sizeof(arpFrame));
  write16(SOCK0, SN_TX_WR, ptr + sizeof(arpFrame));
  write8(SOCK0, SN_IR, 0x18);
  write8(SOCK0, SN_CR, 0x20);
  arpAt = millis();
  arpSending = true;
  ++arp.sent;
  ++arpNext;
}

const ArpStats &arpStats() { return arp; }
const ArpEntry &arpEntry(uint16_t index) { return neighbors[index]; }

static uint8_t portTarget[4], currentPort;
static uint32_t portStarted;
static uint16_t sourcePort;
static PortResult portResults[servicePortCount];
static char portHostname[254];
static bool ptrStarted;
static uint32_t ptrAt;
static uint8_t ptrQuery[48];
static size_t ptrQuerySize;

bool portTestRunning() { return testingPorts; }

const char *portHostName() { return portHostname; }

bool startPortTest(const uint8_t *ip) {
  if (!net.assigned || !net.link || pingRunning || testingPorts ||
      dhcpState != DhcpState::Idle) return false;
  stopArp();
  memcpy(portTarget, ip, sizeof(portTarget));
  for (auto &result : portResults) result = PortResult::Pending;
  currentPort = 0;
  portHostname[0] = '\0';
  ptrStarted = false;
  sourcePort = 49152 + esp_random() % 16384;
  testingPorts = true;
  return true;
}

void stopPortTest() {
  if (!testingPorts) return;
  if (portFd >= 0) {
    closesocket(portFd);
    portFd = -1;
  } else if (!vlanId) command(0x10);
  testingPorts = false;
}

PortResult portResult(uint8_t index) { return portResults[index]; }

static void servicePortPtr() {
  // Tagged and static networks use the Ethernet gateway as their local resolver.
  const uint8_t *dns = dhcpDns[0] ? dhcpDns : net.address.gateway;
  if (!dns[0]) {
    stopPortTest();
    return;
  }
  if (!ptrStarted) {
    ptrStarted = true;
    ptrAt = millis();
    ptrQuerySize = makePtrQuery(ptrQuery, static_cast<uint16_t>(esp_random()), portTarget);
    if (vlanId) {
      portFd = openTaggedSocket(SOCK_DGRAM, IPPROTO_UDP);
      const auto peer = endpoint(dns, 53);
      if (portFd < 0 || connect(portFd, reinterpret_cast<const sockaddr *>(&peer), sizeof(peer)) != 0 ||
          send(portFd, ptrQuery, ptrQuerySize, 0) != static_cast<int>(ptrQuerySize)) stopPortTest();
    } else {
      write8(SOCK0, SN_IR, 0xff);
      write8(SOCK0, SN_MR, 0x02);
      write16(SOCK0, SN_PORT, 49152 + esp_random() % 16384);
      if (!command(0x01) || read8(SOCK0, SN_SR) != 0x22) {
        stopPortTest();
        return;
      }
      chipWrite(SOCK0, SN_DIPR, dns, 4);
      write16(SOCK0, SN_DPORT, 53);
      const uint16_t pos = read16(SOCK0, SN_TX_WR);
      chipWrite(SOCK0_TX, pos, ptrQuery, ptrQuerySize);
      write16(SOCK0, SN_TX_WR, pos + ptrQuerySize);
      write8(SOCK0, SN_CR, 0x20);
    }
    return;
  }
  if (millis() - ptrAt >= 1500) {
    stopPortTest();
    return;
  }
  int received = 0;
  if (vlanId) {
    received = recv(portFd, packet, sizeof(packet), 0);
  } else if (!read8(SOCK0, SN_CR) && stable16(SN_RX_RSR) >= 8) {
    const uint16_t pos = read16(SOCK0, SN_RX_RD);
    uint8_t header[8];
    chipRead(SOCK0_RX, pos, header, sizeof(header));
    const uint16_t size = dnsWord(header, 6);
    if (uint32_t(size) + sizeof(header) > stable16(SN_RX_RSR)) return;
    if (size <= sizeof(packet) && !memcmp(header, dns, 4) && dnsWord(header, 4) == 53) {
      chipRead(SOCK0_RX, pos + sizeof(header), packet, size);
      received = size;
    }
    write16(SOCK0, SN_RX_RD, pos + sizeof(header) + size);
    write8(SOCK0, SN_CR, 0x40);
  }
  if (received > 0 && parsePtrReply(packet, received, ptrQuery, ptrQuerySize,
                                    portHostname, sizeof(portHostname))) stopPortTest();
  else portHostname[0] = '\0';
}

static void servicePortTest() {
  if (currentPort == servicePortCount) {
    if (net.link) servicePortPtr();
    else stopPortTest();
    return;
  }
  if (!net.link) {
    for (uint8_t i = currentPort; i < servicePortCount; ++i) portResults[i] = PortResult::Error;
    stopPortTest();
    return;
  }
  auto &result = portResults[currentPort];
  if (vlanId) {
    if (result == PortResult::Pending) {
      portFd = openTaggedSocket(SOCK_STREAM, IPPROTO_TCP);
      if (portFd < 0) result = PortResult::Error;
      else {
        const auto address = endpoint(portTarget, servicePorts[currentPort]);
        if (connect(portFd, reinterpret_cast<const sockaddr *>(&address), sizeof(address)) == 0) {
          result = PortResult::Open;
        } else if (errno == EINPROGRESS) {
          portStarted = millis();
          result = PortResult::Testing;
          return;
        } else result = errno == ECONNREFUSED ? PortResult::Closed : PortResult::Error;
      }
    } else {
      fd_set writable;
      FD_ZERO(&writable);
      FD_SET(portFd, &writable);
      timeval wait{};
      const int ready = select(portFd + 1, nullptr, &writable, nullptr, &wait);
      if (ready > 0) {
        int error;
        socklen_t size = sizeof(error);
        if (getsockopt(portFd, SOL_SOCKET, SO_ERROR, &error, &size) < 0) result = PortResult::Error;
        else if (!error) result = PortResult::Open;
        else if (error == ECONNREFUSED) result = PortResult::Closed;
        else if (error == ETIMEDOUT) result = PortResult::Timeout;
        else result = PortResult::Error;
      } else if (ready < 0) result = PortResult::Error;
      else if (millis() - portStarted >= 1800) result = PortResult::Timeout;
      else return;
    }
    if (portFd >= 0) closesocket(portFd);
    portFd = -1;
    ++currentPort;
    return;
  }
  if (result == PortResult::Pending) {
    write8(SOCK0, SN_IR, 0xff);
    write8(SOCK0, SN_MR, 1); // TCP
    write16(SOCK0, SN_PORT, sourcePort++);
    if (sourcePort < 49152) sourcePort = 49152;
    if (command(0x01) && read8(SOCK0, SN_SR) == 0x13) {
      chipWrite(SOCK0, SN_DIPR, portTarget, sizeof(portTarget));
      write16(SOCK0, SN_DPORT, servicePorts[currentPort]);
      portStarted = millis();
      write8(SOCK0, SN_CR, 0x04); // CONNECT
      result = PortResult::Testing;
      return;
    }
    result = PortResult::Error;
  } else {
    const uint8_t status = read8(SOCK0, SN_SR);
    const uint8_t irq = read8(SOCK0, SN_IR);
    if (status == 0x17 || (irq & 1)) result = PortResult::Open;
    else if ((irq & 8) || millis() - portStarted >= 1800) result = PortResult::Timeout;
    else if (status == 0) result = PortResult::Closed;
    else return;
  }
  if (result == PortResult::Open) command(0x08); // Send FIN before releasing the socket.
  command(0x10);
  ++currentPort;
}

static unsigned dhcpMessage(const uint8_t *frame, size_t length) {
  if (length < 14 + 20 + 8 + 240 || frame[12] != 8 || frame[13] != 0 ||
      (frame[14] >> 4) != 4 || frame[23] != 17) return 0;
  const size_t udp = 14 + (frame[14] & 15) * 4;
  if (udp < 34 || length < udp + 8 + 240) return 0;
  if (frame[udp] || frame[udp + 2] ||
      !((frame[udp + 1] == 67 && frame[udp + 3] == 68) ||
        (frame[udp + 1] == 68 && frame[udp + 3] == 67))) return 0;
  size_t option = udp + 8 + 240;
  while (option < length) {
    const unsigned code = frame[option++];
    if (code == 255) break;
    if (code == 0) continue;
    if (option == length) break;
    const unsigned size = frame[option++];
    if (option + size > length) break;
    if (code == 53 && size == 1) return frame[option];
    option += size;
  }
  return 0;
}

static bool logVlanArp(const char *direction, const uint8_t *frame, size_t length) {
  if (length < 42 || frame[12] != 8 || frame[13] != 6 || frame[14] != 0 ||
      frame[15] != 1 || frame[16] != 8 || frame[17] != 0 || frame[18] != 6 || frame[19] != 4) return false;
  // A scan can emit hundreds of requests. Log only ordinary traffic and gateway ARP.
  if (arp.scanning && memcmp(frame + 28, net.address.gateway, 4) &&
      memcmp(frame + 38, net.address.gateway, 4)) return false;
  Serial.printf("VLAN %u ARP %s op=%u ", vlanId, direction, (frame[20] << 8) | frame[21]);
  printIP(frame + 28);
  Serial.print(" -> ");
  printIP(frame + 38);
  Serial.printf(" src=%02X:%02X:%02X:%02X:%02X:%02X\n",
                frame[6], frame[7], frame[8], frame[9], frame[10], frame[11]);
  return true;
}

static void serviceVlan() {
  if (!vlanReady) return;
  updateTaggedLink(net.link);
  NetworkConfig address{};
  const bool assigned = taggedAddress(address);
  if (assigned && (!net.assigned || memcmp(&net.address, &address, sizeof(address)))) {
    Serial.print("PING READY: ping -n 4 ");
    printIP(address.ip);
    Serial.println();
  }
  net.assigned = assigned;
  net.address = address;
  net.status = assigned ? "" : net.link ? "VLAN: waiting for IP" : "VLAN: no link";
  if (net.link && millis() - vlanReportAt >= 5000) {
    Serial.printf("VLAN %u RX: %lu frames, %lu matching VLAN\n", vlanId,
                  static_cast<unsigned long>(vlanRxFrames), static_cast<unsigned long>(vlanRxMatching));
    vlanReportAt = millis();
  }
  if (!net.link || read8(SOCK0, SN_CR)) return;

  const uint16_t available = stable16(SN_RX_RSR);
  if (available >= 2) {
    const uint16_t ptr = read16(SOCK0, SN_RX_RD);
    uint8_t size[2], header[18];
    chipRead(SOCK0_RX, ptr, size, 2);
    const uint16_t length = (uint16_t(size[0]) << 8) | size[1];
    if (length >= 2 && length <= available) {
      ++vlanRxFrames;
      uint8_t *frame = nullptr;
      if (length >= 20 && length <= 1520) {
        chipRead(SOCK0_RX, ptr + 2, header, sizeof(header));
        const uint16_t vid = ((header[14] & 0x0f) << 8) | header[15];
        const bool ipv4 = header[16] == 8 && (header[17] == 0 || header[17] == 6);
        if (header[12] == 0x81 && header[13] == 0 && vid == vlanId) ++vlanRxMatching;
        const uint8_t broadcast[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
        const bool addressedHere = !memcmp(header, mac, sizeof(mac)) ||
                                   !memcmp(header, broadcast, sizeof(broadcast));
        if (header[12] == 0x81 && header[13] == 0 && vid == vlanId && ipv4 && addressedHere) {
          frame = static_cast<uint8_t *>(malloc(length - 6));
          if (frame) {
            memcpy(frame, header, 12);
            memcpy(frame + 12, header + 16, 2);
            chipRead(SOCK0_RX, ptr + 20, frame + 14, length - 20);
          }
        }
      }
      write16(SOCK0, SN_RX_RD, ptr + length);
      write8(SOCK0, SN_CR, 0x40);
      if (frame) {
        if (const unsigned message = dhcpMessage(frame, length - 6)) {
          Serial.printf("VLAN %u DHCP RX message %u\n", vlanId, message);
        }
        logVlanArp("RX", frame, length - 6);
        if (arp.scanning && length - 6 >= 42) recordArp(frame);
        inputTaggedFrame(frame, length - 6);
      }
    }
  }
  if (read8(SOCK0, SN_CR)) return;
  if (vlanSending) {
    const uint8_t irq = read8(SOCK0, SN_IR);
    if (!(irq & 0x18) && millis() - vlanSentAt < 1000) return;
    if (vlanDhcpTx) Serial.printf("VLAN %u DHCP TX %s\n", vlanId, irq & 0x10 ? "SEND_OK" : "failed");
    if (vlanArpTx) Serial.printf("VLAN %u ARP TX %s\n", vlanId, irq & 0x10 ? "SEND_OK" : "failed");
    vlanSending = false;
  }
  static uint8_t frame[1518];
  uint16_t length;
  if (!peekTaggedFrame(frame, length)) return;
  const uint16_t txLength = max<uint16_t>(length + 4, 64);
  if (stable16(SN_TX_FSR) < txLength) return;
  vlanArpTx = logVlanArp("TX", frame, length);
  const unsigned message = dhcpMessage(frame, length);
  vlanDhcpTx = message != 0;
  if (vlanDhcpTx) Serial.printf("VLAN %u DHCP TX message %u\n", vlanId, message);
  memmove(frame + 16, frame + 12, length - 12);
  frame[12] = 0x81;
  frame[13] = 0;
  frame[14] = vlanId >> 8;
  frame[15] = vlanId;
  const uint16_t ptr = read16(SOCK0, SN_TX_WR);
  memset(frame + length + 4, 0, txLength - length - 4);
  chipWrite(SOCK0_TX, ptr, frame, txLength);
  write16(SOCK0, SN_TX_WR, ptr + txLength);
  write8(SOCK0, SN_IR, 0x18);
  write8(SOCK0, SN_CR, 0x20);
  vlanSentAt = millis();
  vlanSending = true;
  popTaggedFrame();
}

void serviceNetwork() {
  static uint32_t lastLinkRead;
  if (millis() - lastLinkRead >= 200) {
    const uint8_t phy = read8(COMMON, 0x002E);
    net.link = read8(COMMON, 0x0039) == 0x04 && (phy & 1);
    net.speed100 = phy & 2;
    net.fullDuplex = phy & 4;
    lastLinkRead = millis();
  }
  if (vlanId) serviceVlan();
  if (pingRunning) {
    if (vlanId) serviceTaggedPing();
    else servicePing();
  }
  else if (arp.scanning) serviceArp();
  else if (testingPorts) servicePortTest();
  else if (!vlanId) serviceDhcp();
}

const NetworkState &networkState() { return net; }
const PingStats &pingStats() { return stats; }
