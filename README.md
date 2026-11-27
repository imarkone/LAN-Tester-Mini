# LAN Tester Mini

A handheld Ethernet diagnostic tool built with a Waveshare ESP32-C5-Touch-LCD-2.8 and a W5500 SPI Ethernet module. Its 320 × 240 touch interface supports DHCP, static IPv4 settings, continuous ICMP ping, ARP discovery, and TCP service checks.

## Wiring

| W5500 | ESP32-C5 |
| --- | --- |
| SCK | GPIO2 |
| MOSI | GPIO11 |
| MISO | GPIO12 |
| CS | GPIO3 |
| 3.3 V | 3V3 |
| GND | GND |

The tested wiring uses 3.3 V power and leaves RST and INT disconnected. The firmware uses USB CDC for serial output because the W5500 uses GPIO11 and GPIO12.

## Build

1. Install the Espressif Arduino-ESP32 board package, version 3.3.12.
2. Download the [Waveshare board repository](https://github.com/waveshareteam/ESP32-C5-Touch-LCD-2.8). Add its `examples/arduino/libraries` folder to the Arduino library search path, including the bundled LVGL 8.4.0, `lv_conf.h`, and `board_config`.
3. Open `Codex_LanTester/Codex_LanTester.ino`, select **ESP32C5 Dev Module**, enable **USB CDC On Boot**, select the board's serial port, and upload.

For Arduino CLI, pass the path to the Waveshare library directory:

```text
arduino-cli compile --fqbn esp32:esp32:esp32c5:CDCOnBoot=cdc --libraries PATH_TO_WAVESHARE_ARDUINO_LIBRARIES Codex_LanTester
```

## Use

- Select **DHCP** to obtain an IP address, mask, and gateway. To configure a static address, tap **IP**, swipe the large address area to edit the mask and gateway, then tap **APPLY**.
- Select **PING**, enter a target, and tap **START**. **CANCEL** stops the test and keeps the target.
- From **PING**, tap **ARP** while ping is stopped to discover devices on the local subnet. Scroll the results to see IP and MAC addresses. **CANCEL** returns to the ping editor.
- Tap a device in the ARP list to check TCP ports 80 and 443 (WEB), 22 (SSH), 3389 (RDP), and 445 (Samba). Selecting a device stops any active ARP scan and keeps its results. **BACK** returns to the list.
- The top two lines show link state, negotiated speed (10 or 100 Mb/s), duplex mode, mask, and gateway. The orange bar beside the static address marks the swipe area for IP, mask, and gateway editing.

## Attribution

The display and touch integration is adapted from the [Waveshare Arduino LVGL example](https://github.com/waveshareteam/ESP32-C5-Touch-LCD-2.8/tree/main/examples/arduino/examples/06_lvgl_demo). The project includes the upstream Apache 2.0 license. Waveshare board libraries and LVGL are obtained separately from the linked repository.
