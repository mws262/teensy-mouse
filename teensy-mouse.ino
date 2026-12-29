// Dual-Teensy 4.1 Hardware Keyboard/Mouse Switch (Stage 2)
//
// Unified firmware for BOTH Teensy 4.1 boards:
//   - NODE_ID = 1 (Teensy 1 / Desktop / Master): UART on Serial2 (RX2=Pin 7, TX2=Pin 8)
//   - NODE_ID = 2 (Teensy 2 / Laptop  / Peer)  : UART on Serial4 (RX4=Pin 16, TX4=Pin 17)
//
// Either Teensy's 5-pin USB Host port can host a USB Mouse, USB Keyboard, or Hub.
// All input is routed to the active PC (locally via USB HID or over 1 Mbaud COBS UART).
//
// Switching controls:
//   - Keyboard hotkey : Double-tap Scroll Lock (within 400 ms) OR Right Ctrl + Right Shift
//   - Physical button : Momentary switch on Pin 2 to GND (either Teensy)
//   - USB Serial debug: Send '1' (PC1), '2' (PC2), 's' (toggle), or 'i' (status/stats)
//
// LED_BUILTIN (Pin 13) status:
//   - Solid ON (briefly flickers on input) : This PC is ACTIVE & UART link is UP
//   - Short blip once per second           : Other PC is active & UART link is UP
//   - Fast blinking (100 ms)               : UART link DOWN (no peer heartbeat)

#include <Arduino.h>
#include <EEPROM.h>
#include <USBHost_t36.h>
#include "NodeConfig.h"
#include "LinkProtocol.h"
#include "PeerOta.h"

#if !defined(MOUSE_INTERFACE) || !defined(KEYBOARD_INTERFACE)
#error "Compile with USB Type Serial+Keyboard+Mouse+Joystick (teensy:avr:teensy41:usb=serialhid)"
#endif

#ifndef NODE_ID
#error "NODE_ID must be defined in NodeConfig.h (1 or 2)"
#endif

#if NODE_ID == 1
static constexpr uint8_t LOCAL_NODE_ID = TARGET_PC1;
static HardwareSerialIMXRT &LINK_UART = Serial2;  // Teensy 1: RX2=Pin 7, TX2=Pin 8
#elif NODE_ID == 2
static constexpr uint8_t LOCAL_NODE_ID = TARGET_PC2;
static HardwareSerialIMXRT &LINK_UART = Serial4;  // Teensy 2: RX4=Pin 16, TX4=Pin 17
#else
#error "NODE_ID must be 1 or 2"
#endif

static constexpr uint8_t SWITCH_BUTTON_PIN = 2;  // Optional momentary button to GND

// ---------------------------------------------------------------------------
// Transparent USB Host Mouse driver (lossless 16-bit deltas, persistent buttons)
// ---------------------------------------------------------------------------
class TransparentMouseHost : public USBHIDInput {
public:
  explicit TransparentMouseHost(USBHost &) {
    USBHIDParser::driver_ready_for_hid_collection(this);
  }

  bool takeSnapshot(uint8_t &buttons, int32_t &dx, int32_t &dy,
                    int32_t &wheel, int32_t &wheelH) {
    bool event = false;
    noInterrupts();
    buttons = buttons_;
    dx = acc_x_;
    dy = acc_y_;
    wheel = acc_wheel_;
    wheelH = acc_wheel_h_;
    event = has_event_;

    acc_x_ = 0;
    acc_y_ = 0;
    acc_wheel_ = 0;
    acc_wheel_h_ = 0;
    has_event_ = false;
    interrupts();
    return event;
  }

protected:
  hidclaim_t claim_collection(USBHIDParser *, Device_t *dev, uint32_t topusage) override {
    if (topusage != 0x10002 && topusage != 0x10001) return CLAIM_NO;
    if (mydevice != nullptr && dev != mydevice) return CLAIM_NO;
    mydevice = dev;
    collections_claimed_++;
    return CLAIM_REPORT;
  }

  void disconnect_collection(Device_t *) override {
    if (collections_claimed_ > 0 && --collections_claimed_ == 0) {
      mydevice = nullptr;
      buttons_ = 0;
      acc_x_ = acc_y_ = acc_wheel_ = acc_wheel_h_ = 0;
      has_event_ = true;
    }
  }

  void hid_input_begin(uint32_t, uint32_t, int, int) override { in_report_ = true; }

  void hid_input_data(uint32_t usage, int32_t value) override {
    const uint32_t page = usage >> 16;
    const uint32_t u = usage & 0xFFFF;
    if (page == 9 && u >= 1 && u <= 8) {
      const uint8_t mask = static_cast<uint8_t>(1u << (u - 1));
      if (value == 0) buttons_ &= ~mask;
      else            buttons_ |= mask;
    } else if (page == 1) {
      switch (u) {
        case 0x30: acc_x_ += value; break;
        case 0x31: acc_y_ += value; break;
        case 0x32: acc_wheel_h_ += value; break;
        case 0x38: acc_wheel_ += value; break;
      }
    } else if (page == 12 && u == 0x238) {
      acc_wheel_h_ += value;
    }
  }

  void hid_input_end() override {
    if (in_report_) {
      has_event_ = true;
      in_report_ = false;
    }
  }

private:
  uint8_t collections_claimed_ = 0;
  volatile bool in_report_ = false;
  volatile bool has_event_ = false;
  volatile uint8_t buttons_ = 0;
  volatile int32_t acc_x_ = 0;
  volatile int32_t acc_y_ = 0;
  volatile int32_t acc_wheel_ = 0;
  volatile int32_t acc_wheel_h_ = 0;
};

// ---------------------------------------------------------------------------
// KeyboardController subclass that fixes USBHost_t36's LED output bugs:
//   1. Uses the keyboard's actual bInterfaceNumber (not hardcoded wIndex=0)
//   2. Parses the HID Report Descriptor for the LED Output Report ID (if any)
//   3. Delays initial LED sync slightly after connect to avoid SET_IDLE collision
// ---------------------------------------------------------------------------
class LedFixKeyboardController : public KeyboardController {
public:
  explicit LedFixKeyboardController(USBHost &host) : KeyboardController(host) {}

  bool sendSyncedLeds(uint8_t leds) {
    if (kb_parser_ == nullptr) return false;
    if ((millis() - kb_connect_ms_) < 150) return false;

    uint8_t len = 1;
    uint16_t wValue = 0x0200u;
    if (kb_led_report_id_ == 0) {
      led_buf_[0] = leds;
    } else {
      led_buf_[0] = kb_led_report_id_;
      led_buf_[1] = leds;
      len = 2;
      wValue = static_cast<uint16_t>(0x0200u | kb_led_report_id_);
    }

    // Some keyboards accept LEDs via Interrupt OUT endpoint; all HID keyboards
    // should accept EP0 Control SET_REPORT on the keyboard's bInterfaceNumber.
    if (kb_parser_->outSize() > 0) {
      kb_parser_->sendPacket(led_buf_, len);
    }
    return kb_parser_->sendControlPacket(0x21, 0x09, wValue, kb_interface_, len, led_buf_);
  }

