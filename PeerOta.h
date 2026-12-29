#pragma once

#include <Arduino.h>
#include <stdint.h>
#include <string.h>

// Teensy 4.1 (i.MX RT1062, 8 MB QSPI Flash: 0x60000000 - 0x607FFFFF)
//   0x60000000 - 0x603FFFFF : Primary application flash
//   0x60400000 - 0x604FFFFF : 1 MB OTA staging buffer (safely below EEPROM @ 0x607C0000)
static constexpr uint32_t OTA_APP_BASE     = 0x60000000u;
static constexpr uint32_t OTA_STAGE_BASE   = 0x60400000u;
static constexpr uint32_t OTA_MAX_SIZE     = 0x00100000u;  // 1 MB max firmware
static constexpr uint32_t OTA_SECTOR_SIZE  = 4096u;
static constexpr uint32_t OTA_PAGE_SIZE    = 256u;
static constexpr uint32_t TEENSY4_FCFB_MAG = 0x42464346u;  // "FCFB" little-endian FlexSPI config block

enum OtaStatus : uint8_t {
  OTA_OK            = 0,
  OTA_ERR_SIZE      = 1,
  OTA_ERR_MAGIC     = 2,
  OTA_ERR_CRC       = 3,
  OTA_ERR_OFFSET    = 4,
  OTA_OK_REBOOTING  = 5,
  OTA_ERR_STATE     = 6,
};

#define OTA_LUT0(opcode, pads, operand) (FLEXSPI_LUT_INSTRUCTION((opcode), (pads), (operand)))
#define OTA_LUT1(opcode, pads, operand) (FLEXSPI_LUT_INSTRUCTION((opcode), (pads), (operand)) << 16)

// Standard IEEE 802.3 CRC-32
static inline uint32_t ota_crc32_update(uint32_t crc, const uint8_t *data, size_t len) {
  crc = ~crc;
  for (size_t i = 0; i < len; ++i) {
    crc ^= data[i];
    for (uint8_t b = 0; b < 8; ++b) {
      crc = (crc & 1u) ? ((crc >> 1) ^ 0xEDB88320u) : (crc >> 1);
    }
  }
  return ~crc;
}

// ---------------------------------------------------------------------------
// ITCM RAM-resident FlexSPI flash primitives (zero flash fetches while erasing/writing)
// Matches PJRC cores/teensy4/eeprom.c LUT sequences, without re-enabling IRQs.
// ---------------------------------------------------------------------------
FASTRUN __attribute__((noinline))
static void ota_flexspi_wait_noirq() {
  FLEXSPI_LUT60 = OTA_LUT0(FLEXSPI_LUT_OPCODE_CMD_SDR, FLEXSPI_LUT_NUM_PADS_1, 0x05) |
                  OTA_LUT1(FLEXSPI_LUT_OPCODE_READ_SDR, FLEXSPI_LUT_NUM_PADS_1, 1);
  FLEXSPI_LUT61 = 0;
  uint8_t status = 0;
  do {
    FLEXSPI_IPRXFCR = FLEXSPI_IPRXFCR_CLRIPRXF;
    FLEXSPI_IPCR0 = 0;
    FLEXSPI_IPCR1 = FLEXSPI_IPCR1_ISEQID(15) | FLEXSPI_IPCR1_IDATSZ(1);
    FLEXSPI_IPCMD = FLEXSPI_IPCMD_TRG;
    while (!(FLEXSPI_INTR & FLEXSPI_INTR_IPCMDDONE)) {}
    FLEXSPI_INTR = FLEXSPI_INTR_IPCMDDONE;
    asm volatile("" ::: "memory");
    status = *reinterpret_cast<volatile uint8_t *>(&FLEXSPI_RFDR0);
  } while (status & 1u);
  FLEXSPI_MCR0 |= FLEXSPI_MCR0_SWRESET;
  while (FLEXSPI_MCR0 & FLEXSPI_MCR0_SWRESET) {}
}

