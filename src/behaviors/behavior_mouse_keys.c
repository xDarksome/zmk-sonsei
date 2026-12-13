/*
 * SPDX-License-Identifier: MIT
 */

/*
 * Mouse keys modelled on Dygma's MouseKeys plugin: the pointer moves at a
 * constant speed (normal, MK_ALT, or "both" when a direction is held with
 * and without MK_ALT at once, for moving and scrolling alike; the MK_SLOW
 * and MK_FAST modifier keys, held or locked, override it), two held directions move along the diagonal at the same
 * speed (each axis x99/140), the speed modifier is read on every movement
 * rather than on key press, and scrolling steps at once on press, then every
 * period.
 *
 * With CONFIG_ZMK_POINTING_SMOOTH_SCROLLING, hosts that set the HID
 * resolution multiplier (Linux, Windows) get smooth scrolling: fractions of a
 * detent every tick, at the same rate, and at least one detent per press.
 * Hosts that never set it (macOS) keep whole detents. ZMK assumes the
 * multiplier is set until told otherwise, so the host's report is watched
 * here (by wrapping zmk_pointing_resolution_multipliers_process_report).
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
#include <zmk/endpoints.h>
#include <zmk/event_manager.h>
#include <zmk/hid.h>

#if IS_ENABLED(CONFIG_ZMK_POINTING_SMOOTH_SCROLLING)
#include <zmk/pointing/resolution_multipliers.h>
#if IS_ENABLED(CONFIG_ZMK_USB)
#include <zmk/events/usb_conn_state_changed.h>
#endif
#endif

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

enum { DIR_UP, DIR_DOWN, DIR_LEFT, DIR_RIGHT, DIRS };

struct mouse_keys_config {
    uint16_t tick_ms;
    uint16_t tick_ms_usb;
    /* Normal, MK_ALT, and both for one direction. */
    uint16_t speed[3];
    uint16_t mod_percent[3];
    bool shift_mod;
    uint16_t wheel_period_ms;
    uint16_t wheel_steps[3];
    /* While MK_SLOW / MK_FAST is held or locked (not both): these instead. */
    uint16_t speed_slow, speed_fast;
    uint16_t wheel_steps_slow, wheel_steps_fast;
};

struct mouse_keys_data {
    const struct device *dev;
    struct k_work_delayable work;
    /* Held keys, by direction and by alt. */
    uint8_t move_held[DIRS][2];
    uint8_t wheel_held[DIRS][2];
    uint8_t mod_held;
    uint8_t slow_held, fast_held;
    bool slow_locked, fast_locked;
    /* The scroll key in effect: the last one pressed that is still held. */
    int8_t wheel_dir;
    bool wheel_alt;
    /* Smooth scrolling: units per detent for this press (0: whole detents), units sent. */
    uint8_t wheel_units;
    int32_t wheel_sent;
    float rem_x, rem_y, rem_wheel;
    int32_t wheel_rem;
    int64_t next_move, next_wheel;
    /* When the last movement / smooth scroll step was made. */
    int64_t last_move, last_wheel;
};

struct rel_event {
    uint16_t code;
    int32_t value;
};

#if IS_ENABLED(CONFIG_ZMK_POINTING_SMOOTH_SCROLLING)

/* Endpoints whose host has set the resolution multipliers since it connected. */
static bool host_set_multiplier[ZMK_ENDPOINT_COUNT];

void __real_zmk_pointing_resolution_multipliers_process_report(
    struct zmk_hid_mouse_resolution_feature_report_body *report,
    struct zmk_endpoint_instance endpoint);

void __wrap_zmk_pointing_resolution_multipliers_process_report(
    struct zmk_hid_mouse_resolution_feature_report_body *report,
    struct zmk_endpoint_instance endpoint) {
    host_set_multiplier[zmk_endpoint_instance_to_index(endpoint)] = true;
    __real_zmk_pointing_resolution_multipliers_process_report(report, endpoint);
}