  uint8_t keyboardInterface() const { return kb_interface_; }
  uint8_t ledReportId() const { return kb_led_report_id_; }
  uint16_t outEndpointSize() const { return (kb_parser_ != nullptr) ? kb_parser_->outSize() : 0; }

protected:
  hidclaim_t claim_collection(USBHIDParser *driver, Device_t *dev, uint32_t topusage) override {
    hidclaim_t res = KeyboardController::claim_collection(driver, dev, topusage);
    if (res == CLAIM_REPORT && driver != nullptr && kb_parser_ == nullptr) {
      const bool is_kb = ((driver->interfaceSubClass() == 1) && (driver->interfaceProtocol() == 1)) ||
                         (topusage == 0x10006u);
      if (is_kb) {
        kb_parser_ = driver;
        kb_interface_ = driver->interfaceNumber();
        kb_led_report_id_ = findLedOutputReportId(
            driver->getHIDReportDescriptor(), driver->getHIDReportDescriptorSize());
        kb_connect_ms_ = millis();
      }
    }
    return res;
  }

  void disconnect_collection(Device_t *dev) override {
    KeyboardController::disconnect_collection(dev);
    if (!static_cast<bool>(*this)) {
      kb_parser_ = nullptr;
      kb_interface_ = 0;
      kb_led_report_id_ = 0;
    }
  }

private:
  static uint8_t findLedOutputReportId(const uint8_t *desc, uint16_t len) {
    if (desc == nullptr || len == 0) return 0;
    uint16_t usage_page = 0;
    uint8_t report_id = 0;
    uint16_t i = 0;

    while (i < len) {
      const uint8_t tag = desc[i++];
      if (tag == 0xFE) {  // Long item
        if (i + 1 >= len) break;
        const uint8_t data_len = desc[i];
        i += static_cast<uint16_t>(2 + data_len);
        continue;
      }

      uint8_t size = tag & 0x03;
      if (size == 3) size = 4;
      if (i + size > len) break;

      const uint8_t btype = (tag >> 2) & 0x03;
      const uint8_t btag  = (tag >> 4) & 0x0F;

      uint32_t val = 0;
      for (uint8_t b = 0; b < size; ++b) {
        val |= static_cast<uint32_t>(desc[i + b]) << (8u * b);
      }
      i += size;

      if (btype == 1 && btag == 0) {
        usage_page = static_cast<uint16_t>(val);  // Global Usage Page
      } else if (btype == 1 && btag == 8) {
        report_id = static_cast<uint8_t>(val);    // Global Report ID
      } else if (btype == 0 && btag == 9) {
        // Main Output item: check if it's for LEDs (Usage Page 0x08)
        if (usage_page == 0x08) {
          return report_id;
        }
      }
    }
    return 0;
  }

  USBHIDParser *kb_parser_ = nullptr;
  uint8_t kb_interface_ = 0;
  uint8_t kb_led_report_id_ = 0;
  uint32_t kb_connect_ms_ = 0;
  uint8_t led_buf_[4] = {};
};

// ---------------------------------------------------------------------------
// Fallback HID Keyboard/Keypad host driver for MMO/RPG mice whose side
// number pad lives on an interface with bInterfaceProtocol == 2 (Mouse),
// which USBHost_t36's KeyboardController explicitly rejects.
// Supports both 6KRO Array and NKRO Variable HID keyboard reports.
// ---------------------------------------------------------------------------
class MmoKeypadHost : public USBHIDInput {
public:
  explicit MmoKeypadHost(USBHost &) {
    USBHIDParser::driver_ready_for_hid_collection(this);
  }

  bool takeState(KeyStatePayload &out) {
    bool changed = false;
    noInterrupts();
    if (dirty_) {
      out = state_;
      dirty_ = false;
      changed = true;
    }
    interrupts();
    return changed;
  }

  KeyStatePayload currentState() const {
    KeyStatePayload copy;
    noInterrupts();
    copy = state_;
    interrupts();
    return copy;
  }

protected:
  hidclaim_t claim_collection(USBHIDParser *, Device_t *dev, uint32_t topusage) override {
    // Claim Keyboard (0x10006) or Keypad (0x10007) even on Mouse-protocol interfaces
    if (topusage != 0x10006u && topusage != 0x10007u) return CLAIM_NO;
    if (mydevice != nullptr && dev != mydevice) return CLAIM_NO;
    mydevice = dev;
    collections_claimed_++;
    return CLAIM_REPORT;
  }

  void disconnect_collection(Device_t *) override {
    if (collections_claimed_ > 0 && --collections_claimed_ == 0) {
      mydevice = nullptr;
      modifiers_ = 0;
      memset(var_bitmap_, 0, sizeof(var_bitmap_));
      memset(&state_, 0, sizeof(state_));
      dirty_ = true;
    }
  }

  void hid_input_begin(uint32_t, uint32_t type, int, int) override {
    in_report_ = true;
    report_type_ = type;
    array_count_ = 0;
    memset(array_keys_, 0, sizeof(array_keys_));
  }

  void hid_input_data(uint32_t usage, int32_t value) override {
    if ((usage >= 0x700E0u) && (usage <= 0x700E7u)) {
      const uint8_t bit = static_cast<uint8_t>(1u << (usage & 7u));
      if (value) modifiers_ |= bit;
      else       modifiers_ &= ~bit;
    } else if ((usage >= 0x70001u) && (usage <= 0x700A4u)) {
      const uint8_t kc = static_cast<uint8_t>(usage & 0xFFu);
      if (report_type_ & 0x02u) {
        // Variable (NKRO bitfield)
        const uint8_t idx = kc >> 3;
        const uint8_t bit = static_cast<uint8_t>(1u << (kc & 7u));
        if (value) var_bitmap_[idx] |= bit;
        else       var_bitmap_[idx] &= ~bit;
      } else {
        // Array (6KRO)
        if (value != 0 && array_count_ < 6) {
          array_keys_[array_count_++] = kc;
        }
      }
    }
  }

  void hid_input_end() override {
    if (!in_report_) return;
    in_report_ = false;

    KeyStatePayload next = {};
    next.modifiers = modifiers_;
    uint8_t n = 0;

    // Copy array keys
    for (uint8_t i = 0; i < array_count_ && n < 6; ++i) {
      next.keys[n++] = array_keys_[i];
    }
    // Append any variable-bitmap keys
    for (uint16_t kc = 1; kc <= 0xA4 && n < 6; ++kc) {
      if (var_bitmap_[kc >> 3] & (1u << (kc & 7u))) {
        bool dup = false;
        for (uint8_t j = 0; j < n; ++j) {
          if (next.keys[j] == kc) { dup = true; break; }
        }
        if (!dup) next.keys[n++] = static_cast<uint8_t>(kc);
      }
    }

    if (memcmp(&next, &state_, sizeof(KeyStatePayload)) != 0) {
      state_ = next;
      dirty_ = true;
    }
  }

private:
  uint8_t collections_claimed_ = 0;
  volatile bool in_report_ = false;
  volatile bool dirty_ = false;
  uint32_t report_type_ = 0;
  uint8_t modifiers_ = 0;
  uint8_t var_bitmap_[24] = {};
  uint8_t array_keys_[6] = {};
  uint8_t array_count_ = 0;
  KeyStatePayload state_ = {};
};

