// Modified from the Waveshare ESP32-C5-Touch-LCD-2.8 Arduino LVGL example.
// The original project is licensed under Apache-2.0. See LICENSE and README.md.

#include <Arduino.h>
#include <Preferences.h>
#include <lvgl.h>
#include <esp_heap_caps.h>

#include "NetworkProbe.h"
#include "Board_IO.h"
#include "Display_ST7789.h"
#include "Touch_CST3530.h"

#if LV_COLOR_DEPTH != 16
#error "This example requires LV_COLOR_DEPTH 16."
#endif

#if LV_COLOR_16_SWAP != 0
#error "This example follows the ST7789 reference project and passes LVGL RGB565 data directly. Keep LV_COLOR_16_SWAP 0."
#endif

static constexpr int LCD_DRAW_BUF_HEIGHT = 40;

static bool touch_ready = false;
static lv_disp_draw_buf_t draw_buf;
static lv_color_t *draw_buf_1 = nullptr;
static lv_color_t *draw_buf_2 = nullptr;
static lv_disp_drv_t disp_drv;
static lv_indev_drv_t indev_drv;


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
    Touch2_Read_Data();
    uint8_t pressed = Touch2_Get_XY(touchpad_x, touchpad_y, strength, &touchpad_cnt, CST3530_LCD_TOUCH_MAX_POINTS);

    if (pressed && touchpad_cnt > 0) {
      if (touchpad_x[0] >= LCD_WIDTH) {
        touchpad_x[0] = LCD_WIDTH - 1;
      }
      if (touchpad_y[0] >= LCD_HEIGHT) {
        touchpad_y[0] = LCD_HEIGHT - 1;
      }

      data->point.x = touchpad_x[0];
      data->point.y = touchpad_y[0];
      data->state = LV_INDEV_STATE_PR;
      return;
    }
  }

  data->state = LV_INDEV_STATE_REL;
}

static Preferences preferences;
enum Field : uint8_t { BoardIP, Mask, Gateway, PingTarget };
static void selectField(Field next);
static Field field = BoardIP;
static NetworkConfig saved = {{192, 168, 0, 254}, {255, 255, 255, 0}, {}};
static NetworkConfig draft;
static uint8_t target[4] = {192, 168, 1, 1};
static bool storageReady, staticMode, editingStatic, running;
static bool replaceDigits = true;
static uint8_t selectedOctet;
static lv_obj_t *statusLine, *linkLine, *fieldLabel, *message, *octetButtons[4], *swipeHint;
static lv_obj_t *presets, *digits, *results, *lastResult, *counts, *elapsed;
static lv_obj_t *addressPanel, *arpPanel, *arpProgress, *arpList, *arpIps, *arpMacs;
static lv_obj_t *portPanel, *portHost, *portMac, *portLabels[servicePortCount];
static constexpr int arpLineSpace = 14;
static char arpIpLines[arpCapacity * 16 + 1], arpMacLines[arpCapacity * 18 + 1];
static size_t arpIpUsed, arpMacUsed;
static uint16_t arpShown;
static bool viewingArp, viewingPorts;
static lv_obj_t *footer[4];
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

static lv_obj_t *makeButton(lv_obj_t *parent, const char *text, int x, int y, int w, int h,
                            lv_event_cb_t callback, void *data, const lv_font_t *font) {
  lv_obj_t *obj = lv_btn_create(parent);
  lv_obj_set_pos(obj, x, y);
  lv_obj_set_size(obj, w, h);
  lv_obj_set_style_bg_color(obj, lv_color_hex(control), 0);
  lv_obj_set_style_shadow_width(obj, 0, 0);
  lv_obj_add_event_cb(obj, callback, LV_EVENT_CLICKED, data);
  lv_obj_center(makeLabel(obj, text, 0, 0, font));
  return obj;
}

static uint8_t *editedValue() {
  switch (field) {
    case Mask: return draft.mask;
    case Gateway: return draft.gateway;
    case PingTarget: return target;
    default: return draft.ip;
  }
}

