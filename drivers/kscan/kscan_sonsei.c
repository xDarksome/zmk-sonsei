/*
 * Key scanning for the Dygma Sonsei: the main chip as SPI slave of the
 * keyscanner, written from the protocol as Dygma's firmware uses it.
 *
 * Link layer: every SPI transfer (chip select low to high) carries one
 * message from the master, {len, type, data...}. The slave's answer to it is
 * clocked out during the next transfer:
 *   MASTER_DATA_SEND_START  -> answer OK, then receive a DATA message
 *   MASTER_DATA_RECV_START  -> answer with a DATA message (empty if nothing
 *                              is queued)
 *   DATA                    -> packets for us, answer OK
 *   anything else           -> answer READY, or DATA_READY when packets wait
 * Bytes clocked while the slave is not armed read 0xFF (def-char), which the
 * master takes as "busy".
 *
 * Packets: 32 bytes, {command, device, size:7 | has_more:1, crc8} and up to
 * 28 data bytes. CRC-8 polynomial 0x07, initial 0, over the header with the
 * crc byte zeroed and the data. The main chip is device 5 (NEURON_DEFY); the
 * keyscanner is device 1 (KEYSCANNER_DEFY_LEFT), or 9 in Dygma's BLE mode.
 *
 * Handshake: the main chip sends IS_ALIVE every 100 ms until the keyscanner
 * answers CONNECTED, echoes CONNECTED, asks for the keyscanner's
 * CONFIGURATION and reports the host connection. An IS_ALIVE from a connected
 * keyscanner means it restarted.
 *
 * Keys: HAS_KEYS carries 5 little-endian uint16 row bitmaps; bit c of row r
 * is the key at row r, column c.
 *
 * LEDs: on connection, and whenever the keyscanner sends RETRY_LAYERS, the
 * main chip sends the palette (PALETTE_COLORS: first colour, then RGB in
 * pieces of 6, 6 and 4), a colour map for each of layers 0-9
 * (LAYER_KEYMAP_COLORS: layer, then palette entries two LEDs to a byte, low
 * nibble first), BRIGHTNESS, and MODE_LED with the layer LED mode
 * (LedModeSerializable_Layer: id, step, brightness, delay, layer, fade). A
 * MODE_LED from the keyscanner asks for the mode again; layer changes resend
 * it.
 *
 * The link layer runs in the SPIS interrupt and re-arms the peripheral at
 * once, as Dygma's firmware does: a transfer that finds the slave unarmed
 * reads 0xFF and makes the keyscanner resend. Packets go to and from a
 * thread through message queues. Uses nrfx SPIS1 directly; the spi1 node
 * stays disabled so that Zephyr's SPI driver leaves it alone.
 *
 * SPDX-License-Identifier: MIT
 */

#define DT_DRV_COMPAT dygma_sonsei_keyscanner

#include <string.h>

#include <nrfx_spis.h>
#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/kscan.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>

#include <zmk/event_manager.h>
#include <zmk/events/layer_state_changed.h>
#include <zmk/keymap.h>

#include "../sonsei.h"

LOG_MODULE_REGISTER(sonsei_kscan, CONFIG_KSCAN_LOG_LEVEL);

BUILD_ASSERT(DT_NUM_INST_STATUS_OKAY(DT_DRV_COMPAT) == 1, "one keyscanner, on SPIS1");

/* Link layer message types. */
#define LINK_SEND_START 0x01
#define LINK_RECV_START 0x02
#define LINK_DATA 0x03
#define LINK_OK 0x80
#define LINK_ERR 0x81
#define LINK_READY 0x82
#define LINK_DATA_READY 0x85
#define LINK_HEADER_SIZE 2

/* Packets. */
#define PACKET_SIZE 32
#define PACKET_HEADER_SIZE 4
#define PACKET_DATA_MAX (PACKET_SIZE - PACKET_HEADER_SIZE)
#define LINK_MESSAGE_MAX (LINK_HEADER_SIZE + 4 * PACKET_SIZE)