// ---------------------------------------------------------------------------
// Global USB Host & Link Objects
// ---------------------------------------------------------------------------
USBHost myusb;
USBHub hub1(myusb);
USBHub hub2(myusb);
USBHIDParser hid1(myusb);
USBHIDParser hid2(myusb);
USBHIDParser hid3(myusb);
USBHIDParser hid4(myusb);
USBHIDParser hid5(myusb);
USBHIDParser hid6(myusb);
TransparentMouseHost hostMouse(myusb);
LedFixKeyboardController hostKeyboard(myusb);
MmoKeypadHost hostMmoKeypad(myusb);

UartLink link(LINK_UART);
PeerOtaTarget ota_target;
static bool ota_ack_received = false;
static OtaAckPayload last_ota_ack = {};

// ---------------------------------------------------------------------------
// Routing & State
// ---------------------------------------------------------------------------
static uint8_t active_target = TARGET_PC1;  // Master-owned on Node 1
static uint8_t peer_kb_leds = 0;
static uint8_t last_applied_host_kb_leds = 0xFF;
static uint32_t force_led_resync_ms = 0;
static uint8_t peer_status_flags = 0;

// Shared edge-switching & layout configuration (EEPROM-backed on Node 1)
static constexpr uint32_t EDGE_CFG_MAGIC = 0x4B4D4331u;  // "KMC1"
static constexpr uint32_t EDGE_TELEMETRY_STALE_MS = 180u;
static EdgeConfigPayload edge_cfg = {
    EDGE_CFG_MAGIC,
    1,           // edge_enabled
    EDGE_RIGHT,  // pc2_side (default: PC2/Laptop is to the RIGHT of PC1/Desktop)
    25,          // overshoot_counts
    250,         // cooldown_ms
    0,           // pc2_offset_1000
    1000         // pc2_scale_1000
};

// Local PC cursor-edge telemetry (direct from this PC's tray helper over USB Serial)
static uint8_t  local_edge_dir = EDGE_NONE;
static uint8_t  local_at_edge = 0;
static uint16_t local_edge_norm = 5000;
static uint32_t local_edge_rx_ms = 0;
static int32_t  edge_overshoot_acc = 0;
static uint32_t last_switch_ms = 0;

static bool link_up = false;
static uint32_t last_rx_ms = 0;
static uint32_t last_hb_tx_ms = 0;
static uint32_t last_activity_ms = 0;

static bool was_mouse_connected = false;
static bool was_kb_connected = false;

// Local USB Device Mouse output accumulator (lossless 16-bit -> 8-bit drainer)
static uint8_t out_mouse_buttons = 0;
static uint8_t last_sent_out_mouse_buttons = 0;
static int32_t out_rem_x = 0;
static int32_t out_rem_y = 0;
static int32_t out_rem_w = 0;
static int32_t out_rem_h = 0;
static bool    out_mouse_dirty = false;

// Local USB Device Keyboard output state (merged from local + peer sources)
static KeyStatePayload local_out_kb_state = {};
static KeyStatePayload remote_out_kb_state = {};
static KeyStatePayload out_kb_state = {};
static uint16_t last_sent_media_usage = 0;

// Local USB Host Keyboard raw state (populated via USBHost_t36 callbacks)
static KeyStatePayload host_kb_state = {};
static KeyStatePayload host_mmo_kb_state = {};
static bool host_kb_dirty = false;
static bool hotkey_triggered = false;

// Scroll Lock double-tap & Right Ctrl+Right Shift hotkey tracking
static constexpr uint8_t HID_KEY_SCROLL_LOCK = 0x47;
static constexpr uint8_t HID_MOD_RCTRL       = (1u << 4);
static constexpr uint8_t HID_MOD_RSHIFT      = (1u << 5);
static constexpr uint32_t DOUBLE_TAP_MS      = 400;
static uint32_t last_scroll_lock_press_ms = 0;
static bool chord_armed = true;

// Debounced physical switch button
static bool btn_last_raw = HIGH;
static bool btn_stable = HIGH;
static uint32_t btn_change_ms = 0;

static inline int8_t clamp127(int32_t v) {
  if (v > 127) return 127;
  if (v < -127) return -127;
  return static_cast<int8_t>(v);
}

static inline int16_t clampInt16(int32_t v) {
  if (v > 32767) return 32767;
  if (v < -32768) return -32768;
  return static_cast<int16_t>(v);
}

static inline uint8_t oppositeEdge(uint8_t dir) {
  switch (dir) {
    case EDGE_LEFT:  return EDGE_RIGHT;
    case EDGE_RIGHT: return EDGE_LEFT;
    case EDGE_UP:    return EDGE_DOWN;
    case EDGE_DOWN:  return EDGE_UP;
    default:         return EDGE_NONE;
  }
}

static inline char edgeDirToChar(uint8_t dir) {
  switch (dir) {
    case EDGE_LEFT:  return 'L';
    case EDGE_RIGHT: return 'R';
    case EDGE_UP:    return 'U';
    case EDGE_DOWN:  return 'D';
    default:         return 'N';
  }
}

static inline uint8_t charToEdgeDir(char c) {
  switch (c) {
    case 'L': case 'l': return EDGE_LEFT;
    case 'R': case 'r': return EDGE_RIGHT;
    case 'U': case 'u': return EDGE_UP;
    case 'D': case 'd': return EDGE_DOWN;
    default:            return EDGE_NONE;
  }
}

static void loadEdgeConfig() {
#if NODE_ID == 1
  EdgeConfigPayload stored = {};
  EEPROM.get(0, stored);
  if (stored.magic == EDGE_CFG_MAGIC &&
      stored.pc2_side >= EDGE_LEFT && stored.pc2_side <= EDGE_DOWN &&
      stored.pc2_scale_1000 >= 200 && stored.pc2_scale_1000 <= 5000) {
    edge_cfg = stored;
  }
#endif
}

static void saveAndSyncEdgeConfig() {
  edge_cfg.magic = EDGE_CFG_MAGIC;
#if NODE_ID == 1
  EEPROM.put(0, edge_cfg);
#endif
  link.send(MSG_CONFIG_SYNC, &edge_cfg, sizeof(edge_cfg));
}

static void printConfigLine() {
  if (Serial && Serial.availableForWrite() >= 96) {
    Serial.printf("CFG:%u:%c:%u:%u:%d:%u:%u:%u\n",
                  edge_cfg.edge_enabled,
                  edgeDirToChar(edge_cfg.pc2_side),
                  edge_cfg.overshoot_counts,
                  edge_cfg.cooldown_ms,
                  edge_cfg.pc2_offset_1000,
                  edge_cfg.pc2_scale_1000,
                  active_target,
                  LOCAL_NODE_ID);
  }
}

