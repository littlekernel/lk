/*
 * Copyright (c) 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#pragma once

#include <stdint.h>

// SD (Physical Layer 7.10) and MMC (JESD84-B51) protocol constants.

namespace sdmmc {

// command indices
enum : uint8_t {
    CMD0_GO_IDLE_STATE = 0,
    CMD1_SEND_OP_COND = 1,              // MMC
    CMD2_ALL_SEND_CID = 2,
    CMD3_SEND_RELATIVE_ADDR = 3,        // SD: card picks, MMC: host sets
    CMD6_SWITCH = 6,                    // SD: SWITCH_FUNC, MMC: SWITCH
    CMD7_SELECT_CARD = 7,
    CMD8_SEND_IF_COND = 8,              // SD
    CMD8_SEND_EXT_CSD = 8,              // MMC
    CMD9_SEND_CSD = 9,
    CMD10_SEND_CID = 10,
    CMD11_VOLTAGE_SWITCH = 11,          // SD
    CMD12_STOP_TRANSMISSION = 12,
    CMD13_SEND_STATUS = 13,
    CMD16_SET_BLOCKLEN = 16,
    CMD17_READ_SINGLE_BLOCK = 17,
    CMD18_READ_MULTIPLE_BLOCK = 18,
    CMD19_SEND_TUNING_BLOCK = 19,       // SD
    CMD21_SEND_TUNING_BLOCK_HS200 = 21, // MMC
    CMD23_SET_BLOCK_COUNT = 23,
    CMD24_WRITE_BLOCK = 24,
    CMD25_WRITE_MULTIPLE_BLOCK = 25,
    CMD32_ERASE_WR_BLK_START = 32,      // SD
    CMD33_ERASE_WR_BLK_END = 33,        // SD
    CMD35_ERASE_GROUP_START = 35,       // MMC
    CMD36_ERASE_GROUP_END = 36,         // MMC
    CMD38_ERASE = 38,
    CMD55_APP_CMD = 55,
    ACMD6_SET_BUS_WIDTH = 6,
    ACMD13_SD_STATUS = 13,
    ACMD41_SD_SEND_OP_COND = 41,
    ACMD42_SET_CLR_CARD_DETECT = 42,
    ACMD51_SEND_SCR = 51,
};

// R1 card status
enum : uint32_t {
    R1_OUT_OF_RANGE       = 1u << 31,
    R1_ADDRESS_ERROR      = 1u << 30,
    R1_BLOCK_LEN_ERROR    = 1u << 29,
    R1_ERASE_SEQ_ERROR    = 1u << 28,
    R1_ERASE_PARAM        = 1u << 27,
    R1_WP_VIOLATION       = 1u << 26,
    R1_CARD_IS_LOCKED     = 1u << 25,
    R1_LOCK_UNLOCK_FAILED = 1u << 24,
    R1_COM_CRC_ERROR      = 1u << 23,
    R1_ILLEGAL_COMMAND    = 1u << 22,
    R1_CARD_ECC_FAILED    = 1u << 21,
    R1_CC_ERROR           = 1u << 20,
    R1_ERROR              = 1u << 19,
    R1_CID_CSD_OVERWRITE  = 1u << 16,
    R1_WP_ERASE_SKIP      = 1u << 15,
    R1_ERASE_RESET        = 1u << 13,
    R1_READY_FOR_DATA     = 1u << 8,
    R1_SWITCH_ERROR       = 1u << 7,
    R1_APP_CMD            = 1u << 5,

    // every bit a card uses to report a failure
    R1_STATUS_ERROR_MASK = 0xfff9a000,
};

inline uint32_t r1_current_state(uint32_t status) { return (status >> 9) & 0xf; }
enum : uint32_t {
    R1_STATE_IDLE = 0,
    R1_STATE_READY = 1,
    R1_STATE_IDENT = 2,
    R1_STATE_STBY = 3,
    R1_STATE_TRAN = 4,
    R1_STATE_DATA = 5,
    R1_STATE_RCV = 6,
    R1_STATE_PRG = 7,
    R1_STATE_DIS = 8,
};

// OCR
enum : uint32_t {
    OCR_BUSY        = 1u << 31,  // clear while the card is still powering up
    OCR_HCS         = 1u << 30,  // SD: host supports high capacity / card is high capacity
    OCR_MMC_SECTOR  = 2u << 29,  // MMC access mode field [30:29] = 0b10
    OCR_MMC_ACCESS_MODE_MASK = 3u << 29,
    OCR_XPC         = 1u << 28,  // SD: 150 mA power control
    OCR_S18         = 1u << 24,  // SD: S18R in the request, S18A in the response
    OCR_VDD_27_36   = 0x00ff8000, // bits 23..15
    OCR_VDD_32_33   = 1u << 20,
    OCR_VDD_33_34   = 1u << 21,
    OCR_VDD_29_30   = 1u << 17,
    OCR_VDD_30_31   = 1u << 18,
    OCR_VDD_165_195 = 1u << 7,   // MMC low voltage window
    OCR_VDD_MASK    = OCR_VDD_27_36 | OCR_VDD_165_195,
};

// CMD8 SEND_IF_COND
enum : uint32_t {
    IF_COND_VHS_27_36 = 1u << 8,
    IF_COND_CHECK_PATTERN = 0xaa,
};

// SD CMD6 SWITCH_FUNC. Argument: [31] mode (0 check, 1 set), [23:20] group 6 ... [3:0] group 1.
enum : uint32_t {
    SD_SWITCH_CHECK = 0,
    SD_SWITCH_SET = 1,
    SD_SWITCH_GROUP_ACCESS = 1,   // bus speed
    SD_SWITCH_GROUP_DRIVER = 3,   // driver strength
    SD_SWITCH_GROUP_CURRENT = 4,  // power limit
    SD_SWITCH_NOCHANGE = 0xf,

    // group 1 functions
    SD_ACCESS_SDR12 = 0,   // default speed
    SD_ACCESS_SDR25 = 1,   // high speed
    SD_ACCESS_SDR50 = 2,
    SD_ACCESS_SDR104 = 3,
    SD_ACCESS_DDR50 = 4,
};
inline uint32_t sd_switch_arg(uint32_t mode, uint32_t group, uint32_t value) {
    uint32_t arg = (mode << 31) | 0x00ffffff;
    arg &= ~(0xfu << ((group - 1) * 4));
    arg |= (value & 0xf) << ((group - 1) * 4);
    return arg;
}
// 512 bit switch status block (big endian): group 1 support bits are [415:400] = bytes 12..13,
// the selected group 1 function is the low nibble of byte 16.
enum : unsigned {
    SD_SWITCH_STATUS_GROUP1_SUPPORT_BYTE = 13,
    SD_SWITCH_STATUS_SELECTION_BYTE = 16,
};

// SCR (64 bits, big endian)
enum : unsigned {
    SCR_SD_SPEC_MASK = 0x0f,       // byte 0 low nibble: 0 = 1.0, 1 = 1.10, 2 = 2.00 or later
    SCR_BUS_WIDTH_1 = 1u << 0,     // byte 1 low nibble
    SCR_BUS_WIDTH_4 = 1u << 2,
    SCR_SD_SPEC3 = 1u << 7,        // byte 2
    SCR_CMD_SUPPORT_CMD23 = 1u << 1, // byte 3 low nibble
};

// MMC CMD6 SWITCH argument: [25:24] access, [23:16] index, [15:8] value
enum : uint32_t {
    MMC_SWITCH_ACCESS_WRITE_BYTE = 3,
};
inline uint32_t mmc_switch_arg(uint8_t index, uint8_t value) {
    return (MMC_SWITCH_ACCESS_WRITE_BYTE << 24) | ((uint32_t)index << 16) | ((uint32_t)value << 8);
}

// EXT_CSD byte offsets
enum : unsigned {
    EXT_CSD_DATA_SECTOR_SIZE = 61,
    EXT_CSD_PARTITIONING_SUPPORT = 160,
    EXT_CSD_RST_N_FUNCTION = 162,
    EXT_CSD_RPMB_SIZE_MULT = 168,
    EXT_CSD_PART_CONFIG = 179,
    EXT_CSD_BUS_WIDTH = 183,
    EXT_CSD_STROBE_SUPPORT = 184,
    EXT_CSD_HS_TIMING = 185,
    EXT_CSD_REV = 192,
    EXT_CSD_CSD_STRUCTURE = 194,
    EXT_CSD_DEVICE_TYPE = 196,
    EXT_CSD_DRIVER_STRENGTH = 197,
    EXT_CSD_PARTITION_SWITCH_TIME = 199,
    EXT_CSD_SEC_COUNT = 212,      // 4 bytes little endian
    EXT_CSD_BOOT_SIZE_MULT = 226,
    EXT_CSD_SEC_FEATURE_SUPPORT = 231,
    EXT_CSD_GENERIC_CMD6_TIME = 248,
    EXT_CSD_SIZE = 512,
};

// EXT_CSD[196] DEVICE_TYPE
enum : uint8_t {
    MMC_DEVICE_TYPE_HS26 = 1u << 0,
    MMC_DEVICE_TYPE_HS52 = 1u << 1,
    MMC_DEVICE_TYPE_DDR52_1V8_3V = 1u << 2,
    MMC_DEVICE_TYPE_DDR52_1V2 = 1u << 3,
    MMC_DEVICE_TYPE_HS200_1V8 = 1u << 4,
    MMC_DEVICE_TYPE_HS200_1V2 = 1u << 5,
    MMC_DEVICE_TYPE_HS400_1V8 = 1u << 6,
    MMC_DEVICE_TYPE_HS400_1V2 = 1u << 7,
};

// EXT_CSD[185] HS_TIMING
enum : uint8_t {
    MMC_HS_TIMING_LEGACY = 0,
    MMC_HS_TIMING_HS = 1,
    MMC_HS_TIMING_HS200 = 2,
    MMC_HS_TIMING_HS400 = 3,
};

// EXT_CSD[183] BUS_WIDTH
enum : uint8_t {
    MMC_BUS_WIDTH_1 = 0,
    MMC_BUS_WIDTH_4 = 1,
    MMC_BUS_WIDTH_8 = 2,
    MMC_BUS_WIDTH_4_DDR = 5,
    MMC_BUS_WIDTH_8_DDR = 6,
    MMC_BUS_WIDTH_ENHANCED_STROBE = 1u << 7,
};

// EXT_CSD[179] PART_CONFIG
enum : uint8_t {
    MMC_PART_ACCESS_MASK = 0x7,
    MMC_PART_ACCESS_USER = 0,
    MMC_PART_ACCESS_BOOT0 = 1,
    MMC_PART_ACCESS_BOOT1 = 2,
    MMC_PART_ACCESS_RPMB = 3,
};

enum : uint32_t {
    MMC_BOOT_PARTITION_UNIT = 128 * 1024,  // BOOT_SIZE_MULT unit
    MMC_RPMB_PARTITION_UNIT = 128 * 1024,
};

// Extract bits [start + size - 1 : start] of a 128 bit CSD/CID held as resp[0..3],
// resp[0] most significant, bit numbers as printed in the specs.
inline uint32_t unstuff_bits(const uint32_t resp[4], unsigned start, unsigned size) {
    const uint32_t mask = (size < 32) ? ((1u << size) - 1) : 0xffffffff;
    const unsigned off = 3 - (start / 32);
    const unsigned shift = start & 31;
    uint32_t res = resp[off] >> shift;
    if (size + shift > 32) {
        res |= resp[off - 1] << ((32 - shift) & 31);
    }
    return res & mask;
}

} // namespace sdmmc