enum command {
    CMD_IS_ALIVE = 1,
    CMD_CONNECTED = 2,
    CMD_HAS_KEYS = 10,
    CMD_BRIGHTNESS = 20,
    CMD_MODE_LED = 21,
    CMD_PALETTE_COLORS = 23,
    CMD_LAYER_KEYMAP_COLORS = 24,
    CMD_RETRY_LAYERS = 26,
    CMD_BATTERY_LEVEL = 40,
    CMD_BATTERY_STATUS = 41,
    CMD_BATTERY_SAVING = 42,
    CMD_CONFIGURATION = 51,
    CMD_HOST_CONNECTION = 52,
    CMD_HOST_CONNECTION_STATUS = 53,
};

enum device_id {
    DEV_KEYSCANNER_LEFT = 1,
    DEV_NEURON = 5,
    DEV_BLE_LEFT = 9,
};

#define ROWS_MAX 5
#define HANDSHAKE_RETRY_MS 100
#define SILENCE_TIMEOUT_MS 1000
#define STATS_INTERVAL_MS 10000
#define BATTERY_SETTLE_MS 3000
#define QUEUE_DEPTH 16
#define TX_QUEUE_DEPTH 48

/* LEDs: the keyscanner keeps colour maps for layers 0-9 and treats its LED
 * configuration as complete once layer 9 has arrived. */
#define LED_LAYERS 10
#define PALETTE_COLORS 16
#define LED_COUNT_MAX 64
/* CRC-32 of "LedModeSerializable_Layer": the keyscanner's "show a layer" LED mode. */
#define LED_MODE_LAYER 0x244792f5

enum link_state { LINK_LISTENING, LINK_RECEIVING, LINK_SENDING };
enum side_state { SIDE_DISCONNECTED, SIDE_WAITING, SIDE_CONNECTED };

struct packet {
    uint8_t buf[PACKET_SIZE];
};

struct sonsei_config {
    struct gpio_dt_spec reset;
    uint32_t sck, mosi, miso, csn;
    uint8_t rows;
    uint8_t columns;
    uint8_t led_count;
    uint8_t led_brightness;
    const uint8_t *palette; /* PALETTE_COLORS * 3: red, green, blue */
    const uint8_t *layer_colors;
    uint8_t layer_colors_len;
    const uint8_t *overrides; /* triples: layer, LED, palette entry */
    uint8_t overrides_len;
    const uint8_t *skip_layers; /* layers that don't change the colours */
    uint8_t skip_layers_len;
};

struct stats {
    atomic_t transfers;
    atomic_t short_transfers;
    atomic_t link_errors;
    atomic_t rx_packets;
    atomic_t rx_dropped;
    atomic_t tx_packets;
    atomic_t tx_dropped;
    atomic_t bad_packets;
};

struct sonsei_data {
    const struct device *dev;
    kscan_callback_t callback;
    bool enabled;

    /* Interrupt side. */
    uint8_t tx[LINK_MESSAGE_MAX];
    uint8_t rx[LINK_MESSAGE_MAX];
    size_t tx_len;
    enum link_state link;
    atomic_t last_transfer_ms;

    struct k_msgq rx_queue;
    char rx_queue_buf[QUEUE_DEPTH * sizeof(struct packet)];
    struct k_msgq tx_queue;
    char tx_queue_buf[TX_QUEUE_DEPTH * sizeof(struct packet)];

    /* Thread side. */
    enum side_state side;
    int64_t is_alive_at;
    bool link_alive;
    uint16_t rows[ROWS_MAX];
    struct stats stats;
    atomic_t led_layer;
    uint8_t battery_level;
    uint8_t battery_status;
    int64_t connected_at;

    K_KERNEL_STACK_MEMBER(stack, 1536);
    struct k_thread thread;
};

static const nrfx_spis_t spis = NRFX_SPIS_INSTANCE(1);

static uint8_t crc8(const uint8_t *p, size_t n) {
    uint8_t c = 0;
    while (n--) {
        c ^= *p++;
        for (int i = 0; i < 8; i++) {
            c = (c & 0x80) ? (uint8_t)((c << 1) ^ 0x07) : (uint8_t)(c << 1);
        }
    }
    return c;
}

/* ------------------------------------------------- link layer (interrupt) */

static void answer_result(struct sonsei_data *data, uint8_t result, enum link_state next) {
    data->tx[0] = LINK_HEADER_SIZE;
    data->tx[1] = result;
    data->tx_len = LINK_HEADER_SIZE;
    data->link = next;
}

