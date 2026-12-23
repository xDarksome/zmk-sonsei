/*
 * Each output (USB, every Bluetooth profile) keeps its own locked layers:
 * the modes turned on with &to or a locking &tog. Leaving an output saves
 * them; coming back to one restores them, so every host gets back the mode
 * it was in. An output used for the first time keeps the current layers.
 * Momentary layers are left alone, and "no output" saves and restores
 * nothing.
 *
 * SPDX-License-Identifier: MIT
 */

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include <zmk/endpoints.h>
#include <zmk/event_manager.h>
#include <zmk/events/endpoint_changed.h>
#include <zmk/keymap.h>

LOG_MODULE_REGISTER(sonsei_endpoint_layers, CONFIG_ZMK_LOG_LEVEL);

static zmk_keymap_layers_state_t saved[ZMK_ENDPOINT_COUNT];
static bool have_saved[ZMK_ENDPOINT_COUNT];
static int current = -1;

static void restore(zmk_keymap_layers_state_t locks) {
    zmk_keymap_layers_state_t now = zmk_keymap_layer_locks();

    /* Off first, then on, so a mode switch never shows two modes at once. */
    for (int layer = 1; layer < ZMK_KEYMAP_LAYERS_LEN; layer++) {
        if ((now & BIT(layer)) && !(locks & BIT(layer))) {
            zmk_keymap_layer_deactivate(layer, true);
        }
    }
    for (int layer = 1; layer < ZMK_KEYMAP_LAYERS_LEN; layer++) {
        if ((locks & BIT(layer)) && !(now & BIT(layer))) {
            zmk_keymap_layer_activate(layer, true);
        }
    }
}

static int endpoint_listener(const zmk_event_t *eh) {
    const struct zmk_endpoint_changed *ev = as_zmk_endpoint_changed(eh);

    if (!ev) {
        return ZMK_EV_EVENT_BUBBLE;
    }

    if (current >= 0) {
        saved[current] = zmk_keymap_layer_locks();
        have_saved[current] = true;
    }

    if (ev->endpoint.transport == ZMK_TRANSPORT_NONE) {
        current = -1;
        return ZMK_EV_EVENT_BUBBLE;
    }

    current = zmk_endpoint_instance_to_index(ev->endpoint);
    if (have_saved[current]) {
        LOG_DBG("restoring locked layers 0x%08x for endpoint %d", (uint32_t)saved[current],
                current);
        restore(saved[current]);
    }
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(sonsei_endpoint_layers, endpoint_listener);
ZMK_SUBSCRIPTION(sonsei_endpoint_layers, zmk_endpoint_changed);