static void emitLocalWarp(uint8_t entry_edge, uint16_t norm_10000) {
  if (Serial && Serial.availableForWrite() >= 32) {
    Serial.printf("W:%c:%u\n", edgeDirToChar(entry_edge), norm_10000);
  }
}

// ---------------------------------------------------------------------------
// Local USB Device HID Output Helpers
// ---------------------------------------------------------------------------
static KeyStatePayload mergeKeyStates(const KeyStatePayload &a, const KeyStatePayload &b) {
  KeyStatePayload out = {};
  out.modifiers = a.modifiers | b.modifiers;
  out.media_usage = (a.media_usage != 0) ? a.media_usage : b.media_usage;
  uint8_t n = 0;
  for (int i = 0; i < 6 && n < 6; ++i) {
    if (a.keys[i] != 0) out.keys[n++] = a.keys[i];
  }
  for (int i = 0; i < 6 && n < 6; ++i) {
    const uint8_t k = b.keys[i];
    if (k == 0) continue;
    bool dup = false;
    for (uint8_t j = 0; j < n; ++j) {
      if (out.keys[j] == k) { dup = true; break; }
    }
    if (!dup) out.keys[n++] = k;
  }
  return out;
}

static void applyMergedLocalKeyState() {
  const KeyStatePayload ks = mergeKeyStates(local_out_kb_state, remote_out_kb_state);
  keyboard_modifier_keys = ks.modifiers;
  memcpy(keyboard_keys, ks.keys, 6);
  usb_keyboard_send();

#ifdef KEYMEDIA_INTERFACE
  if (ks.media_usage != last_sent_media_usage) {
    if (last_sent_media_usage != 0) {
      usb_keymedia_release_all();
    }
    if (ks.media_usage != 0) {
      usb_keyboard_press_keycode(static_cast<uint16_t>(0xE400u | (ks.media_usage & 0x03FFu)));
    }
    last_sent_media_usage = ks.media_usage;
  }
#endif

  out_kb_state = ks;
  last_activity_ms = millis();
}

static void requestSwitch(uint8_t mode);

// Evaluate raw mouse movement against active PC's edge telemetry (runs on active Teensy)
static void checkEdgeCrossing(int32_t dx, int32_t dy) {
  if (!edge_cfg.edge_enabled || !link_up || active_target != LOCAL_NODE_ID) {
    edge_overshoot_acc = 0;
    return;
  }
  const uint32_t now = millis();
  if ((now - last_switch_ms) < edge_cfg.cooldown_ms) {
    edge_overshoot_acc = 0;
    return;
  }
  if (!local_at_edge || local_edge_dir == EDGE_NONE ||
      (now - local_edge_rx_ms) > EDGE_TELEMETRY_STALE_MS) {
    edge_overshoot_acc = 0;
    return;
  }

  // Only allow crossing on the configured side connecting PC1 <-> PC2
  const uint8_t expected_exit = (LOCAL_NODE_ID == TARGET_PC1)
                                    ? edge_cfg.pc2_side
                                    : oppositeEdge(edge_cfg.pc2_side);
  if (local_edge_dir != expected_exit) {
    edge_overshoot_acc = 0;
    return;
  }

  int32_t push = 0;
  switch (local_edge_dir) {
    case EDGE_LEFT:  push = -dx; break;
    case EDGE_RIGHT: push =  dx; break;
    case EDGE_UP:    push = -dy; break;
    case EDGE_DOWN:  push =  dy; break;
    default: break;
  }

  if (push > 0) {
    edge_overshoot_acc += push;
  } else if (push < 0) {
    edge_overshoot_acc = 0;
  }

  if (edge_overshoot_acc >= static_cast<int32_t>(edge_cfg.overshoot_counts)) {
    edge_overshoot_acc = 0;
    local_at_edge = 0;
    last_switch_ms = now;

    // Map physical edge position (0..10000) across differing physical heights & stagger
    // PC2 position relative to PC1: pos_pc1 = offset + scale * pos_pc2
    int32_t mapped = local_edge_norm;
    const int32_t scale = (edge_cfg.pc2_scale_1000 >= 200) ? edge_cfg.pc2_scale_1000 : 1000;
    const int32_t offset = static_cast<int32_t>(edge_cfg.pc2_offset_1000) * 10;  // 0..10000 scale
    if (LOCAL_NODE_ID == TARGET_PC1) {
      // Leaving PC1 -> entering PC2
      mapped = ((static_cast<int32_t>(local_edge_norm) - offset) * 1000) / scale;
    } else {
      // Leaving PC2 -> entering PC1
      mapped = offset + (static_cast<int32_t>(local_edge_norm) * scale) / 1000;
    }
    if (mapped < 0) mapped = 0;
    if (mapped > 10000) mapped = 10000;

    const uint8_t dest_node = (LOCAL_NODE_ID == TARGET_PC1) ? TARGET_PC2 : TARGET_PC1;
    const uint8_t entry_edge = oppositeEdge(local_edge_dir);

    // Switch destination first, then instruct destination helper to warp cursor to entry edge
    requestSwitch((dest_node == TARGET_PC1) ? SWITCH_PC1 : SWITCH_PC2);
    WarpCmdPayload warp = {dest_node, entry_edge, static_cast<uint16_t>(mapped)};
    link.send(MSG_WARP_CMD, &warp, sizeof(warp));
  }
}

static void queueLocalMouseOutput(uint8_t buttons, int32_t dx, int32_t dy,
                                  int32_t wheel, int32_t wheelH) {
  checkEdgeCrossing(dx, dy);
  if (active_target != LOCAL_NODE_ID) return;  // Just switched away on edge crossing

  out_mouse_buttons = buttons & 0x1F;
  out_rem_x += dx;
  out_rem_y += dy;
  out_rem_w += wheel;
  out_rem_h += wheelH;
  out_mouse_dirty = true;
}

static void drainLocalMouseOutput() {
  bool need_send = out_mouse_dirty ||
                   (out_mouse_buttons != last_sent_out_mouse_buttons) ||
                   (out_rem_x != 0) || (out_rem_y != 0) ||
                   (out_rem_w != 0) || (out_rem_h != 0);

  uint8_t packets = 0;
  while (need_send && packets < 4) {
    const int8_t sx = clamp127(out_rem_x);
    const int8_t sy = clamp127(out_rem_y);
    const int8_t sw = clamp127(out_rem_w);
    const int8_t sh = clamp127(out_rem_h);

    usb_mouse_buttons_state = out_mouse_buttons;
    if (usb_mouse_move(sx, sy, sw, sh) != 0) {
      break;
    }

    last_sent_out_mouse_buttons = out_mouse_buttons;
    out_rem_x -= sx;
    out_rem_y -= sy;
    out_rem_w -= sw;
    out_rem_h -= sh;
    out_mouse_dirty = false;
    packets++;
    last_activity_ms = millis();

    need_send = (out_rem_x != 0) || (out_rem_y != 0) ||
                (out_rem_w != 0) || (out_rem_h != 0);
  }
}

