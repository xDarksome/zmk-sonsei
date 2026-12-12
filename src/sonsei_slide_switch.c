/*
 * The Sonsei's slide switch chooses the output: USB or Bluetooth. Its order
 * is USB | off | Bluetooth, and "off" cuts power even with the cable in, so
 * every move between USB and Bluetooth restarts the keyboard: the position
 * at start decides.
 *
 * Bluetooth position: ZMK's preferred output is Bluetooth (USB when no host
 * is connected over Bluetooth). USB position: the preferred output is USB.
 * Bluetooth stays on in the USB position, so a paired host may stay
 * connected without getting reports: turning the stack off with
 * bt_disable() hung start-up when done in SYS_INIT, and with Bluetooth off
 * flash writes (settings, the bootloader request) fail with -ECANCELED,
 * because the flash driver schedules them around the radio.
 *
 * The preference is applied when ZMK's settings have been loaded (a
 * settings commit handler; the stored preference would otherwise win), and
 * again shortly after start as a fallback.
 *
 * SPDX-License-Identifier: MIT
 */

#define DT_DRV_COMPAT dygma_sonsei_slide_switch

#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/settings/settings.h>

#include <zmk/endpoints.h>

LOG_MODULE_REGISTER(sonsei_switch, CONFIG_ZMK_LOG_LEVEL);

#define SWITCH_NODE DT_DRV_INST(0)
#define SETTLE_MS 50
#define FIRST_APPLY_MS 300
#define SECOND_APPLY_MS 2500

static const struct gpio_dt_spec usb_pin = GPIO_DT_SPEC_GET(SWITCH_NODE, usb_gpios);
static const struct gpio_dt_spec ble_pin = GPIO_DT_SPEC_GET(SWITCH_NODE, ble_gpios);
static struct gpio_callback usb_cb;
static struct gpio_callback ble_cb;

static void apply(struct k_work *work) {
    ARG_UNUSED(work);
    int usb = gpio_pin_get_dt(&usb_pin);
    int ble = gpio_pin_get_dt(&ble_pin);

    if (usb > 0 && ble <= 0) {
        LOG_INF("slide switch: USB");
        zmk_endpoint_set_preferred_transport(ZMK_TRANSPORT_USB);
    } else if (ble > 0 && usb <= 0) {
        LOG_INF("slide switch: Bluetooth");
        zmk_endpoint_set_preferred_transport(ZMK_TRANSPORT_BLE);
    } else {
        LOG_INF("slide switch: neither position (usb %d, ble %d)", usb, ble);
    }
}

static K_WORK_DELAYABLE_DEFINE(apply_work, apply);
static K_WORK_DELAYABLE_DEFINE(apply_again_work, apply);

static void changed(const struct device *port, struct gpio_callback *cb, uint32_t pins) {
    k_work_reschedule(&apply_work, K_MSEC(SETTLE_MS));
}

/* Runs once ZMK's stored settings, the preferred output among them, are loaded. */
static int settings_loaded(void) {
    apply(NULL);
    return 0;
}

SETTINGS_STATIC_HANDLER_DEFINE(sonsei_switch, "sonsei_switch", NULL, NULL, settings_loaded, NULL);

static int watch(const struct gpio_dt_spec *pin, struct gpio_callback *cb) {
    if (!gpio_is_ready_dt(pin)) {
        return -ENODEV;
    }
    int err = gpio_pin_configure_dt(pin, GPIO_INPUT);
    if (!err) {
        err = gpio_pin_interrupt_configure_dt(pin, GPIO_INT_EDGE_BOTH);
    }
    if (!err) {
        gpio_init_callback(cb, changed, BIT(pin->pin));
        err = gpio_add_callback_dt(pin, cb);
    }
    return err;
}

static int sonsei_slide_switch_init(void) {
    int err = watch(&usb_pin, &usb_cb);
    if (!err) {
        err = watch(&ble_pin, &ble_cb);
    }
    if (err) {
        LOG_ERR("slide switch setup failed: %d", err);
        return err;
    }
    k_work_reschedule(&apply_work, K_MSEC(FIRST_APPLY_MS));
    k_work_reschedule(&apply_again_work, K_MSEC(SECOND_APPLY_MS));
    return 0;
}

SYS_INIT(sonsei_slide_switch_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);
