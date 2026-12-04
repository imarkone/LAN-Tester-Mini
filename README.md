# LAN Tester Mini

**A pocket Ethernet tester built from two off-the-shelf boards: a Waveshare ESP32-C5-Touch-LCD-2.8 and a W5500 Ethernet module.** Plug them together with jumper leads and mount them in the [3D-printed case](hardware/case/README.md). No electronics soldering required. Choose the C5 kit with the included 3.7 V battery for portable use.

<p align="center">
  <img src="docs/images/lan-tester-mini-banner.png" alt="LAN Tester Mini: ESP32-C5 Touch LCD 2.8 plus W5500 Ethernet, with plug-in wiring, an optional battery kit, and a 3D-printed case" width="900">
</p>

### What it can do

| | |
| --- | --- |
| **Static IP & DHCP** | Set IPv4, subnet mask and gateway, or obtain and renew a DHCP lease. |
| **Tagged VLAN** | Test untagged traffic or one 802.1Q VLAN at a time. |
| **Ping & traceroute** | Run continuous ICMP ping and trace the route to a target. |
| **ARP scan & TCP checks** | Discover local devices and check common TCP services. |
| **DNS lookup** | Resolve hostnames and run reverse lookups. |
| **Switch discovery** | Read LLDP details when the connected port advertises them. |
| **Wi-Fi remote setup & testing** | Configure Ethernet and run diagnostics from a phone or laptop. Wired tests run through the W5500. |