FASTRUN __attribute__((noinline))
static void ota_flexspi_erase_4k_noirq(uint32_t addr) {
  FLEXSPI_LUTKEY = FLEXSPI_LUTKEY_VALUE;
  FLEXSPI_LUTCR = FLEXSPI_LUTCR_UNLOCK;
  FLEXSPI_LUT60 = OTA_LUT0(FLEXSPI_LUT_OPCODE_CMD_SDR, FLEXSPI_LUT_NUM_PADS_1, 0x06);
  FLEXSPI_LUT61 = 0;
  FLEXSPI_LUT62 = 0;
  FLEXSPI_LUT63 = 0;
  FLEXSPI_IPCR0 = 0;
  FLEXSPI_IPCR1 = FLEXSPI_IPCR1_ISEQID(15);
  FLEXSPI_IPCMD = FLEXSPI_IPCMD_TRG;
  arm_dcache_delete(reinterpret_cast<void *>(addr & 0xFFFFF000u), OTA_SECTOR_SIZE);
  while (!(FLEXSPI_INTR & FLEXSPI_INTR_IPCMDDONE)) {}
  FLEXSPI_INTR = FLEXSPI_INTR_IPCMDDONE;

  FLEXSPI_LUT60 = OTA_LUT0(FLEXSPI_LUT_OPCODE_CMD_SDR, FLEXSPI_LUT_NUM_PADS_1, 0x20) |
                  OTA_LUT1(FLEXSPI_LUT_OPCODE_RADDR_SDR, FLEXSPI_LUT_NUM_PADS_1, 24);
  FLEXSPI_IPCR0 = addr & 0x00FFF000u;
  FLEXSPI_IPCR1 = FLEXSPI_IPCR1_ISEQID(15);
  FLEXSPI_IPCMD = FLEXSPI_IPCMD_TRG;
  while (!(FLEXSPI_INTR & FLEXSPI_INTR_IPCMDDONE)) {}
  FLEXSPI_INTR = FLEXSPI_INTR_IPCMDDONE;
  ota_flexspi_wait_noirq();
}

