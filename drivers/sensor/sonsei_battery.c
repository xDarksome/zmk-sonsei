/*
 * The Sonsei's battery level, which the keyscanner measures and reports in
 * BATTERY_LEVEL packets (percent in the first data byte), as a
 * state-of-charge sensor for ZMK. Fetching fails until the first report.
 *
 * SPDX-License-Identifier: MIT
 */

#define DT_DRV_COMPAT dygma_sonsei_battery

#include <errno.h>

#include <zephyr/device.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/sys/atomic.h>

#include "../sonsei.h"

static atomic_t level = ATOMIC_INIT(-1);

void sonsei_battery_level_set(uint8_t percent) { atomic_set(&level, MIN(percent, 100)); }

static int sonsei_battery_fetch(const struct device *dev, enum sensor_channel chan) {
    if (chan != SENSOR_CHAN_ALL && chan != SENSOR_CHAN_GAUGE_STATE_OF_CHARGE) {
        return -ENOTSUP;
    }
    return atomic_get(&level) < 0 ? -EAGAIN : 0;
}

static int sonsei_battery_get(const struct device *dev, enum sensor_channel chan,
                              struct sensor_value *val) {
    if (chan != SENSOR_CHAN_GAUGE_STATE_OF_CHARGE) {
        return -ENOTSUP;
    }
    atomic_val_t now = atomic_get(&level);
    if (now < 0) {
        return -EAGAIN;
    }
    val->val1 = now;
    val->val2 = 0;
    return 0;
}

static const struct sensor_driver_api sonsei_battery_api = {
    .sample_fetch = sonsei_battery_fetch,
    .channel_get = sonsei_battery_get,
};

DEVICE_DT_INST_DEFINE(0, NULL, NULL, NULL, NULL, POST_KERNEL, CONFIG_SENSOR_INIT_PRIORITY,
                      &sonsei_battery_api);