static void releaseAllLocalHid() {
  out_rem_x = out_rem_y = out_rem_w = out_rem_h = 0;
  out_mouse_buttons = 0;
  out_mouse_dirty = false;
  if (last_sent_out_mouse_buttons != 0 || usb_mouse_buttons_state != 0) {
    last_sent_out_mouse_buttons = 0;
    usb_mouse_buttons_state = 0;
    usb_mouse_move(0, 0, 0, 0);
  }

  KeyStatePayload empty = {};
  local_out_kb_state = empty;
  remote_out_kb_state = empty;
  if (out_kb_state.modifiers != 0 ||
      memcmp(out_kb_state.keys, empty.keys, 6) != 0 ||
      last_sent_media_usage != 0) {
    usb_keyboard_release_all();
#ifdef KEYMEDIA_INTERFACE
    usb_keymedia_release_all();
#endif
    last_sent_media_usage = 0;
    out_kb_state = empty;
  }
}

// ---------------------------------------------------------------------------
// Target Switching (Master Arbitrator on Node 1, Request Forwarder on Node 2)
// ---------------------------------------------------------------------------
static void sendHeartbeatNow() {
  HeartbeatPayload hb = {};
  hb.active_target = active_target;
  hb.host_kb_leds = keyboard_leds;
  hb.status_flags = (static_cast<bool>(hostMouse) ? 0x01 : 0x00) |
                    (static_cast<bool>(hostKeyboard) ? 0x02 : 0x00);
  link.send(MSG_HEARTBEAT, &hb, sizeof(hb));
  last_hb_tx_ms = millis();
}

static void requestSwitch(uint8_t mode) {
#if NODE_ID == 1
  uint8_t next_target = active_target;
  if (mode == SWITCH_TOGGLE) {
    next_target = (active_target == TARGET_PC1) ? TARGET_PC2 : TARGET_PC1;
  } else if (mode == SWITCH_PC1) {
    next_target = TARGET_PC1;
  } else if (mode == SWITCH_PC2) {
    next_target = TARGET_PC2;
  }
  if (next_target == active_target) return;

  const uint8_t old_target = active_target;
  active_target = next_target;
  last_switch_ms = millis();
  edge_overshoot_acc = 0;

  // Release all held keys/buttons on the previous destination immediately
  if (old_target == TARGET_PC1) {
    releaseAllLocalHid();
  } else {
    ReleaseAllPayload rel = {1};
    link.send(MSG_RELEASE_ALL, &rel, sizeof(rel));
  }

  // Push authoritative target update immediately
  sendHeartbeatNow();

  if (Serial && Serial.availableForWrite() >= 48) {
    Serial.printf("[Switch] Active PC -> PC%u (%s)\n",
                  active_target, active_target == TARGET_PC1 ? "Desktop" : "Laptop");
  }
#else
  SwitchReqPayload req = {mode};
  link.send(MSG_SWITCH_REQ, &req, sizeof(req));
#endif
}

// ---------------------------------------------------------------------------
// USB Host Keyboard Callbacks (Raw HID Usage Page 0x07 + Media Page 0x0C)
// ---------------------------------------------------------------------------
static void onHostRawKeyPress(uint8_t keycode) {
  if (keycode >= 103 && keycode <= 110) {
    host_kb_state.modifiers |= static_cast<uint8_t>(1u << (keycode - 103));
  } else if (keycode != 0) {
    bool exists = false;
    for (int i = 0; i < 6; ++i) {
      if (host_kb_state.keys[i] == keycode) {
        exists = true;
        break;
      }
    }
    if (!exists) {
      for (int i = 0; i < 6; ++i) {
        if (host_kb_state.keys[i] == 0) {
          host_kb_state.keys[i] = keycode;
          break;
        }
      }
    }
  }

  // Hotkey 1: Double-tap Scroll Lock within 400 ms
  if (keycode == HID_KEY_SCROLL_LOCK) {
    const uint32_t now = millis();
    if (last_scroll_lock_press_ms != 0 && (now - last_scroll_lock_press_ms) <= DOUBLE_TAP_MS) {
      last_scroll_lock_press_ms = 0;
      hotkey_triggered = true;
    } else {
      last_scroll_lock_press_ms = now;
    }
  }

  // Hotkey 2: Right Ctrl + Right Shift chord (no other keys pressed)
  const uint8_t chord_mask = HID_MOD_RCTRL | HID_MOD_RSHIFT;
  if ((host_kb_state.modifiers & chord_mask) == chord_mask && chord_armed) {
    chord_armed = false;
    hotkey_triggered = true;
  }

  // KeyboardController::key_release() internally toggles its own leds_ on
  // Num/Caps/Scroll Lock release; schedule a re-sync 40 ms later so the active
  // PC's authoritative keyboard_leds always wins.
  if (keycode == 0x39 || keycode == 0x47 || keycode == 0x53) {
    force_led_resync_ms = millis() + 40;
  }

  host_kb_dirty = true;
}

static void onHostRawKeyRelease(uint8_t keycode) {
  if (keycode >= 103 && keycode <= 110) {
    host_kb_state.modifiers &= static_cast<uint8_t>(~(1u << (keycode - 103)));
  } else if (keycode != 0) {
    for (int i = 0; i < 6; ++i) {
      if (host_kb_state.keys[i] == keycode) {
        host_kb_state.keys[i] = 0;
      }
    }
  }

  const uint8_t chord_mask = HID_MOD_RCTRL | HID_MOD_RSHIFT;
  if ((host_kb_state.modifiers & chord_mask) == 0) {
    chord_armed = true;
  }

  // KeyboardController::key_release() internally toggles its own leds_ on
  // Num/Caps/Scroll Lock release; schedule a re-sync 40 ms later so the active
  // PC's authoritative keyboard_leds always wins.
  if (keycode == 0x39 || keycode == 0x47 || keycode == 0x53) {
    force_led_resync_ms = millis() + 40;
  }

  host_kb_dirty = true;
}

static void onHostExtrasPress(uint32_t topusage, uint16_t code) {
  if (topusage == 0x0C0001u) {  // Consumer Control (Volume, Play/Pause, Mute, etc.)
    host_kb_state.media_usage = code;
    host_kb_dirty = true;
  }
}

static void onHostExtrasRelease(uint32_t topusage, uint16_t code) {
  if (topusage == 0x0C0001u && host_kb_state.media_usage == code) {
    host_kb_state.media_usage = 0;
    host_kb_dirty = true;
  }
}

// ---------------------------------------------------------------------------
// Route Outgoing Host Input (Local vs. Remote UART)
// ---------------------------------------------------------------------------
static void routeHostMouse(uint8_t buttons, int32_t dx, int32_t dy,
                           int32_t wheel, int32_t wheelH) {
  if (active_target == LOCAL_NODE_ID) {
    queueLocalMouseOutput(buttons, dx, dy, wheel, wheelH);
  } else if (link_up) {
    MouseReportPayload pkt = {};
    pkt.buttons = buttons & 0x1F;
    pkt.dx = clampInt16(dx);
    pkt.dy = clampInt16(dy);
    pkt.wheel = clamp127(wheel);
    pkt.wheel_h = clamp127(wheelH);
    link.send(MSG_MOUSE_REPORT, &pkt, sizeof(pkt));
  }
}