static void link_listen(struct sonsei_data *data, uint8_t result) {
    if (result == LINK_READY && k_msgq_num_used_get(&data->tx_queue) > 0) {
        result = LINK_DATA_READY;
    }
    answer_result(data, result, LINK_LISTENING);
}

static void answer_data(struct sonsei_data *data) {
    struct packet p;

    data->tx[1] = LINK_DATA;
    data->tx_len = LINK_HEADER_SIZE;
    if (k_msgq_get(&data->tx_queue, &p, K_NO_WAIT) == 0) {
        if (k_msgq_num_used_get(&data->tx_queue) > 0) {
            p.buf[2] |= 0x80; /* has_more_packets */
        }
        p.buf[3] = 0;
        p.buf[3] = crc8(p.buf, PACKET_HEADER_SIZE + (p.buf[2] & 0x7f));
        memcpy(&data->tx[LINK_HEADER_SIZE], p.buf, PACKET_SIZE);
        data->tx_len += PACKET_SIZE;
        atomic_inc(&data->stats.tx_packets);
    }
    data->tx[0] = data->tx_len;
    data->link = LINK_SENDING;
}

static void transfer_done(struct sonsei_data *data, size_t received) {
    uint8_t len = data->rx[0];
    uint8_t type = data->rx[1];

    if (received < LINK_HEADER_SIZE) {
        atomic_inc(&data->stats.short_transfers);
        link_listen(data, LINK_ERR);
        return;
    }

    switch (type) {
    case LINK_SEND_START:
        if (len == LINK_HEADER_SIZE) {
            answer_result(data, LINK_OK, LINK_RECEIVING);
        } else {
            atomic_inc(&data->stats.link_errors);
            link_listen(data, LINK_ERR);
        }
        break;
    case LINK_RECV_START:
        if (len == LINK_HEADER_SIZE) {
            answer_data(data);
        } else {
            atomic_inc(&data->stats.link_errors);
            link_listen(data, LINK_ERR);
        }
        break;
    case LINK_DATA:
        if (data->link != LINK_RECEIVING || len < LINK_HEADER_SIZE || len > received) {
            atomic_inc(&data->stats.link_errors);
            link_listen(data, LINK_ERR);
            break;
        }
        for (int pos = LINK_HEADER_SIZE; pos + PACKET_SIZE <= len; pos += PACKET_SIZE) {
            if (k_msgq_put(&data->rx_queue, &data->rx[pos], K_NO_WAIT) == 0) {
                atomic_inc(&data->stats.rx_packets);
            } else {
                atomic_inc(&data->stats.rx_dropped);
            }
        }
        link_listen(data, LINK_OK);
        break;
    default:
        if (data->link == LINK_RECEIVING) {
            answer_result(data, LINK_OK, LINK_RECEIVING);
        } else {
            link_listen(data, LINK_READY);
        }
        break;
    }
}

static void spis_event(nrfx_spis_evt_t const *evt, void *context) {
    struct sonsei_data *data = context;

    if (evt->evt_type != NRFX_SPIS_XFER_DONE) {
        return;
    }
    atomic_inc(&data->stats.transfers);
    atomic_set(&data->last_transfer_ms, (atomic_val_t)k_uptime_get_32());
    transfer_done(data, evt->rx_amount);
    nrfx_spis_buffers_set(&spis, data->tx, data->tx_len, data->rx, sizeof(data->rx));
}

/* --------------------------------------------------------- keys (thread) */

static void report_rows(struct sonsei_data *data, const uint16_t *rows) {
    const struct sonsei_config *cfg = data->dev->config;

    for (int r = 0; r < cfg->rows; r++) {
        uint16_t changed = data->rows[r] ^ rows[r];
        for (int c = 0; c < cfg->columns; c++) {
            if (!(changed & BIT(c))) {
                continue;
            }
            bool pressed = rows[r] & BIT(c);
            LOG_DBG("key r%d c%d %s", r, c, pressed ? "down" : "up");
            if (data->enabled && data->callback) {
                data->callback(data->dev, r, c, pressed);
            }
        }
        data->rows[r] = rows[r];
    }
}