/* Units per wheel detent on the current host, or 0 to send whole detents. */
static uint8_t wheel_units(int dir) {
    struct zmk_endpoint_instance endpoint = zmk_endpoint_get_selected();

    if (!host_set_multiplier[zmk_endpoint_instance_to_index(endpoint)]) {
        return 0;
    }

    struct zmk_pointing_resolution_multipliers m =
        zmk_pointing_resolution_multipliers_get_profile(endpoint);
    uint8_t res = (dir == DIR_UP || dir == DIR_DOWN) ? m.wheel : m.hor_wheel;

    /* ZMK's input listener only passes values through unchanged at 15. */
    return res == 15 ? 16 : 0;
}

#if IS_ENABLED(CONFIG_ZMK_USB)
static int usb_listener(const zmk_event_t *eh) {
    const struct zmk_usb_conn_state_changed *ev = as_zmk_usb_conn_state_changed(eh);

    if (ev && ev->conn_state != ZMK_USB_CONN_HID) {
        struct zmk_endpoint_instance usb = {.transport = ZMK_TRANSPORT_USB};
        host_set_multiplier[zmk_endpoint_instance_to_index(usb)] = false;
    }
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(behavior_mouse_keys, usb_listener);
ZMK_SUBSCRIPTION(behavior_mouse_keys, zmk_usb_conn_state_changed);
#endif

#else

static uint8_t wheel_units(int dir) { return 0; }

#endif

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

/* Speed tier: 2 if a direction is held with and without MK_ALT, 1 if any MK_ALT key is held. */
static int move_tier(const struct mouse_keys_data *data) {
    int tier = 0;

    for (int dir = 0; dir < DIRS; dir++) {
        if (data->move_held[dir][0] && data->move_held[dir][1]) {
            return 2;
        }
        if (data->move_held[dir][1]) {
            tier = 1;
        }
    }
    return tier;
}

static uint16_t tick_ms(const struct mouse_keys_config *cfg) {
    return zmk_endpoint_get_selected().transport == ZMK_TRANSPORT_USB ? cfg->tick_ms_usb
                                                                      : cfg->tick_ms;
}

enum speed_sel { SEL_NONE, SEL_SLOW, SEL_FAST };

/* The slow or fast modifier in effect: one of them held or locked, not both. */
static enum speed_sel speed_sel(const struct mouse_keys_data *data) {
    bool slow = data->slow_held || data->slow_locked;
    bool fast = data->fast_held || data->fast_locked;

    return slow == fast ? SEL_NONE : (slow ? SEL_SLOW : SEL_FAST);
}

static uint16_t percent(const struct mouse_keys_config *cfg, const struct mouse_keys_data *data,
                        int tier) {
    bool mod = data->mod_held ||
               (cfg->shift_mod && (zmk_hid_get_explicit_mods() & (MOD_LSFT | MOD_RSFT)));
    return mod ? cfg->mod_percent[tier] : 100;
}

static struct rel_event wheel_event(int dir, int32_t steps) {
    switch (dir) {
    case DIR_UP:
        return (struct rel_event){INPUT_REL_WHEEL, steps};
    case DIR_DOWN:
        return (struct rel_event){INPUT_REL_WHEEL, -steps};
    case DIR_LEFT:
        return (struct rel_event){INPUT_REL_HWHEEL, -steps};
    default:
        return (struct rel_event){INPUT_REL_HWHEEL, steps};
    }
}

/*
 * Time since the last step: what the step covers, so late work doesn't slow
 * the pointer. Capped, so a long stall doesn't make it jump.
 */
static int64_t elapsed(int64_t *last, int64_t now, uint16_t tick) {
    int64_t dt = MIN(now - *last, 4 * tick);
    *last = now;
    return dt;
}

static void report(const struct device *dev, const struct rel_event *events, int count) {
    for (int i = 0; i < count; i++) {
        input_report_rel(dev, events[i].code, CLAMP(events[i].value, INT16_MIN, INT16_MAX),
                         i == count - 1, K_NO_WAIT);
    }
}

static void start_wheel(struct mouse_keys_data *data, int dir, bool alt, int64_t now) {
    data->wheel_dir = dir;
    data->wheel_alt = alt;
    data->wheel_units = wheel_units(dir);
    data->wheel_sent = 0;
    data->wheel_rem = 0;
    data->rem_wheel = 0;
    data->next_wheel = now;
    data->last_wheel = now;
}

/* Smooth scrolling: a press scrolls at least one detent, even if let go at once. */
static void finish_wheel(const struct device *dev, struct mouse_keys_data *data) {
    if (data->wheel_units && data->wheel_sent < data->wheel_units) {
        struct rel_event ev = wheel_event(data->wheel_dir, data->wheel_units - data->wheel_sent);
        report(dev, &ev, 1);
    }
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
    uint16_t tick = tick_ms(cfg);
    struct rel_event events[3];
    int count = 0;

    if (moving(data) && now >= data->next_move) {
        int tier = move_tier(data);
        int dx = held(data->move_held[DIR_RIGHT]) - held(data->move_held[DIR_LEFT]);
        int dy = held(data->move_held[DIR_DOWN]) - held(data->move_held[DIR_UP]);
        enum speed_sel sel = speed_sel(data);
        uint16_t speed = sel == SEL_SLOW   ? cfg->speed_slow
                         : sel == SEL_FAST ? cfg->speed_fast
                                           : cfg->speed[tier];
        float step = (float)speed * percent(cfg, data, tier) / 100 *
                     elapsed(&data->last_move, now, tick) / 1000;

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

        data->next_move += tick;
        if (data->next_move <= now) {
            data->next_move = now + tick;
        }
    }

    if (data->wheel_dir >= 0 && now >= data->next_wheel) {
        const uint8_t *held = data->wheel_held[data->wheel_dir];
        int alt = held[0] && held[1] ? 2 : data->wheel_alt;
        enum speed_sel sel = speed_sel(data);
        uint16_t wheel_steps = sel == SEL_SLOW   ? cfg->wheel_steps_slow
                               : sel == SEL_FAST ? cfg->wheel_steps_fast
                                                 : cfg->wheel_steps[alt];
        int32_t steps;

        if (data->wheel_units) {
            /* Detents per second, in units, spread over ticks. */
            data->rem_wheel += (float)wheel_steps * percent(cfg, data, alt) / 100 *
                               data->wheel_units * elapsed(&data->last_wheel, now, tick) /
                               cfg->wheel_period_ms;
            steps = (int32_t)data->rem_wheel;
            data->rem_wheel -= steps;
            data->next_wheel = now + tick;
        } else {
            int32_t amount = wheel_steps * percent(cfg, data, alt) + data->wheel_rem;
            steps = amount / 100;
            data->wheel_rem = amount - steps * 100;
            data->next_wheel = now + cfg->wheel_period_ms;
        }

        if (steps) {
            data->wheel_sent += steps;
            events[count++] = wheel_event(data->wheel_dir, steps);
        }
    }

    report(dev, events, count);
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

    if (binding->param1 & (MK_SLOW | MK_FAST)) {
        bool slow = binding->param1 & MK_SLOW;

        if (binding->param1 & MK_LOCK) {
            bool *locked = slow ? &data->slow_locked : &data->fast_locked;
            *locked = !*locked;
        } else {
            (*(slow ? &data->slow_held : &data->fast_held))++;
        }
        return ZMK_BEHAVIOR_OPAQUE;
    }
    if (binding->param1 & MK_MOD) {
        data->mod_held++;
        return ZMK_BEHAVIOR_OPAQUE;
    }
    if (dir < 0) {
        return -EINVAL;
    }

    if (binding->param1 & MK_WHEEL) {
        if (data->wheel_dir >= 0) {
            finish_wheel(dev, data);
        }
        data->wheel_held[dir][alt]++;
        start_wheel(data, dir, alt, now);
    } else {
        if (!moving(data)) {
            data->rem_x = 0;
            data->rem_y = 0;
            data->last_move = now;
            data->next_move = now + tick_ms(cfg);
        }
        /* A key may move in two directions: a diagonal. */
        for (int d = 0; d < DIRS; d++) {
            if (binding->param1 & BIT(d)) {
                data->move_held[d][alt]++;
            }
        }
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
    int64_t now = k_uptime_get();

    if (binding->param1 & (MK_SLOW | MK_FAST)) {
        uint8_t *held = (binding->param1 & MK_SLOW) ? &data->slow_held : &data->fast_held;

        if (!(binding->param1 & MK_LOCK) && *held) {
            (*held)--;
        }
        return ZMK_BEHAVIOR_OPAQUE;
    }
    if (binding->param1 & MK_MOD) {
        if (data->mod_held) {
            data->mod_held--;
        }
        return ZMK_BEHAVIOR_OPAQUE;
    }
    if (dir < 0) {
        return -EINVAL;
    }

    if (binding->param1 & MK_WHEEL) {
        if (data->wheel_held[dir][alt]) {
            data->wheel_held[dir][alt]--;
        }
        if (dir == data->wheel_dir && alt == data->wheel_alt && !data->wheel_held[dir][alt]) {
            finish_wheel(dev, data);
            /* Fall back to another scroll key still held, if any. */
            data->wheel_dir = -1;
            for (int d = 0; d < DIRS && data->wheel_dir < 0; d++) {
                for (int a = 0; a < 2; a++) {
                    if (data->wheel_held[d][a]) {
                        start_wheel(data, d, a, now);
                        break;
                    }
                }
            }
        }
    } else {
        for (int d = 0; d < DIRS; d++) {
            if ((binding->param1 & BIT(d)) && data->move_held[d][alt]) {
                data->move_held[d][alt]--;
            }
        }
    }

    schedule(data, now);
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

#define SPEED_ALT(n) DT_INST_PROP_OR(n, speed_alt, DT_INST_PROP(n, speed))
#define MOD_PERCENT_ALT(n) DT_INST_PROP_OR(n, mod_percent_alt, DT_INST_PROP(n, mod_percent))
#define WHEEL_STEPS_ALT(n) DT_INST_PROP_OR(n, wheel_steps_alt, DT_INST_PROP(n, wheel_steps))

#define MOUSE_KEYS_INST(n)                                                                         \
    static struct mouse_keys_data mouse_keys_data_##n;                                             \
    static const struct mouse_keys_config mouse_keys_config_##n = {                                \
        .tick_ms = DT_INST_PROP(n, tick_ms),                                                       \
        .tick_ms_usb = DT_INST_PROP_OR(n, tick_ms_usb, DT_INST_PROP(n, tick_ms)),                  \
        .speed = {DT_INST_PROP(n, speed), SPEED_ALT(n), DT_INST_PROP_OR(n, speed_both, SPEED_ALT(n))}, \
        .mod_percent = {DT_INST_PROP(n, mod_percent), MOD_PERCENT_ALT(n),                          \
                        DT_INST_PROP_OR(n, mod_percent_both, MOD_PERCENT_ALT(n))},                 \
        .shift_mod = DT_INST_PROP(n, shift_mod),                                                   \
        .wheel_period_ms = DT_INST_PROP(n, wheel_period_ms),                                       \
        .wheel_steps = {DT_INST_PROP(n, wheel_steps), WHEEL_STEPS_ALT(n),                          \
                        DT_INST_PROP_OR(n, wheel_steps_both, WHEEL_STEPS_ALT(n))},                 \
        .speed_slow = DT_INST_PROP_OR(n, speed_slow, DT_INST_PROP(n, speed)),                      \
        .speed_fast = DT_INST_PROP_OR(n, speed_fast, DT_INST_PROP(n, speed)),                      \
        .wheel_steps_slow = DT_INST_PROP_OR(n, wheel_steps_slow, DT_INST_PROP(n, wheel_steps)),    \
        .wheel_steps_fast = DT_INST_PROP_OR(n, wheel_steps_fast, DT_INST_PROP(n, wheel_steps)),    \
    };                                                                                             \
    BEHAVIOR_DT_INST_DEFINE(n, mouse_keys_init, NULL, &mouse_keys_data_##n,                        \
                            &mouse_keys_config_##n, POST_KERNEL,                                   \
                            CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &mouse_keys_api);

DT_INST_FOREACH_STATUS_OKAY(MOUSE_KEYS_INST)
