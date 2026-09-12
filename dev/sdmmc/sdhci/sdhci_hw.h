/*
 * Copyright (c) 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#pragma once

#include <stdint.h>

// SD Host Controller Standard register map (Part A2, version 4.20).

namespace sdhci_reg {

enum : uint32_t {
    SDMA_ADDR = 0x00,          // 32: SDMA address, or ARGUMENT2 (32 bit block count in v4 mode,
                               //     CMD23 argument for auto CMD23 otherwise)
    BLOCK_SIZE = 0x04,         // 16
    BLOCK_COUNT = 0x06,        // 16
    ARGUMENT = 0x08,           // 32
    TRANSFER_MODE = 0x0c,      // 16
    COMMAND = 0x0e,            // 16
    RESPONSE = 0x10,           // 4 x 32
    BUFFER_DATA_PORT = 0x20,   // 32
    PRESENT_STATE = 0x24,      // 32
    HOST_CONTROL1 = 0x28,      // 8
    POWER_CONTROL = 0x29,      // 8
    BLOCK_GAP_CONTROL = 0x2a,  // 8
    WAKEUP_CONTROL = 0x2b,     // 8
    CLOCK_CONTROL = 0x2c,      // 16
    TIMEOUT_CONTROL = 0x2e,    // 8
    SOFTWARE_RESET = 0x2f,     // 8
    INT_STATUS = 0x30,         // 32: normal [15:0], error [31:16]
    INT_STATUS_ENABLE = 0x34,  // 32
    INT_SIGNAL_ENABLE = 0x38,  // 32
    AUTO_CMD_ERROR_STATUS = 0x3c, // 16
    HOST_CONTROL2 = 0x3e,      // 16, v3+
    CAPABILITIES = 0x40,       // 32
    CAPABILITIES_1 = 0x44,     // 32, v3+
    MAX_CURRENT = 0x48,        // 32
    FORCE_EVENT_AUTO_CMD = 0x50, // 16
    FORCE_EVENT_ERROR = 0x52,  // 16
    ADMA_ERROR_STATUS = 0x54,  // 8
    ADMA_ADDRESS = 0x58,       // 64
    PRESET_VALUE = 0x60,       // 8 x 16
    ADMA3_ADDRESS = 0x78,      // 64
    SLOT_INT_STATUS = 0xfc,    // 16
    HOST_VERSION = 0xfe,       // 16
};

// TRANSFER_MODE
enum : uint16_t {
    XFER_DMA_EN = 1u << 0,
    XFER_BLOCK_COUNT_EN = 1u << 1,
    XFER_AUTO_CMD12 = 1u << 2,
    XFER_AUTO_CMD23 = 2u << 2,
    XFER_AUTO_CMD_AUTO = 3u << 2,
    XFER_READ = 1u << 4,
    XFER_MULTI_BLOCK = 1u << 5,
    XFER_RESP_TYPE_R5 = 1u << 6,    // v4
    XFER_RESP_ERR_CHECK = 1u << 7,  // v4
    XFER_RESP_INT_DISABLE = 1u << 8, // v4
};

// COMMAND
enum : uint16_t {
    CMD_RESP_NONE = 0u << 0,
    CMD_RESP_136 = 1u << 0,
    CMD_RESP_48 = 2u << 0,
    CMD_RESP_48_BUSY = 3u << 0,
    CMD_SUB_COMMAND = 1u << 2,
    CMD_CRC_CHECK = 1u << 3,
    CMD_INDEX_CHECK = 1u << 4,
    CMD_DATA_PRESENT = 1u << 5,
    CMD_TYPE_NORMAL = 0u << 6,
    CMD_TYPE_SUSPEND = 1u << 6,
    CMD_TYPE_RESUME = 2u << 6,
    CMD_TYPE_ABORT = 3u << 6,
};
inline uint16_t cmd_index(uint8_t opcode) { return (uint16_t)(opcode & 0x3f) << 8; }

// PRESENT_STATE
enum : uint32_t {
    PSTATE_CMD_INHIBIT = 1u << 0,
    PSTATE_DAT_INHIBIT = 1u << 1,
    PSTATE_DAT_ACTIVE = 1u << 2,
    PSTATE_RETUNING_REQUEST = 1u << 3,
    PSTATE_WRITE_ACTIVE = 1u << 8,
    PSTATE_READ_ACTIVE = 1u << 9,
    PSTATE_BUFFER_WRITE_ENABLE = 1u << 10,
    PSTATE_BUFFER_READ_ENABLE = 1u << 11,
    PSTATE_CARD_INSERTED = 1u << 16,
    PSTATE_CARD_STABLE = 1u << 17,
    PSTATE_CARD_DETECT_PIN = 1u << 18,
    PSTATE_WRITE_PROTECT = 1u << 19,  // 1 = write enabled
    PSTATE_DAT0 = 1u << 20,
    PSTATE_DAT_3_0_MASK = 0xfu << 20,
    PSTATE_CMD_LINE = 1u << 24,
    PSTATE_DAT_7_4_MASK = 0xfu << 25,
};

// HOST_CONTROL1
enum : uint8_t {
    HC1_LED = 1u << 0,
    HC1_4BIT = 1u << 1,
    HC1_HIGH_SPEED = 1u << 2,
    HC1_DMA_SDMA = 0u << 3,
    HC1_DMA_ADMA2_32 = 2u << 3,
    HC1_DMA_ADMA2_64 = 3u << 3,  // pre v4 64 bit addressing
    HC1_DMA_MASK = 3u << 3,
    HC1_8BIT = 1u << 5,
    HC1_CARD_DETECT_TEST_LEVEL = 1u << 6,
    HC1_CARD_DETECT_TEST = 1u << 7,
};

// POWER_CONTROL
enum : uint8_t {
    PWR_ON = 1u << 0,
    PWR_1V8 = 5u << 1,
    PWR_3V0 = 6u << 1,
    PWR_3V3 = 7u << 1,
    PWR_VDD_MASK = 7u << 1,
};

// CLOCK_CONTROL
enum : uint16_t {
    CLK_INTERNAL_EN = 1u << 0,
    CLK_INTERNAL_STABLE = 1u << 1,
    CLK_SD_EN = 1u << 2,
    CLK_PLL_EN = 1u << 3,           // v4.10
    CLK_PROGRAMMABLE_MODE = 1u << 5,
    CLK_DIV_HI_SHIFT = 6,           // v3: divider bits [9:8]
    CLK_DIV_LO_SHIFT = 8,           // divider bits [7:0]
};

// SOFTWARE_RESET
enum : uint8_t {
    RESET_ALL = 1u << 0,
    RESET_CMD = 1u << 1,
    RESET_DAT = 1u << 2,
};

// INT_STATUS / INT_STATUS_ENABLE / INT_SIGNAL_ENABLE, normal half
enum : uint32_t {
    INT_CMD_COMPLETE = 1u << 0,
    INT_TRANSFER_COMPLETE = 1u << 1,
    INT_BLOCK_GAP = 1u << 2,
    INT_DMA = 1u << 3,
    INT_BUFFER_WRITE_READY = 1u << 4,
    INT_BUFFER_READ_READY = 1u << 5,
    INT_CARD_INSERTED = 1u << 6,
    INT_CARD_REMOVED = 1u << 7,
    INT_CARD = 1u << 8,
    INT_RETUNE = 1u << 12,
    INT_FX_EVENT = 1u << 13,
    INT_CQE = 1u << 14,
    INT_ERROR = 1u << 15,
    // error half
    INT_ERR_CMD_TIMEOUT = 1u << 16,
    INT_ERR_CMD_CRC = 1u << 17,
    INT_ERR_CMD_END_BIT = 1u << 18,
    INT_ERR_CMD_INDEX = 1u << 19,
    INT_ERR_DATA_TIMEOUT = 1u << 20,
    INT_ERR_DATA_CRC = 1u << 21,
    INT_ERR_DATA_END_BIT = 1u << 22,
    INT_ERR_CURRENT_LIMIT = 1u << 23,
    INT_ERR_AUTO_CMD = 1u << 24,
    INT_ERR_ADMA = 1u << 25,
    INT_ERR_TUNING = 1u << 26,
    INT_ERR_RESPONSE = 1u << 27,

    INT_ERR_CMD_MASK = INT_ERR_CMD_TIMEOUT | INT_ERR_CMD_CRC | INT_ERR_CMD_END_BIT |
                       INT_ERR_CMD_INDEX | INT_ERR_AUTO_CMD,
    INT_ERR_DATA_MASK = INT_ERR_DATA_TIMEOUT | INT_ERR_DATA_CRC | INT_ERR_DATA_END_BIT |
                        INT_ERR_ADMA,
    INT_ERR_MASK = 0xffff0000,
};

// HOST_CONTROL2
enum : uint16_t {
    HC2_UHS_SDR12 = 0,
    HC2_UHS_SDR25 = 1,
    HC2_UHS_SDR50 = 2,
    HC2_UHS_SDR104 = 3,
    HC2_UHS_DDR50 = 4,
    HC2_UHS_HS400 = 5,          // v4; DesignWare uses 7
    HC2_UHS_HS400_DWC = 7,
    HC2_UHS_MASK = 7,
    HC2_1V8_SIGNALING = 1u << 3,
    HC2_DRIVER_STRENGTH_SHIFT = 4,
    HC2_DRIVER_STRENGTH_MASK = 3u << 4,
    HC2_EXECUTE_TUNING = 1u << 6,
    HC2_SAMPLING_CLOCK_SELECT = 1u << 7,
    HC2_UHS2_ENABLE = 1u << 8,
    HC2_ADMA2_LENGTH_26BIT = 1u << 10,
    HC2_CMD23_ENABLE = 1u << 11,
    HC2_HOST_VERSION_4 = 1u << 12,
    HC2_64BIT_ADDRESSING = 1u << 13,
    HC2_ASYNC_INT = 1u << 14,
    HC2_PRESET_VALUE_ENABLE = 1u << 15,
};

// CAPABILITIES
enum : uint32_t {
    CAP_TIMEOUT_CLOCK_MASK = 0x3f,
    CAP_TIMEOUT_CLOCK_MHZ = 1u << 7,
    CAP_BASE_CLOCK_SHIFT = 8,
    CAP_BASE_CLOCK_MASK_V2 = 0x3f,
    CAP_BASE_CLOCK_MASK_V3 = 0xff,
    CAP_MAX_BLOCK_SHIFT = 16,
    CAP_MAX_BLOCK_MASK = 3,
    CAP_8BIT = 1u << 18,
    CAP_ADMA2 = 1u << 19,
    CAP_ADMA1 = 1u << 20,
    CAP_HIGH_SPEED = 1u << 21,
    CAP_SDMA = 1u << 22,
    CAP_SUSPEND_RESUME = 1u << 23,
    CAP_3V3 = 1u << 24,
    CAP_3V0 = 1u << 25,
    CAP_1V8 = 1u << 26,
    CAP_64BIT_V4 = 1u << 27,
    CAP_64BIT_V3 = 1u << 28,
    CAP_ASYNC_INT = 1u << 29,
    CAP_SLOT_TYPE_SHIFT = 30,
    CAP_SLOT_TYPE_EMBEDDED = 1,
};

// CAPABILITIES_1
enum : uint32_t {
    CAP1_SDR50 = 1u << 0,
    CAP1_SDR104 = 1u << 1,
    CAP1_DDR50 = 1u << 2,
    CAP1_UHS2 = 1u << 3,
    CAP1_DRIVER_A = 1u << 4,
    CAP1_DRIVER_C = 1u << 5,
    CAP1_DRIVER_D = 1u << 6,
    CAP1_RETUNE_TIMER_SHIFT = 8,
    CAP1_RETUNE_TIMER_MASK = 0xf,
    CAP1_SDR50_NEEDS_TUNING = 1u << 13,
    CAP1_RETUNE_MODE_SHIFT = 14,
    CAP1_CLOCK_MULT_SHIFT = 16,
    CAP1_CLOCK_MULT_MASK = 0xff,
    CAP1_ADMA3 = 1u << 27,
    CAP1_VDD2_1V8 = 1u << 28,
};

// HOST_VERSION [7:0]
enum : uint8_t {
    VERSION_100 = 0,
    VERSION_200 = 1,
    VERSION_300 = 2,
    VERSION_400 = 3,
    VERSION_410 = 4,
    VERSION_420 = 5,
};

// ADMA2 descriptor attributes
enum : uint16_t {
    ADMA_VALID = 1u << 0,
    ADMA_END = 1u << 1,
    ADMA_INT = 1u << 2,
    ADMA_ACT_NOP = 0u << 4,
    ADMA_ACT_TRAN = 2u << 4,
    ADMA_ACT_LINK = 3u << 4,
};

// ADMA2 descriptor: 8 bytes with 32 bit addresses, 12 bytes for pre v4 64 bit
// addressing, 16 bytes in v4 mode. Laid out as 32 bit words so the unaligned 12 byte
// form packs.
struct adma2_desc32 {
    uint16_t attr;
    uint16_t len;
    uint32_t addr;
} __PACKED;

struct adma2_desc64_v3 {
    uint16_t attr;
    uint16_t len;
    uint32_t addr_lo;
    uint32_t addr_hi;
} __PACKED;

struct adma2_desc64_v4 {
    uint16_t attr;
    uint16_t len;
    uint32_t addr_lo;
    uint32_t addr_hi;
    uint32_t reserved;
} __PACKED;

constexpr uint32_t ADMA2_MAX_LEN_16BIT = 65535;  // len field 0 means 65536 on v3+, avoided
constexpr uint32_t ADMA2_MAX_RUN = 65532;         // largest 4 byte multiple that fits

// DesignWare DWC_mshc vendor area, reached through the pointer register at 0xe8
enum : uint32_t {
    DWC_VENDOR_AREA1_PTR = 0xe8,   // 16, [11:0] offset of vendor area 1
    DWC_VENDOR_AREA2_PTR = 0xea,   // 16
    DWC_MSHC_CTRL = 0x08,          // vendor area 1 + : 8
    DWC_EMMC_CTRL = 0x2c,          // 16
    DWC_EMMC_CTRL_CARD_IS_EMMC = 1u << 0,
    DWC_EMMC_CTRL_DISABLE_DATA_CRC = 1u << 1,
    DWC_EMMC_CTRL_RST_N = 1u << 2,
    DWC_EMMC_CTRL_RST_N_OE = 1u << 3,
    DWC_EMMC_CTRL_ENH_STROBE = 1u << 8,
    DWC_AT_CTRL = 0x40,            // 32
    DWC_AT_CTRL_AT_EN = 1u << 0,
    DWC_AT_CTRL_CI_SEL = 1u << 1,
    DWC_AT_CTRL_SWIN_TH_EN = 1u << 2,
    DWC_AT_CTRL_RPT_TUNE_ERR = 1u << 3,
    DWC_AT_CTRL_SW_TUNE_EN = 1u << 4,
    DWC_AT_CTRL_TUNE_CLK_STOP_EN = 1u << 16,
    DWC_AT_CTRL_PRE_CHANGE_DLY_SHIFT = 17,
    DWC_AT_CTRL_POST_CHANGE_DLY_SHIFT = 19,
    DWC_AT_CTRL_SWIN_TH_VAL_SHIFT = 24,
    DWC_AT_STAT = 0x44,            // 32: [7:0] center phase code
    DWC_ADMA_BOUNDARY = 128u * 1024 * 1024,  // descriptors must not cross 128 MiB
};

// DesignWare PHY block at 0x300
enum : uint32_t {
    DWC_PHY_CNFG = 0x300,          // 32
    DWC_PHY_CNFG_RSTN = 1u << 0,
    DWC_PHY_CNFG_PWRGOOD = 1u << 1,
    DWC_PHY_CNFG_PAD_SP_SHIFT = 16,
    DWC_PHY_CNFG_PAD_SN_SHIFT = 20,
    DWC_PHY_CMDPAD_CNFG = 0x304,   // 16
    DWC_PHY_DATPAD_CNFG = 0x306,   // 16
    DWC_PHY_CLKPAD_CNFG = 0x308,   // 16
    DWC_PHY_STBPAD_CNFG = 0x30a,   // 16
    DWC_PHY_RSTNPAD_CNFG = 0x30c,  // 16
    DWC_PHY_PAD_RXSEL_SHIFT = 0,   // [2:0], 1 = 1.8V receiver
    DWC_PHY_PAD_WEAKPULL_SHIFT = 3, // [4:3], 1 = pull up, 2 = pull down
    DWC_PHY_PAD_TXSLEW_P_SHIFT = 5, // [8:5]
    DWC_PHY_PAD_TXSLEW_N_SHIFT = 9, // [12:9]
    DWC_PHY_COMMDL_CNFG = 0x31c,   // 8
    DWC_PHY_SDCLKDL_CNFG = 0x31d,  // 8
    DWC_PHY_SDCLKDL_CNFG_UPDATE = 1u << 4,
    DWC_PHY_SDCLKDL_DC = 0x31e,    // 8: [6:0] delay code
    DWC_PHY_SMPLDL_CNFG = 0x320,   // 8
    DWC_PHY_ATDL_CNFG = 0x321,     // 8
    DWC_PHY_DLL_CTRL = 0x324,      // 8
    DWC_PHY_DLL_CTRL_EN = 1u << 0,
    DWC_PHY_DLL_CNFG1 = 0x325,     // 8
    DWC_PHY_DLL_CNFG2 = 0x326,     // 8
    DWC_PHY_DLLDL_CNFG = 0x328,    // 8
    DWC_PHY_DLL_OFFST = 0x329,     // 8
    DWC_PHY_DLLBT_CNFG = 0x32c,    // 16
    DWC_PHY_DLL_STATUS = 0x32e,    // 8
    DWC_PHY_DLL_STATUS_LOCK = 1u << 0,
    DWC_PHY_DLL_STATUS_ERROR = 1u << 1,
};

} // namespace sdhci_reg