// Program up to 256 bytes aligned within a single 256-byte QSPI flash page.
FASTRUN __attribute__((noinline))
static void ota_flexspi_write_page_noirq(uint32_t addr, const uint8_t *data, uint32_t len) {
  FLEXSPI_LUTKEY = FLEXSPI_LUTKEY_VALUE;
  FLEXSPI_LUTCR = FLEXSPI_LUTCR_UNLOCK;
  FLEXSPI_LUT60 = OTA_LUT0(FLEXSPI_LUT_OPCODE_CMD_SDR, FLEXSPI_LUT_NUM_PADS_1, 0x06);
  FLEXSPI_LUT61 = 0;
  FLEXSPI_LUT62 = 0;
  FLEXSPI_LUT63 = 0;
  FLEXSPI_IPCR0 = 0;
  FLEXSPI_IPCR1 = FLEXSPI_IPCR1_ISEQID(15);
  FLEXSPI_IPCMD = FLEXSPI_IPCMD_TRG;
  arm_dcache_delete(reinterpret_cast<void *>(addr), len);
  while (!(FLEXSPI_INTR & FLEXSPI_INTR_IPCMDDONE)) {}
  FLEXSPI_INTR = FLEXSPI_INTR_IPCMDDONE;

  FLEXSPI_LUT60 = OTA_LUT0(FLEXSPI_LUT_OPCODE_CMD_SDR, FLEXSPI_LUT_NUM_PADS_1, 0x32) |
                  OTA_LUT1(FLEXSPI_LUT_OPCODE_RADDR_SDR, FLEXSPI_LUT_NUM_PADS_1, 24);
  FLEXSPI_LUT61 = OTA_LUT0(FLEXSPI_LUT_OPCODE_WRITE_SDR, FLEXSPI_LUT_NUM_PADS_4, 1);
  FLEXSPI_IPTXFCR = FLEXSPI_IPTXFCR_CLRIPTXF;
  FLEXSPI_IPCR0 = addr & 0x00FFFFFFu;
  FLEXSPI_IPCR1 = FLEXSPI_IPCR1_ISEQID(15) | FLEXSPI_IPCR1_IDATSZ(len);
  FLEXSPI_IPCMD = FLEXSPI_IPCMD_TRG;

  uint32_t remaining = len;
  const uint8_t *src = data;
  while (true) {
    const uint32_t intr = FLEXSPI_INTR;
    if (intr & FLEXSPI_INTR_IPCMDDONE) break;
    if (intr & FLEXSPI_INTR_IPTXWE) {
      uint32_t wr = (remaining > 8u) ? 8u : remaining;
      if (wr > 0u) {
        // Inline byte copy into TFDR0..TFDR1 (no flash-resident memcpy calls)
        uint32_t w0 = 0xFFFFFFFFu, w1 = 0xFFFFFFFFu;
        uint8_t *p0 = reinterpret_cast<uint8_t *>(&w0);
        uint8_t *p1 = reinterpret_cast<uint8_t *>(&w1);
        for (uint32_t i = 0; i < wr; ++i) {
          if (i < 4u) p0[i] = src[i];
          else        p1[i - 4u] = src[i];
        }
        FLEXSPI_TFDR0 = w0;
        if (wr > 4u) FLEXSPI_TFDR1 = w1;
        src += wr;
        remaining -= wr;
      }
      FLEXSPI_INTR = FLEXSPI_INTR_IPTXWE;
    }
  }
  FLEXSPI_INTR = FLEXSPI_INTR_IPCMDDONE | FLEXSPI_INTR_IPTXWE;
  ota_flexspi_wait_noirq();
}

// Static RAM sector buffer used during final flash swap
static uint8_t ota_ram_sector_buf[OTA_SECTOR_SIZE];

// Final atomic swap from staging flash (0x60400000) -> app flash (0x60000000) and reboot.
// Runs 100% from ITCM RAM with all interrupts disabled.
FASTRUN __attribute__((noinline, noreturn))
static void ota_commit_from_ram_and_reboot(uint32_t total_size) {
  __disable_irq();
  const uint32_t aligned_size = (total_size + OTA_SECTOR_SIZE - 1u) & ~(OTA_SECTOR_SIZE - 1u);

  for (uint32_t off = 0; off < aligned_size; off += OTA_SECTOR_SIZE) {
    // Copy 4 KB sector from upper staging flash into RAM
    const volatile uint8_t *src = reinterpret_cast<const volatile uint8_t *>(OTA_STAGE_BASE + off);
    for (uint32_t i = 0; i < OTA_SECTOR_SIZE; ++i) {
      ota_ram_sector_buf[i] = (off + i < total_size) ? src[i] : 0xFFu;
    }

    // Erase target 4 KB sector in primary app flash
    ota_flexspi_erase_4k_noirq(OTA_APP_BASE + off);

    // Program 16 x 256-byte pages into primary app flash
    for (uint32_t p = 0; p < OTA_SECTOR_SIZE; p += OTA_PAGE_SIZE) {
      ota_flexspi_write_page_noirq(OTA_APP_BASE + off + p, &ota_ram_sector_buf[p], OTA_PAGE_SIZE);
    }
  }

  // Trigger clean Cortex-M7 system reset
  SCB_AIRCR = 0x05FA0004u;
  while (true) {}
}

// ---------------------------------------------------------------------------
// Staging Manager (receives chunks over UART, writes 256-byte pages to 0x60400000)
// ---------------------------------------------------------------------------
class PeerOtaTarget {
public:
  bool active() const { return active_; }

