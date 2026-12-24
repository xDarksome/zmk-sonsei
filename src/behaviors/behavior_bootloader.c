/*
 * A key that restarts the Sonsei into Dygma's bootloader, ready for
 * flash.py or Bazecor. With the 1200-baud touch turned off, it is the only
 * way into the bootloader from ZMK, so firmware can't be written without
 * someone at the keyboard.
 *
 * SPDX-License-Identifier: MIT
 */

#define DT_DRV_COMPAT dygma_behavior_bootloader

#include <zephyr/device.h>
#include <drivers/behavior.h>

#include <zmk/behavior.h>

#include "../../drivers/sonsei.h"

static int on_pressed(struct zmk_behavior_binding *binding,
                      struct zmk_behavior_binding_event event) {
    return sonsei_enter_bootloader();
}

static int on_released(struct zmk_behavior_binding *binding,
                       struct zmk_behavior_binding_event event) {
    return ZMK_BEHAVIOR_OPAQUE;
}

static const struct behavior_driver_api bootloader_api = {
    .binding_pressed = on_pressed,
    .binding_released = on_released,
};

#define BOOTLOADER_INST(n)                                                                         \
    BEHAVIOR_DT_INST_DEFINE(n, NULL, NULL, NULL, NULL, POST_KERNEL,                                \
                            CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &bootloader_api);

DT_INST_FOREACH_STATUS_OKAY(BOOTLOADER_INST)
