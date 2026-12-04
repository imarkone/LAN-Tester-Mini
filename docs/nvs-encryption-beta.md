# NVS encryption beta

This branch is for a new Waveshare ESP32-C5-Touch-LCD-2.8 with at least 8 MiB of flash. The Wi-Fi profiles and the shared web / setup hotspot password use an AES-XTS encrypted NVS partition. Other settings keep their existing storage. The beta starts with an empty profile list on a new unit.

The firmware only reads an existing HMAC key. If the partition or key is unavailable, the setup hotspot can run with a temporary password, but credential saves fail. Serial reports the factory MAC, the expected HMAC slot and the storage status. The beta performs no migration of old credentials.

## Build

Use Arduino-ESP32 3.3.12 and the same Waveshare libraries as the main sketch. Select **ESP32C5 Dev Module**, **USB CDC On Boot: Enabled**, **PSRAM: Enabled** and **Flash Size: 8MB**. The sketch's `partitions.csv` overrides the menu partition layout and reserves `nvs_secure` at `0x400000`. The app slots and the default NVS retain their offsets. This layout omits the flash core-dump partition because a crash dump can contain decrypted credentials from RAM.

```powershell
arduino-cli compile --fqbn "esp32:esp32:esp32c5:CDCOnBoot=cdc,PartitionScheme=no_fs,PSRAM=enabled,FlashSize=8M" --libraries "<Waveshare>/examples/arduino/libraries" Codex_LanTester
```

## Provision and test on the new C5

1. Attach only the new C5. Check its factory MAC and the eFuse summary with the Espressif tools before any provisioning. If the serial port number changes, identify the board by MAC again. Flash the beta with the ordinary sketch upload and leave **Erase All Flash Before Sketch Upload** disabled.
2. With no key provisioned, confirm that serial reports `Secure NVS: HMAC key not provisioned` and that a Wi-Fi profile save fails. Compare the factory MAC in the serial output with the MAC of the new board.
3. After explicit approval for that MAC, provision a fresh device-specific key with the Espressif eFuse tool. This beta expects **HMAC_UP** in **BLOCK_KEY0**. Check that the selected block is unused before provisioning. If it is occupied, stop and select a different slot in the beta before proceeding. A provisioned eFuse key cannot be erased.
4. Restart and confirm that serial reports `Secure NVS: ready`. On an isolated test hotspot, save an SSID and a disposable Wi-Fi password using **WI-FI → ADD WI-FI → SAVE & JOIN**. Confirm that the tester joins and receives an IP.
5. Power cycle the tester. Confirm the saved SSID appears and the tester joins again without re-entering the password.
6. Upload the same beta again through the USB serial port with the same partition layout and flash erase disabled. Confirm that it still reports `Secure NVS: ready` and rejoins the test hotspot using the saved profile. Confirm that the web / setup hotspot password persists too.
7. For an at-rest check, read the raw flash of this disposable test unit and verify that the exact test password marker is absent from both `nvs_secure` and the default NVS region. Record only pass/fail and keep key files and raw dumps out of the repository.

The HMAC key protects credentials against casual extraction from a raw flash copy. Network traffic still uses the existing HTTP management interface. This beta leaves device-wide Flash Encryption and Secure Boot outside the test.

[ESP32-C5 NVS Encryption](https://docs.espressif.com/projects/esp-idf/en/stable/esp32c5/api-reference/storage/nvs_encryption.html) · [ESP32-C5 eFuse tool](https://docs.espressif.com/projects/esptool/en/latest/esp32c5/espefuse/index.html)
