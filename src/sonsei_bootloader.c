/*
 * A 1200-baud touch on the Sonsei's USB serial port restarts it into Dygma's
 * bootloader (see sonsei_boot_request.c), which then waits for Bazecor or
 * flash.py.
 *
 * SPDX-License-Identifier: MIT
 */

#include <errno.h>

#include <zephyr/device.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/drivers/uart/cdc_acm.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>

#include "../drivers/sonsei.h"

LOG_MODULE_REGISTER(sonsei_bootloader, CONFIG_ZMK_LOG_LEVEL);

#define TOUCH_BAUD 1200u
#define TOUCH_DELAY_MS 250

static atomic_t pending;
static const struct device *const touch_uart = DEVICE_DT_GET(DT_NODELABEL(sonsei_boot_uart));

/* The rate must still be 1200 with DTR low a moment later: a host opening the port passes
 * through other rates on the way. */
static void enter_bootloader(struct k_work *work) {
    ARG_UNUSED(work);
    uint32_t baud;
    uint32_t dtr;
    int err = uart_line_ctrl_get(touch_uart, UART_LINE_CTRL_BAUD_RATE, &baud);
    if (!err) {
        err = uart_line_ctrl_get(touch_uart, UART_LINE_CTRL_DTR, &dtr);
    }
    if (err || baud != TOUCH_BAUD || dtr != 0) {
        atomic_clear(&pending);
        return;
    }
    if (sonsei_enter_bootloader()) {
        atomic_clear(&pending);
    }
}

static K_WORK_DELAYABLE_DEFINE(bootloader_work, enter_bootloader);

static void baud_changed(const struct device *dev, uint32_t baud) {
    ARG_UNUSED(dev);
    if (baud != TOUCH_BAUD || !atomic_cas(&pending, 0, 1)) {
        return;
    }
    if (k_work_reschedule(&bootloader_work, K_MSEC(TOUCH_DELAY_MS)) < 0) {
        atomic_clear(&pending);
    }
}

static int sonsei_bootloader_init(void) {
    if (!device_is_ready(touch_uart)) {
        return -ENODEV;
    }
    return cdc_acm_dte_rate_callback_set(touch_uart, baud_changed);
}

SYS_INIT(sonsei_bootloader_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);
