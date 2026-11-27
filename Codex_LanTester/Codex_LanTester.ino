// Modified from the Waveshare ESP32-C5-Touch-LCD-2.8 Arduino LVGL example.
// The original project is licensed under Apache-2.0. See LICENSE and README.md.

#include <Arduino.h>
#include <Preferences.h>
#include <lvgl.h>
#include <esp_heap_caps.h>

#include "NetworkProbe.h"
#include "Management.h"
#include "TouchSound.h"
#include "Board_IO.h"
#include "Display_ST7789.h"
#include "Touch_CST3530.h"

#if LV_COLOR_DEPTH != 16
#error "This example requires LV_COLOR_DEPTH 16."
#endif

#if LV_COLOR_16_SWAP != 0
#error "This example follows the ST7789 reference project and passes LVGL RGB565 data directly. Keep LV_COLOR_16_SWAP 0."
#endif

static constexpr int LCD_DRAW_BUF_HEIGHT = 16;

static bool touch_ready = false;
static uint8_t touchReadFailures;
static uint32_t lastTouchRecovery;
static lv_disp_draw_buf_t draw_buf;
static lv_color_t *draw_buf_1 = nullptr;
static lv_disp_drv_t disp_drv;
static lv_indev_drv_t indev_drv;
static bool fingerDown, touchDragged;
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
  LCD_addWindow(area->x1, area->y1, area->x2, area->y2, (uint16_t *)&color_p->full);
  lv_disp_flush_ready(drv);
}

