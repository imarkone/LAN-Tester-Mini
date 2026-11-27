#pragma once
#include "NetworkProbe.h"
#include <stddef.h>

bool startTaggedInterface(const NetworkConfig &config, bool useStatic, const uint8_t *mac);
void stopTaggedInterface();
void updateTaggedLink(bool link);
bool taggedAddress(NetworkConfig &config);
bool queueTaggedFrame(const uint8_t *frame, size_t length);
bool peekTaggedFrame(uint8_t *frame, uint16_t &length);
void popTaggedFrame();
void inputTaggedFrame(uint8_t *frame, size_t length);
int openTaggedSocket(int type, int protocol);
