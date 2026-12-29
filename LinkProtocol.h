#pragma once

#include <Arduino.h>
#include <stdint.h>
#include <string.h>

// Inter-Teensy UART link settings
// 1 Mbaud gives ~110 us per mouse/keyboard frame with wide timing margin
// across 1 kOhm series protection resistors on bench jumper wires.
static constexpr uint32_t LINK_BAUD = 1000000;
static constexpr uint32_t LINK_HEARTBEAT_MS = 15;
static constexpr uint32_t LINK_TIMEOUT_MS = 60;

static constexpr uint8_t TARGET_PC1 = 1;  // Teensy 1 (Desktop)
static constexpr uint8_t TARGET_PC2 = 2;  // Teensy 2 (Laptop)

enum LinkMsgType : uint8_t {
  MSG_HEARTBEAT     = 0x01,
  MSG_MOUSE_REPORT  = 0x02,
  MSG_KEY_STATE     = 0x03,
  MSG_SWITCH_REQ    = 0x04,
  MSG_RELEASE_ALL   = 0x05,
  MSG_EDGE_STATE    = 0x06,  // Active PC helper -> Master: cursor at crossing edge
  MSG_WARP_CMD      = 0x07,  // Master -> New PC helper: warp cursor to entry point
  MSG_CONFIG_SYNC   = 0x08,  // Shared edge/layout config sync between Teensy 1 & 2
  MSG_CONFIG_ACK    = 0x09,  // Peer Teensy acknowledges config applied & pushed to its PC
  MSG_OTA_BEGIN     = 0x10,
  MSG_OTA_DATA      = 0x11,
  MSG_OTA_COMMIT    = 0x12,
  MSG_OTA_ACK       = 0x13,
};

enum EdgeDir : uint8_t {
  EDGE_NONE  = 0,
  EDGE_LEFT  = 1,
  EDGE_RIGHT = 2,
  EDGE_UP    = 3,
  EDGE_DOWN  = 4,
};

enum SwitchMode : uint8_t {
  SWITCH_TOGGLE = 0,
  SWITCH_PC1    = 1,
  SWITCH_PC2    = 2,
};

struct __attribute__((packed)) HeartbeatPayload {
  uint8_t active_target;  // Authoritative from Node 1; echoed by Node 2
  uint8_t host_kb_leds;   // Local PC's Caps/Num/Scroll Lock LED bitmask
  uint8_t status_flags;   // bit0=local mouse connected, bit1=local kb connected
  uint8_t reserved;
};

struct __attribute__((packed)) MouseReportPayload {
  uint8_t buttons;        // Bits 0..4: Left, Right, Middle, Back, Forward
  int16_t dx;             // Full 16-bit relative X delta
  int16_t dy;             // Full 16-bit relative Y delta
  int8_t  wheel;          // Vertical scroll wheel
  int8_t  wheel_h;        // Horizontal scroll / tilt wheel
};

struct __attribute__((packed)) KeyStatePayload {
  uint8_t  modifiers;     // Standard HID modifier bitmask (LCtrl..RGUI)
  uint8_t  keys[6];       // Up to 6 simultaneous HID Usage Page 0x07 keycodes
  uint16_t media_usage;   // Consumer Control Page 0x0C usage (0 if none)
};

struct __attribute__((packed)) SwitchReqPayload {
  uint8_t mode;           // SwitchMode
};

struct __attribute__((packed)) ReleaseAllPayload {
  uint8_t reason;
};

struct __attribute__((packed)) EdgeStatePayload {
  uint8_t  source_node;   // TARGET_PC1 or TARGET_PC2
  uint8_t  edge_dir;      // EdgeDir (0=none, 1=L, 2=R, 3=U, 4=D)
  uint8_t  at_edge;       // 1 if cursor is currently clamped on crossing segment
  uint8_t  reserved;
  uint16_t norm_10000;    // 0..10000 normalized physical position along edge
};

struct __attribute__((packed)) WarpCmdPayload {
  uint8_t  target_node;   // TARGET_PC1 or TARGET_PC2
  uint8_t  entry_edge;    // EdgeDir on destination PC where cursor enters
  uint16_t norm_10000;    // 0..10000 normalized physical position along edge
};

// Persisted in Teensy 1 EEPROM and synced to both PCs / Teensy 2
struct __attribute__((packed)) EdgeConfigPayload {
  uint32_t magic;            // 0x4B4D4331 ("KMC1")
  uint8_t  edge_enabled;     // 1 = enabled, 0 = Gaming Lock (manual switch only)
  uint8_t  pc2_side;         // Where PC2 sits relative to PC1: EdgeDir (default EDGE_RIGHT)
  uint16_t overshoot_counts; // Raw HID counts into boundary before switching (default 25)
  uint16_t cooldown_ms;      // Anti-bounce cooldown after switching (default 250 ms)
  int16_t  pc2_offset_1000;  // Vertical/horizontal stagger offset in thousandths (-1000..1000)
  uint16_t pc2_scale_1000;   // Physical height/width ratio PC2/PC1 in thousandths (default 1000)
};

static constexpr size_t OTA_CHUNK_MAX = 48;

struct __attribute__((packed)) OtaBeginPayload {
  uint32_t total_size;
  uint32_t expected_crc32;
};

struct __attribute__((packed)) OtaDataPayload {
  uint32_t offset;
  uint8_t  data[OTA_CHUNK_MAX];  // Actual bytes = frame.len - 4
};

struct __attribute__((packed)) OtaCommitPayload {
  uint32_t total_size;
  uint32_t expected_crc32;
};

struct __attribute__((packed)) OtaAckPayload {
  uint8_t  status;   // OtaStatus
  uint8_t  cmd;      // LinkMsgType being acknowledged
  uint32_t offset;   // Echoed offset or received byte count
};