static void touch_read(lv_indev_drv_t *drv, lv_indev_data_t *data)
{
  (void)drv;

  uint16_t touchpad_x[CST3530_LCD_TOUCH_MAX_POINTS] = {0};
  uint16_t touchpad_y[CST3530_LCD_TOUCH_MAX_POINTS] = {0};
  uint16_t strength[CST3530_LCD_TOUCH_MAX_POINTS] = {0};
  uint8_t touchpad_cnt = 0;

  if (touch_ready) {
    if (!Touch2_Read_Data()) {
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
static char arpIpLines[arpCapacity * 16 + 1], arpMacLines[arpCapacity * 18 + 1];
static size_t arpIpUsed, arpMacUsed;
static uint16_t arpShown;
static bool viewingArp, viewingPorts;
static lv_obj_t *footer[4];
static lv_obj_t *footerStrip, *diagnosticsPage, *settingsPage, *settingsButton, *settingsTabs[5];
static lv_obj_t *managementPanel, *managementTitle, *managementText;
static lv_obj_t *vlanModeButton, *vlanIdInput, *vlanKeyboard, *vlanApplyButton;
static uint16_t savedVlan;
static uint16_t draftVlan;
static bool draftTagged, replaceVlanDigits;
static constexpr uint32_t accent = 0xFFA545;
static float batteryVoltage = NAN, ambientTemperature = NAN;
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
  static const char *names[] = {"IP", "MASK", "GW", "PING TARGET"};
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
  if (y >= 207 && !running && !viewingArp && !viewingPorts) {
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
      if (staticMode && !savedVlan && !networkState().assigned) error = networkState().status;
    }
    const auto &net = networkState();
    const EthernetSettings snapshot{saved, net.address, staticMode, savedVlan, net.assigned, net.link, net.status};
    publishEthernet(snapshot);
    completeEthernetRequest(error);
  }
}

static void closeManagement() {
  managementView = 0;
  lv_obj_add_flag(managementPanel, LV_OBJ_FLAG_HIDDEN);
}

static void managementClick(lv_event_t *event) {
  if (touchDragged) return;
  if (running || viewingArp || viewingPorts) return;
  const auto action = reinterpret_cast<uintptr_t>(lv_event_get_user_data(event));
  if (action == 0) {
    closeManagement();
    lv_obj_scroll_to_x(footerStrip, 0, LV_ANIM_ON);
    return;
  }
  managementView = action;
  setLabel(managementText, "");
  if (action == 4) {
    draftTagged = savedVlan != 0;
    draftVlan = savedVlan ? savedVlan : 1;
    replaceVlanDigits = true;
  }
  lv_obj_move_foreground(managementPanel);
  lv_obj_clear_flag(managementPanel, LV_OBJ_FLAG_HIDDEN);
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
      if (startArp()) showArp(true);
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

static void createEditor() {
  storageReady = preferences.begin("lan-tester", false);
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
  statusLine = makeLabel(screen, "", 4, 16, &lv_font_montserrat_14, 0xB5C6D6);
  fieldLabel = makeLabel(screen, "", 0, 0, &lv_font_montserrat_14, 0xB5C6D6);
  lv_obj_align(fieldLabel, LV_ALIGN_TOP_RIGHT, -5, 0);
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
  static const char *settingsNames[] = {"BACK", "WI-FI", "WEB", "INFO", "VLAN"};
  for (uintptr_t i = 0; i < 5; ++i) {
    settingsTabs[i] = makeButton(settingsPage, settingsNames[i], 5 + i * 63, 0, 61, 33,
                                 managementClick, reinterpret_cast<void *>(i), &lv_font_montserrat_14);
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
  lv_obj_set_style_bg_color(managementPanel, lv_color_hex(background), 0);
  lv_obj_set_style_bg_opa(managementPanel, LV_OPA_COVER, 0);
  managementTitle = makeLabel(managementPanel, "", 8, 5, &lv_font_montserrat_28);
  managementText = makeLabel(managementPanel, "", 8, 43, &lv_font_montserrat_14);
  lv_obj_set_width(managementText, 302);
  lv_obj_set_style_text_line_space(managementText, 4, 0);
  settingsButton = makeButton(managementPanel, "START SETUP AP", 8, 132, 210, 37,
                              hotspotClick, nullptr, &lv_font_montserrat_14);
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
  lv_obj_add_flag(managementPanel, LV_OBJ_FLAG_HIDDEN);
  lv_obj_update_layout(screen);
  Serial.printf("Layout %dx%d; keypad %dx%d; footer height %d\n",
                lv_disp_get_hor_res(nullptr), lv_disp_get_ver_res(nullptr),
                lv_obj_get_width(digits), lv_obj_get_height(digits), lv_obj_get_height(footer[1]));
  refreshEditor();
}

static bool readAmbientTemperature(float &temperature) {
  // SHTC3 sequence from the Waveshare board example.
  constexpr uint8_t sensor = 0x70;
  auto command = [](uint16_t value) {
    Wire.beginTransmission(sensor);
    Wire.write(value >> 8);
    Wire.write(value & 0xff);
    return Wire.endTransmission() == 0;
  };
  if (!command(0x3517)) return false;
  delayMicroseconds(240);
  if (!command(0x7866)) {
    command(0xB098);
    return false;
  }
  delay(20);
  const size_t received = Wire.requestFrom(sensor, static_cast<uint8_t>(6));
  uint8_t data[6] = {};
  for (size_t i = 0; i < received && i < sizeof(data); ++i) data[i] = Wire.read();
  command(0xB098);
  if (received != sizeof(data)) return false;
  uint8_t crc = 0xff;
  for (uint8_t i = 0; i < 2; ++i) {
    crc ^= data[i];
    for (uint8_t bit = 0; bit < 8; ++bit) crc = (crc & 0x80) ? (crc << 1) ^ 0x31 : crc << 1;
  }
  if (crc != data[2]) return false;
  const uint16_t raw = (uint16_t(data[0]) << 8) | data[1];
  temperature = -45.0f + 175.0f * raw / 65535.0f;
  return true;
}

static void refreshManagement() {
  if (!managementView) return;
  ManagementState state{};
  if (managementStarted) managementState(state);
  static const char *titles[] = {"", "WI-FI", "WEB", "INFO", ""};
  setLabel(managementTitle, titles[managementView]);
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
  char text[240];
  if (managementView == 1) {
    if (!managementStarted) lv_obj_add_state(settingsButton, LV_STATE_DISABLED);
    lv_obj_clear_flag(settingsButton, LV_OBJ_FLAG_HIDDEN);
    setLabel(lv_obj_get_child(settingsButton, 0), state.apOn ? "STOP SETUP AP" : "START SETUP AP");
    snprintf(text, sizeof(text), "SSID %s: %s\nStation IP: %s\nSetup AP: %s%s",
             state.connected ? "UP" : "DOWN", state.network[0] ? state.network : "-",
             state.connected ? state.wifiIp : "-",
             state.apOn ? state.hotspot : "off", state.apOn ? "\nSee WEB for password and URL." : "");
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
      static char battery[20] = "Unavailable";
      static char temperature[20] = "Unavailable";
      if (isfinite(batteryVoltage)) snprintf(battery, sizeof(battery), "%.2f V", static_cast<double>(batteryVoltage));
      else strlcpy(battery, "Unavailable", sizeof(battery));
      if (isfinite(ambientTemperature)) snprintf(temperature, sizeof(temperature), "%.1f C", static_cast<double>(ambientTemperature));
      else strlcpy(temperature, "Unavailable", sizeof(temperature));
      char wifi[45];
      if (state.connected) snprintf(wifi, sizeof(wifi), "%d dBm / CH %u", state.rssi, state.channel);
      else strlcpy(wifi, "Station down", sizeof(wifi));
      snprintf(text, sizeof(text), "Firmware %s\nBattery: %s\nAmbient: %s\nWi-Fi: %s",
               firmwareVersion, battery, temperature, wifi);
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
    lv_obj_set_width(footer[0], pingFooter ? 64 : 104);
    lv_obj_set_x(footer[2], pingFooter ? 170 : 106);
    lv_obj_set_width(footer[2], pingFooter ? 74 : 104);
    lv_obj_set_x(footer[3], pingFooter ? 246 : 212);
    lv_obj_set_width(footer[3], pingFooter ? 69 : 103);
  }
  setLabel(lv_obj_get_child(footer[1], 0), viewingPorts ? "BACK" : running || viewingArp ? "CANCEL" : "START");
  setLabel(lv_obj_get_child(footer[2], 0), field == PingTarget ? "ARP" : editingStatic ? "DHCP OFF" : "DHCP ON");
  lv_obj_set_style_bg_color(footer[3], lv_color_hex(field == PingTarget ? selected : control), 0);
  lv_obj_set_style_bg_color(footer[2], lv_color_hex(viewingArp ? selected : control), 0);
  lv_obj_set_style_bg_color(footer[0], lv_color_hex(field != PingTarget ? selected : control), 0);
  for (uint8_t i = 1; i < 5; ++i) {
    lv_obj_set_style_text_color(lv_obj_get_child(settingsTabs[i], 0),
                                lv_color_hex(managementView == i ? accent : 0xF1F5F9), 0);
  }
  lv_obj_set_style_text_color(lv_obj_get_child(footer[0], 0),
                              lv_color_hex(!managementView && field != PingTarget ? accent : 0xF1F5F9), 0);
  lv_obj_set_style_text_color(lv_obj_get_child(footer[2], 0),
                              lv_color_hex(viewingArp ? accent : 0xF1F5F9), 0);
  lv_obj_set_style_text_color(lv_obj_get_child(footer[3], 0),
                              lv_color_hex(!managementView && field == PingTarget && !viewingArp ? accent : 0xF1F5F9), 0);
  if (running || viewingArp || viewingPorts) {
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
        arpIpUsed += snprintf(arpIpLines + arpIpUsed, sizeof(arpIpLines) - arpIpUsed,
                              "%s%u.%u.%u.%u", arpShown ? "\n" : "", ip[0], ip[1], ip[2], ip[3]);
        arpMacUsed += snprintf(arpMacLines + arpMacUsed, sizeof(arpMacLines) - arpMacUsed,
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
  LCD_Init();
  touch_ready = TOUCH2_Init();

  lv_init();

  const uint32_t buf_pixels = LCD_WIDTH * LCD_DRAW_BUF_HEIGHT;
  draw_buf_1 = static_cast<lv_color_t *>(heap_caps_malloc(buf_pixels * sizeof(lv_color_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
  if (!draw_buf_1) {
    Serial.println("LVGL draw buffer allocation failed");
    while (true) {
      delay(1000);
    }
  }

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
  Serial.println("LVGL IP editor started");
}

static void serviceDisplay()
{
  static uint32_t previous = millis();
  const uint32_t now = millis();
  lv_tick_inc(now - previous);
  previous = now;
  lv_timer_handler();
  if (swipePage >= 0) {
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
  setupTouchSound();
  setupNetwork();
  applyNetwork(staticMode, saved, savedVlan);
  managementStarted = setupManagement();
}

static const char *applyDiagnosticRequest(const DiagnosticRequest &request) {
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
    for (uint16_t i = 0; i < arpStats().count; ++i) {
      const auto &entry = arpEntry(i);
      if (memcmp(entry.ip, request.ip, sizeof(entry.ip))) continue;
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
  if (request.action == DiagnosticAction::Ping) {
    if (!startPing(request.ip)) return "Check Ethernet link and IP.";
    closeManagement();
    lv_obj_scroll_to_x(footerStrip, 0, LV_ANIM_OFF);
    selectField(PingTarget);
    memcpy(target, request.ip, sizeof(target));
    showRunning(true);
  } else {
    if (!startArp()) return "Check Ethernet link, IP and mask.";
    closeManagement();
    lv_obj_scroll_to_x(footerStrip, 0, LV_ANIM_OFF);
    selectField(PingTarget);
    showArp(true);
  }
  return nullptr;
}

void loop() {
  serviceDisplay();
  serviceNetwork();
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
        static DiagnosticSnapshot diagnostic;
        static uint32_t sampled;
        if (!fingerDown && millis() - lastTouchAt >= 250 &&
            (!sampled || (!running && !arpStats().scanning && millis() - sampled >= 4000))) {
          float value;
          uint16_t raw;
          batteryVoltage = Board_ReadBatteryVoltage(value, raw) && value >= 2.0f ? value : NAN;
          ambientTemperature = readAmbientTemperature(value) ? value : NAN;
          sampled = millis();
        }
        diagnostic.discovery = arpStats();
        diagnostic.ping = pingStats();
        diagnostic.pingRunning = running;
        diagnostic.battery = batteryVoltage;
        diagnostic.ambient = ambientTemperature;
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
