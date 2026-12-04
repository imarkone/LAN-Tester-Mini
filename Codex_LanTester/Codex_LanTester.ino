// Modified from the Waveshare ESP32-C5-Touch-LCD-2.8 Arduino LVGL example.
// The original project is licensed under Apache-2.0. See LICENSE and README.md.

#include <Arduino.h>
#include <Preferences.h>
#include <lvgl.h>
#include <esp_heap_caps.h>
#include <esp_memory_utils.h>

#include "NetworkProbe.h"
#include "Management.h"
#include "TouchSound.h"
#include "Board_IO.h"
#include "Display_ST7789.h"
#include "Touch_CST3530.h"
#include "StatusClock.h"
#include <SD.h>
#include <BLEDevice.h>
#include <esp_timer.h>

extern SPIClass LCDspi;

#if LV_COLOR_DEPTH != 16
#error "This example requires LV_COLOR_DEPTH 16."
#endif

#if LV_COLOR_16_SWAP != 0
#error "This example follows the ST7789 reference project and passes LVGL RGB565 data directly. Keep LV_COLOR_16_SWAP 0."
#endif

static constexpr int LCD_DRAW_BUF_HEIGHT = 16;
static void *lvglPool;
static uint32_t lastTouchPollUs, maxTouchPollGapUs, touchPollCount, touchPollErrors;
static uint32_t flushCount, psramFlushCount, maxFlushUs;

// LVGL calls this C hook when setting up its TLSF allocator.
extern "C" void *lanTesterLvglPool(size_t size) {
  return size == LV_MEM_SIZE ? lvglPool : nullptr;
}

static bool touch_ready = false;
static uint8_t touchReadFailures;
static uint32_t lastTouchRecovery;
static lv_disp_draw_buf_t draw_buf;
static lv_color_t *draw_buf_1 = nullptr;
static lv_disp_drv_t disp_drv;
static lv_indev_drv_t indev_drv;
static bool fingerDown, touchDragged;
static bool displayDark, wakeRequested, wakeTouch;
static bool temperatureEnabled = true, bleEnabled;
static int imuEnabled = -1;
static uint8_t displayTimeoutMinutes;
static bool sdMounted;
static uint32_t sdCapacityMiB;
static bool batteryTestActive;
static uint32_t batteryTestStart, batteryTestLast;
static unsigned long batteryTestId;
static const char *batteryTestStatus = "";
static int touchStartX, touchStartY, touchStartPage, swipeDistance;
static int swipePage = -1;
static bool swipeFooter;
static int currentSwipePage(int y);
static uint32_t lastTouchAt;

static void trackTouch(int x, int y) {
  if (!fingerDown) {
    fingerDown = true;
    touchDragged = false;
    touchStartX = x;
    touchStartY = y;
    touchStartPage = currentSwipePage(y);
    swipeDistance = 0;
  }
  const int dx = x - touchStartX, dy = y - touchStartY;
  if (abs(dx) >= 8 || abs(dy) >= 8) touchDragged = true;
  if (abs(dx) > abs(dy) && abs(dx) > abs(swipeDistance)) swipeDistance = dx;
  lastTouchAt = millis();
}

static void alignRotatedArea(lv_disp_drv_t *, lv_area_t *area) {
  // The bundled LVGL rotator flushes even-sized chunks.
  area->x1 &= ~1;
  area->y1 &= ~1;
  area->x2 |= 1;
  area->y2 |= 1;
}

static void display_flush(lv_disp_drv_t *drv, const lv_area_t *area, lv_color_t *color_p)
{
  const uint32_t start = micros();
  LCD_addWindow(area->x1, area->y1, area->x2, area->y2, (uint16_t *)&color_p->full);
  lv_disp_flush_ready(drv);
  maxFlushUs = max(maxFlushUs, micros() - start);
  ++flushCount;
  if (esp_ptr_external_ram(color_p)) ++psramFlushCount;
}

static void touch_read(lv_indev_drv_t *drv, lv_indev_data_t *data)
{
  (void)drv;
  const uint32_t polledAt = micros();
  if (lastTouchPollUs) maxTouchPollGapUs = max(maxTouchPollGapUs, polledAt - lastTouchPollUs);
  lastTouchPollUs = polledAt;
  ++touchPollCount;

  uint16_t touchpad_x[CST3530_LCD_TOUCH_MAX_POINTS] = {0};
  uint16_t touchpad_y[CST3530_LCD_TOUCH_MAX_POINTS] = {0};
  uint16_t strength[CST3530_LCD_TOUCH_MAX_POINTS] = {0};
  uint8_t touchpad_cnt = 0;

  if (touch_ready) {
    if (!Touch2_Read_Data()) {
      ++touchPollErrors;
      if (touchReadFailures < 3) ++touchReadFailures;
      if (fingerDown) {
        data->state = LV_INDEV_STATE_PR;
        return;
      }
      data->state = LV_INDEV_STATE_REL;
      return;
    }
    touchReadFailures = 0;
    uint8_t pressed = Touch2_Get_XY(touchpad_x, touchpad_y, strength, &touchpad_cnt, CST3530_LCD_TOUCH_MAX_POINTS);

    if (pressed && touchpad_cnt > 0) {
      if (displayDark || wakeTouch) {
        wakeRequested = displayDark;
        wakeTouch = true;
        lastTouchAt = millis();
        data->state = LV_INDEV_STATE_REL;
        return;
      }
      if (touchpad_x[0] >= LCD_WIDTH) {
        touchpad_x[0] = LCD_WIDTH - 1;
      }
      if (touchpad_y[0] >= LCD_HEIGHT) {
        touchpad_y[0] = LCD_HEIGHT - 1;
      }

      trackTouch(LCD_HEIGHT - 1 - touchpad_y[0], touchpad_x[0]);
      data->point.x = touchpad_x[0];
      data->point.y = touchpad_y[0];
      data->state = LV_INDEV_STATE_PR;
      return;
    }
  }

  if (wakeTouch || fingerDown) lastTouchAt = millis();
  wakeTouch = false;
  if (fingerDown && touchStartPage >= 0 && abs(swipeDistance) >= 22) {
    swipeFooter = touchStartY >= 207;
    swipePage = constrain(touchStartPage + (swipeDistance < 0 ? 1 : -1), 0, swipeFooter ? 1 : 2);
  }
  fingerDown = false;
  data->state = LV_INDEV_STATE_REL;
}

static Preferences preferences;
enum Field : uint8_t { BoardIP, Mask, Gateway, PingTarget };
static void selectField(Field next);
static uint8_t *editedValue(Field entry);
static Field field = BoardIP;
static NetworkConfig saved = {{192, 168, 0, 254}, {255, 255, 255, 0}, {}};
static NetworkConfig draft;
static uint8_t target[4] = {192, 168, 1, 1};
static bool storageReady, staticMode, editingStatic, running;
static bool replaceDigits = true;
static uint8_t selectedOctet;
static lv_obj_t *clockLabel, *batteryLabel, *wifiLabel;
static lv_obj_t *statusLine, *linkLine, *fieldLabel, *message, *octetButtons[4][4];
static lv_obj_t *presets, *digits, *results, *lastResult, *counts, *elapsed;
static lv_obj_t *dhcpPanel, *dhcpStateLabel;
static bool staticApplyPending;
static const char *ipKeys[] = {"1", "2", "3", "\n", "4", "5", "6", "\n",
                               "7", "8", "9", "\n", "APPLY", "0", "NEXT", ""};
static const char *pingKeys[] = {"1", "2", "3", "\n", "4", "5", "6", "\n",
                                 "7", "8", "9", "\n", "0", "NEXT", ""};
static void applyStaticDraft();
static lv_obj_t *addressStrip, *pingAddress;
static lv_obj_t *addressPanel, *arpPanel, *arpProgress, *arpList, *arpIps, *arpMacs;
static lv_obj_t *portPanel, *portHost, *portMac, *portLabels[servicePortCount];
static constexpr int arpLineSpace = 14;
static constexpr size_t arpIpCapacity = arpCapacity * 16 + 1;
static constexpr size_t arpMacCapacity = arpCapacity * 18 + 1;
static char *arpIpLines, *arpMacLines;
static DiagnosticSnapshot *publishedDiagnostic;
static size_t arpIpUsed, arpMacUsed;
static uint16_t arpShown;
static bool viewingArp, viewingPorts;
static lv_obj_t *footer[4];
static lv_obj_t *vlanTab, *switchTab, *switchButton;
static lv_obj_t *dnsTab, *dnsModeButton, *dnsActionButton, *dnsKeyboard, *dnsInput;
static lv_obj_t *traceTab, *traceButton;
static const char *traceError;
static bool dnsReverse, dnsNumeric, dnsResultView;
static char dnsDraft[2][254];
static const char *dnsError;
static const char *dnsLetters[] = {
  "q", "w", "e", "r", "t", "y", "u", "i", "o", "p", "\n",
  "a", "s", "d", "f", "g", "h", "j", "k", "l", "\n",
  "z", "x", "c", "v", "b", "n", "m", ".", "-", "\n",
  "123", "DEL", "CLEAR", ""
};
static const char *dnsNumbers[] = {
  "1", "2", "3", "4", "5", "\n", "6", "7", "8", "9", "0", "\n",
  ".", "-", "ABC", "DEL", "CLEAR", ""
};
static const char *dnsIpKeys[] = {
  "1", "2", "3", "4", "5", "\n", "6", "7", "8", "9", "0", "\n",
  ".", "DEL", "CLEAR", ""
};
static lv_obj_t *footerStrip, *diagnosticsPage, *settingsPage, *settingsButton, *settingsTabs[5];
static lv_obj_t *managementPanel, *managementTitle, *managementText, *timeoutButton, *batteryTestButton, *passwordResetButton, *powerButtons[6];
static lv_obj_t *addWifiButton, *savedWifiButton, *wifiSetupPanel, *wifiSetupStatus, *wifiBack, *wifiAction;
static lv_obj_t *wifiNetworks, *wifiPassword, *wifiKeyboard, *wifiReveal;
enum class WifiSetup : uint8_t { Closed, Networks, Stored, Password, Result };
static WifiSetup wifiSetup;
static WifiScanView wifiOptions;
static char wifiSelected[33];
static char storedSsids[wifiCapacity][33];
static uint8_t storedCount;
static const char *wifiSetupError;
static uint32_t wifiSaveId, wifiSavedAt;
static bool wifiSaving, wifiSelectedSecured, wifiJoiningStored;
static lv_obj_t *vlanModeButton, *vlanIdInput, *vlanKeyboard, *vlanApplyButton;
static uint16_t savedVlan;
static uint16_t draftVlan;
static bool draftTagged, replaceVlanDigits;
static constexpr uint32_t accent = 0xFFA545;
static float batteryVoltage = NAN, filteredVoltage = NAN, ambientTemperature = NAN, internalHumidity = NAN;
static uint32_t batterySampleMs;

static int batteryPercent() {
  if (!isfinite(batteryVoltage) || !isfinite(filteredVoltage)) return -1;
  static constexpr float volts[] = {3.30f, 3.55f, 3.70f, 3.80f, 3.90f, 4.00f, 4.10f, 4.20f};
  static constexpr uint8_t percent[] = {0, 10, 20, 40, 60, 75, 90, 100};
  if (filteredVoltage <= volts[0]) return 0;
  for (size_t i = 1; i < sizeof(percent); ++i) {
    if (filteredVoltage <= volts[i]) {
      const float fraction = (filteredVoltage - volts[i - 1]) / (volts[i] - volts[i - 1]);
      return lroundf(percent[i - 1] + fraction * (percent[i] - percent[i - 1]));
    }
  }
  return 100;
}
static uint8_t managementView;
static bool managementStarted;
static constexpr uint32_t background = 0x101820, control = 0x25384B, selected = 0x235BA8;

static void setLabel(lv_obj_t *obj, const char *text) {
  if (strcmp(lv_label_get_text(obj), text)) lv_label_set_text(obj, text);
}

static lv_obj_t *makeLabel(lv_obj_t *parent, const char *text, int x, int y,
                           const lv_font_t *font, uint32_t color = 0xF1F5F9) {
  lv_obj_t *obj = lv_label_create(parent);
  lv_label_set_text(obj, text);
  lv_obj_set_style_text_color(obj, lv_color_hex(color), 0);
  lv_obj_set_style_text_font(obj, font, 0);
  lv_obj_set_pos(obj, x, y);
  return obj;
}

static void buttonClickSound(lv_event_t *) { if (!touchDragged) requestTouchClick(); }

static lv_obj_t *makeButton(lv_obj_t *parent, const char *text, int x, int y, int w, int h,
                            lv_event_cb_t callback, void *data, const lv_font_t *font) {
  lv_obj_t *obj = lv_btn_create(parent);
  lv_obj_set_pos(obj, x, y);
  lv_obj_set_size(obj, w, h);
  lv_obj_set_style_bg_color(obj, lv_color_hex(control), 0);
  lv_obj_set_style_shadow_width(obj, 0, 0);
  lv_obj_add_event_cb(obj, buttonClickSound, LV_EVENT_CLICKED, nullptr);
  lv_obj_add_event_cb(obj, callback, LV_EVENT_CLICKED, data);
  lv_obj_center(makeLabel(obj, text, 0, 0, font));
  return obj;
}

static uint8_t *editedValue(Field entry) {
  switch (entry) {
    case Mask: return draft.mask;
    case Gateway: return draft.gateway;
    case PingTarget: return target;
    default: return draft.ip;
  }
}