[Build it](#build) · [See the wiring](#wiring) · [Download the case files](hardware/case/README.md)

<p align="center">
  <img src="docs/images/hero.jpg" alt="Assembled LAN Tester Mini with an RJ45 patch cable and USB-C connected" width="640">
</p>

| Ping | DHCP | ARP scan | Static IP |
| :---: | :---: | :---: | :---: |
| <img src="docs/images/ping.jpg" alt="Continuous ping" width="200"> | <img src="docs/images/dhcp.jpg" alt="DHCP lease" width="200"> | <img src="docs/images/arp.jpg" alt="ARP discovery" width="200"> | <img src="docs/images/static_ip.jpg" alt="Static IP keypad" width="200"> |

## No-soldering design

Every electrical connection is a plug-in connector, so the tester can be built with a screwdriver and taken apart again:

- **Ethernet**: the W5500 module connects to the ESP32-C5 board with plug-in jumper cables, Dupont sockets on the W5500 side (see [Wiring](#wiring)).
- **Battery and speaker**: plug into the board's own BAT and SPK connectors.
- **Case**: the board sits on M2.5 screws, the display frame and the W5500 cover snap on, and the cover is held by two M3 screws. Details in [`hardware/case`](hardware/case/README.md).

The only hot tool in the build is a soldering iron tip used to press four brass heat-set inserts into the printed case. No electronics soldering.

<p align="center">
  <img src="docs/images/side_buttons.jpg" alt="Side view with TF card slot and three printed button plungers" width="520">
</p>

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
2. Download the [Waveshare board repository](https://github.com/waveshareteam/ESP32-C5-Touch-LCD-2.8). Add its `examples/arduino/libraries` folder to the Arduino library search path for the bundled LVGL 8.4.0 and `board_config`. The sketch's `build_opt.h` selects a smaller LVGL memory pool to leave room for Wi-Fi.
3. Open `Codex_LanTester/Codex_LanTester.ino`, select **ESP32C5 Dev Module**, enable **USB CDC On Boot**, and select **No FS 4MB (2MB APP x2)** as the partition scheme. Select the board's serial port and upload.

For Arduino CLI, pass the path to the Waveshare library directory:

```text
arduino-cli compile --fqbn esp32:esp32:esp32c5:CDCOnBoot=cdc,PartitionScheme=no_fs --libraries PATH_TO_WAVESHARE_ARDUINO_LIBRARIES Codex_LanTester
```

### LVGL PSRAM beta

The device and web INFO pages show firmware version `0.3.4-beta`. During hands-on testing, both swipe rows responded to a single gesture, and PING opened only after a tap. The first swipe of the bottom row hesitated briefly. Subsequent swipes felt comparable to the build with the LVGL pool in internal RAM.

Build this branch with **PSRAM Enabled** (`PSRAM=enabled` in the Arduino CLI board options). The 64 KiB LVGL object and scratch pool prefers PSRAM and falls back to internal RAM. The main LCD draw buffer stays in internal RAM. Landscape rotation can pass pixels from the PSRAM scratch buffer to the Waveshare driver, which transfers them synchronously through the SPI FIFO.

On USB serial at 115200 baud, check for `LVGL pool: 65536 bytes (PSRAM)` at boot. Send `M` to sample internal RAM and its largest free block. Send `U` before and after a test to collect touch polling gaps, read errors, LCD flush times, and free space inside the LVGL pool. Each `U` resets the touch and flush counters. On the display, exercise both swipe rows and tap PING. On the web, run **SWITCH → DETECT → WI-FI** and confirm that the port and saved networks appear.

## Use

- On **IP**, use **DHCP ON/OFF** to switch modes. DHCP shows the current lease and a **RENEW** button. With DHCP off, swipe the large address area to edit the static IP, mask, and gateway, then use **APPLY** on the keypad. Presets advance to the next octet and **<** deletes a digit.
- Select **PING**, enter a target, and tap **START**. **CANCEL** stops the test and keeps the target.
- From **PING**, tap **ARP** while ping is stopped to discover devices on the local subnet. Scroll the results to see IP and MAC addresses. **CANCEL** returns to the ping editor.
- Tap a device in the ARP list to check TCP ports 80 and 443 (WEB), 22 (SSH), 3389 (RDP), and 445 (Samba). Selecting a device stops any active ARP scan and keeps its results. **BACK** returns to the list.
- The top two lines show link state, negotiated speed (10 or 100 Mb/s), duplex mode, mask, and gateway. The orange bar beside the static address marks the swipe area for IP, mask, and gateway editing.

## Wi-Fi management

1. Swipe the bottom row left from the orange marker to reveal **WI-FI**, **WEB**, and **INFO**.
2. Under **WI-FI**, tap **START SETUP AP**. The screen shows the hotspot name. **WEB** shows the setup URL and the generated 13-character password, which is also the hotspot password.
3. Join the hotspot from a phone or laptop and open `http://10.10.34.1/`. Log in as `foton` with the password shown under **WEB**. If the hotspot was saved on your phone from an earlier firmware version, forget it and reconnect with the new password.
4. To enable remote management, enter the management Wi-Fi SSID and password in the setup page. After the tester connects, **WEB** shows its Wi-Fi address. Join the management network, open that address, and use **W5500 Ethernet** to save and apply changes. Turn off the setup hotspot once it is no longer needed.

The web server runs over the ESP32 Wi-Fi interface. Ethernet changes apply only to W5500 and leave Wi-Fi settings alone. The management page uses HTTP with Digest authentication. Use it on a trusted management network. The device generates its password locally, and Wi-Fi credentials are stored on the tester.

The **ARP / PING / INFO** page shows a snapshot of the results from the tester. Use **Refresh** to get the latest results. **INFO** shows the firmware version, measured battery voltage, ambient temperature, and Wi-Fi RSSI and channel when available. **WI-FI** labels an associated station as **SSID UP**. The setup hotspot can remain on while the station is connected until you tap **STOP SETUP AP**.

## VLAN

Open **VLAN** on the display, or **IP / VLAN** in the Wi-Fi web interface. Use **Untagged** on an access port. For a trunk port, select **Tagged** and enter an allowed 802.1Q VLAN ID from 1 to 4094. The tester uses one tagged VLAN at a time. The Wi-Fi management connection is separate from the test VLAN.

On the display, the full-width keypad enters the VLAN ID directly. **DEL** removes a digit and **APPLY** commits the mode and ID. Orange text marks the active tab in the bottom row.

When a compatible speaker is connected to the board's speaker socket, accepted taps play a short click. An out-of-range IPv4 octet or VLAN ID plays a descending two-note cue.

## Enclosure

A 3D-printable case (STL, STEP and the parametric CadQuery source) is in [`hardware/case`](hardware/case/README.md).

## Attribution

The display and touch integration is adapted from the [Waveshare Arduino LVGL example](https://github.com/waveshareteam/ESP32-C5-Touch-LCD-2.8/tree/main/examples/arduino/examples/06_lvgl_demo). The project includes the upstream Apache 2.0 license. Waveshare board libraries and LVGL are obtained separately from the linked repository.

The audio clock coefficients and codec power sequence follow the [Espressif ES8311 BSP](https://github.com/espressif/esp-bsp/tree/master/components/es8311).
