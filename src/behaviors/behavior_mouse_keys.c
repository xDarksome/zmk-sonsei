/*
 * SPDX-License-Identifier: MIT
 */

/*
 * Mouse keys modelled on Dygma's MouseKeys plugin: the pointer moves at a
 * constant speed, two held directions move along the diagonal at the same
 * speed (each axis x99/140), Shift is read on every movement rather than on
 * key press, and scrolling steps at once on press, then every period.
 */

#define DT_DRV_COMPAT dygma_behavior_mouse_keys

#include <zephyr/device.h>
#include <zephyr/input/input.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <drivers/behavior.h>

#include <dt-bindings/sonsei/mouse_keys.h>
#include <dt-bindings/zmk/modifiers.h>
#include <zmk/behavior.h>
#include <zmk/hid.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

enum { DIR_UP, DIR_DOWN, DIR_LEFT, DIR_RIGHT, DIRS };

struct mouse_keys_config {
    uint16_t tick_ms;
    uint16_t speed[2];
    uint16_t shift_percent[2];
    uint16_t wheel_period_ms;
    uint16_t wheel_steps[2];
};

struct mouse_keys_data {
    const struct device *dev;
    struct k_work_delayable work;
    /* Held keys, by direction and by alt. */
    uint8_t move_held[DIRS][2];
    uint8_t wheel_held[DIRS][2];
    /* The scroll key in effect: the last one pressed that is still held. */
    int8_t wheel_dir;
    bool wheel_alt;
    float rem_x, rem_y;
    int32_t wheel_rem;
    int64_t next_move, next_wheel;
};

struct rel_event {
    uint16_t code;
    int32_t value;
};

static int param_dir(uint32_t param) {
    for (int dir = 0; dir < DIRS; dir++) {
        if (param & BIT(dir)) {
            return dir;
        }
    }
    return -1;
}

static bool held(const uint8_t counts[2]) { return counts[0] || counts[1]; }

static bool moving(const struct mouse_keys_data *data) {
    for (int dir = 0; dir < DIRS; dir++) {
        if (held(data->move_held[dir])) {
            return true;
        }
    }
    return false;
}

static bool moving_alt(const struct mouse_keys_data *data) {
    for (int dir = 0; dir < DIRS; dir++) {
        if (data->move_held[dir][1]) {
            return true;
        }
    }
    return false;
}

static uint16_t percent(const struct mouse_keys_config *cfg, bool alt) {
    bool shift = zmk_hid_get_explicit_mods() & (MOD_LSFT | MOD_RSFT);
    return shift ? cfg->shift_percent[alt] : 100;
}

static void schedule(struct mouse_keys_data *data, int64_t now) {
    bool move = moving(data);
    bool wheel = data->wheel_dir >= 0;

    if (!move && !wheel) {
        k_work_cancel_delayable(&data->work);
        return;
    }

    int64_t next = INT64_MAX;
    if (move) {
        next = data->next_move;
    }
    if (wheel) {
        next = MIN(next, data->next_wheel);
    }
    k_work_reschedule(&data->work, K_MSEC(MAX(next - now, 0)));
}

static void mouse_keys_work(struct k_work *work) {
    struct k_work_delayable *dwork = k_work_delayable_from_work(work);
    struct mouse_keys_data *data = CONTAINER_OF(dwork, struct mouse_keys_data, work);
    const struct device *dev = data->dev;
    const struct mouse_keys_config *cfg = dev->config;
    int64_t now = k_uptime_get();
    struct rel_event events[4];
    int count = 0;

    if (moving(data) && now >= data->next_move) {
        bool alt = moving_alt(data);
        int dx = held(data->move_held[DIR_RIGHT]) - held(data->move_held[DIR_LEFT]);
        int dy = held(data->move_held[DIR_DOWN]) - held(data->move_held[DIR_UP]);
        float step = (float)cfg->speed[alt] * percent(cfg, alt) / 100 * cfg->tick_ms / 1000;

        if (dx && dy) {
            step = step * 99 / 140;
        }

        data->rem_x += dx * step;
        data->rem_y += dy * step;
        int32_t px = (int32_t)data->rem_x;
        int32_t py = (int32_t)data->rem_y;
        data->rem_x -= px;
        data->rem_y -= py;

        if (px) {
            events[count++] = (struct rel_event){INPUT_REL_X, px};
        }
        if (py) {
            events[count++] = (struct rel_event){INPUT_REL_Y, py};
        }

        data->next_move += cfg->tick_ms;
        if (data->next_move <= now) {
            data->next_move = now + cfg->tick_ms;
        }
    }

    if (data->wheel_dir >= 0 && now >= data->next_wheel) {
        bool alt = data->wheel_alt;
        int32_t amount = cfg->wheel_steps[alt] * percent(cfg, alt) + data->wheel_rem;
        int32_t steps = amount / 100;

        data->wheel_rem = amount - steps * 100;
        data->next_wheel = now + cfg->wheel_period_ms;

        if (steps) {
            switch (data->wheel_dir) {
            case DIR_UP:
                events[count++] = (struct rel_event){INPUT_REL_WHEEL, steps};
                break;
            case DIR_DOWN:
                events[count++] = (struct rel_event){INPUT_REL_WHEEL, -steps};
                break;
            case DIR_LEFT:
                events[count++] = (struct rel_event){INPUT_REL_HWHEEL, -steps};
                break;
            case DIR_RIGHT:
                events[count++] = (struct rel_event){INPUT_REL_HWHEEL, steps};
                break;
            }
        }
    }

    for (int i = 0; i < count; i++) {
        input_report_rel(dev, events[i].code, CLAMP(events[i].value, INT16_MIN, INT16_MAX),
                         i == count - 1, K_NO_WAIT);
    }

    schedule(data, now);
}