static void routeHostKeyboard(const KeyStatePayload &ks) {
  if (active_target == LOCAL_NODE_ID) {
    local_out_kb_state = ks;
    applyMergedLocalKeyState();
  } else if (link_up) {
    link.send(MSG_KEY_STATE, &ks, sizeof(ks));
  }
}

// ---------------------------------------------------------------------------
// Handle Incoming UART Frames from Peer Teensy
// ---------------------------------------------------------------------------
static void handleLinkFrame(const UartLink::Frame &f) {
  const uint32_t now = millis();
  if (!link_up) {
    link_up = true;
#if NODE_ID == 1
    link.send(MSG_CONFIG_SYNC, &edge_cfg, sizeof(edge_cfg));
#endif
    if (Serial && Serial.availableForWrite() >= 48) {
      Serial.printf("[Link] Peer Teensy connected (NODE_ID=%u)\n", LOCAL_NODE_ID);
    }
  }
  last_rx_ms = now;

  switch (f.type) {
    case MSG_HEARTBEAT:
      if (f.len == sizeof(HeartbeatPayload)) {
        HeartbeatPayload hb;
        memcpy(&hb, f.payload, sizeof(hb));
        peer_kb_leds = hb.host_kb_leds;
        peer_status_flags = hb.status_flags;
#if NODE_ID == 2
        if (hb.active_target == TARGET_PC1 || hb.active_target == TARGET_PC2) {
          if (active_target != hb.active_target) {
            if (active_target == TARGET_PC2) {
              releaseAllLocalHid();
            }
            active_target = hb.active_target;
            last_switch_ms = now;
            edge_overshoot_acc = 0;
            if (Serial && Serial.availableForWrite() >= 48) {
              Serial.printf("[Switch] Active PC -> PC%u (%s)\n",
                            active_target, active_target == TARGET_PC1 ? "Desktop" : "Laptop");
            }
          }
        }
#endif
      }
      break;

    case MSG_MOUSE_REPORT:
      if (f.len == sizeof(MouseReportPayload) && active_target == LOCAL_NODE_ID) {
        MouseReportPayload pkt;
        memcpy(&pkt, f.payload, sizeof(pkt));
        queueLocalMouseOutput(pkt.buttons, pkt.dx, pkt.dy, pkt.wheel, pkt.wheel_h);
      }
      break;

    case MSG_KEY_STATE:
      if (f.len == sizeof(KeyStatePayload) && active_target == LOCAL_NODE_ID) {
        KeyStatePayload ks;
        memcpy(&ks, f.payload, sizeof(ks));
        remote_out_kb_state = ks;
        applyMergedLocalKeyState();
      }
      break;

    case MSG_SWITCH_REQ:
      if (f.len == sizeof(SwitchReqPayload)) {
        SwitchReqPayload req;
        memcpy(&req, f.payload, sizeof(req));
        requestSwitch(req.mode);
      }
      break;

    case MSG_RELEASE_ALL:
      releaseAllLocalHid();
      break;

    case MSG_WARP_CMD:
      if (f.len == sizeof(WarpCmdPayload)) {
        WarpCmdPayload warp;
        memcpy(&warp, f.payload, sizeof(warp));
        if (warp.target_node == LOCAL_NODE_ID) {
          last_switch_ms = now;
          edge_overshoot_acc = 0;
          emitLocalWarp(warp.entry_edge, warp.norm_10000);
        }
      }
      break;

    case MSG_CONFIG_SYNC:
      if (f.len == sizeof(EdgeConfigPayload)) {
        EdgeConfigPayload incoming;
        memcpy(&incoming, f.payload, sizeof(incoming));
        if (incoming.magic == EDGE_CFG_MAGIC &&
            incoming.pc2_side >= EDGE_LEFT && incoming.pc2_side <= EDGE_DOWN &&
            incoming.pc2_scale_1000 >= 200 && incoming.pc2_scale_1000 <= 5000) {
          edge_cfg = incoming;
#if NODE_ID == 1
          EEPROM.put(0, edge_cfg);
#endif
          printConfigLine();
          uint8_t ack = LOCAL_NODE_ID;
          link.send(MSG_CONFIG_ACK, &ack, 1);
        }
      }
      break;

    case MSG_CONFIG_ACK:
      if (Serial && Serial.availableForWrite() >= 16) {
        Serial.println("SYNC_OK");
      }
      break;

    case MSG_OTA_BEGIN:
      if (f.len == sizeof(OtaBeginPayload)) {
        OtaBeginPayload req;
        memcpy(&req, f.payload, sizeof(req));
        releaseAllLocalHid();
        const OtaStatus st = ota_target.begin(req.total_size, req.expected_crc32);
        OtaAckPayload ack = {static_cast<uint8_t>(st), MSG_OTA_BEGIN, 0};
        link.send(MSG_OTA_ACK, &ack, sizeof(ack));
      }
      break;

    case MSG_OTA_DATA:
      if (f.len > 4 && f.len <= sizeof(OtaDataPayload)) {
        uint32_t offset = 0;
        memcpy(&offset, f.payload, 4);
        const OtaStatus st = ota_target.writeChunk(offset, f.payload + 4, f.len - 4);
        OtaAckPayload ack = {static_cast<uint8_t>(st), MSG_OTA_DATA, offset};
        link.send(MSG_OTA_ACK, &ack, sizeof(ack));
      }
      break;

    case MSG_OTA_COMMIT:
      if (f.len == sizeof(OtaCommitPayload)) {
        OtaCommitPayload req;
        memcpy(&req, f.payload, sizeof(req));
        const OtaStatus st = ota_target.verifyReady(req.total_size, req.expected_crc32);
        OtaAckPayload ack = {static_cast<uint8_t>(st), MSG_OTA_COMMIT, req.total_size};
        link.send(MSG_OTA_ACK, &ack, sizeof(ack));
        if (st == OTA_OK_REBOOTING) {
          LINK_UART.flush();
          delay(15);
          ota_target.commitAndReboot();
        }
      }
      break;

    case MSG_OTA_ACK:
      if (f.len == sizeof(OtaAckPayload)) {
        memcpy(&last_ota_ack, f.payload, sizeof(last_ota_ack));
        ota_ack_received = true;
      }
      break;

    default:
      break;
  }
}

// ---------------------------------------------------------------------------
// Serial Console Diagnostics & USB-to-UART Peer OTA Bridge
//   Single-char debug: '1', '2', 's', 'i'
//   Peer OTA lines:
//     O:B:<size_hex>:<crc32_hex>\n
//     O:D:<offset_hex>:<hex_bytes>\n
//     O:C:<size_hex>:<crc32_hex>\n
// ---------------------------------------------------------------------------
static int hexNibble(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
  if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
  return -1;
}