static void release_all(struct sonsei_data *data) {
    uint16_t none[ROWS_MAX] = {0};
    report_rows(data, none);
}

/* ------------------------------------------------------ packets (thread) */

static void queue_packet(struct sonsei_data *data, uint8_t command, const uint8_t *payload,
                         uint8_t size) {
    struct packet p = {0};

    p.buf[0] = command;
    p.buf[1] = DEV_NEURON;
    p.buf[2] = size & 0x7f;
    if (size) {
        memcpy(&p.buf[PACKET_HEADER_SIZE], payload, size);
    }
    if (k_msgq_put(&data->tx_queue, &p, K_NO_WAIT) != 0) {
        atomic_inc(&data->stats.tx_dropped);
    }
}

static void send_is_alive(struct sonsei_data *data) {
    k_msgq_purge(&data->tx_queue);
    queue_packet(data, CMD_IS_ALIVE, NULL, 0);
    data->is_alive_at = k_uptime_get();
    data->side = SIDE_WAITING;
}

static void send_host_connection(struct sonsei_data *data) {
    /* Host connected, BLE off, no sleep (the slide switch is not on BLE), LEDs on. */
    const uint8_t host[4] = {1, 0, 0, 0};
    queue_packet(data, CMD_HOST_CONNECTION, host, sizeof(host));
}

/* ----------------------------------------------------------------- LEDs */

static void send_led_mode(struct sonsei_data *data) {
    uint8_t mode[10] = {0};

    /* LedModeSerializable settings {id, step, brightness, delay}, then layer and fade. */
    sys_put_le32(LED_MODE_LAYER, &mode[0]);
    mode[8] = MIN((uint8_t)atomic_get(&data->led_layer), LED_LAYERS - 1);
    mode[9] = 0;
    queue_packet(data, CMD_MODE_LED, mode, sizeof(mode));
}

static void send_leds(struct sonsei_data *data) {
    const struct sonsei_config *cfg = data->dev->config;
    uint8_t payload[PACKET_DATA_MAX];

    /* Palette, in pieces of 6, 6 and 4 colours: {first colour, r, g, b, ...}. */
    static const uint8_t pieces[][2] = {{0, 6}, {6, 6}, {12, 4}};
    for (int i = 0; i < ARRAY_SIZE(pieces); i++) {
        payload[0] = pieces[i][0];
        memcpy(&payload[1], &cfg->palette[pieces[i][0] * 3], pieces[i][1] * 3);
        queue_packet(data, CMD_PALETTE_COLORS, payload, 1 + pieces[i][1] * 3);
    }

    /* Colour maps: a palette entry per layer, then per-LED overrides.
     * {layer, two LEDs per byte, low nibble first}. */
    const int leds_per_packet = (PACKET_DATA_MAX - 1) * 2;
    uint8_t colors[LED_COUNT_MAX];
    for (int layer = 0; layer < LED_LAYERS; layer++) {
        uint8_t color = layer < cfg->layer_colors_len ? cfg->layer_colors[layer]
                                                      : cfg->layer_colors[0];
        memset(colors, color & 0x0f, cfg->led_count);
        for (int i = 0; i + 2 < cfg->overrides_len; i += 3) {
            if (cfg->overrides[i] == layer && cfg->overrides[i + 1] < cfg->led_count) {
                colors[cfg->overrides[i + 1]] = cfg->overrides[i + 2] & 0x0f;
            }
        }
        for (int sent = 0; sent < cfg->led_count; sent += leds_per_packet) {
            int leds = MIN(cfg->led_count - sent, leds_per_packet);
            int bytes = (leds + 1) / 2;
            payload[0] = layer;
            memset(&payload[1], 0, bytes);
            for (int j = 0; j < leds; j++) {
                payload[1 + j / 2] |= colors[sent + j] << ((j & 1) ? 4 : 0);
            }
            queue_packet(data, CMD_LAYER_KEYMAP_COLORS, payload, 1 + bytes);
        }
    }

    /* Brightness {backlight, underglow, brightness effect, take control}. */
    const uint8_t brightness[4] = {cfg->led_brightness, 0, 0, 0};
    queue_packet(data, CMD_BRIGHTNESS, brightness, sizeof(brightness));

    send_led_mode(data);
}