static void refreshEditor() {
  static const char *names[] = {"", "MASK", "GW", "PING TARGET"};
  setLabel(fieldLabel, names[field]);
  if (field != PingTarget && editingStatic) lv_obj_clear_flag(swipeHint, LV_OBJ_FLAG_HIDDEN);
  else lv_obj_add_flag(swipeHint, LV_OBJ_FLAG_HIDDEN);
  const auto &net = networkState();
  const bool viewingDhcp = field == BoardIP && !editingStatic;
  const uint8_t *value = viewingDhcp ? net.address.ip : editedValue();
  for (uint8_t i = 0; i < 4; ++i) {
    char number[4];
    snprintf(number, sizeof(number), "%u", value[i]);
    setLabel(lv_obj_get_child(octetButtons[i], 0), number);
    lv_obj_set_style_bg_color(octetButtons[i],
                             lv_color_hex(!running && i == selectedOctet ? selected : control), 0);
  }
}

static void selectField(Field next) {
  field = next;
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
  if (running) return;
  if (field == BoardIP) editingStatic = true;
  selectedOctet = static_cast<uint8_t>(reinterpret_cast<uintptr_t>(lv_event_get_user_data(event)));
  replaceDigits = true;
  setLabel(message, "");
  refreshEditor();
}

static void editOctet(lv_event_t *event) {
  if (running) return;
  lv_obj_t *matrix = lv_event_get_target(event);
  const bool preset = matrix == presets;
  const char *key = lv_btnmatrix_get_btn_text(matrix, lv_btnmatrix_get_selected_btn(matrix));
  if (!key) return;
  if (field == BoardIP) editingStatic = true;
  uint8_t &octet = editedValue()[selectedOctet];
  if (strcmp(key, "NEXT") == 0) {
    selectedOctet = (selectedOctet + 1) % 4;
    replaceDigits = true;
  } else if (strcmp(key, "DEL") == 0) {
    octet /= 10;
    replaceDigits = false;
  } else {
    const int number = atoi(key);
    const int candidate = preset || replaceDigits ? number : octet * 10 + number;
    if (candidate > 255) {
      setLabel(message, "0-255 only");
      return;
    }
    octet = candidate;
    replaceDigits = preset;
  }
  setLabel(message, "");
  refreshEditor();
}

static void swipeAddress(lv_event_t *) {
  if (running || field == PingTarget || !editingStatic) return;
  lv_indev_t *input = lv_indev_get_act();
  const lv_dir_t direction = lv_indev_get_gesture_dir(input);
  if (direction == LV_DIR_LEFT || direction == LV_DIR_RIGHT) {
    lv_indev_wait_release(input);
    selectField(static_cast<Field>((field + (direction == LV_DIR_LEFT ? 1 : 2)) % 3));
  }
}

static uint32_t packed(const uint8_t *bytes) {
  return (uint32_t(bytes[0]) << 24) | (uint32_t(bytes[1]) << 16) |
         (uint32_t(bytes[2]) << 8) | bytes[3];
}

static const char *validateStatic() {
  const uint32_t ip = packed(draft.ip), mask = packed(draft.mask), gw = packed(draft.gateway);
  const uint32_t host = ~mask;
  if (!mask || (host & (host + 1))) return "Invalid mask";
  if (!draft.ip[0] || draft.ip[0] == 127 || draft.ip[0] >= 224 ||
      (host > 1 && (!(ip & host) || (ip & host) == host))) return "Invalid board IP";
  if (gw && (((gw ^ ip) & mask) || gw == ip ||
             (host > 1 && (!(gw & host) || (gw & host) == host)))) return "Invalid GW";
  return nullptr;
}

