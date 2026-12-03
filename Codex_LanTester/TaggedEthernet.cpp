#include "TaggedEthernet.h"

#include <Arduino.h>
#include <esp_event.h>
#include <esp_heap_caps.h>
#include <esp_netif.h>
#include <lwip/sockets.h>
#include <fcntl.h>

struct Frame {
  uint16_t length;
  uint8_t bytes[1514];
};

static QueueHandle_t outgoing;
static StaticQueue_t outgoingControl;
static esp_netif_t *interface;
static bool linkUp;

bool queueTaggedFrame(const uint8_t *buffer, size_t length) {
  if (!outgoing || length < 14 || length > sizeof(Frame::bytes)) return false;
  // Queue storage owns the frame after this callback returns.
  Frame frame{};
  frame.length = length;
  memcpy(frame.bytes, buffer, length);
  return xQueueSend(outgoing, &frame, 0) == pdTRUE;
}

static esp_err_t transmit(void *, void *buffer, size_t length) {
  return queueTaggedFrame(static_cast<const uint8_t *>(buffer), length) ? ESP_OK : ESP_ERR_NO_MEM;
}

static void freeFrame(void *, void *buffer) { free(buffer); }

bool startTaggedInterface(const NetworkConfig &config, bool useStatic, const uint8_t *mac) {
  stopTaggedInterface();
  if (!outgoing) {
    constexpr uint8_t depth = 4;
    auto *storage = static_cast<uint8_t *>(heap_caps_malloc(depth * sizeof(Frame), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    outgoing = storage ? xQueueCreateStatic(depth, sizeof(Frame), storage, &outgoingControl)
                       : xQueueCreate(depth, sizeof(Frame));
  }
  if (!outgoing || esp_netif_init() != ESP_OK) return false;
  const esp_err_t eventLoop = esp_event_loop_create_default();
  if (eventLoop != ESP_OK && eventLoop != ESP_ERR_INVALID_STATE) return false;
  esp_netif_ip_info_t address{};
  if (useStatic) {
    memcpy(&address.ip.addr, config.ip, 4);
    memcpy(&address.netmask.addr, config.mask, 4);
    memcpy(&address.gw.addr, config.gateway, 4);
  }
  esp_netif_inherent_config_t base = ESP_NETIF_INHERENT_DEFAULT_ETH();
  base.if_key = "LTT_VLAN";
  base.if_desc = "LAN Tester VLAN";
  base.route_prio = 1;
  base.ip_info = &address;
  if (useStatic) base.flags = static_cast<esp_netif_flags_t>(base.flags & ~ESP_NETIF_DHCP_CLIENT);
  memcpy(base.mac, mac, sizeof(base.mac));
  esp_netif_driver_ifconfig_t driver{};
  driver.handle = outgoing;
  driver.transmit = transmit;
  driver.driver_free_rx_buffer = freeFrame;
  const esp_netif_config_t options{&base, &driver, ESP_NETIF_NETSTACK_DEFAULT_ETH};
  interface = esp_netif_new(&options);
  if (!interface) return false;
  esp_netif_action_start(interface, nullptr, 0, nullptr);
  // The custom driver must set the live lwIP address before link-up starts DHCP.
  if (esp_netif_get_netif_impl_index(interface) <= 0 ||
      esp_netif_set_mac(interface, base.mac) != ESP_OK) {
    stopTaggedInterface();
    return false;
  }
  return true;
}

void stopTaggedInterface() {
  if (interface) {
    if (linkUp) esp_netif_action_disconnected(interface, nullptr, 0, nullptr);
    esp_netif_action_stop(interface, nullptr, 0, nullptr);
    esp_netif_destroy(interface);
    interface = nullptr;
  }
  linkUp = false;
  if (outgoing) xQueueReset(outgoing);
}

void updateTaggedLink(bool link) {
  if (!interface || link == linkUp) return;
  linkUp = link;
  if (link) esp_netif_action_connected(interface, nullptr, 0, nullptr);
  else esp_netif_action_disconnected(interface, nullptr, 0, nullptr);
}

bool taggedAddress(NetworkConfig &config) {
  esp_netif_ip_info_t address{};
  if (!interface || !linkUp || esp_netif_get_ip_info(interface, &address) != ESP_OK || !address.ip.addr) {
    return false;
  }
  memcpy(config.ip, &address.ip.addr, 4);
  memcpy(config.mask, &address.netmask.addr, 4);
  memcpy(config.gateway, &address.gw.addr, 4);
  return true;
}

bool peekTaggedFrame(uint8_t *buffer, uint16_t &length) {
  static Frame frame;
  if (!outgoing || xQueuePeek(outgoing, &frame, 0) != pdTRUE) return false;
  memcpy(buffer, frame.bytes, frame.length);
  length = frame.length;
  return true;
}

void popTaggedFrame() {
  static Frame discarded;
  xQueueReceive(outgoing, &discarded, 0);
}

void inputTaggedFrame(uint8_t *frame, size_t length) {
  if (interface && linkUp) esp_netif_receive(interface, frame, length, nullptr);
  else free(frame);
}

int openTaggedSocket(int type, int protocol) {
  if (!interface || !linkUp) return -1;
  struct ifreq bindTo{};
  if (esp_netif_get_netif_impl_name(interface, bindTo.ifr_name) != ESP_OK) return -1;
  const int fd = socket(AF_INET, type, protocol);
  if (fd < 0) return -1;
  if (setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, &bindTo, sizeof(bindTo)) < 0 ||
      fcntl(fd, F_SETFL, O_NONBLOCK) < 0) {
    closesocket(fd);
    return -1;
  }
  return fd;
}
