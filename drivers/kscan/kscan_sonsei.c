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
 * SPDX-License-Identifier: MIT
 */

#define DT_DRV_COMPAT dygma_sonsei_keyscanner

#include <string.h>

#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/kscan.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>

LOG_MODULE_REGISTER(sonsei_kscan, CONFIG_KSCAN_LOG_LEVEL);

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
    CMD_DISCONNECTED = 3,
    CMD_HAS_KEYS = 10,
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
#define TX_QUEUE_DEPTH 16

enum link_state { LINK_LISTENING, LINK_RECEIVING, LINK_SENDING };
enum side_state { SIDE_DISCONNECTED, SIDE_WAITING, SIDE_CONNECTED };

struct packet {
    uint8_t buf[PACKET_SIZE];
};

struct sonsei_config {
    const struct device *spi;
    struct gpio_dt_spec reset;
    uint8_t rows;
    uint8_t columns;
};

struct sonsei_data {
    const struct device *dev;
    kscan_callback_t callback;
    bool enabled;

    struct spi_config spi_cfg;
    uint8_t tx[LINK_MESSAGE_MAX];
    uint8_t rx[LINK_MESSAGE_MAX];
    size_t tx_len;
    enum link_state link;

    struct k_msgq queue;
    char queue_buf[TX_QUEUE_DEPTH * sizeof(struct packet)];

    enum side_state side;
    int64_t is_alive_at;

    struct k_mutex keys_lock;
    uint16_t rows[ROWS_MAX];

    struct k_work_delayable silence;

    K_KERNEL_STACK_MEMBER(stack, 1536);
    struct k_thread thread;
};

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

/* ------------------------------------------------------------------ keys */

static void report_rows(struct sonsei_data *data, const uint16_t *rows) {
    const struct sonsei_config *cfg = data->dev->config;

    k_mutex_lock(&data->keys_lock, K_FOREVER);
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
    k_mutex_unlock(&data->keys_lock);
}

static void release_all(struct sonsei_data *data) {
    uint16_t none[ROWS_MAX] = {0};
    report_rows(data, none);
}

/* --------------------------------------------------------------- packets */

static void queue_packet(struct sonsei_data *data, uint8_t command, const uint8_t *payload,
                         uint8_t size) {
    struct packet p = {0};

    p.buf[0] = command;
    p.buf[1] = DEV_NEURON;
    p.buf[2] = size & 0x7f;
    if (size) {
        memcpy(&p.buf[PACKET_HEADER_SIZE], payload, size);
    }
    if (k_msgq_put(&data->queue, &p, K_NO_WAIT) != 0) {
        LOG_WRN("send queue full, dropped command %d", command);
    }
}

static void send_is_alive(struct sonsei_data *data) {
    k_msgq_purge(&data->queue);
    queue_packet(data, CMD_IS_ALIVE, NULL, 0);
    data->is_alive_at = k_uptime_get();
    data->side = SIDE_WAITING;
}

static void send_host_connection(struct sonsei_data *data) {
    /* Host connected, BLE off, no sleep (the slide switch is not on BLE), LEDs on. */
    const uint8_t host[4] = {1, 0, 0, 0};
    queue_packet(data, CMD_HOST_CONNECTION, host, sizeof(host));
}

static void packet_received(struct sonsei_data *data, uint8_t *buf) {
    uint8_t command = buf[0];
    uint8_t device = buf[1];
    uint8_t size = buf[2] & 0x7f;
    uint8_t crc = buf[3];

    if (size > PACKET_DATA_MAX) {
        LOG_DBG("packet size %d too large", size);
        return;
    }
    buf[3] = 0;
    if (crc8(buf, PACKET_HEADER_SIZE + size) != crc) {
        LOG_DBG("packet CRC mismatch (command %d)", command);
        return;
    }
    if (device != DEV_KEYSCANNER_LEFT && device != DEV_BLE_LEFT) {
        LOG_DBG("packet from unexpected device %d (command %d)", device, command);
        return;
    }
    const uint8_t *payload = &buf[PACKET_HEADER_SIZE];

    LOG_DBG("rx command %d size %d", command, size);

    switch (data->side) {
    case SIDE_WAITING:
        if (command == CMD_CONNECTED) {
            const uint8_t config_request = 0;
            queue_packet(data, CMD_CONNECTED, NULL, 0);
            queue_packet(data, CMD_CONFIGURATION, &config_request, 1);
            send_host_connection(data);
            data->side = SIDE_CONNECTED;
            LOG_INF("keyscanner connected (device %d)", device);
        }
        return;
    case SIDE_CONNECTED:
        break;
    default:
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
    default:
        break;
    }
}

/* ------------------------------------------------------------ link layer */

static void answer_result(struct sonsei_data *data, uint8_t result, enum link_state next) {
    data->tx[0] = LINK_HEADER_SIZE;
    data->tx[1] = result;
    data->tx_len = LINK_HEADER_SIZE;
    data->link = next;
}

static void answer_data(struct sonsei_data *data) {
    struct packet p;

    data->tx[1] = LINK_DATA;
    if (k_msgq_get(&data->queue, &p, K_NO_WAIT) == 0) {
        if (k_msgq_num_used_get(&data->queue) > 0) {
            p.buf[2] |= 0x80; /* has_more_packets */
        }
        p.buf[3] = 0;
        p.buf[3] = crc8(p.buf, PACKET_HEADER_SIZE + (p.buf[2] & 0x7f));
        memcpy(&data->tx[LINK_HEADER_SIZE], p.buf, PACKET_SIZE);
        data->tx_len = LINK_HEADER_SIZE + PACKET_SIZE;
    } else {
        data->tx_len = LINK_HEADER_SIZE;
    }
    data->tx[0] = data->tx_len;
    data->link = LINK_SENDING;
}