static bool saveConfig(const NetworkConfig &config, bool useStatic) {
  uint8_t record[13] = {};
  memcpy(record, config.ip, 4);
  memcpy(record + 4, config.mask, 4);
  memcpy(record + 8, config.gateway, 4);
  record[12] = useStatic;
  return storageReady && preferences.putBytes("net", record, sizeof(record)) == sizeof(record);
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
  if (!startPortTest(entry.ip)) {
    setLabel(arpProgress, "TCP test unavailable");
    return;
  }
  const auto &ip = entry.ip;
  const auto &mac = entry.mac;
  lv_label_set_text_fmt(portHost, "%u.%u.%u.%u", ip[0], ip[1], ip[2], ip[3]);
  lv_label_set_text_fmt(portMac, "%02X:%02X:%02X:%02X:%02X:%02X",
                        mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
  viewingPorts = true;
  lv_obj_add_flag(arpPanel, LV_OBJ_FLAG_HIDDEN);
  lv_obj_clear_flag(portPanel, LV_OBJ_FLAG_HIDDEN);
}

static void footerClick(lv_event_t *event) {
  const auto action = reinterpret_cast<uintptr_t>(lv_event_get_user_data(event));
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
    editingStatic = true;
    selectField(BoardIP);
  } else if (action == 3) {
    selectField(PingTarget);
  } else if (action == 2) {
    if (field == PingTarget) {
      if (startArp()) showArp(true);
      else setLabel(message, "Check link, IP and mask");
      return;
    }
    if (!saveConfig(saved, false)) {
      setLabel(message, "Save failed");
      return;
    }
    staticMode = editingStatic = false;
    selectField(BoardIP);
    applyNetwork(false, saved);
  } else if (field == PingTarget) {
    if (!target[0] || target[0] == 127 || target[0] >= 224) {
      setLabel(message, "Invalid target");
      return;
    }
    if (!startPing(target)) {
      setLabel(message, "Check link and IP");
      return;
    }
    setLabel(message, "");
    showRunning(true);
  } else {
    if (!editingStatic) {
      setLabel(message, "Select IP to edit");
      return;
    }
    if (const char *error = validateStatic()) {
      setLabel(message, error);
      return;
    }
    if (!saveConfig(draft, true)) {
      setLabel(message, "Save failed");
      return;
    }
    saved = draft;
    staticMode = true;
    applyNetwork(true, saved);
    setLabel(message, networkState().assigned ? "Applied" : networkState().status);
  }
}

static lv_obj_t *makeKeypad(lv_obj_t *screen, const char **keys, int y, int height) {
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
  lv_obj_add_event_cb(obj, editOctet, LV_EVENT_VALUE_CHANGED, nullptr);
  return obj;
}