static void refreshEditor() {
  static const char *names[] = {"IP", "MASK", "GW", "TARGET"};
  setLabel(fieldLabel, field == BoardIP && editingStatic ? "STATIC" : names[field]);
  if (field == PingTarget) {
    lv_obj_add_flag(addressStrip, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(pingAddress, LV_OBJ_FLAG_HIDDEN);
  } else {
    lv_obj_clear_flag(addressStrip, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(pingAddress, LV_OBJ_FLAG_HIDDEN);
  }
  const auto &net = networkState();
  for (uint8_t entry = BoardIP; entry <= PingTarget; ++entry) {
    const uint8_t *value = editedValue(static_cast<Field>(entry));
    if (entry != PingTarget && !editingStatic) {
      value = entry == Mask ? net.address.mask : entry == Gateway ? net.address.gateway : net.address.ip;
    }
    for (uint8_t i = 0; i < 4; ++i) {
      auto *button = octetButtons[entry][i];
      char number[4];
      snprintf(number, sizeof(number), "%u", value[i]);
      setLabel(lv_obj_get_child(button, 0), number);
      const auto color = lv_color_hex(!running && field == entry && i == selectedOctet ? selected : control);
      if (lv_obj_get_style_bg_color(button, 0).full != color.full) lv_obj_set_style_bg_color(button, color, 0);
    }
  }
}

static void selectField(Field next) {
  field = next;
  selectedOctet = 0;
  replaceDigits = true;
  setLabel(message, "");
  const char **map = field == PingTarget ? pingKeys : ipKeys;
  if (lv_btnmatrix_get_map(digits) != map) {
    lv_btnmatrix_set_map(digits, map);
    lv_btnmatrix_set_btn_ctrl_all(digits, LV_BTNMATRIX_CTRL_CLICK_TRIG | LV_BTNMATRIX_CTRL_NO_REPEAT);
  }
  refreshEditor();
  if (field != PingTarget) lv_obj_scroll_to_x(addressStrip, 320 * field, LV_ANIM_OFF);
}

static int currentSwipePage(int y) {
  if (y >= 207 && !batteryTestActive && !running && !viewingArp && !viewingPorts) {
    return constrain((lv_obj_get_scroll_x(footerStrip) + 160) / 320, 0, 1);
  }
  if (y >= 32 && y < 69 && field != PingTarget && !managementView && !viewingArp && !viewingPorts) {
    return constrain((lv_obj_get_scroll_x(addressStrip) + 160) / 320, 0, 2);
  }
  return -1;
}

static void addressScrollEnded(lv_event_t *) {
  if (field == PingTarget) return;
  const int page = constrain((lv_obj_get_scroll_x(addressStrip) + 160) / 320, 0, 2);
  if (page == field) return;
  field = static_cast<Field>(page);
  selectedOctet = 0;
  replaceDigits = true;
  setLabel(message, "");
  refreshEditor();
}

static void showRunning(bool active) {
  running = active;
  for (auto *keypad : {presets, digits}) {
    if (active) lv_obj_add_flag(keypad, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_clear_flag(keypad, LV_OBJ_FLAG_HIDDEN);
  }
  if (active) {
    lv_obj_clear_flag(results, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_state(footer[0], LV_STATE_DISABLED);
    lv_obj_add_state(footer[2], LV_STATE_DISABLED);
  } else {
    lv_obj_add_flag(results, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_state(footer[0], LV_STATE_DISABLED);
    lv_obj_clear_state(footer[2], LV_STATE_DISABLED);
  }
  refreshEditor();
}

static void showArp(bool active) {
  viewingArp = active;
  for (auto *obj : {fieldLabel, message, addressPanel, presets, digits}) {
    if (active) lv_obj_add_flag(obj, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_clear_flag(obj, LV_OBJ_FLAG_HIDDEN);
  }
  for (uint8_t index : {0, 2, 3}) {
    if (active) lv_obj_add_state(footer[index], LV_STATE_DISABLED);
    else lv_obj_clear_state(footer[index], LV_STATE_DISABLED);
  }
  if (active) {
    arpShown = arpIpUsed = arpMacUsed = 0;
    arpIpLines[0] = arpMacLines[0] = '\0';
    lv_label_set_text_static(arpIps, arpIpLines);
    lv_label_set_text_static(arpMacs, arpMacLines);
    lv_obj_scroll_to_y(arpList, 0, LV_ANIM_OFF);
    lv_obj_clear_flag(arpPanel, LV_OBJ_FLAG_HIDDEN);
  } else {
    lv_obj_add_flag(arpPanel, LV_OBJ_FLAG_HIDDEN);
  }
}

static void selectOctet(lv_event_t *event) {
  if (touchDragged) return;
  if (running || (field != PingTarget && !editingStatic)) return;
  selectedOctet = static_cast<uint8_t>(reinterpret_cast<uintptr_t>(lv_event_get_user_data(event)));
  replaceDigits = true;
  setLabel(message, "");
  refreshEditor();
}

static void editOctet(lv_event_t *event) {
  if (touchDragged) return;
  if (running || (field != PingTarget && !editingStatic)) return;
  lv_obj_t *matrix = lv_event_get_target(event);
  const bool preset = matrix == presets;
  const char *key = lv_btnmatrix_get_btn_text(matrix, lv_btnmatrix_get_selected_btn(matrix));
  if (!key) return;
  if (!strcmp(key, "APPLY")) {
    applyStaticDraft();
    return;
  }
  uint8_t &octet = editedValue(field)[selectedOctet];
  if (strcmp(key, "NEXT") == 0) {
    selectedOctet = (selectedOctet + 1) % 4;
    replaceDigits = true;
  } else if (strcmp(key, "<") == 0) {
    octet /= 10;
    replaceDigits = false;
  } else {
    const int number = atoi(key);
    const int candidate = preset || replaceDigits ? number : octet * 10 + number;
    if (candidate > 255) {
      setLabel(message, "0-255 only");
      requestTouchError();
      return;
    }
    octet = candidate;
    if (preset) selectedOctet = (selectedOctet + 1) % 4;
    replaceDigits = preset;
  }
  setLabel(message, "");
  requestTouchClick();
  refreshEditor();
}

static uint32_t packed(const uint8_t *bytes) {
  return (uint32_t(bytes[0]) << 24) | (uint32_t(bytes[1]) << 16) |
         (uint32_t(bytes[2]) << 8) | bytes[3];
}

static const char *validateStatic(const NetworkConfig &config) {
  const uint32_t ip = packed(config.ip), mask = packed(config.mask), gw = packed(config.gateway);
  const uint32_t host = ~mask;
  if (!mask || (host & (host + 1))) return "Invalid mask";
  if (!config.ip[0] || config.ip[0] == 127 || config.ip[0] >= 224 ||
      (host > 1 && (!(ip & host) || (ip & host) == host))) return "Invalid board IP";
  if (gw && (((gw ^ ip) & mask) || gw == ip ||
             (host > 1 && (!(gw & host) || (gw & host) == host)))) return "Invalid GW";
  return nullptr;
}

static bool saveConfig(const NetworkConfig &config, bool useStatic, uint16_t vlan) {
  uint8_t record[15] = {};
  memcpy(record, config.ip, 4);
  memcpy(record + 4, config.mask, 4);
  memcpy(record + 8, config.gateway, 4);
  record[12] = useStatic;
  record[13] = vlan >> 8;
  record[14] = vlan;
  return storageReady && preferences.putBytes("net", record, sizeof(record)) == sizeof(record);
}

static void applyStaticDraft() {
  if (!editingStatic || field == PingTarget) return;
  if (const char *error = validateStatic(draft)) {
    setLabel(message, error);
    requestTouchError();
    return;
  }
  if (!saveConfig(draft, true, savedVlan)) {
    setLabel(message, "Save failed");
    requestTouchError();
    return;
  }
  saved = draft;
  staticMode = true;
  staticApplyPending = true;
  requestTouchClick();
  applyNetwork(true, saved, savedVlan);
  setLabel(message, "Applying static IP...");
}

static void renewDhcp(lv_event_t *) {
  if (running || viewingArp || viewingPorts || editingStatic || field == PingTarget) return;
  staticApplyPending = false;
  applyNetwork(false, saved, savedVlan);
}

static void serviceManagement() {
  if (!managementStarted) return;
  EthernetSettings request;
  if (readEthernetRequest(request)) {
    const char *error = nullptr;
    if (running || viewingArp || viewingPorts) error = "Stop the active diagnostic on the tester first.";
    else if (request.useStatic) error = validateStatic(request.config);
    if (!error && !saveConfig(request.config, request.useStatic, request.vlan)) error = "Could not save Ethernet settings.";
    if (!error) {
      saved = draft = request.config;
      staticMode = editingStatic = request.useStatic;
      staticApplyPending = false;
      savedVlan = request.vlan;
      applyNetwork(staticMode, saved, savedVlan);
      if (field != PingTarget) selectField(BoardIP);
      if (lanEnabled() && staticMode && !savedVlan && !networkState().assigned) error = networkState().status;
    }
    const auto &net = networkState();
    const EthernetSettings snapshot{saved, net.address, staticMode, savedVlan, net.assigned, net.link, net.status};
    publishEthernet(snapshot);
    completeEthernetRequest(error);
  }
}

static void closeWifiSetup() {
  if (wifiSetup == WifiSetup::Closed) return;
  wifiSetup = WifiSetup::Closed;
  wifiSaving = false;
  lv_dropdown_close(wifiNetworks);
  lv_textarea_set_text(wifiPassword, "");
  lv_obj_add_flag(wifiSetupPanel, LV_OBJ_FLAG_HIDDEN);
}

static void closeManagement() {
  if (managementView == 6) stopLldp();
  closeWifiSetup();
  managementView = 0;
  lv_obj_add_flag(managementPanel, LV_OBJ_FLAG_HIDDEN);
}

static void managementClick(lv_event_t *event) {
  if (batteryTestActive) return;
  if (touchDragged) return;
  if (running || viewingArp || viewingPorts) return;
  const auto action = reinterpret_cast<uintptr_t>(lv_event_get_user_data(event));
  if (action == 0) {
    closeManagement();
    lv_obj_scroll_to_x(footerStrip, 0, LV_ANIM_ON);
    return;
  }
  if (managementView == 6 && action != 6) stopLldp();
  if (action != 1) closeWifiSetup();
  managementView = action;
  lv_obj_scroll_to_y(managementPanel, 0, LV_ANIM_OFF);
  if (action == 3 || action == 5 || action == 6 || action == 8) lv_obj_add_flag(managementPanel, LV_OBJ_FLAG_SCROLLABLE);
  else lv_obj_clear_flag(managementPanel, LV_OBJ_FLAG_SCROLLABLE);
  setLabel(managementText, "");
  if (action == 4) {
    draftTagged = savedVlan != 0;
    draftVlan = savedVlan ? savedVlan : 1;
    replaceVlanDigits = true;
  }
  if (action == 6) startLldp();
  if (action == 7) {
    dnsError = nullptr;
    dnsResultView = dnsLookup().state != DnsState::Idle;
  }
  if (action == 8) traceError = nullptr;
  lv_obj_move_foreground(managementPanel);
  lv_obj_clear_flag(managementPanel, LV_OBJ_FLAG_HIDDEN);
}

static void switchDetectClick(lv_event_t *) {
  if (lldpListening()) stopLldp();
  else startLldp();
}

static void traceClick(lv_event_t *) {
  if (traceResult().state == TraceState::Running) stopTrace();
  else {
    traceError = startTrace(target);
    if (traceError) requestTouchError();
  }
  lv_obj_scroll_to_y(managementPanel, 0, LV_ANIM_OFF);
}

static void setDnsKeyboard() {
  const char **keys = dnsReverse ? dnsIpKeys : dnsNumeric ? dnsNumbers : dnsLetters;
  lv_btnmatrix_set_map(dnsKeyboard, keys);
  lv_btnmatrix_set_btn_ctrl_all(dnsKeyboard, LV_BTNMATRIX_CTRL_CLICK_TRIG | LV_BTNMATRIX_CTRL_NO_REPEAT);
}

static void dnsModeClick(lv_event_t *) {
  dnsReverse = !dnsReverse;
  dnsNumeric = false;
  dnsResultView = false;
  dnsError = nullptr;
  setDnsKeyboard();
}

static void dnsActionClick(lv_event_t *) {
  if (dnsResultView) {
    dnsResultView = false;
    return;
  }
  const char *input = dnsDraft[dnsReverse];
  dnsError = !validDnsTarget(dnsReverse, input)
             ? (dnsReverse ? "Enter a valid IPv4 address" : "Enter a valid hostname")
             : startDnsLookup(dnsReverse, input);
  if (dnsError) requestTouchError();
  else dnsResultView = true;
}

static void dnsKeyClick(lv_event_t *) {
  const char *key = lv_btnmatrix_get_btn_text(dnsKeyboard, lv_btnmatrix_get_selected_btn(dnsKeyboard));
  if (!key) return;
  char *input = dnsDraft[dnsReverse];
  const size_t length = strlen(input);
  dnsError = nullptr;
  if (!strcmp(key, "DEL")) {
    if (length) input[length - 1] = 0;
  } else if (!strcmp(key, "CLEAR")) {
    input[0] = 0;
  } else if (!strcmp(key, "ABC") || !strcmp(key, "123")) {
    dnsNumeric = !dnsNumeric;
    setDnsKeyboard();
  } else if (length < (dnsReverse ? 15 : 253)) {
    input[length] = *key;
    input[length + 1] = 0;
  }
  requestTouchClick();
}

static void editVlanId(lv_event_t *event) {
  if (!draftTagged) return;
  lv_obj_t *matrix = lv_event_get_target(event);
  const char *key = lv_btnmatrix_get_btn_text(matrix, lv_btnmatrix_get_selected_btn(matrix));
  if (!key) return;
  if (!strcmp(key, "DEL")) {
    draftVlan /= 10;
  } else {
    const unsigned candidate = (replaceVlanDigits ? 0 : draftVlan * 10U) + (*key - '0');
    if (candidate > 4094) {
      setLabel(managementText, "VLAN ID must be 1-4094");
      requestTouchError();
      return;
    }
    draftVlan = candidate;
  }
  replaceVlanDigits = false;
  setLabel(managementText, "VLAN ID 1-4094");
  requestTouchClick();
}

static void toggleVlan(lv_event_t *) {
  draftTagged = !draftTagged;
  setLabel(managementText, "VLAN ID 1-4094");
  replaceVlanDigits = true;
}

static void applyVlan(lv_event_t *) {
  const uint16_t vlan = draftTagged ? draftVlan : 0;
  if (draftTagged && !vlan) {
    setLabel(managementText, "VLAN ID must be 1-4094");
    requestTouchError();
    return;
  }
  if (!saveConfig(saved, staticMode, vlan)) {
    setLabel(managementText, "Save failed");
    requestTouchError();
    return;
  }
  savedVlan = vlan;
  applyNetwork(staticMode, saved, savedVlan);
  setLabel(managementText, "Saved and applied");
}

static void hotspotClick(lv_event_t *) {
  if (managementStarted && managementView == 1) toggleSetupHotspot();
}

static void startWifiScan() {
  lv_dropdown_close(wifiNetworks);
  lv_dropdown_set_options_static(wifiNetworks, "Waiting for scan");
  lv_dropdown_set_selected(wifiNetworks, 0);
  lv_obj_add_state(wifiNetworks, LV_STATE_DISABLED);
  wifiSetupError = scanManagementWifi() ? nullptr : "Wi-Fi is busy. Tap RESCAN.";
}

static void addWifiClick(lv_event_t *) {
  if (!managementStarted || managementView != 1) return;
  ManagementState state{};
  if (!managementState(state) || !state.wifiEnabled) {
    setLabel(wifiSetupStatus, "Enable Wi-Fi in SETT first.");
    wifiSetupError = "Enable Wi-Fi in SETT first.";
    wifiSetup = WifiSetup::Networks;
  } else {
    wifiSetup = WifiSetup::Networks;
    startWifiScan();
  }
  lv_obj_clear_flag(wifiSetupPanel, LV_OBJ_FLAG_HIDDEN);
}

static void savedWifiClick(lv_event_t *) {
  if (!managementStarted || managementView != 1) return;
  ManagementState state{};
  if (!managementState(state)) return;
  wifiSetup = WifiSetup::Stored;
  wifiSetupError = nullptr;
  wifiSelected[0] = 0;
  storedCount = state.savedWifi;
  memcpy(storedSsids, state.savedSsids, sizeof(storedSsids));
  lv_dropdown_close(wifiNetworks);
  if (storedCount) {
    char options[sizeof(storedSsids) + 32] = "Choose a saved network";
    size_t used = strlen(options);
    for (uint8_t i = 0; i < storedCount; ++i) {
      options[used++] = '\n';
      for (const char *name = storedSsids[i]; *name; ++name) {
        options[used++] = *name == '\n' || *name == '\r' ? ' ' : *name;
      }
    }
    options[used] = 0;
    lv_dropdown_set_options(wifiNetworks, options);
    lv_obj_clear_state(wifiNetworks, LV_STATE_DISABLED);
  } else {
    lv_dropdown_set_options_static(wifiNetworks, "No saved networks");
    lv_obj_add_state(wifiNetworks, LV_STATE_DISABLED);
  }
  lv_dropdown_set_selected(wifiNetworks, 0);
  lv_obj_clear_flag(wifiSetupPanel, LV_OBJ_FLAG_HIDDEN);
}

static void wifiBackClick(lv_event_t *) {
  if (wifiSaving) return;
  if (wifiSetup == WifiSetup::Password) {
    lv_textarea_set_text(wifiPassword, "");
    lv_dropdown_set_selected(wifiNetworks, 0);
    wifiSetup = WifiSetup::Networks;
    wifiSetupError = nullptr;
  } else closeWifiSetup();
}

static void wifiNetworkClick(lv_event_t *) {
  const uint16_t selected = lv_dropdown_get_selected(wifiNetworks);
  if (wifiSetup == WifiSetup::Stored) {
    wifiSelected[0] = 0;
    if (selected && selected <= storedCount) strlcpy(wifiSelected, storedSsids[selected - 1], sizeof(wifiSelected));
    wifiSetupError = nullptr;
    return;
  }
  if (wifiSetup != WifiSetup::Networks) return;
  if (!selected || selected > wifiOptions.count) return;
  strlcpy(wifiSelected, wifiOptions.ssid[selected - 1], sizeof(wifiSelected));
  wifiSelectedSecured = wifiOptions.secured[selected - 1];
  lv_textarea_set_text(wifiPassword, "");
  lv_textarea_set_password_mode(wifiPassword, true);
  lv_keyboard_set_mode(wifiKeyboard, LV_KEYBOARD_MODE_TEXT_LOWER);
  wifiSetupError = nullptr;
  wifiSetup = WifiSetup::Password;
}

static void wifiRevealClick(lv_event_t *) {
  lv_textarea_set_password_mode(wifiPassword, !lv_textarea_get_password_mode(wifiPassword));
}

static void wifiActionClick(lv_event_t *) {
  if (wifiSetup == WifiSetup::Networks) {
    ManagementState state{};
    if (managementState(state) && state.wifiEnabled) startWifiScan();
    else wifiSetupError = "Enable Wi-Fi in SETT first.";
  } else if (wifiSetup == WifiSetup::Password && !wifiSaving) {
    const char *password = lv_textarea_get_text(wifiPassword);
    const size_t length = strlen(password);
    if ((wifiSelectedSecured || length) && length < 8) {
      wifiSetupError = "Password needs at least 8 characters";
      requestTouchError();
      return;
    }
    wifiSaving = addManagementWifi(wifiSelected, password, ++wifiSaveId);
    wifiJoiningStored = false;
    wifiSetupError = wifiSaving ? nullptr : "Wi-Fi is busy. Try again.";
  } else if (wifiSetup == WifiSetup::Stored && !wifiSaving && wifiSelected[0]) {
    ManagementState state{};
    if (!managementState(state) || !state.wifiEnabled) {
      wifiSetupError = "Enable Wi-Fi in SETT first.";
      return;
    }
    wifiSaving = connectManagementWifi(wifiSelected, ++wifiSaveId);
    wifiJoiningStored = true;
    wifiSetupError = wifiSaving ? nullptr : "Wi-Fi is busy. Try again.";
  } else if (wifiSetup == WifiSetup::Result) closeWifiSetup();
}

static uint8_t selectedPortHost[4];
static bool showPortHost(const ArpEntry &entry) {
  if (!startPortTest(entry.ip)) return false;
  memcpy(selectedPortHost, entry.ip, sizeof(selectedPortHost));
  const auto &ip = entry.ip;
  const auto &mac = entry.mac;
  lv_label_set_text_fmt(portHost, "%u.%u.%u.%u", ip[0], ip[1], ip[2], ip[3]);
  lv_label_set_text_fmt(portMac, "%02X:%02X:%02X:%02X:%02X:%02X",
                        mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
  viewingPorts = true;
  lv_obj_add_flag(arpPanel, LV_OBJ_FLAG_HIDDEN);
  lv_obj_clear_flag(portPanel, LV_OBJ_FLAG_HIDDEN);
  return true;
}

static void selectArpHost(lv_event_t *) {
  if (viewingPorts) return;
  lv_point_t point;
  lv_indev_get_point(lv_indev_get_act(), &point);
  lv_area_t area;
  lv_obj_get_coords(arpIps, &area);
  const int offset = point.y - area.y1;
  if (offset < 0) return;
  const unsigned index = offset / (lv_font_montserrat_14.line_height + arpLineSpace);
  if (index >= arpShown) return;
  const auto &entry = arpEntry(index);
  if (!showPortHost(entry)) {
    setLabel(arpProgress, "TCP test unavailable");
    requestTouchError();
    return;
  }
  requestTouchClick();
}

static void footerClick(lv_event_t *event) {
  if (batteryTestActive) return;
  if (touchDragged) return;
  const auto action = reinterpret_cast<uintptr_t>(lv_event_get_user_data(event));
  closeManagement();
  if (viewingPorts) {
    if (action == 1) {
      stopPortTest();
      viewingPorts = false;
      lv_obj_add_flag(portPanel, LV_OBJ_FLAG_HIDDEN);
      lv_obj_clear_flag(arpPanel, LV_OBJ_FLAG_HIDDEN);
    }
    return;
  }
  if (viewingArp) {
    if (action == 1) {
      stopArp();
      showArp(false);
      setLabel(message, "");
    }
    return;
  }
  if (running) {
    if (action == 1) {
      stopPing();
      showRunning(false);
      setLabel(message, "");
    }
    return;
  }
  if (action == 0) {
    selectField(BoardIP);
  } else if (action == 3) {
    selectField(PingTarget);
  } else if (action == 2) {
    if (field == PingTarget) {
      if (!arpIpLines) setLabel(message, "ARP buffers unavailable");
      else if (startArp()) showArp(true);
      else setLabel(message, "Check link, IP and mask");
      return;
    }
    if (!editingStatic) {
      editingStatic = true;
      selectField(BoardIP);
      return;
    }
    if (!saveConfig(saved, false, savedVlan)) {
      setLabel(message, "Save failed");
      requestTouchError();
      return;
    }
    staticMode = editingStatic = false;
    staticApplyPending = false;
    selectField(BoardIP);
    applyNetwork(false, saved, savedVlan);
  } else if (field == PingTarget) {
    if (!target[0] || target[0] == 127 || target[0] >= 224) {
      setLabel(message, "Invalid target");
      requestTouchError();
      return;
    }
    if (!startPing(target)) {
      setLabel(message, "Check link and IP");
      return;
    }
    setLabel(message, "");
    showRunning(true);
  }
}

static lv_obj_t *makeKeypad(lv_obj_t *screen, const char **keys, int y, int height,
                           lv_event_cb_t callback) {
  lv_obj_t *obj = lv_btnmatrix_create(screen);
  lv_btnmatrix_set_map(obj, keys);
  lv_btnmatrix_set_btn_ctrl_all(obj, LV_BTNMATRIX_CTRL_CLICK_TRIG | LV_BTNMATRIX_CTRL_NO_REPEAT);
  lv_obj_set_pos(obj, 0, y);
  lv_obj_set_size(obj, 320, height);
  lv_obj_set_style_bg_opa(obj, LV_OPA_TRANSP, LV_PART_MAIN);
  lv_obj_set_style_border_width(obj, 0, LV_PART_MAIN);
  lv_obj_set_style_pad_all(obj, 0, LV_PART_MAIN);
  lv_obj_set_style_pad_gap(obj, 2, LV_PART_MAIN);
  lv_obj_set_style_bg_color(obj, lv_color_hex(control), LV_PART_ITEMS);
  lv_obj_set_style_text_color(obj, lv_color_hex(0xF1F5F9), LV_PART_ITEMS);
  lv_obj_add_event_cb(obj, callback, LV_EVENT_VALUE_CHANGED, nullptr);
  return obj;
}

static bool logBatteryTestSample() {
  float voltage;
  uint16_t raw;
  if (!Board_ReadBatteryVoltage(voltage, raw) || !isfinite(voltage) || voltage < 2.0f) return false;
  File log = SD.open("/battery-test.csv", FILE_APPEND);
  if (!log) return false;
  if (!log.size() && !log.println("run_id,utc,elapsed_s,voltage_v,ping_ok,ping_lost")) return false;
  char utc[24] = "";
  const time_t now = time(nullptr);
  tm date{};
  if (now >= StatusClock::earliestValid && gmtime_r(&now, &date)) {
    strftime(utc, sizeof(utc), "%Y-%m-%dT%H:%M:%SZ", &date);
  }
  const auto &stats = pingStats();
  char row[128];
  const int length = snprintf(row, sizeof(row), "%08lx,%s,%lu,%.3f,%lu,%lu\n", batteryTestId, utc,
                               static_cast<unsigned long>((millis() - batteryTestStart) / 1000),
                               voltage, static_cast<unsigned long>(stats.replies),
                               static_cast<unsigned long>(stats.lost));
  const bool ok = length > 0 && length < sizeof(row) &&
                  log.write(reinterpret_cast<const uint8_t *>(row), length) == length;
  log.close();
  if (ok) Serial.printf("Battery test CSV: %s", row);
  return ok;
}

static void stopBatteryTest(const char *status) {
  stopPing();
  batteryTestActive = false;
  batteryTestStatus = status;
  pauseManagementRadio(false);
  wakeRequested = displayDark;
  lastTouchAt = millis();
  Serial.printf("Battery test: %s\n", status);
}

static void toggleBatteryTest() {
  if (batteryTestActive) {
    stopBatteryTest("Stopped");
    return;
  }
  if (!sdMounted || !managementStarted) {
    batteryTestStatus = "SD or management unavailable";
    return;
  }
  const auto &net = networkState();
  if (!net.assigned || !net.link || !net.address.gateway[0] ||
      !startPing(net.address.gateway)) {
    batteryTestStatus = "Requires LAN link, IP and GW";
    return;
  }
  batteryTestId = esp_random();
  batteryTestStart = batteryTestLast = millis();
  if (!logBatteryTestSample()) {
    stopPing();
    batteryTestStatus = "Initial SD write failed";
    return;
  }
  batteryTestActive = true;
  batteryTestStatus = "Running";
  pauseManagementRadio(true);
  displayDark = Board_SetBacklight(0);
}

static void batteryTestClick(lv_event_t *) {
  if (!touchDragged) toggleBatteryTest();
}

static uint32_t passwordResetArmedAt;

static void passwordResetClick(lv_event_t *) {
  if (touchDragged || !managementStarted || batteryTestActive) return;
  const uint32_t now = millis();
  if (passwordResetArmedAt && now - passwordResetArmedAt < 5000) {
    passwordResetArmedAt = 0;
    requestPasswordReset();
  } else passwordResetArmedAt = now;
}

static bool setMotionSensor(bool enabled) {
  // QMI8658 at 0x6B, CTRL7 enables accelerometer (bit 0) and gyroscope (bit 1).
  Wire.beginTransmission(0x6b);
  Wire.write(0x08);
  Wire.write(enabled ? 0x03 : 0x00);
  if (Wire.endTransmission() != 0) return false;
  imuEnabled = enabled;
  return true;
}

static SystemMetrics systemMetrics{-1, 0, 0, 0};

static void sampleSystemMetrics() {
  static uint32_t previousTime, previousIdle;
  const uint32_t now = static_cast<uint32_t>(esp_timer_get_time());
  const uint32_t elapsed = now - previousTime;
  if (elapsed < 1000000) return;
  const uint32_t idle = static_cast<uint32_t>(ulTaskGetIdleRunTimeCounter());
  if (previousTime) {
    const uint32_t idlePercent = static_cast<uint64_t>(idle - previousIdle) * 100 / elapsed;
    systemMetrics.cpuPercent = 100 - min<uint32_t>(100, idlePercent);
  }
  previousTime = now;
  previousIdle = idle;
  systemMetrics.ramFree = ESP.getFreeHeap();
  systemMetrics.ramMin = ESP.getMinFreeHeap();
  systemMetrics.psramFree = ESP.getFreePsram();
}

static void toggleLan() {
  if (batteryTestActive || running || viewingArp || viewingPorts) return;
  const bool enable = !lanEnabled();
  if (setLanEnabled(enable) ? enable : lanEnabled()) applyNetwork(staticMode, saved, savedVlan);
}

static void powerClick(lv_event_t *event) {
  if (touchDragged || batteryTestActive) return;
  const auto action = reinterpret_cast<uintptr_t>(lv_event_get_user_data(event));
  switch (action) {
    case 0:
      displayDark = Board_SetBacklight(0);
      break;
    case 1: {
      ManagementState radio{};
      if (managementStarted && managementState(radio)) setManagementWifiEnabled(!radio.wifiEnabled);
      break;
    }
    case 2:
      if (bleEnabled) {
        BLEDevice::deinit(false);
        bleEnabled = false;
      } else bleEnabled = BLEDevice::init("LAN Tester Mini");
      break;
    case 3:
      temperatureEnabled = !temperatureEnabled;
      if (!temperatureEnabled) ambientTemperature = internalHumidity = NAN;
      break;
    case 4:
      setMotionSensor(imuEnabled != 1);
      break;
    case 5:
      toggleLan();
      break;
  }
}

static void changeDisplayTimeout(lv_event_t *) {
  if (touchDragged) return;
  displayTimeoutMinutes = displayTimeoutMinutes == 0 ? 5 : displayTimeoutMinutes == 5 ? 15 : 0;
  lastTouchAt = millis();
  if (storageReady) preferences.putUChar("display-timeout", displayTimeoutMinutes);
}

static void createEditor() {
  storageReady = preferences.begin("lan-tester", false);
  if (storageReady) {
    const uint8_t savedTimeout = preferences.getUChar("display-timeout", 0);
    if (savedTimeout == 5 || savedTimeout == 15) displayTimeoutMinutes = savedTimeout;
  }
  uint8_t record[15];
  if (storageReady && preferences.isKey("net")) {
    const size_t length = preferences.getBytesLength("net");
    if ((length == 5 || length == 13 || length == sizeof(record)) &&
        preferences.getBytes("net", record, length) == length && record[length == 5 ? 4 : 12] <= 1) {
      memcpy(saved.ip, record, 4);
      if (length >= 13) {
        memcpy(saved.mask, record + 4, 4);
        memcpy(saved.gateway, record + 8, 4);
      }
      staticMode = record[length == 5 ? 4 : 12];
      if (length == sizeof(record)) {
        savedVlan = (uint16_t(record[13]) << 8) | record[14];
        if (savedVlan > 4094) savedVlan = 0;
      }
    }
  } else if (storageReady && preferences.isKey("ip") && preferences.getBytesLength("ip") == 4) {
    preferences.getBytes("ip", saved.ip, 4);
  }
  draft = saved;
  editingStatic = staticMode;
  lv_obj_t *screen = lv_scr_act();
  lv_obj_clear_flag(screen, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_set_style_bg_color(screen, lv_color_hex(background), 0);
  linkLine = makeLabel(screen, "", 4, 0, &lv_font_montserrat_14);
  clockLabel = makeLabel(screen, "--:--", 139, 0, &lv_font_montserrat_14);
  batteryLabel = makeLabel(screen, "Batt: --%", 183, 0, &lv_font_montserrat_14);
  wifiLabel = makeLabel(screen, "WiFi: --%", 254, 1, &lv_font_montserrat_12);
  statusLine = makeLabel(screen, "", 4, 16, &lv_font_montserrat_12, 0xB5C6D6);
  lv_label_set_long_mode(statusLine, LV_LABEL_LONG_CLIP);
  lv_obj_set_width(statusLine, 254);
  fieldLabel = makeLabel(screen, "", 0, 0, &lv_font_montserrat_12, 0xB5C6D6);
  lv_obj_align(fieldLabel, LV_ALIGN_TOP_RIGHT, -4, 16);
  message = makeLabel(screen, "", 4, 16, &lv_font_montserrat_14, 0xF2C775);
  lv_obj_t *address = addressPanel = lv_obj_create(screen);
  lv_obj_remove_style_all(address);
  lv_obj_clear_flag(address, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_GESTURE_BUBBLE);
  lv_obj_set_pos(address, 0, 32);
  lv_obj_set_size(address, 320, 37);
  addressStrip = lv_obj_create(address);
  lv_obj_remove_style_all(addressStrip);
  lv_obj_set_size(addressStrip, 320, 37);
  lv_obj_set_scroll_dir(addressStrip, LV_DIR_HOR);
  lv_obj_set_scroll_snap_x(addressStrip, LV_SCROLL_SNAP_START);
  lv_obj_set_scrollbar_mode(addressStrip, LV_SCROLLBAR_MODE_OFF);
  lv_obj_add_flag(addressStrip, LV_OBJ_FLAG_SCROLL_ONE);
  lv_obj_clear_flag(addressStrip, LV_OBJ_FLAG_SCROLL_ELASTIC | LV_OBJ_FLAG_SCROLL_MOMENTUM);
  lv_obj_add_event_cb(addressStrip, addressScrollEnded, LV_EVENT_SCROLL_END, nullptr);
  for (uint8_t entry = BoardIP; entry <= PingTarget; ++entry) {
    const bool ping = entry == PingTarget;
    lv_obj_t *page = lv_obj_create(ping ? address : addressStrip);
    if (ping) pingAddress = page;
    lv_obj_remove_style_all(page);
    lv_obj_set_pos(page, ping ? 0 : 320 * entry, 0);
    lv_obj_set_size(page, 320, 37);
    lv_obj_clear_flag(page, LV_OBJ_FLAG_SCROLLABLE);
    if (!ping) lv_obj_add_flag(page, LV_OBJ_FLAG_SNAPPABLE);
    for (uint8_t i = 0; i < 4; ++i) {
      octetButtons[entry][i] = makeButton(page, "", 3 + 80 * i, 0, 69, 37, selectOctet,
                                         reinterpret_cast<void *>(static_cast<uintptr_t>(i)),
                                         &lv_font_montserrat_28);
      if (i < 3) makeLabel(page, ".", 73 + 80 * i, 5, &lv_font_montserrat_28);
    }
    if (!ping) {
      lv_obj_t *mark = lv_obj_create(page);
      lv_obj_remove_style_all(mark);
      lv_obj_clear_flag(mark, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
      lv_obj_set_pos(mark, entry == Gateway ? 0 : 317, 5);
      lv_obj_set_size(mark, 3, 27);
      lv_obj_set_style_bg_color(mark, lv_color_hex(0xFFA545), 0);
      lv_obj_set_style_bg_opa(mark, LV_OPA_COVER, 0);
    }
  }

  static const char *quick[] = {"192", "168", "255", "10", "<", ""};
  presets = makeKeypad(screen, quick, 71, 25, editOctet);
  lv_btnmatrix_set_btn_width(presets, 4, 2);
  digits = makeKeypad(screen, ipKeys, 98, 106, editOctet);
  dhcpPanel = lv_obj_create(screen);
  lv_obj_remove_style_all(dhcpPanel);
  lv_obj_clear_flag(dhcpPanel, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_set_pos(dhcpPanel, 0, 71);
  lv_obj_set_size(dhcpPanel, 320, 133);
  dhcpStateLabel = makeLabel(dhcpPanel, "", 10, 12, &lv_font_montserrat_14);
  makeButton(dhcpPanel, "RENEW", 10, 58, 145, 38, renewDhcp, nullptr, &lv_font_montserrat_14);
  lv_obj_add_flag(dhcpPanel, LV_OBJ_FLAG_HIDDEN);

  results = lv_obj_create(screen);
  lv_obj_remove_style_all(results);
  lv_obj_clear_flag(results, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_set_pos(results, 0, 71);
  lv_obj_set_size(results, 320, 133);
  lastResult = makeLabel(results, "", 12, 10, &lv_font_montserrat_28);
  counts = makeLabel(results, "", 12, 61, &lv_font_montserrat_14);
  elapsed = makeLabel(results, "", 12, 92, &lv_font_montserrat_14);
  lv_obj_add_flag(results, LV_OBJ_FLAG_HIDDEN);

  arpPanel = lv_obj_create(screen);
  lv_obj_remove_style_all(arpPanel);
  lv_obj_clear_flag(arpPanel, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_set_pos(arpPanel, 0, 34);
  lv_obj_set_size(arpPanel, 320, 170);
  arpProgress = makeLabel(arpPanel, "", 6, 0, &lv_font_montserrat_14);
  makeLabel(arpPanel, "IP", 8, 25, &lv_font_montserrat_12, 0xB5C6D6);
  makeLabel(arpPanel, "MAC", 134, 25, &lv_font_montserrat_12, 0xB5C6D6);
  arpList = lv_obj_create(arpPanel);
  lv_obj_remove_style_all(arpList);
  lv_obj_set_pos(arpList, 0, 43);
  lv_obj_set_size(arpList, 320, 127);
  lv_obj_set_scroll_dir(arpList, LV_DIR_VER);
  lv_obj_set_scrollbar_mode(arpList, LV_SCROLLBAR_MODE_AUTO);
  arpIps = makeLabel(arpList, "", 8, 0, &lv_font_montserrat_14);
  arpMacs = makeLabel(arpList, "", 134, 0, &lv_font_montserrat_14);
  lv_obj_set_style_text_line_space(arpIps, arpLineSpace, 0);
  lv_obj_set_style_text_line_space(arpMacs, arpLineSpace, 0);
  lv_obj_add_event_cb(arpList, selectArpHost, LV_EVENT_CLICKED, nullptr);
  lv_obj_add_flag(arpPanel, LV_OBJ_FLAG_HIDDEN);

  portPanel = lv_obj_create(screen);
  lv_obj_remove_style_all(portPanel);
  lv_obj_clear_flag(portPanel, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_set_pos(portPanel, 0, 34);
  lv_obj_set_size(portPanel, 320, 170);
  portHost = makeLabel(portPanel, "", 8, 0, &lv_font_montserrat_28);
  portMac = makeLabel(portPanel, "", 8, 34, &lv_font_montserrat_12, 0xB5C6D6);
  static const char *services[] = {"WEB", "WEB", "SSH", "RDP", "Samba"};
  static_assert(sizeof(services) / sizeof(services[0]) == servicePortCount);
  for (uint8_t i = 0; i < servicePortCount; ++i) {
    const int y = 53 + 22 * i;
    makeLabel(portPanel, services[i], 8, y, &lv_font_montserrat_14);
    lv_label_set_text_fmt(makeLabel(portPanel, "", 118, y, &lv_font_montserrat_14),
                          "%u", servicePorts[i]);
    portLabels[i] = makeLabel(portPanel, "", 205, y, &lv_font_montserrat_14);
  }
  lv_obj_add_flag(portPanel, LV_OBJ_FLAG_HIDDEN);

  footerStrip = lv_obj_create(screen);
  lv_obj_remove_style_all(footerStrip);
  lv_obj_set_pos(footerStrip, 0, 207);
  lv_obj_set_size(footerStrip, 320, 33);
  lv_obj_set_scroll_dir(footerStrip, LV_DIR_HOR);
  lv_obj_set_scroll_snap_x(footerStrip, LV_SCROLL_SNAP_START);
  lv_obj_set_scrollbar_mode(footerStrip, LV_SCROLLBAR_MODE_OFF);
  lv_obj_add_flag(footerStrip, LV_OBJ_FLAG_SCROLL_ONE);
  lv_obj_clear_flag(footerStrip, LV_OBJ_FLAG_SCROLL_ELASTIC | LV_OBJ_FLAG_SCROLL_MOMENTUM);
  auto makePage = [](int x) {
    lv_obj_t *page = lv_obj_create(footerStrip);
    lv_obj_remove_style_all(page);
    lv_obj_set_pos(page, x, 0);
    lv_obj_set_size(page, 320, 33);
    lv_obj_clear_flag(page, LV_OBJ_FLAG_SCROLLABLE);
    return page;
  };
  diagnosticsPage = makePage(0);
  settingsPage = makePage(320);
  static const char *captions[] = {"IP", "START", "DHCP", "PING"};
  const int positions[] = {0, 66, 170, 246};
  const int widths[] = {64, 102, 74, 74};
  for (uintptr_t i = 0; i < 4; ++i) {
    footer[i] = makeButton(diagnosticsPage, captions[i], positions[i], 0, widths[i] - (i == 3 ? 5 : 0), 33,
                           footerClick, reinterpret_cast<void *>(i), &lv_font_montserrat_14);
  }
  vlanTab = makeButton(diagnosticsPage, "VLAN", 186, 0, 54, 33,
                       managementClick, reinterpret_cast<void *>(4), &lv_font_montserrat_14);
  switchTab = makeButton(diagnosticsPage, "SWITCH", 242, 0, 73, 33,
                         managementClick, reinterpret_cast<void *>(6), &lv_font_montserrat_14);
  dnsTab = makeButton(diagnosticsPage, "DNS", 207, 0, 45, 33,
                      managementClick, reinterpret_cast<void *>(7), &lv_font_montserrat_14);
  traceTab = makeButton(diagnosticsPage, "TRACE", 254, 0, 61, 33,
                        managementClick, reinterpret_cast<void *>(8), &lv_font_montserrat_14);
  static const char *settingsNames[] = {"BACK", "WI-FI", "WEB", "INFO", "SETT"};
  for (uintptr_t i = 0; i < 5; ++i) {
    settingsTabs[i] = makeButton(settingsPage, settingsNames[i], 5 + i * 63, 0, 61, 33,
                                 managementClick, reinterpret_cast<void *>(i == 4 ? 5 : i), &lv_font_montserrat_14);
  }
  for (auto *page : {diagnosticsPage, settingsPage}) {
    lv_obj_t *mark = lv_obj_create(page);
    lv_obj_remove_style_all(mark);
    lv_obj_clear_flag(mark, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(mark, 3, 24);
    lv_obj_set_pos(mark, page == diagnosticsPage ? 317 : 0, 4);
    lv_obj_set_style_bg_color(mark, lv_color_hex(0xFFA545), 0);
    lv_obj_set_style_bg_opa(mark, LV_OPA_COVER, 0);
  }
  managementPanel = lv_obj_create(screen);
  lv_obj_remove_style_all(managementPanel);
  lv_obj_clear_flag(managementPanel, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_set_pos(managementPanel, 0, 33);
  lv_obj_set_size(managementPanel, 320, 173);
  lv_obj_set_scroll_dir(managementPanel, LV_DIR_VER);
  lv_obj_set_scrollbar_mode(managementPanel, LV_SCROLLBAR_MODE_AUTO);
  lv_obj_set_style_bg_color(managementPanel, lv_color_hex(background), 0);
  lv_obj_set_style_bg_opa(managementPanel, LV_OPA_COVER, 0);
  managementTitle = makeLabel(managementPanel, "", 8, 5, &lv_font_montserrat_28);
  managementText = makeLabel(managementPanel, "", 8, 43, &lv_font_montserrat_14);
  switchButton = makeButton(managementPanel, "DETECT", 214, 6, 97, 32,
                            switchDetectClick, nullptr, &lv_font_montserrat_14);
  lv_obj_add_flag(switchButton, LV_OBJ_FLAG_HIDDEN);
  traceButton = makeButton(managementPanel, "START", 214, 6, 97, 32,
                           traceClick, nullptr, &lv_font_montserrat_14);
  lv_obj_add_flag(traceButton, LV_OBJ_FLAG_HIDDEN);
  timeoutButton = makeButton(managementPanel, "Display timeout: Off", 8, 39, 260, 32,
                             changeDisplayTimeout, nullptr, &lv_font_montserrat_14);
  lv_obj_add_flag(timeoutButton, LV_OBJ_FLAG_HIDDEN);
  batteryTestButton = makeButton(managementPanel, "Start battery test", 8, 74, 260, 32,
                                 batteryTestClick, nullptr, &lv_font_montserrat_14);
  lv_obj_add_flag(batteryTestButton, LV_OBJ_FLAG_HIDDEN);
  static const char *powerCaptions[] = {"Display off", "WiFi", "BT", "Temp sensor", "Motion sensor", "LAN"};
  for (uintptr_t i = 0; i < 6; ++i) {
    powerButtons[i] = makeButton(managementPanel, powerCaptions[i], 8 + 152 * (i % 2),
                                  110 + 35 * (i / 2), 145, 32, powerClick,
                                  reinterpret_cast<void *>(i), &lv_font_montserrat_14);
    lv_obj_add_flag(powerButtons[i], LV_OBJ_FLAG_HIDDEN);
  }
  passwordResetButton = makeButton(managementPanel, "Reset password", 8, 145, 200, 28,
                                  passwordResetClick, nullptr, &lv_font_montserrat_14);
  lv_obj_add_flag(passwordResetButton, LV_OBJ_FLAG_HIDDEN);
  lv_obj_set_width(managementText, 302);
  lv_obj_set_style_text_line_space(managementText, 4, 0);
  settingsButton = makeButton(managementPanel, "START SETUP AP", 5, 132, 132, 37,
                              hotspotClick, nullptr, &lv_font_montserrat_14);
  addWifiButton = makeButton(managementPanel, "ADD WI-FI", 141, 132, 92, 37,
                             addWifiClick, nullptr, &lv_font_montserrat_14);
  savedWifiButton = makeButton(managementPanel, "SAVED", 237, 132, 78, 37,
                               savedWifiClick, nullptr, &lv_font_montserrat_14);
  lv_obj_add_flag(addWifiButton, LV_OBJ_FLAG_HIDDEN);
  lv_obj_add_flag(savedWifiButton, LV_OBJ_FLAG_HIDDEN);
  vlanModeButton = makeButton(managementPanel, "Untagged", 4, 27, 110, 32,
                               toggleVlan, nullptr, &lv_font_montserrat_14);
  vlanIdInput = makeLabel(managementPanel, "1", 126, 26, &lv_font_montserrat_28);
  lv_obj_set_width(vlanIdInput, 85);
  lv_obj_set_style_text_align(vlanIdInput, LV_TEXT_ALIGN_CENTER, 0);
  vlanApplyButton = makeButton(managementPanel, "APPLY", 218, 27, 98, 32,
                                applyVlan, nullptr, &lv_font_montserrat_14);
  static const char *vlanKeys[] = {"1", "2", "3", "\n", "4", "5", "6", "\n",
                                  "7", "8", "9", "\n", "DEL", "0", ""};
  vlanKeyboard = makeKeypad(managementPanel, vlanKeys, 62, 110, editVlanId);
  lv_obj_add_flag(vlanKeyboard, LV_OBJ_FLAG_HIDDEN);
  dnsModeButton = makeButton(managementPanel, "NAME > IP", 4, 3, 138, 30,
                             dnsModeClick, nullptr, &lv_font_montserrat_14);
  dnsActionButton = makeButton(managementPanel, "LOOKUP", 216, 3, 99, 30,
                               dnsActionClick, nullptr, &lv_font_montserrat_14);
  dnsInput = makeLabel(managementPanel, "", 8, 39, &lv_font_montserrat_14);
  lv_obj_set_width(dnsInput, 303);
  lv_label_set_long_mode(dnsInput, LV_LABEL_LONG_CLIP);
  dnsKeyboard = makeKeypad(managementPanel, dnsLetters, 73, 100, dnsKeyClick);
  for (auto *obj : {dnsModeButton, dnsActionButton, dnsInput, dnsKeyboard}) {
    lv_obj_add_flag(obj, LV_OBJ_FLAG_HIDDEN);
  }
  wifiSetupPanel = lv_obj_create(managementPanel);
  lv_obj_remove_style_all(wifiSetupPanel);
  lv_obj_set_size(wifiSetupPanel, 320, 173);
  lv_obj_set_style_bg_color(wifiSetupPanel, lv_color_hex(background), 0);
  lv_obj_set_style_bg_opa(wifiSetupPanel, LV_OPA_COVER, 0);
  lv_obj_clear_flag(wifiSetupPanel, LV_OBJ_FLAG_SCROLLABLE);
  wifiBack = makeButton(wifiSetupPanel, "BACK", 4, 3, 70, 30, wifiBackClick, nullptr, &lv_font_montserrat_14);
  wifiAction = makeButton(wifiSetupPanel, "RESCAN", 200, 3, 115, 30,
                          wifiActionClick, nullptr, &lv_font_montserrat_14);
  wifiReveal = makeButton(wifiSetupPanel, "SHOW", 119, 3, 77, 30,
                          wifiRevealClick, nullptr, &lv_font_montserrat_14);
  wifiNetworks = lv_dropdown_create(wifiSetupPanel);
  lv_obj_set_pos(wifiNetworks, 5, 37);
  lv_obj_set_width(wifiNetworks, 310);
  lv_obj_add_event_cb(wifiNetworks, wifiNetworkClick, LV_EVENT_VALUE_CHANGED, nullptr);
  wifiPassword = lv_textarea_create(wifiSetupPanel);
  lv_obj_set_pos(wifiPassword, 5, 36);
  lv_obj_set_size(wifiPassword, 310, 29);
  lv_obj_set_style_pad_ver(wifiPassword, 3, 0);
  lv_textarea_set_one_line(wifiPassword, true);
  lv_textarea_set_max_length(wifiPassword, 63);
  lv_textarea_set_placeholder_text(wifiPassword, "Wi-Fi password");
  lv_textarea_set_password_show_time(wifiPassword, 0);
  wifiSetupStatus = makeLabel(wifiSetupPanel, "", 7, 67, &lv_font_montserrat_14);
  lv_obj_set_width(wifiSetupStatus, 306);
  wifiKeyboard = lv_keyboard_create(wifiSetupPanel);
  lv_obj_set_size(wifiKeyboard, 320, 86);
  lv_obj_align(wifiKeyboard, LV_ALIGN_BOTTOM_MID, 0, 0);
  lv_keyboard_set_textarea(wifiKeyboard, wifiPassword);
  lv_obj_add_event_cb(wifiKeyboard, wifiActionClick, LV_EVENT_READY, nullptr);
  lv_obj_add_event_cb(wifiKeyboard, wifiBackClick, LV_EVENT_CANCEL, nullptr);
  lv_obj_add_flag(wifiSetupPanel, LV_OBJ_FLAG_HIDDEN);
  lv_obj_add_flag(managementPanel, LV_OBJ_FLAG_HIDDEN);
  lv_obj_update_layout(screen);
  Serial.printf("Layout %dx%d; keypad %dx%d; footer height %d\n",
                lv_disp_get_hor_res(nullptr), lv_disp_get_ver_res(nullptr),
                lv_obj_get_width(digits), lv_obj_get_height(digits), lv_obj_get_height(footer[1]));
  refreshEditor();
}

static void readInternalClimate(float &temperature, float &humidity) {
  temperature = humidity = NAN;
  // SHTC3 sequence from the Waveshare board example.
  constexpr uint8_t sensor = 0x70;
  auto command = [](uint16_t value) {
    Wire.beginTransmission(sensor);
    Wire.write(value >> 8);
    Wire.write(value & 0xff);
    return Wire.endTransmission() == 0;
  };
  if (!command(0x3517)) return;
  delayMicroseconds(240);
  if (!command(0x7866)) {
    command(0xB098);
    return;
  }
  delay(20);
  const size_t received = Wire.requestFrom(sensor, static_cast<uint8_t>(6));
  uint8_t data[6] = {};
  for (size_t i = 0; i < received && i < sizeof(data); ++i) data[i] = Wire.read();
  command(0xB098);
  if (received != sizeof(data)) return;
  const auto validWord = [](const uint8_t *word) {
    uint8_t crc = 0xff;
    for (uint8_t i = 0; i < 2; ++i) {
      crc ^= word[i];
      for (uint8_t bit = 0; bit < 8; ++bit) crc = (crc & 0x80) ? (crc << 1) ^ 0x31 : crc << 1;
    }
    return crc == word[2];
  };
  if (validWord(data)) temperature = -45.0f + 175.0f * ((uint16_t(data[0]) << 8) | data[1]) / 65535.0f;
  if (validWord(data + 3)) {
    humidity = 100.0f * ((uint16_t(data[3]) << 8) | data[4]) / 65535.0f;
    static bool reported;
    if (!reported) {
      Serial.printf("Internal humidity: %.1f %% RH\n", humidity);
      if (isfinite(temperature)) {
        Serial.printf("Internal temp: %.1f C; External temp (est.): %.1f C\n",
                      temperature, temperature + externalTemperatureOffset);
      }
      reported = true;
    }
  }
}

static void refreshWifiSetup(const ManagementState &state) {
  if (wifiSetup == WifiSetup::Closed) return;
  WifiSaveResult save{};
  if (readWifiSave(save) && wifiSaving && save.request == wifiSaveId) {
    wifiSaving = false;
    wifiSetupError = save.error;
    if (!save.error) {
      lv_textarea_set_text(wifiPassword, "");
      wifiSetup = WifiSetup::Result;
      wifiSavedAt = millis();
    }
  }
  const bool password = wifiSetup == WifiSetup::Password;
  for (auto *obj : {wifiReveal, wifiPassword, wifiKeyboard}) {
    if (password) lv_obj_clear_flag(obj, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(obj, LV_OBJ_FLAG_HIDDEN);
  }
  const bool choosing = wifiSetup == WifiSetup::Networks;
  const bool stored = wifiSetup == WifiSetup::Stored;
  if (choosing || stored) lv_obj_clear_flag(wifiNetworks, LV_OBJ_FLAG_HIDDEN);
  else lv_obj_add_flag(wifiNetworks, LV_OBJ_FLAG_HIDDEN);
  for (auto *button : {wifiBack, wifiAction}) {
    if (wifiSaving) lv_obj_add_state(button, LV_STATE_DISABLED);
    else lv_obj_clear_state(button, LV_STATE_DISABLED);
  }
  if (stored && !wifiSelected[0]) lv_obj_add_state(wifiAction, LV_STATE_DISABLED);
  setLabel(lv_obj_get_child(wifiAction, 0),
           choosing ? "RESCAN" : stored ? "CONNECT" : password ? "SAVE & JOIN" : "DONE");
  if (choosing) {
    const uint16_t revision = wifiOptions.revision;
    if (readWifiScan(wifiOptions) && wifiOptions.revision != revision) {
      if (wifiOptions.status == WifiScan::Done && wifiOptions.count) {
        char options[sizeof(wifiOptions.ssid) + 32] = "Choose a network";
        size_t used = strlen(options);
        for (uint8_t i = 0; i < wifiOptions.count; ++i) {
          options[used++] = '\n';
          for (const char *name = wifiOptions.ssid[i]; *name; ++name) {
            options[used++] = *name == '\n' || *name == '\r' ? ' ' : *name;
          }
        }
        options[used] = 0;
        lv_dropdown_set_options(wifiNetworks, options);
        lv_obj_clear_state(wifiNetworks, LV_STATE_DISABLED);
      } else {
        const char *status = wifiOptions.status == WifiScan::Done ? "No networks found" :
                             wifiOptions.status == WifiScan::Failed ? "Scan failed" : "Scanning...";
        lv_dropdown_set_options_static(wifiNetworks, status);
        lv_obj_add_state(wifiNetworks, LV_STATE_DISABLED);
      }
      lv_dropdown_set_selected(wifiNetworks, 0);
    }
    setLabel(wifiSetupStatus, wifiSetupError ? wifiSetupError :
             wifiOptions.status == WifiScan::Done && wifiOptions.count ? "Select the Wi-Fi network to add." : "");
  } else if (stored) {
    setLabel(wifiSetupStatus, wifiSetupError ? wifiSetupError :
             wifiSaving ? "Connecting..." : storedCount ? "Choose a profile, then tap CONNECT." : "");
  } else if (password) {
    setLabel(lv_obj_get_child(wifiReveal, 0), lv_textarea_get_password_mode(wifiPassword) ? "SHOW" : "HIDE");
    setLabel(wifiSetupStatus, wifiSaving ? "Saving..." : wifiSetupError ? wifiSetupError : wifiSelected);
  } else {
    const bool joined = state.connected && !strcmp(state.network, wifiSelected) && millis() - wifiSavedAt >= 600;
    char status[95];
    if (joined) snprintf(status, sizeof(status), "Connected to %s\nIP: %s", wifiSelected, state.wifiIp);
    else snprintf(status, sizeof(status), "%s\n%s", wifiSelected,
                  state.associated && !strcmp(state.network, wifiSelected) ? "Waiting for DHCP..." :
                  millis() - wifiSavedAt >= 25000 ? "Connection pending." :
                  wifiJoiningStored ? "Connecting..." : "Saved. Connecting...");
    setLabel(wifiSetupStatus, status);
  }
}

static void refreshManagement() {
  if (!managementView) return;
  ManagementState state{};
  if (managementStarted) managementState(state);
  for (auto *button : {addWifiButton, savedWifiButton}) {
    if (managementStarted && managementView == 1) lv_obj_clear_flag(button, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(button, LV_OBJ_FLAG_HIDDEN);
  }
  if (managementView == 1) refreshWifiSetup(state);
  static const char *titles[] = {"", "WI-FI", "WEB", "INFO", "", "SETTINGS", "SWITCH", "", "TRACE"};
  setLabel(managementTitle, titles[managementView]);
  if (managementView == 6) lv_obj_clear_flag(switchButton, LV_OBJ_FLAG_HIDDEN);
  else lv_obj_add_flag(switchButton, LV_OBJ_FLAG_HIDDEN);
  if (managementView == 8) lv_obj_clear_flag(traceButton, LV_OBJ_FLAG_HIDDEN);
  else lv_obj_add_flag(traceButton, LV_OBJ_FLAG_HIDDEN);
  if (managementView != 7) {
    for (auto *obj : {dnsModeButton, dnsActionButton, dnsInput, dnsKeyboard}) lv_obj_add_flag(obj, LV_OBJ_FLAG_HIDDEN);
  }
  if (managementView == 2 && (state.connected || state.apOn) && state.key[0]) {
    lv_obj_clear_flag(passwordResetButton, LV_OBJ_FLAG_HIDDEN);
    const bool armed = passwordResetArmedAt && millis() - passwordResetArmedAt < 5000;
    setLabel(lv_obj_get_child(passwordResetButton, 0), armed ? "Confirm reset" : "Reset password");
  } else {
    lv_obj_add_flag(passwordResetButton, LV_OBJ_FLAG_HIDDEN);
    passwordResetArmedAt = 0;
  }
  for (auto *button : powerButtons) {
    if (managementView == 5) lv_obj_clear_flag(button, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(button, LV_OBJ_FLAG_HIDDEN);
  }
  if (managementView == 5) {
    setLabel(lv_obj_get_child(powerButtons[1], 0), state.wifiEnabled ? "WiFi: On" : "WiFi: Off");
    setLabel(lv_obj_get_child(powerButtons[2], 0), bleEnabled ? "BT LE: On" : "BT LE: Off");
    setLabel(lv_obj_get_child(powerButtons[3], 0), temperatureEnabled ? "Temp sensor: On" : "Temp sensor: Off");
    setLabel(lv_obj_get_child(powerButtons[5], 0), lanEnabled() ? "LAN: On" : "LAN: Off");
    setLabel(lv_obj_get_child(powerButtons[4], 0), imuEnabled < 0 ? "Motion unavailable" :
             imuEnabled ? "Motion sensor: On" : "Motion sensor: Off");
    lv_obj_clear_flag(timeoutButton, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(batteryTestButton, LV_OBJ_FLAG_HIDDEN);
    setLabel(lv_obj_get_child(batteryTestButton, 0), batteryTestActive ? "Stop battery test" : "Start battery test");
    const char *caption = displayTimeoutMinutes == 5 ? "Display timeout: 5 min" :
                          displayTimeoutMinutes == 15 ? "Display timeout: 15 min" : "Display timeout: Off";
    setLabel(lv_obj_get_child(timeoutButton, 0), caption);
  } else {
    lv_obj_add_flag(timeoutButton, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(batteryTestButton, LV_OBJ_FLAG_HIDDEN);
  }
  for (auto *obj : {vlanModeButton, vlanIdInput, vlanApplyButton}) {
    if (managementView == 4) lv_obj_clear_flag(obj, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(obj, LV_OBJ_FLAG_HIDDEN);
  }
  if (managementView == 4) {
    lv_obj_add_flag(settingsButton, LV_OBJ_FLAG_HIDDEN);
    setLabel(lv_obj_get_child(vlanModeButton, 0), draftTagged ? "Tagged" : "Untagged");
    lv_obj_set_y(managementText, 3);
    char number[5];
    snprintf(number, sizeof(number), "%u", draftVlan);
    setLabel(vlanIdInput, draftTagged ? number : "-");
    if (draftTagged) lv_obj_clear_state(vlanKeyboard, LV_STATE_DISABLED);
    else lv_obj_add_state(vlanKeyboard, LV_STATE_DISABLED);
    lv_obj_clear_flag(vlanKeyboard, LV_OBJ_FLAG_HIDDEN);
    if (!lv_label_get_text(managementText)[0]) setLabel(managementText, "VLAN ID 1-4094");
    return;
  }
  lv_obj_set_y(managementText, 43);
  lv_obj_add_flag(vlanKeyboard, LV_OBJ_FLAG_HIDDEN);
  if (managementView == 7) {
    lv_obj_add_flag(settingsButton, LV_OBJ_FLAG_HIDDEN);
    for (auto *obj : {dnsModeButton, dnsActionButton, dnsInput}) lv_obj_clear_flag(obj, LV_OBJ_FLAG_HIDDEN);
    setLabel(lv_obj_get_child(dnsModeButton, 0), dnsReverse ? "IP > NAME" : "NAME > IP");
    setLabel(lv_obj_get_child(dnsActionButton, 0), dnsResultView ? "EDIT" : "LOOKUP");
    if (!dnsResultView) {
      lv_obj_scroll_to_y(managementPanel, 0, LV_ANIM_OFF);
      lv_obj_clear_flag(managementPanel, LV_OBJ_FLAG_SCROLLABLE);
      lv_obj_clear_flag(dnsKeyboard, LV_OBJ_FLAG_HIDDEN);
      const char *input = dnsDraft[dnsReverse];
      const size_t length = strlen(input);
      setLabel(dnsInput, length ? input + (length > 32 ? length - 32 : 0) :
                               dnsReverse ? "IPv4 address" : "Hostname");
      lv_obj_set_y(managementText, 55);
      const auto *resolver = ethernetDnsResolver();
      char dnsCaption[45] = "DNS server: unavailable";
      if (resolver[0]) snprintf(dnsCaption, sizeof(dnsCaption), "DNS server: %u.%u.%u.%u",
                               resolver[0], resolver[1], resolver[2], resolver[3]);
      setLabel(managementText, dnsError ? dnsError : dnsCaption);
    } else {
      lv_obj_add_flag(dnsKeyboard, LV_OBJ_FLAG_HIDDEN);
      lv_obj_add_flag(managementPanel, LV_OBJ_FLAG_SCROLLABLE);
      const auto &result = dnsLookup();
      const auto &r = result.resolver;
      setLabel(dnsInput, result.target);
      lv_obj_set_y(managementText, 59);
      char summary[380];
      snprintf(summary, sizeof(summary), "%s\nDNS server: %u.%u.%u.%u",
               dnsStatus(result.state), r[0], r[1], r[2], r[3]);
      if (result.state == DnsState::Answer && result.name[0]) {
        strlcat(summary, "\n", sizeof(summary));
        strlcat(summary, result.name, sizeof(summary));
      }
      if (result.state == DnsState::Answer) {
        for (uint8_t i = 0; i < result.addressCount; ++i) {
          const auto &ip = result.addresses[i];
          char line[20];
          snprintf(line, sizeof(line), "\n%u.%u.%u.%u", ip[0], ip[1], ip[2], ip[3]);
          strlcat(summary, line, sizeof(summary));
        }
      }
      setLabel(managementText, summary);
    }
    return;
  }
  if (managementView == 5) {
    lv_obj_add_flag(settingsButton, LV_OBJ_FLAG_HIDDEN);
    setLabel(managementText, "");
    return;
  }
  char text[1150];
  if (managementView == 8) {
    lv_obj_add_flag(settingsButton, LV_OBJ_FLAG_HIDDEN);
    const auto &trace = traceResult();
    const bool active = trace.state == TraceState::Running;
    setLabel(lv_obj_get_child(traceButton, 0), active ? "STOP" : "START");
    const uint8_t *ip = trace.state == TraceState::Idle ? target : trace.target;
    snprintf(text, sizeof(text), "Target: %u.%u.%u.%u\n%s",
             ip[0], ip[1], ip[2], ip[3], traceError ? traceError : traceStatus(trace.state));
    if (trace.state == TraceState::Idle && !traceError) {
      strlcat(text, "\nSet target in PING.", sizeof(text));
    } else if (!active && memcmp(target, ip, 4)) {
      char next[32];
      snprintf(next, sizeof(next), "\nNext: %u.%u.%u.%u", target[0], target[1], target[2], target[3]);
      strlcat(text, next, sizeof(text));
    }
    for (uint8_t i = 0; i < trace.count; ++i) {
      const auto &hop = trace.hops[i];
      char row[36];
      if (hop.timeout) snprintf(row, sizeof(row), "\n%02u   Timeout", i + 1);
      else snprintf(row, sizeof(row), "\n%02u   %u.%u.%u.%u   %u ms", i + 1,
                    hop.ip[0], hop.ip[1], hop.ip[2], hop.ip[3], hop.ms);
      strlcat(text, row, sizeof(text));
    }
  } else if (managementView == 6) {
    lv_obj_add_flag(settingsButton, LV_OBJ_FLAG_HIDDEN);
    setLabel(lv_obj_get_child(switchButton, 0), lldpListening() ? "STOP" : "DETECT");
    const auto &net = networkState();
    const auto &neighbor = lldpNeighbor();
    char vlan[24], ip[40] = "", pvid[20] = "";
    if (savedVlan) snprintf(vlan, sizeof(vlan), "Tagged VLAN %u", savedVlan);
    else strlcpy(vlan, "Untagged", sizeof(vlan));
    if (neighbor.managementIp[0]) {
      const auto &m = neighbor.managementIp;
      snprintf(ip, sizeof(ip), "\nManagement IP: %u.%u.%u.%u", m[0], m[1], m[2], m[3]);
    }
    if (neighbor.pvid) snprintf(pvid, sizeof(pvid), "\nPVID: %u", neighbor.pvid);
    snprintf(text, sizeof(text), "Link %s%s  /  %s\nLLDP: %s%s%s%s%s%s%s%s%s",
             net.link ? (net.speed100 ? "UP 100M " : "UP 10M ") : "DOWN",
             net.link ? (net.fullDuplex ? "Full" : "Half") : "", vlan, lldpStatus(),
             neighbor.valid ? "\n\nSwitch: " : "",
             neighbor.valid ? (neighbor.name[0] ? neighbor.name : "Name not advertised") : "",
             neighbor.valid ? "\nPort ID: " : "", neighbor.portId,
             neighbor.portDescription[0] ? "\nPort description: " : "", neighbor.portDescription, ip, pvid);
  } else if (managementView == 1) {
    if (!managementStarted) lv_obj_add_state(settingsButton, LV_STATE_DISABLED);
    lv_obj_clear_flag(settingsButton, LV_OBJ_FLAG_HIDDEN);
    setLabel(lv_obj_get_child(settingsButton, 0), state.apOn ? "STOP SETUP AP" : "START SETUP AP");
    snprintf(text, sizeof(text), "SSID %s: %s\nStation IP: %s\nSaved networks: %u\nSetup AP: %s",
             state.connected ? "UP" : "DOWN", state.network[0] ? state.network : "-",
             state.connected ? state.wifiIp : "-", state.savedWifi,
             state.apOn ? state.hotspot : "off");
  } else {
    lv_obj_add_flag(settingsButton, LV_OBJ_FLAG_HIDDEN);
    if (managementView == 2) {
      if (state.apOn || state.connected) {
        snprintf(text, sizeof(text), "%s%s%s%s\nUser: %s\nPassword:\n%s",
                 state.connected ? "http://" : "", state.wifiIp,
                 state.apOn ? (state.connected ? "\nSetup: http://" : "Setup: http://") : "",
                 state.apIp, webUsername, state.key);
      } else {
        snprintf(text, sizeof(text), "Open WI-FI to start the setup hotspot.");
      }
    } else {
      const auto &net = networkState();
      const auto &ip = net.address.ip;
      const auto &mask = net.address.mask;
      const auto &gw = net.address.gateway;
      char macText[18], temps[100], humidity[24], battery[32], vlan[24], sd[48];
      ethernetMac(macText);
      if (sdMounted) snprintf(sd, sizeof(sd), "Mounted / %lu MiB", static_cast<unsigned long>(sdCapacityMiB));
      else strlcpy(sd, "Unavailable (mount failed)", sizeof(sd));
      if (isfinite(ambientTemperature)) {
        snprintf(temps, sizeof(temps), "Internal temp: %.1f C\nExternal temp (est.): %.1f C",
                 ambientTemperature, ambientTemperature + externalTemperatureOffset);
      } else strlcpy(temps, "Temperature: Unavailable", sizeof(temps));
      if (isfinite(internalHumidity)) snprintf(humidity, sizeof(humidity), "%.1f %% RH", internalHumidity);
      else strlcpy(humidity, "Unavailable", sizeof(humidity));
      if (isfinite(batteryVoltage)) snprintf(battery, sizeof(battery), "%.3f V / %d%%", batteryVoltage, batteryPercent());
      else strlcpy(battery, "Unavailable", sizeof(battery));
      if (savedVlan) snprintf(vlan, sizeof(vlan), "Tagged VLAN %u", savedVlan);
      else strlcpy(vlan, "Untagged", sizeof(vlan));
      char cpu[20];
      if (systemMetrics.cpuPercent < 0) strlcpy(cpu, "Measuring", sizeof(cpu));
      else snprintf(cpu, sizeof(cpu), "%d%%", systemMetrics.cpuPercent);
      snprintf(text, sizeof(text),
               "CPU: %s\nFree internal RAM: %lu KiB (min %lu)\nFree PSRAM: %lu KiB\n\n"
               "FW %s / ESP32-C5 / W5500\nBattery: %s\nSD: %s\nBattery test: %s\n%s\nInternal humidity: %s\n\n"
               "WI-FI %s / %s\nSSID: %s\nSignal: %d dBm / Channel %u\n"
               "STA MAC: %s\nAP BSSID: %s\nWi-Fi IP: %s\nWi-Fi Mask: %s\nWi-Fi GW: %s\nSetup AP: %s\n\n"
               "ETHERNET %s / %s / %s\nLink: %s%s\nLAN MAC: %s\n"
               "IP: %u.%u.%u.%u\nMask: %u.%u.%u.%u\nGW: %u.%u.%u.%u\n\n"
               "Bluetooth LE: %s\nAccelerometer / Gyro: %s\n"
               "RTC: PCF85063A",
               cpu, static_cast<unsigned long>(systemMetrics.ramFree / 1024),
               static_cast<unsigned long>(systemMetrics.ramMin / 1024),
               static_cast<unsigned long>(systemMetrics.psramFree / 1024),
               firmwareVersion, battery, sd, batteryTestStatus[0] ? batteryTestStatus : "Idle", temps, humidity, state.connected ? "UP" : "DOWN",
               state.connected ? wifiBand(state.channel) : "-", state.network[0] ? state.network : "-",
               state.rssi, state.channel, state.wifiMac[0] ? state.wifiMac : "-",
               state.bssid[0] ? state.bssid : "-", state.wifiIp[0] ? state.wifiIp : "-",
               state.wifiMask[0] ? state.wifiMask : "-", state.wifiGateway[0] ? state.wifiGateway : "-",
               state.apOn ? "On" : "Off", staticMode ? "Static" : "DHCP", vlan,
               net.assigned ? "IP ready" : "No IP", net.link ? (net.speed100 ? "100 Mbps" : "10 Mbps") : "Down",
               net.link ? (net.fullDuplex ? " Full" : " Half") : "", macText,
               ip[0], ip[1], ip[2], ip[3], mask[0], mask[1], mask[2], mask[3], gw[0], gw[1], gw[2], gw[3],
               bleEnabled ? "Enabled (no advertising)" : "Off", imuEnabled < 0 ? "Unavailable" : imuEnabled ? "On" : "Off");
    }
  }
  setLabel(managementText, text);
}

static void refreshScreen() {
  const auto &net = networkState();
  const auto &m = net.address.mask;
  const auto &g = net.address.gateway;
  char line[80];
  const bool showDhcp = !managementView && field != PingTarget && !editingStatic && !viewingArp;
  const bool showKeys = !running && !viewingArp && (field == PingTarget || editingStatic);
  for (auto *keypad : {presets, digits}) {
    if (showKeys) lv_obj_clear_flag(keypad, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(keypad, LV_OBJ_FLAG_HIDDEN);
  }
  if (showDhcp) {
    lv_obj_clear_flag(dhcpPanel, LV_OBJ_FLAG_HIDDEN);
    const char *lease = net.assigned ? "Lease received" : !net.link ? "No link" :
                        strcmp(net.status, "DHCP: no lease") == 0 ? "No lease" : "Waiting for lease";
    if (savedVlan) snprintf(line, sizeof(line), "DHCP / VLAN %u  -  %s", savedVlan, lease);
    else snprintf(line, sizeof(line), "DHCP  -  %s", lease);
    setLabel(dhcpStateLabel, line);
  } else lv_obj_add_flag(dhcpPanel, LV_OBJ_FLAG_HIDDEN);
  if (staticApplyPending && field != PingTarget) {
    if (net.assigned || !strcmp(net.status, "VLAN interface unavailable") ||
        !strcmp(net.status, "IP write failed")) {
      staticApplyPending = false;
      setLabel(message, net.assigned ? "Static IP applied" : net.status);
    } else if (!net.link) setLabel(message, "Static IP: no link");
  }
  const char *link = !net.link ? "DOWN" : net.speed100
          ? (net.fullDuplex ? "UP 100M Full" : "UP 100M Half")
          : (net.fullDuplex ? "UP 10M Full" : "UP 10M Half");
  snprintf(line, sizeof(line), "Link %s", link);
  setLabel(linkLine, line);
  char clock[6];
  StatusClock::format(clock);
  setLabel(clockLabel, clock);
  const int percent = batteryPercent();
  if (percent >= 0) snprintf(line, sizeof(line), "Batt: %d%%", percent);
  else strlcpy(line, "Batt: --%", sizeof(line));
  setLabel(batteryLabel, line);
  ManagementState radio{};
  const bool connected = managementStarted && managementState(radio) && radio.connected;
  StatusClock::service(connected);
  // RSSI quality scale maps -100 dBm to 0% and -50 dBm to 100%.
  if (connected) snprintf(line, sizeof(line), "WiFi: %d%%", constrain(2 * (radio.rssi + 100), 0, 100));
  else strlcpy(line, "WiFi: Off", sizeof(line));
  setLabel(wifiLabel, line);
  snprintf(line, sizeof(line), "Mask %u.%u.%u.%u   GW %u.%u.%u.%u",
           m[0], m[1], m[2], m[3], g[0], g[1], g[2], g[3]);
  setLabel(statusLine, line);
  if (field != PingTarget && !editingStatic) {
    refreshEditor();
  }
  if (!viewingArp && lv_label_get_text(message)[0]) lv_obj_add_flag(statusLine, LV_OBJ_FLAG_HIDDEN);
  else lv_obj_clear_flag(statusLine, LV_OBJ_FLAG_HIDDEN);
  const bool pingFooter = field == PingTarget || viewingArp || viewingPorts;
  if (pingFooter) lv_obj_clear_flag(footer[1], LV_OBJ_FLAG_HIDDEN);
  else lv_obj_add_flag(footer[1], LV_OBJ_FLAG_HIDDEN);
  static int previousFooterLayout = -1;
  if (previousFooterLayout != pingFooter) {
    previousFooterLayout = pingFooter;
    lv_obj_set_width(footer[0], pingFooter ? 39 : 43);
    lv_obj_set_x(footer[1], 41);
    lv_obj_set_width(footer[1], 66);
    lv_obj_set_x(footer[2], pingFooter ? 109 : 45);
    lv_obj_set_width(footer[2], pingFooter ? 44 : 83);
    lv_obj_set_x(footer[3], pingFooter ? 155 : 130);
    lv_obj_set_width(footer[3], pingFooter ? 50 : 54);
    for (auto *tab : {dnsTab, traceTab}) {
      if (pingFooter) lv_obj_clear_flag(tab, LV_OBJ_FLAG_HIDDEN);
      else lv_obj_add_flag(tab, LV_OBJ_FLAG_HIDDEN);
    }
    for (auto *tab : {vlanTab, switchTab}) {
      if (pingFooter) lv_obj_add_flag(tab, LV_OBJ_FLAG_HIDDEN);
      else lv_obj_clear_flag(tab, LV_OBJ_FLAG_HIDDEN);
    }
  }
  setLabel(lv_obj_get_child(footer[1], 0), viewingPorts ? "BACK" : running || viewingArp ? "CANCEL" : "START");
  setLabel(lv_obj_get_child(footer[2], 0), field == PingTarget ? "ARP" : editingStatic ? "DHCP OFF" : "DHCP ON");
  lv_obj_set_style_bg_color(footer[3], lv_color_hex(field == PingTarget ? selected : control), 0);
  lv_obj_set_style_bg_color(footer[2], lv_color_hex(viewingArp ? selected : control), 0);
  lv_obj_set_style_bg_color(footer[0], lv_color_hex(field != PingTarget ? selected : control), 0);
  for (uint8_t i = 1; i < 5; ++i) {
    lv_obj_set_style_text_color(lv_obj_get_child(settingsTabs[i], 0),
                                lv_color_hex(managementView == (i == 4 ? 5 : i) ? accent : 0xF1F5F9), 0);
  }
  lv_obj_set_style_text_color(lv_obj_get_child(vlanTab, 0),
                              lv_color_hex(managementView == 4 ? accent : 0xF1F5F9), 0);
  lv_obj_set_style_text_color(lv_obj_get_child(switchTab, 0),
                              lv_color_hex(managementView == 6 ? accent : 0xF1F5F9), 0);
  lv_obj_set_style_text_color(lv_obj_get_child(dnsTab, 0),
                              lv_color_hex(managementView == 7 ? accent : 0xF1F5F9), 0);
  lv_obj_set_style_text_color(lv_obj_get_child(traceTab, 0),
                              lv_color_hex(managementView == 8 ? accent : 0xF1F5F9), 0);
  lv_obj_set_style_text_color(lv_obj_get_child(footer[0], 0),
                              lv_color_hex(!managementView && field != PingTarget ? accent : 0xF1F5F9), 0);
  lv_obj_set_style_text_color(lv_obj_get_child(footer[2], 0),
                              lv_color_hex(viewingArp ? accent : 0xF1F5F9), 0);
  lv_obj_set_style_text_color(lv_obj_get_child(footer[3], 0),
                              lv_color_hex(!managementView && field == PingTarget && !viewingArp ? accent : 0xF1F5F9), 0);
  if (batteryTestActive || running || viewingArp || viewingPorts) {
    lv_obj_clear_flag(footerStrip, LV_OBJ_FLAG_SCROLLABLE);
  } else {
    lv_obj_add_flag(footerStrip, LV_OBJ_FLAG_SCROLLABLE);
  }
  refreshManagement();
  if (viewingPorts) {
    static const char *states[] = {"PENDING", "TESTING", "OPEN", "CLOSED", "TIMEOUT", "ERROR"};
    for (uint8_t i = 0; i < servicePortCount; ++i) {
      setLabel(portLabels[i], states[static_cast<uint8_t>(portResult(i))]);
    }
    return;
  }
  if (viewingArp) {
    const auto &stats = arpStats();
    snprintf(line, sizeof(line), "%s  %lu/%lu   %u%s found", stats.status,
             static_cast<unsigned long>(stats.sent), static_cast<unsigned long>(stats.total),
             stats.count, stats.listFull ? "+" : "");
    setLabel(arpProgress, line);
    if (arpShown < stats.count) {
      for (; arpShown < stats.count; ++arpShown) {
        const auto &entry = arpEntry(arpShown);
        const auto &ip = entry.ip;
        const auto &mac = entry.mac;
        arpIpUsed += snprintf(arpIpLines + arpIpUsed, arpIpCapacity - arpIpUsed,
                              "%s%u.%u.%u.%u", arpShown ? "\n" : "", ip[0], ip[1], ip[2], ip[3]);
        arpMacUsed += snprintf(arpMacLines + arpMacUsed, arpMacCapacity - arpMacUsed,
                               "%s%02X:%02X:%02X:%02X:%02X:%02X", arpShown ? "\n" : "",
                               mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
      }
      lv_label_set_text_static(arpIps, arpIpLines);
      lv_label_set_text_static(arpMacs, arpMacLines);
    }
    return;
  }
  if (!running) return;

  const auto &stats = pingStats();
  if (!stats.hasResult) setLabel(lastResult, "Waiting...");
  else if (stats.timeout) setLabel(lastResult, "Timeout");
  else {
    snprintf(line, sizeof(line), "%lu ms", static_cast<unsigned long>(stats.lastMs));
    setLabel(lastResult, line);
  }
  snprintf(line, sizeof(line), "OK %lu     Lost %lu", static_cast<unsigned long>(stats.replies),
           static_cast<unsigned long>(stats.lost));
  setLabel(counts, line);
  const uint32_t seconds = stats.elapsedMs / 1000;
  snprintf(line, sizeof(line), "Time %02lu:%02lu", static_cast<unsigned long>(seconds / 60),
           static_cast<unsigned long>(seconds % 60));
  setLabel(elapsed, line);
}
static void setupDisplay()
{
  Serial.begin(115200);
#if ARDUINO_USB_MODE
  // USB host backpressure must never stall the display and touch loop.
  Serial.setTxTimeoutMs(0);
#endif
  delay(1500);
  Serial.println();
  Serial.println("ESP32-C5-Touch-LCD-2.8 LAN Tester Mini");

  if (!Board_IO_Init(Wire)) {
    Serial.println("CH32V003 IO expander init failed");
  }

  Board_SetBacklight(0);
  pinMode(EXAMPLE_PIN_NUM_LCD_CS, OUTPUT);
  digitalWrite(EXAMPLE_PIN_NUM_LCD_CS, HIGH);
  pinMode(EXAMPLE_PIN_NUM_SD_CS, OUTPUT);
  digitalWrite(EXAMPLE_PIN_NUM_SD_CS, HIGH);
  // Use the LCD library's SPI instance so each device owns its own transaction and CS.
  if (LCDspi.begin(EXAMPLE_PIN_NUM_SCLK, 8, EXAMPLE_PIN_NUM_MOSI, EXAMPLE_PIN_NUM_LCD_CS)) {
    sdMounted = SD.begin(EXAMPLE_PIN_NUM_SD_CS, LCDspi, 1000000, "/sd", 2, false);
    if (sdMounted) sdCapacityMiB = SD.cardSize() / (1024ULL * 1024ULL);
  }
  Serial.printf("SD: %s (%lu MiB)\n", sdMounted ? "mounted" : "mount failed",
                static_cast<unsigned long>(sdCapacityMiB));
  LCD_Init();
  touch_ready = TOUCH2_Init();

  const uint32_t buf_pixels = LCD_WIDTH * LCD_DRAW_BUF_HEIGHT;
  draw_buf_1 = static_cast<lv_color_t *>(heap_caps_malloc(buf_pixels * sizeof(lv_color_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
  if (!draw_buf_1) {
    Serial.println("LVGL draw buffer allocation failed");
    while (true) {
      delay(1000);
    }
  }

  lvglPool = heap_caps_malloc_prefer(LV_MEM_SIZE, 2,
                                     MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT,
                                     MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (!lvglPool) {
    Serial.println("LVGL pool allocation failed");
    while (true) delay(1000);
  }
  Serial.printf("LVGL pool: %u bytes (%s); LCD draw buffer: %lu bytes (internal RAM)\n",
                unsigned(LV_MEM_SIZE), esp_ptr_external_ram(lvglPool) ? "PSRAM" : "internal RAM",
                static_cast<unsigned long>(buf_pixels * sizeof(lv_color_t)));
  lv_init();

  lv_disp_draw_buf_init(&draw_buf, draw_buf_1, nullptr, buf_pixels);

  lv_disp_drv_init(&disp_drv);
  disp_drv.hor_res = LCD_WIDTH;
  disp_drv.ver_res = LCD_HEIGHT;
  disp_drv.sw_rotate = 1;
  disp_drv.rotated = LV_DISP_ROT_90;
  disp_drv.rounder_cb = alignRotatedArea;
  disp_drv.flush_cb = display_flush;
  disp_drv.draw_buf = &draw_buf;
  lv_disp_drv_register(&disp_drv);

  lv_indev_drv_init(&indev_drv);
  indev_drv.type = LV_INDEV_TYPE_POINTER;
  indev_drv.read_cb = touch_read;
  indev_drv.scroll_limit = 8;
  lv_indev_drv_register(&indev_drv);
  lv_timer_set_period(indev_drv.read_timer, 12);

  createEditor();
  lv_refr_now(NULL);
  Backlight_Init();
  lastTouchAt = millis();
  Serial.println("LVGL IP editor started");
}

static void serviceDisplay()
{
  static uint32_t previous = millis();
  const uint32_t tick = millis();
  lv_tick_inc(tick - previous);
  previous = tick;
  lv_timer_handler();
  // The input callback can update lastTouchAt during lv_timer_handler().
  const uint32_t now = millis();
  if (wakeRequested) {
    if (Board_SetBacklight(100)) {
      displayDark = false;
      wakeRequested = false;
      lastTouchAt = millis();
    }
  } else if (!displayDark && !fingerDown && !wakeTouch && displayTimeoutMinutes &&
             now - lastTouchAt >= displayTimeoutMinutes * 60000UL) {
    displayDark = Board_SetBacklight(0);
  }
  if (swipePage >= 0) {
    if (swipeFooter && swipePage == 1 && managementView == 6) closeManagement();
    auto *strip = swipeFooter ? footerStrip : addressStrip;
    lv_obj_scroll_to_x(strip, 320 * swipePage, LV_ANIM_ON);
    swipePage = -1;
  }
  if ((!touch_ready || touchReadFailures >= 3) && now - lastTouchRecovery >= 2000) {
    lastTouchRecovery = now;
    fingerDown = false;
    touch_ready = TOUCH2_Init();
    touchReadFailures = 0;
  }
}


void setup() {
  setupDisplay();
  arpIpLines = static_cast<char *>(heap_caps_malloc_prefer(arpIpCapacity + arpMacCapacity, 2,
                                                           MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT,
                                                           MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
  if (arpIpLines) {
    arpMacLines = arpIpLines + arpIpCapacity;
    Serial.printf("ARP text: %u bytes in %s\n", unsigned(arpIpCapacity + arpMacCapacity),
                  esp_ptr_external_ram(arpIpLines) ? "PSRAM" : "internal RAM");
  }
  StatusClock::begin();
  setMotionSensor(false);
  setupTouchSound();
  setupNetwork();
  applyNetwork(staticMode, saved, savedVlan);
  publishedDiagnostic = allocateDiagnosticSnapshot();
  managementStarted = publishedDiagnostic && setupManagement();
}

static const char *applyDiagnosticRequest(const DiagnosticRequest &request) {
  if (request.action == DiagnosticAction::StopTrace) {
    stopTrace();
    return nullptr;
  }
  if (request.action == DiagnosticAction::Trace) {
    if (batteryTestActive) return "Stop the battery test first.";
    stopLldp();
    const char *error = startTrace(request.ip);
    if (!error) {
      memcpy(target, request.ip, sizeof(target));
      traceError = nullptr;
      refreshEditor();
    }
    return error;
  }
  if (request.action == DiagnosticAction::DnsForward || request.action == DiagnosticAction::DnsReverse) {
    if (batteryTestActive) return "Stop the battery test first.";
    stopLldp();
    return startDnsLookup(request.action == DiagnosticAction::DnsReverse, request.dnsTarget);
  }
  if (request.action == DiagnosticAction::StopSwitch) {
    stopLldp();
    return nullptr;
  }
  if (request.action == DiagnosticAction::StopArp) {
    stopArp();
    return nullptr;
  }
  if (request.action == DiagnosticAction::DetectSwitch) {
    if (batteryTestActive) return "Stop the battery test first.";
    return startLldp(true) ? nullptr : lldpStatus();
  }
  if (request.action == DiagnosticAction::Cancel) {
    closeManagement();
    if (viewingPorts) {
      stopPortTest();
      viewingPorts = false;
      lv_obj_add_flag(portPanel, LV_OBJ_FLAG_HIDDEN);
      lv_obj_clear_flag(arpPanel, LV_OBJ_FLAG_HIDDEN);
    } else if (viewingArp) {
      stopArp();
      showArp(false);
    } else if (running) {
      stopPing();
      showRunning(false);
    }
    return nullptr;
  }
  if (running || portTestRunning()) return "Stop the active diagnostic first.";
  if (viewingPorts && request.action != DiagnosticAction::Ports) {
    viewingPorts = false;
    lv_obj_add_flag(portPanel, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(arpPanel, LV_OBJ_FLAG_HIDDEN);
  }
  if (request.action == DiagnosticAction::Ports) {
    if (!arpIpLines) return "ARP buffers unavailable.";
    for (uint16_t i = 0; i < arpStats().count; ++i) {
      const auto &entry = arpEntry(i);
      if (memcmp(entry.ip, request.ip, sizeof(entry.ip))) continue;
      stopLldp();
      if (!viewingArp) {
        closeManagement();
        lv_obj_scroll_to_x(footerStrip, 0, LV_ANIM_OFF);
        selectField(PingTarget);
        showArp(true);
      }
      return showPortHost(entry) ? nullptr : "TCP test unavailable.";
    }
    return "Run ARP and select a discovered host.";
  }
  if (viewingArp) {
    if (arpStats().scanning) return "Stop the active ARP scan first.";
    showArp(false);
  }
  stopLldp();
  if (request.action == DiagnosticAction::Ping) {
    if (!startPing(request.ip)) return "Check Ethernet link and IP.";
    closeManagement();
    lv_obj_scroll_to_x(footerStrip, 0, LV_ANIM_OFF);
    selectField(PingTarget);
    memcpy(target, request.ip, sizeof(target));
    showRunning(true);
  } else {
    if (!arpIpLines) return "ARP buffers unavailable.";
    if (!startArp()) return "Check Ethernet link, IP and mask.";
    closeManagement();
    lv_obj_scroll_to_x(footerStrip, 0, LV_ANIM_OFF);
    selectField(PingTarget);
    showArp(true);
  }
  return nullptr;
}

static void serviceBatteryLogExport() {
  static File log;
  if (Serial.available()) {
    const int command = Serial.read();
    if (command == 'B' && managementStarted) toggleBatteryTest();
    if (command == 'N') toggleLan();
    if (command == 'W' && managementStarted) toggleSetupHotspot();
    if (command == 'U') {
      lv_mem_monitor_t pool{};
      lv_mem_monitor(&pool);
      Serial.printf("UI polls=%lu errors=%lu max_poll_gap_us=%lu flushes=%lu psram_flushes=%lu max_flush_us=%lu pool_free=%u pool_largest=%u\n",
                    static_cast<unsigned long>(touchPollCount), static_cast<unsigned long>(touchPollErrors),
                    static_cast<unsigned long>(maxTouchPollGapUs), static_cast<unsigned long>(flushCount),
                    static_cast<unsigned long>(psramFlushCount), static_cast<unsigned long>(maxFlushUs),
                    unsigned(pool.free_size), unsigned(pool.free_biggest_size));
      touchPollCount = touchPollErrors = lastTouchPollUs = maxTouchPollGapUs = 0;
      flushCount = psramFlushCount = maxFlushUs = 0;
    }
    if (command == 'M') {
      ManagementState radio{};
      if (managementStarted && managementState(radio)) {
        Serial.printf("Management state: %lu ms old, Wi-Fi %s, IP %s, RSSI %d dBm, channel %u, BSSID %s\n",
                      static_cast<unsigned long>(millis() - radio.sampledAt),
                      radio.connected ? "connected" : radio.associated ? "waiting for DHCP" : "disconnected",
                      radio.wifiIp, radio.rssi, radio.channel, radio.bssid);
      }
      Serial.printf("System: CPU %d%%, RAM free %lu bytes, PSRAM free %lu bytes\n",
                    systemMetrics.cpuPercent, static_cast<unsigned long>(systemMetrics.ramFree),
                    static_cast<unsigned long>(systemMetrics.psramFree));
      multi_heap_info_t heap{};
      heap_caps_get_info(&heap, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
      Serial.printf("HEAP uptime_ms=%lu free=%u largest=%u min_free=%u allocated=%u blocks=%u\n",
                    static_cast<unsigned long>(millis()), unsigned(heap.total_free_bytes),
                    unsigned(heap.largest_free_block), unsigned(heap.minimum_free_bytes),
                    unsigned(heap.total_allocated_bytes), unsigned(heap.allocated_blocks));
    }
    if (command == 'L' && !log) {
      if (!sdMounted || batteryTestActive) {
        Serial.println("BATCSV ERROR stop test and check SD");
      } else {
        log = SD.open("/battery-test.csv", FILE_READ);
        if (log) Serial.println("BATCSV BEGIN");
        else Serial.println("BATCSV ERROR no CSV file");
      }
    }
  }
  if (!log || Serial.availableForWrite() < 160) return;
  if (!log.available()) {
    log.close();
    Serial.println("BATCSV END");
    return;
  }
  // Encode each bounded chunk so normal diagnostic output cannot corrupt the CSV.
  constexpr char digits[] = "0123456789abcdef";
  uint8_t bytes[64];
  const size_t count = log.read(bytes, sizeof(bytes));
  char line[140] = "BATCSV ";
  for (size_t i = 0; i < count; ++i) {
    line[7 + 2 * i] = digits[bytes[i] >> 4];
    line[8 + 2 * i] = digits[bytes[i] & 15];
  }
  line[7 + 2 * count] = '\0';
  Serial.println(line);
}

void loop() {
  serviceDisplay();
  serviceNetwork();
  sampleSystemMetrics();
  serviceBatteryLogExport();
  if (batteryTestActive && millis() - batteryTestLast >= 60000UL) {
    batteryTestLast = millis();
    if (!logBatteryTestSample()) stopBatteryTest("SD write failed");
  }
  serviceManagement();
  DiagnosticRequest request;
  const bool webAction = managementStarted && readDiagnosticRequest(request);
  const char *webError = webAction ? applyDiagnosticRequest(request) : nullptr;
  static uint32_t refreshed;
  if (webAction || millis() - refreshed >= 100) {
    if (managementStarted) {
      const auto &net = networkState();
      const EthernetSettings snapshot{saved, net.address, staticMode, savedVlan, net.assigned, net.link, net.status};
      publishEthernet(snapshot);
      static uint32_t diagnosticAt;
      if (webAction || !diagnosticAt || millis() - diagnosticAt >= 1000) {
        auto &diagnostic = *publishedDiagnostic;
        static uint32_t sampled;
        if (!fingerDown && millis() - lastTouchAt >= 250 &&
            (!sampled || (!running && !arpStats().scanning && millis() - sampled >= 4000))) {
          float value;
          uint16_t raw;
          batteryVoltage = Board_ReadBatteryVoltage(value, raw) && value >= 2.0f ? value : NAN;
          batterySampleMs = millis();
          if (isfinite(batteryVoltage)) {
            filteredVoltage = isfinite(filteredVoltage) ? 0.8f * filteredVoltage + 0.2f * batteryVoltage : batteryVoltage;
          }
          if (temperatureEnabled) readInternalClimate(ambientTemperature, internalHumidity);
          sampled = millis();
        }
        diagnostic.discovery = arpStats();
        diagnostic.ping = pingStats();
        diagnostic.pingRunning = running;
        diagnostic.system = systemMetrics;
        diagnostic.neighbor = lldpNeighbor();
        diagnostic.neighborStatus = lldpStatus();
        diagnostic.switchListening = lldpListening();
        diagnostic.link = net.link;
        diagnostic.speed100 = net.speed100;
        diagnostic.fullDuplex = net.fullDuplex;
        diagnostic.vlan = savedVlan;
        diagnostic.dns = dnsLookup();
        memcpy(diagnostic.dnsResolver, ethernetDnsResolver(), sizeof(diagnostic.dnsResolver));
        diagnostic.trace = traceResult();
        diagnostic.battery = batteryVoltage;
        diagnostic.batteryPercent = batteryPercent();
        diagnostic.batterySampleMs = batterySampleMs;
        diagnostic.ambient = ambientTemperature;
        diagnostic.humidity = internalHumidity;
        memcpy(diagnostic.target, target, 4);
        for (uint16_t i = 0; i < diagnostic.discovery.count; ++i) diagnostic.arp[i] = arpEntry(i);
        diagnostic.showPorts = viewingPorts;
        diagnostic.portsRunning = portTestRunning();
        strlcpy(diagnostic.portHostname, portHostName(), sizeof(diagnostic.portHostname));
        memcpy(diagnostic.portTarget, selectedPortHost, sizeof(selectedPortHost));
        for (uint8_t i = 0; i < servicePortCount; ++i) diagnostic.ports[i] = portResult(i);
        publishDiagnostics(diagnostic);
        diagnosticAt = millis();
      }
    }
    refreshScreen();
    refreshed = millis();
  }
  if (webAction) completeDiagnosticRequest(webError);
  serviceTouchSound();
  delay(2);
}
