/*
 * Copyright (c) 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#include "fake_host.h"
#include "../card.h"

#include <lib/bio.h>
#include <lib/unittest.h>
#include <lk/err.h>
#include <stdlib.h>
#include <string.h>

using namespace sdmmc;

namespace {

// Registers a fake host for the duration of a test and takes it out again. The host
// lives on the heap: with its card image it is too big for a 4 KiB test stack.
struct scoped_host {
    scoped_host(const fake_host::config &cfg, const char *name)
        : hp(new fake_host(cfg, name)), h(*hp), err(register_host(hp)) {}
    ~scoped_host() {
        unregister_host(hp);
        delete hp;
    }
    fake_host *hp;
    fake_host &h;
    status_t err;
};

bool buffer_is_pattern(const uint8_t *buf, size_t len, uint8_t part, uint64_t offset) {
    for (size_t i = 0; i < len; i++) {
        if (buf[i] != fake_host::pattern_byte(part, offset + i)) {
            return false;
        }
    }
    return true;
}

bool test_no_card(void) {
    BEGIN_TEST;
    fake_host::config cfg;
    cfg.card = fake_host::model::none;
    scoped_host s(cfg, "fake_none");
    EXPECT_EQ(ERR_NOT_FOUND, s.err, "");
    EXPECT_NULL(bio_open("fake_none"), "");
    END_TEST;
}

bool test_sd_v1(void) {
    BEGIN_TEST;
    fake_host::config cfg;
    cfg.card = fake_host::model::sd_v1;
    cfg.capacity_bytes = 1024 * 1024;
    scoped_host s(cfg, "fake_sdv1");
    ASSERT_EQ(NO_ERROR, s.err, "");
    ASSERT_TRUE(s.h.ok(), "");

    EXPECT_EQ(0u, s.h.cmd_count(CMD11_VOLTAGE_SWITCH), "no cmd11");
    EXPECT_EQ(1u, s.h.cmd_count(CMD8_SEND_IF_COND), "cmd8 tried once");
    EXPECT_EQ(1u, s.h.cmd_count(CMD16_SET_BLOCKLEN), "block length set on sdsc");
    EXPECT_EQ(SDMMC_TIMING_SD_HS, s.h.last_ios().timing, "");
    EXPECT_EQ(SDMMC_BUS_WIDTH_4, s.h.last_ios().width, "");

    bdev_t *dev = bio_open("fake_sdv1");
    ASSERT_NONNULL(dev, "");
    EXPECT_EQ(1024 * 1024, dev->total_size, "");
    EXPECT_EQ(512u, dev->block_size, "");

    // byte addressing: sector 3 lands at byte 1536 of the store
    uint8_t *buf = static_cast<uint8_t *>(malloc(512));
    ASSERT_NONNULL(buf, "");
    EXPECT_EQ(512, bio_read_block(dev, buf, 3, 1), "");
    EXPECT_TRUE(buffer_is_pattern(buf, 512, 0, 3 * 512), "");
    free(buf);
    bio_close(dev);
    END_TEST;
}

bool test_sd_v2_hs(void) {
    BEGIN_TEST;
    fake_host::config cfg;
    scoped_host s(cfg, "fake_sdhc");
    ASSERT_EQ(NO_ERROR, s.err, "");
    ASSERT_TRUE(s.h.ok(), "");

    EXPECT_EQ(0u, s.h.cmd_count(CMD16_SET_BLOCKLEN), "no block length on sdhc");
    EXPECT_EQ(1u, s.h.acmd_count(ACMD6_SET_BUS_WIDTH), "");
    EXPECT_EQ(1u, s.h.acmd_count(ACMD51_SEND_SCR), "");
    EXPECT_EQ(SDMMC_TIMING_SD_HS, s.h.last_ios().timing, "");
    EXPECT_EQ(50000000u, s.h.last_ios().clock_hz, "");
    EXPECT_EQ(SDMMC_BUS_WIDTH_4, s.h.last_ios().width, "");
    EXPECT_EQ(SDMMC_SIGNAL_3V3, s.h.last_ios().vsig, "");

    bdev_t *dev = bio_open("fake_sdhc");
    ASSERT_NONNULL(dev, "");
    EXPECT_EQ(4ull * 1024 * 1024 * 1024, (uint64_t)dev->total_size, "");

    uint8_t *buf = static_cast<uint8_t *>(malloc(4096));
    ASSERT_NONNULL(buf, "");

    // block addressing, multi block read from the store; the host has no auto stop
    // so the core counts the blocks with its own CMD23
    const uint32_t sbc_before = s.h.cmd_count(CMD23_SET_BLOCK_COUNT);
    EXPECT_EQ(4096, bio_read_block(dev, buf, 5, 8), "");
    EXPECT_TRUE(buffer_is_pattern(buf, 4096, 0, 5 * 512), "");
    EXPECT_EQ(stop_mode::none, s.h.last_stop(), "");
    EXPECT_EQ(1u, s.h.cmd_count(CMD23_SET_BLOCK_COUNT) - sbc_before, "");

    // and past the store, from the pattern
    EXPECT_EQ(1024, bio_read_block(dev, buf, 1000000, 2), "");
    EXPECT_TRUE(buffer_is_pattern(buf, 1024, 0, 1000000ull * 512), "");

    // write and read back through the byte interface
    memset(buf, 0x5a, 1024);
    EXPECT_EQ(1024, bio_write(dev, buf, 100, 1024), "");
    memset(buf, 0, 4096);
    EXPECT_EQ(2048, bio_read(dev, buf, 0, 2048), "");
    EXPECT_TRUE(buffer_is_pattern(buf, 100, 0, 0), "head untouched");
    for (int i = 100; i < 1124; i++) {
        if (buf[i] != 0x5a) {
            EXPECT_EQ(0x5a, buf[i], "written bytes");
            break;
        }
    }
    EXPECT_TRUE(buffer_is_pattern(buf + 1124, 2048 - 1124, 0, 1124), "tail untouched");

    free(buf);
    bio_close(dev);
    END_TEST;
}

bool test_sd_uhs_sdr104(void) {
    BEGIN_TEST;
    fake_host::config cfg;
    cfg.caps_flags |= CAP_1V8_SIGNALING | CAP_SDR50 | CAP_SDR104 | CAP_DDR50;
    cfg.f_max_hz = 208000000;
    cfg.sd_s18a = true;
    cfg.sd_uhs_support = (1u << SD_ACCESS_SDR50) | (1u << SD_ACCESS_SDR104) | (1u << SD_ACCESS_DDR50);
    scoped_host s(cfg, "fake_uhs");
    ASSERT_EQ(NO_ERROR, s.err, "");

    EXPECT_EQ(1u, s.h.cmd_count(CMD11_VOLTAGE_SWITCH), "");
    EXPECT_EQ(1u, s.h.power_cycles(), "");
    EXPECT_EQ(SDMMC_SIGNAL_1V8, s.h.last_ios().vsig, "");
    EXPECT_EQ(SDMMC_TIMING_UHS_SDR104, s.h.last_ios().timing, "");
    EXPECT_EQ(208000000u, s.h.last_ios().clock_hz, "");
    EXPECT_EQ(1u, s.h.tuning_count(), "");
    END_TEST;
}

bool test_sd_uhs_clock_clamp(void) {
    BEGIN_TEST;
    fake_host::config cfg;
    cfg.caps_flags |= CAP_1V8_SIGNALING | CAP_SDR50 | CAP_SDR104;
    cfg.f_max_hz = 100000000;
    cfg.sd_s18a = true;
    cfg.sd_uhs_support = (1u << SD_ACCESS_SDR50) | (1u << SD_ACCESS_SDR104);
    scoped_host s(cfg, "fake_uhs2");
    ASSERT_EQ(NO_ERROR, s.err, "");
    EXPECT_EQ(SDMMC_TIMING_UHS_SDR104, s.h.last_ios().timing, "");
    EXPECT_EQ(100000000u, s.h.last_ios().clock_hz, "clamped to the host maximum");
    END_TEST;
}

bool test_sd_voltage_switch_fails(void) {
    BEGIN_TEST;
    fake_host::config cfg;
    cfg.caps_flags |= CAP_1V8_SIGNALING | CAP_SDR104;
    cfg.f_max_hz = 208000000;
    cfg.sd_s18a = true;
    cfg.sd_uhs_support = 1u << SD_ACCESS_SDR104;
    cfg.fail_voltage_switch = true;
    scoped_host s(cfg, "fake_v18fail");
    ASSERT_EQ(NO_ERROR, s.err, "identification recovers at 3.3V");

    EXPECT_EQ(1u, s.h.cmd_count(CMD11_VOLTAGE_SWITCH), "");
    EXPECT_EQ(2u, s.h.power_cycles(), "power cycled for the retry");
    EXPECT_EQ(SDMMC_SIGNAL_3V3, s.h.last_ios().vsig, "");
    EXPECT_EQ(SDMMC_TIMING_SD_HS, s.h.last_ios().timing, "");
    EXPECT_EQ(0u, s.h.tuning_count(), "");
    END_TEST;
}

bool test_sd_tuning_fails_steps_down(void) {
    BEGIN_TEST;
    fake_host::config cfg;
    cfg.caps_flags |= CAP_1V8_SIGNALING | CAP_SDR50 | CAP_SDR104;
    cfg.f_max_hz = 208000000;
    cfg.sd_s18a = true;
    cfg.sd_uhs_support = (1u << SD_ACCESS_SDR50) | (1u << SD_ACCESS_SDR104);
    cfg.tuning_error = ERR_IO;
    scoped_host s(cfg, "fake_tunefail");
    ASSERT_EQ(NO_ERROR, s.err, "");
    EXPECT_EQ(1u, s.h.tuning_count(), "");
    EXPECT_EQ(SDMMC_TIMING_UHS_SDR50, s.h.last_ios().timing, "sdr50 needs no tuning here");
    EXPECT_EQ(100000000u, s.h.last_ios().clock_hz, "");
    END_TEST;
}

bool test_mmc_hs_8bit_boot(void) {
    BEGIN_TEST;
    fake_host::config cfg;
    cfg.card = fake_host::model::mmc;
    cfg.caps_flags = CAP_4BIT | CAP_8BIT | CAP_MMC_HS | CAP_NO_SD | CAP_AUTO_CMD23;
    cfg.capacity_bytes = 8ull * 1024 * 1024 * 1024;
    scoped_host s(cfg, "fake_mmc");
    ASSERT_EQ(NO_ERROR, s.err, "");
    ASSERT_TRUE(s.h.ok(), "");

    EXPECT_EQ(0u, s.h.cmd_count(CMD55_APP_CMD), "sd probe skipped");
    EXPECT_EQ(SDMMC_TIMING_MMC_HS, s.h.last_ios().timing, "");
    EXPECT_EQ(52000000u, s.h.last_ios().clock_hz, "");
    EXPECT_EQ(SDMMC_BUS_WIDTH_8, s.h.last_ios().width, "");
    EXPECT_EQ(MMC_BUS_WIDTH_8, s.h.ext_csd(EXT_CSD_BUS_WIDTH), "");
    EXPECT_EQ(MMC_HS_TIMING_HS, s.h.ext_csd(EXT_CSD_HS_TIMING), "");

    bdev_t *dev = bio_open("fake_mmc");
    ASSERT_NONNULL(dev, "");
    EXPECT_EQ(8ull * 1024 * 1024 * 1024, (uint64_t)dev->total_size, "");

    uint8_t *buf = static_cast<uint8_t *>(malloc(2048));
    ASSERT_NONNULL(buf, "");
    EXPECT_EQ(2048, bio_read_block(dev, buf, 2, 4), "");
    EXPECT_TRUE(buffer_is_pattern(buf, 2048, 0, 2 * 512), "");
    EXPECT_EQ(stop_mode::auto_cmd23, s.h.last_stop(), "");
    EXPECT_EQ(4u, s.h.last_sbc_count(), "");
    bio_close(dev);

    // the boot partitions are their own devices and switch the card's access
    bdev_t *boot0 = bio_open("fake_mmcboot0");
    ASSERT_NONNULL(boot0, "");
    EXPECT_EQ(128 * 1024, boot0->total_size, "");
    EXPECT_EQ(512, bio_read_block(boot0, buf, 1, 1), "");
    EXPECT_EQ(MMC_PART_ACCESS_BOOT0, s.h.current_part(), "");
    EXPECT_TRUE(buffer_is_pattern(buf, 512, MMC_PART_ACCESS_BOOT0, 512), "");
    bio_close(boot0);

    bdev_t *boot1 = bio_open("fake_mmcboot1");
    ASSERT_NONNULL(boot1, "");
    EXPECT_EQ(512, bio_read_block(boot1, buf, 0, 1), "");
    EXPECT_EQ(MMC_PART_ACCESS_BOOT1, s.h.current_part(), "");
    EXPECT_TRUE(buffer_is_pattern(buf, 512, MMC_PART_ACCESS_BOOT1, 0), "");
    bio_close(boot1);

    // and back to the user area
    dev = bio_open("fake_mmc");
    ASSERT_NONNULL(dev, "");
    EXPECT_EQ(512, bio_read_block(dev, buf, 0, 1), "");
    EXPECT_EQ(MMC_PART_ACCESS_USER, s.h.current_part(), "");
    EXPECT_TRUE(buffer_is_pattern(buf, 512, 0, 0), "");
    bio_close(dev);

    free(buf);
    END_TEST;
}

bool test_mmc_hs200(void) {
    BEGIN_TEST;
    fake_host::config cfg;
    cfg.card = fake_host::model::mmc;
    cfg.caps_flags = CAP_4BIT | CAP_8BIT | CAP_MMC_HS | CAP_HS200 | CAP_1V8_SIGNALING | CAP_NO_SD;
    cfg.f_max_hz = 200000000;
    cfg.mmc_device_type |= MMC_DEVICE_TYPE_HS200_1V8;
    scoped_host s(cfg, "fake_hs200");
    ASSERT_EQ(NO_ERROR, s.err, "");
    EXPECT_EQ(SDMMC_TIMING_MMC_HS200, s.h.last_ios().timing, "");
    EXPECT_EQ(200000000u, s.h.last_ios().clock_hz, "");
    EXPECT_EQ(SDMMC_SIGNAL_1V8, s.h.last_ios().vsig, "");
    EXPECT_EQ(1u, s.h.tuning_count(), "");
    EXPECT_EQ(MMC_HS_TIMING_HS200, s.h.ext_csd(EXT_CSD_HS_TIMING), "");
    EXPECT_EQ(0u, s.h.cmd_count(CMD11_VOLTAGE_SWITCH), "no cmd11 on mmc");
    END_TEST;
}

bool test_mmc_hs400es(void) {
    BEGIN_TEST;
    fake_host::config cfg;
    cfg.card = fake_host::model::mmc;
    cfg.caps_flags = CAP_4BIT | CAP_8BIT | CAP_MMC_HS | CAP_HS200 | CAP_HS400 | CAP_HS400ES |
                     CAP_FIXED_1V8 | CAP_NO_SD;
    cfg.f_max_hz = 200000000;
    cfg.mmc_device_type |= MMC_DEVICE_TYPE_HS200_1V8 | MMC_DEVICE_TYPE_HS400_1V8;
    cfg.mmc_strobe = true;
    scoped_host s(cfg, "fake_hs400es");
    ASSERT_EQ(NO_ERROR, s.err, "");
    EXPECT_EQ(SDMMC_TIMING_MMC_HS400ES, s.h.last_ios().timing, "");
    EXPECT_EQ(200000000u, s.h.last_ios().clock_hz, "");
    EXPECT_EQ(SDMMC_SIGNAL_1V8, s.h.last_ios().vsig, "");
    EXPECT_EQ(0u, s.h.tuning_count(), "enhanced strobe needs no tuning");
    EXPECT_EQ(MMC_HS_TIMING_HS400, s.h.ext_csd(EXT_CSD_HS_TIMING), "");
    EXPECT_EQ(MMC_BUS_WIDTH_8_DDR | MMC_BUS_WIDTH_ENHANCED_STROBE, s.h.ext_csd(EXT_CSD_BUS_WIDTH), "");
    EXPECT_EQ(1u, s.h.power_cycles(), "");
    END_TEST;
}

bool test_mmc_hs400(void) {
    BEGIN_TEST;
    fake_host::config cfg;
    cfg.card = fake_host::model::mmc;
    cfg.caps_flags = CAP_4BIT | CAP_8BIT | CAP_MMC_HS | CAP_HS200 | CAP_HS400 | CAP_HS400ES |
                     CAP_1V8_SIGNALING | CAP_NO_SD;
    cfg.f_max_hz = 200000000;
    cfg.mmc_device_type |= MMC_DEVICE_TYPE_HS200_1V8 | MMC_DEVICE_TYPE_HS400_1V8;
    cfg.mmc_strobe = false;
    scoped_host s(cfg, "fake_hs400");
    ASSERT_EQ(NO_ERROR, s.err, "");
    EXPECT_EQ(SDMMC_TIMING_MMC_HS400, s.h.last_ios().timing, "");
    EXPECT_EQ(1u, s.h.tuning_count(), "tuned at hs200 on the way");
    EXPECT_EQ(MMC_HS_TIMING_HS400, s.h.ext_csd(EXT_CSD_HS_TIMING), "");
    EXPECT_EQ(MMC_BUS_WIDTH_8_DDR, s.h.ext_csd(EXT_CSD_BUS_WIDTH), "");
    END_TEST;
}

bool test_request_chunking(void) {
    BEGIN_TEST;
    fake_host::config cfg;
    cfg.max_request_bytes = 4096;
    cfg.caps_flags = CAP_4BIT | CAP_SD_HS;  // no auto stop: core sends cmd23 itself
    scoped_host s(cfg, "fake_chunk");
    ASSERT_EQ(NO_ERROR, s.err, "");

    bdev_t *dev = bio_open("fake_chunk");
    ASSERT_NONNULL(dev, "");
    const size_t len = 64 * 1024;
    uint8_t *buf = static_cast<uint8_t *>(malloc(len));
    ASSERT_NONNULL(buf, "");

    const uint32_t reads_before = s.h.cmd_count(CMD18_READ_MULTIPLE_BLOCK);
    const uint32_t sbc_before = s.h.cmd_count(CMD23_SET_BLOCK_COUNT);
    EXPECT_EQ((ssize_t)len, bio_read(dev, buf, 0, len), "");
    EXPECT_EQ(16u, s.h.cmd_count(CMD18_READ_MULTIPLE_BLOCK) - reads_before, "");
    EXPECT_EQ(16u, s.h.cmd_count(CMD23_SET_BLOCK_COUNT) - sbc_before, "");
    EXPECT_EQ(8u, s.h.max_blocks_seen(), "");
    EXPECT_EQ(stop_mode::none, s.h.last_stop(), "");
    EXPECT_TRUE(buffer_is_pattern(buf, len, 0, 0), "");

    free(buf);
    bio_close(dev);
    END_TEST;
}

bool test_open_ended_stop(void) {
    BEGIN_TEST;
    fake_host::config cfg;
    cfg.caps_flags = CAP_4BIT | CAP_SD_HS;
    cfg.sd_cmd23 = false;  // neither side can count blocks: cmd12 ends the transfer
    scoped_host s(cfg, "fake_stop");
    ASSERT_EQ(NO_ERROR, s.err, "");

    bdev_t *dev = bio_open("fake_stop");
    ASSERT_NONNULL(dev, "");
    uint8_t *buf = static_cast<uint8_t *>(malloc(2048));
    ASSERT_NONNULL(buf, "");
    const uint32_t stops_before = s.h.cmd_count(CMD12_STOP_TRANSMISSION);
    EXPECT_EQ(2048, bio_read_block(dev, buf, 0, 4), "");
    EXPECT_EQ(1u, s.h.cmd_count(CMD12_STOP_TRANSMISSION) - stops_before, "");
    EXPECT_EQ(0u, s.h.cmd_count(CMD23_SET_BLOCK_COUNT), "");
    free(buf);
    bio_close(dev);
    END_TEST;
}

bool test_write_error(void) {
    BEGIN_TEST;
    fake_host::config cfg;
    cfg.write_protect = true;
    scoped_host s(cfg, "fake_wp");
    ASSERT_EQ(NO_ERROR, s.err, "");

    bdev_t *dev = bio_open("fake_wp");
    ASSERT_NONNULL(dev, "");
    uint8_t *buf = static_cast<uint8_t *>(malloc(512));
    ASSERT_NONNULL(buf, "");
    memset(buf, 0, 512);
    EXPECT_EQ(ERR_IO, bio_write_block(dev, buf, 0, 1), "card status error reaches bio");
    EXPECT_EQ(ERR_IO, bio_write_block(dev, buf, 0, 1), "and the next one too");
    EXPECT_EQ(512, bio_read_block(dev, buf, 0, 1), "reads still work");
    free(buf);
    bio_close(dev);
    END_TEST;
}

bool test_rescan_stays_at_1v8(void) {
    BEGIN_TEST;
    fake_host::config cfg;
    cfg.caps_flags |= CAP_1V8_SIGNALING | CAP_SDR104 | CAP_NO_POWER_CYCLE;
    cfg.f_max_hz = 208000000;
    cfg.sd_s18a = true;
    cfg.sd_uhs_support = 1u << SD_ACCESS_SDR104;
    cfg.no_power_cycle = true;
    scoped_host s(cfg, "fake_stay18");
    ASSERT_EQ(NO_ERROR, s.err, "");
    EXPECT_EQ(SDMMC_TIMING_UHS_SDR104, s.h.last_ios().timing, "");

    // the slot cannot drop VDD, so the card is still at 1.8V: it is met there
    card *c = card_by_name("fake_stay18");
    ASSERT_NONNULL(c, "");
    EXPECT_EQ(NO_ERROR, c->probe(), "");
    EXPECT_EQ(1u, s.h.cmd_count(CMD11_VOLTAGE_SWITCH), "no second switch");
    EXPECT_EQ(SDMMC_SIGNAL_1V8, s.h.last_ios().vsig, "");
    EXPECT_EQ(SDMMC_TIMING_UHS_SDR104, s.h.last_ios().timing, "back at sdr104");
    EXPECT_EQ(2u, s.h.tuning_count(), "");
    END_TEST;
}

bool test_rescan(void) {
    BEGIN_TEST;
    fake_host::config cfg;
    scoped_host s(cfg, "fake_rescan");
    ASSERT_EQ(NO_ERROR, s.err, "");
    card *c = card_by_name("fake_rescan");
    ASSERT_NONNULL(c, "");
    EXPECT_EQ(NO_ERROR, c->probe(), "");
    EXPECT_EQ(2u, s.h.power_cycles(), "");
    bdev_t *dev = bio_open("fake_rescan");
    ASSERT_NONNULL(dev, "republished");

    // a handle kept over a rescan stops working but stays valid until it is closed
    uint8_t *buf = static_cast<uint8_t *>(malloc(512));
    ASSERT_NONNULL(buf, "");
    EXPECT_EQ(512, bio_read_block(dev, buf, 1, 1), "");
    EXPECT_EQ(NO_ERROR, c->probe(), "");
    EXPECT_EQ(ERR_NOT_FOUND, bio_read_block(dev, buf, 1, 1), "old handle");
    EXPECT_EQ(ERR_NOT_FOUND, bio_write_block(dev, buf, 1, 1), "old handle");
    bdev_t *dev2 = bio_open("fake_rescan");
    ASSERT_NONNULL(dev2, "");
    EXPECT_NE((uintptr_t)dev, (uintptr_t)dev2, "");
    bio_close(dev);
    EXPECT_EQ(512, bio_read_block(dev2, buf, 1, 1), "new handle");
    EXPECT_TRUE(buffer_is_pattern(buf, 512, 0, 512), "");
    free(buf);
    bio_close(dev2);
    END_TEST;
}

// A transfer that breaks off leaves the card outside of the transfer state. The core stops
// it and tries once more; a second failure is reported, and the card is usable either way.
bool broken_transfer(const char *name, uint32_t caps_flags, bool cmd23, bool write) {
    BEGIN_TEST;
    fake_host::config cfg;
    cfg.caps_flags |= caps_flags;
    cfg.sd_cmd23 = cmd23;
    scoped_host s(cfg, name);
    ASSERT_EQ(NO_ERROR, s.err, "");
    bdev_t *dev = bio_open(name);
    ASSERT_NONNULL(dev, "");
    uint8_t *buf = static_cast<uint8_t *>(malloc(2048));
    ASSERT_NONNULL(buf, "");
    for (size_t i = 0; i < 2048; i++) {
        buf[i] = fake_host::pattern_byte(0, i);
    }

    auto rw = [&]() {
        return write ? bio_write_block(dev, buf, 0, 4) : bio_read_block(dev, buf, 0, 4);
    };
    s.h.break_transfers(1);
    EXPECT_EQ(2048, rw(), "recovered");
    EXPECT_TRUE(buffer_is_pattern(buf, 2048, 0, 0), "");
    s.h.break_transfers(2);
    EXPECT_EQ(ERR_CRC_FAIL, rw(), "reported");
    EXPECT_EQ(2048, rw(), "usable again");
    free(buf);
    bio_close(dev);
    END_TEST;
}

bool test_broken_transfers(void) {
    BEGIN_TEST;
    for (int i = 0; i < 2; i++) {
        const bool write = i;
        EXPECT_TRUE(broken_transfer("fake_brk23", CAP_AUTO_CMD23, true, write), "auto cmd23");
        EXPECT_TRUE(broken_transfer("fake_brkm23", 0, true, write), "cmd23 from the core");
        EXPECT_TRUE(broken_transfer("fake_brkm12", 0, false, write), "cmd12 from the core");
    }
    END_TEST;
}

// 'bio remove' takes the device away from under the card.
bool test_rescan_after_bio_remove(void) {
    BEGIN_TEST;
    fake_host::config cfg;
    scoped_host s(cfg, "fake_remove");
    ASSERT_EQ(NO_ERROR, s.err, "");
    card *c = card_by_name("fake_remove");
    ASSERT_NONNULL(c, "");
    for (int i = 0; i < 2; i++) {
        bdev_t *held = i ? bio_open("fake_remove") : nullptr;
        bdev_t *dev = bio_open("fake_remove");
        ASSERT_NONNULL(dev, "");
        bio_unregister_device(dev);
        bio_close(dev);
        EXPECT_EQ(NO_ERROR, c->probe(), "");
        if (held) {
            uint8_t b[16];
            EXPECT_EQ(ERR_NOT_FOUND, bio_read(held, b, 0, sizeof(b)), "");
            bio_close(held);
        }
    }
    bdev_t *dev = bio_open("fake_remove");
    EXPECT_NONNULL(dev, "published again");
    if (dev) {
        bio_close(dev);
    }
    END_TEST;
}

// With no status to be had the card may still be waiting for data: do not send it a command.
bool test_no_retry_without_status(void) {
    BEGIN_TEST;
    fake_host::config cfg;
    scoped_host s(cfg, "fake_nostat");
    ASSERT_EQ(NO_ERROR, s.err, "");
    uint8_t *buf = static_cast<uint8_t *>(calloc(2, 512));
    ASSERT_NONNULL(buf, "");
    bdev_t *dev = bio_open("fake_nostat");
    ASSERT_NONNULL(dev, "");
    s.h.break_transfers(1);
    s.h.drop_command(CMD13_SEND_STATUS, 3);
    EXPECT_EQ(ERR_CRC_FAIL, bio_write_block(dev, buf, 0, 2), "the first error");
    EXPECT_EQ(1u, s.h.cmd_count(CMD25_WRITE_MULTIPLE_BLOCK), "");
    bio_close(dev);
    free(buf);
    END_TEST;
}

bool test_slow_ready(void) {
    BEGIN_TEST;
    fake_host::config cfg;
    cfg.slow_ready = true;
    for (int i = 0; i < 2; i++) {
        if (i) {
            cfg.card = fake_host::model::mmc;
            cfg.caps_flags |= CAP_NO_SD;
        }
        scoped_host s(cfg, "fake_slow");
        ASSERT_EQ(NO_ERROR, s.err, "");
        uint8_t *buf = static_cast<uint8_t *>(calloc(1, 512));
        ASSERT_NONNULL(buf, "");
        bdev_t *dev = bio_open("fake_slow");
        ASSERT_NONNULL(dev, "");
        EXPECT_EQ(512, bio_write_block(dev, buf, 0, 1), "");
        EXPECT_EQ(1u, s.h.cmd_count(CMD24_WRITE_BLOCK), "");
        bio_close(dev);
        free(buf);
    }
    END_TEST;
}

bool test_refused_cards(void) {
    BEGIN_TEST;
    {
        fake_host::config cfg;
        cfg.card = fake_host::model::sd_v1;
        cfg.sdsc_huge_csd = true;
        scoped_host s(cfg, "fake_huge");
        EXPECT_EQ(ERR_NOT_FOUND, s.err, "more than byte addresses reach");
        EXPECT_NULL(bio_open("fake_huge"), "");
    }
    {
        fake_host::config cfg;
        cfg.card = fake_host::model::mmc;
        cfg.mmc_native_4k = true;
        scoped_host s(cfg, "fake_4k");
        EXPECT_EQ(ERR_NOT_FOUND, s.err, "native 4KB sectors");
        EXPECT_NULL(bio_open("fake_4k"), "");
    }
    END_TEST;
}

// However a multi block transfer is stopped, a refused write is reported and a read of the
// last sectors is not mistaken for one past the end.
bool stop_status(const char *name, uint32_t caps_flags, bool cmd23) {
    BEGIN_TEST;
    fake_host::config cfg;
    cfg.caps_flags |= caps_flags;
    cfg.sd_cmd23 = cmd23;
    cfg.write_protect = true;
    scoped_host s(cfg, name);
    ASSERT_EQ(NO_ERROR, s.err, "");
    bdev_t *dev = bio_open(name);
    ASSERT_NONNULL(dev, "");
    uint8_t *buf = static_cast<uint8_t *>(calloc(1, 2048));
    ASSERT_NONNULL(buf, "");
    EXPECT_EQ(ERR_IO, bio_write_block(dev, buf, 0, 4), "refused write");
    EXPECT_EQ(2048, bio_read_block(dev, buf, dev->block_count - 4, 4), "last sectors");
    EXPECT_TRUE(buffer_is_pattern(buf, 2048, 0, (uint64_t)(dev->block_count - 4) * 512), "");
    free(buf);
    bio_close(dev);
    END_TEST;
}

bool test_stop_status(void) {
    BEGIN_TEST;
    EXPECT_TRUE(stop_status("fake_st23", CAP_AUTO_CMD23, true), "auto cmd23");
    EXPECT_TRUE(stop_status("fake_stm23", 0, true), "cmd23 from the core");
    EXPECT_TRUE(stop_status("fake_stm12", 0, false), "cmd12 from the core");
    END_TEST;
}

// A refused partition switch must not let the access through to the partition before it.
bool test_mmc_part_switch_refused(void) {
    BEGIN_TEST;
    fake_host::config cfg;
    cfg.card = fake_host::model::mmc;
    cfg.caps_flags = CAP_4BIT | CAP_MMC_HS | CAP_NO_SD;
    cfg.reject_part_switch = true;
    scoped_host s(cfg, "fake_rej");
    ASSERT_EQ(NO_ERROR, s.err, "");
    ASSERT_TRUE(s.h.ok(), "");
    bdev_t *dev = bio_open("fake_rejboot0");
    ASSERT_NONNULL(dev, "");
    uint8_t *buf = static_cast<uint8_t *>(malloc(512));
    ASSERT_NONNULL(buf, "");
    memset(buf, 0xee, 512);
    EXPECT_EQ(ERR_NOT_SUPPORTED, bio_write_block(dev, buf, 0, 1), "");
    EXPECT_TRUE(buffer_is_pattern(s.h.store(), 512, 0, 0), "user area untouched");
    free(buf);
    bio_close(dev);
    END_TEST;
}

bool test_mmc_tuning_fails_steps_down(void) {
    BEGIN_TEST;
    fake_host::config cfg;
    cfg.card = fake_host::model::mmc;
    cfg.caps_flags = CAP_4BIT | CAP_8BIT | CAP_MMC_HS | CAP_HS200 | CAP_1V8_SIGNALING | CAP_NO_SD;
    cfg.f_max_hz = 200000000;
    cfg.mmc_device_type |= MMC_DEVICE_TYPE_HS200_1V8;
    cfg.tuning_error = ERR_IO;
    scoped_host s(cfg, "fake_hs200bad");
    ASSERT_EQ(NO_ERROR, s.err, "");
    EXPECT_EQ(1u, s.h.tuning_count(), "");
    EXPECT_EQ(SDMMC_TIMING_MMC_HS, s.h.last_ios().timing, "");
    EXPECT_EQ(SDMMC_BUS_WIDTH_8, s.h.last_ios().width, "");
    END_TEST;
}

bool test_failed_rescan_remembers_1v8(void) {
    BEGIN_TEST;
    fake_host::config cfg;
    cfg.caps_flags |= CAP_1V8_SIGNALING | CAP_SDR104 | CAP_NO_POWER_CYCLE | CAP_NO_MMC;
    cfg.f_max_hz = 208000000;
    cfg.sd_s18a = true;
    cfg.sd_uhs_support = 1u << SD_ACCESS_SDR104;
    cfg.no_power_cycle = true;
    scoped_host s(cfg, "fake_fail18");
    ASSERT_EQ(NO_ERROR, s.err, "");
    card *c = card_by_name("fake_fail18");
    ASSERT_NONNULL(c, "");
    s.h.drop_command(CMD2_ALL_SEND_CID, 1);
    EXPECT_EQ(ERR_NOT_FOUND, c->probe(), "");
    EXPECT_EQ(NO_ERROR, c->probe(), "");
    EXPECT_EQ(SDMMC_TIMING_UHS_SDR104, s.h.last_ios().timing, "met at 1.8V again");

    // a garbled CMD8 there is a reason to try 3.3V, not to give up
    s.h.drop_command(CMD8_SEND_IF_COND, 1, ERR_IO);
    EXPECT_EQ(NO_ERROR, c->probe(), "");
    EXPECT_EQ(SDMMC_SIGNAL_3V3, s.h.last_ios().vsig, "");
    END_TEST;
}

// Recovery that gets no status leaves the card in the data state. The next access, to another
// partition, has to get it out of there.
bool test_mmc_part_switch_after_failed_recovery(void) {
    BEGIN_TEST;
    fake_host::config cfg;
    cfg.card = fake_host::model::mmc;
    scoped_host s(cfg, "fake_lost");
    ASSERT_EQ(NO_ERROR, s.err, "");
    bdev_t *dev = bio_open("fake_lost");
    bdev_t *boot0 = bio_open("fake_lostboot0");
    uint8_t *buf = static_cast<uint8_t *>(malloc(2048));
    EXPECT_TRUE(dev && boot0 && buf, "");
    if (dev && boot0 && buf) {
        s.h.break_transfers(1);
        s.h.drop_command(CMD13_SEND_STATUS, 3);
        EXPECT_GT(0, bio_read_block(dev, buf, 0, 4), "no status, no retry");
        EXPECT_EQ(512, bio_read_block(boot0, buf, 0, 1), "");
        EXPECT_EQ(2048, bio_read_block(dev, buf, 0, 4), "");
    }
    free(buf);
    if (boot0) {
        bio_close(boot0);
    }
    if (dev) {
        bio_close(dev);
    }
    END_TEST;
}

// A byte addressed MMC card of exactly 2 GB: the largest the CSD can describe.
bool test_mmc_2gb(void) {
    BEGIN_TEST;
    fake_host::config cfg;
    cfg.card = fake_host::model::mmc;
    cfg.mmc_2gb = true;
    scoped_host s(cfg, "fake_2gb");
    ASSERT_EQ(NO_ERROR, s.err, "");
    bdev_t *dev = bio_open("fake_2gb");
    ASSERT_NONNULL(dev, "");
    EXPECT_EQ(2ll * 1024 * 1024 * 1024, dev->total_size, "");
    bio_close(dev);
    END_TEST;
}

} // namespace

BEGIN_TEST_CASE(sdmmc_tests)
RUN_TEST(test_no_card)
RUN_TEST(test_sd_v1)
RUN_TEST(test_sd_v2_hs)
RUN_TEST(test_sd_uhs_sdr104)
RUN_TEST(test_sd_uhs_clock_clamp)
RUN_TEST(test_sd_voltage_switch_fails)
RUN_TEST(test_sd_tuning_fails_steps_down)
RUN_TEST(test_mmc_hs_8bit_boot)
RUN_TEST(test_mmc_hs200)
RUN_TEST(test_mmc_hs400es)
RUN_TEST(test_mmc_hs400)
RUN_TEST(test_request_chunking)
RUN_TEST(test_open_ended_stop)
RUN_TEST(test_write_error)
RUN_TEST(test_rescan_stays_at_1v8)
RUN_TEST(test_rescan)
RUN_TEST(test_broken_transfers)
RUN_TEST(test_stop_status)
RUN_TEST(test_rescan_after_bio_remove)
RUN_TEST(test_no_retry_without_status)
RUN_TEST(test_slow_ready)
RUN_TEST(test_refused_cards)
RUN_TEST(test_mmc_part_switch_refused)
RUN_TEST(test_mmc_tuning_fails_steps_down)
RUN_TEST(test_failed_rescan_remembers_1v8)
RUN_TEST(test_mmc_part_switch_after_failed_recovery)
RUN_TEST(test_mmc_2gb)
END_TEST_CASE(sdmmc_tests)
