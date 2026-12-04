#include "SecureManagementStorage.h"

#include <Arduino.h>
#include <esp_mac.h>
#include <mbedtls/platform_util.h>
#include <nvs.h>
#include <nvs_sec_provider.h>

namespace SecureManagementStorage {
static constexpr char partition[] = "nvs_secure";
static constexpr char profilesKey[] = "wifi-profiles";
static constexpr char accessKey[] = "access-key-v3";
static constexpr hmac_key_id_t keySlot = HMAC_KEY0;
static nvs_handle_t handle;
static bool ready;

bool begin() {
  uint8_t mac[6]{};
  if (esp_efuse_mac_get_default(mac) == ESP_OK) {
    Serial.printf("Secure NVS beta: factory MAC %02X:%02X:%02X:%02X:%02X:%02X, HMAC slot %u\n",
                  mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], unsigned(keySlot));
  }
  if (!esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_NVS, partition)) {
    Serial.println("Secure NVS: missing nvs_secure partition");
    return false;
  }
  const nvs_sec_config_hmac_t config{keySlot};
  nvs_sec_scheme_t *scheme = nullptr;
  esp_err_t error = nvs_sec_provider_register_hmac(&config, &scheme);
  if (error == ESP_OK) {
    nvs_sec_cfg_t keys{};
    // Read an existing key only. Provisioning is deliberately outside firmware.
    error = nvs_flash_read_security_cfg_v2(scheme, &keys);
    if (error == ESP_OK) error = nvs_flash_secure_init_partition(partition, &keys);
    mbedtls_platform_zeroize(&keys, sizeof(keys));
    nvs_sec_provider_deregister(scheme);
  }
  if (error == ESP_OK) error = nvs_open_from_partition(partition, "ltt-management", NVS_READWRITE, &handle);
  ready = error == ESP_OK;
  if (ready) Serial.println("Secure NVS: ready");
  else if (error == ESP_ERR_NVS_SEC_HMAC_KEY_NOT_FOUND) Serial.println("Secure NVS: HMAC key not provisioned");
  else Serial.printf("Secure NVS: unavailable (%s, 0x%X)\n", esp_err_to_name(error), unsigned(error));
  return ready;
}

bool readProfiles(void *data, size_t size) {
  size_t storedSize = 0;
  return ready && nvs_get_blob(handle, profilesKey, nullptr, &storedSize) == ESP_OK &&
         storedSize == size && nvs_get_blob(handle, profilesKey, data, &storedSize) == ESP_OK;
}

bool writeProfiles(const void *data, size_t size) {
  return ready && nvs_set_blob(handle, profilesKey, data, size) == ESP_OK && nvs_commit(handle) == ESP_OK;
}

bool readAccessKey(char *data, size_t capacity) {
  return ready && nvs_get_str(handle, accessKey, data, &capacity) == ESP_OK;
}

bool writeAccessKey(const char *data) {
  return ready && nvs_set_str(handle, accessKey, data) == ESP_OK && nvs_commit(handle) == ESP_OK;
}
}