static int on_pressed(struct zmk_behavior_binding *binding,
                      struct zmk_behavior_binding_event event) {
    const struct device *dev = zmk_behavior_get_binding(binding->behavior_dev);
    const struct mouse_keys_config *cfg = dev->config;
    struct mouse_keys_data *data = dev->data;
    int dir = param_dir(binding->param1);
    bool alt = binding->param1 & MK_ALT;
    int64_t now = k_uptime_get();

    if (dir < 0) {
        return -EINVAL;
    }

    if (binding->param1 & MK_WHEEL) {
        data->wheel_held[dir][alt]++;
        data->wheel_dir = dir;
        data->wheel_alt = alt;
        data->wheel_rem = 0;
        data->next_wheel = now;
    } else {
        if (!moving(data)) {
            data->rem_x = 0;
            data->rem_y = 0;
            data->next_move = now + cfg->tick_ms;
        }
        data->move_held[dir][alt]++;
    }

    schedule(data, now);
    return ZMK_BEHAVIOR_OPAQUE;
}

static int on_released(struct zmk_behavior_binding *binding,
                       struct zmk_behavior_binding_event event) {
    const struct device *dev = zmk_behavior_get_binding(binding->behavior_dev);
    struct mouse_keys_data *data = dev->data;
    int dir = param_dir(binding->param1);
    bool alt = binding->param1 & MK_ALT;

    if (dir < 0) {
        return -EINVAL;
    }

    if (binding->param1 & MK_WHEEL) {
        if (data->wheel_held[dir][alt]) {
            data->wheel_held[dir][alt]--;
        }
        if (dir == data->wheel_dir && alt == data->wheel_alt && !data->wheel_held[dir][alt]) {
            /* Fall back to another scroll key still held, if any. */
            data->wheel_dir = -1;
            for (int d = 0; d < DIRS && data->wheel_dir < 0; d++) {
                for (int a = 0; a < 2; a++) {
                    if (data->wheel_held[d][a]) {
                        data->wheel_dir = d;
                        data->wheel_alt = a;
                        break;
                    }
                }
            }
        }
    } else if (data->move_held[dir][alt]) {
        data->move_held[dir][alt]--;
    }

    schedule(data, k_uptime_get());
    return ZMK_BEHAVIOR_OPAQUE;
}

static int mouse_keys_init(const struct device *dev) {
    struct mouse_keys_data *data = dev->data;

    data->dev = dev;
    data->wheel_dir = -1;
    k_work_init_delayable(&data->work, mouse_keys_work);
    return 0;
}

static const struct behavior_driver_api mouse_keys_api = {
    .binding_pressed = on_pressed,
    .binding_released = on_released,
};

#define MOUSE_KEYS_INST(n)                                                                         \
    static struct mouse_keys_data mouse_keys_data_##n;                                             \
    static const struct mouse_keys_config mouse_keys_config_##n = {                                \
        .tick_ms = DT_INST_PROP(n, tick_ms),                                                       \
        .speed = {DT_INST_PROP(n, speed), DT_INST_PROP_OR(n, speed_alt, DT_INST_PROP(n, speed))},  \
        .shift_percent = {DT_INST_PROP(n, shift_percent),                                          \
                          DT_INST_PROP_OR(n, shift_percent_alt, DT_INST_PROP(n, shift_percent))},  \
        .wheel_period_ms = DT_INST_PROP(n, wheel_period_ms),                                       \
        .wheel_steps = {DT_INST_PROP(n, wheel_steps),                                              \
                        DT_INST_PROP_OR(n, wheel_steps_alt, DT_INST_PROP(n, wheel_steps))},        \
    };                                                                                             \
    BEHAVIOR_DT_INST_DEFINE(n, mouse_keys_init, NULL, &mouse_keys_data_##n,                        \
                            &mouse_keys_config_##n, POST_KERNEL,                                   \
                            CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &mouse_keys_api);

DT_INST_FOREACH_STATUS_OKAY(MOUSE_KEYS_INST)
