#pragma once

#include <stddef.h>

namespace SecureManagementStorage {
bool begin();
bool readProfiles(void *data, size_t size);
bool writeProfiles(const void *data, size_t size);
bool readAccessKey(char *data, size_t capacity);
bool writeAccessKey(const char *data);
}
