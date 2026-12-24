/*
 * Asks Dygma's bootloader to take over at the next reset, as Dygma's
 * firmware does: a record on the bootloader settings page (0xFF000 on the
 * nRF52840), then a reset.
 *
 *   uint32_t version;           1
 *   uint32_t size;              16, the size of the record
 *   uint32_t crc;               CRC-32 (IEEE) of the record with this word 0
 *   uint32_t update_requested;  1
 *
 * Adapted from borovaka/zmk-defy-wireless (MIT), which does the same for the
 * Defy's Neuron.
 *
 * SPDX-License-Identifier: MIT
 */

#include <errno.h>
#include <string.h>

#include <soc.h>
#include <zephyr/drivers/flash.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/storage/flash_map.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/crc.h>
#include <zephyr/sys/reboot.h>

#include "../drivers/sonsei.h"

LOG_MODULE_REGISTER(sonsei_boot_request, CONFIG_ZMK_LOG_LEVEL);

#define BOOT_REQUEST_ADDRESS 0xff000u
#define BOOT_REQUEST_PAGE_SIZE 0x1000u
#define BOOT_REQUEST_VERSION 1u
#define BOOT_REQUEST_ENTER 1u


BUILD_ASSERT(IS_ENABLED(CONFIG_SOC_NRF52840));
BUILD_ASSERT(FIXED_PARTITION_OFFSET(boot_request_partition) == BOOT_REQUEST_ADDRESS);
BUILD_ASSERT(FIXED_PARTITION_SIZE(boot_request_partition) == BOOT_REQUEST_PAGE_SIZE);

/*
 * Writes the request and reads it back. Writes nothing when the page already
 * holds the request. The page is the bootloader's own; with no bootloader the
 * Sonsei just starts ZMK again.
 */
static int boot_request_write(void) {
    LOG_INF("Bootloader at 0x%08x", NRF_UICR->NRFFW[0]);

    const struct flash_area *request;
    int err = flash_area_open(FIXED_PARTITION_ID(boot_request_partition), &request);
    if (err) {
        return err;
    }

    uint32_t record[] = {sys_cpu_to_le32(BOOT_REQUEST_VERSION),
                         sys_cpu_to_le32(4 * sizeof(uint32_t)), 0,
                         sys_cpu_to_le32(BOOT_REQUEST_ENTER)};
    uint32_t readback[ARRAY_SIZE(record)];
    record[2] = sys_cpu_to_le32(crc32_ieee((uint8_t *)record, sizeof(record)));

    err = flash_area_read(request, 0, readback, sizeof(readback));
    if (err || memcmp(record, readback, sizeof(record)) == 0) {
        goto out;
    }
    err = flash_area_erase(request, 0, request->fa_size);
    if (err) {
        goto out;
    }
    err = flash_area_write(request, 0, record, sizeof(record));
    if (err) {
        goto out;
    }
    err = flash_area_read(request, 0, readback, sizeof(readback));
    if (!err && memcmp(record, readback, sizeof(record)) != 0) {
        err = -EIO;
    }

out:
    flash_area_close(request);
    return err;
}

int sonsei_enter_bootloader(void) {
    int err = boot_request_write();

    if (err) {
        LOG_ERR("Bootloader request failed: %d", err);
        return err;
    }
    sys_reboot(SYS_REBOOT_COLD);
    return 0;
}
