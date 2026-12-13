/*
 * SPDX-License-Identifier: MIT
 */

/*
 * A hold binding that is on from the moment the key is pressed, and a tap
 * binding that fires on release only if the key was pressed alone: no other
 * key was down when it was pressed, none was pressed while it was down, and
 * it was released within the tapping term. Unlike a hold-tap, keys held
 * before it count, and the hold acts at once (for example a mouse speed key
 * that also switches mode on a lone tap).
 */

#define DT_DRV_COMPAT dygma_behavior_tap_if_alone

#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>
#include <drivers/behavior.h>

#include <zmk/behavior.h>
#include <zmk/event_manager.h>
#include <zmk/events/position_state_changed.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#define MAX_POSITIONS 256
#define MAX_ACTIVE 4

struct tap_if_alone_config {
    const char *hold_behavior_dev;
    const char *tap_behavior_dev;
    uint16_t tapping_term_ms;
};

/* A key of this behavior that is down. */
struct active_key {
    bool used;
    uint32_t position;
    int64_t timestamp;
    bool alone;
};

/* Keys down, as the position events saw them. */
static ATOMIC_DEFINE(pressed, MAX_POSITIONS);
static struct active_key active[MAX_ACTIVE];

static bool other_key_down(uint32_t position) {
    for (int i = 0; i < MAX_POSITIONS; i++) {
        if (i != position && atomic_test_bit(pressed, i)) {
            return true;
        }
    }
    return false;
}

static struct active_key *find(uint32_t position) {
    for (int i = 0; i < MAX_ACTIVE; i++) {
        if (active[i].used && active[i].position == position) {
            return &active[i];
        }
    }
    return NULL;
}

static int position_listener(const zmk_event_t *eh) {
    const struct zmk_position_state_changed *ev = as_zmk_position_state_changed(eh);

    if (!ev || ev->position >= MAX_POSITIONS) {
        return ZMK_EV_EVENT_BUBBLE;
    }

    if (ev->state) {
        atomic_set_bit(pressed, ev->position);
        for (int i = 0; i < MAX_ACTIVE; i++) {
            if (active[i].used && active[i].position != ev->position) {
                active[i].alone = false;
            }
        }
    } else {
        atomic_clear_bit(pressed, ev->position);
    }
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(behavior_tap_if_alone, position_listener);
ZMK_SUBSCRIPTION(behavior_tap_if_alone, zmk_position_state_changed);

static int on_pressed(struct zmk_behavior_binding *binding,
                      struct zmk_behavior_binding_event event) {
    const struct device *dev = zmk_behavior_get_binding(binding->behavior_dev);
    const struct tap_if_alone_config *cfg = dev->config;
    struct active_key *key = find(event.position);

    if (!key) {
        for (int i = 0; i < MAX_ACTIVE && !key; i++) {
            if (!active[i].used) {
                key = &active[i];
            }
        }
    }
    if (!key) {
        LOG_ERR("tap-if-alone: too many keys down");
        return -ENOMEM;
    }

    *key = (struct active_key){
        .used = true,
        .position = event.position,
        .timestamp = event.timestamp,
        .alone = !other_key_down(event.position),
    };

    struct zmk_behavior_binding hold = {.behavior_dev = cfg->hold_behavior_dev,
                                        .param1 = binding->param1};
    return zmk_behavior_invoke_binding(&hold, event, true);
}

static int on_released(struct zmk_behavior_binding *binding,
                       struct zmk_behavior_binding_event event) {
    const struct device *dev = zmk_behavior_get_binding(binding->behavior_dev);
    const struct tap_if_alone_config *cfg = dev->config;
    struct active_key *key = find(event.position);
    bool tap = key && key->alone && event.timestamp - key->timestamp < cfg->tapping_term_ms;

    if (key) {
        key->used = false;
    }

    struct zmk_behavior_binding hold = {.behavior_dev = cfg->hold_behavior_dev,
                                        .param1 = binding->param1};
    int ret = zmk_behavior_invoke_binding(&hold, event, false);

    if (tap) {
        struct zmk_behavior_binding tap_binding = {.behavior_dev = cfg->tap_behavior_dev,
                                                   .param1 = binding->param2};
        zmk_behavior_invoke_binding(&tap_binding, event, true);
        ret = zmk_behavior_invoke_binding(&tap_binding, event, false);
    }
    return ret;
}

static const struct behavior_driver_api tap_if_alone_api = {
    .binding_pressed = on_pressed,
    .binding_released = on_released,
};

#define TAP_IF_ALONE_INST(n)                                                                       \
    static const struct tap_if_alone_config tap_if_alone_config_##n = {                            \
        .hold_behavior_dev = DEVICE_DT_NAME(DT_INST_PHANDLE_BY_IDX(n, bindings, 0)),               \
        .tap_behavior_dev = DEVICE_DT_NAME(DT_INST_PHANDLE_BY_IDX(n, bindings, 1)),                \
        .tapping_term_ms = DT_INST_PROP(n, tapping_term_ms),                                       \
    };                                                                                             \
    BEHAVIOR_DT_INST_DEFINE(n, NULL, NULL, NULL, &tap_if_alone_config_##n, POST_KERNEL,            \
                            CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &tap_if_alone_api);

DT_INST_FOREACH_STATUS_OKAY(TAP_IF_ALONE_INST)