static void link_listen(struct sonsei_data *data, uint8_t result) {
    if (result == LINK_READY && k_msgq_num_used_get(&data->queue) > 0) {
        result = LINK_DATA_READY;
    }
    answer_result(data, result, LINK_LISTENING);
}

static void transfer_done(struct sonsei_data *data, int received) {
    uint8_t len = data->rx[0];
    uint8_t type = data->rx[1];

    if (received < LINK_HEADER_SIZE) {
        link_listen(data, LINK_ERR);
        return;
    }

    switch (type) {
    case LINK_SEND_START:
        if (len == LINK_HEADER_SIZE) {
            answer_result(data, LINK_OK, LINK_RECEIVING);
        } else {
            link_listen(data, LINK_ERR);
        }
        break;
    case LINK_RECV_START:
        if (len == LINK_HEADER_SIZE) {
            answer_data(data);
        } else {
            link_listen(data, LINK_ERR);
        }
        break;
    case LINK_DATA:
        if (data->link != LINK_RECEIVING || len < LINK_HEADER_SIZE || len > received) {
            link_listen(data, LINK_ERR);
            break;
        }
        for (int pos = LINK_HEADER_SIZE; pos + PACKET_SIZE <= len; pos += PACKET_SIZE) {
            packet_received(data, &data->rx[pos]);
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

static void silence_expired(struct k_work *work) {
    struct k_work_delayable *dwork = k_work_delayable_from_work(work);
    struct sonsei_data *data = CONTAINER_OF(dwork, struct sonsei_data, silence);

    LOG_WRN("keyscanner silent for %d ms", SILENCE_TIMEOUT_MS);
    data->side = SIDE_DISCONNECTED;
    release_all(data);
}

static void spi_thread(void *p1, void *p2, void *p3) {
    struct sonsei_data *data = p1;
    const struct sonsei_config *cfg = data->dev->config;

    link_listen(data, LINK_READY);

    while (true) {
        const struct spi_buf tx = {.buf = data->tx, .len = data->tx_len};
        const struct spi_buf rx = {.buf = data->rx, .len = sizeof(data->rx)};
        const struct spi_buf_set txs = {.buffers = &tx, .count = 1};
        const struct spi_buf_set rxs = {.buffers = &rx, .count = 1};

        memset(data->rx, 0, sizeof(data->rx));
        int received = spi_transceive(cfg->spi, &data->spi_cfg, &txs, &rxs);
        if (received < 0) {
            LOG_ERR("SPI transfer failed: %d", received);
            k_msleep(10);
            continue;
        }

        k_work_reschedule(&data->silence, K_MSEC(SILENCE_TIMEOUT_MS));
        transfer_done(data, received);

        int64_t now = k_uptime_get();
        if (data->side == SIDE_DISCONNECTED ||
            (data->side == SIDE_WAITING && now - data->is_alive_at >= HANDSHAKE_RETRY_MS)) {
            send_is_alive(data);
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
    if (!device_is_ready(cfg->spi)) {
        LOG_ERR("SPI slave not ready");
        return -ENODEV;
    }

    /* Mode 1: clock idles low, data sampled on the trailing edge. */
    data->spi_cfg.operation =
        SPI_OP_MODE_SLAVE | SPI_WORD_SET(8) | SPI_TRANSFER_MSB | SPI_MODE_CPHA;
    data->spi_cfg.frequency = 4000000;

    k_msgq_init(&data->queue, data->queue_buf, sizeof(struct packet), TX_QUEUE_DEPTH);
    k_mutex_init(&data->keys_lock);
    k_work_init_delayable(&data->silence, silence_expired);
    data->side = SIDE_DISCONNECTED;

    /* Restart the keyscanner so that both sides start the handshake fresh. */
    if (cfg->reset.port) {
        if (!gpio_is_ready_dt(&cfg->reset)) {
            return -ENODEV;
        }
        gpio_pin_configure_dt(&cfg->reset, GPIO_OUTPUT_ACTIVE);
        k_busy_wait(20000);
        gpio_pin_configure_dt(&cfg->reset, GPIO_INPUT);
    }

    k_thread_create(&data->thread, data->stack, K_KERNEL_STACK_SIZEOF(data->stack), spi_thread,
                    data, NULL, NULL, K_PRIO_COOP(4), 0, K_NO_WAIT);
    k_thread_name_set(&data->thread, "sonsei_kscan");
    return 0;
}

#define SONSEI_INST(n)                                                                             \
    BUILD_ASSERT(DT_INST_PROP(n, rows) <= ROWS_MAX, "at most 5 rows");                             \
    BUILD_ASSERT(DT_INST_PROP(n, columns) <= 16, "at most 16 columns");                            \
    static struct sonsei_data sonsei_data_##n;                                                     \
    static const struct sonsei_config sonsei_config_##n = {                                       \
        .spi = DEVICE_DT_GET(DT_INST_PHANDLE(n, spi_port)),                                        \
        .reset = GPIO_DT_SPEC_INST_GET_OR(n, reset_gpios, {0}),                                    \
        .rows = DT_INST_PROP(n, rows),                                                             \
        .columns = DT_INST_PROP(n, columns),                                                       \
    };                                                                                             \
    DEVICE_DT_INST_DEFINE(n, sonsei_init, NULL, &sonsei_data_##n, &sonsei_config_##n, POST_KERNEL, \
                          CONFIG_KSCAN_INIT_PRIORITY, &sonsei_api);

DT_INST_FOREACH_STATUS_OKAY(SONSEI_INST)