/* Overridden by drivers/sensor/sonsei_battery.c when the battery node is enabled. */
__weak void sonsei_battery_level_set(uint8_t percent) { ARG_UNUSED(percent); }

static void packet_received(struct sonsei_data *data, struct packet *p) {
    uint8_t *buf = p->buf;
    uint8_t command = buf[0];
    uint8_t device = buf[1];
    uint8_t size = buf[2] & 0x7f;
    uint8_t crc = buf[3];

    buf[3] = 0;
    if (size > PACKET_DATA_MAX || crc8(buf, PACKET_HEADER_SIZE + size) != crc ||
        (device != DEV_KEYSCANNER_LEFT && device != DEV_BLE_LEFT)) {
        atomic_inc(&data->stats.bad_packets);
        return;
    }
    const uint8_t *payload = &buf[PACKET_HEADER_SIZE];

    if (data->side == SIDE_WAITING) {
        if (command == CMD_CONNECTED) {
            const uint8_t config_request = 0;
            queue_packet(data, CMD_CONNECTED, NULL, 0);
            queue_packet(data, CMD_CONFIGURATION, &config_request, 1);
            send_host_connection(data);
            const uint8_t saving = 0;
            queue_packet(data, CMD_BATTERY_SAVING, &saving, 1);
            send_leds(data);
            data->connected_at = k_uptime_get();
            data->side = SIDE_CONNECTED;
            LOG_INF("keyscanner connected (device %d)", device);
        }
        return;
    }
    if (data->side != SIDE_CONNECTED) {
        return;
    }

    switch (command) {
    case CMD_IS_ALIVE:
        LOG_INF("keyscanner restarted, connecting again");
        release_all(data);
        send_is_alive(data);
        break;
    case CMD_HAS_KEYS: {
        uint16_t rows[ROWS_MAX] = {0};
        for (int r = 0; r < ROWS_MAX && (r + 1) * 2 <= size; r++) {
            rows[r] = sys_get_le16(&payload[r * 2]);
        }
        report_rows(data, rows);
        break;
    }
    case CMD_HOST_CONNECTION_STATUS:
        send_host_connection(data);
        break;
    case CMD_RETRY_LAYERS:
        send_leds(data);
        break;
    case CMD_MODE_LED:
        send_led_mode(data);
        break;
    case CMD_BATTERY_LEVEL:
        /* The keyscanner's first reports after connecting read about 1%. */
        if (k_uptime_get() - data->connected_at < BATTERY_SETTLE_MS) {
            break;
        }
        if (size >= 1) {
            if (payload[0] != data->battery_level) {
                LOG_INF("battery %d%%", payload[0]);
            }
            data->battery_level = payload[0];
            sonsei_battery_level_set(payload[0]);
        }
        break;
    case CMD_BATTERY_STATUS:
        if (size >= 1 && payload[0] != data->battery_status) {
            LOG_INF("battery status %d", payload[0]);
            data->battery_status = payload[0];
        }
        break;
    default:
        break;
    }
}

static void log_stats(struct sonsei_data *data) {
    struct stats *s = &data->stats;

    LOG_INF("link: %ld transfers (%ld short, %ld errors); rx %ld packets (%ld dropped, %ld bad); "
            "tx %ld packets (%ld dropped); side %d",
            (long)atomic_get(&s->transfers), (long)atomic_get(&s->short_transfers),
            (long)atomic_get(&s->link_errors), (long)atomic_get(&s->rx_packets),
            (long)atomic_get(&s->rx_dropped), (long)atomic_get(&s->bad_packets),
            (long)atomic_get(&s->tx_packets), (long)atomic_get(&s->tx_dropped), data->side);
}

