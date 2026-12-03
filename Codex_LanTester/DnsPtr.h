#pragma once

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

inline size_t makeAddressQuery(uint8_t *packet, uint16_t id, const char *host) {
  const size_t total = strlen(host);
  if (!total || total > 253) return 0;
  memset(packet, 0, 12);
  packet[0] = id >> 8;
  packet[1] = id;
  packet[2] = packet[5] = 1;
  size_t pos = 12;
  while (*host) {
    const size_t length = strcspn(host, ".");
    if (!length || length > 63 || *host == '-' || host[length - 1] == '-') return 0;
    packet[pos++] = length;
    for (size_t i = 0; i < length; ++i) {
      const char ch = host[i];
      if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
            (ch >= '0' && ch <= '9') || ch == '-')) return 0;
      packet[pos++] = ch;
    }
    host += length;
    if (*host == '.') ++host;
  }
  constexpr uint8_t suffix[] = {0, 0, 1, 0, 1};
  memcpy(packet + pos, suffix, sizeof(suffix));
  return pos + sizeof(suffix);
}

inline uint16_t dnsWord(const uint8_t *packet, size_t offset) {
  return (uint16_t(packet[offset]) << 8) | packet[offset + 1];
}

inline size_t makePtrQuery(uint8_t *packet, uint16_t id, const uint8_t *ip) {
  memset(packet, 0, 12);
  packet[0] = id >> 8;
  packet[1] = id;
  packet[2] = 1; // Recursion desired.
  packet[5] = 1;
  size_t pos = 12;
  for (int octet = 3; octet >= 0; --octet) {
    char label[4];
    const size_t length = snprintf(label, sizeof(label), "%u", ip[octet]);
    packet[pos++] = length;
    memcpy(packet + pos, label, length);
    pos += length;
  }
  constexpr uint8_t suffix[] = {7, 'i','n','-','a','d','d','r', 4, 'a','r','p','a', 0, 0, 12, 0, 1};
  memcpy(packet + pos, suffix, sizeof(suffix));
  return pos + sizeof(suffix);
}

// Advance past a DNS name, following bounded compression pointers for display.
inline bool readDnsName(const uint8_t *packet, size_t length, size_t &pos,
                        char *name = nullptr, size_t capacity = 0) {
  size_t cursor = pos, written = 0;
  bool jumped = false;
  for (size_t step = 0; cursor < length && step < 128; ++step) {
    const uint8_t label = packet[cursor++];
    if (!label) {
      if (!jumped) pos = cursor;
      if (name) name[written] = '\0';
      return true;
    }
    if ((label & 0xc0) == 0xc0) {
      if (cursor >= length) return false;
      const size_t pointer = (size_t(label & 0x3f) << 8) | packet[cursor++];
      if (pointer >= cursor - 2) return false;
      if (!jumped) pos = cursor;
      jumped = true;
      cursor = pointer;
      continue;
    }
    if (label > 63 || label > length - cursor) return false;
    if (name) {
      if (written + (written != 0) + label >= capacity) return false;
      if (written) name[written++] = '.';
      for (uint8_t i = 0; i < label; ++i) {
        const uint8_t ch = packet[cursor + i];
        if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
              (ch >= '0' && ch <= '9') || ch == '-' || ch == '_')) return false;
        name[written++] = ch;
      }
    }
    cursor += label;
  }
  return false;
}

inline bool parsePtrReply(const uint8_t *packet, size_t length, const uint8_t *query,
                          size_t queryLength, char *name, size_t capacity) {
  if (length < queryLength || dnsWord(packet, 0) != dnsWord(query, 0) ||
      (dnsWord(packet, 2) & 0xfa0f) != 0x8000 || dnsWord(packet, 4) != 1 ||
      memcmp(packet + 12, query + 12, queryLength - 12)) return false;
  size_t pos = queryLength;
  for (uint16_t remaining = dnsWord(packet, 6); remaining; --remaining) {
    if (!readDnsName(packet, length, pos) || length - pos < 10) return false;
    const uint16_t type = dnsWord(packet, pos), cls = dnsWord(packet, pos + 2);
    const size_t size = dnsWord(packet, pos + 8);
    pos += 10;
    if (size > length - pos) return false;
    if (type == 12 && cls == 1) {
      const size_t end = pos + size;
      return readDnsName(packet, length, pos, name, capacity) && pos == end && name[0];
    }
    pos += size;
  }
  return false;
}