static bool sendOtaAndWaitAck(uint8_t msg_type, const void *payload, size_t len,
                              uint32_t expected_offset, OtaAckPayload &ack_out) {
  for (uint8_t attempt = 0; attempt < 4; ++attempt) {
    ota_ack_received = false;
    link.send(msg_type, payload, len);
    const uint32_t start = millis();
    const uint32_t timeout_ms = (msg_type == MSG_OTA_COMMIT) ? 600u : 250u;
    while ((millis() - start) < timeout_ms) {
      UartLink::Frame f;
      while (link.poll(f)) {
        handleLinkFrame(f);
      }
      if (ota_ack_received && last_ota_ack.cmd == msg_type &&
          (msg_type != MSG_OTA_DATA || last_ota_ack.offset == expected_offset)) {
        ack_out = last_ota_ack;
        return true;
      }
    }
  }
  return false;
}

static void handleOtaBridgeLine(const char *line) {
  if (line[0] != 'O' || line[1] != ':') {
    Serial.println("ERR:BAD_PREFIX");
    return;
  }
  const char cmd = line[2];
  if (line[3] != ':') {
    Serial.println("ERR:BAD_FMT");
    return;
  }

  OtaAckPayload ack = {};
  if (cmd == 'B' || cmd == 'C') {
    const char *sep = strchr(line + 4, ':');
    if (sep == nullptr) {
      Serial.println("ERR:BAD_ARGS");
      return;
    }
    const uint32_t total_size = static_cast<uint32_t>(strtoul(line + 4, nullptr, 16));
    const uint32_t crc32 = static_cast<uint32_t>(strtoul(sep + 1, nullptr, 16));
    const uint8_t msg_type = (cmd == 'B') ? MSG_OTA_BEGIN : MSG_OTA_COMMIT;
    OtaBeginPayload req = {total_size, crc32};
    if (!sendOtaAndWaitAck(msg_type, &req, sizeof(req), 0, ack)) {
      Serial.println("ERR:TIMEOUT");
      return;
    }
    if (ack.status == OTA_OK_REBOOTING) {
      Serial.println("OK:REBOOTING");
    } else if (ack.status == OTA_OK) {
      Serial.println("OK");
    } else {
      Serial.printf("ERR:%u\n", ack.status);
    }
  } else if (cmd == 'D') {
    const char *sep = strchr(line + 4, ':');
    if (sep == nullptr) {
      Serial.println("ERR:BAD_ARGS");
      return;
    }
    OtaDataPayload pkt = {};
    pkt.offset = static_cast<uint32_t>(strtoul(line + 4, nullptr, 16));
    const char *hex = sep + 1;
    size_t nbytes = 0;
    while (hex[0] != '\0' && hex[1] != '\0' && nbytes < OTA_CHUNK_MAX) {
      const int hi = hexNibble(hex[0]);
      const int lo = hexNibble(hex[1]);
      if (hi < 0 || lo < 0) break;
      pkt.data[nbytes++] = static_cast<uint8_t>((hi << 4) | lo);
      hex += 2;
    }
    if (nbytes == 0) {
      Serial.println("ERR:EMPTY_DATA");
      return;
    }
    if (!sendOtaAndWaitAck(MSG_OTA_DATA, &pkt, 4 + nbytes, pkt.offset, ack)) {
      Serial.println("ERR:TIMEOUT");
      return;
    }
    if (ack.status == OTA_OK) {
      Serial.println("OK");
    } else {
      Serial.printf("ERR:%u\n", ack.status);
    }
  } else {
    Serial.println("ERR:UNKNOWN_CMD");
  }
}

static void handleEdgeTelemetryLine(const char *line) {
  // Format: E:<dir>:<norm_10000>:<at_edge>
  if (line[0] != 'E' || line[1] != ':' || line[2] == '\0' || line[3] != ':') return;
  const uint8_t dir = charToEdgeDir(line[2]);
  const char *sep2 = strchr(line + 4, ':');
  if (sep2 == nullptr) return;
  uint32_t norm = static_cast<uint32_t>(strtoul(line + 4, nullptr, 10));
  if (norm > 10000u) norm = 10000u;
  const uint8_t at_edge = (sep2[1] == '1') ? 1u : 0u;

  local_edge_dir = dir;
  local_edge_norm = static_cast<uint16_t>(norm);
  local_at_edge = at_edge;
  local_edge_rx_ms = millis();
  if (!at_edge || dir == EDGE_NONE) {
    edge_overshoot_acc = 0;
  }
}

static void handleConfigLine(const char *line) {
  // C:GET
  // C:SYNC (re-broadcast current config to peer Teensy & peer PC)
  // C:SET:<enabled>:<pc2_side>:<overshoot>:<cooldown>:<offset_1000>:<scale_1000>
  if (strcmp(line, "C:GET") == 0) {
    printConfigLine();
    return;
  }
  if (strcmp(line, "C:SYNC") == 0) {
    saveAndSyncEdgeConfig();
    printConfigLine();
    return;
  }
  if (strncmp(line, "C:SET:", 6) == 0) {
    unsigned enabled = 1, overshoot = 25, cooldown = 250, scale = 1000;
    int offset = 0;
    char side_ch = 'R';
    if (sscanf(line + 6, "%u:%c:%u:%u:%d:%u",
               &enabled, &side_ch, &overshoot, &cooldown, &offset, &scale) == 6) {
      const uint8_t side = charToEdgeDir(side_ch);
      if (side >= EDGE_LEFT && side <= EDGE_DOWN) {
        edge_cfg.edge_enabled = enabled ? 1u : 0u;
        edge_cfg.pc2_side = side;
        edge_cfg.overshoot_counts = static_cast<uint16_t>(min(overshoot, 500u));
        edge_cfg.cooldown_ms = static_cast<uint16_t>(min(cooldown, 2000u));
        if (offset < -1000) offset = -1000;
        if (offset > 1000) offset = 1000;
        edge_cfg.pc2_offset_1000 = static_cast<int16_t>(offset);
        if (scale < 200) scale = 200;
        if (scale > 5000) scale = 5000;
        edge_cfg.pc2_scale_1000 = static_cast<uint16_t>(scale);
        saveAndSyncEdgeConfig();
        printConfigLine();
        return;
      }
    }
    Serial.println("ERR:BAD_CFG");
  }
}

static char serial_line_buf[160];
static size_t serial_line_len = 0;
static bool serial_line_mode = false;