// Maximum decoded frame size: [type(1), seq(1), payload(<=64), crc8(1)]
static constexpr size_t LINK_MAX_PAYLOAD = 64;
static constexpr size_t LINK_MAX_RAW     = LINK_MAX_PAYLOAD + 3;
static constexpr size_t LINK_MAX_COBS    = LINK_MAX_RAW + 2;

static inline uint8_t crc8_ccitt(const uint8_t *data, size_t len) {
  uint8_t crc = 0x00;
  for (size_t i = 0; i < len; ++i) {
    crc ^= data[i];
    for (uint8_t b = 0; b < 8; ++b) {
      crc = (crc & 0x80) ? static_cast<uint8_t>((crc << 1) ^ 0x07) : static_cast<uint8_t>(crc << 1);
    }
  }
  return crc;
}

static inline size_t cobs_encode(const uint8_t *src, size_t len, uint8_t *dst) {
  size_t read_idx = 0;
  size_t write_idx = 1;
  size_t code_idx = 0;
  uint8_t code = 1;

  while (read_idx < len) {
    if (src[read_idx] == 0) {
      dst[code_idx] = code;
      code = 1;
      code_idx = write_idx++;
      read_idx++;
    } else {
      dst[write_idx++] = src[read_idx++];
      code++;
      if (code == 0xFF) {
        dst[code_idx] = code;
        code = 1;
        code_idx = write_idx++;
      }
    }
  }
  dst[code_idx] = code;
  return write_idx;
}

static inline size_t cobs_decode(const uint8_t *src, size_t len, uint8_t *dst) {
  if (len == 0) return 0;
  size_t read_idx = 0;
  size_t write_idx = 0;

  while (read_idx < len) {
    uint8_t code = src[read_idx];
    if (code == 0 || read_idx + code > len + 1) {
      return 0;  // Malformed COBS frame
    }
    read_idx++;
    for (uint8_t i = 1; i < code; ++i) {
      if (read_idx >= len) return 0;
      dst[write_idx++] = src[read_idx++];
    }
    if (code < 0xFF && read_idx < len) {
      dst[write_idx++] = 0;
    }
  }
  return write_idx;
}

class UartLink {
public:
  struct Frame {
    uint8_t type;
    uint8_t seq;
    uint8_t payload[LINK_MAX_PAYLOAD];
    size_t  len;
  };

  explicit UartLink(HardwareSerialIMXRT &port) : port_(port) {}

  void begin(uint32_t baud = LINK_BAUD) {
    port_.begin(baud);
    port_.addMemoryForRead(rx_dma_buf_, sizeof(rx_dma_buf_));
    port_.addMemoryForWrite(tx_dma_buf_, sizeof(tx_dma_buf_));
  }

  bool send(uint8_t type, const void *payload, size_t len) {
    if (len > LINK_MAX_PAYLOAD) return false;

    uint8_t raw[LINK_MAX_RAW];
    raw[0] = type;
    raw[1] = tx_seq_++;
    if (len > 0 && payload != nullptr) {
      memcpy(&raw[2], payload, len);
    }
    const size_t body_len = 2 + len;
    raw[body_len] = crc8_ccitt(raw, body_len);

    uint8_t encoded[LINK_MAX_COBS + 1];
    const size_t enc_len = cobs_encode(raw, body_len + 1, encoded);
    encoded[enc_len] = 0x00;  // Frame delimiter

    const size_t written = port_.write(encoded, enc_len + 1);
    if (written == enc_len + 1) {
      tx_frames_++;
      return true;
    }
    tx_drops_++;
    return false;
  }

  // Poll UART RX ring; returns true when a complete, CRC-valid frame is decoded.
  bool poll(Frame &out) {
    while (port_.available() > 0) {
      const uint8_t b = static_cast<uint8_t>(port_.read());
      if (b == 0x00) {
        if (rx_len_ > 0) {
          uint8_t raw[LINK_MAX_RAW];
          const size_t dec_len = cobs_decode(rx_buf_, rx_len_, raw);
          rx_len_ = 0;
          if (dec_len >= 3 && dec_len <= LINK_MAX_RAW) {
            const uint8_t expected_crc = crc8_ccitt(raw, dec_len - 1);
            if (expected_crc == raw[dec_len - 1]) {
              out.type = raw[0];
              out.seq  = raw[1];
              out.len  = dec_len - 3;
              if (out.len > 0) {
                memcpy(out.payload, &raw[2], out.len);
              }
              rx_frames_++;
              return true;
            } else {
              rx_crc_errors_++;
            }
          } else {
            rx_frame_errors_++;
          }
        }
      } else {
        if (rx_len_ < sizeof(rx_buf_)) {
          rx_buf_[rx_len_++] = b;
        } else {
          // Overflow; discard until next delimiter
          rx_len_ = 0;
          rx_frame_errors_++;
        }
      }
    }
    return false;
  }

  uint32_t txFrames() const { return tx_frames_; }
  uint32_t rxFrames() const { return rx_frames_; }
  uint32_t crcErrors() const { return rx_crc_errors_; }
  uint32_t frameErrors() const { return rx_frame_errors_; }
  uint32_t txDrops() const { return tx_drops_; }

private:
  HardwareSerialIMXRT &port_;
  uint8_t rx_dma_buf_[256] = {};
  uint8_t tx_dma_buf_[256] = {};
  uint8_t rx_buf_[LINK_MAX_COBS] = {};
  size_t  rx_len_ = 0;
  uint8_t tx_seq_ = 0;
  uint32_t tx_frames_ = 0;
  uint32_t rx_frames_ = 0;
  uint32_t rx_crc_errors_ = 0;
  uint32_t rx_frame_errors_ = 0;
  uint32_t tx_drops_ = 0;
};