static void createEditor() {
  storageReady = preferences.begin("lan-tester", false);
  uint8_t record[13];
  if (storageReady && preferences.isKey("net")) {
    const size_t length = preferences.getBytesLength("net");
    if ((length == 5 || length == sizeof(record)) &&
        preferences.getBytes("net", record, length) == length && record[length - 1] <= 1) {
      memcpy(saved.ip, record, 4);
      if (length == sizeof(record)) {
        memcpy(saved.mask, record + 4, 4);
        memcpy(saved.gateway, record + 8, 4);
      }
      staticMode = record[length - 1];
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
  lv_obj_add_event_cb(address, swipeAddress, LV_EVENT_GESTURE, nullptr);
  swipeHint = lv_obj_create(address);
  lv_obj_remove_style_all(swipeHint);
  lv_obj_clear_flag(swipeHint, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_set_pos(swipeHint, 316, 5);
  lv_obj_set_size(swipeHint, 3, 27);
  lv_obj_set_style_bg_color(swipeHint, lv_color_hex(0xFFA545), 0);
  lv_obj_set_style_bg_opa(swipeHint, LV_OPA_COVER, 0);
  for (uint8_t i = 0; i < 4; ++i) {
    octetButtons[i] = makeButton(address, "", 3 + 80 * i, 0, 69, 37, selectOctet,
                                  reinterpret_cast<void *>(static_cast<uintptr_t>(i)),
                                  &lv_font_montserrat_28);
    if (i < 3) makeLabel(address, ".", 73 + 80 * i, 5, &lv_font_montserrat_28);
  }

  static const char *quick[] = {"192", "168", "255", "10", "1", "0", ""};
  static const char *keys[] = {"1", "2", "3", "\n", "4", "5", "6", "\n",
                               "7", "8", "9", "\n", "DEL", "0", "NEXT", ""};
  presets = makeKeypad(screen, quick, 71, 25);
  digits = makeKeypad(screen, keys, 98, 106);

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

  static const char *captions[] = {"IP", "APPLY", "DHCP", "PING"};
  const int positions[] = {0, 66, 170, 246};
  const int widths[] = {64, 102, 74, 74};
  for (uintptr_t i = 0; i < 4; ++i) {
    footer[i] = makeButton(screen, captions[i], positions[i], 207, widths[i], 33,
                           footerClick, reinterpret_cast<void *>(i), &lv_font_montserrat_14);
  }
  lv_obj_update_layout(screen);
  Serial.printf("Layout %dx%d; keypad %dx%d; footer height %d\n",
                lv_disp_get_hor_res(nullptr), lv_disp_get_ver_res(nullptr),
                lv_obj_get_width(digits), lv_obj_get_height(digits), lv_obj_get_height(footer[1]));
  refreshEditor();
}

static void refreshScreen() {
  const auto &net = networkState();
  const auto &m = net.address.mask;
  const auto &g = net.address.gateway;
  char line[80];
  const char *link = !net.link ? "DOWN" : net.speed100
          ? (net.fullDuplex ? "UP 100M Full" : "UP 100M Half")
          : (net.fullDuplex ? "UP 10M Full" : "UP 10M Half");
  snprintf(line, sizeof(line), "Link %s", link);
  setLabel(linkLine, line);
  snprintf(line, sizeof(line), "Mask %u.%u.%u.%u   GW %u.%u.%u.%u",
           m[0], m[1], m[2], m[3], g[0], g[1], g[2], g[3]);
  setLabel(statusLine, line);
  if (field == BoardIP && !editingStatic) {
    refreshEditor();
    setLabel(message, net.status);
  }
  if (!viewingArp && lv_label_get_text(message)[0]) lv_obj_add_flag(statusLine, LV_OBJ_FLAG_HIDDEN);
  else lv_obj_clear_flag(statusLine, LV_OBJ_FLAG_HIDDEN);
  setLabel(lv_obj_get_child(footer[1], 0), viewingPorts ? "BACK" : running || viewingArp
           ? "CANCEL" : field == PingTarget ? "START" : "APPLY");
  setLabel(lv_obj_get_child(footer[2], 0), field == PingTarget ? "ARP" : "DHCP");
  lv_obj_set_style_bg_color(footer[3], lv_color_hex(field == PingTarget ? selected : control), 0);
  lv_obj_set_style_bg_color(footer[2], lv_color_hex(viewingArp || (field != PingTarget && !staticMode) ? selected : control), 0);
  lv_obj_set_style_bg_color(footer[0], lv_color_hex(field != PingTarget && editingStatic ? selected : control), 0);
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
  draw_buf_2 = static_cast<lv_color_t *>(heap_caps_malloc(buf_pixels * sizeof(lv_color_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
  if (!draw_buf_1 || !draw_buf_2) {
    free(draw_buf_1);
    free(draw_buf_2);
    draw_buf_1 = static_cast<lv_color_t *>(heap_caps_malloc(buf_pixels * sizeof(lv_color_t), MALLOC_CAP_8BIT));
    draw_buf_2 = static_cast<lv_color_t *>(heap_caps_malloc(buf_pixels * sizeof(lv_color_t), MALLOC_CAP_8BIT));
  }

  if (!draw_buf_1 || !draw_buf_2) {
    Serial.println("LVGL draw buffer allocation failed");
    while (true) {
      delay(1000);
    }
  }

  lv_disp_draw_buf_init(&draw_buf, draw_buf_1, draw_buf_2, buf_pixels);

  lv_disp_drv_init(&disp_drv);
  disp_drv.hor_res = LCD_WIDTH;
  disp_drv.ver_res = LCD_HEIGHT;
  disp_drv.sw_rotate = 1;
  disp_drv.rotated = LV_DISP_ROT_90;
  disp_drv.rounder_cb = alignRotatedArea;
  disp_drv.flush_cb = display_flush;
  disp_drv.draw_buf = &draw_buf;
  lv_disp_drv_register(&disp_drv);

  if (touch_ready) {
    lv_indev_drv_init(&indev_drv);
    indev_drv.type = LV_INDEV_TYPE_POINTER;
    indev_drv.read_cb = touch_read;
    lv_indev_drv_register(&indev_drv);
  }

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


}


void setup() {
  setupDisplay();
  setupNetwork();
  applyNetwork(staticMode, saved);
}

void loop() {
  serviceNetwork();
  static uint32_t refreshed;
  if (millis() - refreshed >= 100) {
    refreshScreen();
    refreshed = millis();
  }
  serviceDisplay();
  delay(5);
}