  OtaStatus begin(uint32_t total_size, uint32_t expected_crc32) {
    if (total_size < 4096u || total_size > OTA_MAX_SIZE) {
      active_ = false;
      return OTA_ERR_SIZE;
    }
    total_size_ = total_size;
    expected_crc32_ = expected_crc32;
    received_ = 0;
    page_fill_ = 0;
    erased_up_to_ = 0;
    memset(page_buf_, 0xFF, sizeof(page_buf_));
    active_ = true;
    return OTA_OK;
  }

  OtaStatus writeChunk(uint32_t offset, const uint8_t *data, size_t len) {
    if (!active_) return OTA_ERR_STATE;
    // Allow idempotent re-ACK if sender retries the immediately preceding chunk
    if (offset + len <= received_) return OTA_OK;
    if (offset != received_ || offset + len > total_size_) {
      return OTA_ERR_OFFSET;
    }

    size_t idx = 0;
    while (idx < len) {
      const size_t space = OTA_PAGE_SIZE - page_fill_;
      const size_t take = ((len - idx) < space) ? (len - idx) : space;
      memcpy(&page_buf_[page_fill_], &data[idx], take);
      page_fill_ += take;
      idx += take;
      received_ += take;

      if (page_fill_ == OTA_PAGE_SIZE || received_ == total_size_) {
        const uint32_t page_offset = received_ - page_fill_;
        flushPage(page_offset);
        page_fill_ = 0;
        memset(page_buf_, 0xFF, sizeof(page_buf_));
      }
    }
    return OTA_OK;
  }

  OtaStatus verifyReady(uint32_t total_size, uint32_t expected_crc32) {
    if (!active_) return OTA_ERR_STATE;
    if (total_size != total_size_ || received_ != total_size_ || expected_crc32 != expected_crc32_) {
      return OTA_ERR_SIZE;
    }

    // Purge cache for staged region before reading back
    arm_dcache_delete(reinterpret_cast<void *>(OTA_STAGE_BASE), total_size_);

    // Verify Teensy 4.1 FlexSPI Configuration Block ("FCFB") magic at offset 0
    const uint32_t magic = *reinterpret_cast<const volatile uint32_t *>(OTA_STAGE_BASE);
    if (magic != TEENSY4_FCFB_MAG) {
      active_ = false;
      return OTA_ERR_MAGIC;
    }

    // Verify full-image CRC-32 directly from staged QSPI flash
    const uint8_t *staged = reinterpret_cast<const uint8_t *>(OTA_STAGE_BASE);
    const uint32_t actual_crc = ota_crc32_update(0u, staged, total_size_);
    if (actual_crc != expected_crc32_) {
      active_ = false;
      return OTA_ERR_CRC;
    }
    return OTA_OK_REBOOTING;
  }

  [[noreturn]] void commitAndReboot() {
    ota_commit_from_ram_and_reboot(total_size_);
  }

  void abort() { active_ = false; }

private:
  void flushPage(uint32_t page_offset) {
    const uint32_t addr = OTA_STAGE_BASE + page_offset;
    // Erase 4 KB sector on demand before first write to that sector
    if (page_offset + OTA_PAGE_SIZE > erased_up_to_) {
      const uint32_t sector_addr = OTA_STAGE_BASE + (page_offset & ~(OTA_SECTOR_SIZE - 1u));
      __disable_irq();
      ota_flexspi_erase_4k_noirq(sector_addr);
      __enable_irq();
      erased_up_to_ = (page_offset & ~(OTA_SECTOR_SIZE - 1u)) + OTA_SECTOR_SIZE;
    }
    __disable_irq();
    ota_flexspi_write_page_noirq(addr, page_buf_, OTA_PAGE_SIZE);
    __enable_irq();
  }

  bool active_ = false;
  uint32_t total_size_ = 0;
  uint32_t expected_crc32_ = 0;
  uint32_t received_ = 0;
  uint32_t erased_up_to_ = 0;
  uint32_t page_fill_ = 0;
  uint8_t page_buf_[OTA_PAGE_SIZE] = {};
};