static void sonsei_thread(void *p1, void *p2, void *p3) {
    struct sonsei_data *data = p1;
    int64_t stats_at = k_uptime_get();
    struct packet p;

    while (true) {
        if (k_msgq_get(&data->rx_queue, &p, K_MSEC(20)) == 0) {
            data->link_alive = true;
            packet_received(data, &p);
        }

        int64_t now = k_uptime_get();
        uint32_t last = (uint32_t)atomic_get(&data->last_transfer_ms);
        bool silent = (uint32_t)now - last > SILENCE_TIMEOUT_MS;

        if (silent && data->link_alive) {
            LOG_WRN("keyscanner silent for %d ms", SILENCE_TIMEOUT_MS);
            data->link_alive = false;
            data->side = SIDE_DISCONNECTED;
            k_msgq_purge(&data->tx_queue);
            release_all(data);
        }
        if (data->link_alive &&
            (data->side == SIDE_DISCONNECTED ||
             (data->side == SIDE_WAITING && now - data->is_alive_at >= HANDSHAKE_RETRY_MS))) {
            send_is_alive(data);
        }
        if (now - stats_at >= STATS_INTERVAL_MS) {
            stats_at = now;
            log_stats(data);
        }
    }
}

/* ------------------------------------------------------------- kscan API */

static int sonsei_configure(const struct device *dev, kscan_callback_t callback) {
    struct sonsei_data *data = dev->data;

    if (!callback) {
        return -EINVAL;
    }
    data->callback = callback;
    return 0;
}

static int sonsei_enable(const struct device *dev) {
    struct sonsei_data *data = dev->data;
    data->enabled = true;
    return 0;
}

static int sonsei_disable(const struct device *dev) {
    struct sonsei_data *data = dev->data;
    data->enabled = false;
    return 0;
}

static const struct kscan_driver_api sonsei_api = {
    .config = sonsei_configure,
    .enable_callback = sonsei_enable,
    .disable_callback = sonsei_disable,
};

static int sonsei_init(const struct device *dev) {
    struct sonsei_data *data = dev->data;
    const struct sonsei_config *cfg = dev->config;

    data->dev = dev;
    k_msgq_init(&data->rx_queue, data->rx_queue_buf, sizeof(struct packet), QUEUE_DEPTH);
    k_msgq_init(&data->tx_queue, data->tx_queue_buf, sizeof(struct packet), TX_QUEUE_DEPTH);
    data->side = SIDE_DISCONNECTED;
    data->battery_level = 0xff;
    data->battery_status = 0xff;

    /* Restart the keyscanner so that both sides start the handshake fresh. */
    if (cfg->reset.port) {
        if (!gpio_is_ready_dt(&cfg->reset)) {
            return -ENODEV;
        }
        gpio_pin_configure_dt(&cfg->reset, GPIO_OUTPUT_ACTIVE);
        k_busy_wait(20000);
        gpio_pin_configure_dt(&cfg->reset, GPIO_INPUT);
    }

    /* Mode 1: clock idles low, data sampled on the trailing edge. 0xFF while unarmed. */
    nrfx_spis_config_t spis_cfg = NRFX_SPIS_DEFAULT_CONFIG(cfg->sck, cfg->mosi, cfg->miso, cfg->csn);
    spis_cfg.mode = NRF_SPIS_MODE_1;
    spis_cfg.def = 0xff;
    spis_cfg.orc = 0xff;
    spis_cfg.irq_priority = 1;

    IRQ_CONNECT(NRFX_IRQ_NUMBER_GET(NRF_SPIS1), 1, nrfx_isr, nrfx_spis_1_irq_handler, 0);

    if (nrfx_spis_init(&spis, &spis_cfg, spis_event, data) != NRFX_SUCCESS) {
        LOG_ERR("nrfx_spis_init failed");
        return -EIO;
    }
    link_listen(data, LINK_READY);
    if (nrfx_spis_buffers_set(&spis, data->tx, data->tx_len, data->rx, sizeof(data->rx)) !=
        NRFX_SUCCESS) {
        LOG_ERR("nrfx_spis_buffers_set failed");
        return -EIO;
    }

    k_thread_create(&data->thread, data->stack, K_KERNEL_STACK_SIZEOF(data->stack), sonsei_thread,
                    data, NULL, NULL, K_PRIO_COOP(4), 0, K_NO_WAIT);
    k_thread_name_set(&data->thread, "sonsei_kscan");
    return 0;
}

