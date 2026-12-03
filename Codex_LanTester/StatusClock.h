#pragma once

#include <Arduino.h>
#include <Wire.h>
#include <esp_sntp.h>
#include <sys/time.h>

namespace StatusClock {
constexpr char localZone[] = "CET-1CEST,M3.5.0,M10.5.0/3";
constexpr uint8_t rtcAddress = 0x51;
constexpr uint8_t rtcValidMarker = 0xa5;
constexpr time_t earliestValid = 1735689600;
static bool ntpStarted;

inline uint8_t bcd(int value) { return (value / 10 << 4) | (value % 10); }
inline int decimal(uint8_t value) { return (value >> 4) * 10 + (value & 0x0f); }

inline void begin() {
  setenv("TZ", "UTC0", 1);
  tzset();
  Wire.beginTransmission(rtcAddress);
  Wire.write(0x03);
  if (Wire.endTransmission(false) == 0 &&
      Wire.requestFrom(rtcAddress, uint8_t(8)) == 8) {
    const int marker = Wire.read();
    uint8_t data[7];
    for (auto &byte : data) byte = Wire.read();
    if (marker == rtcValidMarker && !(data[0] & 0x80)) {
      tm utc{};
      utc.tm_sec = decimal(data[0] & 0x7f);
      utc.tm_min = decimal(data[1] & 0x7f);
      utc.tm_hour = decimal(data[2] & 0x3f);
      utc.tm_mday = decimal(data[3] & 0x3f);
      utc.tm_mon = decimal(data[5] & 0x1f) - 1;
      utc.tm_year = 100 + decimal(data[6]);
      if (utc.tm_sec < 60 && utc.tm_min < 60 && utc.tm_hour < 24 &&
          utc.tm_mday >= 1 && utc.tm_mday <= 31 && utc.tm_mon >= 0 &&
          utc.tm_mon < 12 && utc.tm_year <= 199) {
        const timeval time{mktime(&utc), 0};
        if (time.tv_sec >= earliestValid) {
          settimeofday(&time, nullptr);
          Serial.println("Clock: restored from RTC");
        }
      }
    }
  }
  setenv("TZ", localZone, 1);
  tzset();
}

inline void service(bool wifiConnected) {
  if (wifiConnected && !ntpStarted) {
    configTzTime(localZone, "pool.ntp.org", "time.cloudflare.com");
    ntpStarted = true;
  }
  if (!ntpStarted || esp_sntp_get_sync_status() != SNTP_SYNC_STATUS_COMPLETED) return;
  const time_t now = time(nullptr);
  tm utc{};
  if (now < earliestValid || !gmtime_r(&now, &utc) || utc.tm_year > 199) return;
  const uint8_t data[] = {rtcValidMarker, bcd(utc.tm_sec), bcd(utc.tm_min), bcd(utc.tm_hour),
                          bcd(utc.tm_mday), bcd(utc.tm_wday), bcd(utc.tm_mon + 1),
                          bcd(utc.tm_year - 100)};
  Wire.beginTransmission(rtcAddress);
  Wire.write(0x03);
  Wire.write(data, sizeof(data));
  Serial.println(Wire.endTransmission() == 0 ? "Clock: NTP synchronized, RTC updated" :
                                              "Clock: NTP synchronized, RTC write failed");
}

inline void format(char (&clock)[6]) {
  const time_t now = time(nullptr);
  tm local{};
  if (now < earliestValid || !localtime_r(&now, &local)) {
    memcpy(clock, "--:--", sizeof(clock));
  } else {
    strftime(clock, sizeof(clock), "%H:%M", &local);
  }
}
}