static void pollDebugSerial() {
  while (Serial.available() > 0) {
    const int ch = Serial.read();
    if (serial_line_mode) {
      if (ch == '\r') continue;
      if (ch == '\n') {
        serial_line_buf[serial_line_len] = '\0';
        if (serial_line_buf[0] == 'O') {
          handleOtaBridgeLine(serial_line_buf);
        } else if (serial_line_buf[0] == 'E') {
          handleEdgeTelemetryLine(serial_line_buf);
        } else if (serial_line_buf[0] == 'C') {
          handleConfigLine(serial_line_buf);
        }
        serial_line_len = 0;
        serial_line_mode = false;
      } else if (serial_line_len + 1 < sizeof(serial_line_buf)) {
        serial_line_buf[serial_line_len++] = static_cast<char>(ch);
      } else {
        serial_line_len = 0;
        serial_line_mode = false;
        Serial.println("ERR:LINE_OVERFLOW");
      }
      continue;
    }

    if (ch == 'O' || ch == 'E' || ch == 'C') {
      serial_line_mode = true;
      serial_line_buf[0] = static_cast<char>(ch);
      serial_line_len = 1;
      continue;
    }

    if (ch == '1') {
      requestSwitch(SWITCH_PC1);
    } else if (ch == '2') {
      requestSwitch(SWITCH_PC2);
    } else if (ch == 's' || ch == 'S') {
      requestSwitch(SWITCH_TOGGLE);
    } else if (ch == 'i' || ch == 'I') {
      if (Serial.availableForWrite() >= 200) {
        Serial.printf(
            "[Info] Node=%u Active=PC%u Link=%s | HostMouse=%u HostKB=%u(%04X:%04X if=%u rid=%u out=%u) MmoPad=%u "
            "LEDs(local=0x%02X peer=0x%02X) PeerFlags=0x%02X | TX=%lu RX=%lu CRC_ERR=%lu FRM_ERR=%lu\n",
            LOCAL_NODE_ID, active_target, link_up ? "UP" : "DOWN",
            static_cast<unsigned>(static_cast<bool>(hostMouse)),
            static_cast<unsigned>(static_cast<bool>(hostKeyboard)),
            hostKeyboard.idVendor(), hostKeyboard.idProduct(),
            hostKeyboard.keyboardInterface(),
            hostKeyboard.ledReportId(),
            hostKeyboard.outEndpointSize(),
            static_cast<unsigned>(static_cast<bool>(hostMmoKeypad)),
            keyboard_leds, peer_kb_leds,
            peer_status_flags,
            static_cast<unsigned long>(link.txFrames()),
            static_cast<unsigned long>(link.rxFrames()),
            static_cast<unsigned long>(link.crcErrors()),
            static_cast<unsigned long>(link.frameErrors()));
      }
    }
  }
}

// ---------------------------------------------------------------------------
// Setup & Main Loop
// ---------------------------------------------------------------------------
void setup() {
  pinMode(LED_BUILTIN, OUTPUT);
  digitalWriteFast(LED_BUILTIN, LOW);
  pinMode(SWITCH_BUTTON_PIN, INPUT_PULLUP);

  Serial.begin(115200);
  loadEdgeConfig();
  link.begin(LINK_BAUD);

  hostKeyboard.attachRawPress(onHostRawKeyPress);
  hostKeyboard.attachRawRelease(onHostRawKeyRelease);
  hostKeyboard.attachExtrasPress(onHostExtrasPress);
  hostKeyboard.attachExtrasRelease(onHostExtrasRelease);

  myusb.begin();
}

void loop() {
  myusb.Task();

  // 1. Poll incoming UART frames from peer Teensy
  UartLink::Frame frame;
  while (link.poll(frame)) {
    handleLinkFrame(frame);
  }

  const uint32_t now = millis();

  // 2. Link watchdog: if peer disappears, release any held local HID state
  if (link_up && (now - last_rx_ms) > LINK_TIMEOUT_MS) {
    link_up = false;
    releaseAllLocalHid();
    if (Serial && Serial.availableForWrite() >= 48) {
      Serial.println("[Link] Peer Teensy timeout (released HID)");
    }
  }

  // 3. Periodic heartbeat (15 ms)
  if ((now - last_hb_tx_ms) >= LINK_HEARTBEAT_MS) {
    sendHeartbeatNow();
  }

  // 4. Physical switch button (Pin 2, active LOW, 30 ms debounce)
  const bool raw_btn = digitalReadFast(SWITCH_BUTTON_PIN);
  if (raw_btn != btn_last_raw) {
    btn_last_raw = raw_btn;
    btn_change_ms = now;
  }
  if ((now - btn_change_ms) >= 30 && raw_btn != btn_stable) {
    btn_stable = raw_btn;
    if (btn_stable == LOW) {
      requestSwitch(SWITCH_TOGGLE);
    }
  }

  // 5. Track USB Host Mouse connect/disconnect
  const bool mouse_conn = static_cast<bool>(hostMouse);
  if (mouse_conn != was_mouse_connected) {
    was_mouse_connected = mouse_conn;
    if (!mouse_conn) {
      routeHostMouse(0, 0, 0, 0, 0);
    }
    if (Serial && Serial.availableForWrite() >= 64) {
      Serial.printf("[USBHost] Mouse %s\n", mouse_conn ? "connected" : "disconnected");
    }
  }

  // 6. Track USB Host Keyboard connect/disconnect
  const bool kb_conn = static_cast<bool>(hostKeyboard);
  if (kb_conn != was_kb_connected) {
    was_kb_connected = kb_conn;
    if (!kb_conn) {
      host_kb_state = {};
      routeHostKeyboard(host_kb_state);
      last_applied_host_kb_leds = 0xFF;
    }
    if (Serial && Serial.availableForWrite() >= 64) {
      Serial.printf("[USBHost] Keyboard %s\n", kb_conn ? "connected" : "disconnected");
    }
  }

  // 7. Process keyboard hotkey & forward merged local keyboard + MMO keypad state
  if (hostMmoKeypad.takeState(host_mmo_kb_state)) {
    host_kb_dirty = true;
  }
  if (hotkey_triggered) {
    hotkey_triggered = false;
    host_kb_dirty = false;
    requestSwitch(SWITCH_TOGGLE);
  } else if (host_kb_dirty) {
    host_kb_dirty = false;
    routeHostKeyboard(mergeKeyStates(host_kb_state, host_mmo_kb_state));
  }

  // 8. Sync Caps/Num/Scroll Lock LEDs from active PC back to physical keyboard
  if (kb_conn) {
    const uint8_t desired_leds = (active_target == LOCAL_NODE_ID) ? keyboard_leds : peer_kb_leds;
    const bool due_resync = (force_led_resync_ms != 0) && (static_cast<int32_t>(now - force_led_resync_ms) >= 0);
    if (desired_leds != last_applied_host_kb_leds || due_resync) {
      if (hostKeyboard.sendSyncedLeds(desired_leds)) {
        last_applied_host_kb_leds = desired_leds;
        force_led_resync_ms = 0;
      }
    }
  }

  // 9. Snapshot & route USB Host Mouse reports
  uint8_t buttons = 0;
  int32_t dx = 0, dy = 0, dw = 0, dh = 0;
  if (hostMouse.takeSnapshot(buttons, dx, dy, dw, dh)) {
    routeHostMouse(buttons, dx, dy, dw, dh);
  }

  // 10. Drain local USB Device Mouse DMA queue
  drainLocalMouseOutput();

  // 11. Non-blocking Serial console commands ('1', '2', 's', 'i')
  pollDebugSerial();

  // 12. Status LED (Pin 13): solid ON when this PC is active, OFF otherwise
  digitalWriteFast(LED_BUILTIN, (active_target == LOCAL_NODE_ID) ? HIGH : LOW);
}