#define SONSEI_INST(n)                                                                             \
    BUILD_ASSERT(DT_INST_PROP(n, rows) <= ROWS_MAX, "at most 5 rows");                             \
    BUILD_ASSERT(DT_INST_PROP(n, columns) <= 16, "at most 16 columns");                            \
    BUILD_ASSERT(DT_INST_PROP_LEN(n, led_palette) == PALETTE_COLORS * 3, "16 RGB colours");        \
    BUILD_ASSERT(DT_INST_PROP_LEN(n, led_layer_colors) >= 1, "at least one layer colour");         \
    static const uint8_t sonsei_palette_##n[] = DT_INST_PROP(n, led_palette);                      \
    static const uint8_t sonsei_layer_colors_##n[] = DT_INST_PROP(n, led_layer_colors);            \
    BUILD_ASSERT(DT_INST_PROP(n, led_count) <= LED_COUNT_MAX, "at most 64 LEDs");                  \
    COND_CODE_1(DT_INST_NODE_HAS_PROP(n, led_overrides),                                           \
                (static const uint8_t sonsei_overrides_##n[] = DT_INST_PROP(n, led_overrides);),   \
                (static const uint8_t sonsei_overrides_##n[1];))                                   \
    COND_CODE_1(DT_INST_NODE_HAS_PROP(n, led_skip_layers),                                         \
                (static const uint8_t sonsei_skip_layers_##n[] =                                   \
                     DT_INST_PROP(n, led_skip_layers);),                                           \
                (static const uint8_t sonsei_skip_layers_##n[1];))                                 \
    static struct sonsei_data sonsei_data_##n;                                                     \
    static const struct sonsei_config sonsei_config_##n = {                                       \
        .reset = GPIO_DT_SPEC_INST_GET_OR(n, reset_gpios, {0}),                                    \
        .sck = DT_INST_PROP(n, sck_pin),                                                           \
        .mosi = DT_INST_PROP(n, mosi_pin),                                                         \
        .miso = DT_INST_PROP(n, miso_pin),                                                         \
        .csn = DT_INST_PROP(n, csn_pin),                                                           \
        .rows = DT_INST_PROP(n, rows),                                                             \
        .columns = DT_INST_PROP(n, columns),                                                       \
        .led_count = DT_INST_PROP(n, led_count),                                                   \
        .led_brightness = DT_INST_PROP(n, led_brightness),                                         \
        .palette = sonsei_palette_##n,                                                             \
        .layer_colors = sonsei_layer_colors_##n,                                                   \
        .layer_colors_len = DT_INST_PROP_LEN(n, led_layer_colors),                                 \
        .overrides = sonsei_overrides_##n,                                                         \
        .overrides_len = DT_INST_PROP_LEN_OR(n, led_overrides, 0),                                 \
        .skip_layers = sonsei_skip_layers_##n,                                                     \
        .skip_layers_len = DT_INST_PROP_LEN_OR(n, led_skip_layers, 0),                             \
    };                                                                                             \
    DEVICE_DT_INST_DEFINE(n, sonsei_init, NULL, &sonsei_data_##n, &sonsei_config_##n, POST_KERNEL, \
                          CONFIG_KSCAN_INIT_PRIORITY, &sonsei_api);

DT_INST_FOREACH_STATUS_OKAY(SONSEI_INST)

static bool skip_layer(const struct sonsei_config *cfg, int layer) {
    for (int i = 0; i < cfg->skip_layers_len; i++) {
        if (cfg->skip_layers[i] == layer) {
            return true;
        }
    }
    return false;
}

/* Show the colours of the highest active layer that isn't skipped. */
static int sonsei_layer_listener(const zmk_event_t *eh) {
    struct sonsei_data *data = &sonsei_data_0;
    const struct sonsei_config *cfg = &sonsei_config_0;
    int layer = 0;

    for (int i = ZMK_KEYMAP_LAYERS_LEN - 1; i > 0; i--) {
        if (zmk_keymap_layer_active(i) && !skip_layer(cfg, i)) {
            layer = i;
            break;
        }
    }
    atomic_set(&data->led_layer, layer);
    if (data->side == SIDE_CONNECTED) {
        send_led_mode(data);
    }
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(sonsei_kscan_layers, sonsei_layer_listener);
ZMK_SUBSCRIPTION(sonsei_kscan_layers, zmk_layer_state_changed);
